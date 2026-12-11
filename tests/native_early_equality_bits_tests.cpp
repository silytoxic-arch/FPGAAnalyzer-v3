#include "analysis/native_early_equality_bits.h"
#include <iostream>
#include <utility>
using fpga::analysis::detail::nativeEarlyEqualityBits;
using Bit=std::pair<int,int>; // wire identity, constant state or wire offset
using Bits=std::vector<Bit>;
int main() {
    int checks=0,failures=0;
    const auto check=[&](bool ok){++checks;if(!ok){++failures;if(failures<5)std::cerr<<"early equality mismatch\n";}};
    const auto binary=[](const Bit& bit)->std::optional<bool>{
        if(bit.first==0&&bit.second>=0&&bit.second<2)return bit.second==1;return {};
    };
    const auto run=[&](const Bits& a,const Bits& b,std::string_view op,std::size_t width=8){
        return nativeEarlyEqualityBits(a,b,op,width,[](auto x,auto y){return x==y;},binary);
    };
    const int relation[5][5]={{1,0,-1,-1,-1},{0,1,-1,-1,-1},{-1,-1,1,-1,-1},{-1,-1,-1,1,-1},{-1,-1,-1,-1,1}};
    // Independent per-position table: zero dominates, unresolved survives ones.
    for(unsigned width=1,total=5;width<=3;++width,total*=5)for(unsigned a=0;a<total;++a)for(unsigned b=0;b<total;++b) {
        Bits left(width),right(width);unsigned x=a,y=b;int expected=1;
        for(unsigned i=0;i<width;++i){left[i]={0,static_cast<int>(x%5)};right[i]={0,static_cast<int>(y%5)};x/=5;y/=5;
            const auto value=relation[left[i].second][right[i].second];
            if(value==0)expected=0;else if(value==-1&&expected!=0)expected=-1;}
        for(auto op:{"==","!=","===","!=="}) {
            std::optional<std::vector<std::int64_t>> value;
            if(expected>=0){value=std::vector<std::int64_t>(8,0);(*value)[0]=expected^(op[0]=='!');}
            check(run(left,right,op)==value);
        }
    }
    for(auto op:{"==","!=","===","!=="}) {
        std::vector<std::int64_t> equal(8,0),unequal(8,0);equal[0]=op[0]!='!';unequal[0]=op[0]=='!';
        check(run({{1,0},{2,3}},{{1,0},{2,3}},op)==std::optional(equal));
        check(!run({{1,0}},{{1,1}},op));
        check(!run({{1,0}},{{2,0}},op));
        check(run({{1,0},{0,0}},{{2,0},{0,1}},op)==std::optional(unequal));
        check(!run({{1,0},{0,2}},{{2,0},{0,3}},op));
    }
    check(!run({}, {},"=="));check(!run({{0,0}},{{0,0},{0,1}},"=="));
    check(!run({{0,0}},{{0,0}},"==?"));check(!run({{0,0}},{{0,0}},"==",0));
    check(!run(Bits(4097),Bits(4097),"=="));
    std::cout<<checks<<" checks, "<<failures<<" failures\n";return failures?1:0;
}
