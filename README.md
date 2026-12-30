# rea

The **Rea** front end for the **PSCAL** VM, and the shared front-end engine that
**Aether** is built on. Rea parses its source into the shared PSCAL AST, which
the shared bytecode compiler lowers and the PSCAL VM runs.

Rea carries no VM or code generator of its own. It builds against
[`pscal-core`](https://github.com/emkey1/pscal-core), pulled in automatically via
CMake `FetchContent`.

## The shared engine

These sources double as the shared engine for both Rea and Aether. The engine
talks to "its" front end only through a small hook interface
(`src/rea/frontend_hooks.h`): the engine calls `reaFrontend*()` accessors that
default to Rea's built-in behaviour, and a front end such as Aether installs its
overrides (parse, semantic analysis, diagnostics, ...) at startup via
`reaSetFrontendHooks()`. As a result the engine has no compile- or link-time
dependency on any specific front end.

## Build

```sh
cmake -S . -B build      # fetches and builds pscal-core, then rea
cmake --build build -j
./build/rea --no-cache program.rea
```

A plain configure gives `RelWithDebInfo` (`-O2 -g`). Pass
`-DCMAKE_BUILD_TYPE=Debug` for a debugger or a sanitizer, or `Release` for `-O3`
with no debug info. A build directory keeps the type it was first configured
with.

## Install

```sh
cmake --install build --prefix /usr/local
```

This puts the `rea` binary in `<prefix>/bin`, its library modules in
`<prefix>/lib/rea`, the example programs in
`<prefix>/share/rea/examples`, and the language docs in `<prefix>/share/doc/rea`.
The fetched `pscal-core` also installs its static library and headers under the
same prefix.

## Running programs

```sh
rea prog.rea                 # compile (cached) and run
rea --native prog.rea        # translate to C, compile, run that
rea --bundle prog.rea -o prog   # one executable, the bytecode inside
rea --build prog.rea -o prog    # one executable, the C translation inside
```

- `--no-cache` compiles fresh and neither reads nor writes the bytecode cache
  (`~/.pscal/bc_cache`); `--prune-cache` removes entries whose source is gone.
- `-O0` turns off the compiler's and the VM's optimizations (debugging, A/B
  timing) and implies `--no-cache`. They are on by default: the VM fuses
  common instruction runs into 43 superinstructions when a program loads,
  takes fast paths for loops and element access, and keeps small records on
  a per-thread free list.
- `--native` translates the program to C, compiles it with the system C
  compiler (`$PSCAL_CC`, else `$CC`, else `cc`) and runs that, cached in
  `~/.pscal/native_cache`. If a step fails it runs in the VM, with a notice.
  It needs the VM's headers, which the umbrella build of
  [PSCAL](https://github.com/emkey1/pscal) provides and installs to
  `<prefix>/lib/pscal-native`; a build of this repository alone runs the
  program in the VM.
- `--bundle` writes a copy of the `rea` binary with the bytecode appended,
  instead of running it. The copy needs no compiler and no imports at run
  time, and takes the program's arguments. `--build` also puts in the
  program translated to C (a C compiler is needed to build it, not to run it;
  no `-O0` yet). This is for distribution, not source protection: strings in
  the program stay readable. On macOS the appended data leaves the code
  signature invalid under strict checks; the file runs, but it cannot be
  re-signed or notarized. Not available in the iOS app. See
  [bundled executables](https://github.com/emkey1/pscal/blob/main/Docs/bundled_executables.md).
- `--deny LIST` refuses builtins of these effect classes: `io`, `net`,
  `proc`, `clock`, `random`, `ext`, `sys`, `all`; a refused call stops the
  program with one line naming it. `--fx-record FILE` and `--fx-replay FILE`
  record the results of effectful builtins and replay them. `--max-steps N`
  stops a program that isn't done after N steps of the VM.
- `--explore=FILE` writes every step of the compile (tokens, trees, bytecode)
  as JSON and exits; `--step=FILE` and `--step-from=FILE` run the program one
  stop at a time, writing the VM's state as JSON (see pscal-core's
  `src/vm/step.h`).
- `--dump-ast-json`, `--dump-bytecode`, `--dump-bytecode-only` and
  `--vm-trace-head=N` show the tree, the bytecode or the first N instructions.

`rea --help` prints every option.

## Test

The `.rea` conformance corpus lives in [`tests/`](tests/) and runs under CTest:

```sh
ctest --test-dir build --output-on-failure
```

You can also run it directly against any binary by pointing `REA_BIN` at it
(this is how the umbrella build exercises the same corpus):

```sh
REA_BIN=./build/rea tests/run.sh
```

Fixtures that need an optional capability are skipped automatically when the
binary lacks it: the SQLite fixture skips when the `sqlite` ext-builtins are not
compiled in, and the 3D demo fixtures skip when the `3d` ext-builtins are absent.
A minimal standalone build (SDL, curl, and SQLite OFF by default) therefore stays
green.

## Examples

Runnable programs live in [`examples/`](examples/), from `base/hello` through the
object-oriented `base/showcase` and `base/hangman5` demos:

```sh
./build/rea --no-cache examples/base/hello
./build/rea --no-cache examples/base/showcase
```

The `examples/sdl/` programs need a graphics-enabled build.

## Docs

In-depth language documentation is in [`docs/`](docs/):

- [`rea_overview.md`](docs/rea_overview.md): a short tour of the language
- [`rea_tutorial.md`](docs/rea_tutorial.md): a graphics program, explained part by part
- [`rea_programmers_guide.md`](docs/rea_programmers_guide.md): the full guide
- [`rea_language_reference.md`](docs/rea_language_reference.md): the reference

[`src/rea/README.md`](src/rea/README.md) describes the front end's source files.

## License

Licensed under the [Apache License, Version 2.0](LICENSE); see [NOTICE](NOTICE)
for copyright and third-party notices.
