#include "analysis/analysis_cache.h"
#include "cli/command_line.h"
#include "core/platform_path.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const std::string& label) {
    if (!condition) {
        std::cerr << "FAIL: " << label << "\n";
        ++failures;
    } else {
        std::cout << "PASS: " << label << "\n";
    }
}

std::string readWholeFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void writeWholeFile(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string hexU64(std::uint64_t v) {
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << v;
    return ss.str();
}

std::uint64_t computePayloadChecksum64(std::string_view data) noexcept {
    constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
    constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
    constexpr std::uint64_t kMul1 = 0x9e3779b185ebca87ULL;
    constexpr std::uint64_t kMul2 = 0xc2b2ae3d27d4eb4fULL;
    constexpr std::uint64_t kMul3 = 0x165667b19e3779f9ULL;
    constexpr std::uint64_t kMul4 = 0x85ebca77c2b2ae63ULL;
    std::uint64_t s0 = kFnvOffset ^ kMul1;
    std::uint64_t s1 = kFnvOffset ^ kMul2;
    std::uint64_t s2 = kFnvOffset ^ kMul3;
    std::uint64_t s3 = kFnvOffset ^ kMul4;
    const char* p = data.data();
    std::size_t rem = data.size();
    while (rem >= 32) {
        std::uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        std::memcpy(&w0, p, 8);
        std::memcpy(&w1, p + 8, 8);
        std::memcpy(&w2, p + 16, 8);
        std::memcpy(&w3, p + 24, 8);
        s0 = (s0 ^ w0) * kFnvPrime;
        s1 = (s1 ^ w1) * kFnvPrime;
        s2 = (s2 ^ w2) * kFnvPrime;
        s3 = (s3 ^ w3) * kFnvPrime;
        p += 32;
        rem -= 32;
    }
    std::uint64_t h = (s0 ^ (s1 << 13 | s1 >> 51) ^ (s2 << 29 | s2 >> 35) ^ (s3 << 47 | s3 >> 17));
    while (rem >= 8) {
        std::uint64_t w = 0;
        std::memcpy(&w, p, 8);
        h = (h ^ w) * kFnvPrime;
        p += 8;
        rem -= 8;
    }
    while (rem > 0) {
        h ^= static_cast<unsigned char>(*p++);
        h *= kFnvPrime;
        --rem;
    }
    h ^= static_cast<std::uint64_t>(data.size());
    h *= kFnvPrime;
    h ^= (h >> 33);
    h *= 0xff51afd7ed558ccdULL;
    h ^= (h >> 33);
    return h;
}

std::string buildLegacyC3R2CacheEntry(std::uint64_t legacyFp, const std::string& stalePayload) {
    std::ostringstream buf;
    buf << "FPGACACHE6\n"
        << hexU64(legacyFp) << '\n'
        << 0 << '\n'
        << "complete\n"
        << "1,0\n"
        << stalePayload.size() << '\n'
        << hexU64(computePayloadChecksum64(stalePayload)) << '\n'
        << 0 << '\n'
        << stalePayload;
    return buf.str();
}

int runCliCaptured(const std::vector<std::string>& args, std::string& outStr, std::string& errStr) {
    std::vector<std::string_view> views;
    views.reserve(args.size());
    for (const auto& a : args) views.emplace_back(a);
    std::ostringstream out, err;
    const int rc = fpga::cli::run(views, out, err);
    outStr = out.str();
    errStr = err.str();
    return rc;
}

struct ScopedTempDir {
    std::filesystem::path dir;
    explicit ScopedTempDir(const std::string& prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = std::filesystem::temp_directory_path() / (prefix + "_" + std::to_string(stamp));
        std::filesystem::create_directories(dir);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

void testSemanticGenerationTagBumped() {
    const auto gen = fpga::analysis::staticDiskCacheSemanticGeneration();
    check(!gen.empty() && gen != "disk-report-v13-rtl-acc-03-semantic-safe",
          "C-F03 semantic generation tag is non-empty and bumped past legacy C3-R2 v13");
}

void testLegacyC3R2CacheIsolatedReadOnlyAndNewCacheConsistent() {
    ScopedTempDir tmp("m3c_p1_02_c_f03_iso");
    const auto rtl = tmp.dir / "a91_precedence.sv";
    const auto cacheDir = tmp.dir / "static_cache";
    std::filesystem::create_directories(cacheDir);

    writeWholeFile(rtl,
        "module a91_precedence(\n"
        "  input logic go,\n"
        "  input logic [5:0] bus_a,\n"
        "  input logic [5:0] bus_b,\n"
        "  output logic y_implicit,\n"
        "  output logic y_explicit,\n"
        "  output logic y_clean\n"
        ");\n"
        "  assign y_implicit = go && (bus_a | bus_b == 0);\n"
        "  assign y_explicit = go && (bus_a | (bus_b == 0));\n"
        "  assign y_clean    = go && ((bus_a | bus_b) == 0);\n"
        "endmodule\n");

    // 1. No-cache ground truth
    std::string noCacheOut, noCacheErr;
    const int rcNoCache = runCliCaptured(
        {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         fpga::core::pathToUtf8(rtl)},
        noCacheOut, noCacheErr);
    check(rcNoCache == 0, "C-F03 no-cache run succeeds (rc=0)");
    auto hasA91AtLine = [](const std::string& jsonStr, int lineNum) -> bool {
        const std::string needleRule = "\"ruleId\":\"A-9-1\"";
        const std::string needleLine = "\"line\":" + std::to_string(lineNum) + ",";
        std::size_t pos = jsonStr.find("\"violations\":[");
        if (pos == std::string::npos) return false;
        const std::size_t endPos = jsonStr.find("],\"waivedViolations\":", pos);
        const std::string violSlice = (endPos == std::string::npos)
            ? jsonStr.substr(pos)
            : jsonStr.substr(pos, endPos - pos);
        std::size_t cur = 0;
        while ((cur = violSlice.find(needleRule, cur)) != std::string::npos) {
            const std::size_t objEnd = violSlice.find('}', cur);
            const std::string obj = (objEnd == std::string::npos)
                ? violSlice.substr(cur)
                : violSlice.substr(cur, objEnd - cur);
            if (obj.find(needleLine) != std::string::npos) return true;
            cur += needleRule.size();
        }
        return false;
    };
    check(hasA91AtLine(noCacheOut, 9) && hasA91AtLine(noCacheOut, 10) && !hasA91AtLine(noCacheOut, 11),
          "C-F03 no-cache detects A-9-1 at lines 9 & 10 and stays silent on line 11");

    // 2. Compute current fingerprint and seed a synthetic legacy C3-R2 FPGACACHE6 entry
    //    using a distinct legacy fingerprint (simulating C3-R2's v13 key) with stale 0-violation payload.
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB10157-2021";
    const auto curFpOpt = fpga::analysis::computeProjectDiskFingerprint(
        {rtl}, opts, "json", "none", false, std::nullopt, std::nullopt, false);
    check(curFpOpt.has_value(), "C-F03 current project disk fingerprint computed");
    const std::uint64_t curFp = *curFpOpt;
    const std::uint64_t legacyFp = curFp ^ 0x13c300000000c313ULL;
    const std::string stalePayload =
        "{\"schemaVersion\":5,\"summary\":{\"filesAnalyzed\":1,\"designUnits\":1,\"violations\":0},"
        "\"analysisCompleteness\":{\"complete\":true,\"status\":\"complete\"},\"violations\":[]}";
    const auto legacyCacheFile = cacheDir / (hexU64(legacyFp) + "_json.cache");
    const std::string legacyRaw = buildLegacyC3R2CacheEntry(legacyFp, stalePayload);
    writeWholeFile(legacyCacheFile, legacyRaw);

    // 3. Cold run with --cache-dir MUST NOT hit legacy entry, MUST NOT delete/modify legacy entry,
    //    MUST detect A-9-1 identically to no-cache, and MUST commit new-generation cache entry.
    std::string coldOut, coldErr;
    const int rcCold = runCliCaptured(
        {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--cache-dir", fpga::core::pathToUtf8(cacheDir), fpga::core::pathToUtf8(rtl)},
        coldOut, coldErr);
    check(rcCold == 0, "C-F03 cold run succeeds (rc=0)");
    check(coldErr.find("[FPGA-STATIC-CACHE] event=miss reason=entry_not_found recomputed=1 committed=1") != std::string::npos,
          "C-F03 cold run misses legacy cache and commits new-generation entry");
    check(coldOut.find("\"ruleId\":\"A-9-1\"") != std::string::npos &&
          coldOut.find("\"line\":9") != std::string::npos &&
          coldOut.find("\"line\":10") != std::string::npos,
          "C-F03 cold run reports fixed A-9-1 (not masked by legacy cache)");
    check(std::filesystem::exists(legacyCacheFile) && readWholeFile(legacyCacheFile) == legacyRaw,
          "C-F03 legacy cache entry remains intact on disk (neither deleted nor modified)");

    const auto newCacheFile = cacheDir / (hexU64(curFp) + "_json.cache");
    check(std::filesystem::exists(newCacheFile) && newCacheFile != legacyCacheFile,
          "C-F03 new-generation cache file created alongside legacy entry");
    check(readWholeFile(newCacheFile).starts_with("FPGACACHE6\n"),
          "C-F03 new-generation cache preserves FPGACACHE6 format magic");

    // 4. Warm hit run MUST reuse new-generation cache without recomputing and match cold & no-cache outputs.
    std::string warmOut, warmErr;
    const int rcWarm = runCliCaptured(
        {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--cache-dir", fpga::core::pathToUtf8(cacheDir), fpga::core::pathToUtf8(rtl)},
        warmOut, warmErr);
    check(rcWarm == 0, "C-F03 warm run succeeds (rc=0)");
    check(warmErr.find("[FPGA-STATIC-CACHE] event=hit reason=verified_static_disk_hit recomputed=0 committed=0") != std::string::npos,
          "C-F03 warm run hits new-generation cache with recomputed=0 committed=0");
    check(warmOut == coldOut, "C-F03 warm hit payload matches cold run byte-for-byte");
    check(std::filesystem::exists(legacyCacheFile) && readWholeFile(legacyCacheFile) == legacyRaw,
          "C-F03 legacy cache entry still intact after warm hit");

    // 5. Even if a stale legacy entry is manually copied onto the new-generation filename,
    //    fingerprint verification rejects it as corrupt_fallback and recomputes fixed A-9-1.
    writeWholeFile(newCacheFile, legacyRaw);
    std::string recoverOut, recoverErr;
    const int rcRecover = runCliCaptured(
        {"--standard", "GJB10157-2021", "--format", "json", "--fail-on", "none",
         "--cache-dir", fpga::core::pathToUtf8(cacheDir), fpga::core::pathToUtf8(rtl)},
        recoverOut, recoverErr);
    check(rcRecover == 0, "C-F03 renamed legacy entry recovery succeeds (rc=0)");
    check(recoverErr.find("[FPGA-STATIC-CACHE] event=corrupt_fallback reason=fingerprint_mismatch recomputed=1 committed=1") != std::string::npos,
          "C-F03 renamed legacy entry rejected by fingerprint_mismatch and cleanly rebuilt");
    check(recoverOut.find("\"ruleId\":\"A-9-1\"") != std::string::npos &&
          recoverOut.find("\"line\":9") != std::string::npos &&
          recoverOut.find("\"line\":10") != std::string::npos,
          "C-F03 renamed legacy entry recovery restores fixed A-9-1 diagnostics");
}

} // namespace

int main() {
    testSemanticGenerationTagBumped();
    testLegacyC3R2CacheIsolatedReadOnlyAndNewCacheConsistent();
    if (failures > 0) {
        std::cerr << "m3c_p1_02_cache_tests FAILED: " << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "m3c_p1_02_cache_tests PASSED\n";
    return 0;
}
