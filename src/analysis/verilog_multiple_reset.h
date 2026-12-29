#pragma once

#include "parser/design_parser.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace fpga::analysis {

class VerilogMultipleReset {
public:
    explicit VerilogMultipleReset(const std::vector<parser::HdlToken>& tokens) : tokens_(tokens) {}

    [[nodiscard]] std::vector<std::size_t> violatingAlwaysIndices() const {
        std::vector<std::size_t> result;
        for (std::size_t i = 0; i + 2 < tokens_.size(); ++i) {
            if ((tokens_[i].text != "always" && tokens_[i].text != "always_ff") ||
                tokens_[i + 1].text != "@" ||
                tokens_[i + 2].text != "(") continue;
            const auto close = closing(i + 2, "(", ")", tokens_.size());
            if (close == tokens_.size()) continue;
            std::set<std::string> events;
            bool valid = true, expectEdge = true;
            for (auto j = i + 3; j < close;) {
                if (tokens_[j].text == "`") { valid = false; break; }
                if (!expectEdge) {
                    if (tokens_[j].text != "or" && tokens_[j].text != ",") {
                        valid = false; break;
                    }
                    expectEdge = true; ++j; continue;
                }
                if (j + 1 >= close ||
                    (tokens_[j].text != "posedge" && tokens_[j].text != "negedge") ||
                    tokens_[j + 1].kind != parser::HdlTokenKind::Identifier) {
                    valid = false; break;
                }
                events.insert(tokens_[j + 1].text);
                expectEdge = false; j += 2;
            }
            if (!valid || expectEdge || events.size() < 3 || close + 1 >= tokens_.size()) {
                i = close;
                continue;
            }
            std::size_t bodyStart = close + 1;
            std::size_t bodyEnd = tokens_.size();
            if (tokens_[bodyStart].text == "begin") {
                bodyEnd = closing(bodyStart, "begin", "end", tokens_.size());
                if (bodyEnd == tokens_.size()) { i = close; continue; }
                ++bodyStart;
                if (bodyStart + 1 < bodyEnd && tokens_[bodyStart].text == ":" &&
                    tokens_[bodyStart + 1].kind == parser::HdlTokenKind::Identifier) {
                    bodyStart += 2;
                }
            } else {
                bodyEnd = statementEnd(bodyStart, tokens_.size());
                if (bodyEnd <= bodyStart || bodyEnd > tokens_.size()) { i = close; continue; }
            }
            std::set<std::string> guarded;
            bool hasAssignment = false, unknown = false;
            struct BranchSummary {
                std::set<std::string> condEvents;
                std::map<std::string, int> constValues; // 0=all-zero, 1=all-one, -1=other
            };
            std::vector<BranchSummary> guardedBranches;
            for (auto j = bodyStart; j < bodyEnd; ++j) {
                if (tokens_[j].text == "`") { unknown = true; break; }
                if (tokens_[j].text == "if" && j + 1 < bodyEnd && tokens_[j + 1].text == "(") {
                    const auto conditionEnd = closing(j + 1, "(", ")", bodyEnd);
                    if (conditionEnd == bodyEnd) { unknown = true; break; }
                    BranchSummary summary;
                    for (auto at = j + 2; at < conditionEnd; ++at) {
                        if (tokens_[at].kind == parser::HdlTokenKind::Identifier &&
                            events.contains(tokens_[at].text)) {
                            guarded.insert(tokens_[at].text);
                            summary.condEvents.insert(tokens_[at].text);
                        }
                    }
                    if (!summary.condEvents.empty() && conditionEnd + 1 < bodyEnd) {
                        const auto thenEnd = statementEnd(conditionEnd + 1, bodyEnd);
                        collectBranchConstValues(conditionEnd + 1, std::min(thenEnd, bodyEnd),
                                                 summary.constValues);
                        guardedBranches.push_back(std::move(summary));
                    }
                    j = conditionEnd;
                } else if (tokens_[j].text == "<=") {
                    hasAssignment = true;
                } else if (tokens_[j].text == "<" && j + 1 < bodyEnd &&
                           tokens_[j + 1].text == "=") {
                    hasAssignment = true;
                    ++j;
                }
            }
            // Do not conflate an asynchronous reset + asynchronous set/preset pair
            // (two separate single-event branches where one clears a register to 0 and
            // the other presets the same register to 1) with two independent reset signals.
            bool isAsyncResetAndSetPair = false;
            if (guarded.size() == 2 && guardedBranches.size() == 2 &&
                guardedBranches[0].condEvents.size() == 1 &&
                guardedBranches[1].condEvents.size() == 1 &&
                guardedBranches[0].condEvents != guardedBranches[1].condEvents &&
                !guardedBranches[0].constValues.empty() &&
                guardedBranches[0].constValues.size() == guardedBranches[1].constValues.size()) {
                bool allOppositeSetReset = true;
                for (const auto& [target, val0] : guardedBranches[0].constValues) {
                    const auto it1 = guardedBranches[1].constValues.find(target);
                    if (it1 == guardedBranches[1].constValues.end() ||
                        !((val0 == 0 && it1->second == 1) || (val0 == 1 && it1->second == 0))) {
                        allOppositeSetReset = false;
                        break;
                    }
                }
                isAsyncResetAndSetPair = allOppositeSetReset;
            }
            if (!unknown && hasAssignment && !isAsyncResetAndSetPair &&
                guarded.size() >= 2 && guarded.size() < events.size())
                result.push_back(i);
            i = bodyEnd > i ? bodyEnd - 1 : i;
        }
        return result;
    }

private:
    const std::vector<parser::HdlToken>& tokens_;
    [[nodiscard]] std::size_t closing(std::size_t start, const char* open,
                                       const char* close, std::size_t limit) const {
        int depth = 0;
        for (auto j = start; j < limit; ++j) {
            if (tokens_[j].text == open) ++depth;
            else if (tokens_[j].text == close && --depth == 0) return j;
        }
        return limit;
    }

