#!/bin/bash
# Compares the open gralloc with the vendor one under qemu-arm.
# Usage: run.sh <android top>   (after building gralloc.hawaii, libuip_mock and
# gralloc_hawaii_difftest; needs a docker image with qemu-arm-static, $QEMU_IMAGE)
set -e
TOP=$(cd "$1" && pwd)
OUT=$TOP/out/target/product/kyleproxx
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
find_mod() { find "$OUT/obj" -path "*$1_intermediates/LINKED/*" -type f | head -1; }
cp "$(find_mod libuip_mock)" "$T/libuip.so"
cp "$(find_mod gralloc_hawaii_difftest)" "$T/difftest"
cp "$(find_mod gralloc.hawaii)" "$T/open.so"
cp "$TOP/vendor/samsung/kyleproxx/proprietary/lib/hw/gralloc.hawaii.so" "$T/vendor.so"
for v in vendor open; do
    timeout 900 docker run --rm --security-opt seccomp=unconfined -v "$OUT/system:/system:ro" -v "$T:/t:ro" \
        -e LD_LIBRARY_PATH=/t:/system/lib "${QEMU_IMAGE:-los14-qemu}" \
        qemu-arm-static /t/difftest /t/$v.so > "$T/$v.log" 2> "$T/$v.err" || { echo "$v: exit $?"; tail -n 3 "$T/$v.log"; tail -n 5 "$T/$v.err"; }
done
[ -n "$KEEP" ] && cp "$T"/*.log "$KEEP"
wc -l "$T"/*.log; tail -n 1 "$T/open.log"
if grep -q UNEXPECTED "$T"/*.log; then echo "unexpected libuip call"; exit 1; fi
tail -n 1 "$T/vendor.log" | grep -q ^cases
cmp "$T/vendor.log" "$T/open.log" && echo IDENTICAL
