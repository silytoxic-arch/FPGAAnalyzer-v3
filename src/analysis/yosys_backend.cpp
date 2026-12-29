#include "analysis/yosys_backend.h"

#include "analysis/rule_catalog.h"
#include "analysis/standard_profiles.h"
#include "core/mini_json.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"
#include "parser/design_parser.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sddl.h>
#elif defined(__APPLE__)
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fpga::analysis {
namespace {

#if !defined(FPGA_HAS_RUST_KERNEL)
// M3-A06: Reuse shared strict RFC-8259 core::JsonValue / core::parseJson (UTF-8 + \uXXXX + UTF-16 surrogates).
using JsonValue = core::JsonValue;
#endif

// ============================================================================
// RTLIL Helpers
// ============================================================================

struct ParsedSrcLoc {
    std::filesystem::path file;
    std::size_t line{1};
    std::size_t column{1};
};

#if !defined(FPGA_HAS_RUST_KERNEL)
// Parse Yosys `src` attribute like "rtl/top.v:42.5-45.8" or "a.v:10|b.v:20".
ParsedSrcLoc parseYosysSrc(std::string_view src) {
    ParsedSrcLoc out;
    if (src.empty()) return out;
    if (const auto bar = src.find('|'); bar != std::string_view::npos) {
        src = src.substr(0, bar);
    }
    // Find last ':' that precedes digits (handles Windows drive letters like C:\foo.v:12.1)
    std::size_t colonPos = std::string_view::npos;
    for (std::size_t i = src.size(); i > 0; --i) {
        if (src[i - 1] == ':' && i < src.size() &&
            std::isdigit(static_cast<unsigned char>(src[i]))) {
            colonPos = i - 1;
            break;
        }
    }
    if (colonPos == std::string_view::npos) {
        out.file = core::pathFromUtf8(src);
        return out;
    }
    out.file = core::pathFromUtf8(src.substr(0, colonPos));
    const auto rest = src.substr(colonPos + 1);
    std::size_t lineVal = 1;
    const auto [ptr, ec] = std::from_chars(rest.data(), rest.data() + rest.size(), lineVal);
    if (ec == std::errc{}) {
        out.line = std::max<std::size_t>(1, lineVal);
        if (ptr < rest.data() + rest.size() && *ptr == '.') {
            std::size_t colVal = 1;
            const auto [cptr, cec] = std::from_chars(ptr + 1, rest.data() + rest.size(), colVal);
            static_cast<void>(cptr);
            if (cec == std::errc{}) out.column = std::max<std::size_t>(1, colVal);
        }
    }
    return out;
}

std::optional<std::int64_t> parseRtlilParamInt(const JsonValue& v) {
    if (const auto i = v.asInt()) return i;
    if (const auto* s = v.asString()) {
        if (s->empty()) return std::nullopt;
        const bool isBinary = std::ranges::all_of(*s, [](char c) { return c == '0' || c == '1'; });
        if (isBinary && s->size() <= 62) {
            std::int64_t acc = 0;
            for (char c : *s) acc = (acc << 1) | (c == '1' ? 1 : 0);
            return acc;
        }
        std::int64_t dec = 0;
        const auto [ptr, ec] = std::from_chars(s->data(), s->data() + s->size(), dec);
        if (ec == std::errc{} && ptr == s->data() + s->size()) return dec;
    }
    return std::nullopt;
}

bool isBlackboxAttr(const JsonValue* attrs) {
    if (!attrs) return false;
    const auto* bb = attrs->field("blackbox");
    if (!bb) return false;
    if (const auto i = parseRtlilParamInt(*bb)) return *i != 0;
    return false;
}
#endif

bool isDisabledRule(const AnalysisOptions& options, std::string_view ruleId) {
    const auto pubId = standardRuleDisplayId(ruleId);
    for (const auto& d : options.disabledRules) {
        if (d == ruleId || (!pubId.empty() && d == pubId)) return true;
    }
    return false;
}

// M0.5-05 + M3-A03: Resolve true source file identity using real OS filesystem semantics
// (never folding symlink/junction + `..` via lexically_normal() before OS resolution,
// and never collapsing distinct files by filename alone).
std::filesystem::path resolveSourceIdentityPath(const std::filesystem::path& rawPath,
                                                const AnalysisOptions& options,
                                                const AnalysisResult& result) {
    if (rawPath.empty()) return {};
    std::error_code ec;
    if (std::filesystem::exists(rawPath, ec) && !ec) {
        const auto canon = std::filesystem::canonical(rawPath, ec);
        if (!ec) return canon;
        ec.clear();
        const auto weak = std::filesystem::weakly_canonical(rawPath, ec);
        return ec ? rawPath : weak;
    }
    ec.clear();
    if (rawPath.is_relative()) {
        // Attempt unambiguous resolution against known source/include directories.
        std::vector<std::filesystem::path> baseDirs;
        auto addBase = [&](const std::filesystem::path& d) {
            if (d.empty()) return;
            std::error_code bec;
            auto bd = std::filesystem::canonical(d, bec);
            if (bec) bd = d;
            if (std::find(baseDirs.begin(), baseDirs.end(), bd) == baseDirs.end()) {
                baseDirs.push_back(std::move(bd));
            }
        };
        for (const auto& inc : options.includeDirectories) addBase(inc);
        for (const auto& lf : result.lineStatistics.files) {
            if (!lf.file.empty()) addBase(lf.file.parent_path());
        }
        std::optional<std::filesystem::path> uniqueMatch;
        bool ambiguous = false;
        for (const auto& base : baseDirs) {
            const auto cand = base / rawPath;
            std::error_code cec;
            if (std::filesystem::exists(cand, cec) && !cec) {
                auto canon = std::filesystem::canonical(cand, cec);
                if (cec) {
                    cec.clear();
                    canon = std::filesystem::weakly_canonical(cand, cec);
                }
                const auto finalCand = cec ? cand : canon;
                if (!uniqueMatch) {
                    uniqueMatch = finalCand;
                } else {
                    std::error_code eec;
                    const bool same = (finalCand == *uniqueMatch) ||
                                      (std::filesystem::equivalent(finalCand, *uniqueMatch, eec) && !eec);
                    if (!same) {
                        ambiguous = true;
                        break;
                    }
                }
            }
        }
        if (uniqueMatch && !ambiguous) return *uniqueMatch;
    }
    if (rawPath.is_absolute()) {
        const auto canon = std::filesystem::weakly_canonical(rawPath, ec);
        return ec ? rawPath : canon;
    }
    return rawPath;
}

bool sameSourceFileIdentity(const std::filesystem::path& a, const std::filesystem::path& b,
                            const AnalysisOptions& options, const AnalysisResult& result) {
    if (a.empty() || b.empty()) return a.empty() && b.empty();
    if (a == b) return true;

    const auto resA = resolveSourceIdentityPath(a, options, result);
    const auto resB = resolveSourceIdentityPath(b, options, result);
    if (resA == resB) return true;

    std::error_code ec;
    const bool exA = std::filesystem::exists(resA, ec) && !ec;
    ec.clear();
    const bool exB = std::filesystem::exists(resB, ec) && !ec;
    ec.clear();
    if (exA && exB) {
        const bool eq = std::filesystem::equivalent(resA, resB, ec);
        if (!ec) return eq;
    }
    return core::pathToGenericUtf8(resA) == core::pathToGenericUtf8(resB);
}

bool hasDuplicateViolation(const AnalysisResult& result, const AnalysisOptions& options,
                           std::string_view ruleId, const std::filesystem::path& file, std::size_t line) {
    for (const auto& v : result.violations) {
        if (v.ruleId == ruleId && v.line == line &&
            sameSourceFileIdentity(v.file, file, options, result)) {
            return true;
        }
    }
    return false;
}

// Forward declaration for strict UTF-8 sequence validation used by M3-B00 Yosys path attribution.
std::size_t validUtf8SequenceLength(std::string_view s, std::size_t pos) noexcept;

int hexNibbleVal(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    return -1;
}

bool isStrictValidUtf8(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '\0') return false;
        const std::size_t len = validUtf8SequenceLength(s, i);
        if (len == 0) return false;
        i += len;
    }
    return true;
}

bool containsNoncharOrReplacement(std::string_view s) noexcept {
    // U+FFFF = EF BF BF; U+FFFD = EF BF BD
    return s.find("\xEF\xBF\xBF") != std::string_view::npos ||
           s.find("\xEF\xBF\xBD") != std::string_view::npos;
}

// M3-B00: Losslessly decode Yosys's upstream sign-extended char JSON escape bug on explicit `src` paths.
// Upstream Yosys `backends/json/json.cc` formats negative UTF-8 bytes (0x80..0xFF) as `\uFFFFFFXX`,
// which RFC-8259 JSON parsers decode as U+FFFF (\xEF\xBF\xBF) followed by literal "FFXX".
// Returns true ONLY when at least one contiguous `\xEF\xBF\xBF FF[80..FF]` run is present AND every
// reconstructed byte run is strictly valid UTF-8 (no overlong, no surrogates, no NUL, no stray U+FFFF).
bool decodeYosysSignExtendedUtf8Path(std::string_view rawUtf8, std::string& decodedOut) {
    decodedOut.clear();
    if (rawUtf8.find("\xEF\xBF\xBF") == std::string_view::npos) {
        return false;
    }
    std::string out;
    out.reserve(rawUtf8.size());
    bool decodedAny = false;
    std::size_t i = 0;
    while (i < rawUtf8.size()) {
        if (i + 7 <= rawUtf8.size() &&
            static_cast<unsigned char>(rawUtf8[i]) == 0xEF &&
            static_cast<unsigned char>(rawUtf8[i + 1]) == 0xBF &&
            static_cast<unsigned char>(rawUtf8[i + 2]) == 0xBF &&
            (rawUtf8[i + 3] == 'F' || rawUtf8[i + 3] == 'f') &&
            (rawUtf8[i + 4] == 'F' || rawUtf8[i + 4] == 'f')) {
            // Collect entire contiguous run of sign-extended high bytes (>= 0x80).
            std::string runBytes;
            std::size_t j = i;
            while (j + 7 <= rawUtf8.size() &&
                   static_cast<unsigned char>(rawUtf8[j]) == 0xEF &&
                   static_cast<unsigned char>(rawUtf8[j + 1]) == 0xBF &&
                   static_cast<unsigned char>(rawUtf8[j + 2]) == 0xBF &&
                   (rawUtf8[j + 3] == 'F' || rawUtf8[j + 3] == 'f') &&
                   (rawUtf8[j + 4] == 'F' || rawUtf8[j + 4] == 'f')) {
                const int hi = hexNibbleVal(rawUtf8[j + 5]);
                const int lo = hexNibbleVal(rawUtf8[j + 6]);
                if (hi < 8 || lo < 0) {
                    return false; // Not a valid sign-extended high byte 0x80..0xFF
                }
                const unsigned char byteVal = static_cast<unsigned char>((hi << 4) | lo);
                runBytes.push_back(static_cast<char>(byteVal));
                j += 7;
            }
            if (runBytes.empty() || !isStrictValidUtf8(runBytes)) {
                return false;
            }
            out.append(runBytes);
            decodedAny = true;
            i = j;
        } else if (i + 3 <= rawUtf8.size() &&
                   static_cast<unsigned char>(rawUtf8[i]) == 0xEF &&
                   static_cast<unsigned char>(rawUtf8[i + 1]) == 0xBF &&
                   static_cast<unsigned char>(rawUtf8[i + 2]) == 0xBF) {
            // Stray U+FFFF not matching sign-extended pattern -> refuse to guess!
            return false;
        } else {
            out.push_back(rawUtf8[i]);
            ++i;
        }
    }
    if (!decodedAny || !isStrictValidUtf8(out)) {
        return false;
    }
    decodedOut = std::move(out);
    return true;
}

// M2-02 + M3-A03 + M3-B00: O(1) hash-indexed, syscall-memoized netlist violation deduplication
// and evidence-based Yosys `src` path attribution index.
// Preserves true OS filesystem semantics (never collapsing symlink/junction + `..` via
// lexically_normal() before OS resolution) and uses native physical file identity on BOTH
// POSIX (`stat` dev+ino) and Windows (`CreateFileW` + `GetFileInformationByHandleEx(FileIdInfo)`
// / `GetFileInformationByHandle` volume+index) so case aliases, hard links, junctions,
// symlinks, NFC/NFD aliases, and 8.3 short paths are matched by physical object while
// distinct/unverified/conflicting files are NEVER falsely merged.
class NetlistViolationDedupIndex {
public:
    NetlistViolationDedupIndex(const AnalysisResult& result,
                               const AnalysisOptions& options,
                               const std::vector<std::filesystem::path>& extraKnownFiles = {},
                               bool strictIdentityVerification = false)
        : strictIdentityVerification_(strictIdentityVerification) {
        std::unordered_set<std::string> seenBase;
        auto addBase = [&](const std::filesystem::path& d) {
            if (d.empty()) return;
            std::error_code ec;
            auto bd = std::filesystem::canonical(d, ec);
            if (ec) bd = d;
            if (seenBase.insert(core::pathToGenericUtf8(bd)).second) {
                baseDirs_.push_back(std::move(bd));
            }
        };
        for (const auto& inc : options.includeDirectories) addBase(inc);
        for (const auto& lf : result.lineStatistics.files) {
            if (!lf.file.empty()) addBase(lf.file.parent_path());
        }
        for (const auto& ef : extraKnownFiles) {
            if (!ef.empty()) addBase(ef.parent_path());
        }

        // Index known input/dependency physical identities & line counts for M3-B00 verification.
        auto registerKnown = [&](const std::filesystem::path& p, std::size_t lineCount, bool preferDisplay) {
            if (p.empty()) return;
            bool ambig = false;
            const auto res = resolvePath(p, ambig);
            if (ambig) return;
            if (const auto phys = queryPhysicalId(res)) {
                auto it = knownByPhysId_.find(*phys);
                if (it == knownByPhysId_.end()) {
                    knownByPhysId_.emplace(*phys, KnownFileInfo{p, lineCount, preferDisplay});
                } else {
                    if (preferDisplay && !it->second.fromPrimaryInput) {
                        it->second.preferredPath = p;
                        it->second.fromPrimaryInput = true;
                    }
                    if (lineCount > it->second.lineCount) {
                        it->second.lineCount = lineCount;
                    }
                }
            }
        };
        for (const auto& lf : result.lineStatistics.files) {
            registerKnown(lf.file, lf.lines.total, true);
        }
        for (const auto& src : result.sourceSnapshots) {
            std::size_t lc = 1;
            for (char c : src.content()) {
                if (c == '\n') ++lc;
            }
            registerKnown(src.path(), lc, true);
        }
        for (const auto& incFile : result.resolvedIncludes) {
            registerKnown(incFile, 0, false);
        }
        for (const auto& ef : extraKnownFiles) {
            registerKnown(ef, 0, false);
        }

        seenKeys_.reserve(result.violations.size() * 2 + 64);
        for (const auto& v : result.violations) {
            seenKeys_.insert(makeKey(v.ruleId, v.line, v.file, false));
        }
    }

    // M3-B00: Verify and attribute a Yosys `src` location before deduplication/insertion.
    // Returns true if attribution is verified; returns false if unverified/conflicting
    // (in which case `loc.file` is kept intact as raw path and recorded as unverified!).
    bool attributeYosysLocation(ParsedSrcLoc& loc) {
        if (loc.file.empty()) {
            return true;
        }
        const std::string rawUtf8 = core::pathToUtf8(loc.file);
        const bool hasNonchar = containsNoncharOrReplacement(rawUtf8);

        // Memoize path-level attribution (check line bounds per finding).
        auto cacheIt = attributionCache_.find(rawUtf8);
        if (cacheIt == attributionCache_.end()) {
            PathAttribution attr;
            bool rawAmbig = false;
            const auto rawResolved = resolvePath(loc.file, rawAmbig);
            const auto rawPhys = rawAmbig ? std::nullopt : queryPhysicalId(rawResolved);

            std::string decodedUtf8;
            const bool hasDecodedCandidate = decodeYosysSignExtendedUtf8Path(rawUtf8, decodedUtf8);
            std::optional<std::string> recPhys;
            std::filesystem::path recPath;
            bool recAmbig = false;
            if (hasDecodedCandidate) {
                recPath = core::pathFromUtf8(decodedUtf8);
                const auto recResolved = resolvePath(recPath, recAmbig);
                if (!recAmbig) {
                    recPhys = queryPhysicalId(recResolved);
                }
            }

            if (rawPhys && recPhys && *rawPhys != *recPhys) {
                // Conflict: BOTH raw path and recovered path exist as distinct physical files!
                // Forbid guessing -> preserve raw path & mark unverified (partial).
                attr.verified = false;
                attr.attributedPath = loc.file;
            } else if (rawPhys) {
                // Raw path exists directly on disk (covers ASCII, normal Unicode, literal escape filenames, NFC/NFD).
                attr.verified = true;
                attr.physId = *rawPhys;
                if (const auto kit = knownByPhysId_.find(*rawPhys); kit != knownByPhysId_.end()) {
                    attr.attributedPath = kit->second.preferredPath;
                    attr.knownLineCount = kit->second.lineCount;
                } else {
                    attr.attributedPath = loc.file;
                }
            } else if (hasDecodedCandidate && recPhys) {
                // Raw path does not exist, contiguous sign-extended UTF-8 recovery succeeded,
                // and recovered path resolves to a real physical file on disk!
                const auto kit = knownByPhysId_.find(*recPhys);
                if (kit != knownByPhysId_.end()) {
                    attr.verified = true;
                    attr.physId = *recPhys;
                    attr.attributedPath = kit->second.preferredPath;
                    attr.knownLineCount = kit->second.lineCount;
                } else if (!strictIdentityVerification_) {
                    // Direct analyzeRtlilJson unit test without full known-source context: real file exists on disk.
                    attr.verified = true;
                    attr.physId = *recPhys;
                    attr.attributedPath = recPath;
                } else {
                    // Strict mode: recovered file exists on disk, verify it belongs to project/include/CWD tree.
                    std::error_code ec;
                    const auto recCanon = std::filesystem::canonical(recPath, ec);
                    bool inKnownDir = false;
                    if (!ec) {
                        const std::string recCanonStr = core::pathToGenericUtf8(recCanon);
                        for (const auto& bd : baseDirs_) {
                            const std::string bdStr = core::pathToGenericUtf8(bd);
                            if (!bdStr.empty() && (recCanonStr == bdStr || recCanonStr.starts_with(bdStr + "/"))) {
                                inKnownDir = true;
                                break;
                            }
                        }
                    }
                    if (inKnownDir) {
                        attr.verified = true;
                        attr.physId = *recPhys;
                        attr.attributedPath = recPath;
                    } else {
                        attr.verified = false;
                        attr.attributedPath = loc.file;
                    }
                }
            } else if (hasNonchar || rawAmbig || strictIdentityVerification_) {
                // Unrecoverable U+FFFF/U+FFFD, ambiguous relative path, or non-existent file under strict verification.
                attr.verified = false;
                attr.attributedPath = loc.file;
            } else {
                // Non-strict direct analyzeRtlilJson unit test with synthetic in-memory filename (e.g. "top.v").
                attr.verified = true;
                attr.attributedPath = loc.file;
            }
            cacheIt = attributionCache_.emplace(rawUtf8, std::move(attr)).first;
        }

        const auto& attr = cacheIt->second;
        if (!attr.verified) {
            recordUnverified(rawUtf8);
            return false;
        }
        // Validate source line bounds when known line count is available (allow +1 for EOF line).
        if (attr.knownLineCount > 0 && (loc.line == 0 || loc.line > attr.knownLineCount + 1)) {
            recordUnverified(rawUtf8);
            return false;
        }
        loc.file = attr.attributedPath;
        return true;
    }

    bool containsOrInsert(std::string_view ruleId, std::size_t line,
                          const std::filesystem::path& file, bool unverified = false) {
        auto key = makeKey(ruleId, line, file, unverified);
        return !seenKeys_.insert(std::move(key)).second;
    }

    bool hasUnverifiedSrc() const noexcept { return !unverifiedSrcPaths_.empty(); }
    const std::vector<std::string>& unverifiedSrcPaths() const noexcept { return unverifiedSrcPaths_; }

private:
    struct KnownFileInfo {
        std::filesystem::path preferredPath;
        std::size_t lineCount{0};
        bool fromPrimaryInput{false};
    };
    struct PathAttribution {
        bool verified{false};
        std::string physId;
        std::filesystem::path attributedPath;
        std::size_t knownLineCount{0};
    };
    struct DedupKey {
        std::string ruleId;
        std::size_t line{0};
        std::string fileIdentity;
        bool operator==(const DedupKey&) const = default;
    };
    struct DedupKeyHash {
        std::size_t operator()(const DedupKey& k) const noexcept {
            std::size_t h = std::hash<std::string>{}(k.ruleId);
            h ^= std::hash<std::size_t>{}(k.line) + 0x9e3779b9U + (h << 6) + (h >> 2);
            h ^= std::hash<std::string>{}(k.fileIdentity) + 0x9e3779b9U + (h << 6) + (h >> 2);
            return h;
        }
    };

    void recordUnverified(const std::string& rawUtf8) {
        if (unverifiedSeen_.insert(rawUtf8).second) {
            unverifiedSrcPaths_.push_back(rawUtf8);
        }
    }

    std::filesystem::path resolvePath(const std::filesystem::path& rawPath, bool& ambiguousOut) const {
        ambiguousOut = false;
        std::error_code ec;
        if (std::filesystem::exists(rawPath, ec) && !ec) {
            const auto canon = std::filesystem::canonical(rawPath, ec);
            if (!ec) return canon;
            ec.clear();
            const auto weak = std::filesystem::weakly_canonical(rawPath, ec);
            return ec ? rawPath : weak;
        }
        ec.clear();
        if (rawPath.is_relative()) {
            std::optional<std::filesystem::path> uniqueMatch;
            bool ambiguous = false;
            for (const auto& base : baseDirs_) {
                const auto cand = base / rawPath;
                std::error_code cec;
                if (std::filesystem::exists(cand, cec) && !cec) {
                    auto canon = std::filesystem::canonical(cand, cec);
                    if (cec) {
                        cec.clear();
                        canon = std::filesystem::weakly_canonical(cand, cec);
                    }
                    const auto finalCand = cec ? cand : canon;
                    if (!uniqueMatch) {
                        uniqueMatch = finalCand;
                    } else {
                        std::error_code eec;
                        const bool same = (finalCand == *uniqueMatch) ||
                                          (std::filesystem::equivalent(finalCand, *uniqueMatch, eec) && !eec);
                        if (!same) {
                            ambiguous = true;
                            break;
                        }
                    }
                }
            }
            if (ambiguous) {
                ambiguousOut = true;
                return rawPath;
            }
            if (uniqueMatch) return *uniqueMatch;
        }
        if (rawPath.is_absolute()) {
            const auto canon = std::filesystem::weakly_canonical(rawPath, ec);
            return ec ? rawPath : canon;
        }
        return rawPath;
    }

#ifdef _WIN32
    static std::optional<std::string> win32PhysicalFileId(const std::filesystem::path& path) {
        const std::wstring wide = path.wstring();
        if (wide.empty()) return std::nullopt;
        // dwDesiredAccess = 0 requests metadata-only handle (works on read-only/locked files)
        HANDLE h = ::CreateFileW(
            wide.c_str(),
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return std::nullopt;
        }
        struct HandleGuard {
            HANDLE handle;
            ~HandleGuard() { ::CloseHandle(handle); }
        } guard{h};

        // Prefer 128-bit NTFS/ReFS FileIdInfo when available (Windows 8 / Server 2012+)
        FILE_ID_INFO fid{};
        if (::GetFileInformationByHandleEx(h, FileIdInfo, &fid, sizeof(fid))) {
            static constexpr char kHex[] = "0123456789abcdef";
            std::string key = "W128:" + std::to_string(static_cast<unsigned long long>(fid.VolumeSerialNumber)) + ":";
            key.reserve(key.size() + 32);
            for (unsigned char b : fid.FileId.Identifier) {
                key.push_back(kHex[(b >> 4) & 0x0Fu]);
                key.push_back(kHex[b & 0x0Fu]);
            }
            return key;
        }
        BY_HANDLE_FILE_INFORMATION bhfi{};
        if (::GetFileInformationByHandle(h, &bhfi)) {
            return "W64:" + std::to_string(static_cast<unsigned long>(bhfi.dwVolumeSerialNumber)) +
                   ":" + std::to_string(static_cast<unsigned long>(bhfi.nFileIndexHigh)) +
                   ":" + std::to_string(static_cast<unsigned long>(bhfi.nFileIndexLow));
        }
        return std::nullopt;
    }
#endif

    static std::optional<std::string> queryPhysicalId(const std::filesystem::path& resolvedPath) {
        if (resolvedPath.empty()) return std::nullopt;
#ifndef _WIN32
        struct stat st{};
        if (::stat(resolvedPath.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            return "I:" + std::to_string(static_cast<unsigned long long>(st.st_dev)) +
                   ":" + std::to_string(static_cast<unsigned long long>(st.st_ino));
        }
        return std::nullopt;
#else
        return win32PhysicalFileId(resolvedPath);
#endif
    }

    const std::string& canonicalIdentityKey(const std::filesystem::path& rawPath) {
        if (rawPath.empty()) {
            static const std::string kEmpty = "E:";
            return kEmpty;
        }
        // Cache key uses raw path string so symlink/junction + `..` is never collapsed prior to OS lookup
        const std::string rawStr = core::pathToGenericUtf8(rawPath);
        if (const auto it = pathIdentityCache_.find(rawStr); it != pathIdentityCache_.end()) {
            return it->second;
        }
        bool ambig = false;
        const auto res = resolvePath(rawPath, ambig);
        std::string idKey;
        if (!ambig) {
            if (const auto phys = queryPhysicalId(res)) {
                idKey = *phys;
            }
        }
        if (idKey.empty()) {
            idKey = "P:" + core::pathToGenericUtf8(res);
        }
        return pathIdentityCache_.emplace(rawStr, std::move(idKey)).first->second;
    }

    DedupKey makeKey(std::string_view ruleId, std::size_t line,
                     const std::filesystem::path& file, bool unverified) {
        if (unverified) {
            return DedupKey{std::string(ruleId), line, "U:" + core::pathToGenericUtf8(file)};
        }
        return DedupKey{std::string(ruleId), line, canonicalIdentityKey(file)};
    }

    bool strictIdentityVerification_{false};
    std::vector<std::filesystem::path> baseDirs_;
    std::unordered_map<std::string, KnownFileInfo> knownByPhysId_;
    std::unordered_map<std::string, PathAttribution> attributionCache_;
    std::unordered_map<std::string, std::string> pathIdentityCache_;
    std::unordered_set<DedupKey, DedupKeyHash> seenKeys_;
    std::unordered_set<std::string> unverifiedSeen_;
    std::vector<std::string> unverifiedSrcPaths_;
};

bool addNetlistViolation(AnalysisResult& result, const AnalysisOptions& options,
                         std::string_view gjbClauseId, std::string_view genericRuleId,
                         Severity fallbackSeverity, const std::string& message,
                         const std::string& description, const std::string& recommendation,
                         const ParsedSrcLoc& rawLoc, const std::string& moduleName,
                         const std::string& signalName = {},
                         NetlistViolationDedupIndex* dedupIndex = nullptr) {
    const bool useGjb10157 = (options.standardId == "GJB10157-2021");
    const std::string ruleId = useGjb10157 ? std::string(gjbClauseId) : std::string(genericRuleId);
    if (ruleId.empty() || isDisabledRule(options, ruleId)) return false;
    ParsedSrcLoc loc = rawLoc;
    bool unverified = false;
    if (dedupIndex) {
        unverified = !dedupIndex->attributeYosysLocation(loc);
        if (dedupIndex->containsOrInsert(ruleId, loc.line, loc.file, unverified)) return false;
    } else if (hasDuplicateViolation(result, options, ruleId, loc.file, loc.line)) {
        return false;
    }

    Severity sev = fallbackSeverity;
    if (useGjb10157) {
        if (const auto entry = findStandardRule(ruleId)) sev = entry->severity;
    } else if (const auto def = findRule(ruleId)) {
        sev = def->severity;
    }
    Violation v;
    v.ruleId = ruleId;
    v.severity = sev;
    v.message = "[RTLIL细化校验] " + message;
    v.description = description;
    v.recommendation = recommendation;
    v.file = loc.file;
    v.line = loc.line;
    v.column = loc.column;
    if (!moduleName.empty()) v.module = moduleName;
    if (!signalName.empty()) v.signal = signalName;
    result.violations.push_back(std::move(v));
    return true;
}

bool isExecutableFile(const std::filesystem::path& p) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec)) return false;
#ifndef _WIN32
    return ::access(p.c_str(), X_OK) == 0;
#else
    return true;
#endif
}

std::optional<std::filesystem::path> currentExecutableDir() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH];
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(buf).parent_path();
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            std::error_code ec;
            auto canon = std::filesystem::weakly_canonical(std::filesystem::path(buf.c_str()), ec);
            if (!ec) return canon.parent_path();
            return std::filesystem::path(buf.c_str()).parent_path();
        }
    }
#else
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) return p.parent_path();
#endif
    return std::nullopt;
}

} // namespace

