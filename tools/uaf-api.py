#!/usr/bin/env python3
"""Use-after-free search by standard library API: for each entry of a catalog
of std APIs that return or store a non-owning reference, pointer, iterator or
view into an argument or into the object, build Cpp2 cases in which a local
`x` is used through the API to make a holder, `x` is then moved at its
apparent last use, and the holder is read after that.

A case is an entry, a shape and a move site. Shapes, where `h0 := MAKE;`
makes the holder from `x`:
  direct    the holder itself
  copy      a copy of it, `h := h0;`
  member    a member of a class template, `b: hold<decltype(h0)> = (h0);`
  struct    a member of a @struct whose member type is written (entries that
            give the holder's type)
  vector    an element of a container, `v.push_back(h0);`
  optional  the value of a `std::optional<decltype(h0)>`
  closure   a capture `h0$` of a function expression, read by its call
  exchange  the old value `std::exchange(h0, h1)` returns, `h1` a copy of `h0`
  returned  the result of a function `mk: (inout s: X) -> _ = MAKE;`
  typed     the same with the written return type of the holder
  assign    a local of the holder's type, its initialization deferred, `h = MAKE;`
Move sites: `sink(x);` for `sink: <T> (copy v: T)`, which destroys what it is
given, and `y := x;`.

Each entry's cases share one translation unit, translated with the current
binary (default, or with --flags), its last-use moves redirected by
tools/poison-last-use.sed to tools/uaf-mutate.py's runtime, compiled with
-fsanitize=address,undefined -D_GLIBCXX_DEBUG by --cxx (default $CXX, else
clang++ when installed, else g++) and run three times: copy
(every last-use move copies, the reference), moved as translated, and
poisoned. A case is `sanitizer` or `wrong` when a run reports an error or
prints differently from the reference, also when the reference fails because
a move-only `x` was moved at the site; `invalid` when the reference fails
otherwise; `reject` (translation error; `held` for move-only-held or
move-argument-held, which keep `x`), `cfail` (Cpp1 compilation error),
`crash`, `ok` (with `x` moved at the site or `kept`). An entry that owns its
data (`refers=False`, a control) whose `x` is kept at the site is `overpin`.

Results go to OUT/results.jsonl, failures to OUT/fail/<entry>-<case>/, and a
catalog of each entry's status to OUT/catalog.md (--catalog FILE also writes
it there).

usage: tools/uaf-api.py [--only NAME,...] [--flags FLAGS] [--jobs N]
                        [--out DIR] [--bin PATH] [--cxx CXX] [--runtime DIR] [--fast] [--smoke]
                        [--expect-clean] [--print NAME] [--catalog FILE] [--list]
    tools/uaf-api.py --jobs 6
    tools/uaf-api.py --flags=-experiment=owning-last-use --jobs 6
"""
import argparse, collections, concurrent.futures, importlib.util, json, os, re, shutil, subprocess, sys

repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('uaf_mutate', os.path.join(repo, 'tools', 'uaf-mutate.py'))
uaf_mutate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(uaf_mutate)

S = '"abcdefghijklmnopqrstuvwxyz-0123456789-uafapi-payload-on-the-heap"'
T = '"zyxwvutsrqponmlkjihgfedcba-9876543210-another-payload-on-the-heap"'


class Owner:
    def __init__(self, xt, init, prep=(), copyable=True):
        self.xt, self.init, self.prep, self.copyable = xt, init, list(prep), copyable


O = {
    'str': Owner('std::string', S),
    'vec': Owner('std::vector<int>', '(3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3)'),
    'svec': Owner('std::vector<std::string>', f'({S}, {T})'),
    'map': Owner('std::map<int, std::string>', '()', ['{x}[1] = ' + S + ';', '{x}[2] = ' + T + ';']),
    'umap': Owner('std::unordered_map<int, std::string>', '()', ['{x}[1] = ' + S + ';', '{x}[2] = ' + T + ';']),
    'set': Owner('std::set<std::string>', f'({S}, {T})'),
    'deq': Owner('std::deque<std::string>', f'({S}, {T})'),
    'list': Owner('std::list<std::string>', f'({S}, {T})'),
    'opt': Owner('std::optional<std::string>', S),
    'var': Owner('std::variant<std::string, int>', f'std::string({S})'),
    'any': Owner('std::any', f'std::string({S})'),
    'exp': Owner('std::expected<std::string, int>', f'std::string({S})'),
    'unexp': Owner('std::expected<int, std::string>', f'std::unexpected(std::string({S}))'),
    'up': Owner('std::unique_ptr<std::string>', f'std::make_unique<std::string>({S})', copyable=False),
    'sp': Owner('std::shared_ptr<std::string>', f'std::make_shared<std::string>({S})'),
    'tup': Owner('std::tuple<std::string, int>', f'({S}, 7)'),
    'pair': Owner('std::pair<std::string, int>', f'({S}, 7)'),
    'arr': Owner('std::array<std::string, 2>', f'({S}, {T})'),
    'rec': Owner('rec', f'({S}, 7)'),
    'path': Owner('std::filesystem::path', '"/aaaaaaaaaaaaaaaaaaaaaaa/bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb/cccccccccccccccccccccc.txt"'),
    'oss': Owner('std::ostringstream', '()', ['{x} << ' + S + ';'], copyable=False),
    'iss': Owner('std::istringstream', f'std::string({S})', copyable=False),
    'ss': Owner('std::stringstream', f'std::string({S})', copyable=False),
    'valarr': Owner('std::valarray<int>', '(3, 1, 4, 1, 5, 9, 2, 6)'),
    'bytes': Owner('std::vector<std::byte>', '(4096)'),
    'fn': Owner('std::function<int()>', '(:() -> int = 42)'),
    'mof': Owner('std::move_only_function<int()>', '(:() -> int = 42)', copyable=False),
    'rx': Owner('std::regex', '"[a-z]+"'),
    'fmap': Owner('std::flat_map<int, std::string>', '()', ['{x}[1] = ' + S + ';', '{x}[2] = ' + T + ';']),
}

# Top-level declarations each program has.
PRELUDE = r'''sink: <T> (copy v: T) = { }
hold: <T> type = {
    public m: T;
    operator=: (out this, v: T) = { m = v; }
}
rec: @struct type = {
    name: std::string;
    n: int;
}
sv8: (p: *const char) -> std::string = std::string(std::string_view(p).substr(0, 8));
put: (inout it: _, v: _) -> int = { it = v; return 1; }
alloc_from: (inout r: std::pmr::memory_resource) -> int = {
    v: std::pmr::vector<int> = (r&);
    v.push_back(7);
    v.push_back(8);
    return v[0] + v[1];
}
'''


class E:
    """A catalog entry: `make` makes the holder from `{x}` (after `setup`), `read`
    reads holder `{h}` as a printable expression; `ht` is the holder's Cpp2 type
    when it can be written; refers=False marks a control that owns its data."""

    def __init__(self, name, owner, make, read, ht=None, setup=(), refers=True, shapes=None, top='', note='', inout=True):
        self.name, self.owner, self.make, self.read, self.ht = name, O[owner], make, read, ht
        self.setup, self.refers, self.shapes, self.top, self.note = list(setup), refers, shapes, top, note
        self.group = name.split('.')[0]
        self.inout = inout


