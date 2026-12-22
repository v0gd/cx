#include <sys/stat.h>

#include "app_test_helpers.h"

// Highlighting after editing: programs in the six languages are edited at random through the
// application (typed text, keys, many carets, pastes, undo and redo), with the delimiters of every
// construct that spans lines among what is typed. Whenever the application is idle, the start
// state it holds for every line must be the one a lex of the whole document from line 0 gives:
// that state is all the editor area takes from the lines above when it colors a line.

static const char CPP_SAMPLE[] = R"sample(#include <cstdint>
#define MULTI(a, b) \
    do { a = b; /* inside macro */ } while (0) // trailing
// a comment that goes on \
   on the next line with "quotes" and 123
const char *raw = R"delim(line one
"not the end" )other" )delim";
const wchar_t *wide = LR"x(wide
raw)x";
char quote = '\'';
int separated = 1'000'000;
const char *continued = "a string that goes on \
on the next line";
/* block
   comment // with a line comment inside
   and "a string" */ int after_block = 3;
template <typename T> constexpr T twice(T value) noexcept { return value * 2; }
int main() {
    if (twice(2) == 4) {
        return 0;
    }
    return 1;
}
)sample";

static const char PYTHON_SAMPLE[] = R"sample(#!/usr/bin/env python3
"""A module docstring
that spans lines with 'quotes' and "more".
"""
import os

class Shape:
    '''single quoted docstring
    over lines'''
    def __init__(self, name: str = "shape") -> None:
        self.name = f"{name!r:>10} and {'nested' if name else ""}"
        self.raw = r"C:\path\n" + rb'\x00' + b"bytes"
        self.long = f"""format over
        lines {self.name} and
        more"""

    @property
    def size(self):
        match self.name:
            case "a" | 'b':
                return 0x1F + 1_000 + 1e-3 + 2j
            case _:
                return None

def continued(a, \
              b):
    text = "a string that goes on \
on the next line"
    return a + b  # a comment with "quotes"
)sample";

static const char BASH_SAMPLE[] = R"sample(#!/bin/bash
# a comment with 'quotes' and "more"
set -euo pipefail
name="world $(echo "nested $(date +%s)") and ${HOME:-/tmp}"
single='no $expansion here
over two lines'
cat <<EOF
here-document with $name and $(pwd)
EOF
cat <<-'QUOTED'
	no $expansion in a quoted here-document
	QUOTED
if [[ "$name" == w* && $# -gt 0 ]]; then
    echo $((1 + 2 << 3)) "${array[@]}" $'ansi\n'
fi
case "$1" in
    start|stop) echo "$1" ;;
    *) echo other ;;
esac
function greet() {
    local message="hello \
continued"
    echo "$message" | sed 's/a/b/' # trailing
}
for i in $(seq 1 3); do greet "$i"; done
)sample";

static const char GO_SAMPLE[] = R"sample(package main

import (
	"fmt"
	"strings"
)

/* a block comment
   over lines with "quotes" and `backticks` */

const raw = `a raw string
over lines with "quotes" and // no comment
and /* none */ either`

type Shape struct {
	Name string `json:"name"`
	Size int
}

func (s *Shape) String() string {
	r := 'x' + '\'' + '\n'
	return fmt.Sprintf("%s %d %c\n", strings.ToUpper(s.Name), 0x1F+1_000, r)
}

func main() {
	shapes := []Shape{{"a", 1}, {"b", 2}} // trailing
	for i, s := range shapes {
		if i > 0 {
			fmt.Println(s.String())
		}
	}
}
)sample";

static const char JAVASCRIPT_SAMPLE[] = R"sample(#!/usr/bin/env node
import { readFile } from 'node:fs/promises';
/* a block comment
   over lines with 'quotes' */
