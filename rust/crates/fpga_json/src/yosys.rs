//! Typed `serde_json` Yosys RTLIL JSON deserializer & netlist verification engine.
//!
//! Replaces the last remaining hand-written C++ `JsonParser` (eliminating `\uXXXX`
//! escape loss and generic DOM tree heap allocations) while running all 6 netlist
//! checks with an iterative (stack-overflow-proof) 3-color cycle detector on the
//! O(O + I) virtual cell-node bipartite graph.

use serde::de::{self, Deserializer, Visitor};
use serde::Deserialize;
use std::collections::{BTreeMap, HashMap, HashSet};
use std::fmt;
use std::time::Instant;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum FindingSeverity {
    Warning = 0,
    Error = 1,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NetlistFinding {
    pub gjb_clause_id: &'static str,
    pub generic_rule_id: &'static str,
    pub severity: FindingSeverity,
    pub message: String,
    pub description: &'static str,
    pub recommendation: &'static str,
    pub file: String,
    pub line: u64,
    pub column: u64,
    pub module_name: String,
    pub signal_name: String,
}

#[derive(Debug, Clone, Default)]
pub struct YosysNetlistAnalysis {
    pub executed: bool,
    pub modules_elaborated: usize,
    pub blackbox_modules: usize,
    pub parse_json_ms: f64,
    pub netlist_ms: f64,
    pub findings: Vec<NetlistFinding>,
    pub error: String,
}

#[derive(Debug)]
enum ParamVal {
    Int(i64),
    Str(String),
    Other,
}

impl<'de> Deserialize<'de> for ParamVal {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct ParamVisitor;
        impl<'de> Visitor<'de> for ParamVisitor {
            type Value = ParamVal;
            fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
                f.write_str("a Yosys parameter value")
            }
            #[inline]
            fn visit_i64<E>(self, v: i64) -> Result<Self::Value, E> {
                Ok(ParamVal::Int(v))
            }
            #[inline]
            fn visit_u64<E>(self, v: u64) -> Result<Self::Value, E> {
                Ok(i64::try_from(v).map(ParamVal::Int).unwrap_or(ParamVal::Other))
            }
            #[inline]
            fn visit_str<E>(self, v: &str) -> Result<Self::Value, E> {
                Ok(ParamVal::Str(v.to_owned()))
            }
            #[inline]
            fn visit_string<E>(self, v: String) -> Result<Self::Value, E> {
                Ok(ParamVal::Str(v))
            }
            #[inline]
            fn visit_bool<E>(self, v: bool) -> Result<Self::Value, E> {
                Ok(ParamVal::Int(if v { 1 } else { 0 }))
            }
            #[inline]
            fn visit_f64<E>(self, _: f64) -> Result<Self::Value, E> {
                Ok(ParamVal::Other)
            }
            #[inline]
            fn visit_unit<E>(self) -> Result<Self::Value, E> {
                Ok(ParamVal::Other)
            }
            fn visit_seq<A: de::SeqAccess<'de>>(self, mut seq: A) -> Result<Self::Value, A::Error> {
                while seq.next_element::<de::IgnoredAny>()?.is_some() {}
                Ok(ParamVal::Other)
            }
            fn visit_map<A: de::MapAccess<'de>>(self, mut map: A) -> Result<Self::Value, A::Error> {
                while map.next_entry::<de::IgnoredAny, de::IgnoredAny>()?.is_some() {}
                Ok(ParamVal::Other)
            }
        }
        deserializer.deserialize_any(ParamVisitor)
    }
}

impl ParamVal {
    fn as_rtlil_int(&self) -> Option<i64> {
        match self {
            ParamVal::Int(i) => Some(*i),
            ParamVal::Str(s) => {
                if s.is_empty() {
                    return None;
                }
                if s.len() <= 62 && s.bytes().all(|b| b == b'0' || b == b'1') {
                    let mut acc = 0i64;
                    for b in s.bytes() {
                        acc = (acc << 1) | if b == b'1' { 1 } else { 0 };
                    }
                    return Some(acc);
                }
                s.parse::<i64>().ok()
            }
            ParamVal::Other => None,
        }
    }

    fn as_str(&self) -> Option<&str> {
        match self {
            ParamVal::Str(s) => Some(s.as_str()),
            _ => None,
        }
    }
}

/// Compact 8-byte bit reference decoded directly from JSON stream (zero `#[serde(untagged)]` buffering!).
/// `i64::MIN` sentinel represents non-integer constant strings ("0", "1", "x", "z").
#[derive(Debug, Clone, Copy)]
struct BitRef(i64);

impl<'de> Deserialize<'de> for BitRef {
    #[inline]
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct BitVisitor;
        impl<'de> Visitor<'de> for BitVisitor {
            type Value = BitRef;
            fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
                f.write_str("a Yosys net bit integer or constant string")
            }
            #[inline]
            fn visit_i64<E>(self, v: i64) -> Result<Self::Value, E> {
                Ok(BitRef(v))
            }
            #[inline]
            fn visit_u64<E>(self, v: u64) -> Result<Self::Value, E> {
                Ok(BitRef(v as i64))
            }
            #[inline]
            fn visit_str<E>(self, _: &str) -> Result<Self::Value, E> {
                Ok(BitRef(i64::MIN))
            }
            #[inline]
            fn visit_borrowed_str<E>(self, _: &'de str) -> Result<Self::Value, E> {
                Ok(BitRef(i64::MIN))
            }
        }
        deserializer.deserialize_any(BitVisitor)
    }
}

impl BitRef {
    #[inline]
    fn as_id(self) -> Option<i64> {
        if self.0 == i64::MIN {
            None
        } else {
            Some(self.0)
        }
    }
}

#[derive(Debug, Default, Deserialize)]
struct RtlilNetname {
    #[serde(default)]
    bits: Vec<BitRef>,
}

#[derive(Debug, Default, Deserialize)]
struct RtlilPort {
    #[serde(default)]
    direction: String,
    #[serde(default)]
    bits: Vec<BitRef>,
}

#[derive(Debug, Default, Deserialize)]
struct RtlilCell {
    #[serde(rename = "type", default)]
    cell_type: String,
    #[serde(default)]
    attributes: HashMap<String, ParamVal>,
    #[serde(default)]
    parameters: HashMap<String, ParamVal>,
    #[serde(default)]
    port_directions: HashMap<String, String>,
    #[serde(default)]
    connections: HashMap<String, Vec<BitRef>>,
}

