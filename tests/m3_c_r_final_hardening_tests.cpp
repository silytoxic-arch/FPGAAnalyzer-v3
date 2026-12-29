#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[RF FAIL] " << msg << "\n";
        ++g_failures;
    } else {
        std::cout << "[RF PASS] " << msg << "\n";
    }
}

std::string readText(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

void writeText(const fs::path& p, const std::string& s) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs << s;
}

int runCli(const std::vector<std::string>& args, std::string& out, std::string& err) {
    std::vector<std::string_view> views;
    views.reserve(args.size());
    for (const auto& a : args) views.emplace_back(a);
    std::ostringstream ossOut, ossErr;
    const int rc = fpga::cli::run(views, ossOut, ossErr);
    out = ossOut.str();
    err = ossErr.str();
    return rc;
}

struct ScopedTempDir {
    fs::path dir;
    explicit ScopedTempDir(const std::string& prefix) {
        dir = fs::temp_directory_path() / (prefix + "_" + std::to_string(std::rand()));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(dir, ec);
             !ec && it != fs::recursive_directory_iterator(); ++it) {
#ifdef _WIN32
            const auto w = it->path().wstring();
            const DWORD attrs = ::GetFileAttributesW(w.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) {
                ::SetFileAttributesW(w.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
            }
#else
            std::error_code pec;
            fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, pec);
#endif
        }
        fs::remove_all(dir, ec);
    }
};

std::size_t countHiddenTmpOrBak(const fs::path& dir) {
    std::size_t n = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string name = fpga::core::pathToUtf8(e.path().filename());
        if (name.find(".fpga_tmp_") != std::string::npos ||
            name.find(".fpga_bak_") != std::string::npos ||
            name.find(".fpga_eq_probe_") != std::string::npos) {
            ++n;
        }
    }
    return n;
}

std::vector<fs::path> findHiddenBackups(const fs::path& dir) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string name = fpga::core::pathToUtf8(e.path().filename());
        if (name.find(".fpga_bak_") != std::string::npos) {
            out.push_back(e.path());
        }
    }
    return out;
}

void testRF01BackupAndRollbackIntegrity() {
    std::cout << "--- M3-C-RF01: P0 Backup, Pre-Commit Identity & Verified Rollback ---\n";
    ScopedTempDir tmp("fpga_rf01");
    const fs::path topV = tmp.dir / "top.v";
    writeText(topV, "module top(input wire clk, input wire d, output reg q); always @(posedge clk) q = d; endmodule\n");

    // 1. Exact P0 counterexample: 0200 base.json + --write-baseline base.json --export-hierarchy-xml out -o out/file.json
    {
        const fs::path caseDir = tmp.dir / "p0_counterexample";
        fs::create_directories(caseDir);
        const fs::path baseJson = caseDir / "base.json";
        std::string out, err;
        const int rcSeed = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                   "--write-baseline", fpga::core::pathToUtf8(baseJson),
                                   fpga::core::pathToUtf8(topV)}, out, err);
        check(rcSeed == 0 && fs::is_regular_file(baseJson), "RF01 seed valid non-empty base.json");
        const std::string origBytes = readText(baseJson);
        check(!origBytes.empty(), "RF01 seeded base.json is non-empty");
        const auto origId = fpga::core::physicalFileIdentityKey(baseJson);

#ifndef _WIN32
        std::error_code pec;
        fs::permissions(baseJson, fs::perms::owner_write, fs::perm_options::replace, pec);
        check(!pec && ::access(baseJson.c_str(), W_OK) == 0 && ::access(baseJson.c_str(), R_OK) != 0,
              "RF01 base.json set to 0200 (writable, unreadable)");
#endif
        const int rcBug = runCli({"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                  "--write-baseline", fpga::core::pathToUtf8(baseJson),
                                  "--export-hierarchy-xml", fpga::core::pathToUtf8(caseDir / "out"),
                                  "-o", fpga::core::pathToUtf8(caseDir / "out/file.json"),
                                  fpga::core::pathToUtf8(topV)}, out, err);
        check(rcBug == 2, "RF01 P0 counterexample blocked with rc=2");
        check(!fs::exists(caseDir / "out"), "RF01 P0 counterexample leaves zero residual out dir/file");
        check(fpga::core::physicalFileIdentityKey(baseJson) == origId, "RF01 P0 base.json inode preserved");
