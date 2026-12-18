#!/bin/bash
# Use-after-move and sanitizer check of upstream's own Cpp2 sources as
# cppfrontier translates them (tools/self-host.sh): source/reflect.h2, the
# metafunction library, include/cpp2regex.h2 and include/cpp2taylor.h2.
# Builds upstream's cppfront.cpp with -O1 -g -fsanitize=address,undefined
# -D_GLIBCXX_DEBUG in one directory per side under $OUT:
#   ref     upstream's checked-in headers (the reference), their UFCS calls
#           curried for cppfrontier's runtime (tools/curry-ufcs.pl);
#   plain   the three files translated by cppfrontier, as self-host.sh
#           rewrites them (self_host_rewrite in tools/common.sh);
#   poison  the same with the last-use moves poisoned (tools/poison-last-use.sh,
#           tools/poison-last-use.sed, -DCPP2_POISON_LAST_USE_MOVES);
#   owning  as poison, translated with -experiment=owning-last-use.
# The poison side's headers have no #line directives, and it builds cppfront
# and the programs below with --coverage: $OUT/moves.txt lists each line of the
# three files with poisoned moves, `file:line runs moves`.
# 1. Each side translates upstream's regression corpus (with upstream's harness
#    options), every port of tests/ports that applies a metafunction (`@name`),
#    and the three .h2 files themselves; each side's Cpp1 and messages must
#    equal ref's, but for what differs between correct builds: a sanitizer
#    report's details, the source location and function of a runtime error or
#    contract violation, and the numbers of invented template parameters
#    ($OUT/diff-<side>.txt).
# 2. The regression tests and ports whose Cpp1, as ref translates them,
#    includes cpp2regex.h or cpp2taylor.h, their UFCS calls curried, are
#    compiled with the same sanitizers against each side's include/ and run;
#    each side must print what ref prints, so normalized, with its exit status
#    ($OUT/wrong-<side>.txt). Ref's own differences from the expected results
#    of the corpus checks or the port's .out are listed too.
# Every side uses cppfrontier's runtime/cpp2util.h.
# Ref's differences and sanitizer reports are upstream's and do not fail the
# check; any other side's sanitizer report that ref does not give does
# ($OUT/sanitizers.txt lists all, $OUT/sanitized.txt those).
# usage: [SIDES="ref plain poison owning"] [OUT=dir] [JOBS=4] [BUILD_JOBS=2] [CXX=g++]
#        [KEEP="sides"] tools/self-host-poison.sh
# KEEP names sides whose earlier build in $OUT is reused, such as ref. A build
# takes about 5 minutes and 5 GB of memory; BUILD_JOBS run at once. The whole
# check takes about an hour at JOBS=4.
source "$(dirname "$0")/common.sh"
OUT=${OUT:-$REPO/build/corpus/self-host-poison}; mkdir -p "$OUT"; OUT=$(realpath "$OUT"); cd "$OUT" || exit 1
JOBS=${JOBS:-4} BUILD_JOBS=${BUILD_JOBS:-2}
SIDES=${SIDES:-ref plain poison owning}
[[ " $SIDES " == *" ref "* ]] || { echo "SIDES must include ref"; exit 1; }
SAN="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -D_GLIBCXX_DEBUG -pthread"
export ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
ulimit -c 0
BUILD=$(for side in $SIDES; do [[ " ${KEEP:-} " == *" $side "* && -x $side/cppfront ]] || echo $side; done)
rm -rf $BUILD out norm run programs diff-*.txt wrong*.txt moves.txt sanitize*.txt
for side in $BUILD; do
  mkdir -p "$side"; cp -r "$UPSTREAM/source" "$UPSTREAM/include" "$side/"
  cp "$RUNTIME/cpp2util.h" "$side/include/"
  if [ "$side" = ref ]; then
    for h in source/reflect.h include/cpp2regex.h include/cpp2taylor.h; do
      perl "$REPO/tools/curry-ufcs.pl" < "$UPSTREAM/$h" > "$side/$h"
    done
    continue
  fi
  self_host_rewrite "$side/include" || exit 1
  flags=(); [ "$side" = owning ] && flags=(-experiment=owning-last-use)
  for h2 in source/reflect.h2 include/cpp2regex.h2 include/cpp2taylor.h2; do
    if ! (cd "$side/$(dirname $h2)" && timeout 60 "$BIN" -translate-only "${flags[@]}" "$(basename $h2)" \
          -o "$(basename "${h2%2}")") > "$side/translate.txt" 2>&1; then
      cat "$side/translate.txt"; echo "cppfrontier fails to translate $h2"; exit 1
    fi
    [ "$side" = plain ] || sed -i -f "$REPO/tools/poison-last-use.sed" "$side/${h2%2}"
    [ "$side" = poison ] && sed -i '/^#line /d' "$side/${h2%2}"
  done
done

