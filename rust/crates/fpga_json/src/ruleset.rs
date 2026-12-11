use serde_json::Value;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RulesetRuleItem {
    pub raw_key: String,
    pub has_enabled: bool,
    pub enabled: bool,
    pub severity: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct RulesetParseResult {
    pub ok: bool,
    pub name: String,
    pub standard_id: String,
    pub mandatory_only: bool,
    pub rules: Vec<RulesetRuleItem>,
    pub error: String,
}

/// Strictly parses a JSON ruleset profile using `serde_json`, independent of whitespace,
/// indentation, key ordering, or `\uXXXX` Unicode escape sequences.
pub fn parse_ruleset_json(json_text: &str) -> RulesetParseResult {
    let mut out = RulesetParseResult::default();
    let root: Value = match serde_json::from_str(json_text) {
        Ok(v) => v,
        Err(err) => {
            out.error = format!("JSON 规则集解析失败：{}", err);
            return out;
        }
    };

    let Some(obj) = root.as_object() else {
        out.error = "JSON 规则集根节点必须是对象。".to_string();
        return out;
    };

    if let Some(name) = obj.get("name").and_then(Value::as_str) {
        out.name = name.to_string();
    }
    if let Some(std_id) = obj.get("standard").and_then(Value::as_str) {
        out.standard_id = std_id.to_string();
    }
    if let Some(m) = obj
        .get("mandatoryOnly")
        .or_else(|| obj.get("mandatory_only"))
        .and_then(Value::as_bool)
    {
        out.mandatory_only = m;
    }

    if let Some(rules_val) = obj.get("rules") {
        let Some(rules_obj) = rules_val.as_object() else {
            out.error = "JSON 规则集 rules 字段必须是对象。".to_string();
            return out;
        };
        out.rules.reserve(rules_obj.len());
        for (raw_key, entry_val) in rules_obj {
            let Some(entry_obj) = entry_val.as_object() else {
                continue;
            };
            let (has_enabled, enabled) = match entry_obj.get("enabled").and_then(Value::as_bool) {
                Some(b) => (true, b),
                None => (false, true),
            };
            let severity = entry_obj
                .get("severity")
                .and_then(Value::as_str)
                .unwrap_or_default()
                .to_string();
            out.rules.push(RulesetRuleItem {
                raw_key: raw_key.clone(),
                has_enabled,
                enabled,
                severity,
            });
        }
    }

    out.ok = true;
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_arbitrary_whitespace_and_unicode_escapes() {
        let json = r#"{
            "name" : "\u519b\u7528\u89c4\u5219\u96c6",
            "standard"   :   "GJB10157-2021",
            "mandatoryOnly"   :   true,
            "rules": {
                "R-2-1": {
                    "enabled" : false,
                    "severity" : "warning"
                },
                "A-1-1": {
                    "enabled" : true,
                    "severity" : "error"
                }
            }
        }"#;

        let res = parse_ruleset_json(json);
        assert!(res.ok, "unexpected error: {}", res.error);
        assert_eq!(res.name, "军用规则集");
        assert_eq!(res.standard_id, "GJB10157-2021");
        assert!(res.mandatory_only);
        assert_eq!(res.rules.len(), 2);
        let r21 = res.rules.iter().find(|r| r.raw_key == "R-2-1").unwrap();
        assert!(r21.has_enabled && !r21.enabled);
        assert_eq!(r21.severity, "warning");
    }

    #[test]
    fn rejects_invalid_rules_type() {
        let res = parse_ruleset_json(r#"{"standard":"GJB10157-2021","rules":[]}"#);
        assert!(!res.ok);
        assert!(!res.error.is_empty());
    }
}
