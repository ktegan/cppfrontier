#!/bin/bash
# Checks one hand-ported program in tests/ports. A file with `// expect-error: text`
# lines must be rejected with each text in its diagnostic lines; any other file is
# translated, compiled and run, and its output, trailing newlines included, compared
# with the .out file next to it. The program must exit 0, or the status that a
# `// exit: N` line gives. `// cxx-std: c++26` selects the Cpp1 standard (default
# c++23), and `// flags: -experiment=name` adds translator flags. Each of `flags`,
# `cxx-std` and `exit` may appear once. Each `.h2` header that the program reads,
# as the dependency file the translator writes lists, is translated with the same
# flags first, to the same path under the scratch directory as under the program's
# directory, which is searched for the other files it includes; a header outside
# that directory is an error. Each include directory flag, `-I dir`, is relative to
# the program's directory, and its mirror is searched too; so is the file of each
# `-borrow-rules=file`. Each `// link: x.tu.cpp2`
# line names another translation unit by its path from the program's directory,
# translated with the same flags, with its headers, and linked into it. A narrowing
# conversion in braces, which the standard rejects and g++ only warns about, is an error.
# The translator compiles and links the program itself (`-exe`) with its in-process
# Clang. With `--cxx compiler`, it translates without Clang (`-translate-only`) and
# the external compiler compiles the program instead: the flags -fno-exceptions and
# -fno-rtti, also abbreviated as -fno-e and -fno-r, are also the compiler's, and the
# compiler uses the precompiled runtime headers in $PCH where they apply (tools/pch.sh).
# Each `// expect-warning: text` line names a text that a warning line of the
# in-process translation must hold, of a rejected file or of one that runs; with
# `--cxx` they are not checked.
# A port with `// errors-from: clang` expects errors that only the in-process Clang
# check reports, from the typed checks; with `--cxx` it must translate without them.
# A port with `// decided-by: clang` compiles only as Clang's decision round lowers
# it; with `--cxx` it must translate, and is not compiled.
# usage: run-port.sh [--cxx <c++ compiler>] <cppfrontier> <cppfront include dir> <file.cpp2> <scratch dir>
set -u
source "$(dirname "${BASH_SOURCE[0]}")/pch.sh"
cxx=
[[ ${1-} == --cxx ]] && { cxx=$2; shift 2; }
bin=$(realpath "$1") include=$(realpath "$2") source=$(realpath "$3") scratch=$4
name=$(basename "$source" .cpp2)
mkdir -p "$scratch"
setting() {
  local values
  mapfile -t values < <(sed -n "s|^[[:space:]]*// $1:[[:space:]]*||p" "$source")
  if (( ${#values[@]} > 1 )); then echo "more than one '// $1:' line" >&2; return 1; fi
  printf '%s' "${values[0]-}"
}
mapfile -t errors < <(sed -n 's|^[[:space:]]*// expect-error:[[:space:]]*||p' "$source")
mapfile -t warnings < <(sed -n 's|^[[:space:]]*// expect-warning:[[:space:]]*||p' "$source")
mapfile -t links < <(sed -n 's|^[[:space:]]*// link:[[:space:]]*||p' "$source")
std=$(setting cxx-std) && flag_text=$(setting flags) && expected_exit=$(setting exit) &&
  errors_from=$(setting errors-from) && decided_by=$(setting decided-by) || exit 1
[[ -z $errors_from || $errors_from == clang ]] || { echo "invalid '// errors-from:' '$errors_from'"; exit 1; }
[[ -z $decided_by || $decided_by == clang ]] || { echo "invalid '// decided-by:' '$decided_by'"; exit 1; }
read -ra flags <<< "$flag_text"
cxxflags=()
for flag in "${flags[@]}"; do
  bare=${flag#-}; bare=${bare#-}
  for full in fno-exceptions fno-rtti; do
    (( ${#bare} >= 5 )) && [[ $full == "$bare"* ]] && cxxflags+=("-$full")
  done
done
# An include directory, `-I dir` or `-Idir`, is relative to the program's directory; the
# compiler searches the headers translated from it under the scratch directory.
args=() includes=() dir_next=0
for flag in "${flags[@]}"; do
  if (( dir_next )); then dir=$flag dir_next=0
  elif [[ $flag == -I ]]; then dir_next=1; continue
  elif [[ $flag == -I?* ]]; then dir=${flag#-I}
  elif [[ $flag == -borrow-rules=* ]]; then
    rules=${flag#-borrow-rules=}
    [[ $rules == /* ]] || rules=$(dirname "$source")/$rules
    args+=("-borrow-rules=$rules"); continue
  else args+=("$flag"); continue
  fi
  [[ $dir == /* ]] || dir=$(dirname "$source")/$dir
  args+=(-I "$dir")
  includes+=(-I "$scratch/$(realpath -m --relative-to="$(dirname "$source")" "$dir")")
done
flags=("${args[@]}")
[[ ${expected_exit:=0} =~ ^[0-9]+$ ]] || { echo "invalid '// exit:' status '$expected_exit'"; exit 1; }
if [[ -z $cxx ]]; then
  flags+=("-std=${std:-c++23}")
else
  flags+=(-translate-only)
fi
if [[ -n $cxx && ( -n $errors_from || -n $decided_by ) ]]; then
  output=$(cd "$scratch" && timeout 30 "$bin" "${flags[@]}" "$source" -o "$name.cpp" 2>&1) ||
    { echo "rejected without Clang:"; echo "$output"; exit 1; }
  exit 0
fi
# Each `// expect-warning:` text must be on a warning line of `$output`.
check_warnings() {
  [[ -n $cxx ]] && return
  local text warned
  warned=$(grep -E ': warning: ' <<< "$output")
  for text in "${warnings[@]}"; do
    [[ $warned == *"$text"* ]] || { echo "missing warning: $text"; echo "$output"; exit 1; }
  done
}
# A program with expected errors is only translated (and, in process, checked by Clang).
if (( ${#errors[@]} )); then
  output=$(cd "$scratch" && timeout 30 "$bin" "${flags[@]}" "$source" -o "$name.cpp" 2>&1)
  status=$?
  if (( status == 0 )); then echo "accepted, expected rejection:"; printf '  %s\n' "${errors[@]}"; exit 1; fi
  diagnostics=$(grep -E ': (error|warning): ' <<< "$output")
  for text in "${errors[@]}"; do
    [[ $diagnostics == *"$text"* ]] || { echo "missing diagnostic: $text"; echo "$output"; exit 1; }
  done
  check_warnings
  exit 0
fi
# Runs the program and compares its output and exit status with the expected ones.
run_program() {
  expected=${source%.cpp2}.out
  [[ -f $expected ]] || { echo "missing $expected"; exit 1; }
  (cd "$scratch" && timeout 10 "./$name" > "$name.actual" 2>&1)
  status=$?
  cmp -s "$expected" "$scratch/$name.actual" ||
    { echo "output differs"; diff "$expected" "$scratch/$name.actual"; exit 1; }
  (( status == expected_exit )) || { echo "exit status $status, expected $expected_exit"; exit 1; }
  exit 0
}
if [[ -z $cxx ]]; then
  sources=("$source")
  for link in "${links[@]}"; do sources+=("$(dirname "$source")/$link"); done
  output=$(cd "$scratch" && timeout 120 "$bin" "${flags[@]}" -exe "$name" "${sources[@]}" 2>&1) ||
    { echo "compilation failed:"; echo "$output"; exit 1; }
  check_warnings
  run_program
fi
output=$(cd "$scratch" && timeout 30 "$bin" "${flags[@]}" "$source" -o "$name.cpp" -MF "$name.d" 2>&1) ||
  { echo "translation failed:"; echo "$output"; exit 1; }
units=("$scratch/$name.cpp") depends=("$scratch/$name.d") translated=()
for link in "${links[@]}"; do
  link=$(dirname "$source")/$link
  unit=$(basename "${link%2}")
  output=$(cd "$scratch" && timeout 30 "$bin" "${flags[@]}" "$link" -MF "$unit.d" 2>&1) ||
    { echo "translation of $link failed:"; echo "$output"; exit 1; }
  units+=("$scratch/$unit") depends+=("$scratch/$unit.d")
done
# The headers are the targets of the empty rules.
while read -r header; do
  [[ " ${translated[*]-} " != *" $header "* ]] || continue
  translated+=("$header")
  relative=$(realpath -m --relative-to="$(dirname "$source")" "$header")
  [[ $relative != ../* ]] ||
    { echo "the header $header is outside the program's directory, which the scratch directory mirrors"; exit 1; }
  mkdir -p "$scratch/$(dirname "$relative")"
  output=$(cd "$scratch" && timeout 30 "$bin" "${flags[@]}" "$header" -o "${relative%2}" 2>&1) ||
    { echo "translation of $header failed:"; echo "$output"; exit 1; }
done < <(sed -n 's|^\(.*[^\\ ]\):$|\1|p' "${depends[@]}" | sed 's|\\\(.\)|\1|g')
pch=()
(( ${#cxxflags[@]} )) || read -ra pch <<< "$(pch_flags "${std:-c++23}" "$include" "${units[@]}")"
timeout 120 "$cxx" "${pch[@]}" "-std=${std:-c++23}" -Werror=narrowing "${cxxflags[@]}" -I "$include" -I "$(dirname "$source")" "${includes[@]}" -o "$scratch/$name" "${units[@]}" 2>&1 ||
  { echo "Cpp1 compilation failed"; exit 1; }
run_program
