#!/bin/bash
# Compile the Cpp1 generated for the corpus with warnings and sanitizers, run it,
# and compare its output. The corpus is upstream's pure2-* and mixed-* regression
# tests (expected output from $RESULTS, as corpus-pure2.sh) and tests/ports/**
# (expected output from the .out file, as run-port.sh); *-error tests and
# expect-error ports are skipped.
# usage: [CXX=g++] [STDLIB=libc++] [WERROR=1] [OPT=-O0 -g1] [OUT=...] [JOBS=...] [UPSTREAM_BIN=...]
#          tools/strict-compile.sh [--fast | --matrix | --unit | file.cpp2...]
#   (default)  every program, compiled with $CXX.
#   --fast     the FAST subset below with -Werror (the strict-compile ctest).
#   --matrix   every program with g++ and with each Clang on PATH (clang++, clang++-N),
#              once per major version, each also with libc++ when it is installed, and
#              then --unit; each run writes to $OUT/<compiler>-<major>[-libc++]. A libc++
#              run compares with upstream's clang-19-c++23-libcpp results. It fails when
#              no Clang is installed, unless NO_CLANG=1.
#   --unit     the unit tests (build/cppfrontier-tests, $TESTS), with every program
#              they compile built by $CXX with these flags; see "Unit tests" below.
# Each program is compiled with -Wall -Wextra -Wpedantic, -fsanitize=address,undefined
# and -D_GLIBCXX_ASSERTIONS, and run with sanitizer reports logged under its directory.
# $OUT/<name>.result says ok, tfail (translation), cfail (compilation), wrong (output
# or exit status) or sanitizer (a report, or a library assertion); failing programs
# keep their directory. A warning is "new" unless upstream's Cpp1 for the same program
# (translated by $UPSTREAM_BIN, compiled with the same flags) has a warning with the
# same message, in the same header for a header; otherwise it is "upstream". New
# warnings are noted when upstream rejects the program or its Cpp1 does not compile.
# Warnings are listed in $OUT/warnings.txt. Exits with status 1 on a failing program
# or a new warning that is not in KNOWN.
# $RESULTS may name several result directories; the output must match one. With
# clang and libstdc++, function signatures print as in upstream's clang results and
# library output as in its gcc results.
GIVEN_RESULTS=${RESULTS:-}
if [ -z "$GIVEN_RESULTS" ] && [[ $(basename "${CXX:-g++}") == clang* ]] && [ "${STDLIB:-}" != libc++ ]; then
  RESULTS="clang-19-c++23-libcpp gcc-14-c++2b"
fi
source "$(dirname "$0")/common.sh"
OUT=${OUT:-$REPO/build/corpus/strict-$(basename "$CXX")${STDLIB:+-$STDLIB}}

# Programs checked by --fast: one per main feature area, all warning-free.
FAST="pure2-hello pure2-types-basics pure2-types-inheritance pure2-types-ordering-via-meta-functions
  pure2-bugfix-for-memberwise-base-assignment pure2-inspect-fallback-with-variant-any-optional
  pure2-contracts pure2-bounds-safety-span pure2-union mixed-parameter-passing mixed-bounds-check
  mixed-string-interpolation ports/basics/hello ports/language/condition_bindings
  ports/experiments/comprehension ports/safety/nonnegative_literal_comparisons"

