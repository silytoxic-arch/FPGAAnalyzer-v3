#include "analysis/native_comparison_bits.h"
#include <iostream>
using fpga::analysis::detail::nativeComparisonBits;
using Bits=std::vector<std::int64_t>;
int main() {
    int checks=0,failures=0;
    const auto check=[&](bool ok){++checks;if(!ok){++failures;if(failures<5)std::cerr<<"comparison mismatch\n";}};
    for(unsigned width=1;width<=6;++width)for(int a=0;a<(1<<width);++a)for(int b=0;b<(1<<width);++b) {
        Bits left(width),right(width);for(unsigned i=0;i<width;++i){left[i]=(a>>i)&1;right[i]=(b>>i)&1;}
        for(bool sign:{false,true}) {
            const int x=sign&&(a&(1<<(width-1)))?a-(1<<width):a;
            const int y=sign&&(b&(1<<(width-1)))?b-(1<<width):b;
            const bool expected[]={x<y,x<=y,x>y,x>=y,x==y,x!=y,x==y,x!=y};
            unsigned i=0;
            for(auto op:{"<","<=",">",">=","==","!=","===","!=="}) {
                Bits out(8,0);out[0]=expected[i++];
                check(nativeComparisonBits(left,right,op,sign,8)==std::optional<Bits>(out));
            }
        }
    }
    // Ordinary equality is a four-state per-bit equality followed by AND.
    // This independent table preserves known mismatches after unknown bits.
    const int eq[4][4]={{1,0,2,2},{0,1,2,2},{2,2,2,2},{2,2,2,2}};
    const int andTable[3][3]={{0,0,0},{0,1,2},{0,2,2}};
    for(unsigned width=1;width<=3;++width)for(unsigned a=0;a<(1U<<(2*width));++a)for(unsigned b=0;b<(1U<<(2*width));++b) {
        Bits left(width),right(width);auto x=a,y=b;int equal=1;bool exact=true,unknown=false;
        for(unsigned i=0;i<width;++i){left[i]=x&3;right[i]=y&3;x>>=2;y>>=2;
            equal=andTable[equal][eq[left[i]][right[i]]];exact&=left[i]==right[i];unknown|=left[i]>1||right[i]>1;}
        for(auto op:{"==","!=","===","!=="}) {
            const std::string_view name=op;auto expected=name.size()==3?static_cast<int>(exact):equal;
            if(name.front()=='!'&&expected<2)expected^=1;
            Bits out(4,0);out[0]=expected;check(nativeComparisonBits(left,right,name,true,4)==std::optional<Bits>(out));
        }
        if(unknown)for(auto op:{"<","<=",">",">="}) {
            Bits out(4,0);out[0]=2;check(nativeComparisonBits(left,right,op,true,4)==std::optional<Bits>(out));
        }
    }
    // Sa=4 is an internal state; source case-equality admission is not implied.
    check((*nativeComparisonBits({4},{4},"===",false,1))[0]==1);
    check((*nativeComparisonBits({4},{3},"===",false,1))[0]==0);
    check((*nativeComparisonBits({4,0},{4,1},"==",false,1))[0]==0);
    check((*nativeComparisonBits({4},{4},"==",false,1))[0]==2);
    check(!nativeComparisonBits({}, {},"==",false,1));
    check(!nativeComparisonBits({0},{0,1},"==",false,1));
    check(!nativeComparisonBits({5},{0},"==",false,1));
    check(!nativeComparisonBits({0},{-1},"==",false,1));
    check(!nativeComparisonBits({0},{0},"==?",false,1));
    check(!nativeComparisonBits({0},{0},"==",false,0));
    check(!nativeComparisonBits(Bits(4097),Bits(4097),"==",false,1));
    std::cout<<checks<<" checks, "<<failures<<" failures\n";return failures?1:0;
}
