#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"

#include <cstdlib>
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
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    } else {
        std::cout << "[PASS] " << msg << "\n";
    }
}

std::string readText(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

void writeText(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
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

void buildMultiDirRomProject(const fs::path& pkg,
                             int numDirs,
                             const std::string& readmemCall,
                             const std::string& actualHexRelInD1,
                             const std::string& hexContent) {
    std::error_code ec;
    fs::remove_all(pkg, ec);
    fs::create_directories(pkg);
    for (int i = 0; i < numDirs; ++i) {
        const fs::path d = pkg / ("d" + std::to_string(i));
        fs::create_directories(d);
        if (i == 0) {
            writeText(d / "m0.v",
                      "module m0(input wire clk, output reg [7:0] q);\n"
                      "  reg [7:0] mem [0:3];\n"
                      "  initial " + readmemCall + ";\n"
                      "  always @(posedge clk) q <= mem[0];\n"
                      "endmodule\n");
        } else {
            writeText(d / ("m" + std::to_string(i) + ".v"),
                      "module m" + std::to_string(i) + "(input wire a, output wire y); assign y = a; endmodule\n");
        }
    }
    if (!actualHexRelInD1.empty()) {
        writeText(pkg / "d1" / fpga::core::pathFromUtf8(actualHexRelInD1), hexContent);
    }
}

void testR01UnicodeAndRomProtection() {
    std::cout << "--- M3-C-R01: Unicode ROM Identity, Fallback & Static Cache Isolation ---\n";
    ScopedTempDir tmp("fpga_m3cr_r01");

    // 1. Probe whether this volume treats U+212A (Kelvin) and U+004B ('K') as the same physical file
    const fs::path probeDir = tmp.dir / "vol_probe";
    fs::create_directories(probeDir);
    const fs::path kelvinProbe = probeDir / fpga::core::pathFromUtf8("\xe2\x84\xaa.hex");
    const fs::path asciiProbe = probeDir / "K.hex";
    writeText(kelvinProbe, "PROBE\n");
    const auto idKelvin = fpga::core::physicalFileIdentityKey(kelvinProbe);
    const auto idAscii = fpga::core::physicalFileIdentityKey(asciiProbe);
    const bool volEquivKelvin = idKelvin.has_value() && idAscii.has_value() && (*idKelvin == *idAscii);
    std::cout << "[INFO] Volume U+212A<->U+004B equivalence: " << (volEquivKelvin ? "true" : "false") << "\n";

    // Also probe ASCII case-insensitivity ('K.hex' vs 'k.hex') using an explicit ASCII file
    // (critical on Windows NTFS where U+212A != 'K' so asciiProbe above does not exist!)
    const fs::path caseProbeDir = tmp.dir / "vol_case_probe";
    fs::create_directories(caseProbeDir);
    const fs::path upperCaseProbe = caseProbeDir / "K.hex";
    const fs::path lowerCaseProbe = caseProbeDir / "k.hex";
    writeText(upperCaseProbe, "CASE_PROBE\n");
    const auto idUpperCase = fpga::core::physicalFileIdentityKey(upperCaseProbe);
    const auto idLowerCase = fpga::core::physicalFileIdentityKey(lowerCaseProbe);
    const bool volCaseInsensitive = idUpperCase.has_value() && idLowerCase.has_value() && (*idUpperCase == *idLowerCase);
    std::cout << "[INFO] Volume ASCII case-insensitive: " << (volCaseInsensitive ? "true" : "false") << "\n";

    // 2. Test 3, 4, 5, 10 dirs with Kelvin U+212A file and ASCII K.hex reference
    const std::string origRom = "AA\nBB\nCC\nDD\n";
    for (int ndirs : {3, 4, 5, 10}) {
        const fs::path pkg = tmp.dir / ("kelvin_" + std::to_string(ndirs) + "d");
        buildMultiDirRomProject(pkg, ndirs, "$readmemh(\"K.hex\", mem)", "\xe2\x84\xaa.hex", origRom);
        const fs::path kelvinFile = pkg / "d1" / fpga::core::pathFromUtf8("\xe2\x84\xaa.hex");
        const auto origId = fpga::core::physicalFileIdentityKey(kelvinFile);

        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "-o", fpga::core::pathToUtf8(kelvinFile),
                               fpga::core::pathToUtf8(pkg)}, out, err);
        if (volEquivKelvin) {
            check(rc == 2, "R01 Kelvin U+212A protected at " + std::to_string(ndirs) + " dirs (rc=2)");
            check(readText(kelvinFile) == origRom, "R01 Kelvin U+212A content untouched at " + std::to_string(ndirs) + " dirs");
            check(fpga::core::physicalFileIdentityKey(kelvinFile) == origId,
                  "R01 Kelvin U+212A physical identity preserved at " + std::to_string(ndirs) + " dirs");
        } else {
            // Even when volume does not fold Kelvin to K, non-ASCII entry triggers fallback cleanly without crash
            check(rc == 0 || rc == 1 || rc == 2,
                  "R01 Kelvin distinct file handled cleanly at " + std::to_string(ndirs) + " dirs");
        }

        // Case alias test (k.hex vs K.hex) at 4 & 10 dirs
        const fs::path pkgCase = tmp.dir / ("case_" + std::to_string(ndirs) + "d");
        buildMultiDirRomProject(pkgCase, ndirs, "$readmemh(\"K.hex\", mem)", "k.hex", origRom);
        const fs::path lowerFile = pkgCase / "d1" / "k.hex";
        std::string outC, errC;
        const int rcC = runCli({"--format", "json", "--fail-on", "none",
                                "-o", fpga::core::pathToUtf8(lowerFile),
                                fpga::core::pathToUtf8(pkgCase)}, outC, errC);
        if (volCaseInsensitive) {
            check(rcC == 2 && readText(lowerFile) == origRom,
                  "R01 case-alias k.hex protected at " + std::to_string(ndirs) + " dirs");
        } else {
            check(rcC == 0, "R01 case-sensitive distinct k.hex allowed at " + std::to_string(ndirs) + " dirs");
        }
    }

    // 3. $readmemb + subdirectory ROM + absent-then-appears + static cache invalidation & old v6 isolation
    {
        const fs::path pkg = tmp.dir / "cache_lifecycle_5d";
        const fs::path cacheDir = tmp.dir / "static_cache";
        const fs::path safeOut = tmp.dir / "safe_out.json";
        const std::string targetName = volEquivKelvin ? "\xe2\x84\xaa.hex" : "K.hex";

        // Absent initially -> cold cache build
        buildMultiDirRomProject(pkg, 5, "$readmemb(\"K.hex\", mem)", "", "");
        std::string out0, err0;
        const int rc0 = runCli({"--cache-dir", fpga::core::pathToUtf8(cacheDir),
                                "--format", "json", "--fail-on", "none",
                                "-o", fpga::core::pathToUtf8(safeOut),
                                fpga::core::pathToUtf8(pkg)}, out0, err0);
        check(rc0 == 0, "R01 absent ROM cold run succeeds");

        // Now ROM appears in d1!
        const fs::path romFile = pkg / "d1" / fpga::core::pathFromUtf8(targetName);
        writeText(romFile, "10101010\n01010101\n");
        std::string out1, err1;
        const int rc1 = runCli({"--cache-dir", fpga::core::pathToUtf8(cacheDir),
                                "--format", "json", "--fail-on", "none",
                                "-o", fpga::core::pathToUtf8(romFile),
                                fpga::core::pathToUtf8(pkg)}, out1, err1);
        check(rc1 == 2 && readText(romFile) == "10101010\n01010101\n",
              "R01 absent-then-appears ROM blocks overwrite even with prior absent cache");

        // Safe cold run with ROM present -> records dep in v7 cache
        std::string out2, err2;
        const int rc2 = runCli({"--cache-dir", fpga::core::pathToUtf8(cacheDir),
                                "--format", "json", "--fail-on", "none",
                                "-o", fpga::core::pathToUtf8(safeOut),
                                fpga::core::pathToUtf8(pkg)}, out2, err2);
        check(rc2 == 0, "R01 present ROM cold static cache build succeeds");

        // Verify hot hit STILL protects ROM
        std::string out3, err3;
        const int rc3 = runCli({"--cache-dir", fpga::core::pathToUtf8(cacheDir),
                                "--format", "json", "--fail-on", "none",
                                "-o", fpga::core::pathToUtf8(romFile),
                                fpga::core::pathToUtf8(pkg)}, out3, err3);
        check(rc3 == 2 && readText(romFile) == "10101010\n01010101\n",
              "R01 warm static cache hit still protects ROM target");

        // Count cache files before ROM edit, then modify ROM -> must produce new cache entry (invalidation!)
        std::size_t filesBeforeEdit = 0;
        for (const auto& _ : fs::directory_iterator(cacheDir)) { (void)_; ++filesBeforeEdit; }
        writeText(romFile, "11110000\n00001111\n");
        std::string out4, err4;
        const int rc4 = runCli({"--cache-dir", fpga::core::pathToUtf8(cacheDir),
                                "--format", "json", "--fail-on", "none",
                                "-o", fpga::core::pathToUtf8(safeOut),
                                fpga::core::pathToUtf8(pkg)}, out4, err4);
        std::size_t filesAfterEdit = 0;
        for (const auto& _ : fs::directory_iterator(cacheDir)) { (void)_; ++filesAfterEdit; }
        check(rc4 == 0 && filesAfterEdit > filesBeforeEdit,
              "R01 modifying ROM invalidates static cache and creates fresh v7 entry");
    }

    // 4. Subdirectory ROM (`sub/rom.hex`) at 5 dirs
    {
        const fs::path pkg = tmp.dir / "subdir_rom_5d";
        buildMultiDirRomProject(pkg, 5, "$readmemh(\"sub/rom.hex\", mem)", "sub/rom.hex", "DE\nAD\n");
        const fs::path subRom = pkg / "d1/sub/rom.hex";
        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "-o", fpga::core::pathToUtf8(subRom),
                               fpga::core::pathToUtf8(pkg)}, out, err);
        check(rc == 2 && readText(subRom) == "DE\nAD\n", "R01 subdirectory ROM protected at 5 dirs");
    }

