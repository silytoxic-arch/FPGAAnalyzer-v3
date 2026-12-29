#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "cli/command_line.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"
#include "core/source.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

int gFailures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << '\n';
        ++gFailures;
    }
}

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const std::string& tag) {
        static std::atomic<int> seq{0};
        const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("fpga_cr_tests_" + tag + "_" + std::to_string(ns) + "_" + std::to_string(++seq));
        std::filesystem::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
#ifndef _WIN32
        for (auto it = std::filesystem::recursive_directory_iterator(
                 path, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); ++it) {
            std::error_code pec;
            std::filesystem::permissions(it->path(), std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::add, pec);
        }
        std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::add, ec);
#endif
        std::filesystem::remove_all(path, ec);
    }
};

void writeText(const std::filesystem::path& p, const std::string& content) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
}

std::string readText(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream oss;
    oss << in.rdbuf();
    return oss.str();
}

std::vector<std::filesystem::path> listFiles(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        out.push_back(entry.path());
    }
    return out;
}

int countLeftovers(const std::filesystem::path& dir) {
    int n = 0;
    for (const auto& p : listFiles(dir)) {
        const auto name = p.filename().string();
        if (name.find(".fpga_tmp_") != std::string::npos ||
            name.find(".fpga_bak_") != std::string::npos ||
            name.find(".fpga_snap_") != std::string::npos) {
            ++n;
        }
    }
    return n;
}

// ============================================================================
// C-CR01: Post-Commit Cleanup Safety & All 8 Sync Points
// ============================================================================
void testCr01CleanOverwriteZeroLeftovers() {
    using namespace fpga::core;
    ScopedTempDir tmp("cr01_clean");
    const auto f1 = tmp.path / "ruleset.json";
    const auto f2 = tmp.path / "baseline.json";
    const auto f3 = tmp.path / "hier.xml";
    const auto f4 = tmp.path / "report.json";
    writeText(f1, "OLD1");
    writeText(f2, "OLD2");
    writeText(f3, "OLD3");
    writeText(f4, "OLD4");

    BatchWriteSummary sum;
    std::string err;
    const bool ok = atomicWriteFilesBatch({
        {"--export-ruleset", f1, "NEW1"},
        {"--write-baseline", f2, "NEW2"},
        {"--export-hierarchy-xml", f3, "NEW3"},
        {"--output", f4, "NEW4"},
    }, err, &sum);
    check(ok, "C-CR01 clean 4-target overwrite succeeds: " + err);
    check(sum.commitPhaseCompleted && sum.committedTargetsCount == 4 &&
              sum.cleanupVerifiedRemoved == 4 && sum.cleanupConflictPreserved == 0 &&
              sum.cleanupUnverifiedPreserved == 0 && sum.cleanupFailed == 0,
          "C-CR01 clean overwrite summary accounting exact");
    check(countLeftovers(tmp.path) == 0, "C-CR01 clean overwrite leaves 0 tmp/bak/snap leftovers");
    check(readText(f1) == "NEW1" && readText(f2) == "NEW2" && readText(f3) == "NEW3" && readText(f4) == "NEW4",
          "C-CR01 clean overwrite wrote all 4 new payloads");
}

