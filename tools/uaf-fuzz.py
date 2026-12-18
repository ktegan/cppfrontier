#!/usr/bin/env python3
"""Last-use fuzzer for use-after-free: generate small Cpp2 cases in which a
holder refers into an owner, the owner's last mention passes it to a sink
that consumes and destroys what it is given, and the holder is used after
that. Each case prints the sink's digest of the owner and the holder's read,
whose values are known, so a move of the owner the holder still refers to
shows as a sanitizer report or a wrong value.

A case is one choice from each dimension: owner payload and wrapper, owner
origin, holder, transfer of the holder (sometimes after another, the chain),
sink, sink target (the whole owner or the holder's part of it) and placement.
Besides the first forms, most cases draw from the later ones: holders that
are member calls taking the owner `inout` (a book of views through a
receiver, a pointer or smart pointer to it, a copy of either, a handle, a
builder chain, a part or a derived type), callbacks stored in an object (a
bus of `std::function` handlers), closure copies, `std::invoke`,
`std::apply`, function pointers, a holder crossing a function `inout` and
back by return, threads and futures, and `std::weak_ptr` members and
containers; transfers through a callback stored in a bus, a stash or box
that returns it, a pointer, a smart pointer, a closure returning it and
`std::invoke`; chains of up to two different transfers; and placements that
move in one loop iteration and read in the next or end on a `break` or
`return` path. `--classic` draws only the first forms, as before them.
Cases are deterministic for a seed and index. Many cases share one translation unit,
which is translated once, compiled once with -fsanitize=address,undefined
-D_GLIBCXX_DEBUG by --cxx (default $CXX, else clang++ when installed, else g++)
and run; a case that fails is isolated and saved with the exact program, its
dimensions and its outcome.

Expected outcomes: `ok`; `diag` (`move-argument-held`, from the translator or
the runtime's static assertion, for a held owner passed
whole or as a member path to a `move` parameter); `held` (another held part
passed to a `move` parameter: the diagnostic or the Cpp1 compiler's binding
error); `inherent` (a move-only owner held and passed by copy, a part passed
to a `move` parameter, a holder that owns its data made from an owner of unseen
type, or under `owning-last-use` any holder that owns its data, which no
translation needs to accept: a translate or compile error, or a run);
`gap` (a documented gap, recorded but not a failure). Results: `ok`, `translate`,
`compile`, `sanitizer`, `wrong`, `crash`.

Failures are bucketed by message and saved under OUT/fail/; results.jsonl has
one line per case. `--only S:I,...` (or a results.jsonl, for its failures)
reruns cases, `--print` shows their program, and `--reduce` makes each
failure's dimensions as simple as it can while it still fails
(OUT/reduced.txt).

usage: tools/uaf-fuzz.py [--seeds A:B | --seed N] [--cases N] [--jobs N] [--out DIR]
                         [--bin PATH] [--cxx CXX] [--flags FLAGS] [--runtime DIR] [--only CASES]
                         [--print] [--keep] [--reduce] [--expect-clean] [--classic]
    tools/uaf-fuzz.py --seeds 1:401 --cases 50 --jobs 6          # 20000 cases
    tools/uaf-fuzz.py --flags=-experiment=owning-last-use ...
"""
import argparse, collections, concurrent.futures, copy, hashlib, json, os, random, re, shutil, subprocess, sys

repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

S = 'abcdefghijklmnopqrstuvwxyz-0123456789-uafgen-payload-on-the-heap'
V = [3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3, 2, 3, 8, 4]


def D(x):
    """digest() of the runtime header: sum of (i + 1) * element."""
    return sum((i + 1) * (ord(c) if isinstance(c, str) else c) for i, c in enumerate(x))


# Runtime header, precompiled: helpers the translator does not see.
RUNTIME = r'''#pragma once
#include "cpp2util.h"
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <regex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <variant>
#include <vector>
inline int digest(int x) { return x; }
inline int digest(std::string_view s) { int h = 0, i = 1; for (char c : s) h += (i++) * (unsigned char)c; return h; }
inline int digest(const char* s) { return digest(std::string_view(s)); }
inline int digest(const std::string& s) { return digest(std::string_view(s)); }
inline int digest(std::span<const int> v) { int h = 0, i = 1; for (int c : v) h += (i++) * c; return h; }
inline int digest(const std::vector<int>& v) { return digest(std::span<const int>(v)); }
template<class T> int digest(const std::vector<T>& v);
template<class K, class T> int digest(const std::map<K, T>& m);
template<class T> int digest(const std::unique_ptr<T>& p);
template<class T> int digest(const std::shared_ptr<T>& p);
template<class T> int digest(const std::optional<T>& o);
template<class... T> int digest(const std::variant<T...>& v);
template<class A, class B> int digest(const std::pair<A, B>& p);
template<class... T> int digest(const std::tuple<T...>& t);
template<class T> requires requires (const T& t) { t.text; t.n; } int digest(const T& t) { return digest(t.text) + t.n; }
template<class T> int digest(const std::vector<T>& v) { int h = 0; for (auto const& e : v) h += digest(e); return h; }
template<class K, class T> int digest(const std::map<K, T>& m) { int h = 0; for (auto const& e : m) h += digest(e.second); return h; }
template<class T> int digest(const std::unique_ptr<T>& p) { return p ? digest(*p) : -1; }
template<class T> int digest(const std::shared_ptr<T>& p) { return p ? digest(*p) : -1; }
template<class T> int digest(const std::optional<T>& o) { return o ? digest(*o) : -1; }
template<class... T> int digest(const std::variant<T...>& v) { return std::visit([](auto const& e) { return digest(e); }, v); }
template<class A, class B> int digest(const std::pair<A, B>& p) { return digest(p.first) + digest(p.second); }
template<class... T> int digest(const std::tuple<T...>& t) { return std::apply([](auto const&... e) { return (0 + ... + digest(e)); }, t); }
template<class R> int digest_r(R&& r) { int h = 0, i = 1; for (auto c : r) h += (i++) * (int)(unsigned char)c; return h; }
inline int digest_n(const int* p, int n) { return digest(std::span<const int>(p, n)); }
inline int val(char c) { return (unsigned char)c; }
inline int val(int x) { return x; }
inline bool yes() { volatile bool b = true; return b; }
inline const std::regex& digits() { static const std::regex re("[0-9]+"); return re; }
inline std::string mk_s() { return "''' + S + r'''"; }
inline std::vector<int> mk_v() { return {''' + ', '.join(map(str, V)) + r'''}; }
template<class T> std::map<int, T> mk_map(T v) { std::map<int, T> m; m.emplace(1, std::move(v)); return m; }
template<class T> int cpp1_take(T x) { return digest(x); }
template<class T> int cpp1_sink(T&& x) { std::remove_cvref_t<T> y(std::forward<T>(x)); return digest(y); }
template<class O> int cpp1_insert(O out) { *out = 7; return 7; }
'''

