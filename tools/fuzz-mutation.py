#!/usr/bin/env python3
"""Translate randomly mutated copies of each upstream regression test (or of
each program under --dir) and report inputs that crash or hang the translator.

Each mutation deletes, duplicates, or swaps a short span of the source,
inserts a token, or replaces a word with another word of the source. The run
is deterministic for a given --seed; failing inputs are saved to the output
directory.

A program's `// flags:` line is passed to the translator.

usage: tools/fuzz-mutation.py [--bin PATH] [--upstream DIR] [--dir DIR]... [--out DIR]
                              [--seed N] [--per-file N] [--jobs N]
"""
import argparse, concurrent.futures, glob, os, random, re, subprocess

repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
parser = argparse.ArgumentParser()
parser.add_argument('--bin', default=os.path.join(repo, 'build', 'cppfrontier'))
parser.add_argument('--upstream', default=os.path.join(repo, '..', 'cppfront'))
parser.add_argument('--dir', action='append', help='mutate the .cpp2 files under DIR instead')
parser.add_argument('--out', default=os.path.join(repo, 'build', 'corpus', 'fuzz-mutation'))
parser.add_argument('--seed', type=int, default=1)
parser.add_argument('--per-file', type=int, default=20)
parser.add_argument('--jobs', type=int, default=os.cpu_count())
args = parser.parse_args()
args.out = os.path.abspath(args.out)
os.makedirs(args.out, exist_ok=True)

TOKENS = [b'(', b')', b'{', b'}', b'<', b'>', b'[', b']', b':', b';', b',', b'=', b'==', b':=',
          b'$', b'@', b'*', b'&', b'.', b'..', b'->', b'"', b"'", b'R"(', b'/*', b'//', b'\n',
          b'::', b'_', b'this', b'that', b'type', b'namespace', b'is', b'as', b'inspect',
          b'in', b'out', b'inout', b'move', b'forward', b'next', b'pre', b'post', b'requires']


def mutate(data, rng):
    words = [m.span() for m in re.finditer(rb'[A-Za-z_]\w*|\d+', data)]
    data = bytearray(data)
    for _ in range(rng.randint(1, 3)):
        at = rng.randrange(len(data) + 1)
        length = rng.randint(1, 16)
        choice = rng.randrange(5)
        if choice == 4 and words:
            # replace a word with another word of the program, which more often parses
            a, b = rng.choice(words)
            c, d = rng.choice(words)
            if b <= len(data) and d <= len(data):
                data[a:b] = data[c:d]
            words = [m.span() for m in re.finditer(rb'[A-Za-z_]\w*|\d+', data)]
        elif choice == 0:
            del data[at:at + length]
        elif choice == 1:
            data[at:at] = data[at:at + length]
        elif choice == 2:
            other = rng.randrange(len(data) + 1)
            a, b = sorted((at, other))
            first, second = data[a:a + length], data[b:b + length]
            if a + length <= b:
                data[b:b + length] = first
                data[a:a + length] = second
        else:
            data[at:at] = rng.choice(TOKENS)
    return bytes(data)


def check(job):
    path, index = job
    rng = random.Random(f'{args.seed}:{os.path.basename(path)}:{index}')
    original = open(path, 'rb').read()
    data = mutate(original, rng)
    flags = re.search(rb'^// flags:(.*)$', original, re.M)
    flags = flags.group(1).decode().split() if flags else []
    stem, ext = os.path.splitext(os.path.basename(path))
    stem = f'{stem}-{args.seed}-{index}'
    source, output = os.path.join(args.out, stem + ext), os.path.join(args.out, stem + '.cpp')
    open(source, 'wb').write(data)
    # a header is also read through an include
    inputs = [source]
    if ext == '.h2':
        inputs.append(os.path.join(args.out, stem + '-include.cpp2'))
        open(inputs[1], 'w').write(f'#include "{stem}.h2"\nmain: () = {{ }}\n')
    failure = None
    for translated in inputs:
        try:
            # in the original's directory, which also holds the headers it includes
            here = os.path.dirname(path)
            result = subprocess.run([args.bin, '-translate-only', translated, '-o', output, '-I', here] + flags,
                                    capture_output=True, timeout=20, cwd=here)
            if (result.returncode < 0 or result.returncode >= 128 or
                    b'Sanitizer' in result.stderr or b'runtime error' in result.stderr or
                    b'Assertion' in result.stderr):
                failure = translated, result.stderr.decode(errors='replace').replace('\n', ' | ')[-250:]
        except subprocess.TimeoutExpired:
            failure = translated, 'hang (over 20 s)'
        if os.path.exists(output):
            os.remove(output)
        if failure:
            return failure[0], ' '.join(flags) + ' ' + failure[1]
    for f in inputs:
        os.remove(f)
    return None


dirs = args.dir or [os.path.join(args.upstream, 'regression-tests')]
files = sorted(f for d in dirs for f in glob.glob(os.path.join(d, '**', '*.cpp2'), recursive=True)
               + glob.glob(os.path.join(d, '**', '*.h2'), recursive=True))
jobs = [(path, index) for path in files for index in range(args.per_file)]
with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
    failures = [failure for failure in pool.map(check, jobs) if failure]
print(len(jobs), 'inputs;', len(failures), 'failing')
for source, detail in failures[:20]:
    print(source, detail)
raise SystemExit(1 if failures else 0)
