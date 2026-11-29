#include "dlmanager.h"
#include "dl_imgpack.h"
#include "../../main.h"
#include "../../gui/gui.h"
#include "../../game/Streaming.h"
#include "../../game/Models/ModelInfo.h"
#include "../../vendor/imgui/imgui.h"
#include "../../vendor/raknet/SAMP/SAMPRPC.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <csignal>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <mutex>
#include <set>

extern UI* pUI;

// ---------------------------------------------------------------------------
// CRC32 (IEEE 802.3, reflected, init 0xFFFFFFFF, xorout 0xFFFFFFFF).
// Table init is once-only via call_once: the RakNet thread, the game thread and
// the worker pool all reach it (audit A9).
// ---------------------------------------------------------------------------
static uint32_t s_crcTable[256];
static std::once_flag s_crcOnce;

static void InitCRC32Table() {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            c = (c & 1) ? (0xEDB88320 ^ (c >> 1)) : (c >> 1);
        }
        s_crcTable[i] = c;
    }
}

static inline void EnsureCRC32Table() {
    std::call_once(s_crcOnce, InitCRC32Table);
}

uint32_t DLManager::CalculateCRC32(const void* data, size_t length) {
    EnsureCRC32Table();
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < length; i++) {
        crc = s_crcTable[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFF;
}

uint32_t DLManager::CalculateFileCRC32(const std::string& filepath) {
    FILE* fp = fopen(filepath.c_str(), "rb");
    if (!fp) return 0;
    EnsureCRC32Table();
    uint32_t crc = 0xFFFFFFFF;
    uint8_t buffer[16384];
    size_t bytesRead = 0;
    while ((bytesRead = fread(buffer, 1, sizeof(buffer), fp)) > 0) {
        for (size_t i = 0; i < bytesRead; i++) {
            crc = s_crcTable[(crc ^ buffer[i]) & 0xFF] ^ (crc >> 8);
        }
    }
    fclose(fp);
    return crc ^ 0xFFFFFFFF;
}

static void MakeDirectoryTree(const std::string& path) {
    std::string current;
    for (size_t i = 0; i < path.length(); i++) {
        current += path[i];
        if (path[i] == '/' || i == path.length() - 1) {
            mkdir(current.c_str(), 0777); // EEXIST is fine; fopen reports hard failures
        }
    }
}

static uint32_t GetCurrentTick() {
    auto now = std::chrono::steady_clock::now();
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
}

// Adaptive concurrency limit (rank 3, mirrors B's
// ArtworkManifest::effectiveConcurrencyLimit): after consecutive
// network-throttle errors the pool shrinks DL_MAX_CONCURRENT -> 2 -> 1 so
// a struggling server/link is not hammered by 5 parallel transfers.
static size_t DLMaxConcurrentDownloads(uint32_t consecutiveNetErrors) noexcept {
    if (consecutiveNetErrors >= 4u) return 1u;
    if (consecutiveNetErrors >= 2u) return 2u;
    return DL_MAX_CONCURRENT;
}

// DFF and TXD CRCs live in independent namespaces (audit A2): key tasks on both.
static inline uint64_t TaskKey(uint32_t crc, bool isDff) {
    return (static_cast<uint64_t>(crc) << 1) | (isDff ? 1u : 0u);
}

// ---------------------------------------------------------------------------
// URL parsing (audit B1/B2): recognise http/https + optional port. We cannot
// speak TLS in this tree, so https is rejected explicitly by the caller rather
// than silently connecting to a bogus host and burning retries.
// ---------------------------------------------------------------------------
struct ParsedUrl {
    bool        isHttps{false};
    std::string host;
    int         port{80};
    std::string path{"/"};
};

static bool ParseHttpUrl(const std::string& url, ParsedUrl& out) {
    std::string rest;
    if (url.rfind("http://", 0) == 0) {
        out.isHttps = false;
        out.port = 80;
        rest = url.substr(7);
    } else if (url.rfind("https://", 0) == 0) {
        out.isHttps = true;
        out.port = 443;
        rest = url.substr(8);
    } else {
        return false;
    }
    if (rest.empty()) return false;

    size_t slashPos = rest.find('/');
    if (slashPos == std::string::npos) {
        out.host = rest;
        out.path = "/";
    } else {
        out.path = rest.substr(slashPos);
        out.host = rest.substr(0, slashPos);
    }

    size_t colonPos = out.host.find(':');
    if (colonPos != std::string::npos) {
        std::string portStr = out.host.substr(colonPos + 1);
        out.host = out.host.substr(0, colonPos);
        char* end = nullptr;
        long p = strtol(portStr.c_str(), &end, 10);
        if (end && *end == '\0' && p > 0 && p <= 65535) out.port = static_cast<int>(p);
    }
    return !out.host.empty();
}

// ---------------------------------------------------------------------------
// Download-URL host rewrite. Mirrors samp-mobile's ArtworkCore
// rewriteLoopbackUrl + rewritePrivateHostToServer, adapted to this tree's
// ParsedUrl-free string surgery (same as B: operate on the URL string).
//
// Why: a server behind NAT/WSL often hands out URLs pointing at its own
// loopback or LAN address (127.0.0.1 / 192.168.x.x), which the phone cannot
// reach ("connect refused"). Those hosts are rewritten to the server IP the
// client is actually connected to (m_serverIp).
//
// Semantics mirror B exactly:
//  * loopback host (127.0.0.1, 0.0.0.0, localhost, ::1) -> server host,
//    original port kept, no port condition;
//  * private IPv4 host (0/8, 127/8, 10/8, 172.16/12, 192.168/16, 169.254/16)
//    -> server host, but ONLY when the URL carries an explicit port equal to
//    the connected server port (the 0.3DL HTTP server listens on the game
//    port), so a genuine LAN CDN on another port is never hijacked;
//  * never rewrite when the connected server host itself is loopback/empty
//    (then loopback URLs already work), and never touch URLs with userinfo.
// ---------------------------------------------------------------------------
static bool IsLoopbackHost(const std::string& host) {
    return host == "127.0.0.1" || host == "0.0.0.0" ||
           host == "localhost" || host == "::1";
}

static bool IsPrivateOrLoopbackIpv4(const std::string& host) {
    unsigned int a = 0, b = 0, c = 0, d = 0;
    char trailing = '\0';
    if (std::sscanf(host.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &trailing) != 4) {
        return false;
    }
    if (a > 255 || b > 255 || c > 255 || d > 255) {
        return false;
    }
    if (a == 0 || a == 127 || a == 10) return true;
    if (a == 172 && b >= 16 && b <= 31) return true;
    if (a == 192 && b == 168) return true;
    if (a == 169 && b == 254) return true;
    return false;
}

static bool IsSafeHttpUrl(const std::string& url) {
    if (url.size() < 8 || url.size() > DL_MAX_URL_BYTES) return false;
    const bool isHttp = url.compare(0, 7, "http://") == 0;
    const bool isHttps = url.compare(0, 8, "https://") == 0;
    if (!isHttp && !isHttps) return false;
    for (char ch : url) {
        const unsigned char uc = static_cast<unsigned char>(ch);
        if (uc <= 0x20 || uc >= 0x7F) return false;
    }
    return true;
}

static std::string RewriteLoopbackUrl(const std::string& url,
                                      const std::string& serverHost) {
    if (serverHost.empty() || IsLoopbackHost(serverHost) || !IsSafeHttpUrl(url)) {
        return url;
    }
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return url;
    const size_t hostStart = schemeEnd + 3;
    size_t authorityEnd = url.find('/', hostStart);
    if (authorityEnd == std::string::npos) authorityEnd = url.size();
    const std::string authority = url.substr(hostStart, authorityEnd - hostStart);
    // Ignore URLs with userinfo '@'
    if (authority.find('@') != std::string::npos) return url;
    std::string host = authority;
    std::string portPart;
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(']') == std::string::npos) {
        host = authority.substr(0, colon);
        portPart = authority.substr(colon);
    }
    if (!IsLoopbackHost(host)) return url;
    return url.substr(0, hostStart) + serverHost + portPart + url.substr(authorityEnd);
}

static std::string RewritePrivateHostToServer(const std::string& url,
                                              const std::string& serverHost,
                                              int serverPort) {
    std::string out = RewriteLoopbackUrl(url, serverHost);
    if (serverHost.empty() || IsLoopbackHost(serverHost) ||
        serverPort <= 0 || serverPort > 65535 || !IsSafeHttpUrl(out)) {
        return out;
    }
    const size_t schemeEnd = out.find("://");
    if (schemeEnd == std::string::npos) return out;
    const size_t hostStart = schemeEnd + 3;
    size_t authorityEnd = out.find('/', hostStart);
    if (authorityEnd == std::string::npos) authorityEnd = out.size();
    const std::string authority = out.substr(hostStart, authorityEnd - hostStart);
    if (authority.find('@') != std::string::npos ||
        authority.find(']') != std::string::npos) {
        return out;
    }
    const size_t colon = authority.rfind(':');
    if (colon == std::string::npos) return out;
    const std::string host = authority.substr(0, colon);
    const std::string portStr = authority.substr(colon + 1);
    if (portStr.empty() || host == serverHost) return out;
    unsigned long parsedPort = 0;
    for (char ch : portStr) {
        if (ch < '0' || ch > '9') return out;
        parsedPort = parsedPort * 10ul + static_cast<unsigned long>(ch - '0');
        if (parsedPort > 65535ul) return out;
    }
    if (static_cast<int>(parsedPort) != serverPort) return out;
    if (!IsPrivateOrLoopbackIpv4(host)) return out;
    return out.substr(0, hostStart) + serverHost + ":" + portStr +
           out.substr(authorityEnd);
}

std::string DLManager::RewriteDownloadUrl(const std::string& url) {
    std::string serverIp;
    int serverPort = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        serverIp = m_serverIp;
        serverPort = m_serverPort;
    }
    const std::string rewritten = RewritePrivateHostToServer(url, serverIp, serverPort);
    if (rewritten != url) {
        // Log hosts only, never the full URL (it may carry a path/query).
        ParsedUrl before, after;
        const std::string fromHost = ParseHttpUrl(url, before) ? before.host : "?";
        const std::string toHost = ParseHttpUrl(rewritten, after) ? after.host : "?";
        FLog("dl: download host rewritten %s -> %s", fromHost.c_str(), toHost.c_str());
    }
    return rewritten;
}

DLManager& DLManager::Instance() {
    static DLManager s_instance;
    return s_instance;
}

DLManager::DLManager()
    : m_serverPort(7777)
    , m_pRakClient(nullptr)
{
}

