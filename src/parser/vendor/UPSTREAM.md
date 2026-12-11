# Yosys Preprocessor Integration

The vendored Verilog/SystemVerilog preprocessor sources retain their original ISC license notices and originate from upstream Yosys 0.17 (`preproc.cc`), commit `6f9602b4cfedc6441f55272f6c025d64620cd24f`.

## Host Adaptation
- Relocated into an isolated C++ namespace with no Yosys kernel/RTLIL dependencies.
- Protected calls with mutex synchronization and deterministic cleanup on all exit paths.
- UTF-8-aware filesystem path handling with bounded input/output sizes, operation counts, include depth, and macro restoration depth.
- Separate tracking of logical line markers (`file_push`, `file_pop`, `line`) and physical root source lines via `FrontendSourceView`.
- Per-analysis `FrontendPreprocessorSession` isolating macro caches across independent analyzer runs.

See `THIRD_PARTY_NOTICES.md` for full open-source license terms.
