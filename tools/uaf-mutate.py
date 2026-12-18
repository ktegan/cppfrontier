#!/usr/bin/env python3
"""Mutation search for use-after-free in last-use moves: mutate existing
programs (the ports that run and upstream's pure2-*/mixed-* regression tests)
around each statement where the translator emits a last-use move, so that
what may refer to the moved value is used longer, and check that each variant
the translator accepts behaves as if every last-use move were a copy.

A site is a one-line statement whose translation moves a name `x` at its last
use (`cpp2::move(x)`, `CPP2_FORWARD(x)` or `cpp2::impl::last_use<...>(x)`, as
tools/poison-last-use.sed selects them). Its related names are the locals and parameters of the
enclosing function visible there, other than `x`, that a statement up to the
site mentions together with `x`, also through other names (views, pointers,
iterators, closures, objects passed `x` inout). Mutation operators:
  read    after the site, `mutate_touch("h", h);` for a related name `h`: a
          digest of what `h` refers to (through pointers, smart and weak
          pointers, optionals, variants, ranges, tuples, aggregates, streams,
          and a call of a callable that takes no argument), printed;
  loop    the statement twice, `(copy mutate_i := 0) while mutate_i < 2 ...`;
  branch  the statement in `if mutate_yes() { ... }`;
  lambda  the statement in a function expression that captures each local it
          names by address, `n&$*`, defined before the previous statement and
          called at the site;
  swap    the statement before the previous one.
Each of loop, branch, lambda and swap is followed by the site's reads. Reads
of different sites are also grouped, up to --group per variant; a failing
group is split to the mutation that fails alone.

Each variant is translated with the current binary (with the program's own
flags and --flags), its last-use moves rewritten by tools/poison-last-use.sed
and redirected to this tool's runtime, compiled once with
-fsanitize=address,undefined -D_GLIBCXX_DEBUG and the runtime header
precompiled, by --cxx (default $CXX, else clang++ when installed, else g++),
and run three times: copy (CPP2_MUTATE_MODE=2: every last-use
move copies the value to an object never destroyed, so the source stays
intact), the moves as translated (0), and poisoned (1, the runtime's
CPP2_POISON_LAST_USE_MOVES poison_move). The copy run is the reference: a
variant is `invalid` when it fails there (the mutation made the program
invalid, a sanitizer report or a different exit status), `sanitizer` or
`wrong` when the move or poison run reports an error or prints differently.
A program whose unmutated baseline does not pass all three alike is skipped.
Other results: `reject` (translation error, by diagnostic code), `cfail`
(Cpp1 compilation error), `crash` (translator crash or timeout), `ok`.

Over-pinning: for a read whose variant no longer moves `x` at the site, the
same variant with `x` moved there (`std::move` redirected to the poisoning
move) is run too; when it still passes, the read's name kept `x` unmoved
without referring to it: `overpin`, bucketed by how that name is declared.

Failures and over-pins are saved under OUT/fail/<bucket>/ with the variant,
its translation, outputs and mutation; OUT/results.jsonl has one line per
variant. --print ID shows a variant's source.

usage: tools/uaf-mutate.py [--seed N] [--programs SET|FILE...] [--max-sites N]
           [--max-variants N] [--group N] [--flags FLAGS] [--jobs N] [--out DIR]
           [--bin PATH] [--cxx CXX] [--runtime DIR] [--no-overpin] [--expect-clean] [--print ID]
  SET: ports (every port that runs), fast (programs/ and *_last_use* ports),
       last-use (*_last_use* ports), corpus (upstream pure2-*/mixed-*), all (ports and corpus)
    tools/uaf-mutate.py --programs all --jobs 6
    tools/uaf-mutate.py --programs all --flags=-experiment=owning-last-use
"""
import argparse, collections, concurrent.futures, glob, hashlib, importlib.util, json, os, random, re, shutil, subprocess, sys

repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('uaf_fuzz', os.path.join(repo, 'tools', 'uaf-fuzz.py'))
uaf_fuzz = importlib.util.module_from_spec(spec)
spec.loader.exec_module(uaf_fuzz)

