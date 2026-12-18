#!/bin/bash
# Use-after-move oracle for last-use moves. Translates, compiles with
# -fsanitize=address,undefined and runs the ports (tests/ports, with their
# headers and link units) and upstream's pure2-*/mixed-* regression tests,
# with the last-use moves of the generated Cpp1 poisoned (tools/poison-last-use.sed):
# `cpp2::move(x)` and `CPP2_FORWARD(x)` become the runtime's CPP2_POISON_LAST_USE_MOVES versions
# (runtime/README.md), which copy a class value to an object that is never
# destroyed and reset the source with its storage released, so a view,
# iterator, pointer or reference still into the source dangles or reads
# different content. A move of `that` or `*this`, which moves one member,
# `cpp2::move(that).m`, or is a special member function's own, a discard
# `_ = x;`, which moves nothing, and the forward of a temporary that
# lowering holds, `__cpp2_*`, stay plain. A program that passes unpoisoned
# (POISON=0, same sanitizers) and fails poisoned is a candidate; known false
# positives (a copy, reset or never-destroyed copy that the program
# observes, as a copy, destructor or live-count trace) are listed in $SKIP
# (default tools/poison-last-use.skip).
# usage: [CXX=compiler] [POISON=1] [FLAGS=translator flags] [JOBS=6] [OUT=dir]
#        [SKIP=file] tools/poison-last-use.sh [--cxx compiler] [ports|corpus|all|--fast|file.cpp2...]
# The compiler is --cxx, else $CXX, else clang++ when installed, else g++.
# `--fast` (the `poison-last-use` test) runs the ports named for last uses
# and holders, `*last_use*` and `*holder*`.
# Writes one line per program to $OUT/results.txt: `ok`, `fail` (output
# differs, a sanitizer report or a nonzero status; log in $OUT/logs/), `skip`
# (a failure listed in $SKIP) or `cfail`/`tfail` (compilation or translation
# fails); prints a summary. Upstream's `-error` tests, which do not run, are
# not selected. Fails unless each selected program's line is `ok` or `skip`,
# including when a program yields no line. Runs sharing an $OUT take turns
# (an flock on $OUT/lock).
args=()
while (( $# )); do
  case $1 in --cxx) CXX=$2; shift 2 ;; --cxx=*) CXX=${1#*=}; shift ;; *) args+=("$1"); shift ;; esac
done
set -- "${args[@]}"
[[ -n ${CXX:-} ]] || { CXX=g++; command -v clang++ > /dev/null && CXX=clang++; }
source "$(dirname "$0")/common.sh"
OUT=${OUT:-$REPO/build/poison}; mkdir -p "$OUT/bin" "$OUT/logs"; OUT=$(realpath "$OUT")
# One run at a time per $OUT: a second run waits for the first to finish.
exec 9> "$OUT/lock"
flock -n 9 || { echo "waiting for another run on $OUT" >&2; flock 9; }
export POISON=${POISON:-1} REAL_BIN=$BIN REAL_CXX=$CXX FLAGS=${FLAGS:-} POISON_SED=$REPO/tools/poison-last-use.sed
export ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1
unset PCH

# The translator with $FLAGS, whose output's last-use moves are poisoned.
cat > "$OUT/bin/translate" <<'EOF'
#!/bin/bash
out= prev=
for a; do [[ $prev == -o ]] && out=$a; [[ $a == *.cpp2 || $a == *.h2 ]] && in=$a; prev=$a; done
"$REAL_BIN" $FLAGS "$@" || exit
[[ $POISON == 1 ]] || exit 0
[[ -n $out ]] || out=$(basename "${in%2}")
[[ -f $out ]] && sed -i -f "$POISON_SED" "$out"
EOF
# The compiler with the sanitizers, and the poisoning runtime.
cat > "$OUT/bin/cxx" <<'EOF'
#!/bin/bash
poison=(); [[ $POISON == 1 ]] && poison=(-DCPP2_POISON_LAST_USE_MOVES)
exec $REAL_CXX "$@" "${poison[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer
EOF
chmod +x "$OUT/bin/translate" "$OUT/bin/cxx"
# The runtime header precompiled with these flags (tools/pch.sh), g++'s .gch or
# Clang's .pch, for the ports and each corpus script. Clang instantiates the
# header's templates in the .pch, which each compile otherwise redoes, and
# records no modification times: the key checks the headers' content, and Clang
# would otherwise reject the .pch once the stub below is rewritten, unchanged, on
# the next run.
version=$("$CXX" --version 2>/dev/null)
if [[ $version == *'Free Software Foundation'* || $version == *clang* ]]; then
  pch=gch extra=()
  [[ $version == *clang* ]] && pch=pch extra=(-fpch-instantiate-templates -Xclang -fno-pch-timestamp)
  export PCH=$OUT/pch/${CXX##*/}
  mkdir -p "$PCH"
  echo '#include "cpp2util.h"' > "$PCH/stub.h"
  builds=()
  for variant in "c++23|-std=c++23" "c++26|-std=c++26" "c++23-pthread|-std=c++23 -pthread" \
      "c++23-pthread-include-std|-std=c++23 -DCPP2_INCLUDE_STD=Yes -pthread"; do
    dir=$PCH/${variant%%|*}/cpp2util.h
    mkdir -p "$dir"
    echo '#include_next "cpp2util.h"' > "$dir/cpp2util.h"
    pch_build "$dir/cpp2util.h.$pch" "$OUT/bin/cxx" ${variant#*|} -Werror=narrowing -I "$RUNTIME" \
      "${extra[@]}" -x c++-header "$PCH/stub.h" &
    builds+=($!)
  done
  for build in "${builds[@]}"; do wait "$build" || exit 1; done
fi

port_name() { # file.cpp2
  local name; name=$(realpath --relative-to="$REPO/tests/ports" "$1"); echo "${name%.cpp2}"
}
port() { # file.cpp2
  local name; name=$(port_name "$1")
  local log=$OUT/logs/${name//\//-}.log scratch=$OUT/scratch/${name//\//-}
  bash "$REPO/tools/run-port.sh" --cxx "$OUT/bin/cxx" "$OUT/bin/translate" "$RUNTIME" "$1" "$scratch" > "$log" 2>&1
  local status=$? kind=ok
  if (( status )); then
    case $(head -1 "$log") in
      "translation"*) kind=tfail ;; "Cpp1 compilation failed"*) kind=cfail ;; *) kind=fail ;;
    esac
  else rm -f "$log"; fi
  echo "$kind port $name"
  rm -rf "$scratch"
}
export -f port port_name; export OUT REPO RUNTIME

files=() corpus=0
for arg in "${@:-all}"; do
  case $arg in
    ports|all) mapfile -t -O "${#files[@]}" files < <(find "$REPO/tests/ports" -name '*.cpp2' ! -name '*.tu.cpp2' |
                 xargs grep -L '^[[:space:]]*// expect-error:' | sort)
               [[ $arg == all ]] && corpus=1 ;;
    corpus) corpus=1 ;;
    --fast) mapfile -t -O "${#files[@]}" files < <(find "$REPO/tests/ports" \( -name '*last_use*.cpp2' \
                 -o -name '*holder*.cpp2' \) ! -name '*.tu.cpp2' | xargs grep -L '^[[:space:]]*// expect-error:' | sort) ;;
    *) files+=("$(realpath "$arg")") ;;
  esac