# Shared declarations of each program: Cpp1 lines the translator sees, then Cpp2.
PRELUDE = r'''struct crec_s { std::string text; int n; std::string_view view() const { return text; } };
struct crec_v { std::vector<int> text; int n; std::span<const int> view() const { return text; } };
struct cbox_s { std::string_view v; };
struct cbox_v { std::span<int> v; };
template <> struct cpp2::owns_data<cbox_s> : std::false_type {};
template <> struct cpp2::owns_data<cbox_v> : std::false_type {};
struct cutil { static std::string_view first(const std::string& s) { return std::string_view(s).substr(0, 10); } };
inline std::string_view cpp1_view(const std::string& s) { return std::string_view(s).substr(0, 10); }
inline std::span<const int> cpp1_span(const std::vector<int>& v) { return std::span<const int>(v).first(3); }
inline auto cpp1_auto_view(const std::string& s) { return std::string_view(s).substr(0, 10); }
inline int cpp1_take_s(std::string s) { return digest(s); }
#define VIEW(x) std::string_view(x)
struct cother { int k; };
inline int operator%(cother o, int n) { return o.k % n; }

srec: @struct type = { text: std::string; n: int; view: (this) -> std::string_view = text; text_ptr: (this) -> *const std::string = text&; }
vrec: @struct type = { text: std::vector<int>; n: int; view: (this) -> std::span<const int> = text; text_ptr: (this) -> *const std::vector<int> = text&; }
trec: @struct <T> type = { text: T; n: int; }
svbox: @struct type = { v: std::string_view; }
pbox: @struct <T> type = { p: *const T; }
spbox: @struct type = { v: std::span<int>; }
hbox: @struct <T> type = { v: T; }
obox: @struct <T> type = { v: T; }
take_copy: <T> (copy x: T) -> int = digest(x);
take_fwd: (forward x: _) -> int = take_copy(x);
relay: <T> (x: T) -> T = x;
relay_nr: <T> (x: T) -> (r: T) = { r = x; }
put: <T> (out r: T, x: T) = { r = x; }
set: <T> (inout r: T, x: T) = { r = x; }
first_word: (s: std::string) -> std::string_view = std::string_view(s).substr(0, 10);
first_word_d: (s: std::string) -> _ = std::string_view(s).substr(0, 10);
first_word_nr: (s: std::string) -> (r: std::string_view, n: int) = { r = std::string_view(s).substr(0, 10); n = 10; }
cutter: @struct type = { n: int = 10; operator[]: (this, s: std::string) -> std::string_view = std::string_view(s).substr(0, n); }
operator/: (c: cutter, s: std::string) -> std::string_view = std::string_view(s).substr(0, c.n);
first_three: (v: std::vector<int>) -> std::span<const int> = std::span<const int>(v).first(3);
address_of: <T> (x: T) -> *const T = x&;
sbook: @struct type = {
    names: std::vector<std::string_view> = ();
    add: (inout this, s: std::string) = { names.push_back(s); }
    mark: (inout this) -> forward sbook = this;
    chain: (inout this, s: std::string) -> forward sbook = { names.push_back(s); return this; }
}
vbook: @struct type = {
    names: std::vector<std::span<const int>> = ();
    add: (inout this, v: std::vector<int>) = { names.push_back(v); }
    mark: (inout this) -> forward vbook = this;
    chain: (inout this, v: std::vector<int>) -> forward vbook = { names.push_back(v); return this; }
}
append: (inout b: sbook, s: std::string) = b.add(s);
append: (inout b: vbook, v: std::vector<int>) = b.add(v);
add_to: (b: *sbook, s: std::string) = b*.add(s);
add_to: (b: *vbook, v: std::vector<int>) = b*.add(v);
shandle: @struct type = { b: *sbook; add: (this, s: std::string) = b*.add(s); }
vhandle: @struct type = { b: *vbook; add: (this, v: std::vector<int>) = b*.add(v); }
sshelf: @struct type = { inner: sbook = (); }
sderived: type = { this: sbook = (); operator=: (out this) = { } operator=: (out this, that) = { } }
vderived: type = { this: vbook = (); operator=: (out this) = { } operator=: (out this, that) = { } }
vshelf: @struct type = { inner: vbook = (); }
bus: type = {
    handlers: std::vector<std::function<int()>> = ();
    operator=: (out this) = { }
    operator=: (out this, that) = { }
    add: (inout this, f: std::function<int()>) = { handlers.push_back(f); }
    on: (inout this, f: std::function<int()>) -> forward bus = { handlers.push_back(f); return this; }
    run: (this) -> int = { r := 0; for handlers do (f) { r += f(); } return r; }
}
subscribe: (inout b: bus, f: std::function<int()>) = b.add(f);
wbox: @struct <T> type = { w: std::weak_ptr<T>; }
stash: <T> (inout v: std::vector<T>, x: T) -> T = { v.push_back(x); return v.back(); }
keep: <T> (inout b: hbox<T>, x: T) -> forward T = { b.v = x; return b.v; }
note: <V, X> (inout v: std::vector<V>, x: X) -> V = { v.push_back(x); return v.back(); }
'''

PT = {'s': 'std::string', 'v': 'std::vector<int>'}
PI = {'s': '"' + S + '"', 'v': '(' + ', '.join(map(str, V)) + ')'}
PE = {'s': 'mk_s()', 'v': 'mk_v()'}     # a payload expression
VT = {'s': 'std::string_view', 'v': 'std::span<const int>'}
FW = {'s': 'first_word', 'v': 'first_three'}


class W:
    """An owner wrapper: its type, initializer and the payload's path in it."""
    def __init__(self, name, ty, init, part, move_only=False, payloads='sv'):
        self.name, self.ty, self.init, self.part, self.move_only, self.payloads = name, ty, init, part, move_only, payloads


WRAPPERS = [
    W('none', '{T}', '{I}', '{o}'),
    W('vector', 'std::vector<{T}>', '({E})', '{o}[0]'),
    W('vector_front', 'std::vector<{T}>', '({E})', '{o}.front()'),
    W('map', 'std::map<int, {T}>', 'mk_map({E})', '{o}.at(1)'),
    W('unique_ptr', 'std::unique_ptr<{T}>', 'std::make_unique<{T}>({E})', '{o}*', move_only=True),
    W('unique_new', 'std::unique_ptr<{T}>', 'unique.new<{T}>({E})', '{o}*', move_only=True),
    W('shared_ptr', 'std::shared_ptr<{T}>', 'shared.new<{T}>({E})', '{o}*'),
    W('optional', 'std::optional<{T}>', '{E}', '{o}*'),
    W('optional_value', 'std::optional<{T}>', '{E}', '{o}.value()'),
    W('variant', 'std::variant<int, {T}>', '{E}', 'std::get<1>({o})'),
    W('tuple', 'std::tuple<int, {T}>', '(0, {E})', 'std::get<1>({o})'),
    W('pair', 'std::pair<{T}, int>', '({E}, 0)', '{o}.first'),
    W('cpp2struct', '{R}', '({E}, 0)', '{o}.text'),
    W('cpp1struct', '{C}', '({E}, 0)', '{o}.text'),
    W('template_struct', 'trec<{T}>', '({E}, 0)', '{o}.text'),
]
RECS = {'s': ('srec', 'crec_s'), 'v': ('vrec', 'crec_v')}


class H:
    """A holder: declaration lines with `{P}` (the payload part), `{O}` (the whole
    owner) and `{h}`, the read with `{h}`, and the value read."""
    def __init__(self, name, payload, lines, read, value, default=True, assign=True, refers=True,
                 wrappers=None, gap=False, arith=False, transfers=None, wrap=None):
        self.name, self.payload, self.lines, self.read, self.value = name, payload, lines, read, value
        self.arith, self.transfers, self.wrap = arith, transfers, wrap
        self.default, self.assign, self.refers, self.wrappers, self.gap = default, assign, refers, wrappers, gap