void testCr01PostCommitBackupMutationsAndReplace() {
    using namespace fpga::core;
    // 1. Equal-length rewrite, append, and replace same-name on .fpga_bak_* at AfterCommitBeforeCleanup
    for (int mode = 0; mode < 3; ++mode) {
        ScopedTempDir tmp("cr01_post_commit_" + std::to_string(mode));
        const auto f1 = tmp.path / "ruleset.json";
        const auto f2 = tmp.path / "base.json";
        writeText(f1, "OLD_R");
        writeText(f2, "OLD");
        const std::string extVal = (mode == 0) ? "NEW" : (mode == 1 ? "OLD+append" : "REP");
        bool hooked = false;
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt != TransactionSyncPoint::AfterCommitBeforeCleanup || target != f2) return;
            for (const auto& entry : listFiles(tmp.path)) {
                if (entry.filename().string().starts_with(".base.json.fpga_bak_")) {
                    if (mode == 2) {
                        std::filesystem::rename(entry, tmp.path / "moved_aside.bak");
                        writeText(entry, extVal);
                    } else {
                        writeText(entry, extVal);
                    }
                    hooked = true;
                    break;
                }
            }
        });
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({
            {"--export-ruleset", f1, "REPORT_R"},
            {"--write-baseline", f2, "REPORT_B"},
        }, err, &sum);
        check(hooked && !ok, "C-CR01 post-commit mode=" + std::to_string(mode) + " reports failure");
        check(sum.commitPhaseCompleted && sum.committedTargetsCount == 2 &&
                  sum.cleanupConflictPreserved == 1 && sum.cleanupVerifiedRemoved == 1,
              "C-CR01 post-commit mode=" + std::to_string(mode) + " separates commit vs cleanup state");
        check(readText(f1) == "REPORT_R" && readText(f2) == "REPORT_B",
              "C-CR01 post-commit mode=" + std::to_string(mode) + " never rolls back committed outputs");
        check(err.find("已正式提交") != std::string::npos &&
                  err.find("未回退已提交文件") != std::string::npos &&
                  err.find("保留恢复材料路径") != std::string::npos,
              "C-CR01 post-commit error message explicitly states commit completed without rollback");
        bool foundOld = false, foundExt = false;
        for (const auto& entry : listFiles(tmp.path)) {
            if (entry == f1 || entry == f2) continue;
            const auto txt = readText(entry);
            if (txt == "OLD") foundOld = true;
            if (txt == extVal) foundExt = true;
        }
        check(foundOld && foundExt, "C-CR01 post-commit mode=" + std::to_string(mode) + " preserves BOTH OLD and NEW");
    }

    // 2. CleanupFailure fault injection
    {
        ScopedTempDir tmp("cr01_cleanup_fault");
        const auto f1 = tmp.path / "base.json";
        writeText(f1, "OLD");
        ScopedAtomicWriteFault fault(AtomicWriteFault::CleanupFailure, f1);
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"--output", f1, "NEW_REPORT"}}, err, &sum);
        check(!ok && sum.commitPhaseCompleted && sum.committedTargetsCount == 1 && sum.cleanupFailed == 1,
              "C-CR01 CleanupFailure reports failure while preserving committed target and backup");
        check(readText(f1) == "NEW_REPORT", "C-CR01 CleanupFailure keeps committed payload");
        bool foundOld = false;
        for (const auto& entry : listFiles(tmp.path)) {
            if (entry != f1 && readText(entry) == "OLD") foundOld = true;
        }
        check(foundOld, "C-CR01 CleanupFailure preserves backup/snapshot recovery material");
    }
}

