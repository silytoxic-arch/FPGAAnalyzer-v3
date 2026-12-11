#include "analysis/standard_evaluator_internal.h"
#include "core/platform_path.h"
#include "analysis/rtl_ir.h"
#include "analysis/verilog_naming_declarations.h"
#include "analysis/verilog_header_policy.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fpga::analysis::eval_internal {
void checkVhdlPortlessComponents(AnalysisResult& result, const core::SourceFile& source,
                                 const std::vector<parser::HdlToken>& tokens) {
    // Native 4.2.a has two independent branches. Besides the direct entity
    // port container (0xa4), it walks nodes of type 0x75 and reports each
    // empty 0x7b child through the embedded VLR-010073 path. The shipped
    // VLR-010073 example identifies that child as a component declaration
    // without ports. Keep this adapter bounded to complete declarations.
    for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
        if (lower(tokens[index].text) != "component" ||
            (index > 0 && lower(tokens[index - 1].text) == "end") ||
            tokens[index + 1].kind != parser::HdlTokenKind::Identifier) continue;
        std::size_t end = index + 2;
        while (end + 1 < tokens.size() &&
               !(lower(tokens[end].text) == "end" &&
                 lower(tokens[end + 1].text) == "component")) ++end;
        if (end + 1 >= tokens.size()) continue;

        bool hasPortObject = false;
        for (std::size_t port = index + 2; port + 1 < end; ++port) {
            if (lower(tokens[port].text) != "port" || tokens[port + 1].text != "(") continue;
            std::size_t depth = 1;
            for (std::size_t cursor = port + 2; cursor < end && depth != 0; ++cursor) {
                if (tokens[cursor].text == "(") ++depth;
                else if (tokens[cursor].text == ")") --depth;
                else if (depth == 1 && tokens[cursor].text == ":") {
                    for (std::size_t name = port + 2; name < cursor; ++name) {
                        if (tokens[name].kind == parser::HdlTokenKind::Identifier) {
                            hasPortObject = true;
                            break;
                        }
                    }
                }
            }
            break;
        }
        if (!hasPortObject)
            emit(result, "GJB9765.4.2.a", source,
                 tokens[index + 1].line, tokens[index + 1].column,
                 "组件声明没有输入或输出端口：" + tokens[index + 1].text);
        index = end + 1;
    }
}

void checkVhdlEntityPortDirectionSuffixes(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    for (std::size_t entity = 0; entity + 2 < tokens.size(); ++entity) {
        if (lower(tokens[entity].text) != "entity" ||
            (entity > 0 && lower(tokens[entity - 1].text) == "end") ||
            tokens[entity + 1].kind != parser::HdlTokenKind::Identifier ||
            lower(tokens[entity + 2].text) != "is") continue;

        std::size_t port = entity + 3;
        for (; port + 1 < tokens.size(); ++port) {
            const auto word = lower(tokens[port].text);
            if (word == "generic" && tokens[port + 1].text == "(") {
                const auto genericClose = closeParen(tokens, port + 1);
                if (genericClose == tokens.size()) break;
                port = genericClose;
                continue;
            }
            if (word == "end" || word == "begin" || word == "component" ||
                word == "signal" || word == "constant" || word == "type" ||
                word == "subtype" || word == "function" || word == "procedure") break;
            if (word == "port" && tokens[port + 1].text == "(") break;
        }
        if (port + 1 >= tokens.size() || lower(tokens[port].text) != "port" ||
            tokens[port + 1].text != "(") continue;
        const auto close = closeParen(tokens, port + 1);
        if (close == tokens.size()) continue;

        std::size_t segment = port + 2;
        int nested = 0;
        for (std::size_t end = segment; end <= close; ++end) {
            if (end < close && tokens[end].text == "(") { ++nested; continue; }
            if (end < close && tokens[end].text == ")" && nested > 0) { --nested; continue; }
            if (end < close && (tokens[end].text != ";" || nested != 0)) continue;

            std::size_t colon = segment;
            while (colon < end && tokens[colon].text != ":") ++colon;
            if (colon < end) {
                std::string_view clause;
                std::string_view suffix;
                auto mode = colon + 1;
                while (mode < end) {
                    const auto word = lower(tokens[mode].text);
                    if (word == "in" || word == "out" || word == "inout" ||
                        word == "buffer" || word == "linkage") break;
                    ++mode;
                }
                const auto direction = mode < end ? lower(tokens[mode].text) : "in";
                if (direction == "in") {
                    clause = "GJB9765.4.5.f.22"; suffix = "_in";
                } else if (direction == "out") {
                    clause = "GJB9765.4.5.f.23"; suffix = "_out";
                } else if (direction == "inout") {
                    clause = "GJB9765.4.5.f.24"; suffix = "_inout";
                }
                if (!clause.empty()) {
                    for (auto name = segment; name < colon; ++name) {
                        if (tokens[name].kind != parser::HdlTokenKind::Identifier) continue;
                        const auto word = lower(tokens[name].text);
                        if (word == "signal" || word == "constant" || word == "variable" ||
                            word == "file") continue;
                        if (!word.ends_with(suffix))
                            emit(result, clause, source, tokens[name].line, tokens[name].column,
                                 "端口名称未以方向后缀 " + std::string(suffix) +
                                 " 结束：" + tokens[name].text);
                    }
                }
            }
            segment = end + 1;
        }
        entity = close;
    }
}


std::string_view vhdlNameCategoryName(VhdlNameCategory category) {
    switch (category) {
    case VhdlNameCategory::Signal: return "信号";
    case VhdlNameCategory::Variable: return "变量";
    case VhdlNameCategory::Constant: return "常量";
    case VhdlNameCategory::Type: return "类型";
    case VhdlNameCategory::Subtype: return "子类型";
    case VhdlNameCategory::Entity: return "实体";
    case VhdlNameCategory::Architecture: return "结构体";
    case VhdlNameCategory::Port: return "端口";
    case VhdlNameCategory::Generic: return "泛型";
    }
    return "标识符";
}

std::vector<VhdlNamedObject> collectVhdlNamedObjects(
    const core::SourceFile& source, const std::vector<parser::HdlToken>& tokens) {
    std::vector<VhdlNamedObject> objects;
    std::vector<bool> interfaceToken(tokens.size(), false);
    const auto simple = [&](std::size_t index) {
        if (index >= tokens.size() || tokens[index].text.empty() ||
            (tokens[index].kind != parser::HdlTokenKind::Identifier &&
             tokens[index].kind != parser::HdlTokenKind::Number) ||
            tokens[index].offset >= source.content().size()) return false;
        return source.content()[tokens[index].offset] != '\\';
    };
    const auto addNames = [&](std::size_t begin, std::size_t end,
                              VhdlNameCategory category) {
        for (auto name = begin; name < end; ++name) {
            if (!simple(name) || tokens[name].text == ",") continue;
            const auto word = lower(tokens[name].text);
            if (word == "signal" || word == "constant" || word == "variable" ||
                word == "file") continue;
            objects.push_back({name, category});
        }
    };

    // Native 4.5.b groups direct 0xa4/0xa3 children separately. Prior rule
    // recovery maps these containers to VHDL PORT and GENERIC interfaces.
    // Parse complete interface segments so invalid names such as 1_bad are
    // retained even though the general lexer classifies them as numbers.
    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        const auto word = lower(tokens[i].text);
        if ((word != "port" && word != "generic") || tokens[i + 1].text != "(")
            continue;
        if (i > 0 && lower(tokens[i - 1].text) == "map") continue;
        const auto close = closeParen(tokens, i + 1);
        if (close == tokens.size()) continue;
        for (auto mark = i; mark <= close; ++mark) interfaceToken[mark] = true;
        std::size_t segment = i + 2;
        int depth = 0;
        for (std::size_t end = segment; end <= close; ++end) {
            if (end < close && tokens[end].text == "(") { ++depth; continue; }
            if (end < close && tokens[end].text == ")" && depth > 0) { --depth; continue; }
            if (end < close && (tokens[end].text != ";" || depth != 0)) continue;
            auto colon = segment;
            while (colon < end && tokens[colon].text != ":") ++colon;
            if (colon < end)
                addNames(segment, colon, word == "port" ? VhdlNameCategory::Port
                                                         : VhdlNameCategory::Generic);
            segment = end + 1;
        }
        i = close;
    }

    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        const auto word = lower(tokens[i].text);
        if (word == "entity" && (i == 0 || lower(tokens[i - 1].text) != "end") &&
            i + 2 < tokens.size() && simple(i + 1) && lower(tokens[i + 2].text) == "is") {
            objects.push_back({i + 1, VhdlNameCategory::Entity});
            continue;
        }
        if (word == "architecture" &&
            (i == 0 || lower(tokens[i - 1].text) != "end") &&
            i + 4 < tokens.size() && simple(i + 1) &&
            lower(tokens[i + 2].text) == "of" && lower(tokens[i + 4].text) == "is") {
            objects.push_back({i + 1, VhdlNameCategory::Architecture});
            continue;
        }
        if ((word == "type" || word == "subtype") && i + 2 < tokens.size() &&
            simple(i + 1) && lower(tokens[i + 2].text) == "is") {
            objects.push_back({i + 1, word == "type" ? VhdlNameCategory::Type
                                                       : VhdlNameCategory::Subtype});
            continue;
        }
        VhdlNameCategory category;
        if (word == "signal") category = VhdlNameCategory::Signal;
        else if (word == "variable") category = VhdlNameCategory::Variable;
        else if (word == "constant") category = VhdlNameCategory::Constant;
        else continue;
        if (interfaceToken[i]) continue;
        std::size_t end = i + 1;
        while (end < tokens.size() && tokens[end].text != ";") ++end;
        auto colon = i + 1;
        while (colon < end && tokens[colon].text != ":") ++colon;
        if (colon < end) addNames(i + 1, colon, category);
        i = colon < end ? colon : i;
    }
    return objects;
}

