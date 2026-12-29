#!/bin/bash
# Compares the open hwcomposer with the vendor one under qemu-arm.
# Usage: run.sh <android top>, see gralloc/tests/run.sh
TOP=$(cd "$1" && pwd)
OUT=$TOP/out/target/product/kyleproxx
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
find_mod() { find "$OUT/obj" -path "*/$1_intermediates/LINKED/*" -type f | head -1; }
cp "$(find_mod libuip_mock)" "$T/libuip.so"
cp "$(find_mod libhwc_env)" "$T/env.so"
cp "$(find_mod hwc_hawaii_difftest)" "$T/difftest"
cp "$(find_mod hwcomposer.hawaii)" "$T/open.so"
cp "$TOP/vendor/samsung/kyleproxx/proprietary/lib/hw/hwcomposer.hawaii.so" "$T/vendor.so"
rc=0
for c in 0 1 2 3 4 5 6 7 8 9; do
    for v in vendor open; do
        docker run --rm --security-opt seccomp=unconfined -v "$OUT/system:/system:ro" -v "$T:/t:ro" "${QEMU_IMAGE:-los14-qemu}" \
            timeout -k 5 60 qemu-arm-static -E LD_LIBRARY_PATH=/t:/system/lib -E LD_PRELOAD=/t/env.so /t/difftest /t/$v.so $c > "$T/$v.$c.log" 2> "$T/err" \
            || { echo "config $c $v: exit $?"; tail -n 3 "$T/$v.$c.log"; tail -n 3 "$T/err"; }
    done
    if cmp "$T/vendor.$c.log" "$T/open.$c.log" && tail -n 1 "$T/vendor.$c.log" | grep -q ^cases \
            && ! grep -q "UNEXPECTED\|?ptr" "$T/vendor.$c.log"; then
        echo "config $c: IDENTICAL, $(wc -l < "$T/open.$c.log") lines"
    else echo "config $c: FAILED"; rc=1; fi
done
[ -n "$KEEP" ] && cp "$T"/*.log "$KEEP"
exit $rc
