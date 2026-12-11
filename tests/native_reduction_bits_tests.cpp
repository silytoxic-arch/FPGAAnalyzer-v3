#include "analysis/native_reduction_bits.h"
#include <iostream>
using fpga::analysis::detail::nativeReductionBits;
using Bits=std::vector<std::int64_t>;
int main() {
    int checks=0,failures=0;
    const auto check=[&](bool ok){++checks;if(!ok){++failures;if(failures<5)std::cerr<<"reduction mismatch\n";}};
    const int andTable[4][4]={{0,0,0,0},{0,1,2,2},{0,2,2,2},{0,2,2,2}};
    const int orTable[4][4]={{0,1,2,2},{1,1,1,1},{2,1,2,2},{2,1,2,2}};
    const int xorTable[4][4]={{0,1,2,2},{1,0,2,2},{2,2,2,2},{2,2,2,2}};
    for(unsigned width=1;width<=5;++width)for(unsigned pattern=0;pattern<(1U<<(2*width));++pattern) {
        Bits input(width);auto code=pattern;int a=1,o=0,x=0;
        for(auto& bit:input){bit=code&3;code>>=2;a=andTable[a][bit];o=orTable[o][bit];x=xorTable[x][bit];}
        for(auto op:{"!","&","~&","|","~|","^","~^","^~"}) {
            const std::string_view name=op;int expected;
            if(name=="!")expected=o==0?1:o==1?0:2;
            else if(name=="&"||name=="~&")expected=a;
            else if(name=="|"||name=="~|")expected=o;
            else expected=x;
            if((name=="~&"||name=="~|"||name=="~^"||name=="^~")&&expected<2)expected^=1;
            Bits output(8,0);output[0]=expected;
            check(nativeReductionBits(input,name,8)==std::optional<Bits>(output));
        }
    }
    std::vector<std::pair<Bits,int>> operands;
    for(unsigned width=1;width<=3;++width)for(unsigned pattern=0;pattern<(1U<<(2*width));++pattern) {
        Bits input(width);auto code=pattern;int truth=0;
        for(auto& bit:input){bit=code&3;code>>=2;truth=orTable[truth][bit];}
        operands.emplace_back(input,truth);
    }
    for(const auto& a:operands)for(const auto& b:operands)for(auto op:{"&&","||"}) {
        Bits expected(8,0);expected[0]=std::string_view(op)=="&&"?andTable[a.second][b.second]:orTable[a.second][b.second];
        check(fpga::analysis::detail::nativeLogicalBits(a.first,b.first,op,8)==std::optional<Bits>(expected));
    }
    check(!nativeReductionBits({},"&",1));
    check(!nativeReductionBits(Bits{0},"!",0));
    check(!nativeReductionBits(Bits{5},"^",1));
    check(!nativeReductionBits(Bits{0},"?",1));
    check(nativeReductionBits(Bits{0,4},"&",4)==std::optional<Bits>(Bits{0,0,0,0}));
    check(nativeReductionBits(Bits{1,4},"!",4)==std::optional<Bits>(Bits{0,0,0,0}));
    std::cout<<checks<<" checks, "<<failures<<" failures\n";
    return failures?1:0;
}
