<p align="center"><img src="media/logo.png" width="200" alt="The Hydrogen logo: a salamander in the shape of a C, eating two pluses"></p>

# Hydrogen

A strict, deterministic gatekeeper for C and C++ header guards and macro
hygiene. It reads bytes, never guesses, and claims only what the bytes show:
when it cannot judge something exactly, it refuses with exit 2 instead of
reporting a finding that might be false. Every run is sealed with a SHA-256
receipt.

- C++23, built with GCC or Clang.
- No link-time dependencies: the C++ standard library and the operating
  system's own calls (on Windows, WinHTTP for `hydrogen update` and shell32
  for the command line in UTF-16). No LLVM, no Clang AST, no JSON or crypto
  library, no language model. Given a build (`--build`), it runs your own
  compiler (and, with `--tidy`, clang-tidy) as a separate program and
  holds every fix to what it says.
- MIT licensed (LICENSE). Made by [Undefinden](https://undefinden.com);
  releases are at
  [github.com/Undefinden/Hydrogen](https://github.com/Undefinden/Hydrogen/releases).

## Download

Each is one file on the
[latest release](https://github.com/Undefinden/Hydrogen/releases/latest),
with nothing to install: run it from a terminal.

- **Windows (x64)**: `hydrogen-windows-x86_64.exe`. It is not code-signed, so
  Windows may warn before it first runs.
- **Linux (x86-64)**: `hydrogen-linux-x86_64`. It needs no library from the
  system. Make it executable first: `chmod +x hydrogen-linux-x86_64`.
- **macOS 15 or newer (Apple silicon)**: `hydrogen-macos`. Apple has not
  notarized it, so macOS may block it when it comes from a browser. To allow
  it, and make it executable:

  ```sh
  xattr -d com.apple.quarantine hydrogen-macos
  chmod +x hydrogen-macos
  ```

- **Anything else**, Intel Macs included: build it from source, as in
  [Building and testing](#building-and-testing).

To check a download, compare its SHA-256 with the `.sha256` file beside it:
`Get-FileHash <file>` on Windows, `sha256sum <file>` on Linux,
`shasum -a 256 <file>` on macOS. `hydrogen update` works on Windows only;
elsewhere, download the new release.

`hydrogen check` needs nothing else. `hydrogen repair` and `--build` use your
own GCC or Clang.

## Seen working

Recorded from a Windows terminal, in real time, nothing cut. The videos are in
[media](media).

**`hydrogen check`** ([video, 33 s](media/check.mp4)). Two macros give wrong
answers, 7 and 12. Hydrogen shows each fix and asks; the same program then
gives 4 and 16.

![hydrogen check finds two unsafe macros, shows each fix and writes them when accepted](media/check.png)

**`hydrogen repair`** ([video, 40 s](media/repair.mp4)). Three mistakes stop
the compiler. Each is repaired, the program builds and runs, and
`hydrogen undo` puts the file back.

![hydrogen repair ends with 3 errors before and 0 after](media/repair.png)

**The test suite** ([video, 5 min 2 s](media/tests.mp4)). Every test of the
GCC build, 62 of 62 passed.

![ctest reports 100% tests passed out of 62](media/tests.png)

## Commands

```
hydrogen check <path> [--no-input | --prompt] [--all-branches]
               [--build <compile_commands> [--tidy[=<clang-tidy>]]] [--disable <RULE>]...
hydrogen repair <dir> --build <compile_commands> [--fix | --fix=best | --no-input | --prompt]
                [--export-fixes=<file>] [--candidates=<n>] [--max-rounds=<n>]
hydrogen undo <dir>
hydrogen verify <receipt>
hydrogen update [--check]
hydrogen rules
hydrogen version
```

`check` takes a file or a directory. A directory is walked in byte order of
its paths, without following links and without entering `.git` or
`.hydrogen-undo` (repair's backup of the originals); files are
chosen by extension (headers `.h .hh .hpp .hxx .h++`; sources `.c .cc .cpp
.cxx .c++ .ixx .cppm`; included pieces `.inl .ipp .tpp .tcc`).

## Exit codes

| code | meaning |
|---|---|
| 0 | clean: every check passed |
| 1 | there were findings, and every one was fixed by an accepted change |
| 2 | refused, unproven, or a finding left unresolved |
| 3 | an I/O error, or a usage error |

## Rules

| rule | name | what it finds | fix |
|---|---|---|---|
| HG001 | missing-guard | a header with no `#pragma once` anywhere and no `#ifndef X` / `#define X` pair anywhere | none: whether a header may be included twice is its writer's to say (see below) |
| HG002 | reserved-guard-name | an include guard (`#ifndef X` outside every conditional, whose first directive is `#define X` with nothing or `1` after it) named with `_` and a capital, or with `__` | none: other files may name it |
| HM001 | unparenthesized-parameter | a macro parameter beside an operator that can only be an expression's: `+ - / % << <= >= == != ^ \| \|\| ! ? <=>` and their alternative spellings | parentheses round each |
| HM002 | unparenthesized-expression | a replacement list that is a whole expression with one of those operators outside every parenthesis | parentheses round the list |
| HM003 | incompatible-redefinition | a macro defined twice outside every conditional, with no `#undef` between, the two not identical as [cpp.replace] defines it | none: which is meant is the writer's choice |
| HP001 | extra-directive-tokens | tokens after `#else`, `#endif`, or the name of `#ifdef`, `#ifndef`, `#undef` | a comment round them, `#endif /* X */` (none when they hold `*/`, run onto another line, or would make a `hydrogen:` marker) |
| HP002 | missing-final-newline | a file that is not empty and does not end in a newline | the file's own newline (none after a final backslash, even with spaces after it: that would be a line splice) |
| HP003 | stringize-without-parameter | `#` in a function-like macro not followed by a parameter ([cpp.stringize]) | none |
| HP004 | concat-at-edge | `##` first or last in a replacement list ([cpp.concat]) | none |
| HP005 | va-args-outside-variadic | `__VA_ARGS__` in a macro that takes no `...` | none |
| HP006 | duplicate-parameter | a macro parameter named twice | none |
| HP007 | empty-condition | `#if` with no condition; `#ifdef`, `#ifndef` or `#undef` with no name | none |
| HP008 | unknown-directive | `#name` that is no directive of the standard, nor of GCC, Clang or MSVC | none: Hydrogen never guesses a spelling |
| HP009 | reserved-macro-name | `#define` or `#undef` of `defined`, a `__has_` operator, or a predefined macro | none |
| HL001 | splice-with-white-space | a backslash, then spaces or tabs, then a newline, outside comments and raw strings: a line splice in C++23 (P2223), GCC and Clang, but not in every compiler | the white space taken out, which keeps what the standard says |
| HL002 | continued-line-comment | a `//` comment ending in a line splice: the next line is comment too | none: whether the next line was meant as code is the writer's to say |
| HL003 | nested-comment-opener | `/*` inside a block comment, which ends at the first `*/` | none |
| HL004 | mixed-newlines | more than one kind of newline (LF, CR LF, lone CR) in a file | each to the kind most of them are (the first kind in the file, on a tie); none when one to change is inside a raw string, whose bytes are its value |
| HL005 | trigraph | `??=` and the eight others outside raw strings: C before C23 replaces them, C++17 and later do not | none |
| HL006 | invalid-utf8 | bytes that are not UTF-8 (overlong forms, surrogates, past U+10FFFF, cut short) | none: the encoding meant is not in the bytes |
| HL007 | misplaced-bom | a UTF-8 byte order mark after the first byte | none |
| HT001 | shared-guard | one include guard round all of two headers that are not byte-identical copies: whichever is included second comes out empty | none: which to rename, and to what, is the writer's to say |
| HT002 | include-case | `#include "x.h"` naming a file in the tree in another case than it has (resolved from the includer's directory, part by part) | the path in the file's own case; none when two files match, or when the path as written names another file in the tree |
| HT003 | include-backslash | `#include "a\b.h"` | `\` made `/`, with HT002's case fix as one finding when both apply; none when the file is not found or a part is empty |
| HC001 | compiler-error | with `--build`: an error from GCC or Clang in a checked file | a repair from the list below, labelled a repair and asked about alone; otherwise none |
| HC002 | compiler-warning | with `--build`: a warning that carries a fix-it of its own (a fix-it on a note is one of several alternatives, and is not taken) | the compiler's fix-it, only when every unit compiles, and only if every object stays byte-identical |
| HX001 | tidy | with `--build --tidy`: a clang-tidy check's diagnostic that carries its own replacements | clang-tidy's replacements, only when every unit compiles and clang-tidy read every unit without an error, and only if every object stays byte-identical |

A header meant to be included more than once says so with a comment holding
`hydrogen: no-guard`. HM001 and HM002 on one macro are one finding with one
fix. HP003 to HP009 are judged by default only where a directive always
takes effect -- outside every conditional but an include guard. With
`--all-branches` they are judged in every group that may be taken too,
which is all but those that say they never are: `#if 0`, `#elif 0`, and the
groups after one opened by a literal `1`. It is off by default because a
group may be meant for one compiler alone. But it finds real defects: MinGW-w64's
`xmltrnsf.h` has `#define__MIDL_...` (a missing space) inside
`#ifndef __MIDL_...`. That is a latent bug, not a deliberate one: it is
masked only because `wbemdisp.h`, included first, defines the macro, so the
group is skipped in every build that includes the two in that order.

HT004 (a header with both `#pragma once` and an include guard) was
considered and left out: the two together are a common, deliberate
belt-and-braces idiom, and no compiler treats them differently from either
alone. A rule that reported them would be noise, not a defect.

Every fix is exact, and is checked three ways before it is written:
- **again:** every file is analysed again, the tree rules with them over
  the changed tree, and each must have exactly the findings it had, less
  the ones fixed;
- **shape:** each fix makes only what its rule makes: parentheses for HM001
  and HM002, a comment's two ends for HP001, one newline at the end for
  HP002, white space taken out after a backslash for HL001, newlines
  replaced all by one kind for HL004, an `#include` path replaced by one as
  long differing only in case (HT002) or `\` made `/` (HT003). No fix makes
  or breaks a trigraph: such a fix is not offered, and the shape check
  refuses one;
- **structure:** the file is lexed before and after, and must keep the same
  directives, of the same kinds, on the same lines, the same code tokens and
  markers, and in each directive the same tokens, compared after line splices
  are taken out. The only exceptions are parentheses added to a `#define`,
  trailing tokens taken out of `#else`, `#endif`, `#ifdef`, `#ifndef` and
  `#undef`, and an `#include` path in another case or with slashes.

Any of the three failing refuses the run. Nothing is written until every
accepted fix in every file has passed all three; then each changed file is
written atomically. A refusal leaves every file as it was.
Three decisions keep fixes from changing correct code:
- **HG001 has no fix.** It once offered `#pragma once`, until libstdc++
  showed why not: `bits/stdexcept_throw.h` is included more than once on
  purpose, and guarding it stops C++26 compiling. The finding stays true (the
  header has no guard); what to do about it is the writer's call.
- **No HM fix for a macro defined more than once in the file.** Its
  definitions must stay identical ([cpp.replace]); parenthesizing one alone
  would make them an incompatible redefinition. This also leaves alone
  alternative definitions under `#if`/`#else`, which is a fix withheld, never
  a wrong one.
- **HM002's parenthesis gets a space before it** when the list touches an
  object-like macro's name: `#define S"a"+b` becomes `#define S ("a"+b)`,
  since `S(` would make it function-like.

## Which compile-time errors, and which not

On its own, Hydrogen reads translation phases 1 to 4 -- bytes, line
splices, comments, tokens, directives -- and nothing after them. So it
judges what those phases decide alone, without expanding a macro, evaluating
an `#if`, reading an `#include`, or knowing whether a `.h` is C or C++.
Everything past phase 4 needs a compiler's front end: a missing semicolon,
an undeclared name, a type that does not convert, an overload that does not
resolve, a template that does not instantiate. Hydrogen does not have a
front end and will not guess at one. With `--build` it asks the compiler
that reports those errors (see Building with the compiler), and `repair`
repairs them (see Repairing compile errors).

What the HP rules' cases do under GCC 16.2 and Clang 23.1, as C17 and as
C++23 (checked with `-fsyntax-only`):

| rule | GCC, C and C++ | Clang, C and C++ |
|---|---|---|
| HP001 | warning (and none after the fix) | warning (and none after the fix) |
| HP002 | nothing: C requires the newline, but neither compiler says so | nothing |
| HP003, HP004, HP006, HP007, HP008 | error | error |
| HP005 | warning | nothing: the standard forbids it, Clang takes it |
| HP009 | error for `defined`; warning for a predefined macro or `__has_` operator | the same |

HP001's fix leaves GCC's preprocessed output (`-E -P`) byte for byte as it
was: the compiler sees no difference.

Not taken in, and why:
- unbalanced `#if`/`#endif`: refused, since where the missing one belongs
  has more than one answer;
- `#elif` with nothing after it: whether that is an error in a skipped group
  differs between compilers and versions;
- `__VA_OPT__` outside a variadic macro, or after `#`: an identifier like any
  other in C before C23, so the verdict would depend on the language;
- a pasted token that is not valid (`a ## +`): known only on expansion;
- GNU named variadic macros (`args...`): outside the standard; HP003 and
  HP005 say nothing about them.

## Repairing compile errors

```
hydrogen repair <dir> --build <compile_commands> [--fix | --fix=best | --no-input | --prompt]
                [--export-fixes=<file>] [--candidates=<n>] [--max-rounds=<n>]
hydrogen undo <dir>
```

`check --build` holds fixes to the compiler. `repair` goes after the
compiler's errors themselves, and no list of errors is fixed in advance. It
takes the errors in the order the compiler gives them. Each one is
classified by its message, with names and numbers taken out (`'_' was not
declared in this scope`), and every class is handled the same way.

1. **Candidates.** Every source of a possible repair is asked, best first:
   - the error's own fix-it;
   - each note's fix-it;
   - a name the message quotes, put in place of the name at the error;
   - `#include` of a header the compiler names;
   - `#include` of a header in the tree that declares the name;
   - `#include <h>` of a toolchain header that declares it, from the
     compiler's own `-E -v` include directories;
   - a name of the tree within a small edit distance, or a file of the tree
     for a header that is not found;
   - one token put in, taken out or swapped at the error, including any
     punctuator the diagnostic quotes.

   No source is trusted.
2. **Verification.** Each candidate is put in the shadow tree, and every
   unit that reads its file is compiled again. A candidate holds only if all
   of these are true:
   - its error is gone;
   - no error is new before it (positions carried through the edit);
   - any new error is after it, where a fix lets the compiler read on, or
     in a file that includes the header it changes;
   - every unit that compiled at the start still compiles, to a
     byte-identical object.
3. **Choice.** Candidates that hold are ranked by errors left, then
   warnings added, then source, then size. One exception: a wrong token can
   make a compiler stop early and report less, so a token Hydrogen guessed
   that shows new errors comes last when the compiler has a fix of its own
   that shows none. The best is taken only when it is
   unambiguous. That means every other candidate as good gives the same
   tokens, or the best is the compiler's own suggestion and the rest are
   Hydrogen's guesses. Two different repairs that hold equally well are
   *ambiguous*: Hydrogen shows both and does not choose.
4. **The loop.** A taken repair stays in the shadow tree, and the next error
   is taken up. Once no errors are left, or none left can be repaired, every
   unit is compiled once more under the same object rule. Only then are the
   files written, each atomically. The originals are kept in
   `.hydrogen-undo/`.

Each repair is shown the way clang-tidy shows a diagnostic and its fix-it:

```
src/main.cpp:14:14: error: request for member 'x' in 'p', which is of pointer type 'Point*' (maybe you meant to use '->' ?) [repair 5]
   14 |     return p.x + helper(p->y);
      |              ^
src/main.cpp:14:14: note: 13 candidates tried, 1 held; each keeps every unit that compiled byte-identical
src/main.cpp:14:13: note: [1] token: '.' made '->', as quoted; errors 2 -> 1, warnings +0 [hydrogen-repair-token]
   14 |     return p.x + helper(p->y);
      |             ^
      |             ->
yes  no  undo  diff  why  list  help | accept all  finish  quit
repair>
```

**Modes:**
- **Asking** (a terminal, or `--prompt`): each repair is asked about, with
  the commands below.
- `--fix`: takes every unambiguous repair, as clang-tidy's `--fix` takes its
  fixes. It leaves ambiguous repairs alone, and token edits that leave as
  many errors.
- `--fix=best`: also takes the best of an ambiguous repair, recorded as
  `best`.
- `--no-input`, or no terminal: shows and tries everything, and takes
  nothing.
- `--export-fixes=<file>`: writes what is written, or with nothing taken,
  the repair each unambiguous error would take, as clang-tidy's
  `--export-fixes` document. `clang-apply-replacements` applies it.

| command | effect |
|---|---|
| `yes`, `y` | take the repair shown; refused when it is ambiguous |
| `no`, `n` | leave this error |
| `pick N` | take candidate N |
| `undo` | take back the last repair taken (the copy is compiled again); again for the one before |
| `accept all` | take every unambiguous repair from here; ambiguous ones are still asked |
| `diff` | every candidate as a unified diff |
| `why` | what was tried, why each refused candidate was refused, fix-its uncut |
| `list` | the decisions so far |
| `finish` | stop asking; the tree is checked, then `write` is asked for |
| `quit` | write nothing; asked twice when repairs were taken |
| `help`, `?` | the commands |

**Input rules:**
- Spaces round a command and case don't matter, and nothing else is
  guessed.
- No prefixes are accepted.
- A number alone does nothing, and says to type `pick N`.
- An empty line does nothing.
- The end of input is `quit`.
- Files are written only after the word `write`, typed alone once the loop
  ends. `yes` is not `write`.

**Undo:** `hydrogen undo <dir>` puts the files of the last repair back. It
checks every file first. If one was changed since the repair wrote it, or
its backup is not the original, nothing is put back. It also removes the
repair's receipt, when the receipt is still the one the repair wrote.

**Limits:**
- A repair is a change the compiler accepts, not a proof of what the code
  was meant to do. That is why repairs that differ are never chosen
  between, and why repairs are asked about by default.
- The toolchain index is lexical. For a name declared in a header shared by
  many public ones (`std::sort`, `std::unique_ptr`), the header tried may
  not be the right one. It then fails verification, unless the compiler
  names the header in a note, as GCC does for most standard names.
- Errors the compiler gives no place for, and errors outside the tree, are
  counted but not repaired.

## Building with the compiler

```
hydrogen check <dir> --build <compile_commands.json, or the directory holding it>
```

With a compilation database (CMake writes one with
`-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`), Hydrogen runs the project's own
compiler, GCC or Clang, and holds every fix in the run to it:

1. **A shadow tree.** The checked directory is copied to a temporary one
   (not `.git`, not links, not the build directory when it is inside; at
   most 2 GiB). Every unit of the database whose source is in the directory
   is compiled there, as the database says, with these changes:
   - paths into the directory are moved to the copy;
   - the object and dependency files are Hydrogen's;
   - `-g0`, so line and column tables do not count;
   - `-Wno-error`, so a warning made an error still gives an object;
   - the compiler's machine-readable fix-its, and no colour;
   - for Clang on Windows, `-mno-incremental-linker-compatible`, since
     without it the object carries a time stamp;
   - `SOURCE_DATE_EPOCH` fixed and `LC_ALL=C`.

   The compiler is started directly, with no shell, units in parallel.
2. **Findings.** Each compiler diagnostic in a checked file becomes HC001
   (an error) or HC002 (a warning with a fix-it of its own). A warning
   without a fix-it is the compiler's opinion, not something Hydrogen can
   decide, so it is counted, not judged. Diagnostics in other files (system
   headers, the build directory) are shown and are no part of the outcome. A
   diagnostic seen by many units is one finding; if those units disagree
   about its fix-it, it has none.
3. **Verification.** Before any file is written, the fixed files go into
   the shadow tree and every unit that reads one is compiled again:
   - a unit that compiled before must compile to an object byte-identical
     to its object before. This holds every fix in the run, Hydrogen's own
     (HM, HP, HL, HT) as much as the compiler's, to "no code changed": a
     macro fix whose uses would compute something else is refused, with
     both digests named;
   - the compiler's findings after must be a subset of those left. Every
     fixed one must be gone and no new one may appear, though errors that
     followed from a repaired one may go with it. Hydrogen's own findings
     must be exactly those left, as without a build.

   Any of these failing refuses the run, and no file is changed.

   An object holds every line number the code asks for: `__LINE__`, and
   with it `assert` and `std::source_location`. A fix that adds or removes
   a line before such a use changes the object, so in such a unit it is
   refused. That is true: the program would report another line.

**Repairs.** Code that does not compile has no object to compare, so a
change to it is a *repair*: labelled so, asked about alone (`[2] accept
everytime` does not answer it), and recorded with kind `repair`. Only
these are made, each from the compiler's own fix-it:

| repair | what | when |
|---|---|---|
| semicolon | `;` inserted | only before `}`, or after a class, struct, union or enum definition, where nothing else can be meant |
| typename | `typename ` before a dependent type name | the error names `typename` |
| template | `template ` before a dependent template name | Clang only: GCC's fix-it leaves out the space |
| arrow | `.` made `->` | the error says the operand is a pointer |
| dot | `->` made `.` | the error says it is not |
| include | `#include <h>` at the start of a line | from GCC's note, `h` a standard C or C++ header, in the file's own newline |

Every other error is reported: what was meant is the writer's to say.

**Refused**, with the reason:
- a database that cannot be read, or holds a path that is not UTF-8;
- a response file (`@file`);
- CMake's scan for C++20 modules (`-fmodules-ts`, `-fmodule-mapper=`,
  `-fdeps-*`, Clang's `@....modmap`), on by default for C++20 and later
  with Ninja: the build writes the module map as it scans, and a unit
  compiled alone has none. For a project without modules, configure with
  `-DCMAKE_CXX_SCAN_FOR_MODULES=OFF`;
- an MSVC-style driver (`cl`, `clang-cl`);
- a unit that is not a compile to an object (no `-c`, or `-E`, `-S`,
  `-fsyntax-only`);
- a compiler that is neither GCC nor Clang by its `--version`, or a
  database that mixes them;
- a unit that fails with no error Hydrogen can place in a file, or runs past
  ten minutes;
- a unit that reads a checked file from the real tree rather than the copy
  (its dependency file says so), since a fix there could not be checked;
- a tree past 2 GiB.

The receipt records the build: the database, the compiler's `--version`
and `-dumpmachine`, and each unit's object SHA-256 before and after
(`failed` when it did not compile, `not-built` when nothing it reads
changed). `hydrogen verify` does not build again. It checks the receipt's
files and digest, and records the build only as the receipt has it.

Limits: only GCC and Clang, as their drivers take options; tested on
Windows with WinLibs GCC 16.2 and Clang 23.1, on Ubuntu 24.04 with GCC 14.2
and Clang 18.1, and on macOS 15 with GCC 16.2 and Apple Clang 17.

### With clang-tidy

```
hydrogen check <dir> --build <compile_commands> --tidy[=<clang-tidy>]
```

`--tidy` runs clang-tidy (`clang-tidy` on `PATH`, or the program named) over
every unit, in the same shadow tree. It reads a compilation database of the
shadow commands, with Hydrogen's own additions taken off; clang-tidy would
not know GCC's. Options:
- the project's `.clang-tidy`: those inside the tree are in the copy, and the
  nearest one above the tree is put above the copy, so clang-tidy reads
  what it would read for the tree itself (with none, its own default);
- `--header-filter=.*`, so the project's headers count;
- `--warnings-as-errors=-*`, as `-Wno-error` for the compiler.

Its exported fixes become **HX001**: a diagnostic of a check that carries
replacements of its own. A note's replacements are alternatives and are
not taken. The fix is offered only when:
- every unit compiles;
- clang-tidy read every unit without an error (a GCC option it does not
  know is one);
- every replacement is inside the diagnostic's own file, at whole bytes and
  whole newlines, with the file's own newline.

Then it is held as every fix is:
- the units rebuilt to byte-identical objects;
- clang-tidy run again over them, every fixed diagnostic gone and none new.

A check whose fix changes what the code does, such as one that calls
another overload, is refused with both digests. `clang-diagnostic-*` are
the compiler's own, left to HC001 and HC002. A diagnostic with no
replacement is counted, not judged. The receipt's `tidy` is clang-tidy's
version line. `--tidy` needs `--build`, and a program whose `--version` is
not an LLVM tool's is refused.

## Suppression

A comment holding `hydrogen: allow <RULE>`, or several rules apart by spaces
or commas, allows those rules on its own line and on the line after it:

```
#define SUM a + b  // hydrogen: allow HM002
// hydrogen: allow HM001, HM002
#define ADD(a, b) a + b
```

A suppressed finding is shown and recorded in the receipt with the
decision `suppressed`, is never asked about, and is no part of the file's
status or the exit code. A marker allowing only one half of a combined
HM001/HM002 finding leaves the other half standing, with a fix of its own. A
marker that names no rule, or a rule Hydrogen does not have (a typo like
`HM03`), is refused (exit 2): it would otherwise suppress nothing while
looking as if it did.

What is left out, and why:
- `*`, `&`, `&&`, `<`, `>`, `>>`, `~`, `=`, `::`, `.` and `->` are not HM001
  operators. Each also has a meaning in types and declarations (`T*`, `~T()`,
  `std::vector<T>`, `A<B<T>>`), where parentheses break code. So `#define
  SQ(x) x*x` is not flagged: flagging it would mean flagging `#define PTR(T)
  T*` too.
- A list with `<` in it is not an HM002 expression: a template's `<` and a
  comparison's look the same.
- Whether code outside an include guard, or a guard that defines nothing, is a
  mistake depends on what the header is for. The bytes do not say, so neither
  is a finding. `#ifndef RC_INVOKED` round a whole file, and MIDL's
  `#ifndef __REQUIRED_RPCNDR_H_VERSION__ / #define ... 440` before its guard,
  are both legitimate.

## Decisions

For a finding with a fix, Hydrogen shows the diagnostic and the diff, then
asks:

```
  [0] accept  [1] deny  [2] accept everytime  [3] ask for changes
```

- `0` applies this change.
- `1` leaves the file as it is.
- `2` applies this change and every later one in the run, without asking.
- `3` leaves the file as it is and records that changes were asked for.

An answer is one digit on a line; anything else is asked again, and the end
of input denies this and every later change. Hydrogen asks only when
standard input is a terminal, or with `--prompt` (for answers fed through a
pipe). With `--no-input`, or input that is not a terminal, it asks nothing
and changes nothing.

Before any accepted change is written, every change in the run is verified
(see Rules): the accepted findings must be gone and no other may have
appeared, in any file, or the run is refused and every file is left as it
was. Files are written to a
temporary file, flushed to the disk, and renamed into place in one step.

## Refusals

Hydrogen refuses, exit 2, and stops the run, where reading exactly is not
possible:
- a block comment or raw string literal that never ends;
- `#if`, `#else`, `#elif` and `#endif` that do not balance;
- a digraph in a directive, or a line splice inside a directive's token;
- a `#define` that does not parse and is not under a condition (one whose
  only fault is a parameter named twice is read, and is HP006);
- a `hydrogen: allow` marker naming no rule, or a rule Hydrogen does not have;
- a file larger than 64 MiB, or past the token and directive room it holds.

A directory is walked without following any link: symbolic links, and on
Windows every reparse point, junctions included, so a junction back to a
parent cannot make the walk endless. A file another program holds open for a
moment (a virus scanner, an indexer, an editor) is waited for, up to about
three seconds, before its replacement is an I/O error.

## Receipts

Each run writes `.hydrogen-receipt.json` in the directory checked (or the
checked file's directory): the version, the rules disabled, the outcome and
exit code, any refusal, and for each file its path, its SHA-256 as the run
left it, its status, and its findings with their decisions and kinds (`fix`,
`repair` or `report`). It also records whether `--all-branches` was given. It is canonical
-- fixed key order, LF line ends, files in byte order, no time and no host --
so one run gives one receipt, byte for byte. Its last member is the SHA-256
of everything before it.

`hydrogen verify <receipt>` checks the digest, that the receipt is exactly in
canonical form, that each file still has its recorded SHA-256, and that each
file recorded clean or resolved still is: analysed again with the receipt's
options, the tree rules with it over the files beside the receipt. A digest shows the receipt is the
one written, not who wrote it.

## Updates

`hydrogen update` asks GitHub which release is the latest, at the address the
build was configured with. Undefinden's releases are built with:

```
cmake -S . -B build \
      -DHYDROGEN_UPDATE_URL=https://api.github.com/repos/Undefinden/Hydrogen/releases/latest \
      -DHYDROGEN_UPDATE_REPO=Undefinden/Hydrogen
```

The repository is spelled as GitHub spells it, capitals too: the addresses are
compared byte for byte. GitHub's answer must name
`hydrogen-windows-x86_64.exe` and `hydrogen-windows-x86_64.exe.sha256`, each
at that tag's own address among the repository's GitHub release downloads:
the answer says which version is latest, and cannot send Hydrogen anywhere
else for it. GitHub answers 60 such questions an hour from one address
without an account; past that, `update` fails with exit 3 and changes nothing.
The download is checked against that digest and must be a Windows executable;
the running executable is renamed to `.old` and the new one put in its place
in one step, and the old one is put back if that fails. Without a configured
channel (as in a build from source with neither option), and on systems whose
C++ standard library has no HTTPS (everything but Windows here), `update`
refuses with exit 2. The checksum comes from the same release as the
download: it proves the download arrived as published, not who published it.

## Allocation

The lexer, which reads every byte, allocates nothing: it writes tokens and
directives into buffers allocated once per file before it starts, and
running out of either is a refusal, never a reallocation. The rule pass and
the receipt allocate what they report (findings, messages, the receipt's
text).

## Building and testing

```
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

The flags are `-Wall -Wextra -Werror -Wpedantic -O3`, under GCC and Clang
alike. With libstdc++, std::print's terminal support is linked from
libstdc++exp, part of the compiler's own library, and on MinGW `-pthread`
links its own threads runtime statically.

Builds are reproducible: source and build paths are mapped away
(`-ffile-prefix-map`), and on Windows the linker leaves the executable's time
stamp at zero. `tools/check_reproducible.cmake` builds twice, in two
directories, and compares every executable's SHA-256.

Tested on Windows x64, with GCC 16.2 and Clang 23.1 (MinGW-w64, UCRT). It is
also built with GCC, and its tests run, on Linux x86-64 (Ubuntu 24.04) and on
macOS arm64 (macOS 15), by `.github/workflows/tests.yml`. The macOS run has no
clang-tidy, so the `--tidy` cases that need one are not run there. The release
proof (`tools/release_proof.cmake`) is run on Windows only.

The tests (`ctest`):
- `unit`, `tests/test_main.cpp`, about 1,160 checks:
  - SHA-256 against the NIST vectors and in pieces across every padding
    boundary; JSON; the lexer's edge cases;
  - each rule, including the constructs it must not flag; suppression
    markers;
  - each fix applied and analysed again, with its shape and the file's
    structure checked; forged fixes and changed structures refused;
  - receipts and tampering; atomic writes, including one that waits out a
    file held open; every decision; version parsing;
  - the updater's steps on recorded GitHub release documents, without a
    network, and its install swap.
- `cli_*`, `tests/run_cli.cmake`: twenty-four runs of the program end to
  end, one per exit path and decision, with fixtures in LF and in CR LF
  compared byte for byte. Among them: a path outside ASCII, files of exactly
  64 MiB and one byte more, junctions (one back to its own parent) and links
  not followed, answers retried and ended, HP001's and HP002's fixes, and
  HP006 and HP008 reported without one.
- `fuzz`, `tests/fuzz_main.cpp`: a million mutated headers and a quarter of a
  million receipts, run twice with one seed, built with libstdc++'s bounds
  checks. For each input:
  - no crash and no hang;
  - the same result twice;
  - every fix verified, as `check` verifies it: analysed again, its shape,
    the file's structure;
  - a receipt that parses serializes back to its bytes;
  - the two runs' digests equal.

  It found the two fix problems described above, and, through the structure
  check on its first run, a third: HP002 once appended a newline after a
  final backslash and spaces, which C++23 reads as a line splice.
- `reproducible`: two clean builds, the same bytes.

**Held to real code: two corpora.**
- **The 1,685 headers MinGW-w64 ships.**
  - None was refused.
  - Accepting every fix changed 126 headers in the first version. Each was
    compiled with GCC after `<windows.h>`, once from the original headers
    and once from the fixed ones. The same 106 compile as C and the same 111
    as C++, before and after; the rest compile in neither.
- **GCC's own 506 C++ and intrinsic headers (libstdc++'s and `x86intrin.h`'s).**
  - None was refused.
  - Accepting every fix changes 9. libstdc++ then compiles and runs a program
    using regex, TR1, ropes and the standard containers, as C++17, C++20 and
    C++26, with and without `_GLIBCXX_DEBUG`, exactly as it did unchanged. So
    do the intrinsics.
  - This corpus is what showed HG001's old `#pragma once` fix breaking
    C++26.
- **On both:** a second pass changes no byte, and the GCC-built and
  Clang-built Hydrogen print the same output on every header.
- **The HP rules on both:** they report nothing (these headers compile), so
  the output is byte for byte what it was before them; and with every fix
  accepted, each of the 2,692 passes the shape and structure checks. The
  run takes about 3 seconds for MinGW-w64's headers and under one for GCC's,
  the same as before.

## Releasing

1. Configure with the update channel under [Updates](#updates). It is
   compiled in, so this build's bytes are the release's.
2. Prove it from scratch: `tools/release_proof.cmake`, given the same
   channel as `-DUPDATE_URL` and `-DUPDATE_REPO`, builds with GCC and
   Clang, runs every test, the reproducible-build check, Hydrogen's own
   tree checked with `--build` (and `--tidy` under Clang), clean and seeded
   with defects it must fix back to the checkout's bytes, extra fuzz seeds,
   and the corpora, and writes `verification.md` for the release notes.
3. Package it: `tools/package.cmake` writes `hydrogen-windows-x86_64.exe`
   and its `.sha256`, the two assets `hydrogen update` looks for.
4. Draft the `v1.0.0` release on GitHub, with the two assets and the
   verification attached. Run `.github/workflows/downloads.yml` on it: it
   builds the Linux and macOS downloads, runs the tests, tries each on
   systems that did not build it, and attaches it with its `.sha256`. It
   refuses a release that is already published.
5. Publish the draft, which makes the tag. From then on GitHub names it as
   the latest release, and `hydrogen update` finds it.
