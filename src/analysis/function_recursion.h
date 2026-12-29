#pragma once

#include "parser/design_parser.h"
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fpga::analysis::detail {

struct FunctionCallSite { std::string callee; std::size_t token; };
struct ScopedFunction {
    std::size_t moduleToken;
    std::string moduleName;
    std::string name;
    std::size_t nameToken;
    std::size_t bodyBegin;
    std::size_t bodyEnd;
    std::vector<FunctionCallSite> calls;
};
struct FunctionRecursionCycle {
    std::vector<std::size_t> functions; // path order; indices into functions
};
struct FunctionRecursionResult {
    std::vector<ScopedFunction> functions;
    std::vector<FunctionRecursionCycle> cycles;
    bool incomplete{false};
    bool nodeLimitExceeded{false};
    bool unresolvedCallee{false};
    bool unsupportedConstruct{false};
    bool syntaxTruncated{false};
    bool ffiFailed{false};
    std::string ffiErrorDetail;
    std::size_t nodeCount{0};
    std::size_t nodeLimit{4096};
};

#if defined(FPGA_HAS_RUST_KERNEL)
// M3-B02: Strict validation & conversion of FFI graph cycles result (null / panic / structural mismatch -> ffiFailed).
inline bool consumeRustGraphCyclesResult(const FpgaGraphCyclesResultC* rawCycles,
                                         const std::vector<std::size_t>& nodeToFuncIdx,
                                         FunctionRecursionResult& result) {
    if (!rawCycles) {
        result.incomplete = true;
        result.ffiFailed = true;
        result.ffiErrorDetail = "Rust 图环路分析 FFI 返回空指针（可能发生已捕获 panic 或输入非法）";
        return false;
    }
    if (rawCycles->cycles_len > 0 && !rawCycles->cycles) {
        result.incomplete = true;
        result.ffiFailed = true;
        result.ffiErrorDetail = "Rust 图环路分析 FFI 返回结构不一致（cycles_len > 0 但 cycles 指针为空）";
        return false;
    }
    for (std::size_t ci = 0; ci < rawCycles->cycles_len; ++ci) {
        const auto& rc = rawCycles->cycles[ci];
        if (rc.nodes_len == 0 || !rc.nodes) {
            result.incomplete = true;
            result.ffiFailed = true;
            result.ffiErrorDetail = "Rust 图环路分析 FFI 返回空环路或空节点指针";
            return false;
        }
        FunctionRecursionCycle cycle;
        cycle.functions.reserve(rc.nodes_len);
        for (std::size_t ni = 0; ni < rc.nodes_len; ++ni) {
            const auto nodeIdx = static_cast<std::size_t>(rc.nodes[ni]);
            if (nodeIdx >= nodeToFuncIdx.size()) {
                result.incomplete = true;
                result.ffiFailed = true;
                result.ffiErrorDetail = "Rust 图环路分析 FFI 返回越界节点索引";
                return false;
            }
            cycle.functions.push_back(nodeToFuncIdx[nodeIdx]);
        }
        result.cycles.push_back(std::move(cycle));
    }
    return true;
}
#endif

[[nodiscard]] inline FunctionRecursionResult functionRecursion(
    const core::SourceFile& source,
    const std::vector<parser::HdlToken>& tokens) {
    FunctionRecursionResult result;
    const auto keyword = [&](std::size_t i) {
        return tokens[i].offset < source.content().size() &&
            source.content()[tokens[i].offset] != '\\';
    };
    const auto identifier = [&](std::size_t i) {
        return i < tokens.size() && tokens[i].kind == parser::HdlTokenKind::Identifier;
    };
    const auto seek = [&](std::size_t i, std::size_t limit, const std::string& text) {
        while (i < limit && (tokens[i].text != text || !keyword(i))) ++i;
        return i;
    };
    for (std::size_t module = 0; module < tokens.size(); ++module) {
        if (tokens[module].text != "module" || !keyword(module)) continue;
        const auto moduleEnd = seek(module + 1, tokens.size(), "endmodule");
        if (moduleEnd == tokens.size()) { result.incomplete = true; result.syntaxTruncated = true; break; }
        std::string moduleName;
        for (auto j = module + 1; j < moduleEnd; ++j) {
            if (identifier(j)) { moduleName = tokens[j].text; break; }
            if (tokens[j].text == ";" || tokens[j].text == "(") break;
        }
        if (!moduleName.empty() && moduleName.front() == '\\')
            moduleName.erase(moduleName.begin());
        for (auto i = module + 1; i < moduleEnd; ++i) {
            if (tokens[i].text == "class" && keyword(i)) {
                const auto endClass = seek(i + 1, moduleEnd, "endclass");
                result.incomplete = true;
                result.unsupportedConstruct = true;
                i = endClass;
                continue;
            }
            if (tokens[i].text != "function" || !keyword(i)) continue;
            if (i > 0 && (tokens[i - 1].text == "extern" ||
                (tokens[i - 1].text == "virtual" && i > 1 && tokens[i - 2].text == "pure"))) {
                result.incomplete = true;
                result.unsupportedConstruct = true;
                i = seek(i + 1, moduleEnd, ";");
                continue;
            }
            const auto endFunction = seek(i + 1, moduleEnd, "endfunction");
            if (endFunction == moduleEnd) { result.incomplete = true; result.syntaxTruncated = true; break; }
            auto headerEnd = i + 1;
            int parens = 0;
            for (; headerEnd < endFunction; ++headerEnd) {
                if (tokens[headerEnd].text == "(") ++parens;
                else if (tokens[headerEnd].text == ")") --parens;
                if (tokens[headerEnd].text == ";" && parens == 0) break;
            }
            if (headerEnd == endFunction || parens != 0) {
                result.incomplete = true;
                result.syntaxTruncated = true;
                i = endFunction;
                continue;
            }
            auto nameToken = headerEnd;
            for (auto j = i + 1; j < headerEnd; ++j) {
                if (tokens[j].text == "(" && j > i + 1 && identifier(j - 1)) {
                    nameToken = j - 1;
                    break;
                }
                if (identifier(j)) nameToken = j;
            }
            if (nameToken == headerEnd || tokens[nameToken].text == "void" ||
                tokens[nameToken].text == "automatic" || tokens[nameToken].text == "static") {
                result.incomplete = true;
                result.syntaxTruncated = true;
                i = endFunction;
                continue;
            }
            ScopedFunction function{module, moduleName, tokens[nameToken].text, nameToken,
                headerEnd + 1, endFunction, {}};
            std::set<std::string> localNames;
            const auto declarationKeyword = [](const std::string& word) {
                return word == "input" || word == "output" || word == "inout" ||
                    word == "reg" || word == "wire" || word == "logic" || word == "bit" ||
                    word == "integer" || word == "int" || word == "byte" || word == "shortint" ||
                    word == "longint" || word == "real" || word == "string" ||
                    word == "parameter" || word == "localparam";
            };
            // Conservatively exclude names declared as parameters/locals from
            // function-call resolution. Typedef/class-specific declarations
            // remain outside this deliberately bounded source parser.
            for (auto j = nameToken + 1; j < function.bodyEnd; ++j) {
                if (!declarationKeyword(tokens[j].text)) continue;
                for (++j; j < function.bodyEnd && tokens[j].text != ";" &&
                     tokens[j].text != ")"; ++j) {
                    if (tokens[j].text == "=") {
                        while (j < function.bodyEnd && tokens[j].text != ";" &&
                            tokens[j].text != ",") ++j;
                        if (j == function.bodyEnd || tokens[j].text == ";") break;
                    } else if (identifier(j) && !declarationKeyword(tokens[j].text) &&
                        tokens[j].text != "signed" && tokens[j].text != "unsigned")
                        localNames.insert(tokens[j].text);
                }
            }
            for (auto j = function.bodyBegin; j + 1 < function.bodyEnd; ++j) {
                if (!identifier(j) || tokens[j + 1].text != "(") continue;
                const auto& name = tokens[j].text;
                if (name == "if" || name == "case" || name == "casex" || name == "casez" ||
                    name == "for" || name == "while" || name == "repeat" || name == "return") continue;
                if (localNames.contains(name)) { result.incomplete = true; result.unresolvedCallee = true; continue; }
                if (j > 0 && (tokens[j - 1].text == "`" || tokens[j - 1].text == "." || tokens[j - 1].text == "::" ||
                    (j > 1 && tokens[j - 1].text == ":" && tokens[j - 2].text == ":"))) {
                    result.incomplete = true;
                    result.unresolvedCallee = true;
                    continue;
                }
                function.calls.push_back({name, j});
            }
            result.functions.push_back(std::move(function));
            i = endFunction;
        }
        module = moduleEnd;
    }

    std::map<std::string, std::size_t> candidates;
    std::set<std::string> declaredNames;
    for (std::size_t i = 0; i < result.functions.size(); ++i) {
        const auto& function = result.functions[i];
        declaredNames.insert(function.name);
        if (!function.calls.empty())
            candidates[function.name] = i;
    }
    std::map<std::string, std::vector<std::string>> adjacency;
    for (std::size_t i = 0; i < result.functions.size(); ++i) {
        const auto& function = result.functions[i];
        if (function.calls.empty()) continue;
        for (const auto& call : function.calls) {
            const auto found = candidates.find(call.callee);
            if (found == candidates.end()) {
                // Native graph construction ignores names absent from its
                // admitted FUNCTION map. Keep unsupported source resolution
                // review-required rather than claiming whole-rule compliance.
                if (!call.callee.starts_with("$") &&
                    !declaredNames.contains(call.callee)) {
                    result.incomplete = true;
                    result.unresolvedCallee = true;
                }
                continue;
            }
            adjacency[function.name].push_back(call.callee);
        }
    }
    result.nodeCount = adjacency.size();
    if (adjacency.size() > result.nodeLimit) {
        result.incomplete = true;
        result.nodeLimitExceeded = true;
        return result;
    }

#if defined(FPGA_HAS_RUST_KERNEL)
    // Build compact integer graph [0..N) in sorted key order and delegate cycle
    // detection to Rust iterative O(V+E) Tarjan SCC + elementary cycle engine.
    std::vector<std::size_t> nodeToFuncIdx;
    std::map<std::string, std::uint32_t> nameToNode;
    nodeToFuncIdx.reserve(adjacency.size());
    for (const auto& [name, _] : adjacency) {
        const auto found = candidates.find(name);
        if (found == candidates.end()) continue;
        nameToNode[name] = static_cast<std::uint32_t>(nodeToFuncIdx.size());
        nodeToFuncIdx.push_back(found->second);
    }
    std::vector<std::uint32_t> edgeFrom;
    std::vector<std::uint32_t> edgeTo;
    for (const auto& [caller, callees] : adjacency) {
        const auto uIt = nameToNode.find(caller);
        if (uIt == nameToNode.end()) continue;
        for (const auto& callee : callees) {
            const auto vIt = nameToNode.find(callee);
            if (vIt == nameToNode.end()) continue;
            edgeFrom.push_back(uIt->second);
            edgeTo.push_back(vIt->second);
        }
    }
    const fpga::rust::GraphCyclesPtr rawCycles(fpga_rust_find_graph_cycles(
        nodeToFuncIdx.size(),
        edgeFrom.empty() ? nullptr : edgeFrom.data(),
        edgeTo.empty() ? nullptr : edgeTo.data(),
        edgeFrom.size()));
    (void)consumeRustGraphCyclesResult(rawCycles.get(), nodeToFuncIdx, result);
    return result;
#else
    // Iterative O(V + E) Tarjan SCC + canonical elementary cycle extraction
    // (mirrors rust/crates/fpga_engine/src/graph.rs; avoids recursion stack overflow
    // and O(V^2 log V) blowup on 4096-node chains in Rust-OFF / Windows builds).
    std::vector<std::size_t> nodeToFuncIdx;
    std::map<std::string, std::size_t> nameToNode;
    nodeToFuncIdx.reserve(adjacency.size());
    for (const auto& [name, _] : adjacency) {
        const auto found = candidates.find(name);
        if (found == candidates.end()) continue;
        nameToNode[name] = nodeToFuncIdx.size();
        nodeToFuncIdx.push_back(found->second);
    }
    const std::size_t n = nodeToFuncIdx.size();
    std::vector<std::vector<std::size_t>> adj(n);
    for (const auto& [caller, callees] : adjacency) {
        const auto uIt = nameToNode.find(caller);
        if (uIt == nameToNode.end()) continue;
        for (const auto& callee : callees) {
            const auto vIt = nameToNode.find(callee);
            if (vIt == nameToNode.end()) continue;
            adj[uIt->second].push_back(vIt->second);
        }
    }

    constexpr std::uint32_t kUnvisited = ~std::uint32_t{0};
    std::uint32_t indexCounter = 0;
    std::vector<std::uint32_t> indices(n, kUnvisited);
    std::vector<std::uint32_t> lowlink(n, 0);
    std::vector<std::uint8_t> onStack(n, 0);
    std::vector<std::size_t> tarjanStack;
    std::vector<std::vector<std::size_t>> sccs;
    std::vector<std::pair<std::size_t, std::size_t>> callStack;

    for (std::size_t start = 0; start < n; ++start) {
        if (indices[start] != kUnvisited) continue;
        indices[start] = lowlink[start] = indexCounter++;
        tarjanStack.push_back(start);
        onStack[start] = 1;
        callStack.emplace_back(start, 0);
        while (!callStack.empty()) {
            const std::size_t v = callStack.back().first;
            std::size_t& eIdx = callStack.back().second;
            if (eIdx < adj[v].size()) {
                const std::size_t w = adj[v][eIdx++];
                if (indices[w] == kUnvisited) {
                    indices[w] = lowlink[w] = indexCounter++;
                    tarjanStack.push_back(w);
                    onStack[w] = 1;
                    callStack.emplace_back(w, 0);
                } else if (onStack[w] && indices[w] < lowlink[v]) {
                    lowlink[v] = indices[w];
                }
            } else {
                callStack.pop_back();
                if (!callStack.empty()) {
                    const std::size_t parent = callStack.back().first;
                    if (lowlink[v] < lowlink[parent]) lowlink[parent] = lowlink[v];
                }
                if (lowlink[v] == indices[v]) {
                    std::vector<std::size_t> comp;
                    while (!tarjanStack.empty()) {
                        const std::size_t w = tarjanStack.back();
                        tarjanStack.pop_back();
                        onStack[w] = 0;
                        comp.push_back(w);
                        if (w == v) break;
                    }
                    sccs.push_back(std::move(comp));
                }
            }
        }
    }

    constexpr std::size_t kNoScc = ~std::size_t{0};
    std::vector<std::size_t> nodeScc(n, kNoScc);
    std::vector<std::uint8_t> cyclicScc(sccs.size(), 0);
    for (std::size_t sId = 0; sId < sccs.size(); ++sId) {
        for (const std::size_t u : sccs[sId]) nodeScc[u] = sId;
        if (sccs[sId].size() > 1) {
            cyclicScc[sId] = 1;
        } else if (sccs[sId].size() == 1) {
            const std::size_t u = sccs[sId][0];
            if (std::ranges::find(adj[u], u) != adj[u].end()) cyclicScc[sId] = 1;
        }
    }

    std::set<std::vector<std::size_t>> reported;
    std::vector<std::uint8_t> inPath(n, 0);
    std::vector<std::size_t> path;
    std::vector<std::pair<std::size_t, std::size_t>> dfsStack;
    for (std::size_t start = 0; start < n; ++start) {
        const std::size_t sId = nodeScc[start];
        if (sId == kNoScc || !cyclicScc[sId]) continue;
        const std::size_t sccSize = sccs[sId].size();
        path.clear();
        dfsStack.clear();
        inPath[start] = 1;
        path.push_back(start);
        dfsStack.emplace_back(start, 0);
        while (!dfsStack.empty()) {
            const std::size_t cur = dfsStack.back().first;
            std::size_t& eIdx = dfsStack.back().second;
            if (eIdx < adj[cur].size()) {
                const std::size_t nxt = adj[cur][eIdx++];
                if (nodeScc[nxt] != sId) continue;
                if (nxt == start) {
                    std::vector<std::size_t> key = path;
                    std::sort(key.begin(), key.end());
                    if (reported.insert(std::move(key)).second) {
                        FunctionRecursionCycle cycle;
                        cycle.functions.reserve(path.size());
                        for (const std::size_t u : path) cycle.functions.push_back(nodeToFuncIdx[u]);
                        if (!cycle.functions.empty()) result.cycles.push_back(std::move(cycle));
                    }
                } else if (nxt > start && !inPath[nxt] && path.size() < sccSize) {
                    inPath[nxt] = 1;
                    path.push_back(nxt);
                    dfsStack.emplace_back(nxt, 0);
                }
            } else {
                dfsStack.pop_back();
                if (!path.empty()) {
                    inPath[path.back()] = 0;
                    path.pop_back();
                }
            }
        }
    }
    return result;
#endif
}

} // namespace fpga::analysis::detail
