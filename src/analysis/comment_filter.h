#pragma once

#include "core/project.h"
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::analysis {

enum class SourceLineKind {
    Blank,
    HasLiveCode,
    ProseCommentOnly,
    CommentedCodeOnly,
};

// Strips single-line (// in Verilog/SV, -- in VHDL) and block (/* ... */ in
// Verilog/SV and VHDL-2008) comments while preserving exact 1:1 line numbers
// and leaving string literals and Verilog escaped identifiers untouched.
inline std::string stripRtlCommentsPreservingLines(std::string_view text, bool vhdl) {
    std::string out;
    out.reserve(text.size());
    bool block = false;
    bool line = false;
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        if (line) {
            if (c == '\n') {
                line = false;
                out.push_back('\n');
            }
        } else if (block) {
            if (c == '*' && next == '/') {
                block = false;
                ++i;
            } else if (c == '\n') {
                out.push_back('\n');
            }
        } else if (quoted) {
            out.push_back(c);
            if (!vhdl && c == '\\' && i + 1 < text.size()) {
                out.push_back(text[++i]);
            } else if (c == '"') {
                if (vhdl && next == '"') out.push_back(text[++i]);
                else quoted = false;
            } else if (c == '\n') {
                quoted = false;
            }
        } else if ((!vhdl && c == '/' && next == '/') || (vhdl && c == '-' && next == '-')) {
            line = true;
            ++i;
        } else if (c == '/' && next == '*') {
            block = true;
            ++i;
        } else if (c == '"') {
            quoted = true;
            out.push_back(c);
        } else if (!vhdl && c == '\\') {
            out.push_back(c);
            while (i + 1 < text.size() &&
                   !std::isspace(static_cast<unsigned char>(text[i + 1]))) {
                out.push_back(text[++i]);
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// Strips only /* ... */ block comments while preserving line numbers, string
// literals, escaped identifiers, and single-line comment markers (// or --).
inline std::string stripBlockCommentsPreservingLines(std::string_view text, bool vhdl) {
    std::string out;
    out.reserve(text.size());
    bool block = false;
    bool line = false;
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        if (line) {
            out.push_back(c);
            if (c == '\n') line = false;
        } else if (block) {
            if (c == '*' && next == '/') {
                block = false;
                ++i;
            } else if (c == '\n') {
                out.push_back('\n');
            }
        } else if (quoted) {
            out.push_back(c);
            if (!vhdl && c == '\\' && i + 1 < text.size()) {
                out.push_back(text[++i]);
            } else if (c == '"') {
                if (vhdl && next == '"') out.push_back(text[++i]);
                else quoted = false;
            } else if (c == '\n') {
                quoted = false;
            }
        } else if ((!vhdl && c == '/' && next == '/') || (vhdl && c == '-' && next == '-')) {
            line = true;
            out.push_back(c);
            out.push_back(next);
            ++i;
        } else if (c == '/' && next == '*') {
            block = true;
            ++i;
        } else if (c == '"') {
            quoted = true;
            out.push_back(c);
        } else if (!vhdl && c == '\\') {
            out.push_back(c);
            while (i + 1 < text.size() &&
                   !std::isspace(static_cast<unsigned char>(text[i + 1]))) {
                out.push_back(text[++i]);
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// Heuristic classifier determining whether a comment body contains commented-out
// RTL code (as opposed to ordinary human prose documentation).
inline bool looksLikeCommentedRtlCode(std::string_view body, bool vhdl) {
    auto trim = [](std::string_view sv) {
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
        return sv;
    };
    body = trim(body);
    if (body.empty()) return false;

    // Strip leading decorative comment markers (e.g. "///", "// //", "* ", "-- ").
    while (!body.empty() && (body.front() == '*' || body.front() == '/' || body.front() == '-')) {
        if (body.size() >= 2 && body[0] == '/' && body[1] == '/') {
            // Double-commented line ("// // ...") is almost always commented-out code or pragma.
            return true;
        }
        body.remove_prefix(1);
        body = trim(body);
    }
    if (body.empty()) return false;

    // Preprocessor directives inside comments (e.g. `ifdef, `define, `include, `timescale).
    if (!vhdl && body.front() == '`') return true;

    // Embedded secondary comment marker after code (e.g. "input rst; // synopsys ...").
    if (!vhdl && (body.find("//") != std::string_view::npos || body.find("/*") != std::string_view::npos)) {
        return true;
    }
    if (vhdl && (body.find("--") != std::string_view::npos || body.find("/*") != std::string_view::npos)) {
        return true;
    }

    // Strong RTL assignment/statement syntax.
    if (body.find("<=") != std::string_view::npos ||
        body.find(":=") != std::string_view::npos ||
        body.find("=>") != std::string_view::npos ||
        body.find("==") != std::string_view::npos ||
        body.find("!=") != std::string_view::npos ||
        body.back() == ';') {
        return true;
    }

    // Extract first identifier token (lowercased) to match RTL statement starters.
    std::size_t end = 0;
    while (end < body.size() &&
           (std::isalnum(static_cast<unsigned char>(body[end])) || body[end] == '_')) {
        ++end;
    }
    if (end == 0) return false;
    std::string first(body.substr(0, end));
    for (char& ch : first) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));

    if (!vhdl) {
        static constexpr std::string_view kVerilogStarters[] = {
            "module", "endmodule", "input", "output", "inout", "wire", "reg", "logic",
            "bit", "integer", "real", "realtime", "time", "genvar", "parameter", "localparam",
            "assign", "always", "always_ff", "always_comb", "always_latch", "initial",
            "begin", "end", "if", "else", "case", "casex", "casez", "endcase", "default",
            "for", "while", "repeat", "generate", "endgenerate", "function", "endfunction",
            "task", "endtask", "defparam", "typedef", "struct", "enum", "package", "endpackage"
        };
        for (const auto kw : kVerilogStarters) {
            if (first == kw) {
                const auto rest = trim(body.substr(end));
                // Require at least one RTL-like continuation or standalone block keyword.
                if (rest.empty() || kw == "begin" || kw == "end" || kw == "endmodule" ||
                    kw == "endcase" || kw == "endgenerate" || kw == "endfunction" ||
                    kw == "endtask" || kw == "else" ||
                    rest.front() == '(' || rest.front() == '[' || rest.front() == '@' ||
                    rest.front() == ':' || rest.front() == ';' ||
                    std::isalnum(static_cast<unsigned char>(rest.front())) || rest.front() == '_') {
                    return true;
                }
            }
        }
    } else {
        static constexpr std::string_view kVhdlStarters[] = {
            "library", "use", "entity", "architecture", "component", "port", "generic",
            "signal", "variable", "constant", "type", "subtype", "process", "begin", "end",
            "if", "elsif", "else", "case", "when", "for", "while", "loop", "wait",
            "function", "procedure", "package", "with", "select", "generate", "map"
        };
        for (const auto kw : kVhdlStarters) {
            if (first == kw) {
                const auto rest = trim(body.substr(end));
                if (rest.empty() || kw == "begin" || kw == "end" || kw == "else" ||
                    rest.front() == '(' || rest.front() == ':' || rest.front() == ';' ||
                    std::isalnum(static_cast<unsigned char>(rest.front())) || rest.front() == '_') {
                    return true;
                }
            }
        }
    }
    return false;
}

// Classifies every 1-based physical line of `source` (index = line - 1).
inline std::vector<SourceLineKind> classifySourceLines(const core::SourceFile& source) {
    const auto& text = source.content();
    const bool vhdl = source.language() == core::HdlLanguage::Vhdl;
    std::vector<SourceLineKind> kinds;

    bool inBlockComment = false;
    bool quoted = false;
    std::size_t lineStart = 0;

    auto processLine = [&](std::string_view line) {
        bool hasLiveCode = false;
        bool hasComment = false;
        bool sawBlockComment = inBlockComment;
        std::string commentPayload;

        for (std::size_t i = 0; i < line.size(); ++i) {
            const char c = line[i];
            const char next = i + 1 < line.size() ? line[i + 1] : '\0';
            if (inBlockComment) {
                hasComment = true;
                if (c == '*' && next == '/') {
                    inBlockComment = false;
                    ++i;
                } else if (c != '\r') {
                    commentPayload.push_back(c);
                }
                continue;
            }
            if (quoted) {
                hasLiveCode = true;
                if (!vhdl && c == '\\' && i + 1 < line.size()) {
                    ++i;
                } else if (c == '"') {
                    if (vhdl && next == '"') ++i;
                    else quoted = false;
                }
                continue;
            }
            if ((!vhdl && c == '/' && next == '/') || (vhdl && c == '-' && next == '-')) {
                hasComment = true;
                commentPayload.append(line.substr(i + 2));
                break;
            }
            if (c == '/' && next == '*') {
                hasComment = true;
                sawBlockComment = true;
                inBlockComment = true;
                ++i;
                continue;
            }
            if (c == '"') {
                hasLiveCode = true;
                quoted = true;
                continue;
            }
            if (!vhdl && c == '\\') {
                hasLiveCode = true;
                while (i + 1 < line.size() &&
                       !std::isspace(static_cast<unsigned char>(line[i + 1]))) {
                    ++i;
                }
                continue;
            }
            if (!std::isspace(static_cast<unsigned char>(c))) {
                hasLiveCode = true;
            }
        }
        quoted = false; // string literals do not span physical lines in HDL

        if (hasLiveCode) {
            kinds.push_back(SourceLineKind::HasLiveCode);
        } else if (!hasComment) {
            kinds.push_back(SourceLineKind::Blank);
        } else if (sawBlockComment || looksLikeCommentedRtlCode(commentPayload, vhdl)) {
            kinds.push_back(SourceLineKind::CommentedCodeOnly);
        } else {
            kinds.push_back(SourceLineKind::ProseCommentOnly);
        }
    };

    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            processLine(std::string_view(text).substr(lineStart, i - lineStart));
            lineStart = i + 1;
        }
    }
    if (lineStart < text.size() || text.empty()) {
        processLine(std::string_view(text).substr(lineStart));
    }
    return kinds;
}

} // namespace fpga::analysis
