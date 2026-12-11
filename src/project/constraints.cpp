#include "project/constraints.h"
#include "core/platform_path.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace fpga::project {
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

std::string trim(std::string_view s) {
    std::size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    std::size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

// Strip quotes, braces, brackets, and Tcl wrapper commands like [get_ports clk_50m] -> clk_50m.
std::vector<std::string> extractTclNames(std::string_view expr) {
    std::string s = trim(expr);
    // Strip outer {}, [], ""
    while (s.size() >= 2 &&
           ((s.front() == '{' && s.back() == '}') ||
            (s.front() == '[' && s.back() == ']') ||
            (s.front() == '"' && s.back() == '"'))) {
        s = trim(std::string_view(s).substr(1, s.size() - 2));
    }
    std::vector<std::string> rawTokens;
    std::string cur;
    int braceDepth = 0;
    int bracketDepth = 0;
    bool inQuotes = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '"' && braceDepth == 0 && bracketDepth == 0) {
            inQuotes = !inQuotes;
            continue;
        }
        if (!inQuotes) {
            if (c == '{') { ++braceDepth; if (braceDepth == 1) continue; }
            else if (c == '}' && braceDepth > 0) { --braceDepth; if (braceDepth == 0) continue; }
            else if (c == '[') { ++bracketDepth; if (bracketDepth == 1) continue; }
            else if (c == ']' && bracketDepth > 0) { --bracketDepth; if (bracketDepth == 0) continue; }
        }
        if (!inQuotes && braceDepth == 0 && bracketDepth == 0 &&
            std::isspace(static_cast<unsigned char>(c))) {
            if (!cur.empty()) { rawTokens.push_back(std::move(cur)); cur.clear(); }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) rawTokens.push_back(std::move(cur));

    std::vector<std::string> names;
    for (std::size_t i = 0; i < rawTokens.size(); ++i) {
        const auto low = lowerAscii(rawTokens[i]);
        if (low == "get_ports" || low == "get_nets" || low == "get_pins" ||
            low == "get_clocks" || low == "get_cells" || low == "-of_objects" ||
            low == "-include_generated_clocks" || low == "-quiet") {
            continue;
        }
        if (!rawTokens[i].empty() && rawTokens[i].front() == '-') continue;
        // Strip leading path hierarchy if pin path like u_pll/clk_out -> also keep leaf
        std::string cleaned = rawTokens[i];
        while (!cleaned.empty() && (cleaned.front() == '{' || cleaned.front() == '[' || cleaned.front() == '"'))
            cleaned.erase(cleaned.begin());
        while (!cleaned.empty() && (cleaned.back() == '}' || cleaned.back() == ']' || cleaned.back() == '"'))
            cleaned.pop_back();
        if (!cleaned.empty()) {
            names.push_back(cleaned);
            if (const auto slash = cleaned.rfind('/'); slash != std::string::npos && slash + 1 < cleaned.size()) {
                names.push_back(cleaned.substr(slash + 1));
            }
        }
    }
    return names;
}

// Split a Tcl command line into top-level arguments preserving {...}, [...], "...".
std::vector<std::string> splitTclArgs(std::string_view line) {
    std::vector<std::string> args;
    std::string cur;
    int braceDepth = 0;
    int bracketDepth = 0;
    bool inQuotes = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '#' && !inQuotes && braceDepth == 0 && bracketDepth == 0 && cur.empty()) {
            break; // comment
        }
        if (c == '"' && braceDepth == 0 && bracketDepth == 0) {
            inQuotes = !inQuotes;
            cur.push_back(c);
            continue;
        }
        if (!inQuotes) {
            if (c == '{') ++braceDepth;
            else if (c == '}' && braceDepth > 0) --braceDepth;
            else if (c == '[') ++bracketDepth;
            else if (c == ']' && bracketDepth > 0) --bracketDepth;
        }
        if (!inQuotes && braceDepth == 0 && bracketDepth == 0 &&
            (std::isspace(static_cast<unsigned char>(c)) || c == ';')) {
            if (!cur.empty()) {
                args.push_back(std::move(cur));
                cur.clear();
            }
            if (c == ';') break;
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) args.push_back(std::move(cur));
    return args;
}