DLManager::~DLManager() {
    Reset();
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
void DLManager::Initialize(const std::string& serverIp, int serverPort,
                           const std::string& storagePath, RakClientInterface* pRakClient) {
    Reset();

    std::lock_guard<std::mutex> lock(m_mutex);
    m_serverIp = serverIp;
    m_serverPort = serverPort;
    m_pRakClient = pRakClient;
    m_nextVirtualId = DL_VIRT_MIN;
    m_bVirtualIdExhausted = false;
    m_connectTime = GetCurrentTick();
    m_lastModelRequestTick = m_connectTime;
    m_bReportedNoManifest = false;
    m_bSawAnyModel = false;
    m_bFinishSent = false;

    std::string cleanStorage = storagePath;
    if (!cleanStorage.empty() && cleanStorage.back() != '/') {
        cleanStorage += "/";
    }

    char cacheDir[512];
    snprintf(cacheDir, sizeof(cacheDir), "%sSAMP/cache/%s.%d/",
             cleanStorage.c_str(), serverIp.c_str(), serverPort);
    {
        std::lock_guard<std::mutex> cl(m_cachePathMutex);
        m_storagePath = cleanStorage;
        m_cachePath = cacheDir;
    }
    MakeDirectoryTree(cacheDir);

    m_bShutdown = false;
    m_bInitialized = true;

    // Never let a TCP RST kill the process mid-download: without this, a
    // send() on a reset socket raises SIGPIPE and the OS terminates the app.
    // (FetchToFile's send() also uses MSG_NOSIGNAL; this is belt and braces.)
    // Idempotent across reconnects.
    signal(SIGPIPE, SIG_IGN);

    // Spawn the SA-MP PC style pool: DL_MAX_CONCURRENT parallel transfer slots.
    for (int i = 0; i < DL_MAX_CONCURRENT; ++i) {
        m_workers.emplace_back([this]() { WorkerLoop(); });
    }

    if (pUI && pUI->chat()) {
        pUI->chat()->addDebugMessage("Downloading custom models from %s:%d...", serverIp.c_str(), serverPort);
    }
}

void DLManager::Reset() {
    {
        std::lock_guard<std::mutex> lock(m_workMutex);
        m_bShutdown = true;
    }
    m_workCv.notify_all();

    for (auto& t : m_workers) {
        if (t.joinable()) t.join();
    }
    m_workers.clear();

    std::lock_guard<std::mutex> lock(m_mutex);
    // Null the RakClient (audit C2): the caller destroys it right after Reset(),
    // so a surviving outbox item must never dereference the old pointer.
    m_pRakClient = nullptr;
    m_serverIp.clear();
    m_serverPort = 7777;

    m_models.clear();
    m_tasks.clear();
    m_knownKey.clear();
    m_taskIndex.clear();
    m_rpcOutbox.clear();
    m_waitingForUrl = false;
    m_waitingUrlCrc = 0;
    m_waitingUrlIsDff = false;
    m_networkToVirtual.clear();
    m_virtualToNetwork.clear();
    m_nextVirtualId = DL_VIRT_MIN;
    m_bVirtualIdExhausted = false;
    m_registeredModels.clear();
    m_registeredSkins.clear();
    m_registeredObjects.clear();
    m_bModelsRegistered = false;
    m_bInitialized = false;
    m_bDownloadFinished = false;
    m_bFinishRequested = false;
    m_bFinishSent = false;
    m_bSawAnyModel = false;
    m_bManifestComplete = false;
    m_bShutdown = false;
    m_activeWorkers = 0;
    m_consecutiveNetErrors = 0;
    m_totalModels = 0;
    m_downloadedModels = 0;
    m_failedModels = 0;
    m_speedKBps = 0.0f;
    m_totalBytesRx = 0;
    m_lastSpeedSampleTick = 0;
    m_lastSpeedSampleBytes = 0;
    m_connectTime = 0;
    m_lastModelRequestTick = 0;
    m_finishTime = 0;
    m_bReportedNoManifest = false;
    m_rpc183DumpCount = 0;
    m_lastActivity.clear();

    {
        std::lock_guard<std::mutex> cl(m_cachePathMutex);
        m_storagePath.clear();
        m_cachePath.clear();
    }
    {
        std::lock_guard<std::mutex> cm(m_chatMutex);
        m_chatQueue.clear();
    }
}

// ---------------------------------------------------------------------------
// RPC 180 (ModelReset): the server's model list changed (e.g. gamemode
// reload). Drop everything about the old list so the fresh manifest can
// arrive and be downloaded from scratch. The connection (RakClient, server
// address, cache path), the initialized state and the worker pool all stay
// alive: this is NOT a teardown, so Reset() must never be called here.
// In-flight workers keep their claimed file, but the generation bump makes
// their commit step skip instead of marking a new-list task done/failed.
// ---------------------------------------------------------------------------
void DLManager::ResetModelList() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_modelGeneration;

        m_models.clear();
        m_tasks.clear();
        m_knownKey.clear();
        m_taskIndex.clear();
        m_rpcOutbox.clear();
        m_waitingForUrl = false;
        m_waitingUrlCrc = 0;
        m_waitingUrlIsDff = false;
        m_networkToVirtual.clear();
        m_virtualToNetwork.clear();
        m_nextVirtualId = DL_VIRT_MIN;
        m_bVirtualIdExhausted = false;
        m_registeredModels.clear();
        m_registeredSkins.clear();
        m_registeredObjects.clear();
        m_bModelsRegistered = false;
        m_bManifestComplete = false;

        m_bDownloadFinished = false;
        m_bFinishRequested = false;
        m_bFinishSent = false;
        m_bSawAnyModel = false;
        m_totalModels = 0;
        m_downloadedModels = 0;
        m_failedModels = 0;
        m_speedKBps = 0.0f;
        m_totalBytesRx = 0;
        m_lastSpeedSampleTick = 0;
        m_lastSpeedSampleBytes = 0;
        // Fresh manifest window: the 6 s / 9 s no-manifest timers in
        // ProcessTick run from here, so a reset followed by silence still
        // sends RPC 184 instead of stranding the player.
        m_connectTime = GetCurrentTick();
        m_lastModelRequestTick = m_connectTime;
        m_finishTime = 0;
        m_bReportedNoManifest = false;
        m_rpc183DumpCount = 0;
        m_lastActivity.clear();
        // Fresh list, fresh throttle streak (rank 3).
        m_consecutiveNetErrors = 0;
    }
    m_workCv.notify_all();
    FLog("dl: model list reset by server (RPC 180)");
    PushChat("Custom model list reset by server; re-downloading...");
}

// ---------------------------------------------------------------------------
// RPC inbound: 180 ModelReset (S->C) - no payload, just the signal.
// ---------------------------------------------------------------------------
void DLManager::OnModelReset(RPCParameters* rpcParams) {
    (void)rpcParams;  // RPC 180 carries no payload.
    if (!m_bInitialized.load()) return;
    ResetModelList();
}

// ---------------------------------------------------------------------------
// Paths & cache validation
// ---------------------------------------------------------------------------
std::string DLManager::GetModelPath(uint32_t crc, bool isDff) const {
    char filename[64];
    snprintf(filename, sizeof(filename), "0x%08X.%s", crc, isDff ? "dff" : "txd");
    std::string base;
    {
        std::lock_guard<std::mutex> lock(m_cachePathMutex);
        base = m_cachePath;
    }
    return base + filename;
}

bool DLManager::IsModelCached(uint32_t crc, uint32_t expectedSize, bool isDff) const {
    std::string path = GetModelPath(crc, isDff);
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return false;
    // CRC is the source of truth (audit A1). A size mismatch never deletes a
    // CRC-correct file and never forces a re-download; only a CRC mismatch does.
    if (CalculateFileCRC32(path) != crc) {
        unlink(path.c_str());
        return false;
    }
    return true;
}