HOLDERS = [
    H('sv_decl', 's', ['{h}: std::string_view = {P};'], 'digest({h})', D(S)),
    H('sv_ctor', 's', ['{h} := std::string_view({P});'], 'digest({h})', D(S)),
    H('sv_substr', 's', ['{h} := std::string_view({P}).substr(2);'], 'digest({h})', D(S[2:])),
    H('c_str', 's', ['{h} := {P}.c_str();'], 'digest({h})', D(S), arith=True),
    H('data', 's', ['{h} := {P}.data();'], 'digest({h})', D(S), arith=True),
    H('begin', 's', ['{h} := {P}.begin();'], 'val({h}*)', ord(S[0]), arith=True),
    H('begin_plus', 's', ['{h} := {P}.begin() + 5;'], 'val({h}*)', ord(S[5]), arith=True),
    H('next', 's', ['{h} := std::next({P}.begin(), 4);'], 'val({h}*)', ord(S[4]), arith=True),
    H('address', 's', ['{h} := {P}&;'], 'digest({h}*)', D(S)),
    H('element_address', 's', ['{h} := {P}[3]&;'], 'val({h}*)', ord(S[3])),
    H('ref', 's', ['{h} := std::ref({P});'], 'digest({h}.get())', D(S), default=False),
    H('cref', 's', ['{h} := std::cref({P});'], 'digest({h}.get())', D(S), default=False),
    H('cpp2_view_fn', 's', ['{h} := first_word({P});'], 'digest({h})', D(S[:10])),
    H('cpp2_deduced_view_fn', 's', ['{h} := first_word_d({P});'], 'digest({h})', D(S[:10])),
    H('cpp1_view_fn', 's', ['{h} := cpp1_view({P});'], 'digest({h})', D(S[:10])),
    H('cpp1_auto_view_fn', 's', ['{h} := cpp1_auto_view({P});'], 'digest({h})', D(S[:10]), gap=True),
    H('member_view', 's', ['{h} := {O}.view();'], 'digest({h})', D(S), wrappers={'cpp2struct', 'cpp1struct'}),
    H('lambda_ref', 's', ['{h} := :() -> int = digest({P}&$*);'], '{h}()', D(S), default=False, assign=False),
    H('lambda_copy', 's', ['{h} := :() -> int = digest({P}$);'], '{h}()', D(S), default=False, assign=False,
      refers=False),
    H('operator_view', 's', ['{h}c: cutter = ();', '{h} := {h}c / {P};'], 'digest({h})', D(S[:10])),
    H('subscript_view', 's', ['{h}c: cutter = ();', '{h} := {h}c[{P}];'], 'digest({h})', D(S[:10])),
    H('macro_view', 's', ['{h} := VIEW({P});'], 'digest({h})', D(S)),
    H('typed_value_view', 's', ['{h} := :std::string_view = {P};'], 'digest({h})', D(S)),
    H('named_return_view', 's', ['{h} := first_word_nr({P}).r;'], 'digest({h})', D(S[:10])),
    H('cpp1_static_view', 's', ['{h} := cutil::first({P});'], 'digest({h})', D(S[:10])),
    H('tie_view', 's', ['{h}: std::string_view = ();', '{h}n: int = 0;',
                        'std::tie({h}, {h}n) = std::pair(std::string_view({P}), 1);'], 'digest({h})', D(S)),
    H('next_clause_view', 's', ['{h}: std::string_view = ();', '{h}i := 0;',
                                'while {h}i < 1 next {h} = {P} { {h}i++; }'], 'digest({h})', D(S)),
    H('part_inout_view', 's', ['{h}: svbox = ();', 'set({h}.v, std::string_view({P}));'], 'digest({h}.v)', D(S)),
    H('part_out_view', 's', ['{h}: svbox = ();', 'put(out {h}.v, std::string_view({P}));'], 'digest({h}.v)', D(S)),
    H('iterator_write', 's', ['{h}: std::vector<std::string_view> = (1);', '{h}i := {h}.begin();', '{h}i* = {P};'],
      'digest({h}[0])', D(S)),
    H('algorithm_write', 's', ['{h}: std::vector<std::string_view> = ();',
                               '_ = std::ranges::copy(std::views::single(std::string_view({P})), '
                               'std::back_inserter({h}));'], 'digest({h}[0])', D(S)),
    H('cpp2_box', 's', ['{h}: svbox = ({P});'], 'digest({h}.v)', D(S)),
    H('cpp1_box', 's', ['{h}: cbox_s = ({P});'], 'digest({h}.v)', D(S)),
    H('vector_of_views', 's', ['{h}: std::vector<std::string_view> = ();', '{h}.push_back({P});'],
      'digest({h}[0])', D(S)),
    H('pair_of_view', 's', ['{h} := std::pair<std::string_view, int>({P}, 1);'], 'digest({h}.first)', D(S)),
    H('optional_view', 's', ['{h}: std::optional<std::string_view> = {P};'], 'digest({h}*)', D(S)),
    H('take_view', 's', ['{h} := {P} | std::views::take(5);'], 'digest_r({h})', D(S[:5]), default=False),
    H('drop_view', 's', ['{h} := std::views::drop({P}, 3);'], 'digest_r({h})', D(S[3:]), default=False),
    H('reverse_view', 's', ['{h} := {P} | std::views::reverse;'], 'digest_r({h})', D(S[::-1]), default=False),
    H('view_of_data', 's', ['{h} := std::string_view({P}.data(), 5);'], 'digest({h})', D(S[:5])),
    H('std_begin', 's', ['{h} := std::begin({P});'], 'val({h}*)', ord(S[0]), arith=True),
    H('std_data', 's', ['{h} := std::data({P});'], 'digest({h})', D(S), arith=True),
    H('ranges_begin', 's', ['{h} := std::ranges::begin({P});'], 'val({h}*)', ord(S[0]), arith=True),
    H('filter_view', 's', ['{h} := {P} | std::views::filter(:(c: char) -> bool = c != \'a\');'], 'digest_r({h})',
      D(S.replace('a', '')), default=False),
    H('transform_view', 's', ['{h} := std::views::transform({P}, :(c: char) -> char = c);'], 'digest_r({h})', D(S),
      default=False),
    H('pointer_box', 's', ['{h}: pbox<std::string> = ({P}&);'], 'digest({h}.p*)', D(S)),
    H('address_fn', 's', ['{h} := address_of({P});'], 'digest({h}*)', D(S)),
    H('member_pointer', 's', ['{h} := {O}.text_ptr();'], 'digest({h}*)', D(S), wrappers={'cpp2struct'}),
    H('owned_substr', 's', ['{h} := {P}.substr(3);'], 'digest({h})', D(S[3:]), refers=False),
    H('owned_copy', 's', ['{h}: std::string = {P};'], 'digest({h})', D(S), refers=False),
    H('regex_match', 's', ['{h}: std::smatch = ();', '_ = std::regex_search({P}, {h}, digits());'],
      'digest({h}[0].str())', D('0123456789')),
    H('span_decl', 'v', ['{h}: std::span<int> = {P};'], 'digest({h})', D(V)),
    H('span_ctor', 'v', ['{h} := std::span({P});'], 'digest({h})', D(V)),
    H('span_first', 'v', ['{h} := std::span({P}).first(3);'], 'digest({h})', D(V[:3])),
    H('span_subspan', 'v', ['{h} := std::span({P}).subspan(2);'], 'digest({h})', D(V[2:])),
    H('vdata', 'v', ['{h} := {P}.data();'], f'digest_n({{h}}, {len(V)})', D(V), arith=True),
    H('vbegin', 'v', ['{h} := {P}.begin();'], 'val({h}*)', V[0], arith=True),
    H('vbegin_plus', 'v', ['{h} := {P}.begin() + 2;'], 'val({h}*)', V[2], arith=True),
    H('vfind', 'v', ['{h} := std::find({P}.begin(), {P}.end(), 9);'], 'val({h}*)', 9, arith=True),
    H('vranges_find', 'v', ['{h} := std::ranges::find({P}, 9);'], 'val({h}*)', 9, arith=True),
    H('vaddress', 'v', ['{h} := {P}&;'], 'digest({h}*)', D(V)),
    H('velement_address', 'v', ['{h} := {P}[3]&;'], 'val({h}*)', V[3]),
    H('vref', 'v', ['{h} := std::ref({P});'], 'digest({h}.get())', D(V), default=False),
    H('cpp2_span_fn', 'v', ['{h} := first_three({P});'], 'digest({h})', D(V[:3])),
    H('cpp1_span_fn', 'v', ['{h} := cpp1_span({P});'], 'digest({h})', D(V[:3])),
    H('vmember_view', 'v', ['{h} := {O}.view();'], 'digest({h})', D(V), wrappers={'cpp2struct', 'cpp1struct'}),
    H('vlambda_ref', 'v', ['{h} := :() -> int = digest({P}&$*);'], '{h}()', D(V), default=False, assign=False),
    H('vlambda_copy', 'v', ['{h} := :() -> int = digest({P}$);'], '{h}()', D(V), default=False, assign=False,
      refers=False),
    H('cpp2_span_box', 'v', ['{h}: spbox = ({P});'], 'digest({h}.v)', D(V)),
    H('cpp1_span_box', 'v', ['{h}: cbox_v = ({P});'], 'digest({h}.v)', D(V)),
    H('vector_of_spans', 'v', ['{h}: std::vector<std::span<int>> = ();', '{h}.push_back({P});'],
      'digest({h}[0])', D(V)),
    H('vstd_data', 'v', ['{h} := std::data({P});'], f'digest_n({{h}}, {len(V)})', D(V), arith=True),
    H('vaddress_fn', 'v', ['{h} := address_of({P});'], 'digest({h}*)', D(V)),
    H('vmember_pointer', 'v', ['{h} := {O}.text_ptr();'], 'digest({h}*)', D(V), wrappers={'cpp2struct'}),
    H('vpointer_box', 'v', ['{h}: pbox<std::vector<int>> = ({P}&);'], 'digest({h}.p*)', D(V)),
    H('vinserter', 'v', ['{h} := std::back_inserter({P});'], 'cpp1_insert({h})', 7, default=False, assign=False),
    H('vowned_copy', 'v', ['{h}: std::vector<int> = {P};'], 'digest({h})', D(V), refers=False),
    H('vtake_view', 'v', ['{h} := {P} | std::views::take(5);'], 'digest_r({h})', D(V[:5]), default=False),
    H('vreverse_view', 'v', ['{h} := {P} | std::views::reverse;'], 'digest_r({h})', D(V[::-1]), default=False),
    # holders of the whole owner
    H('map_find', 'sv', ['{h} := {O}.find(1);'], 'digest({h}*.second)', None, wrappers={'map'}),
    H('map_begin', 'sv', ['{h} := {O}.begin();'], 'digest({h}*.second)', None, wrappers={'map'}),
    H('owner_address', 'sv', ['{h} := {O}&;'], 'digest({h}*)', None),
    H('owner_ref', 'sv', ['{h} := std::ref({O});'], 'digest({h}.get())', None, default=False),
    H('smart_get', 'sv', ['{h} := {O}.get();'], 'digest({h}*)', None,
      wrappers={'unique_ptr', 'unique_new', 'shared_ptr'}, arith=True),
    H('weak_observer', 'sv', ['{h} := std::weak_ptr({O});'], 'digest({h}.lock())', None, wrappers={'shared_ptr'},
      default=False, assign=False),
]

