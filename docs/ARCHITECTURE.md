# cppfrontier Architecture

This document is the authoritative description of the implemented pipeline
and its Cpp2 coverage. The project's goals are in [README.md](../README.md);
full compatibility with upstream is one of them, and is measured by the corpus
checks under [Verification Layers](#verification-layers).

## Pipeline

```text
source bytes
  -> source_text: immutable text plus mixed-mode line categories
  -> validate_preprocessor, validate_cpp1_braces, validate_cpp1_line_ends:
     unmatched `#else`/`#endif`, Cpp1 `}`, a Cpp1 specifier before Cpp2
  -> tokenize: tokens for each bounded Cpp2 section
  -> validate_nesting_depth: a section nested too deep is reported and skipped
  -> extract_function_expressions: unnamed functions become generated declarations
  -> validate_cpp2: source-form diagnostics for unsupported Cpp2 spellings
  -> parse_cpp2: AST plus parser diagnostics
  -> build_ir: ir_program with stable symbol IDs
  -> included_headers::include: each included `.h2` header, found and
     translated through `name_named_return_types` once per translation
  -> add_included_declarations: the headers' declarations into `ir_program::included`
  -> apply_reflection: built-in metafunction expansion and metaclass diagnostics
  -> name_named_return_types: distinct `f_ret` types for overloads in one scope
  -> name_table: each name's scope lookup and call kind (resolve_names), and
     the program's token-to-symbol references read from it
  -> analyze_safety: flow diagnostics, and the plan of deferred constructions,
     last uses and lambdas that need not be `mutable`
  -> run_checks(pre_clang): the registered checks, in registry order:
     check_constraints (`_ is C` constraints whose `C` is not a concept,
     and type template parameters that a base's member hides in Cpp1),
     check_object_names (only without an earlier error),
     check_upstream_meaning (`-upstream-warnings`), check_inspect_patterns,
     and the experiment's check_try_operator
  -> emit_cpp1: Cpp1 text, safety rewrites, includes, and source map
  -> (command line, without -translate-only) compile_decided: Clang parses
     the lowered text, with each included `.h2` header's translation in place
     of its `.h`, syntax only or to an object file; its diagnostics come back
     as Cpp2 diagnostics. The decision round: a parse with errors finds the definite last uses to
     keep unmoved and the function expressions to make `mutable` (`decide`),
     and the file and its headers are lowered with them and parsed again, to
     a fixed point, for at most `max_rounds` (5) parses
  -> bind_facts: the binder reads Clang's AST, of the file and its `.h2`
     headers, into `facts`
  -> run_checks(typed): the registered typed checks, with the facts, on the
     file's program and each header's (`file_facts`), in each
     instantiation: check_pointer_safety (null, arithmetic and bitwise
     operations on pointers), check_operand_types,
     check_returned_views, check_inspect_exhaustiveness, the experiments'
     check_try_return_type, check_typed_throws and check_exclusivity,
     check_use_after_move and check_invalidated_view
```

`translator::translate_source` runs the pipeline through `emit_cpp1` and
returns a `translation_result`; the command line, the parallel driver and
the language server are adapters over it. The command line runs the Clang
stages in `parallel_translator`'s `finish` step, on the worker that
translated the file, so each file has its own Clang instance; it writes the
`.cpp` only when no stage reported an error. After reflection it reads the Cpp1 lines,
directives and imports once into `ir_program::cpp1`, the Cpp1 model, which
the scope model, `known_types`, safety and lowering consult for what Cpp1
code declares and uses. One `included_headers` set per translation reads the
`.h2` headers the file includes, and those they include, each once: a header
is translated with the same pipeline up to `name_named_return_types`, with
the input marked as being read so that a cycle back to it adds nothing, and
the names it takes that a named return type avoids are read once
(`read_named_return_names`) into one index by name for the set, which a
file's named return types look up among the headers it reaches. A header
read inside a cycle from an `#include` among the leading lines of a file
being read reports its uses of the types, functions and objects that file
declares (`include-cycle`). Before
reflection, the declarations of each
header without errors are copied, without function statements, into
`ir_program::included`, their symbols appended to the program's with
`symbol::included` and all at the position of the `#include` line through
which the file first includes the header, outside `#if` groups if it does
there; a header's own translation adds none of the headers it includes.
No stage after `name_named_return_types` changes the program's declarations
or statements, so the later stages share one `scope_model` of it. If a
diagnostic before emission has error severity, emission is skipped and
`cpp1` is empty; an error that emission itself finds, as
`no-declaration-order`, leaves the text in `cpp1`. A statement keeps only its first
syntax error; the metafunctions' and flow analyses' diagnostics in a
declaration that recovery from a syntax error left are dropped; after a
lexical error other than a directive inside a declaration only the lexical
errors are kept, and after an unmatched brace
only the unmatched braces and the first error. Diagnostics are sorted by
source position.
Parallel translation runs whole files as independent jobs, at most `-j N` at
a time, each with its own translation state, and returns results in request
order. The language rules the stages implement are in
[LANGUAGE.md](LANGUAGE.md).

## Modules

The project, its namespace, include paths and targets are named
`cppfrontier` in lowercase; macros use the `CPPFRONTIER_` prefix.

- `include/cppfrontier/source.hpp`, `src/source.cpp`: immutable source text,
  Cpp1/Cpp2/comment/preprocessor/raw-string line categories, sections, spans,
  and the regions of conditional branches and `#pragma` push/pop pairs.
- `include/cppfrontier/cpp1_model.hpp`, `src/cpp1_model.cpp`: the Cpp1
  model, read at word level, not parsed, outside comments and literals: each
  Cpp1 line, directive and import, and whether it may declare any name (an
  `#include`, an import, or a line naming a token-pasting macro); the words
  each line uses, through the macros it names; the macros and the lines that
  define, undefine or include; the directive regions and `#pragma` lines;
  the operator function names; the `using namespace` directives and the
  using-declarations, each with its Cpp1 namespace, which of those are
  inline, and the innermost that is not, whose lookup it changes; the
  deduction guides; the `[[noreturn]]` functions; and the names declarations
  declare (types, aliases, concepts, namespaces, using-declarations, and at
  namespace scope functions and objects), with their Cpp1 namespace, a
  function's return type and non-const lvalue reference parameters, and a
  class's data members, each with its type, and member functions, each with
  its return type and non-const lvalue reference parameters. A nested
  class's members are read, but it is not found by name.
- `include/cppfrontier/token.hpp`, `src/lexy_lexer.cpp`: lexy scanner and the
  token post-pass for qualified names and multi-character operators.
- `include/cppfrontier/pipeline.hpp`, `src/cpp2_validation.cpp`:
  token-level validation: Cpp1-only spellings (types, declarations, `?:`,
  pointers to members, prefix address-of), declaration names, captures,
  template arguments, `throw`, `inspect` forms and nesting depth, and the
  source-level checks of preprocessor conditionals, Cpp1 braces and Cpp1
  lines that end in an attribute or specifier before a Cpp2 declaration.
- `include/cppfrontier/pipeline.hpp`, `src/function_expressions.cpp`:
  `extract_function_expressions`, which replaces each unnamed function
  expression with a generated name and appends its declaration to the tokens.
- `include/cppfrontier/ast.hpp`, `src/parser.cpp`, `src/statement_parser.cpp`:
  bounded recursive-descent declaration and statement parsing.
- `include/cppfrontier/expression.hpp`, `src/expression_parser.cpp`: the
  untyped expression tree parsed from an expression's tokens, and the
  expression-level checks that read it. The tokenizer decides which `type`
  words mark a type-id, `type T::x`, and records it on the token
  (`expression_token::type_marker`), which the parser, the type model and the
  renderer read; in a type, `marks_type_id` adds, with `type-operators`,
  `type (A) | B`. Over the lexer's tokens, `parser_detail::is_type_marker`
  decides it, which `is_type_kind`, the statement parser and the validation
  read.
- `include/cppfrontier/ir.hpp`, `src/ir_builder.cpp`: AST-to-IR construction,
  stable symbol allocation, and scope records for parameters (including
  statement, range and catch parameters), locals, and blocks.
- `include/cppfrontier/type.hpp`, `src/type_model.cpp`: `type_id`, the
  structured Cpp2 type-id. Declared, parameter and return types are parsed
  once by the parser, with their source spans; the expression renderer parses
  `as`/`is` targets, `inspect` result types, template type arguments and the
  type-ids of `sizeof`, `alignof` and `typeid` from their expression tokens.
  Kinds: qualified names with template arguments, fundamental types, `*T`, `const T`, function types with passing
  styles and a (`forward`) return, deduced `_`/`auto` with an optional
  `_ is C` constraint, packs, `decltype`/`type_of`, non-type template
  arguments, and a Cpp1 passthrough that keeps its text. `build_ir` marks
  qualified names whose scope depends on a template type parameter of an
  enclosing declaration as dependent. An expression or `decltype` in a type
  renders where its span says it is written (`render_cpp1_type_expression`),
  so the names in it read the name table; the template parameters that
  `mark_dependent_names` lists in its text serve only text that is not
  written in the source, as a type a metafunction generates. Lowering, safety, reflection and
  symbol resolution ask the model (`is_wildcard`, `constraint`,
  `pointer_depth`, `mentions_name`, `is_simple_type_specifier`) instead of
  inspecting type text.
- `src/cpp1_type_renderer.*`: the one renderer from `type_id` to Cpp1
  (declarators, qualifier order, function and function-pointer types,
  `typename`/`template` for dependent names).
- `src/check/runner.*`: the check registry, a table of `check` entries in
  the order they run, and `run_checks`, which runs a phase's entries that the
  options enable. A check is a function
  `(const check_input&, std::vector<diagnostic>&) -> void` in its own file,
  declared in `runner.cpp` beside its line in the table, which gives its
  name, phase, the options that enable it and whether it runs after an error.
- `src/unit_check.*` (in `cppfrontier_clang`): the check of a translation unit
  that `src/main.cpp` and `src/language_server.cpp` share: Clang's settings for
  the translation options (`session_options_of`), each header's lowered text as
  a file of the unit (`as_unit_file`), the typed checks of every file
  (`run_typed_checks`), and their diagnostics among Clang's (`with_typed`),
  without Clang's that a typed error restates at its place or in the function
  a metafunction generates from the one the typed error is in. Each
  `compiled_diagnostic` names the `clang_rule` it is of, from Clang's
  diagnostic ID.
- `src/constraint_checker.cpp`: `check_constraints`, that a type constraint
  names a concept, and that a member of a base not dependent does not hide a
  type's template parameter.
- `src/inspect_patterns.cpp`: the exhaustiveness
  of `inspect` over `@adt`, `@enum` and `@sealed` subjects:
  `check_inspect_patterns` defers the missing `is _` error, and the typed
  `check_inspect_exhaustiveness` decides it from the types in Clang's facts,
  in each instantiation.
- `src/check/typed_entities.hpp`: the entity a declaration's code is bound
  in for the typed checks (a function expression's enclosing declaration),
  whether it is a template, and `check_each`, which runs a check on each
  declaration in each context its code is bound in.
- `src/exclusivity.cpp`: `check_exclusivity`, the `exclusivity` experiment's
  typed check that an `inout`, `out` or `move` argument is not used by
  another argument, with the passing of the callee Clang chose.
- `src/use_after_move.cpp`: `check_use_after_move`, the flow analysis of
  the `use-after-move` check and the `linear` experiment, of each function
  body (a client of `flow::forward_analysis`) in each instantiation, with
  the types (scalar, `@linear`, owning or viewing) and the parameter
  passings of the callees Clang chose from the facts.
- `src/invalidated_view.cpp`: `check_invalidated_view`, the
  `invalidated-view` check's flow analysis of each function body (a
  client of `flow::forward_analysis`) in each instantiation, which follows
  what each borrow and holder refers into and the invalidations of the
  callees Clang chose, and checks the pointers given to a parameter marked
  `cpp2::takes_ownership` (`owned-borrow`) and the accesses to one object
  in an expression that a `++` or `--` is unsequenced with
  (`unsequenced-increment`), what a borrow depends on being a `loan`
  (`src/check/loan.*`), summarizing this program's Cpp2 functions from their
  bodies (a virtual one with the overriders the binder records when they
  are all known).
- `src/borrow_rules.*`: borrow rules files, which attach the borrow
  attributes to declarations by name; the binder applies them in
  `type_shape::marks`, so they are facts for every typed check.
- `src/try_operator.cpp`: `check_try_operator`, where the `try-operator`
  experiment's `?` may appear, and the typed `check_try_return_type`, that
  the function's return type in Clang's facts is a `std::expected` or
  `std::optional`.
- `src/typed_throws_syntax.*`: rewrites a parsed function declared
  `throws(E)` as one that returns a `std::expected`; the parser itself knows
  only the `(E)`.
- `src/typed_throws.cpp`: the typed `check_typed_throws` of the
  `typed-throws` experiment, for an ignored `std::expected` and one returned
  where a function declared `throws(E)` returns a value.
- `src/known_types.*`: lowering's types, read before Clang: the types the
  declarations state for values, the results of the functions of this
  program a call may name, and which standard class templates own, view,
  lock or cannot move by their spelling; no result type of a standard or
  Cpp1 function or member, no element type and no Cpp1 class's member
  type, for the last-use plan and the pre-Clang checks (`src/safety.cpp`,
  `src/check/`) and `unchanged_capture_lambdas`. The typed checks read
  Clang's facts instead (`src/facts.hpp`). A name in text written
  in the source finds what the name table binds it to (`known_types::bound`),
  and a capture has the type of what it copies; a name the table does not
  bind, or text without a source position, is looked up where the text is.
  Safety finds the locals that a mention names the same way
  (`known_types::name_at`), so a capture `_0` is the function expression's
  own copy, its entry in the scope model, and not a declaration named `_0`.
- `src/printed_source.*`: what `@print` prints of a declaration, its source with
  the members generated for it; `src/pretty_print.cpp`:
  `pretty_print_declaration`, which lays that text out.
- `src/operators.hpp`: the operators and their precedence, and the named groups
  that rules are about (`logical_operators`, `comparison_operators`,
  `range_operators`). A rule for a group of operators uses its name, not a list.
- `src/passing_words.hpp`: the words `in`, `copy`, `inout` and so on, those
  that may mark an argument, and the `passing_style` of each.
- `src/expression_queries.*`: what an expression, its operators and names are
  (`binary_operator`, `is_constant_value`, `is_integer_type`,
  `is_cpp2_support_name`), which checks and lowering ask alike.
- `src/interpolation.*`: the interpolations `(expr)$` of string literals, their
  expressions and where they are written.
- `src/source_nodes.*`: the `cpp2_ref` of each declaration, parameter,
  expression and name of the file being translated, by which lowered text and
  Clang's facts name them.
- `src/ir_walk.hpp`: small declaration and statement traversal helpers shared by
  IR transforms. Traversal is post-order for declarations; it is not a general
  visitor framework.
- `src/reflection.cpp`: the metafunction registry (a table of name and
  applier) and the order in which types are reflected and completed.
  Unregistered metaclasses are diagnosed.
- `src/metafunctions/` (namespace `reflection_detail`): the built-in
  metafunctions. Each applies to a `metafunction_context`, one type of the
  `reflection_state` that a program's types share (`metafunction.hpp`). The
  metafunctions are in `type_rules` (`@struct`, `@copyable`, `@value`'s base
  `@basic_value`, `@linear` and the like), `ordering`, `interfaces`, `enums`,
  `sum_types` (`@union`, `@adt`), `distinct_types` (experiment `newtype`) and
  `delegate`. `@enum`, `@flag_enum`, `@union`, `@adt` and the distinct types
  generate their members as Cpp2 text like upstream (`generated_text`),
  parsed into ordinary IR members; `@unit` makes its type an alias of
  `cpp2::quantity` from `runtime/cpp2units.h`. A metafunction that replaces
  data members its type still holds whole, as `@union` its alternatives,
  records their types in `held_types`, which bind like a data member's.
  What every type goes through is in `special_members` (which it declares,
  and those generated for it), `value_set` (what `(out this, that)`
  generates), `member_initialization` and `member_checks`. `type_lookup`
  finds the declaration a type names before the scope model exists.
- `src/declaration_rules.*`: the names a program may not declare, and the rules
  on declarations that hold once the metafunctions are applied, as that a
  function has a body and a virtual one states its return type.
- `src/generated_members.*`: parses metafunction-generated Cpp2 members into
  IR and maps diagnostics in them back to the source.
- `src/regex_metafunction.cpp`: the `@regex` pattern parser and the Cpp2
  matcher generator for upstream's `cpp2regex.h` runtime.
- `src/trait_metafunction.cpp`: `@trait` and `@impl` (experiment `trait`),
  which replace a trait type with a concept and generate, as Cpp2, the types
  that check and call its functions, an archetype, a `dyn_` type-erasing value
  type and function templates for calls `x.f()`; add the functions a trait
  provides to a type that implements it; declare each implementation
  (`__cpp2_implements`), which `piece_graph` puts before what names the trait's concept;
  and add `static_assert` checks as trailing Cpp1 text
  (`ir_declaration::trailing_cpp1`), which lowering emits after every
  function definition.
- `src/trait_names.hpp`: the names of what `@trait` generates and of what an
  implementation declares. `src/trait_lookup.*`: what the traits mean for a
  name or a call at a place in the scope model, as the functions of the
  traits in scope. `src/clang/trait_phrasing.*`: the wording of what Clang
  reports about the generated code.
- `src/autodiff_metafunction.cpp`: `@autodiff`, which generates derivatives
  as Cpp2 text and parses them into IR members before other reflection runs.
- `src/scope_model.*`, built by `src/scope_builder.cpp`: the scope tree (namespace,
  type, function, block, statement-parameter and function-expression scopes)
  and Cpp2 name lookup at a statement, parameter, declaration or source
  position. Function bodies, blocks and statement parameters are ordered: a
  local is visible from its own declaration onward, including its
  initializer. Namespace and type scopes are unordered. A function
  expression's scope is nested where the expression appears, and holds an
  entry for each capture `_N` (`declared_as`), which the name table binds
  the body's `_N` to and lookup does not find. The names an inspect
  alternative or a for-comprehension binds (`is T as n`, `do (x)`;
  `entry::is_expression_binding`) are locals of a statement-parameter scope
  nested where they appear, from the first name to the end of the
  alternative or comprehension. A binding `is T as n`, there or in a
  pattern test, has type `T`; any other binding's type is deduced. Members are
  visible through `this`, and `using` declarations and `using N::_;`
  directives are followed. A lookup point (`scope_point`) is where a
  source position is (`at`), or where an entry is declared
  (`entry::point`), from which its type, alias, target and bases name
  things. A dependent scope (`is_dependent_entry`) is a template parameter,
  an alias of a type that names one or a `decltype`, or a type nested in a
  template. The namespace-scope declarations of the Cpp1
  model are Cpp1 entries, which `lookup_cpp1` finds by the enclosing
  namespaces and ordinary lookup does not. The symbol resolver, the initialization and
  forwarding-return checks, the last-use analysis, the pointer checks, the
  UFCS member-call decision and the wrapping of deferred locals and `out`
  parameters use the one the translator builds from the reflected IR, so the
  IR holds no lookup results. `CPP2_UFCS_NONLOCAL` follows the emitting
  context, as upstream, rather than lookup.
- `src/symbol_resolver.cpp`: `resolve_names`, the scope lookup of each
  identifier token, of the qualifiers of a qualified name, of the names in
  string interpolations and of capture expressions, recording how each is
  used (name, qualifier, member, UFCS call, capture), and for the name `f`
  of a call `x.f(args)` or `x.f<T>(args)` of an unqualified `f` its call
  kind (`decide_member_call`). `name_table` holds the result for one
  translation, indexed by source position, with the scopes it was looked
  up in; the program's references are
  the names in it that name a symbol, and lowering, the expression renderer,
  `known_types` and safety read it. A qualifier
  `N` of `N::x` finds only a namespace, a type or a template parameter, so a
  local `N` does not hide it. A capture
  `x$` refers to what `x` names where its function expression appears; the
  capture `_N` that stands for it in the body binds to the capture, with the
  scope point where the function expression appears, so its type is that
  of what it copies (`name_table::at(text, index)` finds the binding of a
  token of a text, which a capture shares a position with; the expressions
  of a literal's interpolations, `interpolated_texts`, begin where their
  piece of the literal does, so they read it too). The name of a
  call `x.f()` on an object that visibly has no member `f`
  (a literal, a construction `T(...)`, or of a fundamental type or a type
  declared here without bases)
  refers to the `f` that UFCS calls; on an object whose members are not all
  known, such a name is recorded as a possible UFCS call and is not a
  reference.
- `src/member_calls.hpp`, `src/member_calls.cpp`: `decide_member_call`,
  what a call `x.f(args)` calls in Cpp1: only the member (`member`), the
  member if `x` has one and else `f(x, args)` (`ufcs`), or only `f(x, args)`
  when `x` visibly has no member `f` (`free`: a literal, an object of
  fundamental type, a construction `T(...)` or an object of a type declared
  here without bases and such a member, or `this` or `that` in one), with
  the function of a namespace that an enclosing type's members hide from
  the fallback, and what unqualified lookup of `f` finds. The name table holds the decision for each call in the
  source; the renderer decides a call in text that has no source position,
  as a generated one, by the same function. It also records for each call
  without template arguments whether it may call its namespace's function
  object for `f` (`name_resolution::function_object`): the call is no
  member call and needs no hidden-function wrapper, and `f` names nothing
  but namespace members; the binding table decides where it does.
- `src/declaration_bindings.hpp`, `src/declaration_bindings.cpp`: the
  binding table. Each name a declaration uses outside the declarations
  nested in it is a `declaration_binding`: the piece that uses it (template
  head, signature, declared type, value, body), what it binds to (a
  declaration, a local, a name qualified by a template parameter, a name
  Cpp1 code declares or may declare, or nothing found), and what the use
  needs of a declaration: declared; complete, for a type held whole or
  used as a qualifier, as is the template `tz` of `tz<int>::inner`; or
  defined, for a function or object in a constant expression (also in the
  template arguments of a type alias's value), a function
  whose result type is deduced, or an object a namespace object's
  initializer reads. What a use needs follows its context: an operand of
  `decltype` (in an expression or a type alias) is unevaluated, one of
  `sizeof` or `alignof` in a constant is a type held whole, a
  requires-expression needs the types it names only declared and its
  template arguments are constants, and a container holds its hasher or
  comparator whole. A type template of the program holds an argument whole
  where it holds that parameter: where an object member's type or its own
  alias value holds the parameter whole, or the parameter qualifies a name
  there or in a member function's signature or member type alias. A name in
  a template argument records which template and parameter its holding
  waits on; once the bindings are built, those holdings are decided by the
  templates' own bindings, each once, and a name in an argument not held is
  not held (`declaration_binding::held`) and needs a type only declared.
  The type aliases read `held` for the types they hold whole. A binding to a type records the first Cpp1 line that
  declares its name too, as `template<> class B<int>` specializes `B`.
  A call that `name_resolution::function_object` describes, of no support
  name, calls a UFCS function object (`declaration_binding::function_object`)
  where it is written outside function bodies: in a template head, a
  signature, an object's declared type, the value of a namespace object, a
  constant, a concept, an alias or a lazy member, or in the body of a
  function expression there, but not in a type's data member's initializer,
  which its constructors evaluate. This is the one decision: the renderer
  reads it (`declaration_bindings::calls_function_object`) for the call's
  name and marks such a call `CPP2_UFCS_OBJECT(f)`. Text that lowering
  parses again carries where it is written (a constant's value from
  `ir_declaration::alias`, a type alias's type from the span it
  begins), so its names are the source's. Text without a source position,
  which a metafunction generated or that is spelled before the names are
  bound (as reflection compares types), calls no function object. The
  layout reads the decision to find the declarations, template heads and
  concepts that call one, and the dependency graph to find the pieces that
  do.
  A name no Cpp2 declaration binds is
  bound to the Cpp1 declaration `scope_model::lookup_cpp1` finds, or else
  may be declared by a Cpp1 line that holds it or by the first `#include`,
  import or other line of the Cpp1 model that may declare any name. A
  macro's name is followed by a binding of each word of its definition,
  through the macros it names, looked up where the macro is named
  (`name_origin::macro`), by which a piece follows what a macro it names
  uses. A contextual keyword after `::` or `.`, as `next` in `a::next`, is a name,
  as is one called where an operand begins, `next(6)`, when lookup finds a
  function or object of that name there.
  Lowering orders the function and object definitions by the table, and
  finds through it the later constants that a Cpp1 line keeps after a
  declaration naming them, the aliases, constants and concepts that a
  concept, a type's template head or an early alias or constant names, and
  the concepts that name a late concept, which aliases and constants are
  defined early, and decides from the bindings and call kinds whether a
  function expression in a member function captures `this`. A binding to a
  Cpp2 declaration names that declaration, a function's by its overload set
  (its scope and name); one to no declaration of the program may name any
  declaration of its last part. The layout and the dependency graph match
  names by text only where the bindings hold no Cpp2 declaration: the words
  of Cpp1 lines and directives, a member of an object of unknown type, an
  operator of unknown operands and a literal's suffix. A declaration's uses
  of itself, as a function's recursive calls, are bound apart
  (`declaration_bindings::uses_of_itself`), which the dependency graph's
  waits read as other bindings; a function expression is located like a
  name, by where it begins. A declaration a metafunction generated,
  or whose value one replaced, is bound by lookup inside it: each of its
  texts (expressions, types, statements, member initializers) is tokenized
  at positions on line 0 and resolved where it is declared
  (`resolve_names_at`), a base `this: B` in its type, except a value the
  user wrote, as an `@enum` enumerator's, whose source tokens it binds.
  A member generated with its type's span, as `@delegate`'s forwarding
  functions, is bound so too; a special member a type gets without one
  written, which has the type's span too, names nothing.
- `src/operator_calls.hpp`, `src/operator_calls.cpp`: `operator_calls`, the
  operator functions a declaration's tokens may call, each with its
  operands' Cpp2 types when all are known (a literal, `this`, an object or
  parameter of a declared type, its data member, a construction `T(...)`);
  operators on fundamental or pointer operands call none. `operator_functions`
  indexes the program's operator functions, `begin` and `end` by name and by
  type: a call with known operand types, whose bases are declared here
  (`scope_model::base_of`), may call the members of those types and their
  bases and the free functions with a parameter of one of them or of a type
  not known; any other call, any function of its name (`calls_any`).
  `function_calls`
  finds the calls by name and the member calls `x.f(args)` with their
  arguments' and receivers' types, the same way, and `call_overloads` the
  overloads such a call may select. Lowering selects for a member call by
  the name table's decision: the overloads of `f(x, args)` for a call of
  kind `free`, the member functions of `x`'s type that `args` select when
  the name finds them, and else any function of its name.
- `src/declaration_order.hpp`, `src/declaration_order.cpp`: the dependency
  graph of emitted pieces. A node has a sort key (rank, line, column,
  kind). The component search
  (`strongly_connected_components`) is iterative. `break_cycles` removes
  edges until no node needs itself, offering each strongly connected
  component to a split callback, and returns a shortest cycle through the
  first node of each that no split broke; and `sort_by_first_need` orders the nodes
  so that each comes as early as the first node that needs it, directly or
  through others; a passing node places nothing and is taken as soon as it
  is ready, so it orders what needs it as edges to what it needs would;
  lowering orders the declarations and definitions after
  the forward declarations with these two. `visit_needs_first` places a node after what it needs,
  depth first with an explicit stack; lowering orders with it the members
  of a type, the nested types and out-of-line aliases defined after their
  type, the concepts, and the aliases and constants defined early.
  `nested_call` is a coroutine whose calls of others of its kind
  `run_nested` runs from one loop, so a decision that waits for those of
  the declarations it names, as whether an alias or an object is defined
  in the early phase, nests to any depth without growing the stack.
- `src/safety.cpp`: `analyze_safety`, which fills the plan, runs the rules on
  what each function returns and then those of one list that write nothing to
  the plan (`independent_rules`), and its flow analyses (`flow_analyses`):
  initialization, every path returning a value and unsequenced increments,
  clients of `flow::forward_analysis`. Also `member_copy_checker`
  (`member-copied-not-moved`) and `check_recursive_construction`. The checks
  it runs are in `src/check/` (namespace `safety_detail`), each file with a
  header of what others use, and sharing `known_callees.hpp`, how the callees
  of a call take its arguments, and `program_texts.hpp`, the text visitors:
  - `holder_sites.cpp`: `holder_sites`, the `flow::last_use_sources` of the
    definite last uses (`find_last_uses_with_holders`): the mentions in each
    text with what the known callees make of each (`move`, `inout` and
    lvalue-reference arguments), the uses through the holders mentioned
    there, and the locals whose destructors join. `holder_types.*` says
    what a type refers to, owns or observes, from the types alone, and
    `assignment_index.*` which values are assigned to each local, its parts
    and what its pointers point to; both are built before the sites.
    `holder_reach.*` finds from them what each local refers to, also through
    others (`holder_reach::reachable`). A
    holder whose type should decide (`decider`) marks its uses; the finder
    (`src/flow/last_use.cpp`) scans again without each set of them and gives
    a last use that only they keep `last_use::holders`, which the renderer
    writes as `cpp2::impl::last_use<decltype(h)>(s)`, and lowering lists each
    type's data (`owned_data_list`) for the runtime's `cpp2::impl::owner`.
  - `dangling.cpp`: returns and escaping captures that refer into the
    function (`owned-address-return`, `forward-return-reference`,
    `dangling-capture`), the other checks of returns (`deduced-return-list`,
    `hidden-named-return`), and the interpolations that a view or pointer
    outlives (`check_temporary_lifetimes`: `interpolation-lifetime`).
  - `comparisons.cpp`: `check_comparisons` (`comparison_checker`): chained
    comparisons and folds, and the `is`/`as` operand checks, which read no
    types.
  - `typed_detail.hpp` (namespace `typed_detail`): what the typed checks
    share: the texts of a declaration, the node of an expression and the
    type Clang gives it, in each instantiation. `code_facts.hpp` has
    `code_facts`, the facts of one file in one context, by the expression,
    name or declaration they are of.
  - `operand_types.cpp`: `check_operand_types`, a registered typed check:
    mixed-sign comparisons, narrowing literals and implicit narrowing,
    division by a literal zero, shift counts, `is std::nullopt_t`, pointers
    compared with string literals and calls of a pure virtual function.
  - `pointer_checks.cpp`: `check_pointer_safety` (`pointer_checker`), a
    registered typed check: null pointers, pointer arithmetic and `~`.
  - `language_rules.cpp`: argument markers, initialization order,
    own-name initializers, captures, namespace names, deduced lists, deferred
    references, `out` arguments for the plan, and `check_object_names`, a
    registered check.
  - `upstream_meaning.cpp`: `check_upstream_meaning`, a registered check.
- `src/flow/`: the flow analysis of a Cpp2 function body.
  `cfg.*` holds the evaluation order of an expression (`sequenced`,
  `read_before`, `evaluates_out`, `evaluation_groups` split at an early
  return of `?`) and the uses of locals in it (`local_use`).
  `dataflow.hpp` walks the structured control flow forward
  (`forward_analysis`): blocks, branches, loops analyzed again from their
  next iteration, jumps, throws and handlers, defers and returns, calling a
  client's hooks for each text, join, scope and exit. A path keeps the
  states of its locals in a persistent trie (`local_map`) that paths share
  until they change it, so a join (`join_locals`) visits only the locals
  its paths change. The walk reports nothing itself: a client decides what
  a path that ends a function body or a let-else's `else` block means. It
  also walks the control flow backward
  (`backward_analysis`), finding whether a local may be used later.
  `definite_init.*` is the definite initialization client: deferred
  locals, `out` parameters and named returns. `last_use.*` is the
  definite last-use client: the candidates (locals, parameters, bindings
  and a `move this` receiver's members), the mentions in loops, captures
  and contracts, the uses a holder pins, and the `inout-last-use`,
  `move-argument-held` and `move-only-held` diagnostics.
  Default-on integer division and modulo checks are emitted by the
  expression renderer, not by this analyzer.
- `src/capture_changes.*`: `unchanged_capture_lambdas`, the function
  expressions whose bodies change none of their captures, and those whose
  bodies only may change one through a use whose constness depends on the
  capture's type (a call of it, a member call, a subscript, a range `for`),
  which `analyze_safety` adds to its plan so lowering emits them without
  `mutable` (the latter only in a decision round before its bound).
- `src/no_return.hpp`: the functions known not to return
  (`no_return_functions`, `calls_no_return`, with the Cpp1 model's
  `[[noreturn]]` functions), where a path ends for the flow analysis and a
  `let-else` block.
- `src/include_policy.cpp`: standard-header inference and shared `#include`
  parsing.
- `src/included_headers.hpp`, `src/included_headers.cpp`: finding an
  included `.h2` header beside its includer and then in
  `translation_options::include_directories`, reading it through
  `translation_options::read_file` (an editor's unsaved text) or from disk,
  translating each once per translation (`included_headers`), and copying
  the declarations of a file's headers into `ir_program::included`
  (`add_included_declarations`). The scope model adds those declarations as
  entries of their namespaces and types with `entry::included`, whose
  scopes, as generated ones, hold no source position, and each with a Cpp1
  declaration of its `#include` line (`entry::cpp1`): a name bound to one
  is `binding_kind::cpp1` with that line, so the layout and the dependency
  graph order a use of it after the `#include`, and `known_types`,
  inspect patterns and lazy objects read them as the file's own. The
  namespace-scope declarations of the headers' Cpp1 lines are added to the
  file's Cpp1 model at the same `#include` lines, marked `included`
  (`add_included_cpp1_declarations`), so a name bound to one is ordered so too.
- `src/parser_context.*`: shared token cursors, balanced-delimiter scans,
  whether a `type` keyword is the marker of a type-id or the kind of a type
  declaration (`is_type_marker`, `is_type_kind`), and parser diagnostics, including those that give a Cpp1 declaration's Cpp2
  spelling (`token_cursor::diagnose_cpp1_declaration`).
- `src/expression_problems.*`: why an expression's text is not Cpp2.
  `find_expression_problem` gives the first problem in the tree and tokens of
  `parse_expression_text`: its code, the token it is on and its message. Each
  check of `problem_finder` finds one kind of problem, in the order of its
  tables; the parser maps the token to the source and reports it.
- `src/brackets.hpp`, `src/cpp1_text.hpp`: bracket and template-list
  matching over tokens, and the scanning of Cpp1 text: literals, comments,
  pp-numbers, whole-word matches and the reading of interpolations
  (`detail::read_interpolation`).
- `src/mentions.hpp`: the names an expression mentions (`for_each_mention`)
  and its compile-time contexts, for the flow analyses and checks. A name
  that the text itself binds, by an inspect alternative, a for-comprehension
  or a pattern test, is not a mention; the scope model says which names
  those are (`text_binding`), as it does for the exclusivity check.
- `src/lowering.hpp`, `src/lowering.cpp`, `src/lowering_detail.*`,
  `src/cpp1_expression_renderer.cpp`: Cpp1 rendering of a declaration or a
  piece of one (`render_declaration`, `render_function_signature`,
  `render_function_declaration`, the out-of-line members), expression text
  lowering, include deduplication, and source mapping
  (`output_builder`). `src/line_text.*` is rendered text in pieces with the
  marks on it, and `src/text_tags.*` finds the Cpp2 node that each part of
  text was made for. The type renderer
  qualifies a name of a nested type of a dependent base by that base where
  the type is written (`qualify_dependent_base_types` at the scope of its
  position), as Cpp1 needs it.
  `lowering_options` are what a piece is rendered with, with the groups
  `declaration_placement` (which declarations are defined late, early or
  out of their type) and `return_rendering` (how a `return` of the function
  is written); `declaration_form` is which form of one declaration to
  render, and does not reach the declarations nested in it.
  `render_lambda` renders a function expression as a lambda where it is used.
  `type_writer` writes a type's definition, with the access labels, bases and
  helper bases, and the members each on their source line.
- `src/line_marks.*`: the marks in rendered text that say where it does not
  follow the lines of its source (`line_mark_kind`), and `substitute_lambdas`,
  which replaces them with `#line` directives and the names of function
  expressions with their lambdas. No other file knows how a mark is spelled.
- `src/member_placement.*`: where the members of a type are defined and in
  which order, by the bindings of their names; it renders no text.
  `declaration_index` finds a declaration by symbol and its enclosing
  declaration.
  `decide_aliases` decides once from bindings (`alias_decider`) whether
  each type-scope object alias is defined in the class or declared there
  and defined after all type definitions: out of line when its declared
  type names a type of its outermost type, or its value names a member
  function of one, one of those types (other than the `sizeof` or
  `alignof` operand of a nested type complete in the class), or an alias
  out of line, which for an alias of an enclosing type is also one that
  names, through the aliases it names, the nested type enclosing the alias
  there. A qualifier of a constant or of a nested type, `outer::j`, is
  decided by what it qualifies. `nested_types_defined_after` gives from
  bindings the nested types defined after their type: one that evaluates
  a member function of the type, which the class does not need complete,
  or holds whole one that is, and `out_of_line_order` orders the
  out-of-line aliases and nested types by the members their bindings
  name. In the class, each member follows the members its declaration
  needs, by its bindings and those of the declarations nested in it
  (`class_member_needs`): the in-class aliases it names, the nested types
  it needs complete (through the types the type aliases it names hold, and
  the names a constant's value or a type's template head names), and for a
  constant the member functions its value calls; a nested type that an
  earlier member's declaration names is declared first. Whether a member
  function's result struct is defined after the type
  (`is_named_return_struct_defined_after`) reads the bindings of its named
  return types.
- `src/function_expression_index.*`: `function_expression_index`, the
  function that encloses each function expression, and which capture `this`
  or nothing.
- `src/cpp1_neighbors.*`: what a program's source holds around its
  declarations. `declaration_scan` indexes the source tokens and answers which
  operator functions a declaration, or a part of it, may call, by
  `operator_calls`; `cpp1_neighbors` holds the Cpp1 lines and directives after
  the leading lines and answers what they may declare, include or change for a
  declaration that moves past them (`cpp1_between`, `crosses_directive`): a
  Cpp1 line may declare a name bound to no declaration through its first part,
  and only an `#include` or import one qualified by `std`, and an operator
  function the declaration's operator tokens may call
  (`cpp1_model::operators`), and which later `#include` a namespace alias,
  using-declaration or using-directive of a `std` name follows, the last before
  its first use (`std_include_before_use`, where a use in a body or value that
  the piece graph defines with the definitions comes after the Cpp1 lines).
  `region_chains` gives the directive regions that enclose each line.
- `src/layout.*`: `program_layout` decides which using-directives are emitted
  early, which types each type needs complete, which constexpr functions are
  defined in place, and which types, members, aliases and constants are defined
  late, early or at their declarations (the member functions of a type template
  nested in a type whose `requires` clause names an enclosing type's member are
  always defined in their class, where the clause sees it). `bound_to` says
  what a binding names that ordering depends on (a Cpp2 type or concept, a
  namespace function or object, a declaration through a using-declaration or
  namespace alias, or what Cpp1 lines declare). No function declaration is
  placed outside the dependency graph: each is a piece that the graph places
  after what its template head and signature name, at its source position or
  before its first user. A Cpp2 using-directive stays in place when a part of
  its namespace's name finds a namespace alias or is bound to what a Cpp1 line
  may declare (`cpp1_neighbors::directive_names_cpp1`). Its graph of types
  needing others complete (`needs_complete`) has an edge for each binding of a
  type, of its data members or of its nested types' that needs a type complete,
  each concept a template head names, and each type a type alias so named holds
  whole or qualifies a name by (`alias_held`, which the piece graph shares);
  whether a declaration names something late (`names_late`), whether a constant
  or constexpr function is defined before a point (`defined_before`), and
  whether a member alias names a namespace function, read the bindings of its
  text, by symbol. `late_constants` decides which constants are defined late,
  and with them the members, types and aliases that name them. Each is built
  once per program, does not change after its constructor, and takes the
  analyses before it: `program_analyses` groups those that are known before any
  declaration is placed. They read the program's declarations through
  `ir_detail::emitted_declarations`, which skips the declarations that stand
  for function expressions, rendered where they are used.
- `src/early_definitions.*`: what is emitted with the type declarations, before
  the other declarations. `type_heads` knows from bindings which template heads
  name what is declared late, telling a use in a template parameter's default
  type or value from one in the rest of the head by position (the late
  concepts, by symbol, the constrained types, the types whose template heads
  call a UFCS function object); `declaration_forms` renders a type's
  declarations in each stage (early, defaults, late) and a type's definition;
  `early_definitions` decides from bindings which aliases, constants and
  concepts are defined with the type declarations, and in which order: one that
  names no function, object, concept, using-declaration, declaration of a Cpp1
  line or type declared late, and no other type unless it is a type alias that
  needs it only declared, is defined early after the candidates it names, each
  with the others declared with its name in its scope, as in the other branch
  of a conditional region.
- `src/piece_graph.hpp`, `src/piece_graph.cpp`: `piece_graph`, the order of
  the output after the type declarations. It makes the pieces (the runs of
  Cpp1 lines, the declarations at namespace scope, the definitions and the
  UFCS function objects), adds their edges by bindings (a member function
  without a body, as a pure virtual one, needs what it names only
  declared), using-directives,
  traits, operator calls, macros and runs, and the waits of definitions on
  constants and deduced functions by bindings, breaks the cycles it can, describes the
  rest (`cycle_errors`), and sorts the pieces
  (`sort_by_first_need`). An operator call whose operands' types are not all
  known may call any operator function of its name: its piece follows those
  through one passing piece of no text for the name and need, an operator
  set, so the edges grow with the pieces and the functions, not their
  product; a piece that is itself one of them follows the others directly.
  A cycle never cuts an operator set's edges: a piece cut from one follows
  instead those of its functions outside the cycle. A use of an alias
  template instantiates its value, so the operator functions the value
  may call, through nested alias templates, are needs of the user
  (`operator_need_finder::targets`), and a `sizeof` or `alignof` of an
  operator call in a signature needs the types of the operator's signature
  complete, as a default argument's call does.
- `src/operator_needs.*`, `src/ufcs_objects.*`: what the piece graph asks
  of the operator functions a declaration may call, and of the function
  objects that UFCS calls outside function bodies call.
- `src/declaration_checks.*`: the other errors of a program that no order
  of its declarations compiles, each a function or class that returns its
  diagnostics.
- `src/emitter.cpp`: `emit_cpp1` and `emit_program`, which build the
  analyses above in order and write a program: the generated includes, then
  through `program_writer` the preamble, the early phases (using-directives,
  type forward declarations, early aliases and constants, concepts, and the
  `std::hash` specializations of the `@hashable` types declared), the pieces
  in the graph's order with the namespaces reopened around them, each type's
  piece followed by the specializations of the `@hashable` types it defines
  that were not declared earlier, the trailing Cpp1 text and the lines after the definitions; then the function
  expressions substituted where they are named and the runtime headers the
  text needs. `region_writer` enters and leaves the directive regions
  around written pieces.
- `src/lowering_context.hpp`: `lowering_context`, the configuration of
  lowering one program: its runtime checks, experiments, lazy objects, name
  table, and lowering's tables of the program
  (declarations by symbol, bindings, alias decisions, the Cpp1 deduction
  guides, the named-return namespace). `emit_program` builds it once, and
  once more with the alias decisions of `program_layout`. Every expression renders with it
  through `cpp1_expression_options::context`, the type renderer takes it for
  the expressions in a type, and lowering's helpers take it as a parameter.
  An `unsafe` block renders with a copy without checks (`unchecked`). The
  renderers and lowering keep no state of the program outside it; the open
  `tag_scope`s of `src/text_tags.*` are state of the thread.
- `include/cppfrontier/options.hpp`, `include/cppfrontier/experiments.hpp`:
  `translation_options`, and the table of opt-in language experiments that
  stages query through `options.experiments.enabled("name")`; see
  `EXPERIMENTS.md`.
- `src/translator.cpp`: core pipeline and whole-file parallel driver, whose
  optional `finish` step runs on each result in the worker that translated
  it. `src/recovery.*` says which diagnostics to report after a syntax error.
- `src/language_server.cpp`: in-process document snapshots, symbols,
  diagnostics, go to definition, hover, references, rename, completion and
  signature help; with `src/lsp.cpp` and `src/lsp/`
  it is the `cppfrontier_lsp` library. It keeps the documents and their
  checks; what answers a request reads them only through its arguments, in
  `src/lsp/` (namespace `lsp`): `fact_entries` (what Clang bound each name,
  type and call to), `line_change` (what an edit changed), `check_result`
  (a check's result, and one of some bodies merged into the last),
  `definitions`, `rename`, `completion`, and `source_words` (lines and
  words). A document's included `.h2` headers
  are searched beside its file and in the `-I` directories of
  `initializationOptions.flags`, and an open document's text is used for a header
  at its path; a change to a document, or to a file at a path that an open
  document looked for a header at, translates again each open document
  that includes it (`dependents`). A document is translated
  (`translate_document`), then checked by Clang (`check_document`) with a
  `document_checker` of its own: its headers are translated again for
  Clang, as the command line does, and each check binds the translation's
  facts and runs the typed checks, on the headers' programs too when it
  parses every body, whose diagnostics are the headers'. A translation
  with errors is not checked. The first check, and one after the headers change, parses every
  body; after an edit a check parses only the bodies of the smallest
  declaration around each changed line (the source-line extents of
  `lowered_file::lines`), those of the declarations that depend on it
  (`dependent_declarations`), and the headers' function bodies, which the
  typed checks follow calls into, and keeps the last check's diagnostics and
  facts elsewhere, moved with the lines. A declaration depends on an edit
  when one of its facts refers to a declaration that begins or ends on a
  changed line, or one of its diagnostics has a note on one. An edit that
  changes more than the inside of the block body of a function that is not a
  template or a member of one, not declared with `==` and does not deduce
  its return type (`function_body::span`), may change what others find:
  then the declarations that name a declaration beginning in what it
  touched, those whose facts refer into it, and those with diagnostics
  depend on it too, and when the declarations to check then cover more than
  a quarter of the lines the edit is checked whole. The changed lines are a line diff of the
  last checked text (Myers', between the common prefix and suffix), so an
  edit may change several places, and one that changes more than 256 lines
  is checked whole. Until the check, the document has the last check's
  results outside the changed lines. `recheck_document` then
  checks it whole. Clang's diagnostics in a header are the header's
  (`diagnostics` of its URI), and those a check of some bodies does not
  report again stay until a whole check. Facts give, for each Cpp2 name,
  member, written type and call Clang bound: what it refers to (a call its
  callee), its hover text (`name: type`, a call's parameters with their
  passing and its result, a template's dependent name in each
  instantiation, and a type's name alone), and where it spells the name.
  A name declares what it binds when it is within that declaration. A
  definition is the innermost entry at the position, a name before the call
  around it: in this document a Cpp2 declaration's span, in a header the
  header's declaration, else the file and line Clang gives with the name's
  column on it; a declaration whose span does not begin with its name, as
  one lowering splits, is the source declaration of its name within it
  (`symbol`s), else its name on its first line. A metafunction's generated
  member is bound to what it is made for: an `@enum` value to its
  enumerator, a `@union` accessor to its alternative. A qualifier, which
  Clang binds only as part of the qualified name, and a name Clang did not
  bind go to what the translator finds: first its name table's binding of a
  name an inspect alternative or a for-comprehension binds; then what the
  name's reference names (a
  namespace alias itself, as a type alias, a using-declaration's name its
  target, and nothing for a member after `.`, which needs its object's
  type), in the header that declares it for a header's declaration (the URI
  of the open document at its path, else a `file:` URI). References are
  the entries of the open documents that refer to the same declaration,
  with the declaration's definition when asked.

  Rename searches the open documents and the lowered `.h2` headers that
  they include (with the header facts of an including document's last
  check that parsed every body); no other file is read for references. A
  name is renamed where it is the declaration's name or a name, member,
  capture `x$` or interpolation `(x)$` whose definition is that
  declaration; each occurrence of the name in Cpp2 code of a searched file
  must resolve (through the bindings, Clang's facts or the translator's
  lookup, as definition does), and every fact entry that refers to the
  declaration must be at one of those occurrences. It is rejected, with
  the reason, for: a position on a keyword, a comment or a string; a
  document with errors or not checked yet; a name whose target is not
  known, or whose instantiations of a template refer to different
  declarations; a declaration outside the searched files (a Cpp1 header,
  the standard library), on a Cpp1 line, or that a metafunction or the
  translator generates; a member of a type with a metafunction that makes
  or matches members by name (all but `@value`, the `@ordered` family,
  `@basic_value`, `@copyable`, `@copy_constructible`, `@hashable`,
  `@struct`, `@noncopyable`, `@cpp1_rule_of_zero`, `@print`, `@enum` and
  `@flag_enum`); a member function of a type with bases, or with the name
  of any `virtual`, `override` or `final` function; a `.h2` declaration
  without a workspace folder, or that a `.cpp2` or `.h2` file under the
  workspace includes (by file name, transitively, outside directories
  beginning with `.`) that is not open; any occurrence on a Cpp1 line, in a
  file without current facts, or spelled `__identifier__`; a new name that
  is not an identifier, is a Cpp2 or Cpp1 keyword or a contextual word
  (`in`, `is`, `as`, `final`, ...), `_`, or reserved (`__`, `_Upper`); a
  new name already written in code where the change could rebind a name:
  within the declaration enclosing a local, parameter or template
  parameter, and anywhere in the searched files for another declaration;
  and a free function called by UFCS (`x.f()`) on an object whose type is
  unknown or a class not declared in Cpp2, whose member of the new name
  would be called instead. Renaming one function of an overload set
  renames that function only, with a note saying how many keep the name.
  Cpp2 has no named arguments or designated initializers to rename.

  Completion reads the last check's facts and its translation: the current
  translation when it parsed and its text is the checked text, else the one
  that was checked, with the position mapped back through the lines changed
  since. It offers nothing in a comment, a string, a Cpp1 line or after a
  declaration's single `:`. After `@` it offers the metafunction names of
  the enabled experiments. After `x.` (a name chain of members from a name
  in scope or `this`) it offers the members of `x`'s type, ranked first:
  from Clang, for a class whose type a fact of the document has (its
  members and its bases', public ones only outside the class, without
  constructors, destructors and conversions), else the Cpp2 members of the
  scope model; then the functions in scope or in the type's namespace that
  a UFCS call could call: free functions whose first parameter is generic,
  a template parameter or written as the type's name. After `N::` it offers
  the members of the namespace or type `N` (a type's static members, types
  and `@enum` enumerators), and after `::` alone the global names. Elsewhere
  it offers the names in scope, the innermost first, then the Cpp2 keywords
  and contextual words. Each item has the declaration's kind and, as hover
  prints them, its type in Cpp2 or its signature with parameter passing.
  The members of a class that Cpp2 code does not declare are kept from the
  last check; the names of the `std` namespace are not offered.

  Signature help reads the tokens before the position, since the text need
  not parse, for the innermost `(` that is open and follows a name, or that
  follows the type of a declaration, `x: T = (`; one that only groups, or
  the parameter list of a declaration, is passed over. The name is looked up
  as completion does, with every overload: Cpp2 functions, and those of an
  included `.h2` header, as declared, and a class's member functions and, for
  a type's name, its constructors as Clang has them. The object of a UFCS
  call is in the label but is not one of the parameters. Another function
  that Cpp2 code does not declare, such as `std::max`, is known only where
  the last check has the call with the same text up to its `(`.
- `include/cppfrontier/lsp.hpp`, `src/lsp.cpp`, `src/lsp_main.cpp`: the
  `cppfrontier-lsp` executable, a JSON-RPC 2.0 adapter over `language_server`
  on standard input and output with `Content-Length` framing. It handles
  `initialize` (whose `initializationOptions.flags`, an array of command-line
  arguments read by `parse_command_line`, sets the options of every
  document's translation and check; a relative `-I` directory or
  `-borrow-rules=` path is in the first of `workspaceFolders`, else in
  `rootUri`, else in the working directory. The flags it takes are those that
  set what a translation is checked as or against: `-import-std`,
  `-include-std`, `-pure-cpp2`, `-std=`, `-fno-exceptions`, `-fno-rtti`,
  `-experiment=name`, the `-no-*-checks`, `-checked-arithmetic`,
  `-upstream-warnings`, `-view-capture-warnings`, the borrow
  checks' flags and `-I`. A flag that the command-line driver alone uses
  (printing, outputs, the Cpp1 file's content, `-c`, `-exe`, `-g`, `-O`,
  `-library-hardening`, `-translate-only`, `-experiment=list`), an unknown
  flag, a file and an invalid value fail `initialize` with `Invalid params`
  naming it),
  `initialized` (which, for a client that registers them dynamically,
  registers a watcher of `**/*.h2` files), `shutdown`, `exit`,
  `textDocument/didOpen`/`didChange`/`didClose` (each publishing
  diagnostics; a change gives the edited ranges or the whole text), `workspace/didChangeWatchedFiles` (a change to a header
  that is not open republishes the open documents that include it), `textDocument/documentSymbol` (flat `SymbolInformation`), and
  `textDocument/definition`, `textDocument/hover` (Markdown),
  `textDocument/references`, and `textDocument/prepareRename` and
  `textDocument/rename` (a `WorkspaceEdit` of `changes` by URI; a rejected
  rename is error `-32803`, `RequestFailed`, whose message gives the
  reason, and a rename of one overload is preceded by a
  `window/showMessage` saying so), `textDocument/completion` (a
  `CompletionList` with `kind`, `detail` and `sortText`, triggered by `.`,
  `:` and `@`), and `textDocument/signatureHelp` (`SignatureHelp` with
  parameter labels as offsets, triggered by `(` and `,`; the active
  signature is the first that takes the arguments written); the workspace folder is the first of
  `workspaceFolders`, else `rootUri`. Opened and changed documents are translated
  once no further input waits or before a message that opens or changes no
  document, so a burst of changes translates the latest text of each, then
  each open document that includes one and was not translated after it,
  once, and each publishes the translator's diagnostics with Clang's from
  its last check outside the changed lines. `check` then checks each
  translated document and publishes the diagnostics that changed, its own
  and its headers' (a header that is not open under its `file:` URI,
  without a version); `run` checks once no input waits, and before any
  request but an open or change, and once no input arrives for 400 ms
  (`idle`) starts building each checked document's declarations preamble on
  a thread of its own (`prepare_document`), which a check after an edit
  reuses but neither builds nor waits for, and checks a document whole. A
  whole check that `idle` makes ends, and
  stays to do, once input waits (`document_check_options::stop`, asked
  between top-level declarations). Closing a document republishes its headers.
  It converts between byte columns and UTF-16 code units, in which a leading byte order mark, which the translator skips, is a
  character of a document's first line, though not of a closed header's
  file, which an editor opens without it. It exits 0 after `shutdown` then `exit`, else 1. Editor features use
  the compiler's own tokens, symbols, diagnostics and source maps; there is
  no second grammar.
- `include/cppfrontier/json.hpp`, `src/json.cpp`: the JSON reader and writer
  for the LSP adapter and source maps.
- `src/clang/session.hpp`, `src/clang/session.cpp`: `clang_session`, which
  parses translated Cpp1 from memory with Clang 21 in process
  (`-fsyntax-only`, no error limit), against the runtime that CMake
  precompiles with `-fpch-instantiate-templates` for the session's standard
  and standard library mode (`build/clang-pch/`), and returns the `ASTUnit`,
  with its `Sema`, and each diagnostic at its `#line` location. The
  precompiled runtime records its input files' contents
  (`-fvalidate-ast-input-files-content`), so a file whose modification time
  alone changed still matches it; a changed file fails each translation with
  an error that names the rebuild. `src/clang/` is the
  `cppfrontier_clang` library, built without RTTI, and the only code that
  includes Clang's headers; `session.hpp` only declares Clang's types.
- `src/command_line.cpp`: the command line's flags, read by
  `parse_command_line` for `src/main.cpp` and for the language server's
  `initializationOptions.flags`; each flag is marked as setting the
  translation (`translation_options`) or only the driver.
- `src/main.cpp`: the command line, compatible with upstream's: its flags and
  unique prefixes (`-help`, `-version`, `-verbose`, `-quiet`,
  `-format-colon-errors`, `-emit-cppfront-info`, `-clean-cpp1`,
  `-line-paths`, `-import-std`, `-include-std`, `-pure-cpp2`, `-no-*-checks`,
  `-output`, `-cwd`, `-fno-exceptions`, `-fno-rtti`), status lines and
  `file(line,col): error:` diagnostics, default output paths, `.h` header
  guards, and exit codes, plus `-j N`, `-source-map file`,
  `-experiment=name`, `-checked-arithmetic`, `-I directory` (the directories included `.h2`
  headers are searched in) and `-MF file` (a Make dependency file of one
  input's output file, which is not stdout, on the input and the headers it
  read, written when it translates); `stdout` as the path of `-output`,
  `-source-map` or `-MF` is the stream. Upstream's `-debug`, `-_debug` and
  `-_gen_build` are unknown flags. It differs from
  upstream where upstream is silent or unsafe: every flag is validated before
  any file is translated, a flag missing its argument and a nonexistent
  `-cwd` directory are errors, `--` ends the flags, `-pure-cpp2` does not
  accept `.h2` files, `-output file` with several inputs is rejected, an
  output, source map or dependency file path that resolves to the input file
  or to a header it includes, which is then neither written nor removed, and
  an output path that an earlier input already writes are errors, an output file in a missing or read-only
  directory is an error, and `-line-paths` names standard input `stdin`.
  Each translation produces its output in one buffer; the CLI writes it to a
  sibling temporary file and renames that over the target, keeping an
  existing file's permissions, and writes in place a target that is not a
  regular file, has other hard links, or is in a directory where the
  temporary cannot be created. Unless `-translate-only` is given, each
  translation without errors is checked by Clang in process
  (`-fsyntax-only`; with `-c` or `-exe` compiled to an object file), bound,
  and run through the typed checks, and its Cpp1 is written only when none
  of them reports an error; `-std=` selects the standard Clang uses, with
  libstdc++. `-exe` links the objects with the clang++ driver; `-g` and
  `-O<level>` (0, 1, 2, 3, s, z, g) apply to the code `-c` and `-exe`
  generate, and `-library-hardening` defines the standard library's
  hardening macros for them, parsing without the precompiled runtime. `-translate-only` cannot be combined with `-c` or `-exe`. A
  translation with errors, the translator's or Clang's, removes the regular
  files at its output, source map and dependency file paths, which an
  earlier run left.

## Layers

The parser, the analyses (`src/flow/`, `src/mentions.hpp`,
`src/declaration_bindings.*`, `src/known_types.*`) and the checks do not depend
on lowering: they take what they share with it from `expression_queries`,
`interpolation` and `source_nodes`. Only `lowering`, `layout`, `piece_graph`,
`emitter` and the type renderer include the expression renderer or
`lowering_detail`; `check/comparisons.cpp` does too, for `is_type_subject`.

Lowering runs before Clang with the translator's own type model
(`src/known_types.*` and the Cpp1 model); the typed checks and the decision
round read Clang's facts. These headers are the boundaries between the
translator and Clang, and none of them includes Clang's:

- `src/clang/` is the only code that includes Clang's or LLVM's headers. It
  is its own library, `cppfrontier_clang`.
- `src/clang/binder.hpp`: `clang_facts`, the `facts` of one parsed
  translation, and the ways to build them: `bind_translation` parses a
  `lowered_unit` with a `clang_session` and binds it, and `bind_facts` binds an
  `ASTContext` already parsed. `src/clang/fact_interner.*` makes the facts'
  tables of types, declarations and callees. The binder walks the AST of the main file
  and the lowered `.h2` headers, instantiations included, and finds the
  Cpp2 node each Clang node's location was made for in its file's lowered
  map, the files read as one text one after another. It decodes the idioms lowering
  writes (`src/clang/idioms.*`): `CPP2_UFCS` and `CPP2_UFCS_NONLOCAL` calls,
  to the member or free function called; an inspect's called lambda; the
  `is`, `as`, `is_value` and `type_is` functions; a constructor's member
  initializers; template value arguments; captures `_N`; and the lambda
  with a using-declaration around a UFCS call whose fallback a member
  hides, as the call. A cv-qualified or pointer type, whose qualifiers
  and `*` Clang does not locate, binds to each type node around the text
  of the type it wraps. Each function
  or class instantiation is a context, as is each constructor and
  assignment that one Cpp2 `operator=` lowers to; a query in the pattern
  of such a function answers when its functions agree. Several Clang nodes
  for one Cpp2 node in one context are a pack's elements when they come
  from an expanded pack. `src/clang/type_printer.*` spells types in Cpp2,
  as `*const i64` or `std::vector<i32>`. `satisfies` knows the concepts the
  program itself checks a type against. The command line binds every
  translation that Clang checks, and the language server each check of a
  document.
- `src/clang/body_summary.*`: `body_summaries`, what the body of a Cpp1
  function a call resolves to changes in structure (its object, what its
  reference parameters bind), read from Clang's AST when first asked and
  kept per function; `clang_facts::effect` answers from it while the AST
  lives, for `invalidated-view`.
- `src/clang/preamble.hpp`: `document_checker`, which checks one document's
  translation again after each edit. A prefix of its lowered text is a
  Clang `PrecompiledPreamble`, chained on the precompiled runtime and built
  with `-fpch-instantiate-templates`, which later checks reuse while that
  text and the lowered headers do not change: the text before the first
  function definition that the last parse found (`HandleTopLevelDecl`), or
  before the first one after the last include whose declarations it read,
  so that a header included after a definition is in it; else the leading
  directives, the runtime and the includes. A check of a body after it
  parses no declaration, class or default member initializer again, nor
  instantiates what they instantiate. A preamble whose build reports a
  diagnostic is not kept, and its text then gets the directives' preamble.
  Only `prepare` builds the declarations' preamble, on a thread of its own
  with its own invocation, file system and Clang instances; checks go on
  with the preamble they have until the build ends, and the next check
  keeps what it built. An edit that moves the declarations' lines, as a
  line inserted above them or in a member function's body does, changes
  only their `#line` directives and the blank lines that lowering places
  lines with. A text that differs from the preamble's prefix only in those
  (`move_prefix`), and whose prefix holds no raw string literal, line splice
  or source location, is checked with the preamble: the parse reads the
  preamble's prefix followed by the rest of the text, the lowered map's
  offsets in the prefix are moved to the preamble's text, and before the
  parse the line table of the preamble's part of the main file is replaced
  with entries that place each of its lines where the text has it
  (`place_lines`), so that diagnostics, facts and presumed locations are
  those of a parse of the text itself. A preamble's part of the main file
  is a `FileID` of its own (`getPreambleFileID`), which the binder and the
  diagnostics count as the main file. `document_check_options::bodies` names the
  source lines whose function bodies a check parses, by the presumed
  (`#line`) line of each function definition in the main file
  (`shouldSkipFunctionBody`), and the bodies of the lowered `.h2` headers,
  which the typed checks follow calls into, are parsed too where the
  preamble does not hold them; a check of no bodies parses the main file's
  declarations only. `analyze` gets the parse's `clang_facts`.
- `src/clang/compile.hpp`: `compile_lowered` compiles a `lowered_unit` with a
  `clang_session`, to an object file or syntax only, and returns Clang's
  diagnostics as Cpp2 `diagnostic`s; `compile_options::analyze` gets the
  translation's `facts` when the parse ends. `finish_parse`
  (`src/clang/finish_parse.hpp`), which `document_checker` ends a parse with
  too, decides another round or else reports what Clang does not, translates
  the diagnostics and binds the facts. `src/clang/unit_sources.*` finds the
  lowered file of the unit that a location of the parse is in, and its offset
  in them all.
  `src/clang/diag.*`, a
  `DiagnosticConsumer`, prints each type argument with the type printer,
  places a diagnostic in the lowered map (a `CPP2_UFCS` call at its name, a
  copied token by its column), keeps one error per Cpp2 statement or
  declaration and drops instantiation context and notes outside the main
  file; a template's instantiation from the main file becomes one note.
  A runtime function template's `static_assert`, which Clang reports once
  per specialization, is repeated at each other call of that specialization
  in the main file, so each failing `as` or held `move` argument has its own
  error. A `.h2` header's translation, parsed as the main file, gets
  `-Wno-pragma-once-outside-header`.
  `compile_decided` runs the decision round (decisions 43, 46 and 48): the
  first lowering moves every definite last use and emits without `mutable`
  every function expression whose body only may change a capture
  (`translation_input::decided` engaged and empty), and while a parse
  with errors finds more last uses to keep unmoved or function expressions
  to make `mutable`, it lowers again with all those found, to a fixed
  point, for at most `max_rounds` (5) parses. The last parse the bound
  allows is lowered `at_bound`, every definite last use unmoved and every
  such function expression `mutable`, with the `decision-round-bound`
  warning; its errors are the program's. With `-translate-only` there is
  no round: lowering keeps unmoved a last use that a callee the translator
  knows takes by non-const lvalue reference, and makes `mutable` every
  function expression whose body may change a capture
  (`translation_input::decided` not engaged), so a program that compiles
  only as the round lowers it may not compile; such a port says
  `// decided-by: clang`, and its `ports-gcc` run only translates it.
  The language server makes the same rounds (`decision_rounds`) in each check
  of a document. A whole check decides afresh and keeps the headers as it
  lowered them; a check of some bodies starts from those headers and decides
  for the bodies it parses, so that only an edit of a function that needs
  another round takes one.
  A function expression lowered without `mutable`
  (`lowered_file::assumed_const`) that holds an error, the innermost one
  around it, is `mutable` in the next parse.
  `src/clang/decide.*` finds the last uses to keep unmoved: each last use's name in the AST,
  instantiations included, and the call it is an argument of; for a call
  that is ill-formed with it moved (a `RecoveryExpr`, a deleted or invalid
  callee, the UFCS receiver's failure overload), `src/clang/oracle.*` asks
  Sema, in a `TentativeAnalysisScope`, for the call with every last use
  among its arguments unmoved, and the parameter that binds it there, also
  through the runtime's forwarding helpers (`cpp2::impl::braced`). One bound
  to an lvalue reference, or the object of a UFCS call whose failure
  overload asserts `cpp2:inout-last-use`, is kept unmoved; so is,
  speculatively, one whose binding is not known, or one with no resolved
  use on a line with an error that no decided last use explains, as in a
  pattern whose instantiation failed. After a parse without errors,
  `report_copies` finds the last uses kept unmoved that copy
  (`lowered_note`'s `unmoved_note` marks them) and moves each once more
  in another round (`decisions::retry`); one kept unmoved again is
  `last-use-copied`. A written move (`move_note`) that copies is `move-copies`.
  `src/clang/phrasing.*` gives each Clang diagnostic ID its code and
  message, and a runtime static assertion (`cpp2:<code>: `) the code it
  names, with the function, object, argument and `as` types read from its
  instantiation notes; a warning of undefined behavior (`undefined_behavior`)
  on a Cpp2 line, of the main file or a lowered header, is an error. An
  error with a note inside a `requires C else "message"`
  (`lowered_file::constraint_messages`) ends with the message; for a
  CPP2_UFCS call, whose failure overload has no such notes,
  `diag_translator::ufcs_reports` has Sema resolve the calls of its lambda's
  body again. `src/clang/delete_through_base.*` reports, as
  a Clang warning whose message begins `cpp2:<code>: `, each conversion of
  an owner of a `D` to `std::unique_ptr<B>` where `B`'s destructor is not
  virtual, read from the constructor, assignment and `reset` calls of the
  main file and the lowered headers when the parse ends (in
  `compile_lowered`, after the decision round), and from the functions
  defined elsewhere that they call, directly or not, each read once and
  reported at the main file's or header's call.
  `src/clang/declared_noexcept.*` reports, as a Clang error with such a
  message, each expression that may throw in a function declared
  `noexcept` (experiment `checked-noexcept`).
  `src/clang/unknown_holder.*` reports, as a Clang error with such a
  message, each call of the
  runtime's `last_use`, `last_use_forward`, `last_use_argument` or
  `last_use_move_only` in those files whose holder set moves only by
  `cpp2::impl::owner`'s default for a class the trait does not know: it
  reads the instantiated `owner<H>`, follows the trait's walk of `H`
  through the `owns_data` specializations and `__cpp2_data` lists Clang
  instantiated to the classes the default was applied to (for a smart
  pointer's `pointee<T>` that lists `unknown`, `T`), and reports
  when one of them refers (`type_shape::refers`), no holder of the set
  owns its data otherwise, and the call's result may be moved from: bound
  to an rvalue reference parameter or the object of a `&&` member
  function, through `std::move` and `std::forward`. A forwarding reference
  parameter of a function template moves it only where the instantiated
  body moves that parameter, and an argument that a function's braced
  result binds to a reference member, `return {f, std::forward<T>(p)};`,
  only where a member function called on that result moves the member.
  These two general rules follow a `CPP2_UFCS` call's object and arguments
  through the runtime's `ufcs_function`, `ufcs_receiver` and the lambda into
  the call the lambda makes, without naming them; the unit tests of UFCS
  calls that move and that do not (`[clang-diag]`) check that the runtime
  still has that shape. The translator adds the line of the holder's later
  use. `src/clang/type_shape.*` holds what the binder and that check
  read of a class: its borrow markings and whether it refers. A diagnostic in a lowered `.h2` header
  (`lowered_unit::headers`, which the command line fills, its nodes in file
  n for header n - 1) that no location in the main file places is placed in
  the header's map, without notes, and returned under the header. A
  diagnostic that no map places is returned in Clang's form.
- `include/cppfrontier/lowered.hpp`: lowering output tagged with its Cpp2
  nodes, `translation_result::lowered`. A `cpp2_ref` names a node by file,
  span and `node_kind`; a `lowered_file` maps byte ranges of its text to the
  nodes they were made for, properly nested, with a `piece_role` saying
  whether the bytes copy Cpp2 tokens, are an idiom made for the node, pass a
  Cpp1 line through, or are a directive. Its `lines` record the source line
  each piece of text begins, from which `line_map()` derives the source map.
- `src/facts.hpp`: `facts`, the abstract interface to what the compiler
  knows about a Cpp2 node in a context, the template pattern or one
  instantiation: its type, value category, callee with parameter passing,
  declaration and pack expansion, and of a type its spelling, ownership and
  concepts. `std::nullopt` means unknown or dependent. `file_facts` reads the facts of one file, the main file or a header,
  as that file's program's: its nodes in file 0, and a declaration in
  another file as none of its own.
- `src/check/unit.hpp`: `unit_declaration_of`, the Cpp2 declaration in any
  file of the unit of a callee or type, and `for_each_instantiation`, which
  runs a check in each context of an entity and reports each diagnostic
  once, naming the instantiation it was first found in.
- `include/cppfrontier/decisions.hpp`: `decisions`, the lowering choices
  that depend on a callee: the definite last uses to pass without a move
  and the function expressions to make `mutable`, which the decision round
  fills (`translation_input::decided`).
- `src/check/check.hpp`: `check`, the entry of a check registry: its name,
  phase (`pre_clang`, or `typed` with `facts`), the options that enable it,
  and the function that reads a `check_input` and edits the
  diagnostics. The registry (`src/check/runner.*`) holds the pre-Clang
  checks and the typed ones. The command line runs the typed phase after
  binding, on the file's program and on each `.h2` header's,
  whose diagnostics are the header's. Without Clang, with `-translate-only`, and for a
  translation the translator itself rejects, the typed checks do not run.

Unit tests of code that reads `facts` use `tests/support/fake_facts.hpp`,
which answers from tables the test fills in. The pipeline above uses only
`check.hpp` of these headers.

### Adding a typed check

A check that needs what Clang knows, such as the function a call resolves
to or the type of an expression, is a typed check; `src/exclusivity.cpp` is
the example to copy.

- One file, `src/<name>.cpp`, defines
  `check_<name>(const check_input&, std::vector<diagnostic>&)`, and one line
  in the table of `src/check/runner.cpp`, with its declaration beside it,
  registers it with `check_phase::typed` and its experiment, if it has one.
  The experiment gate is the registry's: the check runs only when
  `options.experiments` enables it.
- The check reads the IR and the scope model, and asks `*input.types` about
  Cpp2 nodes; it changes neither. A node is a `cpp2_ref`: a declaration's
  is `declaration_node`, an expression's `expression_node(text, node)`
  (`include/cppfrontier/lowered.hpp`), the call node of a call and the
  operator node of a binary or assignment operator, whose callee is the
  operator function Clang chose. A declared object's is the name node at
  its name.
- Every answer is optional: `std::nullopt` means Clang said nothing, for an
  unbound node, a dependent expression or a library declaration, and the
  check skips what it does not know rather than guess.
- The check runs on the main file's program and on each included `.h2`
  header's, each with its own facts (`file_facts`), in which the file's
  nodes are in file 0 and a declaration of another file has no Cpp2 node.
  A check that reads code of another file, as `check_invalidated_view` reads
  the body of a header's function that the file calls, finds the file
  through `input.unit`: the declaration's node in `unit->all` names the
  file, whose program and facts `unit->files` holds. `unit_declaration_of`
  (`src/check/unit.hpp`) gives a declaration's Cpp2 node with its file's program
  and facts. A check asks it whether a callee, type or object is declared
  in the unit, the file or a header, and finds its `ir_declaration` there:
  `check_exclusivity` which callees it checks, `check_operand_types` a
  callee's parameters, `inspect-exhaustiveness` a sum type's cases. A
  `callee_info::cpp2_declaration` or `decl_info::cpp2` alone answers only
  for the checked file. The unit is null when a program is checked alone,
  as in unit tests.
- Code in a template is bound once per instantiation. The check runs over
  each declaration with `for_each_instantiation(facts, entity, ...)`,
  passing the context to each query; a diagnostic is reported once, with
  the instantiation it was first found in. A function expression's code is
  bound in the contexts of the declaration it is written in.
- `check_<name>` returns at once when `input.types` is null, which the
  pre-Clang phase passes.
- Unit tests build the facts with `fake_facts`, taking the nodes from the
  translation's `lowered.main.map`, and run `run_checks(check_phase::typed,
  ...)`; a callee's `function` names a `decl_info` whose `cpp2` is its
  `cpp2_declaration`, as the binder's do; tests that need Clang's own answers bind the translation in
  process (`bind_translation`), as `tests/unit/experiment_exclusivity_test.cpp`
  does. A port whose expected errors only the typed check reports says
  `// errors-from: clang`, so that its `ports-gcc` run, which has no Clang,
  expects it to translate.

## Representation Boundaries

`translation_options` controls optional lowering behavior:

- `check_division_by_zero` (default `true`, CLI `-no-div-zero-checks`/`-no-d`)
  enables integer division and modulo checks.
- `check_subscripts` (default `true`, CLI `-no-subscript-checks`/`-no-s`)
  enables `CPP2_ASSERT_IN_BOUNDS` on single-index subscripts.
- `check_null_dereference` (default `true`, CLI `-no-null-checks`/`-no-n`)
  enables `cpp2::impl::assert_not_null` on postfix dereferences: a raw or
  smart pointer, `std::optional`, `std::expected`, and any other class `P`
  with a unary `*`, a test for `bool` and `p == P{}` that is not an iterator
  (`cpp2::impl::Nullable`).
- `exceptions` (default `true`, CLI `-fno-exceptions`/`-fno-e`) emits
  `#define CPP2_NO_EXCEPTIONS Yes` before `"cpp2util.h"` when disabled.
- `rtti` (default `true`, CLI `-fno-rtti`/`-fno-r`) emits
  `#define CPP2_NO_RTTI Yes` before `"cpp2util.h"` when disabled.
- `check_comparisons` (default `true`, CLI `-no-comparison-checks`) lowers
  `<`, `<=`, `>` and `>=`, alone or chained, through `cpp2::impl::cmp_*`.
- `check_invalidated_view` (default `true`, CLI `-no-invalidated-view`)
  reports the uses of invalidated borrows that the typed check
  `invalidated-view` finds, which finds the temporaries that borrows
  outlive (`dangling-view`) in either case; with it `check_escaping_store`
  (default `true`, CLI `-no-escaping-store`) reports a borrow of a local
  stored where it outlives the function.
- `check_use_after_move` (default `true`, CLI `-no-use-after-move`) runs
  the typed check `use-after-move`, a warning.
- `upstream_warnings` (default `false`, CLI `-upstream-warnings`) runs the
  check `upstream-meaning`, which warns of code that upstream accepts too and
  gives another meaning ([UPSTREAM_DIFFERENCES.md](UPSTREAM_DIFFERENCES.md)).
- `view_capture_warnings` (default `false`, CLI `-view-capture-warnings`)
  has `check_invalidated_view` warn of an escaping function expression that
  captures a caller's view by value (`view-capture`).
- `default_borrow_rules` (default
  `true`, CLI `-no-default-borrow-rules`) loads `runtime/borrow-rules.txt`,
  the standard library's markings, and `borrow_rules` (CLI
  `-borrow-rules=path`) adds rules files; every typed check reads their
  markings.
- `standard_library` (CLI `-include-std`, `-import-std`) defines
  `CPP2_INCLUDE_STD` or `CPP2_IMPORT_STD` instead of inferring standard
  headers; `-include-std` wins.
- `pure_cpp2` (CLI `-pure-cpp2`) rejects Cpp1 lines and implies `-import-std`.
- `line_directives` (default `true`, CLI `-clean-cpp1`) emits `#line`.
- `emit_version_info` adds a generator comment.

`translation_input` is one file to translate: its source, its path in `#line`
directives (absolute with `-line-paths`), the name of its `#ifndef` guard and
the decision round's choices.

Positions are source lines and byte columns; the LSP adapter converts columns
to UTF-16. The lexer emits only non-empty lexemes, the last token of a
section ends at the section's end, and the parser appends an end-of-file token
positioned at the end of the source.

Lowering produces pieces of text (`line_text`) that each begin on a
recorded source line, and both the `#line` directives and the source map are
derived from those lines.
Lowering tags the text it makes with the Cpp2 nodes it was made for
(`lowering_detail::tag_scope`): declarations, parameters, statements and
locals, and in expressions calls, names, operators, literals and types. A
scope opened for a node closes with the text made while it was open. Text
is made as strings, so a scope that closes with a string passes it, with the
tags made inside it, to the scope around it, which finds the string in its
own text: at token boundaries, outside the text its inner scopes tagged
already, and in the order the strings were made. Text cut from a string
that a scope closed with keeps its tags (`retagged`), without those whose
text changed in place; text made only to be compared drops its tags
(`discarded_tags`); and text made before text that precedes it in the
output, such as an inspect's subject, holds its tags until then
(`held_tags`). A scope over a `line_text`
adds its tags as marks, which follow the text through appends, in-place
edits and the substitution of function expressions; the `output_builder`
places the declarations closed outside any scope in the text appended to
the output. Strings made and not emitted, such as a rendering a check
compares, leave tags that are not found, or are found in the wrong place;
`output_builder::finish` keeps a tag only if it nests in the ones around it,
does not repeat one, and its node lies in the declaration around it (a
statement's node is its first token). A tag is `verbatim` only if its text
is its node's source text. A statement on a later source line than the line
the output would map to is preceded by line breaks, and one on an earlier
line gets a `#line` (`place_on_line`), as does a `next` clause, whose
directive goes back. A constructor's member initializer from a `member =
value;` statement is placed on the line of its value, and a named return
value on the line of its name. A base or member initializer, or an
assignment's leading assignment, that copies a member's declared initializer
is on the line where that value begins, and the next one from no line of its
own goes back to the line before it. A piece that begins a later line drops
the spaces that end the line before it. A `requires` clause's
constraint, in each declaration and definition that copies it, each base in
a type's head and a helper base's copy of its member's default are on their
own lines: `on_copied_line` puts `copy` and
`resume` marks around the copy, which `substitute_lambdas` replaces with a
`#line` to the copy's line and one back to the line the text after it has
without the copy. A statement or contract a metafunction
generates is on its function's line, which is the type's, and a member
generated in a type body begins on the type's line, with a `#line` back to it.
A parameter on a later line of its signature begins on that line, in each
declaration and in a function expression's lambda. An inspect's subject,
the argument its lambda takes after the alternatives, gets a `#line` back to
its own line, and the text after the inspect on its last line, other than
closing brackets and semicolons, a `#line` to that line: the renderer marks
them with `back` and `ahead` marks, which `substitute_lambdas` replaces. A `#line` in a macro argument is
undefined, so the argument of `CPP2_TYPEOF`, `CPP2_ASSERT_IN_BOUNDS` or a
division check drops its marks, and the macro call is followed by a `#line`
back over the lines they went back; there, text after an inspect's subject or
after a copy that spans lines is on later lines. A function expression in such
an argument follows a `macro_lambda` mark: its lambda has no `#line`, nor does
the text after it up to the macro call's end, which is followed by a `#line`
where the lines differ.
The copy of the subject in its parameter's type, and each alternative's
guard and value, are on their lines, and an alternative's value follows its
unevaluated copy with a `#line` back to its first line. A division check's
copy of its numerator, the target's copy in `CPP2_TYPEOF(v){...}` of an
assignment from a list, the returned value's copy in the `static_assert` of a
`forward` or deduced return, and an inspect alternative's tests, bindings and
binding guards, each a copy of its patterns, are on one line
(`on_one_line`); a raw string's line breaks in the first three are followed
by a `#line` back.
A let-else declaration holds its value in a reference, from which its
names, objects of their own, are initialized on its line after the `else`
block, and an operator constraint's `static_assert` on a deduced object is on
the object's line. A value on a later line than its statement
or declaration begins, such as an initializer after `x :=` or `x: T ==`,
an enumerator's value, a parameter's default, a returned value after
`return`, a contract's condition, outside a constructor's member
initializers, or a UFCS call's first argument, keeps the line breaks before
it; in UFCS, those after the object count, so each call of a chain that
spans lines keeps its arguments on their line. A closer that the renderer
writes itself, as a UFCS call's `)` or a checked subscript's, or after a
trailing comma it drops, keeps the line breaks before it and the comma.
A function expression's name in a text is followed by the line breaks the
expression spans, which its lambda's lines replace, and text after a lambda
whose line differs from the text's gets a `#line`. A contract check whose
condition spans lines gets a `#line` back to the contract's line before its
`report_violation` call, and before the runtime copy of the condition in a
`==` function, since the call reports the line it is on.
`translation_result::source_map` (`lowered.main.line_map()`) has one entry
for each generated line with a source line: the line its `#line` directives
imply. `-clean-cpp1` omits the
directives but keeps the map.
A line whose implied line passes the end of its declaration, such as a
generated `@regex` matcher, is unmapped. Within a declaration a mapped line
goes back only for a statement that shares a source line with an earlier one,
for a loop's `next` clause, which follows the body, for an inspect's
subject and an alternative's value after its copy, for a member's
declared initializer that a function copies, which may precede the function,
and for the text after a copy that `on_copied_line` marks; a type's out-of-line
members start at their own source lines. A line of code past the last source line of
its declaration, such as a generated `return *this;` or the `}` of a function
whose statements lower to several lines, is on that last line
(`within_declarations`), except in parentheses opened since the last `#line`,
which may enclose a macro argument. So every line of code but such a one has
a source line. A `#line` without the file name is emitted only where it
changes the implied line.
`-source-map file` writes it as
`{"version":1,"source":path,"output":path,"lines":[...]}`, where `lines` has a
source line for each output line, or `null` for a blank line, a comment, a
directive or code without one.

Restricted-runtime output must be compiled with matching `-fno-exceptions` and
`-fno-rtti` flags. These options configure the support header; they do not
remove exception or RTTI syntax from user source.

- The AST is syntactic. Expressions are kept as their source text with the
  untyped tree parsed from it (`parsed_expression`); there is no typed
  expression tree.
- The IR has declaration signatures, function statements, stable symbol IDs,
  parent scope IDs, and reference records. It is not fully type checked.
- Semantic transforms consume IR by reference and return new IR or diagnostics.
  Function statement bodies use shared immutable ownership so IR remains
  copyable without duplicating statement trees.
- Emission is position-aware, not byte-for-byte position-preserving. It adds
  `#line` directives and may synthesize forward declarations and includes.
  A run of consecutive Cpp1 lines follows one `#line`, as upstream copies
  it, so none splits a macro invocation or a block comment, except that a
  line after `#else`, `#elif` or `#endif` begins with a `#line`: one in a
  group the preprocessor skips counts as a line of the group.
  A piece of a declaration emitted where the copied Cpp1 lines do not put
  it in the conditional branches and `#pragma` push regions that enclose the
  declaration is wrapped in copies of their directives
  (`find_directive_regions`); regions that enclose all code, such as a
  header guard, enclose the generated declarations and the definitions.
  So a declaration may move ahead of an earlier one that needs it out of
  its regions (`cpp1_neighbors::crosses_directive`); a region that holds the
  point and not the declaration is left before it and entered again after it
  (`region_writer::suspend`), unless an `#include`, or a `#define` or `#undef`
  of a macro its directives name, in it before the point, or one between
  the point and the opening of a region the declaration moves out of, may
  change its condition. None moves past
  a `#pragma` line that is no region's.
  Output follows upstream's phases: namespace-scope using-directives, after
  the namespaces they name (one that names a namespace alias names the
  namespace the alias names; one whose alias names a namespace not declared
  in Cpp2, or that names what a Cpp1 line may declare, stays in place), type forward declarations (plus function
  declarations that name no Cpp2 type, concept or function declared later,
  and no constexpr function or function whose result type is deduced, hold
  no function expression, nor call a UFCS function object, nor a word
  of a Cpp1 line or directive before
  them, nor, after an `#include` or import, anything declared outside Cpp2,
  then the type aliases and `==` constants that concepts and type template
  heads and `requires` clauses name, when they need nothing defined later,
  call no UFCS function object
  and follow no Cpp1 line or directive that may declare what they name,
  then the types again with the template parameter defaults that name a Cpp2
  type, object or function, and the types whose template parameter types, constraints
  or `requires` clause name an object or a function, then concepts, then the
  forward declarations of types a concept constrains; a type whose template
  parameter types, constraints or `requires` clause name a Cpp2 type, or
  whose template head names what a Cpp1 line may declare, as a function's
  signature may, or calls a UFCS function object, is first declared with
  its definition, and such a concept, one that calls a UFCS function
  object, or one naming such a concept, is defined in source order),
  then the rest as one dependency graph (`declaration_order.hpp`), in
  `piece_graph`. Its nodes are the runs of Cpp1 lines (a run of only code,
  `#include`, `#define` and `#undef` lines, comments and empty lines split
  after each statement or such directive that leaves no Cpp1 braces open, `cpp1_model::line::closes_statements`), each declaration at
  namespace scope (a type with its members, a function's declaration, an
  `extern` object, a using-declaration; namespaces are flattened into the
  path of their members, whose blocks are reopened as needed), the nested
  types defined after their type, and the definitions (function and
  out-of-line member definitions, each with the declaration it defines, a
  lazy member's with the member, the types and constants defined late and
  the objects), which rank after the declarations, and the UFCS function
  objects. A node whose bindings call a UFCS function object
  (`declaration_binding::function_object`, attributed to the nodes as its
  edges by bindings are, a function's definition without its default
  arguments, a member's definition with the template heads of its types,
  a lazy member's definition with its value) needs the object for `f` of
  its namespace (by qualified name) and its region chain, unless `f` names
  a member of a type of its outermost declaration, and the object, `constexpr auto __cpp2_ufcs_f =
  CPP2_UFCS_NONLOCAL(f);` (`inline` and suffixed by the header guard in a
  header, suffixed by the chain inside conditional regions and by `_anon`
  and its count of anonymous namespaces inside one, whose names the
  enclosing namespace finds), follows softly
  the declarations of the functions and using-declarations named `f` of its
  namespace and the enclosing ones, the runs its users follow, and the run
  of the last later Cpp1 line or `#include` that declares the `f` a call
  names (`cpp1_neighbors::later_declaration`, which binds a call's `f` by
  lookup, as a name). The
  renderer's marker `CPP2_UFCS_OBJECT(f)` is a placeholder for the object's
  name, which depends on the node that emits the text: each node's text,
  and the lambdas of the function expressions outside function bodies it
  holds (found by their placeholders in its text), name its objects; a
  marker left in text emitted outside the graph is `CPP2_UFCS_NONLOCAL(f)`. A node needs what its
  bindings need (`provider`: declared, complete or defined, a declaration's
  piece needing declared what it names other than as a qualifier or in a
  default argument, and complete the types of the signature of a function
  a default argument or a data member's initializer calls), the types a type alias it needs complete holds, what a
  concept it names names, the operator functions it may call
  (`operator_calls`), the other declarations of a name in other
  conditional branches, the implementations of a trait whose concept or
  generated templates it names (softly), and the Cpp2 using-directives of its namespaces.
  A run follows the declarations before it (softly, when it has no directive
  but `#include`, `#define`, `#undef`, `#error`, `#warning` and the
  conditional groups it holds whole, and no using-directive, names none
  of them nor their namespaces other than by reopening one, `namespace ns {`,
  and changes no macro they name that a line before it or Cpp2
  declares), softly the definitions of the objects, constants and
  constexpr or deduced functions it names, and of the types it names that
  are defined with the definitions, and the later types (complete), type aliases,
  functions and objects (declared, with the types a function's signature
  names complete) it names on a line that declares no Cpp1 entity of that
  name but by a using-declaration, and the later free operator functions
  (declared) that its operator tokens may call
  (`cpp1_model::operator_uses`) and whose signatures name a type it names
  (Cpp2, or a Cpp1 type or alias), in regions that enclose it, and softly
  the definitions of the earlier templates it explicitly instantiates,
  `template struct box<int>;` (a function template's, and those of a type
  template's members defined out of line); a declaration
  follows the last run before it that may declare what it names
  (`cpp1_between`; for a function's declaration emitted apart from its
  definition, what its signature names; a name bound to Cpp1 declarations
  only by their lines), and a type, or a function's or
  object's declaration, the run of the last later `#define`, Cpp1
  declaration, in its namespace or one enclosing it, or line naming a macro
  through which it holds the word, of a word it names that no line before it
  holds but in another macro's definition (for a type, in its definition: its text and its
  members' but the bodies and values defined outside it,
  `piece_graph::in_class_parts`); objects keep their order of initialization.
  `break_cycles` removes the soft edges of the earliest node of a cycle
  that has any (a run's, a function definition's on a function it calls
  whose result type is declared, a type's on a type it holds only through a
  template of Cpp1 code (`declaration_binding::held_softly`), and a piece's
  on an overload that its call
  may not select (`call_overloads`), that argument-dependent lookup may
  find, that a member call `x.f()` whose function is not known may call, or
  that is not the only candidate of an operator call of known
  operand types), else the first node's edges into the
  cycle; a function definition cut from a function it calls needs it
  declared instead, and what needs one of the functions so cut defined
  follows all of them. A cycle that no split breaks has no order Cpp1
  compiles: each is an error, `no declaration order`, naming the pieces of
  its shortest cycle and what each needs of the next (`emit_result::diagnostics`).
  So are types of one piece, a type and its nested types, whose data
  members hold each other or the type itself whole in a cycle, edges from
  the piece to itself that the graph does not keep (`held_in_piece_`). So is a type-scope constant of deduced type that calls a member function
  of its type, and a definition emitted after the Cpp1 lines whose
  enclosing `#if` tests, or whose body names, a macro that a later
  `#define` or `#undef` changes (`changed_macros`).
  `sort_by_first_need` then places each node where it
  is written or, earlier, before the first node that needs it, a run where
  it is written. A declaration placed before its regions, a Cpp1 using-directive
  it follows, or a Cpp1 using-declaration in namespace braces, is emitted with
  them reopened or copied. Then the using-declarations of Cpp2 functions
  left, and last the metafunctions' `trailing_cpp1`. Namespace-scope objects need a declared type unless
  they are `==` constants, so each can be declared ahead. Member
  functions of types outside functions are declared in their type and defined
  with the function definitions, qualified by their enclosing types' names and
  template heads. A constexpr function declared with the types that names no
  later declaration (a Cpp2 type declared before it is not) or function with
  a deduced return type that is not constexpr is defined at its source
  position, and such a member function in its type, where it may name the
  types declared before its outermost type that do not need it complete. As upstream, a
  type cannot be declared in a function body (`local-type`), and no template
  can (`local-template`).

## Cpp2 Coverage

The following constructs have focused parser and lowering coverage. Coverage
of the rest of the language is measured by the upstream corpus checks; a
translation test alone does not establish compatibility.

- Mixed Cpp1/Cpp2 files, Cpp1 passthrough, comments, preprocessor/import lines,
  and multiline raw strings. A C++20 module unit keeps `module;`, its module
  declaration, and the imports after it first; the generated includes go in its
  global module fragment, which is added when missing.
- Function, object, type, and basic namespace declarations, including nested
  type/namespace bodies and member declarations. `_: namespace = { }` is
  the unnamed namespace, as upstream.
- Template declarations use one shared model, `declaration_signature` in the
  AST and IR, for template parameters, defaults, variadics, unnamed
  parameters, and `requires` clauses. Function, type, alias, object, and
  concept declarations share the template-prefix lowering.
  Merged `>>` closers retain every nested angle level, including in a template
  parameter kind or default argument.
- Dependent type names use the Cpp2 disambiguator `type T::member` wherever a
  type-id may appear (a template argument, a declared type, `sizeof`, `as`,
  an unnamed object, and a construction `(type T::x)()`), and it lowers to
  `typename T::member`. Ordinary uses of
  `type` as an identifier, such as `std::common_type<T>::type`, are preserved.
  In a type position (a declared, parameter or return type, but not a
  template argument, which may name a value, nor a base), a qualified name
  whose first component is an enclosing template type parameter, or whose
  scope has template arguments that mention one (`std::vector<T>::size_type`),
  or a member of a `decltype(e)` scope, is dependent and lowers with `typename`, and with `template` before a later
  component that has template arguments: `T::rebind<int>` is
  `typename T::template rebind<int>`.
- A function's return is a `return_form` (`return_form_of` in `ir.hpp`):
  implicit `void`, implicit deduction from an expression body
  (`decltype(auto)`), `-> _` (`auto`), `-> forward _` (`decltype(auto)`),
  `-> forward_ref _` (`auto&&`), a declared type, or `-> forward T`.
  Lowering chooses the return type, `void` handling and expression-statement
  bodies from it.
- Concept definitions use `Name: <T> concept = expression;` at file or
  namespace scope and lower to `template<typename T> concept Name = expression;`.
  A type constraint `_ is C<args...>` must name a concept
  (`constraint-not-concept`); its arguments, and whether a type satisfies it,
  are left to the Cpp1 compiler, as upstream.
  A concept requires at least one template parameter and an expression body.
  Type scope and function scope are rejected with
  `concept-declaration-scope`; a brace body is rejected with
  `concept-requires-expression`.
- Names are parsed contextually. Ordinary identifiers and the documented
  `__identifier__` escape can be used in declaration, parameter, template,
  member, local, label, and reference positions. Lowering maps the upstream
  Cpp1 escape set to `cpp2_<name>` so contextual names such as `class` and
  `default` emit valid Cpp1. Structural words such as `if`, `return`, `while`,
  `break`, and `continue` remain statements, and `this`/`that` remain receiver
  parameters rather than ordinary typed parameters.
- Namespace aliases (`N: namespace == X;`), type aliases
  (`N: type == X;`), function aliases, and object aliases. Function and object
  aliases lower to `constexpr`; namespace-scope object aliases lower to
  `inline constexpr`; namespace-scope type aliases preserve template
  parameters. Function-local type aliases lower to `using`; a function-local
  template alias is `local-template`, as Cpp1 has none. Type-scope
  object aliases are `static constexpr` members; one whose type names its enclosing type or one of its
  nested types is declared `static const` and defined right after its outermost type, or after all type
  definitions when that type defines a constexpr function late or the alias names a
  function or something declared later.
- `using` declarations at file, namespace, type, and block scope. Qualified
  names use `using namespace::name;`; the `using namespace::_;` wildcard lowers
  to `using namespace namespace;`. The Cpp1 `using namespace` spelling is
  rejected in Cpp2 code; at file scope it is a Cpp1 line.
- Function parameters: `in`, `in_ref`, `copy`, `inout`, `out`, `move`, and
  `forward`. A typed `in T` lowers to `cpp2::impl::in<T>`, one whose type
  names a template parameter of the function, or of its class for a
  constructor, lowers to `T const&`, and deduced `in` lowers to
  `auto const&`; this matches upstream's use of its support type without
  copying its semantic analysis. `in_ref` always lowers to `T const&`.
  A non-dependent typed `out T` lowers to `cpp2::impl::out<T>`; an omitted or
  `_` out type is `cpp2::impl::out<__cpp2_type_x> x_`, of an invented template
  parameter, with the prolog `auto x = cpp2::impl::out(x_);`, or
  `cpp2::impl::out<__cpp2_type_x> x` in a constructor, whose member initializers may initialize it.
  `inout` lowers to `T&`, `move` to `&&`, and `forward` to `auto&&`. A typed
  `forward` parameter also emits upstream's convertibility constraint, except
  that one whose type names a template parameter of the function, or is marked
  `type`, lowers to `T&&`.
  Parameter names share the contextual declaration rules; a passing-style word
  is consumed as a style and cannot also be a bare parameter name. A parameter
  named `_` lowers to a deterministic `[[maybe_unused]] unnamed_param_N` and is
  not treated as a declaration name. Trailing commas in parameter and template
  lists are accepted and ignored.
- Deduced parameter and return types are written `_`; an omitted parameter type
  is the same wildcard. Explicit Cpp2 `auto` is rejected with
  `cpp1-auto-type`: use `:=` for deduced objects and `-> _` for deduced
  returns. An `auto` nested in another type is rejected too, except as the
  return type of a function type.
- Explicit and deduced function returns; block bodies and single-expression
  bodies. A single-expression body defaults to `decltype(auto)`. An explicit
  `-> _` lowers to `auto`, `-> forward _` lowers to `decltype(auto)`, and
  `-> forward_ref _` lowers to `auto&&`. A typed `-> forward T` lowers to `T&`,
  or `T const&` for an `in this` receiver. A value-returning single expression
  becomes `return expr;`; an omitted-return or `-> void` expression remains a
  statement.
- Entry points accept `main: ()` or `main: (args)`, where `args` is the sole
  deduced `in` parameter. The latter emits Cpp1 `argc`/`argv` parameters and
  initializes `args` with `cpp2::make_args`. Other entry-point parameter lists
  are rejected with `invalid-main-parameters`. An omitted return lowers to
  `int`; explicit value returns use `return`.
- Type members use Cpp2 access defaults: data objects are private and
  functions/nested types are public unless explicitly marked
  `public`/`protected`/`private`. A `this` receiver accepts only `in`, `inout`,
  `out`, or `move`; other passing styles are diagnosed. Receiver qualifiers
  follow the passing style: `in this` emits `const&`, `inout this` and
  `out this` emit `&`, and `move this` emits `&&`. Assignment operators keep
  the ordinary Cpp1 parameter form without an additional receiver
  ref-qualifier. Explicit `this.member` access lowers to `(*this).member`.
- Local declarations using `:=`, explicit types, and common brace/parenthesis
  initializers (compile/run tested for simple values and container CTAD). One
  initializer value is `auto w = v;` for a deduced declaration and `T x {v}`
  for a typed one, or `T x = cpp2::impl::braced<T>(v);`, which copies a `v`
  of type `T`, where `T` may have an initializer_list constructor. The
  canonical `name := value` spelling and the legacy split `name : = value`
  spelling are both accepted.
- An uninitialized typed local lowers to `cpp2::impl::deferred_init<T>`. Its
  first direct assignment of a list constructs from the prvalue
  `std::type_identity_t<T>{elements}` with `.construct_from`, which needs no
  copy or move; of any value to a `T` spelled as an arithmetic type, with
  `.construct(std::type_identity_t<T>{value})`; of a value to a `T` that may
  have an initializer_list constructor, with `.construct_from` and
  `cpp2::impl::braced<T>(value)`; and with `.construct(value)` otherwise; later reads use `.value()` and later assignments update `.value()`. Safety
  analysis tracks each declaration by symbol, requires initialization on every
  branch path and in declaration order, follows C++17 sequencing within an
  expression, and rejects an initialization inside a loop from which a path
  reaches the loop's next iteration (`initialization-in-loop`). Reads are found in every expression a statement evaluates, including
  conditions, statement-parameter initializers, interpolations and captures.
  A branch that returns does not join the merge after its `if`.
- Function-local objects may begin with `static`, including typed and deduced
  declarations. The storage class persists across calls and lowers directly to
  a Cpp1 function-local `static`. `static` is rejected on aliases and is not a
  declaration form outside a function body.
- `if`/`else`, `while`, `do`, range/iterator `for`, `break`, `continue`,
  valid labels, and `return`. Range parameters are structured records using
  the ordinary passing styles: deduced `in` lowers to `auto const&`, typed
  `in` uses `cpp2::impl::in<T>`, `inout` to `auto&`, and `copy` by value. A
  range expression `a ..< b` lowers to `cpp2::range(a,b)` and `a ..= b` to
  `cpp2::range(a,b,true)`, including negative bounds. A
  range loop's `next` expression runs after a `continue` but is skipped by
  `break`. When a `break` can target the range loop, lowering adds a
  loop-local break flag so the `next` clause is not incorrectly executed.
  A `break` or `continue` naming the innermost loop lowers to the Cpp1 jump;
  one from a nested loop sets its target's `__cpp2_jump_` flag, numbered when
  an earlier loop of the function has its name, and breaks each loop between,
  after which the flag is tested.
  Loop conditions and `next` clauses use the same full expression renderer as
  other expressions, so lowering and safety rewrites stay consistent.
  A range `for ... do (e)` body may be one unbraced statement; nested branches,
  loops, blocks, and expressions use the same statement parser and lower with
  explicit braces. Other loop and branch bodies require braces.
  Statement keywords are not reclassified as local declarations; malformed
  loop control emits a targeted diagnostic.
- `try` blocks with one or more `catch` handlers. Catch parameters use the
  ordinary parameter parser: `catch (error: std::exception)` lowers through
  the same passing-style rules, while `catch (_)` lowers to `catch (...)`. A
  named catch parameter requires a type, `catch` must have a block, a `try`
  must have a valid handler, and `throw` requires parentheses around its
  operand.
- Common fixed-width aliases and selected textual lowering for default and
  allocator-qualified `new`, `as`, subscript bounds checks, null-checked postfix pointer
  dereference and address-of, and UFCS calls. Postfix address-of wraps its
  postfix operand, so `value&` emits `&(value)`; binary `&`, `&&`, and `&=`
  are not rewritten. Explicit `move x` lowers to `std::move(x)` while member
  and qualified names containing `move` are left unchanged. Integer `/`,
  `/=`, `%`, and `%=` wrap the denominator in
  `CPP2_ASSERT_NOT_ZERO_OP`, which names the operator; a single decimal
  literal denominator uses `CPP2_ASSERT_NOT_ZERO_LITERAL_OP`. The check is enabled by default and can be
  disabled for a translation with `-no-div-zero-checks` or `-no-d`, or at a
  specific call with `cpp2::unchecked_div` (normally written `unchecked_div`).
  The checked and unchecked divisor call forms compile against
  `runtime/cpp2util.h`.
- Ordinary string interpolation for `(expr)$` and `(expr:spec)$` inside string
  literals. A capture emits `cpp2::to_string(expr)`, a format specification
  emits `cpp2::to_string(expr,"{:spec}")`, with `"` and `\` in `spec`
  escaped, and an empty specification emits `cpp2::to_string(expr,"{:}")`.
  The pieces of adjacent literals, one of which interpolates, are joined by
  one `cpp2::impl::concat({...})`, and comments in an interpolation are
  dropped. Captures may use qualified names and nested
  parentheses; as upstream, a backslash inside an interpolation escapes the
  next character (`(std::string(\"a\"))$`), except inside a character
  literal; `detail::read_interpolation` reads it for rendering, checks and
  function expressions alike. `$` without a preceding capture is
  literal text. `$R"(...)"` raw strings are interpolated the same way; other raw
  strings are not rewritten. `$` captures are
  also accepted in unnamed function expressions and postconditions, and
  rejected elsewhere.
- Whitespace is insignificant at token boundaries, including around qualified
  name separators, except where it changes tokenization (for example
  `- >` is not `->`). Comments, string literals, character literals, and raw
  strings are opaque text; their internal whitespace and punctuation are not
  rewritten.
- Template parameters support type parameters (`T`, `T: type`), non-type
  parameters (`N: i32`, `N: _`), defaults, variadics, unnamed parameters, and
  `requires` clauses.
- Built-in `@value` expansion, as upstream's `@ordered` plus `@basic_value`:
  a defaulted strong `operator<=>`, the memberwise copy/move set, and a public
  default constructor when none is declared. Protected or virtual
  functions and non-public destructors are diagnosed.
- Built-in `@singleton` expansion for types with default-initialized data
  members. It generates a private explicit default constructor, a public
  static `instance()` storing a function-local static, and deleted copy
  members. User-written constructors and uninitialized data members are
  diagnosed.
- Built-in `@copy_constructible` expansion for types. When neither
  `(out this, that)` nor `(out this, move that)` exists, it generates a
  memberwise copy constructor and move constructor. A user-written general
  copy constructor is retained without duplicate generation. A user-written
  move-only constructor is diagnosed as partial copy/move construction.
  User-written value-set constructors lower to their Cpp1 special-member
  signatures and retain their bodies.
- Value-set generalization follows the documented upstream rules. A general
  `(out this, that)` constructor also supplies the move constructor and the
  copy/move assignments when no more-specific member exists. A copy
  constructor supplies a move constructor, and a copy assignment supplies a
  move assignment. A converting constructor supplies an equivalent converting
  assignment unless one is already declared. In generated and explicit move
  bodies, `that` is an ordinary `move` parameter that moves only at its
  definite last use, and generated memberwise defaults move from `that`
  unless the body also reads that part of it. As upstream, a polymorphic type (one with a base or a
  `virtual this` function) gets no generated converting assignment, nor does
  a type with a `const` or reference data member, or one of a standard type
  (`known_types::is_unassignable_standard`) or a Cpp2 type without a copy
  assignment, which it could not set.
- Ordinary types with no user constructor receive a public `T() = default`.
  A type without a `that` constructor receives a deleted copy constructor and,
  when it has no `that` assignment, a deleted copy assignment. This prevents
  Cpp1 from silently generating copy operations that Cpp2 did not opt into.
  User-written `(out this, ...)` conversion constructors suppress only the
  generated default constructor. User-written `(inout this, that)` and
  `(inout this, move that)` assignments lower to the corresponding Cpp1
  assignment signatures and return `*this` consistently from expression and
  block bodies. These defaults apply independently of whether a type also
  opts into a metaclass.
- Initializers on type data members and the supported object declaration
  forms, including default (`()`/`{}`) and parenthesized initializers.
- Empty initializers (`= ;`) are rejected for every local and member type.
  Function-local objects may omit an initializer when assigned before use.
  Namespace-scope objects require an initializer and, unless `==` constants, a
  declared, non-wildcard type. Type-scope objects require a
  declared, non-wildcard type.
- Discard statements (`_ = expr`) lower to `static_cast<void>(expr);`.
- Supported beyond the documentation:
  `if constexpr`, `if consteval`, `static_assert`,
  requires-expressions (with Cpp2 parameters, `requires (inout a: T) { a += a; }`,
  also in a requires clause and an `if constexpr` condition), the `type T::m`
  disambiguator, constexpr
  constructors (`operator=: (out this, x: T) == ...`), variable templates
  (`v: <T> bool == ...`), C++26 pack indexing (`xs...[I]`) and
  `import std;`. Class template specialization is not supported.
- Standard-header inference for a fixed set of library names.
- Cpp2 input always includes `"cpp2util.h"`, the runtime in `runtime/`
  (upstream's `include/` plus `runtime/upstream.patch` and
  `runtime/experiments.patch`; see
  `runtime/README.md`); standard-header inference is
  independent of that support-header dependency. Restricted-runtime defines
  come first, then, as upstream, the source's leading `#include` lines of
  Cpp1 headers (up to its first other line but empty and comment lines) and
  the headers `@autodiff` and `@regex` need, so that each standard header
  precedes the `import std.compat;` of `-import-std`; the headers of
  experiments follow it and include no standard header after it.

## Known Limitations

[TYPE_INFORMATION.md](TYPE_INFORMATION.md) says where types come from and
lists the rules shaped by lowering's types, which it reads before Clang.

- Parser and statement recovery are bounded and diagnostic-oriented; malformed
  input is not guaranteed to recover with a complete AST.
- Name lookup follows Cpp2 scopes but is not a C++ lookup engine: a name finds
  its first declaration in the innermost scope that has one, a type's scope
  including its bases declared here, and a call's candidates are its overload
  set there with a limited argument-dependent lookup; overload resolution,
  Cpp1 declarations and other bases are not modeled
  ([TYPE_INFORMATION.md](TYPE_INFORMATION.md) "Lookup"). Member access `x.m`
  resolves only through `this` or an object whose declared type names a Cpp2
  type.
- Lowering has no type checker, overload resolution, constraint
  satisfaction checking, or complete scope/visibility analysis; the typed
  checks read Clang's. Types are
  modeled structurally and dependence on enclosing template type parameters
  is tracked, including through a local or member alias of a dependent type,
  but types are not resolved to declarations, so a member of a dependent
  type is not marked; such names still need `type T::member`. The exception
  is an unqualified name of a nested type of a dependent base declared here,
  which lowering renders qualified by that base, found through the scope
  model, in its copies of the declarations it renders and in the types of
  statements. Concept satisfaction is left to the Cpp1 compiler.
- Reflection is limited to `@value` and `@basic_value` (copy/move set, default
  constructor, and for `@value` a strong `operator<=>`), `@ordered`,
  `@weakly_ordered`, `@partially_ordered`, `@weakly_ordered_value`,
  `@partially_ordered_value`, `@hashable`,
  `@print` (pretty-prints the declaration as upstream), the supported `@singleton`
  shape, `@copyable`, `@copy_constructible`, `@noncopyable` (deleted copy
  functions), `@encapsulated` (no public data), `@cpp1_rule_of_zero` (no
  special members, which Cpp1 provides), `@struct` (a Cpp1 aggregate, or a
  memberwise constructor when it has a base or a later metafunction generates its copy
  and move members), `@interface`,
  `@polymorphic_base`, `@enum` and `@flag_enum` (a class with `inline
  constexpr` enumerators), `@sample_traverser` (upstream's test helper,
  without its trace), and `@union` (tagged storage with generated
  accessors), and `@regex` (each `regex` or `regex_*` member becomes a
  `cpp2::regex::regular_expression` with a matcher generated at translation
  time by `src/regex_metafunction.cpp`), and `@autodiff` (forward, Taylor,
  and reverse derivatives of a type's functions and of the functions and types
  they use, by `src/autodiff_metafunction.cpp`). The metafunctions of
  experiments (`docs/EXPERIMENTS.md`) are supported only while enabled. Other
  metaclasses are rejected with `unsupported-metaclass`, once for each name.
  Metaclass arguments, as in `@newtype<std::vector<i32>>`, end at the `>` or
  `>>` closing the list, and an empty one is `empty-metaclass-argument`.
- Implicit and generated special members are limited to the forms documented
  above: ordinary-type defaults, `@value`, `@copy_constructible`, and supported
  value-set generalization. Constructors and assignments set bases and
  members in declaration order from leading `m = value;` statements, else
  from `that`, else from their declared initializers.
- Basic namespace bodies support the same declaration forms as other scopes. Full qualified/out-of-order lookup and complete access semantics
  remain only partially modeled.
- Bases (`this: X = ...`) are public Cpp1 bases. A leading `X = value;` or
  `this.X = value;` statement initializes or assigns a base; otherwise
  constructors use the declared initializer. A data member declared before a
  base lives in a `__cpp2_T_name_as_base` helper base, with a using-declaration
  carrying its access. Each constructor gives the helper its member as
  `H{M{value}}`, from a leading statement or the default initializer; the
  helper keeps the default initializer itself only when the type declares no
  constructor.
  A type template's helper is a template of the type's parameters, named
  with them (`__cpp2_H_m_as_base<T>`). A base, or a data member declared before
  one, cannot name a member type of its own type, also through the type's
  own name, as `X::Inner`.
- `virtual`, `override`, and `final this` lower to Cpp1 virtual functions
  without ref-qualifiers; a bodyless `virtual` or `override` function is pure.
  A bodyless virtual destructor is also defined, empty, after its type.
- Unnamed function expressions are extracted before parsing into generated
  function declarations and rendered as lambdas where they are used; `x$`
  inside them, including inside string interpolations, becomes a capture.
  A function expression inside an interpolation `(...)$`, including in a
  `$R` raw string, is tokenized at its own source position and extracted the
  same way; the literal then reads as the generated name.
- `inspect` is supported as an expression with `is` alternatives and a `-> T`
  result, with destructuring, guards, `|` alternatives, bindings and
  exhaustiveness over `@adt`/`@enum` subjects ([language/patterns.md](language/patterns.md));
  statement-form `inspect` and `as` alternatives are diagnosed.
- `pre`/`post` contracts, with optional groups and flags and `$` captures in
  postconditions, lower to `if (group.is_active() && !(condition))` checks
  that call `report_violation`. Postconditions are added to a
  `cpp2::finally_presuccess` guard, whose destructor, `noexcept(false)` so
  that a violation handler may throw, checks them after a return's value is
  computed; in a function without a `defer`, `return;` and
  `return name;` run them first, before Cpp1 moves the name into the result.
  In a `==` function each check has a `std::is_constant_evaluated()` branch
  that tests the flags and the condition and calls
  `cpp2::contract_violation_in_constant_evaluation()`.
- UFCS: a call `x.f(args)` lowers to `CPP2_UFCS(f)(x)(args)` (with
  `_TEMPLATE`, `_MOVE`/`_FORWARD` and `_NONLOCAL` variants, as upstream,
  a `_NONLOCAL` call being through a namespace-scope function object where
  the dependency graph orders one),
  which calls a member `f` if there is one and otherwise `f(x, args)`, and
  evaluates `x` before `args`, as a member call does. A
  qualified name names a non-member, `x.N::f(args)` is `N::f(x, args)`,
  unless `N::f` is a function with a `this` parameter of a
  type declared here, or `N` is a base of the enclosing type or a class whose
  `f` is not declared here, which makes it
  the member call
  `x.N::f(args)`. `x..f()`, data members, and a call named after the local
  being initialized, as in `f := y.f()` (upstream's #550 lookup rule, extended
  to typed locals for #863 and #864), and a call in a function expression
  named after a local of an enclosing function, stay member accesses, as
  does a call whose `f` finds only member functions with `this` of an
  enclosing type or a base that is not dependent
  (`finds_only_this_members`), where `member_only_note` holds the call
  `this.f(x, args)` that an error suggests. A call inside `decltype` in a type,
  in a value template argument in a template's signature, or in a
  template's `requires` clause, outside function bodies, that calls no
  UFCS function object (`member_calls`) is emitted as a member call,
  or as `f(x)` when `x` visibly has no member `f` (a `free` call
  kind, also for a receiver that binds to a parameter or value template
  parameter of fundamental type); so are calls in metafunction-generated
  members. The expression renderer qualifies a name as dependent
  (`typename`, `template`) by the entry it binds to, and by lookup where
  the text has no source position. Types in a function body render their
  expressions with the body's options (`with_body_expressions`).
- Typed `out` parameters use `cpp2::impl::out<T>`. Assignment to an out
  parameter lowers to `.construct(...)`; other uses read through `.value()`,
  and `out x` call arguments lower to `cpp2::impl::out(&x)`; one written
  without `out` is an error (`check_unmarked_out_arguments`, or Clang's
  overload resolution where the overloads differ, which phrasing.cpp words).
  Out parameters and named return values must be initialized before every
  `return` and at the end of the body.
- The `cpp2::impl::in<T>` support type supplies upstream's parameter wrapper;
  this project does not independently analyze copy cost. Use `in_ref` when
  reference semantics must be explicit in source.
- Definite last uses follow upstream's rules (`analyze_safety` records them
  per expression text and lowering renders them): the last mention of a
  local, or of a `copy`, `move` or `forward` parameter or statement
  parameter, on each path becomes `cpp2::move(x)` or `CPP2_FORWARD(x)`, and a
  member's last use in a `move this` function becomes `cpp2::move(*this).m`.
  Mentions inside a loop are last uses for names declared outside it only
  where every path from one reaches a `return` or `throw` without another,
  both branches of an `if` are searched, a capture `x$` is a mention where its
  function expression appears, and two mentions separated by a binary
  operator are both left unchanged. Assignment targets, `out`, `inout` and
  `forward` arguments, the operand of a postfix `&`, `++` or `--`, and
  `return x;` of an initialized local are not rewritten. Names beginning with
  `guard` are never moved from. Unlike upstream, a mention in a `catch`
  handler keeps the `try` block's mentions from being last uses. A last-use
  receiver gives `CPP2_UFCS(f)(cpp2::move(x))`, and the name of `x.f()` at the
  last use of a local `f` gives `CPP2_UFCS_MOVE(f)(x)`. Mentions are matched
  to the candidate by scope lookup, so a hiding declaration in an inner scope
  is a different name.
- Name acceptance is intentionally narrower than upstream's parser in one
  respect: a declaration name is accepted only when it has a valid Cpp1
  spelling or belongs to the upstream `cpp2_<name>` escape set. Names such as
  `return` or `namespace`, which upstream can parse but cannot emit as valid
  Cpp1, are rejected with a diagnostic instead of producing invalid output.
- `forward` parameters use `auto&&` (or `T&&`, see above); they are forwarded
  with `CPP2_FORWARD` by an explicit `forward x` argument and at their
  definite last use.
- The emitter is intentionally text-oriented. `is`, `as`, `new`, subscripts
  (bounds-checked unless `-no-subscript-checks`), pointer dereferences
  (null-checked unless `-no-null-checks`), chained comparisons, and UFCS calls
  are selected rewrites, not a complete Cpp2 expression semantics.
- Emitted output aims for upstream's semantics, not its byte-for-byte
  generated-code format.

## Compatibility Policy

The default language follows the Cpp2 documentation. Upstream cppfront is the
reference for behavior the documentation does not cover, and provides test
material and issue examples; it does not define this project's internal
architecture or raw generated-output format. Where the documentation leaves a
rule open, the rule is chosen by the
[design principles](../README.md#design-principles) and stated in
[LANGUAGE.md](LANGUAGE.md). Each compatibility fix starts
with a focused regression test. A departure from upstream is recorded in
`UPSTREAM_AUDIT.md`, or is an opt-in experiment (`EXPERIMENTS.md`).

External Cpp2 code may use older syntax. Before changing behavior to accept
it, check it against current upstream and the grammar in the Cpp2
documentation.

## Verification Layers

- Unit tests cover lexing, validation, parsing, IR construction, transforms,
  safety diagnostics, and focused lowering rules. Scaling tests
  (`tests/unit/scaling_test.cpp`) require translating an input four times as
  large to take less than eight times as long: a quadratic pass takes
  sixteen. Every test that compares times has the `[scaling]` tag, and
  these run as one ctest test, `scaling-cases`, alone (`RUN_SERIAL`), so
  that no compile shares the processors with them, in six shards; it
  prints the output of a shard that fails, with each case's time.
- The `binder-coverage` test (`tests/tools/binder_coverage.cpp`) binds 32
  ports and collects their calls, names, members, `is`/`as`, inspects and
  declarations, interpolations included. It fails when under 99.4% of them
  are bound in a context that is not a pattern, when a bound unit names an
  entity other than the one its source spells, or on a problem that its
  `known_problems` does not list; `-detail file` writes each unit's
  bindings.
- The `lsp-latency` test (`tests/tools/lsp_latency.cpp`, label `perf`,
  `RUN_SERIAL`) opens `tests/ports/programs/mini_interpreter.cpp2` in an
  LSP session in process and edits five lines of function bodies, then one
  after a line inserted above the declarations, each three times with a
  pause (a whole recheck and the preambles' builds) after each edit, and
  takes the least time of each. It fails when an edit was not checked
  after the declarations' preamble, or took more than half as long as the
  whole recheck after it, measured in the same run and so at the same
  load; and, unless the 1-minute load average was at least the number of
  hardware threads, when an edit, from the change to its Clang check's
  end, or a completion took 300 ms or more. It prints each edit's wall and CPU time, the
  core clock (a chain of dependent additions over the thread's CPU time),
  the first open's times and the memory held for a document. It also
  edits the first line of a function at each third of the program, adding
  a parameter with a default, and the first type alias, adding a comment,
  and prints their times and whether they were checked whole, without
  limits.
- The `diagnostics-clang` test (`tests/tools/diagnostics_check.cpp`)
  compiles each `tests/diagnostics/*.cpp2` syntax only and checks that its
  errors are exactly the `// expect-error: line:column [code]` lines, with
  none left in Clang's form; `-raw` prints Clang's own diagnostics.
- The `diagnostic-codes` test runs `tools/diagnostic-codes.py --check`:
  `tools/diagnostic-codes.txt` gives a summary for each diagnostic code,
  names every code in `src/` and no other, and generates
  `docs/DIAGNOSTICS.md`, which must be current. A new code goes in the table,
  and the script, run without `--check`, regenerates the doc.
- Ports (`tests/ports/`, label `ports`; see `tests/ports/README.md`) are
  programs written in Cpp2 from Cpp1 material; `tools/run-port.sh`
  translates, compiles and runs each and compares its output, or checks its
  expected errors. They compile in process (`-exe`), except the ports that
  `strict-compile.sh`'s `KNOWN` list says fail with Clang. Label
  `ports-gcc` runs each again translated with `-translate-only` and compiled
  by g++ (`run-port.sh --cxx`), the oracle for failures that only Clang
  shows, and with `CPPFRONTIER_CLANG_PORTS`, label `ports-clang` by clang++.
- Runtime tests compile and execute generated Cpp1, including upstream
  regression programs, and compare its output and exit status. They run the
  compiler and the program through `fork` and `execvp` with a timeout
  (`tests/unit/test_support.hpp`), not through a shell.
- With g++, the Cpp1 that the tests compile uses precompiled headers: the
  `cppfrontier-pch` target, part of the default build, precompiles
  `cpp2util.h`, and `<iostream>`, which many ports include first, into
  `build/pch/<variant>/<header>/` for each set of flags the tests compile
  with (`c++23` for the ports and unit tests, `c++23-pthread` for
  `corpus-mixed.sh`, `c++23-pthread-include-std` for `corpus-pure2.sh`).
  `tools/pch.sh` (for the scripts, given `PCH`) and
  `tests/unit/test_support.hpp` put a header's directory first on the
  include path, with `-Winvalid-pch`, only for Cpp1 files whose first line
  other than a `#line` directive includes that header, and only while its
  `.gch` is newer than every runtime header. A file beside the `.gch`
  includes the original header for a later `#include` of it. Other
  compilations, and Clang builds, parse the headers. The scripts that
  precompile their own (`poison-last-use.sh` with its sanitizer flags,
  `diff-fuzz.py`, `uaf-fuzz.py`, `uaf-mutate.py`, `uaf-api.py`) rebuild one
  when the compiler's version, its compile command or the preprocessed
  header changes, which a key file beside it records (`pch_build` in
  `tools/pch.sh`, `build_pch` in `uaf-fuzz.py`); with Clang it is a `.pch`
  that the compiler loads with `-include-pch`.
- The sanitized oracles, `uaf-fuzz.py`, `uaf-mutate.py`, `uaf-api.py` and
  `poison-last-use.sh`, compile with `--cxx`, else `$CXX`, else `clang++`
  when it is installed, else `g++`, and so do their tests. Both compilers
  give the same outcome for each case; Clang compiles the generated
  programs of the `uaf-*` tools, which spend most of their compile time
  generating code, in about half the CPU time g++ takes, and the ports
  with its precompiled header in about 10% less. The ports and the corpus
  tests compile with the configured compiler (g++), which they test as a
  target.
- The whole upstream corpus is a test gate: the scripts below translate,
  compile, and run it, and check its error tests.
- Scripts in `tools/` measure the whole upstream corpus; each defaults to
  `../cppfront` for upstream and `build/cppfrontier` for the binary (override
  with `UPSTREAM` and `BIN`), and writes under `build/corpus/`. Upstream
  tests named in `REWRITTEN` are first rewritten where the rules differ
  (`tools/upstream-rewrites.pl`), and an expected output in `tests/corpus/`
  replaces upstream's where it deliberately differs:
  - `corpus-pure2.sh` translates and compiles every `pure2-*` test.
  - `corpus-mixed.sh` also runs every `mixed-*` test and compares its output
    with upstream's gcc-14 results.
  - `diagnostics-parity.sh` checks that every `*-error` test is rejected with
    an error on each line upstream reports one.
  - `fuzz-truncation.py` translates truncated prefixes of every test and
    reports crashes.
  - `fuzz-mutation.py` translates randomly edited copies of every test
    (deterministic for a given `--seed`) and reports crashes and hangs.
  - `self-host.sh` translates upstream's `source/reflect.h2`,
    `include/cpp2regex.h2` and `include/cpp2taylor.h2` (`self_host_rewrite`
    in `common.sh` rewrites a `next` list and two converting constructors,
    which cppfrontier's rules read otherwise), builds `cppfront.cpp`
    from them with upstream's CI warning flags beside a build of upstream's
    checked-in headers, and requires no warning the reference build lacks,
    identical Cpp1 and messages from both binaries on every regression test,
    and that the self-hosted binary regenerates upstream's three headers.
    `--full` also compiles and runs the tests that use the translated
    `cpp2regex.h` or `cpp2taylor.h`, their UFCS calls curried for our
    runtime (`curry-ufcs.pl`), and compares their output with the expected
    results.
  - `self-host-poison.sh` builds the same `cppfront.cpp` with
    `-fsanitize=address,undefined -D_GLIBCXX_DEBUG` four ways: from
    upstream's checked-in headers (curried, the reference), from our
    translation, from it with its last-use moves poisoned as
    `poison-last-use.sh` does, and from `-experiment=owning-last-use`'s
    translation, poisoned. Each translates the regression tests, the ports
    that apply a metafunction and the three `.h2` files, and runs the regex
    and autodiff tests, which must give the reference's output with no
    sanitizer report the reference lacks. The poisoned build has
    `--coverage`, and `moves.txt` counts how often each poisoned move ran.
    Not a ctest test (about an hour).
  - `runtime-patches.sh` checks that upstream's `cpp2util.h` and
    `cpp2regex.h` with `runtime/`'s patches applied are `runtime/`'s headers.
  - `strict-compile.sh` compiles the Cpp1 of every `pure2-*` and `mixed-*`
    test and every port with `-Wall -Wextra -Wpedantic`,
    `-fsanitize=address,undefined` and `-D_GLIBCXX_ASSERTIONS`, runs it, and
    compares its output. A warning is new unless upstream's Cpp1 for the same
    program has the same one; new warnings and failures fail the run unless
    its `KNOWN` list explains them (the user's own text, a compiler bug).
    `--fast` (the `strict-compile` test) checks a subset with `-Werror`;
    `--matrix` repeats the run for g++ and for each Clang major version on
    `PATH` (`clang++`, `clang++-N`), with libc++ when it is installed, and
    fails when no Clang is installed; `--unit` runs the unit tests with every
    program they compile built with the same flags (`CPPFRONTIER_TEST_CXX`).
  - `poison-last-use.sh` translates every port and `pure2-*`/`mixed-*` test,
    rewrites the last-use moves of the generated Cpp1 (`cpp2::move(x)`,
    `CPP2_FORWARD(x)`; `poison-last-use.sed`) to the runtime's `CPP2_POISON_LAST_USE_MOVES` versions,
    which copy the value to an object that is never destroyed and reset the
    source with its storage released, then compiles with
    `-fsanitize=address,undefined`, runs and compares the output. A view,
    pointer or holder that still refers to a moved local then reads freed or
    changed storage. A move of `that` or `*this`, a discard and a lowering
    temporary stay plain; `poison-last-use.skip` lists the programs whose
    output observes the poisoning itself (copy, destructor and live-count
    traces, moved-from reads) or that fail unpoisoned under the sanitizers,
    whose failures it reports as `skip`. Each selected program but an
    upstream `-error` test, which does not run, yields one result line, and
    the run fails if one yields none. A run holds an `flock` on
    `$OUT/lock`, so a second run with the same `OUT` waits for it.
    `FLAGS` passes translator flags (`-experiment=owning-last-use`), `CXX`
    picks the compiler and `POISON=0` gives the baseline; `--fast` (the
    `poison-last-use` test) runs the `*last_use*` and `*holder*` ports.
  - `upstream-ports.sh` translates each port that states upstream's result
    (`tests/ports/README.md`), those of `tests/ports/upstream/` among them,
    with upstream cppfront, compiles the Cpp1 with g++ under the address and
    undefined behavior sanitizers, runs it, and checks the result. It is run
    by hand, since only a change of a port or of upstream changes its answer.
  - `diff-fuzz.py` generates random well-defined Cpp2 programs that print
    their results (each reproducible from `--seed N`), translates each with
    cppfrontier and upstream cppfront (`UPSTREAM_BIN`, built from the
    upstream checkout when missing), compiles both with g++ `-std=c++23`
    against `runtime/` and upstream's `include/`, runs them, and compares
    the stage reached and the output. A program that differs is reduced by
    deleting lines and blocks while the difference persists; upstream
    failures on valid programs are listed in its `KNOWN` table. The test
    runs 40 seeds; `--seeds 1:2001` is the long mode.
  - `uaf-fuzz.py` generates last-use cases in which a holder refers into
    an owner, the owner's last mention passes it to a sink, and the holder is
    read after that: one choice each of owner (payload and wrapper), origin,
    holder, transfer of the holder (optionally chained), sink, target and
    placement, reproducible from a seed and index. Many cases share one
    program, compiled with `-fsanitize=address,undefined -D_GLIBCXX_DEBUG`
    and run; a sanitizer report, a wrong value or an unexpected error fails
    the case, which `--reduce` simplifies one dimension at a time. The test
    runs 8 seeds of 50 cases; `--seeds 1:401` is the long mode, and
    `--flags=-experiment=owning-last-use` checks the experiment.
  - `uaf-mutate.py` mutates the ports that run and the `pure2-*`/`mixed-*`
    tests around each one-line statement whose translation moves a name at
    its last use: it reads each name of the function that a statement up to
    there mentions with the moved one (`mutate_touch`, a digest through
    pointers, ranges, closures and the type's own getters) after it, runs
    the statement twice in a loop, puts it in a branch or in a function
    expression called there, or swaps it with the statement before. Up to
    six mutations share a variant, split one by one when it fails. Each
    variant is compiled once with the sanitizers and its last-use moves
    redirected (`poison-last-use.sed`) to a switch read at run time, and run
    with the moves as copies, as translated and poisoned; the copy run is
    the reference (a failure there means the mutation made the program
    invalid). A read that alone keeps the moved name unmoved is checked
    with the move forced: when that still passes, it is reported as an
    over-pin. `uaf-mutate.gaps` lists the moves documented as gaps. The test
    runs a fixed sample of the `*_last_use` ports; `--programs all` is the long mode, also with
    `--flags=-experiment=owning-last-use`.
  - `uaf-api.py` builds cases from a catalog of standard APIs that refer into
    an argument or object, its owner moved at its last use, and compiles
    them with the sanitizers and runs them. The test runs a sample
    (`--smoke`).
  - `decision-rounds.sh` checks that Clang's decision round parses every port
    once, except those that its `EXPECT` list names.
  - `wild-corpus.py` checks Cpp2 written outside the project: the
    repositories in `wild-corpus.json`, each at a pinned commit, and the code
    blocks of upstream's `docs/`. It fetches only the listed files into
    `build/corpus/wild/src/`, without submodules, hooks or build scripts,
    translates each file with cppfrontier and upstream, compiles both
    translations with `g++ -std=c++20 -fsyntax-only`, and classifies each
    file (both accept, both reject, only one rejects, only one's Cpp1 fails).
    A file that only cppfrontier rejects, or whose Cpp1 fails only for
    cppfrontier, fails the run unless its `KNOWN` list explains it (older
    syntax, a documented difference, an open question); `summary.txt` and
    `details.txt` hold the results. `--repo` narrows the run, and `--reuse`
    keeps earlier checkouts.

  Each exits with a failure status on any regression, and CMake registers
  them as tests with the `corpus` label, except `self-host-poison.sh` and
  `upstream-ports.sh`, run by hand, and `wild-corpus.py`, which downloads; its `--check-manifest` mode is the `wild-corpus-manifest` test.
  `tools/scaling.py` (the `scaling` test, label `scaling`) translates large
  generated inputs that once took quadratic time or worse, under a time
  limit.
- When libclang is available, a test-only semantic oracle compares normalized
  Clang AST declarations and statements from generated Cpp1 against upstream
  Cpp1. If `CPPFRONTIER_UPSTREAM_BIN` points to a live upstream compiler, the
  oracle regenerates the reference output; otherwise it uses the checked-in
  expected Cpp1. This checks structure without requiring byte-equal formatting
  and does not add a compiler runtime dependency.