void checkVhdlIdentifierFoundation(AnalysisResult& result,
                                   const core::SourceFile& source,
                                   const std::vector<parser::HdlToken>& tokens) {
    const auto objects = collectVhdlNamedObjects(source, tokens);
    const auto keywordCandidate = [](VhdlNameCategory category) {
        return category == VhdlNameCategory::Signal ||
            category == VhdlNameCategory::Variable ||
            category == VhdlNameCategory::Constant ||
            category == VhdlNameCategory::Type ||
            category == VhdlNameCategory::Subtype ||
            category == VhdlNameCategory::Port ||
            category == VhdlNameCategory::Generic;
    };
    const auto shortIdentifier = [](VhdlNameCategory category) {
        return category == VhdlNameCategory::Signal ||
            category == VhdlNameCategory::Variable ||
            category == VhdlNameCategory::Constant ||
            category == VhdlNameCategory::Type ||
            category == VhdlNameCategory::Port ||
            category == VhdlNameCategory::Generic;
    };

    // Native 4.5.a recursively admits AST 0x77/0x78/0x79/0x0a/0x9f and
    // direct 0xa4/0xa3 children: type, signal, variable, constant, subtype,
    // port and generic names.  Its VHDL dictionary is the exact embedded
    // IEEE 1076-2008 list below.  The binary also carries separately gated
    // Verilog/SystemVerilog/SDF-EDIF/PSL/Windows dictionaries; the published
    // GJB rule requires the VHDL set, so those optional policies are not
    // silently enabled here.  Fold before lookup because VHDL identifiers
    // and reserved words are case-insensitive.
    static const std::set<std::string_view> vhdlKeywords{
        "abs", "access", "after", "alias", "all", "and", "architecture",
        "array", "assert", "assume", "assume_guarantee", "attribute", "begin",
        "block", "body", "buffer", "bus", "case", "component", "configuration",
        "constant", "context", "cover", "default", "disconnect", "downto",
        "else", "elsif", "end", "entity", "exit", "fairness", "file", "for",
        "force", "function", "generate", "generic", "group", "guarded", "if",
        "impure", "in", "inertial", "inout", "is", "label", "library",
        "linkage", "literal", "loop", "map", "mod", "nand", "new", "next",
        "nor", "not", "null", "of", "on", "open", "or", "others", "out",
        "package", "parameter", "port", "postponed", "procedure", "process",
        "property", "protected", "pure", "range", "record", "register", "reject",
        "release", "rem", "report", "restrict", "restrict_guarantee", "return",
        "rol", "ror", "select", "sequence", "severity", "signal", "shared",
        "sla", "sll", "sra", "srl", "strong", "subtype", "then", "to",
        "transport", "type", "unaffected", "units", "until", "use", "variable",
        "vmode", "vprop", "vunit", "wait", "when", "while", "with", "xnor", "xor",
    };
    for (const auto& object : objects) {
        if (!keywordCandidate(object.category)) continue;
        const auto& token = tokens[object.token];
        const auto name = lower(token.text);
        if (!vhdlKeywords.contains(name)) continue;
        emit(result, "GJB9765.4.5.a", source, token.line, token.column,
             "自定义短标识符禁止与 VHDL 关键字重复：" + token.text + "（" +
             std::string(vhdlNameCategoryName(object.category)) + "）");
    }

    // Native 4.5.b builds eight maps for AST 0x78/0x79/0x0a/0x77/0x76/
    // 0x75 and the direct children of 0xa4/0xa3, then performs pairwise set
    // intersections. Those kinds map to the eight categories below. The map
    // keys preserve original spelling; case-only collisions belong to 4.5.d.
    std::map<std::string, std::vector<const VhdlNamedObject*>> byExactName;
    for (const auto& object : objects) {
        if (object.category == VhdlNameCategory::Subtype) continue;
        byExactName[tokens[object.token].text].push_back(&object);
    }
    for (const auto& [name, matches] : byExactName) {
        std::set<VhdlNameCategory> seen;
        for (const auto* object : matches) {
            if (seen.empty()) {
                seen.insert(object->category);
                continue;
            }
            if (seen.contains(object->category)) continue;
            emit(result, "GJB9765.4.5.b", source,
                 tokens[object->token].line, tokens[object->token].column,
                 "不同类型的标识符使用了相同名称：" + name + "（" +
                 std::string(vhdlNameCategoryName(object->category)) + "）");
            seen.insert(object->category);
        }
    }

    // Native 4.5.c lowercases each selected name, requires ASCII a-z in the
    // first byte, permits only a-z/0-9/_ afterwards, and emits independently
    // for a trailing underscore and every repeated underscore. Its recursive
    // collector admits exactly the short-identifier categories above.
    for (const auto& object : objects) {
        if (!shortIdentifier(object.category)) continue;
        const auto& token = tokens[object.token];
        const auto name = lower(token.text);
        if (name.empty()) continue;
        if (name.front() < 'a' || name.front() > 'z')
            emit(result, "GJB9765.4.5.c", source, token.line, token.column,
                 "标识符应以英文字母开头：" + token.text);
        for (std::size_t index = 1; index < name.size(); ++index) {
            const auto character = name[index];
            if (!((character >= 'a' && character <= 'z') ||
                  (character >= '0' && character <= '9') || character == '_'))
                emit(result, "GJB9765.4.5.c", source, token.line,
                     token.column + index,
                     "标识符只能包含字母、数字和下划线：" + token.text);
            if (character == '_' && name[index - 1] == '_')
                emit(result, "GJB9765.4.5.c", source, token.line,
                     token.column + index,
                     "标识符禁止连续使用下划线：" + token.text);
        }
        if (name.back() == '_')
            emit(result, "GJB9765.4.5.c", source, token.line,
                 token.column + name.size() - 1,
                 "标识符末字符禁止使用下划线：" + token.text);
    }

    // Native 4.5.d stores a folded copy beside the original spelling. It
    // reports declaration pairs whose folded names match but originals do
    // not, then applies the same comparison to identifier-use nodes. Keep the
    // source adapter to the recovered declaration kinds; unknown native kind
    // 0x06 remains outside automatic admission.
    std::vector<const VhdlNamedObject*> declarations;
    std::set<std::size_t> declarationTokens;
    for (const auto& object : objects) {
        if (object.category != VhdlNameCategory::Signal &&
            object.category != VhdlNameCategory::Variable &&
            object.category != VhdlNameCategory::Constant &&
            object.category != VhdlNameCategory::Type &&
            object.category != VhdlNameCategory::Subtype) continue;
        declarations.push_back(&object);
        declarationTokens.insert(object.token);
    }
    std::map<std::string, std::vector<const VhdlNamedObject*>> declarationsByFolded;
    for (const auto* declaration : declarations)
        declarationsByFolded[lower(tokens[declaration->token].text)].push_back(declaration);
    for (const auto& [folded, matches] : declarationsByFolded) {
        std::set<std::string> spellings;
        for (const auto* object : matches) {
            const auto& token = tokens[object->token];
            if (spellings.empty() || spellings.contains(token.text)) {
                spellings.insert(token.text);
                continue;
            }
            emit(result, "GJB9765.4.5.d", source, token.line, token.column,
                 "禁止仅用字母大小写区分不同命名：" + token.text);
            spellings.insert(token.text);
        }
    }
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        if (declarationTokens.contains(index) ||
            tokens[index].kind != parser::HdlTokenKind::Identifier) continue;
        const auto found = declarationsByFolded.find(lower(tokens[index].text));
        if (found == declarationsByFolded.end()) continue;
        const bool exact = std::ranges::any_of(found->second, [&](const auto* declaration) {
            return tokens[declaration->token].text == tokens[index].text;
        });
        if (!exact)
            emit(result, "GJB9765.4.5.d", source, tokens[index].line,
                 tokens[index].column,
                 "同一标识符的字母大小写不一致：" + tokens[index].text);
    }
}

