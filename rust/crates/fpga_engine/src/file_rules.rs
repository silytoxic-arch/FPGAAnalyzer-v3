use crate::lexer::strip_comments_preserving_lines;
use crate::line_stats::{
    count_source_lines, native_verilog_comment_counts, LineCounts, NativeCommentCounts,
};
use crate::source::HdlLanguage;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(C)]
pub struct LongLineMatch {
    /// 1-based physical line number.
    pub line: u64,
    /// Stripped ASCII byte length (or 0 if `needs_acp_check != 0`).
    pub ascii_len: u64,
    /// 1 if the comment-stripped line contains non-ASCII bytes (so Windows CP_ACP can measure it).
    pub needs_acp_check: u8,
}

/// Scans a Verilog/SystemVerilog source for GJB10157.5.1.4 (line length >= `threshold` after
/// stripping comments while preserving exact 1:1 line numbers).
/// Avoids intermediate `std::vector<std::string>` line splitting.
pub fn scan_verilog_long_lines(text: &[u8], threshold: usize) -> Vec<LongLineMatch> {
    let input = if text.len() >= 3 && text[0] == 0xEF && text[1] == 0xBB && text[2] == 0xBF {
        &text[3..]
    } else {
        text
    };
    let stripped = strip_comments_preserving_lines(input, false);
    let mut matches = Vec::new();
    let n = stripped.len();
    let mut start = 0usize;
    let mut line_no = 1u64;

    while start < n {
        let mut end = start;
        while end < n && stripped[end] != b'\n' {
            end += 1;
        }
        // Match C++ `linesOf(...)`: split on `\n` and pop trailing `\r`.
        let line_end = if end > start && stripped[end - 1] == b'\r' {
            end - 1
        } else {
            end
        };
        let line = &stripped[start..line_end];
        let has_non_ws = line.iter().any(|&b| b != b' ' && b != b'\t' && b != b'\r');
        if has_non_ws {
            let is_ascii = line.iter().all(|&b| b < 0x80);
            if is_ascii {
                if line.len() >= threshold {
                    matches.push(LongLineMatch {
                        line: line_no,
                        ascii_len: line.len() as u64,
                        needs_acp_check: 0,
                    });
                }
            } else {
                // Non-ASCII stripped line: let host decide via CP_ACP (on Windows) or skip (on macOS/Linux)
                matches.push(LongLineMatch {
                    line: line_no,
                    ascii_len: line.len() as u64,
                    needs_acp_check: 1,
                });
            }
        }
        start = if end == n { n } else { end + 1 };
        line_no += 1;
    }

    matches
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HeaderKeyword {
    pub keyword: String,
    pub case_sensitive: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum HeaderPolicyStatus {
    UnknownConfiguration = 0,
    Disabled = 1,
    Complete = 2,
    Incomplete = 3,
    Unsupported = 4,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HeaderPolicyResult {
    pub status: HeaderPolicyStatus,
    pub missing_header: bool,
    pub missing_keywords: Vec<String>,
}

/// Exact 1:1 Rust port of C++ `header_policy_detail::evaluate` (`verilog_header_policy.h`).
pub fn evaluate_header_policy(
    text: &[u8],
    declaration_line: usize,
    source_language: HdlLanguage,
    expected_language: HdlLanguage,
    config_known: bool,
    requirements: &[HeaderKeyword],
) -> HeaderPolicyResult {
    let mut res = HeaderPolicyResult {
        status: HeaderPolicyStatus::UnknownConfiguration,
        missing_header: false,
        missing_keywords: Vec::new(),
    };
    if !config_known {
        return res;
    }
    if requirements.is_empty() {
        res.status = HeaderPolicyStatus::Disabled;
        return res;
    }
    let language_matches = if expected_language.is_vhdl() {
        source_language.is_vhdl()
    } else {
        source_language.is_verilog_family()
    };
    if !language_matches {
        res.status = HeaderPolicyStatus::Unsupported;
        return res;
    }

    res.status = HeaderPolicyStatus::Incomplete;
    if declaration_line == 0 || text.is_empty() {
        return res;
    }

    let is_ascii_nonzero = |s: &[u8]| s.iter().all(|&b| b != 0 && b < 128);
    let mut seen_keys: Vec<&str> = Vec::with_capacity(requirements.len());
    for item in requirements {
        if !is_ascii_nonzero(item.keyword.as_bytes())
            || seen_keys.contains(&item.keyword.as_str())
        {
            return res;
        }
        seen_keys.push(item.keyword.as_str());
    }

    let mut header_lines: Vec<&str> = Vec::new();
    let mut offset = 0usize;
    for _ in 1..declaration_line {
        let Some(rel_nl) = text[offset..].iter().position(|&b| b == b'\n') else {
            return res;
        };
        let slice = &text[offset..offset + rel_nl];
        if !is_ascii_nonzero(slice) {
            return res;
        }
        if !slice.is_empty() {
            // Validated ASCII above, so UTF-8 conversion cannot fail.
            header_lines.push(std::str::from_utf8(slice).unwrap_or(""));
        }
        offset += rel_nl + 1;
    }
    if offset >= text.len() {
        return res;
    }

    res.status = HeaderPolicyStatus::Complete;
    if header_lines.is_empty() {
        res.missing_header = true;
        return res;
    }

    for item in requirements {
        let found = if item.case_sensitive {
            header_lines.iter().any(|l| l.contains(&item.keyword))
        } else {
            let key_lower = item.keyword.to_ascii_lowercase();
            header_lines
                .iter()
                .any(|l| l.to_ascii_lowercase().contains(&key_lower))
        };
        if !found {
            res.missing_keywords.push(item.keyword.clone());
        }
    }
    res.missing_keywords.sort();
    res
}

pub struct FileBatchInput<'a> {
    pub bytes: &'a [u8],
    pub language: HdlLanguage,
    pub scan_long_lines: bool,
    pub line_length_threshold: usize,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FileBatchOutput {
    pub line_counts: LineCounts,
    pub native_comment_counts: NativeCommentCounts,
    pub long_lines: Vec<LongLineMatch>,
}

/// Coarse-grained single-call batch file analyzer computing line counts, comment-ratio
/// counts, and line-length violations across an entire project in one FFI crossing.
pub fn analyze_files_batch(inputs: &[FileBatchInput<'_>]) -> Vec<FileBatchOutput> {
    inputs
        .iter()
        .map(|inp| FileBatchOutput {
            line_counts: count_source_lines(inp.bytes, inp.language),
            native_comment_counts: native_verilog_comment_counts(inp.bytes),
            long_lines: if inp.scan_long_lines && inp.language.is_verilog_family() {
                scan_verilog_long_lines(inp.bytes, inp.line_length_threshold)
            } else {
                Vec::new()
            },
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn detects_long_lines_ignoring_comments() {
        let ok_comment = format!("wire a; // {}\n", "x".repeat(120));
        let long_code = format!("wire {} = 1'b0;\n", "a".repeat(80));
        let src = format!("{}{}", ok_comment, long_code);
        let hits = scan_verilog_long_lines(src.as_bytes(), 80);
        assert_eq!(hits.len(), 1);
        assert_eq!(hits[0].line, 2);
        assert_eq!(hits[0].needs_acp_check, 0);
    }

    #[test]
    fn evaluates_header_policy_exactly() {
        let src = b"// Author: Alice\n// File: top.v\nmodule top; endmodule\n";
        let reqs = vec![
            HeaderKeyword {
                keyword: "Author".into(),
                case_sensitive: false,
            },
            HeaderKeyword {
                keyword: "Date".into(),
                case_sensitive: false,
            },
        ];
        let r = evaluate_header_policy(
            src,
            3,
            HdlLanguage::Verilog,
            HdlLanguage::Verilog,
            true,
            &reqs,
        );
        assert_eq!(r.status, HeaderPolicyStatus::Complete);
        assert!(!r.missing_header);
        assert_eq!(r.missing_keywords, vec!["Date"]);
    }
}
