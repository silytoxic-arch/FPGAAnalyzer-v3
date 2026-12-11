use crate::source::HdlLanguage;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
#[repr(C)]
pub struct LineCounts {
    pub total: u64,
    pub code: u64,
    pub comment: u64,
    pub blank: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
#[repr(C)]
pub struct NativeCommentCounts {
    pub total_lines: u64,
    pub comment_lines: u64,
}

#[inline]
fn is_c_space(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\n' | 0x0B | 0x0C | b'\r')
}

/// Exact 1:1 zero-allocation Rust implementation of C++ `countSourceLines`.
/// Mixed code + comment lines count as code lines. Handles UTF-8 BOM, CRLF,
/// `//`, `/* ... */`, VHDL `--`, VHDL-2008 `/* ... */`, strings, and Verilog escaped IDs.
pub fn count_source_lines(text: &[u8], language: HdlLanguage) -> LineCounts {
    let mut counts = LineCounts::default();
    let vhdl = language.is_vhdl();
    let mut block_comment = false;
    let mut in_string = false;
    let n = text.len();
    let mut start = 0usize;

    while start < n {
        let mut end = start;
        while end < n && text[end] != b'\n' {
            end += 1;
        }
        let mut code = false;
        let mut comment = block_comment;
        let mut i = start;
        while i < end {
            if i == 0 && n >= 3 && text[0] == 0xEF && text[1] == 0xBB && text[2] == 0xBF {
                i = 3;
                continue;
            }
            let c = text[i];
            let next = if i + 1 < end { text[i + 1] } else { 0 };
            if block_comment {
                comment = true;
                if c == b'*' && next == b'/' {
                    block_comment = false;
                    i += 1;
                }
            } else if in_string {
                code = true;
                if !vhdl && c == b'\\' && i + 1 < end {
                    i += 1;
                } else if c == b'"' {
                    if vhdl && next == b'"' {
                        i += 1;
                    } else {
                        in_string = false;
                    }
                }
            } else if (!vhdl && c == b'/' && next == b'/') || (vhdl && c == b'-' && next == b'-') {
                comment = true;
                break;
            } else if c == b'/' && next == b'*' {
                comment = true;
                block_comment = true;
                i += 1;
            } else if vhdl && c == b'\'' && i + 2 < end && text[i + 2] == b'\'' {
                code = true;
                i += 2;
            } else if c == b'"' {
                code = true;
                in_string = true;
            } else if !vhdl && c == b'\\' {
                code = true;
                while i + 1 < end && !is_c_space(text[i + 1]) {
                    i += 1;
                }
            } else if !is_c_space(c) {
                code = true;
            }
            i += 1;
        }

        counts.total += 1;
        if code {
            counts.code += 1;
        } else if comment {
            counts.comment += 1;
        } else {
            counts.blank += 1;
        }

        let content_end = if end > start && text[end - 1] == b'\r' {
            end - 1
        } else {
            end
        };
        if vhdl || content_end == start || text[content_end - 1] != b'\\' {
            in_string = false;
        }
        start = if end == n { n } else { end + 1 };
    }

    counts
}

/// Checks whether two bytes `a` and `b` appear consecutively in `line` after ignoring
/// spaces (` `) and horizontal tabs (`\t`) — zero heap allocation equivalent of
/// `compact.find(pair) != npos`.
#[inline]
fn contains_compact_pair(line: &[u8], a: u8, b: u8) -> bool {
    let mut prev: Option<u8> = None;
    for &ch in line {
        if ch == b' ' || ch == b'\t' {
            continue;
        }
        if prev == Some(a) && ch == b {
            return true;
        }
        prev = Some(ch);
    }
    false
}

/// Exact 1:1 zero-allocation Rust implementation of C++ `nativeVerilogCommentCounts`
/// (used by GJB10157.5.1.8 project comment-ratio rule).
pub fn native_verilog_comment_counts(text: &[u8]) -> NativeCommentCounts {
    let mut counts = NativeCommentCounts::default();
    let mut in_block_comment = false;
    let n = text.len();
    let mut start = 0usize;

    while start < n {
        let mut end = start;
        while end < n && text[end] != b'\n' {
            end += 1;
        }
        let line_end = if end > start && text[end - 1] == b'\r' {
            end - 1
        } else {
            end
        };
        let line = &text[start..line_end];
        counts.total_lines += 1;

        if in_block_comment {
            counts.comment_lines += 1;
            if contains_compact_pair(line, b'*', b'/') {
                in_block_comment = false;
            }
        } else if contains_compact_pair(line, b'/', b'/') || contains_compact_pair(line, b'-', b'-') {
            counts.comment_lines += 1;
        } else if contains_compact_pair(line, b'/', b'*') {
            counts.comment_lines += 1;
            in_block_comment = !contains_compact_pair(line, b'*', b'/');
        }

        start = if end == n { n } else { end + 1 };
    }

    counts
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn counts_mixed_verilog_lines_accurately() {
        let src = b"\xEF\xBB\xBF// header\n\nmodule top; // inline\n/* block\n   comment */\nendmodule\n";
        let c = count_source_lines(src, HdlLanguage::Verilog);
        assert_eq!(c.total, 6);
        assert_eq!(c.code, 2);
        assert_eq!(c.comment, 3);
        assert_eq!(c.blank, 1);
    }

    #[test]
    fn native_comment_counts_match_compact_semantics() {
        let src = b"// a\n/* b\n c */\nwire x; // d\nwire y;\n";
        let c = native_verilog_comment_counts(src);
        assert_eq!(c.total_lines, 5);
        assert_eq!(c.comment_lines, 4);
    }
}