void checkVhdlDeclarationPrefixes(AnalysisResult& result,
                                  const core::SourceFile& source,
                                  const std::vector<parser::HdlToken>& tokens) {
    const auto simpleName = [&](std::size_t index) {
        return index < tokens.size() &&
            tokens[index].kind == parser::HdlTokenKind::Identifier &&
            tokens[index].offset < source.content().size() &&
            source.content()[tokens[index].offset] != '\\';
    };
    const auto checkPrefix = [&](std::size_t index, std::string_view clause,
                                 std::string_view prefix, std::string_view kind) {
        if (!simpleName(index)) return;
        const auto name = lower(tokens[index].text);
        if (!name.starts_with(prefix))
            emit(result, clause, source, tokens[index].line, tokens[index].column,
                 std::string(kind) + "名称未以 " + std::string(prefix) +
                 " 开始：" + tokens[index].text);
    };

    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        const auto word = lower(tokens[i].text);
        if (word == "variable") {
            std::size_t end = i + 1;
            while (end < tokens.size() && tokens[end].text != ";") ++end;
            std::size_t colon = i + 1;
            while (colon < end && tokens[colon].text != ":") ++colon;
            if (colon < end) {
                for (auto name = i + 1; name < colon; ++name)
                    if (tokens[name].text != ",")
                        checkPrefix(name, "GJB9765.4.5.f.2", "v", "变量");
                i = colon;
            }
            continue;
        }
        if ((word == "type" || word == "subtype") && i + 2 < tokens.size() &&
            lower(tokens[i + 2].text) == "is") {
            checkPrefix(i + 1,
                word == "type" ? "GJB9765.4.5.f.14" : "GJB9765.4.5.f.15",
                word == "type" ? "t" : "st",
                word == "type" ? "类型" : "子类型");
            continue;
        }
        if (word == "function" && (i == 0 || lower(tokens[i - 1].text) != "end"))
            checkPrefix(i + 1, "GJB9765.4.5.f.16", "f", "函数");
    }
}

void checkVhdlConstantAndDesignUnitNames(AnalysisResult& result,
                                         const core::SourceFile& source,
                                         const std::vector<parser::HdlToken>& tokens) {
    const auto simpleName = [&](std::size_t index) {
        return index < tokens.size() &&
            tokens[index].kind == parser::HdlTokenKind::Identifier &&
            tokens[index].offset < source.content().size() &&
            source.content()[tokens[index].offset] != '\\';
    };
    const auto reportPrefix = [&](std::size_t index, std::string_view clause,
                                  std::string_view prefix, std::string_view kind) {
        if (simpleName(index) && !lower(tokens[index].text).starts_with(prefix))
            emit(result, clause, source, tokens[index].line, tokens[index].column,
                 std::string(kind) + "名称未以 " + std::string(prefix) +
                 " 开始：" + tokens[index].text);
    };
    const auto reportSuffix = [&](std::size_t index, std::string_view clause,
                                  std::string_view suffix, std::string_view kind) {
        if (simpleName(index) && !lower(tokens[index].text).ends_with(suffix))
            emit(result, clause, source, tokens[index].line, tokens[index].column,
                 std::string(kind) + "名称未以 " + std::string(suffix) +
                 " 结束：" + tokens[index].text);
    };

    // Native f.3 reaches object nodes only through declarative containers.
    // VHDL generic/port interface constants are different frontend objects, so
    // keep the lexical adapter outside all complete interface clauses.
    std::vector<bool> interfaceToken(tokens.size(), false);
    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        const auto word = lower(tokens[i].text);
        if ((word != "generic" && word != "port") || tokens[i + 1].text != "(")
            continue;
        const auto close = closeParen(tokens, i + 1);
        if (close == tokens.size()) continue;
        for (auto mark = i; mark <= close; ++mark) interfaceToken[mark] = true;
        i = close;
    }

    // f.8 de-duplicates package names before checking them. Prefer a package
    // declaration location, then a package body/use location, for each folded
    // name so repeated USE clauses do not manufacture duplicate diagnostics.
    std::map<std::string, std::size_t> packageCandidates;
    std::map<std::string, std::size_t> packageDeclarations;
    std::map<std::string, std::size_t> packageBodies;
    for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
        const auto word = lower(tokens[i].text);
        if (word == "package" && (i == 0 || lower(tokens[i - 1].text) != "end")) {
            if (lower(tokens[i + 1].text) == "body" && simpleName(i + 2)) {
                const auto name = lower(tokens[i + 2].text);
                packageBodies.try_emplace(name, i + 2);
                packageCandidates.try_emplace(name, i + 2);
            } else if (simpleName(i + 1) && lower(tokens[i + 2].text) == "is") {
                const auto name = lower(tokens[i + 1].text);
                packageDeclarations.try_emplace(name, i + 1);
                packageCandidates.insert_or_assign(name, i + 1);
            }
        }
        if (word == "use" && simpleName(i + 1) && lower(tokens[i + 1].text) == "work" &&
            i + 3 < tokens.size() &&
            tokens[i + 2].text == "." && simpleName(i + 3)) {
            packageCandidates.try_emplace(lower(tokens[i + 3].text), i + 3);
        }
    }

    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        const auto word = lower(tokens[i].text);
        if (word == "constant" && !interfaceToken[i]) {
            std::size_t end = i + 1;
            while (end < tokens.size() && tokens[end].text != ";") ++end;
            std::size_t colon = i + 1;
            while (colon < end && tokens[colon].text != ":") ++colon;
            if (colon < end) {
                for (auto name = i + 1; name < colon; ++name)
                    if (tokens[name].text != ",")
                        reportPrefix(name, "GJB9765.4.5.f.3", "c", "常量");
                i = colon;
            }
            continue;
        }
        if (word == "entity" && (i == 0 || lower(tokens[i - 1].text) != "end") &&
            i + 2 < tokens.size() && simpleName(i + 1) &&
            lower(tokens[i + 2].text) == "is") {
            reportSuffix(i + 1, "GJB9765.4.5.f.4", "_ent", "实体");
            const auto expected = tokens[i + 1].text + ".vhd";
            const auto actualFile = core::pathToUtf8(source.path().filename());
            if (actualFile != expected)
                emit(result, "GJB9765.4.5.f.5", source, tokens[i + 1].line,
                     tokens[i + 1].column,
                     "实体声明文件名应为 " + expected + "，当前为：" +
                     actualFile);
            continue;
        }
        if (word == "architecture" && (i == 0 || lower(tokens[i - 1].text) != "end") &&
            i + 4 < tokens.size() && lower(tokens[i + 2].text) == "of" &&
            lower(tokens[i + 4].text) == "is")
            reportSuffix(i + 1, "GJB9765.4.5.f.6", "_arc", "结构体");
    }

    for (const auto& [name, index] : packageCandidates) {
        const bool declarationWithBody = packageBodies.contains(name);
        const bool referencedByUse = [&] {
            for (std::size_t i = 0; i + 3 < tokens.size(); ++i)
                if (lower(tokens[i].text) == "use" && simpleName(i + 1) &&
                    lower(tokens[i + 1].text) == "work" && tokens[i + 2].text == "." &&
                    simpleName(i + 3) && lower(tokens[i + 3].text) == name) return true;
            return false;
        }();
        if (declarationWithBody || referencedByUse)
            reportSuffix(index, "GJB9765.4.5.f.8", "_pack", "包");
        const auto declaration = packageDeclarations.find(name);
        if ((declarationWithBody || referencedByUse) &&
            declaration != packageDeclarations.end() &&
            core::pathToUtf8(source.path().stem()) != tokens[declaration->second].text)
            emit(result, "GJB9765.4.5.f.9", source,
                 tokens[declaration->second].line, tokens[declaration->second].column,
                 "包声明文件基名应与包名一致：" + tokens[declaration->second].text);
    }
    for (const auto& [name, index] : packageBodies) {
        // Native f.10 explicitly excludes package bodies sharing a source path
        // with a matching package declaration before checking _body.vhd.
        if (packageDeclarations.contains(name)) continue;
        const auto expected = lower(tokens[index].text) + "_body.vhd";
        const auto actualBodyFile = core::pathToUtf8(source.path().filename());
        if (lower(actualBodyFile) != expected)
            emit(result, "GJB9765.4.5.f.10", source, tokens[index].line,
                 tokens[index].column,
                 "包体文件名应为 " + tokens[index].text + "_body.vhd，当前为：" +
                 actualBodyFile);
    }
}

std::string nativeVhdlSignalBase(std::string_view name) {
    const auto underscore = name.find('_');
    return lower(std::string{name.substr(0, underscore)});
}

