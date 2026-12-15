#include "analysis/analyzer.h"
#include "analysis/report_diff.h"
#include "analysis/ruleset_io.h"
#include "analysis/yosys_backend.h"
#include "core/mini_json.h"
#include "core/platform_path.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace fpga;

namespace {

struct CaseRecord {
    std::string id;
    std::string status;
    std::string detail;
};

int gFailures = 0;
std::vector<CaseRecord> gRecords;

void reportStatus(std::string_view id, std::string_view status, std::string_view detail) {
    gRecords.push_back(CaseRecord{std::string(id), std::string(status), std::string(detail)});
    std::cout << "[M3A_STATUS] " << id << " | " << status << " | " << detail << "\n";
    if (status == "FAIL") {
        ++gFailures;
    }
}

void checkCase(std::string_view id, bool cond, std::string_view detail) {
    reportStatus(id, cond ? "PASS" : "FAIL", detail);
}

std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out.push_back(static_cast<char>(c)); break;
        }
    }
    return out;
}

void writeFile(const fs::path& p, std::string_view content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    f.flush();
}

[[maybe_unused]] std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

struct TempGuard {
    fs::path root;
    std::vector<fs::path> junctions;
    explicit TempGuard(const std::string& tag) {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() / ("fpga_m3a_ut_" + tag + "_" + std::to_string(nonce));
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
    }
    ~TempGuard() {
        std::error_code ec;
        for (auto it = junctions.rbegin(); it != junctions.rend(); ++it) {
            fs::remove(*it, ec);
        }
        // Clear read-only flags if any test set them
        for (const auto& ent : fs::recursive_directory_iterator(root, ec)) {
            if (ec) break;
            std::error_code pec;
            fs::permissions(ent.path(), fs::perms::owner_all, fs::perm_options::add, pec);
        }
        fs::remove_all(root, ec);
    }
};

#ifdef _WIN32
bool createWindowsJunction(const fs::path& linkPath, const fs::path& targetPath) {
    const std::string cmd = "cmd /C mklink /J \"" + core::pathToUtf8(linkPath) + "\" \"" +
                            core::pathToUtf8(targetPath) + "\" >NUL 2>&1";
    return std::system(cmd.c_str()) == 0;
}

std::string quoteWinArg(const std::string& a) {
    std::string q = "\"";
    std::size_t bs = 0;
    for (char c : a) {
        if (c == '\\') {
            ++bs;
        } else if (c == '"') {
            q.append(bs * 2 + 1, '\\');
            q.push_back('"');
            bs = 0;
        } else {
            q.append(bs, '\\');
            q.push_back(c);
            bs = 0;
        }
    }
    q.append(bs * 2, '\\');
    q.push_back('"');
    return q;
}
#endif

// ============================================================================
// M3-A06: JSON-01..10 (Shared C++ mini_json + Rust-ON/OFF parity)
// ============================================================================
void runJsonMatrix() {
    std::cout << "\n=== M3-A06 JSON / Unicode Matrix (JSON-01..10) ===\n";

    // JSON-01: Report diff UTF-8 vs \uXXXX equivalence
    {
        const std::string utf8Rep = R"({"schemaVersion":5,"violations":[{"ruleId":"A-1-1","severity":"info","file":"rtl/时钟模块.v","line":1,"message":"建议采用标准文件头。"}]})";
        const std::string escRep = R"({"schemaVersion":5,"violations":[{"ruleId":"A-1-1","severity":"info","file":"rtl/\u65f6\u949f\u6a21\u5757.v","line":1,"message":"\u5efa\u8bae\u91c7\u7528\u6807\u51c6\u6587\u4ef6\u5934\u3002"}]})";
        const auto a = analysis::parsePreviousJsonReportText(utf8Rep);
        const auto b = analysis::parsePreviousJsonReportText(escRep);
        const bool ok = a.errors.empty() && b.errors.empty() &&
                        a.violations.size() == 1 && b.violations.size() == 1 &&
                        a.violations[0].file == b.violations[0].file &&
                        a.violations[0].message == b.violations[0].message;
        checkCase("JSON-01", ok, "Report diff UTF-8 vs \\uXXXX decodes identically");
    }

    // JSON-02: Ruleset JSON multiline whitespace + \uXXXX + UTF-8
    {
        TempGuard tg("json02");
        const fs::path rsPath = tg.root / "ruleset.json";
        writeFile(rsPath,
                  "{\n  \"name\" : \"\\u822a\\u5929\\u89c4\\u5219\\u96c6\",\n  \"standard\" : \"GJB10157-2021\",\n  \"mandatoryOnly\" : true,\n  \"rules\" : {\n    \"R-7-1\" : { \"enabled\" : true, \"severity\" : \"critical\" },\n    \"A-1-1\" : { \"enabled\" : false }\n  }\n}\n");
        std::string err;
        const auto parsed = analysis::loadRulesetFile(rsPath, &err);
        const bool ok = parsed.has_value() && err.empty() &&
                        parsed->name == "航天规则集" &&
                        parsed->standardId == "GJB10157-2021" &&
                        parsed->mandatoryOnly &&
                        parsed->rules.size() == 2;
        checkCase("JSON-02", ok, "Ruleset JSON multiline whitespace and Unicode escapes");
    }

    // JSON-03: UTF-16 surrogate pair (\uD83D\uDE80 -> U+1F680 UTF-8 F0 9F 9A 80)
    {
        const auto r = core::parseJson(R"({"emoji":"\uD83D\uDE80","han":"\u4e2d\u6587"})");
        const auto* emoji = r.ok() ? r.value->field("emoji") : nullptr;
        const auto* han = r.ok() ? r.value->field("han") : nullptr;
        const bool ok = emoji && emoji->asString() && *emoji->asString() == "\xF0\x9F\x9A\x80" &&
                        han && han->asString() && *han->asString() == "中文";
        checkCase("JSON-03", ok, "UTF-16 surrogate pair \\uD83D\\uDE80 decoded to 4-byte UTF-8");
    }

    // JSON-04: Lone high/low surrogates & invalid pair rejected
    {
        const auto r1 = core::parseJson(R"({"bad":"\uD800"})");
        const auto r2 = core::parseJson(R"({"bad":"\uDC00"})");
        const auto r3 = core::parseJson(R"({"bad":"\uD800\u0041"})");
        checkCase("JSON-04", !r1.ok() && !r2.ok() && !r3.ok(), "Lone and malformed UTF-16 surrogates rejected");
    }

    // JSON-05: Standard escapes valid & unknown escape \q rejected
    {
        const auto rOk = core::parseJson(R"({"s":"a\"b\\c\/d\be\ff\ng\rh\ti"})");
        const auto rBad = core::parseJson(R"({"s":"\q"})");
        const auto* sField = rOk.ok() ? rOk.value->field("s") : nullptr;
        const bool ok = sField && sField->asString() &&
                        *sField->asString() == std::string("a\"b\\c/d\be\ff\ng\rh\ti") &&
                        !rBad.ok();
        checkCase("JSON-05", ok, "Standard JSON escapes decoded and illegal \\q escape rejected");
    }

    // JSON-06: Invalid raw UTF-8 byte sequence rejected
    {
        std::string badUtf8 = "{\"k\":\"";
        badUtf8.push_back(static_cast<char>(0xC0));
        badUtf8.push_back(static_cast<char>(0xAF));
        badUtf8 += "\"}";
        const auto r1 = core::parseJson(badUtf8);
        std::string badFF = "{\"k\":\"";
        badFF.push_back(static_cast<char>(0xFF));
        badFF += "\"}";
        const auto r2 = core::parseJson(badFF);
        checkCase("JSON-06", !r1.ok() && !r2.ok(), "Invalid raw UTF-8 byte sequences rejected");
    }

    // JSON-07: Trailing garbage rejected
    {
        const auto r = core::parseJson(R"({"a":1} trailing)");
        checkCase("JSON-07", !r.ok(), "Trailing garbage after valid JSON root rejected");
    }

    // JSON-08: Excessive nesting depth (>256) rejected without stack overflow
    {
        std::string deep(300, '[');
        deep.append(300, ']');
        const auto r = core::parseJson(deep);
        checkCase("JSON-08", !r.ok(), "Nesting depth >256 rejected safely without crash");
    }

    // JSON-09: Yosys RTLIL JSON with Unicode \uXXXX src path
    {
        const std::string rtlil = R"({
            "creator": "Yosys 0.71",
            "modules": {
                "u_mod": {
                    "attributes": {"src": "rtl/\u65f6\u949f\u6a21\u5757.v:1.1"},
                    "ports": {"q": {"direction": "output", "bits": [2]}},
                    "netnames": {"q": {"bits": [2]}},
                    "cells": {
                        "$latch": {
                            "type": "$dlatch",
                            "attributes": {"src": "rtl/\u65f6\u949f\u6a21\u5757.v:12.1"},
                            "port_directions": {"Q": "output"},
                            "connections": {"Q": [2]}
                        }
                    }
                }
            }
        })";
        analysis::AnalysisOptions opts;
        opts.standardId = "GJB10157-2021";
        analysis::AnalysisResult res;
        const auto rep = analysis::analyzeRtlilJson(rtlil, opts, res);
        const bool ok = rep.executed && !res.violations.empty() &&
                        core::pathToGenericUtf8(res.violations[0].file) == "rtl/时钟模块.v" &&
                        res.violations[0].line == 12;
        checkCase("JSON-09", ok, "Yosys RTLIL JSON Unicode \\uXXXX src path decoded identically");
    }

    // JSON-10: Malformed report JSON & malformed ruleset rejected cleanly
    {
        TempGuard tg("json10");
        const fs::path badRsPath = tg.root / "bad_ruleset.json";
        writeFile(badRsPath, "{\"rules\":\"not_an_object\"}");
        const auto badRep = analysis::parsePreviousJsonReportText("{\"violations\":[BROKEN");
        std::string rErr;
        const auto badRules = analysis::loadRulesetFile(badRsPath, &rErr);
        checkCase("JSON-10", !badRep.errors.empty() && !badRules.has_value() && !rErr.empty(),
                  "Malformed report JSON and ruleset JSON rejected cleanly");
    }
}