bool DLManager::ValidateOrPurge(const std::string& path, uint32_t crc, uint32_t expectedSize) {
    (void)expectedSize;
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return false;
    if (CalculateFileCRC32(path) != crc) {
        unlink(path.c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Virtual model id remap (server ids -> safe internal CModelInfo slots)
// ---------------------------------------------------------------------------
int16_t DLManager::GetVirtualModelId(int32_t networkId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_networkToVirtual.find(networkId);
    if (it != m_networkToVirtual.end()) return it->second;

    // Do not wrap and alias a live slot (audit A8). On exhaustion, log once and
    // hand back -1 so the caller keeps the base id.
    if (m_nextVirtualId > DL_VIRT_MAX) {
        if (!m_bVirtualIdExhausted) {
            m_bVirtualIdExhausted = true;
            PushChat("Virtual model slot pool exhausted; extra models use their base id.");
        }
        return -1;
    }
    int16_t virtualId = m_nextVirtualId++;
    m_networkToVirtual[networkId] = virtualId;
    m_virtualToNetwork[virtualId] = networkId;
    return virtualId;
}

int32_t DLManager::GetNetworkModelId(int16_t virtualId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_virtualToNetwork.find(virtualId);
    if (it != m_virtualToNetwork.end()) return it->second;
    return -1; // sentinel: caller decides (audit A10)
}

bool DLManager::IsModelRegistered(int16_t virtualId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_registeredModels.find(virtualId) != m_registeredModels.end();
}

namespace {

// RenderWare chunk header: 12 bytes, type u32, size u32, version u32.
// DFF files open with a clump chunk (0x10); TXD files with a texture
// dictionary chunk (0x16). Reads only the header: a truncated download,
// an HTML error page or a wrong-format file is rejected here, cheaply,
// instead of crashing the engine's parser later.
bool ReadRenderWareHeader(const std::string& path, uint32_t& type,
                          uint32_t& chunkSize, uint32_t& version, long& fileSize) {
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return false;
    if (fseek(file, 0, SEEK_END) != 0) { fclose(file); return false; }
    const long size = ftell(file);
    if (size < 0) { fclose(file); return false; }
    if (fseek(file, 0, SEEK_SET) != 0) { fclose(file); return false; }
    unsigned char header[12];
    const size_t got = fread(header, 1, sizeof(header), file);
    fclose(file);
    if (got != sizeof(header)) return false;
    type = static_cast<uint32_t>(header[0]) | (static_cast<uint32_t>(header[1]) << 8) |
           (static_cast<uint32_t>(header[2]) << 16) | (static_cast<uint32_t>(header[3]) << 24);
    chunkSize = static_cast<uint32_t>(header[4]) | (static_cast<uint32_t>(header[5]) << 8) |
                (static_cast<uint32_t>(header[6]) << 16) | (static_cast<uint32_t>(header[7]) << 24);
    version = static_cast<uint32_t>(header[8]) | (static_cast<uint32_t>(header[9]) << 8) |
              (static_cast<uint32_t>(header[10]) << 16) | (static_cast<uint32_t>(header[11]) << 24);
    fileSize = size;
    return true;
}

// Accepts the version words real RenderWare files carry. PC files encode
// the library version as 0xMMmmBBbb (e.g. 0x34003 = RW 3.4 build 3), so the
// major/minor part (version >> 8) is 0x0300-0x0600. Mobile native files
// carry a platform tag in the top byte and 0xFFFF in the low 16 bits
// (e.g. 0x1803FFFF, 0x1400FFFF). Anything else is not a RW file.
bool IsKnownRenderWareVersion(uint32_t version) {
    const uint32_t majorMinor = version >> 8;
    if (majorMinor >= 0x0300u && majorMinor <= 0x0600u) return true;  // PC RW 3.x-6.x
    if ((version & 0xFFFFu) == 0xFFFFu) return true;                  // mobile native
    return false;
}

// Returns nullptr when the file looks like a usable stream, otherwise a
// short reason string (English: this codebase logs in English).
const char* ValidateRenderWareFile(const std::string& path, bool expectTxd) {
    uint32_t type = 0, chunkSize = 0, version = 0;
    long size = 0;
    if (!ReadRenderWareHeader(path, type, chunkSize, version, size))
        return "cannot be read";
    if (size < 32) return "file too small";
    if (expectTxd && type != 0x16u) return "not a texture dictionary";
    if (!expectTxd && type != 0x10u) return "not a DFF clump";
    if (!IsKnownRenderWareVersion(version)) return "unknown RenderWare version";
    if (chunkSize > static_cast<uint32_t>(size)) return "header larger than file (truncated)";
    return nullptr;
}

} // namespace

bool DLManager::IsSkinRegistered(int16_t virtualId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_registeredSkins.find(virtualId) != m_registeredSkins.end();
}

bool DLManager::IsObjectRegistered(int16_t virtualId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_registeredObjects.find(virtualId) != m_registeredObjects.end();
}

bool DLManager::GetTxdPathForNetworkModel(int32_t networkId, std::string& outPath) {
    uint32_t crc = 0;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& m : m_models) {
            if (m.newId == networkId) { crc = m.txdChecksum; found = true; break; }
        }
    }
    if (!found) return false;
    std::string path = GetModelPath(crc, false);
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0) return false;
    outPath = path;
    return true;
}
// ---------------------------------------------------------------------------
// Custom model registration (0.3.DL PR #3).
// Packs downloaded DFF/TXD into a VER2 IMG, registers it with CStreaming,
// and allocates CModelInfo slots so the game can actually load the models.
// MUST run on the game thread (called from ProcessTick).
// ---------------------------------------------------------------------------
bool DLManager::RegisterCustomModels() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_bModelsRegistered) return !m_registeredModels.empty();
    }

    // Collect models that have both DFF and TXD files on disk.
    struct ModelFiles {
        int16_t virtualId;
        uint8_t type; // 1=Skin, 2=Object
        uint32_t dffCrc;
        uint32_t txdCrc;
        std::string dffPath;
        std::string txdPath;
        std::string dffArcName;
        std::string txdArcName;
    };
    std::vector<ModelFiles> toRegister;
    int invalidFiles = 0;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& m : m_models) {
            if (m.virtualModelId < DL_VIRT_MIN || m.virtualModelId > DL_VIRT_MAX)
                continue;
            // Both files must exist (downloader CRC-validates on fetch).
            std::string dffPath = GetModelPath(m.dffChecksum, true);
            std::string txdPath = GetModelPath(m.txdChecksum, false);
            struct stat st;
            if (stat(dffPath.c_str(), &st) != 0) continue;
            if (stat(txdPath.c_str(), &st) != 0) continue;

            // A CRC-correct file can still be junk (truncated download, an
            // HTML error page the server sent instead of the model). Reject
            // it here so the engine never has to parse it.
            const char* dffProblem = ValidateRenderWareFile(dffPath, false);
            if (dffProblem) {
                ++invalidFiles;
                FLog("dl: model %d skipped, DFF %s: %s",
                     (int)m.virtualModelId, dffPath.c_str(), dffProblem);
                continue;
            }
            const char* txdProblem = ValidateRenderWareFile(txdPath, true);
            if (txdProblem) {
                ++invalidFiles;
                FLog("dl: model %d skipped, TXD %s: %s",
                     (int)m.virtualModelId, txdPath.c_str(), txdProblem);
                continue;
            }

            char dffName[32], txdName[32];
            snprintf(dffName, sizeof(dffName), "0x%08X.dff", m.dffChecksum);
            snprintf(txdName, sizeof(txdName), "0x%08X.txd", m.txdChecksum);
            toRegister.push_back({m.virtualModelId, m.type, m.dffChecksum,
                                  m.txdChecksum, dffPath, txdPath,
                                  dffName, txdName});
        }
    }

    if (toRegister.empty()) {
        if (invalidFiles > 0) {
            char warn[192];
            snprintf(warn, sizeof(warn),
                     "%d custom model files rejected (invalid format), see log.",
                     invalidFiles);
            PushChat(warn);
        } else {
            PushChat("No custom models to register.");
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_bModelsRegistered = true;
        return false;
    }

    // Pack into IMG.
    std::string cleanStorage;
    {
        std::lock_guard<std::mutex> lock(m_cachePathMutex);
        cleanStorage = m_storagePath;
    }
    if (cleanStorage.empty()) {
        cleanStorage = g_pszStorage ? g_pszStorage : "";
        if (!cleanStorage.empty() && cleanStorage.back() != '/') {
            cleanStorage += "/";
        }
    }

    // GTA SA CStreaming::AddImageToList / CdStreamOpen expects a relative path
    // because OS_FileOpen internally prepends g_pszStorage, and ms_files[i].m_szName
    // only has a 40-byte buffer. Using "SAMP/cache/custom_dl.img" fits safely within 40 bytes.
    const std::string relImgPath = "SAMP/cache/custom_dl.img";
    const std::string fullImgPath = cleanStorage + relImgPath;

    std::vector<DLImgPack::ImgEntry> entries;
    entries.reserve(toRegister.size() * 2);
    {
        std::set<std::string> seen;
        for (const auto& mf : toRegister) {
            if (seen.insert(mf.dffArcName).second) entries.push_back({mf.dffPath, mf.dffArcName});
            if (seen.insert(mf.txdArcName).second) entries.push_back({mf.txdPath, mf.txdArcName});
        }
    }

    // Tanda tangan isi IMG (nama + ukuran tiap file). Bila sama dengan IMG yang
    // sudah ada, tidak perlu menyalin ulang ratusan MB (penyebab game berat/freeze).
    uint64_t sig = 1469598103934665603ULL;
    auto mix = [&sig](const void* d, size_t n) {
        const uint8_t* b = (const uint8_t*)d;
        for (size_t i = 0; i < n; ++i) { sig ^= b[i]; sig *= 1099511628211ULL; }
    };
    for (const auto& e : entries) {
        struct stat st2;
        int64_t sz = (stat(e.srcPath.c_str(), &st2) == 0) ? (int64_t)st2.st_size : -1;
        mix(e.arcName.data(), e.arcName.size());
        mix(&sz, sizeof(sz));
    }
    std::string sigPath = fullImgPath + ".sig";
    char sigText[32];
    snprintf(sigText, sizeof(sigText), "%016llx", (unsigned long long)sig);
    bool needPack = true;
    {
        struct stat sti;
        FILE* sf = fopen(sigPath.c_str(), "rb");
        if (sf) {
            char got[32] = {0};
            size_t n = fread(got, 1, 16, sf);
            fclose(sf);
            if (n == 16 && memcmp(got, sigText, 16) == 0 &&
                stat(fullImgPath.c_str(), &sti) == 0 && sti.st_size > 0)
                needPack = false;
        }
    }

    std::string packError;
    bool packOk = true;
    if (needPack) {
        packOk = DLImgPack::PackImgV2(entries, fullImgPath, packError);
        if (packOk) {
            FILE* sf = fopen(sigPath.c_str(), "wb");
            if (sf) { fwrite(sigText, 1, 16, sf); fclose(sf); }
        }
    }
    if (!packOk) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Failed to pack custom IMG: %s",
                 packError.c_str());
        PushChat(msg);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_bModelsRegistered = true;
        return false;
    }

    // Register IMG with the streaming system using the relative path.
    int imgIndex = CStreaming::AddImageToList(relImgPath.c_str(), false);
    if (imgIndex < 0) {
        PushChat("Failed to register custom IMG with streaming (no free IMG slot).");
        std::lock_guard<std::mutex> lock(m_mutex);
        m_bModelsRegistered = true;
        return false;
    }
    // Verify the IMG was actually registered in the returned slot.
    if (imgIndex >= (int)TOTAL_IMG_ARCHIVES ||
        strncmp(CStreaming::ms_files[imgIndex].m_szName, relImgPath.c_str(), sizeof(CStreaming::ms_files[imgIndex].m_szName)) != 0) {        PushChat("Custom IMG registration verification failed.");
        std::lock_guard<std::mutex> lock(m_mutex);
        m_bModelsRegistered = true;
        return false;
    }

    // Register each model slot.
    int registered = 0;
    int skippedFull = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& mf : toRegister) {
            CBaseModelInfo* pInfo = CModelInfo::GetModelInfo(mf.virtualId);
            if (!pInfo) {
                if (mf.type == 1) { // Skin -> ped model
                    pInfo = CModelInfo::AddPedModel(mf.virtualId);
                } else { // Object -> atomic model
                    pInfo = CModelInfo::AddAtomicModel(mf.virtualId);
                }
            }
            if (!pInfo) {
                // Store is full (shouldn't happen with enlarged capacities,
                // but never crash: skip this model, it will use fallback).
                ++skippedFull;
                continue;
            }

            // DFF name (without extension) for streaming lookup.
            // Matches the arc name "0x<CRC>.dff" so the IMG directory hash aligns.
            char dffBase[32], txdBase[32];
            snprintf(dffBase, sizeof(dffBase), "0x%08X", mf.dffCrc);
            snprintf(txdBase, sizeof(txdBase), "0x%08X", mf.txdCrc);
            pInfo->SetModelName(dffBase);
            pInfo->SetTexDictionary(txdBase, "custom_dl");

            m_registeredModels.insert(mf.virtualId);
            if (mf.type == 1) {
                m_registeredSkins.insert(mf.virtualId);
            } else {
                m_registeredObjects.insert(mf.virtualId);
            }
            ++registered;
            FLog("dl: registered virtual model %d (type %d, dff %s, txd %s)",
                 (int)mf.virtualId, (int)mf.type, dffBase, txdBase);
        }
        m_bModelsRegistered = true;
    }

    char msg[128];
    snprintf(msg, sizeof(msg), "Registered %d custom models.", registered);
    PushChat(msg);
    if (skippedFull > 0) {
        char warn[128];
        snprintf(warn, sizeof(warn),
                 "Warning: %d models skipped (model store full).",
                 skippedFull);
        PushChat(warn);
    }
    return registered > 0;
}

// ---------------------------------------------------------------------------
// Chat marshalling: safe from any thread, drained on the game thread in
// ProcessTick. Prevents interleaved chat writes from the 5 worker threads and
// from the RakNet callback thread (audit B14).
// ---------------------------------------------------------------------------
void DLManager::PushChat(const std::string& line) const {
    std::lock_guard<std::mutex> lock(m_chatMutex);
    if (m_chatQueue.size() < 256) m_chatQueue.push_back(line);
}