void checkVhdlSemanticSignalNames(AnalysisResult& result,
                                  const core::SourceFile& source,
                                  const std::vector<parser::HdlToken>& tokens) {
    const auto units = parser::parseDesignUnits(source);
    const auto timing = parser::extractTimingInfo(source);
    for (const auto& timingUnit : timing) {
        const auto unit = std::ranges::find_if(units, [&](const auto& candidate) {
            return candidate.kind == timingUnit.kind &&
                lower(candidate.name) == lower(timingUnit.designUnit);
        });
        if (unit == units.end()) continue;
        std::set<std::string> reportedClocks;
        for (const auto& clock : timingUnit.clocks) {
            const auto clockName = lower(clock.signal);
            const auto port = std::ranges::find_if(unit->ports, [&](const auto& candidate) {
                return lower(candidate.name) == clockName;
            });
            if (port == unit->ports.end() || !reportedClocks.insert(clockName).second)
                continue;
            if (!clockName.starts_with("clk_"))
                emit(result, "GJB9765.4.5.f.26", source,
                     port->location.line, port->location.column,
                     "实际时钟端口名称未以 clk_ 开始：" + port->name);
        }

        std::set<std::string> reportedLowActive;
        for (const auto& reset : timingUnit.resets) {
            if (!reset.activeLowObserved) continue;
            const auto resetName = lower(reset.signal);
            if (!reportedLowActive.insert(resetName).second || resetName.ends_with("_n"))
                continue;
            emit(result, "GJB9765.4.5.f.28", source,
                 reset.location.line, reset.location.column,
                 "低有效信号名称未以 _n 结束：" + reset.signal);
        }
    }

    std::vector<std::size_t> archStarts;
    for (std::size_t token = 0; token < tokens.size(); ++token) {
        if (ir::asciiEqualInsensitive(tokens[token].text, "architecture") &&
            (token == 0 || !ir::asciiEqualInsensitive(tokens[token - 1].text, "end")))
            archStarts.push_back(token);
    }
    std::map<std::size_t, std::set<std::string>> namedValuesByArch;
    static const std::set<std::string> emptyNamedValues;
    const auto nativeNamedAssignmentValues = [&](std::size_t process) -> const std::set<std::string>& {
        auto archIt = std::upper_bound(archStarts.begin(), archStarts.end(), process);
        if (archIt == archStarts.begin()) return emptyNamedValues;
        const std::size_t architecture = *std::prev(archIt);
        if (const auto cached = namedValuesByArch.find(architecture); cached != namedValuesByArch.end()) {
            return cached->second;
        }
        auto& result = namedValuesByArch[architecture];
        if (architecture == tokens.size() || architecture + 3 >= tokens.size() ||
            !ir::asciiEqualInsensitive(tokens[architecture + 2].text, "of")) return result;

        const auto entityName = lower(tokens[architecture + 3].text);
        std::size_t entity = tokens.size();
        for (std::size_t token = 0; token + 1 < architecture; ++token) {
            if (lower(tokens[token].text) == "entity" &&
                (token == 0 || lower(tokens[token - 1].text) != "end") &&
                lower(tokens[token + 1].text) == entityName) entity = token;
        }
        if (entity != tokens.size()) {
            std::size_t entityEnd = architecture;
            for (auto token = entity + 2; token < architecture; ++token) {
                if (lower(tokens[token].text) != "end") continue;
                const auto following = token + 1 < architecture ?
                    lower(tokens[token + 1].text) : std::string{};
                if (following == "entity" || following == entityName ||
                    tokens[token + 1].text == ";") {
                    entityEnd = token;
                    break;
                }
            }
            for (auto token = entity + 2; token + 1 < entityEnd; ++token) {
                if (lower(tokens[token].text) != "generic" ||
                    tokens[token + 1].text != "(") continue;
                const auto close = closeParen(tokens, token + 1);
                if (close == tokens.size() || close >= entityEnd) continue;
                auto segment = token + 2;
                int depth = 0;
                for (auto item = segment; item <= close; ++item) {
                    if (tokens[item].text == "(") ++depth;
                    else if (tokens[item].text == ")" && depth > 0) --depth;
                    if (item != close && (tokens[item].text != ";" || depth != 0))
                        continue;
                    auto colon = segment;
                    while (colon < item && tokens[colon].text != ":") ++colon;
                    for (auto name = segment; name < colon; ++name)
                        if (tokens[name].kind == parser::HdlTokenKind::Identifier &&
                            tokens[name].text != ",") result.insert(lower(tokens[name].text));
                    segment = item + 1;
                }
                token = close;
            }
        }

        std::size_t declarationEnd = process;
        int subprogramDepth = 0;
        for (auto token = architecture + 4; token < process; ++token) {
            const auto word = lower(tokens[token].text);
            if (word == "end" && token + 1 < process &&
                (lower(tokens[token + 1].text) == "function" ||
                 lower(tokens[token + 1].text) == "procedure")) {
                if (subprogramDepth > 0) --subprogramDepth;
                ++token;
                continue;
            }
            if ((word == "function" || word == "procedure") &&
                (token == 0 || lower(tokens[token - 1].text) != "end")) {
                ++subprogramDepth;
                continue;
            }
            if (word == "begin" && subprogramDepth == 0) {
                declarationEnd = token;
                break;
            }
        }
        for (auto token = architecture + 4; token < declarationEnd; ++token) {
            const auto word = lower(tokens[token].text);
            if (word == "constant") {
                auto finish = token + 1;
                while (finish < declarationEnd && tokens[finish].text != ";") ++finish;
                auto colon = token + 1;
                while (colon < finish && tokens[colon].text != ":") ++colon;
                for (auto name = token + 1; name < colon; ++name)
                    if (tokens[name].kind == parser::HdlTokenKind::Identifier)
                        result.insert(lower(tokens[name].text));
                token = finish;
                continue;
            }
            if (word == "type" && token + 3 < declarationEnd &&
                lower(tokens[token + 2].text) == "is" &&
                tokens[token + 3].text == "(") {
                const auto close = closeParen(tokens, token + 3);
                if (close == tokens.size() || close >= declarationEnd) continue;
                for (auto literal = token + 4; literal < close; ++literal)
                    if (tokens[literal].kind == parser::HdlTokenKind::Identifier &&
                        tokens[literal].text != ",")
                        result.insert(lower(tokens[literal].text));
                token = close;
            }
        }
        return result;
    };
    const auto hasDirectSupportedAssignment =
        [&](std::size_t begin, std::size_t end,
            const std::set<std::string>& namedValues) {
        int structuredDepth = 0;
        for (auto token = begin; token + 1 < end; ++token) {
            const auto word = lower(tokens[token].text);
            if (word == "end" && token + 1 < end) {
                const auto ended = lower(tokens[token + 1].text);
                if ((ended == "if" || ended == "case" || ended == "loop") &&
                    structuredDepth > 0) {
                    --structuredDepth;
                    ++token;
                    continue;
                }
            }
            if (word == "if" || word == "case" || word == "loop") {
                ++structuredDepth;
                continue;
            }
            if (structuredDepth != 0) continue;
            const bool splitAssignment = token + 1 < end &&
                (tokens[token].text == "<" || tokens[token].text == ":") &&
                tokens[token + 1].text == "=";
            if (tokens[token].text != "<=" && tokens[token].text != ":=" &&
                !splitAssignment) continue;
            const auto rhs = token + (splitAssignment ? 2 : 1);
            if (rhs >= end) continue;
            const bool scalarLiteral = rhs + 2 < end &&
                tokens[rhs].text == "'" &&
                (tokens[rhs + 1].kind == parser::HdlTokenKind::Number ||
                 tokens[rhs + 1].kind == parser::HdlTokenKind::Identifier) &&
                tokens[rhs + 2].text == "'";
            const bool compactScalarLiteral = rhs + 1 < end &&
                tokens[rhs].text == "'" &&
                tokens[rhs + 1].kind == parser::HdlTokenKind::Number &&
                tokens[rhs + 1].text.ends_with("'");
            const auto scalarEnd = scalarLiteral ? rhs + 3 :
                (compactScalarLiteral ? rhs + 2 : rhs + 1);
            const bool directLiteral =
                (tokens[rhs].kind == parser::HdlTokenKind::Number ||
                 tokens[rhs].kind == parser::HdlTokenKind::String || scalarLiteral ||
                 compactScalarLiteral) &&
                scalarEnd < end && tokens[scalarEnd].text == ";";
            const bool namedValue = tokens[rhs].kind == parser::HdlTokenKind::Identifier &&
                namedValues.contains(lower(tokens[rhs].text)) &&
                rhs + 1 < end && tokens[rhs + 1].text == ";";
            if (directLiteral || namedValue) return true;
        }
        return false;
    };
    const auto conditionHasNativeRelation = [&](std::size_t begin, std::size_t end) {
        bool identifier = false;
        for (auto token = begin; token < end; ++token) {
            const auto word = lower(tokens[token].text);
            if (tokens[token].kind == parser::HdlTokenKind::Identifier) {
                if (word == "not" || word == "and" || word == "or") continue;
                if ((token + 1 < end && tokens[token + 1].text == "(") ||
                    (token + 1 < end && tokens[token + 1].text == "'")) return false;
                identifier = true;
                continue;
            }
            if (tokens[token].kind == parser::HdlTokenKind::Number) {
                if (word != "0" && word != "1" && word != "0'" && word != "1'")
                    return false;
                continue;
            }
            if (tokens[token].text == "(" || tokens[token].text == ")" ||
                tokens[token].text == "=" || tokens[token].text == "'") continue;
            return false;
        }
        return identifier;
    };
    std::set<std::pair<std::size_t, std::string>> reportedFallingControls;
    for (std::size_t process = 0; process < tokens.size(); ++process) {
        if (!ir::asciiEqualInsensitive(tokens[process].text, "process") ||
            (process > 0 && ir::asciiEqualInsensitive(tokens[process - 1].text, "end"))) continue;
        const auto processEnd = vhdlEndConstruct(tokens, process, tokens.size(), "process");
        const auto& namedValues = nativeNamedAssignmentValues(process);
        for (auto branch = process + 1; branch < processEnd; ++branch) {
            if (!ir::asciiEqualInsensitive(tokens[branch].text, "if")) continue;
            const auto thenToken = vhdlThenToken(tokens, branch + 1, processEnd);
            if (thenToken == processEnd) continue;
            const auto branchEnd = vhdlNextBranchBoundary(
                tokens, thenToken + 1, processEnd);
            auto nestedIf = thenToken + 1;
            while (nestedIf < branchEnd && tokens[nestedIf].text == ";") ++nestedIf;
            if (nestedIf >= branchEnd || !ir::asciiEqualInsensitive(tokens[nestedIf].text, "if")) continue;
            const auto nestedThen = vhdlThenToken(tokens, nestedIf + 1, branchEnd);
            if (nestedThen == branchEnd ||
                !conditionHasNativeRelation(nestedIf + 1, nestedThen)) continue;
            const auto nestedBranchEnd = vhdlNextBranchBoundary(
                tokens, nestedThen + 1, branchEnd);
            if (!hasDirectSupportedAssignment(
                    nestedThen + 1, nestedBranchEnd, namedValues)) continue;
            for (auto token = branch + 1; token + 3 < thenToken; ++token) {
                if (!ir::asciiEqualInsensitive(tokens[token].text, "falling_edge") ||
                    tokens[token + 1].text != "(" ||
                    tokens[token + 2].kind != parser::HdlTokenKind::Identifier ||
                    tokens[token + 3].text != ")") continue;
                const auto name = lower(tokens[token + 2].text);
                if (name.ends_with("_n") ||
                    !reportedFallingControls.emplace(tokens[token + 2].line, name).second)
                    continue;
                emit(result, "GJB9765.4.5.f.28", source,
                     tokens[token + 2].line, tokens[token + 2].column,
                     "低有效信号名称未以 _n 结束：" + tokens[token + 2].text);
            }
        }
        process = processEnd > process ? processEnd : process;
    }

    const auto simple = [&](std::size_t index) {
        return index < tokens.size() &&
            tokens[index].kind == parser::HdlTokenKind::Identifier &&
            tokens[index].offset < source.content().size() &&
            source.content()[tokens[index].offset] != '\\';
    };
    unsigned architectureDepth = 0;
    unsigned processDepth = 0;
    unsigned subprogramDepth = 0;
    bool architectureBody = false;
    std::string architectureName;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const auto word = lower(tokens[i].text);
        if (word == "end" && i + 1 < tokens.size()) {
            const auto ended = lower(tokens[i + 1].text);
            if (ended == "process" && processDepth) --processDepth;
            else if ((ended == "function" || ended == "procedure") && subprogramDepth)
                --subprogramDepth;
            else if (architectureDepth && !processDepth && !subprogramDepth &&
                     (ended == "architecture" || ended == architectureName)) {
                --architectureDepth;
                architectureBody = false;
                architectureName.clear();
            }
            continue;
        }
        if (word == "architecture" && (i == 0 || lower(tokens[i - 1].text) != "end")) {
            ++architectureDepth;
            architectureName = i + 1 < tokens.size() ? lower(tokens[i + 1].text) : "";
            architectureBody = false;
            continue;
        }
        if (!architectureDepth) continue;
        if (word == "begin" && processDepth == 0 && subprogramDepth == 0)
            architectureBody = true;
        if (word == "process" && (i == 0 || lower(tokens[i - 1].text) != "end")) {
            ++processDepth;
            continue;
        }
        if ((word == "function" || word == "procedure") &&
            (i == 0 || lower(tokens[i - 1].text) != "end")) {
            ++subprogramDepth;
            continue;
        }
        if (tokens[i].text != "<=" || i == 0 || !simple(i - 1)) continue;
        std::size_t rhs = i + 1;
        const bool inverter = rhs < tokens.size() && lower(tokens[rhs].text) == "not";
        if (inverter) ++rhs;
        if (!simple(rhs) || rhs + 1 >= tokens.size() || tokens[rhs + 1].text != ";")
            continue;
        if (!inverter && (!architectureBody || processDepth || subprogramDepth))
            continue;
        const auto& destination = tokens[i - 1];
        const auto& sourceName = tokens[rhs];
        if (nativeVhdlSignalBase(destination.text) == nativeVhdlSignalBase(sourceName.text))
            continue;
        emit(result, "GJB9765.4.5.f.29", source,
             destination.line, destination.column,
             std::string(inverter ? "反相" : "缓冲") +
                 "赋值两端的信号基名不同：" + destination.text + " / " +
                 sourceName.text);
    }
}