# Runtime header, precompiled and included before the program: the redirected
# last-use moves, and the helpers the mutations call.
RUNTIME = r'''#pragma once
#ifndef CPP2_POISON_LAST_USE_MOVES
#define CPP2_POISON_LAST_USE_MOVES
#endif
#include "cpp2util.h"
#include <cstdlib>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <variant>
namespace cpp2_mutate {
inline int mode() {
    static int m = [] { auto e = std::getenv("CPP2_MUTATE_MODE"); return e ? std::atoi(e) : 0; }();
    return m;
}
// Whether destroying a T joins a thread: a thread, or a range or smart pointer of them.
template <typename T>
consteval auto joins() -> bool {
    if constexpr (!std::is_object_v<T>) { return false; }
    else if constexpr (requires (T& t) { t.join(); }) { return true; }
    else if constexpr (std::ranges::range<T>) { return joins<std::ranges::range_value_t<T>>(); }
    else if constexpr (requires { typename T::element_type; }) { return joins<typename T::element_type>(); }
    else { return false; }
}
// A last-use move: plain (mode 0), poisoned (1) or a copy to an object never destroyed (2).
template <typename T>
constexpr auto move(T&& t) -> std::remove_reference_t<T>&& {
    using U = std::remove_reference_t<T>;
    if (!std::is_constant_evaluated()) {
        // Poisoning leaks the moved value, which would leave a thread unjoined.
        if constexpr (!joins<U>()) {
            if (mode() == 1) { return cpp2::impl::poison_move(t); }
        }
        if constexpr (std::is_class_v<U> && !std::is_const_v<U> && cpp2::impl::poison_copies<U>()) {
            if (mode() == 2 && cpp2::impl::poison_depth() == 0) {
                ++cpp2::impl::poison_depth();
                auto* copy = new U(t);
                --cpp2::impl::poison_depth();
                return std::move(*copy);
            }
        }
    }
    return std::move(t);
}
template <typename D, typename T>
constexpr auto forward(T& t) -> decltype(auto) {
    if constexpr (std::is_lvalue_reference_v<D>) { return std::forward<D>(t); }
    else { return cpp2_mutate::move(t); }
}
// A last use that the holders `H` may refer to, which moves when each owns its data.
template <typename... H, typename T>
constexpr auto last_use(T& t) -> decltype(auto) {
    if constexpr ((cpp2::impl::owner<H> && ...)) { return cpp2_mutate::move(t); }
    else { return (t); }
}
template <typename D, typename... H, typename T>
constexpr auto last_use_forward(T& t) -> decltype(auto) {
    if constexpr ((cpp2::impl::owner<H> && ...)) { return cpp2_mutate::forward<D>(t); }
    else { return (t); }
}
// A last use that must move, which the runtime's static assertion keeps from a holder.
template <typename... H, typename T>
constexpr auto last_use_argument(T& t) -> decltype(auto) {
    static_assert((cpp2::impl::owner<H> && ...), "cpp2:move-argument-held");
    return cpp2_mutate::move(t);
}
template <typename... H, typename T>
constexpr auto last_use_move_only(T& t) -> decltype(auto) {
    static_assert((cpp2::impl::owner<H> && ...), "cpp2:move-only-held");
    return cpp2_mutate::move(t);
}

using u64 = unsigned long long;
inline auto mix(u64 h, u64 v) -> u64 { return (h ^ v) * 1099511628211ull + 7; }
struct any_field { template <typename T> operator T() const; };
template <typename T, typename... A>
consteval auto fields() -> int {
    if constexpr (sizeof...(A) > 8) { return 0; }
    else if constexpr (requires { T{A{}..., any_field{}}; }) { return fields<T, A..., any_field>(); }
    else { return sizeof...(A); }
}
template <typename T> struct is_weak : std::false_type {};
template <typename T> struct is_weak<std::weak_ptr<T>> : std::true_type {};
template <typename T> struct is_refwrap : std::false_type {};
template <typename T> struct is_refwrap<std::reference_wrapper<T>> : std::true_type {};
template <typename T> struct is_variant : std::false_type {};
template <typename... T> struct is_variant<std::variant<T...>> : std::true_type {};

template <typename T> auto digest(T const& x, int depth) -> u64;
template <typename T>
auto digest_range(T&& r, int depth) -> u64 {
    u64 h = 11; int n = 0;
    for (auto&& e : r) { if (++n > 256) { break; } h = mix(h, digest(e, depth + 1)); }
    return h;
}
template <typename T>
auto digest(T const& x, int depth) -> u64 {
    using U = std::remove_cvref_t<T>;
    if (depth > 6) { return 13; }
    // Raw storage may hold addresses, which differ between runs.
    if constexpr (std::is_same_v<U, std::byte>) { return 15; }
    else if constexpr (std::is_same_v<U, bool> || std::is_integral_v<U> || std::is_enum_v<U>) { return (u64)x; }
    else if constexpr (std::is_floating_point_v<U>) { std::ostringstream o; o << x; return digest(o.str(), depth); }
    else if constexpr (std::is_null_pointer_v<U>) { return 0; }
    else if constexpr (std::is_pointer_v<U>) {
        using P = std::remove_cv_t<std::remove_pointer_t<U>>;
        if (!x) { return 0; }
        if constexpr (std::is_same_v<P, char>) { return digest(std::string_view(x), depth + 1); }
        else if constexpr (std::is_function_v<P> || std::is_void_v<P> || std::is_abstract_v<P>
                           || !requires { sizeof(P); }) { return 1; }
        else { return mix(2, digest(*x, depth + 1)); }
    }
    else if constexpr (std::is_array_v<U>) { return digest_range(x, depth); }
    else if constexpr (is_weak<U>::value) { auto p = x.lock(); return p ? mix(3, digest(*p, depth + 1)) : 0; }
    else if constexpr (is_refwrap<U>::value) { return digest(x.get(), depth + 1); }
    else if constexpr (is_variant<U>::value) {
        if (x.valueless_by_exception()) { return 4; }
        return std::visit([&](auto const& e) { return mix(x.index(), digest(e, depth + 1)); }, x);
    }
    else if constexpr (requires { typename U::element_type; x.get(); }) {
        if constexpr (requires { *x; }) { return x ? mix(5, digest(*x, depth + 1)) : 0; }
        else { return 5; }
    }
    else if constexpr (requires { x.has_value(); *x; }) { return x.has_value() ? mix(6, digest(*x, depth + 1)) : 0; }
    else if constexpr (std::ranges::input_range<U const>) { return digest_range(x, depth); }
    else if constexpr (std::ranges::input_range<U> && std::is_copy_constructible_v<U>) { U c = x; return digest_range(c, depth); }
    else if constexpr (std::input_or_output_iterator<U> && requires { *x; }) {
        // A past-the-end iterator of _GLIBCXX_DEBUG is not read; an invalidated one is.
        if constexpr (requires { x._M_dereferenceable(); x._M_singular(); }) {
            if (!x._M_singular() && !x._M_dereferenceable()) { return 15; }
        }
        if constexpr (requires { digest(*x, depth); }) { return mix(7, digest(*x, depth + 1)); }
        else { return 7; }
    }
    // A `std::atomic` or `std::atomic_ref`: what it holds, not the address its conversion streams.
    else if constexpr (requires { typename U::value_type; x.load(); x.is_lock_free(); }) { return mix(16, digest(x.load(), depth + 1)); }
    else if constexpr (requires { std::tuple_size<U>::value; }) {
        return std::apply([&](auto const&... e) { u64 h = 8; ((h = mix(h, digest(e, depth + 1))), ...); return h; }, x);
    }
    else if constexpr (requires (std::ostream& o) { o << x; }) { std::ostringstream o; o << x; return digest(o.str(), depth); }
    else if constexpr (std::is_invocable_v<U&>) {
        // A function expression's closure is mutable; the local it is called on is not const.
        auto& f = const_cast<U&>(x);
#if defined(__cpp_exceptions)
        try {
#endif
            if constexpr (std::is_void_v<std::invoke_result_t<U&>>) { std::invoke(f); return 9; }
            else { return mix(9, digest(std::invoke(f), depth + 1)); }
#if defined(__cpp_exceptions)
        } catch (...) { return 10; }
#endif
    }
    else if constexpr (std::is_aggregate_v<U> && std::is_class_v<U>) {
        constexpr int n = fields<U>();
        if constexpr (n == 1) { auto const& [a] = x; return mix(12, digest(a, depth + 1)); }
        else if constexpr (n == 2) { auto const& [a, b] = x; return mix(digest(a, depth + 1), digest(b, depth + 1)); }
        else if constexpr (n == 3) { auto const& [a, b, c] = x; return mix(mix(digest(a, depth + 1), digest(b, depth + 1)), digest(c, depth + 1)); }
        else if constexpr (n == 4) { auto const& [a, b, c, d] = x; return mix(mix(mix(digest(a, depth + 1), digest(b, depth + 1)), digest(c, depth + 1)), digest(d, depth + 1)); }
        else { return 12; }
    }
    else { return 14; }
}
}
template <typename T>
void mutate_touch(char const* name, T const& x) {
    auto h = cpp2_mutate::digest(x, 0);
    std::cout << "[touch " << name << " " << h << "]\n";
}
inline auto mutate_yes() -> bool { volatile bool b = true; return b; }
#define CPP2_MUTATE_FORWARD(x) ::cpp2_mutate::forward<decltype(x)>(x)
'''