void DLManager::FlushChatQueue() {
    std::deque<std::string> local;
    {
        std::lock_guard<std::mutex> lock(m_chatMutex);
        if (m_chatQueue.empty()) return;
        local.swap(m_chatQueue);
    }
    if (!(pUI && pUI->chat())) return;
    for (const auto& line : local) {
        pUI->chat()->addDebugMessage("%s", line.c_str());
    }
}

int DLManager::Next183DumpIndex() {
    int c = m_rpc183DumpCount.load();
    if (c < 3) {
        return m_rpc183DumpCount.fetch_add(1);
    }
    return -1;
}

// ---------------------------------------------------------------------------
// RPC inbound: 179 ModelRequest (S->C) - one packet per registered model
// ---------------------------------------------------------------------------
void DLManager::OnModelRequest(RPCParameters* rpcParams) {
    if (!rpcParams || !rpcParams->input) return;

    unsigned char* data = reinterpret_cast<unsigned char*>(rpcParams->input);
    int bitLength = rpcParams->numberOfBitsOfData;
    // Exact 39-byte fixed payload (audit A3): no "+1" fudge, no truncated parse.
    if (bitLength < static_cast<int>(DL_RPC179_WIRE_BYTES * 8)) return;
    int byteLength = bitLength / 8;
    if (byteLength < static_cast<int>(DL_RPC179_WIRE_BYTES)) return;

    RakNet::BitStream bs(data, byteLength, false);
    DLModelInfo info{};
    bs.Read(info.poolID);
    bs.Read(info.count);
    bs.Read(info.type);
    bs.Read(info.virtualWorld);
    bs.Read(info.baseId);
    bs.Read(info.newId);
    bs.Read(info.dffChecksum);
    bs.Read(info.txdChecksum);
    bs.Read(info.dffSize);
    bs.Read(info.txdSize);
    bs.Read(info.timeOn);
    bs.Read(info.timeOff);

    if (info.type != 1 && info.type != 2) return; // 0 = undefined type: drop

    info.virtualModelId = GetVirtualModelId(info.newId);
    info.dffCached = IsModelCached(info.dffChecksum, info.dffSize, true);
    info.txdCached = IsModelCached(info.txdChecksum, info.txdSize, false);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_totalModels = info.count;
        m_models.push_back(info);
        m_bSawAnyModel = true;
        m_lastModelRequestTick = GetCurrentTick();

        // A manifest arriving after we already sent 184 (audit A6): re-arm.
        if (m_bFinishSent) {
            m_bFinishSent = false;
            m_bFinishRequested = false;
            m_bDownloadFinished = false;
        }

        auto enqueue = [&](uint32_t crc, uint32_t size, bool isDff) {
            if (crc == 0) return;
            uint64_t key = TaskKey(crc, isDff);   // audit A2: DFF/TXD namespaced
            if (m_knownKey.count(key)) return;
            m_knownKey.insert(key);
            DLFileTask t;
            t.crc = crc;
            t.size = size;
            t.isDff = isDff;
            t.generation = m_modelGeneration;
            char hex[48];
            snprintf(hex, sizeof(hex), "0x%08X.%s", crc, isDff ? "dff" : "txd");
            t.hexName = hex;
            m_tasks.push_back(t);
        };
        if (!info.dffCached) enqueue(info.dffChecksum, info.dffSize, true);
        if (!info.txdCached) enqueue(info.txdChecksum, info.txdSize, false);

        if (info.count > 0 && m_models.size() >= static_cast<size_t>(info.count)) {
            m_bManifestComplete = true;
        }
    }

    if (m_bManifestComplete.load()) {
        m_workCv.notify_all();
    }
}

// ---------------------------------------------------------------------------
// RPC inbound: 183 ModelFile (S->C) - download URL for one checksum
// ---------------------------------------------------------------------------
void DLManager::OnModelFile(RPCParameters* rpcParams) {
    if (!rpcParams || !rpcParams->input) return;

    unsigned char* data = reinterpret_cast<unsigned char*>(rpcParams->input);
    int bitLength = rpcParams->numberOfBitsOfData;
    if (bitLength < static_cast<int>(DL_RPC183_MIN_BYTES * 8)) return;
    int byteLength = bitLength / 8;

    RakNet::BitStream bs(data, byteLength, false);
    uint8_t  arg = 0;        // 0 = abort, 1/2 = in-band, 5 = unknown kind, 6 = HTTP URL
    uint8_t  fileType = 0;   // 1 = DFF, 2 = TXD
    uint32_t fileChecksum = 0;
    uint8_t  urlLen = 0;

    bs.Read(arg);
    bs.Read(fileType);
    bs.Read(fileChecksum);

    const bool isDff = (fileType == 1);

    // TODO: arg 1/2 carry in-band download data (the server streams the file
    // inside RPC 183 instead of sending a URL). Not implemented yet — ignored
    // exactly as before; the waiting worker times out and retries via URL.
    if (arg == 1 || arg == 2) return;

    // Any other 183 answering our outstanding URL request frees the single
    // URL-request slot (rank 4): the server has responded, so the next file
    // may be requested.
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_waitingForUrl && m_waitingUrlCrc == fileChecksum &&
            m_waitingUrlIsDff == isDff) {
            m_waitingForUrl = false;
        }
    }

    if (arg == 0) {
        // Abort: the server cancelled this file. Cancel the worker's current
        // attempt and leave the task retryable with backoff — never
        // permanent-fail, and never burn an attempt for the server's decision.
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& t : m_tasks) {
            if (t.crc == fileChecksum && t.isDff == isDff) {
                t.url.clear();
                t.urlError = "aborted by server (RPC 183 arg 0)";
                t.urlErrorAbort = true;
                break;
            }
        }
        m_workCv.notify_all();
        return;
    }

    if (arg == 5) {
        // Unknown kind (was: permanent-fail "server rejected (code 5)").
        // Treat as retryable so a live test can confirm what arg 5 really
        // is. No in-band handling here.
        FLog("dl: unknown ModelFile kind 5 for 0x%08X (%s), treating as retryable",
             fileChecksum, isDff ? "dff" : "txd");
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& t : m_tasks) {
            if (t.crc == fileChecksum && t.isDff == isDff) {
                t.url.clear();
                t.urlError = "unknown ModelFile kind 5 (retryable)";
                t.urlErrorAbort = false;
                break;
            }
        }
        m_workCv.notify_all();
        return;
    }

    if (arg != 6) {
        // Truly unknown arg: retryable, not permanent-fail.
        FLog("dl: unknown ModelFile kind %u for 0x%08X (%s), treating as retryable",
             static_cast<unsigned>(arg), fileChecksum, isDff ? "dff" : "txd");
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& t : m_tasks) {
            if (t.crc == fileChecksum && t.isDff == isDff) {
                t.url.clear();
                t.urlError = "unknown ModelFile kind (retryable)";
                t.urlErrorAbort = false;
                break;
            }
        }
        m_workCv.notify_all();
        return;
    }

    // Only HTTP transport is supported here
    if (fileChecksum == 0) return;

    bs.Read(urlLen);

    std::string url;
    if (urlLen > 0) {
        const size_t available = (byteLength > 6) ? static_cast<size_t>(byteLength - 6) : 0u;
        size_t toRead = std::min<size_t>({ urlLen, available, DL_MAX_URL_BYTES });
        if (toRead > 0) {
            char urlBuffer[512] = {0};
            bs.Read(urlBuffer, toRead);
            urlBuffer[toRead] = '\0';
            url = urlBuffer;
        }
    }

    if (url.empty()) return;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& t : m_tasks) {
            if (t.crc == fileChecksum && t.isDff == isDff) {
                t.url = url;
                t.urlError.clear();
                t.urlErrorAbort = false;
                break;
            }
        }
    }
    m_workCv.notify_all();
}

// ---------------------------------------------------------------------------
// RPC inbound: 185 DownloadCompleted (S->C)
// ---------------------------------------------------------------------------
void DLManager::OnDownloadCompleted(RPCParameters* /*rpcParams*/) {
    m_bDownloadFinished = true;
    m_finishTime = GetCurrentTick();
}

// RAII guard: keeps m_activeWorkers paired even if the fetch throws.
// Without this, an exception would leak the counter and the UI would show
// phantom active workers forever.
struct ActiveWorkerGuard {
    explicit ActiveWorkerGuard(std::atomic<int>& counter) : m_counter(counter) {
        m_counter.fetch_add(1, std::memory_order_relaxed);
    }
    ~ActiveWorkerGuard() { m_counter.fetch_sub(1, std::memory_order_relaxed); }
    ActiveWorkerGuard(const ActiveWorkerGuard&) = delete;
    ActiveWorkerGuard& operator=(const ActiveWorkerGuard&) = delete;
private:
    std::atomic<int>& m_counter;
};

