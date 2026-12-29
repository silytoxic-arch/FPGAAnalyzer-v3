#include "analysis/waiver_store.h"

#include "analysis/standard_profiles.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace fpga::analysis {
namespace {

std::string lowerAscii(std::string_view s) {
    std::string out;
    out.resize(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        out[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    }
    return out;
}

std::string escapeJson(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (const unsigned char c : s) {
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
                char buf[7];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    return out;
}

// Minimal, strict RFC-8259 JSON object-array parser for waiver files.
class JsonReader {
public:
    explicit JsonReader(std::string_view text) : s_(text) {}

    void skipWs() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    bool consume(char ch) {
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == ch) { ++pos_; return true; }
        return false;
    }

    bool peek(char ch) {
        skipWs();
        return pos_ < s_.size() && s_[pos_] == ch;
    }

    std::optional<std::string> readString() {
        skipWs();
        if (pos_ >= s_.size() || s_[pos_] != '"') return std::nullopt;
        ++pos_;
        std::string out;
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return out;
            if (c == '\\') {
                if (pos_ >= s_.size()) return std::nullopt;
                const char esc = s_[pos_++];
                switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return std::nullopt;
    }

    std::optional<std::size_t> readUint() {
        skipWs();
        std::size_t start = pos_;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ == start) return std::nullopt;
        try {
            return static_cast<std::size_t>(std::stoull(std::string(s_.substr(start, pos_ - start))));
        } catch (...) {
            return std::nullopt;
        }
    }

    bool skipValue() {
        skipWs();
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '"') return readString().has_value();
        if (c == '{') {
            ++pos_;
            if (consume('}')) return true;
            for (;;) {
                if (!readString() || !consume(':') || !skipValue()) return false;
                if (consume('}')) return true;
                if (!consume(',')) return false;
            }
        }
        if (c == '[') {
            ++pos_;
            if (consume(']')) return true;
            for (;;) {
                if (!skipValue()) return false;
                if (consume(']')) return true;
                if (!consume(',')) return false;
            }
        }
        // number / true / false / null
        const std::size_t start = pos_;
        while (pos_ < s_.size() && s_[pos_] != ',' && s_[pos_] != '}' &&
               s_[pos_] != ']' && !std::isspace(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
        }
        return pos_ > start;
    }

    bool consumeNull() {
        skipWs();
        if (s_.substr(pos_, 4) == "null") { pos_ += 4; return true; }
        return false;
    }

private:
    std::string_view s_;
    std::size_t pos_{0};
};

} // namespace

// M3-B09: Segment-aware glob matching (`*` matches non-slash, `**` matches across slashes, `?` matches 1 non-slash).
bool globMatchPath(std::string_view pat, std::string_view text) {
    auto charEq = [](char a, char b) noexcept {
#ifdef _WIN32
        return std::tolower(static_cast<unsigned char>(a)) ==
               std::tolower(static_cast<unsigned char>(b));
#else
        return a == b;
#endif
    };
    std::size_t pi = 0, ti = 0;
    std::size_t starPat = std::string_view::npos;
    std::size_t starText = 0;
    bool starCrossSlash = false;
    while (ti < text.size()) {
        if (pi + 1 < pat.size() && pat[pi] == '*' && pat[pi + 1] == '*') {
            while (pi < pat.size() && pat[pi] == '*') ++pi;
            if (pi < pat.size() && pat[pi] == '/') ++pi;
            starPat = pi;
            starText = ti;
            starCrossSlash = true;
            if (globMatchPath(pat.substr(pi), text.substr(ti))) return true;
            continue;
        }
        if (pi < pat.size() && pat[pi] == '*') {
            starPat = ++pi;
            starText = ti;
            starCrossSlash = false;
            continue;
        }
        if (pi < pat.size() && ((pat[pi] == '?' && text[ti] != '/') || charEq(pat[pi], text[ti]))) {
            ++pi;
            ++ti;
            continue;
        }
        if (starPat != std::string_view::npos) {
            if (!starCrossSlash && text[starText] == '/') return false;
            ++starText;
            ti = starText;
            pi = starPat;
            continue;
        }
        return false;
    }
    while (pi < pat.size() && pat[pi] == '*') ++pi;
    return pi == pat.size();
}

std::string normalizeWaiverPath(std::string_view raw) {
    std::string s(raw);
    std::replace(s.begin(), s.end(), '\\', '/');
    while (s.starts_with("./")) s.erase(0, 2);
    return s;
}

bool pathsEqualPlatform(std::string_view a, std::string_view b) {
#ifdef _WIN32
    return lowerAscii(a) == lowerAscii(b);
#else
    return a == b;
#endif
}

bool waiverMatchesViolation(const StructuredWaiver& waiver,
                            const Violation& violation,
                            const std::filesystem::path& projectRoot) {
    // 1. Rule match (supports canonical clause ID, public R-X-X/A-X-X ID, or "*")
    if (waiver.ruleId != "*") {
        const auto wRule = lowerAscii(waiver.ruleId);
        const auto vRule = lowerAscii(violation.ruleId);
        const auto vPublic = lowerAscii(standardRuleDisplayId(violation.ruleId));
        if (wRule != vRule && wRule != vPublic) return false;
    }
    // 2. M3-B09 File pattern match:
    //    - "*" or empty: matches all files
    //    - explicit glob (`*` or `?`): segment-aware glob match against project-relative & full path
    //    - exact path (NO wildcards): MUST NOT expand to another same-basename file!
    if (!waiver.filePattern.empty() && waiver.filePattern != "*") {
        const std::string wNorm = normalizeWaiverPath(waiver.filePattern);
        const std::string vFull = normalizeWaiverPath(core::pathToGenericUtf8(violation.file));
        std::string vRel = vFull;
        if (!projectRoot.empty()) {
            std::error_code ec;
            auto vAbs = std::filesystem::absolute(violation.file, ec);
            if (ec) vAbs = violation.file;
            auto rAbs = std::filesystem::absolute(projectRoot, ec);
            if (ec) rAbs = projectRoot;
            const auto rel = vAbs.lexically_normal().lexically_relative(rAbs.lexically_normal());
            if (!rel.empty() && *rel.begin() != "..") {
                vRel = normalizeWaiverPath(core::pathToGenericUtf8(rel));
            }
        }
        const bool isGlob = (wNorm.find('*') != std::string::npos || wNorm.find('?') != std::string::npos);
        if (isGlob) {
            if (!globMatchPath(wNorm, vRel) && !globMatchPath(wNorm, vFull)) {
                return false;
            }
        } else {
            const auto wPath = core::pathFromUtf8(wNorm);
            bool matched = pathsEqualPlatform(wNorm, vRel) || pathsEqualPlatform(wNorm, vFull);
            if (!matched && wPath.is_absolute()) {
                matched = core::pathsResolveToSameTarget(wPath, violation.file);
            } else if (!matched && !projectRoot.empty()) {
                matched = core::pathsResolveToSameTarget(projectRoot / wPath, violation.file);
            }
            if (!matched) return false;
        }
    }
    // 3. Optional signal match
    if (waiver.signal && !waiver.signal->empty()) {
        if (!violation.signal || lowerAscii(*violation.signal) != lowerAscii(*waiver.signal)) {
            return false;
        }
    }
    // 4. Optional exact line match
    if (waiver.line && *waiver.line != 0 && violation.line != *waiver.line) {
        return false;
    }
    return true;
}

WaiverLoadResult parseWaiverJson(std::string_view jsonText) {
    WaiverLoadResult result;
    JsonReader reader(jsonText);

    auto readWaiverObject = [&]() -> std::optional<StructuredWaiver> {
        if (!reader.consume('{')) return std::nullopt;
        StructuredWaiver w;
        if (reader.consume('}')) return w;
        for (;;) {
            auto key = reader.readString();
            if (!key || !reader.consume(':')) return std::nullopt;
            if (*key == "id") {
                if (auto v = reader.readString()) w.id = std::move(*v);
                else if (!reader.consumeNull()) return std::nullopt;
            } else if (*key == "ruleId") {
                if (auto v = reader.readString()) w.ruleId = std::move(*v);
                else return std::nullopt;
            } else if (*key == "filePattern" || *key == "file") {
                if (auto v = reader.readString()) w.filePattern = std::move(*v);
                else if (!reader.consumeNull()) return std::nullopt;
            } else if (*key == "signal") {
                if (reader.consumeNull()) w.signal.reset();
                else if (auto v = reader.readString()) { if (!v->empty()) w.signal = std::move(*v); }
                else return std::nullopt;
            } else if (*key == "line") {
                if (reader.consumeNull()) w.line.reset();
                else if (auto v = reader.readUint()) { if (*v > 0) w.line = *v; }
                else return std::nullopt;
            } else if (*key == "reason") {
                if (auto v = reader.readString()) w.reason = std::move(*v);
                else if (!reader.consumeNull()) return std::nullopt;
            } else if (*key == "author") {
                if (auto v = reader.readString()) w.author = std::move(*v);
                else if (!reader.consumeNull()) return std::nullopt;
            } else if (*key == "approver") {
                if (auto v = reader.readString()) w.approver = std::move(*v);
                else if (!reader.consumeNull()) return std::nullopt;
            } else if (*key == "createdAt") {
                if (auto v = reader.readString()) w.createdAt = std::move(*v);
                else if (!reader.consumeNull()) return std::nullopt;
            } else {
                if (!reader.skipValue()) return std::nullopt;
            }
            if (reader.consume('}')) return w;
            if (!reader.consume(',')) return std::nullopt;
        }
    };

    auto readWaiverArray = [&]() -> bool {
        if (!reader.consume('[')) return false;
        if (reader.consume(']')) return true;
        for (;;) {
            auto w = readWaiverObject();
            if (!w) return false;
            if (!w->ruleId.empty()) result.waivers.push_back(std::move(*w));
            if (reader.consume(']')) return true;
            if (!reader.consume(',')) return false;
        }
    };

    if (reader.peek('[')) {
        if (!readWaiverArray()) {
            result.errors.push_back("豁免文件 JSON 数组格式错误。");
        }
        return result;
    }

    if (!reader.consume('{')) {
        result.errors.push_back("豁免文件根节点必须为 JSON 对象或数组。");
        return result;
    }
    if (reader.consume('}')) return result;
    for (;;) {
        auto key = reader.readString();
        if (!key || !reader.consume(':')) {
            result.errors.push_back("豁免文件 JSON 语法错误。");
            return result;
        }
        if (*key == "waivers") {
            if (!readWaiverArray()) {
                result.errors.push_back("豁免文件 waivers 数组解析失败。");
                return result;
            }
        } else {
            if (!reader.skipValue()) {
                result.errors.push_back("豁免文件包含无效字段值。");
                return result;
            }
        }
        if (reader.consume('}')) break;
        if (!reader.consume(',')) {
            result.errors.push_back("豁免文件 JSON 缺少逗号分隔符。");
            return result;
        }
    }
    return result;
}

WaiverLoadResult loadWaiverFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        WaiverLoadResult r;
        r.errors.push_back("无法打开豁免文件：" + core::pathToUtf8(path));
        return r;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    return parseWaiverJson(buf.str());
}