ID = r'[A-Za-z_]\w*'
KEYWORDS = set('''return break continue throw else if while do for next inspect is as in out inout copy move forward
    this that true false nullptr type namespace operator new delete static_assert using final virtual override
    implicit const constexpr auto decltype sizeof alignof typeid co_await co_yield co_return'''.split())
SANITIZER = re.compile(r'runtime error: .*|ERROR: AddressSanitizer: \S+|Error: attempt to .*|terminate called.*')


def code_lines(text):
    """Each line with comments removed and string and character literals blanked
    (their quotes kept), and each line's raw text."""
    out, cur, i, n = [], [], 0, len(text)
    state = None  # None, 'line', 'block', ('str', q), ('raw', delim)
    while i < n:
        c = text[i]
        if c == '\n':
            out.append(''.join(cur)); cur = []
            if state == 'line': state = None
            i += 1; continue
        if state == 'line':
            i += 1; continue
        if state == 'block':
            if text.startswith('*/', i): state = None; i += 2; cur.append('  ')
            else: i += 1; cur.append(' ')
            continue
        if isinstance(state, tuple) and state[0] == 'str':
            if c == '\\': cur.append('  '); i += 2; continue
            if c == state[1]: state = None; cur.append(c)
            else: cur.append(' ')
            i += 1; continue
        if isinstance(state, tuple) and state[0] == 'raw':
            end = ')' + state[1] + '"'
            if text.startswith(end, i): state = None; cur.append(' ' * (len(end) - 1) + '"'); i += len(end)
            else: cur.append(' '); i += 1
            continue
        if text.startswith('//', i): state = 'line'; i += 2; continue
        if text.startswith('/*', i): state = 'block'; i += 2; cur.append('  '); continue
        m = re.match(r'(?:u8|u|U|L)?R"([^()\\ ]{0,16})\(', text[i:i + 24])
        if m and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == '_')):
            state = ('raw', m.group(1)); cur.append(' ' * (m.end() - 1) + '"'); i += m.end(); continue
        if c == '"' or (c == "'" and not (i > 0 and text[i - 1].isalnum() and i + 1 < n and text[i + 1].isalnum())):
            state = ('str', c); cur.append(c); i += 1; continue
        cur.append(c); i += 1
    out.append(''.join(cur))
    return out


def balanced(text, start):
    """The index after the parenthesis that closes the one at text[start]."""
    depth = 0
    for i in range(start, len(text)):
        if text[i] in '([{': depth += 1
        elif text[i] in ')]}':
            depth -= 1
            if depth == 0: return i + 1
    return len(text)


def split_top(text):
    parts, depth, cur = [], 0, ''
    for c in text:
        if c in '([{<': depth += 1
        elif c in ')]}>': depth -= 1
        if c == ',' and depth == 0: parts.append(cur); cur = ''
        else: cur += c
    if cur.strip(): parts.append(cur)
    return parts


def param_names(text):
    names = []
    for p in split_top(text):
        m = re.match(r'\s*(?:(?:in|copy|inout|out|move|forward|in_ref|forward_ref|implicit|virtual|override|final)\s+)*(' + ID + r')', p)
        if m and m.group(1) not in ('this', '_') and m.group(1) not in KEYWORDS:
            names.append(m.group(1))
    return names


class Block:
    def __init__(self, kind, line, params, parent):
        self.kind, self.line, self.params, self.parent = kind, line, params, parent
        self.name = None


