# cx

A native macOS text editor: C++20 core, a thin Objective-C++ platform layer, Metal rendering.
No third-party code — only what the macOS SDK provides.

## Build, test, run

```sh
cmake -S . -B build -G Ninja && cmake --build build          # optimized, assertions on
build/cx.app/Contents/MacOS/cx <directory or file>...

cmake -S . -B build-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCX_SANITIZE=undefined
cmake --build build-debug && ctest --test-dir build-debug --output-on-failure

cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCX_SANITIZE=address,undefined
cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCX_SANITIZE=thread

xcrun clang-format -i <files>                                # the style is in .clang-format
```

Every test runs twice: plain, and as `<name>_guarded` with each arena allocation as its own block
under Guard Malloc, which faults on any read or write past an allocation or after a rewind
(`base/memory.h`). AddressSanitizer and ThreadSanitizer need Command Line Tools 27 or newer (with
older tools their runtime hangs at startup on macOS 27), and Guard Malloc does not start with
their allocators: with AddressSanitizer the guarded tests run with the blocks alone, and with
ThreadSanitizer there are none. A test judges no footprint under either, and under
ThreadSanitizer no limit on time that such a build cannot hold (`tests/test.h`). Threads share
data only while it is immutable, as atomics (`base/job_control.h`), or under a mutex (the job
queue, the event queue of the platform); a test that reads such data takes the mutex too.

## Source layout

A module includes headers only from itself and from the modules listed for it. Includes are written
from `src`, e.g. `#include "text/document.h"`.

| Module | Contents | May include |
|---|---|---|
| `src/base` | integers, assertions, memory (arena, array, hash index), strings, job control | — |
| `src/text` | UTF-8, Unicode clusters, the document (pieces, lines, undo), line hashes, search | base |
| `src/file` | loading and saving files, recovery files, directories, user directories | base, text |
| `src/syntax` | lexers per language, line start states | base |
| `src/diff` | line diff, line pairing, intraline diff | base |
| `src/git` | read-only reader of `.git`: refs, objects, git index, ignore rules, changed files | base |
| `src/render` | draw list, glyph atlas | base, text |
| `src/view` | layout (segments, rows, wrap, ghost rows), view (selections, commands, scrolling) | base, text, syntax, diff |
| `src/platform` | window, input, Metal, clipboard, system panels, directory watches; the only Objective-C++ | base, render |
| `src/app` | settings, themes, jobs, panels, application state, main loop | everything |
| `resources` | `Info.plist` of the application bundle | |
| `tests` | `test_<module>_<part>.cpp`, each an executable with its own `main` | |
| `tools` | generators and fixture scripts | |

Threads: AppKit owns the first thread of the process; the main loop runs on the main loop thread
(`platform/platform.h` shows both); jobs run on worker threads.

## Code rules

1. **Plain structs and free functions.** No classes, constructors, destructors, member functions,
   operator overloads, inheritance, virtual functions, pimpl, smart pointers, RAII wrappers,
   exceptions or RTTI. Members are public data. Where possible the all-zero value (`T value = {}`)
   is the valid empty state. Every `_destroy` and `_close` function accepts a zero-filled struct
   and leaves the struct zero-filled.
2. **No callbacks.** No function pointers, `std::function`, lambdas passed as arguments, observers or
   delegates. Code that must react pulls: it reads an event queue, a job result queue or a change
   log from its loop. The only exceptions are entry points the OS demands (thread entry, AppKit
   delegate methods and dispatch blocks in `src/platform`), and those only translate into events.
3. **No STL.** No containers, strings, streams, algorithms. Allowed standard headers: `<cstdint>`,
   `<cstddef>`, `<cstring>`, `<atomic>`. libc, POSIX and system frameworks are fine where the OS is used.
