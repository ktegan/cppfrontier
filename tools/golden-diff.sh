#!/bin/bash
# Translates every port and upstream corpus file with two translator binaries and
# reports the files whose output (.cpp/.h and diagnostics) differs. A refactor
# must report none. A binary that has `-translate-only` translates without
# Clang's check, so both sides compare the translator alone; CLANG=1 instead
# runs both binaries' default path, which adds Clang's diagnostics and the typed
# checks.
#
# usage: tools/golden-diff.sh BASE_BIN NEW_BIN [translator flags...]
#   e.g. tools/golden-diff.sh /tmp/base/cppfrontier build/cppfrontier -experiment=all
# Environment: UPSTREAM (default ../cppfront next to the repo), JOBS (default 8),
#   OUT (default ${TMPDIR:-/tmp}/golden-diff), CLANG (1 for the default path).
set -euo pipefail
[ $# -ge 2 ] || { sed -n '9,12p' "$0"; exit 2; }
repo=$(cd "$(dirname "$0")/.." && pwd)
base_bin=$(realpath "$1"); new_bin=$(realpath "$2"); shift 2
upstream=${UPSTREAM:-$repo/../cppfront}
out=${OUT:-${TMPDIR:-/tmp}/golden-diff}
rm -rf "$out"; mkdir -p "$out/base" "$out/new"

translate() {  # translate BIN DIR FILE FLAGS...
    local bin=$1 dir=$2 f=$3; shift 3
    local flags key ext=cpp
    flags=$(grep -m1 '^// flags:' "$f" | sed 's|^// flags:||' || true)
    key=$(echo "${f#"$repo"/}" | sed 's|/|__|g')
    [[ $f == *.h2 ]] && ext=h
    [[ ${CLANG-} == 1 ]] || ! "$bin" -help | grep -q -- -translate-only || flags="-translate-only $flags"
    # A relative `-I dir` or `-borrow-rules=file` is relative to the file's directory, as run-port.sh takes it.
    local args=() next=0 flag home
    home=$(dirname "$f")
    for flag in $flags; do
        if (( next )); then [[ $flag == /* ]] || flag=$home/$flag; next=0
        elif [[ $flag == -I ]]; then next=1
        elif [[ $flag == -I?* && ${flag#-I} != /* ]]; then flag=-I$home/${flag#-I}
        elif [[ $flag == -borrow-rules=* && ${flag#-borrow-rules=} != /* ]]; then
            flag=-borrow-rules=$home/${flag#-borrow-rules=}
        fi
        args+=("$flag")
    done
    (cd "$dir" && timeout 60 "$bin" "${args[@]}" "$@" -clean-cpp1 "$f" -o "$key.$ext" \
        > "$key.log" 2>&1 < /dev/null || echo "exit $?" >> "$key.log")
}
export -f translate; export repo

{ find "$repo/tests/ports" \( -name '*.cpp2' -o -name '*.h2' \)
  find "$upstream/regression-tests" -maxdepth 1 \( -name '*.cpp2' -o -name '*.h2' \); } | sort > "$out/files"
for side in base new; do
    bin=$base_bin; [ $side = new ] && bin=$new_bin
    xargs -a "$out/files" -P "${JOBS:-8}" -I{} bash -c 'translate "$@"' _ "$bin" "$out/$side" {} "$@"
done
# The logs name the output path, which is the same on both sides.
if diff -rq "$out/base" "$out/new" > "$out/differences"; then
    echo "golden-diff: no differences in $(wc -l < "$out/files") files"
else
    sed "s|$out/||g" "$out/differences"
    echo "golden-diff: $(wc -l < "$out/differences") differing outputs; see diff -r $out/base $out/new"
    exit 1
fi