class Source:
    """Blocks, statements and declarations of a Cpp2 file, read at token level."""

    def __init__(self, text):
        self.raw = text.split('\n')
        self.code = code_lines(text)
        self.blocks = [Block('file', -1, [], None)]
        self.stack_at = []       # per line: the block stack at its start
        self.starts = []         # per line: whether a statement starts there
        self.decls = []          # (name, line, block)
        self.getters = collections.defaultdict(list)   # type name: its members `f: (this) -> T`
        stack, parens, header, prev = [0], [0], '', ';'
        for ln, line in enumerate(self.code):
            self.stack_at.append(tuple(stack))
            first = line.strip()[:1]
            self.starts.append(bool(first) and prev in ';{}' and parens[-1] == 0)
            if self.starts[-1] and self.blocks[stack[-1]].kind in ('fn', 'stmt'):
                m = re.match(r'\s*(' + ID + r')\s*(?::=|:(?!:))', line)
                if m and m.group(1) not in KEYWORDS and m.group(1) != '_' and not re.match(r'\s*' + ID + r'\s*:\s*(<[^>]*>\s*)?\(', line):
                    self.decls.append((m.group(1), ln, stack[-1]))
            if self.starts[-1] and self.blocks[stack[-1]].kind == 'decl' and self.blocks[stack[-1]].name:
                m = re.match(r'\s*(?:public\s+)?(' + ID + r')\s*:\s*\(\s*(?:in\s+)?this\s*\)\s*->\s*([^=]*?)\s*=', line)
                if m and m.group(2) not in ('void', '') and not m.group(1).startswith('operator'):
                    self.getters[self.blocks[stack[-1]].name].append(m.group(1))
            for c in line:
                if c == '{':
                    stack.append(len(self.blocks))
                    self.blocks.append(self.classify(header, ln, stack[-2]))
                    parens.append(0); header = ''
                elif c == '}':
                    if len(stack) > 1: stack.pop(); parens.pop()
                    header = ''
                elif c in '([': parens[-1] += 1
                elif c in ')]': parens[-1] -= 1
                elif c == ';' and parens[-1] == 0: header = ''
                if c not in '{};': header += c
                if not c.isspace(): prev = c
            header += ' '

    def classify(self, header, ln, parent):
        h = header.strip()
        if h.endswith('='):
            if re.search(r'\b(type|namespace)\s*=$', h) or re.search(r'@\w+', h) and not re.search(r'\(', h):
                b = Block('decl', ln, [], parent)
                m = re.match(r'(' + ID + r')\s*:(?:\s*@\w+(?:<[^<>]*>)?)*\s*type\s*=$', h)
                b.name = m.group(1) if m else None
                return b
            m = None
            for m in re.finditer(r':\s*(<[^<>]*>\s*)?\(', h):
                pass
            if m:
                start = m.end() - 1
                return Block('fn', ln, param_names(h[start + 1:balanced(h, start) - 1]), parent)
            return Block('stmt', ln, [], parent)
        params = []
        m = re.search(r'\bdo\s*\(', h)
        if m:
            start = m.end() - 1
            params = param_names(h[start + 1:balanced(h, start) - 1])
        elif h.startswith('('):
            params = [n for n in re.findall(r'(' + ID + r')\s*:', h[1:balanced(h, 0) - 1]) if n not in KEYWORDS]
        return Block('stmt', ln, params, parent)

    def function_of(self, ln):
        """The index of the function body block enclosing line ln, and the stack from it inward."""
        stack = self.stack_at[ln]
        for i in range(len(stack) - 1, -1, -1):
            kind = self.blocks[stack[i]].kind
            if kind == 'fn': return stack[i], stack[i:]
            if kind != 'stmt': return None, ()
        return None, ()

    def simple(self, ln):
        """Whether line ln is a whole statement of a function body: it starts a
        statement, ends with `;` and its brackets balance."""
        if ln >= len(self.code) or not self.starts[ln]: return False
        line = self.code[ln].strip()
        if not line.endswith(';') or self.blocks[self.stack_at[ln][-1]].kind not in ('fn', 'stmt'): return False
        depth = 0
        for c in line:
            if c in '([{': depth += 1
            elif c in ')]}':
                depth -= 1
                if depth < 0: return False
        return depth == 0 and self.function_of(ln)[0] is not None

    def visible(self, ln):
        """Names of locals and parameters visible at line ln in its function."""
        fn, stack = self.function_of(ln)
        if fn is None: return set()
        names = set()
        for b in stack:
            names |= set(self.blocks[b].params)
        names |= {n for n, d, b in self.decls if d < ln and b in stack}
        return names

    def declared(self, ln):
        m = re.match(r'\s*(' + ID + r')\s*(?::=|:(?!:))', self.code[ln])
        return m.group(1) if m and self.starts[ln] else None

    def words(self, ln):
        return set(re.findall(ID, self.raw[ln])) if ln < len(self.raw) else set()

    def previous_statement(self, ln):
        """The simple statement just before line ln in the same block, if any."""
        p = ln - 1
        while p >= 0 and not self.code[p].strip(): p -= 1
        if p >= 0 and self.simple(p) and self.stack_at[p] == self.stack_at[ln]: return p
        return None

    def reads(self, ln, h):
        """Expressions that read h at line ln: h, and each member `f: (this) -> T`
        of its declared type when a type of the file."""
        decl = next((d for n, d, _ in reversed(self.decls) if n == h and d < ln), None)
        m = re.match(r'\s*' + h + r'\s*:\s*(' + ID + r')\b(?!\s*[<:])', self.code[decl]) if decl is not None else None
        return [h] + ([f'{h}.{g}()' for g in self.getters.get(m.group(1), [])] if m else [])

    def related(self, ln, x):
        """Names visible at ln that a statement of its function up to ln mentions
        together with x, also through other names."""
        fn, _ = self.function_of(ln)
        visible = self.visible(ln)
        names = visible | {n for n, _, _ in self.decls} | {x}
        parent = {}
        def find(a):
            while parent.get(a, a) != a: a = parent[a]
            return a
        start = self.blocks[fn].line
        for l in range(start, ln + 1):
            ws = sorted(self.words(l) & names)
            for w in ws[1:]:
                parent[find(w)] = find(ws[0])
        root = find(x)
        return sorted(n for n in visible if n != x and find(n) == root)


def program_sets(name):
    ports = os.path.join(repo, 'tests', 'ports')
    skip = set()
    for line in open(os.path.join(repo, 'tools', 'poison-last-use.skip')):
        f = line.split()
        if len(f) == 2 and not f[0].startswith('#'): skip.add((f[0], f[1]))
    def port_ok(f):
        rel = os.path.relpath(f, ports)[:-5]
        text = open(f).read()
        return (('port', rel) not in skip and not f.endswith('.tu.cpp2') and '// expect-error:' not in text
                and '// link:' not in text and not re.search(r'#include\s*[<"][^>"]*\.h2', text)
                and not re.search(r'//\s*flags:.*-I', text) and os.path.exists(f[:-5] + '.out'))
    def corpus_ok(f):
        n = os.path.basename(f)[:-5]
        return ('corpus', n) not in skip and not n.endswith('-error')
    allports = sorted(f for f in glob.glob(os.path.join(ports, '**', '*.cpp2'), recursive=True) if port_ok(f))
    upstream = os.path.realpath(os.path.join(repo, '..', 'cppfront', 'regression-tests'))
    corpus = sorted(f for f in glob.glob(os.path.join(upstream, 'pure2-*.cpp2')) + glob.glob(os.path.join(upstream, 'mixed-*.cpp2'))
                    if corpus_ok(f))
    if name == 'ports': return allports
    if name == 'fast': return [f for f in allports if '/programs/' in f or '_last_use' in f]
    if name == 'last-use': return [f for f in allports if '_last_use' in f]
    if name == 'corpus': return corpus
    if name == 'all': return allports + corpus
    return None


