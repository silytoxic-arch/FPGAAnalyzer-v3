#pragma once
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>
namespace fpga::analysis::detail {
// Worker equality replacement before generic full-constant value evaluation.
// Equal compares canonical signal bits; binary returns a value only for S0/S1.
template<class Bit,class Equal,class Binary>
std::optional<std::vector<std::int64_t>> nativeEarlyEqualityBits(
    const std::vector<Bit>& left,const std::vector<Bit>& right,
    std::string_view operation,std::size_t width,Equal equal,Binary binary) {
    if(left.empty()||left.size()>4096||left.size()!=right.size()||!width||width>4096)return {};
    if(operation!="=="&&operation!="!="&&operation!="==="&&operation!="!==")return {};
    bool identical=true,mismatch=false;
    for(std::size_t i=0;i<left.size();++i) {
        identical=equal(left[i],right[i])&&identical;
        const auto a=binary(left[i]),b=binary(right[i]);
        if(a&&b&&*a!=*b)mismatch=true;
    }
    if(!identical&&!mismatch)return {};
    std::vector<std::int64_t> result(width,0);
    result[0]=(mismatch?0:1)^(operation.front()=='!');return result;
}
}