# Builds each side, $BUILD_JOBS at a time.
build() { # side
  local extra=()
  [[ $1 == poison || $1 == owning ]] && extra=(-DCPP2_POISON_LAST_USE_MOVES)
  [[ $1 == poison ]] && extra+=(--coverage)
  (cd "$1" && timeout 1800 $CXX -std=c++20 $SAN "${extra[@]}" source/cppfront.cpp -o cppfront \
     > build.txt 2>&1; echo $? > status)
}
export -f build; export CXX SAN
printf '%s\n' $BUILD | xargs -r -P "$BUILD_JOBS" -I{} bash -c 'build {}'
for side in $BUILD; do
  [ "$(cat $side/status)" = 0 ] || { grep -m5 error $side/build.txt; echo "$side build fails"; exit 1; }
done
find . -maxdepth 2 -name '*.gcda' -delete

# The inputs, as `name directory file options`, the file without .cpp2.
{
  for f in "$R"/*.cpp2; do
    n=$(basename "$f" .cpp2); opt=""; [[ $n == pure2* ]] && opt="-p -include-std"
    echo "$n $R $n${opt:+ $opt}"  # xargs -L continues a line that ends in a blank
  done
  find "$REPO/tests/ports" -name '*.cpp2' | xargs grep -l '@[A-Za-z_]' | sort | while read -r f; do
    n=$(realpath --relative-to="$REPO/tests/ports" "${f%.cpp2}")
    echo "port-${n//\//-} $(dirname "$f") $(basename "$f" .cpp2)"
  done
} > inputs.txt
# Translates one input with every side. A poisoned side is slower than ref
# (a big regex takes minutes with --coverage), so the timeout is generous.
translate() { # name dir file options
  local n=$1 dir=$2 file=$3.cpp2 side; shift 3
  for side in $SIDES; do
    (cd "$dir" && timeout 900 "$OUT/$side/cppfront" "$file" -o "$OUT/out/$side/$n.cpp" "$@") \
      > "$OUT/out/$side/$n.output" 2>&1
    echo "status $?" >> "$OUT/out/$side/$n.output"
  done
}
export -f translate; export OUT SIDES
for side in $SIDES; do mkdir -p "out/$side"; done
xargs -P "$JOBS" -L1 bash -c 'translate "$@"' _ < inputs.txt
# Each side translates the three files; the output name and directory appear in the header.
boot() { # side
  local h2
  for h2 in source/reflect.h2 include/cpp2regex.h2 include/cpp2taylor.h2; do
    mkdir -p "$OUT/out/$1/boot/$(dirname $h2)"; cp "$UPSTREAM/$h2" "$OUT/out/$1/boot/$h2"
    (cd "$OUT/out/$1/boot/$(dirname $h2)" && timeout 1800 "$OUT/$1/cppfront" "$(basename $h2)") \
      > "$OUT/out/$1/boot/$h2.output" 2>&1
    echo "status $?" >> "$OUT/out/$1/boot/$h2.output"
    cmp -s "$OUT/out/$1/boot/${h2%2}" "$UPSTREAM/${h2%2}" ||
      echo "bootstrap differs: ${h2%2}" >> "$OUT/out/$1/boot.txt"
  done
}
export -f boot; export UPSTREAM
printf '%s\n' $SIDES | xargs -P "$JOBS" -I{} bash -c 'boot {}'
# A message without what differs between correct builds: a sanitizer report
# keeps only its kind, a runtime error or contract violation loses its source
# location and function, and a template's invented parameter its number.
normalize() { # side < message
  awk '/^==[0-9]+==ERROR: AddressSanitizer: / { print "AddressSanitizer:", $3; skip = 1; next }
       skip && !/^status / { next } { skip = 0; print }' |
    sed -E -e '/^ +#[0-9]+ 0x/d' -e 's/0x[0-9a-f]+/0x/g' -e "s|$OUT/$1/|$OUT/SIDE/|g" \
      -e 's/[^ ]*\.h2?:[0-9]+:[0-9]+: runtime error/LOCATION: runtime error/' \
      -e 's/^(SUMMARY: [A-Za-z]+: [a-z-]+) .*/\1/' \
      -e 's/[^ ]*\.h2?\([0-9]+\) .*: ([A-Za-z ]*violation)/LOCATION: \1/' -e 's/auto:[0-9]+/auto:N/g'
}
export -f normalize
for side in $SIDES; do
  mkdir -p norm/$side; cp -r out/$side/. norm/$side/
  find norm/$side -name '*.output' | while read -r f; do
    normalize $side < "$f" > "$f.n" && mv "$f.n" "$f"
  done
done
for side in $SIDES; do
  [ "$side" = ref ] && continue
  diff -r norm/ref norm/$side > diff-$side.txt
done

