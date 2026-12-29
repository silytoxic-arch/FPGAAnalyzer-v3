#include "analysis/analyzer.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <tuple>
#include <vector>

namespace {

int gChecks = 0;
int gFailures = 0;

void check(bool cond, const std::string& label) {
    ++gChecks;
    if (!cond) {
        ++gFailures;
        std::cerr << "FAIL: " << label << "\n";
    }
}

fpga::analysis::AnalysisResult runVhdl(const std::string& code,
                                       const std::string& filename = "b3_probe.vhd") {
    const fpga::core::SourceFile src(std::filesystem::path(filename),
                                     fpga::core::HdlLanguage::Vhdl, code);
    fpga::analysis::AnalysisOptions opts;
    opts.standardId = "GJB9765-2020";
    fpga::analysis::Analyzer analyzer(opts);
    return analyzer.analyzeSources({src});
}

std::vector<fpga::analysis::Violation> a1411Of(const fpga::analysis::AnalysisResult& res) {
    std::vector<fpga::analysis::Violation> out;
    for (const auto& v : res.violations) {
        if (v.ruleId == "GJB9765.4.14.c.3" || v.ruleId == "A-14-11") out.push_back(v);
    }
    return out;
}

} // namespace

int main() {
    // 1. Public V0 / V1 / V2 shapes (exact line 7, col 9, Severity::Warning)
    {
        auto v0 = a1411Of(runVhdl(
            "entity divider is\n"
            "  port (x : in integer; y : out integer);\n"
            "end entity;\n"
            "architecture rtl of divider is\n"
            "  constant note : string := \"seg/blk/ch\";\n"
            "begin\n"
            "  y <= x/2;\n"
            "end architecture;\n", "v0_inline.vhd"));
        check(v0.size() == 1 && v0[0].line == 7 && v0[0].column == 9 &&
              v0[0].severity == fpga::analysis::Severity::Warning,
              "V0 shape: only 1 warning at (7, 9), string slashes ignored");

        auto v1 = a1411Of(runVhdl(
            "entity divider is\n"
            "  port (x : in integer; y : out integer);\n"
            "end entity;\n"
            "architecture rtl of divider is\n"
            "  constant note : string := \"seg/blk/ch\";\n"
            "begin\n"
            "  y <= x / 2;\n"
            "end architecture;\n", "v1_inline.vhd"));
        check(v1.empty(), "V1 shape: 0 warnings");

        auto v2 = a1411Of(runVhdl(
            "entity divider is\n"
            "  port (x : in integer; y : out integer);\n"
            "end entity;\n"
            "architecture rtl of divider is\n"
            "  constant note : string := \"seg_blk_ch\";\n"
            "begin\n"
            "  y <= x/2;\n"
            "end architecture;\n", "v2_inline.vhd"));
        check(v2.size() == 1 && v2[0].line == 7 && v2[0].column == 9 &&
              v2[0].severity == fpga::analysis::Severity::Warning,
              "V2 shape: only 1 warning at (7, 9)");
    }

    // 2. Quoted comment markers `--`, escaped quotes `""`, and real operators after strings on same line
    {
        auto rStrDashThenOp = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal x, y : integer;\n"
            "begin\n"
            "  process begin report \"prefix--a/2 b+1\"; y <= x/2; wait; end process;\n"
            "end architecture;\n"));
        check(rStrDashThenOp.size() == 1 && rStrDashThenOp[0].line == 5 && rStrDashThenOp[0].column == 49,
              "quoted `--` does not prematurely end line scan; real x/2 after string is caught at (5, 49)");

        auto rStrDashClean = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal x, y : integer;\n"
            "begin\n"
            "  process begin report \"prefix--a/2 b+1\"; y <= x / 2; wait; end process;\n"
            "end architecture;\n"));
        check(rStrDashClean.empty(), "quoted `--` followed by spaced code -> 0 warnings");

        auto rEscQuote = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal x, y : integer;\n"
            "begin\n"
            "  process begin report \"a\"\"--\"\"b/c\"; y <= x/2; wait; end process;\n"
            "end architecture;\n"));
        check(rEscQuote.size() == 1 && rEscQuote[0].line == 5 && rEscQuote[0].column == 44,
              "escaped double quotes \"\" inside string stay in string; real x/2 after string caught at (5, 44)");

        auto rEscQuoteClean = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "begin\n"
            "  process begin report \"say \"\"a+b/c=d\"\"\"; wait; end process;\n"
            "end architecture;\n"));
        check(rEscQuoteClean.empty(), "escaped quotes containing operators -> 0 warnings");
    }

    // 3. Character literals (`'+'`, `'"'`, `'''`, after keywords) vs attribute/qualified ticks (`x'length+1`, `t'('a'+'b')`)
    {
        auto rCharLits = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal c : character;\n"
            "begin\n"
            "  c <= '+' when true else '-';\n"
            "  c <= '*' when true else '/';\n"
            "  c <= '=' when true else '\"';\n"
            "  c <= ''' when true else '0';\n"
            "end architecture;\n"));
        check(rCharLits.empty(), "character literals '+', '-', '*', '/', '=', '\"', ''' -> 0 warnings");

        auto rCharQuoteThenOp = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal c : character; signal x, y : integer;\n"
            "begin\n"
            "  process begin c <= '\"'; y <= x/2; wait; end process;\n"
            "end architecture;\n"));
        check(rCharQuoteThenOp.size() == 1 && rCharQuoteThenOp[0].line == 5 && rCharQuoteThenOp[0].column == 33,
              "char literal '\"' does not open a string; real x/2 caught at (5, 33)");

        auto rAttrTick = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal v : bit_vector(7 downto 0); signal y : integer;\n"
            "begin\n"
            "  y <= v'length+1;\n"
            "end architecture;\n"));
        check(rAttrTick.size() == 1 && rAttrTick[0].line == 5 && rAttrTick[0].column == 16,
              "attribute tick v'length+1 catches real unspaced + at (5, 16)");

        auto rQualExpr = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal y : integer;\n"
            "begin\n"
            "  y <= integer'(1+2);\n"
            "end architecture;\n"));
        check(rQualExpr.size() == 1 && rQualExpr[0].line == 5 && rQualExpr[0].column == 18,
              "qualified expression integer'(1+2) catches unspaced + at (5, 18)");

        auto rQualExprClean = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal b : bit;\n"
            "begin\n"
            "  b <= bit'('0');\n"
            "end architecture;\n"));
        check(rQualExprClean.empty(), "qualified expression bit'('0') -> 0 warnings");
    }

    // 4. Extended identifiers (`\a+b\`, `\c--d\`, `\x\\y\`, `\id\'length+1`)
    {
        auto rExtClean = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal \\a+b\\, \\c--d\\, \\e/f\\, \\x\\\\y=z\\ : integer;\n"
            "begin\n"
            "  \\a+b\\ <= \\c--d\\ + \\e/f\\;\n"
            "end architecture;\n"));
        check(rExtClean.empty(), "extended identifiers containing +, --, /, \\\\, = -> 0 warnings");

        auto rExtBad = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal \\a+b\\, \\c--d\\, \\e/f\\ : integer;\n"
            "begin\n"
            "  \\a+b\\ <= \\c--d\\+\\e/f\\;\n"
            "end architecture;\n"));
        check(rExtBad.size() == 1 && rExtBad[0].line == 5 && rExtBad[0].column == 18,
              "real unspaced + between extended identifiers caught at (5, 18)");

        auto rExtAttr = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal \\bus+0\\ : bit_vector(3 downto 0); signal y : integer;\n"
            "begin\n"
            "  y <= \\bus+0\\'length+1;\n"
            "end architecture;\n"));
        check(rExtAttr.size() == 1 && rExtAttr[0].line == 5 && rExtAttr[0].column == 22,
              "extended identifier followed by attribute tick catches + at (5, 22)");
    }

    // 5. Real operators vs excluded compounds (`<=`, `:=`, `=>`, `**`, `>=`, `?=`, `?/=`, scientific exponents)
    {
        auto rAllSix = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  signal q, a, b : integer;\n"
            "begin\n"
            "  process variable v : integer; begin\n"
            "    if (a= 0) then q <= b/2; elsif (b/=1) then q <= a*2; end if;\n"
            "    v := a+1; v := b-1; wait;\n"
            "  end process;\n"
            "end architecture;\n"));
        check(rAllSix.size() == 6, "all 6 real unspaced operators (=, /, /=, *, +, -) caught");

        auto rExcluded = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  constant eps : real := 1.0e-5;\n"
            "  constant big : real := 2.5E+3;\n"
            "  signal a, b, c : integer;\n"
            "begin\n"
            "  process begin\n"
            "    if ( a >= 0 and a <= 10 ) then c <= a ** 2; end if;\n"
            "    wait;\n"
            "  end process;\n"
            "end architecture;\n"));
        check(rExcluded.empty(), "spaced >=, <=, **, and scientific exponents 1.0e-5 / 2.5E+3 -> 0 warnings");
    }

    // 6. 253 / 254 / 255-byte chunk boundary & exact physical coordinates across long lines
    {
        // 253 bytes before `+` -> col 254
        auto r253 = a1411Of(runVhdl(
            "entity p is end entity;\n" + std::string(253, 'x') + "+ y;\n"));
        check(r253.size() == 1 && r253[0].line == 2 && r253[0].column == 254,
              "253-byte prefix: + at physical (2, 254) is caught");

        // 254 bytes before `+` -> col 255
        auto r254 = a1411Of(runVhdl(
            "entity p is end entity;\n" + std::string(254, 'x') + "+ y;\n"));
        check(r254.size() == 1 && r254[0].line == 2 && r254[0].column == 255,
              "254-byte prefix: + at physical (2, 255) is caught");

        // 255 bytes before `+` -> col 256
        auto r255 = a1411Of(runVhdl(
            "entity p is end entity;\n" + std::string(255, 'x') + "+ y;\n"));
        check(r255.size() == 1 && r255[0].line == 2 && r255[0].column == 256,
              "255-byte prefix: + at physical (2, 256) is caught");

        // 2-char `/=` straddling 254-byte boundary -> 1 warning at col 254
        auto rCross2 = a1411Of(runVhdl(
            "entity p is end entity;\n" + std::string(253, 'x') + "/= y;\n"));
        check(rCross2.size() == 1 && rCross2[0].line == 2 && rCross2[0].column == 254 &&
              rCross2[0].message.find("/=") != std::string::npos,
              "2-char /= straddling byte 254-255 caught once at physical (2, 254)");

        // Negative flip: spaced `+` at byte 254 -> 0 warnings
        auto r254Clean = a1411Of(runVhdl(
            "entity p is end entity;\n" + std::string(253, 'x') + " + y;\n"));
        check(r254Clean.empty(), "253-byte prefix with spaced ' + ' -> 0 warnings");

        // Subsequent line after 300-byte line retains exact physical line 5!
        auto rAfterLong = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  constant pad : string := \"" + std::string(280, 'a') + "\";\n"
            "begin\n"
            "  y <= x/2;\n"
            "end architecture;\n"));
        check(rAfterLong.size() == 1 && rAfterLong[0].line == 5 && rAfterLong[0].column == 9,
              "line after >254-byte line keeps exact physical (5, 9) without chunk drift");
    }

    // 7. Block comments `/* ... */`, CRLF `\r\n`, tabs `\t`, form-feed `\f`, non-ASCII UTF-8, and EOF without `\n`
    {
        auto rBlockCol = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "begin\n"
            "  /* a/b+c */ y <= x/2;\n"
            "end architecture;\n"));
        check(rBlockCol.size() == 1 && rBlockCol[0].line == 4 && rBlockCol[0].column == 21,
              "inline block comment preserves exact physical col 21 for x/2");

        auto rCrlf = a1411Of(runVhdl(
            "entity p is end entity;\r\n"
            "architecture rtl of p is\r\n"
            "begin\r\n"
            "  y <= x/2;\r\n"
            "end architecture;\r\n"));
        check(rCrlf.size() == 1 && rCrlf[0].line == 4 && rCrlf[0].column == 9,
              "CRLF line endings preserve exact physical (4, 9)");

        auto rTabClean = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is begin\n"
            "  y <= x\t/\t2;\n"
            "end architecture;\n"));
        check(rTabClean.empty(), "Tab around / is accepted -> 0 warnings");

        auto rTabHalf = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is begin\n"
            "  y <= x\t/2;\n"
            "end architecture;\n"));
        check(rTabHalf.size() == 1 && rTabHalf[0].line == 3 && rTabHalf[0].column == 10,
              "Tab only on left of / still catches at (3, 10)");

        auto rFormFeed = a1411Of(runVhdl(
            "entity p is end entity; architecture rtl of p is\n"
            "signal a, b : integer; begin\n"
            "a\f+\fb;\n"
            "end architecture;\n"));
        check(rFormFeed.size() == 1 && rFormFeed[0].line == 3 && rFormFeed[0].column == 3,
              "form-feed is not accepted as spacing -> caught at (3, 3)");

        // Non-ASCII UTF-8 in comment & string + real operator after UTF-8 string
        auto rUtf8 = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is\n"
            "  -- 中文注释 a/b+c\n"
            "  constant s : string := \"中文/路径+测试\";\n"
            "begin\n"
            "  process begin report \"中文--a/b\"; y <= x/2; wait; end process;\n"
            "end architecture;\n"));
        // Line 6: `  process begin report "` (24 bytes) + `中文` (6 bytes) + `--a/b"; y <= x` (14 bytes) = 44 -> `/` is at col 45
        check(rUtf8.size() == 1 && rUtf8[0].line == 6 && rUtf8[0].column == 45,
              "UTF-8 comments/strings ignored; real x/2 after UTF-8 string caught at (6, 45)");

        // Last line without trailing newline (EOF)
        auto rEof = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "architecture rtl of p is begin\n"
            "  y <= x/2;"));
        check(rEof.size() == 1 && rEof[0].line == 3 && rEof[0].column == 9,
              "last line without trailing newline (EOF) caught at (3, 9)");

        auto rEofOpAtEnd = a1411Of(runVhdl(
            "entity p is end entity;\n"
            "  y <= x +"));
        check(rEofOpAtEnd.size() == 1 && rEofOpAtEnd[0].line == 2 && rEofOpAtEnd[0].column == 10,
              "operator at exact EOF byte caught at (2, 10)");
    }

    std::cout << "rtl_acc_05_b3_spacing_tests: " << gChecks << " checks, " << gFailures << " failures\n";
    return gFailures == 0 ? 0 : 1;
}
