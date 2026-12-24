# cx

A native macOS text editor for source code: C++20 core, a thin Objective-C++ platform layer, Metal
rendering, and nothing but what the macOS SDK provides. It is built for huge files, a live diff
against a git base while you edit, and for never damaging a file.

- **Huge files.** Only the rows of the viewport are laid out and drawn. A large file is mapped, not
  read; nothing proportional to file size, line length or repository size runs on the main loop.
- **Diff while editing.** Lines that differ from a git base have a colored background, the changed
  bytes of a modified line are emphasized, and lines that only the base has are shown between the
  document's rows as read-only ghost rows. The base is `HEAD`, the tip of a branch or tag, or the
  merge base with one.
- **Projects.** Several directories open in one window, each with its own tabs, a Files tree and a
  Changes tree (the files that differ from the base).
- **Highlighting** for C and C++, Python, Bash, Go, JavaScript and TypeScript: hand-written lexers,
  one line at a time, with bounded work for any input.
- **Text.** Documents are bytes shown as UTF-8; whatever cannot be drawn is shown as an escape and
  saved unchanged. Grapheme clusters, wide characters, input methods, several carets, soft line wrap.
- **One monospace font** for the editor and the whole UI; themes set colors, token styles and size.

## Build and run

Requires a Mac with Apple silicon, macOS 14 or newer, the Command Line Tools, CMake and Ninja
(`brew install cmake ninja`).

```sh
cmake -S . -B build -G Ninja && cmake --build build
build/cx.app/Contents/MacOS/cx <directory or file>...
```

A directory opens as a project, a file as a tab; `file:12` or `file:12:5` opens the file at that
line and column. Started without arguments, cx restores the projects and tabs of the last run.
`build/cx.app` is an ordinary application bundle.

Tests (every test runs twice: plain, and under Guard Malloc with each arena allocation as its own
block):

```sh
cmake -S . -B build-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCX_SANITIZE=undefined
cmake --build build-debug && ctest --test-dir build-debug -j 8 --output-on-failure
```

`-DCX_SANITIZE=address,undefined` and `-DCX_SANITIZE=thread` build the same tests with
AddressSanitizer and with ThreadSanitizer, each in a build directory of its own; both need Command
Line Tools 27 or newer. The tests that compare cx with the git program expect git 2.54 or newer.

Three tests of the platform need a real window: frames paced by the display, keys as a keyboard
delivers them, and the window's own events. They take the keyboard for about fifteen seconds
together, so they run only on request, each from a terminal in the foreground:

```sh
CX_TEST_WINDOW=1 build/test_platform_events
CX_TEST_WINDOW=1 build/test_platform_window_pacing
CX_TEST_WINDOW=1 build/test_platform_window_keys
```

`AGENTS.md` describes the source layout, the rules the code follows and its vocabulary.

## Keys

| | |
|---|---|
| **Files and tabs** | |
| Command+O, Shift+Command+O | open a file; add a project (a directory) |
| Command+N, Command+S, Shift+Command+S, Command+W, Shift+Command+W | new document, save, save as, close tab, close project |
| Command+P | quick open: a file of the project by a part of its path; `name:12` or `name:12:5` goes to a place, `:12` to a line of the active tab |
| Control+Tab, Control+Shift+Tab (or Shift+Command+] and [) | next and previous tab |
| Command+1 … Command+9 | select a project |
| Command+B, Shift+Command+E, Shift+Command+K | toggle the side panel; show the Files tree; show the Changes tree |
| **Diff** | |
| Shift+Command+B | choose the base: `HEAD`, a branch or a tag; Tab switches between its tip and the merge base |
| F7, Shift+F7 | next and previous hunk |
| Option+Command+G | toggle ghost rows |
| **Find** | |
| Command+F, Option+Command+F | find; find and replace |
| Command+G, Shift+Command+G | next and previous match |
| Return, Shift+Return in the find strip | next and previous match |
| Command+Return, Option+Command+Return | replace the selected match and go to the next; replace all |
| Option+Command+C, Option+Command+W | toggle match case and whole word |
| Tab, Escape in the find strip | move between pattern and replacement; close the strip |
| Control+G | go to line (`line` or `line:column`) |
| **Moving** (with Shift: extending the selection) | |
| arrows, Option+Left/Right | by cluster and row; by word |
| Command+Left/Right, Home, End | to the start and end of the row |
| Control+A, Control+E | to the start and end of the line |
| Command+Up/Down, Command+Home/End | to the start and end of the document |
| PageUp, PageDown | by page |
| **Selecting** | |
| Command+A, Command+L, Command+D | all, lines, word |
| Option+Command+Up/Down | add a caret above or below |
| Escape | keep only the main selection |
| **Editing** | |
| Backspace, Delete, Option+Backspace, Option+Delete | delete a cluster or a word |
| Command+Backspace, Command+Delete or Control+K | delete to the start of the row; to the end of the line |
| Tab, Shift+Tab (or Command+] and [) | indent, outdent |
| Command+/ | toggle line comment |
| Option+Up/Down, Shift+Command+D | move lines; duplicate lines |
| Command+Z, Shift+Command+Z | undo, redo |
| Command+X, Command+C, Command+V | cut, copy, paste |
| **View** | |
| Option+Command+Z | toggle soft line wrap |
| Command+=, Command+-, Command+0 | font size up, down, back to the theme's |
| Command+, | open the settings file |
| F1, the `?` button at the right end of the status line, or Key List in the Help menu | the key list: every command with its keys, and what else this section says; typing filters it, Return executes the selected command |
| **Pointer** | |
| press, Shift+press, Option+press | place the caret; extend the selection; add a caret |
| double press, triple press, drag | select the word; select the line; select from the place of the press |
| press in the gutter | select the line; a drag selects lines |
| press in the side panel | show the file, in the preview tab unless it has a tab; Up and Down go on from its row |
| double press in the side panel, double press on a tab | open the file; keep the preview tab |
| pointer out of the side panel | give the focus of a press back to the editor |

