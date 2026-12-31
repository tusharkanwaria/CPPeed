import sys
p=sys.argv[1]; s=open(p).read()
a='''        if (!levels_.empty()) __builtin_prefetch(&levels_.back(), 1, 3);'''
b='''        const std::size_t n = levels_.size();
        if (n) __builtin_prefetch(&levels_[n - 1], 1, 3);
        if (n > 4) __builtin_prefetch(&levels_[n - 5], 1, 3);
        if (n > 8) __builtin_prefetch(&levels_[n - 9], 1, 3);
        if (n > 12) __builtin_prefetch(&levels_[n - 13], 1, 3);'''
assert a in s; s=s.replace(a,b); open(p,'w').write(s)
