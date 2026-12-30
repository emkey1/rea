#!/usr/bin/env python3
"""Runs the small programs of a table and compares what they print.

  one_liners.py REA TABLE [--write]

In the table each program stands on a line of its own, with `\\n` where it has a new line. Below it,
indented by four spaces, is what it prints, messages included; a program that ends with an exit
status other than 0 has it in front, as in `[1]`. Where in the bytecode it stopped is left out, and an escape
character is written `^[`. The program is called t.rea. `@m.rea module M { ... }` is a file that the programs below
it can import, and a line that begins with `# ` is a remark. A program that needs the network is left out where REA was
built without libcurl. --write puts what REA prints now into the table: read the difference before you keep it.

A program with a class or a module that runs also has to print the same as one file, which --bundle writes: their
routines go by several names, and such a file has no source to find them in.
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

LIMIT = float(os.environ.get("TEST_TIMEOUT", "25"))
NO_NETWORK = "this build omits libcurl-based networking"


def read(path):
    """The table as a list of [line, expected]; `expected` is None for a line that is no program."""
    entries = []
    with open(path, encoding="utf-8") as table:
        for line in table.read().split("\n")[:-1]:
            if line.startswith("    "):
                entries[-1][1].append(line[4:])
            else:
                entries.append([line, None if not line or line.startswith(("# ", "@")) else []])
    return entries


def run(rea, files):
    with tempfile.TemporaryDirectory(prefix="one_liner.") as folder:
        for name, text in files.items():
            with open(os.path.join(folder, name), "w", encoding="utf-8") as source:
                source.write(text.replace("\\n", "\n") + "\n")

        def lines_of(*command):
            done = subprocess.run(command, cwd=folder, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, timeout=LIMIT)
            lines = done.stdout.decode("utf-8", "replace").replace("\x1b", "^[").split("\n")
            if lines[-1] == "":
                lines.pop()
            lines = [line for line in lines if not line.startswith("[Error Location]")]
            if done.returncode:
                lines[:1] = ["[%d] %s" % (done.returncode, lines[0] if lines else "")]
            return lines
        try:
            lines = lines_of(rea, "--no-cache", "t.rea")
            if re.search(r"\b(class|module)\b", files["t.rea"]):
                made = lines_of(rea, "--bundle", "t.rea", "-o", "one")
                if os.path.exists(os.path.join(folder, "one")):
                    as_one = lines_of("./one")
                    if as_one != [line for line in lines if "Compiler warning" not in line]:
                        lines += ["[as one file:]"] + as_one
                elif not "".join(lines[:1]).startswith("[") and "not available" not in " ".join(made):
                    lines += ["[no file:]"] + made
        except subprocess.TimeoutExpired:
            return ["[no end after %g seconds]" % LIMIT]
    return lines


def main():
    rea, path = os.path.abspath(sys.argv[1]), sys.argv[2]
    os.environ.setdefault("REA_IMPORT_PATH", os.path.join(os.path.dirname(os.path.abspath(path)), "../lib/rea"))
    entries = read(path)
    programs, sources, modules = [], [], {}
    for entry in entries:
        if entry[0].startswith("@"):
            name, text = entry[0][1:].split(" ", 1)
            modules[name] = text
        elif entry[1] is not None:
            programs.append(entry)
            sources.append(dict(modules, **{"t.rea": entry[0]}))
    with ThreadPoolExecutor(max(2, min(8, os.cpu_count() or 2))) as pool:
        results = list(pool.map(lambda files: run(rea, files), sources))
    tried = [(entry, got) for entry, got in zip(programs, results) if not any(NO_NETWORK in line for line in got)]
    if "--write" in sys.argv[3:]:
        for entry, got in tried:
            entry[1] = got
        with open(path, "w", encoding="utf-8") as table:
            for line, expected in entries:
                table.write("\n".join([line] + ["    " + text for text in expected or []]) + "\n")
        return 0
    wrong = [(entry, got) for entry, got in tried if entry[1] != got]
    for (program, expected), got in wrong:
        print(program)
        print("  expected: " + "\n            ".join(expected))
        print("  got:      " + "\n            ".join(got))
    left_out = len(programs) - len(tried)
    print("%d programs, %d wrong%s" % (len(programs), len(wrong), ", %d left out without a network" % left_out if left_out else ""))
    return 1 if wrong or not programs else 0


sys.exit(main())