// ============================================================================
// M3-A03: WID-01..12 (Windows Physical File Identity & Dedup)
// ============================================================================
std::size_t runLatchDedupCheck(const fs::path& existingPath, const fs::path& rtlilPath) {
    analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    analysis::AnalysisResult res;
    analysis::Violation existing;
    existing.ruleId = "GJB10157.7.2.1";
    existing.severity = analysis::Severity::Error;
    existing.file = existingPath;
    existing.line = 2;
    existing.message = "native latch";
    res.violations.push_back(existing);

    const std::string srcEsc = jsonEscape(core::pathToGenericUtf8(rtlilPath));
    const std::string rtlil =
        "{\"creator\":\"Yosys\",\"modules\":{\"m\":{\"attributes\":{\"src\":\"" + srcEsc + ":1.1\"},"
        "\"ports\":{},\"netnames\":{\"q\":{\"bits\":[2]}},\"cells\":{"
        "\"$l\":{\"type\":\"$dlatch\",\"attributes\":{\"src\":\"" + srcEsc + ":2.1\"},"
        "\"port_directions\":{\"Q\":\"output\"},\"connections\":{\"Q\":[2]}}}}}}";
    const auto rep = analysis::analyzeRtlilJson(rtlil, opts, res);
    if (!rep.executed) return 999;
    return res.violations.size();
}