#ifndef _WIN32
        const auto afterPerms = fs::status(baseJson, pec).permissions();
        check(afterPerms == fs::perms::owner_write, "RF01 P0 base.json 0200 permission preserved");
        fs::permissions(baseJson, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, pec);
#endif
        check(readText(baseJson) == origBytes, "RF01 P0 base.json original bytes 100% preserved (NEVER wiped)");
        check(countHiddenTmpOrBak(caseDir) == 0, "RF01 P0 leaves zero hidden temp/backup files");
    }

    // 2. Independent non-conflicting targets so Phase 1 precheck PASSES and Phase 3 fails mid-commit!
    //    Includes 0200 write-only file, normal readable non-empty file, and genuine 0-byte empty file!
    {
        const fs::path caseDir = tmp.dir / "mid_commit_0200_and_empty";
        fs::create_directories(caseDir);
        const fs::path woFile = caseDir / "writeonly.json";
        const fs::path normFile = caseDir / "normal.xml";
        const fs::path emptyFile = caseDir / "genuine_empty.json";
        const fs::path failTarget = caseDir / "trigger_fail.json";
        const fs::path lastTarget = caseDir / "never_created.json";

        const std::string woOrig = "{\"baseline\": \"ORIGINAL_WRITE_ONLY_480_PAYLOAD\"}\n";
        const std::string normOrig = "<orig>KEEP_ME</orig>\n";
        writeText(woFile, woOrig);
        writeText(normFile, normOrig);
        writeText(emptyFile, "");

        const auto woId = fpga::core::physicalFileIdentityKey(woFile);
        const auto normId = fpga::core::physicalFileIdentityKey(normFile);
        const auto emptyId = fpga::core::physicalFileIdentityKey(emptyFile);
#ifndef _WIN32
        std::error_code pec;
        fs::permissions(woFile, fs::perms::owner_write, fs::perm_options::replace, pec);
#endif
        std::string batchErr;
        {
            fpga::core::ScopedAtomicWriteFault inj(fpga::core::AtomicWriteFault::ReplaceFailure, failTarget);
            const bool ok = fpga::core::atomicWriteFilesBatch(
                {{"wo", woFile, "NEW_WO"},
                 {"norm", normFile, "NEW_NORM"},
                 {"empty", emptyFile, "NEW_EMPTY"},
                 {"fail", failTarget, "FAIL_HERE"},
                 {"last", lastTarget, "NEVER_WRITTEN"}},
                batchErr);
            check(!ok, "RF01 mid-commit ReplaceFailure returns false");
        }
        check(fpga::core::physicalFileIdentityKey(woFile) == woId, "RF01 0200 file rollback preserves exact original inode");
        check(fpga::core::physicalFileIdentityKey(normFile) == normId, "RF01 normal file rollback preserves exact original inode");
        check(fpga::core::physicalFileIdentityKey(emptyFile) == emptyId, "RF01 genuine empty file rollback preserves inode");
#ifndef _WIN32
        {
            std::error_code pec;
            check(fs::status(woFile, pec).permissions() == fs::perms::owner_write, "RF01 0200 file rollback preserves 0200 mode");
            fs::permissions(woFile, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, pec);
        }
#endif
        check(readText(woFile) == woOrig, "RF01 0200 file restored byte-for-byte after real mid-commit failure");
        check(readText(normFile) == normOrig, "RF01 normal non-empty file restored byte-for-byte");
        check(readText(emptyFile).empty() && fs::is_regular_file(emptyFile), "RF01 genuine empty file restored as 0-byte file");
        check(!fs::exists(failTarget) && !fs::exists(lastTarget), "RF01 uncommitted targets not created");
        check(countHiddenTmpOrBak(caseDir) == 0, "RF01 clean rollback leaves zero orphan temp/backup files");
    }

    // 3. BackupFailure, BackupShortRead, DiskFullOnWrite, ConcurrentTargetReplace -> abort BEFORE any commit
    for (const auto& [name, fault] : std::vector<std::pair<std::string, fpga::core::AtomicWriteFault>>{
             {"BackupFailure", fpga::core::AtomicWriteFault::BackupFailure},
             {"BackupShortRead", fpga::core::AtomicWriteFault::BackupShortRead},
             {"DiskFullOnWrite", fpga::core::AtomicWriteFault::DiskFullOnWrite},
             {"ConcurrentTargetReplace", fpga::core::AtomicWriteFault::ConcurrentTargetReplace}}) {
        const fs::path caseDir = tmp.dir / ("fault_" + name);
        fs::create_directories(caseDir);
        const fs::path f1 = caseDir / "t1.json";
        const fs::path f2 = caseDir / "t2.json";
        writeText(f1, "T1_ORIG\n");
        writeText(f2, "T2_ORIG\n");
        const auto id1 = fpga::core::physicalFileIdentityKey(f1);
        const auto id2 = fpga::core::physicalFileIdentityKey(f2);
        std::string err;
        {
            fpga::core::ScopedAtomicWriteFault inj(fault, f2);
            const bool ok = fpga::core::atomicWriteFilesBatch(
                {{"t1", f1, "T1_NEW"}, {"t2", f2, "T2_NEW"}}, err);
            check(!ok, "RF01 " + name + " aborts cleanly");
        }
        check(readText(f1) == "T1_ORIG\n" && fpga::core::physicalFileIdentityKey(f1) == id1,
              "RF01 " + name + " preserves t1 bytes and inode");
        check(readText(f2) == "T2_ORIG\n" && fpga::core::physicalFileIdentityKey(f2) == id2,
              "RF01 " + name + " preserves t2 bytes and inode");
        check(countHiddenTmpOrBak(caseDir) == 0, "RF01 " + name + " leaves zero orphan files");
    }

    // 4. Hardlink & Symlink preservation across mid-commit rollback!
    {
        const fs::path caseDir = tmp.dir / "hardlink_symlink_rb";
        fs::create_directories(caseDir);
        const fs::path f1 = caseDir / "hl_target.json";
        const fs::path hl = caseDir / "hl_sibling.json";
        const fs::path realDest = caseDir / "real_dest.txt";
        const fs::path symTarget = caseDir / "sym_target.json";
        const fs::path fFail = caseDir / "fail_last.json";
        writeText(f1, "HARDLINK_ORIG_DATA\n");
        writeText(realDest, "SYMLINK_DEST_DATA\n");
        std::error_code ec;
        fs::create_hard_link(f1, hl, ec);
        const bool hlOk = !ec;
        fs::create_symlink(realDest, symTarget, ec);
        const bool symOk = !ec;

        const auto hlOrigId = fpga::core::physicalFileIdentityKey(f1);
        std::vector<fpga::core::StagedFileWrite> writes{{"hl", f1, "NEW_HL"}};
        if (symOk) writes.push_back({"sym", symTarget, "NEW_SYM"});
        writes.push_back({"last", fFail, "FAIL_LAST"});

        std::string err;
        {
            fpga::core::ScopedAtomicWriteFault inj(fpga::core::AtomicWriteFault::ReplaceFailure, fFail);
            const bool ok = fpga::core::atomicWriteFilesBatch(writes, err);
            check(!ok, "RF01 last-target ReplaceFailure returns false");
        }
        check(readText(f1) == "HARDLINK_ORIG_DATA\n" && fpga::core::physicalFileIdentityKey(f1) == hlOrigId,
              "RF01 hardlink target restored with exact original inode");
        if (hlOk) {
            check(fpga::core::physicalFileIdentityKey(f1) == fpga::core::physicalFileIdentityKey(hl),
                  "RF01 hardlink relationship between target and sibling preserved after rollback");
        }
        if (symOk) {
            std::error_code lsEc, rlEc;
            const auto lst = fs::symlink_status(symTarget, lsEc);
            check(!lsEc && lst.type() == fs::file_type::symlink &&
                  fs::read_symlink(symTarget, rlEc) == realDest,
                  "RF01 symlink target restored as original symlink after rollback");
            check(readText(realDest) == "SYMLINK_DEST_DATA\n", "RF01 symlink destination file untouched");
        }
    }

    // 5. Unrecoverable rollback failure: MUST report real failure count AND preserve sole backup (NEVER delete!)
    {
        const fs::path caseDir = tmp.dir / "rollback_failure_preserve";
        fs::create_directories(caseDir);
        const fs::path f1 = caseDir / "precious.json";
        const fs::path f2 = caseDir / "f2.json";
        const std::string precious = "PRECIOUS_ORIGINAL_CONTENT_DO_NOT_LOSE\n";
        writeText(f1, precious);
        std::string err;
        {
            fpga::core::ScopedAtomicWriteFault injCommit(fpga::core::AtomicWriteFault::ReplaceFailure, f2);
            fpga::core::ScopedRollbackFailureFault injRb(f1);
            const bool ok = fpga::core::atomicWriteFilesBatch(
                {{"f1", f1, "NEW_F1"}, {"f2", f2, "NEW_F2"}}, err);
            check(!ok, "RF01 rollback failure returns false");
        }
        check(err.find("回退失败 1 项") != std::string::npos,
              "RF01 rollback failure reports real non-zero rollbackFailCount=1 (never claims 0)");
        check(err.find("保留备份") != std::string::npos,
              "RF01 rollback failure provides recovery path guidance");
        const auto baks = findHiddenBackups(caseDir);
        check(baks.size() == 1 && readText(baks.front()) == precious,
              "RF01 rollback failure preserves sole backup with 100% original bytes (NEVER deletes)");
    }
}