void rebuildIndices(ConstraintModel& model) {
    model.rootClockByKey.clear();
    model.constrainedClockKeys.clear();
    std::map<std::string, std::string> parentOf;

    for (const auto& clk : model.clocks) {
        const auto nameKey = lowerAscii(clk.name);
        const auto targetKey = lowerAscii(clk.target);
        if (!nameKey.empty()) model.constrainedClockKeys.insert(nameKey);
        if (!targetKey.empty()) model.constrainedClockKeys.insert(targetKey);
        if (!nameKey.empty() && !targetKey.empty() && nameKey != targetKey) {
            parentOf[targetKey] = nameKey;
        }
        if (clk.isGenerated && !clk.masterClock.empty()) {
            const auto masterKey = lowerAscii(clk.masterClock);
            if (!nameKey.empty() && nameKey != masterKey) parentOf[nameKey] = masterKey;
            if (!targetKey.empty() && targetKey != masterKey) parentOf[targetKey] = masterKey;
        }
    }

    auto findRoot = [&](std::string key) {
        std::set<std::string> visited;
        while (visited.insert(key).second) {
            const auto it = parentOf.find(key);
            if (it == parentOf.end() || it->second.empty()) break;
            key = it->second;
        }
        return key;
    };

    for (const auto& key : model.constrainedClockKeys) {
        model.rootClockByKey[key] = findRoot(key);
    }
}

} // namespace

bool ConstraintModel::areClocksSynchronous(std::string_view clkA, std::string_view clkB) const {
    const auto a = lowerAscii(clkA);
    const auto b = lowerAscii(clkB);
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    if (areClocksExplicitlyAsync(a, b)) return false;

    const auto itA = rootClockByKey.find(a);
    const auto itB = rootClockByKey.find(b);
    if (itA != rootClockByKey.end() && itB != rootClockByKey.end() && itA->second == itB->second) {
        return true;
    }
    // Check if explicitly placed in the exact same group within set_clock_groups
    for (const auto& gset : asyncGroups) {
        for (const auto& grp : gset.groups) {
            const bool hasA = grp.contains(a) || (itA != rootClockByKey.end() && grp.contains(itA->second));
            const bool hasB = grp.contains(b) || (itB != rootClockByKey.end() && grp.contains(itB->second));
            if (hasA && hasB) return true;
        }
    }
    return false;
}

bool ConstraintModel::areClocksExplicitlyAsync(std::string_view clkA, std::string_view clkB) const {
    const auto a = lowerAscii(clkA);
    const auto b = lowerAscii(clkB);
    const auto itA = rootClockByKey.find(a);
    const auto itB = rootClockByKey.find(b);
    const auto matchGroup = [&](const std::set<std::string>& grp, const std::string& key,
                                const std::map<std::string, std::string>::const_iterator& rootIt) {
        return grp.contains(key) || (rootIt != rootClockByKey.end() && grp.contains(rootIt->second));
    };
    for (const auto& gset : asyncGroups) {
        std::optional<std::size_t> idxA;
        std::optional<std::size_t> idxB;
        for (std::size_t i = 0; i < gset.groups.size(); ++i) {
            if (matchGroup(gset.groups[i], a, itA)) idxA = i;
            if (matchGroup(gset.groups[i], b, itB)) idxB = i;
        }
        if (idxA && idxB && *idxA != *idxB) return true;
    }
    return false;
}

