// SPDX-License-Identifier: MIT
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro bcd02e1a108cda34e36271df3228ec9b95d445fe
// Host tests for SandboxShaderCache.h: per-owner com.apple.metal ordering, lossless 256-bit
// decimal Metal filenames, fallback when primary cache directories deny writes, world-readable
// WindowServer system-cache mode, and concurrent flock + tmp + rename atomic writes.
#include "SandboxShaderCache.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::string readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    assert(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void testPathOrderingAndOwnerValidation() {
    // Sandboxed browser GPU process (sharedDir empty, systemCacheState = 1 reader).
    const auto dirs = sandboxShaderCacheDirectories(
        /*systemCacheState=*/1,
        /*cacheRoot=*/"",
        /*sharedDir=*/"",
        /*darwinUserCache=*/"/tmp/user-cache/",
        /*owner=*/"com.google.Chrome.helper.renderer",
        /*legacyCachesDir=*/"/var/tmp/test/Library/Caches/");
    assert(dirs.size() == 3);
    assert(dirs[0].path == "/tmp/user-cache/com.google.Chrome.helper.renderer/com.apple.metal/com.google.Chrome.helper.renderer");
    assert(dirs[0].useMetalName == true);
    assert(dirs[0].worldReadable == false);
    assert(dirs[1].path == "/tmp/user-cache/native-metal-shaders");
    assert(dirs[1].useMetalName == false);
    assert(dirs[2].path == "/var/tmp/test/Library/Caches/native-metal-shaders");
    assert(dirs[2].useMetalName == false);

    // Invalid owner names ("", ".", "..", containing "/") must never emit a Metal path.
    for (const char *bad : {"", ".", "..", "a/b", "/evil"}) {
        assert(!sandboxShaderCacheValidOwner(bad));
        const auto d = sandboxShaderCacheDirectories(0, "", "", "/tmp/u", bad, "/tmp/l");
        assert(d.size() == 2);
        assert(!d[0].useMetalName && !d[1].useMetalName);
    }

    // WindowServer system-cache writer (systemCacheState == 2) prioritizes world-readable system dir.
    const auto ws = sandboxShaderCacheDirectories(
        /*systemCacheState=*/2,
        /*cacheRoot=*/"/private/var/tmp/NativeAdrenoMetal.cache",
        /*sharedDir=*/"",
        /*darwinUserCache=*/"/var/folders/ws",
        /*owner=*/"WindowServer",
        /*legacyCachesDir=*/"/var/root/Library/Caches");
    assert(ws.size() == 4);
    assert(ws[0].path == "/private/var/tmp/NativeAdrenoMetal.cache/native-metal-shaders");
    assert(ws[0].useMetalName == false);
    assert(ws[0].worldReadable == true);
    assert(ws[1].path == "/var/folders/ws/WindowServer/com.apple.metal/WindowServer");
    assert(ws[1].useMetalName == true);
    assert(ws[1].worldReadable == false);

    // Unsandboxed app keeps per-user shared cache ahead of per-owner Metal dir, deduplicating identical paths.
    const auto app = sandboxShaderCacheDirectories(
        1, "/tmp/shared", "/tmp/shared", "/tmp/u", "com.example.App", "/tmp/u");
    assert(app.size() == 3);
    assert(app[0].path == "/tmp/shared/native-metal-shaders");
    assert(app[1].path == "/tmp/u/com.example.App/com.apple.metal/com.example.App");
    assert(app[2].path == "/tmp/u/native-metal-shaders");
}

void testLosslessDecimalNaming() {
    // 0 -> libraries0.data
    const std::string zeroHex(64, '0');
    assert(sandboxShaderCacheFilename(zeroHex + ".reply", true) == "libraries0.data");
    assert(sandboxShaderCacheFilename(zeroHex + ".reply", false) == zeroHex + ".reply");

    // 2^256 - 1 = 115792089237316195423570985008687907853269984665640564039457584007913129639935 (78 digits)
    const std::string maxHex(64, 'f');
    assert(sandboxShaderCacheFilename(maxHex + ".reply", true) ==
           "libraries115792089237316195423570985008687907853269984665640564039457584007913129639935.data");

    // 0x000...000100 = 256
    std::string k256(64, '0');
    k256[61] = '1';
    assert(sandboxShaderCacheFilename(k256 + ".reply", true) == "libraries256.data");

    // Uppercase hex also accepted; malformed or short keys rejected safely.
    std::string upper(64, '0');
    upper[62] = 'F';
    upper[63] = 'F';
    assert(sandboxShaderCacheFilename(upper + ".reply", true) == "libraries255.data");
    assert(sandboxShaderCacheFilename("short.reply", true).empty());
    std::string badHex(64, '0');
    badHex[10] = 'g';
    assert(sandboxShaderCacheFilename(badHex + ".reply", true).empty());
}