void testCr01AllRemainingSyncPointsAndRollback() {
    using namespace fpga::core;
    // 1. AfterBackupBeforeVerify: equal-length rewrite of backup -> detected before commit, both preserved
    {
        ScopedTempDir tmp("cr01_after_bak_verify");
        const auto f1 = tmp.path / "base.json";
        writeText(f1, "OLD");
        bool fired = false;
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt != TransactionSyncPoint::AfterBackupBeforeVerify || target != f1) return;
            for (const auto& entry : listFiles(tmp.path)) {
                if (entry.filename().string().starts_with(".base.json.fpga_bak_")) {
                    writeText(entry, "NEW");
                    fired = true;
                    break;
                }
            }
        });
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"--output", f1, "REPORT"}}, err, &sum);
        check(fired && !ok && !sum.commitPhaseCompleted,
              "C-CR01 AfterBackupBeforeVerify catches equal-length mutation before commit");
        bool foundOld = false, foundNew = false;
        for (const auto& entry : listFiles(tmp.path)) {
            const auto txt = readText(entry);
            if (txt == "OLD") foundOld = true;
            if (txt == "NEW") foundNew = true;
        }
        check(foundOld && foundNew, "C-CR01 AfterBackupBeforeVerify preserves BOTH OLD and NEW");
    }

    // 2. AfterBackupBeforeCommit equal-length rewrite of target 0 + CommitFailure on target 1
    {
        ScopedTempDir tmp("cr01_bak_rewrite_plus_tail_fail");
        const auto f1 = tmp.path / "first.json";
        const auto f2 = tmp.path / "second.json";
        writeText(f1, "OLD1");
        writeText(f2, "OLD2");
        bool fired = false;
        ScopedAtomicWriteFault fault(AtomicWriteFault::ReplaceFailure, f2);
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt != TransactionSyncPoint::AfterBackupBeforeCommit || target != f1) return;
            for (const auto& entry : listFiles(tmp.path)) {
                if (entry.filename().string().starts_with(".first.json.fpga_bak_")) {
                    writeText(entry, "NEW1");
                    fired = true;
                    break;
                }
            }
        });
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({
            {"--write-baseline", f1, "REPORT1"},
            {"--output", f2, "REPORT2"},
        }, err, &sum);
        check(fired && !ok && !sum.commitPhaseCompleted,
              "C-CR01 AfterBackupBeforeCommit + tail fail aborts cleanly");
        check(readText(f2) == "OLD2", "C-CR01 tail target restored to OLD2");
        bool foundOld1 = false, foundNew1 = false;
        for (const auto& entry : listFiles(tmp.path)) {
            const auto txt = readText(entry);
            if (txt == "OLD1") foundOld1 = true;
            if (txt == "NEW1") foundNew1 = true;
        }
        check(foundOld1 && foundNew1, "C-CR01 equal-length rewrite + tail fail preserves BOTH OLD1 and NEW1");
    }

    // 3. AfterRollbackVerifyBeforeDelete: external replaces committed target 0 right before rollback delete!
    {
        ScopedTempDir tmp("cr01_rollback_verify_delete");
        const auto f1 = tmp.path / "new1.json";
        const auto f2 = tmp.path / "new2.json";
        bool fired = false;
        ScopedAtomicWriteFault fault(AtomicWriteFault::ReplaceFailure, f2);
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt != TransactionSyncPoint::AfterRollbackVerifyBeforeDelete || target != f1) return;
            writeText(f1, "EXTERNAL_CREATED");
            fired = true;
        });
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({
            {"--write-baseline", f1, "REPORT1"},
            {"--output", f2, "REPORT2"},
        }, err, &sum);
        check(fired && !ok && sum.conflictDetected >= 1,
              "C-CR01 AfterRollbackVerifyBeforeDelete refuses blind delete on external overwrite");
        check(readText(f1) == "EXTERNAL_CREATED",
              "C-CR01 AfterRollbackVerifyBeforeDelete preserves EXTERNAL_CREATED intact");
    }

    // 4. Parent directory swap at AfterCommitBeforeCleanup (POSIX safe dir-fd verify!)
#ifndef _WIN32
    {
        ScopedTempDir tmp("cr01_parent_swap");
        const auto sub = tmp.path / "work";
        std::filesystem::create_directories(sub);
        const auto f1 = sub / "base.json";
        writeText(f1, "OLD");
        bool fired = false;
        ScopedTransactionSyncHook hook([&](TransactionSyncPoint pt, const std::filesystem::path& target) {
            if (pt != TransactionSyncPoint::AfterCommitBeforeCleanup || target != f1) return;
            std::filesystem::rename(sub, tmp.path / "work_real");
            std::filesystem::create_directories(sub);
            fired = true;
        });
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"--output", f1, "REPORT"}}, err, &sum);
        check(fired && !ok && sum.commitPhaseCompleted && sum.cleanupConflictPreserved == 1,
              "C-CR01 parent-dir swap before cleanup is detected and refuses blind unlink");
        check(readText(tmp.path / "work_real" / "base.json") == "REPORT",
              "C-CR01 parent-dir swap leaves real directory committed file intact");
    }

    // 5. Unreadable existing target (chmod 0200) -> commits target, refuses blind delete of unreadable backup (UnverifiedPreserved), preserves SECRET_OLD intact!
    {
        ScopedTempDir tmp("cr01_unreadable_0200");
        const auto f1 = tmp.path / "secret.json";
        writeText(f1, "SECRET_OLD");
        ::chmod(f1.c_str(), 0200);
        BatchWriteSummary sum;
        std::string err;
        const bool ok = atomicWriteFilesBatch({{"--output", f1, "REPORT"}}, err, &sum);
        bool foundSecretBackup = false;
        for (const auto& entry : listFiles(tmp.path)) {
            if (entry == f1) continue;
            ::chmod(entry.c_str(), 0644);
            if (readText(entry) == "SECRET_OLD") foundSecretBackup = true;
        }
        ::chmod(f1.c_str(), 0644);
        check(!ok && sum.commitPhaseCompleted && sum.cleanupUnverifiedPreserved == 1 &&
                  readText(f1) == "REPORT" && foundSecretBackup,
              "C-CR01 unreadable 0200 existing target preserves unreadable backup without blind deletion");
    }
