#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>
#if defined(FPGA_HAS_RUST_KERNEL)
#include "rust_bridge/fpga_rust_ffi.h"
#endif
namespace fpga::analysis::detail {
// Native normal HDL shift wrappers interpret B as an unsigned bit vector,
// preserve copied A states, and select fill from the effective A signed flag.
inline std::optional<std::vector<std::int64_t>> nativeShiftBits(
    const std::vector<std::int64_t>& data,const std::vector<std::int64_t>& amount,
    std::string_view operation,bool sign) {
    using Bits=std::vector<std::int64_t>;
    const auto width=data.size();
    if(!width||width>4096||amount.empty()||amount.size()>4096||
       (operation!="<<"&&operation!=">>"&&operation!="<<<"&&operation!=">>>"))return {};
#if defined(FPGA_HAS_RUST_KERNEL)
    const std::uint8_t opCode = operation=="<<" ? 0 : operation==">>" ? 1 : operation=="<<<" ? 2 : 3;
    std::array<std::uint8_t, 4096> dataBuf{};
    std::array<std::uint8_t, 4096> amtBuf{};
    std::array<std::uint8_t, 4096> outBuf{};
    for(std::size_t i=0;i<width;++i) {
        if(data[i]<0||data[i]>4) return {};
        dataBuf[i]=static_cast<std::uint8_t>(data[i]);
    }
    for(std::size_t i=0;i<amount.size();++i) {
        if(amount[i]<0||amount[i]>4) return {};
        amtBuf[i]=static_cast<std::uint8_t>(amount[i]);
    }
    if(fpga_rust_eval_shift_bits(dataBuf.data(), width, amtBuf.data(), amount.size(),
                                 opCode, sign ? std::uint8_t{1} : std::uint8_t{0},
                                 outBuf.data()) == 0) {
        return {};
    }
    Bits result(width, 0);
    for(std::size_t i=0;i<width;++i) result[i]=static_cast<std::int64_t>(outBuf[i]);
    return result;
#else
    const auto invalid=[](auto state){return state<0||state>4;};
    if(std::any_of(data.begin(),data.end(),invalid)||std::any_of(amount.begin(),amount.end(),invalid))return {};
    if(std::any_of(amount.begin(),amount.end(),[](auto state){return state>1;}))return Bits(width,2);
    std::size_t distance=0;
    for(auto bit=amount.rbegin();bit!=amount.rend();++bit)
        distance=std::min(width,distance*2+static_cast<std::size_t>(*bit));
    const bool left=operation.front()=='<';
    const auto fill=operation==">>>"&&sign?data.back():0;
    Bits result(width,left?0:fill);
    for(std::size_t bit=0;bit<width;++bit) {
        if(left){if(bit>=distance)result[bit]=data[bit-distance];}
        else if(bit+distance<width)result[bit]=data[bit+distance];
    }
    return result;
#endif
}
}