# Known results, one per line: "<name> <kind>[ <compiler>]: <reason>", where the kind
# is tfail, cfail, wrong, sanitizer, or a new warning's flag (-Wname, or "warning"
# for one without a flag). An entry with a compiler applies to the compilers whose
# name starts with it. Programs that test violations on purpose (contract, bounds
# and null checks) print upstream's output without a sanitizer report.
KNOWN=$(cat << 'EOF'
ports/syntax/postfix_star_template_arguments cfail g++: g++ -fsanitize=undefined rejects comparing an inline variable's address with null in a constant expression
ports/compiletime/pack-index-last-use -Wunused-but-set-variable g++: g++ 15 does not count a pack index, `xs...[n]`, as a use of the constant `n`
mixed-string-interpolation -Wdeprecated-declarations: user text: a type with no conversion to text, converted on purpose
ports/language/interpolation_conversions -Wdeprecated-declarations: user text: a type with no conversion to text, converted on purpose
pure2-type-constraints -Wunused-parameter: user text: `r` is unused; upstream's requires clause names it
ports/compiletime/concept-order -Wunused-parameter: user text: an unused named parameter
ports/compiletime/concept-overloads -Wunused-parameter: user text: an unused named parameter
ports/compiletime/constraint-overloads -Wunused-parameter: user text: an unused named parameter
ports/compiletime/dependent-type-marker -Wunused-parameter: user text: an unused named parameter
ports/experiments/trait_same_name -Wunused-parameter: user text: an unused named parameter
ports/experiments/trait_external_types -Wunused-parameter: user text: an unused named parameter
ports/language/function_type_returns -Wunused-parameter: user text: an unused named parameter
ports/language/requires_parameters -Wunused-parameter: user text: an unused named parameter
ports/language/autodiff_passive_loops -Wunused-variable: user text: an unused loop parameter `i`
ports/safety/checked_arithmetic_wrapping warning g++: user text: an unsuffixed literal above INT64_MAX
ports/safety/checked_arithmetic_wrapping -Wimplicitly-unsigned-literal clang++: user text: an unsuffixed literal above INT64_MAX
ports/language/assignment_early_return -Wself-assign-overloaded clang++: user text: `c = c;` tests self-assignment
ports/syntax/mixed_cpp1_forms -Wtautological-compare clang++: user text: `green == Color::green` compares an enumerator with itself
ports/compiletime/constexpr_member_reads_constant cfail clang++: Clang does not evaluate a class template's static constant defined after the class in a constant expression
ports/language/constant_before_nested_type cfail clang++: Clang does not evaluate a class template's static constant defined after the class in a constant expression
ports/language/enum_constants cfail clang++: Clang does not evaluate a class template's static constant defined after the class in a constant expression
ports/language/nested_type_constants cfail clang++: Clang does not evaluate a class template's static constant defined after the class in a constant expression
ports/language/nested_type_order cfail clang++: Clang loses a member template's default template argument, given where it is first declared, when it instantiates a use
ports/language/qualified_member_call cfail clang++: Clang rejects a qualified call of a static member function in a lambda's requires clause when the name also finds a non-static one
ports/language/postcondition_handler_throws wrong clang++: Clang does not destroy a returned object when a local's destructor throws (CWG2176)
ports/safety/division_check_location wrong clang++: the line of a macro invocation that spans lines is unspecified, and Clang reports its last line
mixed-postexpression-with-capture -Wsign-compare: user text: a postcondition compares a `length()` with the signed literal `5`
ports/compiletime/fold-operators -Wunused-value: user text: a discarded fold
ports/language/call_argument_last_use -Wunused-parameter: user text: an unused named parameter
ports/experiments/type_operators_metafunctions -Wunused-parameter: user text: an unused named parameter
ports/language/is_type_subject_default -Wunused-parameter: user text: a parameter named only in a default argument
ports/language/is_type_subject_requires -Wunused-parameter: user text: an unused named parameter
ports/language/statement_parameter_last_use -Wunused-parameter: user text: an unused named parameter
ports/language/throw_body -Wunused-parameter: user text: an unused named parameter
ports/programs/event_bus -Wunused-parameter: user text: an unused named parameter
ports/programs/mixed_scheduler -Wunused-parameter: user text: an unused named parameter
ports/language/loop_jumps_nested -Wunused-variable: user text: an unused loop parameter
ports/language/loop_label_reuse -Wunused-variable: user text: an unused loop parameter
ports/language/inspect_value_lambda_members -Wunused-private-field clang++: user text: an unused member
ports/language/metafunction_nesting -Wmissing-braces clang++: user text: `(4)` is grouping, so the member's braces are elided
ports/language/condition_bindings_templates -Wmissing-field-initializers: `as` initializes an aggregate as `C{x}`, as upstream's does
ports/language/patterns_templates -Wmissing-field-initializers: `as` initializes an aggregate as `C{x}`, as upstream's does
ports/language/move_this_inspect -Wsign-compare: user text: `is 5` compares an unsigned subject with a signed value, as `==` does
ports/language/unchecked_subscript_calls -Wsign-compare: user text: `is 3` compares an unsigned subject with a signed value, as `==` does
ports/compiletime/constexpr-deferred -Wignored-qualifiers: user text: a `const int` named return value
ports/language/concept_constant_order -Wunused-parameter: user text: an unused named parameter
ports/language/function_expression_entry_captures_after_pre -Wtautological-compare: user text: `v == v`
ports/language/that_whole_captures -Wunused-lambda-capture clang++: `this` is captured for a member name whose object is not known
ports/language/ufcs_cpp1_base -Wunused-lambda-capture clang++: `this` is captured where a base not declared here may declare the name
ports/language/autodiff_declared_functions -Wunused-but-set-variable clang++: @autodiff's reverse mode declares an adjoint for each temporary, as upstream's does
ports/language/autodiff_reverse_calls -Wunused-but-set-variable clang++: @autodiff's reverse mode declares an adjoint for each temporary, as upstream's does
ports/language/autodiff_reopened_namespace -Wunused-but-set-variable clang++: @autodiff's reverse mode declares an adjoint for each temporary, as upstream's does
ports/language/autodiff_file_scope -Wunused-variable: @autodiff's reverse mode declares an adjoint for each temporary, as upstream's does
ports/language/autodiff_reverse_branches -Wunused-variable: @autodiff's reverse mode declares an adjoint for each temporary, as upstream's does
ports/language/autodiff_reverse_blocks -Wunused-variable: @autodiff's reverse mode declares an adjoint for each local of a block in its primal pass
ports/language/autodiff_passive_returns -Wunused-parameter: a passive return value's derivative reads no derivative of a parameter
ports/language/autodiff_block_scopes -Wunused-variable: @autodiff's reverse mode declares an adjoint for each local of a block in its primal pass
ports/language/autodiff_type_copies -Wunused-but-set-variable clang++: @autodiff's reverse mode declares an adjoint for each temporary, as upstream's does
ports/language/autodiff_ufcs_calls -Wunused-but-set-variable clang++: @autodiff's reverse mode declares an adjoint for each temporary, as upstream's does
ports/language/interface_bases -Wdefaulted-function-deleted clang++: an interface's defaulted protected copy and move members are deleted where its base `lock` has none
ports/language/pack_captures -Wunused-lambda-capture clang++: user text: a captured pack that only `sizeof...` reads
ports/language/pack_captures -Wunused-result: user text: a comma fold discards all but its last result
ports/safety/checked_arithmetic_captures -Wself-assign clang++: user text: `x = x;`
ports/safety/checked_arithmetic_captures -Wunused-parameter: user text: an unused named parameter
ports/experiments/defer_contract_groups -Wunused-parameter: user text: an unused named parameter
ports/language/contract_group_reads -Wunused-parameter: user text: an unused named parameter
ports/experiments/linear_default_constructor -Wpessimizing-move: user text: `(move Box<long>())` moves a temporary
pure2-last-use -Wunused-variable: user text: `min_value` is unused
ports/language/autodiff_file_scope -Wunused-parameter: @autodiff gives a member's derivative a `this_d` parameter, as upstream's does
ports/compiletime/concept-constrained-type -Wunused-parameter: user text: an unused named parameter
ports/compiletime/requires-unchecked -Wunused-parameter: user text: an unused named parameter
ports/experiments/delegate_signature_names -Wunused-parameter: user text: an unused named parameter
ports/experiments/type_operators -Wunused-parameter: user text: an unused named parameter
ports/language/constrained_forward -Wunused-parameter: user text: an unused named parameter
ports/experiments/trait_pattern_plugins -Wunused-parameter: user text: an unused named parameter
ports/experiments/trait_pattern_state -Wunused-parameter: user text: an unused named parameter
ports/experiments/trait_provided -Wunused-parameter: user text: an unused named parameter
ports/experiments/trait_anonymous_namespace -Wunneeded-internal-declaration clang++: @impl's `__cpp2_implements` for a type in an anonymous namespace is named only in unevaluated expressions
ports/experiments/trait_parameter_passing -Wunused-parameter: user text: an unused named parameter, and @trait's archetype names an `out` parameter, as Cpp2 requires, that its body does not set
ports/language/pack_capture_ranges -Wsign-compare: user text: `is 2` compares an unsigned subject with a signed value, as `==` does
ports/language/autodiff_reverse_shadows -Wunused-variable: @autodiff's reverse mode declares an adjoint for each local, as upstream's does
ports/language/autodiff_default_arguments -Wunused-but-set-variable clang++: @autodiff's reverse mode declares an adjoint for each temporary, as upstream's does
ports/experiments/newtype_list_underlying -Wdefaulted-function-deleted clang++: @newtype's defaulted `<=>` is deleted where its underlying type, `std::vector<std::any>`, has none
ports/language/pointer_forms cfail g++: g++ -fsanitize=undefined rejects comparing an inline variable's address with null in a constant expression
ports/language/empty_call_template_argument cfail clang++-20: Clang 20 rejects the out-of-line definition of a member of a class template with a pack of class-type values
ports/safety/sequenced_increment -Wsequence-point g++: g++ does not apply C++17's order to the operands of `<<` or of an assignment
ports/experiments/delegate_anonymous_namespace -Wsubobject-linkage g++: g++ takes a class in the file a `#line` names for one in a header
ports/experiments/delegate_anonymous_namespace -Wunused-function g++: @delegate's forwarding functions that name a type in an anonymous namespace have internal linkage, and the program calls only some
ports/language/virtual_destructor -Wdefaulted-function-deleted clang++: a `@cpp1_rule_of_zero` type's virtual destructor comes with defaulted copies, which its `std::unique_ptr` member deletes
ports/language/interpolation_ranges -Wdeprecated-declarations: user text: a range of values with no conversion to text, converted on purpose
ports/compiletime/deduced-return-order -Wignored-qualifiers clang++: user text: a `const _` return type
ports/language/converting_unassignable_member -Wunused-private-field clang++: user text: an unused member
ports/language/owned_address_returns -Wnon-c-typedef-for-linkage clang++: user text: a Cpp1 `typedef struct { ... }` with a member initializer
pure2-enum -Wunused-but-set-variable g++: user text: `x4` is unused; upstream's braced initializer hides it from g++
pure2-last-use -Wunused-but-set-variable g++: user text: `min_value` is unused
pure2-last-use -Wunused-parameter: user text: `size` is unused; upstream's `CPP2_UFCS_MOVE(size)` names it
ports/programs/handle_arena -Wunused-but-set-variable g++: user text: `d` is unused
ports/experiments/trait_header -Wunused-parameter: user text: an unused named parameter
ports/language/base_assigned_one_value -Wunused-parameter: user text: an unused named parameter
ports/language/decltype_signature_order -Wunused-parameter: user text: an unused named parameter
ports/language/function_type_packs -Wunused-parameter: user text: an unused named parameter
ports/language/is_predicate_any -Wunused-parameter: user text: an unused named parameter
ports/language/marked_type_parameters -Wunused-parameter: user text: an unused named parameter
ports/language/skipped_base_default -Wunused-parameter: user text: an unused named parameter
ports/language/template_conversion_assignment -Wunused-parameter: user text: an unused named parameter
ports/language/template_signature_template_calls -Wunused-parameter: user text: an unused named parameter
ports/language/virtual_class_pack_override -Wunused-parameter: user text: an unused named parameter
ports/safety/static_assert_false_path -Wunused-parameter: user text: an unused named parameter
ports/language/hashable_std_hash -Wunused-result: user text: a discarded result
ports/language/holder_argument_last_use -Wunused-result: user text: a discarded result
ports/language/metafunction_header_types -Wunused-result: user text: a discarded result
ports/language/ufcs_lookup_forms -Wunused-result: user text: a discarded result
ports/language/ufcs_text -Wunused-result: user text: a discarded result
ports/language/virtual_class_pack_override -Wunused-result: user text: a discarded result
ports/programs/handle_arena -Wunused-result: user text: a discarded result
ports/programs/json_union -Wunused-result: user text: a discarded result
ports/programs/log_cache -Wunused-result: user text: a discarded result
ports/programs/mini_checker -Wunused-result: user text: a discarded result
ports/programs/sorted_bag -Wunused-result: user text: a discarded result
ports/programs/template_engine -Wunused-result: user text: a discarded result
EOF
)

