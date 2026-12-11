#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <vector>
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif

namespace fpga::analysis::detail {
// Bounded constant-value counterpart of native $mul/$div/$mod. Callers must
// establish complete constant operands and contextual width/sign first.
inline std::optional<std::vector<std::int64_t>> nativeMultiplicativeBits(
    const std::vector<std::int64_t>& left,const std::vector<std::int64_t>& right,
    char operation,bool sign) {
    using Bits=std::vector<std::int64_t>;
    const auto width=left.size();
    if(!width||width>4096||right.size()!=width||
       (operation!='*'&&operation!='/'&&operation!='%'))return {};
#if defined(FPGA_HAS_RUST_KERNEL)
    std::array<std::uint8_t, 4096> lhsBuf{};
    std::array<std::uint8_t, 4096> rhsBuf{};
    std::array<std::uint8_t, 4096> outBuf{};
    for(std::size_t i=0;i<width;++i) {
        if(left[i]<0||left[i]>4||right[i]<0||right[i]>4) return {};
        lhsBuf[i]=static_cast<std::uint8_t>(left[i]);
        rhsBuf[i]=static_cast<std::uint8_t>(right[i]);
    }
    if(fpga_rust_eval_mul_bits(lhsBuf.data(), rhsBuf.data(), width,
                               static_cast<std::uint8_t>(operation),
                               sign ? std::uint8_t{1} : std::uint8_t{0},
                               outBuf.data()) == 0) {
        return {};
    }
    Bits result(width, 0);
    for(std::size_t i=0;i<width;++i) result[i]=static_cast<std::int64_t>(outBuf[i]);
    return result;
#else
    const auto invalid=[](auto state){return state<0||state>4;};
    if(std::any_of(left.begin(),left.end(),invalid)||std::any_of(right.begin(),right.end(),invalid))return {};
    const auto unknown=[](auto state){return state>1;};
    if(std::any_of(left.begin(),left.end(),unknown)||std::any_of(right.begin(),right.end(),unknown))return Bits(width,2);
    Bits result(width,0);
    if(operation=='*') {
        // Low-width product in the two's-complement ring; no host overflow.
        for(std::size_t offset=0;offset<width;++offset)if(left[offset]) {
            std::int64_t carry=0;
            for(std::size_t bit=0;bit+offset<width;++bit) {
                const auto total=result[bit+offset]+right[bit]+carry;
                result[bit+offset]=total&1;carry=total>>1;
            }
        }
        return result;
    }
    if(std::all_of(right.begin(),right.end(),[](auto bit){return bit==0;}))return Bits(width,2);
    const auto negate=[](Bits& bits) {
        std::int64_t carry=1;
        for(auto& bit:bits){const auto original=bit;bit=(1-bit)^carry;carry=original==0?carry:0;}
    };
    const bool negativeA=sign&&left.back()==1,negativeB=sign&&right.back()==1;
    auto magnitudeA=left,magnitudeB=right;
    if(negativeA)negate(magnitudeA);
    if(negativeB)negate(magnitudeB);
    Bits remainder(width+1,0);
    for(auto position=width;position>0;) {
        --position;
        for(auto bit=width;bit>0;--bit)remainder[bit]=remainder[bit-1];
        remainder[0]=magnitudeA[position];
        bool atLeast=remainder[width]!=0;
        if(!atLeast) {
            atLeast=true;
            for(auto bit=width;bit>0;) {
                --bit;
                if(remainder[bit]!=magnitudeB[bit]){atLeast=remainder[bit]>magnitudeB[bit];break;}
            }
        }
        if(atLeast) {
            std::int64_t borrow=0;
            for(std::size_t bit=0;bit<width;++bit) {
                const auto difference=remainder[bit]-magnitudeB[bit]-borrow;
                remainder[bit]=difference<0?difference+2:difference;borrow=difference<0?1:0;
            }
            remainder[width]-=borrow;result[position]=1;
        }
    }
    if(operation=='%') {
        remainder.resize(width);
        if(negativeA)negate(remainder);
        return remainder;
    }
    if(negativeA!=negativeB)negate(result);
    return result;
#endif
}
}
