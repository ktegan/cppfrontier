# Precompiled headers for the Cpp1 that the tests compile: CMakeLists.txt builds
# g++'s $PCH/<variant>/<header>/<header>.gch, for each set of compiler flags that
# the tests use, beside a file <header> that includes the next one of that name, so
# that a later #include of it finds the original; poison-last-use.sh builds its own
# there, a .gch for g++ or a .pch for Clang.
# pch_flags <variant> <runtime dir> <file.cpp>... prints the compiler flags, to
# precede any -I, that use variant $1's precompiled header for the Cpp1 files:
# nothing unless each file's first line other than a #line directive includes the
# same header, and its .gch or .pch is newer than every header in runtime dir $2.
# Clang's .pch is included before the file (-include-pch), whose #include of the
# header then finds its include guard defined.
pch_flags() {
  local variant=$1 runtime=$2 file line name dir= gch header
  shift 2
  [[ -n ${PCH:-} && -d $PCH/$variant ]] || return 0
  for file; do
    line=$(grep -m1 -v -e '^$' -e '^#line ' "$file")
    [[ $line =~ ^\#include\ (\"([^\"/]+)\"|\<([^\>/]+)\>)$ ]] || return 0
    name=${BASH_REMATCH[2]}${BASH_REMATCH[3]}
    [[ -z $dir || $dir == "$PCH/$variant/$name" ]] || return 0
    dir=$PCH/$variant/$name
  done
  [[ -n $dir ]] || return 0
  gch=$dir/$name.gch
  [[ -f $gch ]] || gch=$dir/$name.pch
  [[ -f $gch ]] || return 0
  for header in "$runtime"/*.h; do [[ $gch -nt $header ]] || return 0; done
  if [[ $gch == *.pch ]]; then echo "-include-pch $gch"; else echo "-I$dir -Winvalid-pch"; fi
}

# pch_build <file.gch|file.pch> <compiler> <args>...: compiles a precompiled
# header with the command `<compiler> <args> -o <file>`, unless <file>.key records
# the same compiler version, the same command and the same preprocessed header,
# which covers every header it includes and every macro; a current one is marked
# newer than the runtime headers, for pch_flags.
pch_build() {
  local gch=$1 key; shift
  key=$( { "$1" --version; printf '%s\n' "$*"; "$@" -E; } | sha256sum) || return 1
  if [[ -f $gch && $(cat "$gch.key" 2>/dev/null) == "$key" ]]; then touch "$gch"; return 0; fi
  rm -f "$gch.key"
  "$@" -o "$gch.tmp" && mv "$gch.tmp" "$gch" && echo "$key" > "$gch.key"
}
