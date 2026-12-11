#include "analysis/ruleset_io.h"

#include "analysis/standard_profiles.h"
#include "core/platform_path.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace fpga::analysis {
namespace {

std::string trim(std::string_view s) {
    std::size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    std::size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

std::string lowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string unquote(std::string_view s) {
    auto t = trim(s);
    if (t.size() >= 2 && ((t.front() == '"' && t.back() == '"') ||
                          (t.front() == '\'' && t.back() == '\''))) {
        return t.substr(1, t.size() - 2);
    }
    return t;
}

std::optional<Severity> parseSeverityToken(std::string_view raw) {
    const auto k = lowerAscii(unquote(raw));
    if (k == "critical") return Severity::Critical;
    if (k == "error") return Severity::Error;
    if (k == "warning") return Severity::Warning;
    if (k == "suggestion") return Severity::Suggestion;
    if (k == "info") return Severity::Info;
    return std::nullopt;
}

std::string severityTitleCase(Severity s) {
    switch (s) {
    case Severity::Critical: return "Critical";
    case Severity::Error: return "Error";
    case Severity::Warning: return "Warning";
    case Severity::Suggestion: return "Suggestion";
    case Severity::Info: return "Info";
    }
    return "Warning";
}

std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else out.push_back(c);
    }
    return out;
}

std::optional<std::string> resolveCanonicalClauseId(std::string_view token,
                                                    std::string_view standardHint) {
    if (findStandardRule(token)) return std::string(token);
    if (const auto fromXml = xmlTagToClauseId(token)) {
        if (findStandardRule(*fromXml)) return *fromXml;
    }
    if (!standardHint.empty()) {
        if (const auto det = findStandardRuleDetail(standardHint, token)) {
            return std::string(det->clauseId);
        }
    }
    if (const auto det = findStandardRuleDetail(token)) {
        return std::string(det->clauseId);
    }
    return std::nullopt;
}

bool parseXmlRuleset(std::string_view content, RulesetProfile& out) {
    // Parse <TAG><Enabled>true|false</Enabled><Severity>Error|Warning|Suggestion</Severity></TAG>
    bool foundAny = false;
    std::size_t pos = 0;
    while (pos < content.size()) {
        const auto lt = content.find('<', pos);
        if (lt == std::string_view::npos) break;
        const auto gt = content.find('>', lt + 1);
        if (gt == std::string_view::npos) break;
        const auto tagBody = trim(content.substr(lt + 1, gt - lt - 1));
        pos = gt + 1;
        if (tagBody.empty() || tagBody.front() == '/' || tagBody.front() == '?' ||
            tagBody.front() == '!' || tagBody.back() == '/') {
            continue;
        }
        const auto spacePos = tagBody.find_first_of(" \t\r\n");
        const auto tagName = spacePos == std::string::npos ? tagBody : tagBody.substr(0, spacePos);
        const auto clauseOpt = xmlTagToClauseId(tagName);
        if (!clauseOpt) continue;
        const auto ruleDef = findStandardRule(*clauseOpt);
        if (!ruleDef) continue;

        const std::string closeTag = "</" + tagName + ">";
        const auto closePos = content.find(closeTag, pos);
        if (closePos == std::string_view::npos) continue;
        const auto inner = content.substr(pos, closePos - pos);
        pos = closePos + closeTag.size();

        auto extractChild = [&](std::string_view childName) -> std::optional<std::string> {
            const std::string open = "<" + std::string(childName) + ">";
            const std::string close = "</" + std::string(childName) + ">";
            const auto o = inner.find(open);
            if (o == std::string_view::npos) return std::nullopt;
            const auto c = inner.find(close, o + open.size());
            if (c == std::string_view::npos) return std::nullopt;
            return trim(inner.substr(o + open.size(), c - (o + open.size())));
        };

        RulesetEntry entry;
        entry.enabled = true;
        entry.severity = ruleDef->severity;
        if (const auto en = extractChild("Enabled")) {
            entry.enabled = (lowerAscii(*en) == "true" || *en == "1");
        }
        if (const auto sev = extractChild("Severity")) {
            if (const auto parsed = parseSeverityToken(*sev)) entry.severity = *parsed;
        }
        out.rules[*clauseOpt] = entry;
        foundAny = true;
    }
    return foundAny;
}