4. **Explicit integer widths.** `int8_t`…`int64_t`, `uint8_t`…`uint64_t`. No `int`, `long`,
   `unsigned`, `size_t` or `char` for data, except where an OS API demands them. Byte offsets, sizes
   and line numbers are `uint64_t`, or `uint32_t` where a stated limit keeps them below 4 GB
   (inside one segment, one row, one diffed line); indices into bounded tables are `uint32_t`.
5. **Indices over pointers.** A struct refers to another long-lived struct by its index in the owning
   array (`uint32_t document_index`, `INVALID_INDEX` for none). Pointers are for parameters and
   short-lived views.
6. **Bounded memory.** Memory comes from arenas and reserved arrays (`base/memory.h`), each with a
   stated hard limit. `malloc` and `new` are not used outside `base`. When data the user controls
   (file size, line length, repository size, clipboard) would exceed a limit, the operation is
   refused or visibly degrades. It never crashes and never silently drops data that will be saved.
   A function that cannot fit its result into the caller's arena, array or buffer returns its
   failure value and leaves the arena as it found it; it never asserts.
7. **Bounded work on the main loop thread.** Anything proportional to file size, line length or
   repository size is a job on a worker thread or is cut into steps with a time or work budget that
   the main loop drives. State the worst case of every algorithm that touches user data, and keep
   pathological input (one huge line, a million identical lines, deep nesting, invalid bytes) inside it.
8. **Errors are return values** (`enum struct …Result`, `bool`) that the caller checks.
   `ASSERT` is for broken invariants only, never for bad input.
9. **Naming.** Types `PascalCase`; functions and variables `snake_case`; constants
   `SCREAMING_SNAKE_CASE`; enumerators `PascalCase` inside an `enum struct` with an explicit
   underlying type. Functions are named `<subject>_<verb>[_<object>]` after the struct they work on
   (`document_apply_edits`, `arena_allocate`); one that only reads a property may be
   `<subject>_<noun>` (`document_line_range`). Clarity over brevity: no abbreviations. Booleans
   read as predicates (`is_`, `has_`, `should_`). **One name per entity**: use the vocabulary below
   and never a synonym, in identifiers, comments and UI text alike.
10. **Signatures.** Parameters come in this order: the subject, the inputs, the `Arena *` that
    receives results, the outputs, and a `JobControl *` last. A raw buffer is followed by its
    capacity. A list is returned as `(…, Arena *arena, T **items, uint32_t *count)`. A range of
    bytes is `start_offset`, `end_offset` (exclusive); a range of elements is `first_<element>`,
    `<element>_count`. Containers of `base` are created by value (`arena_create`); every other
    `_create` and `_open` fills a struct through a pointer and returns a result only if it can fail.
11. **Comments.** A contract is written once, at the declaration in the header. It is not repeated
    at the definition, at call sites or beside members. Inside functions, comment only a non-obvious
    *why*. No banners, no narration of what the code does, no commented-out code.
12. **Warnings are errors**; the flags are in `CMakeLists.txt`.
13. **Tests** are plain functions using `CHECK` (`tests/test.h`), called explicitly from `main`.
    Randomized tests use fixed seeds. Test against a simple model or an independent oracle wherever
    one exists. A test never reads or writes the user's own settings, state or cache directories
    (`CX_USER_DIRECTORY` redirects them) and never touches this repository's `.git`.

## Vocabulary