# Holders made by later forms; `{T}` is the payload type, `{VT}` its view type, `{FW}` a Cpp2 function
# returning a view of it and `{pp}` the payload letter. A holder with `wrap` declares lines in a block that
# encloses the sink and ends with the close lines; it is read after the block.
FWV = {'s': D(S[:10]), 'v': D(V[:3])}
THREAD = ['{h}r: int = 0;', '{h}go: std::promise<void> = ();', '{h}f := {h}go.get_future();']
WAIT = '{ {h}f&$*.wait(); {h}r&$* = digest({P}&$*); }'
HOLDERS_2 = [
    H('book_add', 'sv', ['{h}: {pp}book = ();', '{h}.add({P});'], 'digest({h}.names[0])', None),
    H('book_ufcs_inout', 'sv', ['{h}: {pp}book = ();', '{h}.append({P});'], 'digest({h}.names[0])', None),
    H('book_inout_fn', 'sv', ['{h}: {pp}book = ();', 'append({h}, {P});'], 'digest({h}.names[0])', None),
    H('book_ptr_receiver', 'sv', ['{h}: {pp}book = ();', '{h}p := {h}&;', '{h}p*.add({P});'],
      'digest({h}.names[0])', None),
    H('book_unique_receiver', 'sv', ['{h} := std::make_unique<{pp}book>();', '{h}*.add({P});'],
      'digest({h}*.names[0])', None, transfers={'none', 'swap', 'move_explicit'}),
    H('book_ptr_arg', 'sv', ['{h}: {pp}book = ();', 'add_to({h}&, {P});'], 'digest({h}.names[0])', None),
    H('book_ptr_local_arg', 'sv', ['{h}: {pp}book = ();', '{h}p := {h}&;', 'add_to({h}p, {P});'],
      'digest({h}.names[0])', None),
    H('book_ptr_copy_receiver', 'sv', ['{h}: {pp}book = ();', '{h}p := {h}&;', '{h}q := {h}p;', '{h}q*.add({P});'],
      'digest({h}.names[0])', None),
    H('book_shared_copy', 'sv', ['{h} := std::make_shared<{pp}book>();', '{h}c := {h};', '{h}c*.add({P});'],
      'digest({h}*.names[0])', None),
    H('book_derived', 'sv', ['{h}: {pp}derived = ();', '{h}.add({P});'], 'digest({h}.names[0])', None),
    H('book_handle', 'sv', ['{h}: {pp}book = ();', '{h}k: {pp}handle = ({h}&);', '{h}k.add({P});'],
      'digest({h}.names[0])', None),
    H('book_handle_member', 'sv', ['{h}: {pp}book = ();', '{h}k: {pp}handle = ({h}&);', '{h}k.b*.add({P});'],
      'digest({h}.names[0])', None),
    H('book_chain', 'sv', ['{h}: {pp}book = ();', '_ = {h}.mark().chain({P});'], 'digest({h}.names[0])', None),
    H('book_part', 'sv', ['{h}: {pp}shelf = ();', '{h}.inner.add({P});'], 'digest({h}.inner.names[0])', None),
    H('bus_add_ref', 'sv', ['{h}: bus = ();', '{h}.add(:() -> int = digest({P}&$*););'], '{h}.run()', None),
    H('bus_add_view', 'sv', ['{h}w: {VT} = {P};', '{h}: bus = ();', '{h}.add(:() -> int = digest({h}w$););'],
      '{h}.run()', None),
    H('bus_subscribe', 'sv', ['{h}: bus = ();', 'subscribe({h}, :() -> int = digest({P}&$*););'], '{h}.run()',
      None),
    H('bus_on_chain', 'sv', ['{h}: bus = ();', '_ = {h}.on(:() -> int = 0;).on(:() -> int = digest({P}&$*););'],
      '{h}.run()', None),
    H('bus_add_local_fn', 'sv', ['{h}g := :() -> int = digest({P}&$*);', '{h}: bus = ();', '{h}.add({h}g);'],
      '{h}.run()', None),
    H('bus_ptr_add', 'sv', ['{h}: bus = ();', '{h}p := {h}&;', '{h}p*.add(:() -> int = digest({P}&$*););'],
      '{h}.run()', None),
    H('closure_insert', 'sv', ['{h}: std::vector<{VT}> = ();', '{h}g := :(x: {T}) = {h}&$*.push_back(x);',
                               '{h}g({P});'], 'digest({h}[0])', None),
    H('closure_copy_insert', 'sv', ['{h}: std::vector<{VT}> = ();', '{h}g := :(x: {T}) = {h}&$*.push_back(x);',
                                    '{h}c := {h}g;', '{h}c({P});'], 'digest({h}[0])', None),
    H('closure_set', 'sv', ['{h}: {VT} = ();', '{h}g := :(x: {T}) = { {h}&$* = x; };', '{h}g({P});'],
      'digest({h})', None),
    H('invoke_view', 'sv', ['{h} := std::invoke({FW}, {P});'], 'digest({h})', FWV),
    H('invoke_r_view', 'sv', ['{h} := std::invoke_r<{VT}>({FW}, {P});'], 'digest({h})', FWV),
    H('apply_view', 'sv', ['{h} := std::apply({FW}, std::tie({P}));'], 'digest({h})', FWV),
    H('invoke_inout', 'sv', ['{h}: std::vector<{VT}> = ();', 'std::invoke(stash<{VT}>, {h}, {P});'],
      'digest({h}[0])', None),
    H('function_view', 'sv', ['{h}f: std::function<(s: {T}) -> {VT}> = {FW};', '{h} := {h}f({P});'],
      'digest({h})', FWV),
    H('fnptr_view', 'sv', ['{h}f: *(s: {T}) -> {VT} = {FW}&;', '{h} := {h}f({P});'], 'digest({h})', FWV),
    H('inout_return_view', 'sv', ['{h}v: std::vector<{VT}> = ();', '{h} := note({h}v, {P});'], 'digest({h})',
      None),
    H('inout_note_view', 'sv', ['{h}: std::vector<{VT}> = ();', '_ = note({h}, {P});'], 'digest({h}[0])', None),
    H('local_fn_view', 'sv', ['{h}f := :(s: {T}) -> {VT} = s;', '{h} := {h}f({P});'], 'digest({h})', None),
    H('jthread', 'sv', THREAD, '{h}r', None, transfers={'none'},
      wrap=(['{h}t: std::jthread = (:() = ' + WAIT + ');'], ['{h}go.set_value();'])),
    H('jthread_call', 'sv', THREAD, '{h}r', None, transfers={'none'},
      wrap=(['{h}t := std::jthread(:() = ' + WAIT + ');'], ['{h}go.set_value();'])),
    H('jthread_vector', 'sv', THREAD, '{h}r', None, transfers={'none'},
      wrap=(['{h}ts: std::vector<std::jthread> = ();', '_ = {h}ts.emplace_back(:() = ' + WAIT + ');'],
            ['{h}go.set_value();'])),
    H('async', 'sv', THREAD, '{h}r', None, transfers={'none'},
      wrap=(['{h}t := std::async(std::launch::async, :() = ' + WAIT + ');'], ['{h}go.set_value();'])),
    H('weak_typed', 'sv', ['{h}: std::weak_ptr<{T}> = {O};'], 'digest({h}.lock())', None, wrappers={'shared_ptr'}),
    H('weak_assign', 'sv', ['{h}: std::weak_ptr<{T}> = ();', '{h} = {O};'], 'digest({h}.lock())', None,
      wrappers={'shared_ptr'}),
    H('weak_member', 'sv', ['{h}: wbox<{T}> = ();', '{h}.w = {O};'], 'digest({h}.w.lock())', None,
      wrappers={'shared_ptr'}),
    H('weak_vector', 'sv', ['{h}: std::vector<std::weak_ptr<{T}>> = ();', '{h}.push_back({O});'],
      'digest({h}[0].lock())', None, wrappers={'shared_ptr'}),
]


class T:
    """A transfer of holder `h`: lines before the sink, the expression the read
    applies to, and optionally the use lines (`{r}` is a read of `{e}`) and a
    statement that encloses the sink and the use."""
    def __init__(self, name, lines, target, needs=(), use=None, wrap=None, experiment=None):
        self.name, self.lines, self.target, self.needs = name, lines, target, set(needs)
        self.use, self.wrap, self.experiment = use, wrap, experiment


TRANSFERS = [
    T('none', [], 'h'),
    T('copy', ['h2 := h;'], 'h2'),
    T('copy_typed', ['h2: decltype(h) = h;'], 'h2'),
    T('assign', ['h2: decltype(h) = ();', 'h2 = h;'], 'h2', needs={'default', 'assign'}),
    T('assign_deferred', ['h2: decltype(h);', 'h2 = h;'], 'h2'),
    T('swap', ['h2: decltype(h) = ();', 'std::swap(h2, h);', '_ = h;'], 'h2', needs={'default', 'assign'}),
    T('push_back', ['hs: std::vector<decltype(h)> = ();', 'hs.push_back(h);'], 'hs[0]'),
    T('emplace_back', ['hs: std::vector<decltype(h)> = ();', 'hs.emplace_back(h);'], 'hs.back()'),
    T('map_emplace', ['hm: std::map<int, decltype(h)> = ();', 'hm.emplace(1, h);'], 'hm.at(1)'),
    T('list_init', ['hs: std::vector<decltype(h)> = (h, h);'], 'hs[1]'),
    T('optional', ['oh: std::optional<decltype(h)> = h;'], 'oh*'),
    T('optional_assign', ['oh: std::optional<decltype(h)> = ();', 'oh = h;'], 'oh.value()', needs={'assign'}),
    T('pair', ['ph := std::pair(h, 1);'], 'ph.first'),
    T('tuple', ['th := std::tuple(0, h);'], 'std::get<1>(th)'),
    T('box', ['bx: hbox<decltype(h)> = (h);'], 'bx.v'),
    T('relay', ['h2 := relay(h);'], 'h2'),
    T('relay_named', ['h2 := relay_nr(h);'], 'h2'),
    T('out_param', ['h2: decltype(h);', 'put(out h2, h);'], 'h2'),
    T('inout_param', ['h2: decltype(h) = ();', 'set(h2, h);'], 'h2', needs={'default', 'assign'}),
    T('inspect', ['h2 := inspect yes() -> decltype(h) { is true = h; is _ = h; };'], 'h2'),
    T('variant_as', ['vh: std::variant<int, decltype(h)> = h;'], '(vh as decltype(h))'),
    T('exchange', ['h2: decltype(h) = ();', '_ = std::exchange(h2, h);'], 'h2', needs={'default', 'assign'}),
    T('compound', ['h2 := h;', 'h2 += 0;'], 'h2', needs={'arith'}),
    T('arith_copy', ['h2 := h + 0;'], 'h2', needs={'arith'}),
    T('member_assign', ['bx: hbox<decltype(h)> = ();', 'bx.v = h;'], 'bx.v', needs={'default', 'assign'}),
    T('element_assign', ['hs: std::vector<decltype(h)> = (1);', 'hs[0] = h;'], 'hs[0]', needs={'default', 'assign'}),
    T('statement_inout', ['h2: decltype(h) = ();', '(inout r := h2) { r = h; }'], 'h2', needs={'default', 'assign'}),
    T('loop', ['hs: std::vector<decltype(h)> = (h);'], 'e',
      use=['for hs do (e) {', '    std::cout << {r} << "\\n";', '}']),
    T('capture', ['f := :() -> int = {r$};'], None, use=['std::cout << f() << "\\n";']),
    T('capture_ref', ['f := :() -> int = {r&$*};'], None, use=['std::cout << f() << "\\n";']),
    T('statement_param', [], 'h2', wrap=('(copy h2 := h) {', '}')),
    T('statement_param_in', [], 'h2', wrap=('(h2 := h) {', '}')),
    T('destructure', ['(h2, _) := std::pair(h, 0);'], 'h2', experiment='destructuring'),
    T('try_operator', ['oh: std::optional<decltype(h)> = h;', 'h2 := oh?;'], 'h2', experiment='try-operator'),
]