class Program:
    def __init__(self, path):
        self.path = os.path.realpath(path)
        self.name = os.path.relpath(self.path, repo).replace('/', '-')[:-5]
        self.text = open(self.path).read()
        self.corpus = '/regression-tests/' in self.path
        flags = re.findall(r'^\s*//\s*flags:\s*(.*)$', self.text, re.M)
        self.flags = flags[0].split() if flags else []
        std = re.findall(r'^\s*//\s*cxx-std:\s*(\S+)', self.text, re.M)
        self.std = std[0] if std else 'c++23'
        self.cxxflags = []
        for f in self.flags:
            bare = f.lstrip('-')
            for full in ('fno-exceptions', 'fno-rtti'):
                if len(bare) >= 5 and full.startswith(bare):
                    # The runtime header is included first, so it sees the define the translation makes.
                    self.cxxflags += ['-' + full, '-DCPP2_NO_' + ('EXCEPTIONS' if full == 'fno-exceptions' else 'RTTI') + '=Yes']
        if self.corpus:
            if os.path.basename(self.path)[:-5] in ('pure2-last-use', 'pure2-types-order-independence-and-nesting'):
                self.text = subprocess.run(['perl', os.path.join(repo, 'tools', 'upstream-rewrites.pl'), self.path],
                                           capture_output=True, text=True).stdout
            self.cxxflags += ['-DCPP2_INCLUDE_STD=Yes', '-pthread']
        self.source = Source(self.text)
        self.oracle = 'copy'


class Variant:
    """A program with atoms, each a mutation: a description and edits, (op, line,
    text) for op in after, before, replace."""

    def __init__(self, program, atoms):
        self.program, self.atoms = program, atoms
        self.desc = [d for d, _ in atoms]
        self.id = hashlib.sha1((program.name + json.dumps(self.desc, sort_keys=True)).encode()).hexdigest()[:10]

    def render(self):
        lines = list(self.program.text.split('\n'))
        edits = {'before': collections.defaultdict(list), 'after': collections.defaultdict(list), 'replace': {}}
        for _, atom_edits in self.atoms:
            for op, ln, text in atom_edits:
                if op == 'replace': edits[op][ln] = text
                else: edits[op][ln].append(text)
        out, newline = [], {}
        for i, line in enumerate(lines):
            out += edits['before'].get(i, [])
            newline[i] = len(out)
            out.append(edits['replace'].get(i, line))
            out += edits['after'].get(i, [])
        return '\n'.join(out), newline


def indent(line):
    return line[:len(line) - len(line.lstrip())]


def capture_by_address(stmt, names):
    """stmt with each mention of a name in names written `n&$*`."""
    return re.sub(r'(?<![\w.:$"])(' + '|'.join(map(re.escape, sorted(names, key=len, reverse=True))) + r')\b(?!\s*(?::|&\$|\$))',
                  lambda m: m.group(1) + '&$*', stmt)


def touch(pad, e):
    return f'{pad}mutate_touch("{e}", {e});'


def atoms(program, sites, rng, max_sites):
    """The mutations of a program at its move sites: (description, edits, lines)
    where lines are those a structural mutation rewrites."""
    src = program.source
    by_line = collections.defaultdict(set)
    for ln, x in sites:
        by_line[ln].add(x)
    lines = sorted(by_line)
    rng.shuffle(lines)
    out = []
    for k, ln in enumerate(sorted(lines[:max_sites])):
        pad = indent(src.raw[ln])
        stmt = src.raw[ln].strip()
        decl = src.declared(ln)
        first = re.match(ID, stmt)
        if first and first.group(0) in ('return', 'break', 'continue', 'throw'): continue
        reads = [(x, e) for x in sorted(by_line[ln]) for h in src.related(ln, x) for e in src.reads(ln, h)]
        for x, e in reads:
            out.append(({'op': 'read', 'line': ln + 1, 'x': x, 'read': e}, [('after', ln, touch(pad, e))], set()))
        xs = ','.join(sorted(by_line[ln]))
        es = sorted({e for _, e in reads})
        after = [('after', ln, touch(pad, e)) for e in es]
        def structural(op, edits, rewritten):
            out.append(({'op': op, 'line': ln + 1, 'x': xs, 'reads': es}, edits + after, rewritten))
        prev = src.previous_statement(ln)
        if decl is None:
            structural('loop', [('replace', ln, f'{pad}(copy mutate_i{k} := 0) while mutate_i{k} < 2 next mutate_i{k}++ {{ {stmt} }}')], {ln})
            structural('branch', [('replace', ln, f'{pad}if mutate_yes() {{ {stmt} }}')], {ln})
            names = src.visible(ln) & src.words(ln)
            if prev is not None and names and src.declared(prev) not in names:
                structural('lambda', [('before', prev, f'{pad}mutate_f{k} := :() = {{ {capture_by_address(stmt, names)} }};'),
                                      ('replace', ln, f'{pad}mutate_f{k}();')], {prev, ln})
        if prev is not None:
            pdecl = src.declared(prev)
            if not (pdecl and pdecl in src.words(ln)) and not (decl and decl in src.words(prev)):
                structural('swap', [('replace', prev, src.raw[ln]), ('replace', ln, src.raw[prev])], {prev, ln})
    return out