void testRF02ConflictsAndSpecialFiles() {
    std::cout << "--- M3-C-RF02: Parent/Child Conflicts, Volume Equivalence & Special Files ---\n";
    ScopedTempDir tmp("fpga_rf02");
    const fs::path topV = tmp.dir / "top.v";
    writeText(topV, "module top(input wire a, output wire y); assign y = a; endmodule\n");

    // 1. out vs out/file.json in BOTH forward and reverse order -> rc=2, zero residual out dir/file
    for (int rev = 0; rev < 2; ++rev) {
        const fs::path d = tmp.dir / (rev == 0 ? "pc_fwd" : "pc_rev");
        fs::create_directories(d);
        std::string out, err;
        const fs::path pA = rev == 0 ? (d / "out") : (d / "out/file.json");
        const fs::path pB = rev == 0 ? (d / "out/file.json") : (d / "out");
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "--export-hierarchy-xml", fpga::core::pathToUtf8(pA),
                               "-o", fpga::core::pathToUtf8(pB),
                               fpga::core::pathToUtf8(topV)}, out, err);
        check(rc == 2 && !fs::exists(d / "out"),
              std::string("RF02 out vs out/file.json (") + (rev == 0 ? "fwd" : "rev") + ") blocked rc=2 with zero residue");
    }

    // 2. Probe actual volume equivalences: ASCII case, Kelvin U+212A, NFC vs NFD
    const fs::path vdir = tmp.dir / "vol_probe";
    fs::create_directories(vdir);
    writeText(vdir / "Report.probe", "V\n");
    const bool volCaseInsens = fs::exists(vdir / "report.probe");
    writeText(vdir / fpga::core::pathFromUtf8("\xe2\x84\xaa.probe"), "V\n");
    const bool volKelvinEquiv = fs::exists(vdir / "K.probe");
    writeText(vdir / fpga::core::pathFromUtf8("caf\xc3\xa9.probe"), "V\n"); // NFC
    const bool volNfcNfdEquiv = fs::exists(vdir / fpga::core::pathFromUtf8("cafe\xcc\x81.probe")); // NFD
    std::cout << "[RF INFO] Volume case_insensitive=" << volCaseInsens
              << " kelvin_equiv=" << volKelvinEquiv
              << " nfc_nfd_equiv=" << volNfcNfdEquiv << "\n";

    // 2a. Uncreated Report.out vs report.out
    {
        const fs::path d = tmp.dir / "uncreated_case";
        fs::create_directories(d);
        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "--export-hierarchy-xml", fpga::core::pathToUtf8(d / "Report.out"),
                               "-o", fpga::core::pathToUtf8(d / "report.out"),
                               fpga::core::pathToUtf8(topV)}, out, err);
        if (volCaseInsens) {
            check(rc == 2 && !fs::exists(d / "Report.out") && !fs::exists(d / "report.out"),
                  "RF02 uncreated Report.out vs report.out blocked on case-insensitive volume");
        } else {
            check(rc == 0 && fs::is_regular_file(d / "Report.out") && fs::is_regular_file(d / "report.out"),
                  "RF02 uncreated Report.out vs report.out both succeed on case-sensitive volume");
        }
    }

    // 2b. Uncreated K.xml vs U+212A.xml
    {
        const fs::path d = tmp.dir / "uncreated_kelvin";
        fs::create_directories(d);
        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "--export-hierarchy-xml", fpga::core::pathToUtf8(d / "K.xml"),
                               "-o", fpga::core::pathToUtf8(d / fpga::core::pathFromUtf8("\xe2\x84\xaa.xml")),
                               fpga::core::pathToUtf8(topV)}, out, err);
        if (volKelvinEquiv) {
            check(rc == 2 && !fs::exists(d / "K.xml"),
                  "RF02 uncreated K.xml vs Kelvin.xml blocked on Kelvin-folding volume");
        } else {
            check(rc == 0 && fs::is_regular_file(d / "K.xml") &&
                  fs::is_regular_file(d / fpga::core::pathFromUtf8("\xe2\x84\xaa.xml")),
                  "RF02 uncreated K.xml vs Kelvin.xml both succeed when distinct on volume");
        }
    }

    // 2c. Uncreated NFC vs NFD
    {
        const fs::path d = tmp.dir / "uncreated_nfc_nfd";
        fs::create_directories(d);
        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "--export-hierarchy-xml", fpga::core::pathToUtf8(d / fpga::core::pathFromUtf8("caf\xc3\xa9.out")),
                               "-o", fpga::core::pathToUtf8(d / fpga::core::pathFromUtf8("cafe\xcc\x81.out")),
                               fpga::core::pathToUtf8(topV)}, out, err);
        if (volNfcNfdEquiv) {
            check(rc == 2 && !fs::exists(d / fpga::core::pathFromUtf8("caf\xc3\xa9.out")),
                  "RF02 uncreated NFC vs NFD blocked on normalizing volume");
        } else {
            check(rc == 0, "RF02 uncreated NFC vs NFD allowed when distinct on volume");
        }
    }

    // 3. Valid distinct outputs ALL succeed simultaneously (report + baseline + hierarchy XML + ruleset)
    {
        const fs::path d = tmp.dir / "valid_all_four";
        fs::create_directories(d / "dirA");
        fs::create_directories(d / "dirB");
        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "--export-hierarchy-xml", fpga::core::pathToUtf8(d / "dirA/same.out"),
                               "-o", fpga::core::pathToUtf8(d / "dirB/same.out"),
                               "--write-baseline", fpga::core::pathToUtf8(d / "base.json"),
                               "--export-ruleset", fpga::core::pathToUtf8(d / "rules.json"),
                               fpga::core::pathToUtf8(topV)}, out, err);
        check(rc == 0 &&
              readText(d / "dirA/same.out").find("<DesignHierarchy") != std::string::npos &&
              readText(d / "dirB/same.out").find("\"summary\"") != std::string::npos &&
              readText(d / "base.json").find("fpga-lint-baseline") != std::string::npos &&
              readText(d / "rules.json").find("\"rules\"") != std::string::npos,
              "RF02 four distinct outputs (including same-basename in distinct dirs) all succeed with valid payloads");
    }

    // 4. Symlink + `..` parent-child conflict & dangling symlink alias
    {
        const fs::path d = tmp.dir / "symlink_dotdot_conflict";
        fs::create_directories(d / "real/sub");
        std::error_code ec;
        fs::create_directory_symlink(d / "real/sub", d / "alias", ec);
        if (!ec) {
            std::string out, err;
            const int rc = runCli({"--format", "json", "--fail-on", "none",
                                   "--export-hierarchy-xml", fpga::core::pathToUtf8(d / "alias/../out"),
                                   "-o", fpga::core::pathToUtf8(d / "real/out/file.json"),
                                   fpga::core::pathToUtf8(topV)}, out, err);
            check(rc == 2 && !fs::exists(d / "real/out"),
                  "RF02 symlink + .. parent-child conflict blocked rc=2 with zero residue");
        }
        fs::create_symlink(d / "real/nonexistent.out", d / "dangling_link", ec);
        if (!ec) {
            std::string out, err;
            const int rc = runCli({"--format", "json", "--fail-on", "none",
                                   "--export-hierarchy-xml", fpga::core::pathToUtf8(d / "dangling_link"),
                                   "-o", fpga::core::pathToUtf8(d / "real/nonexistent.out"),
                                   fpga::core::pathToUtf8(topV)}, out, err);
            check(rc == 2, "RF02 dangling symlink vs its target path blocked rc=2");
        }
    }

    // 5. Special files: POSIX FIFO & UNIX domain socket (non-blocking, untouched); Win32 reserved device & trailing dot/space
