use crate::source::HdlLanguage;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum TokenKind {
    Identifier = 0,
    Number = 1,
    StringLiteral = 2,
    Directive = 3,
    Symbol = 4,
}

/// Compact 12-byte zero-copy HDL token referencing offsets into the shared source buffer.
/// Compared to C++ `HdlToken` (~80+ bytes with owned `std::string` and 6 position fields),
/// this reduces main token array memory by ~85%.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(C)]
pub struct Token {
    pub kind: TokenKind,
    pub start: u32,
    pub end: u32,
}

impl Token {
    #[inline]
    pub fn slice<'a>(&self, source: &'a [u8]) -> &'a [u8] {
        &source[self.start as usize..self.end as usize]
    }
}

/// Zero-copy HDL lexer supporting Verilog/SystemVerilog and VHDL.
/// Skips comments while accurately handling strings, escaped Verilog identifiers,
/// preprocessor directives, based numeric literals, and multi-character operators.
pub fn tokenize(bytes: &[u8], language: HdlLanguage) -> Vec<Token> {
    let vhdl = language.is_vhdl();
    let n = bytes.len();
    let mut tokens = Vec::with_capacity(n / 6 + 8);
    let mut i = if n >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF {
        3
    } else {
        0
    };

    while i < n {
        let b = bytes[i];
        if b.is_ascii_whitespace() {
            i += 1;
            continue;
        }
        let next = if i + 1 < n { bytes[i + 1] } else { 0 };

        // Line comments
        if (!vhdl && b == b'/' && next == b'/') || (vhdl && b == b'-' && next == b'-') {
            i += 2;
            while i < n && bytes[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        // Block comments (Verilog/SV & VHDL-2008)
        if b == b'/' && next == b'*' {
            i += 2;
            while i + 1 < n && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                i += 1;
            }
            i = (i + 2).min(n);
            continue;
        }
        // String literals
        if b == b'"' {
            let start = i;
            i += 1;
            while i < n {
                if !vhdl && bytes[i] == b'\\' && i + 1 < n {
                    i += 2;
                } else if bytes[i] == b'"' {
                    if vhdl && i + 1 < n && bytes[i + 1] == b'"' {
                        i += 2;
                    } else {
                        i += 1;
                        break;
                    }
                } else if bytes[i] == b'\n' {
                    break;
                } else {
                    i += 1;
                }
            }
            tokens.push(Token {
                kind: TokenKind::StringLiteral,
                start: start as u32,
                end: i as u32,
            });
            continue;
        }
        // Escaped Verilog identifier `\foo `
        if !vhdl && b == b'\\' {
            let start = i;
            i += 1;
            while i < n && !bytes[i].is_ascii_whitespace() {
                i += 1;
            }
            tokens.push(Token {
                kind: TokenKind::Identifier,
                start: start as u32,
                end: i as u32,
            });
            continue;
        }
        // Verilog preprocessor directive / macro invocation
        if !vhdl && b == b'`' {
            let start = i;
            i += 1;
            while i < n && (bytes[i].is_ascii_alphanumeric() || bytes[i] == b'_' || bytes[i] == b'$') {
                i += 1;
            }
            tokens.push(Token {
                kind: TokenKind::Directive,
                start: start as u32,
                end: i as u32,
            });
            continue;
        }
        // Identifiers & system identifiers ($clog2)
        if b.is_ascii_alphabetic() || b == b'_' || (!vhdl && b == b'$') {
            let start = i;
            i += 1;
            while i < n && (bytes[i].is_ascii_alphanumeric() || bytes[i] == b'_' || (!vhdl && bytes[i] == b'$')) {
                i += 1;
            }
            tokens.push(Token {
                kind: TokenKind::Identifier,
                start: start as u32,
                end: i as u32,
            });
            continue;
        }
        // Numeric / based literals
        if b.is_ascii_digit() || (!vhdl && b == b'\'' && matches!(next, b'b' | b'B' | b'o' | b'O' | b'd' | b'D' | b'h' | b'H' | b's' | b'S' | b'0' | b'1' | b'x' | b'X' | b'z' | b'Z')) {
            let start = i;
            i += 1;
            while i < n && (bytes[i].is_ascii_alphanumeric() || matches!(bytes[i], b'_' | b'\'' | b'#' | b'.' | b'?')) {
                i += 1;
            }
            tokens.push(Token {
                kind: TokenKind::Number,
                start: start as u32,
                end: i as u32,
            });
            continue;
        }
        // VHDL character literal '0', '1', 'Z'
        if vhdl && b == b'\'' && i + 2 < n && bytes[i + 2] == b'\'' {
            let start = i;
            i += 3;
            tokens.push(Token {
                kind: TokenKind::Number,
                start: start as u32,
                end: i as u32,
            });
            continue;
        }
        // Multi-character operators
        let start = i;
        let next2 = if i + 2 < n { bytes[i + 2] } else { 0 };
        let sym_len = if !vhdl
            && ((b == b'=' && next == b'=' && next2 == b'=')
                || (b == b'!' && next == b'=' && next2 == b'=')
                || (b == b'<' && next == b'<' && next2 == b'<')
                || (b == b'>' && next == b'>' && next2 == b'>'))
        {
            3
        } else if matches!(
            (b, next),
            (b'<', b'=')
                | (b'>', b'=')
                | (b'=', b'=')
                | (b'!', b'=')
                | (b'=', b'>')
                | (b':', b'=')
                | (b'*', b'*')
                | (b'<', b'<')
                | (b'>', b'>')
                | (b'&', b'&')
                | (b'|', b'|')
                | (b'/', b'=')
                | (b'+', b':')
                | (b'-', b':')
        ) {
            2
        } else {
            1
        };
        i += sym_len;
        tokens.push(Token {
            kind: TokenKind::Symbol,
            start: start as u32,
            end: i as u32,
        });
    }
    tokens
}

/// Strips single-line (`//` in Verilog/SV, `--` in VHDL) and block (`/* ... */`) comments
/// while preserving exact 1:1 line numbers, live whitespace, string literals, and Verilog
/// escaped identifiers. Matches C++ `codeWithoutComments` byte-for-byte.
pub fn strip_comments_preserving_lines(text: &[u8], vhdl: bool) -> Vec<u8> {
    let n = text.len();
    let mut out = Vec::with_capacity(n);
    let mut block = false;
    let mut line = false;
    let mut quoted = false;
    let mut at = 0usize;

    while at < n {
        let c = text[at];
        let next = if at + 1 < n { text[at + 1] } else { 0 };
        if line {
            if c == b'\n' {
                line = false;
                out.push(b'\n');
            }
        } else if block {
            if c == b'*' && next == b'/' {
                block = false;
                at += 1;
            } else if c == b'\n' {
                out.push(b'\n');
            }
        } else if quoted {
            out.push(c);
            if !vhdl && c == b'\\' && at + 1 < n {
                at += 1;
                out.push(text[at]);
            } else if c == b'"' {
                if vhdl && next == b'"' {
                    at += 1;
                    out.push(text[at]);
                } else {
                    quoted = false;
                }
            }
        } else if (!vhdl && c == b'/' && next == b'/') || (vhdl && c == b'-' && next == b'-') {
            line = true;
            at += 1;
        } else if c == b'/' && next == b'*' {
            block = true;
            at += 1;
        } else if c == b'"' {
            quoted = true;
            out.push(c);
        } else if !vhdl && c == b'\\' {
            out.push(c);
            while at + 1 < n && !text[at + 1].is_ascii_whitespace() {
                at += 1;
                out.push(text[at]);
            }
        } else {
            out.push(c);
        }
        at += 1;
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn token_is_compact_12_bytes() {
        assert_eq!(std::mem::size_of::<Token>(), 12);
    }

    #[test]
    fn lexes_verilog_and_preserves_lines_when_stripping_comments() {
        let src = b"module m(input clk); // line comment\n/* multi\nline */\nassign a = 8'hFF;\nendmodule\n";
        let toks = tokenize(src, HdlLanguage::Verilog);
        let texts: Vec<&str> = toks
            .iter()
            .map(|t| std::str::from_utf8(t.slice(src)).unwrap())
            .collect();
        assert_eq!(
            texts,
            vec!["module", "m", "(", "input", "clk", ")", ";", "assign", "a", "=", "8'hFF", ";", "endmodule"]
        );

        let stripped = strip_comments_preserving_lines(src, false);
        assert_eq!(
            std::str::from_utf8(&stripped).unwrap(),
            "module m(input clk); \n\n\nassign a = 8'hFF;\nendmodule\n"
        );
    }
}
