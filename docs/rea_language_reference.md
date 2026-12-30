# Rea Language Reference

Rea is a small object-oriented language with C's look: classes with single
inheritance, functions, modules, arrays, strings and threads. It is compiled to
bytecode, which the PSCAL virtual machine (VM) runs.

This page says what the language has and what a program means. For how to build,
run and test, see the [programmer's guide](rea_programmers_guide.md). An example
with its output below it is a whole program: the test suite runs each of them and
compares what it prints.

**Contents:** [Programs](#programs) · [Words and values](#words-and-values) ·
[Types](#types) · [Variables and constants](#variables-and-constants) ·
[Operators](#operators) · [Conversions](#conversions) · [Strings](#strings) ·
[Arrays](#arrays) · [Statements](#statements) · [Functions](#functions) ·
[Classes](#classes) · [Modules](#modules) · [Threads](#threads) ·
[Input and output](#input-and-output) · [Built-in functions](#built-in-functions) ·
[Conditional compilation](#conditional-compilation) · [Errors](#errors) ·
[Limits](#limits) · [What Rea does not have](#what-rea-does-not-have)

## Programs

A program is a file. What stands outside functions and classes runs from top to
bottom:

```rea
str name = "Rea";
writeln("Hello from ", name);
```

```text
Hello from Rea
```

If nothing but declarations stands there, `main()` is called. A program with
statements of its own calls `main` itself, or doesn't.

```rea
int main() {
  writeln("in main");
  return 0;
}
```

```text
in main
```

What `main` returns is not the program's exit status. `halt(n)` ends the program
with status `n`; `return;` outside all functions ends it with status 0. `main` takes
no parameters: `paramcount()` is the number of the command line's arguments and
`paramstr(i)` one of them, from 1 on; `paramstr(0)` is the file the program is in.

Functions, classes and constants may be used above the place where they are
declared. A variable counts from its declaration on.

## Words and values

### Comments

`/* ... */` is a comment and may go over several lines. Comments of this kind do
not nest: the first `*/` ends them.

`//` begins a comment that ends with the line, unless it divides. It divides when
a value stands before it on the same line and what follows reads like an
expression: it begins with a letter, a digit, `_`, `(`, `-`, `+` or `!`, has no two
words side by side and no full stop at its end.

```rea
int x = 17;
writeln(x // 5);
x = x + 1; // this is a comment
writeln(x); // so is this
```

```text
3
18
```

`div` is the same division as `//` and never begins a comment.

### Names

A name begins with a letter or `_` and goes on with letters, digits and `_`.
**Names don't differ by case**: `total`, `Total` and `TOTAL` are the same variable.
This holds for variables, functions, classes, fields, methods, modules and built-in
functions. The words of the language, though, are written in lower case only.

These words cannot be names:

| | |
| :--- | :--- |
| Values | `true` `false` `nil` |
| Declarations | `const` `type` `alias` `class` `extends` `module` `export` `import` |
| Objects | `new` `my` `myself` `super` |
| Statements | `if` `else` `while` `do` `for` `switch` `case` `default` `break` `continue` `return` `try` `catch` `throw` |
| Operators | `div` `mod` `mul` `xor` |
| Threads | `spawn` `join` |

`match`, `static`, `enum` and the names of the [types](#types) are not reserved, but a program is easier
to read when it uses them for nothing else.

### Numbers

`42`, `1_000_000`, `0x1F` and `0b101` are integers; a leading `0` changes nothing
(`017` is 17). An integer has 64 bits; one above `9223372036854775807` is a
`uint64`, up to `18446744073709551615`, and a larger one is an error. `2.5`, `.5`,
`2.` and `1.5e3` are reals. There are no suffixes.

### Characters and strings

`"..."` is a string and `'c'` a character; `'...'` with more than one character in
it is a string too. A `char` variable also takes a string of one character. Both
stay on one line, and strings with nothing between them are one: `"a" "b"` is `"ab"`. These escapes count in both: `\n`
(new line), `\t` (tab), `\r`, `\\`, `\'`, `\"`, `\0`, `\x41` (hexadecimal) and
`\101` (octal). A backslash before anything else stays as it is.

## Types

| Type | Holds | Begins as |
| :--- | :--- | :--- |
| `int`, `int64` | an integer of 64 bits | `0` |
| `int32`, `int16`, `int8` | integers of 32, 16 and 8 bits | `0` |
| `uint64`, `uint32`, `uint16`, `uint8` | the same without a sign | `0` |
| `word`, `byte` | 0 to 65535, 0 to 255 | `0` |
| `float`, `double` | a real of 64 bits | `0.0` |
| `float32` | a real of 32 bits | `0.0` |
| `long double` | the machine's longest real: a `float` on a Mac, more digits on Linux. A number given to one, or calculated with one, has all of them | `0.0` |
| `char` | one byte: a character of ASCII. Others belong in a `str` | `'\0'` |
| `str`, `string` | a string of any length | `""` |
| `bool` | `true` or `false` | `false` |
| `text` | a text file, see [Files](#files) | none yet |
| `mstream` | a block of bytes in memory | an empty one |
| a class | an object of it, or `nil` | `nil` |
| `void` | nothing: the result of a function without one | |

`type alias Name = Type;` gives a type another name:

```rea
type alias Count = int;
Count c = 4;
writeln(c + 1);
```

```text
5
```

An array has no type name of its own, so it cannot have an alias.

`enum` names whole numbers. They count from 0, or go on from the number given, and are
used by the bare name or with that of the enumeration, which is another name for `int`:

```rea
enum Color { RED, GREEN = 5, BLUE }
Color c = BLUE;
writeln(c, Color.RED, GREEN + 1 == BLUE);
switch (c) {
  case RED: writeln("red");
  case BLUE: writeln("blue");
}
```

```text
6 0 true
blue
```

The names are constants, so an array's size can be one of them. `enum { A, B }` needs no
name, an `enum` may stand in a function, and a module can `export` one.

## Variables and constants

A variable is declared with its type. It begins with the value after `=`, or with
the one its type begins as. Several of one type may stand in one declaration.

```rea
int a = 3, b, c = a + 1;
writeln(a, b, c);
```

```text
3 0 4
```

A variable counts from its declaration to the end of its block, a function's
parameter in the whole function, the variable of a `for` in that loop. An inner
block may use a name of an outer one for a variable of its own; one name twice in
the same block is an error. A function sees the variables outside it wherever they
are declared; one that runs before a variable's declaration has run finds the value
of its type.

`const` declares a constant. Its value is known when the program is compiled: it
is made of literals, constants declared above it, `+ - * / // % << >> & | ^` and,
for strings, `+`. The type may be left out.

```rea
const int LIMIT = 10;
const DOUBLE = LIMIT * 2;
const float STEP = 1 / 4;
const int PRIMES[3] = [2, 3, 5];
writeln(DOUBLE, STEP, PRIMES[1]);
```

```text
20 0.250000 3
```

A constant has its declared type, and the value must fit it. Nothing can change
it: assigning to a constant, or passing it to a built-in procedure that changes its
argument, is an error.

## Operators

From the first to be applied to the last; those in one line are applied from left
to right, except for the unary ones, `?:` and the assignments.

| Operators | |
| :--- | :--- |
| `a[i]` `f(x)` `p.x` `x++` `x--` | element, call, member, add or subtract 1 afterwards |
| `-x` `!x` `~x` `++x` `--x` | negative, not, all bits turned over, add or subtract 1 first |
| `*` `/` `//` `div` `%` `mod` | |
| `+` `-` | |
| `<<` `>>` | shift bits |
| `<` `<=` `>` `>=` | |
| `==` `!=` | |
| `&` | bits: and |
| `^` `xor` | bits: exclusive or |
| `\|` | bits: or |
| `&&` | logical and; the right side is evaluated only if the left one is true |
| `\|\|` | logical or; the right side is evaluated only if the left one is false |
| `c ? a : b` | `a` if `c` is true, otherwise `b` |
| `=` `+=` `-=` `*=` `/=` `%=` `<<=` `>>=` `&=` `\|=` `^=` | assignments, whose value is what was assigned |

- `/` always gives a real. `//` and `div` divide integers and drop the fraction, so
  `-7 // 2` is `-3`. `%` and `mod` give the rest, with the sign of the left side.
- Dividing by zero stops the program.
- Integers are computed with 64 bits; a result that needs more stops the program
  with `Integer overflow`.
- `/=` on an integer variable drops the fraction.
- `<`, `>` and the others compare strings character by character. `==` on objects
  asks whether they are the same object, on arrays whether all elements are equal.
- `&&`, `||` and `!` take numbers too, of which 0 is false, and give a `bool`.

```rea
writeln(7 / 2, 7 div 2, -7 div 2, -7 % 3);
writeln(6 & 3, 6 | 3, 6 ^ 3, 1 << 4, !0);
int n = 5;
writeln(n++, n, ++n);
n += 10;
writeln(n > 10 ? "large" : "small", n);
```

```text
3.500000 3 -3 -1
2 7 5 16 true
5 6 7
large 17
```

## Conversions

What an assignment, a parameter or a result does with a value of another type:

| To | From |
| :--- | :--- |
| an integer | another integer; `bool` (0 or 1); `char` (its code); a real, whose fraction is dropped |
| a real | an integer, a `char`, a `bool` |
| `str` | a `char` |
| `char` | a string of one character, a number |
| `bool` | a number: everything but 0 is true |

Anything else, as `int n = "3";`, is a mistake that Rea reports before the program
runs, also in a condition, an operator, an array's index or a call. A number that an
integer type has no room for is cut to its lowest bits.

`int(x)`, `byte(x)`, `float(x)`, `double(x)`, `char(x)` and `bool(x)` convert where
they are called: `int(3.9)` is 3. They read no text. For that there are
`atoi("12")` and `val(s, n, code)`, and the other way round `inttostr(n)`,
`realtostr(x)`, `formatfloat(x, digits)` and `str(n, s)`.

```rea
int8 small = 127;
small++;
writeln(small, int(3.9), round(3.9), atoi("12") + 1);
int n;
int code;
val("12x", n, code);
writeln(n, code);
str s;
str(42, s);
writeln(s + "!");
```

```text
-128 3 4 13
0 3
42!
```

`code` is 0 if the whole string was a number, and otherwise the place where it
stops being one.

## Strings

A string is a value: assigning it copies it. Its characters are Unicode and
**count from 1**: `s[1]` is the first one, and `s[length(s)]` the last. A place
outside the string stops the program. `s[i] = 'x'` changes a character.

`+` joins strings, characters and numbers. The most used functions:

| | |
| :--- | :--- |
| `length(s)` | how many characters it has |
| `copy(s, from, count)` | a part of it |
| `pos(part, s)` | where `part` first stands in it, 0 if nowhere |
| `strinsert(s, at, t)`, `strdelete(s, from, count)` | the string with `t` put in, or a part taken out |
| `s.insert(at, t)`, `s.remove(from, count)` | the same, changing the variable, field or element `s` |
| `trim(s)` | without the blanks at both ends |
| `upcase(c)` | a character in upper case |
| `split(s, by)` | its parts, as an array of strings |
| `stringofchar(c, n)` | `n` times the character `c` |
| `comparestr(a, b)`, `comparetext(a, b)` | negative, 0 or positive as `a` sorts before, equal to or after `b`; `comparetext` ignores case |

A built-in function may be called like a method of a variable, field or element:
`s.length()` is `length(s)`.

```rea
str s = "hello";
s[1] = 'J';
writeln(s, s[5], length(s), copy(s, 2, 3), pos("l", s));
s.insert(6, " world");
writeln(s + "!" + 1);
str parts[] = split("a,b,c", ",");
writeln(length(parts), parts[2]);
```

```text
Jello o 5 ell 3
Jello world!1
3 c
```

## Arrays

The size of an array follows its name. It is a number or a constant that stands
above in the same file, at least 1. **Elements count from 0**, and a place outside
the array stops the program.

```rea
const int SIZE = 3;
int a[SIZE] = [4, 5];
int grid[2][3] = [[1, 2, 3], [4, 5, 6]];
writeln(a[0], a[1], a[2], length(a));
writeln(grid[1][2], length(grid), length(grid[0]));
```

```text
4 5 0 3
6 2 3
```

A list may have fewer values than there is room for, not more. The values may be
any expressions; those of a constant array must be constants.

Without a size the array takes that of what it is given, and `setlength(a, n)`
gives it another one, keeping what stands in it:

```rea
int a[] = [7, 8, 9];
setlength(a, 5);
a[4] = 1;
writeln(length(a), a[0], a[4], low(a), high(a));

int sum(int values[]) {
  int total = 0;
  for (int i = 0; i < length(values); i++) total += values[i];
  return total;
}

int firstOnes(int n)[] {
  int list[];
  setlength(list, n);
  for (int i = 0; i < n; i++) list[i] = i;
  return list;
}

writeln(sum(a), sum([1, 2]), length(firstOnes(4)));
```

```text
5 7 1 0 4
25 3 4
```

An array is a value: assigning it, passing it and returning it copies it. A
function that changes an array it was given changes its copy.

```rea
void clear(int values[]) {
  values[0] = 0;
}

int a[2] = [1, 2];
int b[2] = a;
b[1] = 9;
clear(a);
writeln(a[0], a[1], b[1], a == b);
```

```text
1 2 9 false
```

## Statements

A condition is a `bool`, a number (0 is false) or an object (`nil` is false). A
string is none and stops the program.

`if (c) ... else ...`, `while (c) ...`, `do ... while (c);` and
`for (start; condition; step) ...` are those of C. Each part of a `for` may be
empty, and holds one expression; the first one may declare variables. `break`
leaves a loop, `continue` goes on with its next round. `{ ... }` makes a block of
several statements.

`for (T x : list) ...` goes through an array or the characters of a string. Without
`T` it uses a variable `x` that is there already, and `int row[]` takes the rows of an array
of arrays:

```rea
int grid[2][2] = [[1, 2], [3, 4]];
int sum = 0;
for (int row[] : grid) {
  for (int n : row) sum += n;
}
writeln(sum);
for (char c : "abc") write(c + "-");
writeln();
for (str word : ["one", "two"]) writeln(word);
```

```text
10
a-b-c-
one
two
```

What it goes through is worked out once and copied, so the loop doesn't notice changes to
it, and a change to `x` doesn't reach it.

### switch

```rea
void tell(int n) {
  switch (n) {
    case 1, 2:
      writeln("few");
    case 3:
    case 4:
      writeln("some");
      break;
    default:
      writeln("many");
  }
}

tell(2);
tell(3);
tell(9);
```

```text
few
some
many
```

Unlike C's, a `case` ends where the next one begins, with or without `break`, and
does not run on into it. `case 1, 2:` and `case 3: case 4:` share what follows.
The values may be integers, characters, strings, reals and `bool`s, constants
included. `continue` in a `switch` belongs to the loop around it.

### match

```rea
const int LIMIT = 100;

void look(int n) {
  match n {
    case 0 -> writeln("nothing");
    case LIMIT -> writeln("the limit");
    case v if v < 0 -> writeln("below zero: ", v);
    case v -> {
      writeln("something: ", v);
    }
  }
}

look(0);
look(100);
look(-4);
look(7);
```

```text
nothing
the limit
below zero: -4
something: 7
```

The first `case` that fits runs, and no other. A value or the name of a constant
fits what is equal to it. A name that is no constant fits everything and holds the
value in its case. `if` adds a condition. `default ->` fits what no case did. If
nothing fits, nothing happens.

### try

`throw` ends what is running, function after function, up to a `try` with a `catch` for
the type of what was thrown:

```rea
class Refused {
  str why;
  Refused(str w) { my.why = w; }
}

int parse(str s) {
  if (length(s) == 0) throw "nothing there";
  if (s[1] == '-') throw new Refused("negative");
  if (length(s) > 3) throw 413;
  return atoi(s);
}

for (str s : ["12", "", "-3", "1234"]) {
  try {
    writeln(parse(s));
  } catch (str e) {
    writeln("text: ", e);
  } catch (Refused r) {
    writeln("refused: ", r.why);
  } catch (int code) {
    writeln("code: ", code);
  }
}
throw "the end";
```

```text
12
text: nothing there
refused: negative
code: 413
program.rea:24: Unhandled exception: the end
[exit status 1]
```

- An integer, a real, a `str`, a `char`, a `bool` and an object can be thrown; arrays,
  files and `nil` cannot. All integer types count as one, and so do all reals.
- An object is caught as the class it has at the `throw` and as the classes above that.
- What no `catch` fits goes on to the next `try` around it. If there is none it ends the
  program with a message and exit status 1, in a thread only that thread.
- To pass on what was caught, throw it again: `throw r;`. There is no `finally`, and no
  `catch` for everything.
- What the VM stops a program for, such as a place outside an array or a division by
  zero, is no exception and cannot be caught.

## Functions

```rea
int add(int a, int b = 2) {
  return a + b;
}

void show(str label, int value) {
  writeln(label, ": ", value);
}

show("sum", add(1));
show("sum", add(1, 5));
```

```text
sum: 3
sum: 6
```

- `void` is the result of a function that returns nothing; it may use `return;`.
- Parameters are passed by value. An object is a reference, so a function can
  change the object that it is given.
- A parameter with `= value` may be left out in a call, from the right. The value is
  worked out anew for each such call. It may use what stands outside the function,
  not its other parameters or `my`.
- A function with a result needs a `return value;`; one without any is refused. If it
  comes to its end some other way, it gives `nil`.
- Each function has one definition: there is no overloading. A program's own
  function of the name of a built-in one takes its place.
- A function and a method may have the same name: `area()` is the function,
  `my.area()` and `shape.area()` are the method.

A function may be declared inside another one, inside a method or a block. It counts
from there to the end of that block, and it can use the variables and parameters
around it, in a method also `my`:

```rea
int sumTo(int limit) {
  int total = 0;
  void add(int n) {
    total += n;
  }
  for (int i = 1; i <= limit; i++) add(i);
  return total;
}

writeln(sumTo(4));
```

```text
10
```

Functions that call one another there need `int second(int n);`, a declaration
without a body, above the first call of `second`. Outside other functions the order
makes no difference.

A function with type parameters works for several types:

```rea
T larger<T>(T a, T b) {
  return a > b ? a : b;
}

writeln(larger(3, 4), larger("a", "b"), larger<float>(2.5, 1.5));
```

```text
4 b 2.500000
```

A function is no value: it cannot be put into a variable or passed. An object with
a method does that job.

## Classes

```rea
class Account {
  const int LIMIT = 500;
  str owner;
  int balance = 0;

  Account(str name) {
    my.owner = name;
  }

  bool add(int amount) {
    if (my.balance + amount > LIMIT) return false;
    my.balance += amount;
    return true;
  }
}

Account a = new Account("Ada");
writeln(a.add(300), a.add(300), a.balance, a.owner, Account.LIMIT);
```

```text
true false 300 Ada 500
```

### Fields and constants

A field is declared like a variable. The value after `=` is a constant one, with
which every new object begins; for an array field only `= []` is allowed.

Inside a method `my` (or `myself`) is the object itself: its fields and methods are
`my.balance` and `my.add(5)`, never the bare name.

A constant belongs to the class. Its own methods and those of its subclasses call
it by its name alone, everybody else `Account.LIMIT` or `a.LIMIT`. A class has no
array constants: declare those outside it, or make the array `static`.

What is `static` belongs to the class too, but can change. A static function has no
object, so no `my`:

```rea
class Ticket {
  static int count = 0;
  static const int LAST = 99;
  int number;

  Ticket() {
    count++;
    my.number = count;
  }

  static int left() {
    return LAST - count;
  }
}

Ticket a = new Ticket();
Ticket b = new Ticket();
writeln(b.number, Ticket.count, Ticket.left());
```

```text
2 2 97
```

The methods of the class and of its subclasses use the bare name, everybody else that of
the class: `Ticket.count`, not `a.count`. A static variable may be an array.

Everything in a class can be used from everywhere: there are no private members.

### Objects

`new Account("Ada")` makes an object and calls the constructor, the method with the
class's name. It is written without a result type (`void` is allowed too). A class
without one is made with `new Point` or `new Point()`. Fields can be given values
on the spot:

```rea
class Point {
  int x;
  int y = 1;
}

Point p = new Point { x: 3 };
Point q = p;
q.y = 7;
writeln(p.x, p.y, p == q);

Point none;
writeln(none == nil);
writeln(none.x);
```

```text
3 7 true
true
program.rea:13: VM Error: Cannot access field on a nil pointer.
[exit status 1]
```

A variable of a class holds a reference: after `q = p` both are the same object.
Until it is given an object it is `nil`, and using a field or method of `nil` stops
the program.

**Objects are not freed by themselves.** An object stays in memory until the program
calls `dispose(p)` or ends. After `dispose(p)` every variable that referred to the
object is `nil`. A field or an array's element that referred to it isn't changed, and
using it is a run-time error. A program that makes objects in a long loop has to dispose
of them.

```rea
class Node {
  int value;
  Node next;
}

Node first = new Node { value: 1 };
Node same = first;
dispose(first);
writeln(first == nil, same == nil);
```

```text
true true
```

### Inheritance

```rea
class Animal {
  str name;
  str sound = "...";

  Animal(str n) {
    my.name = n;
  }

  str kind() {
    return "animal";
  }

  void speak() {
    writeln(my.name, " the ", my.kind(), " says ", my.sound);
  }
}

class Dog extends Animal {
  str sound = "woof";

  Dog(str n) {
    super(n);
  }

  str kind() {
    return "dog and " + super.kind();
  }
}

Animal a = new Dog("Rex");
a.speak();
```

```text
Rex the dog and animal says woof
```

- A class extends one other class and has all its fields, constants and methods.
- Which method runs depends on the object, not on the variable's type. A method
  that takes the place of the parent's has the same parameters and the same result.
- `super.kind()` calls the parent's method. `super(...)` calls its constructor; it
  is not called otherwise, and a class doesn't inherit it.
- A field may be declared again with the same type to begin with another value, as
  `sound` does here. It stays one field.
- An object of a subclass may stand wherever one of its parent is expected.

A class has no type parameters.

## Modules

A module is a file with a name for what it offers. What it marks with `export` can
be used by a program that imports it, everything else is its own.

```rea
// shapes.rea
module Shapes {
  export const float PI = 3.14159;
  export int count = 0;

  export class Circle {
    float radius;
  }

  float square(float x) {
    return x * x;
  }

  export float area(Circle c) {
    count++;
    return PI * square(c.radius);
  }
}
```

```rea
#import "shapes.rea";

Circle c = new Circle { radius: 2 };
writeln(Shapes.area(c), Shapes.count);
writeln(area(c), count);
```

```text
12.566360 1
12.566360 2
```

- An exported function, variable or constant is `Shapes.area` or, as long as no
  other name is in the way, just `area`. A class, an `enum` or a type alias is named
  without the module.
- After `#import "shapes.rea" as S;` the program writes `S.area`, and `area` alone
  doesn't mean it any more. Classes and type aliases keep their bare names: `Circle`.
  `import` without the `#` is the same as with it.
- An exported variable can be read and changed from outside, a constant only read.
- The path is looked up beside the importing file, in the working directory, in the
  directories of `$REA_IMPORT_PATH` (with `:` between them) and in Rea's own library,
  which has `crt`, `datetime`, `strings` and others.
- A module is loaded once, whoever imports it. Its statements run then, in the order
  in which they stand and before those of the program. Modules cannot import one
  another in a circle.
- A name that two imported modules export has to be written with the module's name.
- A module sees what it declares and what it imports, nothing of the program that
  imports it. Its functions, variables and constants cannot get into the way of the
  program's. Classes and type aliases are different: a program has one of each
  name, in all its files together, private ones included.

A file holds one module. Other things may stand beside it, for example a `main()`
that tries it out:

```rea
module Greeter {
  export str greet(str name) {
    return "Hello, " + name;
  }
}

int main() {
  writeln(greet("you"));
  return 0;
}
```

```text
Hello, you
```

When such a file is imported, its `main()` isn't called, and what stands beside the
module is seen only in that file.

## Threads

`spawn f(x)` calls a function or an object's method in a thread of its own and gives
the thread's number; `join t` waits until it has ended. **The program doesn't wait
for its threads at its end: `join` them.**

```rea
int total = 0;
int guard = mutex();

void add(int n) {
  for (int i = 0; i < n; i++) {
    lock(guard);
    total++;
    unlock(guard);
  }
}

int a = spawn add(1000);
int b = spawn add(2000);
join a;
join b;
writeln(total);
```

```text
3000
```

Threads share the variables outside functions and all objects. Two threads that
change the same one need a mutex: `mutex()` makes one, `lock(m)` waits for it and
takes it, `unlock(m)` gives it back, `destroy(m)` ends it. A thread can lock one
from `rcmutex()` several times. `interlockedincrement(n)`, `interlockeddecrement(n)`,
`interlockedexchange(n, v)`, `interlockedexchangeadd(n, d)` and
`interlockedcompareexchange(n, v, expected)` change an `int` variable in one step
without a mutex.

A run-time error in a thread ends that thread only: its message is printed, the
program goes on, and ends with status 1 unless it calls `halt(n)`.
`waitforthread(t)` waits like `join` and gives 1 for such a thread, otherwise 0.
`getcurrentthreadid()` is 0 in the program's first thread.

## Input and output

`write(...)` prints its arguments, `writeln(...)` a new line behind them. Rea puts a
blank between two arguments, but not

- next to a blank or a line's end that stands there already,
- behind an argument that ends with one of `= , . ; : ? ! - ) ] } > " ' ( [ {`,
- in front of one that begins with one of `, . ; : ) ] } ! ?`,
- behind an empty string.

`value:width` prints at least that many characters, blanks first, and
`value:width:digits` a real with so many digits after the point. A real has six
without it.

```rea
writeln("x=", 3, "and y =", 4, "(", 5, ")");
writeln(42:6, 3.14159:0:2, 3.14159:8:3, true, 'c');
printf("%d|%5d|%-5d|%05.1f|%s|%x\n", 7, 7, 7, 2.5, "text", 255);
```

```text
x=3 and y =4 (5)
    42 3.14   3.142 true c
7|    7|7    |002.5|text|ff
```

`printf` has C's formats and adds no line's end by itself. `writeln(stderr, ...)`
prints to the standard error.

`readln(s)` reads a line into a string, blanks included. `readln(a, b)` reads
numbers from a line and drops the rest of it; `read(a)` leaves the rest for the next
one. `eof()` is true at the end of the input.

### Files

```rea
text f;
assign(f, "notes.txt");
rewrite(f);
writeln(f, "first");
writeln(f, "second");
close(f);

append(f);
writeln(f, "third");
close(f);

reset(f);
str line;
while (!eof(f)) {
  readln(f, line);
  write("[", line, "]");
}
close(f);
writeln();

assign(f, "missing.txt");
reset(f);
writeln("error ", ioresult());
```

```text
[first][second][third]
error 2
```

`assign` names the file; `rewrite` begins it anew, `append` goes on at its end and
`reset` reads it from its beginning. A file that cannot be opened doesn't stop the
program: `ioresult()` gives the number of the last error, 0 if there was none, and
forgets it. `fileexists(name)`, `erase(f)` and `rename(f, name)` do what they say.

## Built-in functions

Rea has the VM's built-in functions. The complete list with all parameters is in
[pscal-core's `docs/pscal_vm_builtins.md`](https://github.com/emkey1/pscal-core/blob/main/docs/pscal_vm_builtins.md);
`rea --dump-ext-builtins` prints the optional ones that a build has. A few groups:

| | |
| :--- | :--- |
| Numbers | `abs` `sqr` `sqrt` `power` `exp` `ln` `sin` `cos` `tan` `arctan` `round` `trunc` `ceil` `floor` `frac` `min` `max` `odd` `succ` `pred` `random(n)` `randomize()` |
| Characters | `ord(c)` `chr(n)` `upcase(c)` |
| Numbers as text | `inttostr` `realtostr` `formatfloat(x, digits)` `hexstr(n, digits)` `binstr(n, digits)` `atoi` `val` `str` |
| Bits | `popcnt(n)`, `swapendian(n)`, `roldword(n, k)` and `rordword(n, k)`, `bsfdword(n)` and `bsrdword(n)` (the lowest and highest bit that is 1, 255 for 0); the last four also for `byte`, `word` and `qword` |
| Program | `halt(n)`, `assert(condition, message)` (ends with status 227 if it is false), `paramcount()`, `paramstr(i)`, `getenv(name)`, `delay(ms)`, `realtimeclock()` |
| Terminal | `clrscr()` `gotoxy(x, y)` `textcolor(n)` `readkey()` `keypressed()` |
| Machine | `SystemInfo()` describes the machine as `key=value` lines and `SystemInfo("cpu.logical")` gives one value |
| Web | `httpsession()`, `httprequest(session, method, url, body, out)` and the other `http...` functions, in a build with curl |
| JSON, SQLite | the `yyjson...` and `sqlite...` functions, in a build that has them |

`--deny` on the command line refuses groups of them, see the
[programmer's guide](rea_programmers_guide.md#14-running-rea-programs).

In a build with SDL there are the graphics, sound and OpenGL functions that Pascal
has too (`initgraph`, `putpixel`, `fillcircle`, `loadsound`, `initgraph3d`,
`glbegin` ...). A program that draws a triangle in turn:

```rea
int main() {
  InitGraph3D(640, 480, "Triangle", 24, 8);
  GLViewport(0, 0, 640, 480);
  GLClearDepth(1.0);
  GLDepthTest(true);
  GLSetSwapInterval(1);

  for (int frame = 0; frame < 600; frame++) {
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
    GLSwapWindow();
    GraphLoop(1);
  }

  CloseGraph3D();
  return 0;
}
```

`examples/sdl/multibouncingballs_3d` and `examples/sdl/landscape` are whole programs
of this kind.

## Conditional compilation

Lines between `#ifdef NAME` and `#endif` count only if `NAME` is defined, those after
`#ifndef NAME` only if it isn't; `#else` and `#elif NAME` work as in C. Rea defines
`SDL_ENABLED` in a build with SDL and nothing else; a program cannot define names.
There is no `#if` and no `#define`.

```rea
#ifdef SDL_ENABLED
writeln("graphics");
#else
writeln("text only");
#endif
```

## Errors

What is wrong with a program's text is said before any of it runs, with file and
line, and nothing runs then. What goes wrong while it runs stops it with a message
and exit status 1:

```rea
int a[3];
writeln("before");
for (int i = 0; i < 4; i++) a[i] = i;
writeln("after");
```

```text
before
program.rea:3: Index 3 out of bounds [0..2] in dimension 1.
[exit status 1]
```

`trace on` in a comment, as in `// trace on`, prints the VM's first instructions while
the program runs.

## Limits

A program that goes beyond one of these gets an error that says so.

- Expressions, statements and functions may stand inside one another as deep as the
  compiler's stack allows: some thousand levels, never more than 12,000
  (`the program is nested too deeply`). Functions declared inside one another are
  limited to 255.
- A class has at most 256 classes above it.
- One array holds at most 16,777,216 elements (268,435,456 of type `byte`), arrays
  inside one another 134,217,728 in all.

## What Rea does not have

- `finally`, and a `catch` for the VM's own errors.
- Private members, interfaces, abstract classes, records without a class.
- Overloading, functions as values, closures, type parameters for classes, named or
  variable arguments.
- Pointers and reference parameters: use an object.
- The operator `//=`: `//` begins a comment there.
