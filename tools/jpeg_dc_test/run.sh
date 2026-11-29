#!/usr/bin/env bash
# Host test for the DC-only luma JPEG decoder (src/jpeg_dc_luma.cpp).
#   tools/jpeg_dc_test/run.sh            accuracy + fuzz under ASan/UBSan, plus the
#                                        person-detection crop/resize test
#   tools/jpeg_dc_test/run.sh bench      also an -O2 speed run
# Optional: TJPGD_DIR=<dir with tjpgd.c and tjpgd.h (ChaN TJpgDec R0.01x, as in
# esp32-camera's target/ directory)> adds a tjpgd 1/8 decode to the speed run for a
# ratio. tjpgd is not vendored here.
# Needs python3 + Pillow (sample generation) and g++.
set -euo pipefail
cd "$(dirname "$0")"
ROOT=../..
OUT=out
mkdir -p "$OUT"
python3 gen_samples.py "$OUT"

CXX=${CXX:-g++}
SRC="jpeg_dc_test.cpp $ROOT/src/jpeg_dc_luma.cpp"
$CXX -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
     -fno-omit-frame-pointer -Wall -Wextra -I"$ROOT/include" $SRC -o "$OUT/test_asan"
"$OUT/test_asan" "$OUT" "${FUZZ_ROUNDS:-3000}"

# Person-detection input preparation (crop/resize/stretch, include/person_preprocess.h).
$CXX -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
     -fno-omit-frame-pointer -Wall -Wextra -I"$ROOT/include" preprocess_test.cpp -o "$OUT/preprocess_asan"
"$OUT/preprocess_asan"

if [[ "${1:-}" == "bench" ]]; then
    EXTRA=()
    if [[ -n "${TJPGD_DIR:-}" ]]; then
        cc -O2 -w -c -I"$TJPGD_DIR" "$TJPGD_DIR/tjpgd.c" -o "$OUT/tjpgd.o"
        EXTRA=(-DWITH_TJPGD -I"$TJPGD_DIR" "$OUT/tjpgd.o")
    fi
    $CXX -std=c++17 -O2 -I"$ROOT/include" $SRC "${EXTRA[@]}" -o "$OUT/test_bench"
    "$OUT/test_bench" "$OUT" 0 bench
fi
