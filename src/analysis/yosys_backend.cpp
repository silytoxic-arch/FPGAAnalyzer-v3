#include "analysis/yosys_backend.h"

#include "analysis/rule_catalog.h"
#include "analysis/standard_profiles.h"
#include "core/platform_path.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <unistd.h>
#else
#include <unistd.h>
#endif

namespace fpga::analysis {
namespace {

#if !defined(FPGA_HAS_RUST_KERNEL)
// ============================================================================
// Lightweight Zero-Dependency Recursive-Descent JSON Parser (for RTLIL JSON)
// ============================================================================

struct JsonValue {
    using Object = std::map<std::string, JsonValue>;
    using Array = std::vector<JsonValue>;
    std::variant<std::nullptr_t, bool, std::int64_t, double, std::string, Array, Object> data;

    [[nodiscard]] bool isObject() const noexcept { return std::holds_alternative<Object>(data); }
    [[nodiscard]] bool isArray() const noexcept { return std::holds_alternative<Array>(data); }
    [[nodiscard]] bool isString() const noexcept { return std::holds_alternative<std::string>(data); }
    [[nodiscard]] bool isInt() const noexcept { return std::holds_alternative<std::int64_t>(data); }
    [[nodiscard]] const Object* asObject() const noexcept { return std::get_if<Object>(&data); }
    [[nodiscard]] const Array* asArray() const noexcept { return std::get_if<Array>(&data); }
    [[nodiscard]] const std::string* asString() const noexcept { return std::get_if<std::string>(&data); }
    [[nodiscard]] std::optional<std::int64_t> asInt() const noexcept {
        if (const auto* i = std::get_if<std::int64_t>(&data)) return *i;
        if (const auto* d = std::get_if<double>(&data)) return static_cast<std::int64_t>(*d);
        return std::nullopt;
    }
    [[nodiscard]] const JsonValue* field(std::string_view key) const {
        const auto* obj = asObject();
        if (!obj) return nullptr;
        const auto it = obj->find(std::string(key));
        return it == obj->end() ? nullptr : &it->second;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view input) : in_(input) {}

    [[nodiscard]] std::optional<JsonValue> parse() {
        skipWs();
        auto val = parseValue();
        if (!val) return std::nullopt;
        skipWs();
        return val;
    }

private:
    void skipWs() noexcept {
        while (pos_ < in_.size() && std::isspace(static_cast<unsigned char>(in_[pos_]))) ++pos_;
    }

    [[nodiscard]] bool consume(char c) noexcept {
        skipWs();
        if (pos_ < in_.size() && in_[pos_] == c) { ++pos_; return true; }
        return false;
    }

