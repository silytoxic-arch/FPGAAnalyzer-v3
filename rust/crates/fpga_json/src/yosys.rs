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
fn is_mem_cell(t: &str) -> bool {
    matches!(t, "$memrd" | "$memwr" | "$memrd_v2" | "$memwr_v2")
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

    for (mod_name, module) in &modules {
        let is_blackbox = module
            .attributes
            .get("blackbox")
            .and_then(ParamVal::as_rtlil_int)
            .is_some_and(|v| v != 0);
        if is_blackbox {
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

            // 5. Collect output drivers & O(O+I) bipartite combinational dependency edges
            if cell_type.starts_with('$') && !cell.connections.is_empty() {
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
                if !is_seq_boundary_cell(cell_type) && !out_bits.is_empty() && !in_bits.is_empty() {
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

        // 6. Iterative 3-color DFS combinational loop detection (zero recursion stack overflow risk!)
        let mut color: HashMap<i64, u8> = HashMap::with_capacity(comb_adj.len());
        let mut stack: Vec<(i64, usize)> = Vec::with_capacity(128);

        let mut start_nodes: Vec<i64> = comb_adj.keys().copied().filter(|&k| k >= 0).collect();
        start_nodes.sort_unstable();

        'outer: for start in start_nodes {
            if color.get(&start).copied().unwrap_or(0) != 0 {
                continue;
            }
            color.insert(start, 1);
            stack.clear();
            stack.push((start, 0));

            while let Some((node, edge_idx)) = stack.last_mut() {
                let cur = *node;
                let idx = *edge_idx;
                let next_opt = comb_adj.get(&cur).and_then(|adj| adj.get(idx).copied());
                match next_opt {
                    Some(nxt) => {
                        *edge_idx += 1;
                        let c = color.get(&nxt).copied().unwrap_or(0);
                        if c == 1 {
                            let report_bit = if nxt >= 0 { nxt } else { cur };
                            let sig = bit_to_signal
                                .get(&report_bit)
                                .map(|s| (*s).to_string())
                                .unwrap_or_else(|| format!("net#{}", report_bit));
                            let loc = bit_loc.get(&report_bit).unwrap_or(&mod_loc);
                            out.findings.push(NetlistFinding {
                                gjb_clause_id: "GJB10157.7.2.2",
                                generic_rule_id: "RTL-COMBINATIONAL-LOOP",
                                severity: FindingSeverity::Error,
                                message: format!("细化网表检出纯组合逻辑环路（经过信号 {}）", sig),
                                description: "组合逻辑输出直接或间接反馈到自身输入端且未经过寄存器打拍，会导致振荡与时序无法收敛。",
                                recommendation: "在反馈路径中插入同步寄存器打拍以打断组合环路。",
                                file: loc.file.clone(),
                                line: loc.line,
                                column: loc.column,
                                module_name: mod_name.clone(),
                                signal_name: sig,
                            });
                            break 'outer;
                        } else if c == 0 {
                            color.insert(nxt, 1);
                            stack.push((nxt, 0));
                        }
                    }
                    None => {
                        color.insert(cur, 2);
                        stack.pop();
                    }
                }
            }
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
}
