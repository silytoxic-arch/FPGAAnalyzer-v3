use std::ffi::{CStr, CString};
use std::os::raw::c_char;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::slice;

use fpga_bits::{
    eval_comparison_scalar, eval_multiplicative_bits_into, eval_reduction_scalar,
    eval_shift_bits_into, CmpOp, ReductionOp, ShiftOp,
};
use fpga_engine::{
    analyze_files_batch, count_source_lines, evaluate_header_policy, find_cycles_dedup_by_nodes,
    native_verilog_comment_counts, scan_verilog_long_lines, strip_comments_preserving_lines,
    FileBatchInput, HdlLanguage, HeaderKeyword, LineCounts, LongLineMatch, NativeCommentCounts,
};

pub const FPGA_RUST_ABI_VERSION: u32 = 3;

#[repr(C)]
pub struct FpgaReportViolationC {
    pub rule_id: *mut c_char,
    pub severity: *mut c_char,
    pub file: *mut c_char,
    pub line: u64,
    pub message: *mut c_char,
}

#[repr(C)]
pub struct FpgaReportParseResultC {
    pub status: u32,
    pub violations: *mut FpgaReportViolationC,
    pub violations_len: usize,
    pub errors: *mut *mut c_char,
    pub errors_len: usize,
}

#[repr(C)]
pub struct FpgaRulesetRuleC {
    pub raw_key: *mut c_char,
    pub has_enabled: u8,
    pub enabled: u8,
    pub severity: *mut c_char,
}

#[repr(C)]
pub struct FpgaRulesetParseResultC {
    pub status: u32,
    pub name: *mut c_char,
    pub standard_id: *mut c_char,
    pub mandatory_only: u8,
    pub rules: *mut FpgaRulesetRuleC,
    pub rules_len: usize,
    pub error: *mut c_char,
}

#[repr(C)]
pub struct FpgaByteBufC {
    pub data: *mut u8,
    pub len: usize,
}

#[repr(C)]
pub struct FpgaLongLinesResultC {
    pub matches: *mut LongLineMatch,
    pub matches_len: usize,
}

#[repr(C)]
pub struct FpgaHeaderKeywordC {
    pub keyword: *const c_char,
    pub case_sensitive: u8,
}

#[repr(C)]
pub struct FpgaHeaderPolicyResultC {
    pub status: u8,
    pub missing_header: u8,
    pub missing_keywords: *mut *mut c_char,
    pub missing_keywords_len: usize,
}

#[repr(C)]
pub struct FpgaFileBatchInputC {
    pub data: *const u8,
    pub len: usize,
    pub language: u8,
    pub scan_long_lines: u8,
    pub line_length_threshold: usize,
}

#[repr(C)]
pub struct FpgaFileBatchItemC {
    pub line_counts: LineCounts,
    pub native_comment_counts: NativeCommentCounts,
    pub long_lines: *mut LongLineMatch,
    pub long_lines_len: usize,
}

#[repr(C)]
pub struct FpgaFileBatchResultC {
    pub items: *mut FpgaFileBatchItemC,
    pub items_len: usize,
}

#[repr(C)]
pub struct FpgaNetlistFindingC {
    pub gjb_clause_id: *mut c_char,
    pub generic_rule_id: *mut c_char,
    pub severity: u8,
    pub message: *mut c_char,
    pub description: *mut c_char,
    pub recommendation: *mut c_char,
    pub file: *mut c_char,
    pub line: u64,
    pub column: u64,
    pub module_name: *mut c_char,
    pub signal_name: *mut c_char,
}

#[repr(C)]
pub struct FpgaYosysAnalysisResultC {
    pub executed: u8,
    pub modules_elaborated: usize,
    pub blackbox_modules: usize,
    pub parse_json_ms: f64,
    pub netlist_ms: f64,
    pub findings: *mut FpgaNetlistFindingC,
    pub findings_len: usize,
    pub error: *mut c_char,
}

#[repr(C)]
pub struct FpgaGraphCycleC {
    pub nodes: *mut u32,
    pub nodes_len: usize,
}

#[repr(C)]
pub struct FpgaGraphCyclesResultC {
    pub cycles: *mut FpgaGraphCycleC,
    pub cycles_len: usize,
}

fn to_c_string_sanitized(s: &str) -> *mut c_char {
    match CString::new(s) {
        Ok(cs) => cs.into_raw(),
        Err(_) => {
            let cleaned: String = s.chars().filter(|&ch| ch != '\0').collect();
            CString::new(cleaned)
                .unwrap_or_else(|_| CString::new("").unwrap())
                .into_raw()
        }
    }
}

unsafe fn free_c_string(p: *mut c_char) {
    if !p.is_null() {
        let _ = CString::from_raw(p);
    }
}

unsafe fn input_bytes<'a>(ptr: *const u8, len: usize) -> &'a [u8] {
    if len == 0 || ptr.is_null() {
        &[]
    } else {
        slice::from_raw_parts(ptr, len)
    }
}

unsafe fn input_utf8<'a>(ptr: *const u8, len: usize) -> Result<&'a str, &'static str> {
    if len == 0 {
        return Ok("");
    }
    if ptr.is_null() {
        return Err("输入缓冲区指针为空。");
    }
    let bytes = slice::from_raw_parts(ptr, len);
    std::str::from_utf8(bytes).map_err(|_| "输入 JSON 不是有效的 UTF-8 编码。")
}

#[no_mangle]
pub extern "C" fn fpga_rust_abi_version() -> u32 {
    FPGA_RUST_ABI_VERSION
}