// ---------------------------------------------------------------------------
// Worker pool: each slot claims a file, asks the server for its URL through the
// RPC outbox, waits for RPC 183, fetches it over HTTP, validates CRC32 and
// commits it into the cache. Mirrors SA-MP PC's concurrent artwork transfers.
// ---------------------------------------------------------------------------
void DLManager::WorkerLoop() {
    while (!m_bShutdown.load()) {
        if (!m_bManifestComplete.load()) {
            std::unique_lock<std::mutex> lock(m_workMutex);
            m_workCv.wait_for(lock, std::chrono::milliseconds(100));
            continue;
        }

        // 1. Claim the next unstarted file.
        uint32_t pickedCrc = 0;
        bool pickedIsDff = false;
        uint32_t pickedGeneration = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            // Adaptive concurrency (rank 3): when consecutive network
            // errors piled up, fewer workers may hold a file at once
            // (5 -> 2 -> 1). "In flight" counts every claimed but
            // unfinished task — URL-waiting and fetching alike, exactly
            // like B's m_downloadingCount. A throttled worker simply
            // falls through to the wait path below (pickedCrc stays 0);
            // the in-flight worker's bounded waits guarantee progress,
            // so this can never deadlock the pool.
            size_t inFlight = 0;
            for (const auto& t : m_tasks) {
                if (t.started && !t.done && !t.failed) ++inFlight;
            }
            if (inFlight < DLMaxConcurrentDownloads(m_consecutiveNetErrors)) {
                for (auto& t : m_tasks) {
                    if (t.done || t.started || t.failed) continue;
                    // Retry backoff (RPC 183 arg 0/5/unknown): do not re-claim
                    // until the backoff tick has passed (wrap-safe compare).
                    if (t.retryNotBeforeTick != 0 &&
                        static_cast<int32_t>(GetCurrentTick() - t.retryNotBeforeTick) < 0) {
                        continue;
                    }
                    t.started = true;
                    // Fresh attempt: drop any stale server answer left over from
                    // a previous attempt. A late RPC 183 may still arrive and set
                    // it again, which the wait loop below will then honour.
                    t.urlError.clear();
                    t.urlErrorAbort = false;
                    pickedCrc = t.crc;
                    pickedIsDff = t.isDff;
                    pickedGeneration = t.generation;
                    break;
                }
            }
        }

        if (pickedCrc == 0) {
            bool anyPending = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                for (const auto& t : m_tasks) {
                    if (!t.done && !t.failed) { anyPending = true; break; }
                }
            }
            // Predicate-ish wait with a bounded backstop (audit B12): no 50 Hz spin.
            std::unique_lock<std::mutex> lock(m_workMutex);
            m_workCv.wait_for(lock, std::chrono::milliseconds(anyPending ? 250 : 500));
            continue;
        }

        // 2-5. Per-package error boundary. NOTHING in here may escape the
        // worker thread as an exception: the build uses -fexceptions, so an
        // uncaught throw (e.g. std::bad_alloc under memory pressure while
        // pulling 325 files) calls std::terminate and the whole app
        // force-closes mid-download. A package that fails — even after
        // DL_MAX_ATTEMPTS — is marked failed/skipped: it NEVER blocks the
        // loop and NEVER kills the app.
        bool fetchOk = false;
        std::string fetchError;
        uint64_t bytes = 0;
        bool serverAborted = false;        // RPC 183 arg 0 woke the URL wait
        bool serverAnsweredNoUrl = false;  // RPC 183 arg 5/unknown woke it
        DLFailureKind fetchKind{DLFailureKind::None}; // typed kind of the fetch attempt (rank 3);
                                                      // None when no fetch ran (arg 5/unknown)
        try {
            // 2. Request the URL from the server (RPC 181/182) via the outbox —
            // but skip the round-trip when a previous attempt already cached it.
            bool needRpc = false;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                for (const auto& t : m_tasks) {
                    if (t.crc != pickedCrc || t.isDff != pickedIsDff) continue;
                    needRpc = t.url.empty();
                    break;
                }
            }
            if (needRpc) {
                RequestFileFromServer(pickedCrc, pickedIsDff);
            }

            // 3. Wait (bounded) for RPC 183 to deliver the URL. The 10 s
            // budget only runs once OUR request was actually sent: with a
            // single in-flight URL slot (rank 4) a worker may wait its turn
            // behind another file, and that queueing time must not burn its
            // attempts. A server answer without a URL (RPC 183 arg 0/5 or an
            // unknown kind) wakes the wait at once via t.urlError.
            std::string url;
            uint32_t expectedSize = 0;
            bool isDff = pickedIsDff;
            uint32_t waitedForUrl = 0;
            uint32_t waitedTotal = 0;  // liveness backstop, see below
            for (;;) {
                if (m_bShutdown.load()) break;
                bool gotUrl = false;
                bool taskFound = false;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    for (auto& t : m_tasks) {
                        if (t.crc != pickedCrc || t.isDff != pickedIsDff) continue;
                        taskFound = true;
                        if (!t.url.empty()) {
                            url = t.url;
                            expectedSize = t.size;
                            isDff = t.isDff;
                            gotUrl = true;
                        } else if (!t.urlError.empty()) {
                            fetchError = t.urlError;
                            serverAborted = t.urlErrorAbort;
                            serverAnsweredNoUrl = true;
                        }
                        break;
                    }
                }
                // The model list was reset (RPC 180) while waiting: the task
                // is gone, so stop waiting — the commit step skips it by
                // generation. Without this the loop could spin forever when
                // the request was never sent (no timeout is running then).
                if (!taskFound) break;
                if (gotUrl || serverAnsweredNoUrl) break;
                bool requestSent = false;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    requestSent = (m_waitingForUrl &&
                                   m_waitingUrlCrc == pickedCrc &&
                                   m_waitingUrlIsDff == pickedIsDff);
                }
                if (requestSent) {
                    waitedForUrl += 25;
                    if (waitedForUrl >= DL_URL_WAIT_MS) break;
                }
                // Backstop: a request queued behind the single slot must not
                // wait forever if the slot ever sticks (e.g. the game thread
                // stops draining the outbox). 60 s is far above any healthy
                // queueing time — one turn resolves in ~RTT or 10 s at most.
                waitedTotal += 25;
                if (waitedTotal >= DL_URL_WAIT_MS * 6) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }

            if (url.empty() && !serverAnsweredNoUrl) {
                // Genuine timeout: free the single URL-request slot if it is
                // still ours, so the next file can be requested.
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_waitingForUrl && m_waitingUrlCrc == pickedCrc &&
                        m_waitingUrlIsDff == pickedIsDff) {
                        m_waitingForUrl = false;
                    }
                }
                fetchError = "no url (RPC 183 timeout)";
                fetchKind = DLFailureKind::TransientNet;
            }

            // Only fetch when a URL actually arrived: a server answer without
            // one (arg 0/5/unknown) goes straight to the commit step below
            // with fetchError already set — never call FetchToFile with an
            // empty URL.
            if (!url.empty()) {
                // 4. Fetch over HTTP(S). The guard keeps m_activeWorkers paired
                // even if FetchToFile throws.
                DLFileTask local;
                local.crc = pickedCrc;
                local.size = expectedSize;
                local.isDff = isDff;
                local.url = url;

                ActiveWorkerGuard activeGuard(m_activeWorkers);
                fetchOk = FetchToFile(local, bytes, fetchError, fetchKind);
                m_totalBytesRx += bytes;
            }
        } catch (const std::exception& e) {
            fetchOk = false;
            fetchError = std::string("c++ exception: ") + e.what();
        } catch (...) {
            fetchOk = false;
            fetchError = "unknown c++ exception";
        }

        // 5. Commit result. Failure (after DL_MAX_ATTEMPTS) marks the task
        // failed = skipped with its reason logged; the worker ALWAYS moves on
        // to the next package.
        std::string skipLog;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto& t : m_tasks) {
                if (t.crc != pickedCrc || t.isDff != pickedIsDff) continue;
                // The model list was reset (RPC 180) while this file was
                // being fetched: the matching task, if any, belongs to the
                // new list, so this stale result must not mark it done or
                // failed. The new list's own worker handles that task.
                if (t.generation != pickedGeneration) continue;
                if (fetchOk) {
                    t.done = true;
                    t.url.clear();
                    t.urlError.clear();
                    t.urlErrorAbort = false;
                    t.retryNotBeforeTick = 0;
                    // Any success clears the throttle streak (rank 3, mirrors B).
                    m_consecutiveNetErrors = 0;
                } else if (serverAborted) {
                    // RPC 183 arg 0 (abort): the server cancelled this file.
                    // Cancel the attempt and leave the task retryable with
                    // backoff — never permanent-fail, and never burn an
                    // attempt for the server's decision.
                    t.started = false;
                    t.url.clear();
                    t.urlError.clear();
                    t.urlErrorAbort = false;
                    t.retryNotBeforeTick = GetCurrentTick() + DL_URL_RETRY_BACKOFF_MS;
                    t.lastError = fetchError;
                } else {
                    // Rank 3: typed failure handling. fetchKind is None when
                    // no fetch ran (RPC 183 arg 5/unknown) — those keep the
                    // batch-1 retry path below; a real kind comes from
                    // FetchToFile or the URL timeout.
                    if (DLIsNetworkThrottleError(fetchKind) && m_consecutiveNetErrors < 16u) {
                        ++m_consecutiveNetErrors;
                    }
                    // Label the class on the surfaced error so a live test
                    // can tell permanent vs retryable apart at a glance.
                    std::string decoratedError = fetchError;
                    if (fetchKind != DLFailureKind::None) {
                        decoratedError += DLIsRetryableFailure(fetchKind)
                            ? " [retryable]" : " [permanent]";
                    }
                    if (fetchKind != DLFailureKind::None &&
                        !DLIsRetryableFailure(fetchKind)) {
                        // Permanent failure (HTTP 4xx, unsafe URL): fail
                        // fast — never burn the remaining attempts on a file
                        // the server will never serve.
                        t.failed = true;
                        t.lastError = decoratedError;
                        t.urlError.clear();
                        t.urlErrorAbort = false;
                        t.retryNotBeforeTick = 0;
                        m_failedModels++;
                        char msg[192];
                        snprintf(msg, sizeof(msg), "Skipped %s (%s)",
                                 t.hexName.c_str(), decoratedError.c_str());
                        skipLog = msg;
                    } else if (++t.attempts >= DL_MAX_ATTEMPTS) {
                        t.failed = true;
                        t.lastError = decoratedError;
                        t.urlError.clear();
                        t.urlErrorAbort = false;
                        t.retryNotBeforeTick = 0;
                        m_failedModels++;
                        char msg[192];
                        snprintf(msg, sizeof(msg), "Skipped %s (%s)",
                                 t.hexName.c_str(), decoratedError.c_str());
                        skipLog = msg;
                    } else {
                        t.started = false;
                        // t.url is never cleared on failure, so a retry keeps it
                        // and skips the RPC round-trip.
                        t.urlError.clear();
                        t.urlErrorAbort = false;
                        // A server answer without a URL (arg 5 / unknown kind)
                        // retries after a backoff instead of hammering the server.
                        if (serverAnsweredNoUrl) {
                            t.retryNotBeforeTick = GetCurrentTick() + DL_URL_RETRY_BACKOFF_MS;
                        } else {
                            // Fetch failure: exponential backoff by the attempt
                            // just burned (rank 3, mirrors B retryBackoffMs).
                            t.retryNotBeforeTick = GetCurrentTick() +
                                DLRetryBackoffMs(static_cast<uint8_t>(t.attempts));
                        }
                        t.lastError = decoratedError;
                    }
                }
                break;
            }
        }
        if (!skipLog.empty()) PushChat(skipLog);

        RecomputeProgress();
    }
}

// ---------------------------------------------------------------------------
// Cached JNI refs for DLHttpClient. Populated once by DLManager_InitJniCache,
// which MUST run on a thread with the app class loader context (JNI_OnLoad).
// Worker threads only read these — never FindClass for app classes there.
// ---------------------------------------------------------------------------
namespace {
jclass    g_dlHttpClientCls = nullptr;  // global ref
jmethodID g_dlHttpClientMid = nullptr; // downloadFile(Ljava/lang/String;Ljava/lang/String;J)I
}