void testFallbackOnDeniedDirectoriesAndPermissions() {
    char tmpl[] = "/tmp/metal-shader-cache-test-XXXXXX";
    char *rootStr = mkdtemp(tmpl);
    assert(rootStr != nullptr);
    const fs::path root(rootStr);

    const fs::path userCache = root / "user-cache";
    const fs::path legacyCache = root / "Library-Caches";
    const std::string owner = "shader-cache-host";
    const std::string key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef.reply";
    const auto dirs = sandboxShaderCacheDirectories(1, "", "", userCache.string(), owner, legacyCache.string());
    assert(dirs.size() == 3);

    // Deny writes to the first directory (read-only 0500) -> falls through to user-cache/native-metal-shaders.
    fs::create_directories(dirs[0].path);
    fs::create_directories(dirs[1].path);
    fs::create_directories(dirs[2].path);
    assert(chmod(dirs[0].path.c_str(), 0500) == 0);

    auto writeFirstPermitted = [&](const std::vector<SandboxShaderCacheDir> &candidates, const std::string &payload) {
        for (const auto &d : candidates) {
            const std::string fname = sandboxShaderCacheFilename(key, d.useMetalName);
            assert(!fname.empty());
            if (sandboxShaderCacheWriteAtomic(d.path + "/" + fname, d.useMetalName, d.worldReadable,
                                              payload.data(), payload.size()))
                return true;
        }
        return false;
    };

    const std::string payload1 = "fallback-reply-1";
    assert(writeFirstPermitted(dirs, payload1));
    assert(!fs::exists(fs::path(dirs[0].path) / sandboxShaderCacheFilename(key, true)));
    assert(fs::is_regular_file(fs::path(dirs[1].path) / key));
    assert(readFile(fs::path(dirs[1].path) / key) == payload1);
    struct stat st = {};
    assert(stat((fs::path(dirs[1].path) / key).c_str(), &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    // Deny both first and second directories -> falls through to legacy Library/Caches/native-metal-shaders.
    assert(chmod(dirs[1].path.c_str(), 0500) == 0);
    const std::string payload2 = "legacy-reply-2";
    assert(writeFirstPermitted(dirs, payload2));
    assert(fs::is_regular_file(fs::path(dirs[2].path) / key));
    assert(readFile(fs::path(dirs[2].path) / key) == payload2);

    // World-readable WindowServer system cache writes mode 0644.
    const fs::path sysDir = root / "sys-cache";
    fs::create_directories(sysDir);
    const fs::path sysDst = sysDir / key;
    const std::string sysPayload = "system-cache-payload";
    assert(sandboxShaderCacheWriteAtomic(sysDst.string(), false, true, sysPayload.data(), sysPayload.size()));
    assert(stat(sysDst.c_str(), &st) == 0);
    assert((st.st_mode & 0777) == 0644);
    assert(readFile(sysDst) == sysPayload);

    // Restore permissions before cleanup.
    chmod(dirs[0].path.c_str(), 0700);
    chmod(dirs[1].path.c_str(), 0700);
    fs::remove_all(root);
}

void testConcurrentAtomicMetalWrites() {
    char tmpl[] = "/tmp/metal-shader-cache-atomic-XXXXXX";
    char *rootStr = mkdtemp(tmpl);
    assert(rootStr != nullptr);
    const fs::path root(rootStr);
    const std::string key = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210.reply";
    const std::string metalName = sandboxShaderCacheFilename(key, true);
    const fs::path dest = root / metalName;
    const fs::path tmpFile = root / (metalName + ".tmp");

    // Seed an existing reply and a stale partial .tmp file.
    const std::string oldPayload = "old-reply";
    assert(sandboxShaderCacheWriteAtomic(dest.string(), true, false, oldPayload.data(), oldPayload.size()));
    {
        std::ofstream stale(tmpFile, std::ios::binary);
        stale << "stale partial reply";
    }
    assert(fs::is_regular_file(tmpFile));

    // Fork 6 concurrent writers competing on the exact same <name>.tmp lock & rename.
    constexpr int kWriters = 6;
    std::vector<pid_t> pids;
    for (int i = 0; i < kWriters; i++) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            std::string body = "payload-" + std::to_string(i) + "-" + std::string(4096, (char)('A' + i));
            // Retry briefly if flock contention returned false, mimicking real concurrent compilations.
            for (int attempt = 0; attempt < 20; attempt++) {
                if (sandboxShaderCacheWriteAtomic(dest.string(), true, false, body.data(), body.size()))
                    _exit(0);
                usleep(1000);
            }
            _exit(0);
        }
        pids.push_back(pid);
    }
    for (pid_t pid : pids) {
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    // Destination must contain one complete new writer payload, mode 0600, with no .tmp residue.
    assert(fs::is_regular_file(dest));
    assert(!fs::exists(tmpFile));
    const std::string finalBody = readFile(dest);
    bool matched = false;
    for (int i = 0; i < kWriters; i++) {
        const std::string expected = "payload-" + std::to_string(i) + "-" + std::string(4096, (char)('A' + i));
        if (finalBody == expected) {
            matched = true;
            break;
        }
    }
    assert(matched);
    struct stat st = {};
    assert(stat(dest.c_str(), &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    // No *.tmp or *.reply residue left in the Metal cache directory.
    for (const auto &entry : fs::directory_iterator(root)) {
        const std::string name = entry.path().filename().string();
        assert(name == metalName);
    }

    fs::remove_all(root);
}

}  // namespace

int main() {
    testPathOrderingAndOwnerValidation();
    testLosslessDecimalNaming();
    testFallbackOnDeniedDirectoriesAndPermissions();
    testConcurrentAtomicMetalWrites();
    std::printf("PASS: metal-sandbox-shader-cache (ordering, lossless 256-bit decimal, fallback, 0644/0600 modes, concurrent flock+rename)\n");
    return 0;
}
