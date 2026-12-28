# Rea Language Specification

### **Introduction and Design Philosophy**

Rea is an object‑oriented front end for the PSCAL virtual machine (VM).  It
balances readability with direct access to the VM's stack‑based runtime,
bridging the gap between the Pascal and C‑Like syntaxes with a concise,
class‑centric language.  The design emphasizes simple, explicit semantics and a
single dispatch model so that compiled programs map cleanly onto PSCAL
bytecode.

### **Lexical Structure**

#### **Comments**

* `//` introduces a single-line comment. When `//` appears between two expressions it acts as the integer-division operator instead.
  Place it at the start of a statement (or after punctuation such as `;` or `{`) to keep the comment form.
* `/* ... */` encloses a multi-line comment.

#### **Identifiers**

Identifiers are case‑sensitive.  They must begin with a letter or `_` and may be
followed by letters, digits, or underscores.

#### **Keywords**

Reserved words may not be used as identifiers.

* **Types:** `int`, `int32`, `int16`, `int8`, `float`, `float32`, `long double`,
  `str`, `bool`, `void`
* **Classes:** `class`, `new`, `extends`, `my`, `myself`, `super`
* **Control flow:** `if`, `else`, `while`, `for`, `do`, `switch`, `case`,
  `default`, `break`, `continue`, `return`
* **Other:** `const`, `#import`

#### **Literals**

* **Integer and floating point:** follow C‑style forms with optional prefixes
  and exponents.  Unsuffixed numbers are 64‑bit signed integers or doubles.
* **Character:** single quotes with C escape sequences, e.g. `'\n'`, `'\x41'`.
* **String:** double quotes with the same escape sequences, e.g. "hello".

### **Data Types**

Rea reuses the VM's primitive types.  By default integers are 64‑bit and floats
are 64‑bit doubles.

| Rea Keyword | VM Type | Description |
| :--- | :--- | :--- |
| `int` | `TYPE_INT64` | 64‑bit signed integer |
| `int32` | `TYPE_INT32` | 32‑bit signed integer |
| `int16` | `TYPE_INT16` | 16‑bit signed integer |
| `int8` | `TYPE_INT8` | 8‑bit signed integer |
| `float` | `TYPE_DOUBLE` | 64‑bit floating point |
| `float32` | `TYPE_FLOAT` | 32‑bit floating point |
| `long double` | `TYPE_LONG_DOUBLE` | Extended precision float |
| `str` | `TYPE_STRING` | Dynamically sized string |
| `bool` | `TYPE_BOOLEAN` | `true` or `false` |
| `void` | `TYPE_VOID` | No value (procedures) |

### **Variables and Constants**

Variables must be declared with a type.  Constants use `const` and require a
compile‑time value.  A constant has its declared type: a `double` one written as
a whole number is a real, and an `int` one with a real value is an error.

```rea
int x;
const int LIMIT = 10;
const double STEP = 1 / 4;   // 0.25
```

### **Expressions and Operators**

Rea supports the common arithmetic and comparison operators `+ - * / // % == != <
<= > >=` plus logical `&&` and `||`, and on integers the bitwise `&`, `|`,
`^`, `<<` and `>>`.  `/` gives a real, also between integers, and `//` divides
whole numbers.  Assignment forms such as `+=` and `-=` are
also available.  Operator precedence mirrors that of C.

### **Statements**

* **Expression statement:** `expr;`
* **Block:** `{ statement* }`
* **`if` / `else`:** standard conditional selection
* **Loops:** `while`, `do … while`, and `for` loops
* **`switch`:** multi‑way branch with `case` and `default`
* **`break` / `continue`:** loop control
* **`return`:** exit a function and optionally yield a value

Rea has no exceptions. `throw` is a compile error: return a value that says what
went wrong, and let the caller test it.

### **Functions and Methods**

Functions declare a return type followed by a name and parameter list.  Methods
follow the same pattern but are nested inside classes.

```rea
int add(int a, int b) { return a + b; }
```

### **Classes and Objects**

* **Definition:** `class Name { field; method() { … } }`
* **Fields:** declared like variables; each instance holds its own copy.
* **Methods:** may access instance members through `my` or `myself`.
* **Constructors:** a method sharing the class name initializes new objects.
* **Instantiation:** `new Name(args)` allocates an object and calls the
  constructor.
* **Inheritance:** `class B extends A { … }` creates a subclass. A class may have at
  most 256 classes above it. One that extends itself, directly or by way of
  others, is an error that names them.
* **`super`:** accesses the parent class constructor or overridden methods.
* **Dispatch:** all non‑static methods are virtual and resolved via per‑class
  V‑tables.

### **Built‑in Routines**

Rea code can call any PSCAL VM built‑in, including I/O (`writeln`, `printf`),
string helpers, math functions, and threading primitives such as `spawn`,
`join`, `mutex`, `lock`, and `unlock`.

Strings are edited with functions that return a new string; positions count
from 1, as in `copy` and `pos`, and are clipped to the string:
`strinsert(s, pos, t)` puts `t` before position `pos`, and
`strdelete(s, pos, n)` removes `n` characters from `pos`. `getenv(name)` reads
an environment variable and `realtimeclock()` gives the time in seconds.

`SystemInfo()` describes the machine as `key=value` lines: the OS and
architecture, CPU counts, kinds and speeds, memory, NUMA nodes and GPUs.
`SystemInfo("cpu.logical")` returns one value as a string, `""` for a key the
machine does not have, so a program can size its work to the machine. The keys
are listed in pscal-core's `docs/pscal_vm_builtins.md`, and
`examples/base/system_info` turns them into a work plan. `--deny sys` refuses
it.