const pattern = /[/\]]+\/(?<name>x)/u, divided = a / b / c;
class Shape extends Base {
  static #count = 0n;
  get size() { return this.x / 2; }
  constructor(name) {
    super();
    this.name = `shape ${name} of ${`nested ${1 + 2} inner`} end
      over lines ${ { a: `in ${ "obj" }` }.a } with // no comment
      and /* none */ inside`;
  }
}
const text = 'it\'s' + "say \"hi\" \u{1F600}" + "continued \
on the next line";
function App({ items }) {
  return (
    <div className="app" data-count={items.length}>
      {items.map((item) => <li key={item}>{item}</li>)}
    </div>
  );
}
export default async function* generate() { yield* other(); } // trailing
)sample";

static const char TYPESCRIPT_SAMPLE[] = R"sample(import type { A } from "./mod";
/** a documentation comment
 * @param x over lines
 */
export abstract class Shape<T extends object = {}> implements I {
  private readonly name: string = `shape ${Shape.count++} of ${`nested ${1 + 2}`} end
    over lines`;
  protected abstract area(): number;
  get size(): number { return this.x / 2 / this.y!; }
  set size(value) { this.x = value satisfies number as number; }
}
type Fn = (a: number, b?: string) => void;
enum Color { Red = 1, Green = Red << 1 }
namespace NS { export const v = /re/g.test("x") ? 1 : 2; }
function f(this: Window, a = 1): a is number { return typeof a === "number"; }
const obj = { get: 1, set: 2, default: 8, if: 9, class: 10 } as const;
let template = `<div class="${cls}">${items.map(i => `<li>${i}</li>`).join("")}</div>`;
// a line comment with `backticks` and 'quotes'
)sample";

struct LanguageCase {
    const char *file_name;
    const char *sample;
    Language language;
};

static const LanguageCase LANGUAGE_CASES[] = {
    {"sample.cpp", CPP_SAMPLE, Language::Cpp},
    {"sample.py", PYTHON_SAMPLE, Language::Python},
    {"sample.sh", BASH_SAMPLE, Language::Bash},
    {"sample.go", GO_SAMPLE, Language::Go},
    {"sample.jsx", JAVASCRIPT_SAMPLE, Language::JavaScript},
    {"sample.ts", TYPESCRIPT_SAMPLE, Language::TypeScript},
};

// What opens, closes and escapes the constructs of the six languages, and a little ordinary text.
static const char *const SNIPPETS[] = {
    "/*",   "*/",    "//",  "\"", "'",      "`",   "\"\"\"", "'''",   "R\"x(", ")x\"", "${", "{",      "}",   "(",
    ")",    "$(",    "$((", "))", "<<EOF",  "EOF", "<<-'E'", "E",     "#",     "\\",   "[[", "]]",     "<<",  "f\"",
    "r'",   "<div>", "</",  "/>", "/",      " ",   "x",      "if",    "1",     ";",    ":",  "=",      "$'",  "esac",
    "case", "in",    "\t",  "é",  "return", "def", "func",   "class", "`${",   "#!",   "@",  "u8R\"(", ")\"",
};
constexpr uint32_t SNIPPET_COUNT = sizeof(SNIPPETS) / sizeof(SNIPPETS[0]);

static const char *const PASTES[] = {
    "/* pasted\nover\nlines */\n",
    "\"\"\"\npasted docstring\n\"\"\"\n",
    "cat <<EOF\npasted $here\nEOF\n",
    "`pasted ${\n  template\n} end`\n",
    "R\"p(pasted\nraw)p\"\n",
    "'\n",
    "*/\n",
    "x = 1\r\ny = \"two\"\r\n",
    "}\n}\n",
};
constexpr uint32_t PASTE_COUNT = sizeof(PASTES) / sizeof(PASTES[0]);

static uint64_t random_state;

static uint32_t random_below(uint32_t limit) {
    random_state = random_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)((random_state >> 33) % limit);
}

static AppDocument *active_entry() {
    return &app.documents[active_document()];
}

static void send_event(const PlatformEvent *event) {
    if (app_event_capacity(&app) == 0) app_run_frame(&app, nullptr, 0);
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, event, 1);
}

static void send_key(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    send_event(&event);
}

