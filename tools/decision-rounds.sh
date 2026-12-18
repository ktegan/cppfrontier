#!/usr/bin/env bash
# decision-rounds.sh <cppfrontier> [port.cpp2...]: compiles each port (all of
# tests/ports by default) with Clang, with its `// flags:` and `// cxx-std:`,
# and reports those whose decision round took more than one parse, then the
# share of them among the ports that compiled, and the mean time per port.
# Ports that do not compile are counted apart. With EXPECT, a list of ports
# relative to tests/ports, fails unless exactly those took more than one
# parse; an entry `port:N` also fails unless that port took exactly N parses.
# JOBS sets the parallelism (default 6); RESULTS names a file to keep
# each port's line in (`<parses> <ms> <kept unmoved> <made mutable> <port>`,
# or `failed <ms> <port>`).
set -uo pipefail
bin=$(realpath "$1") && shift
root=$(cd "$(dirname "$0")/.." && pwd)
if (( $# )); then ports=("$@")
else mapfile -t ports < <(find "$root/tests/ports" -name '*.cpp2' | sort); fi
scratch=$(mktemp -d) && trap 'rm -rf "$scratch"' EXIT
one() {
  local source=$1 scratch=$2 bin=$3 flags std output status parses unmoved made time
  flags=$(sed -n 's|^[[:space:]]*// flags:[[:space:]]*||p' "$source" | head -1)
  std=$(sed -n 's|^[[:space:]]*// cxx-std:[[:space:]]*||p' "$source" | head -1)
  read -ra flags <<< "$flags"
  output=$(cd "$(dirname "$source")" && timeout 60 "$bin" -verbose "${flags[@]}" "-std=${std:-c++23}" \
    "$source" -o "$scratch/$(md5sum <<< "$source" | cut -c1-16).cpp" 2>&1)
  status=$?
  parses=$(sed -n 's|^   Clang \([0-9]*\) parse.*|\1|p' <<< "$output")
  unmoved=$(sed -n 's|.*, \([0-9]*\) last uses\{0,1\} kept unmoved.*|\1|p' <<< "$output")
  made=$(sed -n 's|.*, \([0-9]*\) function expressions\{0,1\} made mutable|\1|p' <<< "$output")
  time=$(sed -n 's|^   Time  \([0-9,]*\) ms|\1|p' <<< "$output" | tr -d ,)
  if (( status != 0 )) || [[ -z $parses ]]; then echo "failed ${time:-0} $source"
  else echo "$parses $time $unmoved ${made:-0} $source"; fi
}
export -f one
printf '%s\n' "${ports[@]}" | xargs -P "${JOBS:-6}" -I{} bash -c 'one "$@"' _ {} "$scratch" "$bin" |
  sort -k5 > "$scratch/results"
[[ -n ${RESULTS:-} ]] && cp "$scratch/results" "$RESULTS"
awk '
  $1 == "failed" { failed++; next }
  { ports++; time += $2
    if ($1 > 1) { more++; print "  " $1 " parses, " $3 " kept unmoved, " $4 " made mutable: " $5 } }
  END {
    printf "%d of %d compiled ports took more than one parse (%.2f%%); %d did not compile\n",
      more, ports, ports ? 100 * more / ports : 0, failed
    printf "mean time per compiled port: %.0f ms\n", ports ? time / ports : 0
  }' "$scratch/results"
if [[ -n ${EXPECT:-} ]]; then
  found=$(awk '$1 != "failed" && $1 > 1 { print $5 }' "$scratch/results" | sed "s|^$root/tests/ports/||" | sort)
  expected=$(tr ' ' '\n' <<< "$EXPECT" | sed '/^$/d; s|:[0-9]*$||' | sort)
  [[ $found == "$expected" ]] || { echo "expected more than one parse for exactly:"; echo "$expected"; exit 1; }
  for counted in $(tr ' ' '\n' <<< "$EXPECT" | grep ':[0-9]*$'); do
    parses=$(awk -v port="$root/tests/ports/${counted%:*}" '$5 == port { print $1 }' "$scratch/results")
    [[ $parses == "${counted##*:}" ]] || { echo "expected ${counted##*:} parses for ${counted%:*}, got $parses"; exit 1; }
  done
fi
