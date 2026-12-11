#include "analysis/standard_profiles.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <unordered_map>

namespace fpga::analysis {
namespace {

constexpr std::array Profiles{
    StandardProfile{"GJB10157-2021", "军用可编程逻辑器件软件语言编程安全子集", "Verilog", 110, 68},
    StandardProfile{"GJB9765-2020", "军用可编程逻辑器件软件编程语言安全子集—VHDL语言篇", "VHDL", 112, 42},
};

constexpr std::array Inventory{
#include "analysis/standard_rule_inventory.inc"
};

constexpr std::array Details{
#include "analysis/standard_rule_details.inc"
};

struct StandardRulePublicId {
    std::string_view clauseId;
    std::string_view publicId;
};

// The official R/A index is explicit for both standards. Keep the mapping
// table-driven: clause letters and nested subitems are not public rule IDs,
// omitted rules keep their index gaps, and the two profiles may legitimately
// reuse the same public ID (for example each profile contains R-2-1).
constexpr std::array PublicIds{
#include "analysis/standard_rule_public_ids.inc"
};

consteval bool isOfficialThreePartPublicId(std::string_view id) {
    if (id.size() < 5 || (id.front() != 'R' && id.front() != 'A') || id[1] != '-')
        return false;
    const auto secondDash = id.find('-', 2);
    if (secondDash == std::string_view::npos || secondDash == 2 ||
        secondDash + 1 == id.size() ||
        id.find('-', secondDash + 1) != std::string_view::npos)
        return false;
    for (auto index = std::size_t{2}; index < secondDash; ++index)
        if (id[index] < '0' || id[index] > '9') return false;
    for (auto index = secondDash + 1; index < id.size(); ++index)
        if (id[index] < '0' || id[index] > '9') return false;
    return true;
}

consteval bool publicIdsHaveOfficialFormat() {
    for (const auto& publicId : PublicIds)
        if (!isOfficialThreePartPublicId(publicId.publicId)) return false;
    return true;
}

static_assert(PublicIds.size() == Inventory.size(),
    "Every observed GJB rule must have one public ID entry");
static_assert(publicIdsHaveOfficialFormat(),
    "Every observed GJB rule must use the official R-X-X/A-X-X public ID format");

constexpr std::array Bindings{
    StandardRuleBinding{"GJB10157-2021", "GJB10157.5.2.16", "VL-DEFPARAM",
        StandardCoverage::Implemented, "检查不允许的 defparam 语句。"},
    StandardRuleBinding{"GJB10157-2021", "GJB10157.9.2.8", "VL-CASEX",
        StandardCoverage::Implemented, "检查 casex 和 casez 语句。"},
    StandardRuleBinding{"GJB9765-2020", "GJB9765.4.12.a", "RTL-NONSYNTHESIZABLE-DELAY",
        StandardCoverage::Partial, "检查非整数实体泛型、空字符串常量和 wait-for 语句；用户定义子类型需要复核。"},
    StandardRuleBinding{"GJB9765-2020", "GJB9765.4.12.c", "VHDL-BUFFER-PORT",
        StandardCoverage::Implemented, "检查 buffer 端口模式。"},
};

std::string normalized(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const unsigned char character : value) {
        if (character == '_' || character == ' ' || character == '-') continue;
        result.push_back(static_cast<char>(std::toupper(character)));
    }
    return result;
}

// One-time read-only O(1) index over all 222 GJB rules (eliminates repeated
// linear scans and per-entry normalized() heap allocations on hot paths).
struct StandardRuleLookupIndex {
    std::unordered_map<std::string_view, const StandardRuleEntry*> inventoryByClause;
    std::unordered_map<std::string_view, std::string_view> publicIdByClause;
    std::unordered_map<std::string_view, const StandardRuleDetail*> detailByExactClause;
    std::unordered_map<std::string, const StandardRuleDetail*> detailByNormClause;
    std::unordered_map<std::string, const StandardRuleDetail*> detailByUniqueNormPublicId;
    std::unordered_map<std::string, const StandardRuleDetail*> detailByProfileAndNormKey;

