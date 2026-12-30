# Rea Programmer's Guide

How to build Rea, run and test programs with it, find errors, and work on the front
end itself. What the language has is in the
[language reference](rea_language_reference.md); a short account of the whole is the
[overview](https://github.com/emkey1/rea/blob/main/docs/rea_overview.md).

[Getting started](#1-getting-started) · [Writing programs](#2-writing-programs) ·
[Finding errors](#3-finding-errors) ·
[Running programs you don't trust](#4-running-programs-you-dont-trust) ·
[Handing out programs](#5-handing-out-programs) · [Tests](#6-tests) ·
[Working on the front end](#7-working-on-the-front-end) ·
[Environment variables](#8-environment-variables)

## 1. Getting Started

### 1.1 Two places to build it

- **This repository** builds `rea` alone. CMake fetches
  [`pscal-core`](https://github.com/emkey1/pscal-core), which has the compiler and the
  virtual machine. The result has no graphics, no HTTP and no SQLite.
- **[PSCAL](https://github.com/emkey1/pscal)** has this repository in `components/rea`
  and builds it with everything, beside Pascal, CLike, Aether and exsh. Paths in this
  guide that begin with `Examples/`, `Tests/` or `Docs/` are in PSCAL.

| Here | In PSCAL | What |
| --- | --- | --- |
| `src/rea/` | `components/rea/src/rea/` | The front end, see its [README](https://github.com/emkey1/rea/blob/main/src/rea/README.md) |
| `lib/rea/` | `lib/rea/` | The modules that come with Rea: `crt`, `datetime`, `filesystem`, `http`, `json`, `openai`, `strings`. PSCAL's folder is the original. |
| `examples/` | `Examples/rea/` | Programs to read and run |
| `tests/` | `Tests/run_rea_tests.sh` runs them | The tests |

### 1.2 What building takes

A C11 compiler and CMake 3.18 or newer. The tests need Python 3 and Perl. PSCAL also
takes libcurl, SQLite and SDL2 (or SDL3) with their image, mixer and text libraries.

### 1.3 Building

This repository alone:

```sh
cmake -S . -B build
cmake --build build -j
./build/rea examples/base/hello
```

In PSCAL:

```sh
cmake -S . -B build              # -DSDL=OFF without graphics
cmake --build build --target rea
build/bin/rea Examples/rea/base/hello
```

`cmake --install build --prefix DIR` puts `rea`, its modules, its examples and these
pages under `DIR`.

### 1.4 Running Rea Programs

```sh
rea [options] program.rea [arguments for the program]
```

The file may have any name. If its first line is `#!/usr/bin/env rea` and it is
executable, it runs by its name.

| Option | |
| --- | --- |
| `--no-cache` | Compiles anew; neither reads nor writes the bytecode kept in `~/.pscal/bc_cache`. |
| `--prune-cache` | Removes kept bytecode whose source is gone, and ends. `--verbose` lists it. |
| `--no-run` | Compiles, and doesn't run the program: exit status 0 if nothing is wrong. |
| `--native` | Translates the program to C, compiles that with the system's C compiler and runs it. If a step fails, the program runs in the virtual machine, with a notice. |
| `-O0` | No optimizations, for debugging and comparing times. Implies `--no-cache`. |
| `--strict` | Refuses `return` and `my` outside of functions and classes. |
| `--deny LIST`, `--max-steps N` | [Limits](#4-running-programs-you-dont-trust) for a program. |
| `--bundle`, `--build` | Make [one executable](#5-handing-out-programs) of the program. |
| `--fx-record FILE`, `--fx-replay FILE` | Record what built-in functions with effects return, such as `random`, the clock or a file's lines, and give the same again in a later run. |
| `--diagnostics-json`, `--diagnostics-toon` | Print the compiler's errors in a form for programs. |
| `--dump-ast-json`, `--dump-bytecode`, `--dump-bytecode-only`, `--explore=FILE`, `--vm-trace-head=N`, `--step=FILE` | [Look inside](#3-finding-errors). |
| `--ext FILE` | Loads more built-in functions from a shared library. |
| `--dump-ext-builtins` | Lists the optional built-in functions that this build has. |
| `-h`, `--help`, `-v`, `--version` | Print all options, and the version. |

The exit status is 0, what the program gave to `halt(n)`, or 1 if it could not be
compiled, was stopped by an error, or an error ended one of its threads.

Rea keeps the bytecode of a program that it has run, and uses it as long as neither
the program nor a module that it imports has changed. In PSCAL's iOS and iPadOS app
programs are compiled anew each time.

## 2. Writing programs

### 2.1 Classes that extend one another

```rea
class Shape {
  str name = "shape";

  float area() {
    return 0.0;
  }

  void show() {
    writeln(my.name, " ", formatfloat(my.area(), 2));
  }
}

class Circle extends Shape {
  float r;

  Circle(float r) {
    my.r = r;
    my.name = "circle";
  }

  float area() {
    return 3.14159265 * my.r * my.r;
  }
}

class Square extends Shape {
  float side;

  Square(float side) {
    my.side = side;
    my.name = "square";
  }

  float area() {
    return my.side * my.side;
  }
}

Shape shapes[2] = [new Circle(1.0), new Square(2.0)];
for (int i = 0; i < 2; i++) {
  shapes[i].show();
  dispose(shapes[i]);
}
```

```text
circle 3.14
square 4.00
```

- `show()` is written once and calls the `area()` of the object at hand.
- A constructor has the name of its class. `void Circle(float r)` is the same as
  `Circle(float r)`. The parent's constructor runs only if `super(...)` calls it.
- An object stays in memory until `dispose` frees it or the program ends. After
  `dispose(a)` no other variable that refers to the same object may be used either.

### 2.2 Programs of several files

A file that others import has a module, and may have a `main()` that tries it out:

```rea
// temperature.rea
module Temperature {
  export float toFahrenheit(float celsius) {
    return celsius * 9 / 5 + 32;
  }

  export float toCelsius(float fahrenheit) {
    return (fahrenheit - 32) * 5 / 9;
  }
}

int main() {
  writeln(formatfloat(toFahrenheit(100.0), 1));
  return 0;
}
```

```rea
#import "temperature.rea" as T;

writeln(formatfloat(T.toFahrenheit(20.0), 1));
writeln(formatfloat(T.toCelsius(212.0), 1));
```

```text
68.0
100.0
```

Rea looks for the file beside the importing one, in the working directory, in the
directories that `REA_IMPORT_PATH` names (with `:` between them) and among its own
modules. If it isn't there, the program isn't run. What can be seen of a module from
outside is in the [reference](rea_language_reference.md#modules).

### 2.3 Built-in functions

The virtual machine's built-in functions need no import. They are listed with their
parameters in `pscal-core`'s
[`pscal_vm_builtins.md`](https://github.com/emkey1/pscal-core/blob/main/docs/pscal_vm_builtins.md),
and the reference has [the most used ones](rea_language_reference.md#built-in-functions).
Whether a build has the optional ones (JSON, SQLite, graphics, 3D) is what
`rea --dump-ext-builtins` tells. A call of one that isn't there is an error of the
compiler, as is any other unknown name.

How to add functions in C is in PSCAL's
[`extended_builtins.md`](https://github.com/emkey1/pscal/blob/main/Docs/extended_builtins.md).

### 2.4 Threads

```rea
int done = 0;
int guard = mutex();

void work(int pieces) {
  for (int i = 0; i < pieces; i++) {
    lock(guard);
    done++;
    unlock(guard);
  }
}

int first = spawn work(100);
int second = spawn work(200);
join first;
join second;
writeln(done);
```

```text
300
```

- Without the mutex two threads could read the same number and count one piece twice.
- Give a mutex back on every way out of the part that it guards, also before a `return`.
- The program doesn't wait for its threads at the end: `join` them.
- An error ends only the thread that it happened in. The others go on, and the program's
  exit status is 1.

### 2.5 Examples

| Program in `examples/` | Shows |
| --- | --- |
| `base/hello`, `base/base_syntax`, `base/flow` | The first steps |
| `base/method_demo`, `base/inheritance_and_constructor`, `base/polymorphism`, `base/showcase` | Classes |
| `base/threads` | Threads and a mutex |
| `base/stringio`, `base/crt_demo` | Strings and streams, the terminal |
| `base/hangman5` | A whole game for the terminal |
| `base/openai_chat_demo`, `base/sqlite_spotify_demo` | HTTP and a database; they need a build with curl or SQLite |
| `sdl/multibouncingballs` | Graphics; the [tutorial](rea_tutorial.md) explains it |
| `sdl/landscape`, `sdl/planets`, `sdl/multibouncingballs_3d` | 3D |

## 3. Finding errors

**The compiler's errors** name the file and the line. All that the check of names and
types finds are printed; an error in the syntax is the only one, as what follows it
can't be told.

```text
program.rea:2: identifier 'totl' not in scope.
program.rea:3: identifier 'half' not in scope.
```

**An error while the program runs** names the line that it happened on, and the place in
the bytecode:

```text
program.rea:3: Index 3 out of bounds [0..2] in dimension 1.
[Error Location] Offset: 30, Line: 3
```

To look closer:

- `--vm-trace-head=N` prints the first `N` instructions that the virtual machine runs:
  their place, their number and the height of the stack. `// trace on` anywhere in the
  source does it for 16.
- `--dump-bytecode` prints the bytecode with its source lines and runs the program,
  `--dump-bytecode-only` doesn't run it. `pscald FILE.bc` does the same for a file of the
  cache.
- `--dump-ast-json` prints the tree that the parser made.
- `--explore=FILE` writes tokens, trees and bytecode of one compile into one JSON file.
- `--step=FILE` stops before instructions and writes the machine's state there as JSON;
  `--step-from=FILE` reads how far to go next. Other programs show it with that, such as
  the Code Explorer of PSCAL's apps.
- `-O0` tells whether an optimization is the cause, `--no-cache` whether old bytecode is.

A value of the wrong type is found before the program runs. A place outside an array, a
`nil` that is used and a division by zero show only when the statement runs, so let a
program run through all its parts before you rely on it.

## 4. Running programs you don't trust

`--deny LIST` refuses built-in functions by what they do. The first refused call stops
the program with a message that names it.

| In the list | Refuses |
| --- | --- |
| `io` | Files, the terminal, `writeln`, the environment and the command line |
| `net` | HTTP and sockets |
| `proc` | Running other programs and signals to them; not the program's own threads |
| `clock` | The time, and waiting with `delay` |
| `random` | Random numbers |
| `ext` | Loading plugins with `--ext` |
| `sys` | `SystemInfo()`, which describes the machine |
| `all` | All of these |

`--deny io` alone doesn't keep a program from the files, as it can still run another
program that does it: use `--deny io,net,proc` or `--deny all`.

`--max-steps N` stops a program that hasn't ended after `N` steps of the virtual machine;
each thread counts its own. It is meant for programs that may run forever.

## 5. Handing out programs

`rea --bundle program.rea -o program` writes one executable that holds `rea` and the
compiled program. It needs neither Rea nor the modules where it runs, and takes the
program's arguments. `rea --build program.rea -o program` does the same with the program
translated to C and compiled, which runs faster; the C compiler is needed only to make
it. Both run on systems of the kind they were made on. Strings of the program can be read
in the file. PSCAL's
[`bundled_executables.md`](https://github.com/emkey1/pscal/blob/main/Docs/bundled_executables.md)
has the details, among them code signing on macOS.

## 6. Tests

```sh
ctest --test-dir build --output-on-failure    # this repository's build
REA_BIN=/path/to/rea tests/run.sh             # any other rea
```

`tests/run.sh` runs these:

- **`tests/one_liners.txt`**: about 1,600 small programs, each on a line with what it
  prints below it. This is the place for most new tests: add the line, run
  `python3 tests/tools/one_liners.py build/rea tests/one_liners.txt --write`, and read
  what it filled in.
- **`tests/rea/NAME.rea`**: a program with its expected standard output in `NAME.out`,
  its messages in `NAME.err`, input in `NAME.in` and options in `NAME.args`. An empty
  `NAME.args` runs the program without options; without that file its bytecode is
  compared (`--dump-bytecode-only`).
- **The manuals' examples**: a block marked `rea` with a block marked `text` right below
  it is a program and what it prints, see `tests/tools/manual_examples.py`.
- The cache, options and both orders of functions and classes with the same name.

`REA_SKIP_TESTS="NAME NAME"` leaves tests out, `TEST_TIMEOUT` is the time in seconds that
one may take. Tests that need SQLite or 3D are skipped in a build without them.

PSCAL has more, all run by `ctest`:

| `ctest -R` | What |
| --- | --- |
| `scope_rea` | Names, modules and functions inside functions: `Tests/scope_verify/rea`. `build_manifest.py` there makes the list of tests. |
| `lib_rea` | The modules in `lib/rea` |
| `robustness` | Programs that try to break the front ends: `Tests/robustness` |
| `examples` | The examples compile, and those that can run do |

## 7. Working on the front end

[`src/rea/README.md`](https://github.com/emkey1/rea/blob/main/src/rea/README.md) describes the files and the way of a program
through them.

- **Aether uses the lexer, `semantic.c` and `main.c` too**, with a parser of its own. A
  check that is meant for Rea only asks `!frontendIsAether()`. Run Aether's tests after
  each change of these files.
- The compiler and the virtual machine belong to all front ends. A change there needs the
  tests of all of them.
- Give each fix a test that fails without it.
- One process may compile many programs, in PSCAL's apps several at once: state goes into
  variables marked `PSCAL_THREAD_LOCAL`, which `state.c` clears.
- The parser must refuse what isn't Rea, with the line, what it expected and what it
  found. It never skips a piece in silence.
- A change of the language belongs into the reference in the same commit, with an
  example, and gets a new number in `VERSION`.
- `lib/rea` here is a copy of PSCAL's: change it there and run
  `tools/sync_frontend_units.sh`.

## 8. Environment variables

| Variable | |
| --- | --- |
| `REA_IMPORT_PATH` | Directories with modules, with `:` between them |
| `PSCAL_CC`, `CC` | The C compiler for `--native` and `--build` |
| `PSCAL_VM_DENY` | As `--deny`, for all of PSCAL's programs |
| `PSCAL_VM_DUMP=1` | Shows the virtual machine's state with a run-time error |
| `PSCAL_VM_MAX_THREADS`, `PSCAL_VM_MAX_MUTEXES`, `PSCAL_VM_MAX_CALL_FRAMES`, `PSCAL_VM_MAX_STACK_VALUES` | Limits of the virtual machine |
| `SDL_VIDEODRIVER=dummy`, `SDL_AUDIODRIVER=dummy` | Run a graphics program without a screen or sound |
| `REA_CACHE=1` | Keeps bytecode in the iOS app too |