void runFileIdentityMatrix() {
    std::cout << "\n=== M3-A03 File Physical Identity Dedup Matrix (WID-01..12) ===\n";
    TempGuard tg("wid");
    const fs::path dirA = tg.root / "dir_a";
    const fs::path dirB = tg.root / "dir_b";
    const fs::path fileA = dirA / "ctrl.v";
    const fs::path fileB = dirB / "ctrl.v";
    writeFile(fileA, "module a; endmodule\n");
    writeFile(fileB, "module b; endmodule\n");

    // WID-01: Case alias of same file
    {
        const fs::path upperA = dirA / "CTRL.V";
        std::error_code ec;
        const bool sameFs = fs::equivalent(fileA, upperA, ec);
        if (sameFs && !ec) {
            checkCase("WID-01", runLatchDedupCheck(fileA, upperA) == 1,
                      "Case alias of same physical file deduplicates to 1");
        } else {
            reportStatus("WID-01", "NOT_APPLICABLE", "Case-sensitive filesystem (CTRL.V != ctrl.v)");
        }
    }

    // WID-02: Same basename in distinct directories MUST NOT merge
    checkCase("WID-02", runLatchDedupCheck(fileA, fileB) == 2,
              "Same basename in distinct directories preserves both violations (count==2)");

    // WID-03: Relative vs absolute path to same file
    {
        const fs::path origCwd = fs::current_path();
        fs::current_path(tg.root);
        const std::size_t cnt = runLatchDedupCheck(fileA, fs::path("dir_a") / "ctrl.v");
        fs::current_path(origCwd);
        checkCase("WID-03", cnt == 1, "Relative vs absolute path to same file deduplicates to 1");
    }

    // WID-04: '.' and '..' path to same file
    checkCase("WID-04", runLatchDedupCheck(fileA, dirA / "." / ".." / "dir_a" / "ctrl.v") == 1,
              "Dot and dotdot path to same file deduplicates to 1");

    // WID-05: File symlink to same file
    {
        const fs::path symA = tg.root / "sym_ctrl.v";
        std::error_code ec;
        fs::create_symlink(fileA, symA, ec);
        if (!ec) {
            checkCase("WID-05", runLatchDedupCheck(fileA, symA) == 1,
                      "File symlink to same physical file deduplicates to 1");
        } else {
            reportStatus("WID-05", "BLOCKED", "OS denied create_symlink (no symlink privilege): " + ec.message());
        }
    }

    // WID-06: Hard link to same physical file
    {
        const fs::path hlA = tg.root / "hardlink_ctrl.v";
        std::error_code ec;
        fs::create_hard_link(fileA, hlA, ec);
        if (!ec) {
            checkCase("WID-06", runLatchDedupCheck(fileA, hlA) == 1,
                      "Hard link to same physical file deduplicates to 1");
        } else {
            reportStatus("WID-06", "BLOCKED", "create_hard_link failed: " + ec.message());
        }
    }

    // WID-07 & WID-08: Windows Directory Junction & Junction + '..'
#ifdef _WIN32
    {
        const fs::path targetRoot = tg.root / "target_root";
        const fs::path realSub = targetRoot / "sub";
        const fs::path targetFile = targetRoot / "target.v";
        const fs::path rootDecoy = tg.root / "target.v";
        writeFile(targetFile, "module t; endmodule\n");
        writeFile(rootDecoy, "module decoy; endmodule\n");
        fs::create_directories(realSub);

        const fs::path juncRoot = tg.root / "junc_root";
        const bool jRootOk = createWindowsJunction(juncRoot, targetRoot);
        if (jRootOk) tg.junctions.push_back(juncRoot);

        const fs::path juncSub = tg.root / "junc_sub";
        const bool jSubOk = createWindowsJunction(juncSub, realSub);
        if (jSubOk) tg.junctions.push_back(jSubOk ? juncSub : juncSub);

        const fs::path juncDirA = tg.root / "junc_dir_a";
        const bool jAOk = createWindowsJunction(juncDirA, dirA);
        if (jAOk) tg.junctions.push_back(juncDirA);

        checkCase("WID-07", jAOk && runLatchDedupCheck(fileA, juncDirA / "ctrl.v") == 1,
                  "Windows Directory Junction deduplicates to same physical file");

        // WID-08: Verify exact Win32 OS resolution semantics for Junction + '..':
        //  (a) junc_root\sub\..\target.v resolves inside Junction to target_root\target.v (matches targetFile, != rootDecoy)
        //  (b) junc_sub\..\target.v collapses per Win32 GetFullPathNameW to tg.root\target.v (matches rootDecoy, != targetFile)
        const fs::path juncInnerDotDot = juncRoot / "sub" / ".." / "target.v";
        const fs::path juncOuterDotDot = juncSub / ".." / "target.v";
        const bool innerOk = (runLatchDedupCheck(targetFile, juncInnerDotDot) == 1) &&
                             (runLatchDedupCheck(rootDecoy, juncInnerDotDot) == 2);
        const bool outerWin32Ok = (runLatchDedupCheck(rootDecoy, juncOuterDotDot) == 1) &&
                                  (runLatchDedupCheck(targetFile, juncOuterDotDot) == 2);
        checkCase("WID-08", jRootOk && jSubOk && innerOk && outerWin32Ok,
                  "Windows Junction + '..' matches exact Win32 OS resolution semantics");
    }
#else
    reportStatus("WID-07", "NOT_APPLICABLE", "NTFS Directory Junction is Windows-only");
    reportStatus("WID-08", "NOT_APPLICABLE", "NTFS Junction + '..' is Windows-only (POSIX symlink + '..' tested in WID-09)");
#endif

    // WID-09: Directory symlink + '..'
    {
        const fs::path symRoot = tg.root / "sym_target";
        const fs::path realSub = symRoot / "sub";
        const fs::path targetFile = symRoot / "target.v";
        const fs::path rootDecoy = tg.root / "target.v";
        writeFile(targetFile, "module st; endmodule\n");
        writeFile(rootDecoy, "module sd; endmodule\n");
        fs::create_directories(realSub);
        const fs::path dirSym = tg.root / "dir_sym_sub";
        std::error_code ec;
#ifdef _WIN32
        fs::create_directory_symlink(symRoot, dirSym, ec);
        if (!ec) {
            const fs::path symDotDot = dirSym / "sub" / ".." / "target.v";
            const std::size_t sameCnt = runLatchDedupCheck(targetFile, symDotDot);
            const std::size_t decoyCnt = runLatchDedupCheck(rootDecoy, symDotDot);
            checkCase("WID-09", sameCnt == 1 && decoyCnt == 2,
                      "Windows directory symlink + '..' preserves Win32 OS resolution semantics");
        } else {
            reportStatus("WID-09", "BLOCKED", "OS denied create_directory_symlink: " + ec.message());
        }
#else
        fs::create_directory_symlink(realSub, dirSym, ec);
        if (!ec) {
            const fs::path symDotDot = dirSym / ".." / "target.v";
            const std::size_t sameCnt = runLatchDedupCheck(targetFile, symDotDot);
            const std::size_t decoyCnt = runLatchDedupCheck(rootDecoy, symDotDot);
            checkCase("WID-09", sameCnt == 1 && decoyCnt == 2,
                      "POSIX directory symlink + '..' preserves OS resolution semantics");
        } else {
            reportStatus("WID-09", "BLOCKED", "OS denied create_directory_symlink: " + ec.message());
        }
#endif
    }

    // WID-10: Chinese non-ASCII directory and filename
    {
        const fs::path ch1 = tg.root / core::pathFromUtf8("中文目录甲") / core::pathFromUtf8("控制器.v");
        const fs::path ch2 = tg.root / core::pathFromUtf8("中文目录乙") / core::pathFromUtf8("控制器.v");
        writeFile(ch1, "module c1; endmodule\n");
        writeFile(ch2, "module c2; endmodule\n");
        checkCase("WID-10", runLatchDedupCheck(ch1, ch1) == 1 && runLatchDedupCheck(ch1, ch2) == 2,
                  "Chinese non-ASCII paths dedup identical file and keep distinct dirs separate");
    }

    // WID-11: Path with spaces
    {
        const fs::path sp1 = tg.root / "dir with space" / "ctrl mod.v";
        const fs::path sp2 = tg.root / "other space dir" / "ctrl mod.v";
        writeFile(sp1, "module s1; endmodule\n");
        writeFile(sp2, "module s2; endmodule\n");
        checkCase("WID-11", runLatchDedupCheck(sp1, sp1) == 1 && runLatchDedupCheck(sp1, sp2) == 2,
                  "Paths with spaces dedup identical file and keep distinct dirs separate");
    }

    // WID-12: Windows 8.3 short path / long path capability
#ifdef _WIN32
    {
        const fs::path longDir = tg.root / "very_long_directory_name_for_short_path_test";
        const fs::path longFile = longDir / "long_verilog_module_name.v";
        writeFile(longFile, "module lf; endmodule\n");
        wchar_t shortBuf[4096]{};
        const DWORD slen = GetShortPathNameW(longFile.wstring().c_str(), shortBuf, 4096);
        if (slen > 0 && slen < 4096) {
            const fs::path shortPath(shortBuf);
            if (shortPath != longFile) {
                checkCase("WID-12", runLatchDedupCheck(longFile, shortPath) == 1,
                          "Windows 8.3 short path deduplicates to same physical file as long path");
            } else {
                // 8.3 short names disabled on this NTFS volume; verify exact long path identity cleanly.
                checkCase("WID-12", runLatchDedupCheck(longFile, longDir / "." / "long_verilog_module_name.v") == 1,
                          "8.3 disabled on runner volume; long path physical identity verified via FileIdInfo");
            }
        } else {
            reportStatus("WID-12", "NOT_APPLICABLE", "GetShortPathNameW unavailable on runner volume");
        }
    }
#else
    reportStatus("WID-12", "NOT_APPLICABLE", "Windows 8.3 short path is Windows-only");
#endif
}

// ============================================================================
// M3-A05 & M3-A04: WFS-01..12 & WLK-01..10 (Rust persistent cache & locking)
// ============================================================================
#if defined(FPGA_HAS_RUST_KERNEL)

std::string sha256Hex(std::string_view data) {
    char buf[65]{};
    const auto st = fpga_rust_cache_sha256_bytes(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(data.data()), data.size(), buf);
    if (st != FPGA_CACHE_STATUS_OK) return {};
    return std::string(buf, 64);
}

std::string makeCacheCfgJson(const fs::path& cacheDir,
                             std::uint64_t maxTotalBytes = 64ULL * 1024 * 1024,
                             std::uint64_t maxEntryBytes = 8ULL * 1024 * 1024,
                             std::uint64_t lockTimeoutMs = 2000) {
    std::ostringstream os;
    os << "{\"cache_dir\":\"" << jsonEscape(core::pathToUtf8(cacheDir)) << "\""
       << ",\"max_total_bytes\":" << maxTotalBytes
       << ",\"max_entry_bytes\":" << maxEntryBytes
       << ",\"lock_timeout_ms\":" << lockTimeoutMs << "}";
    return os.str();
}

