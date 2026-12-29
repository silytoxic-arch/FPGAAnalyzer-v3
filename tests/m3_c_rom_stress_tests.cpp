#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "cli/command_line.h"
#include "core/platform_path.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int gFailures = 0;

void check(bool cond, const std::string& label) {
    if (cond) {
        std::cout << "[M3-C02 PASS] " << label << "\n";
    } else {
        std::cerr << "[M3-C02 FAIL] " << label << "\n";
        ++gFailures;
    }
}

void writeText(const fs::path& p, const std::string& content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
}

std::string readText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

int runCliInCwd(const fs::path& cwd, const std::vector<std::string>& args,
                std::string* outText = nullptr, std::string* errText = nullptr) {
    const fs::path prev = fs::current_path();
    fs::current_path(cwd);
    std::ostringstream ossOut, ossErr;
    std::vector<std::string_view> argv;
    argv.reserve(args.size());
    for (const auto& a : args) argv.push_back(a);
    const int rc = fpga::cli::run(argv, ossOut, ossErr);
    fs::current_path(prev);
    if (outText) *outText = ossOut.str();
    if (errText) *errText = ossErr.str();
    return rc;
}

void buildMultiDirRomProject(const fs::path& root, int nDirs, int filesPerDir, bool duplicateNames) {
    for (int d = 0; d < nDirs; ++d) {
        std::ostringstream dss;
        dss << "pkg/d" << std::setw(3) << std::setfill('0') << d;
        const fs::path sd = root / dss.str();
        for (int f = 0; f < filesPerDir; ++f) {
            const int idx = d * filesPerDir + f;
            std::ostringstream mss, rss;
            mss << "m_" << std::setw(3) << std::setfill('0') << d << "_" << std::setw(2) << std::setfill('0') << f;
            if (duplicateNames) {
                rss << "init.hex";
            } else {
                rss << "rom_" << std::setw(3) << std::setfill('0') << idx << ".hex";
            }
            const fs::path romPath = sd / rss.str();
            if (!fs::exists(romPath)) {
                writeText(romPath, "01\n02\n");
            }
            writeText(sd / (mss.str() + ".v"),
                      "module " + mss.str() + "(input wire a, output wire [7:0] q);\n"
                      "  reg [7:0] ram [0:1];\n"
                      "  initial $readmemh(\"" + rss.str() + "\", ram);\n"
                      "  assign q = ram[a];\n"
                      "endmodule\n");
        }
    }
}

