#!/usr/bin/env python3
"""Generate docs/DIAGNOSTICS.md from the table tools/diagnostic-codes.txt.

Each code gets its summary and the doc section that names it in backticks
most often in the first of LANGUAGE.md, the experiment pages, EXPERIMENTS.md,
TYPE_INFORMATION.md and UPSTREAM_DIFFERENCES.md that names it.

With --check, nothing is written: the run fails when the table is unsorted,
names a code that src/ does not, misses a code that src/ uses, or when
docs/DIAGNOSTICS.md differs from what it would generate. The codes in src/
are its string literals of hyphenated lowercase words, less NOT_CODES, plus
the one-word and composed codes in EXTRA_CODES.

usage: tools/diagnostic-codes.py [--check]
"""
import os, re, sys

repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TABLE = os.path.join(repo, 'tools', 'diagnostic-codes.txt')
OUTPUT = os.path.join(repo, 'docs', 'DIAGNOSTICS.md')

# Hyphenated string literals in src/ that are not diagnostic codes: message
# words, experiment names, command-line flags, LSP strings, the report keys
# of the flow analysis and the binding-shadow tool's categories.
NOT_CODES = set('''
access-specifier address-of member-calls
checked-arithmetic condition-bindings escaping-store integer-narrowing interface-defaults let-else
move-only-to-known-callees next-list owning-last-use nonnegative-literal-comparisons try-operator
type-operators
clean-cpp1 emit-cppfront-info fno-exceptions fno-rtti format-colon-errors import-std
include-std line-paths no-comparison-checks no-div-zero-checks no-null-checks
no-subscript-checks translate-only no-default-borrow-rules strict-borrows no-invalidated-view
no-escaping-store library-hardening
content-length cppfrontier-watch-headers utf-16
consumed-capture linear-overwritten moved-use same-statement
binding-only capture-expression escaped-name member-access nested-declaration-name
no-token other-scope-declaration other-unit own-member qualified-elsewhere
rendered-only same-named text-miss text-only through-alias unknown-member
dangling-views returned-views inspect-exhaustiveness inspect-patterns object-names operand-types pointer-safety try-return-type
bound-dependent-only callee-unresolved member-callable
'''.split())
# Codes that are one word, or composed from the parameter name.
EXTRA_CODES = {'autodiff', 'coroutine', 'lexer', 'this-parameter-scope',
               'that-parameter-scope', 'this-parameter-position'}


NO_RULE = {'Example', 'Why it is useful', 'Prior art'}


def read_table():
    codes = []
    for line in open(TABLE, encoding='utf-8'):
        if line.startswith('#') or not line.strip():
            continue
        code, summary = line.rstrip('\n').split(' ', 1)
        codes.append((code, summary))
    return codes


def source_codes():
    found = set()
    for root, _, files in os.walk(os.path.join(repo, 'src')):
        for name in files:
            text = open(os.path.join(root, name), encoding='utf-8', errors='replace').read()
            found |= set(re.findall(r'"([a-z][a-z0-9]*(?:-[a-z0-9]+)+)"', text))
    return (found - NOT_CODES) | EXTRA_CODES


def anchor(heading, seen):
    slug = re.sub(r'[^\w\- ]', '', heading.lower()).replace(' ', '-')
    count = seen.get(slug, 0)
    seen[slug] = count + 1
    return slug if count == 0 else f'{slug}-{count}'


def doc_sections():
    """(doc path relative to docs/, heading, anchor, item, line) for each line
    under a `##` or deeper heading, outside code fences; `item` is the bold
    label that begins the list item the line is in."""
    docs = ['LANGUAGE.md']
    docs += sorted('experiments/' + name
                   for name in os.listdir(os.path.join(repo, 'docs', 'experiments')))
    docs += ['EXPERIMENTS.md', 'TYPE_INFORMATION.md', 'UPSTREAM_DIFFERENCES.md']
    for doc in docs:
        heading, slug, item, seen, fenced = None, None, None, {}, False
        for line in open(os.path.join(repo, 'docs', doc), encoding='utf-8'):
            if line.startswith('```'):
                fenced = not fenced
            if fenced:
                continue
            if line.startswith('#'):
                title = line.lstrip('#').strip()
                slug, item = anchor(title, seen), None
                # A page's title section introduces it, and an experiment
                # page's example, motivation and prior art state no rule.
                heading = title if line.startswith('##') and title not in NO_RULE else None
                continue
            if line.startswith('- '):
                bold = re.match(r'- \*\*(.+?)\*\*', line)
                item = bold.group(1).rstrip('.:') if bold else None
            elif line.strip() and not line.startswith(' '):
                item = None
            if heading is not None:
                yield doc, heading, slug, item, line