RX = ['re: std::regex = "[0-9]+";', 'm: std::smatch = ();', '_ = std::regex_search({x}, m, re);']
CATALOG = [
    # strings and views
    E('string.data', 'str', '{x}.data()', 'sv8({h})', ht='*char'),
    E('string.c_str', 'str', '{x}.c_str()', 'sv8({h})', ht='*const char'),
    E('string.sv', 'str', 'std::string_view({x})', '{h}.substr(0, 8)', ht='std::string_view'),
    E('string.sv_typed', 'str', ':std::string_view = {x}', '{h}.substr(0, 8)', ht='std::string_view'),
    E('string.sv_as', 'str', '{x} as std::string_view', '{h}.substr(0, 8)', ht='std::string_view'),
    E('string.sv_ptr_len', 'str', 'std::string_view({x}.data(), 9)', '{h}', ht='std::string_view'),
    E('string.sv_iters', 'str', 'std::string_view({x}.begin(), {x}.end())', '{h}.substr(0, 8)', ht='std::string_view'),
    E('string.sv_range', 'str', 'std::string_view(std::from_range, {x})', '{h}.substr(0, 8)', ht='std::string_view'),
    E('string.sv_substr', 'str', 'std::string_view({x}).substr(2, 9)', '{h}', ht='std::string_view'),
    E('string.sv_remove_prefix', 'str', 'std::string_view({x})', '{h}', setup=[], ht='std::string_view'),
    E('string.basic_sv', 'str', 'std::basic_string_view<char>({x})', '{h}.substr(0, 8)', ht='std::string_view'),
    E('string.begin', 'str', '{x}.begin()', '{h}*', ht='std::string::iterator'),
    E('string.cbegin', 'str', '{x}.cbegin()', '{h}*', ht='std::string::const_iterator'),
    E('string.rbegin', 'str', '{x}.rbegin()', '{h}*', ht='std::string::reverse_iterator'),
    E('string.std_begin', 'str', 'std::begin({x})', '{h}*'),
    E('string.std_data', 'str', 'std::data({x})', 'sv8({h})', ht='*char'),
    E('string.ranges_data', 'str', 'std::ranges::data({x})', 'sv8({h})', ht='*char'),
    E('string.ranges_begin', 'str', 'std::ranges::begin({x})', '{h}*'),
    E('string.ranges_cbegin', 'str', 'std::ranges::cbegin({x})', '{h}*'),
    E('string.find_iter', 'str', 'std::find({x}.begin(), {x}.end(), \'c\')', '{h}*'),
    E('string.ranges_find', 'str', 'std::ranges::find({x}, \'c\')', '{h}*'),
    E('string.front_addr', 'str', '{x}.front()&', '{h}*', ht='*char'),
    E('string.index_addr', 'str', '{x}[3]&', '{h}*', ht='*char'),
    E('string.at_addr', 'str', '{x}.at(3)&', '{h}*', ht='*char'),
    E('string.addressof', 'str', 'std::addressof({x})', '{h}*.substr(0, 8)', ht='*std::string'),
    E('string.address', 'str', '{x}&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('string.launder', 'str', 'std::launder({x}&)', '{h}*.substr(0, 8)', ht='*std::string'),
    E('string.bit_cast_ptr', 'str', 'std::bit_cast<*std::string>({x}&)', '{h}*.substr(0, 8)', ht='*std::string'),
    E('string.to_address', 'str', 'std::to_address({x}.begin())', 'sv8({h})', ht='*char'),
    E('string.span', 'str', 'std::span({x})', '{h}[3]', ht='std::span<char>'),
    E('string.sv_begin', 'str', 'std::string_view({x}).begin()', '{h}*'),
    E('string.move_iter', 'str', 'std::make_move_iterator({x}.begin())', '{h}*'),
    E('string.counted_iter', 'str', 'std::counted_iterator({x}.begin(), 5)', '{h}*'),
    E('string.reverse_iter', 'str', 'std::reverse_iterator({x}.end())', '{h}*'),
    E('string.make_reverse_iter', 'str', 'std::make_reverse_iterator({x}.end())', '{h}*'),
    E('string.next', 'str', 'std::next({x}.begin(), 2)', '{h}*'),
    E('string.ranges_next', 'str', 'std::ranges::next({x}.begin(), 2)', '{h}*'),
    E('string.back_inserter', 'str', 'std::back_inserter({x})', 'put({h}, \'!\')', ht='std::back_insert_iterator<std::string>'),
    E('string.substr', 'str', '{x}.substr(2, 9)', '{h}', refers=False),
    E('string.size', 'str', '{x}.size()', '{h}', refers=False),
    E('string.copy', 'str', 'std::string({x})', '{h}.substr(0, 8)', refers=False),
    E('string.ref_get', 'str', 'std::ref({x}).get()', '{h}.substr(0, 8)', refers=False),
    E('string.front', 'str', '{x}.front()', '{h}', refers=False),
    E('string.format', 'str', 'std::format("{}", {x})', '{h}.substr(0, 8)', refers=False),
    # span and mdspan
    E('span.vector', 'vec', 'std::span({x})', '{h}[2]', ht='std::span<int>'),
    E('span.ptr_len', 'vec', 'std::span<int>({x}.data(), 3)', '{h}[2]', ht='std::span<int>'),
    E('span.iter_len', 'vec', 'std::span<int>({x}.begin(), 3)', '{h}[2]', ht='std::span<int>'),
    E('span.subspan', 'vec', 'std::span({x}).subspan(1)', '{h}[2]', ht='std::span<int>'),
    E('span.const', 'vec', 'std::span<const int>({x})', '{h}[2]', ht='std::span<const int>'),
    E('span.as_bytes', 'vec', 'std::as_bytes(std::span({x}))', 'std::to_integer<int>({h}[8])'),
    E('span.mdspan', 'vec', 'std::mdspan({x}.data(), 2, 3)', '{h}[1, 2]'),
    E('span.vector_data', 'vec', '{x}.data()', 'std::span({h}, 3)[2]', ht='*int'),
    E('span.svec_span', 'svec', 'std::span({x})', '{h}[1].substr(0, 8)', ht='std::span<std::string>'),
    # reference wrappers, bind, tuples, apply, invoke
    E('ref.ref', 'str', 'std::ref({x})', '{h}.get().substr(0, 8)', ht='std::reference_wrapper<std::string>'),
    E('ref.cref', 'str', 'std::cref({x})', '{h}.get().substr(0, 8)', ht='std::reference_wrapper<const std::string>'),
    E('ref.ctor', 'str', 'std::reference_wrapper<std::string>({x})', '{h}.get().substr(0, 8)', ht='std::reference_wrapper<std::string>'),
    E('ref.ctad', 'str', 'std::reference_wrapper({x})', '{h}.get().substr(0, 8)', ht='std::reference_wrapper<std::string>'),
    E('ref.typed', 'str', ':std::reference_wrapper<std::string> = {x}', '{h}.get().substr(0, 8)', ht='std::reference_wrapper<std::string>'),
    E('ref.optional_ref', 'str', 'std::optional(std::ref({x}))', '{h}*.get().substr(0, 8)'),
    E('ref.ref_of_ref', 'str', 'std::ref(std::ref({x}))', '{h}.get().substr(0, 8)'),
    E('ref.vector_of_ref', 'str', 'std::vector<std::reference_wrapper<std::string>>(1, std::ref({x}))', '{h}[0].get().substr(0, 8)'),
    E('ref.array_of_ref', 'str', 'std::array<std::reference_wrapper<std::string>, 1>(std::ref({x}))', '{h}[0].get().substr(0, 8)'),
    E('bind.bind_front_ref', 'str', 'std::bind_front(:(s: std::string) -> _ = s.substr(0, 8), std::ref({x}))', '{h}()'),
    E('bind.bind_front_cref', 'str', 'std::bind_front(:(s: std::string) -> _ = s.substr(0, 8), std::cref({x}))', '{h}()'),
    E('bind.bind_back_ref', 'str', 'std::bind_back(:(s: std::string) -> _ = s.substr(0, 8), std::ref({x}))', '{h}()'),
    E('bind.bind_ref', 'str', 'std::bind(:(s: std::string) -> _ = s.substr(0, 8), std::ref({x}))', '{h}()'),
    E('bind.bind_front_ptr', 'str', 'std::bind_front(:(p: *std::string) -> _ = p*.substr(0, 8), {x}&)', '{h}()'),
    E('bind.bind_front_sv', 'str', 'std::bind_front(:(s: std::string_view) -> _ = s.substr(0, 8), std::string_view({x}))', '{h}()'),
    E('bind.bind_front_copy', 'str', 'std::bind_front(:(s: std::string) -> _ = s.substr(0, 8), {x})', '{h}()', refers=False),
    E('bind.not_fn_capture', 'str', 'std::not_fn(:() -> bool = {x}&$*.empty())', '{h}()'),
    E('bind.mem_fn_obj', 'str', 'std::bind_front(std::mem_fn(std::string::size), std::ref({x}))', '{h}()',
      note='std::string::size is overloaded in C++23? (not expressible when it does not compile)'),
    E('tuple.tie', 'str', 'std::tie({x})', 'std::get<0>({h}).substr(0, 8)'),
    E('tuple.forward_as_tuple', 'str', 'std::forward_as_tuple({x})', 'std::get<0>({h}).substr(0, 8)'),
    E('tuple.make_tuple_ref', 'str', 'std::make_tuple(std::ref({x}))', 'std::get<0>({h}).substr(0, 8)'),
    E('tuple.make_pair_ref', 'str', 'std::make_pair(std::ref({x}), 1)', '{h}.first.substr(0, 8)'),
    E('tuple.tuple_cat_tie', 'str', 'std::tuple_cat(std::tie({x}))', 'std::get<0>({h}).substr(0, 8)'),
    E('tuple.pair_sv', 'str', 'std::pair(std::string_view({x}), 1)', '{h}.first.substr(0, 8)'),
    E('tuple.tuple_ptr', 'str', 'std::tuple({x}&, 1)', 'std::get<0>({h})*.substr(0, 8)'),
    E('tuple.make_tuple', 'str', 'std::make_tuple({x})', 'std::get<0>({h}).substr(0, 8)', refers=False),
    E('apply.tie_sv', 'str', 'std::apply(:(s: std::string) -> std::string_view = s, std::tie({x}))', '{h}.substr(0, 8)', ht='std::string_view'),
    E('apply.tie_ptr', 'str', 'std::apply(:(s: std::string) -> *const std::string = s&, std::tie({x}))', '{h}*.substr(0, 8)'),
    E('apply.fwd_sv', 'str', 'std::apply(:(s: std::string) -> std::string_view = s, std::forward_as_tuple({x}))', '{h}.substr(0, 8)'),
    E('invoke.sv', 'str', 'std::invoke(:(s: std::string) -> std::string_view = s, {x})', '{h}.substr(0, 8)', ht='std::string_view'),
    E('invoke.r_sv', 'str', 'std::invoke_r<std::string_view>(:(s: std::string) -> std::string_view = s, {x})', '{h}.substr(0, 8)', ht='std::string_view'),
    E('invoke.deduced_view', 'str', 'std::invoke(:(s: std::string) -> _ = std::string_view(s), {x})', '{h}.substr(0, 8)'),
    E('invoke.mem_data', 'str', 'std::invoke(std::mem_fn(:(s: std::string) -> _ = s.data()), {x})', 'sv8({h})',
      note='a callable wrapper of a function expression'),
    # function wrappers
    E('function.capture_addr', 'str', 'std::function<std::string()>(:() -> std::string = {x}&$*.substr(0, 8))', '{h}()'),
    E('function.typed', 'str', ':std::function<std::string()> = :() -> std::string = {x}&$*.substr(0, 8)', '{h}()',
      ht='std::function<std::string()>'),
    E('function.capture_view', 'str', 'std::function<std::string()>(:() -> std::string = std::string(w$.substr(0, 8)))', '{h}()',
      setup=['w := std::string_view({x});']),
    E('function.bind_ref', 'str', 'std::function<std::string()>(std::bind_front(:(s: std::string) -> _ = s.substr(0, 8), std::ref({x})))', '{h}()'),
    E('function.ref_lambda', 'str', 'std::function<std::string()>(std::ref(f))', '{h}()',
      setup=['f := :() -> std::string = {x}&$*.substr(0, 8);']),
    E('function.move_only', 'str', 'std::move_only_function<std::string()>(:() -> std::string = {x}&$*.substr(0, 8))', '{h}()'),
    E('function.sv_param', 'str', 'std::function<std::string_view(std::string const&)>(:(s: std::string) -> std::string_view = s)',
      '{h}(z).substr(0, 8)', setup=[], note='z: the holder is made from x by a call; see function.call_result'),
    E('function.call_result', 'str', 'f({x})', '{h}.substr(0, 8)',
      setup=['f: std::function<std::string_view(std::string const&)> = :(s: std::string) -> std::string_view = s;'],
      note='not expressible: Cpp2 rejects the Cpp1 function type with a reference parameter; see function.fnptr_result'),
    E('function.fnptr_result', 'str', 'f({x})', '{h}.substr(0, 8)',
      setup=['f: *(s: std::string) -> std::string_view = :(s: std::string) -> std::string_view = s;']),
    E('function.copy_capture', 'str', 'std::function<std::string()>(:() -> std::string = {x}$.substr(0, 8))', '{h}()', refers=False),
    # initializer lists and containers of views
    E('ilist.vector_sv', 'str', 'std::vector<std::string_view>(1, {x})', '{h}[0].substr(0, 8)'),
    E('ilist.initializer_list', 'str', 'std::initializer_list<std::string_view>(...)', '{h}.begin()*',
      note='not expressible: Cpp2 has no braced initializer_list expression'),
    # regex
    E('regex.smatch', 'str', 'm', '{h}[0].str()', setup=RX, ht='std::smatch'),
    E('regex.sub_match', 'str', 'm[0]', '{h}.str()', setup=RX, ht='std::ssub_match'),
    E('regex.prefix', 'str', 'm.prefix()', '{h}.str()', setup=RX),
    E('regex.suffix', 'str', 'm.suffix()', '{h}.str()', setup=RX),
    E('regex.match_first', 'str', 'm[0].first', '{h}*', setup=RX),
    E('regex.match', 'str', 'm', '{h}[0].str()', setup=['re: std::regex = "[a-z0-9-]+";', 'm: std::smatch = ();',
                                                        '_ = std::regex_match({x}, m, re);'], ht='std::smatch'),
    E('regex.search_iters', 'str', 'm', '{h}[0].str()', setup=['re: std::regex = "[0-9]+";', 'm: std::smatch = ();',
                                                               '_ = std::regex_search({x}.cbegin(), {x}.cend(), m, re);']),
    E('regex.iterator', 'str', 'std::sregex_iterator({x}.begin(), {x}.end(), re)', '{h}*[0].str()', setup=['re: std::regex = "[0-9]+";'],
      ht='std::sregex_iterator'),
    E('regex.token_iterator', 'str', 'std::sregex_token_iterator({x}.begin(), {x}.end(), re)', '{h}*.str()',
      setup=['re: std::regex = "[0-9]+";'], ht='std::sregex_token_iterator'),
    E('regex.cmatch', 'str', 'm', '{h}[0].str()', setup=['re: std::regex = "[0-9]+";', 'm: std::cmatch = ();',
                                                         '_ = std::regex_search({x}.c_str(), m, re);']),
    E('regex.of_regex', 'rx', 'std::sregex_iterator(s.begin(), s.end(), {x})', '{h}*[0].str()', setup=['s: std::string = ' + S + ';'],
      note='a regex_iterator keeps a pointer to the regex'),
    E('regex.replace', 'str', 'std::regex_replace({x}, re, "#")', '{h}.substr(0, 8)', setup=['re: std::regex = "[0-9]+";'], refers=False),
    # streams
    E('stream.oss_view', 'oss', '{x}.view()', '{h}.substr(0, 8)', ht='std::string_view'),
    E('stream.ss_view', 'ss', '{x}.view()', '{h}.substr(0, 8)', ht='std::string_view'),
    E('stream.oss_str', 'oss', '{x}.str()', '{h}.substr(0, 8)', refers=False),
    E('stream.rdbuf', 'iss', '{x}.rdbuf()', '{h}*.sgetc()'),
    E('stream.istream_iterator', 'iss', 'std::istream_iterator<char>({x})', '{h}*', ht='std::istream_iterator<char>'),
    E('stream.istreambuf_iterator', 'iss', 'std::istreambuf_iterator<char>({x})', '{h}*', ht='std::istreambuf_iterator<char>'),
    E('stream.ostream_iterator', 'oss', 'std::ostream_iterator<int>({x}, ",")', 'put({h}, 5)', ht='std::ostream_iterator<int>'),
    E('stream.ostreambuf_iterator', 'oss', 'std::ostreambuf_iterator<char>({x})', 'put({h}, \'z\')', ht='std::ostreambuf_iterator<char>'),
    E('stream.views_istream', 'iss', 'std::views::istream<char>({x})', '{h}.begin()*'),
    E('stream.ispanstream', 'str', 'std::ispanstream(std::span<const char>({x}.data(), {x}.size()))', '{h}.view().substr(0, 8)'),
    E('stream.spanbuf_of_sv', 'str', 'std::spanstream(std::span<char>({x}))', '{h}.span().size()'),
    E('stream.istringstream', 'str', 'std::istringstream({x})', '{h}.str().substr(0, 8)', refers=False),
    # filesystem
    E('path.c_str', 'path', '{x}.c_str()', 'sv8({h})', ht='*const char'),
    E('path.native_data', 'path', '{x}.native().data()', 'sv8({h})', ht='*const char'),
    E('path.native_sv', 'path', 'std::string_view({x}.native())', '{h}.substr(0, 8)', ht='std::string_view'),
    E('path.native_addr', 'path', '{x}.native()&', '{h}*.substr(0, 8)'),
    E('path.begin', 'path', '{x}.begin()', '{h}*.string()', ht='std::filesystem::path::iterator'),
    E('path.std_begin', 'path', 'std::begin({x})', '{h}*.string()'),
    E('path.filename', 'path', '{x}.filename()', '{h}.string()', refers=False),
    E('path.native', 'path', '{x}.native()', '{h}.substr(0, 8)', refers=False),
    # ranges views and adaptors
    E('views.all', 'vec', 'std::views::all({x})', '{h}[2]'),
    E('views.ref_view', 'vec', 'std::ranges::ref_view({x})', '{h}[2]'),
    E('views.filter', 'vec', '{x} | std::views::filter(:(e: int) -> bool = e > 2)', '{h}.begin()*'),
    E('views.transform', 'vec', 'std::views::transform({x}, :(e: int) -> int = e * 2)', '{h}[2]'),
    E('views.take', 'vec', 'std::views::take({x}, 3)', '{h}[2]'),
    E('views.drop', 'vec', '{x} | std::views::drop(2)', '{h}[0]'),
    E('views.split', 'str', '{x} | std::views::split(\'-\')', 'std::string_view({h}.begin()*)'),
    E('views.lazy_split', 'str', 'std::views::lazy_split({x}, \'-\')', 'std::ranges::distance({h})'),
    E('views.join', 'svec', 'std::views::join({x})', '{h}.begin()*'),
    E('views.join_with', 'svec', 'std::views::join_with({x}, \'+\')', '{h}.begin()*'),
    E('views.zip', 'vec', 'std::views::zip({x}, {x})', 'std::get<0>({h}[2])'),
    E('views.zip_transform', 'vec', 'std::views::zip_transform(:(a: int, b: int) -> int = a + b, {x}, {x})', '{h}[2]'),
    E('views.chunk', 'vec', 'std::views::chunk({x}, 3)', '{h}[1][0]'),
    E('views.chunk_by', 'vec', 'std::views::chunk_by({x}, :(a: int, b: int) -> bool = a < b)', '{h}.begin()*[0]'),
    E('views.slide', 'vec', 'std::views::slide({x}, 2)', '{h}[1][1]'),
    E('views.adjacent', 'vec', 'std::views::adjacent<2>({x})', 'std::get<1>({h}[1])'),
    E('views.pairwise', 'vec', 'std::views::pairwise({x})', 'std::get<1>({h}[1])'),
    E('views.stride', 'vec', 'std::views::stride({x}, 2)', '{h}[1]'),
    E('views.enumerate', 'vec', 'std::views::enumerate({x})', 'std::get<1>({h}[2])'),
    E('views.as_const', 'vec', 'std::views::as_const({x})', '{h}[2]'),
    E('views.as_rvalue', 'svec', 'std::views::as_rvalue({x})', 'std::string_view({h}.begin().base()*).substr(0, 8)'),
    E('views.keys', 'map', 'std::views::keys({x})', '{h}.begin()*'),
    E('views.values', 'map', 'std::views::values({x})', '{h}.begin()*.substr(0, 8)'),
    E('views.elements', 'map', 'std::views::elements<1>({x})', '{h}.begin()*.substr(0, 8)'),
    E('views.reverse', 'vec', 'std::views::reverse({x})', '{h}[0]'),
    E('views.common', 'vec', 'std::views::common({x})', '{h}[2]'),
    E('views.counted', 'vec', 'std::views::counted({x}.begin(), 3)', '{h}[2]'),
    E('views.cartesian', 'vec', 'std::views::cartesian_product({x}, {x})', 'std::get<1>({h}[1])'),
    E('views.subrange', 'vec', 'std::ranges::subrange({x}.begin(), {x}.end())', '{h}[2]'),
    E('views.subrange_range', 'vec', 'std::ranges::subrange({x})', '{h}[2]'),
    E('views.take_while', 'vec', 'std::views::take_while({x}, :(e: int) -> bool = e < 100)', '{h}.begin()*'),
    E('views.drop_while', 'vec', 'std::views::drop_while({x}, :(e: int) -> bool = e < 4)', '{h}.begin()*'),
    E('views.pipeline2', 'vec', '{x} | std::views::drop(1) | std::views::take(4)', '{h}[2]'),
    E('views.to_vector', 'vec', 'std::ranges::to<std::vector<int>>({x})', '{h}[2]', refers=False),
    E('views.repeat', 'str', 'std::views::repeat({x}, 2)', '{h}[1].substr(0, 8)', refers=False),
    E('views.single', 'str', 'std::views::single({x})', '{h}[0].substr(0, 8)', refers=False),
    E('views.owning_view', 'vec', 'std::ranges::owning_view(std::vector<int>({x}))', '{h}[2]', refers=False),
    # ranges and std algorithms returning iterators or subranges
    E('algo.ranges_find', 'vec', 'std::ranges::find({x}, 9)', '{h}*'),
    E('algo.ranges_find_if', 'vec', 'std::ranges::find_if({x}, :(e: int) -> bool = e > 4)', '{h}*'),
    E('algo.ranges_min_element', 'vec', 'std::ranges::min_element({x})', '{h}*'),
    E('algo.ranges_max_element', 'vec', 'std::ranges::max_element({x})', '{h}*'),
    E('algo.ranges_minmax_element', 'vec', 'std::ranges::minmax_element({x})', '{h}.max*'),
    E('algo.ranges_equal_range', 'vec', 'std::ranges::equal_range({x}, 4)', '{h}.begin()*', setup=['std::ranges::sort({x});']),
    E('algo.ranges_lower_bound', 'vec', 'std::ranges::lower_bound({x}, 4)', '{h}*', setup=['std::ranges::sort({x});']),
    E('algo.ranges_search', 'vec', 'std::ranges::search({x}, std::array<int, 2>(5, 9))', '{h}.begin()*'),
    E('algo.ranges_find_last', 'vec', 'std::ranges::find_last({x}, 9)', '{h}.begin()*'),
    E('algo.ranges_adjacent_find', 'vec', 'std::ranges::adjacent_find({x}, :(a: int, b: int) -> bool = a > b)', '{h}*'),
    E('algo.ranges_partition_point', 'vec', 'std::ranges::partition_point({x}, :(e: int) -> bool = e < 4)', '{h}*', setup=['std::ranges::sort({x});']),
    E('algo.ranges_mismatch', 'vec', 'std::ranges::mismatch({x}, other)', '{h}.in1*', setup=['other: std::vector<int> = (3, 1, 4, 0);']),
    E('algo.ranges_remove', 'vec', 'std::ranges::remove({x}, 1)', '{h}.size()'),
    E('algo.ranges_unique', 'vec', 'std::ranges::unique({x})', 'std::prev({h}.begin())*'),
    E('algo.ranges_rotate', 'vec', 'std::ranges::rotate({x}, {x}.begin() + 2)', '{h}.begin()*'),
    E('algo.ranges_copy_out', 'vec', 'std::ranges::copy(other, {x}.begin())', '{h}.out*', setup=['other: std::vector<int> = (7, 8);']),
    E('algo.find', 'vec', 'std::find({x}.begin(), {x}.end(), 9)', '{h}*'),
    E('algo.find_if', 'vec', 'std::find_if({x}.begin(), {x}.end(), :(e: int) -> bool = e > 4)', '{h}*'),
    E('algo.lower_bound', 'vec', 'std::lower_bound({x}.begin(), {x}.end(), 4)', '{h}*', setup=['std::ranges::sort({x});']),
    E('algo.equal_range', 'vec', 'std::equal_range({x}.begin(), {x}.end(), 4)', '{h}.first*', setup=['std::ranges::sort({x});']),
    E('algo.max_element', 'vec', 'std::max_element({x}.begin(), {x}.end())', '{h}*'),
    E('algo.minmax_element', 'vec', 'std::minmax_element({x}.begin(), {x}.end())', '{h}.second*'),
    E('algo.search', 'vec', 'std::search({x}.begin(), {x}.end(), pat.begin(), pat.end())', '{h}*', setup=['pat: std::vector<int> = (5, 9);']),
    E('algo.partition_point', 'vec', 'std::partition_point({x}.begin(), {x}.end(), :(e: int) -> bool = e < 4)', '{h}*', setup=['std::ranges::sort({x});']),
    E('algo.mismatch', 'vec', 'std::mismatch({x}.begin(), {x}.end(), other.begin())', '{h}.first*',
      setup=['other: std::vector<int> = (3, 1, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);']),
    E('algo.copy_out', 'vec', 'std::copy(other.begin(), other.end(), {x}.begin())', '{h}*', setup=['other: std::vector<int> = (7, 8);']),
    E('algo.prev_end', 'vec', 'std::prev({x}.end())', '{h}*'),
    E('algo.ranges_count', 'vec', 'std::ranges::count({x}, 9)', '{h}', refers=False),
    E('algo.ranges_max', 'svec', 'std::ranges::max({x})', '{h}.substr(0, 8)', refers=False),
    E('algo.ranges_min_ref', 'svec', 'std::min({x}[0], {x}[1])', '{h}.substr(0, 8)', refers=False),
    E('algo.accumulate', 'vec', 'std::accumulate({x}.begin(), {x}.end(), 0)', '{h}', refers=False),
    # container members returning references or iterators
    E('cont.vec_begin', 'vec', '{x}.begin()', '{h}*', ht='std::vector<int>::iterator'),
    E('cont.vec_front_addr', 'vec', '{x}.front()&', '{h}*', ht='*int'),
    E('cont.vec_back_addr', 'vec', '{x}.back()&', '{h}*', ht='*int'),
    E('cont.vec_at_addr', 'vec', '{x}.at(2)&', '{h}*', ht='*int'),
    E('cont.vec_index_addr', 'vec', '{x}[2]&', '{h}*', ht='*int'),
    E('cont.vec_emplace_back_addr', 'vec', '{x}.emplace_back(77)&', '{h}*', ht='*int'),
    E('cont.vec_insert', 'vec', '{x}.insert({x}.begin(), 77)', '{h}*', ht='std::vector<int>::iterator'),
    E('cont.vec_emplace', 'vec', '{x}.emplace({x}.begin(), 77)', '{h}*', ht='std::vector<int>::iterator'),
    E('cont.vec_erase', 'vec', '{x}.erase({x}.begin())', '{h}*', ht='std::vector<int>::iterator'),
    E('cont.svec_front_data', 'svec', '{x}.front().data()', 'sv8({h})', ht='*char'),
    E('cont.svec_index_sv', 'svec', 'std::string_view({x}[1])', '{h}.substr(0, 8)', ht='std::string_view'),
    E('cont.svec_back_addr', 'svec', '{x}.back()&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('cont.svec_emplace_back_addr', 'svec', '{x}.emplace_back(' + T + ')&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('cont.svec_ranges_find', 'svec', 'std::ranges::find({x}, ' + T + ')', '{h}*.substr(0, 8)'),
    E('cont.map_find', 'map', '{x}.find(2)', '{h}*.second.substr(0, 8)', ht='std::map<int, std::string>::iterator'),
    E('cont.map_lower_bound', 'map', '{x}.lower_bound(2)', '{h}*.second.substr(0, 8)'),
    E('cont.map_equal_range', 'map', '{x}.equal_range(2)', '{h}.first*.second.substr(0, 8)'),
    E('cont.map_insert', 'map', '{x}.insert(std::pair(3, std::string(' + T + ')))', '{h}.first*.second.substr(0, 8)'),
    E('cont.map_insert_first', 'map', '{x}.insert(std::pair(3, std::string(' + T + '))).first', '{h}*.second.substr(0, 8)'),
    E('cont.map_emplace', 'map', '{x}.emplace(3, ' + T + ')', '{h}.first*.second.substr(0, 8)'),
    E('cont.map_try_emplace', 'map', '{x}.try_emplace(3, ' + T + ')', '{h}.first*.second.substr(0, 8)'),
    E('cont.map_insert_or_assign', 'map', '{x}.insert_or_assign(3, ' + T + ')', '{h}.first*.second.substr(0, 8)'),
    E('cont.map_index_addr', 'map', '{x}[1]&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('cont.map_at_addr', 'map', '{x}.at(1)&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('cont.map_at_data', 'map', '{x}.at(1).data()', 'sv8({h})', ht='*char'),
    E('cont.map_index_sv', 'map', 'std::string_view({x}[1])', '{h}.substr(0, 8)', ht='std::string_view'),
    E('cont.map_find_second_addr', 'map', '{x}.find(1)*.second&', '{h}*.substr(0, 8)'),
    E('cont.map_begin_second_data', 'map', '{x}.begin()*.second.data()', 'sv8({h})'),
    E('cont.umap_find', 'umap', '{x}.find(2)', '{h}*.second.substr(0, 8)'),
    E('cont.umap_index_addr', 'umap', '{x}[1]&', '{h}*.substr(0, 8)'),
    E('cont.set_find', 'set', '{x}.find(' + T + ')', '{h}*.substr(0, 8)'),
    E('cont.set_begin_data', 'set', '{x}.begin()*.data()', 'sv8({h})'),
    E('cont.deq_front_addr', 'deq', '{x}.front()&', '{h}*.substr(0, 8)'),
    E('cont.deq_emplace_front_addr', 'deq', '{x}.emplace_front(' + T + ')&', '{h}*.substr(0, 8)'),
    E('cont.deq_front_inserter', 'deq', 'std::front_inserter({x})', 'put({h}, std::string("z"))'),
    E('cont.list_begin', 'list', '{x}.begin()', '{h}*.substr(0, 8)'),
    E('cont.list_inserter', 'list', 'std::inserter({x}, {x}.begin())', 'put({h}, std::string("z"))'),
    E('cont.arr_data', 'arr', '{x}[0].data()', 'sv8({h})', ht='*char'),
    E('cont.arr_begin', 'arr', '{x}.begin()', '{h}*.substr(0, 8)'),
    E('cont.fmap_find', 'fmap', '{x}.find(2)', '{h}*.second.substr(0, 8)'),
    E('cont.fmap_values', 'fmap', '{x}.values().data()', '{h}*.substr(0, 8)'),
    E('cont.valarray_slice', 'valarr', '{x}[std::slice(0, 3, 2)]', 'std::valarray<int>({h})[1]'),
    E('cont.valarray_mask', 'valarr', '{x}[{x} > 2]', 'std::valarray<int>({h})[1]',
      note='not expressible: the mask_array refers to the temporary mask, which dies at the end of the statement'),
    E('cont.valarray_begin', 'valarr', 'std::begin({x})', '{h}*'),
    E('cont.map_extract', 'map', '{x}.extract(1)', '{h}.mapped().substr(0, 8)', refers=False),
    E('cont.vec_front', 'vec', '{x}.front()', '{h}', refers=False),
    E('cont.map_at', 'map', '{x}.at(1)', '{h}.substr(0, 8)', refers=False),
    E('cont.map_find_second', 'map', '{x}.find(1)*.second', '{h}.substr(0, 8)', refers=False),
    E('cont.svec_back', 'svec', '{x}.back()', '{h}.substr(0, 8)', refers=False),
    E('cont.map_contains', 'map', '{x}.contains(1)', '{h}', refers=False),
    # values stored into a holder by a member that is not an inserting one
    E('store.queue_push', 'str', 'q', '{h}.front().substr(0, 8)', setup=['q: std::queue<std::string_view> = ();', 'q.push({x});']),
    E('store.stack_push', 'str', 'q', '{h}.top().substr(0, 8)', setup=['q: std::stack<std::string_view> = ();', 'q.push({x});']),
    E('store.priority_queue_push', 'str', 'q', '{h}.top().substr(0, 8)',
      setup=['q: std::priority_queue<std::string_view> = ();', 'q.push({x});']),
    E('store.queue_push_ptr', 'str', 'q', '{h}.front()*.substr(0, 8)', setup=['q: std::queue<*std::string> = ();', 'q.push({x}&);']),
    E('store.optional_emplace', 'str', 'o', '{h}*.substr(0, 8)', setup=['o: std::optional<std::string_view> = ();', 'o.emplace({x});']),
    E('store.any_emplace', 'str', 'a', 'std::any_cast<std::string_view>({h}).substr(0, 8)',
      setup=['a: std::any = ();', '_ = a.emplace<std::string_view>({x});']),
    E('store.variant_emplace', 'str', 'v', 'std::get<1>({h}).substr(0, 8)',
      setup=['v: std::variant<int, std::string_view> = ();', '_ = v.emplace<1>({x});']),
    E('store.function_assign', 'str', 'f', '{h}()',
      setup=['f: std::function<std::string()> = ();', 'f = :() -> std::string = {x}&$*.substr(0, 8);']),
    E('store.pair_assign_first', 'str', 'pr', '{h}.first.substr(0, 8)',
      setup=['pr: std::pair<std::string_view, int> = ();', 'pr.first = {x};']),
    E('store.span_assign', 'vec', 'sp', '{h}[2]', setup=['sp: std::span<int> = ();', 'sp = {x};']),
    E('store.set_insert', 'str', 'st', '{h}.begin()*.substr(0, 8)', setup=['st: std::set<std::string_view> = ();', '_ = st.insert({x});']),
    E('store.map_index', 'str', 'mp', '{h}[1].substr(0, 8)', setup=['mp: std::map<int, std::string_view> = ();', 'mp[1] = {x};']),
    E('store.vector_append_range', 'svec', 'vs', '{h}[1].substr(0, 8)',
      setup=['vs: std::vector<std::string_view> = ();', 'vs.append_range({x});']),
    E('store.vector_assign_iters', 'svec', 'vs', '{h}[1].substr(0, 8)',
      setup=['vs: std::vector<std::string_view> = ();', 'vs.assign({x}.begin(), {x}.end());']),
    E('store.ranges_copy_back', 'svec', 'vs', '{h}[1].substr(0, 8)',
      setup=['vs: std::vector<std::string_view> = ();', '_ = std::ranges::copy({x}, std::back_inserter(vs));']),
    E('store.ranges_transform_back', 'svec', 'vs', '{h}[1].substr(0, 8)',
      setup=['vs: std::vector<std::string_view> = ();',
             '_ = std::ranges::transform({x}, std::back_inserter(vs), :(s: std::string) -> std::string_view = s);']),
    E('store.shared_ptr_reset', 'str', 'sp', '{h}*.substr(0, 8)',
      setup=['sp: std::shared_ptr<std::string_view> = ();', 'sp.reset(std::make_unique<std::string_view>({x}).release());']),
    E('store.unique_ptr_reset', 'str', 'up', '{h}*.substr(0, 8)',
      setup=['up: std::unique_ptr<std::string_view> = ();', 'up.reset(std::make_unique<std::string_view>({x}).release());']),
    E('store.deque_emplace_back', 'str', 'dq', '{h}[0].substr(0, 8)',
      setup=['dq: std::deque<std::string_view> = ();', '_ = dq.emplace_back({x});']),
    E('store.list_splice', 'list', 'l2', '{h}.begin()*.substr(0, 8)', refers=False,
      setup=['l2: std::list<std::string> = ();', 'l2.splice(l2.begin(), {x});'],
      note='splice moves the nodes into l2, which owns them'),
    E('store.list_splice_iter', 'list', 'it', '{h}*.substr(0, 8)',
      setup=['l2: std::list<std::string> = ();', 'it := {x}.begin();', 'l2.splice(l2.begin(), {x});'], refers=False,
      note='the iterator moves with its node into l2'),
    # struct, tuple and array members
    E('member.rec_name_data', 'rec', '{x}.name.data()', 'sv8({h})', ht='*char'),
    E('member.rec_name_addr', 'rec', '{x}.name&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('member.rec_name_sv', 'rec', 'std::string_view({x}.name)', '{h}.substr(0, 8)', ht='std::string_view'),
    E('member.tup_get_addr', 'tup', 'std::get<0>({x})&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('member.tup_get_data', 'tup', 'std::get<0>({x}).data()', 'sv8({h})', ht='*char'),
    E('member.pair_first_data', 'pair', '{x}.first.data()', 'sv8({h})', ht='*char'),
    E('member.rec_name', 'rec', '{x}.name', '{h}.substr(0, 8)', refers=False),
    E('member.tup_get', 'tup', 'std::get<0>({x})', '{h}.substr(0, 8)', refers=False),
    # optional, variant, any, expected
    E('opt.deref_addr', 'opt', '{x}*&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('opt.value_addr', 'opt', '{x}.value()&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('opt.deref_data', 'opt', '{x}*.data()', 'sv8({h})', ht='*char'),
    E('opt.value_data', 'opt', '{x}.value().data()', 'sv8({h})', ht='*char'),
    E('opt.arrow', 'opt', '{x}.operator->()', '{h}*.substr(0, 8)', ht='*std::string'),
    E('opt.addressof_value', 'opt', 'std::addressof({x}.value())', '{h}*.substr(0, 8)', ht='*std::string'),
    E('opt.value_sv', 'opt', 'std::string_view({x}.value())', '{h}.substr(0, 8)', ht='std::string_view'),
    E('opt.transform_sv', 'opt', '{x}.transform(:(s: std::string) -> std::string_view = s)', '{h}*.substr(0, 8)'),
    E('opt.and_then_ptr', 'opt', '{x}.and_then(:(s: std::string) -> std::optional<*const std::string> = s&)', '{h}**.substr(0, 8)'),
    E('opt.value', 'opt', '{x}.value()', '{h}.substr(0, 8)', refers=False),
    E('opt.value_or', 'opt', '{x}.value_or("")', '{h}.substr(0, 8)', refers=False),
    E('var.get_if', 'var', 'std::get_if<0>({x}&)', '{h}*.substr(0, 8)', ht='*std::string'),
    E('var.get_if_type', 'var', 'std::get_if<std::string>({x}&)', '{h}*.substr(0, 8)', ht='*std::string'),
    E('var.get_addr', 'var', 'std::get<0>({x})&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('var.get_data', 'var', 'std::get<0>({x}).data()', 'sv8({h})', ht='*char'),
    E('var.visit_sv', 'var', 'std::visit(:(e) -> std::string_view = { if constexpr std::is_same_v<std::remove_cvref_t<decltype(e)>, std::string> { return e; } else { return "int"; } }, {x})',
      '{h}.substr(0, 8)'),
    E('var.visit_ptr', 'var', 'std::visit(:(inout e) -> *void = e&, {x})', 'std::string_view(static_cast<*std::string>({h})*).substr(0, 8)',
      note='not expressible: Cpp2 has no cast from the common *void back to *std::string; see var.visit_sv'),
    E('var.as_sv', 'var', '{x} as std::string', '{h}.substr(0, 8)', refers=False),
    E('var.get', 'var', 'std::get<0>({x})', '{h}.substr(0, 8)', refers=False),
    E('any.any_cast_ptr', 'any', 'std::any_cast<std::string>({x}&)', '{h}*.substr(0, 8)', ht='*std::string'),
    E('any.any_cast_ref_addr', 'any', 'std::any_cast<cpp1_ref<std::string>>({x})&', '{h}*.substr(0, 8)'),
    E('any.any_cast_data', 'any', 'std::any_cast<std::string>({x}&)*.data()', 'sv8({h})'),
    E('any.any_cast', 'any', 'std::any_cast<std::string>({x})', '{h}.substr(0, 8)', refers=False),
    E('exp.value_addr', 'exp', '{x}.value()&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('exp.deref_data', 'exp', '{x}*.data()', 'sv8({h})', ht='*char'),
    E('exp.arrow', 'exp', '{x}.operator->()', '{h}*.substr(0, 8)'),
    E('exp.error_addr', 'unexp', '{x}.error()&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('exp.error_data', 'unexp', '{x}.error().data()', 'sv8({h})', ht='*char'),
    E('exp.error_sv', 'unexp', 'std::string_view({x}.error())', '{h}.substr(0, 8)', ht='std::string_view'),
    E('exp.transform_sv', 'exp', '{x}.transform(:(s: std::string) -> std::string_view = s)', '{h}*.substr(0, 8)'),
    E('exp.value', 'exp', '{x}.value()', '{h}.substr(0, 8)', refers=False),
    E('exp.error', 'unexp', '{x}.error()', '{h}.substr(0, 8)', refers=False),
    # smart pointers
    E('smart.up_get', 'up', '{x}.get()', '{h}*.substr(0, 8)', ht='*std::string'),
    E('smart.up_deref_addr', 'up', '{x}*&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('smart.up_deref_data', 'up', '{x}*.data()', 'sv8({h})', ht='*char'),
    E('smart.up_arrow', 'up', '{x}.operator->()', '{h}*.substr(0, 8)', ht='*std::string'),
    E('smart.up_to_address', 'up', 'std::to_address({x})', '{h}*.substr(0, 8)', ht='*std::string'),
    E('smart.up_ref', 'up', 'std::ref({x}*)', '{h}.get().substr(0, 8)'),
    E('smart.up_sv', 'up', 'std::string_view({x}*)', '{h}.substr(0, 8)', ht='std::string_view'),
    E('smart.sp_get', 'sp', '{x}.get()', '{h}*.substr(0, 8)', ht='*std::string'),
    E('smart.sp_deref_addr', 'sp', '{x}*&', '{h}*.substr(0, 8)', ht='*std::string'),
    E('smart.sp_deref_data', 'sp', '{x}*.data()', 'sv8({h})', ht='*char'),
    E('smart.sp_to_address', 'sp', 'std::to_address({x})', '{h}*.substr(0, 8)', ht='*std::string'),
    E('smart.sp_sv', 'sp', 'std::string_view({x}*)', '{h}.substr(0, 8)', ht='std::string_view'),
    E('smart.weak_ctad', 'sp', 'std::weak_ptr({x})', 'std::string(cpp2::impl::as_<std::string>(std::to_string({h}.use_count())))'),
    E('smart.weak_typed', 'sp', ':std::weak_ptr<std::string> = {x}', '{h}.expired()', ht='std::weak_ptr<std::string>'),
    E('smart.weak_lock', 'sp', 'std::weak_ptr<std::string>({x})', '({h}.lock() != nullptr)', ht='std::weak_ptr<std::string>'),
    E('smart.aliasing', 'sp', 'std::shared_ptr<char>({x}, {x}*.data())', 'sv8({h}.get())', refers=False),
    E('smart.sp_copy', 'sp', '{x}', '{h}*.substr(0, 8)', refers=False),
    E('smart.static_cast', 'sp', 'std::static_pointer_cast<std::string>({x})', '{h}*.substr(0, 8)', refers=False),
    E('smart.owner_before', 'sp', '{x}.owner_before(std::shared_ptr<int>())', '{h}', refers=False),
    # allocators and pmr
    E('pmr.monotonic', 'bytes', 'std::pmr::monotonic_buffer_resource({x}.data(), {x}.size())', 'alloc_from({h})'),
    E('pmr.monotonic_vector', 'bytes', 'std::pmr::vector<int>(r&)', '{h}.size()',
      setup=['r: std::pmr::monotonic_buffer_resource = ({x}.data(), {x}.size());'],
      note='a vector holds the resource, which holds the buffer'),
    E('pmr.allocator', 'bytes', 'std::pmr::polymorphic_allocator<int>(r&)', 'std::pmr::vector<int>(5, 1, {h}).size()',
      setup=['r: std::pmr::monotonic_buffer_resource = ({x}.data(), {x}.size());']),
    # formatting
    E('format.make_format_args', 'str', 'std::make_format_args({x})', 'std::vformat("{}", {h}).substr(0, 8)'),
    E('format.format_args', 'str', 'std::format_args(std::make_format_args({x}))', 'std::vformat("{}", {h}).substr(0, 8)',
      note='not expressible: the format_args refers to the temporary argument store, which dies at the end of the statement'),
    E('format.make_format_args_sv', 'str', 'std::make_format_args(w)', 'std::vformat("{}", {h}).substr(0, 8)',
      setup=['w := std::string_view({x});']),
    E('format.format_to_n', 'str', 'std::format_to_n(buf.begin(), 8, "{}", {x})', '{h}.size', setup=['buf: std::array<char, 16> = ();'],
      refers=False),
    # concurrency
    E('thread.async_deferred_ref', 'str', 'std::async(std::launch::deferred, :(s: std::string) -> _ = s.substr(0, 8), std::ref({x}))', '{h}.get()'),
    E('thread.async_deferred_capture', 'str', 'std::async(std::launch::deferred, :() -> _ = {x}&$*.substr(0, 8))', '{h}.get()'),
    E('thread.async_deferred_sv', 'str', 'std::async(std::launch::deferred, :(s: std::string_view) -> _ = std::string(s.substr(0, 8)), std::string_view({x}))', '{h}.get()'),
    E('thread.packaged_task', 'str', 'std::packaged_task<std::string()>(:() -> std::string = {x}&$*.substr(0, 8))', 'run_task({h})',
      top='run_task: (inout t: _) -> _ = { f := t.get_future(); t(); return f.get(); }'),
    E('thread.promise_sv', 'str', 'p.get_future()', '{h}.get().substr(0, 8)',
      setup=['p: std::promise<std::string_view> = ();', 'p.set_value({x});']),
    E('thread.promise_ptr', 'str', 'p.get_future()', '{h}.get()*.substr(0, 8)',
      setup=['p: std::promise<*std::string> = ();', 'p.set_value({x}&);']),
    E('thread.thread_ref_join', 'str', 'std::thread(:(s: std::string, l: *std::latch) = { l*.wait(); std::cout << s.substr(0, 8) << "\\n"; }, std::ref({x}), l&)',
      'go({h}, l)', setup=['l: std::latch = (1);'],
      top='go: (inout t: std::thread, inout l: std::latch) -> int = { l.count_down(); t.join(); return 1; }'),
    E('thread.jthread_ref', 'str', 'std::jthread(:(s: std::string, l: *std::latch) = { l*.wait(); std::cout << s.substr(0, 8) << "\\n"; }, std::ref({x}), l&)',
      'go({h}, l)', setup=['l: std::latch = (1);'],
      top='go: (inout t: std::jthread, inout l: std::latch) -> int = { l.count_down(); t.join(); return 1; }'),
    E('thread.shared_future_sv', 'str', 'p.get_future().share()', '{h}.get().substr(0, 8)',
      setup=['p: std::promise<std::string_view> = ();', 'p.set_value({x});']),
    E('thread.future_value', 'str', 'std::async(std::launch::deferred, :(s: std::string) -> _ = s.substr(0, 8), {x})', '{h}.get()', refers=False),
    # coroutines
    E('gen.generator_view', 'str', 'chars({x})', '{h}.begin()*',
      top='chars: (s: std::string_view) -> std::generator<char> = { for s do (c) { co_yield c; } }',
      note='not expressible: Cpp2 has no coroutines'),
    E('gen.generator_ref', 'str', 'chars_of({x})', '{h}.begin()*',
      top='chars_of: (s: std::string) -> std::generator<char> = { for s do (c) { co_yield c; } }',
      note='not expressible: Cpp2 has no coroutines'),
    # function pointers and member pointers
    E('memptr.member_ptr', 'rec', '{x}&', '({h}*).name.substr(0, 8)', ht='*rec'),
    # holders exchanged and moved
    E('move.exchange_sv', 'str', 'std::exchange(w, std::string_view())', '{h}.substr(0, 8)', setup=['w := std::string_view({x});']),
    E('move.swap_sv', 'str', 'v2', '{h}.substr(0, 8)',
      setup=['w := std::string_view({x});', 'v2: std::string_view = ();', 'std::swap(w, v2);']),
    E('move.ranges_swap_sv', 'str', 'v2', '{h}.substr(0, 8)',
      setup=['w := std::string_view({x});', 'v2: std::string_view = ();', 'std::ranges::swap(w, v2);']),
    E('move.member_swap_ptr', 'str', 'v2', '{h}*.substr(0, 8)',
      setup=['w: std::unique_ptr<std::string_view> = std::make_unique<std::string_view>({x});',
             'v2: std::unique_ptr<std::string_view> = ();', 'v2.swap(w);']),
    E('move.move_holder', 'str', '(move w)', '{h}.substr(0, 8)', setup=['w := std::string_view({x});']),
    E('move.atomic_ref', 'str', 'std::atomic_ref<*std::string>(p).load()', '{h}*.substr(0, 8)', setup=['p: *std::string = {x}&;']),
    E('move.atomic_ptr', 'str', 'a.load()', '{h}*.substr(0, 8)', setup=['a: std::atomic<*std::string> = ({x}&);']),
    E('move.atomic_store', 'str', 'a.load()', '{h}*.substr(0, 8)', setup=['a: std::atomic<*std::string> = ();', 'a.store({x}&);']),
    E('move.cas', 'str', 'a.load()', '{h}*.substr(0, 8)',
      setup=['a: std::atomic<*std::string> = ();', 'e := a.load();', '_ = a.compare_exchange_strong(e, {x}&);']),
    # a function's own wrapped callable
    E('fnobj.fn_target', 'fn', '{x}.target<*() -> int>()', '{h} != nullptr', refers=False,
      note='a function expression target is no function pointer: null'),
    E('fnobj.fn_ref', 'fn', 'std::ref({x})', '{h}()'),
    E('fnobj.mof_ref', 'mof', 'std::ref({x})', '{h}()'),
    E('fnobj.fn_bind', 'fn', 'std::bind_front(std::ref({x}))', '{h}()'),
]

# Entries whose holder cannot be written in Cpp2, or not validly; reported, not run.
SKIP = {'ilist.initializer_list', 'function.sv_param', 'function.call_result', 'cont.valarray_mask', 'var.visit_ptr',
        'format.format_args', 'gen.generator_ref', 'gen.generator_view'}

# Entries whose failures remain open, with the reason: --expect-clean does
# not count their failures, and the catalog marks them `open`.
KNOWN_OPEN = {
}

# The entries --smoke runs with the fast shapes: one or more per fixed bug
# and per group, for a ctest run under two minutes.
SMOKE = [
    'string.sv', 'string.addressof', 'string.c_str', 'span.vector', 'span.subspan', 'ref.ref', 'bind.bind_front_ptr',
    'tuple.tie', 'invoke.deduced_view', 'function.capture_addr', 'regex.prefix', 'regex.smatch',
    'stream.oss_view', 'path.native_sv', 'views.filter', 'algo.find', 'cont.vec_begin', 'cont.vec_front', 'cont.fmap_find',
    'cont.valarray_slice', 'store.queue_push', 'store.variant_emplace', 'store.any_emplace',
    'member.rec_name_sv', 'member.rec_name', 'opt.arrow', 'opt.transform_sv', 'var.visit_sv', 'exp.arrow',
    'smart.sp_get', 'smart.sp_to_address', 'smart.up_get', 'format.make_format_args',
    'thread.promise_sv', 'move.atomic_store', 'move.atomic_ptr', 'function.bind_ref',
    'opt.and_then_ptr', 'function.typed', 'smart.weak_lock', 'move.cas',
]

SHAPES = ['direct', 'copy', 'member', 'struct', 'vector', 'optional', 'closure', 'exchange', 'returned', 'typed', 'assign']
SITES = {'sink': 'sink({x});', 'init': 'y := {x};'}
FAST_SHAPES = ['direct', 'copy', 'vector', 'returned']


def fill(text, x='x', h='h'):
    return text.replace('{x}', x).replace('{h}', h)


def shapes_of(e, fast):
    out = []
    for s in (FAST_SHAPES if fast else SHAPES):
        if e.shapes and s not in e.shapes: continue
        if s in ('struct', 'typed', 'assign') and not e.ht: continue
        # A function returning the holder has no local setup to make it from.
        if s in ('returned', 'typed') and e.setup: continue
        out.append(s)
    return out


def shape_lines(e, shape):
    """The lines that make the holder, and the holder expression to read."""
    make = fill(e.make)
    if shape == 'direct': return [f'h := {make};'], 'h'
    if shape == 'copy': return [f'h0 := {make};', 'h := h0;'], 'h'
    if shape == 'member': return [f'h0 := {make};', 'b: hold<decltype(h0)> = (h0);'], 'b.m'
    if shape == 'struct': return [f'b: box = ({make});'], 'b.m'
    if shape == 'vector': return [f'h0 := {make};', 'v: std::vector<decltype(h0)> = ();', 'v.push_back(h0);'], 'v[0]'
    if shape == 'optional': return [f'h0 := {make};', 'o: std::optional<decltype(h0)> = (h0);'], 'o.value()'
    if shape == 'closure': return [f'h0 := {make};', f'f := :() -> _ = {fill(e.read, h="h0$")};'], None
    if shape == 'exchange': return [f'h0 := {make};', 'h1 := h0;', 'h := std::exchange(h0, h1);'], 'h'
    if shape == 'returned': return ['h := mk(x);'], 'h'
    if shape == 'typed': return ['h := mkt(x);'], 'h'
    if shape == 'assign': return [f'h: {e.ht};', f'h = {make};'], 'h'
    raise ValueError(shape)


class Case:
    def __init__(self, entry, index, shape, site):
        self.entry, self.index, self.shape, self.site = entry, index, shape, site
        self.id = f'{entry.name}:{shape}:{site}'


def cases_of(e, fast):
    out = []
    for shape in shapes_of(e, fast):
        for site in SITES:
            out.append(Case(e, len(out) + 1, shape, site))
    return out


def program(e, cases):
    """One translation unit with the given cases; returns its text, each case's
    move-site line (1-based) and the cases each line belongs to."""
    lines = PRELUDE.rstrip('\n').split('\n')
    if e.top: lines += e.top.split('\n')
    owners = {}

    def add(text, owner):
        lines.append(text)
        owners[len(lines)] = owner

    xt = e.owner.xt
    param = 'inout' if e.inout else 'in'
    by_shape = lambda shape: {c.index for c in cases if c.shape == shape}
    if by_shape('struct'):
        for text in ['box: @struct type = {', f'    m: {e.ht};', '}']: add(text, by_shape('struct'))
    if by_shape('returned'):
        add(f'mk: ({param} s: {xt}) -> _ = {fill(e.make, x="s")};', by_shape('returned'))
    if by_shape('typed'):
        add(f'mkt: ({param} s: {xt}) -> {e.ht} = {fill(e.make, x="s")};', by_shape('typed'))
    sites = {}
    for c in cases:
        own = {c.index}
        add(f'// case {c.index} {c.id}', own)
        add(f'case_{c.index}: () = {{', own)
        add(f'    x: {xt} = {e.owner.init};', own)
        for p in e.owner.prep + e.setup: add('    ' + fill(p), own)
        make, h = shape_lines(e, c.shape)
        for m in make: add('    ' + m, own)
        add('    ' + fill(SITES[c.site]), own)
        sites[c.index] = len(lines)
        read = 'f()' if h is None else fill(e.read, h=h)
        add(f'    std::cout << "[" << {read} << "]" << std::endl;', own)
        # The holder stays unmoved at the read, so no run copies or poisons it there.
        add(f'    _ = {h or "f"}&;', own)
        add('}', own)
    lines += ['main: (args) = {', '    k := 0;', '    if args.ssize() > 1 { k = std::atoi(args[1].data()); }']
    for c in cases:
        lines.append(f'    if k == {c.index} {{ case_{c.index}(); }}')
    lines.append('}')
    return '\n'.join(lines) + '\n', sites, owners


CXXFLAGS = ['-std=c++23', '-O0', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
            '-fno-omit-frame-pointer', '-D_GLIBCXX_DEBUG', '-DCPP2_INCLUDE_STD=Yes', '-pthread', '-w']


class Runner:
    def __init__(self, args):
        self.args = args
        self.flags = args.flags.split()
        self.pch = os.path.join(args.out, 'pch', os.path.basename(args.cxx))
        self.include = []
        self.sed = os.path.join(repo, 'tools', 'poison-last-use.sed')

    def prepare(self):
        os.makedirs(self.pch, exist_ok=True)
        header = os.path.join(self.pch, 'cpp2_mutate.h')
        if not os.path.exists(header) or open(header).read() != uaf_mutate.RUNTIME:
            with open(header, 'w') as f: f.write(uaf_mutate.RUNTIME)
        self.include = uaf_mutate.uaf_fuzz.build_pch(self.args.cxx, CXXFLAGS + ['-I', self.args.runtime], header)

    def translate(self, text, work):
        with open(os.path.join(work, 'api.cpp2'), 'w') as f: f.write(text)
        t = subprocess.run(['timeout', '60', self.args.bin, '-translate-only'] + self.flags + ['api.cpp2', '-o', 'prog.cpp', '-s', 'prog.map'],
                           capture_output=True, cwd=work)
        msg = t.stdout.decode(errors='replace') + t.stderr.decode(errors='replace')
        if t.returncode >= 124 or t.returncode < 0: return 'crash', msg.strip()[-300:]
        if t.returncode != 0: return 'reject', msg
        return None

    def moves(self, work):
        smap = json.load(open(os.path.join(work, 'prog.map')))['lines']
        out = set()
        for i, line in enumerate(open(os.path.join(work, 'prog.cpp'), errors='replace').read().split('\n')):
            if i >= len(smap) or smap[i] is None: continue
            for m in re.finditer(r'(?<![\w:])(?:cpp2::move|CPP2_FORWARD|cpp2::impl::last_use\w*<.*?>)\((\w+)\)', line):
                out.add((smap[i], m.group(1)))
        return out

    def compile(self, work):
        path = os.path.join(work, 'prog.cpp')
        subprocess.run(['sed', '-i', '-f', self.sed, '-e', 's/cpp2::impl::poison_move(/cpp2_mutate::move(/g', '-e', 's/cpp2::impl::poison_last_use/cpp2_mutate::last_use/g',
                        '-e', 's/CPP2_POISON_FORWARD(/CPP2_MUTATE_FORWARD(/g', path], check=True)
        cmd = ['timeout', '300', self.args.cxx] + CXXFLAGS + self.include + ['-I', self.args.runtime, 'prog.cpp', '-o', 'prog']
        c = subprocess.run(cmd, capture_output=True, cwd=work)
        return None if c.returncode == 0 else c.stderr.decode(errors='replace')

    def execute(self, work, k, mode):
        env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='print_stacktrace=0', CPP2_MUTATE_MODE=str(mode))
        p = subprocess.run(['timeout', '10', './prog', str(k)], capture_output=True, cwd=work, env=env, stdin=subprocess.DEVNULL)
        err = p.stderr.decode(errors='replace')
        report = uaf_mutate.SANITIZER.search(err)
        return {'status': p.returncode, 'out': p.stdout.decode(errors='replace'),
                'report': report.group(0)[:200] if report else None, 'err': err[-3000:]}

    def failing(self, e, cases, msg):
        """The cases a translator or compiler message points at by line, else None."""
        _, _, owners = program(e, cases)
        hit = set()
        for m in re.finditer(r'api\.cpp2[:(](\d+)[^\n]*?(?:error|required from here|requested here)', msg or ''):
            hit |= owners.get(int(m.group(1)), set())
        return hit or None

    def build(self, e, cases, work):
        """Translate and compile `cases` together; returns (results for the cases that
        failed, cases built, sites, moves). A failure is isolated to the cases its
        messages point at, else to each case alone."""
        os.makedirs(work, exist_ok=True)
        results, live = {}, list(cases)
        attempt = 0
        while live:
            text, sites, _ = program(e, live)
            t = self.translate(text, work)
            mv = None if t else self.moves(work)
            err = None if t else self.compile(work)
            if not t and not err:
                with open(os.path.join(work, 'api.cpp2'), 'w') as f: f.write(text)
                return results, live, sites, mv
            kind, msg = t if t else ('cfail', err)
            hit = self.failing(e, live, msg) if attempt < 3 else None
            attempt += 1
            if hit is None:
                keep = []
                for c in live:
                    one = self.translate(program(e, [c])[0], work)
                    err1 = None if one else self.compile(work)
                    if one or err1: results[c.index] = {'result': one[0] if one else 'cfail', 'detail': one[1] if one else err1}
                    else: keep.append(c)
                hit = {c.index for c in live} - {c.index for c in keep}
                if not hit: return dict(results, **{c.index: {'result': kind, 'detail': msg} for c in live}), [], {}, set()
            for c in live:
                if c.index in hit and c.index not in results: results[c.index] = {'result': kind, 'detail': msg}
            live = [c for c in live if c.index not in hit]
        return results, [], {}, set()

    def run_entry(self, e, fast):
        cases = cases_of(e, fast)
        work = os.path.join(self.args.out, 'work', e.name)
        shutil.rmtree(work, ignore_errors=True)
        results, live, sites, mv = self.build(e, cases, work)
        for c in live:
            moved = (sites[c.index], 'x') in mv
            runs = {name: self.execute(work, c.index, mode) for name, mode in (('copy', 2), ('move', 0), ('poison', 1))}
            ref, bad = runs['copy'], [runs['move'], runs['poison']]
            differs = any(r['out'] != ref['out'] or r['status'] != ref['status'] for r in bad)
            if ref['report'] or ref['status'] != 0:
                res = 'sanitizer' if moved and not e.owner.copyable and ref['report'] else 'invalid'
            elif any(r['report'] for r in bad): res = 'sanitizer'
            elif differs: res = 'wrong'
            elif not e.refers and not moved: res = 'overpin'
            else: res = 'ok'
            results[c.index] = {'result': res, 'moved': moved, 'runs': runs}
        out = []
        for c in cases:
            r = results[c.index]
            if r['result'] == 'reject' and re.search(r'move-only-held|move-argument-held|is not moved at its last use, since|is passed .move. while', r['detail']): r['result'] = 'held'
            # A move-only x kept at the call: the Cpp1 compiler rejects its copy (g++, Clang),
            # or the runtime's static assertion when a holder's type decides.
            if r['result'] == 'cfail' and not e.owner.copyable and re.search(
                    r'use of deleted function [^\n]*\(const [^\n]*&\)|call to (?:implicitly-)?deleted (?:copy )?constructor of|cpp2:move-only-held', r['detail']):
                r['result'] = 'held'
            r['case'] = c
            out.append(r)
        return out


def first(pattern, text):
    m = re.search(pattern, text or '', re.M)
    return m.group(0)[:200] if m else ''


def summary(r):
    if r['result'] in ('reject', 'held', 'crash'): return first(r'error: .*', r['detail']) or first(r'\S.*', r['detail'])
    if r['result'] == 'cfail': return first(r'error: .*', r['detail'])
    if r['result'] in ('sanitizer', 'wrong', 'invalid'):
        runs = r['runs']
        return next((x['report'] for x in (runs['move'], runs['poison'], runs['copy']) if x['report']), None) or \
            f"copy {runs['copy']['out'].strip()!r} move {runs['move']['out'].strip()!r} poison {runs['poison']['out'].strip()!r}"
    return ''


def entry_status(e, rs):
    """safe / bug / over-pinned / not expressible, from an entry's case results."""
    kinds = collections.Counter(r['result'] for r in rs)
    if e.name in SKIP: return 'not expressible'
    if (kinds['sanitizer'] or kinds['wrong']) and e.name in KNOWN_OPEN: return f'open ({KNOWN_OPEN[e.name]})'
    if kinds['sanitizer'] or kinds['wrong']: return 'bug'
    if kinds['overpin']: return 'over-pinned'
    if not (kinds['ok'] or kinds['held']): return 'not expressible'
    return 'safe'


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--only', default='', help='entries by name or name prefix, comma separated')
    ap.add_argument('--flags', default='')
    ap.add_argument('--jobs', type=int, default=6)
    ap.add_argument('--out', default='/tmp/uaf-api')
    ap.add_argument('--bin', default=os.path.join(repo, 'build', 'cppfrontier'))
    ap.add_argument('--runtime', default=os.path.join(repo, 'runtime'))
    ap.add_argument('--cxx', default=uaf_mutate.uaf_fuzz.default_cxx(), help=uaf_mutate.uaf_fuzz.CXX_HELP)
    ap.add_argument('--fast', action='store_true', help='only the shapes ' + ', '.join(FAST_SHAPES))
    ap.add_argument('--smoke', action='store_true', help='only the SMOKE entries, with --fast')
    ap.add_argument('--expect-clean', action='store_true', help='fail on a sanitizer, wrong or crash result')
    ap.add_argument('--print', metavar='NAME', help="print an entry's program")
    ap.add_argument('--catalog', help='also write the catalog to this file')
    ap.add_argument('--list', action='store_true', help='list the catalog entries')
    args = ap.parse_args()
    args.out, args.bin, args.runtime = map(os.path.realpath, (args.out, args.bin, args.runtime))

    if args.smoke: args.fast = True
    entries = [e for e in CATALOG if e.name in SMOKE] if args.smoke else \
        [e for e in CATALOG if not args.only or any(e.name == o or e.name.startswith(o) for o in args.only.split(','))]
    if args.list:
        for e in entries: print(e.name, '' if e.refers else '(owns)')
        return
    if args.print:
        e = next(e for e in CATALOG if e.name == args.print)
        print(program(e, cases_of(e, args.fast))[0], end='')
        return
    runner = Runner(args)
    os.makedirs(args.out, exist_ok=True)
    for d in ('work', 'fail'):
        shutil.rmtree(os.path.join(args.out, d), ignore_errors=True)
    runner.prepare()
    counts = collections.Counter()
    by_entry = {}
    results = open(os.path.join(args.out, 'results.jsonl'), 'w', buffering=1)
    run = [e for e in entries if e.name not in SKIP]
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        for e, rs in zip(run, ex.map(lambda e: runner.run_entry(e, args.fast), run)):
            by_entry[e.name] = rs
            for r in rs:
                c = r['case']
                counts[r['result']] += 1
                line = {'id': c.id, 'result': r['result'], 'moved': r.get('moved'), 'summary': summary(r)}
                results.write(json.dumps(line) + '\n')
                if r['result'] in ('sanitizer', 'wrong', 'crash', 'overpin'):
                    d = os.path.join(args.out, 'fail', re.sub(r'[^\w.-]+', '_', c.id))
                    os.makedirs(d, exist_ok=True)
                    with open(os.path.join(d, 'api.cpp2'), 'w') as f: f.write(program(e, [c])[0])
                    with open(os.path.join(d, 'result.txt'), 'w') as f: f.write(json.dumps(line, indent=1) + '\n')
            bad = [r for r in rs if r['result'] in ('sanitizer', 'wrong', 'crash')]
            print(f'{e.name}: ' + ' '.join(f'{k}={v}' for k, v in sorted(collections.Counter(r["result"] for r in rs).items()))
                  + ''.join(f'\n    {r["result"]} {r["case"].id}: {summary(r)}' for r in bad), flush=True)
    catalog = ['| API | status | cases |', '|---|---|---|']
    for e in entries:
        rs = by_entry.get(e.name, [])
        kinds = collections.Counter(r['result'] for r in rs)
        status = entry_status(e, rs)
        if not e.refers: status += ' (control: owns its data)'
        bad = sorted({r['case'].shape + '/' + r['case'].site for r in rs if r['result'] in ('sanitizer', 'wrong', 'overpin')})
        detail = ' '.join(f'{k}={v}' for k, v in sorted(kinds.items())) + (f'; fails: {", ".join(bad)}' if bad else '')
        if e.note: detail += f'; {e.note}'
        esc = lambda t: t.replace('|', '\\|')
        catalog.append(f'| `{e.name}` `{esc(e.make)}` | {status} | {esc(detail)} |')
    text = '\n'.join(catalog) + '\n'
    for path in [os.path.join(args.out, 'catalog.md')] + ([args.catalog] if args.catalog else []):
        with open(path, 'w') as f: f.write(text)
    print('total: ' + ' '.join(f'{k}={v}' for k, v in sorted(counts.items())))
    failing = sorted(name for name, rs in by_entry.items() if name not in KNOWN_OPEN and
                     any(r['result'] in ('sanitizer', 'wrong', 'crash') for r in rs))
    if args.expect_clean and failing:
        print('failing entries not in KNOWN_OPEN: ' + ' '.join(failing))
        sys.exit(1)


if __name__ == '__main__':
    main()