In a popup (quick open, base picker, key list, go to line), Up, Down, PageUp, PageDown, Command+Up
and Command+Down move the selected row, Return takes it, and Escape or the key of the popup's
command closes it. In the side panel, Up and Down move the selected row and show its file as a
press on the row does, while the focus stays in the side panel; a held key only moves the rows
and shows the file of the row at which it comes to rest. Left and Right collapse and expand a
directory, Return gives the focus to the editor with the file of the selected row, and Escape
gives the focus back to the editor. A press in the side panel gives it the focus: the file of
the pressed row is shown, and Up and Down go on from that row. That focus follows the pointer:
it goes back to the editor as soon as the pointer is out of the side panel, without a press.
The focus that Shift+Command+E or Shift+Command+K gave stays wherever the pointer is. A question
is answered with Return (the default button), Escape (the last button) or the first letter of a
label.

A file that the side panel only shows, by a press on its row or by Up and Down, gets no tab of
its own: it is shown in the preview tab, whose name the tab strip writes in italics, and the
next file that is shown this way takes the place of that tab. Looking through files leaves one
tab behind. The preview tab is kept, as a tab like every other, when its document is edited, by
a double press on it or on the row of its file, by Return on that row, by save as, and whenever
its file is opened in another way (Command+O, quick open, the Finder). A file that has a tab
already is shown in that tab.

Return between a pair of brackets opens a block with the caret one level deeper, and a closing
bracket typed behind nothing but indentation removes one level. Plain text gets neither.

Without soft line wrap, a horizontal scrollbar appears below the text while a line in view is
wider than the viewport or the view is scrolled sideways; its thumb can be dragged. Scrolling
sideways ends at the end of the widest line in view. A scroll gesture on a trackpad keeps to one
axis, the one it starts along, through its momentum: scrolling down does not move the text
sideways. Tabs or projects that do not fit into their strip scroll: with the `<` and `>` buttons
at its ends, with scroll events over it, and by themselves when another one becomes the active one.

The key bindings are fixed.

## Settings

`~/.config/cx/settings`, one `key = value` per line. Command+, opens it, and creates it with every
key, its default and a comment when it does not exist. The file is read again whenever it changes.

| Key | Meaning |
|---|---|
| `theme` | `dark`, `light`, or `<name>` for `~/.config/cx/themes/<name>.theme` |
| `font_family` | empty for the system's monospaced font |
| `font_size` | points; `0` for the size of the theme |
| `row_height` | multiple of the font's natural line height |
| `tab_width` | cells between tab stops |
| `indent_width`, `indent_with_spaces` | what Tab inserts |
| `detect_indentation` | a document that is already indented keeps its own style |
| `wrap_lines` | soft line wrap at the edge of the viewport |
| `show_line_numbers`, `show_ghost_rows`, `blink_caret` | |
| `restore_session` | started without arguments, reopen the projects and tabs of the last run |

## Themes

A theme file has the same `key = value` format. A color is `#RRGGBB` or `#RRGGBBAA`; a token key
takes a color and any of `bold` and `italic`; `inherits` names the built-in theme (`dark` or
`light`) that supplies every key the file leaves out.