#ifndef _WIN32
    // 5. Directory enumeration failure fallback (unreadable source dir on POSIX)
    if (::geteuid() != 0) {
        const fs::path pkg = tmp.dir / "unreadable_dir_5d";
        buildMultiDirRomProject(pkg, 5, "$readmemh(\"K.hex\", mem)", "K.hex", "11\n22\n");
        const fs::path extraUnreadable = pkg / "d3";
        fs::permissions(extraUnreadable, fs::perms::none, fs::perm_options::replace);
        const fs::path existingFile = tmp.dir / "existing_target.json";
        writeText(existingFile, "KEEP_ME\n");
        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "-o", fpga::core::pathToUtf8(existingFile),
                               fpga::core::pathToUtf8(pkg / "d0/m0.v"),
                               fpga::core::pathToUtf8(pkg / "d1/m1.v"),
                               fpga::core::pathToUtf8(pkg / "d2/m2.v"),
                               fpga::core::pathToUtf8(extraUnreadable / "m3.v")}, out, err);
        fs::permissions(extraUnreadable, fs::perms::owner_all, fs::perm_options::replace);
        check(rc == 2 && readText(existingFile) == "KEEP_ME\n",
              "R01 unreadable directory (0000) status failure fails closed and protects existing file");

        // Execute-only directory (0111): file stat succeeds so d3 enters extraSourceResourceDirs,
        // while directory_iterator(d3) fails with EACCES inside ensureSecondaryDirIndex()!
        fs::permissions(extraUnreadable, fs::perms::owner_exec, fs::perm_options::replace);
        std::string out2, err2;
        const int rc2 = runCli({"--format", "json", "--fail-on", "none",
                                "-o", fpga::core::pathToUtf8(existingFile),
                                fpga::core::pathToUtf8(pkg / "d0/m0.v"),
                                fpga::core::pathToUtf8(pkg / "d1/m1.v"),
                                fpga::core::pathToUtf8(pkg / "d2/m2.v"),
                                fpga::core::pathToUtf8(extraUnreadable / "m3.v")}, out2, err2);
        fs::permissions(extraUnreadable, fs::perms::owner_all, fs::perm_options::replace);
        check(rc2 == 2 && readText(existingFile) == "KEEP_ME\n",
              "R01 execute-only directory (0111) enumeration failure in secondary index fails closed");
    }