void test100DirsDuplicateAndUnique() {
    const fs::path root = fs::temp_directory_path() / "fpga_m3c_rom_stress_100";
    std::error_code ec;
    fs::remove_all(root, ec);

    // 1. 100 dirs x 2 files, duplicate "init.hex"
    const fs::path pDup = root / "dup100";
    buildMultiDirRomProject(pDup, 100, 2, true);
    for (int sampleDir : {0, 49, 99}) {
        std::ostringstream rel;
        rel << "pkg/d" << std::setw(3) << std::setfill('0') << sampleDir << "/init.hex";
        std::string err;
        const int rc = runCliInCwd(pDup, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                          "pkg", "-o", rel.str()}, nullptr, &err);
        check(rc == 2 && readText(pDup / rel.str()) == "01\n02\n",
              "100-dir duplicate ROM protects " + rel.str());
    }
    {
        const int rc = runCliInCwd(pDup, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                          "pkg", "-o", "safe_out.json"});
        check(rc == 0 && fs::exists(pDup / "safe_out.json"), "100-dir duplicate ROM allows safe_out.json");
    }

    // 2. 100 dirs x 2 files, unique "rom_000.hex".."rom_199.hex"
    const fs::path pUniq = root / "uniq100";
    buildMultiDirRomProject(pUniq, 100, 2, false);
    for (auto [d, idx] : std::vector<std::pair<int, int>>{{0, 0}, {50, 101}, {99, 199}}) {
        std::ostringstream rel;
        rel << "pkg/d" << std::setw(3) << std::setfill('0') << d << "/rom_" << std::setw(3) << std::setfill('0') << idx << ".hex";
        const int rc = runCliInCwd(pUniq, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                           "pkg", "-o", rel.str()});
        check(rc == 2 && readText(pUniq / rel.str()) == "01\n02\n",
              "100-dir unique ROM protects " + rel.str());
    }

    // 3. Missing-then-appears + same-name diff-content + cache invalidation + symlink alias + subdir + non-ASCII ROM
    const fs::path pEdge = root / "edge10";
    buildMultiDirRomProject(pEdge, 6, 1, true);
    // Add subdir ROM & non-ASCII ROM in d000 (use pathFromUtf8 for cross-platform UTF-8 on Windows MSVC!)
    writeText(pEdge / "pkg/d000/sub/nested.hex", "AA\nBB\n");
    writeText(pEdge / fpga::core::pathFromUtf8("pkg/d000/中文_rom.hex"), "CC\nDD\n");
    writeText(pEdge / "pkg/d000/extra.v",
              "module extra(input wire a, output wire [7:0] q);\n"
              "  reg [7:0] r1 [0:1]; reg [7:0] r2 [0:1]; reg [7:0] r3 [0:1];\n"
              "  initial $readmemh(\"sub/nested.hex\", r1);\n"
              "  initial $readmemh(\"中文_rom.hex\", r2);\n"
              "  initial $readmemh(\"late_appear.hex\", r3);\n"
              "  assign q = r1[a] ^ r2[a] ^ r3[a];\n"
              "endmodule\n");
    const fs::path cdir = root / "edge_cache";
    {
        const int rc1 = runCliInCwd(pEdge, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                            "--cache-dir", fpga::core::pathToUtf8(cdir), "pkg", "-o", "r1.json"});
        check(rc1 == 0, "Edge project cold cache build succeeds");
    }
    // Now create late_appear.hex in d003 -> must be discovered & protected, and invalidate static cache!
    writeText(pEdge / "pkg/d003/late_appear.hex", "55\n66\n");
    {
        const int rcBlk = runCliInCwd(pEdge, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                              "--cache-dir", fpga::core::pathToUtf8(cdir), "pkg", "-o", "pkg/d003/late_appear.hex"});
        check(rcBlk == 2 && readText(pEdge / "pkg/d003/late_appear.hex") == "55\n66\n",
              "Missing-then-appears ROM in secondary dir is immediately protected");
    }
    // Check subdir ROM and non-ASCII ROM protected
    {
        const int rcSub = runCliInCwd(pEdge, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                              "pkg", "-o", "pkg/d000/sub/nested.hex"});
        const int rcUtf = runCliInCwd(pEdge, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                              "pkg", "-o", "pkg/d000/中文_rom.hex"});
        check(rcSub == 2 && readText(pEdge / "pkg/d000/sub/nested.hex") == "AA\nBB\n", "Subdir ROM protected");
        check(rcUtf == 2 && readText(pEdge / fpga::core::pathFromUtf8("pkg/d000/中文_rom.hex")) == "CC\nDD\n", "Non-ASCII ROM protected");
    }
    // Directory symlink alias to d002
    const fs::path aliasDir = pEdge / "alias_d002";
    fs::create_directory_symlink(pEdge / "pkg/d002", aliasDir, ec);
    if (!ec) {
        const int rcAlias = runCliInCwd(pEdge, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                                "pkg", "-o", "alias_d002/init.hex"});
        check(rcAlias == 2 && readText(pEdge / "pkg/d002/init.hex") == "01\n02\n", "Directory symlink alias to ROM protected");
    }
    // Same-name different-content in cwd vs d000 + edit invalidates cache
    writeText(pEdge / "init.hex", "DE\nAD\n");
    {
        const int rcCwd = runCliInCwd(pEdge, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                              "--cache-dir", fpga::core::pathToUtf8(cdir), "pkg", "-o", "init.hex"});
        check(rcCwd == 2 && readText(pEdge / "init.hex") == "DE\nAD\n", "Same-name different-content cwd ROM protected");
        const int rc2 = runCliInCwd(pEdge, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                            "--cache-dir", fpga::core::pathToUtf8(cdir), "pkg", "-o", "r2.json"});
        writeText(pEdge / "pkg/d000/init.hex", "99\n88\n");
        const int rc3 = runCliInCwd(pEdge, {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
                                            "--cache-dir", fpga::core::pathToUtf8(cdir), "pkg", "-o", "r3.json"});
        check(rc2 == 0 && rc3 == 0 && readText(pEdge / "r2.json") != readText(pEdge / "r3.json"),
              "Editing secondary-dir ROM invalidates static cache cleanly");
    }

    fs::remove_all(root, ec);
}

} // namespace

int main() {
    test100DirsDuplicateAndUnique();
    if (gFailures == 0) {
        std::cout << "ALL M3-C02 ROM STRESS TESTS PASSED!\n";
        return 0;
    }
    std::cerr << "M3-C02 ROM STRESS TESTS FAILED: " << gFailures << " failure(s)\n";
    return 1;
}