    [[nodiscard]] std::optional<std::string> parseString() {
        skipWs();
        if (pos_ >= in_.size() || in_[pos_] != '"') return std::nullopt;
        ++pos_;
        std::string out;
        while (pos_ < in_.size()) {
            const char c = in_[pos_++];
            if (c == '"') return out;
            if (c == '\\') {
                if (pos_ >= in_.size()) return std::nullopt;
                const char esc = in_[pos_++];
                switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    if (pos_ + 4 > in_.size()) return std::nullopt;
                    pos_ += 4;
                    out.push_back('?');
                    break;
                default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<JsonValue> parseNumber() {
        skipWs();
        const std::size_t start = pos_;
        if (pos_ < in_.size() && in_[pos_] == '-') ++pos_;
        while (pos_ < in_.size() && std::isdigit(static_cast<unsigned char>(in_[pos_]))) ++pos_;
        bool isFloat = false;
        if (pos_ < in_.size() && in_[pos_] == '.') {
            isFloat = true;
            ++pos_;
            while (pos_ < in_.size() && std::isdigit(static_cast<unsigned char>(in_[pos_]))) ++pos_;
        }
        if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
            isFloat = true;
            ++pos_;
            if (pos_ < in_.size() && (in_[pos_] == '+' || in_[pos_] == '-')) ++pos_;
            while (pos_ < in_.size() && std::isdigit(static_cast<unsigned char>(in_[pos_]))) ++pos_;
        }
        if (pos_ == start) return std::nullopt;
        const auto slice = in_.substr(start, pos_ - start);
        if (!isFloat) {
            std::int64_t val = 0;
            const auto [ptr, ec] = std::from_chars(slice.data(), slice.data() + slice.size(), val);
            if (ec == std::errc{} && ptr == slice.data() + slice.size()) {
                return JsonValue{val};
            }
        }
        try {
            return JsonValue{std::stod(std::string(slice))};
        } catch (...) {
            return std::nullopt;
        }
    }

    [[nodiscard]] std::optional<JsonValue> parseValue() {
        skipWs();
        if (pos_ >= in_.size()) return std::nullopt;
        const char c = in_[pos_];
        if (c == '"') {
            auto s = parseString();
            if (!s) return std::nullopt;
            return JsonValue{std::move(*s)};
        }
        if (c == '{') {
            ++pos_;
            JsonValue::Object obj;
            skipWs();
            if (consume('}')) return JsonValue{std::move(obj)};
            for (;;) {
                auto key = parseString();
                if (!key || !consume(':')) return std::nullopt;
                auto val = parseValue();
                if (!val) return std::nullopt;
                obj.emplace(std::move(*key), std::move(*val));
                skipWs();
                if (consume('}')) return JsonValue{std::move(obj)};
                if (!consume(',')) return std::nullopt;
            }
        }
        if (c == '[') {
            ++pos_;
            JsonValue::Array arr;
            skipWs();
            if (consume(']')) return JsonValue{std::move(arr)};
            for (;;) {
                auto val = parseValue();
                if (!val) return std::nullopt;
                arr.push_back(std::move(*val));
                skipWs();
                if (consume(']')) return JsonValue{std::move(arr)};
                if (!consume(',')) return std::nullopt;
            }
        }
        if (c == 't' && in_.substr(pos_, 4) == "true") { pos_ += 4; return JsonValue{true}; }
        if (c == 'f' && in_.substr(pos_, 5) == "false") { pos_ += 5; return JsonValue{false}; }
        if (c == 'n' && in_.substr(pos_, 4) == "null") { pos_ += 4; return JsonValue{nullptr}; }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parseNumber();
        return std::nullopt;
    }

    std::string_view in_;
    std::size_t pos_{0};
};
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

bool hasDuplicateViolation(const AnalysisResult& result, std::string_view ruleId,
                           const std::filesystem::path& file, std::size_t line) {
    const auto fname = file.filename();
    for (const auto& v : result.violations) {
        if (v.ruleId == ruleId && v.line == line &&
            (v.file == file || (!fname.empty() && v.file.filename() == fname))) {
            return true;
        }
    }
    return false;
}

bool addNetlistViolation(AnalysisResult& result, const AnalysisOptions& options,
                         std::string_view gjbClauseId, std::string_view genericRuleId,
                         Severity fallbackSeverity, const std::string& message,
                         const std::string& description, const std::string& recommendation,
                         const ParsedSrcLoc& loc, const std::string& moduleName,
                         const std::string& signalName = {}) {
    const bool useGjb10157 = (options.standardId == "GJB10157-2021");
    const std::string ruleId = useGjb10157 ? std::string(gjbClauseId) : std::string(genericRuleId);
    if (ruleId.empty() || isDisabledRule(options, ruleId)) return false;
    if (hasDuplicateViolation(result, ruleId, loc.file, loc.line)) return false;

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

std::string shellQuote(const std::string& s) {
#ifdef _WIN32
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
#else
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out.push_back('\'');
    return out;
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
        if (hint && !hint->empty() && isExecutableFile(*hint)) return *hint;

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

YosysBackendReport analyzeRtlilJson(std::string_view rtlilJson,
                                    const AnalysisOptions& options,
                                    AnalysisResult& result) {
    YosysBackendReport report;
    report.available = true;
    report.jsonBytes = rtlilJson.size();

#if defined(FPGA_HAS_RUST_KERNEL)
    const fpga::rust::YosysResultPtr raw(fpga_rust_analyze_yosys_rtlil_json(
        reinterpret_cast<const std::uint8_t*>(rtlilJson.data()), rtlilJson.size()));
    if (!raw) {
        report.statusMessage = "RTLIL JSON 解析失败";
        return report;
    }
    report.parseJsonMs = raw->parse_json_ms;
    report.netlistMs = raw->netlist_ms;
    if (raw->executed == 0) {
        report.statusMessage = (raw->error && raw->error[0] != '\0')
            ? std::string(raw->error)
            : "RTLIL JSON 解析失败";
        return report;
    }
    report.executed = true;
    report.modulesElaborated = raw->modules_elaborated;
    report.blackboxModules = raw->blackbox_modules;

    std::size_t added = 0;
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
                    f.signal_name ? f.signal_name : "")) {
                ++added;
            }
        }
    }
    report.netlistFindingsAdded = added;
    report.statusMessage = "RTLIL 综合细化校验完成：细化模块 " +
        std::to_string(report.modulesElaborated) + " 个，黑盒 " +
        std::to_string(report.blackboxModules) + " 个，补充检出 " +
        std::to_string(added) + " 项网表级问题";
    return report;
#else
    using Clock = std::chrono::steady_clock;
    auto elapsedMs = [](Clock::time_point a, Clock::time_point b) -> double {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };

