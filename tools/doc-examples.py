#!/usr/bin/env python3
"""Compiles and runs the programs in Markdown pages and compares what they print.

usage: tools/doc-examples.py [--update] CPPFRONTIER PAGE...

A program is a ```cpp block with a `main:`. The flags of a ```sh block since the program
before it that runs `cppfrontier -exe demo demo.cpp2` are used, and the next block without a language
is what it prints: the diagnostics, as `line:column: message`, then the output.
--update writes that block instead of comparing it.
"""
import concurrent.futures
import difflib
import pathlib
import re
import subprocess
import sys
import tempfile

BLOCK = re.compile(r"^```(\w*)\n(.*?)^```$", re.M | re.S)


def printed(compiler, code, flags):
    with tempfile.TemporaryDirectory() as directory:
        (pathlib.Path(directory) / "demo.cpp2").write_text(code)

        def run(*command):
            return subprocess.run(command, cwd=directory, text=True, timeout=120,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

        compiled = run(compiler, *flags, "-exe", "demo", "demo.cpp2")
        found = re.findall(r"^demo\.cpp2\((\d+),(\d+)\): (.*)$", compiled.stdout, re.M)
        text = "".join(f"{line}:{column}: {message}\n" for line, column, message in found)
        if compiled.returncode == 0:
            text += run("./demo").stdout
        elif not found:
            text += compiled.stdout
        return text


def programs(page):
    """The (flags, code, output block) of each program in `page`."""
    flags, code = [], None
    for block in BLOCK.finditer(page):
        language, text = block.groups()
        if language == "sh" and (command := re.search(r"^cppfrontier (.*)-exe demo demo\.cpp2", text, re.M)):
            flags = command[1].split()
        elif language == "cpp" and re.search(r"^main:", text, re.M):
            code = text
        elif language == "" and code is not None:
            yield flags, code, block
            flags, code = [], None


def main():
    arguments = sys.argv[1:]
    update = "--update" in arguments
    compiler, *pages = [value for value in arguments if value != "--update"]
    compiler = str(pathlib.Path(compiler).resolve())
    failed = count = 0
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        for path in map(pathlib.Path, pages):
            page = path.read_text()
            found = list(programs(page))
            count += len(found)
            results = list(pool.map(lambda value: printed(compiler, value[1], value[0]), found))
            for (_, _, block), actual in reversed(list(zip(found, results))):
                expected = block[2]
                if [line.rstrip() for line in actual.splitlines()] == [line.rstrip() for line in expected.splitlines()]:
                    continue
                if update:
                    page = page[:block.start(2)] + actual + page[block.end(2):]
                    continue
                failed += 1
                line = page.count("\n", 0, block.start()) + 1
                print(f"{path}:{line}: the program prints something else")
                print("".join(difflib.unified_diff(expected.splitlines(True), actual.splitlines(True), "page", "actual")))
            if update:
                path.write_text(page)
    print(f"{count} programs, {failed} differ")
    return failed != 0 or count == 0


if __name__ == "__main__":
    sys.exit(main())
