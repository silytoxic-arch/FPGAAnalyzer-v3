use std::ffi::{CStr, CString};
use std::os::raw::c_char;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::slice;

use fpga_engine::{
    analyze_files_batch, count_source_lines, evaluate_header_policy, native_verilog_comment_counts,
    scan_verilog_long_lines, strip_comments_preserving_lines, FileBatchInput, HdlLanguage,
    HeaderKeyword, LineCounts, LongLineMatch, NativeCommentCounts,
};

pub const FPGA_RUST_ABI_VERSION: u32 = 2;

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
    let out = catch_unwind(AssertUnwindSafe(|| {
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
    }))
    .unwrap_or(FpgaByteBufC {
        data: ptr::null_mut(),
        len: 0,
    });
    Box::into_raw(Box::new(out))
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
    let out = catch_unwind(AssertUnwindSafe(|| {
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
    }))
    .unwrap_or(FpgaLongLinesResultC {
        matches: ptr::null_mut(),
        matches_len: 0,
    });
    Box::into_raw(Box::new(out))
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
    let out = catch_unwind(AssertUnwindSafe(|| {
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
    }))
    .unwrap_or(FpgaHeaderPolicyResultC {
        status: 0,
        missing_header: 0,
        missing_keywords: ptr::null_mut(),
        missing_keywords_len: 0,
    });
    Box::into_raw(Box::new(out))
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
    let out = catch_unwind(AssertUnwindSafe(|| {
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
    }))
    .unwrap_or(FpgaFileBatchResultC {
        items: ptr::null_mut(),
        items_len: 0,
    });
    Box::into_raw(Box::new(out))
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ffi_roundtrip_report_and_file_engine() {
        assert_eq!(fpga_rust_abi_version(), 2);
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
}