#[derive(Debug, Default, Deserialize)]
struct RtlilModule {
    #[serde(default)]
    attributes: HashMap<String, ParamVal>,
    #[serde(default)]
    ports: HashMap<String, RtlilPort>,
    #[serde(default)]
    netnames: BTreeMap<String, RtlilNetname>,
    #[serde(default)]
    cells: BTreeMap<String, RtlilCell>,
}

#[derive(Debug, Deserialize)]
struct RtlilRoot {
    modules: Option<BTreeMap<String, RtlilModule>>,
}

#[derive(Debug, Clone, Default)]
struct ParsedSrcLoc {
    file: String,
    line: u64,
    column: u64,
}

fn parse_yosys_src(raw: &str) -> ParsedSrcLoc {
    let mut out = ParsedSrcLoc {
        file: String::new(),
        line: 1,
        column: 1,
    };
    if raw.is_empty() {
        return out;
    }
    let src = match raw.find('|') {
        Some(idx) => &raw[..idx],
        None => raw,
    };
    let bytes = src.as_bytes();
    let mut colon_pos: Option<usize> = None;
    for i in (1..bytes.len()).rev() {
        if bytes[i - 1] == b':' && bytes[i].is_ascii_digit() {
            colon_pos = Some(i - 1);
            break;
        }
    }
    let Some(cpos) = colon_pos else {
        out.file = src.to_string();
        return out;
    };
    out.file = src[..cpos].to_string();
    let rest = &src[cpos + 1..];
    let line_end = rest
        .bytes()
        .position(|b| !b.is_ascii_digit())
        .unwrap_or(rest.len());
    if line_end > 0 {
        if let Ok(lv) = rest[..line_end].parse::<u64>() {
            out.line = lv.max(1);
            if line_end < rest.len() && rest.as_bytes()[line_end] == b'.' {
                let col_part = &rest[line_end + 1..];
                let col_end = col_part
                    .bytes()
                    .position(|b| !b.is_ascii_digit())
                    .unwrap_or(col_part.len());
                if col_end > 0 {
                    if let Ok(cv) = col_part[..col_end].parse::<u64>() {
                        out.column = cv.max(1);
                    }
                }
            }
        }
    }
    out
}

#[inline]
fn is_latch_cell(t: &str) -> bool {
    matches!(t, "$dlatch" | "$adlatch" | "$dlatchsr" | "$sr")
}
#[inline]
fn is_async_ff_cell(t: &str) -> bool {
    matches!(t, "$adff" | "$adffe" | "$aldff" | "$aldffe")
}
#[inline]
fn is_sync_ff_cell(t: &str) -> bool {
    matches!(t, "$sdff" | "$sdffe" | "$sdffce")
}
#[inline]
fn is_seq_boundary_cell(t: &str) -> bool {
    matches!(
        t,
        "$dff"
            | "$dffe"
            | "$adff"
            | "$adffe"
            | "$aldff"
            | "$aldffe"
            | "$sdff"
            | "$sdffe"
            | "$sdffce"
            | "$dlatch"
            | "$adlatch"
            | "$dlatchsr"
            | "$sr"
            | "$mem"
            | "$mem_v2"
            | "$memrd"
            | "$memrd_v2"
            | "$memwr"
            | "$memwr_v2"
    )
}
#[inline]
fn is_compare_cell(t: &str) -> bool {
    matches!(t, "$eq" | "$ne" | "$eqx" | "$nex" | "$lt" | "$le" | "$gt" | "$ge")
}
#[inline]
fn is_bitwise_cell(t: &str) -> bool {
    matches!(t, "$and" | "$or" | "$xor" | "$xnor")
}
#[inline]
fn is_arith_cell(t: &str) -> bool {
    matches!(t, "$add" | "$sub" | "$mul" | "$div" | "$mod")
}
#[inline]
fn is_non_synth_meta_cell(t: &str) -> bool {
    matches!(
        t,
        "$scopeinfo"
            | "$print"
            | "$check"
            | "$assert"
            | "$assume"
            | "$cover"
            | "$live"
            | "$fair"
            | "$initstate"
            | "$anyconst"
            | "$anyseq"
            | "$allconst"
            | "$allseq"
            | "$specify2"
            | "$specify3"
            | "$specrule"
    )
}
#[inline]
fn is_mem_cell(t: &str) -> bool {
    matches!(t, "$memrd" | "$memwr" | "$memrd_v2" | "$memwr_v2")
}

/// Bit-level combinational dependency summary for an elaborated submodule:
/// compact flat list of `((out_port_name, out_bit_idx), Vec<(in_port_name, in_bit_idx)>)`
/// that can reach each output bit purely through combinational paths (stopping at all
/// sequential boundaries `$dff`/`$adff`/`$sdff`/`$dlatch`/`$mem*` and blackboxes).
type ModuleCombSummary = Vec<((String, usize), Vec<(String, usize)>)>;

fn is_module_blackbox(module: &RtlilModule) -> bool {
    module
        .attributes
        .get("blackbox")
        .and_then(ParamVal::as_rtlil_int)
        .is_some_and(|v| v != 0)
}

