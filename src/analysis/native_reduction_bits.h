#pragma once
#include <algorithm>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>
namespace fpga::analysis::detail {
inline std::optional<std::vector<std::int64_t>> nativeReductionBits(
    const std::vector<std::int64_t>& input,std::string_view operation,std::size_t width) {
    using Bits=std::vector<std::int64_t>;
    if(input.empty()||input.size()>4096||!width||width>4096)return {};
    if(std::any_of(input.begin(),input.end(),[](auto state){return state<0||state>4;}))return {};
    const bool zero=std::find(input.begin(),input.end(),0)!=input.end();
    const bool one=std::find(input.begin(),input.end(),1)!=input.end();
    const bool unknown=std::any_of(input.begin(),input.end(),[](auto state){return state>1;});
    std::int64_t value=2;
    if(operation=="!")value=one?0:unknown?2:1;
    else if(operation=="&"||operation=="~&")value=zero?0:unknown?2:1;
    else if(operation=="|"||operation=="~|")value=one?1:unknown?2:0;
    else if(operation=="^"||operation=="~^"||operation=="^~") {
        if(!unknown){value=0;for(auto state:input)value^=state;}
    } else return {};
    if((operation=="~&"||operation=="~|"||operation=="~^"||operation=="^~")&&value<2)value^=1;
    Bits result(width,0);result[0]=value;return result;
}
inline std::optional<std::vector<std::int64_t>> nativeLogicalBits(
    const std::vector<std::int64_t>& left,const std::vector<std::int64_t>& right,
    std::string_view operation,std::size_t width) {
    if(!width||width>4096||(operation!="&&"&&operation!="||"))return {};
    const auto a=nativeReductionBits(left,"!",1),b=nativeReductionBits(right,"!",1);
    if(!a||!b)return {};
    const auto na=(*a)[0],nb=(*b)[0];
    const auto value=operation=="&&"?(na==1||nb==1?0:na==0&&nb==0?1:2):
        na==0||nb==0?1:na==1&&nb==1?0:2;
    std::vector<std::int64_t> result(width,0);result[0]=value;return result;
}

}