void DLManager_InitJniCache(JNIEnv* env) {
    if (!env || g_dlHttpClientCls) return;  // already cached
    jclass local = env->FindClass("com/sampmobile/xyvern/game/DLHttpClient");
    if (!local) {
        if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
        return;
    }
    g_dlHttpClientCls = static_cast<jclass>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
    if (!g_dlHttpClientCls) return;
    g_dlHttpClientMid = env->GetStaticMethodID(g_dlHttpClientCls, "downloadFile",
        "(Ljava/lang/String;Ljava/lang/String;J)I");
    if (!g_dlHttpClientMid && env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
}

// ---------------------------------------------------------------------------
// JNI HTTPS download: delegates https:// URLs to Android's HttpURLConnection
// via com.sampmobile.xyvern.game.DLHttpClient. The JVM's TLS stack (system
// trust store, full cert validation) is used — cert validation is NEVER
// disabled. Worker threads attach/detach around the call.
//
// NOTE: the jclass/jmethodID are cached as global refs by DLManager_InitJniCache
// (called from JNI_OnLoad). FindClass must NOT be called here: worker threads
// attached via AttachCurrentThread have no app class loader context, so
// FindClass returns NULL with a pending exception, and DetachCurrentThread
// with a pending exception aborts the VM — that was the download crash.
// Returns true and leaves a complete file at destPath on success.
// ---------------------------------------------------------------------------
// outCode reports the raw DLHttpClient result (0 ok, -1 generic I/O,
// -100 size cap, -(http status) for non-2xx) so the caller can classify
// the failure without parsing the error string (rank 3).
static bool FetchViaJniHttps(const std::string& url, const std::string& destPath,
                             uint64_t maxBytes, std::string& outError, int& outCode) {
    outCode = -1;
    if (!javaVM) {
        outError = "jni: no JVM";
        return false;
    }
    if (!g_dlHttpClientCls || !g_dlHttpClientMid) {
        outError = "jni: DLHttpClient refs not cached (JNI_OnLoad init missing)";
        return false;
    }

    JNIEnv* env = nullptr;
    bool attached = false;
    if (javaVM->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (javaVM->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) {
            outError = "jni: attach failed";
            return false;
        }
        attached = true;
    }

    bool ok = false;
    jstring jUrl = env->NewStringUTF(url.c_str());
    jstring jPath = env->NewStringUTF(destPath.c_str());
    if (!jUrl || !jPath) {
        if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
        outError = "jni: NewStringUTF failed";
    } else {
        jint result = env->CallStaticIntMethod(g_dlHttpClientCls, g_dlHttpClientMid,
                                               jUrl, jPath,
                                               static_cast<jlong>(maxBytes));
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
            outError = "jni: exception in downloadFile";
        } else if (result == 0) {
            ok = true;
            outCode = 0;
        } else {
            outCode = static_cast<int>(result);
            char e[64];
            snprintf(e, sizeof(e), "jni: download failed (%d)", static_cast<int>(result));
            outError = e;
        }
    }
    if (jUrl) env->DeleteLocalRef(jUrl);
    if (jPath) env->DeleteLocalRef(jPath);

    if (attached) {
        // DetachCurrentThread with a pending exception aborts the VM —
        // make sure the slate is clean before detaching.
        if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
        javaVM->DetachCurrentThread();
    }
    return ok;
}

// ---------------------------------------------------------------------------
// Chunked transfer-encoding decoder (rank 6, RFC 9112 §7.1). The native
// HTTP client used to reject chunked responses outright, which broke every
// file served by nginx/Cloudflare or open.mp's built-in server in chunked
// mode. The decoder is a small push state machine: recv() buffers are fed
// in, decoded body bytes are written straight to the temp file, and the
// hardCap of the outer loop still applies to DECODED bytes. Chunk-size
// lines and trailers may straddle recv() boundaries, so all unconsumed
// input is kept in m_pending until a full line / chunk is available.
// Trailers are consumed and ignored.
// ---------------------------------------------------------------------------
struct DLChunkedDecoder {
    enum State : uint8_t { kSizeLine, kData, kDataCrlf, kTrailer, kDone };

    State       state{kSizeLine};
    uint64_t    chunkRemaining{0};
    std::string pending;   // raw bytes not yet consumed

    bool isDone() const { return state == kDone; }

    // Feed raw bytes; writes decoded body to outFp and counts DECODED bytes
    // in totalWritten (hardCap enforced here). False + outError on protocol
    // error. True when all input was consumed or more input is needed.
    // outKind is only overridden for "size cap" (SizeMismatch); every other
    // decoder failure keeps the caller's default (TransientNet).
    bool feed(const char* data, size_t len, FILE* outFp, uint64_t& totalWritten,
              uint64_t hardCap, std::string& outError, DLFailureKind& outKind) {
        if (len > 0) pending.append(data, len);
        for (;;) {
            if (state == kSizeLine || state == kTrailer) {
                size_t crlf = pending.find("\r\n");
                if (crlf == std::string::npos) {
                    // A line longer than the whole header cap cannot be a
                    // legal chunk-size/trailer line — fail instead of
                    // buffering unboundedly.
                    if (pending.size() > DL_MAX_HTTP_HEADER) {
                        outError = "chunked: line too long";
                        return false;
                    }
                    return true; // need more data
                }
                std::string line = pending.substr(0, crlf);
                pending.erase(0, crlf + 2);
                if (state == kTrailer) {
                    if (line.empty()) { state = kDone; return true; }
                    continue; // trailer header: ignored, read the next line
                }
                // Chunk-size line: hex size, optional extensions after ';'.
                size_t semi = line.find(';');
                std::string sizePart = (semi == std::string::npos)
                    ? line : line.substr(0, semi);
                // Tolerate trailing whitespace ("1a ").
                while (!sizePart.empty() &&
                       (sizePart.back() == ' ' || sizePart.back() == '\t')) {
                    sizePart.pop_back();
                }
                if (sizePart.empty()) { outError = "chunked: bad size"; return false; }
                uint64_t size = 0;
                for (char ch : sizePart) {
                    int v;
                    if (ch >= '0' && ch <= '9') v = ch - '0';
                    else if (ch >= 'a' && ch <= 'f') v = ch - 'a' + 10;
                    else if (ch >= 'A' && ch <= 'F') v = ch - 'A' + 10;
                    else { outError = "chunked: bad size"; return false; }
                    // Reject absurd sizes instead of wrapping uint64_t.
                    if (size > (UINT64_MAX - 15u) / 16u) {
                        outError = "chunked: bad size";
                        return false;
                    }
                    size = size * 16u + static_cast<uint64_t>(v);
                }
                chunkRemaining = size;
                state = (size == 0) ? kTrailer : kData;
                continue;
            }
            if (state == kData) {
                if (pending.empty()) return true; // need more data
                size_t take = static_cast<size_t>(
                    std::min<uint64_t>(pending.size(), chunkRemaining));
                if (fwrite(pending.data(), 1, take, outFp) != take) {
                    outError = "disk write";
                    return false;
                }
                totalWritten += take;
                if (totalWritten > hardCap) {
                    outError = "size cap";
                    outKind = DLFailureKind::SizeMismatch;
                    return false;
                }
                pending.erase(0, take);
                chunkRemaining -= take;
                if (chunkRemaining == 0) state = kDataCrlf;
                continue;
            }
            if (state == kDataCrlf) {
                if (pending.size() < 2) return true; // CRLF split across recv()
                if (pending[0] != '\r' || pending[1] != '\n') {
                    outError = "chunked: bad chunk ending";
                    return false;
                }
                pending.erase(0, 2);
                state = kSizeLine;
                continue;
            }
            return true; // kDone: ignore any further bytes
        }
    }
};

// Classify a DLHttpClient result code (rank 3): 0 ok, -1 generic I/O,
// -100 size cap, -(http status) for non-2xx.
static DLFailureKind DLClassifyJniCode(int code) noexcept {
    if (code == -100) return DLFailureKind::SizeMismatch;
    if (code < 0) {
        const int status = -code;
        if (status == 408 || status == 429 || status >= 500) {
            return DLFailureKind::HttpServerError;
        }
        if (status >= 400) return DLFailureKind::HttpClientError;
    }
    return DLFailureKind::TransientNet;
}

