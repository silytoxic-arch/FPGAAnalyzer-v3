#include "analysis/analyzer.h"
#include "analysis/yosys_backend.h"
#include "core/platform_path.h"
#include "report/report_writer.h"

#include <chrono>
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
#endif

namespace {

int gFailures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

bool isStrictValidUtf8(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80) { ++i; continue; }
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= s.size() || (static_cast<unsigned char>(s[i + 1]) & 0xC0) != 0x80) return false;
            i += 2; continue;
        }
        if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 >= s.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0 && b1 < 0xA0) return false;
            if (b0 == 0xED && b1 >= 0xA0) return false;
            i += 3; continue;
        }
        if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 >= s.size()) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0 && b1 < 0x90) return false;
            if (b0 == 0xF4 && b1 > 0x8F) return false;
            i += 4; continue;
        }
        return false;
    }
    return true;
}

std::filesystem::path makeTempDir(const std::string& tag) {
    const auto base = std::filesystem::temp_directory_path() /
        ("fpga_m05rf_unit_" + tag + "_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(base);
    return base;
}

void writeBytes(const std::filesystem::path& p, std::string_view s) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

std::optional<std::filesystem::path> locateTestYosys() {
    if (const char* env = std::getenv("FPGA_TEST_YOSYS_PATH"); env && env[0] != '\0') {
        const auto p = fpga::core::pathFromUtf8(env);
        if (std::filesystem::is_regular_file(p)) return p;
    }
    const std::filesystem::path bundled =
        std::filesystem::path(FPGA_SOURCE_DIR) /
        "releases/FPGA-HDL-Static-Analyzer-3.2.0-macOS-arm64/FPGA HDL Static Analyzer.app/Contents/Resources/tools/yosys";
    if (std::filesystem::is_regular_file(bundled)) return bundled;
    return fpga::analysis::findYosysExecutable(std::nullopt);
}

void testF01_Utf8SafeErrorAndJsonOutput(const std::filesystem::path& yosysExe) {
    using namespace fpga::analysis;
    const auto root = makeTempDir("f01_utf8");

    // 1. Real Yosys + long Chinese path at 3 byte-alignment offsets + ROM recovery
    for (int pad = 0; pad < 3; ++pad) {
        std::string dirName(static_cast<std::size_t>(pad), 'p');
        for (int k = 0; k < 8; ++k) dirName += "中文路径测试目录_";
        const auto chDir = root / fpga::core::pathFromUtf8(dirName);
        const auto vf = chDir / fpga::core::pathFromUtf8("中文设计顶层_缺少只读存储器.v");
        const auto rom = chDir / fpga::core::pathFromUtf8("缺失中文ROM.hex");
        writeBytes(vf,
                   "module rom_ch(input wire clk, output reg [7:0] q);\n"
                   "  reg [7:0] mem [0:1];\n"
                   "  initial $readmemh(\"" + fpga::core::pathToGenericUtf8(rom) + "\", mem);\n"
                   "  always @(posedge clk) q <= mem[0];\n"
                   "endmodule\n");
        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = true;
        o.yosysPath = yosysExe;
        const auto res = Analyzer(o).analyzePaths({vf});
        check(res.yosysBackendRequested && !res.yosysBackendExecuted && res.yosysBackendState == "failed",
              "F01 pad=" + std::to_string(pad) + " reports failed");
        check(isStrictValidUtf8(res.yosysBackendStatus),
              "F01 pad=" + std::to_string(pad) + " yosysBackendStatus is strict valid UTF-8");
        check(res.yosysBackendStatus.find("Can not open") != std::string::npos ||
              res.yosysBackendStatus.find("ERROR:") != std::string::npos,
              "F01 pad=" + std::to_string(pad) + " preserves actual failure reason: " + res.yosysBackendStatus);
        std::ostringstream js, tx;
        fpga::report::writeJson(res, js);
        fpga::report::writeText(res, tx);
        check(isStrictValidUtf8(js.str()), "F01 pad=" + std::to_string(pad) + " full JSON is strict valid UTF-8");
        check(isStrictValidUtf8(tx.str()), "F01 pad=" + std::to_string(pad) + " full text is strict valid UTF-8");

        // Restore ROM -> recovers to succeeded!
        // Note: MinGW yosys.exe uses CP_ACP for $readmemh literals on non-UTF8 Windows locales;
        // verify recovery using ASCII short dir path inside the exact same Chinese directory & Chinese .v file.
#ifdef _WIN32
        if (GetACP() != CP_UTF8) {
            const auto asciiRom = chDir / "rom_rec.hex";
            writeBytes(asciiRom, "AA\n55\n");
            wchar_t sbuf[4096]{};
            const DWORD slen = GetShortPathNameW(asciiRom.wstring().c_str(), sbuf, 4096);
            const std::string romArg = (slen > 0 && slen < 4096)
                ? fpga::core::pathToGenericUtf8(std::filesystem::path(sbuf))
                : fpga::core::pathToGenericUtf8(asciiRom);
            writeBytes(vf,
                       "module rom_ch(input wire clk, output reg [7:0] q);\n"
                       "  reg [7:0] mem [0:1];\n"
                       "  initial $readmemh(\"" + romArg + "\", mem);\n"
                       "  always @(posedge clk) q <= mem[0];\n"
                       "endmodule\n");
        } else {
            writeBytes(rom, "AA\n55\n");
        }
#else
        writeBytes(rom, "AA\n55\n");
#endif
        const auto rec = Analyzer(o).analyzePaths({vf});
        check(rec.yosysBackendExecuted && rec.yosysBackendState == "succeeded",
              "F01 pad=" + std::to_string(pad) + " recovers to succeeded after ROM restored");
    }

#ifndef _WIN32
    // 2. Invalid raw bytes injected into BOTH error-keyword line and fallback first line
    {
        const auto vf = root / "simple.v";
        writeBytes(vf, "module simple(input wire a, output wire y); assign y = a; endmodule\n");
        const auto errWrap = root / "bad_utf8_err.sh";
        writeBytes(errWrap,
                   "#!/bin/sh\n"
                   "printf '中文前缀\\377\\200ERROR: 中文原因\\344\\270无法打开ROM\\n' >&2\n"
                   "exit 1\n");
        ::chmod(errWrap.c_str(), 0700);
        const auto fbWrap = root / "bad_utf8_fb.sh";
        writeBytes(fbWrap,
                   "#!/bin/sh\n"
                   "printf '备用中文首行\\377\\376尾部\\344\\270说明\\n' >&2\n"
                   "exit 1\n");
        ::chmod(fbWrap.c_str(), 0700);

        for (const auto& [name, w] : std::vector<std::pair<std::string, std::filesystem::path>>{
                 {"keyword_line", errWrap}, {"fallback_line", fbWrap}}) {
            AnalysisOptions o;
            o.standardId = "GJB10157-2021";
            o.enableYosysBackend = true;
            o.yosysPath = w;
            const auto res = Analyzer(o).analyzePaths({vf});
            check(!res.yosysBackendExecuted && res.yosysBackendState == "failed",
                  "F01 invalid-byte " + name + " reports failed");
            check(isStrictValidUtf8(res.yosysBackendStatus),
                  "F01 invalid-byte " + name + " sanitized status is strict UTF-8");
            check(res.yosysBackendStatus.find("中文") != std::string::npos,
                  "F01 invalid-byte " + name + " preserves legal Chinese characters");
            std::ostringstream js;
            fpga::report::writeJson(res, js);
            check(isStrictValidUtf8(js.str()), "F01 invalid-byte " + name + " JSON is strict UTF-8");
        }
    }
#endif

    // 3. Direct jsonString hardening against raw invalid UTF-8 in AnalysisResult
    {
        AnalysisResult raw;
        raw.yosysBackendRequested = true;
        raw.yosysBackendExecuted = false;
        raw.yosysBackendState = "failed";
        raw.yosysBackendStatus = std::string("中文") + "\xE4\xB8" + "截断" + "\xFF\x80";
        std::ostringstream js;
        fpga::report::writeJson(raw, js);
        check(isStrictValidUtf8(js.str()), "F01 writeJson directly sanitizes raw invalid UTF-8 bytes");
        check(js.str().find("中文") != std::string::npos && js.str().find("截断") != std::string::npos,
              "F01 writeJson preserves legal Chinese while replacing bad bytes");
    }

    std::filesystem::remove_all(root);
}

void testF02_TrailingJunkAndStrictJsonEnd(const std::filesystem::path& yosysExe) {
#ifndef _WIN32
    using namespace fpga::analysis;
    const auto root = makeTempDir("f02_eof");
    const auto vf = root / "valid_mod.v";
    writeBytes(vf, "module valid_mod(input wire clk, input wire d, output reg q); always @(posedge clk) q <= d; endmodule\n");

    // Produce a real valid RTLIL JSON once using real bundled Yosys
    const auto validJsonPath = root / "real_valid.json";
    {
        const auto probeWrap = root / "capture_valid.sh";
        writeBytes(probeWrap,
                   "#!/bin/sh\n"
                   "DIR=\"$(dirname \"$3\")\"\n"
                   "\"" + fpga::core::pathToUtf8(yosysExe) + "\" \"$@\"\n"
                   "RC=$?\n"
                   "if [ -f \"$DIR/design.json\" ]; then cp \"$DIR/design.json\" \"" +
                   fpga::core::pathToUtf8(validJsonPath) + "\"; fi\n"
                   "exit $RC\n");
        ::chmod(probeWrap.c_str(), 0700);
        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = true;
        o.yosysPath = probeWrap;
        const auto cap = Analyzer(o).analyzePaths({vf});
        check(cap.yosysBackendExecuted && std::filesystem::is_regular_file(validJsonPath),
              "F02 captured real valid RTLIL JSON");
    }
    std::ifstream ifs(validJsonPath, std::ios::binary);
    const std::string validBytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    check(!validBytes.empty(), "F02 real valid JSON non-empty");

    struct PayloadCase {
        std::string name;
        std::string bytes;
        bool expectSuccess;
    };
    const std::vector<PayloadCase> cases{
        {"valid_exact", validBytes, true},
        {"valid_trailing_json_ws", validBytes + " \t\r\n  ", true},
        {"trailing_garbage", validBytes + "garbage", false},
        {"trailing_second_object", validBytes + " {\"modules\":{}}", false},
        {"trailing_nul", validBytes + std::string("\0", 1), false},
        {"trailing_nul_plus_garbage", validBytes + std::string("\0garbage", 8), false},
        {"trailing_binary", validBytes + std::string("\xFF\xFE\x01", 3), false},
        {"trailing_nonjson_vt", validBytes + std::string("\v", 1), false},
        {"trailing_nonjson_ff", validBytes + std::string("\f", 1), false},
        {"trailing_nonjson_nbsp", validBytes + std::string("\xC2\xA0", 2), false},
        {"zero_bytes", "", false},
        {"corrupt_nonempty", "{BROKEN", false},
        {"truncated", "{\"creator\":\"yosys\",\"modules\":{\"m\":{", false},
        {"empty_obj", "{}", false},
        {"null_modules", "{\"creator\":\"yosys\",\"modules\":null}", false},
        {"empty_modules", "{\"creator\":\"yosys\",\"modules\":{}}", false},
    };

    for (const auto& tc : cases) {
        const auto pf = root / ("pl_" + tc.name + ".json");
        writeBytes(pf, tc.bytes);
        const auto wrap = root / ("fk_" + tc.name + ".sh");
        writeBytes(wrap,
                   "#!/bin/sh\n"
                   "DIR=\"$(dirname \"$3\")\"\n"
                   "cp \"" + fpga::core::pathToUtf8(pf) + "\" \"$DIR/design.json\"\n"
                   "exit 0\n");
        ::chmod(wrap.c_str(), 0700);
        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = true;
        o.yosysPath = wrap;
        const auto res = Analyzer(o).analyzePaths({vf});
        const bool ok = tc.expectSuccess
            ? (res.yosysBackendExecuted && res.yosysBackendState == "succeeded")
            : (!res.yosysBackendExecuted && res.yosysBackendState == "failed");
        check(ok, "F02 case '" + tc.name + "' expected=" + (tc.expectSuccess ? "succeeded" : "failed") +
                  " got=" + res.yosysBackendState + " (" + res.yosysBackendStatus + ")");
        std::ostringstream js;
        fpga::report::writeJson(res, js);
        check(isStrictValidUtf8(js.str()), "F02 case '" + tc.name + "' emits strict UTF-8 JSON");
    }

    // Recovery back to real Yosys succeeds
    {
        AnalysisOptions o;
        o.standardId = "GJB10157-2021";
        o.enableYosysBackend = true;
        o.yosysPath = yosysExe;
        const auto rec = Analyzer(o).analyzePaths({vf});
        check(rec.yosysBackendExecuted && rec.yosysBackendState == "succeeded",
              "F02 recovery to real Yosys succeeds");
    }

    std::filesystem::remove_all(root);
#else
    (void)yosysExe;
#endif
}

} // namespace

int main() {
    const auto yosys = locateTestYosys();
    if (!yosys) {
        std::cerr << "[FAIL] Could not locate Yosys executable\n";
        return 1;
    }
    testF01_Utf8SafeErrorAndJsonOutput(*yosys);
    testF02_TrailingJunkAndStrictJsonEnd(*yosys);

    if (gFailures == 0) {
        std::cout << "ALL M0.5-R FINAL PATCH UNIT TESTS PASSED\n";
        return 0;
    }
    std::cerr << "M0.5-R FINAL PATCH UNIT TESTS FAILED: " << gFailures << " failure(s)\n";
    return 1;
}