void checkVhdlStatementLabelSuffixes(AnalysisResult& result,
                                     const core::SourceFile& source,
                                     const std::vector<parser::HdlToken>& tokens) {
    const auto report = [&](std::size_t label, std::string_view clause,
                            std::string_view suffix, std::string_view kind) {
        if (tokens[label].kind != parser::HdlTokenKind::Identifier ||
            tokens[label].offset >= source.content().size() ||
            source.content()[tokens[label].offset] == '\\') return;
        if (!lower(tokens[label].text).ends_with(suffix))
            emit(result, clause, source, tokens[label].line, tokens[label].column,
                 std::string(kind) + "标号未以 " + std::string(suffix) +
                 " 结束：" + tokens[label].text);
    };
    for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
        if (tokens[i].kind != parser::HdlTokenKind::Identifier ||
            tokens[i + 1].text != ":") continue;
        const auto construct = lower(tokens[i + 2].text);
        if (construct == "block") {
            report(i, "GJB9765.4.5.f.18", "_block", "块");
            continue;
        }
        if (construct == "process" ||
            (construct == "postponed" && i + 3 < tokens.size() &&
             lower(tokens[i + 3].text) == "process")) {
            report(i, "GJB9765.4.5.f.20", "_proc", "进程");
            continue;
        }
        if (construct != "for" && construct != "if" && construct != "case") continue;
        int depth = 0;
        for (auto cursor = i + 3; cursor < tokens.size(); ++cursor) {
            if (tokens[cursor].text == "(") ++depth;
            else if (tokens[cursor].text == ")" && depth > 0) --depth;
            if (depth == 0 && lower(tokens[cursor].text) == "generate") {
                report(i, "GJB9765.4.5.f.19", "_gen", "generate");
                break;
            }
            if (depth == 0 && tokens[cursor].text == ";") break;
        }
    }
}

