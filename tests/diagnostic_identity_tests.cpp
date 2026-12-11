#include "analysis/analyzer.h"
#include "analysis/standard_evaluator.h"
#include "report/report_writer.h"
#include <algorithm>
#include <iostream>
#include <sstream>

int main() {
    using namespace fpga;
    int checks=0,failures=0;
    const auto check=[&](bool okay,const char* label){++checks;if(!okay){++failures;std::cerr<<"FAIL "<<label<<'\n';}};
    analysis::AnalysisOptions options;options.standardId="GJB10157-2021";
    const auto count=[](const auto& result){return std::ranges::count_if(result.violations,
        [](const auto& v){return v.ruleId=="GJB10157.9.1.3";});};
    const std::string body="module m(input a,output reg q,r);always @* begin q<=a;r<=a;end endmodule";
    const auto literal=analysis::Analyzer(options).analyzeSource({"m.sv",core::HdlLanguage::SystemVerilog,body+"\n"});
    const auto macro=analysis::Analyzer(options).analyzeSource({"m.sv",core::HdlLanguage::SystemVerilog,"`define MAKE "+body+"\n`MAKE\n"});
    check(count(literal)==2&&count(macro)==2,"standard translation retains two distinct assignment occurrences in both forms");
    std::vector<analysis::Violation> occurrences;
    for(const auto& v:macro.violations)if(v.ruleId=="GJB10157.9.1.3")occurrences.push_back(v);
    check(occurrences.size()==2&&occurrences[0].line==2&&occurrences[0].column==1&&
        occurrences[1].line==2&&occurrences[1].column==1,"distinct events may share one displayed macro location");
    check(occurrences.size()==2&&occurrences[0].identity&&occurrences[1].identity&&
        occurrences[0].identity->occurrence!=occurrences[1].identity->occurrence,
        "standard translation preserves parsed event identities");
    if(occurrences.size()==2) {
        check(occurrences[0].identity->mappedWithoutExactToken&&occurrences[1].identity->mappedWithoutExactToken,
            "macro origin is explicitly distinguished from a proved exact token");
    }
    const auto roots=analysis::Analyzer(options).analyzeSources({
        {"same.sv",core::HdlLanguage::SystemVerilog,"`define A module one(input a,output reg q);always @* q<=a;endmodule\n`A\n"},
        {"same.sv",core::HdlLanguage::SystemVerilog,"`define B module two(input a,output reg q);always @* q<=a;endmodule\n`B\n"}});
    check(count(roots)==2,"equal path and macro location do not collapse distinct input roots");
    analysis::Violation event{"VL-COMB-NONBLOCKING",analysis::Severity::Warning,
        "Nonblocking assignment in combinational process","description","recommendation","macro.sv",2,1,{},{}};
    event.identity=analysis::DiagnosticIdentity{0,event.ruleId,0,{"macro.sv",5,20,80},true};
    const auto translate=[&](std::vector<analysis::Violation> violations) {
        analysis::AnalysisResult result;result.violations=std::move(violations);
        analysis::applyStandardProfile(result,{},options,{},{});return result;
    };
    check(count(translate({event,event}))==1,"copies of one identified event are deduplicated");
    auto second=event;second.identity->occurrence=1;
    check(count(translate({event,second,event}))==2,"identity sorting groups genuine copies without losing another event");
    auto anotherRoot=event;anotherRoot.identity->inputOrdinal=1;
    check(count(translate({event,anotherRoot}))==2,"root identity participates in canonicalization");
    auto untracked=event;untracked.identity.reset();
    check(count(translate({event,untracked}))==2,"untracked legacy report is not assumed identical to a parsed event");
    check(count(translate({untracked,untracked}))==1,"untracked legacy deduplication remains available");
    auto differentRule=event;differentRule.ruleId="VL-SEQ-BLOCKING";
    const auto distinctRules=translate({event,differentRule});
    check(std::ranges::count_if(distinctRules.violations,[](const auto& v) {
        return v.ruleId=="GJB10157.9.1.3"||v.ruleId=="GJB10157.9.1.4";
    })==2,"different standard clauses retain separate findings");
    std::ostringstream json;report::writeJson(macro,json);
    check(json.str().find("parsedLocation")==std::string::npos&&json.str().find("mappedWithoutExactToken")==std::string::npos,
        "internal provenance does not leak into the report schema");
    check(std::ranges::any_of(macro.standardAssessments,[](const auto& item){return item.state==analysis::StandardRuleState::ManualReviewRequired;}),
        "new provenance does not certify unproved clean rules");
    std::cout<<checks<<" checks, "<<failures<<" failures\n";
    return failures?1:0;
}