```
inherits = dark
font_size = 13
editor_background = #1E1F22
diff_added_background = #1F3A2A
token_keyword = #CF8E6D bold
```

The keys are the colors of `ThemeColor` in `src/app/theme.h` in lower case with underscores, and
`token_<kind>` for each kind of token. A line that cannot be used is reported and skipped, so a
theme with mistakes is still a complete theme. In the two built-in themes every text has a
contrast of at least 4.5 against the background it is drawn on, except the text of a control that
is disabled; the colors of a theme file are taken as they are.

## The diff

cx reads `.git` itself, read-only: it never runs git, never writes into a repository and takes no
lock. It follows the repository through directory watches and a periodic check, so a commit, a
checkout or a fetch made elsewhere shows up by itself.

- The status line shows the branch, the base and the counts of the active tab:
  `main | base: HEAD | +5 ~4 -4`.
- The gutter and the scrollbar mark hunks: added, modified, removed.
- A project inside a repository compares against `HEAD` until a base is chosen; the choice is kept
  per project across runs. The base picker lists `main` and `master` first, then the remote
  branches of those names, then `HEAD`, then every other branch and tag by name.
- The project may be in the main work tree of a repository, in a work tree that `git worktree add`
  made (also one of a bare repository), or in a submodule.
- Repositories it cannot read (the reftable format, for example) are refused with a message in the
  status line instead of a wrong diff. Renames are shown as a removed and an added file.
- Lines are counted and compared as git does it, with one exception: without their line
  terminators. A document that differs from its base only in `\r\n` against `\n` shows no hunk.
- A last line that differs from its base line only because one of them has no newline at its end
  is modified, and shows the words `no newline` behind it.
- Ghost rows above the first line are in view when a file opens: a view that is still as its tab
  was opened goes to them when the diff arrives. A view that was moved stays where it is.
- There is no diff for a base version above 256 MB or 16,777,216 lines, and a comparison of more
  than 1,048,576 hunks is shown coarser. The status line says which.

## Your files

- A save writes a temporary file beside the target, checks what was written and then replaces the
  target in one step; mode, owner and extended attributes are kept, and the status line says when
  the owner could not be kept or the extended attributes could not be read. A file that cannot be
  replaced that way is rewritten in place with a recovery file that the next start offers if the
  rewrite did not finish.
- A file that changes on disk is loaded again when its document has no unsaved changes. A document
  with unsaved changes is kept, and saving it then asks: overwrite, reload or cancel.
- Closing a tab or quitting with unsaved documents asks first. A replace all that is still
  running in such a document is waited for, and the status line says so.
- While a document is unsaved, a recovery file in `~/Library/Application Support/cx` holds its
  text, written one second after the last edit and at the latest four seconds after the first, so
  a kill, a crash or a power loss costs at most a few seconds of typing. The next start asks about
  each recovery file it finds (restore, discard or later) and never writes to a file on its own;
  restored text is an unsaved edit that undo takes back. A document above 64 MB gets no recovery
  file, and the status line says so once, a second after the keys stop.
- A save that is killed can leave its temporary file `.cx-save-…` beside the target. The next
  start removes it, or offers its text as a recovery file when it was complete.
- A kill between a save and the next frame leaves the recovery file of the text before that save.
  The next start offers it, and restoring puts that text beside the file, never over it.
- A large file is edited through a private copy in `~/Library/Caches/cx`, so another program that
  rewrites the file cannot change the text under the editor.
- Session state is in `~/Library/Application Support/cx`.

## Limits

- No right-to-left reordering and no ligatures; an Indic conjunct takes one cell.
- Up to 16 projects and 256 open documents, and at most 256 paths on the command line. At most
  256 jobs exist at once, for loads and everything else; paths of the command line that find none
  free are opened as jobs end.
- A cut, copy or paste of more than 8 MB is refused with a message.
- Soft line wrap follows the viewport down to six cells; in a narrower one rows are cut.
- A second hard link to a file that is open opens as a second document.
- When the system refuses to watch a directory, its changes are found by listing it again every
  few seconds, and the status line says so.
- The press-and-hold accent menu of macOS is off (a held key repeats).
- The words `no newline` can be out of sight: with soft line wrap when the last row is exactly
  full, and without it behind a last line that is wider than the viewport. With ghost rows hidden,
  a line that is modified only because its base line has no newline has a marker and no reason.
- A strip too narrow for its scroll buttons gives no sign of the tabs it does not show.
- When the recovery directory is removed while cx runs, a second cx that is started meanwhile
  offers the recovery files of the first.