# Each regression test and port that uses the regex or autodiff runtime, as ref translates it.
program() { # name
  grep -q '^status 0$' "$OUT/out/ref/$1.output" &&
    grep -q 'cpp2regex.h\|cpp2taylor.h' "$OUT/out/ref/$1.cpp" &&
    perl "$REPO/tools/curry-ufcs.pl" < "$OUT/out/ref/$1.cpp" > "$OUT/programs/$1.cpp" && echo "$1"
}
# Runs one with each side's headers.
run() { # name
  local n=$1 dir status side include expected
  if [[ $n == port-* ]]; then
    expected=$(awk -v n="$n" '$1 == n { print $2 "/" $3 ".out" }' "$OUT/inputs.txt")
  else expected=$(expected_execution "$n" "$RESULTS"); fi
  for side in ref ${SIDES//ref/}; do
    dir=$OUT/run/$side/$n; mkdir -p "$dir"
    local extra=(); [[ $side == poison || $side == owning ]] && extra=(-DCPP2_POISON_LAST_USE_MOVES)
    [[ $side == poison ]] && extra+=(--coverage)
    if ! (cd "$dir" && timeout 600 $CXX -std=c++23 $SAN "${extra[@]}" \
          -I"$OUT/$side/include" -x c++ "$OUT/programs/$n.cpp" -o test.exe > cc 2>&1); then
      echo "$side $n: compile: $(grep -m1 error "$dir/cc")"; [ $side = ref ] && return; continue
    fi
    (cd "$dir" && timeout 300 ./test.exe > execution 2>&1; echo "status $?" >> execution)
    normalize $side < "$dir/execution" > "$dir/execution.norm"
    if [ $side = ref ]; then
      [ -f "$expected" ] && ! diff -q <(sed -E 's/auto:[0-9]+/auto:N/g' "$expected") \
        <(sed -E -e '$d' -e 's/auto:[0-9]+/auto:N/g' "$dir/execution") > /dev/null &&
        echo "ref $n: output differs from $expected"
    elif ! cmp -s "$OUT/run/ref/$n/execution.norm" "$dir/execution.norm"; then
      echo "$side $n: output differs from ref's: $(tail -1 "$dir/execution")"
    fi
    [[ $side == poison ]] && (cd "$dir" && gcov *.gcda > /dev/null 2>&1; find . -name '*.gcov' \
      ! -name cpp2regex.h.gcov ! -name cpp2taylor.h.gcov -delete)
    rm -f "$dir/test.exe"
  done
}
export -f program run expected_execution; export CXX RESULTS R REPO
mkdir -p programs
cut -d' ' -f1 inputs.txt | xargs -P "$JOBS" -I{} bash -c 'program {}' | sort > runs.txt
xargs -P "$JOBS" -I{} bash -c 'run {}' < runs.txt | sort > wrong.txt
for side in $SIDES; do grep "^$side " wrong.txt > wrong-$side.txt; done
# The sanitizer reports of the sides other than ref where ref has none.
grep -l 'ERROR: AddressSanitizer\|runtime error:' -r out run | sort > sanitizers.txt
grep -v '^[a-z]*/ref/' sanitizers.txt | while read -r f; do
  side=${f#*/}; side=${side%%/*}
  grep -qx "${f/\/$side\//\/ref\/}" sanitizers.txt || echo "$f"
done > sanitized.txt

# How often each line with poisoned moves ran, in cppfront and in the programs.
if [[ " $SIDES " == *" poison "* ]]; then
  (cd poison && timeout 900 gcov cppfront.gcda > /dev/null 2>&1)
  for h in reflect.h cpp2regex.h cpp2taylor.h; do
    find poison run/poison -name "$h.gcov" -print0 | xargs -0 -r awk -v h=$h -F: '
      /poison_move\(|POISON_FORWARD\(/ { c = $1; gsub(/[ *]/, "", c); runs[$2 + 0] += (c ~ /^[0-9]+$/ ? c : 0)
        n = $0; moves[$2 + 0] = gsub(/poison_move\(|POISON_FORWARD\(/, "", n) }
      END { for (l in moves) print h ":" l, runs[l], moves[l] }' | sort -t: -k2n
  done > moves.txt
  awk '{ split($1, f, ":"); m[f[1]] += $3; if ($2 > 0) r[f[1]] += $3 }
       END { for (h in m) print "poisoned moves in " h ": " m[h] ", run: " r[h] + 0 }' moves.txt
fi

echo "inputs: $(wc -l < inputs.txt), programs run: $(wc -l < runs.txt) per side"
fail=0
for side in $SIDES; do
  [ "$side" = ref ] && d=0 || d=$(grep -c '^diff\|^Only' diff-$side.txt)
  echo "$side: differing: $d, wrong runs: $(wc -l < wrong-$side.txt)," \
    "bootstrap: $( [ -s out/$side/boot.txt ] && echo differs || echo same)," \
    "sanitizer reports: $(grep -c "/$side/" sanitizers.txt), not ref's: $(grep -c "/$side/" sanitized.txt)"
  [ "$side" = ref ] && continue
  if (( d )) || [ -s wrong-$side.txt ] || [ -s out/$side/boot.txt ] || grep -q "/$side/" sanitized.txt; then
    fail=1
  fi
done
exit $fail
