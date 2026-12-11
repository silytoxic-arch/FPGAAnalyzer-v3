#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(u8)]
pub enum HdlLanguage {
    Verilog = 0,
    SystemVerilog = 1,
    Vhdl = 2,
    Unknown = 3,
}

impl HdlLanguage {
    #[inline]
    pub fn from_u8(v: u8) -> Self {
        match v {
            0 => Self::Verilog,
            1 => Self::SystemVerilog,
            2 => Self::Vhdl,
            _ => Self::Unknown,
        }
    }

    #[inline]
    pub fn is_vhdl(self) -> bool {
        matches!(self, Self::Vhdl)
    }

    #[inline]
    pub fn is_verilog_family(self) -> bool {
        matches!(self, Self::Verilog | Self::SystemVerilog)
    }
}

/// Compact line-start byte offset index enabling O(log L) offset -> (line, column) mapping
/// without storing 6 position integers on every Token.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LineIndex {
    line_starts: Vec<u32>,
}

impl LineIndex {
    pub fn build(bytes: &[u8]) -> Self {
        let mut line_starts = Vec::with_capacity(bytes.len() / 32 + 1);
        line_starts.push(0);
        for (idx, &b) in bytes.iter().enumerate() {
            if b == b'\n' && idx + 1 <= u32::MAX as usize {
                line_starts.push((idx + 1) as u32);
            }
        }
        Self { line_starts }
    }

    /// Returns 1-based `(line, column)` for a byte offset.
    #[inline]
    pub fn line_col(&self, offset: u32) -> (u32, u32) {
        let line_idx = match self.line_starts.binary_search(&offset) {
            Ok(i) => i,
            Err(i) => i.saturating_sub(1),
        };
        let col = offset.saturating_sub(self.line_starts[line_idx]) + 1;
        ((line_idx + 1) as u32, col)
    }

    #[inline]
    pub fn line_count(&self) -> usize {
        self.line_starts.len()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn line_index_maps_offsets_accurately() {
        let src = b"module a;\n  wire x;\nendmodule\n";
        let idx = LineIndex::build(src);
        assert_eq!(idx.line_col(0), (1, 1));
        assert_eq!(idx.line_col(9), (1, 10));
        assert_eq!(idx.line_col(10), (2, 1));
        assert_eq!(idx.line_col(12), (2, 3));
        assert_eq!(idx.line_col(20), (3, 1));
    }
}