    const auto tParseStart = Clock::now();
    JsonParser parser(rtlilJson);
    const auto rootOpt = parser.parse();
    const auto tParseEnd = Clock::now();
    report.parseJsonMs = elapsedMs(tParseStart, tParseEnd);
    if (!rootOpt || !rootOpt->isObject()) {
        report.statusMessage = "RTLIL JSON 解析失败";
        return report;
    }
    const auto* modulesVal = rootOpt->field("modules");
    const auto* modulesObj = modulesVal ? modulesVal->asObject() : nullptr;
    if (!modulesObj) {
        report.statusMessage = "RTLIL JSON 缺少 modules 节点";
        return report;
    }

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
        "$sdff", "$sdffe", "$sdffce", "$dlatch", "$adlatch", "$dlatchsr",
        "$mem", "$mem_v2", "$memrd", "$memrd_v2", "$memwr", "$memwr_v2"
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

    std::size_t added = 0;

    for (const auto& [modName, modVal] : *modulesObj) {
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

        // Map integer net bit -> human-readable signal name
        std::unordered_map<std::int64_t, std::string> bitToSignalName;
        if (const auto* netnames = modVal.field("netnames"); netnames && netnames->asObject()) {
            for (const auto& [nname, nval] : *netnames->asObject()) {
                if (nname.starts_with('$')) continue;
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

        for (const auto& [cellName, cellVal] : *cellsObj) {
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
                        cellLoc, modName, sigName)) {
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
                            cellLoc, modName)) {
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
                                cellLoc, modName)) {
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
                                        cellLoc, modName)) {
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
                                cellLoc, modName)) {
                            ++added;
                        }
                    }
                }
            }

            // 5. Collect output drivers & combinational dependency edges (for internal $ primitives)
            if (cellType.starts_with('$') && connsObj) {
                std::vector<std::int64_t> inBits;
                std::vector<std::int64_t> outBits;
                for (const auto& [pname, bitsVal] : *connsObj) {
                    if (!bitsVal.asArray()) continue;
                    bool isOut = (pname == "Y" || pname == "Q");
                    if (portDirsObj) {
                        if (const auto dIt = portDirsObj->find(pname);
                            dIt != portDirsObj->end() && dIt->second.asString()) {
                            isOut = (*dIt->second.asString() == "output");
                        }
                    }
                    for (const auto& b : *bitsVal.asArray()) {
                        const auto id = b.asInt();
                        if (!id) continue;
                        if (isOut) outBits.push_back(*id);
                        else inBits.push_back(*id);
                    }
                }
                if (cellType != "$tribuf") {
                    for (const auto ob : outBits) {
                        bitDrivers[ob].push_back({cellName, cellType, cellLoc});
                        bitLoc.try_emplace(ob, cellLoc);
                    }
                }
                if (!kSeqBoundaryCells.contains(cellType) && !outBits.empty() && !inBits.empty()) {
                    if (outBits.size() == 1) {
                        auto& deps = combAdj[outBits[0]];
                        deps.insert(deps.end(), inBits.begin(), inBits.end());
                    } else {
                        const std::int64_t cellNode = nextVirtualCellNode--;
                        for (const auto ob : outBits) {
                            combAdj[ob].push_back(cellNode);
                        }
                        combAdj[cellNode] = std::move(inBits);
                    }
                }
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
                    firstSyncLoc.line > 1 ? firstSyncLoc : firstAsyncLoc, modName)) {
                ++added;
            }
        }

        // Emit multi-driver net findings
        std::unordered_set<std::string> reportedMultiSigs;
        for (const auto& [bitId, drivers] : bitDrivers) {
            if (drivers.size() < 2) continue;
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
                    drivers.front().loc, modName, sig)) {
                ++added;
            }
        }

        // Detect true combinational loops (3-color DFS on combAdj)
        std::unordered_map<std::int64_t, int> color; // 0=unvisited, 1=visiting, 2=done
        bool loopReported = false;
        std::function<void(std::int64_t)> dfs = [&](std::int64_t node) {
            if (loopReported) return;
            color[node] = 1;
            if (const auto it = combAdj.find(node); it != combAdj.end()) {
                for (const auto nxt : it->second) {
                    if (loopReported) return;
                    const int c = color[nxt];
                    if (c == 1) {
                        loopReported = true;
                        const std::int64_t reportBit = (nxt >= 0) ? nxt : node;
                        const auto nameIt = bitToSignalName.find(reportBit);
                        const std::string sig = (nameIt != bitToSignalName.end())
                            ? nameIt->second : ("net#" + std::to_string(reportBit));
                        const auto locIt = bitLoc.find(reportBit);
                        const ParsedSrcLoc loc = (locIt != bitLoc.end()) ? locIt->second : modLoc;
                        if (addNetlistViolation(result, options, "GJB10157.7.2.2", "RTL-COMBINATIONAL-LOOP",
                                Severity::Error,
                                "细化网表检出纯组合逻辑环路（经过信号 " + sig + "）",
                                "组合逻辑输出直接或间接反馈到自身输入端且未经过寄存器打拍，会导致振荡与时序无法收敛。",
                                "在反馈路径中插入同步寄存器打拍以打断组合环路。",
                                loc, modName, sig)) {
                            ++added;
                        }
                        return;
                    }
                    if (c == 0) dfs(nxt);
                }
            }
            color[node] = 2;
        };
        for (const auto& [node, _] : combAdj) {
            if (loopReported) break;
            if (color[node] == 0) dfs(node);
        }
    }

    report.netlistFindingsAdded = added;
    report.netlistMs = elapsedMs(tNetlistStart, Clock::now());
    report.statusMessage = "RTLIL 综合细化校验完成：细化模块 " +
        std::to_string(report.modulesElaborated) + " 个，黑盒 " +
        std::to_string(report.blackboxModules) + " 个，补充检出 " +
        std::to_string(added) + " 项网表级问题";
    return report;