# Transfers of later forms.
TRANSFERS_2 = [
    T('bus_capture', ['bx: bus = ();', 'bx.add(:() -> int = {r$};);'], None, use=['std::cout << bx.run() << "\\n";']),
    T('bus_capture_ref', ['bx: bus = ();', 'bx.add(:() -> int = {r&$*};);'], None,
      use=['std::cout << bx.run() << "\\n";']),
    T('bus_subscribe_capture', ['bx: bus = ();', 'subscribe(bx, :() -> int = {r$};);'], None,
      use=['std::cout << bx.run() << "\\n";']),
    T('bus_chain_capture', ['bx: bus = ();', '_ = bx.on(:() -> int = 0;).on(:() -> int = {r$};);'], None,
      use=['std::cout << bx.run() << "\\n";']),
    T('stash_return', ['hs: std::vector<decltype(h)> = ();', 'h2 := stash(hs, h);', '_ = hs;'], 'h2'),
    T('stash_back', ['hs: std::vector<decltype(h)> = ();', '_ = stash(hs, h);'], 'hs[0]'),
    T('keep_forward', ['bx: hbox<decltype(h)> = ();', 'h2 := keep(bx, h);', '_ = bx;'], 'h2', needs={'default', 'assign'}),
    T('keep_box', ['bx: hbox<decltype(h)> = ();', '_ = keep(bx, h);'], 'bx.v', needs={'default', 'assign'}),
    T('pointer_copy', ['pp := h&;', 'h2 := pp*;'], 'h2'),
    T('pointer', ['pp := h&;'], 'pp*'),
    T('unique_box', ['uh := std::make_unique<decltype(h)>(h);'], 'uh*'),
    T('shared_box', ['sh := std::make_shared<decltype(h)>(h);'], 'sh*'),
    T('move_explicit', ['h2 := (move h);'], 'h2'),
    T('capture_return', ['fh := :() -> decltype(h) = h$;', 'h2 := fh();'], 'h2'),
    T('closure_relay', ['rf := :(x: decltype(h)) -> decltype(h) = x;', 'h2 := rf(h);'], 'h2'),
    T('invoke_relay', ['h2 := std::invoke(relay<decltype(h)>, h);'], 'h2'),
]


class K:
    """A sink of `{X}` (of type `{XT}`) at its last mention: lines that print its digest."""
    def __init__(self, name, lines, consumes=True, binds_move=False, helper=None):
        self.name, self.lines, self.consumes, self.binds_move, self.helper = name, lines, consumes, binds_move, helper


SINKS = [
    K('copy_template', ['std::cout << take_copy({X}) << "\\n";']),
    K('copy_typed', ['std::cout << take_{n}({X}) << "\\n";'], helper='take_{n}: (copy x: {XT}) -> int = digest(x);'),
    K('move_typed', ['std::cout << take_{n}({X}) << "\\n";'], binds_move=True,
      helper='take_{n}: (move x: {XT}) -> int = { y := x; return digest(y); }'),
    K('forward', ['std::cout << take_fwd({X}) << "\\n";']),
    K('cpp1_by_value', ['std::cout << cpp1_take({X}) << "\\n";']),
    K('cpp1_forwarding', ['std::cout << cpp1_sink({X}) << "\\n";']),
    K('ufcs', ['std::cout << {X}.take_copy() << "\\n";']),
    K('push_back', ['bag: std::vector<{XT}> = ();', 'bag.push_back({X});', 'std::cout << digest(bag[0]) << "\\n";',
                    'bag.clear();']),
    K('emplace_back', ['bag: std::vector<{XT}> = ();', 'bag.emplace_back({X});',
                       'std::cout << digest(bag.back()) << "\\n";', 'bag.clear();']),
    K('assign', ['other: {XT} = ();', 'other = {X};', 'std::cout << digest(other) << "\\n";', 'other = {XT}();']),
    K('block_local', ['{', '    other := {X};', '    std::cout << digest(other) << "\\n";', '}']),
    K('construct', ['{', '    w: obox<{XT}> = ({X});', '    std::cout << digest(w.v) << "\\n";', '}']),
    K('loop_break', ['while true {', '    std::cout << take_copy({X}) << "\\n";', '    break;', '}']),
    K('for_break', ['for (0 ..< 3) do (i) {', '    if i == 1 {', '        std::cout << take_copy({X}) << "\\n";',
                    '        break;', '    }', '}']),
    K('branch', ['if yes() {', '    std::cout << take_copy({X}) << "\\n";', '} else {',
                 '    std::cout << "none\\n";', '}']),
    K('cpp1_seen_by_value', ['std::cout << cpp1_take_s({X}) << "\\n";']),
    K('inspect', ['r := inspect yes() -> int { is true = take_copy({X}); is _ = 0; };', 'std::cout << r << "\\n";']),
    K('function_expression', ['g := :(copy y: {XT}) -> int = digest(y);', 'std::cout << g({X}) << "\\n";']),
    K('capture', ['g := :() -> int = take_copy({X}$);', 'std::cout << g() << "\\n";']),
    K('map_emplace', ['bag: std::map<int, {XT}> = ();', 'bag.emplace(1, {X});', 'std::cout << digest(bag.at(1)) << "\\n";',
                      'bag.clear();']),
    K('optional', ['bag: std::optional<{XT}> = {X};', 'std::cout << digest(bag*) << "\\n";', 'bag.reset();']),
    K('return_value', ['std::cout << pass_{n}({X}) << "\\n";'],
      helper='pass_{n}: (copy x: {XT}) -> int = { y := x; return digest(y); }'),
]

ORIGINS = ['local', 'local_deduced', 'copy_param', 'move_param', 'template_param', 'forward_param', 'move_this']
PLACEMENTS = ['flat', 'if', 'loop_once', 'lambda', 'nested_sink']
# Placements of later forms, around the sink and the use: the sink in one iteration and the use in
# the next (where the sink is never a last use), the use then `break` after the sink in a loop, the
# use then `return`.
PLACEMENTS_2 = ['next_iteration', 'break_path', 'return_path']
TARGETS = ['whole', 'part']


def subst(text, **kw):
    for k, v in kw.items():
        text = text.replace('{' + k + '}', v)
    return text


CXX_HELP = 'C++ compiler (default: $CXX, else clang++ when installed, else g++)'


def default_cxx():
    """The compiler of the sanitized builds: $CXX, else clang++ when installed (it compiles them in
    about half the time of g++), else g++."""
    return os.environ.get('CXX') or ('clang++' if shutil.which('clang++') else 'g++')


def build_pch(cxx, flags, header):
    """Precompiles `header` with `cxx flags` to Clang's header.pch or GCC's header.gch, unless
    the key file beside it records the same compiler version, command and preprocessed header,
    which covers every header it includes; returns the flags that include the precompiled header.
    Clang instantiates the header's templates in the .pch, which each compile otherwise redoes, and
    records no modification times: the key checks the headers' content, and Clang would otherwise
    reject the .pch of a header rewritten unchanged."""
    version = subprocess.run([cxx, '--version'], capture_output=True, check=True).stdout
    clang = b'clang' in version
    pch = header + ('.pch' if clang else '.gch')
    clang_flags = ['-fpch-instantiate-templates', '-Xclang', '-fno-pch-timestamp'] if clang else []
    command = ['timeout', '300', cxx] + flags + clang_flags + ['-x', 'c++-header', header]
    preprocessed = subprocess.run(command + ['-E'], capture_output=True, check=True).stdout
    key = hashlib.sha256(version + '\n'.join(command).encode() + b'\n' + preprocessed).hexdigest()
    if not (os.path.exists(pch) and os.path.exists(pch + '.key') and open(pch + '.key').read() == key):
        if os.path.exists(pch + '.key'):
            os.remove(pch + '.key')
        subprocess.run(command + ['-o', pch + '.tmp'], check=True)
        os.replace(pch + '.tmp', pch)
        with open(pch + '.key', 'w') as f:
            f.write(key)
    return ['-include-pch', pch] if clang else ['-I', os.path.dirname(header), '-include', os.path.basename(header)]


