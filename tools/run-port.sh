#!/bin/bash
# Checks one hand-ported program in tests/ports. A file with `// expect-error: text`
# lines must be rejected with each text in its diagnostic lines; any other file is
# translated, compiled and run, and its output, trailing newlines included, compared
# with the .out file next to it. The program must exit 0, or the status that a
# `// exit: N` line gives. `// cxx-std: c++26` selects the Cpp1 standard (default
# c++23), and `// flags: -experiment=name` adds translator flags. Each of `flags`,
# `cxx-std` and `exit` may appear once. Each `#include "x.h2"` of a file beside the
# program, in it or in such a header, is translated with the same flags first,
# and the program's directory is searched for the other files it includes. Each
# `// link: x.tu.cpp2` line names another translation unit beside the program,
# translated with the same flags, with its headers, and linked into it. A narrowing
# conversion in braces, which the standard rejects and g++ only warns about, is an error.
# The flags -fno-exceptions and -fno-rtti, also abbreviated as -fno-e and -fno-r,
# are also the compiler's.
# usage: run-port.sh <cppfrontier> <c++ compiler> <cppfront include dir> <file.cpp2> <scratch dir>
set -u
bin=$(realpath "$1") cxx=$2 include=$(realpath "$3") source=$(realpath "$4") scratch=$5
name=$(basename "$source" .cpp2)
mkdir -p "$scratch"
setting() {
  local values
  mapfile -t values < <(sed -n "s|^[[:space:]]*// $1:[[:space:]]*||p" "$source")
  if (( ${#values[@]} > 1 )); then echo "more than one '// $1:' line" >&2; return 1; fi
  printf '%s' "${values[0]-}"
}
mapfile -t errors < <(sed -n 's|^[[:space:]]*// expect-error:[[:space:]]*||p' "$source")
mapfile -t links < <(sed -n 's|^[[:space:]]*// link:[[:space:]]*||p' "$source")
std=$(setting cxx-std) && flag_text=$(setting flags) && expected_exit=$(setting exit) || exit 1
read -ra flags <<< "$flag_text"
cxxflags=()
for flag in "${flags[@]}"; do
  bare=${flag#-}; bare=${bare#-}
  for full in fno-exceptions fno-rtti; do
    (( ${#bare} >= 5 )) && [[ $full == "$bare"* ]] && cxxflags+=("-$full")
  done
done
[[ ${expected_exit:=0} =~ ^[0-9]+$ ]] || { echo "invalid '// exit:' status '$expected_exit'"; exit 1; }
output=$(cd "$scratch" && timeout 30 "$bin" "${flags[@]}" "$source" -o "$name.cpp" 2>&1)
status=$?
if (( ${#errors[@]} )); then
  if (( status == 0 )); then echo "accepted, expected rejection:"; printf '  %s\n' "${errors[@]}"; exit 1; fi
  diagnostics=$(grep -E ': (error|warning): ' <<< "$output")
  for text in "${errors[@]}"; do
    [[ $diagnostics == *"$text"* ]] || { echo "missing diagnostic: $text"; echo "$output"; exit 1; }
  done
  exit 0
fi
(( status == 0 )) || { echo "translation failed:"; echo "$output"; exit 1; }
units=("$scratch/$name.cpp") pending=("$source") translated=()
for link in "${links[@]}"; do
  link=$(dirname "$source")/$link
  output=$(cd "$scratch" && timeout 30 "$bin" "${flags[@]}" "$link" 2>&1) ||
    { echo "translation of $link failed:"; echo "$output"; exit 1; }
  units+=("$scratch/$(basename "${link%2}")") pending+=("$link")
done
while (( ${#pending[@]} )); do
  file=${pending[0]} pending=("${pending[@]:1}")
  while read -r header; do
    header=$(dirname "$source")/$header
    [[ -f $header && " ${translated[*]-} " != *" $header "* ]] || continue
    translated+=("$header") pending+=("$header")
    output=$(cd "$scratch" && timeout 30 "$bin" "${flags[@]}" "$header" 2>&1) ||
      { echo "translation of $header failed:"; echo "$output"; exit 1; }
  done < <(sed -n 's|^[[:space:]]*#[[:space:]]*include[[:space:]]*"\([^"]*\.h2\)".*|\1|p' "$file")
done
timeout 120 "$cxx" "-std=${std:-c++23}" -Werror=narrowing "${cxxflags[@]}" -I "$include" -I "$(dirname "$source")" -o "$scratch/$name" "${units[@]}" 2>&1 ||
  { echo "Cpp1 compilation failed"; exit 1; }
expected=${source%.cpp2}.out
[[ -f $expected ]] || { echo "missing $expected"; exit 1; }
(cd "$scratch" && timeout 10 "./$name" > "$name.actual" 2>&1)
status=$?
cmp -s "$expected" "$scratch/$name.actual" ||
  { echo "output differs"; diff "$expected" "$scratch/$name.actual"; exit 1; }
(( status == expected_exit )) || { echo "exit status $status, expected $expected_exit"; exit 1; }
