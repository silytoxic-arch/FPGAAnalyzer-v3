#include "analysis/analyzer.h"
#include "analysis/standard_profiles.h"
#include "report/problem_descriptions.h"
#include <iostream>
#include <sstream>
#include <array>

int main() {
    using namespace fpga;int failures=0;
    const auto check=[&](bool ok,const char* text){if(!ok){std::cerr<<text<<'\n';++failures;}};
    analysis::AnalysisResult result;result.standardId="GJB10157-2021";
    result.sourceSnapshots.emplace_back("rtl/中文 source.sv",core::HdlLanguage::SystemVerilog,
        "module source;\n// unrelated comment\ninitial begin // 中文 & < >\n  q=0;\nend\nendmodule\n");
    result.violations.push_back({"GJB10157.11.2",analysis::Severity::Error,"initial","","","rtl/中文 source.sv",3,1,std::nullopt,std::nullopt,std::nullopt});
    // Use inventory IDs so this fixture keeps the official rule/summary contract.
    const auto clause=std::string(analysis::standardRuleInventory().front().clauseId);
    result.violations[0].ruleId=clause;
    result.violations.push_back(result.violations[0]);
    result.violations[1].ruleId="GJB10157.9.2.7";
    result.violations[1].severity=analysis::Severity::Suggestion;
    const std::array<std::size_t,1> selected{1};std::ostringstream out;
    report::writeProblemDescriptions(result,selected,out);const auto doc=out.str();
    check(doc.starts_with("PK\003\004"),"real OOXML ZIP container");
    check(doc.find("A-11-1")!=std::string::npos,"selected public rule included");
    check(doc.find(analysis::standardRuleDisplayId(clause))==std::string::npos,"unchecked rule excluded");
    check(doc.find("Line 3: initial begin // 中文 &amp; &lt; &gt;")!=std::string::npos,"exact offending source line with CJK and XML escaping");
    check(doc.find("module source;")==std::string::npos && doc.find("unrelated comment")==std::string::npos &&
          doc.find("q=0;")==std::string::npos,"unrelated surrounding lines are not included");
    check(doc.find("w:eastAsia=\"宋体\"")!=std::string::npos &&
          doc.find("w:ascii=\"Times New Roman\"")!=std::string::npos &&
          doc.find("w:sz w:val=\"21\"")!=std::string::npos &&
          doc.find("<w:b/>")==std::string::npos,"unified Songti + Times New Roman, regular, 10.5pt (五号)");
    check(doc.find("w:tblHeader")!=std::string::npos,"repeating table header");
    bool emptyRejected=false,badRejected=false;
    try{std::ostringstream invalid;report::writeProblemDescriptions(result,{},invalid);}catch(const std::invalid_argument&){emptyRejected=true;}
    try{std::ostringstream invalid;const std::array<std::size_t,1> bad{99};report::writeProblemDescriptions(result,bad,invalid);}catch(const std::out_of_range&){badRejected=true;}
    check(emptyRejected&&badRejected,"explicit selection required and checked");
    result.sourceSnapshots.emplace_back("rtl/中文 source.sv",core::HdlLanguage::SystemVerilog,"conflicting snapshot");
    std::ostringstream conflict;report::writeProblemDescriptions(result,selected,conflict);
    check(conflict.str().find("无法可靠取得分析时的源码快照")!=std::string::npos,"conflicting snapshots never fabricate code");
    check(conflict.str().find("Line 3: initial begin")==std::string::npos,"conflict does not silently reuse a source");

    // Verify real multi-encoding decoding (UTF-8, GB18030/GBK, UTF-16 LE/BE, Latin-1, auto)
    {
        const std::string gbkHello("\xD6\xD0\xCE\xC4", 4); // "中文" in GBK/GB18030
        check(report::decodeSourceWithEncoding(gbkHello, "gb18030") == "中文", "explicit GB18030 decoding");
        check(report::decodeSourceWithEncoding(gbkHello, "auto") == "中文", "auto detects GB18030");
        check(report::decodeSourceWithEncoding(gbkHello, "utf-8") != "中文", "strict UTF-8 does not mis-decode GBK");
        const std::string utf16Le("\xFF\xFE\x41\x00\x2D\x4E", 6); // BOM + 'A' + '中'(U+4E2D)
        check(report::decodeSourceWithEncoding(utf16Le, "utf-16le") == "A中", "UTF-16 LE decoding");
        check(report::decodeSourceWithEncoding(utf16Le, "auto") == "A中", "auto detects UTF-16 LE BOM");
        const std::string utf16Be("\xFE\xFF\x00\x41\x4E\x2D", 6); // BOM + 'A' + '中'(U+4E2D)
        check(report::decodeSourceWithEncoding(utf16Be, "utf-16be") == "A中", "UTF-16 BE decoding");
        const std::string latin1("\xE9", 1); // 'é'
        check(report::decodeSourceWithEncoding(latin1, "latin1") == "é", "ISO-8859-1 decoding");
    }
    return failures?1:0;
}
