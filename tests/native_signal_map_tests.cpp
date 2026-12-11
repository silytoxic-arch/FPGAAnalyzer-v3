#include "analysis/native_signal_map.h"

#include <iostream>
#include <string>
#include <tuple>
#include <vector>

namespace {
struct Bit {
    std::string wire;
    int offset{};
    int state{};
    bool operator<(const Bit& other)const{return std::tie(wire,offset,state)<std::tie(other.wire,other.offset,other.state);}
    bool operator==(const Bit&)const=default;
};
using Map=fpga::analysis::detail::NativeSignalMap<Bit>;
}
int main() {
    int checks=0,failures=0;
    const auto check=[&](bool ok,const char* label){++checks;if(!ok){++failures;std::cerr<<"FAIL "<<label<<'\n';}};
    const auto constant=[](const Bit& bit){return bit.wire.empty();};
    const Bit a{"a",0},a1{"a",1},b{"b",0},c{"c",0};
    Map map(constant);
    check(map.representative(a)==a&&map.size()==0,"unregistered query preserves input and does not intern");
    map.connect(a,b);check(map.representative(a)==b&&map.representative(b)==b,"wire pair selects right representative");
    map.connect(b,c);check(map.representative(a)==c&&map.representative(b)==c,"chained roots compress to final representative");
    map.connect(c,a);check(map.representative(a)==c,"repeated reverse connection does not form a cycle");
    check(map.representative(a1)==a1,"same wire with different offset stays separate");
    for(int state=0;state<=4;++state) {
        const Bit value{"",0,state};
        Map lhs(constant);lhs.connect(a,b);lhs.connect(value,a);
        check(lhs.representative(a)==value&&lhs.representative(b)==value,"left constant reroots entire wire component");
        Map rhs(constant);rhs.connect(a,b);rhs.connect(a,value);
        check(rhs.representative(a)==value&&rhs.representative(b)==value,"right constant owns wire component");
        const Bit other{"",0,(state+1)%5};
        rhs.connect(b,other);
        check(rhs.representative(b)==value&&rhs.representative(other)==other,"distinct constants do not merge through a wire conflict");
        lhs.connect(value,other);
        check(lhs.representative(value)==value&&lhs.representative(other)==other,"direct constant pair stays unmerged");
    }
    Map selected(constant);
    const std::vector<Bit> left{a,a1},right{b,c};
    check(selected.connectAll(left,right)&&selected.representative(a)==b&&selected.representative(a1)==c,"connection positions retain independent offsets");
    Map mismatch(constant);
    check(!mismatch.connectAll(left,std::vector<Bit>{b})&&mismatch.size()==0,"unequal sized adapter input is rejected atomically");
    Map deep(constant);
    for(int i=0;i<10000;++i)deep.connect(Bit{"chain",i},Bit{"chain",i+1});
    check(deep.representative(Bit{"chain",0})==Bit{"chain",10000},"long chain does not recurse on the C++ stack");
    deep.connect(Bit{"chain",5000},Bit{"",0,3});
    check(deep.representative(Bit{"chain",0})==Bit{"",0,3}&&deep.representative(Bit{"chain",10000})==Bit{"",0,3},"constant reroot propagates through compressed chain");
    std::cout<<checks<<" checks, "<<failures<<" failures\n";
    return failures?1:0;
}