#ifndef _WIN32
    {
        const fs::path d = tmp.dir / "special_files";
        fs::create_directories(d);
        const fs::path fifoP = d / "dummy.fifo";
        check(::mkfifo(fifoP.c_str(), 0600) == 0, "RF02 created dummy FIFO");
        std::string out, err;
        const int rcFifo = runCli({"--format", "json", "--fail-on", "none",
                                   "-o", fpga::core::pathToUtf8(fifoP),
                                   fpga::core::pathToUtf8(topV)}, out, err);
        struct stat stF{};
        check(rcFifo == 2 && ::lstat(fifoP.c_str(), &stF) == 0 && S_ISFIFO(stF.st_mode),
              "RF02 FIFO rejected non-blockingly with rc=2 and remains FIFO");

        const fs::path sockP = d / "d.sock";
        const int sfd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (sfd >= 0) {
            struct sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            const std::string sp = sockP.string();
            if (sp.size() < sizeof(addr.sun_path)) {
                std::strncpy(addr.sun_path, sp.c_str(), sizeof(addr.sun_path) - 1);
                if (::bind(sfd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
                    const int rcSock = runCli({"--format", "json", "--fail-on", "none",
                                               "-o", fpga::core::pathToUtf8(sockP),
                                               fpga::core::pathToUtf8(topV)}, out, err);
                    struct stat stS{};
                    check(rcSock == 2 && ::lstat(sockP.c_str(), &stS) == 0 && S_ISSOCK(stS.st_mode),
                          "RF02 UNIX socket rejected non-blockingly with rc=2 and remains socket");
                }
            }
            ::close(sfd);
        }
        // Read-only /dev/null character device check (never write to real device!)
        std::string devErr;
        check(!fpga::core::checkTargetWritablePrecheck("/dev/null", devErr),
              "RF02 character device /dev/null rejected in precheck without writing");
    }
#else
    {
        std::string devErr;
        check(!fpga::core::checkTargetWritablePrecheck("NUL", devErr), "RF02 Win32 NUL device rejected");
        check(!fpga::core::checkTargetWritablePrecheck("CON", devErr), "RF02 Win32 CON device rejected");
        const fs::path d = tmp.dir / "win_trailing";
        fs::create_directories(d);
        std::string cReason;
        check(fpga::core::checkOutputPathPairConflict(d / "rep.json", d / "rep.json.", cReason),
              "RF02 Win32 trailing dot alias detected as conflict");
        check(fpga::core::checkOutputPathPairConflict(d / "rep.json", d / "rep.json ", cReason),
              "RF02 Win32 trailing space alias detected as conflict");
    }
#endif
}

