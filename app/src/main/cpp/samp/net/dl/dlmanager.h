#pragma once

#include <cstdint>
#include <string>
#include <jni.h>
#include <vector>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <chrono>
#include "../../vendor/raknet/PacketPriority.h"
#include "../../vendor/raknet/BitStream.h"
#include "../../vendor/raknet/RakClientInterface.h"
#include "../../vendor/raknet/NetworkTypes.h"

// Model types in SA-MP 0.3.DL wire format
enum class DLModelType : uint8_t {
    Skin = 1,
    Object = 2
};

// Number of parallel HTTP workers, matching SA-MP PC's artwork downloader pool.
#define DL_MAX_CONCURRENT 5

// ---- Protocol / limit constants (named so the wire format lives in one place) --
static const size_t DL_RPC179_WIRE_BYTES   = 39u;   // fixed ModelRequest payload
static const size_t DL_RPC183_MIN_BYTES    = 7u;    // arg+type+crc+urlLen(1)+>=0
static const size_t DL_MAX_URL_BYTES       = 511u;  // dynstr8 is <=255 but be safe
static const size_t DL_MAX_HTTP_HEADER     = 8192u; // cap on response header buffer
static const size_t DL_MAX_REDIRECTS       = 3;
static const uint32_t DL_HTTP_STALL_MS     = 15000; // no bytes for this long => fail
static const uint32_t DL_CONNECT_TIMEOUT_MS= 8000;
static const uint32_t DL_URL_WAIT_MS       = 10000; // wait for RPC 183 after request
static const uint32_t DL_URL_RETRY_BACKOFF_MS = 2000; // re-claim delay after RPC 183 arg 0/5/unknown
static const int      DL_MAX_ATTEMPTS      = 4;

// ---- Failure taxonomy (rank 3, mirrors samp-mobile ArtworkCore
// DownloadFailureKind / isRetryableFailure) ---------------------------------
// Typed contract shared by FetchToFile and WorkerLoop: the commit step
// decides retry vs fail-fast from the KIND, never from the error string.
// Retryable: TransientNet, HttpServerError, SizeMismatch, CrcMismatch.
// Permanent (fail fast, never burn attempts): HttpClientError, UnsafeUrl.
// InvalidFormat / BudgetExceeded / Unsupported / Cancelled exist for
// contract completeness (B's full enum); the fetch path does not produce
// them today — format validation lives in RegisterCustomModels.
enum class DLFailureKind : uint8_t {
    None = 0,
    TransientNet = 1,    // socket/DNS/timeout/IO reset (retryable)
    HttpServerError = 2, // HTTP 5xx, 408, 429 (retryable)
    HttpClientError = 3, // HTTP 400/401/403/404/410 etc. (permanent)
    UnsafeUrl = 4,       // bad URL / redirect policy violation (permanent)
    SizeMismatch = 5,    // truncated / mismatched byte length (retryable)
    CrcMismatch = 6,     // corrupted transfer / CRC32 mismatch (retryable)
    InvalidFormat = 7,   // DFF/TXD structural validation failed (permanent)
    Cancelled = 8,       // superseded by a newer session generation (ignored)
    BudgetExceeded = 9,  // decoded memory cap exceeded (permanent)
    Unsupported = 10,    // unsupported protocol mode (permanent)
};

constexpr bool DLIsRetryableFailure(DLFailureKind kind) noexcept {
    return kind == DLFailureKind::TransientNet
        || kind == DLFailureKind::HttpServerError
        || kind == DLFailureKind::SizeMismatch
        || kind == DLFailureKind::CrcMismatch;
}

// Network-throttle errors: the ones that shrink the adaptive concurrency
// limit (mirrors B's isNetworkThrottleError).
constexpr bool DLIsNetworkThrottleError(DLFailureKind kind) noexcept {
    return kind == DLFailureKind::TransientNet
        || kind == DLFailureKind::HttpServerError;
}

