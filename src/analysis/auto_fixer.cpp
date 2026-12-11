#include "analysis/auto_fixer.h"

#include "analysis/standard_profiles.h"
#include "core/platform_path.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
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

std::vector<std::string> splitLinesKeepNewlineStyle(std::string_view text, bool* hasTrailingNewline) {
    std::vector<std::string> lines;
    *hasTrailingNewline = !text.empty() && text.back() == '\n';
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) {
            std::string line(text.substr(pos));
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line));
            break;
        }
        std::string line(text.substr(pos, nl - pos));
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        pos = nl + 1;
    }
    return lines;
}

std::string joinLines(const std::vector<std::string>& lines, bool trailingNewline) {
    std::ostringstream out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        out << lines[i];
        if (i + 1 < lines.size() || trailingNewline) out << '\n';
    }
    return out.str();
}

std::string buildSimpleUnifiedDiff(const std::filesystem::path& file,
                                   const std::vector<std::string>& orig,
                                   const std::vector<std::string>& fixed) {
    std::ostringstream diff;
    diff << "--- a/" << core::pathToGenericUtf8(file.filename()) << "\n";
    diff << "+++ b/" << core::pathToGenericUtf8(file.filename()) << "\n";

    // Emit concise line-level hunks (handles insertions at top or near endcase cleanly)
    if (orig.size() != fixed.size()) {
        // Compute common prefix and common suffix
        std::size_t prefix = 0;
        while (prefix < orig.size() && prefix < fixed.size() && orig[prefix] == fixed[prefix]) ++prefix;
        std::size_t suffix = 0;
        while (suffix < (orig.size() - prefix) && suffix < (fixed.size() - prefix) &&
               orig[orig.size() - 1 - suffix] == fixed[fixed.size() - 1 - suffix]) ++suffix;
        const std::size_t ctxStart = prefix > 2 ? prefix - 2 : 0;
        const std::size_t origEnd = std::min(orig.size(), orig.size() - suffix + 2);
        const std::size_t fixedEnd = std::min(fixed.size(), fixed.size() - suffix + 2);
        diff << "@@ -" << (ctxStart + 1) << "," << (origEnd - ctxStart)
             << " +" << (ctxStart + 1) << "," << (fixedEnd - ctxStart) << " @@\n";
        for (std::size_t i = ctxStart; i < prefix; ++i) diff << " " << orig[i] << "\n";
        for (std::size_t i = prefix; i < orig.size() - suffix; ++i) diff << "-" << orig[i] << "\n";
        for (std::size_t i = prefix; i < fixed.size() - suffix; ++i) diff << "+" << fixed[i] << "\n";
        for (std::size_t i = orig.size() - suffix; i < origEnd; ++i) diff << " " << orig[i] << "\n";
        return diff.str();
    }

    for (std::size_t i = 0; i < orig.size(); ++i) {
        if (orig[i] == fixed[i]) continue;
        std::size_t end = i;
        while (end + 1 < orig.size() && orig[end + 1] != fixed[end + 1]) ++end;
        const std::size_t ctxA = i > 1 ? i - 1 : 0;
        const std::size_t ctxB = std::min(orig.size(), end + 2);
        diff << "@@ -" << (ctxA + 1) << "," << (ctxB - ctxA)
             << " +" << (ctxA + 1) << "," << (ctxB - ctxA) << " @@\n";
        for (std::size_t k = ctxA; k < i; ++k) diff << " " << orig[k] << "\n";
        for (std::size_t k = i; k <= end; ++k) diff << "-" << orig[k] << "\n";
        for (std::size_t k = i; k <= end; ++k) diff << "+" << fixed[k] << "\n";
        for (std::size_t k = end + 1; k < ctxB; ++k) diff << " " << orig[k] << "\n";
        i = end;
    }
    return diff.str();
}

} // namespace

