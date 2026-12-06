#!/bin/sh
# Build and run the host tests.  Plain cc, no framework: the project has no build
# system to hook into and adding one to test two files is a bigger change than
# the code under test.
set -e
cd "$(dirname "$0")/.."
CC=${HOST_CC:-cc}
OUT=${TMPDIR:-/tmp}/blre-tests
mkdir -p "$OUT"

echo "  CC    tests/test_sysroot.c -> $OUT/test_sysroot"
$CC -O1 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
    -o "$OUT/test_sysroot" src/sysroot.c tests/test_sysroot.c

echo "  CC    tests/test_sparse.c -> $OUT/test_sparse"
$CC -O1 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
    -o "$OUT/test_sparse" src/sparse.c tests/test_sparse.c

echo "  CC    tests/test_expand.c -> $OUT/test_expand"
$CC -O1 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
    -o "$OUT/test_expand" src/sparse.c tests/test_expand.c

"$OUT/test_sysroot"
"$OUT/test_sparse"
"$OUT/test_expand"