// Exponential backoff per attempt just burned (mirrors B retryBackoffMs):
// 1st -> 1.5 s, 2nd -> 3 s, 3rd -> 6 s, 4th -> 12 s, 5th+ -> 20 s.
constexpr uint32_t DLRetryBackoffMs(uint8_t retryCount) noexcept {
    switch (retryCount) {
        case 1:  return 1500u;
        case 2:  return 3000u;
        case 3:  return 6000u;
        case 4:  return 12000u;
        default: return 20000u;
    }
}
static const int16_t  DL_VIRT_MIN          = 18631; // safe internal CModelInfo range
static const int16_t  DL_VIRT_MAX          = 19999;

struct DLModelInfo {
    uint32_t poolID;
    int32_t  count;
    uint8_t  type;          // 1 = Skin, 2 = Object
    int32_t  virtualWorld;
    int32_t  baseId;
    int32_t  newId;
    uint32_t dffChecksum;
    uint32_t txdChecksum;
    uint32_t dffSize;
    uint32_t txdSize;
    uint8_t  timeOn;
    uint8_t  timeOff;
    bool     dffCached;
    bool     txdCached;
    int16_t  virtualModelId; // Safe internal range: 18631..19999
};

// One HTTP asset waiting to be fetched. Created when RPC 179 registers a model
// whose file is missing from cache.
struct DLFileTask {
    uint32_t crc{0};
    uint32_t size{0};
    bool     isDff{true};
    std::string url;         // filled by RPC 183 (ModelUrl)
    std::string hexName;     // 0x<CRC>.dff for logging / UI
    int      attempts{0};
    bool     started{false};  // RPC 181/182 sent for this file
    bool     done{false};
    bool     failed{false};
    uint32_t generation{0};   // model-list generation that created this task
    std::string lastError;    // last failure reason, surfaced to the UI

    // RPC 183 answered without a URL (arg 0 = abort, arg 5 / unknown kind):
    // wakes the worker out of its URL wait instead of burning DL_URL_WAIT_MS.
    // urlErrorAbort (arg 0 only) means the retry must not burn an attempt.
    std::string urlError;
    bool     urlErrorAbort{false};
    // Retry backoff gate: do not re-claim this task before this tick
    // (GetCurrentTick()). Set on RPC 183 arg 0/5/unknown answers.
    uint32_t retryNotBeforeTick{0};

    // Skip-fetch fast path: if attempts>0 and url was already obtained we keep it.
    bool     haveUrl() const { return !url.empty(); }
};

// ID skin custom 0.3.DL (AddCharModel) bernilai 20001..30000; selain itu bukan skin custom.
inline bool DLIsCustomSkinId(uint32_t id) { return id >= 20001 && id <= 30000; }

class DLManager {
public:
    static DLManager& Instance();

    void Initialize(const std::string& serverIp, int serverPort, const std::string& storagePath, RakClientInterface* pRakClient);
    void Reset();
    // RPC 180 (ModelReset): the server's model list changed. Clears only
    // model/download state so a fresh manifest can arrive; the connection,
    // cache path and worker pool are untouched. Unlike Reset(), this never
    // nulls the RakClient or joins the workers.
    void ResetModelList();
    void ProcessTick();
    void RenderImGui();

    // RPC Handlers (invoked on the RakNet UpdateNetworkLoop thread - never block)
    void OnModelRequest(RPCParameters* rpcParams);
    void OnModelReset(RPCParameters* rpcParams);
    void OnModelFile(RPCParameters* rpcParams);
    void OnDownloadCompleted(RPCParameters* rpcParams);

    // Cache & Integrity Helpers
    std::string GetCachePath() const { return m_cachePath; }
    std::string GetModelPath(uint32_t crc, bool isDff) const;
    bool IsModelCached(uint32_t crc, uint32_t expectedSize, bool isDff) const;
    static uint32_t CalculateCRC32(const void* data, size_t length);
    static uint32_t CalculateFileCRC32(const std::string& filepath);