#endif
}

void testR02MultiTargetAndEffectivePermissions() {
    std::cout << "--- M3-C-R02: Multi-Target Staged Commit & Effective Write Permissions ---\n";
    ScopedTempDir tmp("fpga_m3cr_r02");
    const fs::path topV = tmp.dir / "top.v";
    writeText(topV, "module top(input wire a, output wire y); assign y = a; endmodule\n");

    // 1. Multi-target last-conflict: writable existing XML + ruleset + read-only report -> ZERO partial writes!
    {
        const fs::path xmlOut = tmp.dir / "hier_existing.xml";
        const fs::path rsOut = tmp.dir / "rs_new.json";
        const fs::path roRep = tmp.dir / "report_ro.json";
        writeText(xmlOut, "ORIG_XML\n");
        writeText(roRep, "ORIG_RO_REP\n");
#ifdef _WIN32
        ::SetFileAttributesW(roRep.wstring().c_str(), FILE_ATTRIBUTE_READONLY);
#else
        ::chmod(roRep.c_str(), 0444);
#endif
        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "--export-hierarchy-xml", fpga::core::pathToUtf8(xmlOut),
                               "--export-ruleset", fpga::core::pathToUtf8(rsOut),
                               "-o", fpga::core::pathToUtf8(roRep),
                               fpga::core::pathToUtf8(topV)}, out, err);
        check(rc == 2, "R02 multi-target last-conflict (read-only -o) returns rc=2");
        check(readText(xmlOut) == "ORIG_XML\n", "R02 existing XML untouched when -o is read-only");
        check(!fs::exists(rsOut), "R02 new ruleset NOT created when -o is read-only");
        check(readText(roRep) == "ORIG_RO_REP\n", "R02 read-only report untouched");
