# Changelog

## 1.0.0 (2027-01-01)

The first release.

**Rules**
- HG001 missing-guard: a header with no `#pragma once` and no `#ifndef X` /
  `#define X` guard anywhere. Reported only.
- HG002 reserved-guard-name: an include guard named with a reserved
  identifier. Reported only.
- HM001 unparenthesized-parameter and HM002 unparenthesized-expression, with
  exact fixes that are analysed again before they are written.
- HM003 incompatible-redefinition. Reported only.
- HP001 extra-directive-tokens and HP002 missing-final-newline, with exact
  fixes: a comment round the tokens; the file's own newline.
- HP003 to HP009, certain preprocessor errors with no single fix, reported
  only: `#` without a parameter, `##` at an edge, `__VA_ARGS__` outside a
  variadic macro, a parameter named twice, an empty condition, an unknown
  directive, and a reserved macro name defined or undefined.
- HL001 to HL007, lexical rules over the bytes: white space after a line
  splice (fixed), a `//` comment continued by a splice, `/*` in a block
  comment, mixed newlines (fixed, to the majority), trigraphs, bytes that are
  not UTF-8, and a byte order mark after the start.
- HT001 to HT003, rules over the tree a check reads: one include guard round
  two different headers, an `#include` path in another case than the file
  has (fixed), and backslashes in an `#include` path (fixed).
- `--build <compile_commands>`: the project's own GCC or Clang as an oracle.
  The tree is copied to a shadow tree, every unit compiled there with -g0
  and the compiler's fix-its, and every fix in the run held to it: a unit
  that compiled must compile to a byte-identical object after, or the run
  is refused. HC001 compiler-error (reported, or repaired from a short list:
  semicolon, typename, template, arrow, dot, include; each a labelled
  repair asked about alone) and HC002 compiler-warning (the warning's own
  fix-it). The receipt records the compiler and each unit's object SHA-256
  before and after.
- `--tidy[=<clang-tidy>]` with `--build`: clang-tidy over every unit in the
  shadow tree, with the project's `.clang-tidy`. HX001 tidy: a check's own
  replacements, taken only when every unit compiles and clang-tidy read
  every unit without an error, and held to byte-identical objects and to
  clang-tidy run again. Its `--export-fixes` YAML is read by a strict reader
  of the subset clang-tidy writes; anything else is refused. The receipt
  records clang-tidy's version.
- `--build` refuses CMake's C++20 module scanning by name, with the way out
  (`-DCMAKE_CXX_SCAN_FOR_MODULES=OFF`); Hydrogen's own build turns the scan
  off, so its compilation database compiles unit by unit.
- Hydrogen's own tree passes its own check, with `--build` under GCC and
  `--build --tidy` under Clang. Getting there found three faults in its own
  comments: two spelled the no-guard marker (which exempted engine.hpp
  and lexer.hpp from the guard rules), others spelled the allow marker
  (one with no rule, which refused the tree), and one held a trigraph.
  tools/release_proof.cmake now runs this check, clean and seeded, and
  checks copies of the header corpora, never a toolchain's own directory.
- `hydrogen repair <dir> --build <compile_commands>`: every compile error the
  project's compiler reports, with no list of errors fixed in advance. Each
  is classified by its message, and candidates come from the compiler's
  fix-its and notes, the names and headers it quotes, the tree's and the
  toolchain's headers (from the compiler's `-E -v`), near names, and one
  token at the error. Each candidate is compiled. It holds when its error is
  gone, nothing is new before it, and every unit that compiled keeps a
  byte-identical object. Holding candidates are ranked; two different ones
  that hold equally well are ambiguous and never chosen between unasked.
  Shown in clang-tidy's diagnostic layout, and asked about with `yes`,
  `no`, `pick N`, `undo`, `accept all`, `diff`, `why`, `list`, `finish` and
  `quit`. Files are written only after the word `write`. `--fix` and
  `--fix=best` take repairs without asking, and `--export-fixes` writes
  clang-tidy's YAML, which clang-apply-replacements applies to the same
  bytes. The originals are kept, and `hydrogen undo <dir>` puts them back
  when nothing changed since.
- `--all-branches`: HP003 to HP009 judged in every conditional group that may
  be taken, not only where a directive always takes effect.
- Every fix checked three ways before it is written: analysed again with the
  tree rules over the changed tree, its shape (it makes only what its rule
  makes, and never makes or breaks a trigraph), and the file's structure.
  Nothing is written until every accepted fix in the run has passed.

**Behaviour**
- Fail-closed: whatever cannot be read exactly is refused, exit 2.
- The numeric decisions [0] accept, [1] deny, [2] accept everytime, [3] ask
  for changes.
- Per-line suppression with `hydrogen: allow <RULE>`; a marker naming an
  unknown rule is refused.
- A canonical SHA-256 receipt per run, written atomically; `hydrogen
  verify` re-checks it.
- `hydrogen update` (Windows): the document at undefinden.com names the latest
  release; the download must come from the release of undefinden/hydrogen on
  GitHub that it names, and is checksum-verified.

**Build**
- C++23, no link-time dependencies, GCC 16 and Clang 23; reproducible builds.

**Tested**
- About 1,300 unit checks.
- 29 end-to-end runs.
- A bounds-checked fuzzer that checks every fix's shape and structure, the
  tree rules' fixes, and `--all-branches`.
- 2,191 real headers: none refused; every accepted fix compiles the same.
- The same test suite on Linux x86-64 (Ubuntu 24.04) and macOS arm64
  (macOS 15).
- Downloads for Windows x64, Linux x86-64 and macOS 15 or newer on Apple
  silicon. The Linux one was also run on Alpine, Debian, Ubuntu and Fedora.