class Case:
    pass


ALL_HOLDERS, ALL_TRANSFERS, ALL_PLACEMENTS = HOLDERS + HOLDERS_2, TRANSFERS + TRANSFERS_2, PLACEMENTS + PLACEMENTS_2
CLASSIC = False     # --classic: only the first forms, as cases were numbered before the later forms


def make_case(seed, index, experiments):
    """The case `index` of `seed`: a random choice from each dimension, redrawn
    until the choices fit together. Unless CLASSIC, a second stream makes most
    cases from every form instead, favouring the later ones, with chains of up to
    two transfers."""
    c = make_classic(seed, index, experiments)
    ext = random.Random(f'{seed}:{index}:2')
    if CLASSIC or ext.random() < 0.3:
        return c
    pick = lambda later, every, p: ext.choice(later if ext.random() < p else every)
    while True:
        c = Case()
        c.seed, c.index = seed, index
        c.payload = ext.choice('sv')
        c.wrapper = ext.choice(WRAPPERS)
        c.holder = pick(HOLDERS_2, ALL_HOLDERS, 0.5)
        c.transfer = pick(TRANSFERS_2, ALL_TRANSFERS, 0.4)
        n = ext.choice([0, 0, 1, 1, 2])
        c.chain = [ext.choice(ALL_TRANSFERS) for _ in range(n)]
        c.sink = ext.choice(SINKS)
        c.origin = ext.choice(ORIGINS)
        c.placement = pick(PLACEMENTS_2, ALL_PLACEMENTS, 0.3)
        c.target = ext.choice(TARGETS)
        c.experiments = experiments
        if fits(c, experiments):
            return c


def make_classic(seed, index, experiments):
    rng = random.Random(f'{seed}:{index}')
    while True:
        c = Case()
        c.seed, c.index = seed, index
        c.payload = rng.choice('sv')
        c.wrapper = rng.choice(WRAPPERS)
        c.holder = rng.choice(HOLDERS)
        c.transfer = rng.choice(TRANSFERS)
        c.chain = [rng.choice(TRANSFERS)] if rng.random() < 0.3 else []
        c.sink = rng.choice(SINKS)
        c.origin = rng.choice(ORIGINS)
        c.placement = rng.choice(PLACEMENTS)
        c.target = rng.choice(TARGETS)
        c.experiments = experiments
        if fits(c, experiments):
            return c


def fits(c, experiments):
    h, t, k, w = c.holder, c.transfer, c.sink, c.wrapper
    for first in c.chain:
        if first.use or first.wrap or first.name in ('none', 'try_operator') or not transfer_fits(h, first, experiments):
            return False
    if c.chain and t.name == 'none' or len(c.chain) == 2 and c.chain[0].name == c.chain[1].name:
        return False
    if not transfer_fits(h, t, experiments):
        return False
    if c.placement in PLACEMENTS_2 and (t.wrap or h.wrap):
        return False        # the sink and the use go in different statements
    if c.placement == 'return_path' and t.name == 'try_operator':
        return False
    if t.name == 'try_operator' and c.placement == 'lambda':
        return False
    if c.origin == 'move_this' and (c.placement in ('lambda', 'loop_once') or w.move_only and c.target == 'part'):
        return False
    if c.payload not in h.payload or c.payload not in w.payloads:
        return False
    if h.wrappers and w.name not in h.wrappers:
        return False
    if h.name in ('owner_address', 'owner_ref', 'smart_get', 'map_find', 'map_begin') and w.name == 'none' \
            and h.name != 'owner_address':
        return False
    if c.origin == 'local_deduced' and w.name not in ('none', 'unique_ptr', 'unique_new', 'shared_ptr', 'map'):
        return False
    if k.name == 'cpp1_seen_by_value' and not (c.payload == 's' and (c.target == 'part' or w.name == 'none')):
        return False
    if c.placement in ('lambda', 'loop_once') and not c.origin.startswith('local'):
        return False
    if k.name in ('function_expression', 'capture') and w.move_only and c.target == 'whole':
        return False        # a copy parameter or capture of a move-only type
    if k.name == 'ufcs' and c.target == 'part' and w.part.endswith('*'):
        return False        # `o*.take_copy()` is fine, but keep the receiver a name or member
    return True


def transfer_fits(h, t, experiments):
    if h.transfers is not None and t.name not in h.transfers:
        return False
    if 'default' in t.needs and not h.default or 'assign' in t.needs and not h.assign or \
            'arith' in t.needs and not h.arith:
        return False
    if t.experiment and t.experiment not in experiments and 'all' not in experiments:
        return False
    if t.name in ('copy_typed', 'out_param', 'assign_deferred', 'box', 'optional', 'variant_as',
                  'inspect', 'list_init', 'destructure', 'try_operator') and not h.default \
            and h.name.endswith('view'):
        return False        # a range adaptor over ref_view: keep the transfers that construct by copy
    if (h.name == 'filter_view' or 'lambda' in h.name) and t.name in ('statement_param_in', 'loop'):
        return False        # a filter_view is not iterable const, nor a mutable lambda callable
    return True


LOCAL_NAMES = ('h2', 'hs', 'hm', 'oh', 'ph', 'th', 'bx', 'vh', 'f', 'e', 'r', 'pp', 'uh', 'sh', 'fh', 'rf')


def renamed(line, source, suffix):
    """A transfer's line with its source `h` named `source` and its own locals suffixed."""
    line = re.sub(r'\bh\b', source, line)
    return re.sub(r'\b(' + '|'.join(LOCAL_NAMES) + r')\b', lambda m: m.group(1) + suffix, line)


def owner_type(c):
    rec, crec = RECS[c.payload]
    return subst(c.wrapper.ty, T=PT[c.payload], R=rec, C=crec)


def owner_init(c):
    return subst(c.wrapper.init, T=PT[c.payload], I=PI[c.payload], E=PE[c.payload])


def expected(c):
    d = D(S) if c.payload == 's' else D(V)
    value = c.holder.value if c.holder.value is not None else d
    if isinstance(value, dict):
        value = value[c.payload]
    return [str(d), str(value)]


def outcome_expected(c):
    """What a correct translator does with the case."""
    held = c.holder.refers and c.sink.consumes
    if c.holder.gap:
        return 'gap'        # a documented gap: a Cpp1 `auto` function
    if c.placement == 'next_iteration' and (c.sink.binds_move or c.target == 'whole' and c.wrapper.move_only):
        return 'inherent'   # a mention in a loop is not a last use, so nothing binds a `move` parameter
    if held and c.sink.binds_move:
        # move-argument-held names the owner passed whole or as a member path `o.m`; for
        # another part the Cpp1 compiler may reject the unmoved argument instead
        return 'diag' if c.target == 'whole' or re.fullmatch(r'\{o\}(\.\w+)+', c.wrapper.part) else 'held'
    if not c.holder.refers and ('owning-last-use' in c.experiments or
                                c.origin in ('template_param', 'forward_param', 'local_deduced')):
        # the experiment keeps an owner of a local of unknown type unmoved, and a member's
        # result of an object of unseen type (as a Cpp1 maker's) may refer into it
        return 'inherent'
    if held and c.target == 'whole' and c.wrapper.move_only or c.sink.binds_move and c.target == 'part':
        return 'inherent'   # also a part passed to a `move` parameter, which a last use does not move
    return 'ok'


