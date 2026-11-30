cmake_minimum_required(VERSION 3.12)
project(reversed)

# SA-MP is no longer built here: the samp/ sources (+ opus) are
# integrated directly into libGTASA.so (Kallzzxa/gtasa-android-matching),
# so there is no separate libsamp.so anymore. This file stays minimal so
# Gradle's externalNativeBuild cmake step keeps working; the .so files
# shipped in the APK come from src/main/jniLibs/.