| Name | Meaning |
|---|---|
| project | a directory opened in the editor |
| file | bytes on disk |
| document | text held in memory for editing |
| load, save | to read a file into a document; to write a document to its file |
| unsaved | of a document: its bytes differ from what was loaded or last saved (never "dirty", "modified") |
| private copy | the copy of a large file in the cache directory that its document maps instead of the file |
| recovery file | text in the state directory that the next start offers: the unsaved text of a document, or the content of a rewrite in place that did not finish |
| tab | a document shown in a project's tab strip |
| preview tab | the one tab of a project for files that the side panel only shows: the next such file takes its place, until the tab is kept (by an edit, a double press, opening the file) |
| session | the projects, tabs and view states that the next start restores |
| store | append-only memory that holds document bytes (`original`, `added`) |
| piece | a run of document bytes that is contiguous in one store |
| newline | the byte 0x0A; a document's lines are counted by its newlines |
| line | bytes of a document between newlines; index is 0-based |
| line terminator | the bytes that end a line: "\n" or "\r\n" (never "line ending", "line break", "EOL") |
| segment | a slice of a line of at most `SEGMENT_SIZE_LIMIT` bytes; the unit of layout |
| row | one horizontal strip of cells on screen; a segment occupies one or more rows |
| cell | one position of the monospace grid |
| code point | a Unicode scalar value |
| cluster | the smallest unit the caret moves over: a grapheme cluster, a tab character, or one escape |
| escape | the visible stand-in for a byte or code point that cannot be drawn as text |
| tab character | the byte 0x09 (never "tab", which is a document in a tab strip) |
| tab width | the number of cells between tab stops |
| word | a maximal run of clusters of class Word, or of class Punctuation |
| glyph | the picture of a cluster in one font style, held in the glyph atlas |
| font size | the height of the one monospace font in points, for the editor and the whole UI |
| caret | the text insertion point (never "cursor") |
| pointer | the mouse pointer (never "cursor" or "mouse") |
| selection | an anchor offset and a caret offset; empty when they are equal |
| press, release | a key or pointer button going down, coming up (never "click", "down", "up", "tap") |
| view | a document shown in an editor area, with its own selections and scroll position |
| viewport | the rectangle of a view in which rows are drawn |
| gutter | the cells left of a view's text: line numbers and hunk markers |
| strip | a horizontal band of controls: title strip, project strip, tab strip, find strip |
| side panel | the area left of the editor that lists a project's files or its changed files |
| status line | the bottom row of the window: messages, caret position, document properties, the `?` button of the key list |
| popup | a bordered box drawn over everything else until it is dismissed: quick open, base picker, key list, question |
| key list | the popup that lists every command with its keys, and the hints |
| hint | a row of the key list that only tells of keys, pointer presses or pointer moves that are no command's; it cannot be executed |
| control | a part of the UI that reacts to a press: button, toggle, text field, list row |
| edit | one replacement of a byte range of a document: it has removed bytes and inserted bytes |
| change | the record of an applied edit in the document's change log; how everything else follows a document |
| undo group | the edits that one undo reverts together |
| lexer | the function that cuts one line of one language into tokens |
| token | a run of bytes of a line with one kind: keyword, string, comment, … |
| start state | what a lexer must know about the lines above a line to lex it |
| base | the git commit a project is compared against |
| hunk | a maximal run of lines that differ between the base and the document; it has base lines and document lines |
| added, modified, removed | how a line, hunk or file differs from the base: only in the document or work tree; in both, differing; only in the base (never "deleted", "new") |
| ghost line, ghost row | a base line that is absent from the document, shown read-only; a row of it |
| changed file | a file whose content differs from the base |
| work tree | the directory that holds a repository's checked-out files |
| git index | git's list of tracked files (`.git/index`); the lookup table of a pack is its "pack index file" |
| object id | the hash that names a git object |
| offset | a byte position in a document or buffer |
| index | the position of an element in an array |
| id | a value that names one thing and is not its position in an array (`state_id`, `watch_id`) |
| size | a number of bytes |
| count | a number of elements |
| limit | the largest size or count that is accepted: a rule (`…_LIMIT`) |
| capacity | the room one particular buffer or array has |
| scratch | an arena a function may use for temporary memory and leaves as it found it |
| job | a unit of work executed on a worker thread |
| job control | the progress and cancellation state shared by a job and whoever started it |
| frame | one pass of the main loop that produces a draw list |
| instance | one rectangle or glyph of a draw list |
| watch | a directory whose changes the platform reports |
| theme | the colors, token font styles and font size of the UI |
| settings | user preferences that are not part of a theme |
