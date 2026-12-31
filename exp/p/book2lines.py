# Book aligned to 64 bytes; the first stage prefetches both of its lines.
import sys
p = sys.argv[1]; s = open(p).read()
a = 'struct Book {\n'; assert a in s; s = s.replace(a, 'struct alignas(64) Book {\n')
a = '''        __builtin_prefetch(&books_[sys::load_be16(m + 1)], 0, 3);'''
assert a in s
s = s.replace(a, '''        const Book* bk = &books_[sys::load_be16(m + 1)];
        __builtin_prefetch(bk, 0, 3);
        __builtin_prefetch(reinterpret_cast<const char*>(bk) + 64, 0, 3);''')
open(p, 'w').write(s)