    StandardRuleLookupIndex() {
        inventoryByClause.reserve(Inventory.size() * 2);
        publicIdByClause.reserve(PublicIds.size() * 2);
        detailByExactClause.reserve(Details.size() * 2);
        detailByNormClause.reserve(Details.size() * 2);
        detailByUniqueNormPublicId.reserve(PublicIds.size() * 2);
        detailByProfileAndNormKey.reserve(Inventory.size() * 4);

        for (const auto& entry : Inventory) {
            inventoryByClause.emplace(entry.clauseId, &entry);
        }
        for (const auto& pub : PublicIds) {
            publicIdByClause.emplace(pub.clauseId, pub.publicId);
        }
        for (const auto& detail : Details) {
            detailByExactClause.emplace(detail.clauseId, &detail);
            detailByNormClause.emplace(normalized(detail.clauseId), &detail);
            const auto pubIt = publicIdByClause.find(detail.clauseId);
            const std::string_view disp = (pubIt != publicIdByClause.end()) ? pubIt->second : detail.clauseId;
            const auto normDisp = normalized(disp);
            auto [it, inserted] = detailByUniqueNormPublicId.emplace(normDisp, &detail);
            if (!inserted) {
                // Ambiguous across profiles (e.g. R-2-1 exists in both GJB10157 & GJB9765)
                it->second = nullptr;
            }
        }
        for (const auto& entry : Inventory) {
            const auto detIt = detailByExactClause.find(entry.clauseId);
            if (detIt == detailByExactClause.end()) continue;
            const std::string prefix = std::string(entry.standardId) + "|";
            detailByProfileAndNormKey.emplace(prefix + normalized(entry.clauseId), detIt->second);
            const auto pubIt = publicIdByClause.find(entry.clauseId);
            const std::string_view disp = (pubIt != publicIdByClause.end()) ? pubIt->second : entry.clauseId;
            detailByProfileAndNormKey.emplace(prefix + normalized(disp), detIt->second);
        }
    }
};

const StandardRuleLookupIndex& ruleIndex() {
    static const StandardRuleLookupIndex index;
    return index;
}

} // namespace

std::span<const StandardProfile> standardProfiles() noexcept { return Profiles; }

std::optional<StandardProfile> findStandardProfile(std::string_view id) noexcept {
    const auto key = normalized(id);
    const auto found = std::find_if(Profiles.begin(), Profiles.end(), [&](const auto& profile) {
        const auto profileKey = normalized(profile.id);
        return key == profileKey || key == normalized(profile.id.substr(0, profile.id.find('-')));
    });
    if (found == Profiles.end()) return std::nullopt;
    return *found;
}

std::span<const StandardRuleEntry> standardRuleInventory() noexcept { return Inventory; }

std::optional<StandardRuleEntry> findStandardRule(std::string_view clauseId) noexcept {
    const auto& idx = ruleIndex();
    const auto it = idx.inventoryByClause.find(clauseId);
    if (it == idx.inventoryByClause.end()) return std::nullopt;
    return *it->second;
}

std::span<const StandardRuleDetail> standardRuleDetails() noexcept { return Details; }

std::string_view standardRuleFactLayer(std::string_view clauseId) noexcept {
    if (clauseId == "GJB9765.4.12.b" || clauseId == "GJB9765.4.12.d") {
        return "时序约束";
    }
    if (clauseId.starts_with("GJB10157.5.1.") || clauseId.starts_with("GJB10157.5.3.") ||
        clauseId.starts_with("GJB10157.5.4.") || clauseId.starts_with("GJB9765.4.1.") ||
        clauseId.starts_with("GJB9765.4.3.") || clauseId.starts_with("GJB9765.4.4.")) {
        return "源码文本";
    }
    if (clauseId.starts_with("GJB10157.6.") || clauseId.starts_with("GJB10157.7.1.") ||
        clauseId.starts_with("GJB10157.7.2.") || clauseId.starts_with("GJB10157.7.3.") ||
        clauseId.starts_with("GJB10157.8.") || clauseId.starts_with("GJB10157.11.") ||
        clauseId == "GJB10157.9.1.1" || clauseId == "GJB10157.9.1.2" ||
        clauseId == "GJB10157.9.4.8" ||
        clauseId.starts_with("GJB9765.4.6.") || clauseId.starts_with("GJB9765.4.9.") ||
        clauseId.starts_with("GJB9765.4.10.") || clauseId == "GJB9765.4.2.f") {
        return "细化网表";
    }
    return "语法 AST";
}

