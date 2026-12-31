# Branchless count over the last 8 levels instead of a scan that stops at the answer.
import sys
p=sys.argv[1]
s=open(p).read()
a='''    std::size_t lower(std::uint32_t k) const {
        std::size_t hi = levels_.size();
        for (int s = 0; s < kLinear && hi > 0; ++s, --hi)
            if (key(levels_[hi - 1].price) < k) return hi;'''
b='''    std::size_t lower(std::uint32_t k) const {
        std::size_t hi = levels_.size();
        if (hi >= kLinear && key(levels_[hi - kLinear].price) < k) {
            // The answer is among the last kLinear levels: count them without branching
            // (where the scan would stop is unpredictable, and a mispredict costs more
            // than the extra compares).
            std::size_t c = hi - kLinear + 1;
            for (std::size_t j = hi - kLinear + 1; j < hi; ++j) c += key(levels_[j].price) < k;
            return c;
        }
        for (int s = 0; s < kLinear && hi > 0; ++s, --hi)
            if (key(levels_[hi - 1].price) < k) return hi;'''
assert a in s; s=s.replace(a,b); open(p,'w').write(s)
