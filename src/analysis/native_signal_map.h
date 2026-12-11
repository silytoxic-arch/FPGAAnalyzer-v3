#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <span>
#include <utility>
#include <vector>

namespace fpga::analysis::detail {
// Recovered representative semantics of 1802552b0 / 180a96390 / 1801d4f20.
// The caller supplies already sized SigBit-like keys and identifies constants.
// This does not elaborate HDL expressions or decide legal driver ownership.
template<class Bit>
class NativeSignalMap {
public:
    using Constant = std::function<bool(const Bit&)>;
    explicit NativeSignalMap(Constant constant=[](const Bit&){return false;})
        : constant_(std::move(constant)) {}

    void connect(const Bit& lhs,const Bit& rhs) {
        const auto left=root(intern(lhs)),right=root(intern(rhs));
        // Native connection code does not merge two constant representatives.
        // For a wire/constant pair its post-union fixup retains the constant.
        if(left==right||(constant_(bits_[left])&&constant_(bits_[right])))return;
        if(constant_(bits_[left]))parents_[right]=left;
        else parents_[left]=right;
    }
    bool connectAll(std::span<const Bit> lhs,std::span<const Bit> rhs) {
        // Adapter guard: native callers pass sized equal-length SigSpecs.
        if(lhs.size()!=rhs.size())return false;
        for(std::size_t i=0;i<lhs.size();++i)connect(lhs[i],rhs[i]);
        return true;
    }
    [[nodiscard]] Bit representative(const Bit& bit) const {
        const auto found=indices_.find(bit);
        return found==indices_.end()?bit:bits_[root(found->second)];
    }
    [[nodiscard]] std::size_t size()const{return bits_.size();}
private:
    Constant constant_;
    std::map<Bit,std::size_t> indices_;
    std::vector<Bit> bits_;
    mutable std::vector<std::size_t> parents_;
    std::size_t intern(const Bit& bit) {
        const auto [at,inserted]=indices_.emplace(bit,bits_.size());
        if(inserted){parents_.push_back(bits_.size());bits_.push_back(bit);}
        return at->second;
    }
    std::size_t root(std::size_t at)const {
        auto result=at;
        while(parents_[result]!=result)result=parents_[result];
        while(parents_[at]!=at){const auto next=parents_[at];parents_[at]=result;at=next;}
        return result;
    }
};
}
