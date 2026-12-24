#!/usr/bin/env bash
set -eu
work=$1
python3 port/compile_parts.py "$work" -march=btver2 -mno-sse4a -Ireferences/totk/runtime
parts=()
while read -r part; do parts+=("$work/${part%.c}.o"); done < "$work/parts.list"
clang-21 -O2 -march=btver2 -mno-sse4a -DIMAGE_DIR=\"$work/\" -Ireferences/totk/runtime -I"$work" port/init_probe.c port/check_init.c "${parts[@]}" -lm -o "$work/check"
if grep -q '^#define SDK_START 1' "$work/init_layout.h"; then
    if grep -q '^#define BULK_STAGE 1' "$work/init_layout.h"; then
        "$work/check" "PASS: UE 1080p startup"
    elif grep -q '^#define INPUT_STAGE 1' "$work/init_layout.h"; then
        "$work/check" "PASS: UE Npad setup"
    elif grep -q '^#define POOL_STAGE 1' "$work/init_layout.h"; then
        "$work/check" "PASS: UE worker restart"
    elif grep -q '^#define STREAM_STAGE 1' "$work/init_layout.h"; then
        "$work/check" "PASS: UE stereo mixer"
    elif grep -q '^#define MEDIA_STAGE 1' "$work/init_layout.h"; then
        "$work/check" "PASS: UE loading thread"
    elif grep -q '^#define AUDIO_STAGE 1' "$work/init_layout.h"; then
        "$work/check" "PASS: UE audio setup"
    elif grep -q '^#define ACCOUNT_STAGE 1' "$work/init_layout.h"; then
        "$work/check" "PASS: UE account and saves"
    elif grep -q '^#define ENGINE_COUNT 25u' "$work/init_layout.h"; then
        "$work/check" "PASS: UE flip and assets"
    elif grep -q '^#define ENGINE_COUNT 23u' "$work/init_layout.h"; then
        "$work/check" "PASS: UE startup clears"
    else
        "$work/check" "PASS: UE NVN bootstrap"
    fi
    clang-21 -O2 -march=btver2 -mno-sse4a -DIMAGE_DIR=\"$work/\" -Ireferences/totk/runtime -I"$work" port/test_regions.c "${parts[@]}" -lm -o "$work/test_regions"
    "$work/test_regions"
else
    "$work/check" "PASS: SDK read resource budget"
fi