Shared with Pascal, with Free Pascal's names and meanings:

- `pred(x)`, the value before `x` (as `succ` gives the one after); `frac(x)`,
  the fractional part of a real.
- `hexstr(n, digits)` and `binstr(n, digits)`: the low `digits` digits of `n`
  in base 16 (upper case) or 2, zero-padded.
- Bits: `popcnt(n)` (1 bits at `n`'s own width), `swapendian(n)`,
  `roldword(n, k)`/`rordword(n, k)` (rotate; also the `byte`, `word` and
  `qword` forms), `bsfdword(n)`/`bsrdword(n)` (index of the lowest or highest 1
  bit, 255 for 0; same forms).
- `comparestr(a, b)` and `comparetext(a, b)` (the latter ignoring case): a
  negative number, 0 or a positive number as `a` sorts before, equal to or
  after `b`.
- `assert(cond [, message])` ends the program with status 227 and the message
  and line on standard error when `cond` is false.
- A run-time error in a thread ends that thread only: its message is printed and the
  main program goes on, and the program then ends with status 1, not 0, unless it
  calls `halt(n)`. `waitforthread(t)` waits as `join t` does and gives 1 for such a
  thread, otherwise 0.
- Threads: `getcurrentthreadid()` (0 in the main thread), `threadswitch()`, and
  atomic steps on an `int` variable that need no mutex:
  `interlockedincrement(n)`, `interlockeddecrement(n)` (the new value),
  `interlockedexchange(n, v)`, `interlockedexchangeadd(n, d)` (the old value),
  `interlockedcompareexchange(n, v, expected)`, and each with a `64` suffix.

A program's own function of one of these names keeps it.

To change a string variable in place, call its methods: `s.insert(pos, t)`
is `s = strinsert(s, pos, t)` and `s.remove(pos, n)` is
`s = strdelete(s, pos, n)`. They work on a variable, a field or an array
element, and return nothing.

When PSCAL is compiled with SDL support, the same graphics and audio helpers used by Pascal are available to Rea programs. The 3D layer includes `InitGraph3D`, `GLSwapWindow`, `GLSetSwapInterval`, and a collection of fixed-function helpers (`GLClearColor`, `GLClear`, `GLClearDepth`, `GLMatrixMode`, `GLLoadIdentity`, `GLTranslatef`, `GLRotatef`, `GLScalef`, `GLPerspective`, `GLFrustum`, `GLBegin`/`GLEnd`, `GLColor3f`, `GLColor4f`, `GLVertex3f`, `GLNormal3f`, `GLLineWidth`, `GLDepthMask`, `GLDepthFunc`, `GLEnable`, `GLDisable`, `GLCullFace`, `GLShadeModel`, `GLLightfv`, `GLMaterialfv`, `GLMaterialf`, `GLColorMaterial`, `GLBlendFunc`, `GLViewport`, `GLDepthTest`, ...). A short render loop looks like:

```rea
int main() {
  bool vsyncOn = true;
  InitGraph3D(640, 480, "Swap Demo", 24, 8);
  GLViewport(0, 0, 640, 480);
  GLClearDepth(1.0);
  GLDepthTest(true);
  GLDepthFunc('lequal');
  GLDepthMask(true);
  GLSetSwapInterval(1);

  for (int frame = 0; frame < 600; frame = frame + 1) {
    GLClearColor(0.1, 0.1, 0.15, 1.0);
    GLClear();

    GLMatrixMode("modelview");
    GLLoadIdentity();
    GLRotatef(frame * 0.5, 0.0, 1.0, 0.0);

    GLBegin("triangles");
      GLColor3f(1.0, 0.0, 0.0);
      GLVertex3f(0.0, 0.5, 0.0);
      GLColor3f(0.0, 1.0, 0.0);
      GLVertex3f(-0.5, -0.5, 0.0);
      GLColor3f(0.0, 0.0, 1.0);
      GLVertex3f(0.5, -0.5, 0.0);
    GLEnd();

    if (frame > 0 && frame % 120 == 0) {
      vsyncOn = !vsyncOn;
      GLSetSwapInterval(vsyncOn ? 1 : 0);
    }
    GLSwapWindow();
    GraphLoop(1);
  }

  CloseGraph3D();
  return 0;
}
```

The repository includes `Examples/rea/sdl/multibouncingballs_3d`, which expands
this into a full 3D physics demo with per-face colors, depth testing, and
camera controls. `Examples/rea/sdl/landscape` builds on the same helpers to
generate a seeded terrain height field and lets you roam it with `IsKeyDown`
and `GLPerspective` for a first-person view.

### **Limits**

A program that goes beyond one of these gets an error that says so.

* Expressions, statements and functions may stand inside one another as deep as
  the compiler's stack allows: some thousand levels, never more than 12,000
  (`the program is nested too deeply`). Functions declared inside one another
  are limited to 255.
* A class has at most 256 classes above it.
* One array holds at most 16,777,216 elements (268,435,456 when they are of type
  `byte`), arrays inside one another 134,217,728 in all. The size of an array
  declared as `int a[N]` must be a constant.
* A constant expression that overflows 64 bits (`Integer overflow in constant
  expression`) or divides by zero is a compile error.

### **Example**

```rea
class Counter {
  int n;
  void inc() { my.n = my.n + 1; }
  int set(int v) { my.n = v; return my.n; }
}

Counter c = new Counter();
c.set(3);
writeln("c=", c.n);
c.inc();
writeln("c=", c.n);
```

This program demonstrates field updates and virtual method calls on a simple
class.