std::pair<std::string_view, std::string_view>
findStandardRuleCodeSnippets(std::string_view clauseId) noexcept {
    struct SnippetEntry {
        std::string_view clauseId;
        std::string_view badCode;
        std::string_view goodCode;
    };
    static constexpr std::array<SnippetEntry, 24> kSnippets{{
        {"GJB10157.5.1.1", "// 缺少文件头版权/作者/日期/功能说明注释\nmodule top(input clk); endmodule",
                           "// File: top.v\n// Author: team\n// Date: 2026-01-01\n// Description: Top module\nmodule top(input clk); endmodule"},
        {"GJB10157.5.2.10", "module top(input wire clk, input wire unused_in, output reg q);\n  always @(posedge clk) q <= 1'b1;\nendmodule",
                            "module top(input wire clk, input wire used_in, output reg q);\n  always @(posedge clk) q <= used_in;\nendmodule"},
        {"GJB10157.5.2.16", "defparam u_sub.WIDTH = 16;",
                            "sub_mod #(.WIDTH(16)) u_sub (.clk(clk));"},
        {"GJB10157.6.2.1", "always @(posedge clk or negedge rst_n) q1 <= d1;\nalways @(posedge clk) if (!rst_n) q2 <= 0;",
                           "always @(posedge clk or negedge rst_n) begin\n  if (!rst_n) begin q1 <= 0; q2 <= 0; end\n  else begin q1 <= d1; q2 <= d2; end\nend"},
        {"GJB10157.6.2.4", "always @(posedge clk) clk_div <= ~clk_div;\nalways @(posedge clk_div) q <= d;",
                           "BUFG u_bufg (.I(clk_div_raw), .O(clk_div));\nalways @(posedge clk_div) q <= d;"},
        {"GJB10157.7.2.1", "always @(*) begin\n  if (en) y = a; // 缺少 else 产生锁存器\nend",
                           "always @(*) begin\n  y = 1'b0;\n  if (en) y = a;\nend"},
        {"GJB10157.7.2.2", "assign a = b & en;\nassign b = a | din; // 纯组合环路",
                           "always @(posedge clk) b <= a | din;\nassign a = b & en;"},
        {"GJB10157.7.3.1", "assign bus = (en1 & en2) ? data : 1'bz;",
                           "always @(posedge clk) oe_q <= en1 & en2;\nassign bus = oe_q ? data : 1'bz;"},
        {"GJB10157.8.1", "wire [7:0] a; wire [3:0] b;\nassign eq = (a == b);",
                         "wire [7:0] a; wire [3:0] b;\nassign eq = (a == {4'b0, b});"},
        {"GJB10157.9.1.1", "always @(posedge clk) q <= a;\nalways @(posedge clk) q <= b; // 多驱动",
                           "always @(posedge clk) q <= sel ? a : b;"},
        {"GJB10157.9.1.2", "reg [7:0] y; wire [15:0] x;\nalways @(posedge clk) y <= x;",
                           "reg [7:0] y; wire [15:0] x;\nalways @(posedge clk) y <= x[7:0];"},
        {"GJB10157.9.1.3", "always @(*) y <= a & b; // 组合块禁用非阻塞赋值",
                           "always @(*) y = a & b;"},
        {"GJB10157.9.1.4", "always @(posedge clk) q = d; // 时序块禁用阻塞赋值",
                           "always @(posedge clk) q <= d;"},
        {"GJB10157.9.2.1", "case (sel)\n  2'b00: y = a;\n  2'b01: y = b;\nendcase // 缺少 default",
                           "case (sel)\n  2'b00: y = a;\n  2'b01: y = b;\n  default: y = 1'b0;\nendcase"},
        {"GJB10157.9.2.8", "casex (cmd)\n  2'b1?: y = a;\nendcase",
                           "case (cmd)\n  2'b10, 2'b11: y = a;\n  default: y = 1'b0;\nendcase"},
        {"GJB10157.10.5", "localparam S0=2'b00, S1=2'b11; // 跳变翻转 2 位",
                          "localparam S0=2'b00, S1=2'b01, S2=2'b11, S3=2'b10; // Gray 码每次仅翻转 1 位"},
        {"GJB10157.11.1", "always @(posedge clk_b) sync1 <= src_a & en_b; // CDC 前禁放组合逻辑",
                          "always @(posedge clk_b) begin sync1 <= src_a; sync2 <= sync1; end"},
        {"GJB10157.11.2", "always @(posedge clk_b) begin sync1 <= src_a; sync2 <= sync1 ^ mask; end",
                          "always @(posedge clk_b) begin sync1 <= src_a; sync2 <= sync1; out_q <= sync2 ^ mask; end"},
        {"GJB10157.11.3", "always @(posedge clk_b) if (en) sync1 <= src_a; // 第一级禁带反馈环路",
                          "always @(posedge clk_b) begin sync1 <= src_a; sync2 <= sync1; end"},
        {"GJB9765.4.2.f", "data_reg <= data_in when en = '1' else data_reg; -- 并发条件锁存器",
                          "process(clk) begin if rising_edge(clk) then if en='1' then data_reg <= data_in; end if; end if; end process;"},
        {"GJB9765.4.8.c", "case sel is\n  when \"00\" => y <= a;\nend case; -- 缺少 when others",
                          "case sel is\n  when \"00\" => y <= a;\n  when others => y <= '0';\nend case;"},
        {"GJB9765.4.9.d.1", "process(clk_b) begin if rising_edge(clk_b) then q <= sig_clk_a; end if; end process;",
                            "process(clk_b) begin if rising_edge(clk_b) then s1 <= sig_clk_a; s2 <= s1; end if; end process;"},
        {"GJB9765.4.11.b", "signal state : state_t; -- 缺少安全综合属性",
                           "signal state : state_t;\nattribute syn_encoding of state : signal is \"safe, onehot\";"},
        {"GJB9765.4.12.c", "port (q : buffer std_logic);",
                           "port (q : out std_logic); -- 改用 out + 内部信号回读"},
    }};
    for (const auto& item : kSnippets) {
        if (item.clauseId == clauseId) return {item.badCode, item.goodCode};
    }
    return {{}, {}};
}