// ---------------------------------------------------------------------------
// HTTP GET hardening: full request write, header cap, redirect following,
// 2xx-only, chunked decoding (rank 6), stall-based timeout, size cap,
// fsync-then-atomic-rename. Plain-HTTP only: https:// URLs are delegated to
// Android's HttpURLConnection via JNI (FetchViaJniHttps) at the top of
// FetchToFile, which uses the system TLS stack with full cert validation.
// ---------------------------------------------------------------------------
bool DLManager::FetchToFile(const DLFileTask& task, uint64_t& outBytes, std::string& outError,
                            DLFailureKind& outKind) {
    outBytes = 0;
    // Default kind: most failures are transient network errors. The
    // permanent / content kinds below override at their own sites.
    outKind = DLFailureKind::TransientNet;

    // NAT/WSL fallback (rank 5): a server that hands out loopback or
    // private-IP URLs gets them rewritten to the IP we are connected to.
    // Applies to the direct URL and, below, to redirect targets as well.
    const std::string url = RewriteDownloadUrl(task.url);

    ParsedUrl pu;
    if (!ParseHttpUrl(url, pu)) {
        outError = "bad url";
        outKind = DLFailureKind::UnsafeUrl;
        return false;
    }

    const std::string finalPath = GetModelPath(task.crc, task.isDff);
    const uint64_t hardCap = (task.size > 0)
        ? (static_cast<uint64_t>(task.size) + (static_cast<uint64_t>(task.size) / 2) + 65536ull)
        : (64ull * 1024ull * 1024ull); // 64 MiB ceiling when the server gave no size

    // HTTPS: the native raw-socket client cannot speak TLS, so delegate to
    // Android's HttpURLConnection via JNI (system trust store, full cert
    // validation). The downloaded temp file goes through the same CRC32 /
    // size validation and atomic rename as the plain-HTTP path below.
    if (pu.isHttps) {
        char tempPath[600];
        snprintf(tempPath, sizeof(tempPath), "%s%08X.%d.temp",
                 GetCachePath().c_str(), task.crc, static_cast<int>(getpid()));

        int jniCode = -1;
        if (!FetchViaJniHttps(url, tempPath, hardCap, outError, jniCode)) {
            unlink(tempPath);
            outKind = DLClassifyJniCode(jniCode);
            return false;
        }
        if (CalculateFileCRC32(tempPath) != task.crc) {
            unlink(tempPath);
            outError = "crc mismatch";
            outKind = DLFailureKind::CrcMismatch;
            return false;
        }
        if (task.size > 0) {
            struct stat st;
            if (stat(tempPath, &st) == 0 &&
                static_cast<uint32_t>(st.st_size) != task.size) {
                unlink(tempPath);
                outError = "size mismatch";
                outKind = DLFailureKind::SizeMismatch;
                return false;
            }
        }
        // Durability before the atomic rename.
        {
            FILE* fp = fopen(tempPath, "rb");
            if (fp) { int fd = fileno(fp); if (fd >= 0) fsync(fd); fclose(fp); }
        }
        if (rename(tempPath, finalPath.c_str()) != 0) {
            unlink(tempPath);
            outError = "rename";
            return false;
        }
        struct stat st;
        outBytes = (stat(finalPath.c_str(), &st) == 0)
            ? static_cast<uint64_t>(st.st_size) : 0ull;
        return true;
    }

    std::string host = pu.host;
    int         port = pu.port;
    std::string path = pu.path;

    bool ok = false;
    uint64_t totalWritten = 0;

    for (size_t redirect = 0; redirect <= DL_MAX_REDIRECTS && !ok; ++redirect) {
        struct addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        char portStr[16];
        snprintf(portStr, sizeof(portStr), "%d", port);

        if (getaddrinfo(host.c_str(), portStr, &hints, &res) != 0 || !res) {
            outError = "dns: " + host;
            return false;
        }

        int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (sock < 0) { freeaddrinfo(res); outError = "socket"; return false; }

        int one = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        // Non-blocking connect with an explicit deadline (audit B11): shutdown and
        // Reset stay responsive instead of blocking the join on connect().
        int flags = fcntl(sock, F_GETFL, 0);
        fcntl(sock, F_SETFL, flags | O_NONBLOCK);
        int rc = connect(sock, res->ai_addr, res->ai_addrlen);
        if (rc < 0 && errno != EINPROGRESS) {
            close(sock); freeaddrinfo(res);
            outError = "connect";
            return false;
        }
        freeaddrinfo(res);

        if (rc < 0) {
            struct pollfd pfd{ sock, POLLOUT, 0 };
            int pr = poll(&pfd, 1, static_cast<int>(DL_CONNECT_TIMEOUT_MS));
            if (pr <= 0 || !(pfd.revents & POLLOUT)) {
                close(sock); outError = "connect timeout"; return false;
            }
            int soErr = 0; socklen_t slen = sizeof(soErr);
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &slen) != 0 || soErr != 0) {
                close(sock); outError = "connect refused"; return false;
            }
        }
        fcntl(sock, F_SETFL, flags);

        char req[1200];
        int reqLen = snprintf(req, sizeof(req),
            "GET %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "User-Agent: SAMP/0.3\r\n"
            "Accept: */*\r\n"
            "Connection: close\r\n\r\n",
            path.c_str(), host.c_str());

        // Full request write (audit B8): loop until the whole request is sent.
        // MSG_NOSIGNAL: a RST from the server must surface as EPIPE (handled
        // below), never as a SIGPIPE that terminates the whole app.
        size_t sent = 0;
        bool sendOk = true;
        while (sent < static_cast<size_t>(reqLen)) {
            ssize_t n = send(sock, req + sent, reqLen - sent, MSG_NOSIGNAL);
            if (n <= 0) { if (errno == EINTR) continue; sendOk = false; break; }
            sent += static_cast<size_t>(n);
        }
        if (!sendOk) { close(sock); outError = "send"; return false; }

        // Unique temp path per pid (audit B9).
        char tempPath[600];
        snprintf(tempPath, sizeof(tempPath), "%s%08X.%d.temp",
                 GetCachePath().c_str(), task.crc, static_cast<int>(getpid()));

        FILE* outFp = fopen(tempPath, "wb");
        if (!outFp) { close(sock); outError = "open temp"; return false; }

        std::string headerBuf;
        bool inBody = false;
        bool httpOk = false;
        int  statusCode = 0;
        std::string redirectTo;
        bool fatal = false;
        // Chunked decoding state (rank 6): set once the headers arrive.
        bool isChunked = false;
        DLChunkedDecoder chunked;
        uint32_t lastProgress = GetCurrentTick();

        char buf[16384];
        for (;;) {
            if (m_bShutdown.load()) { fatal = true; outError = "shutdown"; break; }

            struct pollfd pfd{ sock, POLLIN, 0 };
            int pr = poll(&pfd, 1, 500);   // 500 ms slices keep shutdown responsive
            if (pr < 0) {
                if (errno == EINTR) continue;
                outError = "poll"; fatal = true; break;
            }
            if (pr == 0) {
                // Stall-based timeout (audit B7): only abort if NO bytes for a while.
                if (GetCurrentTick() - lastProgress > DL_HTTP_STALL_MS) {
                    outError = "stalled"; fatal = true; break;
                }
                continue;
            }

            ssize_t n = recv(sock, buf, sizeof(buf), 0);
            if (n == 0) break;            // clean EOF
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                outError = "recv"; fatal = true; break;
            }
            lastProgress = GetCurrentTick();

            if (!inBody) {
                if (headerBuf.size() + static_cast<size_t>(n) > DL_MAX_HTTP_HEADER) {
                    outError = "header too large"; fatal = true; break; // audit B4
                }
                headerBuf.append(buf, static_cast<size_t>(n));
                size_t headerEnd = headerBuf.find("\r\n\r\n");
                if (headerEnd == std::string::npos) continue;

                size_t sp = headerBuf.find(' ');
                if (sp != std::string::npos) statusCode = atoi(headerBuf.c_str() + sp + 1);

                // Lowercased headers only (never body bytes): the header
                // section ends at headerEnd, and a body could contain a
                // "transfer-encoding:" / "location:" lookalike.
                std::string lower = headerBuf.substr(0, headerEnd);
                std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);

                // Redirects (audit B6): follow Location, or fail with a reason.
                if (statusCode >= 300 && statusCode < 400) {
                    size_t lp = lower.find("\nlocation:");
                    if (lp != std::string::npos) {
                        size_t vs = lp + strlen("\nlocation:");
                        while (vs < headerBuf.size() && (headerBuf[vs] == ' ' || headerBuf[vs] == '\t')) vs++;
                        size_t ve = headerBuf.find("\r\n", vs);
                        if (ve != std::string::npos) redirectTo = headerBuf.substr(vs, ve - vs);
                    }
                    if (redirectTo.empty()) {
                        outError = "redirect without location";
                        outKind = DLFailureKind::UnsafeUrl;
                    }
                    break;
                }

                if (statusCode < 200 || statusCode >= 300) {
                    char e[64];
                    snprintf(e, sizeof(e), "http %d", statusCode);
                    outError = e; fatal = true;
                    // Rank 3: 5xx/408/429 are retryable, other 4xx permanent.
                    if (statusCode == 408 || statusCode == 429 || statusCode >= 500) {
                        outKind = DLFailureKind::HttpServerError;
                    } else if (statusCode >= 400) {
                        outKind = DLFailureKind::HttpClientError;
                    }
                    break;
                }
                httpOk = true;

                // Transfer-Encoding (rank 6): a "chunked" token means the
                // body goes through DLChunkedDecoder instead of being
                // written raw. The value is tokenised (comma/space
                // separated) so "gzip, chunked" and "chunked" both match,
                // unlike the old substring check. Any other encoding keeps
                // the old raw passthrough (the CRC check catches garbage).
                {
                    size_t te = lower.find("transfer-encoding:");
                    if (te != std::string::npos) {
                        size_t vs = te + strlen("transfer-encoding:");
                        size_t ve = lower.find("\r\n", vs);
                        std::string teVal = lower.substr(
                            vs, (ve == std::string::npos) ? std::string::npos : ve - vs);
                        size_t pos = 0;
                        while (pos < teVal.size()) {
                            size_t tokEnd = teVal.find_first_of(", \t", pos);
                            std::string tok = teVal.substr(
                                pos, (tokEnd == std::string::npos) ? std::string::npos : tokEnd - pos);
                            if (tok == "chunked") { isChunked = true; break; }
                            if (tokEnd == std::string::npos) break;
                            pos = tokEnd + 1;
                        }
                    }
                }

                inBody = true;
                const char* bodyStart = headerBuf.data() + headerEnd + 4;
                size_t bodyLen = headerBuf.size() - (headerEnd + 4);
                if (bodyLen > 0) {
                    if (isChunked) {
                        if (!chunked.feed(bodyStart, bodyLen, outFp, totalWritten,
                                          hardCap, outError, outKind)) {
                            fatal = true; break;
                        }
                        // The whole chunked body may already be in this
                        // recv buffer: stop here instead of waiting for EOF
                        // (which the stall timer would otherwise punish).
                        if (chunked.isDone()) break;
                    } else {
                        if (fwrite(bodyStart, 1, bodyLen, outFp) != bodyLen) {
                            outError = "disk write"; fatal = true; break;
                        }
                        totalWritten += bodyLen;
                        if (totalWritten > hardCap) { outError = "size cap"; outKind = DLFailureKind::SizeMismatch; fatal = true; break; } // B3
                    }
                }
            } else {
                if (isChunked) {
                    if (!chunked.feed(buf, static_cast<size_t>(n), outFp, totalWritten,
                                      hardCap, outError, outKind)) {
                        fatal = true; break;
                    }
                    if (chunked.isDone()) break;
                } else {
                    if (fwrite(buf, 1, static_cast<size_t>(n), outFp) != static_cast<size_t>(n)) {
                        outError = "disk write"; fatal = true; break;
                    }
                    totalWritten += static_cast<uint64_t>(n);
                    if (totalWritten > hardCap) { outError = "size cap"; outKind = DLFailureKind::SizeMismatch; fatal = true; break; }
                }
            }
        }

        // Chunked truncation (rank 6): EOF before the terminal 0-length
        // chunk means the body is incomplete — fail here instead of letting
        // the CRC check below misreport it as corruption.
        if (!fatal && isChunked && !chunked.isDone()) {
            outError = "chunked: truncated";
            outKind = DLFailureKind::SizeMismatch;
            fatal = true;
        }

        // Durability before the atomic rename (audit B10).
        if (outFp) {
            fflush(outFp);
            int fd = fileno(outFp);
            if (fd >= 0) fsync(fd);
            fclose(outFp);
        }
        close(sock);

        if (fatal) { unlink(tempPath); return false; }

        if (httpOk && inBody) {
            // Content-addressed cache: the file name IS its CRC32, so verify it.
            if (CalculateFileCRC32(tempPath) != task.crc) {
                unlink(tempPath);
                outError = "crc mismatch";
                outKind = DLFailureKind::CrcMismatch;
                return false;
            }
            if (task.size > 0) {
                struct stat st;
                if (stat(tempPath, &st) == 0 &&
                    static_cast<uint32_t>(st.st_size) != task.size) {
                    unlink(tempPath);
                    outError = "size mismatch";
                    outKind = DLFailureKind::SizeMismatch;
                    return false;
                }
            }
            if (rename(tempPath, finalPath.c_str()) != 0) {
                unlink(tempPath);
                outError = "rename";
                return false;
            }
            outBytes = totalWritten;
            ok = true;
            break;
        }

        unlink(tempPath);

        if (!redirectTo.empty()) {
            // Same host rewrite as the direct URL (rank 5).
            const std::string rewrittenRedirect = RewriteDownloadUrl(redirectTo);
            ParsedUrl np;
            if (!ParseHttpUrl(rewrittenRedirect, np)) {
                outError = "redirect target unsupported";
                outKind = DLFailureKind::UnsafeUrl;
                return false;
            }
            if (np.isHttps) {
                // Redirect target is HTTPS: delegate the remainder to the JNI
                // downloader (same validation path as a direct HTTPS URL).
                DLFileTask httpsTask = task;
                httpsTask.url = rewrittenRedirect;
                return FetchToFile(httpsTask, outBytes, outError, outKind);
            }
            host = np.host; port = np.port; path = np.path;
            totalWritten = 0;
            continue;
        }
        return false;
    }

    return ok;
}

// ---------------------------------------------------------------------------
// Game-thread side
// ---------------------------------------------------------------------------
void DLManager::RequestFileFromServer(uint32_t crc, bool isDff) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_rpcOutbox.emplace_back(crc, isDff);
}