#endif
}

YosysBackendReport runYosysNetlistEnhancement(std::span<const core::SourceFile> sources,
                                              const AnalysisOptions& options,
                                              AnalysisResult& result) {
    using Clock = std::chrono::steady_clock;
    auto elapsedMs = [](Clock::time_point a, Clock::time_point b) -> double {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };
    const auto tPrepStart = Clock::now();
    YosysBackendReport report;
    const auto exe = findYosysExecutable(options.yosysPath);
    if (!exe) {
        report.statusMessage = "未检测到本机 Yosys / yowasp-yosys，已自动使用纯 C++20 内置静态引擎完成分析";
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
        report.statusMessage = "当前工程无 Verilog/SystemVerilog 源文件，跳过 RTLIL 网表增强";
        return report;
    }

    // Content-addressed in-memory cache for elaborated Yosys RTLIL JSON (keyed on
    // executable identity, compile flags, top module, every Verilog source content,
    // and every resolved include file content) so rule-config tweaks or re-runs skip
    // spawning external Yosys while any source/header edit invalidates immediately.
    constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
    constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
    auto hashStr = [&](std::uint64_t& h, std::string_view sv) {
        for (const unsigned char c : sv) {
            h ^= c;
            h *= kFnvPrime;
        }
        h ^= 0xffU;
        h *= kFnvPrime;
    };
    auto hashNum = [&](std::uint64_t& h, std::uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            h ^= (v >> (i * 8)) & 0xffU;
            h *= kFnvPrime;
        }
    };
    std::error_code ec;
    std::uint64_t yosysKey = kFnvOffset;
    bool cacheKeyValid = true;
    hashStr(yosysKey, report.executablePath);
    if (const auto exeSize = std::filesystem::file_size(*exe, ec); !ec) {
        hashNum(yosysKey, static_cast<std::uint64_t>(exeSize));
    } else {
        ec.clear();
    }
    if (const auto exeMtime = std::filesystem::last_write_time(*exe, ec); !ec) {
        hashNum(yosysKey, static_cast<std::uint64_t>(exeMtime.time_since_epoch().count()));
    } else {
        ec.clear();
    }
    hashStr(yosysKey, options.topModule.value_or(""));
    hashNum(yosysKey, static_cast<std::uint64_t>(options.defines.size()));
    for (const auto& def : options.defines) hashStr(yosysKey, def);
    hashNum(yosysKey, static_cast<std::uint64_t>(options.includeDirectories.size()));
    for (const auto& inc : options.includeDirectories) hashStr(yosysKey, core::pathToGenericUtf8(inc));
    for (const auto& s : sources) {
        if (s.language() != core::HdlLanguage::Verilog &&
            s.language() != core::HdlLanguage::SystemVerilog) continue;
        if (!std::filesystem::is_regular_file(s.path(), ec)) {
            ec.clear();
            continue;
        }
        hashStr(yosysKey, core::pathToGenericUtf8(s.path().lexically_normal()));
        hashNum(yosysKey, static_cast<std::uint64_t>(s.content().size()));
        hashStr(yosysKey, s.content());
    }
    hashNum(yosysKey, static_cast<std::uint64_t>(result.resolvedIncludes.size()));
    for (const auto& incPath : result.resolvedIncludes) {
        hashStr(yosysKey, core::pathToGenericUtf8(incPath.lexically_normal()));
        std::ifstream inf(incPath, std::ios::binary);
        if (!inf) {
            cacheKeyValid = false;
            break;
        }
        char buf[8192];
        while (inf) {
            inf.read(buf, sizeof(buf));
            const auto got = inf.gcount();
            if (got > 0) hashStr(yosysKey, std::string_view(buf, static_cast<std::size_t>(got)));
        }
    }

    struct YosysJsonCache {
        std::mutex mu;
        std::unordered_map<std::uint64_t, std::shared_ptr<const std::string>> entries;
    };
    static YosysJsonCache sYosysCache;

    if (cacheKeyValid) {
        std::shared_ptr<const std::string> cachedJson;
        {
            std::lock_guard lock(sYosysCache.mu);
            if (const auto it = sYosysCache.entries.find(yosysKey); it != sYosysCache.entries.end()) {
                cachedJson = it->second;
            }
        }
        if (cachedJson && !cachedJson->empty()) {
            const double prepareMs = elapsedMs(tPrepStart, Clock::now());
            auto analyzed = analyzeRtlilJson(*cachedJson, options, result);
            analyzed.executablePath = report.executablePath;
            analyzed.prepareMs = prepareMs;
            analyzed.cacheHit = true;
            return analyzed;
        }
    }

    const auto tempRoot = std::filesystem::temp_directory_path(ec) /
        ("fpga_analyzer_rtlil_" + std::to_string(std::hash<std::string>{}(core::pathToGenericUtf8(verilogFiles.front()))));
    std::filesystem::create_directories(tempRoot, ec);
    const auto scriptPath = tempRoot / "elaborate.ys";
    const auto jsonPath = tempRoot / "design.json";
    const auto logPath = tempRoot / "yosys.log";

    auto yosysQuote = [](const std::string& s) {
        std::string out = "\"";
        for (char c : s) {
            if (c == '"' || c == '\\') out.push_back('\\');
            out.push_back(c);
        }
        out.push_back('"');
        return out;
    };

    {
        std::ofstream ys(scriptPath, std::ios::binary);
        if (!ys) {
            report.statusMessage = "无法创建临时细化脚本";
            return report;
        }
        std::string flags = "-sv -defer";
        for (const auto& inc : options.includeDirectories) {
            flags += " -I" + yosysQuote(core::pathToGenericUtf8(inc));
        }
        for (const auto& def : options.defines) {
            flags += " -D" + yosysQuote(def);
        }
        for (const auto& vf : verilogFiles) {
            ys << "read_verilog " << flags << " " << yosysQuote(core::pathToGenericUtf8(vf)) << "\n";
        }
        if (options.topModule && !options.topModule->empty()) {
            ys << "hierarchy -check -top " << *options.topModule << "\n";
        } else {
            ys << "hierarchy -auto-top\n";
        }
        ys << "proc\n"
           << "opt_clean\n"
           << "write_json " << yosysQuote(core::pathToGenericUtf8(jsonPath)) << "\n";
    }
    const auto tPrepEnd = Clock::now();
    const double prepareMs = elapsedMs(tPrepStart, tPrepEnd);

    const std::string cmd = shellQuote(core::pathToUtf8(*exe)) + " -q -s " +
        shellQuote(core::pathToUtf8(scriptPath)) + " > " + shellQuote(core::pathToUtf8(logPath)) + " 2>&1";
    const auto tProcStart = Clock::now();