def mutations(program, sites, rng, max_sites, group):
    """The variants of a program: its mutations, shuffled and packed up to group
    to a variant, where no two rewrite the same line or read after a rewritten one."""
    found = atoms(program, sites, rng, max_sites)
    rng.shuffle(found)
    packed = []   # [atoms, lines touched, lines rewritten]
    for desc, edits, rewritten in found:
        touched = rewritten | {desc['line'] - 1}
        for v in packed:
            if len(v[0]) < group and not (rewritten & v[1]) and not (touched & v[2]):
                v[0].append((desc, edits)); v[1] |= touched; v[2] |= rewritten
                break
        else:
            packed.append([[(desc, edits)], set(touched), set(rewritten)])
    return [Variant(program, v[0]) for v in packed]


class Runner:
    def __init__(self, args):
        self.args = args
        self.flags = args.flags.split()
        self.pch = os.path.join(args.out, 'pch', os.path.basename(args.cxx))
        self.sed = os.path.join(repo, 'tools', 'poison-last-use.sed')
        self.pchs = {}
        self.header = os.path.join(self.pch, 'cpp2_mutate.h')

    def cxxflags(self, program):
        return [f'-std={program.std}', '-O0', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
                '-fno-omit-frame-pointer', '-D_GLIBCXX_DEBUG', '-w'] + program.cxxflags

    def prepare(self, programs):
        """A precompiled runtime header for each set of compiler flags."""
        os.makedirs(self.pch, exist_ok=True)
        if not os.path.exists(self.header) or open(self.header).read() != RUNTIME:
            with open(self.header, 'w') as f: f.write(RUNTIME)
        keys = {}
        for p in programs:
            flags = self.cxxflags(p)
            keys[' '.join(flags)] = flags
        def build(item):
            key, flags = item
            d = os.path.join(self.pch, hashlib.sha1(key.encode()).hexdigest()[:10])
            os.makedirs(d, exist_ok=True)
            header = os.path.join(d, 'cpp2_mutate.h')
            if not os.path.exists(header) or open(header).read() != RUNTIME:
                with open(header, 'w') as f: f.write(RUNTIME)
            try:
                return key, uaf_fuzz.build_pch(self.args.cxx, flags + ['-I', self.args.runtime], header)
            except subprocess.CalledProcessError:
                return key, ['-include', header]
        with concurrent.futures.ThreadPoolExecutor(self.args.jobs) as ex:
            self.pchs = dict(ex.map(build, keys.items()))

    def translate(self, program, text, work):
        name = os.path.basename(program.path)
        with open(os.path.join(work, name), 'w') as f: f.write(text)
        cmd = ['timeout', '60', self.args.bin, '-translate-only'] + program.flags + self.flags + [name, '-o', 'prog.cpp', '-s', 'prog.map']
        t = subprocess.run(cmd, capture_output=True, cwd=work)
        msg = t.stdout.decode(errors='replace') + t.stderr.decode(errors='replace')
        if t.returncode >= 124 or t.returncode < 0:
            return ('crash', msg.strip()[-300:])
        if t.returncode != 0:
            return ('reject', msg)
        return None

    def moves(self, work):
        """(source line, name) of each last-use move in the translation, before poisoning."""
        smap = json.load(open(os.path.join(work, 'prog.map')))['lines']
        out = set()
        for i, line in enumerate(open(os.path.join(work, 'prog.cpp'), errors='replace').read().split('\n')):
            if i >= len(smap) or smap[i] is None: continue
            for m in re.finditer(r'(static_cast<void>\()?(?<![\w:])(?:cpp2::move|CPP2_FORWARD|cpp2::impl::last_use\w*<.*?>)\((' + ID + r')\)', line):
                if not m.group(1) and not m.group(2).startswith('__cpp2_') and m.group(2) not in ('that', 'this'):
                    out.add((smap[i] - 1, m.group(2)))
        return out

    def compile(self, program, work):
        path = os.path.join(work, 'prog.cpp')
        subprocess.run(['sed', '-i', '-f', self.sed, '-e', 's/cpp2::impl::poison_move(/cpp2_mutate::move(/g', '-e', 's/cpp2::impl::poison_last_use/cpp2_mutate::last_use/g',
                        '-e', 's/CPP2_POISON_FORWARD(/CPP2_MUTATE_FORWARD(/g', path], check=True)
        flags = self.cxxflags(program)
        if re.search(r'#define CPP2_(INCLUDE|IMPORT)_STD', open(path, errors='replace').read(4000)) and '-DCPP2_INCLUDE_STD=Yes' not in flags:
            flags = flags + ['-DCPP2_INCLUDE_STD=Yes']
        include = self.pchs.get(' '.join(flags), ['-include', self.header])
        cmd = ['timeout', '300', self.args.cxx] + flags + include + ['-I', self.args.runtime,
                                                                   '-I', os.path.dirname(program.path), 'prog.cpp', '-o', 'prog']
        c = subprocess.run(cmd, capture_output=True, cwd=work)
        return None if c.returncode == 0 else c.stderr.decode(errors='replace')

    def execute(self, work, mode):
        env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='print_stacktrace=0', CPP2_MUTATE_MODE=str(mode))
        p = subprocess.run(['timeout', '10', './prog'], capture_output=True, cwd=work, env=env, stdin=subprocess.DEVNULL)
        err = p.stderr.decode(errors='replace')
        report = SANITIZER.search(err)
        return {'status': p.returncode, 'out': p.stdout.decode(errors='replace'), 'report': report.group(0)[:200] if report else None,
                'err': err[-3000:]}

    def check(self, program, text, work, want_moves=False, oracle='copy'):
        """Translate, compile and run text; return (result, detail, moves). The
        oracle names the run the others must print alike: `copy`, `move` (the
        poisoned run against the plain one) or `sanitize` (sanitizers only)."""
        os.makedirs(work, exist_ok=True)
        t = self.translate(program, text, work)
        if t: return t[0], t[1], None
        mv = self.moves(work) if want_moves else None
        err = self.compile(program, work)
        if err: return 'cfail', err, mv
        runs = {name: self.execute(work, mode) for name, mode in (('copy', 2), ('move', 0), ('poison', 1))}
        if runs['copy']['report'] or runs['copy']['status'] >= 124:
            return 'invalid', runs, mv
        if runs['move']['report'] or runs['poison']['report']:
            return 'sanitizer', runs, mv
        ref = runs.get(oracle)
        if ref and any(r['out'] != ref['out'] or r['status'] != ref['status'] for r in (runs['move'], runs['poison'])):
            return 'wrong', runs, mv
        return 'ok', runs, mv

    def oracle(self, runs):
        """The oracle a program's unmutated runs allow, or None."""
        if any(r['report'] or r['status'] >= 124 for r in runs.values()): return None
        same = lambda a, b: runs[a]['out'] == runs[b]['out'] and runs[a]['status'] == runs[b]['status']
        if same('copy', 'move') and same('copy', 'poison'): return 'copy'
        return 'move' if same('move', 'poison') else 'sanitize'


