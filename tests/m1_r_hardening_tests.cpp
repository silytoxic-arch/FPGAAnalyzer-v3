#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "core/platform_path.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace fpga;

namespace {

int gFailures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

void writeFile(const fs::path& p, std::string_view content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    f.flush();
}

[[maybe_unused]] std::uint64_t walkRealDiskBytes(const fs::path& dir) {
    std::uint64_t total = 0;
    std::error_code ec;
    if (!fs::exists(dir, ec)) return 0;
    for (const auto& ent : fs::recursive_directory_iterator(dir, ec)) {
        if (ec) break;
        std::error_code sec;
        const auto st = fs::symlink_status(ent.path(), sec);
        if (!sec && fs::is_regular_file(st)) {
            const auto sz = fs::file_size(ent.path(), sec);
            if (!sec) total += static_cast<std::uint64_t>(sz);
        }
    }
    return total;
}

struct TempGuard {
    fs::path root;
    explicit TempGuard(const std::string& tag) {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() / ("fpga_m1r_ut_" + tag + "_" + std::to_string(nonce));
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
    }
    ~TempGuard() {
        std::error_code ec;
        // Restore permissions in case permission test chmod'd a subdir
        for (const auto& ent : fs::recursive_directory_iterator(root, ec)) {
            if (ec) break;
#ifndef _WIN32
            ::chmod(ent.path().c_str(), 0700);
#endif
        }
        fs::remove_all(root, ec);
    }
};

#if defined(FPGA_HAS_RUST_KERNEL) && !defined(_WIN32)
std::string sha256Hex(std::string_view data) {
    char buf[65]{};
    const auto st = fpga_rust_cache_sha256_bytes(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(data.data()), data.size(), buf);
    check(st == FPGA_CACHE_STATUS_OK, "sha256Hex ok");
    return std::string(buf, 64);
}

std::uint64_t extractJsonU64(std::string_view js, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\":";
    const auto pos = js.find(needle);
    if (pos == std::string_view::npos) return 0;
    std::size_t i = pos + needle.size();
    std::uint64_t val = 0;
    while (i < js.size() && js[i] >= '0' && js[i] <= '9') {
        val = val * 10 + static_cast<std::uint64_t>(js[i] - '0');
        ++i;
    }
    return val;
}

std::string buildManifestJson(const std::string& key, const std::string& tool,
                              const std::string& depJson, std::size_t payloadLen) {
    std::ostringstream os;
    os << "{\"format_version\":3"
       << ",\"synth_key_sha256\":\"" << key << "\""
       << ",\"tool_key_sha256\":\"" << tool << "\""
       << ",\"payload_bytes\":" << payloadLen
       << ",\"payload_sha256\":\"\""
       << ",\"modules_elaborated\":1,\"blackbox_modules\":0,\"has_synthesizable_module\":true"
       << ",\"dependencies\":[" << depJson << "]"
       << ",\"negative_probes\":[]"
       << ",\"created_unix_ms\":0,\"last_accessed_unix_ms\":0}";
    return os.str();
}

void testM1R04CrossProcessBudgetAndCrashOrphan() {
    std::cout << "[1/2] M1-R04: 2-process barrier-synced cross-key commit, exact boundaries, & SIGKILL crash orphan recovery...\n";
    TempGuard tg("m1r04");
    const fs::path cacheDir = tg.root / "cache";
    const fs::path src = tg.root / "a.v";
    writeFile(src, "module a; endmodule\n");
    const std::string srcStr = core::pathToUtf8(src);

    const fpga::rust::CacheTextResultPtr depSnap(fpga_rust_cache_snapshot_dep(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(srcStr.data()), srcStr.size(),
        reinterpret_cast<const std::uint8_t*>(srcStr.data()), srcStr.size()));
    check(depSnap && depSnap->status == FPGA_CACHE_STATUS_OK && depSnap->json_text != nullptr,
          "M1-R04 dep snapshot ok");
    const std::string depJson(depSnap->json_text);

    const std::string tool = sha256Hex("tool_m1r04");
    const std::string k1 = sha256Hex("proc_key_1");
    const std::string k2 = sha256Hex("proc_key_2");
    const std::string payload(3000, 'P');
    const std::string m1 = buildManifestJson(k1, tool, depJson, payload.size());
    const std::string m2 = buildManifestJson(k2, tool, depJson, payload.size());

    // Budget 5200 B: each entry (~3.6 KB + ~26 B marker) fits individually, 2 together (~7.2 KB) EXCEED budget!
    const std::uint64_t tightMaxTotal = 5200;
    const std::string cfgJs =
        "{\"cache_dir\":\"" + core::pathToUtf8(cacheDir) +
        "\",\"max_total_bytes\":" + std::to_string(tightMaxTotal) +
        ",\"max_entry_bytes\":4096,\"lock_timeout_ms\":10000}";

    // 1. Synchronized 2-process cross-key concurrent commit using POSIX pipes!
    int readyPipe[2]{-1, -1};
    int goPipe[2]{-1, -1};
    check(::pipe(readyPipe) == 0 && ::pipe(goPipe) == 0, "pipes created");

    auto spawnCommitProc = [&](const std::string& key, const std::string& manifest) -> pid_t {
        const pid_t pid = ::fork();
        if (pid == 0) {
            ::close(readyPipe[0]);
            ::close(goPipe[1]);
            std::int32_t lkSt = -1;
            double waitMs = 0.0;
            const fpga::rust::CacheLockPtr lk(fpga_rust_cache_lock_acquire(
                FPGA_RUST_CACHE_ABI_VERSION,
                reinterpret_cast<const std::uint8_t*>(cfgJs.data()), cfgJs.size(),
                reinterpret_cast<const std::uint8_t*>(key.data()), key.size(),
                &lkSt, &waitMs));
            char r = 'R';
            (void)::write(readyPipe[1], &r, 1);
            char g = 0;
            (void)::read(goPipe[0], &g, 1);
            const fpga::rust::CacheCommitResultPtr cRes(fpga_rust_cache_entry_commit(
                FPGA_RUST_CACHE_ABI_VERSION,
                reinterpret_cast<const std::uint8_t*>(cfgJs.data()), cfgJs.size(),
                reinterpret_cast<const std::uint8_t*>(manifest.data()), manifest.size(),
                reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
            const int code = (cRes && (cRes->status == FPGA_CACHE_STATUS_OK ||
                                       cRes->status == FPGA_CACHE_STATUS_BUDGET_REJECTED))
                                 ? cRes->status
                                 : 99;
            if (code == 99) {
                std::cerr << "[child " << key.substr(0, 8) << "] unexpected commit status="
                          << (cRes ? cRes->status : -1)
                          << " reason=" << (cRes && cRes->reason ? cRes->reason : "<null>") << "\n";
            }
            _exit(code);
        }
        return pid;
    };

    const pid_t p1 = spawnCommitProc(k1, m1);
    const pid_t p2 = spawnCommitProc(k2, m2);
    ::close(readyPipe[1]);
    ::close(goPipe[0]);
    char rbuf[2]{};
    check(::read(readyPipe[0], &rbuf[0], 1) == 1 && ::read(readyPipe[0], &rbuf[1], 1) == 1,
          "Both child processes reached barrier");
    const char go[2]{'G', 'G'};
    check(::write(goPipe[1], go, 2) == 2, "Released both child processes simultaneously");
    ::close(readyPipe[0]);
    ::close(goPipe[1]);

    int st1 = 0, st2 = 0;
    ::waitpid(p1, &st1, 0);
    ::waitpid(p2, &st2, 0);
    const int rc1 = WIFEXITED(st1) ? WEXITSTATUS(st1) : -1;
    const int rc2 = WIFEXITED(st2) ? WEXITSTATUS(st2) : -1;
    check(rc1 == FPGA_CACHE_STATUS_OK || rc1 == FPGA_CACHE_STATUS_BUDGET_REJECTED,
          "Child 1 exited cleanly (OK or BUDGET_REJECTED), got: " + std::to_string(rc1));
    check(rc2 == FPGA_CACHE_STATUS_OK || rc2 == FPGA_CACHE_STATUS_BUDGET_REJECTED,
          "Child 2 exited cleanly (OK or BUDGET_REJECTED), got: " + std::to_string(rc2));
    check(rc1 == FPGA_CACHE_STATUS_OK || rc2 == FPGA_CACHE_STATUS_OK,
          "At least one concurrent process committed");

    const fs::path nsDir = cacheDir / "fpga_analyzer_yosys_l2_v3";
    const std::uint64_t diskAfter = walkRealDiskBytes(nsDir);
    check(diskAfter <= tightMaxTotal,
          "2-process concurrent cross-key commit strictly obeys max_total_bytes: disk=" +
              std::to_string(diskAfter) + " <= " + std::to_string(tightMaxTotal));

    const fpga::rust::CacheTextResultPtr u1(fpga_rust_cache_inspect_usage(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(cfgJs.data()), cfgJs.size(), 0));
    check(u1 && u1->status == FPGA_CACHE_STATUS_OK && u1->json_text != nullptr, "inspect_usage ok");
    if (u1 && u1->json_text) {
        const std::uint64_t reported = extractJsonU64(u1->json_text, "total_managed_bytes");
        check(reported == diskAfter,
              "Telemetry total_managed_bytes matches real disk bytes: " +
                  std::to_string(reported) + " vs " + std::to_string(diskAfter));
    }

    // 2. Real SIGKILL child crash AFTER writing payload & temp, BEFORE manifest publish!
    const std::string kCrash = sha256Hex("sigkill_orphan_key");
    int crashReady[2]{-1, -1};
    check(::pipe(crashReady) == 0, "crash pipe ok");
    const pid_t pCrash = ::fork();
    if (pCrash == 0) {
        ::close(crashReady[0]);
        std::int32_t lkSt = -1;
        double w = 0.0;
        const fpga::rust::CacheLockPtr lk(fpga_rust_cache_lock_acquire(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(cfgJs.data()), cfgJs.size(),
            reinterpret_cast<const std::uint8_t*>(kCrash.data()), kCrash.size(),
            &lkSt, &w));
        // Write 0600 payload file directly (simulating payload rename completed right before SIGKILL)
        const fs::path orphanPayload = nsDir / "entries" / (kCrash + ".payload.json");
        const int fd = ::open(orphanPayload.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            (void)::write(fd, payload.data(), payload.size());
            ::close(fd);
        }
        // Also leave a crashed temp file
        const fs::path crashTmp = nsDir / "tmp" / ("tmp_entry_" + kCrash + "_" + std::to_string(::getpid()) + "_77.part");
        const int tfd = ::open(crashTmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (tfd >= 0) {
            (void)::write(tfd, "crash_tmp_data", 14);
            ::close(tfd);
        }
        char sig = 'K';
        (void)::write(crashReady[1], &sig, 1);
        for (;;) ::pause();
    }
    ::close(crashReady[1]);
    char cbuf = 0;
    check(::read(crashReady[0], &cbuf, 1) == 1, "Crash child wrote payload+tmp and paused");
    ::close(crashReady[0]);
    ::kill(pCrash, SIGKILL);
    int stCrash = 0;
    ::waitpid(pCrash, &stCrash, 0);

    // Inspect WITHOUT reclaim: must detect & count exact orphan + temp bytes!
    const std::uint64_t diskWithOrphan = walkRealDiskBytes(nsDir);
    const fpga::rust::CacheTextResultPtr uOrph(fpga_rust_cache_inspect_usage(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(cfgJs.data()), cfgJs.size(), 0));
    check(uOrph && uOrph->status == FPGA_CACHE_STATUS_OK && uOrph->json_text != nullptr, "inspect orphan ok");
    if (uOrph && uOrph->json_text) {
        check(extractJsonU64(uOrph->json_text, "orphan_bytes") == payload.size(),
              "Orphan payload bytes accurately detected and metered");
        check(extractJsonU64(uOrph->json_text, "temp_bytes") == 14,
              "Crash temp file bytes accurately detected and metered");
        check(extractJsonU64(uOrph->json_text, "total_managed_bytes") == diskWithOrphan,
              "Total managed bytes includes orphan + temp matching real disk");
    }

    // Lookup of crashed key MUST return MISS (NEVER false hit!) and reclaim dead orphan!
    const fpga::rust::CacheLookupResultPtr lkCrash(fpga_rust_cache_entry_lookup(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(cfgJs.data()), cfgJs.size(),
        reinterpret_cast<const std::uint8_t*>(kCrash.data()), kCrash.size(),
        reinterpret_cast<const std::uint8_t*>(tool.data()), tool.size()));
    check(lkCrash && lkCrash->status == FPGA_CACHE_STATUS_MISS,
          "Crashed key without manifest MUST return MISS (never hit)");

    // Inspect WITH reclaim: orphan_bytes == 0, temp_bytes == 0, real disk == reported!
    const fpga::rust::CacheTextResultPtr uClean(fpga_rust_cache_inspect_usage(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(cfgJs.data()), cfgJs.size(), 1));
    check(uClean && uClean->status == FPGA_CACHE_STATUS_OK && uClean->json_text != nullptr, "reclaim ok");
    const std::uint64_t diskAfterClean = walkRealDiskBytes(nsDir);
    if (uClean && uClean->json_text) {
        check(extractJsonU64(uClean->json_text, "orphan_bytes") == 0, "Orphan bytes reclaimed to 0");
        check(extractJsonU64(uClean->json_text, "temp_bytes") == 0, "Temp bytes reclaimed to 0");
        check(extractJsonU64(uClean->json_text, "total_managed_bytes") == diskAfterClean,
              "Post-reclaim total_managed_bytes == real disk bytes");
    }

    // 3. Exact boundary check: budget == exact fit vs exact fit - 1!
    const fs::path exactDir = tg.root / "exact_budget_cache";
    const std::string probeCfg =
        "{\"cache_dir\":\"" + core::pathToUtf8(exactDir) +
        "\",\"max_total_bytes\":100000,\"max_entry_bytes\":100000,\"lock_timeout_ms\":5000}";
    const fpga::rust::CacheCommitResultPtr probeC(fpga_rust_cache_entry_commit(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(probeCfg.data()), probeCfg.size(),
        reinterpret_cast<const std::uint8_t*>(m1.data()), m1.size(),
        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
    check(probeC && probeC->status == FPGA_CACHE_STATUS_OK, "Probe commit for exact size ok");
    const std::uint64_t exactBytes = probeC ? probeC->total_cache_bytes : 0;
    check(exactBytes > 0, "Exact total bytes measured: " + std::to_string(exactBytes));

    // Exact fit (max_total_bytes == exactBytes) -> MUST commit!
    const fs::path fitDir = tg.root / "fit_exact";
    const std::string fitCfg =
        "{\"cache_dir\":\"" + core::pathToUtf8(fitDir) +
        "\",\"max_total_bytes\":" + std::to_string(exactBytes) +
        ",\"max_entry_bytes\":" + std::to_string(payload.size()) + ",\"lock_timeout_ms\":5000}";
    const fpga::rust::CacheCommitResultPtr fitRes(fpga_rust_cache_entry_commit(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(fitCfg.data()), fitCfg.size(),
        reinterpret_cast<const std::uint8_t*>(m1.data()), m1.size(),
        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
    check(fitRes && fitRes->status == FPGA_CACHE_STATUS_OK, "Exact budget fit commits cleanly");

    // 1 byte under (max_total_bytes == exactBytes - 1) -> MUST skip cleanly!
    const fs::path overDir = tg.root / "over_by_one";
    const std::string overCfg =
        "{\"cache_dir\":\"" + core::pathToUtf8(overDir) +
        "\",\"max_total_bytes\":" + std::to_string(exactBytes - 1) +
        ",\"max_entry_bytes\":" + std::to_string(payload.size()) + ",\"lock_timeout_ms\":5000}";
    const fpga::rust::CacheCommitResultPtr overRes(fpga_rust_cache_entry_commit(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(overCfg.data()), overCfg.size(),
        reinterpret_cast<const std::uint8_t*>(m1.data()), m1.size(),
        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
    check(overRes && overRes->status == FPGA_CACHE_STATUS_BUDGET_REJECTED,
          "1-byte over total budget is safely skipped (BUDGET_REJECTED)");
}

void testM1R03PermissionDeniedAndPrivateCreation() {
    std::cout << "[2/2] M1-R03: Permission-denied parent, born-0700 dirs, born-0600 files, & trusted recovery...\n";
    TempGuard tg("m1r03");
    const fs::path roParent = tg.root / "ro_parent";
    fs::create_directories(roParent);
    ::chmod(roParent.c_str(), 0500);
    const fs::path roCache = roParent / "child_cache";

    const std::string roCfg = "{\"cache_dir\":\"" + core::pathToUtf8(roCache) + "\"}";
    const std::string k = sha256Hex("k_perm");
    const std::string t = sha256Hex("t_perm");
    const fpga::rust::CacheLookupResultPtr roLk(fpga_rust_cache_entry_lookup(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(roCfg.data()), roCfg.size(),
        reinterpret_cast<const std::uint8_t*>(k.data()), k.size(),
        reinterpret_cast<const std::uint8_t*>(t.data()), t.size()));
    check(roLk && roLk->status == FPGA_CACHE_STATUS_UNAVAILABLE,
          "Permission-denied parent cleanly returns UNAVAILABLE");

    ::chmod(roParent.c_str(), 0700);
    // Recovery on trusted private path
    const fs::path okCache = tg.root / "trusted_private_cache";
    const std::string okCfg = "{\"cache_dir\":\"" + core::pathToUtf8(okCache) + "\"}";
    const fpga::rust::CacheLookupResultPtr okLk(fpga_rust_cache_entry_lookup(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(okCfg.data()), okCfg.size(),
        reinterpret_cast<const std::uint8_t*>(k.data()), k.size(),
        reinterpret_cast<const std::uint8_t*>(t.data()), t.size()));
    check(okLk && okLk->status == FPGA_CACHE_STATUS_MISS, "Trusted private path recovers cleanly");

    struct stat stRoot{}, stNs{}, stMarker{};
    check(::lstat(okCache.c_str(), &stRoot) == 0 && (stRoot.st_mode & 0777) == 0700,
          "Cache root created with 0700");
    const fs::path nsDir = okCache / "fpga_analyzer_yosys_l2_v3";
    check(::lstat(nsDir.c_str(), &stNs) == 0 && (stNs.st_mode & 0777) == 0700,
          "Namespace dir created with 0700");
    const fs::path marker = nsDir / ".fpga_analyzer_l2_namespace";
    check(::lstat(marker.c_str(), &stMarker) == 0 && (stMarker.st_mode & 0777) == 0600,
          "Namespace marker file created with 0600");
}
#endif

} // namespace

int main() {
#if defined(FPGA_HAS_RUST_KERNEL) && !defined(_WIN32)
    testM1R04CrossProcessBudgetAndCrashOrphan();
    testM1R03PermissionDeniedAndPrivateCreation();
#elif defined(_WIN32)
    std::cout << "[NOT_APPLICABLE_POSIX_ONLY] m1_r_hardening_unit uses POSIX fork()/chmod() "
                 "(Windows equivalent covered by m3_a_cross_platform_unit WLK-01..10 & WFS-01..12).\n";
#else
    std::cout << "[NOT_APPLICABLE_RUST_OFF] m1_r_hardening_unit requires Rust persistent cache kernel.\n";
#endif
    std::cout << "M1-R hardening tests completed with failures=" << gFailures << "\n";
    return gFailures == 0 ? 0 : 1;
}