    // Virtual Model Mapping (Part 4 solution)
    int16_t GetVirtualModelId(int32_t networkId);
    int32_t GetNetworkModelId(int16_t virtualId);

    // Custom model registration (0.3.DL PR #3): packs downloaded DFF/TXD
    // into a custom IMG, registers it with the streaming system, and
    // allocates CModelInfo slots. Called once on the game thread after
    // all downloads settle. Returns true if at least one model registered.
    bool RegisterCustomModels();
    // True if virtualId was successfully registered via RegisterCustomModels.
    // Used by the fallback guard so unregistered models fall back to base.
    bool IsModelRegistered(int16_t virtualId) const;
    bool IsSkinRegistered(int16_t virtualId) const;
    bool IsObjectRegistered(int16_t virtualId) const;
    // Path file TXD (di cache) milik model custom dengan ID jaringan tertentu
    // (mis. -2001 untuk sprite textdraw "mdl-2001:nama"). false bila belum diunduh.
    bool GetTxdPathForNetworkModel(int32_t networkId, std::string& outPath);

    bool IsInitialized() const { return m_bInitialized.load(); }
    bool IsDownloadFinished() const { return m_bDownloadFinished.load(); }
    int GetTotalModels() const { return m_totalModels.load(); }
    int GetDownloadedModels() const { return m_downloadedModels.load(); }
    int GetActiveWorkers() const { return m_activeWorkers.load(); }
    float GetCurrentSpeedKBps() const { return m_speedKBps.load(); }
    void GetProgressStats(size_t& queued, size_t& active, size_t& done, size_t& failed) const;
    void GetModelProgressStats(size_t& completedModels, size_t& totalModels, size_t& skippedFiles) const;

    void SendFinishDownload();
    void ToggleOverlay();
    void RequestRetryFailed();  // user action: re-arm all failed tasks for one more pass
    bool IsOverlayForced() const { return m_bForceShowOverlay; }
    void PushChat(const std::string& line) const;  // thread-safe: queues for game thread
    int Next183DumpIndex();

private:
    DLManager();
    ~DLManager();

    // --- RPC handshake side (runs on the RakNet update thread, never blocks) ---
    void RequestFileFromServer(uint32_t crc, bool isDff);
    void ProcessRpcOutbox();
    void RecomputeProgress();
    void FlushChatQueue();          // game thread drains worker log lines here

    // --- HTTP worker side (runs on DL_MAX_CONCURRENT detached threads) ---
    void WorkerLoop();
    // Returns true and fills outBytes on success. On failure sets outError
    // and outKind (typed failure taxonomy — see DLFailureKind).
    bool FetchToFile(const DLFileTask& task, uint64_t& outBytes, std::string& outError,
                     DLFailureKind& outKind);
    // URL host rewrite (samp-mobile ArtworkCore): loopback / private-IP hosts
    // in a download URL are rewritten to the connected server's IP.
    std::string RewriteDownloadUrl(const std::string& url);

    // cache validation without deleting a file another worker owns
    bool ValidateOrPurge(const std::string& path, uint32_t crc, uint32_t expectedSize);

    std::string m_serverIp;
    int m_serverPort;
    std::string m_storagePath;
    std::string m_cachePath;
    mutable std::mutex m_cachePathMutex;   // guards m_cachePath string read by workers
    RakClientInterface* m_pRakClient;      // game-thread owned; nulled on Reset

    mutable std::mutex m_mutex;

    // Model registry
    std::vector<DLModelInfo> m_models;
    // Bumped by ResetModelList(): a worker that claimed a task before the
    // reset must not commit its result onto a task from the new list.
    uint32_t m_modelGeneration{0};
    std::unordered_map<int32_t, int16_t> m_networkToVirtual;
    std::unordered_map<int16_t, int32_t> m_virtualToNetwork;
    int16_t m_nextVirtualId{DL_VIRT_MIN};
    bool    m_bVirtualIdExhausted{false};

