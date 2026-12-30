# Rea's front end

This directory holds Rea's own part of the compiler. Aether is built on the same files,
but has a parser of its own.

| File | What it does |
| --- | --- |
| `lexer.c` | Splits the source into tokens, for Rea and Aether. |
| `parser.c` | Reads Rea's syntax and builds the tree (`AST_*` nodes of `pscal-core`). Refuses what isn't Rea with the line and what was expected. |
| `semantic.c` | Loads modules, settles what each name means, and checks names, types, classes and calls. Shared with Aether: a check for one language only asks `frontendIsAether()`. |
| `main.c` | The `rea` command: options, the bytecode cache, compiling, running. The `aether` command is built from the same file with other definitions. |
| `frontend_hooks.c` | What Aether replaces: parsing, checking, diagnostics. |
| `state.c` | Clears everything between two programs in one process, as the iOS and Mac apps need it. |
| `type_stubs.c` | Looks up types by name. |
| `builtins/thread.c` | The built-in functions `thread_...`: a pool of threads that run built-in functions. |

The compiler that makes bytecode of the tree, the virtual machine and the built-in
functions are in [`pscal-core`](https://github.com/emkey1/pscal-core).

## The way through a program

1. `parseRea()` returns the tree of one file. Classes are registered as types on the way.
2. `reaPerformSemanticAnalysis()` loads the imported modules first, each through the same
   steps. Then, for one file:
   - `settleNames()` gives each name its meaning: a local variable, something of the class,
     something outside or an export of a module. A name that would clash gets a new one,
     which no program can write (`K@3` for the third `K`, `M.x` for `x` of the module `M`).
     Names of constants become their values here.
   - `settleTypes()` checks the types that declarations name.
   - `collectClasses()` and the functions behind it note fields and methods and check what
     extends what.
   - `validateNodeInternal()` checks each call and each member.
3. With no errors, `compileASTToBytecode()` of `pscal-core` takes over.

Error messages go through `reportReaLineError()` and count in
`pascal_semantic_error_count`. They leave out the numbers behind `@`.

## Logical operators

`&&` and `||` look at their right side only when the left side doesn't decide, and give a
`bool` through the VM's `TO_BOOL` instruction.

What the language does is in
[`docs/rea_language_reference.md`](../../docs/rea_language_reference.md); options, tests and
debugging are in [`docs/rea_programmers_guide.md`](../../docs/rea_programmers_guide.md).