#ifdef _WIN32
    const int rc = _wsystem(core::utf8ToWide("\"" + cmd + "\"").c_str());
#else
    const int rc = std::system(cmd.c_str());
#endif
    const auto tProcEnd = Clock::now();
    const double processMs = elapsedMs(tProcStart, tProcEnd);

    const auto tReadStart = Clock::now();
    std::string jsonText;
    if (rc == 0 && std::filesystem::is_regular_file(jsonPath, ec)) {
        std::ifstream jf(jsonPath, std::ios::binary | std::ios::ate);
        if (jf) {
            const auto sz = jf.tellg();
            if (sz > 0) {
                jsonText.resize(static_cast<std::size_t>(sz));
                jf.seekg(0, std::ios::beg);
                jf.read(jsonText.data(), sz);
            }
        }
    }
    const auto tReadEnd = Clock::now();
    const double readJsonMs = elapsedMs(tReadStart, tReadEnd);

    const auto tCleanStart = Clock::now();
    std::filesystem::remove_all(tempRoot, ec);
    const auto tCleanEnd = Clock::now();
    const double cleanupMs = elapsedMs(tCleanStart, tCleanEnd);

    if (jsonText.empty()) {
        report.prepareMs = prepareMs;
        report.processMs = processMs;
        report.readJsonMs = readJsonMs;
        report.cleanupMs = cleanupMs;
        report.statusMessage = "Yosys 细化未生成 RTLIL 网表（已保留内置 C++20 引擎完整结果）";
        return report;
    }
    if (cacheKeyValid) {
        auto payload = std::make_shared<std::string>(jsonText);
        std::lock_guard lock(sYosysCache.mu);
        if (sYosysCache.entries.size() >= 16) sYosysCache.entries.clear();
        sYosysCache.entries[yosysKey] = std::move(payload);
    }
    auto analyzed = analyzeRtlilJson(jsonText, options, result);
    analyzed.executablePath = report.executablePath;
    analyzed.prepareMs = prepareMs;
    analyzed.processMs = processMs;
    analyzed.readJsonMs = readJsonMs;
    analyzed.cleanupMs = cleanupMs;
    return analyzed;
}

} // namespace fpga::analysis