def render(c):
    """The case's Cpp2 declarations (helpers, then the case function `case_N`)."""
    n = f'c{c.index}'
    ot, oinit = owner_type(c), owner_init(c)
    part = subst(c.wrapper.part, o='o')
    x, xt = ('o', ot) if c.target == 'whole' else (part, PT[c.payload])
    h, t, k = c.holder, c.transfer, c.sink
    sub = dict(P=part, O='o', h='h', T=PT[c.payload], VT=VT[c.payload], FW=FW[c.payload], pp=c.payload)
    body = [subst(line, **sub) for line in h.lines]
    source = 'h'
    for k_, first in enumerate(c.chain):
        body += [renamed(line, source, f'_{k_}') for line in first.lines]
        body.append(f'g{k_} := {renamed(first.target, source, f"_{k_}")};')
        source = f'g{k_}'
    body += [renamed(line.replace('{r$}', subst(h.read, h='h$')).replace('{r&$*}', subst(h.read, h='h&$*')),
                     source, '') for line in t.lines]
    sink = [subst(line, X=x, XT=xt, n=n) for line in k.lines]
    target = renamed(t.target, source, '') if t.target else None
    if t.use:
        use = [line.replace('{r}', subst(h.read, h=target or 'h')) for line in t.use]
    else:
        use = [f'std::cout << {subst(h.read, h=target)} << "\\n";']
    if c.placement == 'nested_sink':
        sink = ['{'] + ['    ' + s for s in sink] + ['}']
    if h.wrap:
        sink = ['{'] + ['    ' + subst(s, **sub) for s in h.wrap[0]] + ['    ' + s for s in sink] + \
               ['    ' + subst(s, **sub) for s in h.wrap[1]] + ['}']
    ind = lambda lines, n=1: ['    ' * n + s for s in lines]
    if c.placement == 'next_iteration':
        inner = ['for (0 ..< 2) do (iter) {', '    if iter == 0 {'] + ind(sink, 2) + ['    } else {'] + ind(use, 2) + \
                ['    }', '}']
    elif c.placement == 'break_path':
        inner = ['for (0 ..< 3) do (iter) {', '    if iter == 1 {'] + ind(sink + use, 2) + ['        break;', '    }', '}']
    elif c.placement == 'return_path':
        inner = ['if yes() {'] + ind(sink + use) + ['    return;', '}', 'std::cout << "unreached\\n";']
    else:
        inner = sink + use
    if t.wrap:
        inner = [renamed(t.wrap[0], source, '')] + ['    ' + s for s in inner] + [t.wrap[1]]
    body += inner
    decl = f'o: {ot} = {oinit};' if c.origin != 'local_deduced' else f'o := {deduced_init(c)};'
    helpers = []
    if k.helper:
        helpers.append(subst(k.helper, n=n, XT=xt))
    ret = '-> std::optional<int> ' if t.name == 'try_operator' else ''
    done = ['return 0;'] if t.name == 'try_operator' else []
    if c.origin.startswith('local'):
        if c.placement == 'if':
            body = ['if yes() {'] + ['    ' + s for s in [decl] + body] + ['}']
        elif c.placement == 'loop_once':
            body = ['for (0 ..< 1) do (iter) {'] + ['    ' + s for s in [decl] + body] + ['}']
        elif c.placement == 'lambda':
            body = [':() = {'] + ['    ' + s for s in [decl] + body] + ['}();']
        else:
            body = [decl] + body
        fn = [f'case_{n}: () {ret}= {{'] + ['    ' + s for s in body + done] + ['}']
    elif c.origin == 'move_this':
        if c.placement == 'if':
            body = ['if yes() {'] + ['    ' + s for s in body] + ['}']
        fn = [f'mt_{n}: type = {{', f'    public o: {ot};', f'    operator=: (out this, copy x: {ot}) = {{ o = x; }}',
              f'    run: (move this) {ret}= {{'] + ['        ' + s for s in body + done] + ['    }', '}',
              f'case_{n}: () = {{', f'    o0: {ot} = {oinit};', f'    t: mt_{n} = (o0);',
              '    _ = t.run();' if ret else '    t.run();', '}']
        ret = ''
    else:
        if c.placement == 'if':
            body = ['if yes() {'] + ['    ' + s for s in body] + ['}']
        params = {'copy_param': f'(copy o: {ot})', 'move_param': f'(move o: {ot})',
                  'template_param': '<T> (copy o: T)', 'forward_param': '(forward o: _)'}[c.origin]
        fn = [f'run_{n}: {params} {ret}= {{'] + ['    ' + s for s in body + done] + ['}',
              f'case_{n}: () = {{', f'    o0: {ot} = {oinit};', f'    _ = run_{n}(o0);' if ret else f'    run_{n}(o0);', '}']
    if ret and c.origin.startswith('local'):
        fn = [f'run_{n}: () {ret}= {{'] + fn[1:-1] + ['}', f'case_{n}: () = {{ _ = run_{n}(); }}']
    return '\n'.join(helpers + fn) + '\n'


def deduced_init(c):
    w = c.wrapper.name
    t, e = PT[c.payload], PE[c.payload]
    return {'none': e, 'unique_ptr': f'std::make_unique<{t}>({e})', 'unique_new': f'unique.new<{t}>({e})',
            'shared_ptr': f'shared.new<{t}>({e})', 'map': f'mk_map({e})'}[w]


def dims(c):
    return {'payload': c.payload, 'wrapper': c.wrapper.name, 'holder': c.holder.name, 'transfer': c.transfer.name,
            'sink': c.sink.name, 'origin': c.origin, 'placement': c.placement, 'target': c.target,
            'chain': '+'.join(t.name for t in c.chain)}


def program(cases):
    """One translation unit: the prelude, the cases and a main that runs the case its
    argument names, or every case."""
    text = [PRELUDE]
    for c in cases:
        text.append(f'// case {c.seed}:{c.index}')
        text.append(render(c))
    main = ['main: (args) = {', '    k := 0;', '    if args.ssize() > 1 { k = std::atoi(args[1].data()); }']
    for c in cases:
        main.append(f'    if k == 0 || k == {c.index + 1} {{ case_c{c.index}(); }}')
    main.append('}')
    return '\n'.join(text + main) + '\n'


def case_lines(text, cases):
    """The first line of each case in `text`, by index."""
    starts = {}
    for i, line in enumerate(text.split('\n'), 1):
        m = re.match(r'// case \d+:(\d+)$', line)
        if m:
            starts[int(m.group(1))] = i
    return starts


def owner_of_line(starts, line):
    best = None
    for index, start in starts.items():
        if start <= line and (best is None or start > starts[best]):
            best = index
    return best


class Runner:
    def __init__(self, args):
        self.args = args
        self.flags = args.flags.split()
        self.experiments = set()
        for f in self.flags:
            if f.startswith('-experiment='):
                self.experiments |= set(f.split('=', 1)[1].split(','))
        self.cxxflags = ['-std=c++23', '-O0', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
                         '-D_GLIBCXX_DEBUG', '-w']
        self.pch = os.path.join(args.out, 'pch', os.path.basename(args.cxx))
        self.include = []

    def prepare(self):
        """A precompiled runtime header, cpp2util.h with the helpers above."""
        os.makedirs(self.pch, exist_ok=True)
        header = os.path.join(self.pch, 'uaf_runtime.h')
        if not os.path.exists(header) or open(header).read() != RUNTIME:
            with open(header, 'w') as f:
                f.write(RUNTIME)
        self.include = build_pch(self.args.cxx, self.cxxflags + ['-I', self.args.runtime], header)

    def translate(self, text, work):
        with open(os.path.join(work, 'uaf.cpp2'), 'w') as f:
            f.write(text)
        try:
            t = subprocess.run(['timeout', '30', self.args.bin, '-translate-only', 'uaf.cpp2', '-o', 'uaf.cpp'] + self.flags,
                               capture_output=True, cwd=work)
        except OSError as e:
            return ('crash', str(e))
        msg = t.stdout.decode(errors='replace') + t.stderr.decode(errors='replace')
        if t.returncode >= 124 or t.returncode < 0:
            return ('crash', msg.strip()[-300:])
        if t.returncode != 0:
            return ('translate', msg)
        return None

    def compile(self, work):
        c = subprocess.run(['timeout', '300', self.args.cxx] + self.cxxflags + self.include + ['-I', self.args.runtime,
                           'uaf.cpp', '-o', 'uaf'], capture_output=True, cwd=work)
        return None if c.returncode == 0 else c.stderr.decode(errors='replace')

    def execute(self, work, k):
        env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='print_stacktrace=0')
        try:
            p = subprocess.run(['timeout', '10', './uaf', str(k)], capture_output=True, cwd=work, env=env)
        except OSError as e:
            return ('crash', str(e))
        err = p.stderr.decode(errors='replace')
        report = re.search(r'runtime error: .*|ERROR: AddressSanitizer: \S+|Error: attempt to .*', err)
        if report:
            return ('sanitizer', report.group(0)[:200])
        if p.returncode != 0:
            return ('crash', f'exit {p.returncode}: {err.strip()[-200:]}')
        return ('ran', p.stdout.decode(errors='replace'))

    def batch(self, seed, indices):
        """Run cases `indices` of `seed` in one program; return a result per case."""
        return self.run_cases([make_case(seed, i, self.experiments) for i in indices], f'work-{seed}-{indices[0]}')

    def run_cases(self, cases, name):
        """Run `cases` in one program in the work directory `name`; return a result per case."""
        work = os.path.join(self.args.out, name)
        os.makedirs(work, exist_ok=True)
        results = {}
        live = list(cases)
        # translate; on failure translate each case alone
        failed = self.translate(program(live), work)
        if failed:
            keep = []
            for c in live:
                f = self.translate(program([c]), work)
                if f:
                    results[c.index] = (f[0], first_diagnostic(f[1]))
                else:
                    keep.append(c)
            live = keep
            if live and self.translate(program(live), work):
                for c in live:   # cases that fail only together: keep them apart
                    results[c.index] = ('translate', 'only with other cases')
                live = []
        # compile; drop the cases the errors point into
        while live:
            text = program(live)
            if self.translate(text, work):
                break
            err = self.compile(work)
            if err is None:
                break
            starts = case_lines(text, live)
            blamed = {}
            for m in re.finditer(r'uaf\.cpp2:(\d+):\d+:\s+(?:error|required from here|note: in instantiation of .* requested here)', err):
                owner = owner_of_line(starts, int(m.group(1)))
                if owner is not None and owner not in blamed:
                    blamed[owner] = first_compile_error(err, int(m.group(1)))
            if not blamed:
                if len(live) == 1:
                    blamed[live[0].index] = first_compile_error(err, None)
                else:
                    half = len(live) // 2    # an error outside every case: split
                    for part in (live[:half], live[half:]):
                        results.update({i: r for i, (_, r) in
                                        self.run_cases(part, f'{name}-{part[0].index}').items()})
                    live = []
                    break
            for index, msg in blamed.items():
                results[index] = ('compile', msg)
            live = [c for c in live if c.index not in blamed]
        if live:
            whole = self.execute(work, 0)
            want = ''.join('\n'.join(expected(c)) + '\n' for c in live)
            if whole != ('ran', want):
                for c in live:
                    r = self.execute(work, c.index + 1)
                    if r[0] == 'ran':
                        got = r[1].split()
                        results[c.index] = ('ok', '') if got == expected(c) else ('wrong', ' '.join(got))
                    else:
                        results[c.index] = r
            for c in live:
                results.setdefault(c.index, ('ok', ''))
        if not self.args.keep:
            shutil.rmtree(work, ignore_errors=True)
        return {i: (cases_by_index(cases)[i], r) for i, r in results.items()}

    def reduce(self, c):
        """`c` with each dimension made as simple as it can be while it still fails."""
        for attribute, values in SIMPLEST:
            for value in values(c):
                trial = copy.copy(c)
                setattr(trial, attribute, value)
                if same_case(trial, c) or not fits(trial, self.experiments):
                    continue
                name = f'reduce-{c.seed}-{c.index}'
                _, result = self.run_cases([trial], name)[c.index]
                if classify(trial, result) == 'fail':
                    c = trial
                    break
        return c