static void send_text(String text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = text;
    send_event(&event);
}

// The first line whose recorded start state is not the one a lex from line 0 gives, or
// INVALID_LINE when all agree and the application has nothing left to lex.
static uint64_t first_wrong_line() {
    const AppDocument *entry = active_entry();
    if (syntax_states_next_line(&entry->syntax_states) != INVALID_LINE) return 0;
    static uint8_t line_bytes[SYNTAX_LINE_SIZE_LIMIT];
    SyntaxState state = {};
    uint64_t line_count = document_line_count(&entry->document);
    for (uint64_t line = 0; line < line_count; line += 1) {
        SyntaxState held = syntax_states_at_line(&entry->syntax_states, line);
        if (memcmp(&held, &state, sizeof(SyntaxState)) != 0) return line;
        LineRange range = document_line_range(&entry->document, line);
        uint64_t size = minimum<uint64_t>(range.content_end_offset - range.start_offset, SYNTAX_LINE_SIZE_LIMIT);
        document_read(&entry->document, range.start_offset, line_bytes, size);
        uint32_t token_count = 0;
        state = syntax_lex_line(entry->language, state, {line_bytes, size}, nullptr, 0, &token_count);
    }
    return INVALID_LINE;
}

static void go_to_random_place() {
    uint64_t line_count = document_line_count(&active_entry()->document);
    char steps[96];
    snprintf(steps, sizeof(steps), "key Control+G\ntext %u:%u\nkey Return\n", 1 + random_below((uint32_t)line_count),
             1 + random_below(40));
    CHECK(run(steps));
    CHECK(app.focus == Focus::EditorArea);
}

static void press_repeatedly(Key key, uint8_t modifiers, uint32_t count) {
    for (uint32_t index = 0; index < count; index += 1) send_key(key, modifiers);
}

// One random edit; returns its name for the message of a failure.
static const char *edit_at_random() {
    constexpr uint8_t SHIFT = MODIFIER_SHIFT;
    constexpr uint8_t COMMAND = MODIFIER_COMMAND;
    constexpr uint8_t OPTION = MODIFIER_OPTION;
    uint32_t choice = random_below(100);
    if (choice < 80) go_to_random_place();
    if (choice < 30) {
        send_text(string_from_c_string(SNIPPETS[random_below(SNIPPET_COUNT)]));
        return "typed text";
    }
    if (choice < 38) {
        send_key(Key::Return, 0);
        return "Return";
    }
    if (choice < 46) {
        press_repeatedly(Key::Backspace, 0, 1 + random_below(6));
        return "Backspace";
    }
    if (choice < 52) {
        press_repeatedly(Key::Delete, 0, 1 + random_below(6));
        return "Delete";
    }
    if (choice < 57) {
        send_key(Key::K, MODIFIER_CONTROL);
        return "delete to line end";
    }
    if (choice < 63) {
        press_repeatedly(Key::Down, SHIFT, random_below(4));
        send_key(Key::L, COMMAND);
        send_key(Key::Backspace, 0);
        return "lines deleted";
    }
    if (choice < 67) {
        send_key(Key::D, SHIFT | COMMAND);
        return "lines duplicated";
    }
    if (choice < 71) {
        press_repeatedly(Key::Down, SHIFT, random_below(3));
        press_repeatedly(random_below(2) == 0 ? Key::Up : Key::Down, OPTION, 1 + random_below(3));
        return "lines moved";
    }
    if (choice < 74) {
        press_repeatedly(Key::Down, SHIFT, random_below(4));
        send_key(Key::Slash, COMMAND);
        return "line comment toggled";
    }
    if (choice < 80) {
        press_repeatedly(Key::Down, OPTION | COMMAND, 1 + random_below(5));
        send_text(string_from_c_string(SNIPPETS[random_below(SNIPPET_COUNT)]));
        if (random_below(2) == 0) send_key(Key::Return, 0);
        send_key(Key::Escape, 0);
        return "typed at many carets";
    }
    if (choice < 88) {
        go_to_random_place();
        CHECK(platform_write_clipboard_text(string_from_c_string(PASTES[random_below(PASTE_COUNT)])) == ClipboardResult::Ok);
        send_key(Key::V, COMMAND);
        return "paste";
    }
    if (choice < 95) {
        press_repeatedly(Key::Z, COMMAND, 1 + random_below(5));
        return "undo";
    }
    press_repeatedly(Key::Z, SHIFT | COMMAND, 1 + random_below(5));
    return "redo";
}