    [[nodiscard]] std::size_t statementEnd(std::size_t start, std::size_t limit,
                                           unsigned depth = 0) const {
        if (start >= limit || depth > 64) return limit;
        const auto& head = tokens_[start].text;
        if (head == "begin") {
            const auto end = closing(start, "begin", "end", limit);
            return end < limit ? end + 1 : limit;
        }
        if (head == "case" || head == "casex" || head == "casez") {
            int cDepth = 0;
            for (auto j = start; j < limit; ++j) {
                if (tokens_[j].text == "case" || tokens_[j].text == "casex" ||
                    tokens_[j].text == "casez") ++cDepth;
                else if (tokens_[j].text == "endcase" && --cDepth == 0) return j + 1;
            }
            return limit;
        }
        if (head == "if" && start + 1 < limit && tokens_[start + 1].text == "(") {
            const auto condEnd = closing(start + 1, "(", ")", limit);
            if (condEnd >= limit) return limit;
            auto next = statementEnd(condEnd + 1, limit, depth + 1);
            if (next < limit && tokens_[next].text == "else") {
                next = statementEnd(next + 1, limit, depth + 1);
            }
            return next;
        }
        if ((head == "for" || head == "while" || head == "repeat") &&
            start + 1 < limit && tokens_[start + 1].text == "(") {
            const auto headerEnd = closing(start + 1, "(", ")", limit);
            if (headerEnd >= limit) return limit;
            return statementEnd(headerEnd + 1, limit, depth + 1);
        }
        if (head == "forever") {
            return statementEnd(start + 1, limit, depth + 1);
        }
        int pDepth = 0, bDepth = 0, cDepth = 0;
        for (auto j = start; j < limit; ++j) {
            const auto& t = tokens_[j].text;
            if (t == "(") ++pDepth;
            else if (t == ")" && pDepth > 0) --pDepth;
            else if (t == "[") ++bDepth;
            else if (t == "]" && bDepth > 0) --bDepth;
            else if (t == "{") ++cDepth;
            else if (t == "}" && cDepth > 0) --cDepth;
            else if (pDepth == 0 && bDepth == 0 && cDepth == 0 && t == ";") return j + 1;
        }
        return limit;
    }

    static int classifyConstantZeroOrOne(const std::string& raw) {
        std::string s;
        for (char c : raw) {
            if (c != '_') s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (s.empty()) return -1;
        if (s == "0" || s == "'0") return 0;
        if (s == "1" || s == "'1") return 1;
        const auto tick = s.find('\'');
        if (tick == std::string::npos || tick + 1 >= s.size()) return -1;
        std::size_t p = tick + 1;
        if (s[p] == 's') ++p;
        if (p + 1 >= s.size()) return -1;
        const char base = s[p];
        const std::string digits = s.substr(p + 1);
        if (digits.empty()) return -1;
        if (std::all_of(digits.begin(), digits.end(), [](char c) { return c == '0'; })) return 0;
        if (base == 'b' && std::all_of(digits.begin(), digits.end(), [](char c) { return c == '1'; })) return 1;
        if (base == 'd' && digits == "1") return 1;
        if (base == 'h' && (digits == "1" || std::all_of(digits.begin(), digits.end(), [](char c) { return c == 'f'; }))) return 1;
        return -1;
    }

    void collectBranchConstValues(std::size_t begin, std::size_t end,
                                  std::map<std::string, int>& out) const {
        auto seg = begin;
        for (auto k = begin; k < end; ++k) {
            if (tokens_[k].text == ";") { seg = k + 1; continue; }
            if (tokens_[k].text == "begin" || tokens_[k].text == "end") { seg = k + 1; continue; }
            std::size_t rhsStart = 0;
            if (tokens_[k].text == "<=" || tokens_[k].text == "=") {
                rhsStart = k + 1;
            } else if (tokens_[k].text == "<" && k + 1 < end && tokens_[k + 1].text == "=") {
                rhsStart = k + 2;
            } else {
                continue;
            }
            // Locate LHS identifier
            auto lhsEnd = k;
            while (lhsEnd > seg && tokens_[lhsEnd - 1].text == "]") {
                int bDepth = 1;
                --lhsEnd;
                while (lhsEnd > seg && bDepth > 0) {
                    --lhsEnd;
                    if (tokens_[lhsEnd].text == "]") ++bDepth;
                    else if (tokens_[lhsEnd].text == "[") --bDepth;
                }
            }
            if (lhsEnd <= seg || tokens_[lhsEnd - 1].kind != parser::HdlTokenKind::Identifier) continue;
            const std::string target = tokens_[lhsEnd - 1].text;
            auto rhsEnd = rhsStart;
            while (rhsEnd < end && tokens_[rhsEnd].text != ";") ++rhsEnd;
            int cls = -1;
            if (rhsEnd == rhsStart + 1 && tokens_[rhsStart].kind == parser::HdlTokenKind::Number) {
                cls = classifyConstantZeroOrOne(tokens_[rhsStart].text);
            } else if (rhsEnd == rhsStart + 2 && tokens_[rhsStart].text == "'" &&
                       (tokens_[rhsStart + 1].text == "0" || tokens_[rhsStart + 1].text == "1")) {
                cls = tokens_[rhsStart + 1].text == "0" ? 0 : 1;
            }
            out[target] = cls;
            k = rhsEnd;
            seg = rhsEnd + 1;
        }
    }
};

} // namespace fpga::analysis