void testRF03DirEnumInterruptionAndCacheIsolation() {
    std::cout << "--- M3-C-RF03: ROM Directory Enumeration Interruption & v8 Cache Isolation ---\n";
    ScopedTempDir tmp("fpga_rf03");
    const fs::path pkg = tmp.dir / "pkg";
    for (int i = 0; i < 6; ++i) {
        const fs::path d = pkg / ("d" + std::to_string(i));
        fs::create_directories(d);
        if (i == 0) {
            writeText(d / "m0.v",
                      "module m0(input wire clk, output reg [7:0] q);\n"
                      "  reg [7:0] mem1 [0:3]; reg [7:0] mem2 [0:3]; reg [7:0] mem3 [0:3];\n"
                      "  initial $readmemh(\"rom_hex.hex\", mem1);\n"
                      "  initial $readmemb(\"rom_bin.bin\", mem2);\n"
                      "  initial $readmemh(\"sub/nested.hex\", mem3);\n"
                      "  always @(posedge clk) q <= mem1[0] ^ mem2[0] ^ mem3[0];\n"
                      "endmodule\n");
        } else {
            writeText(d / ("m" + std::to_string(i) + ".v"),
                      "module m" + std::to_string(i) + "(input wire a, output wire y); assign y = a; endmodule\n");
        }
    }
    // Put multiple dummy files + target ROMs in d3 so partial enumeration stops BEFORE seeing all ROMs!
    const fs::path d3 = pkg / "d3";
    writeText(d3 / "a_pad_1.txt", "1");
    writeText(d3 / "b_pad_2.txt", "2");
    writeText(d3 / "c_pad_3.txt", "3");
    writeText(d3 / "rom_hex.hex", "AA\nBB\nCC\nDD\n");
    writeText(d3 / "rom_bin.bin", "00000001\n00000010\n00000011\n00000100\n");
    writeText(d3 / "sub/nested.hex", "11\n22\n33\n44\n");

    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";

    // Test all 4 error injection modes on d3 (including FailOnLastIncrement where it == end && dirEc != 0!)
    struct EnumCase {
        std::string label;
        fpga::core::DirEnumFaultMode mode;
        std::size_t step;
    };
    const std::vector<EnumCase> cases = {
        {"StartFailure", fpga::core::DirEnumFaultMode::StartFailure, 0},
        {"FailAfterFirstEntry", fpga::core::DirEnumFaultMode::FailAfterStep, 1},
        {"FailMidDir", fpga::core::DirEnumFaultMode::FailAfterStep, 2},
        {"FailOnLastIncrement_EndWithEc", fpga::core::DirEnumFaultMode::FailOnLastIncrement, 0},
    };

    for (const auto& tc : cases) {
        fpga::core::ScopedDirEnumFault dirFault(tc.mode, d3, tc.step);
        const auto disc = fpga::analysis::discoverProtectedInputsAndDependencies({pkg}, opts);
        check(disc.incomplete, "RF03 " + tc.label + " marks discovery incomplete=true");
        check(fpga::core::findProtectedPathCollision(d3 / "rom_hex.hex", disc.protectedFiles).has_value(),
              "RF03 " + tc.label + " falls back to OS probe and protects rom_hex.hex ($readmemh)");
        check(fpga::core::findProtectedPathCollision(d3 / "rom_bin.bin", disc.protectedFiles).has_value(),
              "RF03 " + tc.label + " falls back to OS probe and protects rom_bin.bin ($readmemb)");
        check(fpga::core::findProtectedPathCollision(d3 / "sub/nested.hex", disc.protectedFiles).has_value(),
              "RF03 " + tc.label + " protects sub/nested.hex");

        // CLI must block overwriting rom_hex.hex with rc=2!
        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "-o", fpga::core::pathToUtf8(d3 / "rom_hex.hex"),
                               fpga::core::pathToUtf8(pkg)}, out, err);
        check(rc == 2 && readText(d3 / "rom_hex.hex") == "AA\nBB\nCC\nDD\n",
              "RF03 " + tc.label + " CLI blocks overwriting rom_hex.hex (rc=2, untouched)");
    }

    // Normal clean end: complete=true (incomplete=false), ROMs protected, valid output succeeds, static cache builds & invalidates!
    {
        const auto discClean = fpga::analysis::discoverProtectedInputsAndDependencies({pkg}, opts);
        check(!discClean.incomplete, "RF03 clean enumeration reports incomplete=false");
        check(fpga::core::findProtectedPathCollision(d3 / "rom_hex.hex", discClean.protectedFiles).has_value() &&
              fpga::core::findProtectedPathCollision(d3 / "rom_bin.bin", discClean.protectedFiles).has_value(),
              "RF03 clean enumeration protects both $readmemh and $readmemb ROMs");

        const fs::path cacheDir = tmp.dir / "v8_cache";
        const fs::path safeOut = tmp.dir / "safe_out.json";
        std::string out, err;
        const int rc1 = runCli({"--format", "json", "--fail-on", "none",
                                "--cache-dir", fpga::core::pathToUtf8(cacheDir),
                                "-o", fpga::core::pathToUtf8(safeOut),
                                fpga::core::pathToUtf8(pkg)}, out, err);
        check(rc1 == 0 && fs::is_regular_file(safeOut), "RF03 clean run with v8 cache succeeds");

        // Warm cache hit STILL protects ROM target
        const int rcBlk = runCli({"--format", "json", "--fail-on", "none",
                                  "--cache-dir", fpga::core::pathToUtf8(cacheDir),
                                  "-o", fpga::core::pathToUtf8(d3 / "rom_hex.hex"),
                                  fpga::core::pathToUtf8(pkg)}, out, err);
        check(rcBlk == 2 && readText(d3 / "rom_hex.hex") == "AA\nBB\nCC\nDD\n",
              "RF03 warm v8 cache hit protects rom_hex.hex");
    }
}

} // namespace

int main() {
    testRF01BackupAndRollbackIntegrity();
    testRF02ConflictsAndSpecialFiles();
    testRF03DirEnumInterruptionAndCacheIsolation();
    if (g_failures == 0) {
        std::cout << "ALL M3-C-R-FINAL HARDENING TESTS PASSED!\n";
        return 0;
    }
    std::cerr << "M3-C-R-FINAL HARDENING TESTS FAILED: " << g_failures << " failure(s).\n";
    return 1;
}
