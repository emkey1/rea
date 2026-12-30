#!/usr/bin/env python3
"""Runs the examples of a manual and compares what they print with what the manual says.

  manual_examples.py REA MANUAL.md... [--write]

An example is a block marked `rea` with a block marked `text` right below it, which has what the program prints, then
its messages, and `[exit status N]` as its last line if the program ends with one other than 0. The program is called
program.rea. A `rea` block that begins with `// name.rea` is that file, for the examples below it to import.
Other `rea` blocks are not run. In a manual with the line `<!-- quotes ../examples/name -->` each of them has to
stand in that file, with other blanks at most. --write puts what REA prints now into the manual: read the difference
before you keep it.
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

LIMIT = float(os.environ.get("TEST_TIMEOUT", "25"))
BLOCK = re.compile(r"^```(\w*)\n(.*?)^```$", re.M | re.S)
FILE = re.compile(r"// (\w+\.rea)\n")
QUOTES = re.compile(r"^<!-- quotes (\S+) -->$", re.M)


def examples(text):
    """(program, the files it can import, where its output stands, that output) for each example."""
    found, files, last = [], {}, None
    for block in BLOCK.finditer(text):
        language, body = block.group(1), block.group(2)
        if language == "text" and last and not text[last.end():block.start()].strip():
            found.append((last.group(2), dict(files), block.span(2), body))
        last = block if language == "rea" else None
        name = FILE.match(body) if last else None
        if name:
            files[name.group(1)] = body
    return found


def quoted_blocks(path, text):
    """The number of blocks that quote the file which the manual names, that file, and where those stand that don't."""
    quotes = QUOTES.search(text)
    if not quotes:
        return 0, None, []
    with open(os.path.join(os.path.dirname(path), quotes.group(1)), encoding="utf-8") as source:
        whole = " ".join(source.read().split())
    blocks = [block for block in BLOCK.finditer(text) if block.group(1) == "rea"]
    return len(blocks), quotes.group(1), [b.start() for b in blocks if " ".join(b.group(2).split()) not in whole]


def run(rea, program, files):
    with tempfile.TemporaryDirectory(prefix="manual_example.") as folder:
        for name, text in dict(files, **{"program.rea": program}).items():
            with open(os.path.join(folder, name), "w", encoding="utf-8") as source:
                source.write(text)
        try:
            done = subprocess.run([rea, "--no-cache", "program.rea"], cwd=folder, stdin=subprocess.DEVNULL,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=LIMIT)
        except subprocess.TimeoutExpired:
            return "[no end after %g seconds]\n" % LIMIT
    lines = (done.stdout + done.stderr).decode("utf-8", "replace").split("\n")
    out = "\n".join(line for line in lines if not line.startswith("[Error Location]"))
    if done.returncode:
        out += ("" if not out or out.endswith("\n") else "\n") + "[exit status %d]\n" % done.returncode
    return out if not out or out.endswith("\n") else out + "\n"


def main():
    rea = os.path.abspath(sys.argv[1])
    paths = [path for path in sys.argv[2:] if path != "--write"]
    count = wrong = 0
    for path in paths:
        with open(path, encoding="utf-8") as manual:
            text = manual.read()
        found = examples(text)
        with ThreadPoolExecutor(max(2, min(8, os.cpu_count() or 2))) as pool:
            results = list(pool.map(lambda example: run(rea, example[0], example[1]), found))
        quoted, source, missing = quoted_blocks(path, text)
        for start in missing:
            print("%s:%d is not what %s says." % (path, text.count("\n", 0, start) + 1, source))
        wrong += len(missing)
        count += len(found) + quoted
        for (program, _, (start, end), expected), got in reversed(list(zip(found, results))):
            if got == expected:
                continue
            if "--write" in sys.argv:
                text = text[:start] + got + text[end:]
                continue
            wrong += 1
            print("%s:%d prints something else.\n%s--- the manual says:\n%s--- it prints:\n%s" % (
                path, text.count("\n", 0, start), program, expected, got))
        if "--write" in sys.argv:
            with open(path, "w", encoding="utf-8") as manual:
                manual.write(text)
    print("%d examples, %d wrong" % (count, wrong))
    return 1 if wrong or not count else 0


sys.exit(main())
