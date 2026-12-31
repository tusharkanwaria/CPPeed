# Prefetch the top N lines (4 levels each) of both ladders in the second stage. N from LADDER_LINES (default 4).
import sys, os
p = sys.argv[1]; s = open(p).read()
n = int(os.environ.get('LADDER_LINES', '4'))
a = '''        if (!levels_.empty()) __builtin_prefetch(&levels_.back(), 1, 3);'''
b = '        const std::size_t n = levels_.size();\n' + '\n'.join(
    f'        if (n > {4 * k}) __builtin_prefetch(&levels_[n - {4 * k + 1}], 1, 3);' for k in range(n))
assert a in s; open(p, 'w').write(s.replace(a, b))