// Independent, conservative source admission. This is not the complete native
// frontend: preprocessing, escaped names, malformed/nested declarations and
// duplicate module bindings remain review-required. Use the module KEYWORD's
// physical line, not a possibly multiline module name or a comment match.
void configuredVerilogHeaderChecks(AnalysisResult& result, const core::SourceFile& source,
                                   const std::vector<parser::HdlToken>& tokens,
                                   const VerilogHeaderPolicy& policy) {
    if (policy.requirements.empty()) return;
    if (!parser::checkSyntax(source).empty()) return;
    const auto word = [&](std::size_t i, std::string_view text) {
        return i < tokens.size() && tokens[i].kind == parser::HdlTokenKind::Identifier &&
            tokens[i].text == text && tokens[i].offset < source.content().size() &&
            source.content()[tokens[i].offset] != '\\';
    };
    std::vector<std::pair<std::size_t, std::size_t>> modules;
    std::optional<std::pair<std::size_t, std::size_t>> current;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i].text == "`" || word(i, "package") || word(i, "interface") ||
            word(i, "class") || word(i, "program")) return;
        if (word(i, "module")) {
            if (current) return;
            auto name = i + 1;
            if (word(name, "automatic") || word(name, "static")) ++name;
            if (name + 1 >= tokens.size() || !verilog_shape_detail::simple(tokens[name]) ||
                source.content()[tokens[name].offset] == '\\' ||
                (tokens[name + 1].text != "(" && tokens[name + 1].text != "#" &&
                 tokens[name + 1].text != ";")) return;
            current = std::pair{i, name};
        } else if (word(i, "endmodule")) {
            if (!current) return;
            modules.push_back(*current);
            current.reset();
        }
    }
    if (current) return;
    for (const auto& [start, name] : modules) {
        const auto moduleName = tokens[name].text;
        const auto bindings = std::ranges::count_if(result.structure, [&](const auto& unit) {
            return unit.kind == parser::DesignUnitKind::VerilogModule && unit.name == moduleName;
        });
        if (bindings != 1) continue;
        const auto checked = evaluateVerilogHeaderPolicy(source, tokens[start].line, policy);
        if (checked.status != VerilogHeaderPolicyStatus::Complete) continue;
        if (!checked.missingHeader && checked.missingKeywords.empty()) continue;
        std::string message = checked.missingHeader ?
            "文件缺少头部注释" : "文件头部注释中缺少\"";
        if (!checked.missingHeader) {
            for (std::size_t i = 0; i < checked.missingKeywords.size(); ++i) {
                if (i) message += "、";
                message += checked.missingKeywords[i];
            }
            message += "\"的注释声明";
        }
        // The native record stores the module physical line but no column.
        emit(result, "GJB10157.5.1.1", source, tokens[start].line, 1,
             std::move(message));
    }
}

void configuredVhdlHeaderChecks(AnalysisResult& result, const core::SourceFile& source,
                                const std::vector<parser::HdlToken>& tokens,
                                const VerilogHeaderPolicy& policy) {
    if (policy.requirements.empty()) return;
    if (!parser::checkSyntax(source).empty()) return;
    const auto declaration = std::ranges::find_if(tokens, [](const auto& token) {
        if (token.kind != parser::HdlTokenKind::Identifier) return false;
        const auto text = lower(token.text);
        return text == "library" || text == "use" || text == "entity";
    });
    if (declaration == tokens.end()) return;
    const auto checked = evaluateVhdlHeaderPolicy(source, declaration->line, policy);
    if (checked.status != VerilogHeaderPolicyStatus::Complete) return;
    if (!checked.missingHeader && checked.missingKeywords.empty()) return;
    const bool documentedCommentFallback = policy.requirements.size() == 1 &&
        policy.requirements.front().keyword == "--";
    std::string message = documentedCommentFallback ?
        "文件开头缺少规则要求的 VHDL 英文注释" : checked.missingHeader ?
        "文件首个设计单元前没有非空物理行，未满足显式文件头策略" :
        "显式文件头策略缺少关键字：";
    if (documentedCommentFallback) {
        emit(result, "GJB9765.4.13.a", source, declaration->line, declaration->column,
             std::move(message));
        return;
    }
    for (std::size_t i = 0; i < checked.missingKeywords.size(); ++i) {
        if (i) message += "、";
        message += checked.missingKeywords[i];
    }
    emit(result, "GJB9765.4.13.a", source, declaration->line, declaration->column,
         std::move(message));
}

std::vector<std::pair<std::string, core::SourceLocation>> declaredNames(
    const AnalysisResult& result, const core::SourceFile& source) {
    std::vector<std::pair<std::string, core::SourceLocation>> names;
    for (const auto& unit : result.structure) {
        if (unit.location.file.lexically_normal() != source.path().lexically_normal()) continue;
        names.emplace_back(unit.name, unit.location);
        for (const auto& port : unit.ports) names.emplace_back(port.name, port.location);
        for (const auto& parameter : unit.parameters) names.emplace_back(parameter.name, parameter.location);
        for (const auto& instance : unit.instances) names.emplace_back(instance.name, instance.location);
    }
    return names;
}

void caseOnlyDeclarationChecks(AnalysisResult& result, const core::SourceFile& source,
                               const std::vector<parser::HdlToken>& tokens,
                               const VerilogNamingShapeScan& scan,
                               const std::map<std::string,std::size_t>& moduleMultiplicity) {
    std::map<std::size_t, const VerilogNamingShapeDeclaration*> declarations;
    for (const auto& declaration : scan.declarations) {
        if (declaration.subject == VerilogNamingShapeSubject::Function ||
            declaration.subject == VerilogNamingShapeSubject::Unsupported) continue;
        declarations.emplace(declaration.tokenIndex, &declaration);
    }
    bool inModule = false;
    std::map<std::string, std::string> seen;
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        if (tokens[index].text == "module") {
            inModule = true;
            seen.clear();
        } else if (tokens[index].text == "endmodule") {
            inModule = false;
            seen.clear();
        }
        if (!inModule) continue;
        const auto found = declarations.find(index);
        if (found == declarations.end()) continue;
        const auto& declaration = *found->second;
        const auto owner = moduleMultiplicity.find(declaration.moduleName);
        if (owner == moduleMultiplicity.end() || owner->second != 1) continue;
        const auto& name = declaration.normalizedName;
        const auto key = lower(name);
        const auto prior = seen.find(key);
        if (prior != seen.end() && prior->second != name)
            emit(result, "GJB10157.5.2.6", source, tokens[index].line, 1,
                 "禁止仅使用大小写区分命名" + name + "和" + prior->second);
        else if (prior == seen.end()) seen.emplace(key, name);
    }
}

void checkVhdlUnsynthesizableConstructs(AnalysisResult& result,
                                        const core::SourceFile& source,
                                        const std::vector<parser::HdlToken>& tokens) {
    const auto knownNonIntegerGenericType = [](std::string_view type) {
        static constexpr std::array names{
            std::string_view{"bit"}, std::string_view{"bit_vector"},
            std::string_view{"boolean"}, std::string_view{"character"},
            std::string_view{"real"}, std::string_view{"signed"},
            std::string_view{"std_logic"}, std::string_view{"std_logic_vector"},
            std::string_view{"std_ulogic"}, std::string_view{"std_ulogic_vector"},
            std::string_view{"string"}, std::string_view{"time"},
            std::string_view{"ufixed"}, std::string_view{"unsigned"},
            std::string_view{"sfixed"}
        };
        return std::ranges::find(names, type) != names.end();
    };

    for (std::size_t i = 0; i + 3 < tokens.size(); ++i) {
        if (lower(tokens[i].text) != "entity" ||
            lower(tokens[i + 2].text) != "is") continue;
        for (std::size_t j = i + 3; j + 1 < tokens.size(); ++j) {
            const auto word = lower(tokens[j].text);
            if (word == "port" || word == "end" || word == "architecture") break;
            if (word != "generic" || tokens[j + 1].text != "(") continue;
            std::size_t depth = 1;
            bool declarationStart = true;
            for (std::size_t k = j + 2; k < tokens.size() && depth > 0; ++k) {
                if (tokens[k].text == "(") { ++depth; continue; }
                if (tokens[k].text == ")") { --depth; continue; }
                if (depth != 1) continue;
                if (tokens[k].text == ";") { declarationStart = true; continue; }
                if (tokens[k].text != ":" || !declarationStart || k + 1 >= tokens.size()) continue;
                declarationStart = false;
                const auto type = lower(tokens[k + 1].text);
                if (knownNonIntegerGenericType(type))
                    emit(result, "GJB9765.4.12.a", source, tokens[k + 1].line,
                         tokens[k + 1].column,
                         "非整型 generic 不可综合：" + type);
            }
            break;
        }
    }

    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const auto word = lower(tokens[i].text);
        if (word == "wait" && i + 1 < tokens.size() &&
            lower(tokens[i + 1].text) == "for") {
            emit(result, "GJB9765.4.12.a", source, tokens[i].line, tokens[i].column,
                 "wait for 语句不可综合");
            continue;
        }
        if (word != "constant") continue;
        auto end = i + 1;
        while (end < tokens.size() && tokens[end].text != ";") ++end;
        if (end == tokens.size()) continue;
        auto initializer = i + 1;
        while (initializer < end && tokens[initializer].text != ":=") ++initializer;
        if (initializer + 2 == end &&
            tokens[initializer + 1].kind == parser::HdlTokenKind::String &&
            tokens[initializer + 1].text == "\"\"") {
            emit(result, "GJB9765.4.12.a", source,
                 tokens[initializer + 1].line, tokens[initializer + 1].column,
                 "空字符串常量不可综合");
        }
        i = end;
    }
}