static void test_language(const LanguageCase *language_case, uint64_t seed, uint32_t edit_count) {
    StringBuilder path = string_builder_create(2048, &files.arena);
    string_builder_append(&path, test_path(&files, "tree"));
    string_builder_append(&path, string_literal("/"));
    string_builder_append(&path, string_from_c_string(language_case->file_name));
    String file_path = string_builder_string(&path);
    // Three copies, so that an opened construct has lines of every kind below it.
    StringBuilder content = string_builder_create(64 * 1024, &files.arena);
    for (uint32_t copy = 0; copy < 3; copy += 1)
        string_builder_append(&content, string_from_c_string(language_case->sample));
    CHECK(test_file_write(file_path, string_builder_string(&content)));
    app_begin(1000, 600, 1.0f, &file_path, 1);
    CHECK(active_file_is(language_case->file_name) && active_entry()->language == language_case->language);
    CHECK(first_wrong_line() == INVALID_LINE);

    random_state = seed;
    uint32_t failure_count = 0;
    uint64_t first_change_sequence = active_entry()->document.change_sequence;
    uint64_t open_line_count = 0;
    uint64_t checked_line_count = 0;
    for (uint32_t edit = 0; edit < edit_count && failure_count < 3; edit += 1) {
        const char *name = edit_at_random();
        app_run_until_idle(&app);
        uint64_t wrong_line = first_wrong_line();
        CHECK(wrong_line == INVALID_LINE);
        const AppDocument *entry = active_entry();
        uint64_t line_count = document_line_count(&entry->document);
        SyntaxState nothing_open = {};
        for (uint64_t line = 0; line < line_count; line += 1) {
            SyntaxState held = syntax_states_at_line(&entry->syntax_states, line);
            open_line_count += memcmp(&held, &nothing_open, sizeof(SyntaxState)) != 0 ? 1 : 0;
        }
        checked_line_count += line_count;
        if (wrong_line == INVALID_LINE) continue;
        failure_count += 1;
        printf("  %s seed %llu, edit %u (%s): the start state of line %llu is not that of a lex from line 0\n",
               language_case->file_name, (unsigned long long)seed, edit, name, (unsigned long long)wrong_line + 1);
    }
    uint64_t change_count = active_entry()->document.change_sequence - first_change_sequence;
    printf("  %-11s seed %llu: %u edits made %llu changes; %llu of %llu line starts checked were inside a construct\n",
           language_case->file_name, (unsigned long long)seed, edit_count, (unsigned long long)change_count,
           (unsigned long long)open_line_count, (unsigned long long)checked_line_count);
    // The edits must reach the document and open constructs over lines, or the test checks nothing.
    CHECK(change_count >= edit_count / 2 && open_line_count > 0);
    CHECK(app.question.is_open == false);
    app_end();
}

int main() {
    app_tests_begin();
    platform_test_silence_watches(true);
    CHECK(mkdir(test_c_string(test_path(&files, "tree")), 0755) == 0);
    const char *soak = getenv("CX_SOAK");
    bool is_soak = soak != nullptr && soak[0] != 0;
    uint32_t edit_count = is_soak ? 2000 : 150;
    uint32_t seed_count = is_soak ? 4 : 2;
    for (const LanguageCase &language_case : LANGUAGE_CASES) {
        for (uint32_t seed = 0; seed < seed_count; seed += 1) test_language(&language_case, 7001 + seed * 100, edit_count);
    }
    test_files_end(&files);
    return test_finish("app_syntax_edits");
}