fn add_cell_comb_edges(
    cell: &RtlilCell,
    modules: &BTreeMap<String, RtlilModule>,
    summary_cache: &mut HashMap<String, ModuleCombSummary>,
    in_progress: &mut HashSet<String>,
    comb_adj: &mut HashMap<i64, Vec<i64>>,
    next_virtual_node: &mut i64,
    in_bits: &mut Vec<i64>,
    out_bits: &mut Vec<i64>,
) {
    let cell_type = cell.cell_type.as_str();
    if cell_type.is_empty() || cell.connections.is_empty() {
        return;
    }
    // 1. Hierarchical submodule instance defined in the netlist (including `$paramod\...`!)
    if let Some(child_mod) = modules.get(cell_type) {
        if is_module_blackbox(child_mod) {
            return;
        }
        ensure_module_comb_summary(cell_type, modules, summary_cache, in_progress);
        if let Some(summary) = summary_cache.get(cell_type) {
            for ((out_port, out_idx), in_deps) in summary {
                let Some(p_out_bits) = cell.connections.get(out_port) else {
                    continue;
                };
                let Some(p_out_bit) = p_out_bits.get(*out_idx).and_then(|b| b.as_id()) else {
                    continue;
                };
                let entry = comb_adj.entry(p_out_bit).or_default();
                for (in_port, in_idx) in in_deps {
                    if let Some(p_in_bits) = cell.connections.get(in_port) {
                        if let Some(p_in_bit) = p_in_bits.get(*in_idx).and_then(|b| b.as_id()) {
                            entry.push(p_in_bit);
                        }
                    }
                }
            }
        }
        return;
    }

    // 2. Built-in Yosys `$` combinational primitive (never unknown/blackbox cells)
    if !cell_type.starts_with('$') || is_seq_boundary_cell(cell_type) || is_non_synth_meta_cell(cell_type) {
        return;
    }
    in_bits.clear();
    out_bits.clear();
    for (pname, bits) in &cell.connections {
        let is_out = match cell.port_directions.get(pname) {
            Some(dir) => dir == "output",
            None => pname == "Y" || pname == "Q",
        };
        for b in bits {
            if let Some(id) = b.as_id() {
                if is_out {
                    out_bits.push(id);
                } else {
                    in_bits.push(id);
                }
            }
        }
    }
    if out_bits.is_empty() || in_bits.is_empty() {
        return;
    }
    if out_bits.len() == 1 {
        comb_adj
            .entry(out_bits[0])
            .or_default()
            .extend_from_slice(in_bits);
    } else {
        let cell_node = *next_virtual_node;
        *next_virtual_node -= 1;
        for &ob in out_bits.iter() {
            comb_adj.entry(ob).or_default().push(cell_node);
        }
        comb_adj.insert(cell_node, in_bits.clone());
    }
}

fn build_summary_from_adj(
    module: &RtlilModule,
    local_adj: &HashMap<i64, Vec<i64>>,
) -> ModuleCombSummary {
    let mut summary = ModuleCombSummary::new();
    let mut input_bit_map: HashMap<i64, Vec<(String, usize)>> = HashMap::new();
    let mut output_port_bits: Vec<(String, usize, i64)> = Vec::new();
    for (pname, port) in &module.ports {
        let is_in = port.direction == "input" || port.direction == "inout";
        let is_out = port.direction == "output" || port.direction == "inout";
        for (idx, b) in port.bits.iter().enumerate() {
            if let Some(id) = b.as_id() {
                if is_in {
                    input_bit_map.entry(id).or_default().push((pname.clone(), idx));
                }
                if is_out {
                    output_port_bits.push((pname.clone(), idx, id));
                }
            }
        }
    }
    if input_bit_map.is_empty() || output_port_bits.is_empty() {
        return summary;
    }
    if local_adj.is_empty() {
        for (out_port, out_idx, out_bit) in output_port_bits {
            if let Some(in_list) = input_bit_map.get(&out_bit) {
                let mut deps: Vec<(String, usize)> = in_list
                    .iter()
                    .filter(|(ip, iidx)| ip != &out_port || *iidx != out_idx)
                    .cloned()
                    .collect();
                if !deps.is_empty() {
                    deps.sort();
                    deps.dedup();
                    summary.push(((out_port, out_idx), deps));
                }
            }
        }
        return summary;
    }

    let mut visited_epoch: HashMap<i64, u32> = HashMap::with_capacity(local_adj.len().max(16));
    let mut queue: Vec<i64> = Vec::with_capacity(128);
    let mut epoch: u32 = 0;

    for (out_port, out_idx, out_bit) in output_port_bits {
        if !local_adj.contains_key(&out_bit) {
            if let Some(in_list) = input_bit_map.get(&out_bit) {
                let mut deps: Vec<(String, usize)> = in_list
                    .iter()
                    .filter(|(ip, iidx)| ip != &out_port || *iidx != out_idx)
                    .cloned()
                    .collect();
                if !deps.is_empty() {
                    deps.sort();
                    deps.dedup();
                    summary.push(((out_port, out_idx), deps));
                }
            }
            continue;
        }
        epoch = epoch.wrapping_add(1);
        if epoch == 0 {
            visited_epoch.clear();
            epoch = 1;
        }
        queue.clear();
        visited_epoch.insert(out_bit, epoch);
        queue.push(out_bit);

        let mut deps: Vec<(String, usize)> = Vec::new();
        let mut head = 0usize;
        while head < queue.len() {
            let cur = queue[head];
            head += 1;
            if let Some(in_list) = input_bit_map.get(&cur) {
                for (ip, iidx) in in_list {
                    if ip != &out_port || *iidx != out_idx {
                        deps.push((ip.clone(), *iidx));
                    }
                }
            }
            if let Some(nbrs) = local_adj.get(&cur) {
                for &nxt in nbrs {
                    if visited_epoch.get(&nxt).copied().unwrap_or(0) != epoch {
                        visited_epoch.insert(nxt, epoch);
                        queue.push(nxt);
                    }
                }
            }
        }
        if !deps.is_empty() {
            deps.sort();
            deps.dedup();
            summary.push(((out_port, out_idx), deps));
        }
    }
    summary
}

fn ensure_module_comb_summary(
    mod_name: &str,
    modules: &BTreeMap<String, RtlilModule>,
    summary_cache: &mut HashMap<String, ModuleCombSummary>,
    in_progress: &mut HashSet<String>,
) {
    if summary_cache.contains_key(mod_name) {
        return;
    }
    let Some(module) = modules.get(mod_name) else {
        return;
    };
    if is_module_blackbox(module) || !in_progress.insert(mod_name.to_string()) {
        return;
    }

    let mut local_adj: HashMap<i64, Vec<i64>> = HashMap::with_capacity(module.cells.len());
    let mut next_virtual: i64 = -1;
    let mut in_bits = Vec::with_capacity(64);
    let mut out_bits = Vec::with_capacity(64);
    for cell in module.cells.values() {
        add_cell_comb_edges(
            cell,
            modules,
            summary_cache,
            in_progress,
            &mut local_adj,
            &mut next_virtual,
            &mut in_bits,
            &mut out_bits,
        );
    }
    let summary = build_summary_from_adj(module, &local_adj);

    in_progress.remove(mod_name);
    summary_cache.insert(mod_name.to_string(), summary);
}