bool parseTomlRuleset(std::string_view content, RulesetProfile& out) {
    std::istringstream iss{std::string(content)};
    std::string line;
    std::string currentRule;
    bool foundAny = false;
    while (std::getline(iss, line)) {
        if (const auto hash = line.find('#'); hash != std::string::npos) {
            line.erase(hash);
        }
        const auto t = trim(line);
        if (t.empty()) continue;
        if (t.front() == '[' && t.back() == ']') {
            const auto sec = trim(t.substr(1, t.size() - 2));
            if (sec.starts_with("rules.")) {
                const auto rawKey = unquote(sec.substr(6));
                if (const auto resolved = resolveCanonicalClauseId(rawKey, out.standardId)) {
                    currentRule = *resolved;
                    if (!out.rules.contains(currentRule)) {
                        const auto def = findStandardRule(currentRule);
                        out.rules[currentRule] = {true, def ? def->severity : Severity::Warning};
                    }
                    foundAny = true;
                } else {
                    currentRule.clear();
                }
            } else {
                currentRule.clear();
            }
            continue;
        }
        const auto eq = t.find('=');
        if (eq == std::string::npos) continue;
        const auto key = lowerAscii(trim(t.substr(0, eq)));
        const auto val = trim(t.substr(eq + 1));
        if (currentRule.empty()) {
            if (key == "name") out.name = unquote(val);
            else if (key == "standard") out.standardId = unquote(val);
            else if (key == "mandatory_only") out.mandatoryOnly = (lowerAscii(unquote(val)) == "true");
        } else {
            auto& entry = out.rules[currentRule];
            if (key == "enabled") entry.enabled = (lowerAscii(unquote(val)) == "true");
            else if (key == "severity") {
                if (const auto s = parseSeverityToken(val)) entry.severity = *s;
            }
        }
    }
    return foundAny || !out.standardId.empty();
}

bool parseJsonRuleset(std::string_view content, RulesetProfile& out) {
#if defined(FPGA_HAS_RUST_KERNEL)
    const fpga::rust::RulesetResultPtr raw(fpga_rust_parse_ruleset_json(
        reinterpret_cast<const std::uint8_t*>(content.data()), content.size()));
    if (!raw || raw->status != 0) {
        return false;
    }
    if (raw->name && raw->name[0] != '\0') out.name = raw->name;
    if (raw->standard_id && raw->standard_id[0] != '\0') out.standardId = raw->standard_id;
    if (raw->mandatory_only != 0) out.mandatoryOnly = true;

    bool foundAny = false;
    if (raw->rules && raw->rules_len > 0) {
        for (std::size_t i = 0; i < raw->rules_len; ++i) {
            const auto& item = raw->rules[i];
            if (!item.raw_key) continue;
            if (const auto resolved = resolveCanonicalClauseId(item.raw_key, out.standardId)) {
                const auto def = findStandardRule(*resolved);
                RulesetEntry entry{true, def ? def->severity : Severity::Warning};
                if (item.has_enabled != 0) {
                    entry.enabled = (item.enabled != 0);
                }
                if (item.severity && item.severity[0] != '\0') {
                    if (const auto parsed = parseSeverityToken(item.severity)) {
                        entry.severity = *parsed;
                    }
                }
                out.rules[*resolved] = entry;
                foundAny = true;
            }
        }
    }
    return foundAny || !out.standardId.empty();
#else
    // Lightweight key/object scanner matching our JSON export schema
    auto extractStringField = [&](std::string_view block, std::string_view key) -> std::optional<std::string> {
        const std::string pat = "\"" + std::string(key) + "\"";
        const auto k = block.find(pat);
        if (k == std::string_view::npos) return std::nullopt;
        const auto col = block.find(':', k + pat.size());
        if (col == std::string_view::npos) return std::nullopt;
        const auto q1 = block.find('"', col + 1);
        if (q1 == std::string_view::npos) return std::nullopt;
        const auto q2 = block.find('"', q1 + 1);
        if (q2 == std::string_view::npos) return std::nullopt;
        return std::string(block.substr(q1 + 1, q2 - q1 - 1));
    };

    if (const auto nm = extractStringField(content, "name")) out.name = *nm;
    if (const auto st = extractStringField(content, "standard")) out.standardId = *st;
    if (content.find("\"mandatoryOnly\": true") != std::string_view::npos ||
        content.find("\"mandatoryOnly\":true") != std::string_view::npos) {
        out.mandatoryOnly = true;
    }

    const auto rulesPos = content.find("\"rules\"");
    if (rulesPos == std::string_view::npos) return !out.standardId.empty();
    const auto braceOpen = content.find('{', rulesPos);
    if (braceOpen == std::string_view::npos) return false;

    bool foundAny = false;
    std::size_t pos = braceOpen + 1;
    while (pos < content.size()) {
        const auto q1 = content.find('"', pos);
        if (q1 == std::string_view::npos) break;
        const auto q2 = content.find('"', q1 + 1);
        if (q2 == std::string_view::npos) break;
        const auto rawKey = content.substr(q1 + 1, q2 - q1 - 1);
        const auto objStart = content.find('{', q2 + 1);
        if (objStart == std::string_view::npos) break;
        const auto objEnd = content.find('}', objStart + 1);
        if (objEnd == std::string_view::npos) break;
        const auto objBlock = content.substr(objStart + 1, objEnd - objStart - 1);
        pos = objEnd + 1;

        if (const auto resolved = resolveCanonicalClauseId(rawKey, out.standardId)) {
            const auto def = findStandardRule(*resolved);
            RulesetEntry entry{true, def ? def->severity : Severity::Warning};
            if (objBlock.find("\"enabled\": false") != std::string_view::npos ||
                objBlock.find("\"enabled\":false") != std::string_view::npos) {
                entry.enabled = false;
            }
            if (const auto sev = extractStringField(objBlock, "severity")) {
                if (const auto parsed = parseSeverityToken(*sev)) entry.severity = *parsed;
            }
            out.rules[*resolved] = entry;
            foundAny = true;
        }
    }
    return foundAny;
#endif
}

} // namespace

