# Rea Overview

Rea is a small language with classes and a C-like syntax. A program is a text file;
the `rea` command compiles it to bytecode for the PSCAL virtual machine and runs it.
This page says what the language has and how it works inside. The other pages:

- [`rea_language_reference.md`](rea_language_reference.md): the whole language, with
  examples that are run by the tests
- [`rea_programmers_guide.md`](rea_programmers_guide.md): building, running, testing
  and finding errors, and how to work on the front end
- [`rea_tutorial.md`](rea_tutorial.md): a graphics program, explained part by part

## The language

```rea
class Counter {
  int n = 0;

  void inc() {
    my.n++;
  }

  int set(int v) {
    my.n = v;
    return my.n;
  }
}

Counter c = new Counter();
c.set(3);
writeln("c=", c.n);
c.inc();
writeln("c=", c.n);
```

```text
c=3
c=4
```

- **Types.** Variables, parameters, fields and results have a declared type: whole
  numbers of 8 to 64 bits, `float` with 64 bits, `str`, `char`, `bool`, arrays, files,
  memory streams and classes.
- **Classes** have fields, methods, constants and a constructor. A class may extend one
  other class; which method runs depends on the object, not on the variable. `my` (or
  `myself`) is the object itself, `super` the parent.
- **Functions** may have default values and type parameters, and may stand inside other
  functions. There is no overloading.
- **Statements** are those of C, with `match` for choosing by value or condition.
- **Modules** put exported functions, variables, constants and classes under one name,
  in files that a program imports with `#import`.
- **Threads** come with the language: `spawn`, `join` and mutexes.
- **Built-in functions** of the virtual machine do input and output, mathematics,
  strings, files, dates, processes, HTTP, JSON and SQLite, and graphics where the build
  has SDL.

Objects stay in memory until the program calls `dispose` or ends. Names don't depend on
upper and lower case, but for the names of types.

## How a program is compiled

1. The lexer and a recursive-descent parser turn the source into a tree of the kind
   that all PSCAL front ends share. There is no translation into another language.
2. The semantic pass loads the imported modules, finds what each name means, and
   refuses unknown names, wrong numbers of arguments and members that a class doesn't
   have.
3. The compiler in [`pscal-core`](https://github.com/emkey1/pscal-core) turns the tree
   into bytecode, which is kept in `~/.pscal/bc_cache` until a source file changes.
4. The virtual machine checks the bytecode, joins common runs of instructions into
   single ones and runs it. With `--native` or `--build` the program is translated to C
   and compiled instead.

Every class has a table of its methods. An object carries a pointer to the table of the
class it was made from, which is how a call finds the method of an extending class.

`--dump-ast-json`, `--dump-bytecode` and `--explore=FILE` show the steps for a program.

### The Name

Rea (pronounced like the English word "Area" without the leading A) was my best friend, wife and near 
constant companion for twenty five plus years.  She passed in January of 2021 from complications related 
to Creutzfeldt-Jakob Disease (CJD), an increadily rare degenerative brain disease that strikes about 
four hundred people a year in the US, roughly one in a million.

If you find this code useful, please consider a donation to the CJD foundation in her name (Rea Simpson).