def first_line(pattern, text):
    m = re.search(pattern, text or '', re.M)
    return m.group(0)[:160] if m else ''


def diagnostic(msg):
    return first_line(r'error: .*', msg)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--programs', nargs='+', default=['fast'])
    ap.add_argument('--max-programs', type=int, default=0, help='sample this many programs (0: all)')
    ap.add_argument('--max-sites', type=int, default=6, help='move sites mutated per program')
    ap.add_argument('--max-variants', type=int, default=0, help='variants per program (0: all)')
    ap.add_argument('--group', type=int, default=6, help='mutations per variant')
    ap.add_argument('--flags', default='')
    ap.add_argument('--jobs', type=int, default=6)
    ap.add_argument('--out', default='/tmp/uaf-mutate')
    ap.add_argument('--bin', default=os.path.join(repo, 'build', 'cppfrontier'))
    ap.add_argument('--runtime', default=os.path.join(repo, 'runtime'))
    ap.add_argument('--cxx', default=uaf_fuzz.default_cxx(), help=uaf_fuzz.CXX_HELP)
    ap.add_argument('--no-overpin', action='store_true')
    ap.add_argument('--keep', action='store_true', help='keep each work directory')
    ap.add_argument('--gaps', default=os.path.join(repo, 'tools', 'uaf-mutate.gaps'),
                    help='documented gaps: lines `program line name`, a move of name at that line')
    ap.add_argument('--expect-clean', action='store_true')
    ap.add_argument('--print', metavar='ID')
    args = ap.parse_args()
    args.out = os.path.realpath(args.out)
    args.bin = os.path.realpath(args.bin)
    args.runtime = os.path.realpath(args.runtime)

    files = []
    for p in args.programs:
        files += program_sets(p) or [p]
    rng = random.Random(args.seed)
    if args.max_programs and len(files) > args.max_programs:
        files = sorted(rng.sample(files, args.max_programs))
    programs = [Program(f) for f in files]
    runner = Runner(args)

    if args.print:
        for p in programs:
            for v in mutations(p, runner_sites_cached(args, p) or set(), random.Random(f'{args.seed}:{p.name}'), args.max_sites, args.group):
                for w in [v] + [Variant(p, [atom]) for atom in v.atoms]:
                    if w.id == args.print:
                        print(w.render()[0]); return
        sys.exit(f'no variant {args.print}')

    os.makedirs(args.out, exist_ok=True)
    for d in ('work', 'fail', 'sites'):
        shutil.rmtree(os.path.join(args.out, d), ignore_errors=True)
        os.makedirs(os.path.join(args.out, d))
    runner.prepare(programs)
    results = open(os.path.join(args.out, 'results.jsonl'), 'w', buffering=1)
    counts = collections.Counter()
    buckets = collections.defaultdict(list)

    def save(v, kind, key, detail, text):
        d = os.path.join(args.out, 'fail', re.sub(r'[^\w.-]+', '_', f'{kind}-{key}')[:120], f'{v.program.name}-{v.id}')
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, os.path.basename(v.program.path)), 'w') as f: f.write(text)
        with open(os.path.join(d, 'mutation.json'), 'w') as f:
            json.dump({'program': v.program.path, 'flags': v.program.flags + runner.flags, 'mutations': v.desc}, f, indent=1)
        if isinstance(detail, dict):
            for name, r in detail.items():
                with open(os.path.join(d, name + '.txt'), 'w') as f:
                    f.write(f"status {r['status']}\n{r['out']}\n--- stderr\n{r['err']}")
        else:
            with open(os.path.join(d, 'message.txt'), 'w') as f: f.write(str(detail))
        work = os.path.join(args.out, 'work', v.id)
        if os.path.exists(os.path.join(work, 'prog.cpp')): shutil.copy(os.path.join(work, 'prog.cpp'), d)

    gaps = set()
    for line in open(args.gaps) if os.path.exists(args.gaps) else []:
        f = line.split('#')[0].split()
        if len(f) == 3: gaps.add((os.path.realpath(os.path.join(repo, f[0])), int(f[1]), f[2]))

    def known(v):
        """Whether a variant of one mutation is at a documented gap."""
        d = v.desc[0]
        return len(v.desc) == 1 and any((v.program.path, d['line'], x) in gaps for x in d['x'].split(','))

    def baseline(p):
        """Records of a program's baseline, and its variants when the baseline passes."""
        base = os.path.join(args.out, 'work', p.name + '-base')
        result, detail, sites = runner.check(p, p.text, base, want_moves=True)
        if result in ('ok', 'wrong'):
            p.oracle = runner.oracle(detail)
            result = 'ok' if p.oracle else 'sanitizer'
        if result != 'ok':
            return [{'program': p.name, 'variant': 'baseline', 'result': 'baseline-' + result,
                     'key': diagnostic(detail) if result in ('reject', 'cfail') else str(detail)[:200] if result == 'crash' else ''}], []
        shutil.rmtree(base, ignore_errors=True)
        src = p.source
        sites = {(ln, x) for ln, x in sites if 0 <= ln < len(src.raw) and x in src.words(ln) and src.simple(ln)}
        with open(os.path.join(args.out, 'sites', p.name + '.txt'), 'w') as f:
            for ln, x in sorted(sites): f.write(f'{ln + 1} {x}\n')
        variants = mutations(p, sites, random.Random(f'{args.seed}:{p.name}'), args.max_sites, args.group)
        if args.max_variants: variants = variants[:args.max_variants]
        return [], [('variant', v) for v in variants]

    def variant(v):
        """Run a variant; return its record and the tasks that follow it."""
        p = v.program
        text, newline = v.render()
        work = os.path.join(args.out, 'work', v.id)
        result, detail, mv = runner.check(p, text, work, want_moves=True, oracle=p.oracle)
        rec = {'program': p.name, 'variant': v.id, 'desc': v.desc, 'result': result, 'oracle': p.oracle}
        tasks = []
        if result in ('sanitizer', 'wrong', 'invalid', 'reject', 'cfail', 'crash') and len(v.atoms) > 1:
            # Each mutation alone.
            rec['result'] = 'split'
            tasks = [('variant', Variant(p, [atom])) for atom in v.atoms]
        elif result in ('sanitizer', 'wrong') and known(v):
            rec['result'] = 'gap'
        elif result in ('sanitizer', 'wrong', 'crash'):
            key = (detail['move']['report'] or detail['poison']['report']) if result == 'sanitizer' else 'wrong'
            rec['key'] = f"{v.desc[0]['op']}: " + re.sub(r'0x[0-9a-f]+', '', str(key))[:80]
            save(v, result, v.desc[0]['op'], detail, text)
        elif result in ('reject', 'cfail'):
            rec['key'] = diagnostic(detail)
        elif result == 'invalid':
            rec['key'] = detail['copy']['report'] or f"status {detail['copy']['status']}"
        if result == 'ok' and p.oracle == 'copy' and not args.no_overpin:
            # Another mutation of the variant may be what keeps x unmoved: the
            # overpin task checks the read alone.
            tasks = [('overpin', (p, d['line'], d['x'], d['read'])) for d in v.desc
                     if d['op'] == 'read' and (newline[d['line'] - 1], d['x']) not in mv]
        if not args.keep: shutil.rmtree(work, ignore_errors=True)
        return [rec], tasks

    def overpin(p, ln, x, e):
        """The read e kept x unmoved at line ln: move x there, poisoned, and run."""
        src = p.source
        pad = indent(src.raw[ln - 1])
        moved = re.sub(r'(?<![\w.:$])' + x + r'\b(?!\s*(?::|\$|&))', f'(move {x})', src.raw[ln - 1], count=1)
        desc = {'op': 'overpin', 'line': ln, 'x': x, 'read': e}
        forced = Variant(p, [(desc, [('after', ln - 1, touch(pad, e)), ('replace', ln - 1, moved)])])
        work = os.path.join(args.out, 'work', forced.id)
        os.makedirs(work, exist_ok=True)
        try:
            # The read alone keeps x unmoved.
            text, newline = Variant(p, [(desc, [('after', ln - 1, touch(pad, e))])]).render()
            if runner.translate(p, text, work) or (newline[ln - 1], x) in runner.moves(work): return [], []
            text, newline = forced.render()
            if runner.translate(p, text, work): return [], []
            cpp = os.path.join(work, 'prog.cpp')
            smap = json.load(open(os.path.join(work, 'prog.map')))['lines']
            out = open(cpp, errors='replace').read().split('\n')
            hit = False
            for i, line in enumerate(out):
                if i < len(smap) and smap[i] == newline[ln - 1] + 1 and f'std::move({x})' in line:
                    out[i] = line.replace(f'std::move({x})', f'cpp2::move({x})'); hit = True
            if not hit: return [], []
            open(cpp, 'w').write('\n'.join(out))
            if runner.compile(p, work): return [], []
            runs = {'copy': runner.execute(work, 2)}
            if runs['copy']['report']: return [], []
            ok = True
            for name, mode in (('move', 0), ('poison', 1)):
                r = runs[name] = runner.execute(work, mode)
                ok = ok and not r['report'] and r['out'] == runs['copy']['out'] and r['status'] == runs['copy']['status']
            base = re.match(ID, e).group(0)
            decl = next((src.raw[d].strip() for n, d, b in reversed(src.decls) if n == base and d < ln - 1), f'parameter {base}')
            if ok: save(forced, 'overpin', re.sub(r'\W+', '_', base), runs, text)
            return [{'program': p.name, 'variant': forced.id, 'desc': [desc],
                     'result': 'overpin' if ok else 'pinned', 'key': decl[:100]}], []
        finally:
            shutil.rmtree(work, ignore_errors=True)

    def record(rec):
        results.write(json.dumps(rec) + '\n')
        counts[rec['result']] += 1
        if rec['result'] in ('sanitizer', 'wrong', 'crash', 'overpin', 'baseline-crash'):
            buckets[(rec['result'], rec.get('key', ''))].append(f"{rec['program']}:{rec['variant']} {json.dumps(rec.get('desc'))}")

    run = {'variant': variant, 'overpin': lambda t: overpin(*t)}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        pending = {ex.submit(baseline, p) for p in programs}
        while pending:
            done, pending = concurrent.futures.wait(pending, return_when=concurrent.futures.FIRST_COMPLETED)
            for f in done:
                recs, tasks = f.result()
                for rec in recs: record(rec)
                for kind, item in tasks: pending.add(ex.submit(run[kind], item))
            results.flush()
    results.close()
    print(f"{len(programs)} programs: " + ', '.join(f'{k} {v}' for k, v in sorted(counts.items())) + f" (flags: {args.flags or 'none'})")
    for (kind, key), items in sorted(buckets.items(), key=lambda kv: (kv[0][0] == 'overpin', -len(kv[1]))):
        print(f'{kind} [{len(items)}] {key}')
        for item in items[:3]: print('   ', item)
    bad = sum(counts[k] for k in ('sanitizer', 'wrong', 'crash', 'baseline-crash'))
    if args.expect_clean and bad:
        sys.exit(1)


def runner_sites_cached(args, p):
    path = os.path.join(args.out, 'sites', p.name + '.txt')
    if not os.path.exists(path): return None
    return {(int(l.split()[0]) - 1, l.split()[1]) for l in open(path) if l.strip()}


if __name__ == '__main__':
    main()