std::string makeManifestJson(const std::string& key, const std::string& tool,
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

std::uint64_t walkRealDiskBytes(const fs::path& dir) {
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

struct SpawnedChild {
#ifdef _WIN32
    HANDLE hProcess{nullptr};
    HANDLE hThread{nullptr};
    DWORD pid{0};
#else
    pid_t pid{-1};
#endif
};

bool spawnSelfWorker(const fs::path& selfExe, const std::vector<std::string>& args, SpawnedChild& out) {
#ifdef _WIN32
    std::string cmd = quoteWinArg(core::pathToUtf8(selfExe));
    for (const auto& a : args) {
        cmd.push_back(' ');
        cmd += quoteWinArg(a);
    }
    std::wstring wcmd = core::utf8ToWide(cmd);
    std::vector<wchar_t> buf(wcmd.begin(), wcmd.end());
    buf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(selfExe.wstring().c_str(), buf.data(), nullptr, nullptr, FALSE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (!ok) return false;
    out.hProcess = pi.hProcess;
    out.hThread = pi.hThread;
    out.pid = pi.dwProcessId;
    return true;
#else
    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        std::vector<std::string> storage;
        storage.push_back(core::pathToUtf8(selfExe));
        for (const auto& a : args) storage.push_back(a);
        std::vector<char*> argvPtrs;
        for (auto& s : storage) argvPtrs.push_back(s.data());
        argvPtrs.push_back(nullptr);
        ::execv(storage[0].c_str(), argvPtrs.data());
        _exit(127);
    }
    out.pid = pid;
    return true;
#endif
}

int waitChild(SpawnedChild& c) {
#ifdef _WIN32
    WaitForSingleObject(c.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(c.hProcess, &code);
    CloseHandle(c.hThread);
    CloseHandle(c.hProcess);
    c.hThread = nullptr;
    c.hProcess = nullptr;
    return static_cast<int>(code);
#else
    int st = 0;
    ::waitpid(c.pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
#endif
}

void killChildHard(SpawnedChild& c) {
#ifdef _WIN32
    TerminateProcess(c.hProcess, 99);
    WaitForSingleObject(c.hProcess, INFINITE);
    CloseHandle(c.hThread);
    CloseHandle(c.hProcess);
    c.hThread = nullptr;
    c.hProcess = nullptr;
#else
    ::kill(c.pid, SIGKILL);
    int st = 0;
    ::waitpid(c.pid, &st, 0);
#endif
}

void runWfsMatrix(const fs::path& selfExe) {
    std::cout << "\n=== M3-A05 Cache Filesystem & Security Matrix (WFS-01..13) ===\n";
    TempGuard tg("wfs");
    const fs::path sentinel = tg.root / "external_sentinel";
    fs::create_directories(sentinel);
    writeFile(sentinel / "keep.txt", "SENTINEL_SAFE");

    const std::string key = sha256Hex("wfs_key_1");
    const std::string tool = sha256Hex("wfs_tool_1");
    const fs::path src = tg.root / "top.v";
    writeFile(src, "module top; endmodule\n");
    const std::string srcUtf8 = core::pathToUtf8(src);
    const rust::CacheTextResultPtr depRes(fpga_rust_cache_snapshot_dep(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(srcUtf8.data()), srcUtf8.size(),
        reinterpret_cast<const std::uint8_t*>(srcUtf8.data()), srcUtf8.size()));
    const std::string depJson = (depRes && depRes->json_text) ? std::string(depRes->json_text) : std::string();
    const std::string payload = R"({"modules":{"top":{}}})";
    const std::string manifest = makeManifestJson(key, tool, depJson, payload.size());

    auto makeDirRedir = [&](const fs::path& linkPath, const fs::path& targetPath) -> bool {
#ifdef _WIN32
        const bool ok = createWindowsJunction(linkPath, targetPath);
        if (ok) tg.junctions.push_back(linkPath);
        return ok;
#else
        std::error_code ec;
        fs::create_directory_symlink(targetPath, linkPath, ec);
        return !ec;
#endif
    };

    auto lookupAt = [&](const fs::path& cdir) -> std::int32_t {
        const std::string cfg = makeCacheCfgJson(cdir);
        const rust::CacheLookupResultPtr res(fpga_rust_cache_entry_lookup(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(cfg.data()), cfg.size(),
            reinterpret_cast<const std::uint8_t*>(key.data()), key.size(),
            reinterpret_cast<const std::uint8_t*>(tool.data()), tool.size()));
        return res ? res->status : -1;
    };

    // WFS-01 & WFS-02: Ancestor redirect (absent leaf & existing leaf)
    {
        const fs::path ancLink = tg.root / "anc_redir";
        const bool mk = makeDirRedir(ancLink, sentinel);
        const auto stAbsent = lookupAt(ancLink / "absent_leaf");
        checkCase("WFS-01",
                  mk && stAbsent == FPGA_CACHE_STATUS_UNAVAILABLE && !fs::exists(sentinel / "absent_leaf"),
                  "Ancestor symlink/Junction with absent leaf rejected without touching sentinel");

        fs::create_directories(sentinel / "present_leaf");
        const auto stPresent = lookupAt(ancLink / "present_leaf");
        checkCase("WFS-02",
                  mk && stPresent == FPGA_CACHE_STATUS_UNAVAILABLE &&
                      !fs::exists(sentinel / "present_leaf" / "fpga_analyzer_yosys_l2_v3"),
                  "Ancestor symlink/Junction with existing leaf rejected without touching sentinel");
    }

    // WFS-03: Leaf redirect
    {
        const fs::path leafLink = tg.root / "leaf_redir";
        const bool mk = makeDirRedir(leafLink, sentinel);
        checkCase("WFS-03", mk && lookupAt(leafLink) == FPGA_CACHE_STATUS_UNAVAILABLE,
                  "Leaf symlink/Junction cache root rejected");
    }

    // WFS-04: Namespace dir redirect
    {
        const fs::path nsCache = tg.root / "ns_redir_cache";
        fs::create_directories(nsCache);
        const bool mk = makeDirRedir(nsCache / "fpga_analyzer_yosys_l2_v3", sentinel);
        checkCase("WFS-04", mk && lookupAt(nsCache) == FPGA_CACHE_STATUS_UNAVAILABLE,
                  "Namespace directory replaced by symlink/Junction rejected");
    }

    // WFS-05: Subdir (`entries`) redirect
    {
        const fs::path subCache = tg.root / "sub_redir_cache";
        fs::create_directories(subCache / "fpga_analyzer_yosys_l2_v3");
        const bool mk = makeDirRedir(subCache / "fpga_analyzer_yosys_l2_v3" / "entries", sentinel);
        checkCase("WFS-05", mk && lookupAt(subCache) == FPGA_CACHE_STATUS_UNAVAILABLE,
                  "Subdir entries/ replaced by symlink/Junction rejected");
    }

    // Prepare normal cache for WFS-06..WFS-11
    const fs::path okCache = tg.root / "ok_cache";
    const std::string okCfg = makeCacheCfgJson(okCache);
    const fs::path v1File = okCache / "fpga_analyzer_yosys_l2_v1" / "entries" / "legacy_v1.json";
    const fs::path v2File = okCache / "fpga_analyzer_yosys_l2_v2" / "entries" / "legacy_v2.json";
    writeFile(v1File, "{\"v\":1}");
    writeFile(v2File, "{\"v\":2}");
    const std::string v1Before = readFile(v1File);
    const std::string v2Before = readFile(v2File);

    // WFS-11: Normal commit & hit
    {
        const rust::CacheCommitResultPtr cRes(fpga_rust_cache_entry_commit(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(okCfg.data()), okCfg.size(),
            reinterpret_cast<const std::uint8_t*>(manifest.data()), manifest.size(),
            reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
        const rust::CacheLookupResultPtr lRes(fpga_rust_cache_entry_lookup(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(okCfg.data()), okCfg.size(),
            reinterpret_cast<const std::uint8_t*>(key.data()), key.size(),
            reinterpret_cast<const std::uint8_t*>(tool.data()), tool.size()));
        const bool payloadMatch = lRes && lRes->payload_ptr &&
            std::string_view(reinterpret_cast<const char*>(lRes->payload_ptr), lRes->payload_len) == payload;
        checkCase("WFS-11", cRes && cRes->status == FPGA_CACHE_STATUS_OK &&
                                lRes && lRes->status == FPGA_CACHE_STATUS_OK && payloadMatch,
                  "Normal v3 atomic commit + lookup HIT with exact payload match");
    }

    const fs::path mp = okCache / "fpga_analyzer_yosys_l2_v3" / "entries" / (key + ".manifest.json");
    const fs::path pp = okCache / "fpga_analyzer_yosys_l2_v3" / "entries" / (key + ".payload.json");

    // WFS-06: Hard link planted on manifest -> rejected cleanly, recovers when removed
    {
        const fs::path hlAlias = tg.root / "manifest_hardlink_alias.json";
        std::error_code ec;
        fs::create_hard_link(mp, hlAlias, ec);
        if (!ec) {
            const auto stBad = lookupAt(okCache);
            fs::remove(hlAlias, ec);
            const auto stGood = lookupAt(okCache);
            checkCase("WFS-06", stBad == FPGA_CACHE_STATUS_CORRUPT && stGood == FPGA_CACHE_STATUS_OK,
                      "Multi-hardlink cache manifest rejected and recovers once alias removed");
        } else {
            reportStatus("WFS-06", "BLOCKED", "create_hard_link failed: " + ec.message());
        }
    }

    // WFS-08: Real cross-process concurrent read while writer/evictor overwrites & evicts across 10 rounds
    {
        const fs::path rwCache = tg.root / "rw_overlap_cache";
        const fs::path goFile = tg.root / "go_wfs08.flag";
        const fs::path outReader = tg.root / "wfs08_reader.txt";
        constexpr std::uint64_t kRwBudget = 9500;
        SpawnedChild writer, reader;
        const bool sw = spawnSelfWorker(
            selfExe,
            {"--lock-worker", "budget", core::pathToUtf8(rwCache), core::pathToUtf8(src),
             "wfs08_key", core::pathToUtf8(goFile), std::to_string(kRwBudget), "10"},
            writer);
        const bool sr = spawnSelfWorker(
            selfExe,
            {"--lock-worker", "reader", core::pathToUtf8(rwCache), "wfs08_key",
             core::pathToUtf8(goFile), core::pathToUtf8(outReader), "10"},
            reader);
        writeFile(goFile, "GO");
        const int rcW = sw ? waitChild(writer) : -1;
        const int rcR = sr ? waitChild(reader) : -1;
        // Also confirm open payload read handle does not break concurrent lookup on okCache
        std::ifstream holder(pp, std::ios::binary);
        const bool held = holder.is_open();
        const auto stWhileHeld = lookupAt(okCache);
        holder.close();
        checkCase("WFS-08",
                  sw && sr && rcW == 0 && rcR == 0 && held && stWhileHeld == FPGA_CACHE_STATUS_OK,
                  "Real cross-process 10-round read vs write/evict overlap + open-handle lookup (" +
                      readFile(outReader) + ")");
    }

    // WFS-07: Read-only manifest refuses overwrite cleanly (never silent success)
    {
#ifdef _WIN32
        SetFileAttributesW(mp.wstring().c_str(), FILE_ATTRIBUTE_READONLY);
#else
        fs::permissions(mp, fs::perms::owner_write, fs::perm_options::remove);
        fs::permissions(mp.parent_path(), fs::perms::owner_write, fs::perm_options::remove);
#endif
        const rust::CacheCommitResultPtr roCommit(fpga_rust_cache_entry_commit(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(okCfg.data()), okCfg.size(),
            reinterpret_cast<const std::uint8_t*>(manifest.data()), manifest.size(),
            reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
#ifdef _WIN32
        SetFileAttributesW(mp.wstring().c_str(), FILE_ATTRIBUTE_NORMAL);
#else
        fs::permissions(mp.parent_path(), fs::perms::owner_all, fs::perm_options::add);
        fs::permissions(mp, fs::perms::owner_write, fs::perm_options::add);
#endif
        checkCase("WFS-07", roCommit && roCommit->status != FPGA_CACHE_STATUS_OK,
                  "Read-only destination cleanly fails commit instead of corrupting");
    }

    // WFS-09: Corrupt payload detected and cleanly recovered by fresh commit
    {
        writeFile(pp, "{CORRUPT_PAYLOAD");
        const auto stCorrupt = lookupAt(okCache);
        const rust::CacheCommitResultPtr cRec(fpga_rust_cache_entry_commit(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(okCfg.data()), okCfg.size(),
            reinterpret_cast<const std::uint8_t*>(manifest.data()), manifest.size(),
            reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
        const auto stRec = lookupAt(okCache);
        checkCase("WFS-09", stCorrupt == FPGA_CACHE_STATUS_CORRUPT &&
                                cRec && cRec->status == FPGA_CACHE_STATUS_OK &&
                                stRec == FPGA_CACHE_STATUS_OK,
                  "Corrupt payload detected as CORRUPT and cleanly replaced by fresh commit");
    }

    // WFS-10: v1 & v2 legacy files untouched byte-for-byte
    checkCase("WFS-10", readFile(v1File) == v1Before && readFile(v2File) == v2Before &&
                            readFile(sentinel / "keep.txt") == "SENTINEL_SAFE",
              "Legacy v1/v2 namespaces and external sentinel untouched byte-for-byte");

    // WFS-12: UNC/network path safely rejected on Windows
#ifdef _WIN32
    {
        const auto stUnc = lookupAt(fs::path(R"(\\localhost\c$\fpga_analyzer_unc_test)"));
        checkCase("WFS-12", stUnc == FPGA_CACHE_STATUS_UNAVAILABLE,
                  "Windows UNC/network share cache path safely rejected as UNAVAILABLE");
    }
    // WFS-13: M3-A-R01 Untrusted Everyone-writable NTFS DACL directory rejected via FFI without touching sentinel
    {
        const fs::path weakDir = tg.root / "untrusted_acl_cache";
        fs::create_directories(weakDir);
        const fs::path weakSentinel = weakDir / "acl_sentinel.txt";
        writeFile(weakSentinel, "ACL_SENTINEL_INTACT");
        const std::string icaclsCmd =
            "icacls \"" + core::pathToUtf8(weakDir) + "\" /grant \"*S-1-1-0:(OI)(CI)(M)\" >NUL 2>&1";
        const bool aclApplied = (std::system(icaclsCmd.c_str()) == 0);
        const auto stWeakLookup = lookupAt(weakDir);
        const std::string weakCfg = makeCacheCfgJson(weakDir);
        const rust::CacheCommitResultPtr cWeak(fpga_rust_cache_entry_commit(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(weakCfg.data()), weakCfg.size(),
            reinterpret_cast<const std::uint8_t*>(manifest.data()), manifest.size(),
            reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
        const bool noNsCreated = !fs::exists(weakDir / "fpga_analyzer_yosys_l2_v3");
        const bool sentinelOk = (readFile(weakSentinel) == "ACL_SENTINEL_INTACT");
        checkCase("WFS-13",
                  aclApplied && stWeakLookup == FPGA_CACHE_STATUS_UNAVAILABLE &&
                      cWeak && cWeak->status != FPGA_CACHE_STATUS_OK && noNsCreated && sentinelOk,
                  "Windows Everyone-writable NTFS DACL directory rejected via FFI with sentinel untouched");
    }
#else
    reportStatus("WFS-12", "NOT_APPLICABLE", "UNC share rejection is Windows-only");
    reportStatus("WFS-13", "NOT_APPLICABLE", "Windows NTFS DACL Everyone-writable check is Windows-only");
#endif
}

// ============================================================================
// M3-A04: Cross-process worker & WLK-01..10
// ============================================================================
// Worker modes:
//   --lock-worker hold <cacheDir> <key> <readyFile>
//   --lock-worker mutex <cacheDir> <key> <goFile> <counterFile> <rounds>
//   --lock-worker budget <cacheDir> <srcFile> <key> <goFile> <maxTotal> <rounds>
//   --lock-worker reader <cacheDir> <keyBase> <goFile> <outFile> <rounds>
int runLockWorker(int argc, char** argv) {
    if (argc < 4) return 2;
    const std::string mode = argv[2];
    if (mode == "hold" && argc >= 6) {
        const fs::path cacheDir = core::pathFromUtf8(argv[3]);
        const std::string key = argv[4];
        const fs::path readyFile = core::pathFromUtf8(argv[5]);
        const std::string cfg = makeCacheCfgJson(cacheDir, 64ULL * 1024 * 1024, 8ULL * 1024 * 1024, 5000);
        std::int32_t st = -1;
        double waitMs = 0.0;
        rust::CacheLockPtr lk(fpga_rust_cache_lock_acquire(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(cfg.data()), cfg.size(),
            reinterpret_cast<const std::uint8_t*>(key.data()), key.size(),
            &st, &waitMs));
        if (!lk || st != FPGA_CACHE_STATUS_OK) return 10;
        writeFile(readyFile, "LOCKED\n");
        std::this_thread::sleep_for(std::chrono::seconds(30));
        return 0;
    }
    if (mode == "mutex" && argc >= 8) {
        const fs::path cacheDir = core::pathFromUtf8(argv[3]);
        const std::string key = argv[4];
        const fs::path goFile = core::pathFromUtf8(argv[5]);
        const fs::path counterFile = core::pathFromUtf8(argv[6]);
        const int rounds = std::atoi(argv[7]);
        const std::string cfg = makeCacheCfgJson(cacheDir, 64ULL * 1024 * 1024, 8ULL * 1024 * 1024, 15000);
        // Wait for barrier file
        for (int w = 0; w < 500 && !fs::exists(goFile); ++w) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        for (int r = 0; r < rounds; ++r) {
            std::int32_t st = -1;
            double waitMs = 0.0;
            rust::CacheLockPtr lk(fpga_rust_cache_lock_acquire(
                FPGA_RUST_CACHE_ABI_VERSION,
                reinterpret_cast<const std::uint8_t*>(cfg.data()), cfg.size(),
                reinterpret_cast<const std::uint8_t*>(key.data()), key.size(),
                &st, &waitMs));
            if (!lk || st != FPGA_CACHE_STATUS_OK) return 20 + st;
            // Read-modify-write non-atomic file inside critical section!
            // If mutual exclusion ever fails, lost updates will cause final counter < N * rounds!
            int cur = 0;
            if (fs::exists(counterFile)) {
                const std::string s = readFile(counterFile);
                if (!s.empty()) cur = std::atoi(s.c_str());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            writeFile(counterFile, std::to_string(cur + 1));
        }
        return 0;
    }
    if (mode == "budget" && argc >= 9) {
        const fs::path cacheDir = core::pathFromUtf8(argv[3]);
        const fs::path srcFile = core::pathFromUtf8(argv[4]);
        const std::string keyBase = argv[5];
        const fs::path goFile = core::pathFromUtf8(argv[6]);
        const std::uint64_t maxTotal = std::strtoull(argv[7], nullptr, 10);
        const int rounds = std::atoi(argv[8]);
        const std::string cfg = makeCacheCfgJson(cacheDir, maxTotal, 16384, 15000);
        const std::string srcUtf8 = core::pathToUtf8(srcFile);
        const rust::CacheTextResultPtr depRes(fpga_rust_cache_snapshot_dep(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(srcUtf8.data()), srcUtf8.size(),
            reinterpret_cast<const std::uint8_t*>(srcUtf8.data()), srcUtf8.size()));
        if (!depRes || !depRes->json_text) return 30;
        const std::string depJson(depRes->json_text);
        const std::string tool = sha256Hex("budget_tool");
        const std::string payload(3200, 'Z');

        for (int w = 0; w < 500 && !fs::exists(goFile); ++w) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        for (int r = 0; r < rounds; ++r) {
            const std::string key = sha256Hex(keyBase + "_" + std::to_string(r));
            std::int32_t st = -1;
            double waitMs = 0.0;
            rust::CacheLockPtr lk(fpga_rust_cache_lock_acquire(
                FPGA_RUST_CACHE_ABI_VERSION,
                reinterpret_cast<const std::uint8_t*>(cfg.data()), cfg.size(),
                reinterpret_cast<const std::uint8_t*>(key.data()), key.size(),
                &st, &waitMs));
            if (!lk || st != FPGA_CACHE_STATUS_OK) return 31;
            const std::string man = makeManifestJson(key, tool, depJson, payload.size());
            const rust::CacheCommitResultPtr cRes(fpga_rust_cache_entry_commit(
                FPGA_RUST_CACHE_ABI_VERSION,
                reinterpret_cast<const std::uint8_t*>(cfg.data()), cfg.size(),
                reinterpret_cast<const std::uint8_t*>(man.data()), man.size(),
                reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
            if (!cRes) return 32;
            if (cRes->status != FPGA_CACHE_STATUS_OK && cRes->status != FPGA_CACHE_STATUS_BUDGET_REJECTED) {
                return 33;
            }
        }
        return 0;
    }
    if (mode == "reader" && argc >= 8) {
        const fs::path cacheDir = core::pathFromUtf8(argv[3]);
        const std::string keyBase = argv[4];
        const fs::path goFile = core::pathFromUtf8(argv[5]);
        const fs::path outFile = core::pathFromUtf8(argv[6]);
        const int rounds = std::atoi(argv[7]);
        const std::string cfg = makeCacheCfgJson(cacheDir, 64ULL * 1024 * 1024, 16384, 5000);
        const std::string tool = sha256Hex("budget_tool");
        const std::string expectedPayload(3200, 'Z');

        for (int w = 0; w < 500 && !fs::exists(goFile); ++w) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        int hits = 0;
        int misses = 0;
        int badHits = 0;
        for (int r = 0; r < rounds; ++r) {
            for (int k = 0; k < rounds; ++k) {
                const std::string key = sha256Hex(keyBase + "_" + std::to_string(k));
                const rust::CacheLookupResultPtr lRes(fpga_rust_cache_entry_lookup(
                    FPGA_RUST_CACHE_ABI_VERSION,
                    reinterpret_cast<const std::uint8_t*>(cfg.data()), cfg.size(),
                    reinterpret_cast<const std::uint8_t*>(key.data()), key.size(),
                    reinterpret_cast<const std::uint8_t*>(tool.data()), tool.size()));
                if (lRes && lRes->status == FPGA_CACHE_STATUS_OK) {
                    ++hits;
                    const bool match = lRes->payload_ptr &&
                        std::string_view(reinterpret_cast<const char*>(lRes->payload_ptr), lRes->payload_len) == expectedPayload;
                    if (!match) ++badHits;
                } else {
                    ++misses;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        writeFile(outFile, "hits=" + std::to_string(hits) + ",misses=" + std::to_string(misses) +
                               ",bad_hits=" + std::to_string(badHits));
        return badHits == 0 ? 0 : 41;
    }
    return 3;
}

void runLockMatrix(const fs::path& selfExe) {
    std::cout << "\n=== M3-A04 Cross-Process Locking & Concurrency Matrix (WLK-01..10) ===\n";
    TempGuard tg("wlk");
    const fs::path cacheDir = tg.root / "lock_cache";
    const std::string cfg = makeCacheCfgJson(cacheDir, 64ULL * 1024 * 1024, 8ULL * 1024 * 1024, 80);
    const std::string k1 = sha256Hex("wlk_key_1");

    // WLK-01: Single-process acquire, hold, release, re-acquire
    {
        std::int32_t st1 = -1, st2 = -1;
        double w1 = 0.0, w2 = 0.0;
        rust::CacheLockPtr lk1(fpga_rust_cache_lock_acquire(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(cfg.data()), cfg.size(),
            reinterpret_cast<const std::uint8_t*>(k1.data()), k1.size(),
            &st1, &w1));
        lk1.reset();
        rust::CacheLockPtr lk2(fpga_rust_cache_lock_acquire(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(cfg.data()), cfg.size(),
            reinterpret_cast<const std::uint8_t*>(k1.data()), k1.size(),
            &st2, &w2));
        checkCase("WLK-01", st1 == FPGA_CACHE_STATUS_OK && st2 == FPGA_CACHE_STATUS_OK && lk2 != nullptr,
                  "Single-process acquire, release, and immediate re-acquire succeeded");
    }

    // WLK-02: 2-process same-key mutual exclusion x 10 rounds
    {
        const fs::path goFile = tg.root / "go_wlk02.flag";
        const fs::path cntFile = tg.root / "cnt_wlk02.txt";
        const std::string k2 = sha256Hex("wlk_key_02");
        writeFile(cntFile, "0");
        SpawnedChild c1, c2;
        const bool s1 = spawnSelfWorker(selfExe, {"--lock-worker", "mutex", core::pathToUtf8(cacheDir), k2,
                                                  core::pathToUtf8(goFile), core::pathToUtf8(cntFile), "10"}, c1);
        const bool s2 = spawnSelfWorker(selfExe, {"--lock-worker", "mutex", core::pathToUtf8(cacheDir), k2,
                                                  core::pathToUtf8(goFile), core::pathToUtf8(cntFile), "10"}, c2);
        writeFile(goFile, "GO");
        const int rc1 = s1 ? waitChild(c1) : -1;
        const int rc2 = s2 ? waitChild(c2) : -1;
        const int finalCnt = std::atoi(readFile(cntFile).c_str());
        checkCase("WLK-02", s1 && s2 && rc1 == 0 && rc2 == 0 && finalCnt == 20,
                  "2-process same-key 10-round mutual exclusion exact counter=" + std::to_string(finalCnt) + "/20");
    }

    // WLK-03: 4-process same-key contention x 10 rounds
    {
        const fs::path goFile = tg.root / "go_wlk03.flag";
        const fs::path cntFile = tg.root / "cnt_wlk03.txt";
        const std::string k3 = sha256Hex("wlk_key_03");
        writeFile(cntFile, "0");
        std::vector<SpawnedChild> kids(4);
        bool allSpawned = true;
        for (int i = 0; i < 4; ++i) {
            allSpawned &= spawnSelfWorker(selfExe, {"--lock-worker", "mutex", core::pathToUtf8(cacheDir), k3,
                                                    core::pathToUtf8(goFile), core::pathToUtf8(cntFile), "10"}, kids[i]);
        }
        writeFile(goFile, "GO");
        bool allZero = true;
        for (int i = 0; i < 4; ++i) {
            if (allSpawned) allZero &= (waitChild(kids[i]) == 0);
        }
        const int finalCnt = std::atoi(readFile(cntFile).c_str());
        checkCase("WLK-03", allSpawned && allZero && finalCnt == 40,
                  "4-process same-key 10-round contention exact counter=" + std::to_string(finalCnt) + "/40");
    }

    // WLK-04: 4-process different-key concurrent writes under tight budget x 10 rounds
    {
        const fs::path bCache = tg.root / "budget_cache";
        const fs::path src = tg.root / "budget_top.v";
        writeFile(src, "module b; endmodule\n");
        const fs::path goFile = tg.root / "go_wlk04.flag";
        constexpr std::uint64_t kBudgetMax = 9000; // fits ~2 entries of ~3.8KB, NOT 3+!
        std::vector<SpawnedChild> kids(4);
        bool allSpawned = true;
        for (int i = 0; i < 4; ++i) {
            allSpawned &= spawnSelfWorker(
                selfExe,
                {"--lock-worker", "budget", core::pathToUtf8(bCache), core::pathToUtf8(src),
                 "proc" + std::to_string(i), core::pathToUtf8(goFile), std::to_string(kBudgetMax), "10"},
                kids[i]);
        }
        writeFile(goFile, "GO");
        bool allZero = true;
        for (int i = 0; i < 4; ++i) {
            if (allSpawned) allZero &= (waitChild(kids[i]) == 0);
        }
        const std::string bCfg = makeCacheCfgJson(bCache, kBudgetMax, 16384, 5000);
        const rust::CacheTextResultPtr uRes(fpga_rust_cache_inspect_usage(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(bCfg.data()), bCfg.size(), 1));
        const std::uint64_t reportedBytes = (uRes && uRes->json_text) ? extractJsonU64(uRes->json_text, "total_managed_bytes") : 999999;
        const std::uint64_t diskBytes = walkRealDiskBytes(bCache / "fpga_analyzer_yosys_l2_v3");
        const bool okBudget = allSpawned && allZero && uRes && uRes->status == FPGA_CACHE_STATUS_OK &&
                              diskBytes <= kBudgetMax && reportedBytes == diskBytes;
        checkCase("WLK-04", okBudget,
                  "4-process diff-key 10-round concurrent commits obey tight budget (disk=" +
                      std::to_string(diskBytes) + " <= " + std::to_string(kBudgetMax) + ")");
    }

    // WLK-07: Independent cross-process active-locked-entry protection during tight-budget LRU eviction
    {
        const fs::path evCache = tg.root / "evict_active_cache";
        const fs::path src = tg.root / "evict_top.v";
        writeFile(src, "module ev; endmodule\n");
        const std::string srcUtf8 = core::pathToUtf8(src);
        const rust::CacheTextResultPtr depRes(fpga_rust_cache_snapshot_dep(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(srcUtf8.data()), srcUtf8.size(),
            reinterpret_cast<const std::uint8_t*>(srcUtf8.data()), srcUtf8.size()));
        const std::string depJson = (depRes && depRes->json_text) ? std::string(depRes->json_text) : std::string();
        const std::string tool = sha256Hex("wlk07_tool");
        const std::string kA = sha256Hex("wlk07_key_a");
        const std::string kB = sha256Hex("wlk07_key_b");
        const std::string kC = sha256Hex("wlk07_key_c");
        const std::string payload(2400, 'E');
        constexpr std::uint64_t kEvBudget = 7200; // fits 2 entries (~2.9KB each), forces eviction of 1 on 3rd!
        const std::string evCfg = makeCacheCfgJson(evCache, kEvBudget, 8192, 5000);

        auto commitKey = [&](const std::string& key) -> std::int32_t {
            const std::string man = makeManifestJson(key, tool, depJson, payload.size());
            const rust::CacheCommitResultPtr c(fpga_rust_cache_entry_commit(
                FPGA_RUST_CACHE_ABI_VERSION,
                reinterpret_cast<const std::uint8_t*>(evCfg.data()), evCfg.size(),
                reinterpret_cast<const std::uint8_t*>(man.data()), man.size(),
                reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
            return c ? c->status : -1;
        };
        auto lookupKey = [&](const std::string& key) -> std::int32_t {
            const rust::CacheLookupResultPtr l(fpga_rust_cache_entry_lookup(
                FPGA_RUST_CACHE_ABI_VERSION,
                reinterpret_cast<const std::uint8_t*>(evCfg.data()), evCfg.size(),
                reinterpret_cast<const std::uint8_t*>(key.data()), key.size(),
                reinterpret_cast<const std::uint8_t*>(tool.data()), tool.size()));
            return l ? l->status : -1;
        };

        const auto cA = commitKey(kA);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        const auto cB = commitKey(kB);
        // Spawn a separate OS process holding kA's key lock (oldest entry) while committing kC!
        const fs::path holdReady = tg.root / "wlk07_hold.ready";
        SpawnedChild holder;
        const bool spawned = spawnSelfWorker(
            selfExe, {"--lock-worker", "hold", core::pathToUtf8(evCache), kA, core::pathToUtf8(holdReady)}, holder);
        for (int w = 0; w < 400 && !fs::exists(holdReady); ++w) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const bool held = spawned && fs::exists(holdReady);
        const auto cC = commitKey(kC);
        if (spawned) killChildHard(holder);

        const auto stA = lookupKey(kA);
        const auto stB = lookupKey(kB);
        const auto stC = lookupKey(kC);
        const std::uint64_t diskAfter = walkRealDiskBytes(evCache / "fpga_analyzer_yosys_l2_v3");
        checkCase("WLK-07",
                  cA == FPGA_CACHE_STATUS_OK && cB == FPGA_CACHE_STATUS_OK && held &&
                      cC == FPGA_CACHE_STATUS_OK && stA == FPGA_CACHE_STATUS_OK &&
                      stB == FPGA_CACHE_STATUS_MISS && stC == FPGA_CACHE_STATUS_OK &&
                      diskAfter <= kEvBudget,
                  "Cross-process locked oldest entry kA preserved while unlocked kB evicted on kC commit (disk=" +
                      std::to_string(diskAfter) + " <= " + std::to_string(kEvBudget) + ")");
    }

    // WLK-05 & WLK-06: Timeout while child holds lock + immediate crash recovery after hard kill!
    {
        const fs::path readyFile = tg.root / "wlk05_ready.flag";
        const std::string k5 = sha256Hex("wlk_key_05");
        SpawnedChild holder;
        const bool spawned = spawnSelfWorker(
            selfExe, {"--lock-worker", "hold", core::pathToUtf8(cacheDir), k5, core::pathToUtf8(readyFile)}, holder);
        for (int w = 0; w < 400 && !fs::exists(readyFile); ++w) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const bool childLocked = spawned && fs::exists(readyFile);

        // WLK-06: Parent attempts lock with 60ms timeout -> MUST return LOCK_TIMEOUT!
        const std::string shortCfg = makeCacheCfgJson(cacheDir, 64ULL * 1024 * 1024, 8ULL * 1024 * 1024, 60);
        std::int32_t stTimeout = -1;
        double wTimeout = 0.0;
        rust::CacheLockPtr lkFail(fpga_rust_cache_lock_acquire(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(shortCfg.data()), shortCfg.size(),
            reinterpret_cast<const std::uint8_t*>(k5.data()), k5.size(),
            &stTimeout, &wTimeout));
        checkCase("WLK-06", childLocked && !lkFail && stTimeout == FPGA_CACHE_STATUS_LOCK_TIMEOUT,
                  "Contended lock times out cleanly with LOCK_TIMEOUT (never fake OK)");

        // WLK-05: Hard-kill holder (`TerminateProcess` / `SIGKILL`) -> OS releases lock -> parent acquires immediately!
        if (spawned) killChildHard(holder);
        std::int32_t stRec = -1;
        double wRec = 0.0;
        rust::CacheLockPtr lkRec(fpga_rust_cache_lock_acquire(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(shortCfg.data()), shortCfg.size(),
            reinterpret_cast<const std::uint8_t*>(k5.data()), k5.size(),
            &stRec, &wRec));
        checkCase("WLK-05", childLocked && lkRec && stRec == FPGA_CACHE_STATUS_OK,
                  "Hard-killed lock holder releases OS lock and allows immediate recovery");
    }

    // WLK-08: Read-only lock file returns explicit error (never fake OK!)
    {
        const std::string k8 = sha256Hex("wlk_key_08");
        const fs::path lockPath = cacheDir / "fpga_analyzer_yosys_l2_v3" / "locks" / (k8 + ".lock");
        writeFile(lockPath, "");
#ifdef _WIN32
        SetFileAttributesW(lockPath.wstring().c_str(), FILE_ATTRIBUTE_READONLY);
#else
        fs::permissions(lockPath, fs::perms::owner_write, fs::perm_options::remove);
#endif
        std::int32_t stRo = -1;
        double wRo = 0.0;
        rust::CacheLockPtr lkRo(fpga_rust_cache_lock_acquire(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(cfg.data()), cfg.size(),
            reinterpret_cast<const std::uint8_t*>(k8.data()), k8.size(),
            &stRo, &wRo));
#ifdef _WIN32
        SetFileAttributesW(lockPath.wstring().c_str(), FILE_ATTRIBUTE_NORMAL);
#else
        fs::permissions(lockPath, fs::perms::owner_write, fs::perm_options::add);
#endif
        checkCase("WLK-08", !lkRo && stRo != FPGA_CACHE_STATUS_OK,
                  "Read-only lock file returns explicit error status=" + std::to_string(stRo));
    }

    // WLK-09: Multi-hardlink lock file rejected cleanly
    {
        const std::string k9 = sha256Hex("wlk_key_09");
        const fs::path lockPath = cacheDir / "fpga_analyzer_yosys_l2_v3" / "locks" / (k9 + ".lock");
        writeFile(lockPath, "");
        const fs::path hlAlias = tg.root / "lock_hl_alias.lock";
        std::error_code ec;
        fs::create_hard_link(lockPath, hlAlias, ec);
        if (!ec) {
            std::int32_t stHl = -1;
            double wHl = 0.0;
            rust::CacheLockPtr lkHl(fpga_rust_cache_lock_acquire(
                FPGA_RUST_CACHE_ABI_VERSION,
                reinterpret_cast<const std::uint8_t*>(cfg.data()), cfg.size(),
                reinterpret_cast<const std::uint8_t*>(k9.data()), k9.size(),
                &stHl, &wHl));
            fs::remove(hlAlias, ec);
            checkCase("WLK-09", !lkHl && stHl != FPGA_CACHE_STATUS_OK,
                      "Multi-hardlink lock file rejected with explicit error status=" + std::to_string(stHl));
        } else {
            reportStatus("WLK-09", "BLOCKED", "create_hard_link failed: " + ec.message());
        }
    }

    // WLK-10: Dead orphan payload + dead PID temp file reclaimed cleanly
    {
        const fs::path rCache = tg.root / "reclaim_cache";
        const std::string rCfg = makeCacheCfgJson(rCache);
        const rust::CacheTextResultPtr initRes(fpga_rust_cache_inspect_usage(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(rCfg.data()), rCfg.size(), 0));
        const std::string orphanKey = sha256Hex("dead_orphan_key_wlk10");
        const fs::path nsDir = rCache / "fpga_analyzer_yosys_l2_v3";
        writeFile(nsDir / "entries" / (orphanKey + ".payload.json"), std::string(1024, 'O'));
        writeFile(nsDir / "tmp" / "tmp_tool_999999_1.part", "dead_temp_payload");

        const rust::CacheTextResultPtr beforeRes(fpga_rust_cache_inspect_usage(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(rCfg.data()), rCfg.size(), 0));
        const rust::CacheTextResultPtr afterRes(fpga_rust_cache_inspect_usage(
            FPGA_RUST_CACHE_ABI_VERSION,
            reinterpret_cast<const std::uint8_t*>(rCfg.data()), rCfg.size(), 1));
        const bool ok = initRes && beforeRes && beforeRes->json_text && afterRes && afterRes->json_text &&
                        extractJsonU64(beforeRes->json_text, "orphan_bytes") >= 1024 &&
                        extractJsonU64(beforeRes->json_text, "temp_bytes") >= 17 &&
                        extractJsonU64(afterRes->json_text, "orphan_bytes") == 0 &&
                        extractJsonU64(afterRes->json_text, "temp_bytes") == 0;
        checkCase("WLK-10", ok, "Dead orphan payload and dead-PID temp file reclaimed to 0 bytes");
    }
}
#endif

} // namespace

int main(int argc, char** argv) {
#if defined(FPGA_HAS_RUST_KERNEL)
    if (argc >= 2 && std::string_view(argv[1]) == "--lock-worker") {
        return runLockWorker(argc, argv);
    }
#endif

    fs::path jsonOutPath;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--json-out" && i + 1 < argc) {
            jsonOutPath = core::pathFromUtf8(argv[++i]);
        }
    }
    if (jsonOutPath.empty()) {
        if (const char* envOut = std::getenv("FPGA_M3A_JSON_OUT"); envOut && *envOut) {
            jsonOutPath = core::pathFromUtf8(envOut);
        }
    }

    const fs::path selfExe = fs::absolute(core::pathFromUtf8(argc > 0 ? argv[0] : ""));
    runJsonMatrix();
    runFileIdentityMatrix();
#if defined(FPGA_HAS_RUST_KERNEL)
    runWfsMatrix(selfExe);
    runLockMatrix(selfExe);
#else
    for (int i = 1; i <= 13; ++i) {
        char id[16];
        std::snprintf(id, sizeof(id), "WFS-%02d", i);
        reportStatus(id, "NOT_APPLICABLE", "Rust OFF build disables persistent L2 cache");
    }
    for (int i = 1; i <= 10; ++i) {
        char id[16];
        std::snprintf(id, sizeof(id), "WLK-%02d", i);
        reportStatus(id, "NOT_APPLICABLE", "Rust OFF build disables persistent L2 cache locks");
    }
#endif

    const int exitCode = gFailures == 0 ? 0 : 1;
    if (!jsonOutPath.empty()) {
        std::ostringstream js;
#ifdef _WIN32
        const char* platName = "windows";
#elif defined(__APPLE__)
        const char* platName = "macos";
#else
        const char* platName = "linux";
#endif
#if defined(FPGA_HAS_RUST_KERNEL)
        const char* rustMode = "ON";
#else
        const char* rustMode = "OFF";
#endif
        js << "{\n"
           << "  \"platform\": \"" << platName << "\",\n"
           << "  \"rust_mode\": \"" << rustMode << "\",\n"
           << "  \"exit_code\": " << exitCode << ",\n"
           << "  \"failures\": " << gFailures << ",\n"
           << "  \"total_cases\": " << gRecords.size() << ",\n"
           << "  \"cases\": [\n";
        for (std::size_t i = 0; i < gRecords.size(); ++i) {
            js << "    {\"id\": \"" << jsonEscape(gRecords[i].id)
               << "\", \"status\": \"" << jsonEscape(gRecords[i].status)
               << "\", \"detail\": \"" << jsonEscape(gRecords[i].detail) << "\"}"
               << (i + 1 < gRecords.size() ? "," : "") << "\n";
        }
        js << "  ]\n}\n";
        writeFile(jsonOutPath, js.str());
    }

    std::cout << "\nM3-A cross-platform unit suite completed with failures=" << gFailures << "\n";
    return exitCode;
}