// ============================================================================
// JSON Parsers (fpga_json)
// ============================================================================

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_parse_previous_report_json(
    json_ptr: *const u8,
    json_len: usize,
) -> *mut FpgaReportParseResultC {
    let result = catch_unwind(AssertUnwindSafe(|| {
        let text = match input_utf8(json_ptr, json_len) {
            Ok(s) => s,
            Err(msg) => {
                let mut errs = vec![to_c_string_sanitized(msg)].into_boxed_slice();
                let errors_len = errs.len();
                let errors = errs.as_mut_ptr();
                std::mem::forget(errs);
                return FpgaReportParseResultC {
                    status: 1,
                    violations: ptr::null_mut(),
                    violations_len: 0,
                    errors,
                    errors_len,
                };
            }
        };

        let parsed = fpga_json::parse_previous_report_json(text);
        let viols_vec: Vec<FpgaReportViolationC> = parsed
            .violations
            .into_iter()
            .map(|v| FpgaReportViolationC {
                rule_id: to_c_string_sanitized(&v.rule_id),
                severity: to_c_string_sanitized(&v.severity),
                file: to_c_string_sanitized(&v.file),
                line: v.line,
                message: to_c_string_sanitized(&v.message),
            })
            .collect();
        let violations_len = viols_vec.len();
        let violations = if violations_len == 0 {
            ptr::null_mut()
        } else {
            let mut boxed = viols_vec.into_boxed_slice();
            let p = boxed.as_mut_ptr();
            std::mem::forget(boxed);
            p
        };

        let errs_vec: Vec<*mut c_char> = parsed
            .errors
            .into_iter()
            .map(|e| to_c_string_sanitized(&e))
            .collect();
        let errors_len = errs_vec.len();
        let errors = if errors_len == 0 {
            ptr::null_mut()
        } else {
            let mut boxed = errs_vec.into_boxed_slice();
            let p = boxed.as_mut_ptr();
            std::mem::forget(boxed);
            p
        };

        FpgaReportParseResultC {
            status: if errors_len == 0 { 0 } else { 1 },
            violations,
            violations_len,
            errors,
            errors_len,
        }
    }));

    let final_res = match result {
        Ok(r) => r,
        Err(_) => {
            let mut errs =
                vec![to_c_string_sanitized("Rust JSON 解析发生内部异常。")].into_boxed_slice();
            let errors_len = errs.len();
            let errors = errs.as_mut_ptr();
            std::mem::forget(errs);
            FpgaReportParseResultC {
                status: 2,
                violations: ptr::null_mut(),
                violations_len: 0,
                errors,
                errors_len,
            }
        }
    };
    Box::into_raw(Box::new(final_res))
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_free_report_result(ptr_res: *mut FpgaReportParseResultC) {
    if ptr_res.is_null() {
        return;
    }
    let res = Box::from_raw(ptr_res);
    if !res.violations.is_null() && res.violations_len > 0 {
        let viols = Box::from_raw(slice::from_raw_parts_mut(
            res.violations,
            res.violations_len,
        ));
        for v in viols.iter() {
            free_c_string(v.rule_id);
            free_c_string(v.severity);
            free_c_string(v.file);
            free_c_string(v.message);
        }
    }
    if !res.errors.is_null() && res.errors_len > 0 {
        let errs = Box::from_raw(slice::from_raw_parts_mut(res.errors, res.errors_len));
        for &e in errs.iter() {
            free_c_string(e);
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_parse_ruleset_json(
    json_ptr: *const u8,
    json_len: usize,
) -> *mut FpgaRulesetParseResultC {
    let result = catch_unwind(AssertUnwindSafe(|| {
        let text = match input_utf8(json_ptr, json_len) {
            Ok(s) => s,
            Err(msg) => {
                return FpgaRulesetParseResultC {
                    status: 1,
                    name: ptr::null_mut(),
                    standard_id: ptr::null_mut(),
                    mandatory_only: 0,
                    rules: ptr::null_mut(),
                    rules_len: 0,
                    error: to_c_string_sanitized(msg),
                };
            }
        };

        let parsed = fpga_json::parse_ruleset_json(text);
        let rules_vec: Vec<FpgaRulesetRuleC> = parsed
            .rules
            .into_iter()
            .map(|r| FpgaRulesetRuleC {
                raw_key: to_c_string_sanitized(&r.raw_key),
                has_enabled: if r.has_enabled { 1 } else { 0 },
                enabled: if r.enabled { 1 } else { 0 },
                severity: to_c_string_sanitized(&r.severity),
            })
            .collect();
        let rules_len = rules_vec.len();
        let rules = if rules_len == 0 {
            ptr::null_mut()
        } else {
            let mut boxed = rules_vec.into_boxed_slice();
            let p = boxed.as_mut_ptr();
            std::mem::forget(boxed);
            p
        };

        FpgaRulesetParseResultC {
            status: if parsed.ok { 0 } else { 1 },
            name: to_c_string_sanitized(&parsed.name),
            standard_id: to_c_string_sanitized(&parsed.standard_id),
            mandatory_only: if parsed.mandatory_only { 1 } else { 0 },
            rules,
            rules_len,
            error: if parsed.error.is_empty() {
                ptr::null_mut()
            } else {
                to_c_string_sanitized(&parsed.error)
            },
        }
    }));

    let final_res = match result {
        Ok(r) => r,
        Err(_) => FpgaRulesetParseResultC {
            status: 2,
            name: ptr::null_mut(),
            standard_id: ptr::null_mut(),
            mandatory_only: 0,
            rules: ptr::null_mut(),
            rules_len: 0,
            error: to_c_string_sanitized("Rust 规则集 JSON 解析发生内部异常。"),
        },
    };
    Box::into_raw(Box::new(final_res))
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_free_ruleset_result(ptr_res: *mut FpgaRulesetParseResultC) {
    if ptr_res.is_null() {
        return;
    }
    let res = Box::from_raw(ptr_res);
    free_c_string(res.name);
    free_c_string(res.standard_id);
    free_c_string(res.error);
    if !res.rules.is_null() && res.rules_len > 0 {
        let rules = Box::from_raw(slice::from_raw_parts_mut(res.rules, res.rules_len));
        for r in rules.iter() {
            free_c_string(r.raw_key);
            free_c_string(r.severity);
        }
    }
}

// ============================================================================
// File-Level Lexical & Rule Engine (fpga_engine)
// ============================================================================

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_count_source_lines(
    ptr: *const u8,
    len: usize,
    language: u8,
) -> LineCounts {
    catch_unwind(AssertUnwindSafe(|| {
        count_source_lines(input_bytes(ptr, len), HdlLanguage::from_u8(language))
    }))
    .unwrap_or_default()
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_native_comment_counts(
    ptr: *const u8,
    len: usize,
) -> NativeCommentCounts {
    catch_unwind(AssertUnwindSafe(|| {
        native_verilog_comment_counts(input_bytes(ptr, len))
    }))
    .unwrap_or_default()
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_strip_comments(
    ptr: *const u8,
    len: usize,
    vhdl: u8,
) -> *mut FpgaByteBufC {
    match catch_unwind(AssertUnwindSafe(|| {
        let bytes = strip_comments_preserving_lines(input_bytes(ptr, len), vhdl != 0);
        let out_len = bytes.len();
        let data = if out_len == 0 {
            ptr::null_mut()
        } else {
            let mut boxed = bytes.into_boxed_slice();
            let p = boxed.as_mut_ptr();
            std::mem::forget(boxed);
            p
        };
        FpgaByteBufC { data, len: out_len }
    })) {
        Ok(out) => Box::into_raw(Box::new(out)),
        Err(_) => ptr::null_mut(),
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_free_byte_buf(ptr_buf: *mut FpgaByteBufC) {
    if ptr_buf.is_null() {
        return;
    }
    let buf = Box::from_raw(ptr_buf);
    if !buf.data.is_null() && buf.len > 0 {
        let _ = Box::from_raw(slice::from_raw_parts_mut(buf.data, buf.len));
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_scan_verilog_long_lines(
    ptr: *const u8,
    len: usize,
    threshold: usize,
) -> *mut FpgaLongLinesResultC {
    match catch_unwind(AssertUnwindSafe(|| {
        let hits = scan_verilog_long_lines(input_bytes(ptr, len), threshold);
        let matches_len = hits.len();
        let matches = if matches_len == 0 {
            ptr::null_mut()
        } else {
            let mut boxed = hits.into_boxed_slice();
            let p = boxed.as_mut_ptr();
            std::mem::forget(boxed);
            p
        };
        FpgaLongLinesResultC {
            matches,
            matches_len,
        }
    })) {
        Ok(out) => Box::into_raw(Box::new(out)),
        Err(_) => ptr::null_mut(),
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_free_long_lines_result(ptr_res: *mut FpgaLongLinesResultC) {
    if ptr_res.is_null() {
        return;
    }
    let res = Box::from_raw(ptr_res);
    if !res.matches.is_null() && res.matches_len > 0 {
        let _ = Box::from_raw(slice::from_raw_parts_mut(res.matches, res.matches_len));
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_eval_header_policy(
    ptr: *const u8,
    len: usize,
    declaration_line: usize,
    source_language: u8,
    expected_language: u8,
    config_known: u8,
    reqs_ptr: *const FpgaHeaderKeywordC,
    reqs_len: usize,
) -> *mut FpgaHeaderPolicyResultC {
    match catch_unwind(AssertUnwindSafe(|| {
        let mut reqs = Vec::with_capacity(reqs_len);
        if !reqs_ptr.is_null() && reqs_len > 0 {
            let raw_reqs = slice::from_raw_parts(reqs_ptr, reqs_len);
            for r in raw_reqs {
                let kw = if r.keyword.is_null() {
                    String::new()
                } else {
                    CStr::from_ptr(r.keyword).to_string_lossy().into_owned()
                };
                reqs.push(HeaderKeyword {
                    keyword: kw,
                    case_sensitive: r.case_sensitive != 0,
                });
            }
        }
        let evaluated = evaluate_header_policy(
            input_bytes(ptr, len),
            declaration_line,
            HdlLanguage::from_u8(source_language),
            HdlLanguage::from_u8(expected_language),
            config_known != 0,
            &reqs,
        );
        let missing_vec: Vec<*mut c_char> = evaluated
            .missing_keywords
            .iter()
            .map(|k| to_c_string_sanitized(k))
            .collect();
        let missing_keywords_len = missing_vec.len();
        let missing_keywords = if missing_keywords_len == 0 {
            ptr::null_mut()
        } else {
            let mut boxed = missing_vec.into_boxed_slice();
            let p = boxed.as_mut_ptr();
            std::mem::forget(boxed);
            p
        };
        FpgaHeaderPolicyResultC {
            status: evaluated.status as u8,
            missing_header: if evaluated.missing_header { 1 } else { 0 },
            missing_keywords,
            missing_keywords_len,
        }
    })) {
        Ok(out) => Box::into_raw(Box::new(out)),
        Err(_) => ptr::null_mut(),
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_free_header_policy_result(
    ptr_res: *mut FpgaHeaderPolicyResultC,
) {
    if ptr_res.is_null() {
        return;
    }
    let res = Box::from_raw(ptr_res);
    if !res.missing_keywords.is_null() && res.missing_keywords_len > 0 {
        let kws = Box::from_raw(slice::from_raw_parts_mut(
            res.missing_keywords,
            res.missing_keywords_len,
        ));
        for &k in kws.iter() {
            free_c_string(k);
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_analyze_files_batch(
    inputs_ptr: *const FpgaFileBatchInputC,
    inputs_len: usize,
) -> *mut FpgaFileBatchResultC {
    match catch_unwind(AssertUnwindSafe(|| {
        if inputs_ptr.is_null() || inputs_len == 0 {
            return FpgaFileBatchResultC {
                items: ptr::null_mut(),
                items_len: 0,
            };
        }
        let raw_inputs = slice::from_raw_parts(inputs_ptr, inputs_len);
        let inputs: Vec<FileBatchInput<'_>> = raw_inputs
            .iter()
            .map(|inp| FileBatchInput {
                bytes: input_bytes(inp.data, inp.len),
                language: HdlLanguage::from_u8(inp.language),
                scan_long_lines: inp.scan_long_lines != 0,
                line_length_threshold: inp.line_length_threshold,
            })
            .collect();
        let results = analyze_files_batch(&inputs);
        let items_vec: Vec<FpgaFileBatchItemC> = results
            .into_iter()
            .map(|r| {
                let ll_len = r.long_lines.len();
                let ll_ptr = if ll_len == 0 {
                    ptr::null_mut()
                } else {
                    let mut boxed = r.long_lines.into_boxed_slice();
                    let p = boxed.as_mut_ptr();
                    std::mem::forget(boxed);
                    p
                };
                FpgaFileBatchItemC {
                    line_counts: r.line_counts,
                    native_comment_counts: r.native_comment_counts,
                    long_lines: ll_ptr,
                    long_lines_len: ll_len,
                }
            })
            .collect();
        let items_len = items_vec.len();
        let items = if items_len == 0 {
            ptr::null_mut()
        } else {
            let mut boxed = items_vec.into_boxed_slice();
            let p = boxed.as_mut_ptr();
            std::mem::forget(boxed);
            p
        };
        FpgaFileBatchResultC { items, items_len }
    })) {
        Ok(out) => Box::into_raw(Box::new(out)),
        Err(_) => ptr::null_mut(),
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_free_batch_file_result(ptr_res: *mut FpgaFileBatchResultC) {
    if ptr_res.is_null() {
        return;
    }
    let res = Box::from_raw(ptr_res);
    if !res.items.is_null() && res.items_len > 0 {
        let items = Box::from_raw(slice::from_raw_parts_mut(res.items, res.items_len));
        for it in items.iter() {
            if !it.long_lines.is_null() && it.long_lines_len > 0 {
                let _ = Box::from_raw(slice::from_raw_parts_mut(
                    it.long_lines,
                    it.long_lines_len,
                ));
            }
        }
    }
}

// ============================================================================
// Multi-Width HDL Bit-Vector Kernel (fpga_bits) — Zero Heap Allocation FFI
// ============================================================================

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_eval_mul_bits(
    left_ptr: *const u8,
    right_ptr: *const u8,
    width: usize,
    op: u8,
    signed: u8,
    out_ptr: *mut u8,
) -> u8 {
    catch_unwind(AssertUnwindSafe(|| {
        if width == 0 || left_ptr.is_null() || right_ptr.is_null() || out_ptr.is_null() {
            return 0;
        }
        let left = slice::from_raw_parts(left_ptr, width);
        let right = slice::from_raw_parts(right_ptr, width);
        let out = slice::from_raw_parts_mut(out_ptr, width);
        if eval_multiplicative_bits_into(left, right, op, signed != 0, out) {
            1
        } else {
            0
        }
    }))
    .unwrap_or(0)
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_eval_shift_bits(
    data_ptr: *const u8,
    width: usize,
    amount_ptr: *const u8,
    amount_len: usize,
    op_code: u8,
    signed: u8,
    out_ptr: *mut u8,
) -> u8 {
    catch_unwind(AssertUnwindSafe(|| {
        let Some(op) = ShiftOp::from_u8(op_code) else {
            return 0;
        };
        if width == 0
            || amount_len == 0
            || data_ptr.is_null()
            || amount_ptr.is_null()
            || out_ptr.is_null()
        {
            return 0;
        }
        let data = slice::from_raw_parts(data_ptr, width);
        let amount = slice::from_raw_parts(amount_ptr, amount_len);
        let out = slice::from_raw_parts_mut(out_ptr, width);
        if eval_shift_bits_into(data, amount, op, signed != 0, out) {
            1
        } else {
            0
        }
    }))
    .unwrap_or(0)
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_eval_cmp_scalar(
    left_ptr: *const u8,
    right_ptr: *const u8,
    width: usize,
    op_code: u8,
    signed: u8,
) -> i8 {
    catch_unwind(AssertUnwindSafe(|| {
        let Some(op) = CmpOp::from_u8(op_code) else {
            return -1;
        };
        if width == 0 || left_ptr.is_null() || right_ptr.is_null() {
            return -1;
        }
        let left = slice::from_raw_parts(left_ptr, width);
        let right = slice::from_raw_parts(right_ptr, width);
        match eval_comparison_scalar(left, right, op, signed != 0) {
            Some(v) => v as i8,
            None => -1,
        }
    }))
    .unwrap_or(-1)
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_eval_reduction_scalar(
    input_ptr: *const u8,
    len: usize,
    op_code: u8,
) -> i8 {
    catch_unwind(AssertUnwindSafe(|| {
        let Some(op) = ReductionOp::from_u8(op_code) else {
            return -1;
        };
        if len == 0 || input_ptr.is_null() {
            return -1;
        }
        let input = slice::from_raw_parts(input_ptr, len);
        match eval_reduction_scalar(input, op) {
            Some(v) => v as i8,
            None => -1,
        }
    }))
    .unwrap_or(-1)
}

// ============================================================================
// Yosys RTLIL JSON + Iterative Netlist Analyzer (fpga_json::yosys)
// ============================================================================

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_analyze_yosys_rtlil_json(
    json_ptr: *const u8,
    json_len: usize,
) -> *mut FpgaYosysAnalysisResultC {
    let out = catch_unwind(AssertUnwindSafe(|| {
        let bytes = input_bytes(json_ptr, json_len);
        let analyzed = fpga_json::analyze_yosys_rtlil_json(bytes);
        let findings_vec: Vec<FpgaNetlistFindingC> = analyzed
            .findings
            .into_iter()
            .map(|f| FpgaNetlistFindingC {
                gjb_clause_id: to_c_string_sanitized(f.gjb_clause_id),
                generic_rule_id: to_c_string_sanitized(f.generic_rule_id),
                severity: f.severity as u8,
                message: to_c_string_sanitized(&f.message),
                description: to_c_string_sanitized(f.description),
                recommendation: to_c_string_sanitized(f.recommendation),
                file: to_c_string_sanitized(&f.file),
                line: f.line,
                column: f.column,
                module_name: to_c_string_sanitized(&f.module_name),
                signal_name: to_c_string_sanitized(&f.signal_name),
            })
            .collect();
        let findings_len = findings_vec.len();
        let findings = if findings_len == 0 {
            ptr::null_mut()
        } else {
            let mut boxed = findings_vec.into_boxed_slice();
            let p = boxed.as_mut_ptr();
            std::mem::forget(boxed);
            p
        };
        FpgaYosysAnalysisResultC {
            executed: if analyzed.executed { 1 } else { 0 },
            modules_elaborated: analyzed.modules_elaborated,
            blackbox_modules: analyzed.blackbox_modules,
            parse_json_ms: analyzed.parse_json_ms,
            netlist_ms: analyzed.netlist_ms,
            findings,
            findings_len,
            error: if analyzed.error.is_empty() {
                ptr::null_mut()
            } else {
                to_c_string_sanitized(&analyzed.error)
            },
        }
    }))
    .unwrap_or_else(|_| FpgaYosysAnalysisResultC {
        executed: 0,
        modules_elaborated: 0,
        blackbox_modules: 0,
        parse_json_ms: 0.0,
        netlist_ms: 0.0,
        findings: ptr::null_mut(),
        findings_len: 0,
        error: to_c_string_sanitized("Rust Yosys RTLIL 分析发生内部异常。"),
    });
    Box::into_raw(Box::new(out))
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_free_yosys_result(ptr_res: *mut FpgaYosysAnalysisResultC) {
    if ptr_res.is_null() {
        return;
    }
    let res = Box::from_raw(ptr_res);
    free_c_string(res.error);
    if !res.findings.is_null() && res.findings_len > 0 {
        let findings = Box::from_raw(slice::from_raw_parts_mut(res.findings, res.findings_len));
        for f in findings.iter() {
            free_c_string(f.gjb_clause_id);
            free_c_string(f.generic_rule_id);
            free_c_string(f.message);
            free_c_string(f.description);
            free_c_string(f.recommendation);
            free_c_string(f.file);
            free_c_string(f.module_name);
            free_c_string(f.signal_name);
        }
    }
}

// ============================================================================
// Iterative Tarjan SCC + Cycle Detection (fpga_engine::graph)
// ============================================================================

fn find_graph_cycles_impl(
    node_count: usize,
    edge_from: *const u32,
    edge_to: *const u32,
    edge_count: usize,
    run_detector: impl FnOnce(usize, &[Vec<usize>]) -> Vec<Vec<usize>>,
) -> *mut FpgaGraphCyclesResultC {
    if edge_count > 0 && (edge_from.is_null() || edge_to.is_null()) {
        return ptr::null_mut();
    }
    match catch_unwind(AssertUnwindSafe(|| {
        let mut adj = vec![Vec::new(); node_count];
        if edge_count > 0 {
            let froms = unsafe { slice::from_raw_parts(edge_from, edge_count) };
            let tos = unsafe { slice::from_raw_parts(edge_to, edge_count) };
            for (&u, &v) in froms.iter().zip(tos.iter()) {
                let ui = u as usize;
                let vi = v as usize;
                if ui >= node_count || vi >= node_count {
                    panic!("graph edge endpoint out of bounds");
                }
                adj[ui].push(vi);
            }
        }
        let raw_cycles = run_detector(node_count, &adj);
        let cycles_vec: Vec<FpgaGraphCycleC> = raw_cycles
            .into_iter()
            .map(|c| {
                let nodes_u32: Vec<u32> = c.into_iter().map(|n| n as u32).collect();
                let nodes_len = nodes_u32.len();
                let mut boxed = nodes_u32.into_boxed_slice();
                let nodes = boxed.as_mut_ptr();
                std::mem::forget(boxed);
                FpgaGraphCycleC { nodes, nodes_len }
            })
            .collect();
        let cycles_len = cycles_vec.len();
        let cycles = if cycles_len == 0 {
            ptr::null_mut()
        } else {
            let mut boxed = cycles_vec.into_boxed_slice();
            let p = boxed.as_mut_ptr();
            std::mem::forget(boxed);
            p
        };
        FpgaGraphCyclesResultC { cycles, cycles_len }
    })) {
        Ok(out) => Box::into_raw(Box::new(out)),
        Err(_) => ptr::null_mut(),
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_find_graph_cycles(
    node_count: usize,
    edge_from: *const u32,
    edge_to: *const u32,
    edge_count: usize,
) -> *mut FpgaGraphCyclesResultC {
    #[cfg(feature = "test-panic-injection")]
    if std::env::var_os("FPGA_TEST_INJECT_GRAPH_CYCLES_PANIC").is_some() {
        return find_graph_cycles_impl(
            node_count,
            edge_from,
            edge_to,
            edge_count,
            |_, _| panic!("m3_b_r05_test_only_injected_graph_cycles_panic"),
        );
    }
    find_graph_cycles_impl(
        node_count,
        edge_from,
        edge_to,
        edge_count,
        find_cycles_dedup_by_nodes,
    )
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_free_graph_cycles(ptr_res: *mut FpgaGraphCyclesResultC) {
    if ptr_res.is_null() {
        return;
    }
    let res = Box::from_raw(ptr_res);
    if !res.cycles.is_null() && res.cycles_len > 0 {
        let cycles = Box::from_raw(slice::from_raw_parts_mut(res.cycles, res.cycles_len));
        for c in cycles.iter() {
            if !c.nodes.is_null() && c.nodes_len > 0 {
                let _ = Box::from_raw(slice::from_raw_parts_mut(c.nodes, c.nodes_len));
            }
        }
    }
}

// ============================================================================
// Independent Versioned Persistent L2 Cache C ABI (CACHE_ABI_VERSION = 1)
// Global FPGA_RUST_ABI_VERSION remains 3 untouched.
// ============================================================================

#[inline]
fn alloc_c_string(s: &str) -> *mut c_char {
    to_c_string_sanitized(s)
}

pub const FPGA_CACHE_STATUS_OK: i32 = 0;
pub const FPGA_CACHE_STATUS_MISS: i32 = 1;
pub const FPGA_CACHE_STATUS_STALE: i32 = 2;
pub const FPGA_CACHE_STATUS_CORRUPT: i32 = 3;
pub const FPGA_CACHE_STATUS_BUDGET_REJECTED: i32 = 4;
pub const FPGA_CACHE_STATUS_LOCK_TIMEOUT: i32 = 5;
pub const FPGA_CACHE_STATUS_UNAVAILABLE: i32 = 6;
pub const FPGA_CACHE_STATUS_ABI_MISMATCH: i32 = 7;
pub const FPGA_CACHE_STATUS_INVALID_INPUT: i32 = 8;
pub const FPGA_CACHE_STATUS_INTERNAL_ERROR: i32 = 9;

#[repr(C)]
pub struct FpgaCacheTextResultC {
    pub status: i32,
    pub json_text: *mut c_char,
    pub error: *mut c_char,
}

#[repr(C)]
pub struct FpgaCacheLookupResultC {
    pub status: i32,
    pub status_code_str: *mut c_char,
    pub reason: *mut c_char,
    pub payload_ptr: *mut u8,
    pub payload_len: usize,
    pub payload_sha256: *mut c_char,
    pub dep_count: usize,
    pub neg_probe_count: usize,
    pub modules_elaborated: u64,
    pub blackbox_modules: u64,
    pub lookup_ms: f64,
    pub dep_verify_ms: f64,
    pub hash_ms: f64,
    pub read_ms: f64,
}

#[repr(C)]
pub struct FpgaCacheCommitResultC {
    pub status: i32,
    pub status_code_str: *mut c_char,
    pub reason: *mut c_char,
    pub written_bytes: u64,
    pub total_cache_bytes: u64,
    pub evicted_entries: u64,
    pub write_ms: f64,
    pub hash_ms: f64,
}

pub struct FpgaCacheLockHandleC {
    _guard: fpga_cache::fs_sec::KeyLock,
}

#[derive(serde::Deserialize)]
struct CacheCfgWire {
    cache_dir: String,
    #[serde(default)]
    max_total_bytes: Option<u64>,
    #[serde(default)]
    max_entry_bytes: Option<u64>,
    #[serde(default)]
    lock_timeout_ms: Option<u64>,
}

#[derive(serde::Deserialize)]
struct ToolLookupReqWire {
    tool_key_sha256: String,
    exe_sha256: String,
    exe_canonical_path: String,
    env_fingerprint: String,
}

fn parse_cache_cfg(ptr_b: *const u8, len: usize) -> Result<fpga_cache::CacheConfig, String> {
    if ptr_b.is_null() || len == 0 || len > 1024 * 1024 {
        return Err("invalid cache config json length".to_string());
    }
    let bytes = unsafe { slice::from_raw_parts(ptr_b, len) };
    let wire: CacheCfgWire =
        serde_json::from_slice(bytes).map_err(|e| format!("bad cache config json: {}", e))?;
    let mut cfg = fpga_cache::CacheConfig::new(wire.cache_dir);
    if let Some(v) = wire.max_total_bytes {
        cfg.max_total_bytes = v;
    }
    if let Some(v) = wire.max_entry_bytes {
        cfg.max_entry_bytes = v;
    }
    if let Some(v) = wire.lock_timeout_ms {
        cfg.lock_timeout_ms = v;
    }
    Ok(cfg)
}

unsafe fn bytes_to_str<'a>(ptr_b: *const u8, len: usize) -> Result<&'a str, String> {
    if ptr_b.is_null() {
        return Err("null utf8 buffer".to_string());
    }
    if len == 0 {
        return Ok("");
    }
    let s = slice::from_raw_parts(ptr_b, len);
    std::str::from_utf8(s).map_err(|e| format!("invalid utf8: {}", e))
}

#[no_mangle]
pub extern "C" fn fpga_rust_cache_abi_version() -> u32 {
    fpga_cache::CACHE_ABI_VERSION
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_sha256_bytes(
    expected_cache_abi: u32,
    data_ptr: *const u8,
    data_len: usize,
    out_hex_65: *mut c_char,
) -> i32 {
    if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        return FPGA_CACHE_STATUS_ABI_MISMATCH;
    }
    if out_hex_65.is_null() || (data_len > 0 && data_ptr.is_null()) {
        return FPGA_CACHE_STATUS_INVALID_INPUT;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let data = if data_len == 0 {
            &[][..]
        } else {
            slice::from_raw_parts(data_ptr, data_len)
        };
        let hex = fpga_cache::sha256::sha256_hex(data);
        ptr::copy_nonoverlapping(hex.as_ptr(), out_hex_65 as *mut u8, 64);
        *out_hex_65.add(64) = 0;
        FPGA_CACHE_STATUS_OK
    }))
    .unwrap_or(FPGA_CACHE_STATUS_INTERNAL_ERROR)
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_sha256_file(
    expected_cache_abi: u32,
    path_utf8_ptr: *const u8,
    path_utf8_len: usize,
    out_hex_65: *mut c_char,
    out_size: *mut u64,
) -> i32 {
    if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        return FPGA_CACHE_STATUS_ABI_MISMATCH;
    }
    if out_hex_65.is_null() || path_utf8_ptr.is_null() || path_utf8_len == 0 {
        return FPGA_CACHE_STATUS_INVALID_INPUT;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let p_str = match bytes_to_str(path_utf8_ptr, path_utf8_len) {
            Ok(s) => s,
            Err(_) => return FPGA_CACHE_STATUS_INVALID_INPUT,
        };
        match fpga_cache::sha256::sha256_file_hex(std::path::Path::new(p_str)) {
            Ok((hex, sz)) => {
                ptr::copy_nonoverlapping(hex.as_ptr(), out_hex_65 as *mut u8, 64);
                *out_hex_65.add(64) = 0;
                if !out_size.is_null() {
                    *out_size = sz;
                }
                FPGA_CACHE_STATUS_OK
            }
            Err(_) => FPGA_CACHE_STATUS_UNAVAILABLE,
        }
    }))
    .unwrap_or(FPGA_CACHE_STATUS_INTERNAL_ERROR)
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_snapshot_dep(
    expected_cache_abi: u32,
    raw_path_ptr: *const u8,
    raw_path_len: usize,
    open_path_ptr: *const u8,
    open_path_len: usize,
) -> *mut FpgaCacheTextResultC {
    let out = if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_ABI_MISMATCH,
            json_text: ptr::null_mut(),
            error: alloc_c_string("cache abi version mismatch"),
        }
    } else {
        catch_unwind(AssertUnwindSafe(|| {
            let raw_s = match bytes_to_str(raw_path_ptr, raw_path_len) {
                Ok(s) => s,
                Err(e) => {
                    return FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_INVALID_INPUT,
                        json_text: ptr::null_mut(),
                        error: alloc_c_string(&e),
                    };
                }
            };
            let open_s = match bytes_to_str(open_path_ptr, open_path_len) {
                Ok(s) => s,
                Err(e) => {
                    return FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_INVALID_INPUT,
                        json_text: ptr::null_mut(),
                        error: alloc_c_string(&e),
                    };
                }
            };
            match fpga_cache::snapshot_dependency(raw_s, std::path::Path::new(open_s)) {
                Ok(dep) => match serde_json::to_string(&dep) {
                    Ok(js) => FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_OK,
                        json_text: alloc_c_string(&js),
                        error: ptr::null_mut(),
                    },
                    Err(e) => FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_INTERNAL_ERROR,
                        json_text: ptr::null_mut(),
                        error: alloc_c_string(&e.to_string()),
                    },
                },
                Err(e) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_UNAVAILABLE,
                    json_text: ptr::null_mut(),
                    error: alloc_c_string(&e),
                },
            }
        }))
        .unwrap_or_else(|_| FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_INTERNAL_ERROR,
            json_text: ptr::null_mut(),
            error: alloc_c_string("panic in fpga_rust_cache_snapshot_dep"),
        })
    };
    Box::into_raw(Box::new(out))
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_tool_lookup(
    expected_cache_abi: u32,
    cfg_json_ptr: *const u8,
    cfg_json_len: usize,
    req_json_ptr: *const u8,
    req_json_len: usize,
) -> *mut FpgaCacheTextResultC {
    let out = if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_ABI_MISMATCH,
            json_text: ptr::null_mut(),
            error: alloc_c_string("cache abi version mismatch"),
        }
    } else {
        catch_unwind(AssertUnwindSafe(|| {
            let cfg = match parse_cache_cfg(cfg_json_ptr, cfg_json_len) {
                Ok(c) => c,
                Err(e) => {
                    return FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_INVALID_INPUT,
                        json_text: ptr::null_mut(),
                        error: alloc_c_string(&e),
                    };
                }
            };
            if req_json_ptr.is_null() || req_json_len == 0 || req_json_len > 1024 * 1024 {
                return FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_INVALID_INPUT,
                    json_text: ptr::null_mut(),
                    error: alloc_c_string("invalid tool lookup req"),
                };
            }
            let req: ToolLookupReqWire =
                match serde_json::from_slice(slice::from_raw_parts(req_json_ptr, req_json_len)) {
                    Ok(r) => r,
                    Err(e) => {
                        return FpgaCacheTextResultC {
                            status: FPGA_CACHE_STATUS_INVALID_INPUT,
                            json_text: ptr::null_mut(),
                            error: alloc_c_string(&e.to_string()),
                        };
                    }
                };
            match fpga_cache::tool_lookup(
                &cfg,
                &req.tool_key_sha256,
                &req.exe_sha256,
                &req.exe_canonical_path,
                &req.env_fingerprint,
            ) {
                Ok(Some(rec)) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_OK,
                    json_text: alloc_c_string(&serde_json::to_string(&rec).unwrap_or_default()),
                    error: ptr::null_mut(),
                },
                Ok(None) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_MISS,
                    json_text: ptr::null_mut(),
                    error: ptr::null_mut(),
                },
                Err(e) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_UNAVAILABLE,
                    json_text: ptr::null_mut(),
                    error: alloc_c_string(&e),
                },
            }
        }))
        .unwrap_or_else(|_| FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_INTERNAL_ERROR,
            json_text: ptr::null_mut(),
            error: alloc_c_string("panic in fpga_rust_cache_tool_lookup"),
        })
    };
    Box::into_raw(Box::new(out))
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_tool_store(
    expected_cache_abi: u32,
    cfg_json_ptr: *const u8,
    cfg_json_len: usize,
    rec_json_ptr: *const u8,
    rec_json_len: usize,
) -> *mut FpgaCacheTextResultC {
    let out = if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_ABI_MISMATCH,
            json_text: ptr::null_mut(),
            error: alloc_c_string("cache abi version mismatch"),
        }
    } else {
        catch_unwind(AssertUnwindSafe(|| {
            let cfg = match parse_cache_cfg(cfg_json_ptr, cfg_json_len) {
                Ok(c) => c,
                Err(e) => {
                    return FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_INVALID_INPUT,
                        json_text: ptr::null_mut(),
                        error: alloc_c_string(&e),
                    };
                }
            };
            if rec_json_ptr.is_null() || rec_json_len == 0 || rec_json_len > 1024 * 1024 {
                return FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_INVALID_INPUT,
                    json_text: ptr::null_mut(),
                    error: alloc_c_string("invalid tool record json"),
                };
            }
            let rec: fpga_cache::ToolCapabilityRecord =
                match serde_json::from_slice(slice::from_raw_parts(rec_json_ptr, rec_json_len)) {
                    Ok(r) => r,
                    Err(e) => {
                        return FpgaCacheTextResultC {
                            status: FPGA_CACHE_STATUS_INVALID_INPUT,
                            json_text: ptr::null_mut(),
                            error: alloc_c_string(&e.to_string()),
                        };
                    }
                };
            match fpga_cache::tool_store(&cfg, rec) {
                Ok(()) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_OK,
                    json_text: ptr::null_mut(),
                    error: ptr::null_mut(),
                },
                Err(e) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_UNAVAILABLE,
                    json_text: ptr::null_mut(),
                    error: alloc_c_string(&e),
                },
            }
        }))
        .unwrap_or_else(|_| FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_INTERNAL_ERROR,
            json_text: ptr::null_mut(),
            error: alloc_c_string("panic in fpga_rust_cache_tool_store"),
        })
    };
    Box::into_raw(Box::new(out))
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_hint_lookup(
    expected_cache_abi: u32,
    cfg_json_ptr: *const u8,
    cfg_json_len: usize,
    synth_key_ptr: *const u8,
    synth_key_len: usize,
    tool_key_ptr: *const u8,
    tool_key_len: usize,
) -> *mut FpgaCacheTextResultC {
    let out = if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_ABI_MISMATCH,
            json_text: ptr::null_mut(),
            error: alloc_c_string("cache abi version mismatch"),
        }
    } else {
        catch_unwind(AssertUnwindSafe(|| {
            let cfg = match parse_cache_cfg(cfg_json_ptr, cfg_json_len) {
                Ok(c) => c,
                Err(e) => {
                    return FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_INVALID_INPUT,
                        json_text: ptr::null_mut(),
                        error: alloc_c_string(&e),
                    };
                }
            };
            let sk = match bytes_to_str(synth_key_ptr, synth_key_len) {
                Ok(s) => s,
                Err(e) => {
                    return FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_INVALID_INPUT,
                        json_text: ptr::null_mut(),
                        error: alloc_c_string(&e),
                    };
                }
            };
            let tk = match bytes_to_str(tool_key_ptr, tool_key_len) {
                Ok(s) => s,
                Err(e) => {
                    return FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_INVALID_INPUT,
                        json_text: ptr::null_mut(),
                        error: alloc_c_string(&e),
                    };
                }
            };
            match fpga_cache::hint_lookup(&cfg, sk, tk) {
                Ok(Some(rec)) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_OK,
                    json_text: alloc_c_string(&serde_json::to_string(&rec).unwrap_or_default()),
                    error: ptr::null_mut(),
                },
                Ok(None) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_MISS,
                    json_text: ptr::null_mut(),
                    error: ptr::null_mut(),
                },
                Err(e) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_UNAVAILABLE,
                    json_text: ptr::null_mut(),
                    error: alloc_c_string(&e),
                },
            }
        }))
        .unwrap_or_else(|_| FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_INTERNAL_ERROR,
            json_text: ptr::null_mut(),
            error: alloc_c_string("panic in fpga_rust_cache_hint_lookup"),
        })
    };
    Box::into_raw(Box::new(out))
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_hint_store(
    expected_cache_abi: u32,
    cfg_json_ptr: *const u8,
    cfg_json_len: usize,
    rec_json_ptr: *const u8,
    rec_json_len: usize,
) -> *mut FpgaCacheTextResultC {
    let out = if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_ABI_MISMATCH,
            json_text: ptr::null_mut(),
            error: alloc_c_string("cache abi version mismatch"),
        }
    } else {
        catch_unwind(AssertUnwindSafe(|| {
            let cfg = match parse_cache_cfg(cfg_json_ptr, cfg_json_len) {
                Ok(c) => c,
                Err(e) => {
                    return FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_INVALID_INPUT,
                        json_text: ptr::null_mut(),
                        error: alloc_c_string(&e),
                    };
                }
            };
            if rec_json_ptr.is_null() || rec_json_len == 0 || rec_json_len > 16 * 1024 * 1024 {
                return FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_INVALID_INPUT,
                    json_text: ptr::null_mut(),
                    error: alloc_c_string("invalid hint record json"),
                };
            }
            let rec: fpga_cache::HintRecord =
                match serde_json::from_slice(slice::from_raw_parts(rec_json_ptr, rec_json_len)) {
                    Ok(r) => r,
                    Err(e) => {
                        return FpgaCacheTextResultC {
                            status: FPGA_CACHE_STATUS_INVALID_INPUT,
                            json_text: ptr::null_mut(),
                            error: alloc_c_string(&e.to_string()),
                        };
                    }
                };
            match fpga_cache::hint_store(&cfg, rec) {
                Ok(()) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_OK,
                    json_text: ptr::null_mut(),
                    error: ptr::null_mut(),
                },
                Err(e) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_UNAVAILABLE,
                    json_text: ptr::null_mut(),
                    error: alloc_c_string(&e),
                },
            }
        }))
        .unwrap_or_else(|_| FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_INTERNAL_ERROR,
            json_text: ptr::null_mut(),
            error: alloc_c_string("panic in fpga_rust_cache_hint_store"),
        })
    };
    Box::into_raw(Box::new(out))
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_free_text_result(ptr_res: *mut FpgaCacheTextResultC) {
    if ptr_res.is_null() {
        return;
    }
    let res = Box::from_raw(ptr_res);
    free_c_string(res.json_text);
    free_c_string(res.error);
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_lock_acquire(
    expected_cache_abi: u32,
    cfg_json_ptr: *const u8,
    cfg_json_len: usize,
    synth_key_ptr: *const u8,
    synth_key_len: usize,
    out_status: *mut i32,
    out_wait_ms: *mut f64,
) -> *mut FpgaCacheLockHandleC {
    let t0 = std::time::Instant::now();
    if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        if !out_status.is_null() {
            *out_status = FPGA_CACHE_STATUS_ABI_MISMATCH;
        }
        return ptr::null_mut();
    }
    let res = catch_unwind(AssertUnwindSafe(|| {
        let cfg = match parse_cache_cfg(cfg_json_ptr, cfg_json_len) {
            Ok(c) => c,
            Err(_) => return (FPGA_CACHE_STATUS_INVALID_INPUT, ptr::null_mut()),
        };
        let sk = match bytes_to_str(synth_key_ptr, synth_key_len) {
            Ok(s) => s,
            Err(_) => return (FPGA_CACHE_STATUS_INVALID_INPUT, ptr::null_mut()),
        };
        match fpga_cache::acquire_key_lock(&cfg, sk) {
            Ok(Some(guard)) => (
                FPGA_CACHE_STATUS_OK,
                Box::into_raw(Box::new(FpgaCacheLockHandleC { _guard: guard })),
            ),
            Ok(None) => (FPGA_CACHE_STATUS_LOCK_TIMEOUT, ptr::null_mut()),
            Err(_) => (FPGA_CACHE_STATUS_UNAVAILABLE, ptr::null_mut()),
        }
    }))
    .unwrap_or((FPGA_CACHE_STATUS_INTERNAL_ERROR, ptr::null_mut()));

    if !out_status.is_null() {
        *out_status = res.0;
    }
    if !out_wait_ms.is_null() {
        *out_wait_ms = t0.elapsed().as_secs_f64() * 1000.0;
    }
    res.1
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_lock_release(handle: *mut FpgaCacheLockHandleC) {
    if !handle.is_null() {
        let _ = Box::from_raw(handle);
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_entry_lookup(
    expected_cache_abi: u32,
    cfg_json_ptr: *const u8,
    cfg_json_len: usize,
    synth_key_ptr: *const u8,
    synth_key_len: usize,
    tool_key_ptr: *const u8,
    tool_key_len: usize,
) -> *mut FpgaCacheLookupResultC {
    let empty_err = |st: i32, code: &str, msg: &str| FpgaCacheLookupResultC {
        status: st,
        status_code_str: alloc_c_string(code),
        reason: alloc_c_string(msg),
        payload_ptr: ptr::null_mut(),
        payload_len: 0,
        payload_sha256: ptr::null_mut(),
        dep_count: 0,
        neg_probe_count: 0,
        modules_elaborated: 0,
        blackbox_modules: 0,
        lookup_ms: 0.0,
        dep_verify_ms: 0.0,
        hash_ms: 0.0,
        read_ms: 0.0,
    };

    let out = if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        empty_err(FPGA_CACHE_STATUS_ABI_MISMATCH, "abi_mismatch", "cache abi version mismatch")
    } else {
        catch_unwind(AssertUnwindSafe(|| {
            let cfg = match parse_cache_cfg(cfg_json_ptr, cfg_json_len) {
                Ok(c) => c,
                Err(e) => return empty_err(FPGA_CACHE_STATUS_INVALID_INPUT, "invalid_input", &e),
            };
            let sk = match bytes_to_str(synth_key_ptr, synth_key_len) {
                Ok(s) => s,
                Err(e) => return empty_err(FPGA_CACHE_STATUS_INVALID_INPUT, "invalid_input", &e),
            };
            let tk = match bytes_to_str(tool_key_ptr, tool_key_len) {
                Ok(s) => s,
                Err(e) => return empty_err(FPGA_CACHE_STATUS_INVALID_INPUT, "invalid_input", &e),
            };
            let o = fpga_cache::entry_lookup(&cfg, sk, tk);
            let st_code = match o.status {
                fpga_cache::LookupStatus::Hit => FPGA_CACHE_STATUS_OK,
                fpga_cache::LookupStatus::Miss => FPGA_CACHE_STATUS_MISS,
                fpga_cache::LookupStatus::StaleDepChanged
                | fpga_cache::LookupStatus::StaleDepMissing
                | fpga_cache::LookupStatus::StaleSymlinkChanged
                | fpga_cache::LookupStatus::StaleNegativeProbeHit => FPGA_CACHE_STATUS_STALE,
                fpga_cache::LookupStatus::Corrupt => FPGA_CACHE_STATUS_CORRUPT,
                fpga_cache::LookupStatus::BudgetRejected => FPGA_CACHE_STATUS_BUDGET_REJECTED,
                fpga_cache::LookupStatus::CacheUnavailable => FPGA_CACHE_STATUS_UNAVAILABLE,
            };
            let payload_len = o.payload.len();
            let payload_ptr = if payload_len == 0 {
                ptr::null_mut()
            } else {
                let mut boxed = o.payload.into_boxed_slice();
                let p = boxed.as_mut_ptr();
                std::mem::forget(boxed);
                p
            };
            FpgaCacheLookupResultC {
                status: st_code,
                status_code_str: alloc_c_string(o.status.as_str()),
                reason: alloc_c_string(&o.reason),
                payload_ptr,
                payload_len,
                payload_sha256: if o.payload_sha256.is_empty() {
                    ptr::null_mut()
                } else {
                    alloc_c_string(&o.payload_sha256)
                },
                dep_count: o.dep_count,
                neg_probe_count: o.neg_probe_count,
                modules_elaborated: o.modules_elaborated,
                blackbox_modules: o.blackbox_modules,
                lookup_ms: o.lookup_ms,
                dep_verify_ms: o.dep_verify_ms,
                hash_ms: o.hash_ms,
                read_ms: o.read_ms,
            }
        }))
        .unwrap_or_else(|_| {
            empty_err(FPGA_CACHE_STATUS_INTERNAL_ERROR, "internal_error", "panic in entry_lookup")
        })
    };
    Box::into_raw(Box::new(out))
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_free_lookup_result(ptr_res: *mut FpgaCacheLookupResultC) {
    if ptr_res.is_null() {
        return;
    }
    let res = Box::from_raw(ptr_res);
    free_c_string(res.status_code_str);
    free_c_string(res.reason);
    free_c_string(res.payload_sha256);
    if !res.payload_ptr.is_null() && res.payload_len > 0 {
        let _ = Box::from_raw(slice::from_raw_parts_mut(res.payload_ptr, res.payload_len));
    }
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_entry_commit(
    expected_cache_abi: u32,
    cfg_json_ptr: *const u8,
    cfg_json_len: usize,
    manifest_json_ptr: *const u8,
    manifest_json_len: usize,
    payload_ptr: *const u8,
    payload_len: usize,
) -> *mut FpgaCacheCommitResultC {
    let empty_err = |st: i32, code: &str, msg: &str| FpgaCacheCommitResultC {
        status: st,
        status_code_str: alloc_c_string(code),
        reason: alloc_c_string(msg),
        written_bytes: 0,
        total_cache_bytes: 0,
        evicted_entries: 0,
        write_ms: 0.0,
        hash_ms: 0.0,
    };

    let out = if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        empty_err(FPGA_CACHE_STATUS_ABI_MISMATCH, "abi_mismatch", "cache abi version mismatch")
    } else {
        catch_unwind(AssertUnwindSafe(|| {
            let cfg = match parse_cache_cfg(cfg_json_ptr, cfg_json_len) {
                Ok(c) => c,
                Err(e) => return empty_err(FPGA_CACHE_STATUS_INVALID_INPUT, "invalid_input", &e),
            };
            if manifest_json_ptr.is_null()
                || manifest_json_len == 0
                || manifest_json_len > fpga_cache::MAX_MANIFEST_BYTES as usize
            {
                return empty_err(FPGA_CACHE_STATUS_INVALID_INPUT, "invalid_input", "invalid manifest len");
            }
            if payload_ptr.is_null() || payload_len == 0 {
                return empty_err(FPGA_CACHE_STATUS_INVALID_INPUT, "invalid_input", "empty payload");
            }
            let manifest: fpga_cache::EntryManifest = match serde_json::from_slice(
                slice::from_raw_parts(manifest_json_ptr, manifest_json_len),
            ) {
                Ok(m) => m,
                Err(e) => {
                    return empty_err(
                        FPGA_CACHE_STATUS_INVALID_INPUT,
                        "invalid_input",
                        &format!("manifest parse err: {}", e),
                    )
                }
            };
            let payload = slice::from_raw_parts(payload_ptr, payload_len);
            let o = fpga_cache::entry_commit(&cfg, manifest, payload);
            let st_code = match o.status {
                fpga_cache::CommitStatus::Committed => FPGA_CACHE_STATUS_OK,
                fpga_cache::CommitStatus::SkippedTooLarge
                | fpga_cache::CommitStatus::SkippedBudgetInsufficient => FPGA_CACHE_STATUS_BUDGET_REJECTED,
                fpga_cache::CommitStatus::IoError => FPGA_CACHE_STATUS_UNAVAILABLE,
                fpga_cache::CommitStatus::InvalidInput => FPGA_CACHE_STATUS_INVALID_INPUT,
            };
            FpgaCacheCommitResultC {
                status: st_code,
                status_code_str: alloc_c_string(o.status.as_str()),
                reason: alloc_c_string(&o.reason),
                written_bytes: o.written_bytes,
                total_cache_bytes: o.total_cache_bytes,
                evicted_entries: o.evicted_entries,
                write_ms: o.write_ms,
                hash_ms: o.hash_ms,
            }
        }))
        .unwrap_or_else(|_| {
            empty_err(FPGA_CACHE_STATUS_INTERNAL_ERROR, "internal_error", "panic in entry_commit")
        })
    };
    Box::into_raw(Box::new(out))
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_free_commit_result(ptr_res: *mut FpgaCacheCommitResultC) {
    if ptr_res.is_null() {
        return;
    }
    let res = Box::from_raw(ptr_res);
    free_c_string(res.status_code_str);
    free_c_string(res.reason);
}

#[no_mangle]
pub unsafe extern "C" fn fpga_rust_cache_inspect_usage(
    expected_cache_abi: u32,
    cfg_json_ptr: *const u8,
    cfg_json_len: usize,
    reclaim_dead: u8,
) -> *mut FpgaCacheTextResultC {
    let out = if expected_cache_abi != fpga_cache::CACHE_ABI_VERSION {
        FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_ABI_MISMATCH,
            json_text: ptr::null_mut(),
            error: alloc_c_string("cache abi version mismatch"),
        }
    } else {
        catch_unwind(AssertUnwindSafe(|| {
            let cfg = match parse_cache_cfg(cfg_json_ptr, cfg_json_len) {
                Ok(c) => c,
                Err(e) => {
                    return FpgaCacheTextResultC {
                        status: FPGA_CACHE_STATUS_INVALID_INPUT,
                        json_text: ptr::null_mut(),
                        error: alloc_c_string(&e),
                    };
                }
            };
            match fpga_cache::inspect_usage(&cfg, reclaim_dead != 0) {
                Ok(stats) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_OK,
                    json_text: alloc_c_string(&serde_json::to_string(&stats).unwrap_or_default()),
                    error: ptr::null_mut(),
                },
                Err(e) => FpgaCacheTextResultC {
                    status: FPGA_CACHE_STATUS_UNAVAILABLE,
                    json_text: ptr::null_mut(),
                    error: alloc_c_string(&e),
                },
            }
        }))
        .unwrap_or_else(|_| FpgaCacheTextResultC {
            status: FPGA_CACHE_STATUS_INTERNAL_ERROR,
            json_text: ptr::null_mut(),
            error: alloc_c_string("panic in fpga_rust_cache_inspect_usage"),
        })
    };
    Box::into_raw(Box::new(out))
}

#[cfg(test)]
mod cache_ffi_tests {
    use super::*;

    #[test]
    fn cache_abi_version_independent_and_mismatch_rejected() {
        assert_eq!(fpga_rust_abi_version(), 3);
        assert_eq!(fpga_rust_cache_abi_version(), 1);
        let mut hex_buf = [0 as c_char; 65];
        let st_bad = unsafe {
            fpga_rust_cache_sha256_bytes(999, b"abc".as_ptr(), 3, hex_buf.as_mut_ptr())
        };
        assert_eq!(st_bad, FPGA_CACHE_STATUS_ABI_MISMATCH);

        let st_ok = unsafe {
            fpga_rust_cache_sha256_bytes(1, b"abc".as_ptr(), 3, hex_buf.as_mut_ptr())
        };
        assert_eq!(st_ok, FPGA_CACHE_STATUS_OK);
        let hex_s = unsafe { CStr::from_ptr(hex_buf.as_ptr()) }.to_str().unwrap();
        assert_eq!(hex_s, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

        let lookup_bad = unsafe {
            fpga_rust_cache_entry_lookup(
                999,
                b"{}".as_ptr(),
                2,
                b"a".as_ptr(),
                1,
                b"b".as_ptr(),
                1,
            )
        };
        assert!(!lookup_bad.is_null());
        unsafe {
            assert_eq!((*lookup_bad).status, FPGA_CACHE_STATUS_ABI_MISMATCH);
            fpga_rust_cache_free_lookup_result(lookup_bad);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ffi_roundtrip_report_and_file_engine() {
        assert_eq!(fpga_rust_abi_version(), 3);
        let sample = br#"{"violations":[{"ruleId":"R-1","severity":"error","file":"a.v","line":7,"message":"\u65f6\u949f"}]}"#;
        unsafe {
            let res = fpga_rust_parse_previous_report_json(sample.as_ptr(), sample.len());
            assert!(!res.is_null());
            assert_eq!((*res).status, 0);
            assert_eq!((*res).violations_len, 1);
            let v = &*(*res).violations;
            assert_eq!(CStr::from_ptr(v.message).to_str().unwrap(), "时钟");
            assert_eq!(v.line, 7);
            fpga_rust_free_report_result(res);

            let hdl = b"// hdr\nmodule m;\nendmodule\n";
            let lc = fpga_rust_count_source_lines(hdl.as_ptr(), hdl.len(), 0);
            assert_eq!(lc.total, 3);
            assert_eq!(lc.code, 2);
            assert_eq!(lc.comment, 1);
            assert_eq!(lc.blank, 0);

            let batch_in = [FpgaFileBatchInputC {
                data: hdl.as_ptr(),
                len: hdl.len(),
                language: 0,
                scan_long_lines: 1,
                line_length_threshold: 80,
            }];
            let batch_res = fpga_rust_analyze_files_batch(batch_in.as_ptr(), batch_in.len());
            assert!(!batch_res.is_null());
            assert_eq!((*batch_res).items_len, 1);
            assert_eq!((*(*batch_res).items).line_counts.total, 3);
            fpga_rust_free_batch_file_result(batch_res);
        }
    }

    #[test]
    fn ffi_graph_cycles_distinguishes_panic_from_zero_cycles() {
        unsafe {
            // 1. Valid acyclic graph -> non-null with cycles_len == 0
            let from_acyclic = [0u32, 1u32];
            let to_acyclic = [1u32, 2u32];
            let ok_zero = fpga_rust_find_graph_cycles(3, from_acyclic.as_ptr(), to_acyclic.as_ptr(), 2);
            assert!(!ok_zero.is_null());
            assert_eq!((*ok_zero).cycles_len, 0);
            assert!((*ok_zero).cycles.is_null());
            fpga_rust_free_graph_cycles(ok_zero);

            // 2. Valid cyclic graph -> non-null with cycles_len == 1
            let from_cyc = [0u32, 1u32];
            let to_cyc = [1u32, 0u32];
            let ok_cyc = fpga_rust_find_graph_cycles(2, from_cyc.as_ptr(), to_cyc.as_ptr(), 2);
            assert!(!ok_cyc.is_null());
            assert_eq!((*ok_cyc).cycles_len, 1);
            fpga_rust_free_graph_cycles(ok_cyc);

            // 3. Caught panic inside detector -> NULL (never disguised as valid 0 cycles!)
            let panicking = find_graph_cycles_impl(
                2,
                from_acyclic.as_ptr(),
                to_acyclic.as_ptr(),
                1,
                |_, _| panic!("injected test panic"),
            );
            assert!(panicking.is_null());

            // 4. Out-of-bounds edge (triggers panic caught by catch_unwind) -> NULL
            let bad_from = [0u32];
            let bad_to = [99u32];
            let oob = fpga_rust_find_graph_cycles(2, bad_from.as_ptr(), bad_to.as_ptr(), 1);
            assert!(oob.is_null());

            // 5. Invalid null pointers with non-zero edge_count -> NULL
            let null_in = fpga_rust_find_graph_cycles(2, ptr::null(), ptr::null(), 1);
            assert!(null_in.is_null());
        }
    }
}