std::string standardRuleDisplayId(std::string_view clauseId) {
    const auto& idx = ruleIndex();
    const auto it = idx.publicIdByClause.find(clauseId);
    if (it != idx.publicIdByClause.end()) return std::string(it->second);
    return std::string(clauseId);
}

const std::vector<StandardRuleExample>& standardRuleExamples() {
    // PDF examples include both code and diagrams. Normalize each pair to a
    // stable review oracle so non-source checks are never reported as passed.
    static const std::vector<StandardRuleExample> examples = [] {
        std::vector<StandardRuleExample> result;
        result.reserve(Details.size());
        for (const auto& detail : Details) {
            result.push_back({std::string(detail.clauseId),
                "正确案例判据：" + std::string(detail.summary),
                "违反案例判据：代码或工程配置未满足“" + std::string(detail.summary) + "”。",
                "依据标准正文及正反例校验规则要求"});
        }
        return result;
    }();
    return examples;
}

const StandardRuleExample* findStandardRuleExample(std::string_view clauseId) noexcept {
    const auto detail = findStandardRuleDetail(clauseId);
    if (!detail) return nullptr;
    static const std::unordered_map<std::string_view, const StandardRuleExample*> byClause = [] {
        std::unordered_map<std::string_view, const StandardRuleExample*> m;
        const auto& examples = standardRuleExamples();
        m.reserve(examples.size() * 2);
        for (const auto& ex : examples) m.emplace(ex.clauseId, &ex);
        return m;
    }();
    const auto it = byClause.find(detail->clauseId);
    return it == byClause.end() ? nullptr : it->second;
}

std::optional<StandardRuleDetail> findStandardRuleDetail(std::string_view clauseId) noexcept {
    const auto& idx = ruleIndex();
    // Fast zero-allocation O(1) hit for canonical clause IDs (hot path)
    if (const auto exact = idx.detailByExactClause.find(clauseId);
        exact != idx.detailByExactClause.end()) {
        return *exact->second;
    }
    const auto key = normalized(clauseId);
    if (const auto normExact = idx.detailByNormClause.find(key);
        normExact != idx.detailByNormClause.end()) {
        return *normExact->second;
    }
    if (const auto pub = idx.detailByUniqueNormPublicId.find(key);
        pub != idx.detailByUniqueNormPublicId.end() && pub->second != nullptr) {
        return *pub->second;
    }
    return std::nullopt;
}

std::optional<StandardRuleDetail> findStandardRuleDetail(
    std::string_view standardId, std::string_view ruleId) noexcept {
    const auto profile = findStandardProfile(standardId);
    if (!profile) return std::nullopt;
    const auto& idx = ruleIndex();
    const std::string composite = std::string(profile->id) + "|" + normalized(ruleId);
    const auto it = idx.detailByProfileAndNormKey.find(composite);
    return it == idx.detailByProfileAndNormKey.end() ? std::nullopt : std::optional<StandardRuleDetail>{*it->second};
}

const StandardRuleExample* findStandardRuleExample(
    std::string_view standardId, std::string_view ruleId) noexcept {
    const auto detail = findStandardRuleDetail(standardId, ruleId);
    if (!detail) return nullptr;
    return findStandardRuleExample(detail->clauseId);
}

std::span<const StandardRuleBinding> standardRuleBindings() noexcept { return Bindings; }

std::string_view standardCoverageName(StandardCoverage coverage) noexcept {
    return coverage == StandardCoverage::Implemented ? "implemented" : "partial";
}

std::string_view standardAssessmentModeName(StandardAssessmentMode mode) noexcept {
    switch (mode) {
    case StandardAssessmentMode::Automated: return "automated";
    case StandardAssessmentMode::ProjectContext: return "project-context";
    case StandardAssessmentMode::ManualReview: return "manual-review";
    }
    return "unknown";
}

} // namespace fpga::analysis