case ${1:-} in
--matrix)
  shift; status=0 compilers=()
  # g++ and each Clang on PATH (clang++, clang++-N), one per major version.
  for cxx in g++ $(compgen -c clang++ | grep -xE 'clang\+\+(-[0-9]+)?' | sort -u); do
    version=$("$cxx" -dumpversion 2> /dev/null) || { echo "$cxx: not installed"; continue; }
    id=${cxx%%-*}-${version%%.*}
    [[ " ${compilers[*]} " == *" $id:"* ]] || compilers+=("$id:$cxx")
  done
  [[ " ${compilers[*]}" == *" clang++-"* || -n ${NO_CLANG:-} ]] ||
    { echo "clang++: not installed (NO_CLANG=1 runs the matrix without it)"; exit 1; }
  for compiler in "${compilers[@]}"; do
    id=${compiler%%:*} cxx=${compiler#*:}
    for stdlib in "" libc++; do
      if [ -n "$stdlib" ] && ! echo 'int main() {}' |
           "$cxx" -stdlib=libc++ -x c++ -include vector - -o /dev/null 2> /dev/null; then
        echo "$cxx -stdlib=libc++: libc++ is not installed"; continue
      fi
      echo "== $cxx ($id)${stdlib:+ -stdlib=$stdlib}"
      # Upstream's gcc results are libstdc++'s output, and its clang results libc++'s.
      results=$GIVEN_RESULTS; [ -n "$stdlib" ] && results=clang-19-c++23-libcpp
      CXX=$cxx STDLIB=$stdlib RESULTS=$results OUT=$OUT/$id${stdlib:+-$stdlib} "$0" "$@" ||
        status=1
    done
  done
  echo "== unit tests ($CXX)"
  OUT=$OUT/unit "$0" --unit || status=1
  exit $status;;
esac

# The rewritten tests, as in CMakeLists.txt.
REWRITTEN=${REWRITTEN-pure2-last-use pure2-types-order-independence-and-nesting}
args=(); for f in "$@"; do [[ $f == --* ]] && args+=("$f") || args+=("$(realpath "$f")"); done
set -- "${args[@]}"
mkdir -p "$OUT"; OUT=$(realpath "$OUT"); cd "$OUT" || exit 1
rm -rf ./*.result ./*.warnings ./*/
[ "${1:-}" = --fast ] && WERROR=${WERROR-1}
# A deprecation warning names user text, such as a value with no conversion to
# text, so it is listed in KNOWN rather than failing the compilation.
FLAGS="-Wall -Wextra -Wpedantic${WERROR:+ -Werror -Wno-error=deprecated-declarations} ${OPT:--O0 -g1}
  -fsanitize=address,undefined -D_GLIBCXX_ASSERTIONS -pthread${STDLIB:+ -stdlib=$STDLIB}"
SANITIZER_REPORT='runtime error:|==[0-9]+==ERROR:|Sanitizer|Assertion .* failed'

if [ "${1:-}" = --unit ]; then
  # Unit tests: CPPFRONTIER_TEST_CXX replaces the compiler the tests run (see
  # tests/unit/test_support.hpp) with a wrapper that adds the flags and logs each
  # compilation's diagnostics. The test sources are user text, so warnings are only
  # listed; failing tests and sanitizer reports fail the run.
  BUILD=$(realpath "${BUILD:-$REPO/build}")
  mkdir -p log
  # A compilation with a warning keeps its source as log/cc-*.cpp.
  cat > cxx << EOF
#!/bin/bash
out=\$(mktemp "$OUT/log/cc-XXXXXX")
$CXX "\$@" $(echo $FLAGS | sed 's/-Werror//') 2> "\$out"; status=\$?
cat "\$out" >&2
if grep -q ': warning:' "\$out"; then
  for a in "\$@"; do [[ \$a == *.cpp ]] && cp "\$a" "\$out.cpp"; done
fi
exit \$status
EOF
  chmod +x cxx
  export CPPFRONTIER_TEST_CXX=$OUT/cxx ASAN_OPTIONS=log_path=$OUT/log/asan
  export UBSAN_OPTIONS=log_path=$OUT/log/ubsan:print_stacktrace=1
  (cd "$BUILD" && timeout 2400 ctest -LE 'corpus|ports|scaling' -j "${JOBS:-4}" --timeout 1200) \
    > ctest.txt 2>&1
  # ctest indents each failing test with a tab.
  sed -n 's/^[[:space:]]*[0-9]* - \(.*\) (.*)$/\1/p' ctest.txt > failed.txt
  grep -h ': warning:' log/cc-?????? 2> /dev/null | sed -E 's/^[^:]*\/([^/:]+):[0-9:]+: /\1: /' |
    sort | uniq -c | sort -rn > warnings.txt
  grep -lE "$SANITIZER_REPORT" log/asan* log/ubsan* 2> /dev/null > sanitizer.txt
  echo "$(grep -m1 'tests passed' ctest.txt)" \
    "compilations=$(ls log/cc-?????? 2> /dev/null | wc -l)" \
    "warnings=$(awk '{s += $1} END {print s + 0}' warnings.txt)" \
    "sanitizer-reports=$(wc -l < sanitizer.txt)"
  [ -s failed.txt ] && { echo "failing:"; cat failed.txt; }
  { [ -s failed.txt ] || [ -s sanitizer.txt ]; } && exit 1
  exit 0
fi

# The upstream translator, built from $UPSTREAM/source when none is given.
if [ -z "${WERROR:-}" ] && [ -z "${UPSTREAM_BIN:-}" ]; then
  UPSTREAM_BIN=$OUT/../upstream-cppfront
  [ -x "$UPSTREAM_BIN" ] || timeout 300 g++ -std=c++20 -O2 "$UPSTREAM/source/cppfront.cpp" \
    -o "$UPSTREAM_BIN" || UPSTREAM_BIN=
fi
[ -n "${UPSTREAM_BIN:-}" ] && UPSTREAM_BIN=$(realpath "$UPSTREAM_BIN")
export BIN CXX FLAGS REWRITTEN UPSTREAM UPSTREAM_BIN RUNTIME REPO R OUT SANITIZER_REPORT RESULTS

# Prints each warning in the compiler output $1 as "<location> <message> [-Wflag]",
# where the location is the file name and line, or a header's name.
warning_keys() {
  grep -E ': warning: ' "$1" | sed -E 's/^([^:]*):([0-9]+)(:[0-9]+)?: warning: /\1:\2 /' |
    sed -E 's|^[^ ]*/||; s/^([^ ]*\.(h|hpp|h2)):[0-9]+ /\1 /' | sort -u
}
# The part of a warning that must match upstream's: the message, and for a header,
# its name. A discarded UFCS call's result is one message, which names the runtime's
# ufcs_receiver in ours and the lambda CPP2_UFCS generates in upstream's.
warning_match() {
  sed -E 's/^[^ ]*\.(cpp|cpp2):[0-9]+ //
    s/^ignoring return value of ‘[^’]*(ufcs_receiver<|<lambda\(Obj&&, Params&& \.\.\.\)>)[^’]*’/ignoring the result of a UFCS call/'
}
export -f warning_keys warning_match

check() {
  kind=${1%%:*} f=${1#*:}
  if [ "$kind" = reg ]; then n=$(basename "$f" .cpp2); else
    n=ports/$(realpath --relative-to="$REPO/tests/ports" "${f%.cpp2}"); fi
  dir=$OUT/$n; mkdir -p "$dir"; cd "$dir" || return
  result() { echo "$1 $n${2:+: $2}" > "$OUT/${n//\//-}.result"; }
  base=$(basename "$f" .cpp2) std=c++23 tflags=() defines=() status_expected=0 links=()
  if [ "$kind" = reg ]; then
    src=$R
    if [[ " ${REWRITTEN:-} " == *" $n "* ]]; then
      perl "$REPO/tools/upstream-rewrites.pl" "$f" > "$dir/$n.cpp2"; src=$dir
    fi
    [[ $n == pure2-* ]] && defines=(-DCPP2_INCLUDE_STD=Yes)
    expected=()
    for results in $RESULTS; do
      file=$(expected_execution "$n" "$results") && expected+=("$file")
    done
  else
    src=$(dirname "$f") expected=${f%.cpp2}.out
    setting() { sed -n "s|^[[:space:]]*// $1:[[:space:]]*||p" "$f" | head -1; }
    std=$(setting cxx-std); std=${std:-c++23}
    read -ra tflags <<< "$(setting flags)"
    status_expected=$(setting exit); status_expected=${status_expected:-0}
    mapfile -t links < <(sed -n 's|^[[:space:]]*// link:[[:space:]]*||p' "$f")
  fi
  # The restricted-runtime flags are also the compiler's, as in tools/run-port.sh, and an
  # include directory is relative to the program's directory.
  cxxflags=() args=() includes=() dir_next=0
  for flag in "${tflags[@]}"; do
    [[ $flag == -fno-exceptions || $flag == -fno-rtti ]] && cxxflags+=("$flag")
    if (( dir_next )); then include=$flag dir_next=0
    elif [[ $flag == -I ]]; then dir_next=1; continue
    elif [[ $flag == -I?* ]]; then include=${flag#-I}
    else args+=("$flag"); continue
    fi
    [[ $include == /* ]] || include=$src/$include
    args+=(-I "$include") includes+=(-I"$dir/$(realpath -m --relative-to="$src" "$include")")
  done
  tflags=("${args[@]}")
  if ! (cd "$src" && timeout 60 "$BIN" -translate-only "${tflags[@]}" "$base.cpp2" -o "$dir/test.cpp" -MF "$dir/test.d") > tr 2>&1; then
    result tfail "$(grep -m1 ': error:' tr)"; return
  fi
  # The translation units a port links and the .h2 headers they read, as the
  # dependency files list them, translated to their paths under $dir, as
  # tools/run-port.sh does.
  units=(test.cpp) depends=(test.d) translated=()
  for link in "${links[@]}"; do
    unit=$(basename "${link%2}")
    if ! timeout 60 "$BIN" -translate-only "${tflags[@]}" "$src/$link" -o "$unit" -MF "$unit.d" > tr 2>&1; then
      result tfail "$(grep -m1 ': error:' tr)"; return
    fi
    units+=("$unit") depends+=("$unit.d")
  done
  while read -r header; do
    [[ $header == /* ]] || header=$src/$header
    [[ " ${translated[*]-} " != *" $header "* ]] || continue
    translated+=("$header")
    relative=$(realpath -m --relative-to="$src" "$header")
    mkdir -p "$(dirname "$relative")"
    if ! timeout 60 "$BIN" -translate-only "${tflags[@]}" "$header" -o "${relative%2}" > tr 2>&1; then
      result tfail "$(grep -m1 ': error:' tr)"; return
    fi
  done < <(sed -n 's|^\(.*[^\\ ]\):$|\1|p' "${depends[@]}" | sed 's|\\\(.\)|\1|g')
  if ! timeout 120 $CXX $FLAGS -std=$std "${defines[@]}" "${cxxflags[@]}" -I"$RUNTIME" -I"$src" "${includes[@]}" -x c++ "${units[@]}" -o test.exe 2> cc; then
    result cfail "$(grep -m1 'error' cc)"; return
  fi
  # Warnings, each marked by whether upstream's Cpp1 has the same one.
  if grep -q ': warning: ' cc; then
    upstream_keys=; note=" (upstream rejects it)"; mkdir -p upstream
    # Upstream writes cpp2_post_build.sh in the current directory.
    if [ -n "$UPSTREAM_BIN" ] && { (cd upstream && timeout 60 "$UPSTREAM_BIN" "${tflags[@]}" \
         "$src/$base.cpp2" -o test.cpp) > upstream/tr 2>&1; } 2> /dev/null; then
      note=
      (cd upstream && timeout 120 $CXX $FLAGS -std=$std "${defines[@]}" "${cxxflags[@]}" -I"$UPSTREAM/include" \
        -I"$src" -x c++ test.cpp -c -o /dev/null 2> cc) || note=" (upstream's Cpp1 does not compile)"
      upstream_keys=$(warning_keys upstream/cc | warning_match)
    fi
    while read -r key; do
      if grep -qxF "$(warning_match <<< "$key")" <<< "$upstream_keys"; then echo "upstream $n $key"
      else echo "new $n $key$note"; fi
    done < <(warning_keys cc) > "$OUT/${n//\//-}.warnings"
  fi
  ASAN_OPTIONS=log_path=$dir/asan UBSAN_OPTIONS=log_path=$dir/ubsan:print_stacktrace=1 \
    timeout 30 ./test.exe > execution 2>&1
  status=$?
  if grep -qE "$SANITIZER_REPORT" execution asan* ubsan* 2> /dev/null; then
    result sanitizer "$(grep -hm1 -E "$SANITIZER_REPORT" execution asan* ubsan* 2> /dev/null | head -1)"
    return
  fi
  if [ "$kind" = reg ]; then
    # As corpus-pure2.sh: a program killed by a signal or the timeout is wrong.
    matches=$(( ${#expected[@]} == 0 ))
    for file in "${expected[@]}"; do
      diff -q <(sed -E 's/auto:[0-9]+/auto:N/g' "$file") \
        <(sed -E 's/auto:[0-9]+/auto:N/g' execution) > /dev/null && matches=1
    done
    if [ $status -ge 124 ] || [ $matches = 0 ]; then result wrong "exit status $status"; return; fi
  elif ! cmp -s "$expected" execution || [ $status -ne "$status_expected" ]; then
    result wrong "exit status $status"; return
  fi
  result ok
  # A program with a new warning keeps its Cpp1 and compiler output.
  if grep -qs '^new ' "$OUT/${n//\//-}.warnings"; then rm -f test.exe; else cd "$OUT" && rm -rf "${dir:?}"; fi
}
export -f check expected_execution

if [ "${1:-}" = --fast ]; then
  for n in $FAST; do
    if [[ $n == ports/* ]]; then echo "port:$REPO/tests/$n.cpp2"; else echo "reg:$R/$n.cpp2"; fi
  done
elif [ $# -gt 0 ]; then
  for f in "$@"; do
    if [[ $f == "$REPO/tests/ports/"* ]]; then echo "port:$f"
    else echo "reg:$R/$(basename "$f")"; fi
  done
else
  ls "$R"/pure2-*.cpp2 "$R"/mixed-*.cpp2 | grep -v -- '-error\.cpp2$' | sed 's/^/reg:/'
  grep -rL --include='*.cpp2' --exclude='*.tu.cpp2' '// expect-error:' "$REPO/tests/ports" |
    sort | sed 's/^/port:/'
fi > programs.txt
xargs -P "${JOBS:-4}" -I{} bash -c 'check {}' < programs.txt

cat ./*.warnings 2> /dev/null | sort > warnings.txt
for kind in tfail cfail wrong sanitizer; do
  grep -h "^$kind " ./*.result | sed "s/^$kind //" | sort > "$kind.txt"
done
echo "programs=$(wc -l < programs.txt) ok=$(cat ./*.result | grep -c '^ok ')" \
  "tfail=$(wc -l < tfail.txt) cfail=$(wc -l < cfail.txt) wrong=$(wc -l < wrong.txt)" \
  "sanitizer=$(wc -l < sanitizer.txt) warnings: new=$(grep -c '^new ' warnings.txt)" \
  "upstream=$(grep -c '^upstream ' warnings.txt)"
known=$(sed -nE 's/^([^ ]+) ([^ :]+)( ([^:]+))?:.*/\1 \2 \4/p' <<< "$KNOWN" |
  while read -r name kind compiler; do
    [[ -z $compiler || $(basename "$CXX") == "$compiler"* ]] && echo "$name $kind"
  done)
failures=$( { for kind in tfail cfail wrong sanitizer; do sed -E "s/^([^:]*).*/\1 $kind/" "$kind.txt"; done
              grep '^new ' warnings.txt | sed -E 's/ \(upstream.*\)$//' |
                awk '{f = "warning"; if (match($0, /\[-W[^]]*\]$/)) f = substr($0, RSTART + 1, RLENGTH - 2)
                      print $2 " " f}'; } | sort -u | grep -vxF -f <(echo "$known" | grep . || echo //))
[ -z "$failures" ] || { echo "failing:"; sed 's/^/  /' <<< "$failures"; exit 1; }