#endif
}

// ============================================================================
// C-CR04: Hardware SHA-256 NIST FIPS 180-4 Equivalence Verification
// ============================================================================
void testCr04HardwareSha256Vectors() {
    using namespace fpga::core;
    check(sha256HexBytes("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "C-CR04 SHA-256 empty string NIST vector");
    check(sha256HexBytes("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "C-CR04 SHA-256 'abc' NIST vector");
    check(sha256HexBytes("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
          "C-CR04 SHA-256 448-bit NIST vector");
    const std::string millionA(1000000, 'a');
    check(sha256HexBytes(millionA) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
          "C-CR04 SHA-256 1,000,000x'a' NIST vector");
}

// ============================================================================
// C-CR03: Static Disk Cache Verifiable Live Execution Evidence
// ============================================================================
void testCr03StaticCacheLiveEvidence() {
    using namespace fpga::analysis;
    ScopedTempDir tmp("cr03_static_cache");
    const auto rtl = tmp.path / "top.v";
    const auto inc = tmp.path / "defs.vh";
    const auto cacheDir = tmp.path / "cache";
    writeText(inc, "`define VAL 1'b1\n");
    writeText(rtl, "`include \"defs.vh\"\nmodule top(input a, output y); assign y = a & `VAL; endmodule\n");

    auto runCli = [&](const std::vector<std::string>& args, std::string& outStr, std::string& errStr) {
        std::vector<std::string_view> views;
        views.reserve(args.size());
        for (const auto& s : args) views.push_back(s);
        std::ostringstream out, err;
        const int rc = fpga::cli::run(views, out, err);
        outStr = out.str();
        errStr = err.str();
        return rc;
    };

    const std::vector<std::string> baseArgs = {
        "--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
        "--cache-dir", fpga::core::pathToUtf8(cacheDir),
        fpga::core::pathToUtf8(rtl)
    };

    // 1. Cold build -> miss + recomputed=1 + committed=1
    std::string o1, e1;
    check(runCli(baseArgs, o1, e1) == 0, "C-CR03 cold static cache run rc=0");
    check(e1.find("[FPGA-STATIC-CACHE] event=miss reason=entry_not_found recomputed=1 committed=1") != std::string::npos,
          "C-CR03 cold run emits structured miss+recomputed+committed evidence: " + e1);
    const auto cacheFiles1 = listFiles(cacheDir);
    check(cacheFiles1.size() == 1, "C-CR03 cold run creates exactly 1 cache entry");

    // 2. Warm hit -> hit + recomputed=0 + committed=0 + byte-identical JSON
    std::string o2, e2;
    check(runCli(baseArgs, o2, e2) == 0, "C-CR03 warm static cache run rc=0");
    check(e2.find("[FPGA-STATIC-CACHE] event=hit reason=verified_static_disk_hit recomputed=0 committed=0") != std::string::npos,
          "C-CR03 warm run emits structured verified_static_disk_hit evidence: " + e2);
    check(o1 == o2, "C-CR03 warm static cache output is byte-identical to cold run");

    // 3. Direct tryLoadDiskReportCacheDetailed dependency invalidation check
    {
        AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        const auto fp = computeProjectDiskFingerprint({rtl}, opts, "json", "none", false, std::nullopt, std::nullopt, false);
        check(fp.has_value(), "C-CR03 fingerprint computed");
        if (fp) {
            // Mutate defs.vh after fingerprint was already captured -> tryLoadDiskReportCacheDetailed MUST report DependencyInvalidated!
            writeText(inc, "`define VAL 1'b0\n");
            const auto detailed = tryLoadDiskReportCacheDetailed(cacheDir, *fp, "json");
            check(detailed.outcome == DiskCacheLookupOutcome::DependencyInvalidated,
                  "C-CR03 tryLoadDiskReportCacheDetailed detects DependencyInvalidated on live dep change");
            // Restore defs.vh back
            writeText(inc, "`define VAL 1'b1\n");
        }
    }

    // 4. Corrupt cache entry -> corrupt_fallback + recomputed=1 + committed=1 + clean recovery
    if (!cacheFiles1.empty()) {
        writeText(cacheFiles1.front(), "CORRUPTED_GARBAGE_BYTES");
        std::string o3, e3;
        check(runCli(baseArgs, o3, e3) == 0, "C-CR03 corrupt fallback run rc=0");
        check(e3.find("[FPGA-STATIC-CACHE] event=corrupt_fallback") != std::string::npos &&
                  e3.find("recomputed=1 committed=1") != std::string::npos,
              "C-CR03 corrupt entry emits corrupt_fallback+recomputed+committed evidence: " + e3);
        auto extractViolationsArray = [](const std::string& json) -> std::string {
            const auto pos = json.find("\"violations\"");
            if (pos == std::string::npos) return {};
            const auto open = json.find('[', pos);
            if (open == std::string::npos) return {};
            int depth = 0;
            bool inStr = false;
            for (std::size_t i = open; i < json.size(); ++i) {
                const char c = json[i];
                if (c == '"' && (i == 0 || json[i - 1] != '\\')) inStr = !inStr;
                if (inStr) continue;
                if (c == '[') ++depth;
                else if (c == ']' && --depth == 0) return json.substr(open, i - open + 1);
            }
            return {};
        };
        const auto v1 = extractViolationsArray(o1);
        const auto v3 = extractViolationsArray(o3);
        check(!v1.empty() && v1 == v3 &&
                  (o3.find("\"status\": \"complete\"") != std::string::npos ||
                   o3.find("\"status\":\"complete\"") != std::string::npos),
              "C-CR03 corrupt fallback recovers exact violations and complete status");
    }

    // 5. Modify include file -> new fingerprint -> miss + recomputed=1 + committed=1 (old entry untouched!)
    writeText(inc, "`define VAL 1'b0\n");
    std::string o4, e4;
    check(runCli(baseArgs, o4, e4) == 0, "C-CR03 modified include run rc=0");
    check(e4.find("[FPGA-STATIC-CACHE] event=miss reason=entry_not_found recomputed=1 committed=1") != std::string::npos,
          "C-CR03 modified include invalidates via new fingerprint: " + e4);
    check(listFiles(cacheDir).size() == 2, "C-CR03 modified include creates new entry while preserving old entry");

    // 6. Bypass mode (--export-hierarchy-xml) -> event=bypassed + recomputed=1 + committed=0
    {
        auto bypassArgs = baseArgs;
        bypassArgs.push_back("--export-hierarchy-xml");
        bypassArgs.push_back(fpga::core::pathToUtf8(tmp.path / "hier.xml"));
        std::string o5, e5;
        check(runCli(bypassArgs, o5, e5) == 0, "C-CR03 bypass mode rc=0");
        check(e5.find("[FPGA-STATIC-CACHE] event=bypassed") != std::string::npos &&
                  e5.find("recomputed=1 committed=0") != std::string::npos,
              "C-CR03 bypass mode emits bypassed+recomputed+committed=0: " + e5);
    }
}

// ============================================================================
// C-CR05: Rule Precision Fixes (A-9-1, R-7-1/A-7-1, R-13-9)
// ============================================================================
void testCr05RulePrecisionAndNoFalseNegatives() {
    using namespace fpga::analysis;
    auto analyze = [](const std::string& code) {
        AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        opts.enableYosysBackend = false;
        return Analyzer(opts).analyzeSource({"cr05_probe.v", fpga::core::HdlLanguage::Verilog, code});
    };
    auto countRule = [](const AnalysisResult& r, const std::string& id) {
        int n = 0;
        for (const auto& v : r.violations) {
            if (v.ruleId == id) ++n;
        }
        return n;
    };

    // 1. A-9-1 (GJB10157.8.8): Comparison/relational expressions as operands of && / || / !
    {
        const auto cleanCmp = analyze(R"(
module m_clean_cmp(input a, input [3:0] v, input [3:0] w, output o1, o2, o3, o4, o5);
    assign o1 = (a || v != 4'b0);
    assign o2 = (v == 4'd0 || w == 4'd1);
    assign o3 = (v < 4'd6 && v > 4'd0);
    assign o4 = !(v != 4'b0);
    assign o5 = (a || v <= w);
endmodule
)");
        check(countRule(cleanCmp, "GJB10157.8.8") == 0,
              "C-CR05 A-9-1 should-not-report: 1-bit relational/equality comparisons inside &&/||/!");

        const auto mustReportCmp = analyze(R"(
module m_bad_cmp(input clk, input a, input [3:0] v, input [3:0] w, output reg [3:0] q, output o1, o2);
    assign o1 = (!v != 4'b0);
    assign o2 = (v == 4'b0 && w);
    always @(posedge clk) begin
        q <= v && w;
    end
endmodule
)");
        check(countRule(mustReportCmp, "GJB10157.8.8") == 3,
              "C-CR05 A-9-1 should-report: !v != 4'b0, (v==0)&&w, and NBA q <= v && w all still caught");
    }

    // 2. R-7-1 (GJB10157.7.2.1) & cascading A-7-1 (GJB10157.7.2.3)
    {
        const auto cleanParam = analyze(R"(
module m_param_super #(parameter SUPPORT_SUPER = 1) (
    input [3:0] a, input [3:0] b, input sel,
    output reg [3:0] y, output reg [3:0] z
);
    reg t1;
    reg [3:0] t2;
    always @* begin
        if (SUPPORT_SUPER) begin
            t1 = sel;
            t2 = t1 ? a : b;
            y  = t2;
            z  = a;
        end else begin
            y  = b;
            z  = b;
        end
    end
endmodule
)");
        check(countRule(cleanParam, "GJB10157.7.2.1") == 0 && countRule(cleanParam, "GJB10157.7.2.3") == 0,
              "C-CR05 R-7-1/A-7-1 should-not-report: parameter-confined internal temporaries have 0 latch and 0 mixed-latch");

        const auto realLatchMixed = analyze(R"(
module m_real_latch(input sel, input [3:0] a, input [3:0] b, output reg [3:0] y, output reg [3:0] z);
    always @* begin
        if (sel) begin
            y = a;
            z = b;
        end else begin
            y = b;
        end
    end
endmodule
)");
        check(countRule(realLatchMixed, "GJB10157.7.2.1") == 1 && countRule(realLatchMixed, "GJB10157.7.2.3") == 1,
              "C-CR05 R-7-1/A-7-1 should-report: real runtime latch and mixed combinational target still reported");
    }

    // 3. R-13-9 (GJB10157.9.4.9): Blocking prefix temporaries vs missing external inputs
    {
        const auto cleanAlu = analyze(R"(
module m_alu_temp(input [1:0] op, input [3:0] a, input [3:0] b, output reg [3:0] y);
    reg [3:0] s1, s2;
    always @(op or a or b) begin
        s1 = 4'b0;
        s2 = 4'b0;
        case (op)
            2'b00: begin
                s1 = a;
                s2 = s1 + b;
                y  = s2;
            end
            default: y = a;
        endcase
    end
endmodule
)");
        check(countRule(cleanAlu, "GJB10157.9.4.9") == 0,
              "C-CR05 R-13-9 should-not-report: unconditionally initialized blocking-prefix temporaries");

        const auto missingInput = analyze(R"(
module m_alu_miss(input [3:0] a, input [3:0] b, output reg [3:0] y);
    reg [3:0] s1;
    always @(a) begin
        s1 = a;
        y  = s1 + b;
    end
endmodule
)");
        check(countRule(missingInput, "GJB10157.9.4.9") == 1,
              "C-CR05 R-13-9 should-report: real missing external input `b` still reported");
    }
}

} // namespace

int main() {
    testCr01CleanOverwriteZeroLeftovers();
    testCr01PostCommitBackupMutationsAndReplace();
    testCr01AllRemainingSyncPointsAndRollback();
    testCr04HardwareSha256Vectors();
    testCr03StaticCacheLiveEvidence();
    testCr05RulePrecisionAndNoFalseNegatives();

    if (gFailures != 0) {
        std::cerr << "m3_c_closure_r_tests FAILED with " << gFailures << " failure(s).\n";
        return 1;
    }
    std::cout << "m3_c_closure_r_tests PASSED (all C-CR01/C-CR03/C-CR04/C-CR05 checks green).\n";
    return 0;
}