std::string clauseIdToXmlTag(std::string_view clauseId) {
    std::string prefix;
    std::string_view rest;
    if (clauseId.starts_with("GJB10157.")) {
        prefix = "GJB10157_VLOG_";
        rest = clauseId.substr(9);
    } else if (clauseId.starts_with("GJB9765.")) {
        prefix = "GJB9765_VHDL_";
        rest = clauseId.substr(8);
    } else {
        return {};
    }
    std::string body(rest);
    std::replace(body.begin(), body.end(), '.', '_');
    return prefix + body + "_NUM";
}

std::optional<std::string> xmlTagToClauseId(std::string_view xmlTag) {
    if (!xmlTag.ends_with("_NUM")) return std::nullopt;
    const auto trimmed = xmlTag.substr(0, xmlTag.size() - 4);
    std::string prefix;
    std::string_view rest;
    if (trimmed.starts_with("GJB10157_VLOG_")) {
        prefix = "GJB10157.";
        rest = trimmed.substr(14);
    } else if (trimmed.starts_with("GJB9765_VHDL_")) {
        prefix = "GJB9765.";
        rest = trimmed.substr(13);
    } else {
        return std::nullopt;
    }
    std::string body(rest);
    std::replace(body.begin(), body.end(), '_', '.');
    return prefix + body;
}

RulesetProfile buildRulesetFromOptions(const AnalysisOptions& options, std::string_view standardId) {
    RulesetProfile profile;
    profile.standardId = standardId.empty() ? options.standardId : std::string(standardId);
    profile.mandatoryOnly = options.mandatoryOnly;

    std::unordered_set<std::string> disabled;
    for (const auto& d : options.disabledRules) disabled.insert(d);
    std::map<std::string, Severity> overrides;
    for (const auto& ov : options.severityOverrides) overrides[ov.ruleId] = ov.severity;

    for (const auto& entry : standardRuleInventory()) {
        if (!profile.standardId.empty() && entry.standardId != profile.standardId) continue;
        const std::string cid(entry.clauseId);
        const std::string pid = standardRuleDisplayId(cid);
        const bool isOff = disabled.contains(cid) || disabled.contains(pid);
        Severity sev = entry.severity;
        if (const auto it = overrides.find(cid); it != overrides.end()) sev = it->second;
        else if (const auto it2 = overrides.find(pid); it2 != overrides.end()) sev = it2->second;
        profile.rules[cid] = {!isOff, sev};
    }
    return profile;
}

void applyRulesetToOptions(const RulesetProfile& profile, AnalysisOptions& options) {
    if (!profile.standardId.empty()) options.standardId = profile.standardId;
    options.mandatoryOnly = profile.mandatoryOnly;

    std::unordered_set<std::string> disabledSet(options.disabledRules.begin(), options.disabledRules.end());
    std::map<std::string, Severity> overrideMap;
    for (const auto& ov : options.severityOverrides) overrideMap[ov.ruleId] = ov.severity;

    for (const auto& [cid, state] : profile.rules) {
        const auto pid = standardRuleDisplayId(cid);
        if (!state.enabled) {
            disabledSet.insert(cid);
        } else {
            disabledSet.erase(cid);
            disabledSet.erase(pid);
        }
        const auto def = findStandardRule(cid);
        if (def && state.severity != def->severity) {
            overrideMap[cid] = state.severity;
        } else {
            overrideMap.erase(cid);
            overrideMap.erase(pid);
        }
    }

    options.disabledRules.assign(disabledSet.begin(), disabledSet.end());
    std::ranges::sort(options.disabledRules);
    options.severityOverrides.clear();
    for (const auto& [rid, sev] : overrideMap) {
        options.severityOverrides.push_back({rid, sev});
    }
}

