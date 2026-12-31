# The ladder as it was before the SIMD search (tests/reference/itch_ladder_v1.hpp).
import sys
p = sys.argv[1]; s = open(p).read()
old = open('tests/reference/itch_ladder_v1.hpp').read()
blk = old[old.index('template <bool Bid>\nclass LadderV1 {'):old.index('}  // namespace itch_v1')].replace('class LadderV1 {', 'class Ladder {')
start = s.index('// One allocation per ladder side:'); end = s.index('struct Book {')
open(p, 'w').write(s[:start] + blk + '\n' + s[end:])
