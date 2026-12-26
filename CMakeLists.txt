cmake_minimum_required(VERSION 3.25)

project(cppfrontier
  VERSION 0.1.0
  DESCRIPTION "Cpp2 to Cpp1 compiler (rewrite)"
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

FetchContent_Declare(
  lexy
  GIT_REPOSITORY https://github.com/foonathan/lexy.git
  GIT_TAG        v2025.05.0
)

FetchContent_Declare(
  Catch2
  GIT_REPOSITORY https://github.com/catchorg/Catch2.git
  GIT_TAG        v3.7.1
)

# Before the dependencies, so that they are built with the same flags.
# Without a build type, the build is optimized and keeps assertions and debug
# information.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  add_compile_options(-O2 -g)
endif()
option(CPPFRONTIER_SANITIZE "Build with ASan, UBSan, and libstdc++ assertions" OFF)
if(CPPFRONTIER_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_compile_definitions(_GLIBCXX_ASSERTIONS)
  add_link_options(-fsanitize=address,undefined)
endif()

FetchContent_MakeAvailable(lexy Catch2)

find_path(CPPFRONTIER_LIBCLANG_INCLUDE clang-c/Index.h
  HINTS /usr/lib/llvm-21/include /usr/lib/llvm-20/include /usr/lib/llvm-19/include)
find_library(CPPFRONTIER_LIBCLANG_LIBRARY clang
  HINTS /usr/lib/llvm-21/lib /usr/lib/llvm-20/lib /usr/lib/llvm-19/lib)

set(CPPFRONTIER_UPSTREAM_BIN "" CACHE FILEPATH
  "Optional upstream cppfront executable for live oracle comparisons")
if(NOT CPPFRONTIER_UPSTREAM_BIN)
  find_program(CPPFRONTIER_UPSTREAM_BIN cppfront
    HINTS "${CMAKE_CURRENT_SOURCE_DIR}/../cppfront" NO_DEFAULT_PATH)
endif()

add_library(cppfrontier
  src/command_line.cpp
  src/source.cpp
  src/cpp1_model.cpp
  src/lexy_lexer.cpp
  src/cpp2_validation.cpp
  src/try_operator.cpp
  src/typed_throws.cpp
  src/typed_throws_syntax.cpp
  src/function_expressions.cpp
  src/parser.cpp
  src/parser_context.cpp
  src/statement_parser.cpp
  src/ir_builder.cpp
  src/symbol_resolver.cpp
  src/declaration_bindings.cpp
  src/member_calls.cpp
  src/declaration_order.cpp
  src/operator_calls.cpp
  src/scope_builder.cpp
  src/scope_model.cpp
  src/trait_lookup.cpp
  src/include_policy.cpp
  src/included_headers.cpp
  src/declaration_rules.cpp
  src/reflection.cpp
  src/metafunctions/delegate.cpp
  src/metafunctions/distinct_types.cpp
  src/metafunctions/enums.cpp
  src/metafunctions/generated_text.cpp
  src/metafunctions/interfaces.cpp
  src/metafunctions/member_checks.cpp
  src/metafunctions/member_initialization.cpp
  src/metafunctions/ordering.cpp
  src/metafunctions/special_members.cpp
  src/metafunctions/sum_types.cpp
  src/metafunctions/type_lookup.cpp
  src/metafunctions/type_rules.cpp
  src/metafunctions/value_set.cpp
  src/regex_metafunction.cpp
  src/trait_metafunction.cpp
  src/pretty_print.cpp
  src/printed_source.cpp
  src/recovery.cpp
  src/autodiff_metafunction.cpp
  src/generated_members.cpp
  src/known_types.cpp
  src/facts.cpp
  src/safety.cpp
  src/check/comparisons.cpp
  src/check/operand_types.cpp
  src/check/dangling.cpp
  src/check/holder_reach.cpp
  src/check/holder_sites.cpp
  src/check/language_rules.cpp
  src/check/upstream_meaning.cpp
  src/check/pointer_checks.cpp
  src/flow/cfg.cpp
  src/flow/definite_init.cpp
  src/flow/last_use.cpp
  src/capture_changes.cpp
  src/line_marks.cpp
  src/lowering.cpp
  src/member_placement.cpp
  src/emitter.cpp
  src/cpp1_neighbors.cpp
  src/layout.cpp
  src/early_definitions.cpp
  src/declaration_checks.cpp
  src/function_expression_index.cpp
  src/operator_needs.cpp
  src/piece_graph.cpp
  src/ufcs_objects.cpp
  src/lowered.cpp
  src/line_text.cpp
  src/lowering_detail.cpp
  src/text_tags.cpp
  src/expression_queries.cpp
  src/interpolation.cpp
  src/source_nodes.cpp
  src/cpp1_expression_renderer.cpp
  src/cpp1_type_renderer.cpp
  src/type_model.cpp
  src/constraint_checker.cpp
  src/exclusivity.cpp
  src/use_after_move.cpp
  src/invalidated_view.cpp
  src/borrow_rules.cpp
  src/inspect_patterns.cpp
  src/expression_parser.cpp
  src/expression_problems.cpp
  src/check/holder_types.cpp
  src/check/assignment_index.cpp
  src/check/loan.cpp
  src/check/runner.cpp
  src/check/unit.cpp
  src/translator.cpp
  src/json.cpp
)

target_include_directories(cppfrontier PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(cppfrontier PRIVATE
  foonathan::lexy
)
target_compile_definitions(cppfrontier PUBLIC CPPFRONTIER_VERSION="${PROJECT_VERSION}")
# The borrow rules that ship with the compiler (the invalidated-view check).
target_compile_definitions(cppfrontier PRIVATE
  CPPFRONTIER_BORROW_RULES="${CMAKE_CURRENT_SOURCE_DIR}/runtime/borrow-rules.txt")

add_executable(cppfrontier-bin src/main.cpp)
set_target_properties(cppfrontier-bin PROPERTIES OUTPUT_NAME cppfrontier)

add_executable(cppfrontier-lsp src/lsp_main.cpp)

# Clang and LLVM 21 compile the translated Cpp1 in process. Only src/clang/
# includes their headers; it is built without RTTI, as LLVM is.
set(CPPFRONTIER_LLVM_ROOT /usr/lib/llvm-21 CACHE PATH
  "The installation of Clang and LLVM 21 with their CMake and development files")
# LLVM's version files accept only an equal major.minor, so the major version
# is checked here.
find_package(LLVM CONFIG HINTS ${CPPFRONTIER_LLVM_ROOT}/lib/cmake/llvm)
if(NOT LLVM_FOUND OR NOT LLVM_VERSION_MAJOR EQUAL 21)
  message(FATAL_ERROR "cppfrontier needs Clang and LLVM 21 with their development files "
    "(Debian and Ubuntu: clang-21, libclang-21-dev, llvm-21-dev); found LLVM "
    "'${LLVM_VERSION}'. Set CPPFRONTIER_LLVM_ROOT to their prefix, such as /usr/lib/llvm-21.")
endif()
find_package(Clang CONFIG REQUIRED HINTS ${LLVM_INSTALL_PREFIX}/lib/cmake/clang NO_DEFAULT_PATH)
set(CPPFRONTIER_CLANG_EXECUTABLE ${LLVM_TOOLS_BINARY_DIR}/clang++)
set(CPPFRONTIER_CLANG_RESOURCE_DIR ${LLVM_LIBRARY_DIR}/clang/${LLVM_VERSION_MAJOR})
if(NOT EXISTS ${CPPFRONTIER_CLANG_EXECUTABLE} OR NOT IS_DIRECTORY ${CPPFRONTIER_CLANG_RESOURCE_DIR})
  message(FATAL_ERROR "cppfrontier needs ${CPPFRONTIER_CLANG_EXECUTABLE} and "
    "${CPPFRONTIER_CLANG_RESOURCE_DIR} (Debian and Ubuntu: clang-21)")
endif()

# The runtime precompiled by Clang, clang-pch/<standard>[-include-std|-import-std]/cpp2util.pch,
# which src/clang/session.cpp includes. With -fpch-instantiate-templates the
# header's template instantiations are in the .pch, not repeated by each file.
# It records each input file's content hash, so a file touched without a change
# still matches it (-fvalidate-ast-input-files-content).
# With libstdc++, `import std` is not available, so CPP2_IMPORT_STD includes the
# standard headers as CPP2_INCLUDE_STD does.
set(CPPFRONTIER_CLANG_PCH_DIR ${CMAKE_CURRENT_BINARY_DIR}/clang-pch)
set(CPPFRONTIER_CLANG_PCH_FILES)
foreach(standard c++20 c++23 c++2c)
  foreach(library default include-std import-std)
    if(library STREQUAL "default")
      set(variant ${standard})
      set(define)
    elseif(library STREQUAL "include-std")
      set(variant ${standard}-include-std)
      set(define -DCPP2_INCLUDE_STD=Yes)
    else()
      set(variant ${standard}-import-std)
      set(define -DCPP2_IMPORT_STD=Yes)
    endif()
    set(pch ${CPPFRONTIER_CLANG_PCH_DIR}/${variant}/cpp2util.pch)
    add_custom_command(OUTPUT ${pch}
      COMMAND ${CPPFRONTIER_CLANG_EXECUTABLE} -std=${standard} ${define}
        -fpch-instantiate-templates -Xclang -fvalidate-ast-input-files-content -x c++-header ${CMAKE_CURRENT_SOURCE_DIR}/runtime/cpp2util.h
        -o ${pch} -MD -MF ${pch}.d
      DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/runtime/cpp2util.h
      DEPFILE ${pch}.d
      COMMENT "Precompiling cpp2util.h with Clang (${variant})"
      VERBATIM)
    list(APPEND CPPFRONTIER_CLANG_PCH_FILES ${pch})
  endforeach()
endforeach()
add_custom_target(cppfrontier-clang-pch ALL DEPENDS ${CPPFRONTIER_CLANG_PCH_FILES})

add_library(cppfrontier_clang STATIC src/clang/backend.cpp src/clang/binder.cpp src/clang/body_summary.cpp src/clang/clang_facts.cpp
  src/clang/decide.cpp src/clang/delete_through_base.cpp src/clang/oracle.cpp
  src/clang/compile.cpp src/clang/declared_noexcept.cpp src/clang/diag.cpp src/clang/fact_interner.cpp src/clang/idioms.cpp src/clang/one_value_initializer.cpp src/clang/phrasing.cpp src/clang/preamble.cpp src/clang/session.cpp
  src/clang/trait_phrasing.cpp
  src/clang/type_printer.cpp src/clang/type_shape.cpp src/clang/unknown_holder.cpp src/clang/unread_capture.cpp src/clang/unused_operator.cpp src/clang/unit_sources.cpp src/unit_check.cpp)
target_include_directories(cppfrontier_clang SYSTEM PRIVATE ${CLANG_INCLUDE_DIRS} ${LLVM_INCLUDE_DIRS})
target_compile_options(cppfrontier_clang PRIVATE -fno-rtti)
target_compile_definitions(cppfrontier_clang PRIVATE
  CPPFRONTIER_CLANG_EXECUTABLE="${CPPFRONTIER_CLANG_EXECUTABLE}"
  CPPFRONTIER_CLANG_RESOURCE_DIR="${CPPFRONTIER_CLANG_RESOURCE_DIR}"
  CPPFRONTIER_CLANG_RUNTIME_DIR="${CMAKE_CURRENT_SOURCE_DIR}/runtime"
  CPPFRONTIER_CLANG_PCH_DIR="${CPPFRONTIER_CLANG_PCH_DIR}")
target_link_libraries(cppfrontier_clang PUBLIC cppfrontier PRIVATE clang-cpp LLVM)
add_dependencies(cppfrontier_clang cppfrontier-clang-pch)
# Binds the ports of the binding spike (clang-design/spike-bind.md, S1) to
# Clang's AST of their translation (test `binder-coverage`).
add_executable(cppfrontier-binder-coverage tests/tools/binder_coverage.cpp)
target_link_libraries(cppfrontier-binder-coverage PRIVATE cppfrontier cppfrontier_clang)
# Checks that Clang's diagnostics on the translations of tests/diagnostics come
# back as the Cpp2 errors each file expects (test `diagnostics-clang`).
add_executable(cppfrontier-diagnostics-check tests/tools/diagnostics_check.cpp)
target_link_libraries(cppfrontier-diagnostics-check PRIVATE cppfrontier cppfrontier_clang)
# -c and -exe compile in process.
target_link_libraries(cppfrontier-bin PRIVATE cppfrontier cppfrontier_clang)
# The language server checks each document with Clang.
add_library(cppfrontier_lsp STATIC
  src/language_server.cpp
  src/lsp.cpp
  src/lsp/check_result.cpp
  src/lsp/completion.cpp
  src/lsp/definitions.cpp
  src/lsp/fact_entries.cpp
  src/lsp/line_change.cpp
  src/lsp/rename.cpp
  src/lsp/source_words.cpp
)
target_link_libraries(cppfrontier_lsp PUBLIC cppfrontier cppfrontier_clang)
target_link_libraries(cppfrontier-lsp PRIVATE cppfrontier_lsp)
# How long a one-line edit of a large program takes to republish (test `lsp-latency`).
add_executable(cppfrontier-lsp-latency tests/tools/lsp_latency.cpp)
target_link_libraries(cppfrontier-lsp-latency PRIVATE cppfrontier_lsp)

enable_testing()

# Precompiled headers for the Cpp1 that the tests compile with g++ (tools/pch.sh):
# pch/<variant>/<header>/ for each set of flags the tests use and each header that
# such Cpp1 often includes first. Clang builds have none.
set(CPPFRONTIER_PCH_DIR "")
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  set(CPPFRONTIER_PCH_DIR ${CMAKE_CURRENT_BINARY_DIR}/pch)
  set(CPPFRONTIER_PCH_FILES)
  # <variant>|<flags>|<headers>: the ports and unit tests, corpus-mixed.sh, and
  # corpus-pure2.sh. -Werror=narrowing is the ports'; a narrowing in a header fails
  # the build.
  foreach(variant "c++23|-std=c++23|cpp2util.h;iostream"
      "c++23-pthread|-std=c++23 -pthread|cpp2util.h"
      "c++23-pthread-include-std|-std=c++23 -DCPP2_INCLUDE_STD=Yes -pthread|cpp2util.h")
    string(REPLACE "|" ";" variant "${variant}")
    list(GET variant 0 name)
    list(GET variant 1 flags)
    list(SUBLIST variant 2 -1 headers)
    separate_arguments(flags UNIX_COMMAND "${flags}")
    foreach(header ${headers})
      if(header MATCHES "\\.h$")
        set(spelled "\"${header}\"")
      else()
        set(spelled "<${header}>")
      endif()
      set(dir ${CPPFRONTIER_PCH_DIR}/${name}/${header})
      # The header is precompiled as a file that includes it, as the Cpp1 does.
      set(stub ${CPPFRONTIER_PCH_DIR}/stub/${header}.h)
      file(CONFIGURE OUTPUT ${stub} CONTENT "#include ${spelled}\n")
      file(CONFIGURE OUTPUT ${dir}/${header} CONTENT "#include_next ${spelled}\n")
      add_custom_command(OUTPUT ${dir}/${header}.gch
        COMMAND ${CMAKE_CXX_COMPILER} ${flags} -Werror=narrowing
          -I ${CMAKE_CURRENT_SOURCE_DIR}/runtime -x c++-header
          ${stub} -o ${dir}/${header}.gch -MD -MF ${dir}/${header}.d
        DEPENDS ${stub}
        DEPFILE ${dir}/${header}.d
        COMMENT "Precompiling ${header} (${name})"
        VERBATIM)
      list(APPEND CPPFRONTIER_PCH_FILES ${dir}/${header}.gch)
    endforeach()
  endforeach()
  add_custom_target(cppfrontier-pch ALL DEPENDS ${CPPFRONTIER_PCH_FILES})
endif()

add_executable(cppfrontier-tests
  tests/unit/autodiff_test.cpp
  tests/unit/binder_test.cpp
  tests/unit/cli_test.cpp
  tests/unit/clang_backend_test.cpp
  tests/unit/clang_diag_test.cpp
  tests/unit/clang_session_test.cpp
  tests/unit/cpp1_model_test.cpp
  tests/unit/cpp2_validation_test.cpp
  tests/unit/decision_round_test.cpp
  tests/unit/declaration_bindings_test.cpp
  tests/unit/declaration_order_test.cpp
  tests/unit/emitter_test.cpp
  tests/unit/checked_arithmetic_test.cpp
  tests/unit/operand_types_test.cpp
  tests/unit/closure_borrow_test.cpp
  tests/unit/dangling_view_test.cpp
  tests/unit/experiment_defer_test.cpp
  tests/unit/escaping_store_test.cpp
  tests/unit/experiment_exclusivity_test.cpp
  tests/unit/unsafe_test.cpp
  tests/unit/destructuring_test.cpp
  tests/unit/experiment_trait_test.cpp
  tests/unit/adt_test.cpp
  tests/unit/patterns_test.cpp
  tests/unit/condition_bindings_test.cpp
  tests/unit/let_else_test.cpp
  tests/unit/next_list_test.cpp
  tests/unit/experiment_try_operator_test.cpp
  tests/unit/experiment_typed_throws_test.cpp
  tests/unit/experiment_checked_noexcept_test.cpp
  tests/unit/experiment_newtype_test.cpp
  tests/unit/experiment_delegate_test.cpp
  tests/unit/experiment_linear_test.cpp
  tests/unit/use_after_move_test.cpp
  tests/unit/experiment_integer_narrowing_test.cpp
  tests/unit/invalidated_view_test.cpp
  tests/unit/experiment_interface_defaults_test.cpp
  tests/unit/sealed_test.cpp
  tests/unit/experiment_lazy_test.cpp
  tests/unit/experiment_comprehension_test.cpp
  tests/unit/experiment_type_operators_test.cpp
  tests/unit/experiments_test.cpp
  tests/unit/facts_test.cpp
  tests/unit/loan_test.cpp
  tests/unit/golden_test.cpp
  tests/unit/included_headers_test.cpp
  tests/unit/main.cpp
  tests/unit/language_server_test.cpp
  tests/unit/lexer_test.cpp
  tests/unit/lsp_test.cpp
  tests/unit/ir_walk_test.cpp
  tests/unit/mutation_test.cpp
  tests/unit/parallel_test.cpp
  tests/unit/pipeline_test.cpp
  tests/unit/cpp1_expression_renderer_test.cpp
  tests/unit/parser_test.cpp
  tests/unit/parser_context_test.cpp
  tests/unit/parser_trace_test.cpp
  tests/unit/parser_hang_test.cpp
  tests/unit/upstream_corpus_test.cpp
  tests/unit/upstream_integration_test.cpp
  tests/unit/reflection_test.cpp
  tests/unit/regex_test.cpp
  tests/unit/runtime_test.cpp
  tests/unit/safety_test.cpp
  tests/unit/scaling_test.cpp
  tests/unit/scope_model_test.cpp
  tests/unit/piece_map_test.cpp
  tests/unit/source_map_test.cpp
  tests/unit/source_model_test.cpp
  tests/unit/type_model_test.cpp
)

add_dependencies(cppfrontier-tests cppfrontier-bin cppfrontier-lsp)
if(CPPFRONTIER_PCH_DIR)
  add_dependencies(cppfrontier-tests cppfrontier-pch)
endif()

target_compile_definitions(cppfrontier-tests PRIVATE
  CPPFRONTIER_UPSTREAM_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../cppfront"
  CPPFRONTIER_PORTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/ports"
  CPPFRONTIER_RUNTIME_INCLUDE="${CMAKE_CURRENT_SOURCE_DIR}/runtime"
  CPPFRONTIER_GXX="${CMAKE_CXX_COMPILER}"
  CPPFRONTIER_PCH_DIR="${CPPFRONTIER_PCH_DIR}"
  CPPFRONTIER_CLI="$<TARGET_FILE:cppfrontier-bin>"
  CPPFRONTIER_LLVM_DWARFDUMP="${LLVM_TOOLS_BINARY_DIR}/llvm-dwarfdump"
  CPPFRONTIER_CLANG_EXECUTABLE="${CPPFRONTIER_CLANG_EXECUTABLE}"
  CPPFRONTIER_LSP="$<TARGET_FILE:cppfrontier-lsp>"
  CPPFRONTIER_UPSTREAM_TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../cppfront/regression-tests/test-results"
  CPPFRONTIER_UPSTREAM_BIN="${CPPFRONTIER_UPSTREAM_BIN}"
)

if(CPPFRONTIER_LIBCLANG_INCLUDE AND CPPFRONTIER_LIBCLANG_LIBRARY)
  target_sources(cppfrontier-tests PRIVATE
    tests/support/clang_semantic_oracle.cpp
    tests/unit/upstream_semantic_test.cpp
  )
  target_include_directories(cppfrontier-tests PRIVATE
    ${CPPFRONTIER_LIBCLANG_INCLUDE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
  )
  target_link_libraries(cppfrontier-tests PRIVATE ${CPPFRONTIER_LIBCLANG_LIBRARY})
  target_compile_definitions(cppfrontier-tests PRIVATE CPPFRONTIER_HAS_LIBCLANG=1)
endif()

target_link_libraries(cppfrontier-tests PRIVATE
  cppfrontier
  cppfrontier_clang
  cppfrontier_lsp
  Catch2::Catch2WithMain
)

# Warnings for the project's own code only. Aggregates are initialized
# partially by design, leaving the other members to their defaults. A function
# name used as a condition, such as `!f`, is an error.
foreach(target cppfrontier cppfrontier_clang cppfrontier_lsp cppfrontier-bin cppfrontier-lsp cppfrontier-lsp-latency
    cppfrontier-binder-coverage cppfrontier-diagnostics-check cppfrontier-tests)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wswitch -Wno-missing-field-initializers
    -Werror=address)
endforeach()

include(CTest)
include(Catch)
# Each test case runs as its own process under `ctest -j`; scratch files stay in
# the build tree.
set(CPPFRONTIER_TEST_TMPDIR ${CMAKE_CURRENT_BINARY_DIR}/test-tmp)
file(MAKE_DIRECTORY ${CPPFRONTIER_TEST_TMPDIR})
catch_discover_tests(cppfrontier-tests TEST_SPEC "~[scaling]"
  PROPERTIES ENVIRONMENT "TMPDIR=${CPPFRONTIER_TEST_TMPDIR}")
# The `[scaling]` cases compare translation times, so they run as one test
# alone, never beside compiles, in six shards at once. The output of a shard
# that fails is printed, with each case's time.
add_test(NAME scaling-cases COMMAND bash -c [[
  out=$(mktemp -d)
  for shard in 0 1 2 3 4 5; do
    { "$0" "[scaling]" --shard-count 6 --shard-index $shard --durations yes \
        > "$out/$shard" 2>&1; echo $? > "$out/$shard.status"; } &
  done
  wait
  status=0
  for shard in 0 1 2 3 4 5; do
    if [ "$(cat "$out/$shard.status")" != 0 ]; then
      echo "scaling shard $shard failed:"; cat "$out/$shard"; status=1
    fi
  done
  rm -r "$out"
  exit $status]] $<TARGET_FILE:cppfrontier-tests>)
set_tests_properties(scaling-cases PROPERTIES RUN_SERIAL TRUE
  ENVIRONMENT "TMPDIR=${CPPFRONTIER_TEST_TMPDIR}")

add_test(NAME lsp-latency COMMAND cppfrontier-lsp-latency
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/ports/programs/mini_interpreter.cpp2)
set_tests_properties(lsp-latency PROPERTIES LABELS perf RUN_SERIAL TRUE)
add_test(NAME binder-coverage COMMAND cppfrontier-binder-coverage ${CMAKE_CURRENT_SOURCE_DIR}/tests/ports
  programs/life programs/fixed_point programs/event_bus programs/access_control programs/text_diff
  programs/elevator programs/turn_based_combat programs/expression_templates programs/static_vector
  programs/astar programs/shape_erasure programs/forth programs/avl_set programs/markdown
  programs/graph_search_generic programs/stack_vm programs/mini_interpreter programs/closures
  programs/generic_templates programs/containers_generic language/inspect_interpolated_values
  language/capture_after_is language/function_expression_returns language/qualified_ufcs
  language/capture_nested language/dependent_base_members language/pack_captures language/format_print
  language/optional_expected language/is_type_subject language/bank programs/json_union)

# Each file of tests/diagnostics is a program that Clang rejects, whose
# `// expect-error: L:C [code]` lines are the Cpp2 errors it must get.
file(GLOB CPPFRONTIER_DIAGNOSTIC_CASES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/diagnostics/*.cpp2)
add_test(NAME diagnostics-clang COMMAND cppfrontier-diagnostics-check ${CPPFRONTIER_DIAGNOSTIC_CASES})


# Whole-corpus checks with the tools/ scripts (label `corpus`); see "Verification
# Layers" in docs/ARCHITECTURE.md. pure2-last-use iterates single values as
# `for (x) do`, where `(x)` is grouping (docs/UPSTREAM_AUDIT.md, "`for (x) do`"),
# and uses assignments as values ("Assignments as values"), and
# pure2-types-order-independence-and-nesting names a parameter in a member
# function's function expression without capturing it ("Out-of-line member
# functions"), and others use `x++` as a value ("Increments as values"), so
# they are rewritten first (`REWRITTEN` in tools/common.sh).
# With Clang, upstream's Clang results are the reference, and pure2-last-use
# also fails to compile there as it does upstream.
set(CPPFRONTIER_CORPUS_ENVIRONMENT
  "BIN=$<TARGET_FILE:cppfrontier-bin>"
  "UPSTREAM=${CMAKE_CURRENT_SOURCE_DIR}/../cppfront"
  "CXX=${CMAKE_CXX_COMPILER}"
  "JOBS=4"
  "PCH=${CPPFRONTIER_PCH_DIR}")
# pure2-forward-return-diagnostics-error's `return i;` of a local `int` is a
# by-value `-> forward _` return here (docs/UPSTREAM_DIFFERENCES.md), and
# pure2-main-args's `args.argv[0]` is pointer arithmetic, an error of the typed
# checks (with INPROC=1), where `args[0]` is the checked form.
set(CPPFRONTIER_CORPUS_ALLOW "pure2-forward-return-diagnostics-error pure2-main-args")
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  list(APPEND CPPFRONTIER_CORPUS_ENVIRONMENT "RESULTS=clang-19-c++23-libcpp")
  string(APPEND CPPFRONTIER_CORPUS_ALLOW
    " pure2-last-use pure2-hashable pure2-interpolation mixed-is-as-variant")
endif()
list(APPEND CPPFRONTIER_CORPUS_ENVIRONMENT "ALLOW=${CPPFRONTIER_CORPUS_ALLOW}")
foreach(check corpus-pure2 corpus-mixed diagnostics-parity)
  add_test(NAME ${check} COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/${check}.sh)
  set_tests_properties(${check} PROPERTIES LABELS corpus PROCESSORS 4
    ENVIRONMENT "${CPPFRONTIER_CORPUS_ENVIRONMENT};OUT=${CMAKE_CURRENT_BINARY_DIR}/corpus/${check}")
endforeach()
# diagnostics-parity.sh translates one file at a time.
set_tests_properties(diagnostics-parity PROPERTIES PROCESSORS 1)
# Clang's decision round parses every port once, except those whose last uses
# it must keep unmoved, whose moved last use makes a call ill-formed, and those
# with a function expression that it must make `mutable`.
add_test(NAME decision-rounds COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/decision-rounds.sh
  $<TARGET_FILE:cppfrontier-bin>)
set_tests_properties(decision-rounds PROPERTIES LABELS corpus PROCESSORS 4 ENVIRONMENT
  "JOBS=4;EXPECT=language/lvalue_reference_parameter_last_use.cpp2 language/dependent_lock_last_use.cpp2 language/cpp1_member_reference_parameter_last_use.cpp2 language/reference_wrapper_last_use.cpp2 language/smart_pointer_reference_last_use.cpp2 language/span_argument_last_use.cpp2 language/span_member_last_use.cpp2 language/braced_list_last_use.cpp2 programs/btree_map.cpp2 programs/config_language.cpp2 programs/task_pipeline.cpp2 experiments/comprehension_held_names.cpp2 language/capture_const_call.cpp2 language/capture_const_callable.cpp2 language/capture_standard_member_const.cpp2 language/capture_nested_mutable.cpp2:4 language/capture_mutable_bound.cpp2:5 upstream/swap_last_use.cpp2")
# A translation whose decision round reaches its bound gets the warning, and its
# last parse makes every function expression that may change a capture
# `mutable` and moves no last use.
add_test(NAME decision-round-bound COMMAND bash -c
  "out=$($1 \"$2\" -o \"$3\" 2>&1) && grep -q 'warning: the decision round reached its bound of 5 parses' <<< \"$out\" && (( $(grep -c ') mutable ->' \"$3\") == 6 )) && ! grep -q 'cpp2::move(' \"$3\""
  _ $<TARGET_FILE:cppfrontier-bin> ${CMAKE_CURRENT_SOURCE_DIR}/tests/ports/language/capture_mutable_bound.cpp2
  ${CMAKE_CURRENT_BINARY_DIR}/decision-round-bound.cpp)
set_tests_properties(decision-round-bound PROPERTIES LABELS corpus)
# Upstream cppfront built from our translation of its .h2 sources translates the
# corpus exactly as upstream's own build does.
add_test(NAME self-host COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/self-host.sh)
set_tests_properties(self-host PROPERTIES LABELS corpus PROCESSORS 4
  ENVIRONMENT "${CPPFRONTIER_CORPUS_ENVIRONMENT};OUT=${CMAKE_CURRENT_BINARY_DIR}/corpus/self-host")
# The runtime patches reproduce the runtime headers from upstream's (runtime/README.md).
add_test(NAME runtime-patches COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/runtime-patches.sh)
set_tests_properties(runtime-patches PROPERTIES LABELS corpus
  ENVIRONMENT "${CPPFRONTIER_CORPUS_ENVIRONMENT};OUT=${CMAKE_CURRENT_BINARY_DIR}/corpus/runtime-patches")
add_test(NAME fuzz-truncation COMMAND python3
  ${CMAKE_CURRENT_SOURCE_DIR}/tools/fuzz-truncation.py --bin $<TARGET_FILE:cppfrontier-bin>
  --out ${CMAKE_CURRENT_BINARY_DIR}/corpus/fuzz-truncation --jobs 4)
add_test(NAME fuzz-mutation COMMAND python3
  ${CMAKE_CURRENT_SOURCE_DIR}/tools/fuzz-mutation.py --bin $<TARGET_FILE:cppfrontier-bin>
  --out ${CMAKE_CURRENT_BINARY_DIR}/corpus/fuzz-mutation --per-file 5 --jobs 4)
# Random programs translated by cppfrontier and upstream, compiled, run and compared.
add_test(NAME diff-fuzz COMMAND python3
  ${CMAKE_CURRENT_SOURCE_DIR}/tools/diff-fuzz.py --bin $<TARGET_FILE:cppfrontier-bin>
  --upstream-bin ${CMAKE_CURRENT_BINARY_DIR}/upstream/cppfront
  --out ${CMAKE_CURRENT_BINARY_DIR}/corpus/diff-fuzz --seeds 1:41 --jobs 4 --no-reduce)
set_tests_properties(fuzz-truncation fuzz-mutation diff-fuzz PROPERTIES LABELS corpus PROCESSORS 4)
# Generated last-use cases in which a holder outlives its owner's last mention,
# compiled with sanitizers and run.
add_test(NAME uaf-fuzz COMMAND python3
  ${CMAKE_CURRENT_SOURCE_DIR}/tools/uaf-fuzz.py --bin $<TARGET_FILE:cppfrontier-bin>
  --out ${CMAKE_CURRENT_BINARY_DIR}/corpus/uaf-fuzz --seeds 1:9 --cases 50 --jobs 4 --expect-clean)
set_tests_properties(uaf-fuzz PROPERTIES LABELS corpus PROCESSORS 4 COST 60)
# Mutations of a fixed sample of the last-use ports and programs that keep a moved
# value's referents in use longer, compiled with sanitizers and run.
add_test(NAME uaf-mutate COMMAND python3
  ${CMAKE_CURRENT_SOURCE_DIR}/tools/uaf-mutate.py --bin $<TARGET_FILE:cppfrontier-bin>
  --out ${CMAKE_CURRENT_BINARY_DIR}/corpus/uaf-mutate --seed 1 --programs last-use --max-programs 12
  --max-sites 2 --group 8 --no-overpin --jobs 4 --expect-clean)
set_tests_properties(uaf-mutate PROPERTIES LABELS corpus PROCESSORS 4 COST 60)
# Cases built from a sample of a catalog of standard APIs that refer into an
# argument or object, its owner moved at its last use, compiled with
# sanitizers and run.
add_test(NAME uaf-api COMMAND python3
  ${CMAKE_CURRENT_SOURCE_DIR}/tools/uaf-api.py --bin $<TARGET_FILE:cppfrontier-bin>
  --out ${CMAKE_CURRENT_BINARY_DIR}/corpus/uaf-api --smoke --jobs 4 --expect-clean)
set_tests_properties(uaf-api PROPERTIES LABELS corpus PROCESSORS 4 COST 60)
# docs/DIAGNOSTICS.md is generated from tools/diagnostic-codes.txt, which names every code in src/.
add_test(NAME diagnostic-codes COMMAND python3
  ${CMAKE_CURRENT_SOURCE_DIR}/tools/diagnostic-codes.py --check)
# wild-corpus.py downloads outside Cpp2 code, so only its manifest is tested.
add_test(NAME wild-corpus-manifest COMMAND python3
  ${CMAKE_CURRENT_SOURCE_DIR}/tools/wild-corpus.py --check-manifest)
set_tests_properties(wild-corpus-manifest PROPERTIES LABELS corpus)
# A subset of the corpus compiles with -Werror, sanitizers and library assertions,
# and runs; `tools/strict-compile.sh --matrix` checks every program with each compiler.
add_test(NAME strict-compile COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/strict-compile.sh --fast)
set_tests_properties(strict-compile PROPERTIES LABELS corpus PROCESSORS 4
  ENVIRONMENT "${CPPFRONTIER_CORPUS_ENVIRONMENT};OUT=${CMAKE_CURRENT_BINARY_DIR}/corpus/strict-compile")
# The last-use and holder ports with each last-use move poisoned under the
# sanitizers; `tools/poison-last-use.sh all` runs every program. Like the uaf-*
# tests, it compiles with its own default compiler (clang++ when installed).
add_test(NAME poison-last-use COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/poison-last-use.sh --fast)
set(poison_environment ${CPPFRONTIER_CORPUS_ENVIRONMENT})
list(FILTER poison_environment EXCLUDE REGEX "^CXX=")
set_tests_properties(poison-last-use PROPERTIES LABELS corpus PROCESSORS 4
  ENVIRONMENT "${poison_environment};JOBS=4;OUT=${CMAKE_CURRENT_BINARY_DIR}/corpus/poison-last-use")
# Large generated inputs that once took quadratic time or worse (label `scaling`).
add_test(NAME scaling COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tools/scaling.py
  --bin $<TARGET_FILE:cppfrontier-bin> --out ${CMAKE_CURRENT_BINARY_DIR}/scaling)
set_tests_properties(scaling PROPERTIES LABELS scaling TIMEOUT 900)
# The longest tests start first until ctest has measured them (COST, about their
# seconds in a -j6 run); a test that needs 4 processors otherwise waits until no
# other test is left to start.
foreach(cost corpus-pure2:160 fuzz-truncation:80 corpus-mixed:80
    self-host:45 diff-fuzz:45 fuzz-mutation:30 scaling:30 poison-last-use:30 strict-compile:15)
  string(REPLACE ":" ";" cost "${cost}")
  list(GET cost 0 test)
  list(GET cost 1 seconds)
  set_tests_properties(${test} PROPERTIES COST ${seconds})
endforeach()

# Programs ported by hand from Cpp1 material (label `ports`); see tests/ports/README.md.
file(GLOB_RECURSE CPPFRONTIER_PORTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/ports/*.cpp2)
# A `.tu.cpp2` file is a translation unit that a port links (`// link:`).
list(FILTER CPPFRONTIER_PORTS EXCLUDE REGEX "\\.tu\\.cpp2$")
# Each port also runs translated only and compiled by the build's C++ compiler
# (label `ports-gcc`), the oracle for what Clang alone rejects, and with
# CPPFRONTIER_CLANG_PORTS by clang++, without precompiled headers (label
# `ports-clang`). The ports that fail with Clang are the clang++ cfail and wrong
# entries of tools/strict-compile.sh's KNOWN list, which give the reason; their
# tests are disabled wherever Clang compiles them.
option(CPPFRONTIER_GCC_PORTS "Also run the ports compiled by the build's C++ compiler (label ports-gcc)" ON)
option(CPPFRONTIER_CLANG_PORTS "Also run the ports compiled by clang++ (label ports-clang)" OFF)
if(CPPFRONTIER_CLANG_PORTS)
  find_program(CPPFRONTIER_CLANG_CXX clang++ REQUIRED)
endif()
set(known ${CMAKE_CURRENT_SOURCE_DIR}/tools/strict-compile.sh)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${known})
file(STRINGS ${known} clang_failing_ports
  REGEX "^ports/[^ ]+ (cfail|wrong) clang\\+\\+:")
list(TRANSFORM clang_failing_ports REPLACE "^ports/([^ ]+) .*" "\\1")
list(TRANSFORM clang_failing_ports REPLACE "/" "-")
foreach(port ${CPPFRONTIER_PORTS})
  file(RELATIVE_PATH port_name ${CMAKE_CURRENT_SOURCE_DIR}/tests/ports ${port})
  string(REGEX REPLACE "\\.cpp2$" "" port_name ${port_name})
  string(REPLACE "/" "-" port_name ${port_name})
  add_test(NAME port-${port_name} COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/run-port.sh
    $<TARGET_FILE:cppfrontier-bin> ${CMAKE_CURRENT_SOURCE_DIR}/runtime ${port}
    ${CMAKE_CURRENT_BINARY_DIR}/ports/${port_name})
  set_tests_properties(port-${port_name} PROPERTIES LABELS ports
    ENVIRONMENT "PCH=${CPPFRONTIER_PCH_DIR}")
  if(port_name IN_LIST clang_failing_ports)
    set_tests_properties(port-${port_name} PROPERTIES DISABLED ON)
  endif()
  if(CPPFRONTIER_GCC_PORTS)
    add_test(NAME port-gcc-${port_name} COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/run-port.sh
      --cxx ${CMAKE_CXX_COMPILER} $<TARGET_FILE:cppfrontier-bin> ${CMAKE_CURRENT_SOURCE_DIR}/runtime ${port}
      ${CMAKE_CURRENT_BINARY_DIR}/ports-gcc/${port_name})
    set_tests_properties(port-gcc-${port_name} PROPERTIES LABELS ports-gcc
      ENVIRONMENT "PCH=${CPPFRONTIER_PCH_DIR}")
  endif()
  if(CPPFRONTIER_CLANG_PORTS)
    add_test(NAME port-clang-${port_name} COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/run-port.sh
      --cxx ${CPPFRONTIER_CLANG_CXX} $<TARGET_FILE:cppfrontier-bin> ${CMAKE_CURRENT_SOURCE_DIR}/runtime ${port}
      ${CMAKE_CURRENT_BINARY_DIR}/ports-clang/${port_name})
    set(disabled OFF)
    if(port_name IN_LIST clang_failing_ports)
      set(disabled ON)
    endif()
    set_tests_properties(port-clang-${port_name} PROPERTIES LABELS ports-clang
      ENVIRONMENT "PCH=" DISABLED ${disabled})
  endif()
endforeach()
# run-port.sh refuses a header outside the port's directory, which its
# scratch directory would not hold.
add_test(NAME port-header-outside COMMAND bash -c [=[
  dir=$1/port-header-outside && rm -rf "$dir" && mkdir -p "$dir/p" || exit 1
  echo 'u: () -> int = 3;' > "$dir/u.h2"
  printf '#include "../u.h2"\nmain: () = { }\n' > "$dir/p/m.cpp2"
  output=$(bash "$0" --cxx "$3" "$2" "$4" "$dir/p/m.cpp2" "$dir/scratch") && exit 1
  [[ $output == *"is outside the program's directory"* && ! -e $dir/u.h ]]]=]
  ${CMAKE_CURRENT_SOURCE_DIR}/tools/run-port.sh ${CMAKE_CURRENT_BINARY_DIR}
  $<TARGET_FILE:cppfrontier-bin> ${CMAKE_CXX_COMPILER} ${CMAKE_CURRENT_SOURCE_DIR}/runtime)