std::optional<std::string> nativeForbiddenVerilogType(std::string_view text) {
    static constexpr std::array forbidden{
        std::string_view{"time"}, std::string_view{"realtime"},
        std::string_view{"tri0"}, std::string_view{"tri1"},
        std::string_view{"triand"}, std::string_view{"trior"},
        std::string_view{"trireg"}, std::string_view{"real"},
        std::string_view{"supply0"}, std::string_view{"supply1"},
        std::string_view{"uwire"}, std::string_view{"wand"},
        std::string_view{"wor"},
    };
    const auto word = lower(std::string(text));
    if (std::ranges::find(forbidden, word) == forbidden.end()) return std::nullopt;
    return word;
}

bool verilogDeclarationQualifier(std::string_view text) {
    static constexpr std::array qualifiers{
        std::string_view{"parameter"}, std::string_view{"localparam"},
        std::string_view{"input"}, std::string_view{"output"},
        std::string_view{"inout"}, std::string_view{"ref"},
        std::string_view{"wire"}, std::string_view{"reg"},
        std::string_view{"integer"}, std::string_view{"tri"},
        std::string_view{"logic"}, std::string_view{"bit"},
        std::string_view{"byte"}, std::string_view{"shortint"},
        std::string_view{"int"}, std::string_view{"longint"},
        std::string_view{"signed"}, std::string_view{"unsigned"},
        std::string_view{"var"}, std::string_view{"const"},
        std::string_view{"automatic"}, std::string_view{"static"},
        std::string_view{"type"},
    };
    const auto word = lower(std::string(text));
    return std::ranges::find(qualifiers, word) != qualifiers.end() ||
           nativeForbiddenVerilogType(word).has_value();
}

const parser::HdlToken* verilogDeclaredName(
    const std::vector<parser::HdlToken>& tokens, std::size_t begin, std::size_t end) {
    int paren = 0;
    int bracket = 0;
    int brace = 0;
    for (auto i = begin; i < end; ++i) {
        const auto& token = tokens[i];
        if (token.text == "(") { ++paren; continue; }
        if (token.text == ")") { if (paren > 0) --paren; continue; }
        if (token.text == "[") { ++bracket; continue; }
        if (token.text == "]") { if (bracket > 0) --bracket; continue; }
        if (token.text == "{") { ++brace; continue; }
        if (token.text == "}") { if (brace > 0) --brace; continue; }
        if (paren != 0 || bracket != 0 || brace != 0) continue;
        if (token.text == "=") break;
        if (token.kind == parser::HdlTokenKind::Identifier &&
            !verilogDeclarationQualifier(token.text)) return &token;
    }
    return nullptr;
}

enum class VerilogDeclarationListKind { Parameter, Port, Body };

void checkNativeVerilogDeclarationList(
    AnalysisResult& result, const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens, std::size_t begin,
    std::size_t end, VerilogDeclarationListKind kind) {
    std::optional<std::string> inheritedForbidden;
    bool inheritedLocalparam = false;
    std::size_t segment = begin;
    int paren = 0;
    int bracket = 0;
    int brace = 0;
    const auto inspect = [&](std::size_t first, std::size_t last) {
        if (kind == VerilogDeclarationListKind::Body) {
            for (auto i = first; i < last; ++i) {
                if (tokens[i].kind != parser::HdlTokenKind::Identifier) continue;
                const auto firstWord = lower(tokens[i].text);
                if (firstWord == "typedef" || firstWord == "nettype") return;
                break;
            }
        }
        bool localparam = inheritedLocalparam;
        auto forbidden = inheritedForbidden;
        bool declaration = kind != VerilogDeclarationListKind::Body ||
                           localparam || forbidden.has_value();
        int nestedParen = 0;
        int nestedBracket = 0;
        int nestedBrace = 0;
        for (auto i = first; i < last; ++i) {
            const auto& token = tokens[i];
            if (token.text == "(") { ++nestedParen; continue; }
            if (token.text == ")") { if (nestedParen > 0) --nestedParen; continue; }
            if (token.text == "[") { ++nestedBracket; continue; }
            if (token.text == "]") { if (nestedBracket > 0) --nestedBracket; continue; }
            if (token.text == "{") { ++nestedBrace; continue; }
            if (token.text == "}") { if (nestedBrace > 0) --nestedBrace; continue; }
            if (nestedParen != 0 || nestedBracket != 0 || nestedBrace != 0) continue;
            if (token.text == "=") break;
            const auto word = lower(token.text);
            if (word == "localparam") {
                declaration = true;
                localparam = true;
                forbidden.reset();
            } else if (word == "parameter") {
                declaration = true;
                localparam = false;
                forbidden.reset();
            } else if (word == "input" || word == "output" || word == "inout" || word == "ref") {
                declaration = true;
                localparam = false;
                forbidden.reset();
            } else if (const auto recovered = nativeForbiddenVerilogType(word)) {
                declaration = true;
                forbidden = recovered;
            } else if (word == "wire" || word == "reg" || word == "integer" || word == "tri" ||
                       word == "logic" || word == "bit" || word == "byte" ||
                       word == "shortint" || word == "int" || word == "longint" || word == "type") {
                forbidden.reset();
            }
        }
        if (!declaration) return;
        inheritedLocalparam = localparam;
        inheritedForbidden = forbidden;
        const auto* name = verilogDeclaredName(tokens, first, last);
        if (!name) return;
        const auto reportedType = localparam ? std::string{"localparam"} :
                                  forbidden.value_or(std::string{});
        if (reportedType.empty()) return;
        const auto message = localparam
            ? "禁止使用除reg、wire、integer、tri和parameter之外的数据类型，" +
                  name->text + "是localparam类型违反."
            : "禁止使用除reg、wire、integer、tri和parameter之外的数据类型，信号" +
                  name->text + "是" + reportedType + "类型违反.";
        // The native record carries the candidate's physical line but no column.
        emit(result, "GJB10157.5.2.8", source, name->line, 1, message);
    };

    for (auto i = begin; i <= end; ++i) {
        if (i == end || (tokens[i].text == "," && paren == 0 && bracket == 0 && brace == 0)) {
            inspect(segment, i);
            segment = i + 1;
            continue;
        }
        if (tokens[i].text == "(") ++paren;
        else if (tokens[i].text == ")" && paren > 0) --paren;
        else if (tokens[i].text == "[") ++bracket;
        else if (tokens[i].text == "]" && bracket > 0) --bracket;
        else if (tokens[i].text == "{") ++brace;
        else if (tokens[i].text == "}" && brace > 0) --brace;
    }
}

void checkNativeVerilogForbiddenTypes(AnalysisResult& result,
                                      const core::SourceFile& source,
                                      const std::vector<parser::HdlToken>& tokens) {
    for (std::size_t module = 0; module < tokens.size(); ++module) {
        if (lower(tokens[module].text) != "module") continue;
        auto endmodule = module + 1;
        while (endmodule < tokens.size() && lower(tokens[endmodule].text) != "endmodule")
            ++endmodule;
        if (endmodule == tokens.size()) break;

        auto headerEnd = module + 1;
        int headerParen = 0;
        for (; headerEnd < endmodule; ++headerEnd) {
            if (tokens[headerEnd].text == "(") ++headerParen;
            else if (tokens[headerEnd].text == ")" && headerParen > 0) --headerParen;
            else if (tokens[headerEnd].text == ";" && headerParen == 0) break;
        }
        if (headerEnd == endmodule) { module = endmodule; continue; }

        std::size_t parameterClose = tokens.size();
        for (auto i = module + 1; i + 1 < headerEnd; ++i) {
            if (tokens[i].text != "#" || tokens[i + 1].text != "(") continue;
            parameterClose = closeParen(tokens, i + 1);
            if (parameterClose < headerEnd)
                checkNativeVerilogDeclarationList(result, source, tokens, i + 2,
                    parameterClose, VerilogDeclarationListKind::Parameter);
            break;
        }
        for (auto i = module + 1; i < headerEnd; ++i) {
            if (tokens[i].text != "(" || (i > 0 && tokens[i - 1].text == "#")) continue;
            if (parameterClose != tokens.size() && i < parameterClose) continue;
            const auto close = closeParen(tokens, i);
            if (close < headerEnd)
                checkNativeVerilogDeclarationList(result, source, tokens, i + 1,
                    close, VerilogDeclarationListKind::Port);
            break;
        }

        std::size_t statement = headerEnd + 1;
        int nested = 0;
        int paren = 0;
        int brace = 0;
        for (auto i = headerEnd + 1; i < endmodule; ++i) {
            const auto word = lower(tokens[i].text);
            if (tokens[i].text == "(") ++paren;
            else if (tokens[i].text == ")" && paren > 0) --paren;
            else if (tokens[i].text == "{") ++brace;
            else if (tokens[i].text == "}" && brace > 0) --brace;
            if (paren == 0 && brace == 0) {
                if (word == "begin" || word == "fork" || word == "generate" ||
                    word == "function" || word == "task" || word == "class") {
                    ++nested;
                } else if ((word == "end" || word == "join" || word == "join_any" ||
                            word == "join_none" || word == "endgenerate" ||
                            word == "endfunction" || word == "endtask" || word == "endclass") &&
                           nested > 0) {
                    --nested;
                    if (nested == 0) statement = i + 1;
                }
            }
            if (tokens[i].text != ";" || paren != 0 || brace != 0) continue;
            if (nested == 0)
                checkNativeVerilogDeclarationList(result, source, tokens, statement, i,
                    VerilogDeclarationListKind::Body);
            statement = i + 1;
        }
        module = endmodule;
    }
}

