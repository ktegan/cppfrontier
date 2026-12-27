#!/bin/bash
# Checks that the runtime patches reproduce the runtime headers: upstream's
# include/cpp2util.h with runtime/upstream.patch and then
# runtime/experiments.patch applied is runtime/cpp2util.h, and its
# include/cpp2regex.h with runtime/regex.patch applied is runtime/cpp2regex.h,
# and so for cpp2taylor.h with runtime/taylor.patch (runtime/README.md).
# usage: [UPSTREAM=...] [OUT=...] tools/runtime-patches.sh
source "$(dirname "$0")/common.sh"
OUT=${OUT:-$REPO/build/corpus/runtime-patches}
rm -rf "$OUT"; mkdir -p "$OUT/include" || exit 1
cp "$UPSTREAM/include/cpp2util.h" "$UPSTREAM/include/cpp2regex.h" "$UPSTREAM/include/cpp2taylor.h" "$OUT/include/" || exit 1
status=0
check() { # header patch...
    local header=$1; shift
    for patch in "$@"; do
        if ! (cd "$OUT" && patch -s -p1 < "$RUNTIME/$patch"); then
            echo "runtime/$patch does not apply"; status=1; return
        fi
    done
    if ! cmp -s "$OUT/include/$header" "$RUNTIME/$header"; then
        echo "runtime/$header differs from upstream's with $* applied:"
        diff -u "$OUT/include/$header" "$RUNTIME/$header" | head -40
        status=1
    fi
}
check cpp2util.h upstream.patch experiments.patch
check cpp2regex.h regex.patch
check cpp2taylor.h taylor.patch
exit $status