std::optional<std::filesystem::path>
findYosysExecutable(const std::optional<std::filesystem::path>& hint) {
    try {
        // M3-B02: If caller explicitly specified --yosys-path, honor it strictly;
        // do NOT silently fall back to bundled Yosys when the explicit path is missing!
        if (hint && !hint->empty()) {
            if (isExecutableFile(*hint)) return *hint;
            return std::nullopt;
        }

        // 1. Always prefer the built-in bundled Yosys inside the application package first.
        if (const auto exeDir = currentExecutableDir()) {
            const std::vector<std::filesystem::path> bundledCandidates{
#ifdef _WIN32
                *exeDir / "tools" / "yosys.exe",
                *exeDir / "yosys.exe",
#else
                *exeDir / ".." / "Resources" / "tools" / "yosys",
                *exeDir / "FPGA HDL Static Analyzer.app" / "Contents" / "Resources" / "tools" / "yosys",
                *exeDir / "tools" / "yosys",
                *exeDir / ".." / "share" / "fpga-analyzer" / "tools" / "yosys",
#endif
            };
            for (const auto& candidate : bundledCandidates) {
                if (isExecutableFile(candidate)) return candidate.lexically_normal();
            }
            // M3-C-R08 / R10: If this binary belongs to a self-contained packaged distribution
            // (indicated by bundled_tools_manifest.json) and its bundled Yosys is missing,
            // refuse silent fallback to host/dev-machine Homebrew/PATH tools so missing bundled
            // tools are reported explicitly as unavailable/incomplete.
            const std::vector<std::filesystem::path> manifestMarkers{
#ifdef _WIN32
                *exeDir / "bundled_tools_manifest.json",
                *exeDir / "tools" / "bundled_tools_manifest.json",
#else
                *exeDir / ".." / "Resources" / "bundled_tools_manifest.json",
                *exeDir / "FPGA HDL Static Analyzer.app" / "Contents" / "Resources" / "bundled_tools_manifest.json",
                *exeDir / "bundled_tools_manifest.json",
#endif
            };
            for (const auto& marker : manifestMarkers) {
                std::error_code mEc;
                if (std::filesystem::is_regular_file(marker, mEc) && !mEc) {
                    return std::nullopt;
                }
            }
        }

#ifdef _WIN32
        auto readWinEnv = [](const wchar_t* varName) -> std::wstring {
            const DWORD needed = GetEnvironmentVariableW(varName, nullptr, 0);
            if (needed == 0) return {};
            std::wstring value(needed, L'\0');
            const DWORD written = GetEnvironmentVariableW(varName, value.data(), needed);
            if (written == 0 || written >= needed) return {};
            value.resize(written);
            return value;
        };
        const std::array<std::wstring_view, 4> names{L"yosys.exe", L"yowasp-yosys.exe", L"yosys", L"yowasp-yosys"};
        if (const auto pathEnv = readWinEnv(L"PATH"); !pathEnv.empty()) {
            std::wstring_view pathView(pathEnv);
            std::size_t start = 0;
            while (start <= pathView.size()) {
                const auto end = pathView.find(L';', start);
                auto dir = pathView.substr(start, end == std::wstring_view::npos ? pathView.size() - start : end - start);
                while (!dir.empty() && (dir.front() == L' ' || dir.front() == L'"')) dir.remove_prefix(1);
                while (!dir.empty() && (dir.back() == L' ' || dir.back() == L'"')) dir.remove_suffix(1);
                if (!dir.empty()) {
                    for (const auto name : names) {
                        const auto candidate = std::filesystem::path(dir) / name;
                        if (isExecutableFile(candidate)) return candidate;
                    }
                }
                if (end == std::wstring_view::npos) break;
                start = end + 1;
            }
        }
        std::vector<std::filesystem::path> hints;
        if (const auto profile = readWinEnv(L"USERPROFILE"); !profile.empty()) {
            hints.push_back(std::filesystem::path(profile) / L".local" / L"bin" / L"yowasp-yosys.exe");
            hints.push_back(std::filesystem::path(profile) / L".local" / L"bin" / L"yosys.exe");
        }
        for (const auto& candidate : hints) {
            if (isExecutableFile(candidate)) return candidate;
        }
#else
        const std::array<std::string_view, 2> names{"yosys", "yowasp-yosys"};
        if (const char* pathEnv = std::getenv("PATH")) {
            std::string_view pathView(pathEnv);
            std::size_t start = 0;
            while (start <= pathView.size()) {
                const auto end = pathView.find(':', start);
                const auto dir = pathView.substr(start, end == std::string_view::npos ? pathView.size() - start : end - start);
                if (!dir.empty()) {
                    for (const auto name : names) {
                        const auto candidate = std::filesystem::path(dir) / name;
                        if (isExecutableFile(candidate)) return candidate;
                    }
                }
                if (end == std::string_view::npos) break;
                start = end + 1;
            }
        }

        std::vector<std::filesystem::path> hints{
            "/opt/homebrew/bin/yosys",
            "/opt/homebrew/bin/yowasp-yosys",
            "/usr/local/bin/yosys",
            "/usr/local/bin/yowasp-yosys"
        };
        if (const char* home = std::getenv("HOME")) {
            hints.push_back(std::filesystem::path(home) / ".local" / "bin" / "yowasp-yosys");
            hints.push_back(std::filesystem::path(home) / ".local" / "bin" / "yosys");
        }
        for (const auto& candidate : hints) {
            if (isExecutableFile(candidate)) return candidate;
        }
#endif
    } catch (...) {
        return std::nullopt;
    }
    return std::nullopt;
}