    // Custom models successfully registered with the game engine
    // (via RegisterCustomModels). Guarded by m_mutex.
    std::unordered_set<int16_t> m_registeredModels;
    std::unordered_set<int16_t> m_registeredSkins;
    std::unordered_set<int16_t> m_registeredObjects;
    bool m_bModelsRegistered{false};

    // Download queue. Keyed by (crc,isDff) so DFF/TXD CRCs never alias.
    std::deque<DLFileTask> m_tasks;
    std::unordered_set<uint64_t> m_knownKey;         // (crc<<1)|isDff
    std::unordered_map<uint32_t, size_t> m_taskIndex; // crc -> active task idx hint

    // RPC outbox: workers/callbacks must not touch RakClient, only push here.
    // ProcessTick() drains it on the game thread.
    std::deque<std::pair<uint32_t, bool>> m_rpcOutbox; // (crc, isDff)
    // Single in-flight URL request: the server keeps one requested-file slot
    // per player, so only one RPC 181/182 may be outstanding at a time.
    // Set when ProcessRpcOutbox sends a request; cleared when the matching
    // RPC 183 arrives (OnModelFile) or the waiting worker times out.
    bool     m_waitingForUrl{false};
    uint32_t m_waitingUrlCrc{0};
    bool     m_waitingUrlIsDff{false};
    std::atomic<bool> m_bFinishRequested{false};
    // Set once we have actually transmitted RPC 184; used to re-arm if a late 179 arrives.
    bool m_bFinishSent{false};
    bool m_bSawAnyModel{false};      // any RPC 179 ever received this session
    std::atomic<bool> m_bManifestComplete{false};

    // Worker pool
    std::mutex m_workMutex;
    std::condition_variable m_workCv;
    std::vector<std::thread> m_workers;
    std::atomic<bool> m_bShutdown{false};
    std::atomic<int> m_activeWorkers{0};
    // Adaptive concurrency (rank 3, mirrors B's m_consecutiveNetErrors /
    // effectiveConcurrencyLimit): consecutive network-throttle failures
    // shrink the claim limit 5 -> 2 -> 1; any success resets it to 0.
    // Guarded by m_mutex (read in the claim loop, written in the commit).
    uint32_t m_consecutiveNetErrors{0};

    // chat marshal (worker/raknet -> game thread UI)
    mutable std::mutex m_chatMutex;
    mutable std::deque<std::string> m_chatQueue;

    std::atomic<bool> m_bInitialized{false};
    std::atomic<bool> m_bDownloadFinished{false};
    std::atomic<int>  m_totalModels{0};
    std::atomic<int>  m_downloadedModels{0};
    std::atomic<int>  m_failedModels{0};
    std::atomic<float> m_speedKBps{0.0f};

    uint32_t m_lastSpeedSampleTick{0};
    uint64_t m_lastSpeedSampleBytes{0};
    std::atomic<uint64_t> m_totalBytesRx{0};

    uint32_t m_connectTime{0};
    uint32_t m_lastModelRequestTick{0};
    uint32_t m_finishTime{0};
    bool m_bForceShowOverlay{false};
    bool m_bReportedNoManifest{false};
    std::atomic<int> m_rpc183DumpCount{0};
    std::string m_lastActivity;
};

// Called once from JNI_OnLoad (which runs with the app class loader context)
// to cache the DLHttpClient class/method refs as global refs.
// Worker threads must NEVER call FindClass for app classes: a thread attached
// via AttachCurrentThread has no app class loader context, so FindClass
// returns NULL with a pending exception — and DetachCurrentThread with a
// pending exception aborts the VM (this was the 0.3.DL download crash).
void DLManager_InitJniCache(JNIEnv* env);