bool ConstraintModel::isExplicitFalsePath(std::string_view clkA, std::string_view clkB) const {
    const auto a = lowerAscii(clkA);
    const auto b = lowerAscii(clkB);
    const auto itA = rootClockByKey.find(a);
    const auto itB = rootClockByKey.find(b);
    const auto matches = [](std::string_view pattern, const std::string& key,
                            const std::map<std::string, std::string>::const_iterator& rootIt,
                            const std::map<std::string, std::string>& mapRef) {
        if (pattern == key) return true;
        if (rootIt != mapRef.end() && pattern == rootIt->second) return true;
        return false;
    };
    for (const auto& fp : falsePaths) {
        if (matches(fp.fromClock, a, itA, rootClockByKey) &&
            matches(fp.toClock, b, itB, rootClockByKey)) {
            return true;
        }
    }
    return false;
}

bool ConstraintModel::hasPeriodConstraint(std::string_view clkName) const {
    const auto key = lowerAscii(clkName);
    return constrainedClockKeys.contains(key);
}

ConstraintModel parseConstraintText(const std::filesystem::path& path, std::string_view text) {
    ConstraintModel model;
    model.loadedFiles.push_back(path);

    // Join Tcl backslash-continued lines while tracking physical start line numbers.
    struct LogicalLine {
        std::size_t lineNumber{1};
        std::string content;
    };
    std::vector<LogicalLine> lines;
    std::istringstream stream{std::string(text)};
    std::string raw;
    std::size_t lineNo = 0;
    std::string accum;
    std::size_t accumStart = 1;
    while (std::getline(stream, raw)) {
        ++lineNo;
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();
        if (accum.empty()) accumStart = lineNo;
        if (!raw.empty() && raw.back() == '\\') {
            raw.pop_back();
            accum += raw;
            accum.push_back(' ');
            continue;
        }
        accum += raw;
        lines.push_back({accumStart, std::move(accum)});
        accum.clear();
    }
    if (!accum.empty()) lines.push_back({accumStart, std::move(accum)});

    // Track primary clocks by target for duplicate/conflicting period detection
    std::map<std::string, std::pair<double, std::size_t>> primaryTargetPeriod;

    for (const auto& lline : lines) {
        const auto trimmed = trim(lline.content);
        if (trimmed.empty() || trimmed.front() == '#') continue;

        // Legacy UCF: TIMESPEC "TS_clk" = PERIOD "clk_50m" 20 ns ...; or TIMESPEC TS_clk = PERIOD "clk_50m" 20 ns;
        const auto lowLine = lowerAscii(trimmed);
        if (lowLine.starts_with("timespec")) {
            const auto periodPos = lowLine.find("period");
            if (periodPos != std::string::npos) {
                const auto q1 = trimmed.find('"', periodPos + 6);
                const auto q2 = (q1 != std::string::npos) ? trimmed.find('"', q1 + 1) : std::string::npos;
                if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1) {
                    const std::string clkName = trimmed.substr(q1 + 1, q2 - q1 - 1);
                    const std::string after = trim(std::string_view(trimmed).substr(q2 + 1));
                    char* endPtr = nullptr;
                    const double val = std::strtod(after.c_str(), &endPtr);
                    if (endPtr != after.c_str() && val > 0.0) {
                        ClockConstraint cc;
                        cc.name = clkName;
                        cc.target = clkName;
                        cc.periodNs = val;
                        cc.file = path;
                        cc.line = lline.lineNumber;
                        const auto key = lowerAscii(clkName);
                        if (auto prev = primaryTargetPeriod.find(key);
                            prev != primaryTargetPeriod.end() && std::fabs(prev->second.first - val) > 1e-6) {
                            model.conflicts.push_back({
                                "时钟 " + clkName + " 存在冲突的周期约束（第 " +
                                    std::to_string(prev->second.second) + " 行与第 " +
                                    std::to_string(lline.lineNumber) + " 行周期不一致）",
                                path, lline.lineNumber});
                        } else {
                            primaryTargetPeriod[key] = {val, lline.lineNumber};
                        }
                        model.clocks.push_back(std::move(cc));
                    }
                }
            }
            continue;
        }

        const auto args = splitTclArgs(trimmed);
        if (args.empty()) continue;
        const auto cmd = lowerAscii(args[0]);

        if (cmd == "create_clock") {
            ClockConstraint cc;
            cc.file = path;
            cc.line = lline.lineNumber;
            std::vector<std::string> targets;
            for (std::size_t i = 1; i < args.size(); ++i) {
                const auto opt = lowerAscii(args[i]);
                if (opt == "-name" && i + 1 < args.size()) {
                    const auto names = extractTclNames(args[++i]);
                    if (!names.empty()) cc.name = names.front();
                } else if (opt == "-period" && i + 1 < args.size()) {
                    cc.periodNs = std::strtod(args[++i].c_str(), nullptr);
                } else if (opt == "-add") {
                    cc.addFlag = true;
                } else if (opt == "-waveform" && i + 1 < args.size()) {
                    ++i;
                } else if (!args[i].empty() && args[i].front() != '-') {
                    auto extracted = extractTclNames(args[i]);
                    targets.insert(targets.end(), extracted.begin(), extracted.end());
                }
            }
            if (!targets.empty()) cc.target = targets.front();
            if (cc.name.empty()) cc.name = cc.target;
            if (!cc.name.empty()) {
                const auto tKey = lowerAscii(cc.target.empty() ? cc.name : cc.target);
                if (!cc.addFlag) {
                    if (auto prev = primaryTargetPeriod.find(tKey);
                        prev != primaryTargetPeriod.end() &&
                        std::fabs(prev->second.first - cc.periodNs) > 1e-6) {
                        model.conflicts.push_back({
                            "时钟目标 " + (cc.target.empty() ? cc.name : cc.target) +
                                " 被重复定义不同周期约束（第 " + std::to_string(prev->second.second) +
                                " 行与第 " + std::to_string(lline.lineNumber) + " 行，未使用 -add）",
                            path, lline.lineNumber});
                    } else {
                        primaryTargetPeriod[tKey] = {cc.periodNs, lline.lineNumber};
                    }
                }
                model.clocks.push_back(std::move(cc));
            }
            continue;
        }

        if (cmd == "create_generated_clock") {
            ClockConstraint cc;
            cc.isGenerated = true;
            cc.file = path;
            cc.line = lline.lineNumber;
            std::vector<std::string> targets;
            std::string sourceNet;
            for (std::size_t i = 1; i < args.size(); ++i) {
                const auto opt = lowerAscii(args[i]);
                if (opt == "-name" && i + 1 < args.size()) {
                    const auto names = extractTclNames(args[++i]);
                    if (!names.empty()) cc.name = names.front();
                } else if (opt == "-master_clock" && i + 1 < args.size()) {
                    const auto names = extractTclNames(args[++i]);
                    if (!names.empty()) cc.masterClock = names.front();
                } else if (opt == "-source" && i + 1 < args.size()) {
                    const auto names = extractTclNames(args[++i]);
                    if (!names.empty()) sourceNet = names.back();
                } else if ((opt == "-divide_by" || opt == "-multiply_by" || opt == "-edges" ||
                            opt == "-duty_cycle") && i + 1 < args.size()) {
                    ++i;
                } else if (opt == "-add") {
                    cc.addFlag = true;
                } else if (!args[i].empty() && args[i].front() != '-') {
                    auto extracted = extractTclNames(args[i]);
                    targets.insert(targets.end(), extracted.begin(), extracted.end());
                }
            }
            if (cc.masterClock.empty()) cc.masterClock = sourceNet;
            if (!targets.empty()) cc.target = targets.back();
            if (cc.name.empty()) cc.name = cc.target;
            if (!cc.name.empty()) {
                model.clocks.push_back(std::move(cc));
            }
            continue;
        }

        if (cmd == "set_clock_groups") {
            bool isAsyncOrExcl = false;
            AsyncClockGroupSet gset;
            gset.file = path;
            gset.line = lline.lineNumber;
            for (std::size_t i = 1; i < args.size(); ++i) {
                const auto opt = lowerAscii(args[i]);
                if (opt == "-asynchronous" || opt == "-physically_exclusive" || opt == "-logically_exclusive") {
                    isAsyncOrExcl = true;
                } else if (opt == "-group" && i + 1 < args.size()) {
                    std::set<std::string> grp;
                    for (const auto& name : extractTclNames(args[++i])) {
                        grp.insert(lowerAscii(name));
                    }
                    if (!grp.empty()) gset.groups.push_back(std::move(grp));
                }
            }
            if (isAsyncOrExcl && gset.groups.size() >= 2) {
                // Detect conflict: same clock listed in two mutually exclusive async groups
                std::map<std::string, std::size_t> seenInGroup;
                for (std::size_t g = 0; g < gset.groups.size(); ++g) {
                    for (const auto& clk : gset.groups[g]) {
                        if (auto prev = seenInGroup.find(clk); prev != seenInGroup.end() && prev->second != g) {
                            model.conflicts.push_back({
                                "set_clock_groups 约束冲突：时钟 " + clk + " 同时出现在多个互斥异步分组中",
                                path, lline.lineNumber});
                        } else {
                            seenInGroup[clk] = g;
                        }
                    }
                }
                model.asyncGroups.push_back(std::move(gset));
            }
            continue;
        }

        if (cmd == "set_false_path") {
            std::vector<std::string> fromClks, toClks;
            for (std::size_t i = 1; i < args.size(); ++i) {
                const auto opt = lowerAscii(args[i]);
                if (opt == "-from" && i + 1 < args.size()) {
                    for (const auto& n : extractTclNames(args[++i])) fromClks.push_back(lowerAscii(n));
                } else if (opt == "-to" && i + 1 < args.size()) {
                    for (const auto& n : extractTclNames(args[++i])) toClks.push_back(lowerAscii(n));
                }
            }
            for (const auto& fc : fromClks) {
                for (const auto& tc : toClks) {
                    model.falsePaths.push_back({fc, tc, path, lline.lineNumber});
                }
            }
            continue;
        }
    }

    rebuildIndices(model);
    return model;
}

