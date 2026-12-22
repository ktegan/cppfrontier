#!/bin/bash
# Checks what upstream cppfront does with the ports that say so. A port states it in
# its header with lines of one of these kinds:
#   // upstream-output: line     the program prints exactly these lines and exits 0
#   // upstream-error: text      cppfront reports a diagnostic that holds the text
#   // upstream-cpp1-error: text g++ rejects cppfront's Cpp1 with a message that holds the text
#   // upstream-failure: text    the program exits with another status and prints the text
# The program is translated with the port's `// flags:`, with the .h2 headers that it
# includes and its `// link:` units, compiled for its `// cxx-std:` with the address and
# undefined behavior sanitizers, and run. Every port in tests/ports/upstream must have
# such lines.
# usage: [UPSTREAM_BIN=...] [JOBS=...] [OUT=...] upstream-ports.sh [port.cpp2 ...]
set -u
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
OUT=${OUT:-$REPO/build/upstream-ports}
mkdir -p "$OUT"; OUT=$(realpath "$OUT")
if [ -z "${UPSTREAM_BIN:-}" ]; then
  UPSTREAM_BIN=$OUT/upstream-cppfront
  [ "$UPSTREAM_BIN" -nt "$UPSTREAM/source/to_cpp1.h" ] ||
    "$CXX" -std=c++20 -O1 "$UPSTREAM/source/cppfront.cpp" -o "$UPSTREAM_BIN" || exit 1
fi
UPSTREAM_BIN=$(realpath "$UPSTREAM_BIN")
FLAGS="-Werror=narrowing -fsanitize=address,undefined"
PCH=$OUT/pch
for std in c++23 c++26; do
  dir=$PCH/$std/cpp2util.h
  mkdir -p "$dir"
  echo '#include_next "cpp2util.h"' > "$dir/cpp2util.h"
  pch_build "$dir/cpp2util.h.gch" "$CXX" "-std=$std" $FLAGS -x c++-header "$dir/cpp2util.h" \
    -I "$UPSTREAM/include" 2> /dev/null &
done
wait
export UPSTREAM UPSTREAM_BIN CXX OUT FLAGS PCH REPO

check_port() {
  local source=$1 name scratch kind= std output status unit header
  source "$REPO/tools/pch.sh"
  name=${source#"$REPO/tests/ports/"}; name=${name%.cpp2}
  scratch=$OUT/${name//\//-}
  fail() { echo "FAIL $name: $1"; [ -n "${2-}" ] && head -c 1500 <<< "$2" | sed 's/^/    /'; return 1; }
  lines() { sed -n "s|^// $1:\( \(.*\)\)\{0,1\}$|\2|p" "$source"; }
  mapfile -t kind < <(sed -n 's|^// upstream-\([a-z0-9-]*\):.*|\1|p' "$source" | sort -u)
  (( ${#kind[@]} == 1 )) || { fail "needs '// upstream-...:' lines of one kind"; return; }
  local expected; expected=$(lines "upstream-$kind")
  std=$(lines cxx-std); std=${std:-c++23}
  read -ra flags <<< "$(lines flags)"
  rm -rf "$scratch"; mkdir -p "$scratch"
  holds() { local text; while IFS= read -r text; do [[ $1 == *"$text"* ]] || return 1; done <<< "$expected"; }

  # The units, and the headers that they include, at their paths from the port's directory.
  local dir; dir=$(dirname "$source")
  local files=("$(basename "$source")") units=()
  mapfile -t -O 1 files < <(lines link)
  output=
  for (( i = 0; i < ${#files[@]}; ++i )); do
    unit=${files[i]}
    # cppfront writes a file into its working directory too, so it runs on a copy.
    mkdir -p "$scratch/$(dirname "$unit")" && cp "$dir/$unit" "$scratch/$unit"
    if ! output+=$(cd "$scratch" && timeout 60 "$UPSTREAM_BIN" "${flags[@]}" "$unit" -o "${unit%2}" 2>&1) ||
        [[ $output == *": error: "* ]]; then
      [[ $kind == error ]] || { fail "cppfront rejects it" "$output"; return; }
      holds "$output" || { fail "cppfront reports something else" "$output"; return; }
      rm -rf "$scratch"; return 0
    fi
    [[ $unit == *.h2 ]] || units+=("$scratch/${unit%2}")
    while read -r header; do
      header=$(realpath -m --relative-to="$dir" "$dir/$(dirname "$unit")/$header")
      [[ " ${files[*]} " == *" $header "* ]] || files+=("$header")
    done < <(sed -n 's|^#include "\(.*\.h2\)".*|\1|p' "$dir/$unit")
  done
  [[ $kind != error ]] || { fail "cppfront accepts it"; return; }

  local pch=(); read -ra pch <<< "$(pch_flags "$std" "$UPSTREAM/include" "${units[@]}")"
  output=$(timeout 180 "$CXX" "${pch[@]}" "-std=$std" $FLAGS -I "$UPSTREAM/include" -I "$dir" "${units[@]}" \
    -o "$scratch/program" 2>&1)
  status=$?
  if [[ $kind == cpp1-error ]]; then
    (( status )) || { fail "g++ accepts its Cpp1"; return; }
    holds "$(grep 'error: ' <<< "$output")" || { fail "g++ reports something else" "$(grep 'error: ' <<< "$output")"; return; }
    rm -rf "$scratch"; return 0
  fi
  (( status == 0 )) || { fail "g++ rejects its Cpp1" "$(grep 'error: ' <<< "$output")"; return; }
  output=$(cd "$scratch" && UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=detect_leaks=0 timeout 20 ./program 2>&1)
  status=$?
  if [[ $kind == failure ]]; then
    (( status )) || { fail "it exits 0" "$output"; return; }
    holds "$output" || { fail "it fails otherwise" "$output"; return; }
  elif [[ $kind == output ]]; then
    (( status == 0 )) || { fail "it exits with status $status" "$output"; return; }
    [[ $output == "$expected" ]] || { fail "it prints" "$output"; return; }
  else
    fail "unknown kind 'upstream-$kind'"; return
  fi
  rm -rf "$scratch"
}
export -f check_port

if (( $# )); then ports=(); for port; do ports+=("$(realpath "$port")"); done
else
  mapfile -t ports < <({ ls "$REPO"/tests/ports/upstream/*.cpp2; grep -rl --include=*.cpp2 '^// upstream-[a-z0-9-]*:' "$REPO/tests/ports"; } |
    grep -v '\.tu\.cpp2$' | sort -u)
fi
printf '%s\0' "${ports[@]}" | xargs -0 -P "${JOBS:-6}" -I{} bash -c 'check_port "$1"' _ {} | tee "$OUT/results"
failed=$(grep -c '^FAIL' "$OUT/results")
echo "${#ports[@]} ports, $failed not as stated"
(( failed == 0 ))
