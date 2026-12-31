#!/bin/bash
# build_variant.sh NAME PATCH.py|none: cpeed_itch against a patched copy of include/ -> variants/NAME/cpeed_itch
set -e
name=$1; patch=$2; d=variants/$name; rm -rf $d; mkdir -p $d/inc; cp -r include/cpeed $d/inc/
[ "$patch" != none ] && python3 $patch $d/inc/cpeed/itch/book.hpp
g++ -std=c++20 -O3 -DNDEBUG -DCPEED_HAVE_ZLIB -I$d/inc -o $d/cpeed_itch apps/cpeed_itch.cpp -lz
echo "built $name"