std::string serializeWaiversJson(const std::vector<StructuredWaiver>& waivers) {
    std::ostringstream out;
    out << "{\n  \"schemaVersion\": 1,\n  \"waivers\": [\n";
    for (std::size_t i = 0; i < waivers.size(); ++i) {
        const auto& w = waivers[i];
        out << "    {\n";
        out << "      \"id\": \"" << escapeJson(w.id.empty() ? ("W-" + std::to_string(i + 1)) : w.id) << "\",\n";
        out << "      \"ruleId\": \"" << escapeJson(w.ruleId) << "\",\n";
        out << "      \"filePattern\": \"" << escapeJson(w.filePattern) << "\",\n";
        if (w.signal && !w.signal->empty())
            out << "      \"signal\": \"" << escapeJson(*w.signal) << "\",\n";
        else
            out << "      \"signal\": null,\n";
        if (w.line && *w.line > 0)
            out << "      \"line\": " << *w.line << ",\n";
        else
            out << "      \"line\": null,\n";
        out << "      \"reason\": \"" << escapeJson(w.reason) << "\",\n";
        out << "      \"author\": \"" << escapeJson(w.author) << "\",\n";
        out << "      \"approver\": \"" << escapeJson(w.approver) << "\",\n";
        out << "      \"createdAt\": \"" << escapeJson(w.createdAt) << "\"\n";
        out << "    }" << (i + 1 < waivers.size() ? "," : "") << "\n";
    }
    out << "  ]\n}\n";
    return out.str();
}

bool saveWaiverFile(const std::filesystem::path& path,
                    const std::vector<StructuredWaiver>& waivers,
                    std::string* errorOut) {
    std::string err;
    if (!core::atomicWriteFile(path, serializeWaiversJson(waivers), err)) {
        if (errorOut) *errorOut = err;
        return false;
    }
    return true;
}

std::vector<WaivedViolation> applyStructuredWaivers(
    std::vector<Violation>& violations,
    const std::vector<StructuredWaiver>& waivers,
    const std::filesystem::path& projectRoot) {
    std::vector<WaivedViolation> waived;
    if (waivers.empty() || violations.empty()) return waived;
    std::vector<Violation> remaining;
    remaining.reserve(violations.size());
    for (auto& v : violations) {
        const auto matched = std::ranges::find_if(waivers, [&](const StructuredWaiver& w) {
            return waiverMatchesViolation(w, v, projectRoot);
        });
        if (matched != waivers.end()) {
            waived.push_back({std::move(v), *matched});
        } else {
            remaining.push_back(std::move(v));
        }
    }
    violations = std::move(remaining);
    return waived;
}

} // namespace fpga::analysis