AutoFixPlan buildAutoFixPlan(const AnalysisResult& result) {
    AutoFixPlan plan;

    // Index source snapshots by normalized path
    std::map<std::filesystem::path, const core::SourceFile*> snapshotByFile;
    for (const auto& snap : result.sourceSnapshots) {
        snapshotByFile[snap.path().lexically_normal()] = &snap;
    }

    // Group violations by normalized file path
    std::map<std::filesystem::path, std::vector<const Violation*>> violsByFile;
    for (const auto& v : result.violations) {
        violsByFile[v.file.lexically_normal()].push_back(&v);
    }

    for (const auto& [normPath, fileViols] : violsByFile) {
        const auto snapIt = snapshotByFile.find(normPath);
        if (snapIt == snapshotByFile.end()) continue;
        const auto& src = *snapIt->second;
        const bool isVhdl = (src.language() == core::HdlLanguage::Vhdl);

        bool trailingNl = true;
        const auto origLines = splitLinesKeepNewlineStyle(src.content(), &trailingNl);
        auto fixedLines = origLines;
        std::vector<AutoFixEdit> edits;

        bool wantsHeaderFix = false;
        bool wantsTrailingSpaceFix = false;
        bool wantsTabIndentFix = false;
        std::set<std::size_t> missingDefaultCaseLines;

        for (const auto* v : fileViols) {
            const auto& id = v->ruleId;
            if (id == "GJB10157.5.1.1" || id == "GJB9765.4.13.a") wantsHeaderFix = true;
            if (id == "GJB9765.4.14.b.2") wantsTrailingSpaceFix = true;
            if (id == "GJB9765.4.14.b.1") wantsTabIndentFix = true;
            if (id == "GJB10157.9.2.1" || id == "GJB9765.4.8.c" || id == "VHDL-CASE-OTHERS") {
                if (v->line > 0) missingDefaultCaseLines.insert(v->line);
            }
        }

        // Fix 1: Trailing whitespace cleanup (always safe when reported or present alongside other fixes)
        std::size_t trailingTrimmed = 0;
        for (std::size_t i = 0; i < fixedLines.size(); ++i) {
            auto& line = fixedLines[i];
            std::size_t end = line.size();
            while (end > 0 && (line[end - 1] == ' ' || line[end - 1] == '\t')) --end;
            if (end < line.size() && (wantsTrailingSpaceFix || !missingDefaultCaseLines.empty() || wantsHeaderFix)) {
                line.resize(end);
                ++trailingTrimmed;
            }
        }
        if (trailingTrimmed > 0) {
            edits.push_back({isVhdl ? "GJB9765.4.14.b.2" : "STYLE-TRAILING-SPACE", 1,
                "清理 " + std::to_string(trailingTrimmed) + " 行行尾多余空白字符"});
        }

        // Fix 2: VHDL leading 4-space -> Tab normalization when 4.14.b.1 is reported
        if (isVhdl && wantsTabIndentFix) {
            std::size_t converted = 0;
            for (auto& line : fixedLines) {
                std::size_t spaces = 0;
                while (spaces < line.size() && line[spaces] == ' ') ++spaces;
                if (spaces >= 2) {
                    const std::size_t tabs = (spaces + 3) / 4;
                    line = std::string(tabs, '\t') + line.substr(spaces);
                    ++converted;
                }
            }
            if (converted > 0) {
                edits.push_back({"GJB9765.4.14.b.1", 1,
                    "将 " + std::to_string(converted) + " 行行首空格缩进规范为 Tab 缩进"});
            }
        }

        // Fix 3: Insert missing default / when others skeleton before matching endcase / end case
        // Process from bottom to top so inserted lines don't shift earlier line numbers.
        for (auto it = missingDefaultCaseLines.rbegin(); it != missingDefaultCaseLines.rend(); ++it) {
            const std::size_t caseLineIdx = *it - 1;
            if (caseLineIdx >= fixedLines.size()) continue;
            // Find matching endcase / end case scanning forward with nesting depth
            int depth = 1;
            std::size_t endIdx = fixedLines.size();
            for (std::size_t k = caseLineIdx + 1; k < fixedLines.size(); ++k) {
                const auto low = lowerAscii(fixedLines[k]);
                if (!isVhdl) {
                    if (low.find("case") != std::string::npos && low.find("endcase") == std::string::npos) {
                        if (low.find("case(") != std::string::npos || low.find("case ") != std::string::npos) ++depth;
                    }
                    if (low.find("endcase") != std::string::npos) {
                        if (--depth == 0) { endIdx = k; break; }
                    }
                } else {
                    if (low.find("end case") != std::string::npos) {
                        if (--depth == 0) { endIdx = k; break; }
                    } else if (low.find("case ") != std::string::npos && low.find(" is") != std::string::npos) {
                        ++depth;
                    }
                }
            }
            if (endIdx < fixedLines.size()) {
                // Match indentation of endcase/end case + 2 spaces (or 1 tab)
                const auto& endLine = fixedLines[endIdx];
                std::size_t ind = 0;
                while (ind < endLine.size() && (endLine[ind] == ' ' || endLine[ind] == '\t')) ++ind;
                const std::string baseIndent = endLine.substr(0, ind);
                const std::string itemIndent = baseIndent + (isVhdl ? "\t" : "    ");
                const std::string skeleton = isVhdl
                    ? (itemIndent + "when others => null; -- TODO: assign safe default state/value")
                    : (itemIndent + "default: ; // TODO: assign safe default state/value");
                fixedLines.insert(fixedLines.begin() + static_cast<std::ptrdiff_t>(endIdx), skeleton);
                edits.push_back({isVhdl ? "GJB9765.4.8.c" : "GJB10157.9.2.1", *it,
                    isVhdl ? "补全缺失的 when others 安全默认分支骨架" : "补全缺失的 default 安全默认分支骨架"});
            }
        }

        // Fix 4: Insert GJB standard file header block at line 1 when missing
        if (wantsHeaderFix) {
            const std::string fname = core::pathToGenericUtf8(src.path().filename());
            std::vector<std::string> header;
            if (!isVhdl) {
                header = {
                    "// ============================================================================",
                    "// FILE_NAME   : " + fname,
                    "// AUTHOR      : <author>",
                    "// REV_DATE    : 1.0 (YYYY-MM-DD)",
                    "// Description : <module functional description>",
                    "// History     : Initial version",
                    "// ============================================================================",
                };
            } else {
                header = {
                    "--------------------------------------------------------------------------------",
                    "-- File Name   : " + fname,
                    "-- Company     : <organization>",
                    "-- Author      : <author>",
                    "-- Date        : YYYY-MM-DD",
                    "-- Project     : <project>",
                    "-- Module      : " + core::pathToGenericUtf8(src.path().stem()),
                    "-- Version     : 1.0",
                    "-- Device      : <target FPGA>",
                    "-- Description : <module functional description>",
                    "-- Revision    : Initial version",
                    "--------------------------------------------------------------------------------",
                };
            }
            fixedLines.insert(fixedLines.begin(), header.begin(), header.end());
            edits.push_back({isVhdl ? "GJB9765.4.13.a" : "GJB10157.5.1.1", 1,
                "插入符合 GJB 规范的标准文件头注释模板"});
        }

        if (edits.empty() || fixedLines == origLines) continue;
        AutoFixFilePatch patch;
        patch.file = src.path();
        patch.originalContent = src.content();
        patch.fixedContent = joinLines(fixedLines, trailingNl);
        patch.unifiedDiff = buildSimpleUnifiedDiff(src.path(), origLines, fixedLines);
        plan.totalEdits += edits.size();
        patch.edits = std::move(edits);
        plan.patches.push_back(std::move(patch));
    }

    return plan;
}

bool applyAutoFixPlan(const AutoFixPlan& plan, std::vector<std::string>& errors) {
    bool allOk = true;
    for (const auto& patch : plan.patches) {
        std::ofstream out(patch.file, std::ios::binary | std::ios::trunc);
        if (!out) {
            errors.push_back("自动修复写入文件失败：" + core::pathToUtf8(patch.file));
            allOk = false;
            continue;
        }
        out << patch.fixedContent;
        if (!out) {
            errors.push_back("自动修复写入文件未完成：" + core::pathToUtf8(patch.file));
            allOk = false;
        }
    }
    return allOk;
}

} // namespace fpga::analysis