done
# $OUT/selected lists each program, as `port name` or `corpus name`.
: > "$OUT/results.txt"; : > "$OUT/selected"
if (( ${#files[@]} )); then
  printf '%s\n' "${files[@]}" | sort -u > "$OUT/list"
  while read -r file; do echo "port $(port_name "$file")"; done < "$OUT/list" >> "$OUT/selected"
  xargs -a "$OUT/list" -P "${JOBS:-6}" -I{} bash -c 'port {}' < /dev/null >> "$OUT/results.txt"
fi
if (( corpus )); then
  for check in pure2 mixed; do
    BIN=$OUT/bin/translate CXX=$OUT/bin/cxx JOBS=${JOBS:-6} OUT=$OUT/corpus-$check \
      REWRITTEN="pure2-last-use pure2-types-order-independence-and-nesting" \
      bash "$REPO/tools/corpus-$check.sh" < /dev/null > "$OUT/corpus-$check.txt" 2>&1
    for f in "$R/$check"-*.cpp2; do
      n=$(basename "$f" .cpp2)
      [[ $n == *-error ]] && continue
      echo "corpus $n" >> "$OUT/selected"
      result=$OUT/corpus-$check/$n.result
      [[ -f $result ]] && sed -e 's/:.*//' -e 's/^wrong /fail /' -e 's/ / corpus /' "$result" >> "$OUT/results.txt"
    done
    for f in "$OUT/corpus-$check"/*.execution; do [[ -f $f ]] && cp "$f" "$OUT/logs/"; done
  done
fi
SKIP=${SKIP-$REPO/tools/poison-last-use.skip}
if [[ -n $SKIP && -f $SKIP ]]; then
  awk 'NR == FNR { if ($1 != "" && $1 !~ /^#/) skipped[$1 " " $2]; next }
       $1 == "fail" && ($2 " " $3) in skipped { $1 = "skip" } 1' "$SKIP" "$OUT/results.txt" > "$OUT/results.tmp"
  mv "$OUT/results.tmp" "$OUT/results.txt"
fi
sort -k2 -o "$OUT/results.txt" "$OUT/results.txt"
missing=$(LC_ALL=C comm -23 <(LC_ALL=C sort -u "$OUT/selected") \
  <(cut -d' ' -f2- "$OUT/results.txt" | LC_ALL=C sort -u))
echo "$(wc -l < "$OUT/selected") programs: $(cut -d' ' -f1 "$OUT/results.txt" | sort | uniq -c | xargs)" \
  "(POISON=$POISON CXX=$CXX FLAGS=$FLAGS)"
[[ -z $missing ]] || { echo "no result:" $missing; exit 1; }
! grep -qv -e '^ok ' -e '^skip ' "$OUT/results.txt"