void DLManager::ProcessRpcOutbox() {
    RakClientInterface* client;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        client = m_pRakClient;   // may have been nulled by Reset (audit C2)
    }
    if (!client) return;

    // Single URL-request slot: the server keeps one requested-file slot per
    // player, so only one RPC 181/182 may be outstanding at a time. Further
    // requests stay queued until the matching RPC 183 arrives (cleared in
    // OnModelFile) or the waiting worker times out (cleared in WorkerLoop).
    // The 5 download workers are untouched — only the URL-request step is
    // serialised; HTTP fetching itself stays parallel.
    std::pair<uint32_t, bool> item{0, false};
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_waitingForUrl) return;
        if (m_rpcOutbox.empty()) return;
        item = m_rpcOutbox.front();
        m_rpcOutbox.pop_front();
        m_waitingForUrl = true;
        m_waitingUrlCrc = item.first;
        m_waitingUrlIsDff = item.second;
    }

    RakNet::BitStream bs;
    bs.Write(item.first);
    int rpcId = item.second ? RPC_RequestDff : RPC_RequestTxd;
    client->RPC(&rpcId, &bs, HIGH_PRIORITY, RELIABLE_ORDERED, 0, false,
                UNASSIGNED_NETWORK_ID, nullptr);
}

void DLManager::ProcessTick() {
    if (!m_bInitialized.load()) return;

    FlushChatQueue();
    ProcessRpcOutbox();

    const uint32_t now = GetCurrentTick();

    if (m_bSawAnyModel && !m_bManifestComplete.load()) {
        if ((m_totalModels.load() > 0 && m_models.size() >= static_cast<size_t>(m_totalModels.load())) ||
            (m_lastModelRequestTick > 0 && now - m_lastModelRequestTick > 1500)) {
            m_bManifestComplete = true;
            m_workCv.notify_all();
        }
    }

    // Speed meter (KB/s), one sample per second.
    if (m_lastSpeedSampleTick == 0) {
        m_lastSpeedSampleTick = now;
        m_lastSpeedSampleBytes = m_totalBytesRx.load();
    } else if (now - m_lastSpeedSampleTick >= 1000) {
        uint64_t cur = m_totalBytesRx.load();
        m_speedKBps = static_cast<float>(cur - m_lastSpeedSampleBytes) / 1024.0f;
        m_lastSpeedSampleTick = now;
        m_lastSpeedSampleBytes = cur;
    }

    // Tell the player, once per connection, if a server never offered models.
    // Per-instance + reset on reconnect (audit D5) instead of a process-global.
    if (!m_bReportedNoManifest && !m_bSawAnyModel &&
        m_connectTime > 0 && (now - m_connectTime > 9000) && m_totalModels.load() == 0) {
        m_bReportedNoManifest = true;
        PushChat("This server has no custom models. Joining...");
    }

    if (m_bDownloadFinished.load()) return;

    size_t queued = 0, active = 0, done = 0, failed = 0;
    GetProgressStats(queued, active, done, failed);

    const bool allSettled = (queued == 0 && active == 0);
    const bool haveManifest = (m_totalModels.load() > 0);

    if (haveManifest && allSettled && !m_bFinishRequested.load()) {
        // Every task settled: downloaded or skipped-after-failures. A failed
        // package NEVER holds the player on the download screen — it is
        // skipped (the game falls back to base models) and /dlr stays
        // available for a manual retry pass.
        m_bFinishRequested = true;
        m_finishTime = now;
        m_bDownloadFinished = true;
        if (failed > 0) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "Model download finished: %zu ok, %zu skipped (use /dlr to retry)",
                     done, failed);
            PushChat(msg);
        }
        // Register downloaded models with the game engine BEFORE telling the
        // server we're ready. Must run on the game thread (ProcessTick is
        // called from CNetGame::Process).
        RegisterCustomModels();
        SendFinishDownload();
    } else if (!haveManifest && !m_bSawAnyModel &&
               (now - m_connectTime > 6000) && !m_bFinishRequested.load()) {
        // No manifest at all: do not hold the player in class selection. Gated on
        // "no RPC 179 ever" so a slow manifest cannot race us (audit A6).
        m_bFinishRequested = true;
        m_finishTime = now;
        m_bDownloadFinished = true;
        SendFinishDownload();
    }
}

void DLManager::GetProgressStats(size_t& queued, size_t& active, size_t& done, size_t& failed) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    queued = active = done = failed = 0;
    for (const auto& t : m_tasks) {
        if (t.done) { ++done; continue; }
        if (t.failed) { ++failed; continue; }
        if (t.started) { ++active; continue; }   // claimed: awaiting URL or fetching
        ++queued;
    }
}

void DLManager::GetModelProgressStats(size_t& completedModels, size_t& totalModels, size_t& skippedFiles) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    totalModels = m_totalModels.load() > 0 ? static_cast<size_t>(m_totalModels.load()) : m_models.size();
    completedModels = 0;
    skippedFiles = 0;

    for (const auto& t : m_tasks) {
        if (t.failed) {
            ++skippedFiles;
        }
    }

    for (const auto& m : m_models) {
        bool dffReady = m.dffCached;
        bool txdReady = m.txdCached;
        if (!dffReady || !txdReady) {
            for (const auto& t : m_tasks) {
                if (!dffReady && t.crc == m.dffChecksum && t.isDff && (t.done || t.failed)) {
                    dffReady = true;
                }
                if (!txdReady && t.crc == m.txdChecksum && !t.isDff && (t.done || t.failed)) {
                    txdReady = true;
                }
            }
        }
        if (dffReady && txdReady) {
            ++completedModels;
        }
    }
}

void DLManager::RecomputeProgress() {
    size_t completed = 0, total = 0, skipped = 0;
    GetModelProgressStats(completed, total, skipped);
    m_downloadedModels = static_cast<int>(completed);
}

void DLManager::RequestRetryFailed() {
    int rearmed = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& t : m_tasks) {
            if (!t.failed) continue;
            t.failed = false;
            t.started = false;
            t.attempts = 0;
            t.urlError.clear();
            t.urlErrorAbort = false;
            t.retryNotBeforeTick = 0;
            t.lastError.clear();
            ++rearmed;
        }
        if (rearmed > 0) {
            m_failedModels = 0;
            m_bFinishRequested = false;
            m_bFinishSent = false;
            m_bDownloadFinished = false;
            m_finishTime = 0;
            // A user-initiated retry implies conditions may have changed:
            // lift the adaptive throttle so the retry pass runs at full
            // concurrency again (rank 3).
            m_consecutiveNetErrors = 0;
        }
    }
    if (rearmed > 0) {
        m_workCv.notify_all();
        PushChat("Retrying failed model downloads...");
    }
}

void DLManager::SendFinishDownload() {
    RakClientInterface* client;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        client = m_pRakClient;
        m_bFinishSent = true;
    }
    if (!client) return;
    RakNet::BitStream bs;
    bs.Write(true);
    client->RPC(&RPC_FinishDownload, &bs, HIGH_PRIORITY, RELIABLE_ORDERED, 0, false,
                UNASSIGNED_NETWORK_ID, nullptr);
}

void DLManager::ToggleOverlay() {
    m_bForceShowOverlay = !m_bForceShowOverlay;
}

// ---------------------------------------------------------------------------
// UI - a quiet HUD line, not a panel. Drawn on the same draw list the FPS label
// uses (classic ImGui windows fight the game for frame ordering).
//
// House style (kept from the minimal-UI pass): bottom-left, one short lowercase
// sentence, the stock outlined HUD font, a hairline progress bar, no card, no
// border, no brand colour, no counters the player cannot act on.
//
// Hardening: sizes measured via calculateTextSize (not a 0.58 guess), laid out
// bottom-left against the real screen size, and failures are actionable.
// ---------------------------------------------------------------------------
void DLManager::RenderImGui() {
    if (!m_bInitialized.load()) return;
    if (!pUI) return;

    ImGuiRenderer* r = pUI->renderer();
    if (!r) return;

    size_t queued = 0, active = 0, done = 0, failed = 0;
    GetProgressStats(queued, active, done, failed);

    size_t completedModels = 0, totalModels = 0, skippedFiles = 0;
    GetModelProgressStats(completedModels, totalModels, skippedFiles);

    const int      total    = static_cast<int>(totalModels);
    const bool     finished = m_bDownloadFinished.load();
    const uint32_t now      = GetCurrentTick();

    const bool waiting  = (total == 0) && !finished && (now - m_connectTime) < 6000;
    const bool showDone = (m_finishTime > 0) && (now - m_finishTime) < 4000;
    const bool busy     = !finished && (active > 0 || queued > 0 || (total > 0 && completedModels < totalModels));

    // Visible while there is real work, while the manifest is still expected,
    // or for a beat after finishing. The /dl command pins it open.
    if (!m_bForceShowOverlay && !busy && !waiting && !(finished && showDone)) return;

    // ---- Compose the one line the player needs.
    char label[96];
    bool showBar = false;
    float fraction = 0.0f;

    if (failed > 0 && !busy && !finished) {
        snprintf(label, sizeof(label), "Model download: %zu failed (/dlr to retry)", failed);
    } else if (finished) {
        if (skippedFiles > 0) {
            snprintf(label, sizeof(label), "Models ready (%zu skipped)", skippedFiles);
        } else {
            snprintf(label, sizeof(label), "Models ready");
        }
        fraction = 1.0f;
        showBar = total > 0;
    } else if (total > 0) {
        fraction = std::clamp(static_cast<float>(completedModels) / static_cast<float>(total), 0.0f, 1.0f);
        if (skippedFiles > 0) {
            snprintf(label, sizeof(label), "Downloading models %zu/%d (%zu skipped)",
                     completedModels, total, skippedFiles);
        } else {
            snprintf(label, sizeof(label), "Downloading models %zu/%d", completedModels, total);
        }
        showBar = true;
    } else {
        snprintf(label, sizeof(label), "Downloading models");
    }

    // ---- Layout: bottom-left, measured, scaled by screen size.
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    const float  fs     = std::max(UISettings::fontSize() * 0.85f, 11.0f);
    const float  margin = std::max(screen.y * 0.03f, 16.0f);
    const float  barH   = std::max(fs * 0.14f, 3.0f);
    const float  gap    = fs * 0.35f;

    const ImVec2 labelSize = r->calculateTextSize(label, fs);
    const float  barW      = std::min(std::max(screen.x * 0.28f, labelSize.x), fs * 22.0f);
    const float  totalH    = labelSize.y + (showBar ? gap + barH : 0.0f);

    const float x = margin;
    const float y = screen.y - margin - totalH;

    // Stock HUD colours: white pair with the black outline, flat grey bar.
    const ImColor kText (245, 245, 245, 255);
    const ImColor kTrack(0, 0, 0, 110);
    const ImColor kFill (235, 235, 235, 235);

    r->drawText(ImVec2(x, y), kText, label, true, fs);

    if (showBar) {
        const float by0 = y + labelSize.y + gap;
        r->drawRect(ImVec2(x, by0), ImVec2(x + barW, by0 + barH), kTrack, true);
        if (fraction > 0.0f) {
            r->drawRect(ImVec2(x, by0), ImVec2(x + barW * fraction, by0 + barH), kFill, true);
        }
    }
}
