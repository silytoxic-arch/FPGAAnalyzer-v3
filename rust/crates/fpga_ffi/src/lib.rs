use std::ffi::CString;
use std::os::raw::c_char;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::slice;

pub const FPGA_RUST_ABI_VERSION: u32 = 1;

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

#[cfg(test)]
mod tests {
    use super::*;
    use std::ffi::CStr;

    #[test]
    fn ffi_roundtrip_report_and_ruleset() {
        assert_eq!(fpga_rust_abi_version(), 1);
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
        }
    }
}