#ifdef _WIN32
        const DWORD attrs = ::GetFileAttributesW(roRep.wstring().c_str());
        check((attrs & FILE_ATTRIBUTE_READONLY) != 0, "R02 Windows READONLY attribute preserved");
        ::SetFileAttributesW(roRep.wstring().c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
#else
        struct stat st{};
        ::lstat(roRep.c_str(), &st);
        check((st.st_mode & 0777) == 0444, "R02 POSIX 0444 mode preserved without chmod");
        ::chmod(roRep.c_str(), 0644);
#endif
    }

    // 2. Multi-target first-conflict: read-only XML + writable report -> ZERO partial writes!
    {
        const fs::path roXml = tmp.dir / "hier_ro.xml";
        const fs::path okRep = tmp.dir / "report_ok.json";
        writeText(roXml, "ORIG_RO_XML\n");
        writeText(okRep, "ORIG_OK_REP\n");
#ifdef _WIN32
        ::SetFileAttributesW(roXml.wstring().c_str(), FILE_ATTRIBUTE_READONLY);
#else
        ::chmod(roXml.c_str(), 0444);
#endif
        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "--export-hierarchy-xml", fpga::core::pathToUtf8(roXml),
                               "-o", fpga::core::pathToUtf8(okRep),
                               fpga::core::pathToUtf8(topV)}, out, err);
        check(rc == 2 && readText(roXml) == "ORIG_RO_XML\n" && readText(okRep) == "ORIG_OK_REP\n",
              "R02 multi-target first-conflict leaves all targets untouched");
#ifdef _WIN32
        ::SetFileAttributesW(roXml.wstring().c_str(), FILE_ATTRIBUTE_NORMAL);
#else
        ::chmod(roXml.c_str(), 0644);
#endif
    }

