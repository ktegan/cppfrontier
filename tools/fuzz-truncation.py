#!/usr/bin/env python3
"""Translate every prefix (in 5% steps) of each upstream regression test (or of
each program under --dir) and report inputs that crash the translator. A
program's `// flags:` line is passed to the translator.

usage: tools/fuzz-truncation.py [--bin PATH] [--upstream DIR] [--dir DIR]... [--out DIR] [--jobs N]
"""
import argparse, concurrent.futures, glob, os, re, subprocess

repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
parser = argparse.ArgumentParser()
parser.add_argument('--bin', default=os.path.join(repo, 'build', 'cppfrontier'))
parser.add_argument('--upstream', default=os.path.join(repo, '..', 'cppfront'))
parser.add_argument('--dir', action='append', help='truncate the .cpp2 files under DIR instead')
parser.add_argument('--out', default=os.path.join(repo, 'build', 'corpus', 'fuzz'))
parser.add_argument('--jobs', type=int, default=4)
args = parser.parse_args()
args.out = os.path.abspath(args.out)
os.makedirs(args.out, exist_ok=True)
dirs = args.dir or [os.path.join(args.upstream, 'regression-tests')]
files = sorted(f for d in dirs for f in glob.glob(os.path.join(d, '**', '*.cpp2'), recursive=True)
               + glob.glob(os.path.join(d, '**', '*.h2'), recursive=True))


def check(index, path):
    """The first crash or hang among the prefixes of files[index], or None."""
    ext = os.path.splitext(path)[1]
    source, output = os.path.join(args.out, f't{index}{ext}'), os.path.join(args.out, f't{index}.cpp')
    data = open(path, 'rb').read()
    flags = re.search(rb'^// flags:(.*)$', data, re.M)
    flags = flags.group(1).decode().split() if flags else []
    for step in range(1, 21):
        size = len(data) * step // 20
        open(source, 'wb').write(data[:size])
        try:
            # in the original's directory, which also holds the headers it includes
            here = os.path.dirname(path)
            result = subprocess.run([args.bin, '-translate-only', source, '-o', output, '-I', here] + flags,
                                    capture_output=True, timeout=30, cwd=here)
        except subprocess.TimeoutExpired:
            return (path, size, 'timeout', '')
        if (result.returncode < 0 or result.returncode >= 128 or
                b'Sanitizer' in result.stderr or b'runtime error' in result.stderr or
                b'Assertion' in result.stderr):
            return (path, size, result.returncode, result.stderr.decode(errors='replace'))
    # A crashing prefix stays in t<index>.cpp2.
    for f in (source, output):
        if os.path.exists(f):
            os.remove(f)
    return None


with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
    crashes = [c for c in pool.map(lambda job: check(*job), enumerate(files)) if c]
print(len(files), 'files;', len(crashes), 'crashing or hanging')
for path, size, code, stderr in crashes[:15]:
    print(os.path.basename(path), size, code, stderr.replace('\n', ' | ')[-250:])
raise SystemExit(1 if crashes else 0)