def by_name(table, name):
    return next(item for item in table if item.name == name)


# The simplest value of each dimension, tried in this order when a failing case is reduced.
SIMPLEST = [
    ('chain', lambda c: [[]]),
    ('placement', lambda c: ['flat']),
    ('origin', lambda c: ['local']),
    ('sink', lambda c: [by_name(SINKS, 'copy_template')]),
    ('target', lambda c: ['whole', 'part']),
    ('wrapper', lambda c: [by_name(WRAPPERS, 'none')]),
    ('transfer', lambda c: [by_name(TRANSFERS, 'none'), by_name(TRANSFERS, 'copy')]),
    ('holder', lambda c: [by_name(HOLDERS, 'sv_decl' if c.payload == 's' else 'span_decl')]),
]


def same_case(a, b):
    return dims(a) == dims(b)


def signature(c):
    """The dimensions of a reduced case that are not the simplest."""
    simple = {'chain': '', 'placement': 'flat', 'origin': 'local', 'sink': 'copy_template', 'target': 'whole',
              'wrapper': 'none', 'transfer': 'none', 'holder': 'sv_decl' if c.payload == 's' else 'span_decl'}
    return ' '.join(f'{k}={v}' for k, v in dims(c).items() if k in simple and simple[k] != v)


def cases_by_index(cases):
    return {c.index: c for c in cases}


def first_diagnostic(msg):
    for line in msg.splitlines():
        if 'error' in line:
            return re.sub(r'^.*?uaf\.cpp2\(\d+,\d+\): ', '', line).strip()[:240]
    return msg.strip()[-240:]


def first_compile_error(err, line):
    lines = err.splitlines()
    # The runtime's static assertion of a held `move` argument, whatever errors precede it.
    for l in lines:
        if 'cpp2:move-argument-held' in l:
            return l[l.index('cpp2:move-argument-held'):][:240]
    for l in lines:
        if 'error:' in l:
            return re.sub(r'^\S+ error: ', '', l.split('uaf.cpp2', 1)[-1]).strip()[:240]
    return err.strip()[-240:]


def classify(c, result):
    """'pass' or a failure kind for a case's result."""
    kind, msg = result
    want = outcome_expected(c)
    if want == 'diag':
        if kind in ('translate', 'compile') and 'move-argument-held' in msg or "is passed 'move' while" in msg:
            return 'pass'
        return 'fail'
    if want == 'inherent':
        return 'pass' if kind in ('translate', 'compile', 'ok') else 'fail'
    if want == 'held':
        return 'pass' if kind in ('translate', 'compile') else 'fail'
    if want == 'gap':
        return 'pass'
    return 'pass' if kind == 'ok' else 'fail'


def bucket(c, result):
    kind, msg = result
    norm = re.sub(r"'[^']*'", "'_'", re.sub(r'\d+', 'N', msg))[:120]
    return f'{kind}: {norm}'


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--seeds', default=None, help='A:B, seeds A to B-1')
    p.add_argument('--seed', type=int, default=None)
    p.add_argument('--cases', type=int, default=40, help='cases per seed (one program)')
    p.add_argument('--jobs', type=int, default=4)
    p.add_argument('--out', default='/tmp/uaf-fuzz')
    p.add_argument('--bin', default=os.path.join(repo, 'build', 'cppfrontier'))
    p.add_argument('--runtime', default=os.path.join(repo, 'runtime'))
    p.add_argument('--cxx', default=default_cxx(), help=CXX_HELP)
    p.add_argument('--flags', default='')
    p.add_argument('--only', default=None, help='comma-separated cases seed:index, or a results.jsonl whose failures to rerun')
    p.add_argument('--print', action='store_true', help='print the program of each seed and exit')
    p.add_argument('--keep', action='store_true', help='keep the work directories')
    p.add_argument('--expect-clean', action='store_true', help='exit 1 on any failure (for ctest)')
    p.add_argument('--reduce', action='store_true', help='reduce each failure to its simplest dimensions')
    p.add_argument('--classic', action='store_true', help='only the first forms, numbered as before the later ones')
    a = p.parse_args()
    global CLASSIC
    CLASSIC = a.classic
    if a.seed is not None:
        seeds = [a.seed]
    else:
        lo, hi = map(int, (a.seeds or '1:2').split(':'))
        seeds = list(range(lo, hi))
    a.out = os.path.abspath(a.out)
    os.makedirs(a.out, exist_ok=True)
    r = Runner(a)
    tasks = [(s, list(range(a.cases))) for s in seeds]
    if a.only:
        chosen = collections.defaultdict(list)
        if os.path.exists(a.only):
            names = [rec['case'] for rec in map(json.loads, open(a.only)) if rec['verdict'] == 'fail']
        else:
            names = a.only.split(',')
        for name in names:
            s, i = map(int, name.split(':'))
            chosen[s].append(i)
        tasks = sorted(chosen.items())
    if a.print:
        for s, indices in tasks:
            print(program([make_case(s, i, r.experiments) for i in indices]))
        return 0
    r.prepare()
    counts = collections.Counter()
    buckets = collections.defaultdict(list)
    with open(os.path.join(a.out, 'results.jsonl'), 'w') as log, \
            concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for out in pool.map(lambda task: r.batch(*task), tasks):
            for i, (c, result) in sorted(out.items()):
                verdict = classify(c, result)
                counts[verdict] += 1
                counts['outcome ' + result[0]] += 1
                rec = {'case': f'{c.seed}:{c.index}', 'verdict': verdict, 'result': result[0], 'message': result[1],
                       'expected': outcome_expected(c), **dims(c)}
                log.write(json.dumps(rec) + '\n')
                log.flush()
                if verdict == 'fail':
                    key = bucket(c, result)
                    buckets[key].append(c)
                    if len(buckets[key]) <= 3:
                        d = os.path.join(a.out, 'fail', f'{c.seed}-{c.index}')
                        os.makedirs(d, exist_ok=True)
                        with open(os.path.join(d, 'uaf.cpp2'), 'w') as f:
                            f.write(f'// {json.dumps(dims(c))}\n// {result[0]}: {result[1]}\n' + program([c]))
    if a.reduce:
        failures = [c for cs in buckets.values() for c in cs]
        reduced = collections.defaultdict(list)
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            for c, small in zip(failures, pool.map(r.reduce, failures)):
                reduced[signature(small)].append((c, small))
        with open(os.path.join(a.out, 'reduced.txt'), 'w') as f:
            for sig, pairs in sorted(reduced.items(), key=lambda kv: -len(kv[1])):
                small = pairs[0][1]
                f.write(f'## {len(pairs)} {sig}\n// cases: {" ".join(f"{c.seed}:{c.index}" for c, _ in pairs)}\n')
                f.write(render(small) + '\n')
                print(f'{len(pairs):5}  reduced: {sig}  e.g. {pairs[0][0].seed}:{pairs[0][0].index}')
    print(f'{sum(v for k, v in counts.items() if not k.startswith("outcome"))} cases: ' +
          ', '.join(f'{k} {v}' for k, v in sorted(counts.items())))
    for key, cs in sorted(buckets.items(), key=lambda kv: -len(kv[1])):
        print(f'{len(cs):5}  {key}')
        print(f'       e.g. {cs[0].seed}:{cs[0].index} {json.dumps(dims(cs[0]))}')
    return 1 if a.expect_clean and buckets else 0


if __name__ == '__main__':
    sys.exit(main())