void checkVhdlResetNames(AnalysisResult& result, const core::SourceFile& source,
                         const std::vector<parser::HdlToken>& tokens) {
    struct ArchitectureScope {
        std::string entity;
        std::size_t declaration{};
        std::size_t body{};
        std::size_t end{};
    };
    std::vector<ArchitectureScope> scopes;
    for (std::size_t i = 0; i + 4 < tokens.size(); ++i) {
        if (lower(tokens[i].text) != "architecture" ||
            tokens[i + 1].kind != parser::HdlTokenKind::Identifier ||
            lower(tokens[i + 2].text) != "of" ||
            tokens[i + 3].kind != parser::HdlTokenKind::Identifier) continue;
        auto body = i + 4;
        while (body < tokens.size() && lower(tokens[body].text) != "begin") ++body;
        if (body == tokens.size()) continue;
        auto end = body + 1;
        const auto architectureName = lower(tokens[i + 1].text);
        while (end + 1 < tokens.size() &&
               !(lower(tokens[end].text) == "end" &&
                 (lower(tokens[end + 1].text) == "architecture" ||
                  lower(tokens[end + 1].text) == architectureName))) ++end;
        scopes.push_back({lower(tokens[i + 3].text), i, body,
                          std::min(end, tokens.size())});
        i = end > i ? end : i;
    }
    if (scopes.empty()) return;

    const auto timingUnits = parser::extractTimingInfo(source);
    std::set<std::tuple<std::size_t, std::size_t, bool, std::string>> reported;
    for (const auto& scope : scopes) {
        std::vector<const parser::DesignUnitInfo*> unitMatches;
        for (const auto& candidate : result.structure) {
            if (candidate.kind == parser::DesignUnitKind::VhdlEntity &&
                lower(candidate.name) == scope.entity)
                unitMatches.push_back(&candidate);
        }
        // Native receives an already-bound design root containing both its
        // AST_PORT and AST_ARCHITECTURE children. Reconstruct a split-file root
        // only when project-level entity binding is unique; duplicate library
        // units remain unresolved rather than being guessed by source order.
        if (unitMatches.size() != 1) continue;
        const auto* unit = unitMatches.front();

        std::map<std::string, core::SourceLocation> candidates;
        for (const auto& port : unit->ports)
            candidates.try_emplace(lower(port.name), port.location);

        // The native relation builder receives one design root and visits only
        // its architecture's direct declarations/assignments. Preserve that
        // ownership in multi-unit source files instead of merging file-global
        // names or disabling propagation altogether.
        for (auto i = scope.declaration + 4; i < scope.body; ++i) {
            if (lower(tokens[i].text) != "signal") continue;
            for (auto cursor = i + 1; cursor < scope.body; ++cursor) {
                if (tokens[cursor].text == ":") break;
                if (tokens[cursor].text == ";" || lower(tokens[cursor].text) == "begin")
                    break;
                if (tokens[cursor].kind == parser::HdlTokenKind::Identifier)
                    candidates.try_emplace(lower(tokens[cursor].text), core::SourceLocation{
                        source.path(), tokens[cursor].line, tokens[cursor].column,
                        tokens[cursor].offset});
            }
        }

        std::set<std::string> resetNames;
        const auto firstLine = tokens[scope.declaration].line;
        const auto lastLine = scope.end < tokens.size() ? tokens[scope.end].line
                                                        : tokens.back().line;
        for (const auto& timing : timingUnits) {
            if (timing.kind != parser::DesignUnitKind::VhdlEntity ||
                lower(timing.designUnit) != scope.entity) continue;
            for (const auto& reset : timing.resets) {
                if (reset.location.line < firstLine || reset.location.line > lastLine)
                    continue;
                const auto name = lower(reset.signal);
                resetNames.insert(name);
                candidates.try_emplace(name, reset.location);
            }
        }

        // Supplement the timing summary with the canonical asynchronous form
        // while remaining inside this architecture root.
        for (auto i = scope.body + 1; i + 4 < scope.end; ++i) {
            if (lower(tokens[i].text) != "if" ||
                tokens[i + 1].kind != parser::HdlTokenKind::Identifier ||
                (tokens[i + 2].text != "=" && tokens[i + 2].text != "/=")) continue;
            auto thenToken = i + 3;
            while (thenToken < scope.end && thenToken - i < 10 &&
                   lower(tokens[thenToken].text) != "then") ++thenToken;
            if (thenToken >= scope.end || thenToken - i >= 10) continue;
            bool edgeBranch = false;
            for (auto cursor = thenToken + 1; cursor + 1 < scope.end; ++cursor) {
                if (lower(tokens[cursor].text) == "end" &&
                    lower(tokens[cursor + 1].text) == "if") break;
                if (lower(tokens[cursor].text) != "elsif") continue;
                for (auto branch = cursor + 1;
                     branch < scope.end && branch - cursor < 10; ++branch) {
                    const auto word = lower(tokens[branch].text);
                    if (word == "rising_edge" || word == "falling_edge")
                        edgeBranch = true;
                    if (word == "then") break;
                }
                break;
            }
            if (!edgeBranch) continue;
            const auto name = lower(tokens[i + 1].text);
            resetNames.insert(name);
            candidates.try_emplace(name, core::SourceLocation{
                source.path(), tokens[i + 1].line, tokens[i + 1].column,
                tokens[i + 1].offset});
        }

        std::map<std::string, std::set<std::string>> dependencies;
        unsigned processDepth = 0;
        unsigned subprogramDepth = 0;
        unsigned generateDepth = 0;
        unsigned blockDepth = 0;
        for (auto i = scope.body + 1; i + 3 < scope.end; ++i) {
            const auto word = lower(tokens[i].text);
            if (word == "end" && i + 1 < scope.end) {
                const auto ended = lower(tokens[i + 1].text);
                if (ended == "process" && processDepth) --processDepth;
                else if ((ended == "function" || ended == "procedure") && subprogramDepth)
                    --subprogramDepth;
                else if (ended == "generate" && generateDepth) --generateDepth;
                else if (ended == "block" && blockDepth) --blockDepth;
                continue;
            }
            if (word == "process" && (i == 0 || lower(tokens[i - 1].text) != "end")) {
                ++processDepth;
                continue;
            }
            if ((word == "function" || word == "procedure") &&
                (i == 0 || lower(tokens[i - 1].text) != "end")) {
                ++subprogramDepth;
                continue;
            }
            if (word == "generate" && (i == 0 || lower(tokens[i - 1].text) != "end")) {
                ++generateDepth;
                continue;
            }
            if (word == "block" && i > 0 && tokens[i - 1].text == ":") {
                ++blockDepth;
                continue;
            }
            if (processDepth || subprogramDepth || generateDepth || blockDepth ||
                tokens[i].kind != parser::HdlTokenKind::Identifier ||
                tokens[i + 1].text != "<=") continue;
            auto rhs = i + 2;
            if (lower(tokens[rhs].text) == "not") ++rhs;
            if (rhs + 1 >= scope.end ||
                tokens[rhs].kind != parser::HdlTokenKind::Identifier ||
                tokens[rhs + 1].text != ";") continue;
            const auto left = lower(tokens[i].text);
            const auto right = lower(tokens[rhs].text);
            if (!candidates.contains(left) || !candidates.contains(right)) continue;
            dependencies[left].insert(right);
        }
        std::vector<std::string> pending(resetNames.begin(), resetNames.end());
        for (std::size_t cursor = 0; cursor < pending.size(); ++cursor) {
            const auto found = dependencies.find(pending[cursor]);
            if (found == dependencies.end()) continue;
            for (const auto& adjacent : found->second)
                if (resetNames.insert(adjacent).second) pending.push_back(adjacent);
        }

        for (const auto& [name, location] : candidates) {
            const bool reset = resetNames.contains(name);
            if ((reset && name.starts_with("rst")) ||
                (!reset && name.find("rst") == std::string::npos)) continue;
            if (!reported.emplace(location.line, location.column, reset, name).second)
                continue;
            if (reset) {
                emitAtLocation(result, "GJB9765.4.5.f.30", location,
                               "已识别复位信号名称未以 rst 开始：" + name);
            } else {
                emitAtLocation(result, "GJB9765.4.5.f.30", location,
                               "非复位信号名称不应包含 rst：" + name);
            }
        }
    }
}

} // namespace fpga::analysis::eval_internal
