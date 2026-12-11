use serde_json::Value;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ReportViolation {
    pub rule_id: String,
    pub severity: String,
    pub file: String,
    pub line: u64,
    pub message: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct ReportParseResult {
    pub violations: Vec<ReportViolation>,
    pub errors: Vec<String>,
}

/// Strictly parses a historical FPGAAnalyzer JSON report using `serde_json`.
/// Correctly decodes all RFC 8259 string escapes including `\uXXXX` Unicode escapes
/// and UTF-16 surrogate pairs so re-serialized reports never trigger false regressions.
pub fn parse_previous_report_json(json_text: &str) -> ReportParseResult {
    let mut out = ReportParseResult::default();
    let root: Value = match serde_json::from_str(json_text) {
        Ok(v) => v,
        Err(err) => {
            out.errors.push(format!("对比报告 JSON 语法错误：{}", err));
            return out;
        }
    };

    let Some(obj) = root.as_object() else {
        out.errors.push("对比报告不是有效的 JSON 对象。".to_string());
        return out;
    };

    let Some(violations_val) = obj.get("violations") else {
        return out;
    };

    let Some(arr) = violations_val.as_array() else {
        out.errors
            .push("对比报告 violations 字段不是数组。".to_string());
        return out;
    };

    out.violations.reserve(arr.len());
    for (idx, item) in arr.iter().enumerate() {
        let Some(vobj) = item.as_object() else {
            out.errors
                .push(format!("对比报告第 {} 条 violation 条目格式错误。", idx + 1));
            return out;
        };

        let rule_id = vobj
            .get("ruleId")
            .and_then(Value::as_str)
            .unwrap_or_default()
            .to_string();
        let severity = vobj
            .get("severity")
            .and_then(Value::as_str)
            .unwrap_or_default()
            .to_string();
        let file = vobj
            .get("file")
            .and_then(Value::as_str)
            .unwrap_or_default()
            .to_string();
        let message = vobj
            .get("message")
            .and_then(Value::as_str)
            .unwrap_or_default()
            .to_string();
        let line = vobj.get("line").and_then(Value::as_u64).unwrap_or(0);

        out.violations.push(ReportViolation {
            rule_id,
            severity,
            file,
            line,
            message,
        });
    }

    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn decodes_unicode_escapes_identically_to_utf8() {
        let utf8_json = r#"{
            "schemaVersion": 5,
            "violations": [
                {
                    "ruleId": "R-6-1",
                    "severity": "error",
                    "file": "rtl/时钟模块.v",
                    "line": 42,
                    "message": "禁止使用门控时钟驱动寄存器"
                }
            ]
        }"#;
        let escaped_json = r#"{
            "schemaVersion": 5,
            "violations": [
                {
                    "ruleId": "R-6-1",
                    "severity": "error",
                    "file": "rtl/\u65f6\u949f\u6a21\u5757.v",
                    "line": 42,
                    "message": "\u7981\u6b62\u4f7f\u7528\u95e8\u63a7\u65f6\u949f\u9a71\u52a8\u5bc4\u5b58\u5668"
                }
            ]
        }"#;

        let a = parse_previous_report_json(utf8_json);
        let b = parse_previous_report_json(escaped_json);
        assert!(a.errors.is_empty());
        assert!(b.errors.is_empty());
        assert_eq!(a.violations, b.violations);
        assert_eq!(b.violations[0].file, "rtl/时钟模块.v");
        assert_eq!(b.violations[0].message, "禁止使用门控时钟驱动寄存器");
    }

    #[test]
    fn handles_empty_object_and_rejects_malformed_json() {
        let empty = parse_previous_report_json("{}");
        assert!(empty.errors.is_empty());
        assert!(empty.violations.is_empty());

        let bad = parse_previous_report_json("[1, 2, 3]");
        assert!(!bad.errors.is_empty());

        let bad_arr = parse_previous_report_json(r#"{"violations": "nope"}"#);
        assert!(!bad_arr.errors.is_empty());
    }
}
