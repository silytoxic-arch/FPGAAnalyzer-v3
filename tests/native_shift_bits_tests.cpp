#include "analysis/native_shift_bits.h"
#include <iostream>
using fpga::analysis::detail::nativeShiftBits;
using Bits=std::vector<std::int64_t>;
int main() {
    int checks=0,failures=0;
    const auto check=[&](bool ok){++checks;if(!ok){++failures;if(failures<5)std::cerr<<"shift mismatch\n";}};
    const auto bits=[](unsigned value,unsigned width){Bits result(width);for(unsigned bit=0;bit<width;++bit)result[bit]=(value>>bit)&1U;return result;};
    for(unsigned width=1;width<=6;++width)for(unsigned value=0;value<(1U<<width);++value)
        for(unsigned amount=0;amount<=width+2;++amount)for(bool sign:{false,true})for(auto op:{"<<",">>","<<<",">>>"}) {
            const auto mask=(1U<<width)-1;const bool left=op[0]=='<',fill=std::string_view(op)==">>>"&&sign&&(value&(1U<<(width-1)));
            unsigned expected;
            if(amount>=width)expected=left||!fill?0:mask;
            else if(left)expected=(value<<amount)&mask;
            else {expected=value>>amount;if(fill&&amount)expected|=mask^((1U<<(width-amount))-1);}
            check(nativeShiftBits(bits(value,width),bits(amount,8),op,sign)==std::optional<Bits>(bits(expected,width)));
        }
    check(nativeShiftBits({1,3,0,2},{1},"<<",false)==std::optional<Bits>(Bits{0,1,3,0}));
    check(nativeShiftBits({1,3,0,2},{1},">>>",true)==std::optional<Bits>(Bits{3,0,2,2}));
    check(nativeShiftBits({0,0,0,3},{1,0,0},">>>",true)==std::optional<Bits>(Bits{0,0,3,3}));
    check(nativeShiftBits(Bits(80,0),Bits{2},"<<",false)==std::optional<Bits>(Bits(80,2)));
    check(nativeShiftBits(Bits(80,1),Bits(80,1),">>>",true)==std::optional<Bits>(Bits(80,1)));
    check(!nativeShiftBits({},Bits{0},"<<",false));
    check(!nativeShiftBits(Bits{0},Bits{},">>",false));
    check(!nativeShiftBits(Bits{5},Bits{0},"<<",false));
    check(!nativeShiftBits(Bits{0},Bits{5},">>",false));
    std::cout<<checks<<" checks, "<<failures<<" failures\n";
    return failures?1:0;
}