def adopted(doc):
    """Whether the experiment page `doc` says it is the default language."""
    with open(os.path.join(repo, 'docs', doc), encoding='utf-8') as page:
        return 'This is the default language' in page.read(2000)


def rule_sections(codes):
    """For each code, the section and list item that name it most often (the
    first of equals) in the first doc that names it, where the page of the
    experiment whose name begins the code comes first, unless the experiment
    is the default language, whose rules LANGUAGE.md states."""
    wanted = set(codes)
    counts = {}
    for doc, heading, slug, item, line in doc_sections():
        for code in re.findall(r'`([a-z][a-z0-9-]*)`', line):
            if code in wanted:
                places = counts.setdefault(code, {}).setdefault(doc, {})
                place = (doc, heading, slug, item)
                places[place] = places.get(place, 0) + 1
    result = {}
    for code, docs in counts.items():
        own = [doc for doc in docs if doc.startswith('experiments/') and
               (code + '-').startswith(doc[len('experiments/'):-len('.md')] + '-') and
               not adopted(doc)]
        places = docs[own[0] if own else next(iter(docs))]
        result[code] = max(places, key=places.get)
    return result


def generate(table):
    sections = rule_sections([code for code, _ in table])
    lines = [
        '# Diagnostic Codes',
        '',
        'Every code the translator reports, with what it reports and the doc',
        'section that states the rule, where one does. The message of each',
        'diagnostic says more. Generated by `tools/diagnostic-codes.py` from',
        '`tools/diagnostic-codes.txt`; the `diagnostic-codes` test checks that it',
        'is current. A code marked (Clang) is reported by Clang\'s in-process check',
        'of the translation (not with `-translate-only`), from Clang\'s diagnostic',
        'on the lowered Cpp1, from a runtime static assertion whose message',
        'begins `cpp2:<code>: `, or from a typed check, which reads the types',
        'Clang gives the Cpp2 code.',
        '',
        '| Code | Reports | Rule |',
        '| --- | --- | --- |',
    ]
    for code, summary in table:
        rule = ''
        if code in sections:
            doc, heading, slug, item = sections[code]
            rule = f'[{doc}, {heading}]({doc}#{slug})' + (f': {item}' if item else '')
        cells = [summary.replace('|', '\\|'), rule.replace('|', '\\|')]
        lines.append(f'| `{code}` | {cells[0]} | {cells[1]} |')
    return '\n'.join(lines) + '\n'


def main():
    table = read_table()
    text = generate(table)
    if '--check' not in sys.argv[1:]:
        open(OUTPUT, 'w', encoding='utf-8').write(text)
        return 0
    problems = []
    names = [code for code, _ in table]
    if names != sorted(names) or len(set(names)) != len(names):
        problems.append('tools/diagnostic-codes.txt is not sorted, or repeats a code')
    used = source_codes()
    for code in sorted(used - set(names)):
        problems.append(f'{code}: used in src/ but not in tools/diagnostic-codes.txt')
    for code in sorted(set(names) - used):
        problems.append(f'{code}: in tools/diagnostic-codes.txt but not used in src/')
    current = open(OUTPUT, encoding='utf-8').read() if os.path.exists(OUTPUT) else ''
    if current != text:
        problems.append('docs/DIAGNOSTICS.md is not current - run tools/diagnostic-codes.py')
    for problem in problems:
        print(problem)
    return 1 if problems else 0


sys.exit(main())