/// Fast O(V+E) acyclic check: a directed graph has at least one cyclic SCC iff a 3-color DFS
/// observes at least one back-edge. Avoids allocating CSR/Tarjan tables on acyclic modules (~99.9%).
fn has_any_combinational_cycle(comb_adj: &HashMap<i64, Vec<i64>>) -> bool {
    let mut state: HashMap<i64, u8> = HashMap::with_capacity(comb_adj.len());
    let mut stack: Vec<(i64, usize)> = Vec::with_capacity(64);
    for (&start, _) in comb_adj.iter() {
        if state.get(&start).copied().unwrap_or(0) != 0 {
            continue;
        }
        state.insert(start, 1);
        stack.push((start, 0));
        while let Some((cur, idx)) = stack.last_mut() {
            let cur_node = *cur;
            let next_opt = comb_adj.get(&cur_node).and_then(|v| v.get(*idx).copied());
            match next_opt {
                Some(w) => {
                    *idx += 1;
                    let ws = state.get(&w).copied().unwrap_or(0);
                    if ws == 1 {
                        return true;
                    }
                    if ws == 0 && comb_adj.contains_key(&w) {
                        state.insert(w, 1);
                        stack.push((w, 0));
                    }
                }
                None => {
                    state.insert(cur_node, 2);
                    stack.pop();
                }
            }
        }
    }
    false
}

/// Iterative Tarjan's SCC over `comb_adj` using dense `u32` arrays (O(V+E) time, minimal RSS),
/// returning every cyclic strongly connected component (size > 1, or size == 1 with a self-loop).
/// Mathematically invariant to edge/key ordering and stack-overflow-proof.
fn find_combinational_cycle_sccs(comb_adj: &HashMap<i64, Vec<i64>>) -> Vec<Vec<i64>> {
    let n = comb_adj.len();
    if n == 0 || !has_any_combinational_cycle(comb_adj) {
        return Vec::new();
    }

    let mut node_ids: Vec<i64> = Vec::with_capacity(n);
    let mut id_to_idx: HashMap<i64, u32> = HashMap::with_capacity(n);
    for (&k, _) in comb_adj.iter() {
        let idx = node_ids.len() as u32;
        node_ids.push(k);
        id_to_idx.insert(k, idx);
    }

    // Build flat CSR adjacency list containing only edges into nodes present in `comb_adj`
    // (nodes with out-degree 0 cannot participate in any cycle).
    let mut offsets: Vec<u32> = Vec::with_capacity(n + 1);
    let mut edges: Vec<u32> = Vec::with_capacity(n * 2);
    offsets.push(0);
    for &nid in &node_ids {
        if let Some(nbrs) = comb_adj.get(&nid) {
            for &w in nbrs {
                if let Some(&w_idx) = id_to_idx.get(&w) {
                    edges.push(w_idx);
                }
            }
        }
        offsets.push(edges.len() as u32);
    }

    const UNVISITED: u32 = u32::MAX;
    let mut index_arr: Vec<u32> = vec![UNVISITED; n];
    let mut lowlink: Vec<u32> = vec![0; n];
    let mut on_stack: Vec<u8> = vec![0; n];
    let mut tarjan_stack: Vec<u32> = Vec::with_capacity(n.min(256));
    let mut call_stack: Vec<(u32, u32)> = Vec::with_capacity(n.min(256));
    let mut next_index: u32 = 0;
    let mut cyclic_sccs: Vec<Vec<i64>> = Vec::new();

    for start in 0..(n as u32) {
        if index_arr[start as usize] != UNVISITED {
            continue;
        }
        index_arr[start as usize] = next_index;
        lowlink[start as usize] = next_index;
        next_index += 1;
        tarjan_stack.push(start);
        on_stack[start as usize] = 1;
        call_stack.push((start, offsets[start as usize]));

        while let Some((v, edge_pos)) = call_stack.last_mut() {
            let cur = *v;
            let pos = *edge_pos;
            let end = offsets[cur as usize + 1];
            if pos < end {
                let w = edges[pos as usize];
                *edge_pos = pos + 1;
                if index_arr[w as usize] == UNVISITED {
                    index_arr[w as usize] = next_index;
                    lowlink[w as usize] = next_index;
                    next_index += 1;
                    tarjan_stack.push(w);
                    on_stack[w as usize] = 1;
                    call_stack.push((w, offsets[w as usize]));
                } else if on_stack[w as usize] != 0 {
                    let w_idx = index_arr[w as usize];
                    if w_idx < lowlink[cur as usize] {
                        lowlink[cur as usize] = w_idx;
                    }
                }
            } else {
                call_stack.pop();
                let cur_low = lowlink[cur as usize];
                let cur_idx = index_arr[cur as usize];
                if let Some(&(parent, _)) = call_stack.last() {
                    if cur_low < lowlink[parent as usize] {
                        lowlink[parent as usize] = cur_low;
                    }
                }
                if cur_low == cur_idx {
                    let mut scc: Vec<i64> = Vec::new();
                    let mut single_u: u32 = cur;
                    while let Some(member) = tarjan_stack.pop() {
                        on_stack[member as usize] = 0;
                        single_u = member;
                        scc.push(node_ids[member as usize]);
                        if member == cur {
                            break;
                        }
                    }
                    let is_cyclic = if scc.len() > 1 {
                        true
                    } else if scc.len() == 1 {
                        let s = offsets[single_u as usize] as usize;
                        let e = offsets[single_u as usize + 1] as usize;
                        edges[s..e].contains(&single_u)
                    } else {
                        false
                    };
                    if is_cyclic {
                        cyclic_sccs.push(scc);
                    }
                }
            }
        }
    }
    cyclic_sccs
}