#ifndef _WIN32
    // 3. POSIX 0464 (owner read-only, group writable, current user is owner -> access(W_OK) == -1)
    if (::geteuid() != 0) {
        const fs::path p0464 = tmp.dir / "owner_ro_0464.json";
        const fs::path xmlCompanion = tmp.dir / "xml_0464_companion.xml";
        writeText(p0464, "ORIG_0464\n");
        writeText(xmlCompanion, "ORIG_COMPANION\n");
        ::chmod(p0464.c_str(), 0464);
        check(::access(p0464.c_str(), W_OK) != 0, "R02 fixture sanity: access(0464, W_OK) != 0 for owner");

        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "--export-hierarchy-xml", fpga::core::pathToUtf8(xmlCompanion),
                               "-o", fpga::core::pathToUtf8(p0464),
                               fpga::core::pathToUtf8(topV)}, out, err);
        struct stat st{};
        ::lstat(p0464.c_str(), &st);
        check(rc == 2, "R02 0464 owner-ro/group-rw returns rc=2");
        check(readText(p0464) == "ORIG_0464\n" && (st.st_mode & 0777) == 0464,
              "R02 0464 content and mode strictly preserved");
        check(readText(xmlCompanion) == "ORIG_COMPANION\n",
              "R02 companion XML untouched when -o is 0464");

        // Symlink pointing to 0464 target
        const fs::path symTo0464 = tmp.dir / "sym_to_0464.json";
        fs::create_symlink(p0464, symTo0464);
        std::string outS, errS;
        const int rcS = runCli({"--format", "json", "--fail-on", "none",
                                "-o", fpga::core::pathToUtf8(symTo0464),
                                fpga::core::pathToUtf8(topV)}, outS, errS);
        check(rcS == 2 && fs::is_symlink(symTo0464) && readText(p0464) == "ORIG_0464\n",
              "R02 symlink pointing to 0464 rejected without modifying link or target");

        ::chmod(p0464.c_str(), 0644);

        // Non-writable parent directory (0555)
        const fs::path roParent = tmp.dir / "ro_parent";
        fs::create_directories(roParent);
        ::chmod(roParent.c_str(), 0555);
        std::string outP, errP;
        const int rcP = runCli({"--format", "json", "--fail-on", "none",
                                "--export-hierarchy-xml", fpga::core::pathToUtf8(xmlCompanion),
                                "-o", fpga::core::pathToUtf8(roParent / "new_report.json"),
                                fpga::core::pathToUtf8(topV)}, outP, errP);
        ::chmod(roParent.c_str(), 0755);
        check(rcP == 2 && readText(xmlCompanion) == "ORIG_COMPANION\n" && !fs::exists(roParent / "new_report.json"),
              "R02 non-writable parent dir blocks before writing companion XML");
    }
#endif

    // 4. Same-name files in different directories succeed
    {
        const fs::path outA = tmp.dir / "dir_a/out.txt";
        const fs::path outB = tmp.dir / "dir_b/out.txt";
        std::string out, err;
        const int rc = runCli({"--format", "json", "--fail-on", "none",
                               "--export-hierarchy-xml", fpga::core::pathToUtf8(outA),
                               "-o", fpga::core::pathToUtf8(outB),
                               fpga::core::pathToUtf8(topV)}, out, err);
        check(rc == 0 && fs::is_regular_file(outA) && fs::is_regular_file(outB),
              "R02 same-basename outputs in distinct directories succeed");
    }

    // 5. Mid-commit fault injection rollback test (atomicWriteFilesBatch)
    {
        const fs::path f1 = tmp.dir / "batch_f1_existing.txt";
        const fs::path f2 = tmp.dir / "batch_f2_fail.txt";
        const fs::path f3 = tmp.dir / "batch_f3_new.txt";
        writeText(f1, "F1_ORIG\n");
        writeText(f2, "F2_ORIG\n");
        std::vector<fpga::core::StagedFileWrite> batch{
            {"target1", f1, "F1_NEW\n"},
            {"target2", f2, "F2_NEW\n"},
            {"target3", f3, "F3_NEW\n"},
        };
        std::string batchErr;
        bool ok = false;
        {
            fpga::core::ScopedAtomicWriteFault inject(fpga::core::AtomicWriteFault::ReplaceFailure, f2);
            ok = fpga::core::atomicWriteFilesBatch(batch, batchErr);
        }
        check(!ok, "R02 mid-commit ReplaceFailure on target2 returns false");
        check(readText(f1) == "F1_ORIG\n", "R02 mid-commit failure rolls back already-committed target1");
        check(readText(f2) == "F2_ORIG\n", "R02 mid-commit failure leaves target2 untouched");
        check(!fs::exists(f3), "R02 mid-commit failure does not create target3");
        // Verify zero leftover .fpga_tmp_ files
        std::size_t tempLeftovers = 0;
        for (const auto& e : fs::directory_iterator(tmp.dir)) {
            if (fpga::core::pathToUtf8(e.path().filename()).find(".fpga_tmp_") != std::string::npos) {
                ++tempLeftovers;
            }
        }
        check(tempLeftovers == 0, "R02 mid-commit rollback leaves zero orphan temp files");
    }
}

} // namespace

int main() {
    testR01UnicodeAndRomProtection();
    testR02MultiTargetAndEffectivePermissions();
    if (g_failures > 0) {
        std::cerr << "M3-C-R hardening tests FAILED: " << g_failures << " failure(s).\n";
        return 1;
    }
    std::cout << "ALL M3-C-R hardening tests PASSED.\n";
    return 0;
}
