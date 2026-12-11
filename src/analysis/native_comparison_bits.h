#pragma once
#include <algorithm>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>
namespace fpga::analysis::detail {
// Native value helpers, with inputs already jointly resized. Case equality is
// retained at this primitive layer; its source/optimizer admission is separate.
inline std::optional<std::vector<std::int64_t>> nativeComparisonBits(
    const std::vector<std::int64_t>& left,const std::vector<std::int64_t>& right,
    std::string_view operation,bool sign,std::size_t width) {
    using Bits=std::vector<std::int64_t>;
    if(left.empty()||left.size()>4096||left.size()!=right.size()||!width||width>4096)return {};
    const auto invalid=[](auto state){return state<0||state>4;};
    if(std::any_of(left.begin(),left.end(),invalid)||std::any_of(right.begin(),right.end(),invalid))return {};
    std::int64_t value=2;
    if(operation=="==="||operation=="!==")value=left==right?1:0;
    else if(operation=="=="||operation=="!=") {
        bool unknown=false,mismatch=false;
        for(std::size_t i=0;i<left.size();++i) {
            if(left[i]>1||right[i]>1)unknown=true;
            else if(left[i]!=right[i])mismatch=true;
        }
        value=mismatch?0:unknown?2:1;
    } else if(operation=="<"||operation=="<="||operation==">"||operation==">=") {
        const auto unknown=[](auto state){return state>1;};
        if(!std::any_of(left.begin(),left.end(),unknown)&&!std::any_of(right.begin(),right.end(),unknown)) {
            int order=0;
            if(sign&&left.back()!=right.back())order=left.back()? -1:1;
            else for(std::size_t i=left.size();i-->0;)if(left[i]!=right[i]) {
                order=left[i]<right[i]? -1:1;break;
            }
            value=operation=="<"?order<0:operation=="<="?order<=0:operation==">"?order>0:order>=0;
        }
    } else return {};
    if((operation=="!="||operation=="!==")&&value<2)value^=1;
    Bits result(width,0);result[0]=value;return result;
}
}