std::optional<RulesetProfile> loadRulesetFile(const std::filesystem::path& path,
                                              std::string* errorOut) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        if (errorOut) *errorOut = "无法打开规则集文件：" + core::pathToUtf8(path);
        return std::nullopt;
    }
    std::ostringstream buf;
    buf << ifs.rdbuf();
    const std::string text = buf.str();

    RulesetProfile profile;
    profile.name = core::pathToUtf8(path.stem());
    const auto ext = lowerAscii(core::pathToUtf8(path.extension()));

    bool ok = false;
    if (ext == ".xml" || ext == ".lprp" || text.find("<ArrayOfRulesSet") != std::string::npos ||
        text.find("_NUM>") != std::string::npos) {
        ok = parseXmlRuleset(text, profile);
    } else if (ext == ".json" || (!text.empty() && trim(text).front() == '{')) {
        ok = parseJsonRuleset(text, profile);
    } else {
        ok = parseTomlRuleset(text, profile);
    }
    if (!ok) {
        if (errorOut) *errorOut = "未能从规则集文件解析出有效规则条目：" + core::pathToUtf8(path);
        return std::nullopt;
    }
    return profile;
}

bool saveRulesetFile(const std::filesystem::path& path, const RulesetProfile& profile,
                     std::string* errorOut) {
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs) {
        if (errorOut) *errorOut = "无法写入规则集文件：" + core::pathToUtf8(path);
        return false;
    }
    const auto ext = lowerAscii(core::pathToUtf8(path.extension()));
    if (ext == ".xml" || ext == ".lprp") {
        ofs << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
            << "<ArrayOfRulesSet>\r\n"
            << "  <GJB9765_VHDL id=\"9765\">\r\n";
        for (const auto& [cid, st] : profile.rules) {
            if (!cid.starts_with("GJB9765.")) continue;
            const auto tag = clauseIdToXmlTag(cid);
            if (tag.empty()) continue;
            ofs << "    <" << tag << ">\r\n"
                << "      <Enabled>" << (st.enabled ? "true" : "false") << "</Enabled>\r\n"
                << "      <Severity>" << severityTitleCase(st.severity) << "</Severity>\r\n"
                << "    </" << tag << ">\r\n";
        }
        ofs << "  </GJB9765_VHDL>\r\n"
            << "  <GJB10157_VLOG id=\"10157\">\r\n";
        for (const auto& [cid, st] : profile.rules) {
            if (!cid.starts_with("GJB10157.")) continue;
            const auto tag = clauseIdToXmlTag(cid);
            if (tag.empty()) continue;
            ofs << "    <" << tag << ">\r\n"
                << "      <Enabled>" << (st.enabled ? "true" : "false") << "</Enabled>\r\n"
                << "      <Severity>" << severityTitleCase(st.severity) << "</Severity>\r\n"
                << "    </" << tag << ">\r\n";
        }
        ofs << "  </GJB10157_VLOG>\r\n"
            << "</ArrayOfRulesSet>\r\n";
    } else if (ext == ".json") {
        ofs << "{\n"
            << "  \"name\": \"" << jsonEscape(profile.name) << "\",\n"
            << "  \"standard\": \"" << jsonEscape(profile.standardId) << "\",\n"
            << "  \"mandatoryOnly\": " << (profile.mandatoryOnly ? "true" : "false") << ",\n"
            << "  \"rules\": {\n";
        std::size_t idx = 0;
        for (const auto& [cid, st] : profile.rules) {
            ofs << "    \"" << jsonEscape(cid) << "\": { \"enabled\": "
                << (st.enabled ? "true" : "false") << ", \"severity\": \""
                << severityName(st.severity) << "\" }"
                << (++idx < profile.rules.size() ? "," : "") << "\n";
        }
        ofs << "  }\n}\n";
    } else {
        ofs << "# FPGA HDL Static Analyzer Ruleset Profile\n"
            << "name = \"" << profile.name << "\"\n"
            << "standard = \"" << profile.standardId << "\"\n"
            << "mandatory_only = " << (profile.mandatoryOnly ? "true" : "false") << "\n\n";
        for (const auto& [cid, st] : profile.rules) {
            ofs << "[rules.\"" << cid << "\"]\n"
                << "enabled = " << (st.enabled ? "true" : "false") << "\n"
                << "severity = \"" << severityName(st.severity) << "\"\n\n";
        }
    }
    return ofs.good();
}

} // namespace fpga::analysis
