#!/bin/bash
# build_variant.sh NAME [PATCH.py ...]: cpeed_itch against a copy of include/ with the patches applied in order
set -e
name=$1; shift; d=variants/$name; rm -rf $d; mkdir -p $d/inc; cp -r include/cpeed $d/inc/
for p in "$@"; do python3 "exp/p/$p" $d/inc/cpeed/itch/book.hpp; done
g++ -std=c++20 -O3 -DNDEBUG -DCPEED_HAVE_ZLIB -I$d/inc -o $d/cpeed_itch apps/cpeed_itch.cpp -lz
echo "built $name: $*"