void mergeConstraintModel(ConstraintModel& dst, ConstraintModel src) {
    dst.loadedFiles.insert(dst.loadedFiles.end(),
        std::make_move_iterator(src.loadedFiles.begin()),
        std::make_move_iterator(src.loadedFiles.end()));
    dst.clocks.insert(dst.clocks.end(),
        std::make_move_iterator(src.clocks.begin()),
        std::make_move_iterator(src.clocks.end()));
    dst.asyncGroups.insert(dst.asyncGroups.end(),
        std::make_move_iterator(src.asyncGroups.begin()),
        std::make_move_iterator(src.asyncGroups.end()));
    dst.falsePaths.insert(dst.falsePaths.end(),
        std::make_move_iterator(src.falsePaths.begin()),
        std::make_move_iterator(src.falsePaths.end()));
    dst.conflicts.insert(dst.conflicts.end(),
        std::make_move_iterator(src.conflicts.begin()),
        std::make_move_iterator(src.conflicts.end()));
    dst.errors.insert(dst.errors.end(),
        std::make_move_iterator(src.errors.begin()),
        std::make_move_iterator(src.errors.end()));
    rebuildIndices(dst);
}

ConstraintModel loadConstraintFiles(const std::vector<std::filesystem::path>& paths) {
    ConstraintModel combined;
    for (const auto& path : paths) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            combined.errors.push_back("无法读取约束文件：" + core::pathToUtf8(path));
            continue;
        }
        std::ostringstream buf;
        buf << in.rdbuf();
        mergeConstraintModel(combined, parseConstraintText(path, buf.str()));
    }
    return combined;
}

} // namespace fpga::project
