#pragma once

#include "core/source.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <cstddef>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::analysis {

struct VerilogHeaderKeyword {
    std::string keyword;
    bool caseSensitive{false};
};

struct VerilogHeaderPolicy {
    // Default keyword map was NOT recovered. Never silently substitute an
    // author/filename/history template for the native configurable map.
    bool configurationKnown{false};
    std::vector<VerilogHeaderKeyword> requirements;
};
// GJB9765.4.13.a explicitly requires an English comment at the file start.
// Requiring the VHDL comment introducer proves the no-header violation without
// inventing the vendor's configurable filename/author/history keyword map.
inline const VerilogHeaderPolicy Gjb9765DocumentedCommentPolicy{
    true, {{"--", true}}};

enum class VerilogHeaderPolicyStatus {
    UnknownConfiguration, Disabled, Complete, Incomplete, Unsupported
};

struct VerilogHeaderPolicyResult {
    VerilogHeaderPolicyStatus status{VerilogHeaderPolicyStatus::UnknownConfiguration};
    bool missingHeader{false};
    std::vector<std::string> missingKeywords;
};

namespace header_policy_detail {

[[nodiscard]] inline VerilogHeaderPolicyResult
evaluate(const core::SourceFile& source, std::size_t declarationLine,
         const VerilogHeaderPolicy& policy, core::HdlLanguage expectedLanguage) {
#if defined(FPGA_HAS_RUST_KERNEL)
    VerilogHeaderPolicyResult result;
    auto toLangCode = [](core::HdlLanguage lang) -> std::uint8_t {
        switch (lang) {
        case core::HdlLanguage::Verilog: return 0;
        case core::HdlLanguage::SystemVerilog: return 1;
        case core::HdlLanguage::Vhdl: return 2;
        case core::HdlLanguage::Unknown: return 3;
        }
        return 3;
    };
    std::vector<FpgaHeaderKeywordC> reqs;
    reqs.reserve(policy.requirements.size());
    for (const auto& item : policy.requirements) {
        reqs.push_back({item.keyword.c_str(), item.caseSensitive ? std::uint8_t{1} : std::uint8_t{0}});
    }
    const auto& content = source.content();
    const fpga::rust::HeaderPolicyPtr raw(fpga_rust_eval_header_policy(
        reinterpret_cast<const std::uint8_t*>(content.data()), content.size(),
        declarationLine, toLangCode(source.language()), toLangCode(expectedLanguage),
        policy.configurationKnown ? std::uint8_t{1} : std::uint8_t{0},
        reqs.empty() ? nullptr : reqs.data(), reqs.size()));
    if (!raw) return result;
    switch (raw->status) {
    case 0: result.status = VerilogHeaderPolicyStatus::UnknownConfiguration; break;
    case 1: result.status = VerilogHeaderPolicyStatus::Disabled; break;
    case 2: result.status = VerilogHeaderPolicyStatus::Complete; break;
    case 3: result.status = VerilogHeaderPolicyStatus::Incomplete; break;
    case 4: result.status = VerilogHeaderPolicyStatus::Unsupported; break;
    default: result.status = VerilogHeaderPolicyStatus::UnknownConfiguration; break;
    }
    result.missingHeader = (raw->missing_header != 0);
    if (raw->missing_keywords && raw->missing_keywords_len > 0) {
        result.missingKeywords.reserve(raw->missing_keywords_len);
        for (std::size_t i = 0; i < raw->missing_keywords_len; ++i) {
            result.missingKeywords.emplace_back(raw->missing_keywords[i] ? raw->missing_keywords[i] : "");
        }
    }
    return result;
#else
    VerilogHeaderPolicyResult result;
    if (!policy.configurationKnown) return result;
    if (policy.requirements.empty()) {
        result.status = VerilogHeaderPolicyStatus::Disabled;
        return result; // native +0x150 == 0 gate
    }
    const bool languageMatches = expectedLanguage == core::HdlLanguage::Vhdl
        ? source.language() == core::HdlLanguage::Vhdl
        : (source.language() == core::HdlLanguage::Verilog ||
           source.language() == core::HdlLanguage::SystemVerilog);
    if (!languageMatches) {
        result.status = VerilogHeaderPolicyStatus::Unsupported;
        return result;
    }
    result.status = VerilogHeaderPolicyStatus::Incomplete;
    if (declarationLine == 0 || source.content().empty()) return result;
    const auto ascii = [](std::string_view text) {
        return std::all_of(text.begin(), text.end(), [](unsigned char c) { return c != 0 && c < 128; });
    };
    const auto lower = [](std::string text) {
        for (auto& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return text;
    };
    std::vector<std::string> keys;
    for (const auto& item : policy.requirements) {
        if (!ascii(item.keyword) || std::find(keys.begin(), keys.end(), item.keyword) != keys.end())
            return result; // invalid/ambiguous map or non-ASCII environment dependency
        keys.push_back(item.keyword);
    }
    std::vector<std::string> lines;
    std::size_t offset = 0;
    for (std::size_t line = 1; line < declarationLine; ++line) {
        const auto newline = source.content().find('\n', offset);
        if (newline == std::string::npos) return result;
        auto text = source.content().substr(offset, newline - offset);
        if (!ascii(text)) return result;
        if (!text.empty()) lines.push_back(std::move(text));
        offset = newline + 1;
    }
    if (offset >= source.content().size()) return result;
    result.status = VerilogHeaderPolicyStatus::Complete;
    if (lines.empty()) {
        result.missingHeader = true;
        return result; // native emits header-missing instead of per-keyword data
    }
    for (const auto& item : policy.requirements) {
        const auto key = item.caseSensitive ? item.keyword : lower(item.keyword);
        const bool found = std::any_of(lines.begin(), lines.end(), [&](const auto& line) {
            return (item.caseSensitive ? line : lower(line)).find(key) != std::string::npos;
        });
        if (!found) result.missingKeywords.push_back(item.keyword);
    }
    // Native +0x148 is an ordered map.  Its red-black-tree successor walk
    // therefore reports absent keys in bytewise key order, independently of
    // the order in which an external client supplied them.
    std::ranges::sort(result.missingKeywords);
    return result;
#endif
}

} // namespace header_policy_detail

[[nodiscard]] inline VerilogHeaderPolicyResult
evaluateVerilogHeaderPolicy(const core::SourceFile& source, std::size_t moduleLine,
                           const VerilogHeaderPolicy& policy) {
    return header_policy_detail::evaluate(
        source, moduleLine, policy, core::HdlLanguage::Verilog);
}

[[nodiscard]] inline VerilogHeaderPolicyResult
evaluateVhdlHeaderPolicy(const core::SourceFile& source, std::size_t declarationLine,
                         const VerilogHeaderPolicy& policy) {
    return header_policy_detail::evaluate(
        source, declarationLine, policy, core::HdlLanguage::Vhdl);
}

} // namespace fpga::analysis
