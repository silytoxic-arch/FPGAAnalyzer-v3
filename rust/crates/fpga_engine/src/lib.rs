pub mod file_rules;
pub mod graph;
pub mod lexer;
pub mod line_stats;
pub mod source;

pub use file_rules::{
    analyze_files_batch, evaluate_header_policy, scan_verilog_long_lines, FileBatchInput,
    FileBatchOutput, HeaderKeyword, HeaderPolicyResult, HeaderPolicyStatus, LongLineMatch,
};
pub use graph::{find_cycles_dedup_by_nodes, tarjan_scc, topological_sort};
pub use lexer::{strip_comments_preserving_lines, tokenize, Token, TokenKind};
pub use line_stats::{
    count_source_lines, native_verilog_comment_counts, LineCounts, NativeCommentCounts,
};
pub use source::{HdlLanguage, LineIndex};
