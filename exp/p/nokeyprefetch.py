# SIMD ladder without prefetching the key line (the level line only).
import sys
p = sys.argv[1]; s = open(p).read()
a = '''        __builtin_prefetch(&store_.keys()[n - 1], 0, 3);\n'''
assert a in s; open(p, 'w').write(s.replace(a, ''))
