#include "analysis/native_multiplicative_bits.h"
#include <iostream>
using fpga::analysis::detail::nativeMultiplicativeBits;
using Bits=std::vector<std::int64_t>;
int main() {
    int checks=0,failures=0;
    const auto check=[&](bool ok){++checks;if(!ok){++failures;if(failures<5)std::cerr<<"multiplicative value mismatch\n";}};
    const auto bits=[](int value,unsigned width){Bits result(width);for(unsigned bit=0;bit<width;++bit)result[bit]=(value>>bit)&1;return result;};
    for(unsigned width=1;width<=6;++width) {
        const auto limit=1<<width,mask=limit-1;
        for(int a=0;a<limit;++a)for(int b=0;b<limit;++b)for(bool sign:{false,true})for(char op:{'*','/','%'}) {
            const auto actual=nativeMultiplicativeBits(bits(a,width),bits(b,width),op,sign);
            if(op!='*'&&b==0){check(actual&&*actual==Bits(width,2));continue;}
            const auto lhs=sign&&a>=(limit>>1)?a-limit:a;
            const auto rhs=sign&&b>=(limit>>1)?b-limit:b;
            const auto expected=(op=='*'?lhs*rhs:op=='/'?lhs/rhs:lhs%rhs)&mask;
            check(actual&&*actual==bits(expected,width));
        }
    }
    for(char op:{'*','/','%'})for(auto state:{2,3,4}) {
        auto input=Bits(80,0);input[79]=state;
        check(nativeMultiplicativeBits(input,Bits(80,0),op,true)==std::optional<Bits>(Bits(80,2)));
    }
    check(!nativeMultiplicativeBits({}, {}, '*',false));
    check(!nativeMultiplicativeBits(Bits(2,0),Bits(3,0),'/',false));
    check(!nativeMultiplicativeBits(Bits(4097,0),Bits(4097,0),'%',false));
    check(!nativeMultiplicativeBits(Bits(2,5),Bits(2,0),'*',false));
    check(!nativeMultiplicativeBits(Bits(2,0),Bits(2,0),'?',false));
    std::cout<<checks<<" checks, "<<failures<<" failures\n";
    return failures?1:0;
}