namespace {

YosysBackendReport analyzeRtlilJsonImpl(std::string_view rtlilJson,
                                        const AnalysisOptions& options,
                                        AnalysisResult& result,
                                        const std::vector<std::filesystem::path>& extraKnownFiles,
                                        bool strictIdentityVerification) {
    YosysBackendReport report;
    report.available = true;
    report.jsonBytes = rtlilJson.size();

#if defined(FPGA_HAS_RUST_KERNEL)
    const fpga::rust::YosysResultPtr raw(fpga_rust_analyze_yosys_rtlil_json(
        reinterpret_cast<const std::uint8_t*>(rtlilJson.data()), rtlilJson.size()));
    if (!raw) {
        report.parseStatus = "failed";
        report.analysisStatus = "not_run";
        report.failureCode = "yosys_invalid_json";
        report.statusMessage = "RTLIL JSON 解析失败";
        return report;
    }
    report.parseJsonMs = raw->parse_json_ms;
    report.netlistMs = raw->netlist_ms;
    if (raw->executed == 0) {
        report.parseStatus = "failed";
        report.analysisStatus = "not_run";
        report.failureCode = "yosys_invalid_json";
        report.statusMessage = (raw->error && raw->error[0] != '\0')
            ? std::string(raw->error)
            : "RTLIL JSON 解析失败";
        return report;
    }
    report.parseStatus = "ok";
    report.modulesElaborated = raw->modules_elaborated;
    report.blackboxModules = raw->blackbox_modules;

    const bool hasVerilogModulesInResult = std::any_of(
        result.structure.begin(), result.structure.end(),
        [](const parser::DesignUnitInfo& u) {
            return u.kind == parser::DesignUnitKind::VerilogModule;
        });
    if (report.modulesElaborated == 0 && report.blackboxModules == 0 && hasVerilogModulesInResult) {
        report.executed = false;
        report.analysisStatus = "failed";
        report.failureCode = "yosys_empty_netlist";
        report.statusMessage = "RTLIL 网表异常：输入包含可综合模块，但细化网表 modules 为空（已保留内置 C++20 静态结果）";
        return report;
    }

    report.executed = true;
    report.analysisStatus = "ok";

    std::size_t added = 0;
    NetlistViolationDedupIndex dedupIndex(result, options, extraKnownFiles, strictIdentityVerification);
    if (raw->findings && raw->findings_len > 0) {
        for (std::size_t i = 0; i < raw->findings_len; ++i) {
            const auto& f = raw->findings[i];
            ParsedSrcLoc loc;
            if (f.file && f.file[0] != '\0') loc.file = core::pathFromUtf8(f.file);
            loc.line = static_cast<std::size_t>(f.line > 0 ? f.line : 1);
            loc.column = static_cast<std::size_t>(f.column > 0 ? f.column : 1);
            const Severity sev = (f.severity == 0) ? Severity::Warning : Severity::Error;
            if (addNetlistViolation(
                    result, options,
                    f.gjb_clause_id ? f.gjb_clause_id : "",
                    f.generic_rule_id ? f.generic_rule_id : "",
                    sev,
                    f.message ? f.message : "",
                    f.description ? f.description : "",
                    f.recommendation ? f.recommendation : "",
                    loc,
                    f.module_name ? f.module_name : "",
                    f.signal_name ? f.signal_name : "",
                    &dedupIndex)) {
                ++added;
            }
        }
    }
    report.netlistFindingsAdded = added;
    if (dedupIndex.hasUnverifiedSrc()) {
        report.srcIdentityUnverified = true;
        report.unverifiedSrcPaths = dedupIndex.unverifiedSrcPaths();
        report.analysisStatus = "partial";
        report.failureCode = "yosys_src_identity_unverified";
        report.statusMessage = "RTLIL 细化校验完成，但存在 " +
            std::to_string(report.unverifiedSrcPaths.size()) +
            " 个无法验证物理归属的源文件路径（已保留诊断并标记为部分完成）";
    } else {
        report.statusMessage = "RTLIL 综合细化校验完成：细化模块 " +
            std::to_string(report.modulesElaborated) + " 个，黑盒 " +
            std::to_string(report.blackboxModules) + " 个，补充检出 " +
            std::to_string(added) + " 项网表级问题";
    }
    return report;
#else
    using Clock = std::chrono::steady_clock;
    auto elapsedMs = [](Clock::time_point a, Clock::time_point b) -> double {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };

    const auto tParseStart = Clock::now();
    const auto parsedRes = core::parseJson(rtlilJson);
    const auto& rootOpt = parsedRes.value;
    const auto tParseEnd = Clock::now();
    report.parseJsonMs = elapsedMs(tParseStart, tParseEnd);
    if (!rootOpt || !rootOpt->isObject()) {
        report.parseStatus = "failed";
        report.analysisStatus = "not_run";
        report.failureCode = "yosys_invalid_json";
        report.statusMessage = parsedRes.error.empty()
            ? "RTLIL JSON 解析失败"
            : ("RTLIL JSON 解析失败：" + parsedRes.error);
        return report;
    }
    const auto* modulesVal = rootOpt->field("modules");
    const auto* modulesObj = modulesVal ? modulesVal->asObject() : nullptr;
    if (!modulesObj) {
        report.parseStatus = "failed";
        report.analysisStatus = "not_run";
        report.failureCode = "yosys_invalid_json";
        report.statusMessage = "RTLIL JSON 缺少 modules 节点";
        return report;
    }

    report.parseStatus = "ok";
    report.executed = true;
    const auto tNetlistStart = Clock::now();

    static const std::unordered_set<std::string_view> kLatchCells{
        "$dlatch", "$adlatch", "$dlatchsr", "$sr"
    };
    static const std::unordered_set<std::string_view> kAsyncFfCells{
        "$adff", "$adffe", "$aldff", "$aldffe"
    };
    static const std::unordered_set<std::string_view> kSyncFfCells{
        "$sdff", "$sdffe", "$sdffce"
    };
    static const std::unordered_set<std::string_view> kSeqBoundaryCells{
        "$dff", "$dffe", "$adff", "$adffe", "$aldff", "$aldffe",
        "$sdff", "$sdffe", "$sdffce", "$dlatch", "$adlatch", "$dlatchsr", "$sr",
        "$mem", "$mem_v2", "$memrd", "$memrd_v2", "$memwr", "$memwr_v2"
    };
    static const std::unordered_set<std::string_view> kNonSynthMetaCells{
        "$scopeinfo", "$print", "$check", "$assert", "$assume", "$cover",
        "$live", "$fair", "$initstate", "$anyconst", "$anyseq",
        "$allconst", "$allseq", "$specify2", "$specify3", "$specrule"
    };
    static const std::unordered_set<std::string_view> kCompareCells{
        "$eq", "$ne", "$eqx", "$nex", "$lt", "$le", "$gt", "$ge"
    };
    static const std::unordered_set<std::string_view> kBitwiseCells{
        "$and", "$or", "$xor", "$xnor"
    };
    static const std::unordered_set<std::string_view> kArithCells{
        "$add", "$sub", "$mul", "$div", "$mod"
    };
    static const std::unordered_set<std::string_view> kMemCells{
        "$memrd", "$memwr", "$memrd_v2", "$memwr_v2"
    };

    // C-CL04 / C-CL05: Bit-level hierarchical port-to-port combinational dependency
    // summary (exact mirror of Rust `fpga_json::yosys`) so `$paramod\...` and plain
    // submodule instances respect internal sequential boundaries and blackboxes.
    using PortBitKey = std::pair<std::string, std::size_t>;
    using ModuleCombSummary = std::map<PortBitKey, std::vector<PortBitKey>>;
    std::unordered_map<std::string, ModuleCombSummary> summaryCache;
    std::unordered_set<std::string> summaryInProgress;

    std::function<ModuleCombSummary(const std::string&)> computeModuleCombSummary;
    auto addCellCombEdges = [&](const core::JsonValue& cellVal,
                                const std::string& cellType,
                                std::unordered_map<std::int64_t, std::vector<std::int64_t>>& adj,
                                std::int64_t& nextVirt) {
        const auto* connsVal = cellVal.field("connections");
        const auto* connsObj = connsVal ? connsVal->asObject() : nullptr;
        if (!connsObj || connsObj->empty() || cellType.empty()) return;

        if (const auto childIt = modulesObj->find(cellType); childIt != modulesObj->end() && childIt->second.isObject()) {
            if (isBlackboxAttr(childIt->second.field("attributes"))) return;
            const auto summary = computeModuleCombSummary(cellType);
            for (const auto& [outKey, inDeps] : summary) {
                const auto oIt = connsObj->find(outKey.first);
                if (oIt == connsObj->end() || !oIt->second.asArray()) continue;
                const auto& oArr = *oIt->second.asArray();
                if (outKey.second >= oArr.size()) continue;
                const auto pOutBit = oArr[outKey.second].asInt();
                if (!pOutBit) continue;
                auto& dst = adj[*pOutBit];
                for (const auto& inKey : inDeps) {
                    const auto iIt = connsObj->find(inKey.first);
                    if (iIt == connsObj->end() || !iIt->second.asArray()) continue;
                    const auto& iArr = *iIt->second.asArray();
                    if (inKey.second >= iArr.size()) continue;
                    if (const auto pInBit = iArr[inKey.second].asInt()) {
                        dst.push_back(*pInBit);
                    }
                }
            }
            return;
        }

        if (!cellType.starts_with('$') || kSeqBoundaryCells.contains(cellType) ||
            kNonSynthMetaCells.contains(cellType)) {
            return;
        }
        const auto* portDirsVal = cellVal.field("port_directions");
        const auto* portDirsObj = portDirsVal ? portDirsVal->asObject() : nullptr;
        std::vector<std::string> sortedPorts;
        sortedPorts.reserve(connsObj->size());
        for (const auto& [pname, _] : *connsObj) sortedPorts.push_back(pname);
        std::sort(sortedPorts.begin(), sortedPorts.end());

        std::vector<std::int64_t> inBits;
        std::vector<std::int64_t> outBits;
        for (const auto& pname : sortedPorts) {
            const auto& bitsVal = connsObj->at(pname);
            if (!bitsVal.asArray()) continue;
            bool isOut = (pname == "Y" || pname == "Q");
            if (portDirsObj) {
                if (const auto dIt = portDirsObj->find(pname);
                    dIt != portDirsObj->end() && dIt->second.asString()) {
                    isOut = (*dIt->second.asString() == "output");
                }
            }
            for (const auto& b : *bitsVal.asArray()) {
                if (const auto id = b.asInt()) {
                    if (isOut) outBits.push_back(*id);
                    else inBits.push_back(*id);
                }
            }
        }
        if (outBits.empty() || inBits.empty()) return;
        if (outBits.size() == 1) {
            auto& deps = adj[outBits[0]];
            deps.insert(deps.end(), inBits.begin(), inBits.end());
        } else {
            const std::int64_t cellNode = nextVirt--;
            for (const auto ob : outBits) adj[ob].push_back(cellNode);
            adj[cellNode] = std::move(inBits);
        }
    };

    computeModuleCombSummary = [&](const std::string& targetMod) -> ModuleCombSummary {
        if (const auto cached = summaryCache.find(targetMod); cached != summaryCache.end()) {
            return cached->second;
        }
        ModuleCombSummary summary;
        const auto mIt = modulesObj->find(targetMod);
        if (mIt == modulesObj->end() || !mIt->second.isObject()) return summary;
        const auto& modVal = mIt->second;
        if (isBlackboxAttr(modVal.field("attributes"))) return summary;
        if (!summaryInProgress.insert(targetMod).second) return summary;

        std::unordered_map<std::int64_t, std::vector<PortBitKey>> inputBitMap;
        std::vector<std::tuple<std::string, std::size_t, std::int64_t>> outputPortBits;
        if (const auto* portsVal = modVal.field("ports"); portsVal && portsVal->asObject()) {
            std::vector<std::string> portNames;
            for (const auto& [pn, _] : *portsVal->asObject()) portNames.push_back(pn);
            std::sort(portNames.begin(), portNames.end());
            for (const auto& pn : portNames) {
                const auto& pv = portsVal->asObject()->at(pn);
                if (!pv.isObject()) continue;
                const auto* dirVal = pv.field("direction");
                const auto* bitsVal = pv.field("bits");
                if (!dirVal || !dirVal->asString() || !bitsVal || !bitsVal->asArray()) continue;
                const std::string& dir = *dirVal->asString();
                const bool isIn = (dir == "input" || dir == "inout");
                const bool isOut = (dir == "output" || dir == "inout");
                const auto& arr = *bitsVal->asArray();
                for (std::size_t idx = 0; idx < arr.size(); ++idx) {
                    if (const auto id = arr[idx].asInt()) {
                        if (isIn) inputBitMap[*id].emplace_back(pn, idx);
                        if (isOut) outputPortBits.emplace_back(pn, idx, *id);
                    }
                }
            }
        }

        if (!inputBitMap.empty() && !outputPortBits.empty()) {
            std::unordered_map<std::int64_t, std::vector<std::int64_t>> localAdj;
            std::int64_t nextVirt = -1;
            if (const auto* cVal = modVal.field("cells"); cVal && cVal->asObject()) {
                std::vector<std::string> cNames;
                cNames.reserve(cVal->asObject()->size());
                for (const auto& [cn, _] : *cVal->asObject()) cNames.push_back(cn);
                std::sort(cNames.begin(), cNames.end());
                for (const auto& cn : cNames) {
                    const auto& cv = cVal->asObject()->at(cn);
                    if (!cv.isObject()) continue;
                    const auto* tv = cv.field("type");
                    if (!tv || !tv->asString()) continue;
                    addCellCombEdges(cv, *tv->asString(), localAdj, nextVirt);
                }
            }

            std::unordered_map<std::int64_t, std::uint32_t> visitedEpoch;
            std::vector<std::int64_t> queue;
            std::uint32_t epoch = 0;
            for (const auto& [outPort, outIdx, outBit] : outputPortBits) {
                if (++epoch == 0) { visitedEpoch.clear(); epoch = 1; }
                queue.clear();
                visitedEpoch[outBit] = epoch;
                queue.push_back(outBit);
                std::vector<PortBitKey> deps;
                for (std::size_t head = 0; head < queue.size(); ++head) {
                    const std::int64_t cur = queue[head];
                    if (const auto inIt = inputBitMap.find(cur); inIt != inputBitMap.end()) {
                        for (const auto& pk : inIt->second) {
                            if (pk.first != outPort || pk.second != outIdx) deps.push_back(pk);
                        }
                    }
                    if (const auto aIt = localAdj.find(cur); aIt != localAdj.end()) {
                        for (const auto nxt : aIt->second) {
                            if (visitedEpoch[nxt] != epoch) {
                                visitedEpoch[nxt] = epoch;
                                queue.push_back(nxt);
                            }
                        }
                    }
                }
                if (!deps.empty()) {
                    std::sort(deps.begin(), deps.end());
                    deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
                    summary[{outPort, outIdx}] = std::move(deps);
                }
            }
        }

        summaryInProgress.erase(targetMod);
        summaryCache.emplace(targetMod, summary);
        return summary;
    };

    std::size_t added = 0;
    NetlistViolationDedupIndex dedupIndex(result, options, extraKnownFiles, strictIdentityVerification);
    std::vector<std::string> sortedModNames;
    sortedModNames.reserve(modulesObj->size());
    for (const auto& [mn, _] : *modulesObj) sortedModNames.push_back(mn);
    std::sort(sortedModNames.begin(), sortedModNames.end());

    for (const auto& modName : sortedModNames) {
        const auto& modVal = modulesObj->at(modName);
        if (!modVal.isObject()) continue;
        const auto* modAttrs = modVal.field("attributes");
        if (isBlackboxAttr(modAttrs)) {
            ++report.blackboxModules;
            continue;
        }
        ++report.modulesElaborated;

        ParsedSrcLoc modLoc;
        if (modAttrs) {
            if (const auto* s = modAttrs->field("src"); s && s->asString()) {
                modLoc = parseYosysSrc(*s->asString());
            }
        }

        // Map integer net bit -> lexicographically smallest non-internal signal name
        std::unordered_map<std::int64_t, std::string> bitToSignalName;
        if (const auto* netnames = modVal.field("netnames"); netnames && netnames->asObject()) {
            std::vector<std::string> sortedNets;
            sortedNets.reserve(netnames->asObject()->size());
            for (const auto& [nname, _] : *netnames->asObject()) {
                if (!nname.starts_with('$')) sortedNets.push_back(nname);
            }
            std::sort(sortedNets.begin(), sortedNets.end());
            for (const auto& nname : sortedNets) {
                const auto& nval = netnames->asObject()->at(nname);
                const auto* bits = nval.field("bits");
                if (!bits || !bits->asArray()) continue;
                for (const auto& b : *bits->asArray()) {
                    if (const auto id = b.asInt()) bitToSignalName.try_emplace(*id, nname);
                }
            }
        }

        const auto* cellsVal = modVal.field("cells");
        const auto* cellsObj = cellsVal ? cellsVal->asObject() : nullptr;
        if (!cellsObj) continue;

        std::vector<std::string> sortedCellNames;
        sortedCellNames.reserve(cellsObj->size());
        for (const auto& [cn, _] : *cellsObj) sortedCellNames.push_back(cn);
        std::sort(sortedCellNames.begin(), sortedCellNames.end());

        std::size_t asyncFfCount = 0;
        std::size_t syncFfCount = 0;
        std::optional<std::int64_t> firstAsyncPolarity;
        ParsedSrcLoc firstAsyncLoc = modLoc;
        ParsedSrcLoc firstSyncLoc = modLoc;
        bool polarityConflictReported = false;

        // Bit-level bipartite graph for combinational loop & multi-driver checks:
        // Positive IDs are Yosys net bits; negative IDs (-1, -2, ...) are virtual cell
        // junction nodes so wide cells ($pmux/$mux/$add) emit O(O + I) edges instead of
        // O(O * I) Cartesian bit-to-bit edges while preserving exact cycle reachability.
        struct DriverSite {
            std::string cellName;
            std::string cellType;
            ParsedSrcLoc loc;
        };
        std::unordered_map<std::int64_t, std::vector<DriverSite>> bitDrivers;
        std::unordered_map<std::int64_t, std::vector<std::int64_t>> combAdj;
        std::unordered_map<std::int64_t, ParsedSrcLoc> bitLoc;
        std::int64_t nextVirtualCellNode = -1;

        for (const auto& cellName : sortedCellNames) {
            const auto& cellVal = cellsObj->at(cellName);
            if (!cellVal.isObject()) continue;
            const auto* typeVal = cellVal.field("type");
            if (!typeVal || !typeVal->asString()) continue;
            const std::string& cellType = *typeVal->asString();
            const auto* cellAttrs = cellVal.field("attributes");
            ParsedSrcLoc cellLoc = modLoc;
            if (cellAttrs) {
                if (const auto* s = cellAttrs->field("src"); s && s->asString() && !s->asString()->empty()) {
                    cellLoc = parseYosysSrc(*s->asString());
                }
            }
            const auto* connsVal = cellVal.field("connections");
            const auto* connsObj = connsVal ? connsVal->asObject() : nullptr;
            const auto* paramsVal = cellVal.field("parameters");
            const auto* portDirsVal = cellVal.field("port_directions");
            const auto* portDirsObj = portDirsVal ? portDirsVal->asObject() : nullptr;

            auto portWidth = [&](std::string_view p) -> std::optional<std::size_t> {
                if (!connsObj) return std::nullopt;
                const auto it = connsObj->find(std::string(p));
                if (it == connsObj->end() || !it->second.asArray()) return std::nullopt;
                return it->second.asArray()->size();
            };

            // 1. Latch primitives ($dlatch / $adlatch / $dlatchsr / $sr)
            if (kLatchCells.contains(cellType)) {
                std::string sigName;
                if (connsObj) {
                    if (const auto qIt = connsObj->find("Q"); qIt != connsObj->end() && qIt->second.asArray()) {
                        for (const auto& b : *qIt->second.asArray()) {
                            if (const auto id = b.asInt()) {
                                if (auto nIt = bitToSignalName.find(*id); nIt != bitToSignalName.end()) {
                                    sigName = nIt->second;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (addNetlistViolation(result, options, "GJB10157.7.2.1", "RTL-INFERRED-LATCH",
                        Severity::Error,
                        "细化网表检出非预期锁存器单元 " + cellType +
                            (sigName.empty() ? "" : ("（信号 " + sigName + "）")),
                        "组合逻辑分支未完全覆盖导致综合出锁存器原语，易引入毛刺与时序收敛风险。",
                        "在组合块开头提供默认赋值或补全所有 if/case 的 else/default 分支。",
                        cellLoc, modName, sigName, &dedupIndex)) {
                    ++added;
                }
            }

            // 2. Elaborated operand width mismatch & arithmetic truncation
            if (kCompareCells.contains(cellType) || kBitwiseCells.contains(cellType) || kArithCells.contains(cellType)) {
                const auto aW = portWidth("A");
                const auto bW = portWidth("B");
                if (aW && bW && *aW != *bW) {
                    const std::string_view gjb = kCompareCells.contains(cellType)
                        ? "GJB10157.8.1"
                        : (kBitwiseCells.contains(cellType) ? "GJB10157.8.2" : "GJB10157.9.1.2");
                    const std::string_view gen = kCompareCells.contains(cellType)
                        ? "RTL-COMPARISON-WIDTH-MISMATCH"
                        : (kBitwiseCells.contains(cellType) ? "RTL-BITWISE-WIDTH-MISMATCH" : "RTL-ASSIGN-WIDTH-MISMATCH");
                    if (addNetlistViolation(result, options, gjb, gen, Severity::Error,
                            "细化运算单元 " + cellType + " 两侧操作数位宽不一致：左操作数 " +
                                std::to_string(*aW) + " 位，右操作数 " + std::to_string(*bW) + " 位",
                            "参数细化后的运算操作数位宽不匹配，存在隐式截断或符号扩展风险。",
                            "显式对齐操作数位宽（补齐高位或调整参数化位宽声明）。",
                            cellLoc, modName, "", &dedupIndex)) {
                        ++added;
                    }
                }
                if (kArithCells.contains(cellType)) {
                    const auto yW = portWidth("Y");
                    if (aW && bW && yW && *yW < std::max(*aW, *bW)) {
                        if (addNetlistViolation(result, options, "GJB10157.9.1.2", "RTL-ASSIGN-WIDTH-MISMATCH",
                                Severity::Error,
                                "细化算术单元 " + cellType + " 输出位宽 " + std::to_string(*yW) +
                                    " 位小于操作数最大位宽 " + std::to_string(std::max(*aW, *bW)) + " 位，存在截断",
                                "算术表达式结果位宽小于输入操作数位宽，高位结果将被截断。",
                                "扩展目标信号位宽或显式截取所需位段。",
                                cellLoc, modName, "", &dedupIndex)) {
                            ++added;
                        }
                    }
                }
            }

            // 3. Reset style mixing & async reset polarity consistency
            if (kAsyncFfCells.contains(cellType)) {
                if (asyncFfCount == 0) firstAsyncLoc = cellLoc;
                ++asyncFfCount;
                if (paramsVal) {
                    if (const auto* pol = paramsVal->field("ARST_POLARITY")) {
                        if (const auto pv = parseRtlilParamInt(*pol)) {
                            if (!firstAsyncPolarity) {
                                firstAsyncPolarity = *pv;
                            } else if (*firstAsyncPolarity != *pv && !polarityConflictReported) {
                                polarityConflictReported = true;
                                if (addNetlistViolation(result, options, "GJB10157.6.2.2", "RTL-RESET-POLARITY-CONFLICT",
                                        Severity::Error,
                                        "模块 " + modName + " 细化网表中存在高有效与低有效混合的异步复位触发器",
                                        "同一模块内异步复位触发器极性不统一，容易引发复位逻辑错误或时序违例。",
                                        "统一模块内所有异步复位触发器的有效极性（全低有效或全高有效）。",
                                        cellLoc, modName, "", &dedupIndex)) {
                                    ++added;
                                }
                            }
                        }
                    }
                }
            } else if (kSyncFfCells.contains(cellType)) {
                if (syncFfCount == 0) firstSyncLoc = cellLoc;
                ++syncFfCount;
            }

            // 4. Memory address over-width check
            if (kMemCells.contains(cellType) && paramsVal) {
                const auto addrW = portWidth("ADDR");
                const auto* sizeVal = paramsVal->field("SIZE");
                const auto depth = sizeVal ? parseRtlilParamInt(*sizeVal) : std::nullopt;
                if (addrW && depth && *depth > 0 && *addrW > 0 && *addrW < 30) {
                    const std::uint64_t addrSpace = 1ULL << *addrW;
                    if (addrSpace > static_cast<std::uint64_t>(*depth) * 2ULL) {
                        if (addNetlistViolation(result, options, "GJB10157.9.4.8", "RTL-INDEX-OUT-OF-RANGE",
                                Severity::Error,
                                "存储器访问单元 " + cellType + " 地址位宽 " + std::to_string(*addrW) +
                                    " 位（寻址范围 " + std::to_string(addrSpace) + "）显著超过存储器深度 " +
                                    std::to_string(*depth) + "，存在越界访问风险",
                                "过宽的存储器地址总线可能访问未定义存储空间。",
                                "将地址总线位宽约束为 $clog2(DEPTH) 并增加越界保护。",
                                cellLoc, modName, "", &dedupIndex)) {
                            ++added;
                        }
                    }
                }
            }

            // 5. Collect output drivers & hierarchical-aware combinational dependency edges
            const bool isSubmoduleInst = modulesObj->contains(cellType);
            if (connsObj && !connsObj->empty() &&
                (isSubmoduleInst || (cellType.starts_with('$') && !kNonSynthMetaCells.contains(cellType)))) {
                std::vector<std::int64_t> outBits;
                for (const auto& [pname, bitsVal] : *connsObj) {
                    if (!bitsVal.asArray()) continue;
                    bool isOut = (pname == "Y" || pname == "Q");
                    if (portDirsObj) {
                        if (const auto dIt = portDirsObj->find(pname);
                            dIt != portDirsObj->end() && dIt->second.asString()) {
                            isOut = (*dIt->second.asString() == "output");
                        }
                    } else if (isSubmoduleInst) {
                        isOut = false;
                        if (const auto childIt = modulesObj->find(cellType);
                            childIt != modulesObj->end() && childIt->second.isObject()) {
                            if (const auto* cp = childIt->second.field("ports"); cp && cp->asObject()) {
                                if (const auto pIt = cp->asObject()->find(pname);
                                    pIt != cp->asObject()->end() && pIt->second.isObject()) {
                                    if (const auto* dv = pIt->second.field("direction");
                                        dv && dv->asString() && *dv->asString() == "output") {
                                        isOut = true;
                                    }
                                }
                            }
                        }
                    }
                    if (isOut) {
                        for (const auto& b : *bitsVal.asArray()) {
                            if (const auto id = b.asInt()) outBits.push_back(*id);
                        }
                    }
                }
                if (!isSubmoduleInst && cellType != "$tribuf") {
                    for (const auto ob : outBits) {
                        bitDrivers[ob].push_back({cellName, cellType, cellLoc});
                        bitLoc.try_emplace(ob, cellLoc);
                    }
                } else if (isSubmoduleInst) {
                    for (const auto ob : outBits) {
                        bitLoc.try_emplace(ob, cellLoc);
                    }
                }
                addCellCombEdges(cellVal, cellType, combAdj, nextVirtualCellNode);
            }
        }

        // Emit mixed sync/async reset finding if both exist in same module
        if (asyncFfCount > 0 && syncFfCount > 0) {
            if (addNetlistViolation(result, options, "GJB10157.6.2.1", "RTL-MIXED-RESET-STYLE",
                    Severity::Warning,
                    "模块 " + modName + " 细化网表同时包含异步复位触发器（" +
                        std::to_string(asyncFfCount) + " 个）与同步复位触发器（" +
                        std::to_string(syncFfCount) + " 个）",
                    "同一模块混用同步复位与异步复位不利于复位树综合与静态时序收敛。",
                    "在同一设计模块中保持复位策略一致。",
                    firstSyncLoc.line > 1 ? firstSyncLoc : firstAsyncLoc, modName, "", &dedupIndex)) {
                ++added;
            }
        }

        // Emit multi-driver net findings (sorted by bitId for 100% deterministic order)
        std::vector<std::int64_t> multiBits;
        for (const auto& [bitId, drivers] : bitDrivers) {
            if (drivers.size() >= 2) multiBits.push_back(bitId);
        }
        std::sort(multiBits.begin(), multiBits.end());
        std::unordered_set<std::string> reportedMultiSigs;
        for (const auto bitId : multiBits) {
            const auto& drivers = bitDrivers[bitId];
            const auto nameIt = bitToSignalName.find(bitId);
            const std::string sig = (nameIt != bitToSignalName.end())
                ? nameIt->second : ("net#" + std::to_string(bitId));
            if (!reportedMultiSigs.insert(sig).second) continue;
            if (addNetlistViolation(result, options, "GJB10157.9.1.1", "RTL-MULTI-DRIVER",
                    Severity::Error,
                    "细化网表检出多驱动冲突：信号 " + sig + " 被 " +
                        std::to_string(drivers.size()) + " 个非三态驱动单元同时驱动",
                    "同一网络存在多个非三态驱动源，仿真将产生 X 态且综合后将造成硬件总线竞争。",
                    "确保每个信号仅由单一过程块或连续赋值语句驱动。",
                    drivers.front().loc, modName, sig, &dedupIndex)) {
                ++added;
            }
        }

        // 6. Deterministic iterative Tarjan SCC combinational loop detection:
        // Exact mirror of Rust `fpga_json::yosys::find_combinational_cycle_sccs`.
        std::vector<std::int64_t> allNodes;
        allNodes.reserve(combAdj.size());
        for (auto& [node, adj] : combAdj) {
            allNodes.push_back(node);
            std::sort(adj.begin(), adj.end());
            adj.erase(std::unique(adj.begin(), adj.end()), adj.end());
        }
        std::sort(allNodes.begin(), allNodes.end());

        std::unordered_map<std::int64_t, std::uint32_t> indexMap;
        std::unordered_map<std::int64_t, std::uint32_t> lowlink;
        std::unordered_set<std::int64_t> onStack;
        std::vector<std::int64_t> tarjanStack;
        std::vector<std::pair<std::int64_t, std::size_t>> callStack;
        std::uint32_t nextIndex = 0;
        std::vector<std::vector<std::int64_t>> cyclicSccs;

        for (const auto start : allNodes) {
            if (indexMap.contains(start)) continue;
            indexMap[start] = nextIndex;
            lowlink[start] = nextIndex;
            ++nextIndex;
            tarjanStack.push_back(start);
            onStack.insert(start);
            callStack.emplace_back(start, 0);

            while (!callStack.empty()) {
                auto& top = callStack.back();
                const std::int64_t cur = top.first;
                const std::size_t idx = top.second;
                const auto adjIt = combAdj.find(cur);
                if (adjIt != combAdj.end() && idx < adjIt->second.size()) {
                    const std::int64_t w = adjIt->second[idx];
                    ++top.second;
                    if (!indexMap.contains(w)) {
                        if (combAdj.contains(w)) {
                            indexMap[w] = nextIndex;
                            lowlink[w] = nextIndex;
                            ++nextIndex;
                            tarjanStack.push_back(w);
                            onStack.insert(w);
                            callStack.emplace_back(w, 0);
                        }
                    } else if (onStack.contains(w)) {
                        lowlink[cur] = std::min(lowlink[cur], indexMap[w]);
                    }
                } else {
                    callStack.pop_back();
                    const std::uint32_t curLow = lowlink[cur];
                    const std::uint32_t curIdx = indexMap[cur];
                    if (!callStack.empty()) {
                        const std::int64_t parent = callStack.back().first;
                        lowlink[parent] = std::min(lowlink[parent], curLow);
                    }
                    if (curLow == curIdx) {
                        std::vector<std::int64_t> scc;
                        while (!tarjanStack.empty()) {
                            const std::int64_t member = tarjanStack.back();
                            tarjanStack.pop_back();
                            onStack.erase(member);
                            scc.push_back(member);
                            if (member == cur) break;
                        }
                        bool isCyclic = (scc.size() > 1);
                        if (!isCyclic && scc.size() == 1) {
                            const auto u = scc[0];
                            if (const auto uIt = combAdj.find(u); uIt != combAdj.end()) {
                                isCyclic = std::binary_search(uIt->second.begin(), uIt->second.end(), u);
                            }
                        }
                        if (isCyclic) cyclicSccs.push_back(std::move(scc));
                    }
                }
            }
        }

        struct LoopWitness {
            std::uint8_t unnamed{1};
            std::uint64_t revLine{0};
            std::string sig;
            std::string fileUtf8;
            ParsedSrcLoc loc;
            bool operator<(const LoopWitness& o) const {
                return std::tie(unnamed, revLine, sig, fileUtf8, loc.line, loc.column) <
                       std::tie(o.unnamed, o.revLine, o.sig, o.fileUtf8, o.loc.line, o.loc.column);
            }
        };
        std::vector<LoopWitness> witnesses;
        for (const auto& scc : cyclicSccs) {
            std::optional<LoopWitness> best;
            for (const auto node : scc) {
                if (node < 0) continue;
                const auto nameIt = bitToSignalName.find(node);
                const std::uint8_t unnamed = (nameIt != bitToSignalName.end()) ? 0 : 1;
                const std::string sig = (nameIt != bitToSignalName.end())
                    ? nameIt->second : ("net#" + std::to_string(node));
                const auto locIt = bitLoc.find(node);
                const ParsedSrcLoc loc = (locIt != bitLoc.end()) ? locIt->second : modLoc;
                const std::uint64_t revLine = std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(loc.line);
                LoopWitness cand{unnamed, revLine, sig, core::pathToUtf8(loc.file), loc};
                if (!best || cand < *best) best = std::move(cand);
            }
            if (best) witnesses.push_back(std::move(*best));
        }
        std::sort(witnesses.begin(), witnesses.end(), [](const LoopWitness& a, const LoopWitness& b) {
            return std::tie(a.sig, a.fileUtf8, a.loc.line, a.loc.column) <
                   std::tie(b.sig, b.fileUtf8, b.loc.line, b.loc.column);
        });
        std::unordered_set<std::string> reportedLoopSigs;
        for (const auto& w : witnesses) {
            if (!reportedLoopSigs.insert(w.sig).second) continue;
            if (addNetlistViolation(result, options, "GJB10157.7.2.2", "RTL-COMBINATIONAL-LOOP",
                    Severity::Error,
                    "细化网表检出纯组合逻辑环路（经过信号 " + w.sig + "）",
                    "组合逻辑输出直接或间接反馈到自身输入端且未经过寄存器打拍，会导致振荡与时序无法收敛。",
                    "在反馈路径中插入同步寄存器打拍以打断组合环路。",
                    w.loc, modName, w.sig, &dedupIndex)) {
                ++added;
            }
        }
    }

    const bool hasVerilogModulesInResult = std::any_of(
        result.structure.begin(), result.structure.end(),
        [](const parser::DesignUnitInfo& u) {
            return u.kind == parser::DesignUnitKind::VerilogModule;
        });
    if (report.modulesElaborated == 0 && report.blackboxModules == 0 && hasVerilogModulesInResult) {
        report.executed = false;
        report.analysisStatus = "failed";
        report.failureCode = "yosys_empty_netlist";
        report.netlistMs = elapsedMs(tNetlistStart, Clock::now());
        report.statusMessage = "RTLIL 网表异常：输入包含可综合模块，但细化网表 modules 为空（已保留内置 C++20 静态结果）";
        return report;
    }

    report.netlistFindingsAdded = added;
    report.netlistMs = elapsedMs(tNetlistStart, Clock::now());
    if (dedupIndex.hasUnverifiedSrc()) {
        report.srcIdentityUnverified = true;
        report.unverifiedSrcPaths = dedupIndex.unverifiedSrcPaths();
        report.analysisStatus = "partial";
        report.failureCode = "yosys_src_identity_unverified";
        report.statusMessage = "RTLIL 细化校验完成，但存在 " +
            std::to_string(report.unverifiedSrcPaths.size()) +
            " 个无法验证物理归属的源文件路径（已保留诊断并标记为部分完成）";
    } else {
        report.analysisStatus = "ok";
        report.statusMessage = "RTLIL 综合细化校验完成：细化模块 " +
            std::to_string(report.modulesElaborated) + " 个，黑盒 " +
            std::to_string(report.blackboxModules) + " 个，补充检出 " +
            std::to_string(added) + " 项网表级问题";
    }
    return report;
#endif
}

} // namespace

YosysBackendReport analyzeRtlilJson(std::string_view rtlilJson,
                                    const AnalysisOptions& options,
                                    AnalysisResult& result) {
    return analyzeRtlilJsonImpl(rtlilJson, options, result, {}, false);
}

namespace {

bool hasControlChars(std::string_view s) noexcept {
    for (unsigned char c : s) {
        if (c == '\0' || c == '\r' || c == '\n' || c < 0x20) return true;
    }
    return false;
}

bool isValidMacroSpec(std::string_view def, std::string& reasonOut) {
    if (def.empty()) {
        reasonOut = "空的宏定义参数 (-D)";
        return false;
    }
    if (hasControlChars(def)) {
        reasonOut = "宏定义包含非法控制字符 (-D)";
        return false;
    }
    const auto eq = def.find('=');
    const std::string_view name = (eq == std::string_view::npos) ? def : def.substr(0, eq);
    if (name.empty()) {
        reasonOut = "宏名称为空 (-D)";
        return false;
    }
    if (name.front() == '-') {
        reasonOut = "宏名称禁止以 '-' 开头 (-D)";
        return false;
    }
    const unsigned char c0 = static_cast<unsigned char>(name.front());
    if (!(std::isalpha(c0) || c0 == '_')) {
        reasonOut = "非法 Verilog 宏名称: " + std::string(name);
        return false;
    }
    for (unsigned char c : name) {
        if (!(std::isalnum(c) || c == '_' || c == '$')) {
            reasonOut = "非法 Verilog 宏名称字符: " + std::string(name);
            return false;
        }
    }
    return true;
}

bool isValidTopModuleName(std::string_view top, std::string& reasonOut) {
    if (top.empty()) {
        reasonOut = "顶层模块名称为空";
        return false;
    }
    if (hasControlChars(top)) {
        reasonOut = "顶层模块名称包含非法控制字符";
        return false;
    }
    if (top.front() == '-') {
        reasonOut = "顶层模块名称禁止以 '-' 开头";
        return false;
    }
    for (unsigned char c : top) {
        if (std::isspace(c) || c == ';' || c == '"' || c == '\'' ||
            c == '`' || c == '$' || c == '[' || c == ']' || c == '{' || c == '}') {
            reasonOut = "非法顶层模块名称: " + std::string(top);
            return false;
        }
    }
    const unsigned char c0 = static_cast<unsigned char>(top.front());
    if (!(std::isalpha(c0) || c0 == '_')) {
        reasonOut = "非法顶层模块标识符: " + std::string(top);
        return false;
    }
    for (unsigned char c : top) {
        if (!(std::isalnum(c) || c == '_' || c == '$')) {
            reasonOut = "非法顶层模块标识符字符: " + std::string(top);
            return false;
        }
    }
    return true;
}

// Escape any UTF-8 string into a single literal Tcl word token (zero evaluation of $, [], {}, ;, ", \, spaces).
std::string tclEscapeWord(std::string_view s) {
    if (s.empty()) return "{}";
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
        case '\\':
        case '{':
        case '}':
        case '[':
        case ']':
        case '$':
        case '"':
        case ';':
        case ' ':
        case '\t':
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
            break;
        case '#':
            // Leading '#' starts a Tcl comment; escape unconditionally for safety.
            out.push_back('\\');
            out.push_back('#');
            break;
        default:
            out.push_back(static_cast<char>(c));
            break;
        }
    }
    return out;
}

bool isStrictlySafeNoTclToken(std::string_view s) noexcept {
    if (s.empty() || s.front() == '-') return false;
    for (unsigned char c : s) {
        const bool ok = std::isalnum(c) || c == '_' || c == '.' || c == '/' ||
                        c == ':' || c == '=' || c == '+' || c == '-';
        if (!ok) return false;
    }
    return true;
}

class PrivateYosysTempDir {
public:
    PrivateYosysTempDir() = default;
    ~PrivateYosysTempDir() { cleanup(); }
    PrivateYosysTempDir(const PrivateYosysTempDir&) = delete;
    PrivateYosysTempDir& operator=(const PrivateYosysTempDir&) = delete;

    bool create(std::string& errOut) {
        std::error_code ec;
        const auto baseTmp = std::filesystem::temp_directory_path(ec);
        if (ec || baseTmp.empty()) {
            errOut = "无法获取系统临时目录";
            return false;
        }
#ifdef _WIN32
        std::random_device rd;
        std::mt19937_64 gen(rd());
        const auto pid = static_cast<unsigned long>(GetCurrentProcessId());
        for (int attempt = 0; attempt < 32; ++attempt) {
            const auto rnd = gen();
            const auto cand = baseTmp / ("fpga_analyzer_rtlil_" + std::to_string(pid) + "_" + std::to_string(rnd));
            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = FALSE;
            PSECURITY_DESCRIPTOR sd = nullptr;
            const BOOL sdOk = ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;OICI;GA;;;OW)", SDDL_REVISION_1, &sd, nullptr);
            if (!sdOk || !sd) {
                if (sd) LocalFree(sd);
                errOut = "创建私有临时目录安全描述符失败（拒绝退回默认共享权限）";
                return false;
            }
            sa.lpSecurityDescriptor = sd;
            const BOOL ok = CreateDirectoryW(cand.wstring().c_str(), &sa);
            LocalFree(sd);
            if (ok) {
                dir_ = cand;
                owned_ = true;
                return true;
            }
            if (GetLastError() != ERROR_ALREADY_EXISTS) {
                errOut = "创建私有临时目录失败";
                return false;
            }
        }
        errOut = "创建唯一私有临时目录重试耗尽";
        return false;
#else
        std::string tmpl = core::pathToUtf8(baseTmp / "fpga_analyzer_rtlil_XXXXXX");
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char* created = ::mkdtemp(buf.data());
        if (!created) {
            errOut = std::string("mkdtemp 创建私有临时目录失败: ") + std::strerror(errno);
            return false;
        }
        // mkdtemp already creates with 0700 on POSIX; explicitly verify/enforce 0700.
        ::chmod(created, 0700);
        dir_ = core::pathFromUtf8(created);
        owned_ = true;
        return true;
#endif
    }

    const std::filesystem::path& path() const noexcept { return dir_; }

    double cleanup() {
        if (!owned_ || dir_.empty()) return 0.0;
        const auto t0 = std::chrono::steady_clock::now();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        owned_ = false;
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }

private:
    std::filesystem::path dir_;
    bool owned_{false};
};

bool writePrivateFile0600(const std::filesystem::path& path, std::string_view content, std::string& errOut) {
#ifdef _WIN32
    HANDLE h = CreateFileW(path.wstring().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        errOut = "创建私有脚本文件失败";
        return false;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(h);
    if (!ok || written != content.size()) {
        errOut = "写入私有脚本文件失败";
        return false;
    }
    return true;
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) {
        errOut = std::string("创建私有脚本文件失败: ") + std::strerror(errno);
        return false;
    }
    std::size_t off = 0;
    while (off < content.size()) {
        const ssize_t n = ::write(fd, content.data() + off, content.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            errOut = std::string("写入私有脚本文件失败: ") + std::strerror(errno);
            ::close(fd);
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    if (::close(fd) != 0) {
        errOut = std::string("关闭私有脚本文件失败: ") + std::strerror(errno);
        return false;
    }
    return true;
#endif
}

// Execute external Yosys directly without invoking a shell (no std::system / sh / cmd.exe).
// M3-B02: Enforces shared monotonic deadline (`deadline`) and cooperative cancel (`cancelToken`),
// managing the entire process tree via Windows Job Object (KILL_ON_JOB_CLOSE) or POSIX process group
// (`setpgid(0, 0)` + `kill(-pid, SIGTERM/SIGKILL)`) so no orphan descendants survive timeout/cancel.
bool runProcessNoShell(const std::filesystem::path& exe,
                       const std::vector<std::string>& args,
                       const std::filesystem::path& logPath,
                       int& exitCodeOut,
                       std::string& errOut,
                       const std::optional<std::chrono::steady_clock::time_point>& deadline = std::nullopt,
                       const std::shared_ptr<std::atomic<bool>>& cancelToken = nullptr,
                       bool* timedOutOut = nullptr,
                       bool* cancelledOut = nullptr) {
    exitCodeOut = -1;
    if (timedOutOut) *timedOutOut = false;
    if (cancelledOut) *cancelledOut = false;
    auto isCancelledNow = [&]() noexcept {
        return cancelToken && cancelToken->load(std::memory_order_acquire);
    };
    auto isTimedOutNow = [&]() noexcept {
        return deadline.has_value() && std::chrono::steady_clock::now() >= *deadline;
    };
    if (isCancelledNow()) {
        if (cancelledOut) *cancelledOut = true;
        errOut = "Yosys 执行在启动前已响应取消";
        return false;
    }
    if (isTimedOutNow()) {
        if (timedOutOut) *timedOutOut = true;
        errOut = "Yosys 执行预算已耗尽（超时）";
        return false;
    }
#ifdef _WIN32
    auto quoteWinArg = [](const std::string& a) {
        std::string q = "\"";
        std::size_t bs = 0;
        for (char c : a) {
            if (c == '\\') { ++bs; }
            else if (c == '"') {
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
    };
    std::string cmdLine = quoteWinArg(core::pathToUtf8(exe));
    for (const auto& a : args) {
        cmdLine.push_back(' ');
        cmdLine += quoteWinArg(a);
    }
    std::wstring wcmd = core::utf8ToWide(cmdLine);
    std::vector<wchar_t> cmdBuf(wcmd.begin(), wcmd.end());
    cmdBuf.push_back(L'\0');

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE hLog = CreateFileW(logPath.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                              &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hLog == INVALID_HANDLE_VALUE) {
        errOut = "创建 Yosys 日志文件失败";
        return false;
    }

    HANDLE hJob = ::CreateJobObjectW(nullptr, nullptr);
    if (hJob != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        ::SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hLog;
    si.hStdError = hLog;
    si.hStdInput = INVALID_HANDLE_VALUE;
    PROCESS_INFORMATION pi{};
    const DWORD createFlags = CREATE_NO_WINDOW | (hJob ? CREATE_SUSPENDED : 0);
    const BOOL ok = CreateProcessW(exe.wstring().c_str(), cmdBuf.data(), nullptr, nullptr, TRUE,
                                   createFlags, nullptr, nullptr, &si, &pi);
    CloseHandle(hLog);
    if (!ok) {
        if (hJob) ::CloseHandle(hJob);
        errOut = "CreateProcessW 启动 Yosys 失败";
        return false;
    }

    bool assignedJob = false;
    if (hJob) {
        assignedJob = (::AssignProcessToJobObject(hJob, pi.hProcess) != FALSE);
        ::ResumeThread(pi.hThread);
    }

    auto terminateTree = [&](UINT code) {
        if (assignedJob && hJob) {
            ::TerminateJobObject(hJob, code);
        } else {
            ::TerminateProcess(pi.hProcess, code);
        }
        ::WaitForSingleObject(pi.hProcess, 5000);
    };

    for (;;) {
        const DWORD waitRes = ::WaitForSingleObject(pi.hProcess, 25);
        if (waitRes == WAIT_OBJECT_0) {
            DWORD code = 1;
            if (::GetExitCodeProcess(pi.hProcess, &code)) exitCodeOut = static_cast<int>(code);
            break;
        }
        if (isCancelledNow()) {
            if (cancelledOut) *cancelledOut = true;
            terminateTree(130);
            exitCodeOut = 130;
            errOut = "Yosys 细化分析已被用户取消并终止进程树";
            break;
        }
        if (isTimedOutNow()) {
            if (timedOutOut) *timedOutOut = true;
            terminateTree(124);
            exitCodeOut = 124;
            errOut = "Yosys 细化分析超时并已终止进程树";
            break;
        }
    }
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    if (hJob) ::CloseHandle(hJob);
    return true;
#else
    const std::string exeStr = core::pathToUtf8(exe);
    std::vector<std::string> argvStorage;
    argvStorage.reserve(args.size() + 1);
    argvStorage.push_back(exeStr);
    for (const auto& a : args) argvStorage.push_back(a);
    std::vector<char*> argvPtrs;
    argvPtrs.reserve(argvStorage.size() + 1);
    for (auto& s : argvStorage) argvPtrs.push_back(s.data());
    argvPtrs.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        errOut = std::string("fork 启动 Yosys 失败: ") + std::strerror(errno);
        return false;
    }
    if (pid == 0) {
        // Isolate child into its own process group so timeout/cancel terminates entire process tree.
        ::setpgid(0, 0);
        ::umask(0077);
        const int devNull = ::open("/dev/null", O_RDONLY);
        if (devNull >= 0) {
            ::dup2(devNull, STDIN_FILENO);
            if (devNull > STDERR_FILENO) ::close(devNull);
        }
        const int logFd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
        if (logFd >= 0) {
            ::dup2(logFd, STDOUT_FILENO);
            ::dup2(logFd, STDERR_FILENO);
            if (logFd > STDERR_FILENO) ::close(logFd);
        }
        ::execv(exeStr.c_str(), argvPtrs.data());
        _exit(127);
    }

    // Best-effort parent-side setpgid to avoid race before child executes setpgid(0, 0).
    (void)::setpgid(pid, pid);

    auto killProcessGroupAndReap = [&](int& statusOut) {
        ::kill(-pid, SIGTERM);
        const auto graceEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
        bool reaped = false;
        while (std::chrono::steady_clock::now() < graceEnd) {
            const pid_t w = ::waitpid(pid, &statusOut, WNOHANG);
            if (w == pid || (w < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        // Always SIGKILL the entire process group to ensure any grandchildren also exit.
        ::kill(-pid, SIGKILL);
        if (!reaped) {
            pid_t w = -1;
            do {
                w = ::waitpid(pid, &statusOut, 0);
            } while (w < 0 && errno == EINTR);
        }
        // Brief wait for grandchildren in the process group to dissipate.
        const auto drainEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (::kill(-pid, 0) == 0 && std::chrono::steady_clock::now() < drainEnd) {
            ::kill(-pid, SIGKILL);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };

    int status = 0;
    for (;;) {
        const pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            if (WIFEXITED(status)) exitCodeOut = WEXITSTATUS(status);
            else if (WIFSIGNALED(status)) exitCodeOut = 128 + WTERMSIG(status);
            else exitCodeOut = 1;
            return true;
        }
        if (w < 0) {
            if (errno == EINTR) continue;
            errOut = std::string("waitpid 等待 Yosys 失败: ") + std::strerror(errno);
            return false;
        }
        if (isCancelledNow()) {
            if (cancelledOut) *cancelledOut = true;
            killProcessGroupAndReap(status);
            exitCodeOut = 130;
            errOut = "Yosys 细化分析已被用户取消并终止进程组";
            return true;
        }
        if (isTimedOutNow()) {
            if (timedOutOut) *timedOutOut = true;
            killProcessGroupAndReap(status);
            exitCodeOut = 124;
            errOut = "Yosys 细化分析超时并已终止进程组";
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#endif
}

std::size_t validUtf8SequenceLength(std::string_view s, std::size_t pos) noexcept {
    if (pos >= s.size()) return 0;
    const unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) return 1;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (pos + 1 < s.size()) {
            const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
            if ((b1 & 0xC0) == 0x80) return 2;
        }
        return 0;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (pos + 2 < s.size()) {
            const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
                if (b0 == 0xE0 && b1 < 0xA0) return 0; // overlong
                if (b0 == 0xED && b1 >= 0xA0) return 0; // UTF-16 surrogate
                return 3;
            }
        }
        return 0;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (pos + 3 < s.size()) {
            const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
            const unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
                if (b0 == 0xF0 && b1 < 0x90) return 0; // overlong
                if (b0 == 0xF4 && b1 > 0x8F) return 0; // > U+10FFFF
                return 4;
            }
        }
        return 0;
    }
    return 0;
}

std::string sanitizeUtf8ErrorText(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    std::size_t i = 0;
    while (i < raw.size()) {
        const std::size_t seqLen = validUtf8SequenceLength(raw, i);
        if (seqLen == 1) {
            const unsigned char c = static_cast<unsigned char>(raw[i]);
            if (c < 0x20 || c == 0x7F) {
                out.push_back(' ');
            } else {
                out.push_back(static_cast<char>(c));
            }
            ++i;
        } else if (seqLen > 1) {
            out.append(raw.data() + i, seqLen);
            i += seqLen;
        } else {
            // Invalid UTF-8 byte -> replace with UTF-8 U+FFFD (EF BF BD)
            out.append("\xEF\xBF\xBD", 3);
            ++i;
        }
    }
    return out;
}

std::string truncateUtf8Boundary(std::string_view validUtf8, std::size_t maxBytes) {
    if (validUtf8.size() <= maxBytes) return std::string(validUtf8);
    std::size_t cut = 0;
    while (cut < validUtf8.size()) {
        const std::size_t step = validUtf8SequenceLength(validUtf8, cut);
        const std::size_t advance = (step > 0) ? step : 1;
        if (cut + advance > maxBytes) break;
        cut += advance;
    }
    return std::string(validUtf8.substr(0, cut));
}

// Return the trailing substring of `validUtf8` whose UTF-8 byte length <= `maxBytes`,
// always starting on a complete UTF-8 codepoint boundary.
std::string suffixUtf8Boundary(std::string_view validUtf8, std::size_t maxBytes) {
    if (validUtf8.size() <= maxBytes) return std::string(validUtf8);
    if (maxBytes == 0) return {};
    std::size_t start = validUtf8.size() - maxBytes;
    // Advance past any UTF-8 continuation bytes (10xxxxxx) so we land on a codepoint start.
    while (start < validUtf8.size() &&
           (static_cast<unsigned char>(validUtf8[start]) & 0xC0u) == 0x80u) {
        ++start;
    }
    return std::string(validUtf8.substr(start));
}

// OBS-01: Keep both error header and trailing failure cause visible even when
// the line starts with `ERROR:` followed by a very long path, or when a directory
// name contains `TCL` (never match bare `"TCL"` inside paths as an error marker).
std::string formatBoundedYosysErrorLine(std::string_view rawLine, std::size_t maxBytes = 240) {
    const std::string clean = sanitizeUtf8ErrorText(rawLine);
    if (clean.size() <= maxBytes) return clean;

    constexpr std::string_view kSep = " ... ";
    static constexpr std::array<std::string_view, 8> kMarkers{
        "ERROR:", "error:", "Can not open", "Can't open",
        "Unknown option", "without Tcl", "Tcl support", "TCL error"
    };
    std::size_t markerPos = std::string::npos;
    for (const auto m : kMarkers) {
        const auto pos = clean.find(m);
        if (pos != std::string::npos && (markerPos == std::string::npos || pos < markerPos)) {
            markerPos = pos;
        }
    }

    auto foldMiddleKeepingHeadAndTail = [&](std::string_view s, std::size_t budget) -> std::string {
        if (s.size() <= budget) return std::string(s);
        if (budget <= kSep.size() + 16) {
            const std::size_t cut = (budget > 3) ? (budget - 3) : budget;
            return truncateUtf8Boundary(s, cut) + "...";
        }
        const std::size_t avail = budget - kSep.size();
        // Give generous room to both the error prefix (e.g. "ERROR: Can not open file `...")
        // and the trailing filename/reason (e.g. ".../rom.hex' for reading!").
        const std::size_t headBudget = (avail * 55) / 100;
        const std::size_t tailBudget = avail - headBudget;
        const std::string head = truncateUtf8Boundary(s, headBudget);
        const std::string tail = suffixUtf8Boundary(s, tailBudget);
        if (!head.empty() && !tail.empty()) {
            return head + std::string(kSep) + tail;
        }
        const std::size_t cut = (budget > 3) ? (budget - 3) : budget;
        return truncateUtf8Boundary(s, cut) + "...";
    };

    if (markerPos != std::string::npos && markerPos > 0) {
        const std::string_view tailView(clean.data() + markerPos, clean.size() - markerPos);
        const std::size_t tailBudget = (maxBytes > 88) ? (maxBytes - 48 - kSep.size()) : maxBytes;
        const std::string boundedTail = foldMiddleKeepingHeadAndTail(tailView, tailBudget);
        if (boundedTail.size() + kSep.size() + 12 <= maxBytes) {
            const std::size_t headBudget = maxBytes - boundedTail.size() - kSep.size();
            const std::string boundedHead = truncateUtf8Boundary(clean.substr(0, markerPos), headBudget);
            if (!boundedHead.empty()) {
                return boundedHead + std::string(kSep) + boundedTail;
            }
        }
        return boundedTail;
    }

    // markerPos == 0 (e.g. "ERROR: Can not open file `/very/long/path/...` for reading!")
    // or fallback first line: fold the middle so both the leading error header AND trailing reason survive.
    return foldMiddleKeepingHeadAndTail(clean, maxBytes);
}

std::string extractFirstYosysError(const std::filesystem::path& logPath) {
    std::ifstream lf(logPath, std::ios::binary);
    if (!lf) return {};
    std::string line;
    std::string fallback;
    while (std::getline(lf, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty()) continue;
        if (fallback.empty()) fallback = line;
        if (line.find("ERROR:") != std::string::npos ||
            line.find("error:") != std::string::npos ||
            line.find("Can't open") != std::string::npos ||
            line.find("Can not open") != std::string::npos ||
            line.find("Unknown option") != std::string::npos ||
            line.find("without Tcl") != std::string::npos ||
            line.find("Tcl support") != std::string::npos ||
            line.find("TCL error") != std::string::npos) {
            return formatBoundedYosysErrorLine(line, 240);
        }
    }
    return fallback.empty() ? std::string{} : formatBoundedYosysErrorLine(fallback, 240);
}

bool logIndicatesNoTclSupport(const std::filesystem::path& logPath) {
    std::ifstream lf(logPath, std::ios::binary);
    if (!lf) return false;
    std::ostringstream ss;
    ss << lf.rdbuf();
    std::string text = ss.str();
    std::string lowerText = text;
    std::transform(lowerText.begin(), lowerText.end(), lowerText.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lowerText.find("unknown option -c") != std::string::npos ||
           lowerText.find("invalid option -- c") != std::string::npos ||
           lowerText.find("tcl support") != std::string::npos ||
           lowerText.find("without tcl") != std::string::npos ||
           lowerText.find("not compiled with tcl") != std::string::npos;
}

std::string winYosysPathArg(const std::filesystem::path& p) {
    std::string s = core::pathToGenericUtf8(p);
#ifdef _WIN32
    const bool hasNonAscii = std::any_of(s.begin(), s.end(), [](unsigned char c) { return c >= 0x80; });
    if (hasNonAscii) {
        const std::wstring w = p.wstring();
        const DWORD needed = GetShortPathNameW(w.c_str(), nullptr, 0);
        if (needed > 0) {
            std::wstring shortBuf(needed, L'\0');
            const DWORD written = GetShortPathNameW(w.c_str(), shortBuf.data(), needed);
            if (written > 0 && written < needed) {
                shortBuf.resize(written);
                std::string shortUtf8 = core::pathToGenericUtf8(std::filesystem::path(shortBuf));
                const bool pureAscii = std::all_of(shortUtf8.begin(), shortUtf8.end(),
                                                   [](unsigned char c) { return c < 0x80; });
                if (pureAscii) {
                    s = std::move(shortUtf8);
                }
            }
        }
    }
#endif
    return s;
}

std::string normalizeYosysInputPathArg(const std::filesystem::path& p) {
    std::string s = winYosysPathArg(p);
    // Prevent a relative filename starting with '-' from being parsed as a Yosys option.
    if (!s.empty() && s.front() == '-') {
        s = "./" + s;
    }
    return s;
}

#if defined(FPGA_HAS_RUST_KERNEL)
// ============================================================================
// M1 Persistent L2 Cache Helpers (Dependency Discovery, -E Parser, Tool ID, Key)
// ============================================================================

std::string jsonEscapeInline(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

std::string buildCacheCfgJson(const AnalysisOptions& options) {
    std::ostringstream os;
    os << "{\"cache_dir\":\"" << jsonEscapeInline(core::pathToUtf8(*options.yosysCacheDir)) << "\""
       << ",\"max_total_bytes\":" << options.yosysCacheMaxTotalBytes
       << ",\"max_entry_bytes\":" << options.yosysCacheMaxEntryBytes
       << ",\"lock_timeout_ms\":" << options.yosysCacheLockTimeoutMs
       << "}";
    return os.str();
}

bool sha256BytesRust(std::string_view data, std::string& hexOut) {
    char buf[65]{};
    const auto st = fpga_rust_cache_sha256_bytes(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(data.data()), data.size(), buf);
    if (st != FPGA_CACHE_STATUS_OK) return false;
    hexOut.assign(buf, 64);
    return true;
}

bool sha256FileRust(const std::filesystem::path& path, std::string& hexOut, std::uint64_t& sizeOut) {
    const std::string utf8 = core::pathToUtf8(path);
    char buf[65]{};
    std::uint64_t sz = 0;
    const auto st = fpga_rust_cache_sha256_file(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(utf8.data()), utf8.size(), buf, &sz);
    if (st != FPGA_CACHE_STATUS_OK) return false;
    hexOut.assign(buf, 64);
    sizeOut = sz;
    return true;
}

bool fileStartsWithShebang(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    char hdr[2]{};
    f.read(hdr, 2);
    return f.gcount() == 2 && hdr[0] == '#' && hdr[1] == '!';
}

bool hasUntrustedToolRuntimeEnv(std::string& reasonOut) {
    static constexpr std::array<const char*, 7> kSensitiveEnvVars{
        "DYLD_INSERT_LIBRARIES",
        "DYLD_LIBRARY_PATH",
        "DYLD_FRAMEWORK_PATH",
        "LD_PRELOAD",
        "LD_LIBRARY_PATH",
        "YOSYS_PLUGIN_PATH",
        "YOSYS_DATDIR",
    };
    for (const char* name : kSensitiveEnvVars) {
        if (const char* v = std::getenv(name); v && v[0] != '\0') {
            reasonOut = std::string("untrusted_env_") + name;
            return true;
        }
    }
    return false;
}
#endif // FPGA_HAS_RUST_KERNEL

std::string stripVerilogCommentsPreservingStrings(std::string_view src) {
    std::string out;
    out.reserve(src.size());
    bool inStr = false;
    bool inLine = false;
    bool inBlock = false;
    for (std::size_t i = 0; i < src.size(); ++i) {
        const char c = src[i];
        const char next = (i + 1 < src.size()) ? src[i + 1] : '\0';
        if (inLine) {
            if (c == '\n') {
                inLine = false;
                out.push_back('\n');
            }
            continue;
        }
        if (inBlock) {
            if (c == '*' && next == '/') {
                inBlock = false;
                ++i;
            } else if (c == '\n') {
                out.push_back('\n');
            }
            continue;
        }
        if (inStr) {
            out.push_back(c);
            if (c == '\\' && i + 1 < src.size()) {
                out.push_back(src[++i]);
            } else if (c == '"') {
                inStr = false;
            }
            continue;
        }
        if (c == '"') {
            inStr = true;
            out.push_back(c);
        } else if (c == '/' && next == '/') {
            inLine = true;
            ++i;
        } else if (c == '/' && next == '*') {
            inBlock = true;
            ++i;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

struct PreDiscoveryResult {
    std::vector<std::pair<std::string, std::filesystem::path>> depEntries; // (raw_path_utf8, path_to_open)
    std::vector<std::string> negativeProbes;
    bool uncertainDynamicDep{false};
    std::string uncertainReason;
    std::size_t macroExpandedIncludesResolved{0};
    bool sawReadmem{false};
    bool sawNonLiteralReadmem{false};
    ParamEnvTraversalStats paramEnvStats;
};

// M1-R-F01: Syntactically clean ONLY redundant `.` segments and separators WITHOUT EVER
// collapsing `..` across potential symlinks! Unlike std::filesystem::path::lexically_normal(),
// `project/alias/../hidden.vh` (where `alias -> real/next`) remains `project/alias/../hidden.vh`
// so OS/Yosys kernel path resolution (`real/hidden.vh`) is faithfully preserved.
std::filesystem::path cleanDotSegmentsOnly(const std::filesystem::path& p) {
    if (p.empty()) return p;
    std::filesystem::path out;
    bool hasAny = false;
    for (const auto& part : p) {
        if (part.empty() || part == ".") {
            continue;
        }
        out /= part;
        hasAny = true;
    }
    if (!hasAny) {
        return std::filesystem::path(".");
    }
    return out;
}

std::filesystem::path joinPreservingSymlinkDotDot(const std::filesystem::path& base,
                                                  const std::filesystem::path& rel) {
    if (rel.is_absolute()) {
        return cleanDotSegmentsOnly(rel);
    }
    return cleanDotSegmentsOnly(base / rel);
}

void addUniqueDep(PreDiscoveryResult& out,
                  std::unordered_set<std::string>& seenRaw,
                  const std::filesystem::path& p) {
    const std::string raw = core::pathToUtf8(p);
    if (seenRaw.insert(raw).second) {
        out.depEntries.emplace_back(raw, p);
    }
}

void addUniqueNegProbe(PreDiscoveryResult& out,
                       std::unordered_set<std::string>& seenNeg,
                       const std::filesystem::path& p) {
    const std::string s = core::pathToUtf8(p);
    if (!s.empty() && seenNeg.insert(s).second) {
        out.negativeProbes.push_back(s);
    }
}

struct PreprocMacroDef {
    bool isFunctionLike{false};
    std::string body;
};

struct PreprocCondFrame {
    bool parentActive{true};
    bool branchTaken{false};
    bool thisActive{true};
    bool sawElse{false};
};

bool isVerilogIdentStart(unsigned char c) noexcept {
    return std::isalpha(c) || c == '_';
}

bool isVerilogIdentChar(unsigned char c) noexcept {
    return std::isalnum(c) || c == '_' || c == '$';
}

std::string trimAsciiWhitespace(std::string_view sv) {
    std::size_t b = 0;
    while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) ++b;
    std::size_t e = sv.size();
    while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) --e;
    return std::string(sv.substr(b, e - b));
}

// Parse a Verilog include specifier ("path" or <path>) from a trimmed string.
bool parseQuotedIncludeSpec(std::string_view trimmed, std::string& specOut) {
    if (trimmed.size() < 3) return false;
    const char openCh = trimmed.front();
    if (openCh != '"' && openCh != '<') return false;
    const char closeCh = (openCh == '"') ? '"' : '>';
    const std::size_t closePos = trimmed.find(closeCh, 1);
    if (closePos == std::string_view::npos) return false;
    // Must not have unparsed trailing tokens (aside from whitespace)
    for (std::size_t k = closePos + 1; k < trimmed.size(); ++k) {
        if (trimmed[k] != ' ' && trimmed[k] != '\t' && trimmed[k] != '\r' && trimmed[k] != '\n') {
            return false;
        }
    }
    const std::string_view inner = trimmed.substr(1, closePos - 1);
    if (inner.empty() || inner.find('`') != std::string_view::npos) return false;
    specOut.assign(inner);
    return true;
}

// Resolve a macro invocation (`MACRO) to a literal quoted include/readmem specifier.
// Rejects undefined macros, function-like macros, token pasting, cycles, or ambiguous expansions.
bool expandObjectMacroToQuotedSpec(const std::unordered_map<std::string, PreprocMacroDef>& macros,
                                   const std::string& initialMacroName,
                                   std::string& specOut,
                                   std::string& failReasonOut) {
    std::string curName = initialMacroName;
    std::unordered_set<std::string> visited;
    for (int depth = 0; depth < 8; ++depth) {
        if (!visited.insert(curName).second) {
            failReasonOut = "macro_include_cycle:" + initialMacroName;
            return false;
        }
        const auto it = macros.find(curName);
        if (it == macros.end()) {
            failReasonOut = "macro_include_undefined:" + curName;
            return false;
        }
        if (it->second.isFunctionLike) {
            failReasonOut = "macro_include_function_like:" + curName;
            return false;
        }
        const std::string body = trimAsciiWhitespace(it->second.body);
        if (body.empty()) {
            failReasonOut = "macro_include_empty_expansion:" + curName;
            return false;
        }
        if (body.find("``") != std::string::npos || body.find("`\"") != std::string::npos) {
            failReasonOut = "macro_include_unsupported_token_op:" + curName;
            return false;
        }
        if (parseQuotedIncludeSpec(body, specOut)) {
            return true;
        }
        // Chained object-like macro: body is `` `OTHER_MACRO ``
        if (body.size() >= 2 && body[0] == '`' && isVerilogIdentStart(static_cast<unsigned char>(body[1]))) {
            std::size_t k = 2;
            while (k < body.size() && isVerilogIdentChar(static_cast<unsigned char>(body[k]))) ++k;
            const std::string tail = trimAsciiWhitespace(std::string_view(body).substr(k));
            if (tail.empty()) {
                curName = body.substr(1, k - 1);
                continue;
            }
        }
        failReasonOut = "macro_include_unreconstructible:" + curName;
        return false;
    }
    failReasonOut = "macro_include_depth_exceeded:" + initialMacroName;
    return false;
}

// M3-B-R-F01: General Verilog constant string expression & module parameter/override resolver
// for `$readmemh`/`$readmemb` dependency discovery. Only invoked when a project actually contains
// `$readmemh` or `$readmemb`, keeping zero overhead on pure-RTL workloads.
struct PendingReadmemCall {
    std::filesystem::path file;
    std::string moduleName;
    std::string argExpr;
    std::unordered_map<std::string, PreprocMacroDef> macros;
};

struct ModuleParamSpec {
    std::string name;
    std::string defaultExpr;
    bool isLocalparam{false};
};

struct ModuleInstOverride {
    std::string parentModule;
    std::string parentFileKey;
    std::string childModule;
    std::string instName;
    std::vector<std::pair<std::string, std::string>> namedOverrides;
    std::vector<std::string> positionalOverrides;
};

struct DefparamOverride {
    std::string parentModule;
    std::string parentFileKey;
    std::string targetInst;
    std::string paramName;
    std::string expr;
};

struct ModuleParamGraph {
    std::unordered_map<std::string, std::vector<ModuleParamSpec>> moduleParams;
    std::vector<ModuleInstOverride> instantiations;
    std::vector<DefparamOverride> defparams;
    std::unordered_set<std::string> instantiatedModules;
};

std::string stripEnclosingParens(std::string_view sv) {
    std::string cur = trimAsciiWhitespace(sv);
    while (cur.size() >= 2 && cur.front() == '(' && cur.back() == ')') {
        int depth = 0;
        bool inStr = false;
        bool wrapsWhole = true;
        for (std::size_t k = 0; k < cur.size(); ++k) {
            const char c = cur[k];
            if (inStr) {
                if (c == '\\' && k + 1 < cur.size()) { ++k; continue; }
                if (c == '"') inStr = false;
                continue;
            }
            if (c == '"') { inStr = true; continue; }
            if (c == '(') ++depth;
            else if (c == ')') {
                --depth;
                if (depth == 0 && k + 1 < cur.size()) {
                    wrapsWhole = false;
                    break;
                }
            }
        }
        if (!wrapsWhole) break;
        cur = trimAsciiWhitespace(std::string_view(cur).substr(1, cur.size() - 2));
    }
    return cur;
}

std::vector<std::string> splitTopLevelCommas(std::string_view sv) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    int pDepth = 0, bDepth = 0, sDepth = 0;
    bool inStr = false;
    for (std::size_t i = 0; i < sv.size(); ++i) {
        const char c = sv[i];
        if (inStr) {
            if (c == '\\' && i + 1 < sv.size()) { ++i; continue; }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') { inStr = true; continue; }
        if (c == '(') ++pDepth;
        else if (c == ')') { if (pDepth > 0) --pDepth; }
        else if (c == '{') ++bDepth;
        else if (c == '}') { if (bDepth > 0) --bDepth; }
        else if (c == '[') ++sDepth;
        else if (c == ']') { if (sDepth > 0) --sDepth; }
        else if (c == ',' && pDepth == 0 && bDepth == 0 && sDepth == 0) {
            parts.push_back(trimAsciiWhitespace(sv.substr(start, i - start)));
            start = i + 1;
        }
    }
    if (start <= sv.size()) {
        auto tail = trimAsciiWhitespace(sv.substr(start));
        if (!tail.empty()) parts.push_back(std::move(tail));
    }
    return parts;
}

std::optional<std::string> parseVerilogStringLiteral(std::string_view sv) {
    const std::string t = trimAsciiWhitespace(sv);
    if (t.size() < 2 || t.front() != '"' || t.back() != '"') return std::nullopt;
    std::string out;
    for (std::size_t i = 1; i + 1 < t.size(); ++i) {
        if (t[i] == '\\' && i + 2 < t.size()) {
            ++i;
            out.push_back(t[i]);
        } else if (t[i] == '"') {
            return std::nullopt;
        } else {
            out.push_back(t[i]);
        }
    }
    return out;
}

bool isPureVerilogIdent(std::string_view sv) {
    if (sv.empty() || !isVerilogIdentStart(static_cast<unsigned char>(sv.front()))) return false;
    for (std::size_t i = 1; i < sv.size(); ++i) {
        if (!isVerilogIdentChar(static_cast<unsigned char>(sv[i]))) return false;
    }
    return true;
}

std::optional<std::string> evalVerilogStringExpr(
    std::string_view rawExpr,
    const std::unordered_map<std::string, std::string>& paramExprEnv,
    const std::unordered_map<std::string, PreprocMacroDef>& macros,
    std::unordered_set<std::string>& visiting,
    int depth) {
    if (depth > 16) return std::nullopt;
    const std::string expr = stripEnclosingParens(rawExpr);
    if (expr.empty()) return std::nullopt;

    if (auto lit = parseVerilogStringLiteral(expr)) {
        return lit;
    }

    if (expr.size() >= 2 && expr[0] == '`' && isVerilogIdentStart(static_cast<unsigned char>(expr[1]))) {
        std::size_t k = 2;
        while (k < expr.size() && isVerilogIdentChar(static_cast<unsigned char>(expr[k]))) ++k;
        if (trimAsciiWhitespace(std::string_view(expr).substr(k)).empty()) {
            const std::string mName = expr.substr(1, k - 1);
            const std::string visitKey = "M:" + mName;
            if (!visiting.insert(visitKey).second) return std::nullopt;
            const auto mit = macros.find(mName);
            std::optional<std::string> res;
            if (mit != macros.end() && !mit->second.isFunctionLike &&
                mit->second.body.find("``") == std::string::npos &&
                mit->second.body.find("`\"") == std::string::npos) {
                res = evalVerilogStringExpr(mit->second.body, paramExprEnv, macros, visiting, depth + 1);
            }
            visiting.erase(visitKey);
            return res;
        }
    }

    if (expr.size() >= 2 && expr.front() == '{' && expr.back() == '}') {
        const std::string inner = trimAsciiWhitespace(std::string_view(expr).substr(1, expr.size() - 2));
        if (inner.empty()) return std::nullopt;
        const auto parts = splitTopLevelCommas(inner);
        if (parts.empty()) return std::nullopt;
        std::string combined;
        for (const auto& part : parts) {
            if (part.empty()) return std::nullopt;
            auto val = evalVerilogStringExpr(part, paramExprEnv, macros, visiting, depth + 1);
            if (!val) return std::nullopt;
            combined += *val;
        }
        return combined;
    }

    if (isPureVerilogIdent(expr)) {
        const auto pit = paramExprEnv.find(expr);
        if (pit == paramExprEnv.end()) return std::nullopt;
        const std::string visitKey = "P:" + expr;
        if (!visiting.insert(visitKey).second) return std::nullopt;
        auto res = evalVerilogStringExpr(pit->second, paramExprEnv, macros, visiting, depth + 1);
        visiting.erase(visitKey);
        return res;
    }

    return std::nullopt;
}

// M3-B-CLOSE-01: Token-based module/parameter/instantiation graph extractor reusing
// `fpga::parser::tokenize(...)`. Eliminates ALL substring `#(` screening and handles
// arbitrary whitespace, tabs, newlines, `/*...*/` block comments, and `//...\n` line
// comments while strictly distinguishing code tokens from string literals and comments.
std::string reconstructTokenExpr(const std::vector<parser::HdlToken>& toks,
                                 std::size_t beginIdx,
                                 std::size_t endIdx) {
    std::string out;
    for (std::size_t k = beginIdx; k < endIdx; ++k) {
        const auto& tk = toks[k];
        if (k > beginIdx) {
            const auto& prev = toks[k - 1];
            const bool prevTick = (prev.kind == parser::HdlTokenKind::Symbol && prev.text == "`");
            const bool needSpace = !prevTick &&
                (prev.kind == parser::HdlTokenKind::Identifier || prev.kind == parser::HdlTokenKind::Number) &&
                (tk.kind == parser::HdlTokenKind::Identifier || tk.kind == parser::HdlTokenKind::Number);
            if (needSpace) out.push_back(' ');
        }
        out += tk.text;
    }
    return trimAsciiWhitespace(out);
}

void parseParamDeclTokens(const std::vector<parser::HdlToken>& toks,
                          std::size_t beginIdx,
                          std::size_t endIdx,
                          bool isLocalparam,
                          std::vector<ModuleParamSpec>& out) {
    // Split top-level comma-separated items within [beginIdx, endIdx).
    auto processItem = [&](std::size_t itemStart, std::size_t itemEnd) {
        if (itemStart >= itemEnd) return;
        int pDepth = 0, bDepth = 0, sDepth = 0;
        std::size_t eqIdx = itemEnd;
        for (std::size_t k = itemStart; k < itemEnd; ++k) {
            if (toks[k].kind == parser::HdlTokenKind::Symbol) {
                const auto& s = toks[k].text;
                if (s == "(") ++pDepth;
                else if (s == ")") { if (pDepth > 0) --pDepth; }
                else if (s == "{") ++bDepth;
                else if (s == "}") { if (bDepth > 0) --bDepth; }
                else if (s == "[") ++sDepth;
                else if (s == "]") { if (sDepth > 0) --sDepth; }
                else if (s == "=" && pDepth == 0 && bDepth == 0 && sDepth == 0) {
                    eqIdx = k;
                    break;
                }
            }
        }
        if (eqIdx == itemEnd || eqIdx == itemStart || eqIdx + 1 >= itemEnd) return;
        if (toks[eqIdx - 1].kind != parser::HdlTokenKind::Identifier) return;
        const std::string& pName = toks[eqIdx - 1].text;
        const std::string rhs = reconstructTokenExpr(toks, eqIdx + 1, itemEnd);
        if (!pName.empty() && !rhs.empty()) {
            out.push_back(ModuleParamSpec{pName, rhs, isLocalparam});
        }
    };

    int pDepth = 0, bDepth = 0, sDepth = 0;
    std::size_t curStart = beginIdx;
    for (std::size_t k = beginIdx; k < endIdx; ++k) {
        if (toks[k].kind == parser::HdlTokenKind::Symbol) {
            const auto& s = toks[k].text;
            if (s == "(") ++pDepth;
            else if (s == ")") { if (pDepth > 0) --pDepth; }
            else if (s == "{") ++bDepth;
            else if (s == "}") { if (bDepth > 0) --bDepth; }
            else if (s == "[") ++sDepth;
            else if (s == "]") { if (sDepth > 0) --sDepth; }
            else if (s == "," && pDepth == 0 && bDepth == 0 && sDepth == 0) {
                processItem(curStart, k);
                curStart = k + 1;
            }
        }
    }
    processItem(curStart, endIdx);
}

void parseModuleGraphFromTokens(const std::vector<parser::HdlToken>& toks,
                                const std::string& fileKey,
                                ModuleParamGraph& graph) {
    auto isSym = [&](std::size_t idx, std::string_view sym) -> bool {
        return idx < toks.size() && toks[idx].kind == parser::HdlTokenKind::Symbol && toks[idx].text == sym;
    };
    auto isIdent = [&](std::size_t idx) -> bool {
        return idx < toks.size() && toks[idx].kind == parser::HdlTokenKind::Identifier;
    };
    // Match balanced delimiters starting at openIdx; returns index AFTER matching close token, or std::nullopt.
    auto matchBalanced = [&](std::size_t openIdx, std::string_view openSym, std::string_view closeSym) -> std::optional<std::size_t> {
        if (!isSym(openIdx, openSym)) return std::nullopt;
        int depth = 1;
        std::size_t k = openIdx + 1;
        while (k < toks.size() && depth > 0) {
            if (toks[k].kind == parser::HdlTokenKind::Symbol) {
                if (toks[k].text == openSym) ++depth;
                else if (toks[k].text == closeSym) --depth;
            }
            ++k;
        }
        if (depth != 0) return std::nullopt;
        return k;
    };
    auto findSemicolon = [&](std::size_t startIdx) -> std::size_t {
        std::size_t k = startIdx;
        while (k < toks.size() && !isSym(k, ";")) ++k;
        return k;
    };

    static const std::unordered_set<std::string> kNonInstKeywords = {
        "module", "endmodule", "parameter", "localparam", "defparam", "input", "output", "inout",
        "wire", "reg", "logic", "integer", "real", "string", "bit", "byte", "int", "genvar",
        "assign", "always", "always_ff", "always_comb", "always_latch", "initial", "final",
        "if", "else", "for", "while", "repeat", "forever", "case", "casex", "casez", "endcase",
        "begin", "end", "generate", "endgenerate", "function", "endfunction", "task", "endtask",
        "typedef", "struct", "enum", "union", "package", "endpackage", "import", "export",
        "interface", "endinterface", "program", "endprogram", "class", "endclass", "assert",
        "property", "sequence", "cover", "assume", "fork", "join", "return", "break", "continue",
        "specify", "endspecify", "primitive", "endprimitive", "and", "or", "xor", "nand", "nor",
        "xnor", "not", "buf", "bufif0", "bufif1", "notif0", "notif1", "signed", "unsigned"
    };

    std::string curMod;
    std::size_t i = 0;
    while (i < toks.size()) {
        // Skip top-level compiler directives like `define / `include / `timescale / `ifdef
        if (isSym(i, "`") && isIdent(i + 1)) {
            const auto& dir = toks[i + 1].text;
            const std::size_t dirLine = toks[i].line;
            if (dir == "define" || dir == "undef" || dir == "include" || dir == "timescale" ||
                dir == "ifdef" || dir == "ifndef" || dir == "elsif" || dir == "else" ||
                dir == "endif" || dir == "default_nettype" || dir == "pragma" || dir == "resetall") {
                i += 2;
                while (i < toks.size() && toks[i].line == dirLine) ++i;
                continue;
            }
            i += 2;
            continue;
        }

        if (!isIdent(i)) {
            ++i;
            continue;
        }

        const std::string& tok = toks[i].text;
        if (tok == "module") {
            if (isIdent(i + 1)) {
                curMod = toks[i + 1].text;
                (void)graph.moduleParams[curMod];
                i += 2;
                if (isSym(i, "#") && isSym(i + 1, "(")) {
                    if (auto afterHdr = matchBalanced(i + 1, "(", ")")) {
                        // Parse ANSI `#( parameter ..., localparam ... )` list item by item.
                        const std::size_t hdrBegin = i + 2;
                        const std::size_t hdrEnd = *afterHdr - 1;
                        int pD = 0, bD = 0, sD = 0;
                        std::size_t itemStart = hdrBegin;
                        bool curLocal = false;
                        auto flushAnsi = [&](std::size_t sIdx, std::size_t eIdx) {
                            if (sIdx >= eIdx) return;
                            if (isIdent(sIdx)) {
                                if (toks[sIdx].text == "localparam") curLocal = true;
                                else if (toks[sIdx].text == "parameter") curLocal = false;
                            }
                            parseParamDeclTokens(toks, sIdx, eIdx, curLocal, graph.moduleParams[curMod]);
                        };
                        for (std::size_t k = hdrBegin; k < hdrEnd; ++k) {
                            if (toks[k].kind == parser::HdlTokenKind::Symbol) {
                                const auto& sym = toks[k].text;
                                if (sym == "(") ++pD;
                                else if (sym == ")") { if (pD > 0) --pD; }
                                else if (sym == "{") ++bD;
                                else if (sym == "}") { if (bD > 0) --bD; }
                                else if (sym == "[") ++sD;
                                else if (sym == "]") { if (sD > 0) --sD; }
                                else if (sym == "," && pD == 0 && bD == 0 && sD == 0) {
                                    flushAnsi(itemStart, k);
                                    itemStart = k + 1;
                                }
                            }
                        }
                        flushAnsi(itemStart, hdrEnd);
                        i = *afterHdr;
                    }
                }
                continue;
            }
            ++i;
            continue;
        }
        if (tok == "endmodule") {
            curMod.clear();
            ++i;
            continue;
        }
        if (!curMod.empty() && (tok == "parameter" || tok == "localparam")) {
            const std::size_t semi = findSemicolon(i + 1);
            parseParamDeclTokens(toks, i + 1, semi, tok == "localparam", graph.moduleParams[curMod]);
            i = (semi < toks.size()) ? semi + 1 : toks.size();
            continue;
        }
        if (!curMod.empty() && tok == "defparam") {
            const std::size_t semi = findSemicolon(i + 1);
            int pD = 0, bD = 0, sD = 0;
            std::size_t itemStart = i + 1;
            auto flushDefp = [&](std::size_t sIdx, std::size_t eIdx) {
                std::size_t eqIdx = eIdx;
                int dp = 0, db = 0, ds = 0;
                for (std::size_t k = sIdx; k < eIdx; ++k) {
                    if (toks[k].kind == parser::HdlTokenKind::Symbol) {
                        const auto& sym = toks[k].text;
                        if (sym == "(") ++dp;
                        else if (sym == ")") { if (dp > 0) --dp; }
                        else if (sym == "{") ++db;
                        else if (sym == "}") { if (db > 0) --db; }
                        else if (sym == "[") ++ds;
                        else if (sym == "]") { if (ds > 0) --ds; }
                        else if (sym == "=" && dp == 0 && db == 0 && ds == 0) {
                            eqIdx = k;
                            break;
                        }
                    }
                }
                if (eqIdx == eIdx || eqIdx < sIdx + 3 || eqIdx + 1 >= eIdx) return;
                // Find last `.` before `=`.
                std::size_t lastDot = eqIdx;
                for (std::size_t k = eqIdx; k > sIdx; --k) {
                    if (isSym(k - 1, ".")) { lastDot = k - 1; break; }
                }
                if (lastDot == eqIdx || lastDot == sIdx || !isIdent(lastDot + 1) || lastDot + 2 != eqIdx) return;
                const std::string inst = reconstructTokenExpr(toks, sIdx, lastDot);
                const std::string pName = toks[lastDot + 1].text;
                const std::string rhs = reconstructTokenExpr(toks, eqIdx + 1, eIdx);
                if (!inst.empty() && !pName.empty() && !rhs.empty()) {
                    graph.defparams.push_back(DefparamOverride{curMod, fileKey, inst, pName, rhs});
                }
            };
            for (std::size_t k = i + 1; k < semi; ++k) {
                if (toks[k].kind == parser::HdlTokenKind::Symbol) {
                    const auto& sym = toks[k].text;
                    if (sym == "(") ++pD;
                    else if (sym == ")") { if (pD > 0) --pD; }
                    else if (sym == "{") ++bD;
                    else if (sym == "}") { if (bD > 0) --bD; }
                    else if (sym == "[") ++sD;
                    else if (sym == "]") { if (sD > 0) --sD; }
                    else if (sym == "," && pD == 0 && bD == 0 && sD == 0) {
                        flushDefp(itemStart, k);
                        itemStart = k + 1;
                    }
                }
            }
            flushDefp(itemStart, semi);
            i = (semi < toks.size()) ? semi + 1 : toks.size();
            continue;
        }

        if (!curMod.empty() && !kNonInstKeywords.contains(tok) && !tok.starts_with('$')) {
            const bool precededByMemberOp = (i > 0) && toks[i - 1].kind == parser::HdlTokenKind::Symbol &&
                (toks[i - 1].text == "." || toks[i - 1].text == ":" || toks[i - 1].text == "$" || toks[i - 1].text == "`");
            if (!precededByMemberOp) {
                // Case 1: Parameterized instantiation `childMod # ( ... ) instName [optional array] (`
                if (isSym(i + 1, "#") && isSym(i + 2, "(")) {
                    if (auto afterParams = matchBalanced(i + 2, "(", ")")) {
                        std::size_t probe = *afterParams;
                        if (isIdent(probe) && !kNonInstKeywords.contains(toks[probe].text)) {
                            const std::string instName = toks[probe].text;
                            ++probe;
                            if (isSym(probe, "[")) {
                                if (auto afterArr = matchBalanced(probe, "[", "]")) probe = *afterArr;
                            }
                            if (isSym(probe, "(")) {
                                ModuleInstOverride ov;
                                ov.parentModule = curMod;
                                ov.parentFileKey = fileKey;
                                ov.childModule = tok;
                                ov.instName = instName;

                                const std::size_t pBegin = i + 3;
                                const std::size_t pEnd = *afterParams - 1;
                                int pD = 0, bD = 0, sD = 0;
                                std::size_t argStart = pBegin;
                                auto flushArg = [&](std::size_t sIdx, std::size_t eIdx) {
                                    if (sIdx >= eIdx) return;
                                    if (isSym(sIdx, ".") && isIdent(sIdx + 1) && isSym(sIdx + 2, "(")) {
                                        if (auto afterVal = matchBalanced(sIdx + 2, "(", ")")) {
                                            const std::string pName = toks[sIdx + 1].text;
                                            const std::string valExpr = reconstructTokenExpr(toks, sIdx + 3, *afterVal - 1);
                                            if (!pName.empty() && !valExpr.empty()) {
                                                ov.namedOverrides.emplace_back(pName, valExpr);
                                            }
                                            return;
                                        }
                                    }
                                    const std::string posExpr = reconstructTokenExpr(toks, sIdx, eIdx);
                                    if (!posExpr.empty()) {
                                        ov.positionalOverrides.push_back(posExpr);
                                    }
                                };
                                for (std::size_t k = pBegin; k < pEnd; ++k) {
                                    if (toks[k].kind == parser::HdlTokenKind::Symbol) {
                                        const auto& sym = toks[k].text;
                                        if (sym == "(") ++pD;
                                        else if (sym == ")") { if (pD > 0) --pD; }
                                        else if (sym == "{") ++bD;
                                        else if (sym == "}") { if (bD > 0) --bD; }
                                        else if (sym == "[") ++sD;
                                        else if (sym == "]") { if (sD > 0) --sD; }
                                        else if (sym == "," && pD == 0 && bD == 0 && sD == 0) {
                                            flushArg(argStart, k);
                                            argStart = k + 1;
                                        }
                                    }
                                }
                                flushArg(argStart, pEnd);
                                graph.instantiatedModules.insert(tok);
                                graph.instantiations.push_back(std::move(ov));
                                i = probe;
                                continue;
                            }
                        }
                    }
                } else if (isIdent(i + 1) && !kNonInstKeywords.contains(toks[i + 1].text)) {
                    // Case 2: Unparameterized instantiation `childMod instName [optional array] (`
                    std::size_t probe = i + 2;
                    if (isSym(probe, "[")) {
                        if (auto afterArr = matchBalanced(probe, "[", "]")) probe = *afterArr;
                    }
                    if (isSym(probe, "(")) {
                        ModuleInstOverride ov;
                        ov.parentModule = curMod;
                        ov.parentFileKey = fileKey;
                        ov.childModule = tok;
                        ov.instName = toks[i + 1].text;
                        graph.instantiatedModules.insert(tok);
                        graph.instantiations.push_back(std::move(ov));
                    }
                }
            }
        }
        ++i;
    }
}

// M1-R01 / M3-B-R-F01: Macro-, conditional-, parameter-, override-, and concatenation-aware
// depth-first dependency discovery. Reconstructs exact Yosys include search order
// (`CWD -> includer dir -> -I dirs`) and resolves literal, macro, parameter, localparam,
// instance-override, defparam, and string-concatenation `$readmemh`/`$readmemb` paths.
// Never aborts scanning other files on one uncertain expression; marks `uncertainDynamicDep = true`
// so both L2 cache bypass and fail-closed write protection engage reliably.
PreDiscoveryResult discoverPreSynthesisDependencies(
    const std::vector<std::filesystem::path>& verilogFiles,
    const std::vector<std::filesystem::path>& includeDirs,
    const std::vector<std::string>& defines,
    const std::filesystem::path& cwd,
    std::size_t maxParamEnvStates = 256,
    bool alsoDiscoverSourceDirResources = false) {
    PreDiscoveryResult res;
    std::unordered_set<std::string> seenRaw;
    std::unordered_set<std::string> seenNeg;
    std::size_t scannedFilesCount = 0;
    constexpr std::size_t kMaxScanFiles = 4096;
    constexpr std::size_t kMaxIncludeDepth = 64;

    // M3-B-PATCH-02: Anchor `invocationCwd`, explicit source files, and `-I` include directories ONCE
    // at entry (preserving symlink + `..` kernel semantics). Never re-anchor source files or `-I`
    // against any secondary directory.
    std::filesystem::path invocationCwd = cwd;
    {
        std::error_code cwdEc;
        const auto procCwd = std::filesystem::current_path(cwdEc);
        if (invocationCwd.empty()) {
            invocationCwd = procCwd;
        } else if (!invocationCwd.is_absolute() && !cwdEc && !procCwd.empty()) {
            invocationCwd = joinPreservingSymlinkDotDot(procCwd, invocationCwd);
        } else {
            invocationCwd = cleanDotSegmentsOnly(invocationCwd);
        }
    }

    std::vector<std::filesystem::path> anchoredVerilogFiles;
    anchoredVerilogFiles.reserve(verilogFiles.size());
    std::vector<std::filesystem::path> extraSourceResourceDirs;
    std::unordered_set<std::string> seenExtraResourceDirs;
    seenExtraResourceDirs.insert(core::pathToUtf8(invocationCwd));
    for (const auto& vf : verilogFiles) {
        const auto anchoredVf = joinPreservingSymlinkDotDot(invocationCwd, vf);
        anchoredVerilogFiles.push_back(anchoredVf);
        if (alsoDiscoverSourceDirResources) {
            const auto pdir = anchoredVf.parent_path();
            const std::string pkey = core::pathToUtf8(pdir);
            if (!pdir.empty() && seenExtraResourceDirs.insert(pkey).second) {
                extraSourceResourceDirs.push_back(pdir);
            }
        }
    }

    std::vector<std::filesystem::path> anchoredIncludeDirs;
    anchoredIncludeDirs.reserve(includeDirs.size());
    for (const auto& incDir : includeDirs) {
        anchoredIncludeDirs.push_back(joinPreservingSymlinkDotDot(invocationCwd, incDir));
    }

    std::vector<PendingReadmemCall> pendingReadmems;
    std::vector<std::filesystem::path> scannedFilePaths;
    std::unordered_set<std::string> seenGraphFileKeys;
    std::unordered_map<std::string, std::unordered_map<std::string, PreprocMacroDef>> macrosByFileKey;

    auto initMacroTable = [&]() {
        std::unordered_map<std::string, PreprocMacroDef> macros;
        macros["YOSYS"] = PreprocMacroDef{false, "1"};
        macros["SYNTHESIS"] = PreprocMacroDef{false, "1"};
        for (const auto& def : defines) {
            const auto eq = def.find('=');
            if (eq == std::string::npos) {
                macros[def] = PreprocMacroDef{false, ""};
            } else {
                macros[def.substr(0, eq)] = PreprocMacroDef{false, def.substr(eq + 1)};
            }
        }
        return macros;
    };

    // M3-C02 / M3-C-R01: Deduplicate primary/secondary ROM probes and lazily build a pure-ASCII
    // inverted directory index once across multi-directory projects.
    // Safety invariant (R01): An indexed directory may skip direct OS probing for a pure-ASCII
    // filename ONLY when directory enumeration completed cleanly AND EVERY entry name in that
    // directory is pure ASCII (0x20..0x7E). Any directory containing ANY non-ASCII entry (e.g.
    // U+212A Kelvin sign "K.hex" which folds to ASCII "K.hex" on macOS APFS) or encountering ANY
    // enumeration error is placed into `fallbackDirIndices` and ALWAYS probed directly via the OS
    // filesystem; enumeration errors also mark `uncertainDynamicDep = true` (fail-closed).
    // Likewise, non-ASCII queries, subdirectories, Win32 8.3 '~' aliases, or trailing dot/space
    // names always bypass the index and probe all directories directly via the OS.
    std::unordered_set<std::string> seenPrimaryRomSpecs;
    std::unordered_set<std::string> seenSecondaryRomKeys;
    bool secondaryDirIndexBuilt = false;
    std::unordered_map<std::string, std::vector<std::size_t>> asciiNameToDirIndices;
    std::vector<std::size_t> fallbackDirIndices;

    auto toAsciiLower = [](std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (const unsigned char ch : s) {
            out.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch));
        }
        return out;
    };

    auto isPureAsciiEntryName = [](std::string_view s) {
        if (s.empty()) return false;
        for (const unsigned char ch : s) {
            if (ch < 0x20 || ch > 0x7E) return false;
        }
        return true;
    };

    auto isPlainAsciiFilename = [](const std::filesystem::path& rel) {
        if (rel.empty() || rel.is_absolute() || rel.has_parent_path()) return false;
        const std::string s = core::pathToUtf8(rel);
        if (s.empty() || s == "." || s == "..") return false;
        if (s.back() == '.' || s.back() == ' ') return false; // Win32 strips trailing dots/spaces
        for (const unsigned char ch : s) {
            if (ch < 0x20 || ch > 0x7E || ch == '/' || ch == '\\' ||
                ch == '~' || ch == ':' || ch == '*' || ch == '?' ||
                ch == '"' || ch == '<' || ch == '>' || ch == '|') {
                return false;
            }
        }
        return true;
    };

    auto ensureSecondaryDirIndex = [&]() {
        if (secondaryDirIndexBuilt) return;
        secondaryDirIndexBuilt = true;
        const std::size_t n = extraSourceResourceDirs.size();
        for (std::size_t idx = 0; idx < n; ++idx) {
            const auto& dirPath = extraSourceResourceDirs[idx];
            std::error_code dirEc;
            if (core::detail::queryInjectedDirEnumStartFault(dirPath, dirEc)) {
                fallbackDirIndices.push_back(idx);
                res.uncertainDynamicDep = true;
                if (res.uncertainReason.empty()) {
                    res.uncertainReason = "secondary_dir_enum_failed:" + core::pathToUtf8(dirPath);
                }
                continue;
            }
            std::filesystem::directory_iterator it(dirPath, dirEc);
            if (dirEc) {
                fallbackDirIndices.push_back(idx);
                if (dirEc != std::errc::no_such_file_or_directory) {
                    res.uncertainDynamicDep = true;
                    if (res.uncertainReason.empty()) {
                        res.uncertainReason = "secondary_dir_enum_failed:" + core::pathToUtf8(dirPath);
                    }
                }
                continue;
            }
            bool ok = true;
            bool hasNonAsciiEntry = false;
            std::unordered_set<std::string> dirLowerNames;
            const auto end = std::filesystem::directory_iterator{};
            std::size_t completedEntries = 0;
            // M3-C-RF03: Per C++ [fs.dir.itr.members], `it.increment(dirEc)` sets BOTH `dirEc != 0`
            // AND resets `it` to `end` on error. Checking `dirEc` ONLY inside a `for (; it != end; it.increment(dirEc))`
            // body misses errors that transition `it` to `end`! Always inspect `dirEc` immediately
            // after EVERY increment AND after loop exit; NEVER index a partially enumerated directory.
            while (it != end) {
                const std::string fname = core::pathToUtf8(it->path().filename());
                if (!isPureAsciiEntryName(fname)) {
                    hasNonAsciiEntry = true;
                    break; // Non-ASCII entry may fold/normalize to an ASCII query on APFS/NTFS
                }
                dirLowerNames.insert(toAsciiLower(fname));
                ++completedEntries;
                dirEc.clear();
                it.increment(dirEc);
                if (!dirEc && core::detail::queryInjectedDirEnumIncrementFault(
                                  dirPath, completedEntries, it == end, dirEc)) {
                    it = end; // Mirror exact C++ standard behavior: increment error sets it = end
                }
                if (dirEc) {
                    ok = false;
                    break;
                }
            }
            if (dirEc) {
                ok = false;
            }
            if (!ok) {
                res.uncertainDynamicDep = true;
                if (res.uncertainReason.empty()) {
                    res.uncertainReason = "secondary_dir_enum_failed:" + core::pathToUtf8(dirPath);
                }
                fallbackDirIndices.push_back(idx);
            } else if (hasNonAsciiEntry) {
                fallbackDirIndices.push_back(idx);
            } else {
                for (const auto& lowerName : dirLowerNames) {
                    asciiNameToDirIndices[lowerName].push_back(idx);
                }
            }
        }
    };

    auto recordResolvedRomPath = [&](const std::string& romSpec,
                                     const std::filesystem::path& callerDir) {
        if (romSpec.empty()) {
            res.uncertainDynamicDep = true;
            if (res.uncertainReason.empty()) res.uncertainReason = "empty_readmem_path";
            return;
        }
        const auto romRel = core::pathFromUtf8(romSpec);
        // 1. Primary resolution against original invocationCwd (exact Yosys runtime semantics)
        if (seenPrimaryRomSpecs.insert(romSpec).second) {
            const auto romPath = joinPreservingSymlinkDotDot(invocationCwd, romRel);
            std::error_code ec;
            if (std::filesystem::is_regular_file(romPath, ec) && !ec) {
                addUniqueDep(res, seenRaw, romPath);
            } else {
                std::error_code lsec;
                const auto lst = std::filesystem::symlink_status(romPath, lsec);
                const bool cleanlyAbsent =
                    (lst.type() == std::filesystem::file_type::not_found) &&
                    (!lsec || lsec == std::errc::no_such_file_or_directory);
                if (!cleanlyAbsent) {
                    res.uncertainDynamicDep = true;
                    if (res.uncertainReason.empty()) {
                        res.uncertainReason = "unverifiable_readmem_candidate:" + core::pathToUtf8(romPath);
                    }
                } else {
                    addUniqueNegProbe(res, seenNeg, romPath);
                }
            }
        }
        // 2. When protecting assets across external working directories, also discover real existing
        //    ROM files relative to the calling source file's real anchored directory and project
        //    source parent directories — all within this single scan, without re-reading sources!
        if (alsoDiscoverSourceDirResources && !romRel.is_absolute()) {
            auto checkSecondaryDir = [&](const std::filesystem::path& baseDir) {
                if (baseDir.empty() || baseDir == invocationCwd) return;
                std::string pairKey = core::pathToUtf8(baseDir);
                pairKey.push_back('\0');
                pairKey.append(romSpec);
                if (!seenSecondaryRomKeys.insert(std::move(pairKey)).second) return;
                const auto cand = joinPreservingSymlinkDotDot(baseDir, romRel);
                std::error_code sec;
                if (std::filesystem::is_regular_file(cand, sec) && !sec) {
                    addUniqueDep(res, seenRaw, cand);
                } else {
                    std::error_code slsec;
                    const auto slst = std::filesystem::symlink_status(cand, slsec);
                    const bool cleanlyAbsent =
                        (slst.type() == std::filesystem::file_type::not_found) &&
                        (!slsec || slsec == std::errc::no_such_file_or_directory);
                    if (!cleanlyAbsent && !std::filesystem::is_directory(slst)) {
                        res.uncertainDynamicDep = true;
                        if (res.uncertainReason.empty()) {
                            res.uncertainReason = "unverifiable_readmem_candidate:" + core::pathToUtf8(cand);
                        }
                    }
                }
            };
            checkSecondaryDir(callerDir);
            if (extraSourceResourceDirs.size() >= 4 && isPlainAsciiFilename(romRel)) {
                ensureSecondaryDirIndex();
                const std::string lowerName = toAsciiLower(romSpec);
                const auto itMatched = asciiNameToDirIndices.find(lowerName);
                const std::vector<std::size_t>* matchedDirs =
                    (itMatched != asciiNameToDirIndices.end()) ? &itMatched->second : nullptr;
                // Two-pointer merge preserves exact ascending extraSourceResourceDirs search order
                // without scanning non-matching pure-ASCII directories.
                std::size_t mi = 0;
                std::size_t fi = 0;
                const std::size_t mSize = matchedDirs ? matchedDirs->size() : 0;
                const std::size_t fSize = fallbackDirIndices.size();
                while (mi < mSize || fi < fSize) {
                    std::size_t nextIdx = 0;
                    if (fi >= fSize || (mi < mSize && (*matchedDirs)[mi] < fallbackDirIndices[fi])) {
                        nextIdx = (*matchedDirs)[mi++];
                    } else if (mi >= mSize || fallbackDirIndices[fi] < (*matchedDirs)[mi]) {
                        nextIdx = fallbackDirIndices[fi++];
                    } else {
                        nextIdx = (*matchedDirs)[mi++];
                        ++fi;
                    }
                    const auto& extraDir = extraSourceResourceDirs[nextIdx];
                    if (extraDir == callerDir) continue;
                    checkSecondaryDir(extraDir);
                }
            } else {
                for (const auto& extraDir : extraSourceResourceDirs) {
                    if (extraDir != callerDir) checkSecondaryDir(extraDir);
                }
            }
        }
    };

    std::function<void(const std::filesystem::path&,
                       std::unordered_map<std::string, PreprocMacroDef>&,
                       std::size_t)> scanFileDepthFirst;

    scanFileDepthFirst = [&](const std::filesystem::path& curFile,
                             std::unordered_map<std::string, PreprocMacroDef>& macros,
                             std::size_t depth) {
        if (depth > kMaxIncludeDepth) {
            res.uncertainDynamicDep = true;
            if (res.uncertainReason.empty()) res.uncertainReason = "include_depth_limit_exceeded";
            return;
        }
        if (scannedFilesCount >= kMaxScanFiles) {
            res.uncertainDynamicDep = true;
            if (res.uncertainReason.empty()) res.uncertainReason = "dep_scan_file_limit_exceeded";
            return;
        }
        ++scannedFilesCount;
        addUniqueDep(res, seenRaw, curFile);
        const std::string curFileKey = core::pathToUtf8(curFile);
        if (seenGraphFileKeys.insert(curFileKey).second) {
            scannedFilePaths.push_back(curFile);
        }

        std::ifstream ifs(curFile, std::ios::binary);
        if (!ifs) {
            res.uncertainDynamicDep = true;
            if (res.uncertainReason.empty()) {
                res.uncertainReason = "dep_scan_source_read_failed:" + curFileKey;
            }
            return;
        }
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string rawText = ss.str();
        if (rawText.find('`') == std::string::npos && rawText.find("$readmem") == std::string::npos) {
            macrosByFileKey[curFileKey] = macros;
            return;
        }
        const std::string stripped = stripVerilogCommentsPreservingStrings(rawText);
        const auto curDir = curFile.parent_path();

        std::vector<PreprocCondFrame> condStack;
        auto isActive = [&]() -> bool {
            return condStack.empty() || condStack.back().thisActive;
        };

        auto resolveAndRecurseInclude = [&](const std::string& incSpec) {
            const auto incRel = core::pathFromUtf8(incSpec);
            std::vector<std::filesystem::path> candidates;
            auto appendUniqueCand = [&](const std::filesystem::path& c) {
                if (std::find(candidates.begin(), candidates.end(), c) == candidates.end()) {
                    candidates.push_back(c);
                }
            };
            if (incRel.is_absolute()) {
                appendUniqueCand(cleanDotSegmentsOnly(incRel));
            } else {
                appendUniqueCand(joinPreservingSymlinkDotDot(invocationCwd, incRel));
                if (!curDir.empty()) {
                    appendUniqueCand(joinPreservingSymlinkDotDot(curDir, incRel));
                }
                for (const auto& absInc : anchoredIncludeDirs) {
                    appendUniqueCand(joinPreservingSymlinkDotDot(absInc, incRel));
                }
            }

            for (const auto& cand : candidates) {
                std::error_code ec;
                const auto st = std::filesystem::status(cand, ec);
                if (!ec && std::filesystem::is_regular_file(st)) {
                    scanFileDepthFirst(cand, macros, depth + 1);
                    break;
                }
                std::error_code lsec;
                const auto lst = std::filesystem::symlink_status(cand, lsec);
                const bool cleanlyAbsent =
                    (lst.type() == std::filesystem::file_type::not_found) &&
                    (!lsec || lsec == std::errc::no_such_file_or_directory);
                if (!cleanlyAbsent) {
                    res.uncertainDynamicDep = true;
                    if (res.uncertainReason.empty()) {
                        res.uncertainReason = "unverifiable_include_candidate:" + core::pathToUtf8(cand);
                    }
                    break;
                }
                addUniqueNegProbe(res, seenNeg, cand);
            }
        };

        std::string curModuleName;
        bool inStr = false;
        std::size_t i = 0;
        while (i < stripped.size()) {
            const char c = stripped[i];
            if (inStr) {
                if (c == '\\' && i + 1 < stripped.size()) {
                    i += 2;
                    continue;
                }
                if (c == '"') inStr = false;
                ++i;
                continue;
            }
            if (c == '"') {
                inStr = true;
                ++i;
                continue;
            }

            if (isActive() && isVerilogIdentStart(static_cast<unsigned char>(c)) &&
                (i == 0 || !isVerilogIdentChar(static_cast<unsigned char>(stripped[i - 1])))) {
                if (stripped.compare(i, 6, "module") == 0 &&
                    (i + 6 >= stripped.size() || !isVerilogIdentChar(static_cast<unsigned char>(stripped[i + 6])))) {
                    std::size_t p = i + 6;
                    while (p < stripped.size() && std::isspace(static_cast<unsigned char>(stripped[p]))) ++p;
                    if (p < stripped.size() && isVerilogIdentStart(static_cast<unsigned char>(stripped[p]))) {
                        const std::size_t ms = p++;
                        while (p < stripped.size() && isVerilogIdentChar(static_cast<unsigned char>(stripped[p]))) ++p;
                        curModuleName = stripped.substr(ms, p - ms);
                        i = p;
                        continue;
                    }
                } else if (stripped.compare(i, 9, "endmodule") == 0 &&
                           (i + 9 >= stripped.size() || !isVerilogIdentChar(static_cast<unsigned char>(stripped[i + 9])))) {
                    curModuleName.clear();
                    i += 9;
                    continue;
                }
            }

            if (c == '`' && i + 1 < stripped.size() && isVerilogIdentStart(static_cast<unsigned char>(stripped[i + 1]))) {
                std::size_t idEnd = i + 2;
                while (idEnd < stripped.size() && isVerilogIdentChar(static_cast<unsigned char>(stripped[idEnd]))) {
                    ++idEnd;
                }
                const std::string_view dirName(stripped.data() + i + 1, idEnd - (i + 1));

                auto readNextIdent = [&](std::size_t& p) -> std::string {
                    while (p < stripped.size() && (stripped[p] == ' ' || stripped[p] == '\t')) ++p;
                    if (p >= stripped.size() || !isVerilogIdentStart(static_cast<unsigned char>(stripped[p]))) return {};
                    const std::size_t s0 = p;
                    ++p;
                    while (p < stripped.size() && isVerilogIdentChar(static_cast<unsigned char>(stripped[p]))) ++p;
                    return stripped.substr(s0, p - s0);
                };

                if (dirName == "ifdef" || dirName == "ifndef") {
                    std::size_t p = idEnd;
                    const std::string sym = readNextIdent(p);
                    const bool parentAct = isActive();
                    const bool defined = !sym.empty() && (macros.find(sym) != macros.end());
                    const bool cond = (dirName == "ifdef") ? defined : !defined;
                    PreprocCondFrame f;
                    f.parentActive = parentAct;
                    f.thisActive = parentAct && cond;
                    f.branchTaken = cond;
                    condStack.push_back(f);
                    i = p;
                    continue;
                }
                if (dirName == "elsif") {
                    std::size_t p = idEnd;
                    const std::string sym = readNextIdent(p);
                    if (condStack.empty() || condStack.back().sawElse) {
                        res.uncertainDynamicDep = true;
                        if (res.uncertainReason.empty()) res.uncertainReason = "unbalanced_elsif_directive";
                    } else {
                        auto& top = condStack.back();
                        const bool defined = !sym.empty() && (macros.find(sym) != macros.end());
                        if (top.parentActive && !top.branchTaken && defined) {
                            top.thisActive = true;
                            top.branchTaken = true;
                        } else {
                            top.thisActive = false;
                        }
                    }
                    i = p;
                    continue;
                }
                if (dirName == "else") {
                    if (condStack.empty() || condStack.back().sawElse) {
                        res.uncertainDynamicDep = true;
                        if (res.uncertainReason.empty()) res.uncertainReason = "unbalanced_else_directive";
                    } else {
                        auto& top = condStack.back();
                        top.sawElse = true;
                        top.thisActive = top.parentActive && !top.branchTaken;
                        top.branchTaken = true;
                    }
                    i = idEnd;
                    continue;
                }
                if (dirName == "endif") {
                    if (condStack.empty()) {
                        res.uncertainDynamicDep = true;
                        if (res.uncertainReason.empty()) res.uncertainReason = "unbalanced_endif_directive";
                    } else {
                        condStack.pop_back();
                    }
                    i = idEnd;
                    continue;
                }

                if (!isActive()) {
                    i = idEnd;
                    continue;
                }

                if (dirName == "define") {
                    std::size_t p = idEnd;
                    const std::string mName = readNextIdent(p);
                    const bool isFunc = (p < stripped.size() && stripped[p] == '(');
                    std::string body;
                    while (p < stripped.size()) {
                        if (stripped[p] == '\\' && p + 1 < stripped.size() && stripped[p + 1] == '\n') {
                            body.push_back(' ');
                            p += 2;
                            continue;
                        }
                        if (stripped[p] == '\\' && p + 2 < stripped.size() &&
                            stripped[p + 1] == '\r' && stripped[p + 2] == '\n') {
                            body.push_back(' ');
                            p += 3;
                            continue;
                        }
                        if (stripped[p] == '\n') {
                            ++p;
                            break;
                        }
                        body.push_back(stripped[p++]);
                    }
                    if (!mName.empty()) {
                        macros[mName] = PreprocMacroDef{isFunc, trimAsciiWhitespace(body)};
                    }
                    i = p;
                    continue;
                }

                if (dirName == "undef") {
                    std::size_t p = idEnd;
                    const std::string mName = readNextIdent(p);
                    if (!mName.empty()) macros.erase(mName);
                    i = p;
                    continue;
                }

                if (dirName == "undefineall") {
                    macros.clear();
                    i = idEnd;
                    continue;
                }

                if (dirName == "include") {
                    std::size_t j = idEnd;
                    while (j < stripped.size() && (stripped[j] == ' ' || stripped[j] == '\t')) ++j;
                    if (j >= stripped.size()) {
                        res.uncertainDynamicDep = true;
                        if (res.uncertainReason.empty()) res.uncertainReason = "include_missing_argument";
                        i = j;
                        continue;
                    }
                    const char openCh = stripped[j];
                    if (openCh == '"' || openCh == '<') {
                        const char closeCh = (openCh == '"') ? '"' : '>';
                        const std::size_t closePos = stripped.find(closeCh, j + 1);
                        if (closePos == std::string::npos) {
                            res.uncertainDynamicDep = true;
                            if (res.uncertainReason.empty()) res.uncertainReason = "include_unterminated_literal";
                            i = j + 1;
                            continue;
                        }
                        const std::string incSpec = stripped.substr(j + 1, closePos - (j + 1));
                        i = closePos + 1;
                        if (incSpec.empty()) {
                            res.uncertainDynamicDep = true;
                            if (res.uncertainReason.empty()) res.uncertainReason = "include_empty_literal";
                            continue;
                        }
                        resolveAndRecurseInclude(incSpec);
                        continue;
                    } else if (openCh == '`' && j + 1 < stripped.size() &&
                               isVerilogIdentStart(static_cast<unsigned char>(stripped[j + 1]))) {
                        std::size_t mEnd = j + 2;
                        while (mEnd < stripped.size() && isVerilogIdentChar(static_cast<unsigned char>(stripped[mEnd]))) {
                            ++mEnd;
                        }
                        const std::string macroName = stripped.substr(j + 1, mEnd - (j + 1));
                        std::size_t afterM = mEnd;
                        while (afterM < stripped.size() && (stripped[afterM] == ' ' || stripped[afterM] == '\t')) ++afterM;
                        if (afterM < stripped.size() && stripped[afterM] == '(') {
                            res.uncertainDynamicDep = true;
                            if (res.uncertainReason.empty()) res.uncertainReason = "macro_include_function_like_call:" + macroName;
                            i = afterM;
                            continue;
                        }
                        std::string expandedSpec;
                        std::string failReason;
                        if (!expandObjectMacroToQuotedSpec(macros, macroName, expandedSpec, failReason)) {
                            res.uncertainDynamicDep = true;
                            if (res.uncertainReason.empty()) res.uncertainReason = failReason;
                            i = mEnd;
                            continue;
                        }
                        ++res.macroExpandedIncludesResolved;
                        i = mEnd;
                        resolveAndRecurseInclude(expandedSpec);
                        continue;
                    } else {
                        res.uncertainDynamicDep = true;
                        if (res.uncertainReason.empty()) res.uncertainReason = "include_unreconstructible_syntax";
                        i = j;
                        continue;
                    }
                }

                const auto mit = macros.find(std::string(dirName));
                if (mit != macros.end() &&
                    (mit->second.body.find("`include") != std::string::npos ||
                     mit->second.body.find("$readmem") != std::string::npos)) {
                    res.uncertainDynamicDep = true;
                    if (res.uncertainReason.empty()) {
                        res.uncertainReason = "macro_body_contains_include_or_readmem:" + std::string(dirName);
                    }
                }
                i = idEnd;
                continue;
            }

            if (isActive() && c == '$') {
                std::size_t tokLen = 0;
                if (stripped.compare(i, 9, "$readmemh") == 0) tokLen = 9;
                else if (stripped.compare(i, 9, "$readmemb") == 0) tokLen = 9;
                if (tokLen > 0 &&
                    !(i + tokLen < stripped.size() &&
                      (std::isalnum(static_cast<unsigned char>(stripped[i + tokLen])) || stripped[i + tokLen] == '_'))) {
                    res.sawReadmem = true;
                    std::size_t j = i + tokLen;
                    while (j < stripped.size() && std::isspace(static_cast<unsigned char>(stripped[j]))) ++j;
                    if (j < stripped.size() && stripped[j] == '(') {
                        ++j;
                        const std::size_t argStart = j;
                        int pDepth = 0, bDepth = 0, sDepth = 0;
                        bool argInStr = false;
                        while (j < stripped.size()) {
                            const char ac = stripped[j];
                            if (argInStr) {
                                if (ac == '\\' && j + 1 < stripped.size()) { j += 2; continue; }
                                if (ac == '"') argInStr = false;
                                ++j;
                                continue;
                            }
                            if (ac == '"') { argInStr = true; ++j; continue; }
                            if (ac == '(') ++pDepth;
                            else if (ac == ')') {
                                if (pDepth == 0 && bDepth == 0 && sDepth == 0) break;
                                if (pDepth > 0) --pDepth;
                            } else if (ac == '{') ++bDepth;
                            else if (ac == '}') { if (bDepth > 0) --bDepth; }
                            else if (ac == '[') ++sDepth;
                            else if (ac == ']') { if (sDepth > 0) --sDepth; }
                            else if (ac == ',' && pDepth == 0 && bDepth == 0 && sDepth == 0) {
                                break;
                            }
                            ++j;
                        }
                        const std::string argExpr = trimAsciiWhitespace(
                            std::string_view(stripped).substr(argStart, j - argStart));
                        i = j;
                        if (argExpr.empty()) {
                            res.uncertainDynamicDep = true;
                            if (res.uncertainReason.empty()) res.uncertainReason = "empty_readmem_argument";
                            continue;
                        }
                        if (auto lit = parseVerilogStringLiteral(argExpr)) {
                            recordResolvedRomPath(*lit, curDir);
                        } else {
                            res.sawNonLiteralReadmem = true;
                            pendingReadmems.push_back(PendingReadmemCall{curFile, curModuleName, argExpr, macros});
                        }
                        continue;
                    } else {
                        res.uncertainDynamicDep = true;
                        if (res.uncertainReason.empty()) res.uncertainReason = "readmem_missing_paren";
                        i = j;
                        continue;
                    }
                }
            }
            ++i;
        }
        macrosByFileKey[curFileKey] = macros;
        if (!condStack.empty()) {
            res.uncertainDynamicDep = true;
            if (res.uncertainReason.empty()) res.uncertainReason = "unclosed_conditional_directive";
        }
    };

    for (const auto& resolvedVf : anchoredVerilogFiles) {
        auto macros = initMacroTable();
        scanFileDepthFirst(resolvedVf, macros, 0);
    }

    if (!pendingReadmems.empty()) {
        ModuleParamGraph graph;
        for (const auto& sfPath : scannedFilePaths) {
            std::ifstream gfs(sfPath, std::ios::binary);
            if (!gfs) {
                res.uncertainDynamicDep = true;
                if (res.uncertainReason.empty()) {
                    res.uncertainReason = "module_graph_source_read_failed:" + core::pathToUtf8(sfPath);
                }
                continue;
            }
            std::ostringstream gss;
            gss << gfs.rdbuf();
            const core::SourceFile sf(sfPath, core::HdlLanguage::Verilog, gss.str());
            const auto toks = parser::tokenize(sf);
            parseModuleGraphFromTokens(toks, core::pathToUtf8(sfPath), graph);
        }

        std::map<std::pair<std::string, std::string>, std::vector<std::tuple<std::string, std::string, std::string>>> defparamByInst;
        for (const auto& dp : graph.defparams) {
            defparamByInst[{dp.parentModule, dp.targetInst}].emplace_back(dp.paramName, dp.expr, dp.parentFileKey);
        }

        using ParamEnv = std::unordered_map<std::string, std::string>;
        std::unordered_map<std::string, std::vector<ParamEnv>> moduleEnvs;
        std::unordered_map<std::string, std::vector<ModuleInstOverride>> instsByParent;
        std::unordered_map<std::string, std::vector<std::string>> parentsByChild;
        for (const auto& inst : graph.instantiations) {
            instsByParent[inst.parentModule].push_back(inst);
            parentsByChild[inst.childModule].push_back(inst.parentModule);
        }

        // Provably safe reverse-reachability pruning: only modules that directly contain a
        // non-literal $readmem or can reach one through instantiation can affect ROM dependencies.
        std::unordered_set<std::string> readmemModules;
        bool hasUnattributedReadmem = false;
        for (const auto& call : pendingReadmems) {
            if (call.moduleName.empty()) {
                hasUnattributedReadmem = true;
            } else {
                readmemModules.insert(call.moduleName);
            }
        }
        std::unordered_set<std::string> relevantModules;
        if (hasUnattributedReadmem) {
            for (const auto& [modName, _] : graph.moduleParams) relevantModules.insert(modName);
        } else {
            std::vector<std::string> revQueue;
            for (const auto& rm : readmemModules) {
                if (relevantModules.insert(rm).second) revQueue.push_back(rm);
            }
            for (std::size_t ri = 0; ri < revQueue.size(); ++ri) {
                const auto cur = revQueue[ri];
                if (const auto pit = parentsByChild.find(cur); pit != parentsByChild.end()) {
                    for (const auto& pMod : pit->second) {
                        if (relevantModules.insert(pMod).second) revQueue.push_back(pMod);
                    }
                }
            }
        }
        // Only modules with at least one relevant child need BFS expansion; leaf $readmem modules
        // record their ParamEnv directly in moduleEnvs without consuming a BFS propagation slot.
        std::unordered_set<std::string> expandableModules;
        for (const auto& modName : relevantModules) {
            if (const auto iit = instsByParent.find(modName); iit != instsByParent.end()) {
                for (const auto& inst : iit->second) {
                    if (graph.moduleParams.contains(inst.childModule) &&
                        relevantModules.contains(inst.childModule)) {
                        expandableModules.insert(modName);
                        break;
                    }
                }
            }
        }

        auto makeDefaultEnv = [&](const std::string& modName) -> ParamEnv {
            ParamEnv env;
            if (const auto it = graph.moduleParams.find(modName); it != graph.moduleParams.end()) {
                for (const auto& spec : it->second) {
                    env[spec.name] = spec.defaultExpr;
                }
            }
            return env;
        };

        auto envFingerprint = [](const ParamEnv& env) -> std::string {
            std::vector<std::pair<std::string, std::string>> sorted(env.begin(), env.end());
            std::sort(sorted.begin(), sorted.end());
            std::string fp;
            for (const auto& [k, v] : sorted) {
                fp += k;
                fp.push_back('=');
                fp += v;
                fp.push_back('\x1f');
            }
            return fp;
        };

        ParamEnvTraversalStats stats;
        stats.budget = maxParamEnvStates;
        const std::size_t maxLeafEnvs = std::max<std::size_t>(maxParamEnvStates * 64, 4096);
        std::size_t totalLeafEnvsRecorded = 0;
        bool leafCapExceeded = false;
        std::size_t statesOverflowPending = 0;

        std::unordered_map<std::string, std::unordered_set<std::string>> seenEnvFps;
        std::vector<std::pair<std::string, ParamEnv>> queue;

        auto recordAndMaybeEnqueue = [&](const std::string& modName, ParamEnv env) {
            const auto fp = envFingerprint(env);
            auto& modSeen = seenEnvFps[modName];
            if (modSeen.contains(fp)) {
                ++stats.statesDeduplicated;
                return;
            }
            if (expandableModules.contains(modName)) {
                if (queue.size() < maxParamEnvStates) {
                    modSeen.insert(fp);
                    if (readmemModules.contains(modName) || hasUnattributedReadmem) {
                        moduleEnvs[modName].push_back(env);
                    }
                    queue.emplace_back(modName, std::move(env));
                    ++stats.statesEnqueued;
                } else {
                    // Track distinct unseen overflow states without unbounded ParamEnv storage.
                    if (modSeen.size() < std::max<std::size_t>(maxParamEnvStates * 16, 4096)) {
                        modSeen.insert(fp);
                    }
                    ++statesOverflowPending;
                }
            } else {
                // Leaf relevant module: record directly for $readmem evaluation (bounded by maxLeafEnvs).
                if (totalLeafEnvsRecorded < maxLeafEnvs) {
                    modSeen.insert(fp);
                    moduleEnvs[modName].push_back(std::move(env));
                    ++totalLeafEnvsRecorded;
                } else {
                    leafCapExceeded = true;
                    ++statesOverflowPending;
                }
            }
        };

        const auto baseMacros = initMacroTable();
        auto resolveInParent = [&](const std::string& expr,
                                   const ParamEnv& parentEnv,
                                   const std::string& parentFileKey) -> std::string {
            const auto mit = macrosByFileKey.find(parentFileKey);
            const auto& parentMacros = (mit != macrosByFileKey.end()) ? mit->second : baseMacros;
            std::unordered_set<std::string> vis;
            if (auto v = evalVerilogStringExpr(expr, parentEnv, parentMacros, vis, 0)) {
                std::string quoted = "\"";
                for (char ch : *v) {
                    if (ch == '\\' || ch == '"') quoted.push_back('\\');
                    quoted.push_back(ch);
                }
                quoted.push_back('"');
                return quoted;
            }
            return expr;
        };

        // Deterministic seeding: sort relevant module names so traversal order does not depend on hash order.
        std::vector<std::string> sortedRelevant(relevantModules.begin(), relevantModules.end());
        std::sort(sortedRelevant.begin(), sortedRelevant.end());

        // 1. Seed all uninstantiated roots in relevantModules.
        std::unordered_set<std::string> reachableFromSeeds;
        std::vector<std::string> reachQ;
        for (const auto& modName : sortedRelevant) {
            if (!graph.moduleParams.contains(modName)) continue;
            if (!graph.instantiatedModules.contains(modName)) {
                recordAndMaybeEnqueue(modName, makeDefaultEnv(modName));
                if (reachableFromSeeds.insert(modName).second) reachQ.push_back(modName);
            }
        }
        // Mark all relevant modules reachable from uninstantiated roots.
        for (std::size_t ri = 0; ri < reachQ.size(); ++ri) {
            const auto cur = reachQ[ri];
            if (const auto iit = instsByParent.find(cur); iit != instsByParent.end()) {
                for (const auto& inst : iit->second) {
                    if (relevantModules.contains(inst.childModule) &&
                        reachableFromSeeds.insert(inst.childModule).second) {
                        reachQ.push_back(inst.childModule);
                    }
                }
            }
        }
        // 2. Also seed any disconnected relevant cycle / unrooted relevant module so cycles are never skipped.
        for (const auto& modName : sortedRelevant) {
            if (!graph.moduleParams.contains(modName)) continue;
            if (!reachableFromSeeds.contains(modName)) {
                recordAndMaybeEnqueue(modName, makeDefaultEnv(modName));
            }
        }

        std::size_t qIdx = 0;
        while (qIdx < queue.size() && qIdx < maxParamEnvStates) {
            const auto [parentMod, parentEnv] = queue[qIdx++];
            ++stats.statesProcessed;
            const auto iit = instsByParent.find(parentMod);
            if (iit == instsByParent.end()) continue;
            for (const auto& inst : iit->second) {
                if (!graph.moduleParams.contains(inst.childModule)) continue;
                if (!relevantModules.contains(inst.childModule)) {
                    ++stats.statesPrunedIrrelevant;
                    continue;
                }
                ParamEnv childEnv = makeDefaultEnv(inst.childModule);
                const auto& childSpecs = graph.moduleParams[inst.childModule];
                if (!inst.positionalOverrides.empty()) {
                    std::size_t posIdx = 0;
                    for (const auto& spec : childSpecs) {
                        if (spec.isLocalparam) continue;
                        if (posIdx >= inst.positionalOverrides.size()) break;
                        childEnv[spec.name] = resolveInParent(
                            inst.positionalOverrides[posIdx++], parentEnv, inst.parentFileKey);
                    }
                }
                for (const auto& [pName, pExpr] : inst.namedOverrides) {
                    childEnv[pName] = resolveInParent(pExpr, parentEnv, inst.parentFileKey);
                }
                if (const auto dpit = defparamByInst.find({parentMod, inst.instName});
                    dpit != defparamByInst.end()) {
                    for (const auto& [pName, pExpr, dpFileKey] : dpit->second) {
                        childEnv[pName] = resolveInParent(pExpr, parentEnv, dpFileKey);
                    }
                }
                recordAndMaybeEnqueue(inst.childModule, std::move(childEnv));
            }
        }

        const std::size_t remainingInQueue = (qIdx < queue.size()) ? (queue.size() - qIdx) : 0;
        stats.statesPending = remainingInQueue + statesOverflowPending;
        if (stats.statesPending > 0 || leafCapExceeded) {
            stats.limitExceeded = true;
            stats.stopReason = "budget_exhausted_with_pending";
            res.uncertainDynamicDep = true;
            if (res.uncertainReason.empty()) {
                res.uncertainReason = "parameter_environment_limit_exceeded";
            }
        } else {
            stats.limitExceeded = false;
            stats.stopReason = "completed";
        }
        res.paramEnvStats = stats;

        for (const auto& call : pendingReadmems) {
            std::vector<ParamEnv> envs;
            if (!call.moduleName.empty() && moduleEnvs.contains(call.moduleName)) {
                envs = moduleEnvs[call.moduleName];
            } else if (!call.moduleName.empty() && graph.moduleParams.contains(call.moduleName)) {
                envs.push_back(makeDefaultEnv(call.moduleName));
            } else {
                envs.push_back(ParamEnv{});
            }
            for (const auto& env : envs) {
                std::unordered_set<std::string> vis;
                const auto resolved = evalVerilogStringExpr(call.argExpr, env, call.macros, vis, 0);
                if (!resolved || resolved->empty()) {
                    res.uncertainDynamicDep = true;
                    if (res.uncertainReason.empty()) {
                        res.uncertainReason = "dynamic_readmem_argument:" + call.argExpr;
                    }
                } else {
                    recordResolvedRomPath(*resolved, call.file.parent_path());
                }
            }
            // Also conservatively protect an existing default-parameter ROM file (e.g. `default.hex`)
            // without marking uncertain if an overridden module's unused default does not exist.
            if (!call.moduleName.empty() && graph.moduleParams.contains(call.moduleName)) {
                const auto defEnv = makeDefaultEnv(call.moduleName);
                std::unordered_set<std::string> visDef;
                if (auto defResolved = evalVerilogStringExpr(call.argExpr, defEnv, call.macros, visDef, 0);
                    defResolved && !defResolved->empty()) {
                    const auto defRel = core::pathFromUtf8(*defResolved);
                    const auto defPath = joinPreservingSymlinkDotDot(invocationCwd, defRel);
                    std::error_code defEc;
                    if (std::filesystem::is_regular_file(defPath, defEc) && !defEc) {
                        addUniqueDep(res, seenRaw, defPath);
                    }
                    if (alsoDiscoverSourceDirResources && !defRel.is_absolute()) {
                        const auto srcDefPath = joinPreservingSymlinkDotDot(call.file.parent_path(), defRel);
                        std::error_code sDefEc;
                        if (std::filesystem::is_regular_file(srcDefPath, sDefEc) && !sDefEc) {
                            addUniqueDep(res, seenRaw, srcDefPath);
                        }
                    }
                }
            }
        }
    }
    return res;
}

// Parse Yosys `-E <deps.d>` Makefile dependency list, handling `\ `, `\\`, `\$`, `\#`,
// line continuations `\\\n`, Windows drive letters `C:\`, and relative paths vs `cwd`.
bool parseYosysMakefileDeps(const std::filesystem::path& depFile,
                            const std::filesystem::path& cwd,
                            const std::filesystem::path& ignoreDir,
                            std::vector<std::filesystem::path>& depsOut) {
    std::ifstream f(depFile, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string text = ss.str();
    if (text.empty()) return false;

    // Join Makefile line continuations (`\\\r?\n`)
    std::string joined;
    joined.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '\n') {
            ++i;
            continue;
        }
        if (text[i] == '\\' && i + 2 < text.size() && text[i + 1] == '\r' && text[i + 2] == '\n') {
            i += 2;
            continue;
        }
        joined.push_back(text[i]);
    }

    // Find unescaped target separator ':' (skipping Windows drive letters like C:\ or C:/)
    std::size_t colonPos = std::string::npos;
    for (std::size_t i = 0; i < joined.size(); ++i) {
        if (joined[i] == '\\' && i + 1 < joined.size()) {
            ++i;
            continue;
        }
        if (joined[i] == ':') {
            const bool winDrive = (i >= 1 && std::isalpha(static_cast<unsigned char>(joined[i - 1])) &&
                                   (i == 1 || std::isspace(static_cast<unsigned char>(joined[i - 2]))) &&
                                   i + 1 < joined.size() && (joined[i + 1] == '\\' || joined[i + 1] == '/'));
            if (!winDrive) {
                colonPos = i;
                break;
            }
        }
    }
    if (colonPos == std::string::npos) return false;

    std::error_code igEc;
    const auto canonIgnore = std::filesystem::weakly_canonical(ignoreDir, igEc);
    const std::string ignorePrefix = core::pathToGenericUtf8(canonIgnore);

    std::size_t pos = colonPos + 1;
    while (pos < joined.size()) {
        while (pos < joined.size() && std::isspace(static_cast<unsigned char>(joined[pos]))) ++pos;
        if (pos >= joined.size()) break;
        std::string tok;
        while (pos < joined.size() && !std::isspace(static_cast<unsigned char>(joined[pos]))) {
            if (joined[pos] == '\\' && pos + 1 < joined.size()) {
                const char nxt = joined[pos + 1];
                if (nxt == ' ' || nxt == '#' || nxt == '\\' || nxt == ':' || nxt == '$') {
                    tok.push_back(nxt);
                    pos += 2;
                    continue;
                }
            } else if (joined[pos] == '$' && pos + 1 < joined.size() && joined[pos + 1] == '$') {
                tok.push_back('$');
                pos += 2;
                continue;
            }
            tok.push_back(joined[pos++]);
        }
        if (tok.empty()) continue;
        const auto p = core::pathFromUtf8(tok);
        const auto resolved = joinPreservingSymlinkDotDot(cwd, p);
        std::error_code ec;
        const auto wc = std::filesystem::weakly_canonical(resolved, ec);
        const std::string wcStr = core::pathToGenericUtf8(wc);
        if (!ignorePrefix.empty() && wcStr.rfind(ignorePrefix, 0) == 0) {
            continue;
        }
        depsOut.push_back(resolved);
    }
    return true;
}

#if defined(FPGA_HAS_RUST_KERNEL)
[[maybe_unused]] std::vector<std::string> parseStringArrayFieldFromJson(std::string_view jsonText, std::string_view key) {
    // Simple targeted extractor for `"discovered_paths":[...]` produced by Rust serde_json.
    std::vector<std::string> out;
    const std::string needle = "\"" + std::string(key) + "\":[";
    const auto start = jsonText.find(needle);
    if (start == std::string_view::npos) return out;
    std::size_t i = start + needle.size();
    while (i < jsonText.size()) {
        while (i < jsonText.size() && (jsonText[i] == ' ' || jsonText[i] == ',' || jsonText[i] == '\t' || jsonText[i] == '\n' || jsonText[i] == '\r')) ++i;
        if (i >= jsonText.size() || jsonText[i] == ']') break;
        if (jsonText[i] != '"') break;
        ++i;
        std::string item;
        while (i < jsonText.size() && jsonText[i] != '"') {
            if (jsonText[i] == '\\' && i + 1 < jsonText.size()) {
                const char esc = jsonText[++i];
                switch (esc) {
                case '"': item.push_back('"'); break;
                case '\\': item.push_back('\\'); break;
                case '/': item.push_back('/'); break;
                case 'n': item.push_back('\n'); break;
                case 'r': item.push_back('\r'); break;
                case 't': item.push_back('\t'); break;
                default: item.push_back(esc); break;
                }
            } else {
                item.push_back(jsonText[i]);
            }
            ++i;
        }
        if (i < jsonText.size() && jsonText[i] == '"') ++i;
        out.push_back(std::move(item));
    }
    return out;
}

#ifdef _WIN32
std::optional<std::string> win32PhysicalFileIdGlobal(const std::filesystem::path& p) {
    HANDLE h = ::CreateFileW(
        p.wstring().c_str(),
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    struct HandleCloser {
        HANDLE handle;
        ~HandleCloser() { ::CloseHandle(handle); }
    } closer{h};

    FILE_ID_INFO fid{};
    if (::GetFileInformationByHandleEx(h, FileIdInfo, &fid, sizeof(fid))) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string key = "W128:" + std::to_string(static_cast<unsigned long long>(fid.VolumeSerialNumber)) + ":";
        key.reserve(key.size() + 32);
        for (unsigned char b : fid.FileId.Identifier) {
            key.push_back(kHex[b >> 4]);
            key.push_back(kHex[b & 0x0F]);
        }
        return key;
    }
    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (::GetFileInformationByHandle(h, &bhfi)) {
        return "W64:" + std::to_string(static_cast<unsigned long>(bhfi.dwVolumeSerialNumber)) +
               ":" + std::to_string(static_cast<unsigned long>(bhfi.nFileIndexHigh)) +
               ":" + std::to_string(static_cast<unsigned long>(bhfi.nFileIndexLow));
    }
    return std::nullopt;
}
#endif

std::string canonicalDepCompareKey(const std::filesystem::path& p) {
#ifdef _WIN32
    if (auto fid = win32PhysicalFileIdGlobal(p)) {
        return *fid;
    }
    std::error_code ec;
    const auto c = std::filesystem::canonical(p, ec);
    std::string s = ec ? core::pathToGenericUtf8(p) : core::pathToGenericUtf8(c);
    if (s.rfind("//?/", 0) == 0) s.erase(0, 4);
    return s;
#else
    std::error_code ec;
    const auto c = std::filesystem::canonical(p, ec);
    return ec ? core::pathToUtf8(p) : core::pathToUtf8(c);
#endif
}

std::string extractJsonStringFieldSimple(std::string_view jsonText, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\":\"";
    const auto start = jsonText.find(needle);
    if (start == std::string_view::npos) return {};
    std::size_t i = start + needle.size();
    std::string out;
    while (i < jsonText.size() && jsonText[i] != '"') {
        if (jsonText[i] == '\\' && i + 1 < jsonText.size()) {
            const char esc = jsonText[++i];
            if (esc == 'n') out.push_back('\n');
            else if (esc == 'r') out.push_back('\r');
            else if (esc == 't') out.push_back('\t');
            else out.push_back(esc);
        } else {
            out.push_back(jsonText[i]);
        }
        ++i;
    }
    return out;
}
#endif // FPGA_HAS_RUST_KERNEL

} // namespace

YosysBackendReport runYosysNetlistEnhancement(std::span<const core::SourceFile> sources,
                                              const AnalysisOptions& options,
                                              AnalysisResult& result) {
    using Clock = std::chrono::steady_clock;
    auto elapsedMs = [](Clock::time_point a, Clock::time_point b) -> double {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };
    const auto tPrepStart = Clock::now();
    YosysBackendReport report;
    const bool l2Requested = options.yosysCacheDir.has_value() && !options.disableYosysCache;
    report.cacheTelemetry.enabled = l2Requested;
    report.cacheTelemetry.mode = l2Requested
        ? (options.refreshYosysCache ? "refresh" : "normal")
        : "disabled";
    report.cacheTelemetry.outcome = l2Requested ? "bypassed" : "disabled";

    const auto exe = findYosysExecutable(options.yosysPath);
    if (options.isCancelled()) {
        report.cancelled = true;
        report.failureCode = "yosys_cancelled";
        report.statusMessage = "Yosys 细化分析已被用户取消";
        if (l2Requested) {
            report.cacheTelemetry.outcome = "cancelled";
            report.cacheTelemetry.reason = "cancelled_before_yosys";
        }
        return report;
    }

    if (!exe) {
        report.failureCode = "yosys_missing";
        report.statusMessage = "未检测到本机 Yosys / yowasp-yosys，已自动使用纯 C++20 内置静态引擎完成分析";
        if (l2Requested) {
            report.cacheTelemetry.outcome = "synthesis_failed";
            report.cacheTelemetry.reason = "yosys_executable_not_found";
        }
        return report;
    }
    report.available = true;
    report.executablePath = core::pathToUtf8(*exe);

    std::vector<std::filesystem::path> verilogFiles;
    for (const auto& s : sources) {
        if (s.language() == core::HdlLanguage::Verilog ||
            s.language() == core::HdlLanguage::SystemVerilog) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(s.path(), ec)) {
                verilogFiles.push_back(s.path());
            }
        }
    }
    if (verilogFiles.empty()) {
        report.skipped = true;
        report.parseStatus = "not_run";
        report.analysisStatus = "skipped";
        report.statusMessage = "当前工程无 Verilog/SystemVerilog 源文件，跳过 RTLIL 网表增强";
        if (l2Requested) {
            report.cacheTelemetry.outcome = "bypassed";
            report.cacheTelemetry.reason = "no_verilog_sources";
        }
        return report;
    }

    bool hasSynthesizableVerilogModule = std::any_of(
        result.structure.begin(), result.structure.end(),
        [](const parser::DesignUnitInfo& u) {
            return u.kind == parser::DesignUnitKind::VerilogModule;
        });
    if (!hasSynthesizableVerilogModule) {
        for (const auto& s : sources) {
            if (s.language() != core::HdlLanguage::Verilog &&
                s.language() != core::HdlLanguage::SystemVerilog) continue;
            const auto units = parser::parseDesignUnits(s);
            if (std::any_of(units.begin(), units.end(), [](const parser::DesignUnitInfo& u) {
                    return u.kind == parser::DesignUnitKind::VerilogModule;
                })) {
                hasSynthesizableVerilogModule = true;
                break;
            }
        }
    }

    // M0.5-01 / M0.5-02: Validate include dirs, defines, top module, and source paths before spawning Yosys.
    for (const auto& inc : options.includeDirectories) {
        const std::string incStr = core::pathToGenericUtf8(inc);
        if (incStr.empty() || hasControlChars(incStr)) {
            report.prepareMs = elapsedMs(tPrepStart, Clock::now());
            report.statusMessage = "Yosys 参数校验失败：非法的包含目录 (-I) 路径（已保留内置 C++20 静态结果）";
            if (l2Requested) {
                report.cacheTelemetry.outcome = "synthesis_failed";
                report.cacheTelemetry.reason = "invalid_include_dir";
            }
            return report;
        }
    }
    for (const auto& def : options.defines) {
        std::string reason;
        if (!isValidMacroSpec(def, reason)) {
            report.prepareMs = elapsedMs(tPrepStart, Clock::now());
            report.statusMessage = "Yosys 参数校验失败：" + reason + "（已保留内置 C++20 静态结果）";
            if (l2Requested) {
                report.cacheTelemetry.outcome = "synthesis_failed";
                report.cacheTelemetry.reason = "invalid_define";
            }
            return report;
        }
    }
    if (options.topModule && !options.topModule->empty()) {
        std::string reason;
        if (!isValidTopModuleName(*options.topModule, reason)) {
            report.prepareMs = elapsedMs(tPrepStart, Clock::now());
            report.statusMessage = "Yosys 参数校验失败：" + reason + "（已保留内置 C++20 静态结果）";
            if (l2Requested) {
                report.cacheTelemetry.outcome = "synthesis_failed";
                report.cacheTelemetry.reason = "invalid_top_module";
            }
            return report;
        }
    }
    for (const auto& vf : verilogFiles) {
        if (hasControlChars(core::pathToGenericUtf8(vf))) {
            report.prepareMs = elapsedMs(tPrepStart, Clock::now());
            report.statusMessage = "Yosys 参数校验失败：源文件路径包含非法控制字符（已保留内置 C++20 静态结果）";
            if (l2Requested) {
                report.cacheTelemetry.outcome = "synthesis_failed";
                report.cacheTelemetry.reason = "invalid_source_path";
            }
            return report;
        }
    }

    // M1-01: Legacy in-process L1 netlist cache stays permanently bypassed.
    // Persistent L2 cache is explicit opt-in (`options.yosysCacheDir` set && `!options.disableYosysCache`).
    [[maybe_unused]] bool l2Active = false;
    YosysCacheTelemetry cacheTel = report.cacheTelemetry;

#if !defined(FPGA_HAS_RUST_KERNEL)
    if (l2Requested) {
        cacheTel.outcome = "unsupported_rust_off";
        cacheTel.reason = "rust_kernel_disabled";
    }
#else
    std::string cacheCfgJson;
    std::string toolKeySha;
    std::string exeCanonicalStr;
    std::string exeSha;
    std::uint64_t exeSize = 0;
    std::string envFp;
    std::string toolVersionOut;
    bool toolCapCached = false;
    std::string synthKeySha;
    std::filesystem::path realCwd;
    PreDiscoveryResult preDisc;
    std::vector<std::string> preDepJsonList;
    std::unordered_set<std::string> preDepResolvedSet;
    std::string initialLookupStatus = "miss";
    fpga::rust::CacheLockPtr keyLock;

    auto tryConsumeCachedPayload = [&](const FpgaCacheLookupResultC& hit,
                                       double accumulatedLockWaitMs) -> std::optional<YosysBackendReport> {
        const auto tBeforeAnalyze = Clock::now();
        const std::size_t savedViolations = result.violations.size();
        const std::string_view payloadView(
            reinterpret_cast<const char*>(hit.payload_ptr), hit.payload_len);
        std::vector<std::filesystem::path> knownFiles = verilogFiles;
        for (const auto& [_, openP] : preDisc.depEntries) knownFiles.push_back(openP);
        auto analyzed = analyzeRtlilJsonImpl(payloadView, options, result, knownFiles, true);
        if (!analyzed.executed ||
            (analyzed.modulesElaborated == 0 && analyzed.blackboxModules == 0 && hasSynthesizableVerilogModule)) {
            // Discard any intermediate findings added during failed cache branch!
            result.violations.resize(savedViolations);
            return std::nullopt;
        }
        analyzed.executablePath = report.executablePath;
        analyzed.resolvedDependencies = knownFiles;
        analyzed.cacheHit = true;
        analyzed.netlistSource = "l2_cache";
        analyzed.processSpawned = false;
        const double preAnalyzeMs = elapsedMs(tPrepStart, tBeforeAnalyze);
        const double l2OverheadMs = hit.lookup_ms + accumulatedLockWaitMs;
        analyzed.prepareMs = (preAnalyzeMs > l2OverheadMs) ? (preAnalyzeMs - l2OverheadMs) : 0.0;
        analyzed.processMs = 0.0;
        analyzed.readJsonMs = hit.read_ms;
        analyzed.cleanupMs = 0.0;
        analyzed.cacheTelemetry = cacheTel;
        analyzed.cacheTelemetry.outcome = "hit";
        analyzed.cacheTelemetry.reason = hit.reason ? std::string(hit.reason) : "verified_l2_hit";
        analyzed.cacheTelemetry.synthKeySha256 = synthKeySha;
        analyzed.cacheTelemetry.toolKeySha256 = toolKeySha;
        analyzed.cacheTelemetry.payloadSha256 = hit.payload_sha256 ? std::string(hit.payload_sha256) : "";
        analyzed.cacheTelemetry.dependencyCount = hit.dep_count;
        analyzed.cacheTelemetry.negativeProbeCount = hit.neg_probe_count;
        analyzed.cacheTelemetry.synthesisSpawns = 0;
        analyzed.cacheTelemetry.readBytes = hit.payload_len;
        analyzed.cacheTelemetry.lookupMs += hit.lookup_ms;
        analyzed.cacheTelemetry.depVerifyMs += hit.dep_verify_ms;
        analyzed.cacheTelemetry.hashMs += hit.hash_ms;
        analyzed.cacheTelemetry.readMs += hit.read_ms;
        analyzed.cacheTelemetry.lockWaitMs = accumulatedLockWaitMs;
        return analyzed;
    };

    if (l2Requested) {
        if (fpga_rust_cache_abi_version() != FPGA_RUST_CACHE_ABI_VERSION) {
            cacheTel.outcome = "bypassed";
            cacheTel.reason = "cache_abi_version_mismatch";
        } else if (fileStartsWithShebang(*exe)) {
            cacheTel.outcome = "bypassed";
            cacheTel.reason = "untrusted_script_wrapper";
        } else {
            std::string envReason;
            if (hasUntrustedToolRuntimeEnv(envReason)) {
                cacheTel.outcome = "bypassed";
                cacheTel.reason = envReason;
            } else {
                std::error_code cwdEc;
                const auto rawCwd = std::filesystem::current_path(cwdEc);
                realCwd = std::filesystem::weakly_canonical(rawCwd, cwdEc);
                std::error_code exeEc;
                const auto exeCanon = std::filesystem::canonical(*exe, exeEc);
                exeCanonicalStr = core::pathToUtf8(exeEc ? *exe : exeCanon);

                const auto tHashTool = Clock::now();
                const bool exeHashed = sha256FileRust(exeEc ? *exe : exeCanon, exeSha, exeSize);
                cacheTel.hashMs += elapsedMs(tHashTool, Clock::now());
                if (!exeHashed) {
                    cacheTel.outcome = "bypassed";
                    cacheTel.reason = "tool_binary_hash_failed";
                } else {
                    std::string envRaw = "env_v1|clean_loader_plugin_env";
#if defined(__APPLE__)
                    envRaw += "|os=macos";
#elif defined(_WIN32)
                    envRaw += "|os=windows";
#else
                    envRaw += "|os=linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
                    envRaw += "|arch=arm64";
#elif defined(__x86_64__) || defined(_M_X64)
                    envRaw += "|arch=x64";
#else
                    envRaw += "|arch=other";
#endif
                    sha256BytesRust(envRaw, envFp);
                    const std::string toolKeyInput =
                        "fpga_yosys_tool_v1\nexe=" + exeCanonicalStr +
                        "\nsha=" + exeSha + "\nenv=" + envFp + "\n";
                    sha256BytesRust(toolKeyInput, toolKeySha);
                    cacheTel.toolKeySha256 = toolKeySha;
                    cacheCfgJson = buildCacheCfgJson(options);

                    // 1. Check cached tool capability record (0 spawns on hit!)
                    const std::string toolReq =
                        "{\"tool_key_sha256\":\"" + toolKeySha +
                        "\",\"exe_sha256\":\"" + exeSha +
                        "\",\"exe_canonical_path\":\"" + jsonEscapeInline(exeCanonicalStr) +
                        "\",\"env_fingerprint\":\"" + envFp + "\"}";
                    const fpga::rust::CacheTextResultPtr toolRes(fpga_rust_cache_tool_lookup(
                        FPGA_RUST_CACHE_ABI_VERSION,
                        reinterpret_cast<const std::uint8_t*>(cacheCfgJson.data()), cacheCfgJson.size(),
                        reinterpret_cast<const std::uint8_t*>(toolReq.data()), toolReq.size()));
                    if (toolRes && toolRes->status == FPGA_CACHE_STATUS_OK && toolRes->json_text) {
                        toolCapCached = true;
                        toolVersionOut = extractJsonStringFieldSimple(toolRes->json_text, "version_output");
                    } else if (toolRes && toolRes->status == FPGA_CACHE_STATUS_UNAVAILABLE) {
                        cacheTel.outcome = "bypassed";
                        cacheTel.reason = toolRes->error ? std::string(toolRes->error) : "cache_dir_unavailable";
                    }

                    if (cacheTel.reason.empty()) {
                        // 2. Build unambiguous canonical synthesis key (excluding rule/report/waiver options!)
                        const auto tHashSrc = Clock::now();
                        std::ostringstream keyBuf;
                        auto appendField = [&](std::string_view k, std::string_view v) {
                            keyBuf << k << '=' << v.size() << ':' << v << '\n';
                        };
                        appendField("format", "fpga_yosys_synth_key_v3_m1rf");
                        appendField("template", "tcl_sv_defer_hierarchy_proc_optclean_json_v1");
                        appendField("tool_key", toolKeySha);
                        appendField("cwd_raw", core::pathToUtf8(rawCwd));
                        appendField("cwd_real", core::pathToUtf8(realCwd));
                        appendField("top", (options.topModule && !options.topModule->empty())
                                               ? ("explicit:" + *options.topModule)
                                               : "auto");
                        appendField("inc_count", std::to_string(options.includeDirectories.size()));
                        for (const auto& inc : options.includeDirectories) {
                            const auto absInc = inc.is_absolute() ? inc : (realCwd / inc);
                            std::error_code iec;
                            const auto cInc = std::filesystem::weakly_canonical(absInc, iec);
                            appendField("inc_raw", core::pathToGenericUtf8(inc));
                            appendField("inc_canon", core::pathToUtf8(cInc));
                        }
                        appendField("def_count", std::to_string(options.defines.size()));
                        for (const auto& def : options.defines) {
                            appendField("def", def);
                        }
                        appendField("src_count", std::to_string(verilogFiles.size()));
                        bool allPrimaryHashed = true;
                        for (const auto& s : sources) {
                            if (s.language() != core::HdlLanguage::Verilog &&
                                s.language() != core::HdlLanguage::SystemVerilog) continue;
                            std::error_code sec;
                            if (!std::filesystem::is_regular_file(s.path(), sec) || sec) continue;
                            std::string srcSha;
                            std::uint64_t srcSz = 0;
                            if (!sha256FileRust(s.path(), srcSha, srcSz)) {
                                allPrimaryHashed = false;
                                break;
                            }
                            const auto canonSrc = std::filesystem::weakly_canonical(s.path(), sec);
                            appendField("src_raw", core::pathToUtf8(s.path()));
                            appendField("src_arg", normalizeYosysInputPathArg(s.path()));
                            appendField("src_canon", core::pathToUtf8(canonSrc));
                            appendField("src_lang", s.language() == core::HdlLanguage::SystemVerilog ? "sv" : "v");
                            appendField("src_sha", srcSha);
                        }
                        cacheTel.hashMs += elapsedMs(tHashSrc, Clock::now());

                        if (!allPrimaryHashed || !sha256BytesRust(keyBuf.str(), synthKeySha)) {
                            cacheTel.outcome = "bypassed";
                            cacheTel.reason = "synth_key_hash_failed";
                        } else {
                            cacheTel.synthKeySha256 = synthKeySha;
                            l2Active = true;

                            // 3. Fast-path L2 lookup (if not --refresh-yosys-cache)
                            if (!options.refreshYosysCache) {
                                const fpga::rust::CacheLookupResultPtr fastHit(fpga_rust_cache_entry_lookup(
                                    FPGA_RUST_CACHE_ABI_VERSION,
                                    reinterpret_cast<const std::uint8_t*>(cacheCfgJson.data()), cacheCfgJson.size(),
                                    reinterpret_cast<const std::uint8_t*>(synthKeySha.data()), synthKeySha.size(),
                                    reinterpret_cast<const std::uint8_t*>(toolKeySha.data()), toolKeySha.size()));
                                if (fastHit) {
                                    if (fastHit->status == FPGA_CACHE_STATUS_OK &&
                                        fastHit->payload_ptr && fastHit->payload_len > 0) {
                                        if (auto hitRep = tryConsumeCachedPayload(*fastHit, 0.0)) {
                                            return *hitRep;
                                        }
                                        initialLookupStatus = "corrupt";
                                        cacheTel.lookupMs += fastHit->lookup_ms;
                                        cacheTel.depVerifyMs += fastHit->dep_verify_ms;
                                        cacheTel.hashMs += fastHit->hash_ms;
                                        cacheTel.readMs += fastHit->read_ms;
                                    } else {
                                        cacheTel.lookupMs += fastHit->lookup_ms;
                                        cacheTel.depVerifyMs += fastHit->dep_verify_ms;
                                        cacheTel.hashMs += fastHit->hash_ms;
                                        cacheTel.readMs += fastHit->read_ms;
                                        if (fastHit->status == FPGA_CACHE_STATUS_UNAVAILABLE) {
                                            l2Active = false;
                                            cacheTel.outcome = "bypassed";
                                            cacheTel.reason = fastHit->reason ? std::string(fastHit->reason) : "cache_unavailable";
                                        } else if (fastHit->status == FPGA_CACHE_STATUS_STALE) {
                                            initialLookupStatus = "stale";
                                            cacheTel.reason = fastHit->reason ? std::string(fastHit->reason) : "stale";
                                        } else if (fastHit->status == FPGA_CACHE_STATUS_CORRUPT ||
                                                   fastHit->status == FPGA_CACHE_STATUS_BUDGET_REJECTED) {
                                            initialLookupStatus = "corrupt";
                                            cacheTel.reason = fastHit->reason ? std::string(fastHit->reason) : "corrupt";
                                        } else {
                                            initialLookupStatus = "miss";
                                        }
                                    }
                                }
                            } else {
                                initialLookupStatus = "refresh";
                            }

                            // 4. Slow path: acquire per-key lock & re-check inside lock!
                            if (l2Active) {
                                std::int32_t lockSt = FPGA_CACHE_STATUS_UNAVAILABLE;
                                double lockWait = 0.0;
                                keyLock.reset(fpga_rust_cache_lock_acquire(
                                    FPGA_RUST_CACHE_ABI_VERSION,
                                    reinterpret_cast<const std::uint8_t*>(cacheCfgJson.data()), cacheCfgJson.size(),
                                    reinterpret_cast<const std::uint8_t*>(synthKeySha.data()), synthKeySha.size(),
                                    &lockSt, &lockWait));
                                cacheTel.lockWaitMs += lockWait;

                                if (lockSt == FPGA_CACHE_STATUS_LOCK_TIMEOUT) {
                                    l2Active = false;
                                    cacheTel.outcome = "bypassed";
                                    cacheTel.reason = "lock_timeout_fallback";
                                } else if (!keyLock || lockSt != FPGA_CACHE_STATUS_OK) {
                                    l2Active = false;
                                    cacheTel.outcome = "bypassed";
                                    cacheTel.reason = "lock_acquire_failed";
                                } else if (!options.refreshYosysCache) {
                                    // Re-check L2 inside lock in case a concurrent process just committed!
                                    const fpga::rust::CacheLookupResultPtr recheck(fpga_rust_cache_entry_lookup(
                                        FPGA_RUST_CACHE_ABI_VERSION,
                                        reinterpret_cast<const std::uint8_t*>(cacheCfgJson.data()), cacheCfgJson.size(),
                                        reinterpret_cast<const std::uint8_t*>(synthKeySha.data()), synthKeySha.size(),
                                        reinterpret_cast<const std::uint8_t*>(toolKeySha.data()), toolKeySha.size()));
                                    if (recheck && recheck->status == FPGA_CACHE_STATUS_OK &&
                                        recheck->payload_ptr && recheck->payload_len > 0) {
                                        if (auto hitRep = tryConsumeCachedPayload(*recheck, cacheTel.lockWaitMs)) {
                                            return *hitRep;
                                        }
                                    }
                                }
                            }

                            // 5. M1-R01: Macro- and conditional-aware pre-synthesis dependency discovery & snapshots
                            // (records exact CWD -> includer -> -I search order and ALL higher-priority negative probes;
                            //  unreconstructible macro includes conservatively bypass L2 rather than relying on path-only hints).
                            if (l2Active) {
                                const auto tPreDep = Clock::now();
                                preDisc = discoverPreSynthesisDependencies(
                                    verilogFiles, options.includeDirectories, options.defines, realCwd);
                                if (preDisc.uncertainDynamicDep || preDisc.sawNonLiteralReadmem) {
                                    l2Active = false;
                                    cacheTel.outcome = "bypassed";
                                    cacheTel.reason = preDisc.uncertainDynamicDep
                                        ? preDisc.uncertainReason
                                        : "dynamic_readmem_non_literal";
                                    keyLock.reset();
                                } else {
                                    bool snapOk = true;
                                    for (const auto& [rawStr, openP] : preDisc.depEntries) {
                                        const std::string openUtf8 = core::pathToUtf8(openP);
                                        const fpga::rust::CacheTextResultPtr snap(fpga_rust_cache_snapshot_dep(
                                            FPGA_RUST_CACHE_ABI_VERSION,
                                            reinterpret_cast<const std::uint8_t*>(rawStr.data()), rawStr.size(),
                                            reinterpret_cast<const std::uint8_t*>(openUtf8.data()), openUtf8.size()));
                                        if (!snap || snap->status != FPGA_CACHE_STATUS_OK || !snap->json_text) {
                                            snapOk = false;
                                            break;
                                        }
                                        const std::string depJson(snap->json_text);
                                        const std::string resPath = extractJsonStringFieldSimple(depJson, "resolved_path");
                                        if (!resPath.empty()) {
                                            preDepResolvedSet.insert(resPath);
                                            preDepResolvedSet.insert(canonicalDepCompareKey(core::pathFromUtf8(resPath)));
                                        }
                                        preDepResolvedSet.insert(canonicalDepCompareKey(openP));
                                        preDepJsonList.push_back(depJson);
                                    }
                                    cacheTel.depVerifyMs += elapsedMs(tPreDep, Clock::now());
                                    cacheTel.dependencyCount = preDepJsonList.size();
                                    cacheTel.negativeProbeCount = preDisc.negativeProbes.size();
                                    if (!snapOk) {
                                        l2Active = false;
                                        cacheTel.outcome = "bypassed";
                                        cacheTel.reason = "pre_dep_snapshot_failed";
                                        keyLock.reset();
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
#endif // FPGA_HAS_RUST_KERNEL

    // M0.5-04: Create an exclusive, unpredictable, owner-only (0700 / owner ACL) private working directory.
    PrivateYosysTempDir tempDir;
    std::string tempErr;
    if (!tempDir.create(tempErr)) {
        report.prepareMs = elapsedMs(tPrepStart, Clock::now());
        report.statusMessage = tempErr + "（已保留内置 C++20 静态结果）";
        report.cacheTelemetry = cacheTel;
        if (l2Requested) {
            report.cacheTelemetry.outcome = "synthesis_failed";
            report.cacheTelemetry.reason = "temp_dir_create_failed";
        }
        return report;
    }

    const auto tclScriptPath = tempDir.path() / "elaborate.tcl";
    const auto jsonPath = tempDir.path() / "design.json";
    const auto logPath = tempDir.path() / "yosys.log";
    const auto depsPath = tempDir.path() / "deps.d";

    // M0.5-01 / M0.5-02: Construct Tcl script with `yosys -import`, safe escaped Tcl list elements,
    // and `{*}$rv_common` expansion so spaces, Chinese chars, quotes, braces, brackets, $, ;, \
    // are passed literally without shell/Tcl evaluation or option splitting.
    {
        std::ostringstream tcl;
        tcl << "yosys -import\n";
        tcl << "set rv_common [list -sv -defer";
        for (const auto& inc : options.includeDirectories) {
            tcl << " " << tclEscapeWord("-I" + winYosysPathArg(inc));
        }
        for (const auto& def : options.defines) {
            tcl << " " << tclEscapeWord("-D" + def);
        }
        tcl << "]\n";
        for (const auto& vf : verilogFiles) {
            tcl << "read_verilog {*}$rv_common " << tclEscapeWord(normalizeYosysInputPathArg(vf)) << "\n";
        }
        if (options.topModule && !options.topModule->empty()) {
            tcl << "hierarchy -check -top " << tclEscapeWord(*options.topModule) << "\n";
        } else {
            tcl << "hierarchy -auto-top\n";
        }
        // Use explicit `yosys proc` so it never collides with Tcl's built-in `proc` command.
        tcl << "yosys proc\n"
            << "opt_clean\n"
            << "write_json " << tclEscapeWord(core::pathToGenericUtf8(jsonPath)) << "\n";

        std::string writeErr;
        if (!writePrivateFile0600(tclScriptPath, tcl.str(), writeErr)) {
            report.prepareMs = elapsedMs(tPrepStart, Clock::now());
            report.cleanupMs = tempDir.cleanup();
            report.statusMessage = writeErr + "（已保留内置 C++20 静态结果）";
            report.cacheTelemetry = cacheTel;
            if (l2Requested) {
                report.cacheTelemetry.outcome = "synthesis_failed";
                report.cacheTelemetry.reason = "script_write_failed";
            }
            return report;
        }
    }
    const auto tPrepEnd = Clock::now();
    const double prepareMs = elapsedMs(tPrepStart, tPrepEnd);

    int rc = -1;
    std::string execErr;
    bool timedOut = false;
    bool cancelled = false;
    // M3-B-R-F01: ALWAYS pass -E <deps.d> AFTER -c <script> on BOTH Rust ON and OFF
    // (preserving `$1=-q $2=-c $3=<script>` argv order for existing wrappers) so Yosys reports
    // the EXACT ground-truth runtime list of Verilog sources, headers, and $readmemh/$readmemb ROMs!
    bool usedDepE = true;
    std::vector<std::string> yosysArgs = {
        "-q", "-c", core::pathToUtf8(tclScriptPath), "-E", core::pathToUtf8(depsPath)};
    // M3-B Decision 1: Primary and fallback executions share ONE monotonic clock budget;
    // timeout or cancellation forbids retry!
    std::optional<Clock::time_point> sharedDeadline;
    if (options.yosysTimeoutMs > 0) {
        sharedDeadline = Clock::now() + std::chrono::milliseconds(options.yosysTimeoutMs);
    }
    const auto tProcStart = Clock::now();
    const bool launched = runProcessNoShell(
        *exe, yosysArgs, logPath, rc, execErr, sharedDeadline, options.cancelToken, &timedOut, &cancelled);
    double processMs = elapsedMs(tProcStart, Clock::now());
    if (launched) {
        cacheTel.synthesisSpawns += 1;
    }

    // Safe fallback if Yosys binary was built without Tcl (-c): ONLY allow verified plain-ASCII args;
    // NEVER retry after timeout or cancellation, and share the exact same monotonic deadline!
    [[maybe_unused]] bool fellBackNoTcl = false;
    if (!timedOut && !cancelled && launched && rc != 0 && logIndicatesNoTclSupport(logPath)) {
        fellBackNoTcl = true;
        bool allSafeNoTcl = isStrictlySafeNoTclToken(core::pathToGenericUtf8(jsonPath));
        for (const auto& inc : options.includeDirectories) {
            allSafeNoTcl = allSafeNoTcl && isStrictlySafeNoTclToken(core::pathToGenericUtf8(inc));
        }
        for (const auto& def : options.defines) {
            allSafeNoTcl = allSafeNoTcl && isStrictlySafeNoTclToken(def);
        }
        for (const auto& vf : verilogFiles) {
            allSafeNoTcl = allSafeNoTcl && isStrictlySafeNoTclToken(normalizeYosysInputPathArg(vf));
        }
        if (options.topModule && !options.topModule->empty()) {
            allSafeNoTcl = allSafeNoTcl && isStrictlySafeNoTclToken(*options.topModule);
        }
        if (!allSafeNoTcl) {
            report.prepareMs = prepareMs;
            report.processMs = processMs;
            report.processSpawned = launched;
            report.failureCode = "yosys_no_tcl_rejected";
            report.cleanupMs = tempDir.cleanup();
            report.statusMessage = "Yosys 未启用 Tcl 支持（-c 不可用），无法安全传递含特殊字符的参数（已保留内置 C++20 静态结果）";
            report.cacheTelemetry = cacheTel;
            if (l2Requested) {
                report.cacheTelemetry.outcome = "synthesis_failed";
                report.cacheTelemetry.reason = "no_tcl_special_chars_rejected";
            }
            return report;
        }
        const auto ysFallbackPath = tempDir.path() / "elaborate_fallback.ys";
        std::ostringstream ys;
        std::string flags = "-sv -defer";
        for (const auto& inc : options.includeDirectories) flags += " -I" + core::pathToGenericUtf8(inc);
        for (const auto& def : options.defines) flags += " -D" + def;
        for (const auto& vf : verilogFiles) ys << "read_verilog " << flags << " " << normalizeYosysInputPathArg(vf) << "\n";
        if (options.topModule && !options.topModule->empty()) ys << "hierarchy -check -top " << *options.topModule << "\n";
        else ys << "hierarchy -auto-top\n";
        ys << "proc\nopt_clean\nwrite_json " << core::pathToGenericUtf8(jsonPath) << "\n";
        std::string fbWriteErr;
        if (writePrivateFile0600(ysFallbackPath, ys.str(), fbWriteErr)) {
            const auto tFbStart = Clock::now();
            if (runProcessNoShell(*exe, {"-q", "-s", core::pathToUtf8(ysFallbackPath), "-E", core::pathToUtf8(depsPath)},
                                  logPath, rc, execErr, sharedDeadline, options.cancelToken, &timedOut, &cancelled)) {
                cacheTel.synthesisSpawns += 1;
            }
            processMs += elapsedMs(tFbStart, Clock::now());
            usedDepE = true;
        }
    }

    const auto tReadStart = Clock::now();
    std::string jsonText;
    std::error_code ec;
    if (!timedOut && !cancelled && launched && rc == 0 &&
        std::filesystem::is_regular_file(jsonPath, ec) && !ec &&
        !std::filesystem::is_symlink(jsonPath, ec)) {
        std::ifstream jf(jsonPath, std::ios::binary | std::ios::ate);
        if (jf) {
            const auto sz = jf.tellg();
            if (sz > 0) {
                jsonText.resize(static_cast<std::size_t>(sz));
                jf.seekg(0, std::ios::beg);
                jf.read(jsonText.data(), sz);
                if (!jf) jsonText.clear();
            }
        }
    }
    const double readJsonMs = elapsedMs(tReadStart, Clock::now());

    std::vector<std::filesystem::path> eDeps;
    bool depEParsed = false;
    if (!timedOut && !cancelled && usedDepE && launched && rc == 0 && !jsonText.empty()) {
        std::filesystem::path effCwdForDepE;
#if defined(FPGA_HAS_RUST_KERNEL)
        effCwdForDepE = realCwd;
#endif
        if (effCwdForDepE.empty()) {
            std::error_code cwdEc;
            effCwdForDepE = std::filesystem::current_path(cwdEc);
        }
        depEParsed = parseYosysMakefileDeps(depsPath, effCwdForDepE, tempDir.path(), eDeps);
    }

    std::string yosysErrDetail;
    if (cancelled || timedOut || !launched) {
        yosysErrDetail = execErr;
    } else if (rc != 0 || jsonText.empty()) {
        yosysErrDetail = extractFirstYosysError(logPath);
    }

    const double cleanupMs = tempDir.cleanup();

    if (cancelled || timedOut || !launched || rc != 0 || jsonText.empty()) {
        report.prepareMs = prepareMs;
        report.processMs = processMs;
        report.readJsonMs = readJsonMs;
        report.cleanupMs = cleanupMs;
        report.processSpawned = launched;
        report.netlistSource = "none";
        report.parseStatus = "not_run";
        report.analysisStatus = "not_run";
        report.timedOut = timedOut;
        report.cancelled = cancelled;
        if (cancelled) {
            report.failureCode = "yosys_cancelled";
            report.statusMessage = "Yosys 细化分析已被用户取消并终止进程树";
        } else if (timedOut) {
            report.failureCode = "yosys_timeout";
            report.statusMessage = "Yosys 细化分析超时（上限 " +
                std::to_string(options.yosysTimeoutMs) + " ms）并已终止进程树";
        } else if (!launched) {
            report.failureCode = "yosys_launch_failed";
            report.statusMessage = yosysErrDetail.empty()
                ? "Yosys 启动失败（已保留内置 C++20 引擎完整结果）"
                : ("Yosys 启动失败：" + yosysErrDetail);
        } else if (rc != 0) {
            report.failureCode = "yosys_nonzero_exit";
            report.statusMessage = yosysErrDetail.empty()
                ? ("Yosys 细化进程返回非零退出码 " + std::to_string(rc))
                : ("Yosys 细化失败：" + yosysErrDetail);
        } else {
            report.failureCode = "yosys_empty_json";
            report.statusMessage = "Yosys 返回退出码 0 但未生成非空 RTLIL JSON 网表";
        }
        report.cacheTelemetry = cacheTel;
        if (l2Requested) {
            report.cacheTelemetry.outcome = cancelled ? "cancelled" : "synthesis_failed";
            report.cacheTelemetry.reason = report.failureCode;
        }
        return report;
    }

    // M0.5-04 / M05-R04 / M1-03 / M3-B00 / M3-B-R01 / M3-B-R-F01: Validate-before-commit with strict physical
    // source attribution and collect ALL resolved dependencies (headers + ROM/init files + Yosys -E deps.d)
    // on BOTH Rust ON and Rust OFF!
    std::vector<std::filesystem::path> knownFiles = verilogFiles;
#if defined(FPGA_HAS_RUST_KERNEL)
    if (!preDisc.depEntries.empty()) {
        for (const auto& [_, openP] : preDisc.depEntries) knownFiles.push_back(openP);
    } else {
        std::error_code cwdEc;
        const auto curCwd = std::filesystem::current_path(cwdEc);
        const auto offDisc = discoverPreSynthesisDependencies(
            verilogFiles, options.includeDirectories, options.defines, curCwd);
        for (const auto& [_, openP] : offDisc.depEntries) knownFiles.push_back(openP);
    }
    for (const auto& ed : eDeps) knownFiles.push_back(ed);
#else
    {
        std::error_code cwdEc;
        const auto curCwd = std::filesystem::current_path(cwdEc);
        const auto offDisc = discoverPreSynthesisDependencies(
            verilogFiles, options.includeDirectories, options.defines, curCwd);
        for (const auto& [_, openP] : offDisc.depEntries) knownFiles.push_back(openP);
        for (const auto& ed : eDeps) knownFiles.push_back(ed);
    }
#endif
    auto analyzed = analyzeRtlilJsonImpl(jsonText, options, result, knownFiles, true);
    analyzed.executablePath = report.executablePath;
    analyzed.resolvedDependencies = knownFiles;
    analyzed.depFileEvidenceComplete = depEParsed;
    analyzed.prepareMs = prepareMs;
    analyzed.processMs = processMs;
    analyzed.readJsonMs = readJsonMs;
    analyzed.cleanupMs = cleanupMs;
    analyzed.processSpawned = launched;
    analyzed.netlistSource = "fresh_synthesis";
    if (analyzed.executed && analyzed.modulesElaborated == 0 && analyzed.blackboxModules == 0) {
        analyzed.executed = false;
        analyzed.cacheHit = false;
        if (hasSynthesizableVerilogModule) {
            analyzed.analysisStatus = "failed";
            analyzed.failureCode = "yosys_empty_netlist";
            analyzed.statusMessage = "RTLIL 网表异常：输入包含可综合模块，但细化网表 modules 为空（已保留内置 C++20 静态结果）";
        } else {
            analyzed.skipped = true;
            analyzed.analysisStatus = "skipped";
            analyzed.statusMessage = "当前 Verilog 输入无模块声明，跳过 RTLIL 网表增强";
        }
    }
    if (!analyzed.executed) {
        analyzed.cacheHit = false;
        if (analyzed.statusMessage.empty()) {
            analyzed.statusMessage = "RTLIL 网表解析或分析失败（已保留内置 C++20 引擎完整结果）";
        }
        analyzed.cacheTelemetry = cacheTel;
        if (l2Requested) {
            analyzed.cacheTelemetry.outcome = analyzed.skipped ? "bypassed" : "synthesis_failed";
            analyzed.cacheTelemetry.reason = analyzed.skipped ? "empty_verilog_skipped"
                : (analyzed.failureCode.empty() ? "netlist_validation_failed" : analyzed.failureCode);
        }
        return analyzed;
    }

#if defined(FPGA_HAS_RUST_KERNEL)
    if (l2Active) {
        if (analyzed.srcIdentityUnverified) {
            // M3-B00 & M3-B04: Never commit an entry whose source path attribution could not be verified!
            cacheTel.outcome = "bypassed";
            cacheTel.reason = "yosys_src_identity_unverified";
        } else if (!usedDepE || !depEParsed || fellBackNoTcl) {
            cacheTel.outcome = "bypassed";
            cacheTel.reason = "dep_e_unavailable";
        } else {
            // Check whether Yosys -E reported ANY late-discovered dependency not in pre-synthesis snapshot!
            std::vector<std::string> lateDeps;
            std::vector<std::string> allDiscoveredRaw;
            std::unordered_set<std::string> seenHint;
            for (const auto& [rawStr, _] : preDisc.depEntries) {
                if (seenHint.insert(rawStr).second) allDiscoveredRaw.push_back(rawStr);
            }
            for (const auto& ed : eDeps) {
                std::error_code edEc;
                const auto edCanon = std::filesystem::canonical(ed, edEc);
                const std::string edCanonStr = edEc ? core::pathToUtf8(ed) : core::pathToUtf8(edCanon);
                const std::string edCompareKey = canonicalDepCompareKey(ed);
                const std::string edRawStr = core::pathToUtf8(ed);
                if (seenHint.insert(edRawStr).second) allDiscoveredRaw.push_back(edRawStr);
                if (preDepResolvedSet.find(edCanonStr) == preDepResolvedSet.end() &&
                    preDepResolvedSet.find(edCompareKey) == preDepResolvedSet.end()) {
                    lateDeps.push_back(edRawStr);
                }
            }

            if (!lateDeps.empty()) {
                // M1-R01: Learning only the resolved file path from Yosys `-E` without reconstructing
                // the include search order & higher-priority negative probes is UNSAFE (can cause
                // stale hits when a higher-priority shadowing header appears). Conservatively bypass L2!
                cacheTel.outcome = "bypassed";
                cacheTel.reason = "unverified_late_dependency_bypass:" + lateDeps.front();
            } else {
                // M1-03: Post-synthesis verification of EVERY pre-dep snapshot + negative probe!
                const auto tPostVer = Clock::now();
                bool stable = true;
                std::string instabilityReason;
                for (std::size_t i = 0; i < preDisc.depEntries.size(); ++i) {
                    const auto& [rawStr, openP] = preDisc.depEntries[i];
                    const std::string openUtf8 = core::pathToUtf8(openP);
                    const fpga::rust::CacheTextResultPtr postSnap(fpga_rust_cache_snapshot_dep(
                        FPGA_RUST_CACHE_ABI_VERSION,
                        reinterpret_cast<const std::uint8_t*>(rawStr.data()), rawStr.size(),
                        reinterpret_cast<const std::uint8_t*>(openUtf8.data()), openUtf8.size()));
                    if (!postSnap || postSnap->status != FPGA_CACHE_STATUS_OK || !postSnap->json_text ||
                        std::string_view(postSnap->json_text) != preDepJsonList[i]) {
                        stable = false;
                        instabilityReason = "concurrent_dep_mutation_during_synthesis:" + rawStr;
                        break;
                    }
                }
                if (stable) {
                    for (const auto& negPathStr : preDisc.negativeProbes) {
                        std::error_code negEc;
                        const auto st = std::filesystem::symlink_status(core::pathFromUtf8(negPathStr), negEc);
                        const bool missingCleanly =
                            (st.type() == std::filesystem::file_type::not_found) &&
                            (!negEc || negEc == std::errc::no_such_file_or_directory);
                        if (!missingCleanly) {
                            stable = false;
                            instabilityReason = "negative_probe_appeared_during_synthesis:" + negPathStr;
                            break;
                        }
                    }
                }
                cacheTel.depVerifyMs += elapsedMs(tPostVer, Clock::now());

                if (!stable) {
                    cacheTel.outcome = "bypassed";
                    cacheTel.reason = instabilityReason;
                } else {
                    // Store verified tool capability record (extracting exact version from RTLIL JSON "creator" header
                    // without spawning a redundant extra `yosys -V` child process!).
                    if (!toolCapCached) {
                        const std::string_view hdrSlice(jsonText.data(), std::min<std::size_t>(jsonText.size(), 512));
                        const std::string creatorVer = extractJsonStringFieldSimple(hdrSlice, "creator");
                        if (!creatorVer.empty()) toolVersionOut = creatorVer;
                        std::ostringstream toolRec;
                        toolRec << "{\"format_version\":3"
                                << ",\"tool_key_sha256\":\"" << toolKeySha << "\""
                                << ",\"exe_canonical_path\":\"" << jsonEscapeInline(exeCanonicalStr) << "\""
                                << ",\"exe_sha256\":\"" << exeSha << "\""
                                << ",\"exe_size\":" << exeSize
                                << ",\"env_fingerprint\":\"" << envFp << "\""
                                << ",\"version_output\":\"" << jsonEscapeInline(toolVersionOut) << "\""
                                << ",\"has_tcl\":true,\"has_dep_e\":true,\"created_unix_ms\":0}";
                        const std::string tr = toolRec.str();
                        const fpga::rust::CacheTextResultPtr ts(fpga_rust_cache_tool_store(
                            FPGA_RUST_CACHE_ABI_VERSION,
                            reinterpret_cast<const std::uint8_t*>(cacheCfgJson.data()), cacheCfgJson.size(),
                            reinterpret_cast<const std::uint8_t*>(tr.data()), tr.size()));
                        (void)ts;
                    }

                    // Build EntryManifest JSON & commit atomically!
                    std::ostringstream manJs;
                    manJs << "{\"format_version\":3"
                          << ",\"synth_key_sha256\":\"" << synthKeySha << "\""
                          << ",\"tool_key_sha256\":\"" << toolKeySha << "\""
                          << ",\"payload_bytes\":" << jsonText.size()
                          << ",\"payload_sha256\":\"\""
                          << ",\"modules_elaborated\":" << analyzed.modulesElaborated
                          << ",\"blackbox_modules\":" << analyzed.blackboxModules
                          << ",\"has_synthesizable_module\":" << (hasSynthesizableVerilogModule ? "true" : "false")
                          << ",\"dependencies\":[";
                    for (std::size_t i = 0; i < preDepJsonList.size(); ++i) {
                        if (i) manJs << ',';
                        manJs << preDepJsonList[i];
                    }
                    manJs << "],\"negative_probes\":[";
                    for (std::size_t i = 0; i < preDisc.negativeProbes.size(); ++i) {
                        if (i) manJs << ',';
                        manJs << "{\"candidate_path\":\"" << jsonEscapeInline(preDisc.negativeProbes[i]) << "\"}";
                    }
                    manJs << "],\"created_unix_ms\":0,\"last_accessed_unix_ms\":0}";
                    const std::string manStr = manJs.str();

                    const fpga::rust::CacheCommitResultPtr cRes(fpga_rust_cache_entry_commit(
                        FPGA_RUST_CACHE_ABI_VERSION,
                        reinterpret_cast<const std::uint8_t*>(cacheCfgJson.data()), cacheCfgJson.size(),
                        reinterpret_cast<const std::uint8_t*>(manStr.data()), manStr.size(),
                        reinterpret_cast<const std::uint8_t*>(jsonText.data()), jsonText.size()));

                    if (cRes) {
                        cacheTel.writeMs += cRes->write_ms;
                        cacheTel.hashMs += cRes->hash_ms;
                        cacheTel.writtenBytes = cRes->written_bytes;
                        cacheTel.totalCacheBytes = cRes->total_cache_bytes;
                        cacheTel.evictedEntries = cRes->evicted_entries;
                        if (cRes->status == FPGA_CACHE_STATUS_OK) {
                            std::string pSha;
                            if (sha256BytesRust(jsonText, pSha)) cacheTel.payloadSha256 = pSha;
                            if (initialLookupStatus == "refresh") {
                                cacheTel.outcome = "refresh_committed";
                                cacheTel.reason = "refresh_resynthesized_committed";
                            } else if (initialLookupStatus == "stale") {
                                cacheTel.outcome = "stale_resynthesized_committed";
                                if (cacheTel.reason.empty()) cacheTel.reason = "stale_resynthesized_committed";
                            } else if (initialLookupStatus == "corrupt") {
                                cacheTel.outcome = "corrupt_fallback_committed";
                                if (cacheTel.reason.empty()) cacheTel.reason = "corrupt_fallback_committed";
                            } else {
                                cacheTel.outcome = "miss_committed";
                                cacheTel.reason = "cold_committed";
                            }
                        } else if (cRes->status == FPGA_CACHE_STATUS_BUDGET_REJECTED) {
                            cacheTel.outcome = "skipped_budget";
                            cacheTel.reason = cRes->reason ? std::string(cRes->reason) : "budget_exceeded";
                        } else {
                            cacheTel.outcome = "write_failed";
                            cacheTel.reason = cRes->reason ? std::string(cRes->reason) : "cache_write_failed";
                        }
                    } else {
                        cacheTel.outcome = "write_failed";
                        cacheTel.reason = "commit_ffi_null";
                    }
                }
            }
        }
    }
#endif // FPGA_HAS_RUST_KERNEL

    analyzed.cacheTelemetry = cacheTel;
    return analyzed;
}

std::optional<YosysPrecomputedL2Hit>
tryPrecomputeYosysL2Hit(std::span<const core::SourceFile> sources,
                        const AnalysisOptions& options,
                        bool hasVerilogModulesInStructure) {
#if !defined(FPGA_HAS_RUST_KERNEL)
    (void)sources;
    (void)options;
    (void)hasVerilogModulesInStructure;
    return std::nullopt;
#else
    using Clock = std::chrono::steady_clock;
    auto elapsedMs = [](Clock::time_point a, Clock::time_point b) -> double {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };
    const auto tPrepStart = Clock::now();
    const bool l2Requested =
        options.yosysCacheDir.has_value() && !options.disableYosysCache && !options.refreshYosysCache;
    if (!l2Requested || options.isCancelled()) return std::nullopt;

    const auto exe = findYosysExecutable(options.yosysPath);
    if (!exe || options.isCancelled()) return std::nullopt;

    std::vector<std::filesystem::path> verilogFiles;
    for (const auto& s : sources) {
        if (s.language() == core::HdlLanguage::Verilog ||
            s.language() == core::HdlLanguage::SystemVerilog) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(s.path(), ec)) {
                verilogFiles.push_back(s.path());
            }
        }
    }
    if (verilogFiles.empty()) return std::nullopt;

    for (const auto& inc : options.includeDirectories) {
        const std::string incStr = core::pathToGenericUtf8(inc);
        if (incStr.empty() || hasControlChars(incStr)) return std::nullopt;
    }
    for (const auto& def : options.defines) {
        std::string reason;
        if (!isValidMacroSpec(def, reason)) return std::nullopt;
    }
    if (options.topModule && !options.topModule->empty()) {
        std::string reason;
        if (!isValidTopModuleName(*options.topModule, reason)) return std::nullopt;
    }
    for (const auto& vf : verilogFiles) {
        if (hasControlChars(core::pathToGenericUtf8(vf))) return std::nullopt;
    }

    if (fpga_rust_cache_abi_version() != FPGA_RUST_CACHE_ABI_VERSION) return std::nullopt;
    if (fileStartsWithShebang(*exe)) return std::nullopt;
    std::string envReason;
    if (hasUntrustedToolRuntimeEnv(envReason)) return std::nullopt;

    YosysCacheTelemetry cacheTel;
    cacheTel.enabled = true;
    cacheTel.mode = "normal";
    cacheTel.outcome = "bypassed";

    std::error_code cwdEc;
    const auto rawCwd = std::filesystem::current_path(cwdEc);
    const auto realCwd = std::filesystem::weakly_canonical(rawCwd, cwdEc);
    std::error_code exeEc;
    const auto exeCanon = std::filesystem::canonical(*exe, exeEc);
    const std::string exeCanonicalStr = core::pathToUtf8(exeEc ? *exe : exeCanon);

    std::string exeSha;
    std::uint64_t exeSize = 0;
    const auto tHashTool = Clock::now();
    if (!sha256FileRust(exeEc ? *exe : exeCanon, exeSha, exeSize)) return std::nullopt;
    cacheTel.hashMs += elapsedMs(tHashTool, Clock::now());
    if (options.isCancelled()) return std::nullopt;

    std::string envRaw = "env_v1|clean_loader_plugin_env";
#if defined(__APPLE__)
    envRaw += "|os=macos";
#elif defined(_WIN32)
    envRaw += "|os=windows";
#else
    envRaw += "|os=linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    envRaw += "|arch=arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    envRaw += "|arch=x64";
#else
    envRaw += "|arch=other";
#endif
    std::string envFp;
    if (!sha256BytesRust(envRaw, envFp)) return std::nullopt;
    const std::string toolKeyInput =
        "fpga_yosys_tool_v1\nexe=" + exeCanonicalStr +
        "\nsha=" + exeSha + "\nenv=" + envFp + "\n";
    std::string toolKeySha;
    if (!sha256BytesRust(toolKeyInput, toolKeySha)) return std::nullopt;
    cacheTel.toolKeySha256 = toolKeySha;
    const std::string cacheCfgJson = buildCacheCfgJson(options);

    const std::string toolReq =
        "{\"tool_key_sha256\":\"" + toolKeySha +
        "\",\"exe_sha256\":\"" + exeSha +
        "\",\"exe_canonical_path\":\"" + jsonEscapeInline(exeCanonicalStr) +
        "\",\"env_fingerprint\":\"" + envFp + "\"}";
    const fpga::rust::CacheTextResultPtr toolRes(fpga_rust_cache_tool_lookup(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(cacheCfgJson.data()), cacheCfgJson.size(),
        reinterpret_cast<const std::uint8_t*>(toolReq.data()), toolReq.size()));
    if (toolRes && toolRes->status == FPGA_CACHE_STATUS_UNAVAILABLE) return std::nullopt;

    const auto tHashSrc = Clock::now();
    std::ostringstream keyBuf;
    auto appendField = [&](std::string_view k, std::string_view v) {
        keyBuf << k << '=' << v.size() << ':' << v << '\n';
    };
    appendField("format", "fpga_yosys_synth_key_v3_m1rf");
    appendField("template", "tcl_sv_defer_hierarchy_proc_optclean_json_v1");
    appendField("tool_key", toolKeySha);
    appendField("cwd_raw", core::pathToUtf8(rawCwd));
    appendField("cwd_real", core::pathToUtf8(realCwd));
    appendField("top", (options.topModule && !options.topModule->empty())
                           ? ("explicit:" + *options.topModule)
                           : "auto");
    appendField("inc_count", std::to_string(options.includeDirectories.size()));
    for (const auto& inc : options.includeDirectories) {
        const auto absInc = inc.is_absolute() ? inc : (realCwd / inc);
        std::error_code iec;
        const auto cInc = std::filesystem::weakly_canonical(absInc, iec);
        appendField("inc_raw", core::pathToGenericUtf8(inc));
        appendField("inc_canon", core::pathToUtf8(cInc));
    }
    appendField("def_count", std::to_string(options.defines.size()));
    for (const auto& def : options.defines) {
        appendField("def", def);
    }
    appendField("src_count", std::to_string(verilogFiles.size()));
    for (const auto& s : sources) {
        if (s.language() != core::HdlLanguage::Verilog &&
            s.language() != core::HdlLanguage::SystemVerilog) continue;
        std::error_code sec;
        if (!std::filesystem::is_regular_file(s.path(), sec) || sec) continue;
        std::string srcSha;
        std::uint64_t srcSz = 0;
        if (!sha256FileRust(s.path(), srcSha, srcSz)) return std::nullopt;
        const auto canonSrc = std::filesystem::weakly_canonical(s.path(), sec);
        appendField("src_raw", core::pathToUtf8(s.path()));
        appendField("src_arg", normalizeYosysInputPathArg(s.path()));
        appendField("src_canon", core::pathToUtf8(canonSrc));
        appendField("src_lang", s.language() == core::HdlLanguage::SystemVerilog ? "sv" : "v");
        appendField("src_sha", srcSha);
    }
    cacheTel.hashMs += elapsedMs(tHashSrc, Clock::now());
    if (options.isCancelled()) return std::nullopt;

    std::string synthKeySha;
    if (!sha256BytesRust(keyBuf.str(), synthKeySha)) return std::nullopt;
    cacheTel.synthKeySha256 = synthKeySha;

    const fpga::rust::CacheLookupResultPtr fastHit(fpga_rust_cache_entry_lookup(
        FPGA_RUST_CACHE_ABI_VERSION,
        reinterpret_cast<const std::uint8_t*>(cacheCfgJson.data()), cacheCfgJson.size(),
        reinterpret_cast<const std::uint8_t*>(synthKeySha.data()), synthKeySha.size(),
        reinterpret_cast<const std::uint8_t*>(toolKeySha.data()), toolKeySha.size()));
    if (!fastHit || fastHit->status != FPGA_CACHE_STATUS_OK ||
        !fastHit->payload_ptr || fastHit->payload_len == 0) {
        return std::nullopt;
    }
    if (options.isCancelled()) return std::nullopt;

    const auto tBeforeAnalyze = Clock::now();
    fpga::rust::YosysResultPtr raw(fpga_rust_analyze_yosys_rtlil_json(
        fastHit->payload_ptr, fastHit->payload_len));
    if (!raw || raw->executed == 0) return std::nullopt;
    auto rawShared = std::make_shared<fpga::rust::YosysResultPtr>(std::move(raw));
    const auto& rawRef = **rawShared;

    const bool hasSynthesizableVerilogModule = hasVerilogModulesInStructure ||
        std::any_of(sources.begin(), sources.end(), [](const core::SourceFile& s) {
            if (s.language() != core::HdlLanguage::Verilog &&
                s.language() != core::HdlLanguage::SystemVerilog) return false;
            const auto units = parser::parseDesignUnits(s);
            return std::any_of(units.begin(), units.end(), [](const parser::DesignUnitInfo& u) {
                return u.kind == parser::DesignUnitKind::VerilogModule;
            });
        });
    if (rawRef.modules_elaborated == 0 && rawRef.blackbox_modules == 0 &&
        hasSynthesizableVerilogModule) {
        return std::nullopt;
    }

    YosysPrecomputedL2Hit out;
    out.report.available = true;
    out.report.executed = true;
    out.report.cacheHit = true;
    out.report.executablePath = core::pathToUtf8(*exe);
    out.report.modulesElaborated = rawRef.modules_elaborated;
    out.report.blackboxModules = rawRef.blackbox_modules;
    out.report.parseJsonMs = rawRef.parse_json_ms;
    out.report.netlistMs = rawRef.netlist_ms;
    out.report.jsonBytes = fastHit->payload_len;
    out.report.netlistSource = "l2_cache";
    out.report.processSpawned = false;
    out.report.parseStatus = "ok";
    out.report.analysisStatus = "ok";
    const double preAnalyzeMs = elapsedMs(tPrepStart, tBeforeAnalyze);
    const double l2OverheadMs = fastHit->lookup_ms;
    out.report.prepareMs = (preAnalyzeMs > l2OverheadMs) ? (preAnalyzeMs - l2OverheadMs) : 0.0;
    out.report.processMs = 0.0;
    out.report.readJsonMs = fastHit->read_ms;
    out.report.cleanupMs = 0.0;
    out.report.resolvedDependencies = verilogFiles;
    out.report.cacheTelemetry = cacheTel;
    out.report.cacheTelemetry.outcome = "hit";
    out.report.cacheTelemetry.reason = fastHit->reason ? std::string(fastHit->reason) : "verified_l2_hit";
    out.report.cacheTelemetry.synthKeySha256 = synthKeySha;
    out.report.cacheTelemetry.toolKeySha256 = toolKeySha;
    out.report.cacheTelemetry.payloadSha256 = fastHit->payload_sha256 ? std::string(fastHit->payload_sha256) : "";
    out.report.cacheTelemetry.dependencyCount = fastHit->dep_count;
    out.report.cacheTelemetry.negativeProbeCount = fastHit->neg_probe_count;
    out.report.cacheTelemetry.synthesisSpawns = 0;
    out.report.cacheTelemetry.readBytes = fastHit->payload_len;
    out.report.cacheTelemetry.lookupMs += fastHit->lookup_ms;
    out.report.cacheTelemetry.depVerifyMs += fastHit->dep_verify_ms;
    out.report.cacheTelemetry.hashMs += fastHit->hash_ms;
    out.report.cacheTelemetry.readMs += fastHit->read_ms;
    out.report.cacheTelemetry.lockWaitMs = 0.0;
    out.knownFiles = std::move(verilogFiles);
    out.opaqueRawFindings = std::move(rawShared);
    out.precomputeElapsedMs = elapsedMs(tPrepStart, Clock::now());
    return out;
#endif
}

YosysBackendReport
finalizeYosysPrecomputedL2Hit(YosysPrecomputedL2Hit precomputed,
                              const AnalysisOptions& options,
                              AnalysisResult& result) {
    YosysBackendReport report = std::move(precomputed.report);
#if defined(FPGA_HAS_RUST_KERNEL)
    const auto rawHolder = std::static_pointer_cast<fpga::rust::YosysResultPtr>(precomputed.opaqueRawFindings);
    if (!rawHolder || !(*rawHolder)) {
        report.executed = false;
        report.analysisStatus = "failed";
        return report;
    }
    const auto& raw = *rawHolder;
    std::size_t added = 0;
    NetlistViolationDedupIndex dedupIndex(result, options, precomputed.knownFiles, true);
    if (raw->findings && raw->findings_len > 0) {
        for (std::size_t i = 0; i < raw->findings_len; ++i) {
            const auto& f = raw->findings[i];
            ParsedSrcLoc loc;
            if (f.file && f.file[0] != '\0') loc.file = core::pathFromUtf8(f.file);
            loc.line = static_cast<std::size_t>(f.line > 0 ? f.line : 1);
            loc.column = static_cast<std::size_t>(f.column > 0 ? f.column : 1);
            const Severity sev = (f.severity == 0) ? Severity::Warning : Severity::Error;
            if (addNetlistViolation(
                    result, options,
                    f.gjb_clause_id ? f.gjb_clause_id : "",
                    f.generic_rule_id ? f.generic_rule_id : "",
                    sev,
                    f.message ? f.message : "",
                    f.description ? f.description : "",
                    f.recommendation ? f.recommendation : "",
                    loc,
                    f.module_name ? f.module_name : "",
                    f.signal_name ? f.signal_name : "",
                    &dedupIndex)) {
                ++added;
            }
        }
    }
    report.netlistFindingsAdded = added;
    if (dedupIndex.hasUnverifiedSrc()) {
        report.srcIdentityUnverified = true;
        report.unverifiedSrcPaths = dedupIndex.unverifiedSrcPaths();
        report.analysisStatus = "partial";
        report.failureCode = "yosys_src_identity_unverified";
        report.statusMessage = "RTLIL 细化校验完成，但存在 " +
            std::to_string(report.unverifiedSrcPaths.size()) +
            " 个无法验证物理归属的源文件路径（已保留诊断并标记为部分完成）";
    } else {
        report.statusMessage = "RTLIL 综合细化校验完成：细化模块 " +
            std::to_string(report.modulesElaborated) + " 个，黑盒 " +
            std::to_string(report.blackboxModules) + " 个，补充检出 " +
            std::to_string(added) + " 项网表级问题";
    }
#else
    (void)options;
    (void)result;
#endif
    return report;
}

VerilogDependencyDiscovery discoverVerilogDependencies(
    const std::vector<std::filesystem::path>& verilogFiles,
    const std::vector<std::filesystem::path>& includeDirs,
    const std::vector<std::string>& defines,
    const std::filesystem::path& cwd,
    std::size_t maxParamEnvStates,
    bool alsoDiscoverSourceDirResources) {
    VerilogDependencyDiscovery out;
    if (verilogFiles.empty()) return out;
    std::filesystem::path effCwd = cwd;
    if (effCwd.empty()) {
        std::error_code ec;
        effCwd = std::filesystem::current_path(ec);
    }
    const auto disc = discoverPreSynthesisDependencies(
        verilogFiles, includeDirs, defines, effCwd, maxParamEnvStates, alsoDiscoverSourceDirResources);
    out.incomplete = disc.uncertainDynamicDep;
    out.incompleteReason = disc.uncertainReason;
    out.sawReadmem = disc.sawReadmem;
    out.paramEnvStats = disc.paramEnvStats;
    out.dependencies.reserve(disc.depEntries.size());
    for (const auto& [_, openP] : disc.depEntries) {
        out.dependencies.push_back(openP);
    }
    return out;
}

} // namespace fpga::analysis
