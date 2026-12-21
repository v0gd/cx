# cx

A native macOS text editor: C++20 core, a thin Objective-C++ platform layer, Metal rendering.
No third-party code — only what the macOS SDK provides.

## Build, test, run

```sh
cmake -S . -B build -G Ninja && cmake --build build          # optimized, assertions on
build/cx.app/Contents/MacOS/cx <directory or file>...

cmake -S . -B build-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCX_SANITIZE=undefined
cmake --build build-debug && ctest --test-dir build-debug --output-on-failure
```

Every test runs twice: plain, and as `<name>_guarded` with each arena allocation as its own block
under Guard Malloc, which faults on any read or write past an allocation or after a rewind
(`base/memory.h`). AddressSanitizer needs Command Line Tools 27 or newer; with older tools its
runtime hangs at startup on macOS 27, which is why the debug build uses UBSan only.

## Source layout

A module includes headers only from itself and from the modules listed for it. Includes are written
from `src`, e.g. `#include "text/document.h"`.

| Module | Contents | May include |
|---|---|---|
| `src/base` | integers, assertions, memory (arena, array, hash index), strings, sorting | — |
| `src/text` | UTF-8, Unicode clusters, the document (pieces, lines, undo), line hashes, search | base |
| `src/file` | loading and saving files, directories, user directories | base, text |
| `src/syntax` | lexers per language, line start states | base |
| `src/diff` | line diff, line pairing, intraline diff | base |
| `src/git` | read-only reader of `.git`: refs, objects, index, ignore rules, changed files | base |
| `src/render` | draw list, glyph atlas | base, text |
| `src/view` | layout (segments, rows, wrap, ghost rows), editor (selections, commands) | base, text, syntax, diff |
| `src/platform` | window, input, Metal, clipboard, file watching; the only Objective-C++ | base, render |
| `src/app` | settings, themes, jobs, panels, application state, main loop | everything |
| `tests` | `test_<module>_<part>.cpp`, each an executable with its own `main` | |
| `tools` | generators and fixture scripts | |

## Code rules

1. **Plain structs and free functions.** No classes, constructors, destructors, member functions,
   operator overloads, inheritance, virtual functions, pimpl, smart pointers, RAII wrappers,
   exceptions or RTTI. Members are public data. Where possible the all-zero value (`T value = {}`)
   is the valid empty state.
2. **No callbacks.** No function pointers, `std::function`, lambdas passed as arguments, observers or
   delegates. Code that must react pulls: it reads an event queue, a job result queue or a change
   log from its loop. The only exceptions are entry points the OS demands (thread entry, AppKit
   delegate methods in `src/platform`), and those only translate into events.
3. **No STL.** No containers, strings, streams, algorithms. Allowed standard headers: `<cstdint>`,
   `<cstddef>`, `<cstring>`, `<atomic>`. libc, POSIX and system frameworks are fine where the OS is used.
4. **Explicit integer widths.** `uint8_t`…`uint64_t`, `int32_t`, `int64_t`. No `int`, `long`,
   `unsigned`, `size_t` or `char` for data, except where an OS API demands them. Byte offsets, sizes
   and line numbers are `uint64_t`; indices into bounded tables are `uint32_t`.
5. **Indices over pointers.** A struct refers to another long-lived struct by its index in the owning
   array (`uint32_t document_index`, `INVALID_INDEX` for none). Pointers are for parameters and
   short-lived views.
6. **Bounded memory.** Memory comes from arenas and reserved arrays (`base/memory.h`), each with a
   stated hard limit. `malloc` and `new` are not used outside `base`. When data the user controls
   (file size, line length, repository size, clipboard) would exceed a limit, the operation is
   refused or visibly degrades. It never crashes and never silently drops data that will be saved.
7. **Bounded work on the main thread.** Anything proportional to file size, line length or
   repository size is a job on a worker thread or is cut into steps with a time or work budget that
   the main loop drives. State the worst case of every algorithm that touches user data, and keep
   pathological input (one huge line, a million identical lines, deep nesting, invalid bytes) inside it.
8. **Errors are return values** (`enum struct …Result`, `bool`) that the caller checks.
   `ASSERT` is for broken invariants only, never for bad input.
9. **Naming.** Types `PascalCase`; functions and variables `snake_case`; constants
   `SCREAMING_SNAKE_CASE`; enumerators `PascalCase` inside an `enum struct` with an explicit
   underlying type. Functions are named `<subject>_<verb>[_<object>]` after the struct they work on
   (`document_replace`, `arena_allocate`). Clarity over brevity: no abbreviations. Booleans read as
   predicates (`is_`, `has_`, `should_`). **One name per entity**: use the vocabulary below and never
   a synonym, in identifiers, comments and UI text alike.
10. **Comments.** A contract is written once, at the declaration in the header. It is not repeated
    at the definition, at call sites or beside members. Inside functions, comment only a non-obvious
    *why*. No banners, no narration of what the code does, no commented-out code.
11. **Warnings are errors**; the flags are in `CMakeLists.txt`.
12. **Tests** are plain functions using `CHECK` (`tests/test.h`), called explicitly from `main`.
    Randomized tests use fixed seeds. Test against a simple model or an independent oracle wherever
    one exists.

## Vocabulary

| Name | Meaning |
|---|---|
| project | a directory opened in the editor |
| file | bytes on disk |
| document | text held in memory for editing |
| tab | a document shown in a project's tab strip |
| store | append-only memory that holds document bytes (`original`, `added`) |
| piece | a run of document bytes that is contiguous in one store |
| line | bytes of a document between line terminators; index is 0-based |
| segment | a slice of a line of at most `SEGMENT_SIZE_LIMIT` bytes; the unit of layout |
| row | one horizontal strip of cells on screen; a segment occupies one or more rows |
| cell | one position of the monospace grid |
| cluster | the smallest unit the caret moves over: a grapheme cluster, a tab, or one escape |
| escape | the visible stand-in for a byte or code point that cannot be drawn as text |
| caret | the text insertion point (never "cursor") |
| pointer | the mouse pointer (never "cursor" or "mouse") |
| selection | an anchor offset and a caret offset; empty when they are equal |
| press, release | a key or pointer button going down, coming up (never "click", "down", "up", "tap") |
| view | a document shown in an editor area, with its own selections and scroll position |
| viewport | the rectangle of a view in which rows are drawn |
| base | the git commit a project is compared against |
| hunk | a maximal run of lines that differ between the base and the document |
| ghost line, ghost row | a base line that is absent from the document, shown read-only; a row of it |
| changed file | a file whose content differs from the base |
| offset | a byte position in a document or buffer |
| index | the position of an element in an array |
| size | a number of bytes |
| count | a number of elements |
| job | a unit of work executed on a worker thread |
| frame | one pass of the main loop that produces a draw list |
| theme | the colors and font styles of the UI and of syntax tokens |
| settings | user preferences that are not colors |