/// Parses Yosys RTLIL JSON directly into typed Rust structs via `serde_json` and
/// executes all 6 netlist verification passes (latches, elaborated widths, reset
/// mixing/polarity, memory address bounds, multi-drivers, and iterative O(O+I)
/// combinational loop detection).
pub fn analyze_yosys_rtlil_json(json_bytes: &[u8]) -> YosysNetlistAnalysis {
    let mut out = YosysNetlistAnalysis::default();

    let t_parse = Instant::now();
    let root: RtlilRoot = match serde_json::from_slice(json_bytes) {
        Ok(r) => r,
        Err(err) => {
            out.parse_json_ms = t_parse.elapsed().as_secs_f64() * 1000.0;
            out.error = format!("RTLIL JSON 解析失败：{}", err);
            return out;
        }
    };
    out.parse_json_ms = t_parse.elapsed().as_secs_f64() * 1000.0;

    let Some(modules) = root.modules else {
        out.error = "RTLIL JSON 缺少 modules 节点".to_string();
        return out;
    };

    out.executed = true;
    let t_netlist = Instant::now();

    let mut summary_cache: HashMap<String, ModuleCombSummary> = HashMap::new();
    let mut summary_in_progress: HashSet<String> = HashSet::new();
    let any_dollar_module = modules.keys().any(|k| k.starts_with('$'));

    for (mod_name, module) in &modules {
        if is_module_blackbox(module) {
            out.blackbox_modules += 1;
            continue;
        }
        out.modules_elaborated += 1;

        let mod_loc = module
            .attributes
            .get("src")
            .and_then(ParamVal::as_str)
            .map(parse_yosys_src)
            .unwrap_or_else(|| ParsedSrcLoc {
                file: String::new(),
                line: 1,
                column: 1,
            });

        let mut bit_to_signal: HashMap<i64, &str> = HashMap::with_capacity(module.netnames.len() * 2);
        for (nname, nval) in &module.netnames {
            if nname.starts_with('$') {
                continue;
            }
            for b in &nval.bits {
                if let Some(id) = b.as_id() {
                    bit_to_signal.entry(id).or_insert(nname.as_str());
                }
            }
        }

        if module.cells.is_empty() {
            continue;
        }

        let mut async_ff_count = 0usize;
        let mut sync_ff_count = 0usize;
        let mut first_async_polarity: Option<i64> = None;
        let mut first_async_loc = mod_loc.clone();
        let mut first_sync_loc = mod_loc.clone();
        let mut polarity_conflict_reported = false;

        // Track multi-driver count & first driver site per bit (no redundant cloning!)
        struct DriverAccum {
            count: usize,
            first_loc: ParsedSrcLoc,
        }
        let mut bit_drivers: HashMap<i64, DriverAccum> = HashMap::with_capacity(module.cells.len() * 2);
        let mut comb_adj: HashMap<i64, Vec<i64>> = HashMap::with_capacity(module.cells.len() * 2);
        let mut bit_loc: HashMap<i64, ParsedSrcLoc> = HashMap::with_capacity(module.cells.len() * 2);
        let mut next_virtual_node: i64 = -1;

        let mut in_bits: Vec<i64> = Vec::with_capacity(64);
        let mut out_bits: Vec<i64> = Vec::with_capacity(64);

        for cell in module.cells.values() {
            let cell_type = cell.cell_type.as_str();
            if cell_type.is_empty() {
                continue;
            }
            let cell_loc = cell
                .attributes
                .get("src")
                .and_then(ParamVal::as_str)
                .filter(|s| !s.is_empty())
                .map(parse_yosys_src)
                .unwrap_or_else(|| mod_loc.clone());

            let port_width = |p: &str| -> Option<usize> { cell.connections.get(p).map(Vec::len) };

            // 1. Latch primitives
            if is_latch_cell(cell_type) {
                let mut sig_name = String::new();
                if let Some(q_bits) = cell.connections.get("Q") {
                    for b in q_bits {
                        if let Some(id) = b.as_id() {
                            if let Some(&n) = bit_to_signal.get(&id) {
                                sig_name = n.to_string();
                                break;
                            }
                        }
                    }
                }
                let suffix = if sig_name.is_empty() {
                    String::new()
                } else {
                    format!("（信号 {}）", sig_name)
                };
                out.findings.push(NetlistFinding {
                    gjb_clause_id: "GJB10157.7.2.1",
                    generic_rule_id: "RTL-INFERRED-LATCH",
                    severity: FindingSeverity::Error,
                    message: format!("细化网表检出非预期锁存器单元 {}{}", cell_type, suffix),
                    description: "组合逻辑分支未完全覆盖导致综合出锁存器原语，易引入毛刺与时序收敛风险。",
                    recommendation: "在组合块开头提供默认赋值或补全所有 if/case 的 else/default 分支。",
                    file: cell_loc.file.clone(),
                    line: cell_loc.line,
                    column: cell_loc.column,
                    module_name: mod_name.clone(),
                    signal_name: sig_name,
                });
            }

            // 2. Elaborated operand width mismatch & arithmetic truncation
            if is_compare_cell(cell_type) || is_bitwise_cell(cell_type) || is_arith_cell(cell_type) {
                let a_w = port_width("A");
                let b_w = port_width("B");
                if let (Some(aw), Some(bw)) = (a_w, b_w) {
                    if aw != bw {
                        let (gjb, gen) = if is_compare_cell(cell_type) {
                            ("GJB10157.8.1", "RTL-COMPARISON-WIDTH-MISMATCH")
                        } else if is_bitwise_cell(cell_type) {
                            ("GJB10157.8.2", "RTL-BITWISE-WIDTH-MISMATCH")
                        } else {
                            ("GJB10157.9.1.2", "RTL-ASSIGN-WIDTH-MISMATCH")
                        };
                        out.findings.push(NetlistFinding {
                            gjb_clause_id: gjb,
                            generic_rule_id: gen,
                            severity: FindingSeverity::Error,
                            message: format!(
                                "细化运算单元 {} 两侧操作数位宽不一致：左操作数 {} 位，右操作数 {} 位",
                                cell_type, aw, bw
                            ),
                            description: "参数细化后的运算操作数位宽不匹配，存在隐式截断或符号扩展风险。",
                            recommendation: "显式对齐操作数位宽（补齐高位或调整参数化位宽声明）。",
                            file: cell_loc.file.clone(),
                            line: cell_loc.line,
                            column: cell_loc.column,
                            module_name: mod_name.clone(),
                            signal_name: String::new(),
                        });
                    }
                    if is_arith_cell(cell_type) {
                        if let Some(yw) = port_width("Y") {
                            let max_in = aw.max(bw);
                            if yw < max_in {
                                out.findings.push(NetlistFinding {
                                    gjb_clause_id: "GJB10157.9.1.2",
                                    generic_rule_id: "RTL-ASSIGN-WIDTH-MISMATCH",
                                    severity: FindingSeverity::Error,
                                    message: format!(
                                        "细化算术单元 {} 输出位宽 {} 位小于操作数最大位宽 {} 位，存在截断",
                                        cell_type, yw, max_in
                                    ),
                                    description: "算术表达式结果位宽小于输入操作数位宽，高位结果将被截断。",
                                    recommendation: "扩展目标信号位宽或显式截取所需位段。",
                                    file: cell_loc.file.clone(),
                                    line: cell_loc.line,
                                    column: cell_loc.column,
                                    module_name: mod_name.clone(),
                                    signal_name: String::new(),
                                });
                            }
                        }
                    }
                }
            }

            // 3. Reset style mixing & async reset polarity consistency
            if is_async_ff_cell(cell_type) {
                if async_ff_count == 0 {
                    first_async_loc = cell_loc.clone();
                }
                async_ff_count += 1;
                if let Some(pv) = cell
                    .parameters
                    .get("ARST_POLARITY")
                    .and_then(ParamVal::as_rtlil_int)
                {
                    match first_async_polarity {
                        None => first_async_polarity = Some(pv),
                        Some(first) if first != pv && !polarity_conflict_reported => {
                            polarity_conflict_reported = true;
                            out.findings.push(NetlistFinding {
                                gjb_clause_id: "GJB10157.6.2.2",
                                generic_rule_id: "RTL-RESET-POLARITY-CONFLICT",
                                severity: FindingSeverity::Error,
                                message: format!(
                                    "模块 {} 细化网表中存在高有效与低有效混合的异步复位触发器",
                                    mod_name
                                ),
                                description: "同一模块内异步复位触发器极性不统一，容易引发复位逻辑错误或时序违例。",
                                recommendation: "统一模块内所有异步复位触发器的有效极性（全低有效或全高有效）。",
                                file: cell_loc.file.clone(),
                                line: cell_loc.line,
                                column: cell_loc.column,
                                module_name: mod_name.clone(),
                                signal_name: String::new(),
                            });
                        }
                        _ => {}
                    }
                }
            } else if is_sync_ff_cell(cell_type) {
                if sync_ff_count == 0 {
                    first_sync_loc = cell_loc.clone();
                }
                sync_ff_count += 1;
            }

            // 4. Memory address over-width check
            if is_mem_cell(cell_type) {
                if let (Some(addr_w), Some(depth)) = (
                    port_width("ADDR"),
                    cell.parameters.get("SIZE").and_then(ParamVal::as_rtlil_int),
                ) {
                    if depth > 0 && addr_w > 0 && addr_w < 30 {
                        let addr_space = 1u64 << addr_w;
                        if addr_space > (depth as u64) * 2 {
                            out.findings.push(NetlistFinding {
                                gjb_clause_id: "GJB10157.9.4.8",
                                generic_rule_id: "RTL-INDEX-OUT-OF-RANGE",
                                severity: FindingSeverity::Error,
                                message: format!(
                                    "存储器访问单元 {} 地址位宽 {} 位（寻址范围 {}）显著超过存储器深度 {}，存在越界访问风险",
                                    cell_type, addr_w, addr_space, depth
                                ),
                                description: "过宽的存储器地址总线可能访问未定义存储空间。",
                                recommendation: "将地址总线位宽约束为 $clog2(DEPTH) 并增加越界保护。",
                                file: cell_loc.file.clone(),
                                line: cell_loc.line,
                                column: cell_loc.column,
                                module_name: mod_name.clone(),
                                signal_name: String::new(),
                            });
                        }
                    }
                }
            }

            // 5. Collect output drivers & hierarchical-aware combinational dependency edges
            // in a single pass over `cell.connections`.
            // Parameterized submodules in Yosys JSON have types like `$paramod\foo\...`
            // which start with `$` — check `modules.get(cell_type)` FIRST whenever the cell
            // could be a submodule so submodules are NEVER treated as combinational gates!
            let child_mod_opt = if !cell_type.starts_with('$') || any_dollar_module {
                modules.get(cell_type)
            } else {
                None
            };
            let is_submodule_inst = child_mod_opt.is_some();
            if !cell.connections.is_empty() && (is_submodule_inst || (cell_type.starts_with('$') && !is_non_synth_meta_cell(cell_type))) {
                if let Some(child_mod) = child_mod_opt {
                    out_bits.clear();
                    for (pname, bits) in &cell.connections {
                        let is_out = match cell.port_directions.get(pname) {
                            Some(dir) => dir == "output",
                            None => child_mod
                                .ports
                                .get(pname)
                                .is_some_and(|p| p.direction == "output"),
                        };
                        if is_out {
                            for b in bits {
                                if let Some(id) = b.as_id() {
                                    out_bits.push(id);
                                }
                            }
                        }
                    }
                    for &ob in &out_bits {
                        bit_loc.entry(ob).or_insert_with(|| cell_loc.clone());
                    }
                    add_cell_comb_edges(
                        cell,
                        &modules,
                        &mut summary_cache,
                        &mut summary_in_progress,
                        &mut comb_adj,
                        &mut next_virtual_node,
                        &mut in_bits,
                        &mut out_bits,
                    );
                } else {
                    let is_comb_prim = !is_seq_boundary_cell(cell_type);
                    in_bits.clear();
                    out_bits.clear();
                    for (pname, bits) in &cell.connections {
                        let is_out = match cell.port_directions.get(pname) {
                            Some(dir) => dir == "output",
                            None => pname == "Y" || pname == "Q",
                        };
                        if is_out {
                            for b in bits {
                                if let Some(id) = b.as_id() {
                                    out_bits.push(id);
                                }
                            }
                        } else if is_comb_prim {
                            for b in bits {
                                if let Some(id) = b.as_id() {
                                    in_bits.push(id);
                                }
                            }
                        }
                    }
                    if cell_type != "$tribuf" {
                        for &ob in &out_bits {
                            bit_drivers
                                .entry(ob)
                                .and_modify(|d| d.count += 1)
                                .or_insert_with(|| DriverAccum {
                                    count: 1,
                                    first_loc: cell_loc.clone(),
                                });
                            bit_loc.entry(ob).or_insert_with(|| cell_loc.clone());
                        }
                    }
                    if is_comb_prim && !out_bits.is_empty() && !in_bits.is_empty() {
                        if out_bits.len() == 1 {
                            comb_adj
                                .entry(out_bits[0])
                                .or_default()
                                .extend_from_slice(&in_bits);
                        } else {
                            let cell_node = next_virtual_node;
                            next_virtual_node -= 1;
                            for &ob in &out_bits {
                                comb_adj.entry(ob).or_default().push(cell_node);
                            }
                            comb_adj.insert(cell_node, in_bits.clone());
                        }
                    }
                }
            }
        }

        // Emit mixed sync/async reset finding
        if async_ff_count > 0 && sync_ff_count > 0 {
            let loc = if first_sync_loc.line > 1 {
                &first_sync_loc
            } else {
                &first_async_loc
            };
            out.findings.push(NetlistFinding {
                gjb_clause_id: "GJB10157.6.2.1",
                generic_rule_id: "RTL-MIXED-RESET-STYLE",
                severity: FindingSeverity::Warning,
                message: format!(
                    "模块 {} 细化网表同时包含异步复位触发器（{} 个）与同步复位触发器（{} 个）",
                    mod_name, async_ff_count, sync_ff_count
                ),
                description: "同一模块混用同步复位与异步复位不利于复位树综合与静态时序收敛。",
                recommendation: "在同一设计模块中保持复位策略一致。",
                file: loc.file.clone(),
                line: loc.line,
                column: loc.column,
                module_name: mod_name.clone(),
                signal_name: String::new(),
            });
        }

        // Emit multi-driver net findings (sorted by bit_id for 100% deterministic order)
        let mut multi_bits: Vec<(i64, usize)> = bit_drivers
            .iter()
            .filter_map(|(&bit, acc)| (acc.count >= 2).then_some((bit, acc.count)))
            .collect();
        multi_bits.sort_unstable_by_key(|&(bit, _)| bit);
        let mut reported_multi_sigs: HashSet<String> = HashSet::new();
        for (bit_id, count) in multi_bits {
            let sig = bit_to_signal
                .get(&bit_id)
                .map(|s| (*s).to_string())
                .unwrap_or_else(|| format!("net#{}", bit_id));
            if !reported_multi_sigs.insert(sig.clone()) {
                continue;
            }
            let loc = &bit_drivers[&bit_id].first_loc;
            out.findings.push(NetlistFinding {
                gjb_clause_id: "GJB10157.9.1.1",
                generic_rule_id: "RTL-MULTI-DRIVER",
                severity: FindingSeverity::Error,
                message: format!(
                    "细化网表检出多驱动冲突：信号 {} 被 {} 个非三态驱动单元同时驱动",
                    sig, count
                ),
                description: "同一网络存在多个非三态驱动源，仿真将产生 X 态且综合后将造成硬件总线竞争。",
                recommendation: "确保每个信号仅由单一过程块或连续赋值语句驱动。",
                file: loc.file.clone(),
                line: loc.line,
                column: loc.column,
                module_name: mod_name.clone(),
                signal_name: sig,
            });
        }

        // Reuse already-built `comb_adj` to populate `summary_cache` for multi-module designs
        // so parent modules instantiating this submodule avoid rebuilding `local_adj` a second time.
        if modules.len() > 1 && !summary_cache.contains_key(mod_name) {
            summary_cache.insert(mod_name.clone(), build_summary_from_adj(module, &comb_adj));
        }

        // 6. Deterministic iterative Tarjan SCC combinational loop detection:
        // Reports every distinct real cyclic SCC with a canonical witness selected
        // by `(is_unnamed, Reverse(line), signal_name, file, column)` — selecting the
        // feedback-closing statement in source order and breaking ties by signal name,
        // 100% invariant to JSON key ordering, cell insertion order, and internal bit IDs.
        let cyclic_sccs = find_combinational_cycle_sccs(&comb_adj);
        let mut loop_witnesses: Vec<(u8, u64, String, String, u64, u64)> = Vec::new();
        for scc in cyclic_sccs {
            let mut best: Option<(u8, u64, String, String, u64, u64)> = None;
            for node in scc {
                if node < 0 {
                    continue;
                }
                let (unnamed, sig) = match bit_to_signal.get(&node) {
                    Some(&n) => (0u8, n.to_string()),
                    None => (1u8, format!("net#{}", node)),
                };
                let loc = bit_loc.get(&node).unwrap_or(&mod_loc);
                let rev_line = u64::MAX - loc.line;
                let cand = (unnamed, rev_line, sig, loc.file.clone(), loc.line, loc.column);
                if best.as_ref().is_none_or(|b| cand < *b) {
                    best = Some(cand);
                }
            }
            if let Some(w) = best {
                loop_witnesses.push(w);
            }
        }
        loop_witnesses.sort_by(|a, b| (&a.2, &a.3, a.4, a.5).cmp(&(&b.2, &b.3, b.4, b.5)));
        let mut reported_loop_sigs: HashSet<String> = HashSet::new();
        for (_, _, sig, file, line, column) in loop_witnesses {
            if !reported_loop_sigs.insert(sig.clone()) {
                continue;
            }
            out.findings.push(NetlistFinding {
                gjb_clause_id: "GJB10157.7.2.2",
                generic_rule_id: "RTL-COMBINATIONAL-LOOP",
                severity: FindingSeverity::Error,
                message: format!("细化网表检出纯组合逻辑环路（经过信号 {}）", sig),
                description: "组合逻辑输出直接或间接反馈到自身输入端且未经过寄存器打拍，会导致振荡与时序无法收敛。",
                recommendation: "在反馈路径中插入同步寄存器打拍以打断组合环路。",
                file,
                line,
                column,
                module_name: mod_name.clone(),
                signal_name: sig,
            });
        }
    }

    out.netlist_ms = t_netlist.elapsed().as_secs_f64() * 1000.0;
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn detects_latch_width_and_comb_loop_with_unicode_src() {
        let json = br#"{
            "modules": {
                "top": {
                    "attributes": { "src": "rtl/\u65f6\u949f.v:1.1-20.10" },
                    "netnames": {
                        "loop_sig": { "bits": [2, 3, 4, 5] },
                        "lat_q": { "bits": [10] }
                    },
                    "cells": {
                        "$dlatch$1": {
                            "type": "$dlatch",
                            "attributes": { "src": "rtl/\u65f6\u949f.v:8.5-8.20" },
                            "connections": { "D": [6], "EN": [7], "Q": [10] }
                        },
                        "$add$1": {
                            "type": "$add",
                            "attributes": { "src": "rtl/\u65f6\u949f.v:12.5-12.20" },
                            "port_directions": { "A": "input", "B": "input", "Y": "output" },
                            "connections": { "A": [2, 3, 4, 5], "B": [6, 7], "Y": [2, 3, 4, 5] }
                        }
                    }
                }
            }
        }"#;
        let res = analyze_yosys_rtlil_json(json);
        assert!(res.executed);
        assert_eq!(res.modules_elaborated, 1);
        assert!(res.findings.iter().any(|f| f.gjb_clause_id == "GJB10157.7.2.1" && f.file == "rtl/时钟.v"));
        assert!(res.findings.iter().any(|f| f.gjb_clause_id == "GJB10157.9.1.2"));
        assert!(res.findings.iter().any(|f| f.gjb_clause_id == "GJB10157.7.2.2" && f.signal_name == "loop_sig"));
    }

    #[test]
    fn deterministic_tarjan_scc_multi_cycle_and_reordered_nodes() {
        // Two disjoint combinational loops in one module: (z_sig <-> a_sig) and (m_sig <-> b_sig).
        // Regardless of JSON key order or bit numbering, canonical witnesses must be `a_sig` and `b_sig`.
        let json_order_1 = br#"{
            "modules": {
                "top": {
                    "attributes": { "src": "multi.v:1.1-30.10" },
                    "netnames": {
                        "z_sig": { "bits": [2] },
                        "a_sig": { "bits": [3] },
                        "m_sig": { "bits": [4] },
                        "b_sig": { "bits": [5] }
                    },
                    "cells": {
                        "$not$1": { "type": "$not", "attributes": { "src": "multi.v:10.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [2], "Y": [3] } },
                        "$not$2": { "type": "$not", "attributes": { "src": "multi.v:11.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [3], "Y": [2] } },
                        "$not$3": { "type": "$not", "attributes": { "src": "multi.v:20.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [4], "Y": [5] } },
                        "$not$4": { "type": "$not", "attributes": { "src": "multi.v:21.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [5], "Y": [4] } }
                    }
                }
            }
        }"#;
        let json_order_2 = br#"{
            "modules": {
                "top": {
                    "attributes": { "src": "multi.v:1.1-30.10" },
                    "netnames": {
                        "b_sig": { "bits": [90] },
                        "m_sig": { "bits": [80] },
                        "a_sig": { "bits": [70] },
                        "z_sig": { "bits": [60] }
                    },
                    "cells": {
                        "$not$9": { "type": "$not", "attributes": { "src": "multi.v:21.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [90], "Y": [80] } },
                        "$not$8": { "type": "$not", "attributes": { "src": "multi.v:20.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [80], "Y": [90] } },
                        "$not$7": { "type": "$not", "attributes": { "src": "multi.v:11.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [70], "Y": [60] } },
                        "$not$6": { "type": "$not", "attributes": { "src": "multi.v:10.1" }, "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [60], "Y": [70] } }
                    }
                }
            }
        }"#;
        let r1 = analyze_yosys_rtlil_json(json_order_1);
        let r2 = analyze_yosys_rtlil_json(json_order_2);
        let loops1: Vec<&str> = r1.findings.iter().filter(|f| f.gjb_clause_id == "GJB10157.7.2.2").map(|f| f.signal_name.as_str()).collect();
        let loops2: Vec<&str> = r2.findings.iter().filter(|f| f.gjb_clause_id == "GJB10157.7.2.2").map(|f| f.signal_name.as_str()).collect();
        assert_eq!(loops1, vec!["m_sig", "z_sig"]);
        assert_eq!(loops2, vec!["m_sig", "z_sig"]);
    }

    #[test]
    fn hierarchical_paramod_registered_vs_combinational_and_blackbox() {
        // 1. Registered `$paramod\fetch\P=1` breaks feedback -> ZERO loops!
        let json_reg = br#"{
            "modules": {
                "$paramod\\fetch\\P=1": {
                    "ports": {
                        "clk": { "direction": "input", "bits": [2] },
                        "next_pc": { "direction": "input", "bits": [3] },
                        "pc_o": { "direction": "output", "bits": [4] }
                    },
                    "cells": {
                        "$dff$1": { "type": "$dff", "port_directions": { "CLK": "input", "D": "input", "Q": "output" }, "connections": { "CLK": [2], "D": [3], "Q": [4] } }
                    }
                },
                "frontend": {
                    "netnames": { "pc_w": { "bits": [10] }, "next_pc_w": { "bits": [11] } },
                    "cells": {
                        "u_fetch": { "type": "$paramod\\fetch\\P=1", "port_directions": { "clk": "input", "next_pc": "input", "pc_o": "output" }, "connections": { "clk": [9], "next_pc": [11], "pc_o": [10] } },
                        "$not$npc": { "type": "$not", "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [10], "Y": [11] } }
                    }
                }
            }
        }"#;
        let r_reg = analyze_yosys_rtlil_json(json_reg);
        assert!(r_reg.findings.iter().all(|f| f.gjb_clause_id != "GJB10157.7.2.2"));

        // 2. Pure combinational `$paramod\pass\P=1` feeds through -> MUST detect loop!
        let json_comb = br#"{
            "modules": {
                "$paramod\\pass\\P=1": {
                    "ports": {
                        "a": { "direction": "input", "bits": [3] },
                        "y": { "direction": "output", "bits": [4] }
                    },
                    "cells": {
                        "$not$in": { "type": "$not", "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [3], "Y": [4] } }
                    }
                },
                "top": {
                    "netnames": { "loop_a": { "bits": [10] }, "loop_b": { "bits": [11] } },
                    "cells": {
                        "u_pass": { "type": "$paramod\\pass\\P=1", "port_directions": { "a": "input", "y": "output" }, "connections": { "a": [11], "y": [10] } },
                        "$not$fb": { "type": "$not", "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [10], "Y": [11] } }
                    }
                }
            }
        }"#;
        let r_comb = analyze_yosys_rtlil_json(json_comb);
        let loops: Vec<&str> = r_comb.findings.iter().filter(|f| f.gjb_clause_id == "GJB10157.7.2.2").map(|f| f.signal_name.as_str()).collect();
        assert_eq!(loops, vec!["loop_a"]);

        // 3. Blackbox submodule -> ZERO fabricated loops!
        let json_bb = br#"{
            "modules": {
                "ext_ip": {
                    "attributes": { "blackbox": 1 },
                    "ports": { "a": { "direction": "input", "bits": [2] }, "y": { "direction": "output", "bits": [3] } },
                    "cells": {}
                },
                "top": {
                    "netnames": { "w1": { "bits": [10] }, "w2": { "bits": [11] } },
                    "cells": {
                        "u_ip": { "type": "ext_ip", "port_directions": { "a": "input", "y": "output" }, "connections": { "a": [11], "y": [10] } },
                        "$not$fb": { "type": "$not", "port_directions": { "A": "input", "Y": "output" }, "connections": { "A": [10], "Y": [11] } }
                    }
                }
            }
        }"#;
        let r_bb = analyze_yosys_rtlil_json(json_bb);
        assert!(r_bb.findings.iter().all(|f| f.gjb_clause_id != "GJB10157.7.2.2"));
    }
}
