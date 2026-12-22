// A second check of the live document diff. The checker and the sequences here were written from
// app/document_diff.h alone: lines are compared as bytes, follow is checked against one
// diff_hunks_apply_change per change on a plain array, refine against diff_lines on each hunk, and a
// compute result that is installed late against a twin that had it at once and only followed.

#include "app/document_diff.h"
#include "base/string.h"
#include "text/line_hash.h"
#include "test.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mach/mach.h>
#include <pthread.h>
#include <unistd.h>

constexpr uint64_t TEXT_CAPACITY = 16384;
constexpr uint64_t TEXT_SIZE_GOAL = 2048;
constexpr uint64_t LINE_CAPACITY = TEXT_CAPACITY + 1;
constexpr uint64_t HUNK_CAPACITY = LINE_CAPACITY;
constexpr uint32_t BASE_COUNT = 3;
constexpr uint64_t EDIT_CAPACITY = 24;

struct TextLines {
    const uint8_t *text;
    uint64_t line_count;
    // The lines a diff counts (diff/diff.h): not the last line when it is empty. When the last
    // line is not empty it has no newline, and its hash is not that of its bytes.
    uint64_t diffed_line_count;
    uint64_t starts[LINE_CAPACITY];
    uint64_t content_sizes[LINE_CAPACITY];
    uint64_t hashes[LINE_CAPACITY];
};

static void text_lines_split(TextLines *lines, const uint8_t *text, uint64_t size) {
    lines->text = text;
    lines->line_count = 0;
    uint64_t start = 0;
    for (uint64_t offset = 0; offset <= size; ++offset) {
        if (offset < size && text[offset] != '\n') continue;
        uint64_t content_end = offset;
        if (offset < size && content_end > start && text[content_end - 1] == '\r') content_end -= 1;
        lines->starts[lines->line_count] = start;
        lines->content_sizes[lines->line_count] = content_end - start;
        lines->hashes[lines->line_count] = line_hash({text + start, content_end - start});
        lines->line_count += 1;
        start = offset + 1;
    }
    uint64_t last_line = lines->line_count - 1;
    bool has_unterminated_line = lines->content_sizes[last_line] > 0;
    lines->diffed_line_count = has_unterminated_line ? lines->line_count : last_line;
    if (has_unterminated_line) lines->hashes[last_line] = ~lines->hashes[last_line];
}

// Of lines a diff counts: the same bytes, and a newline behind both or behind neither.
static bool text_lines_are_equal(const TextLines *a, uint64_t line_a, const TextLines *b, uint64_t line_b) {
    if ((line_a + 1 == a->line_count) != (line_b + 1 == b->line_count)) return false;
    if (a->content_sizes[line_a] != b->content_sizes[line_b]) return false;
    return memcmp(a->text + a->starts[line_a], b->text + b->starts[line_b], a->content_sizes[line_a]) == 0;
}

// Null when the hunks ascend, do not touch, lie inside both texts and the lines outside them are
// the same bytes, one for one; otherwise what is wrong.
static const char *hunks_find_fault(const DiffHunk *hunks, uint64_t hunk_count, const TextLines *base,
                                    const TextLines *document) {
    uint64_t base_line = 0;
    uint64_t document_line = 0;
    for (uint64_t hunk_index = 0; hunk_index <= hunk_count; ++hunk_index) {
        DiffHunk hunk = {base->diffed_line_count, 0, document->diffed_line_count, 0};
        if (hunk_index < hunk_count) {
            hunk = hunks[hunk_index];
            if (hunk.base_line_count == 0 && hunk.document_line_count == 0) return "a hunk without lines";
            if (hunk.base_first_line > base->diffed_line_count ||
                hunk.base_line_count > base->diffed_line_count - hunk.base_first_line) {
                return "a hunk outside the base";
            }
            if (hunk.document_first_line > document->diffed_line_count ||
                hunk.document_line_count > document->diffed_line_count - hunk.document_first_line) {
                return "a hunk outside the document";
            }
        }
        if (hunk.base_first_line < base_line || hunk.document_first_line < document_line) return "hunks do not ascend";
        if (hunk.base_first_line - base_line != hunk.document_first_line - document_line) {
            return "a different number of lines between hunks on the two sides";
        }
        uint64_t equal_line_count = hunk.base_first_line - base_line;
        if (hunk_index > 0 && hunk_index < hunk_count && equal_line_count == 0) return "hunks touch";
        for (uint64_t line = 0; line < equal_line_count; ++line) {
            if (!text_lines_are_equal(base, base_line + line, document, document_line + line)) {
                return "lines outside the hunks differ";
            }
        }
        base_line = hunk.base_first_line + hunk.base_line_count;
        document_line = hunk.document_first_line + hunk.document_line_count;
    }
    return nullptr;
}

// What follow makes of the last hunk after one diff_hunks_apply_change per change, which counts the
// empty last line of a text as a line.
static void hunks_keep_diffed_lines(Array<DiffHunk> *hunks, uint64_t base_line_count, uint64_t document_line_count) {
    if (hunks->count == 0) return;
    DiffHunk *hunk = &hunks->items[hunks->count - 1];
    uint64_t base_end_line = minimum(hunk->base_first_line + hunk->base_line_count, base_line_count);
    uint64_t document_end_line = minimum(hunk->document_first_line + hunk->document_line_count, document_line_count);
    hunk->base_first_line = minimum(hunk->base_first_line, base_end_line);
    hunk->document_first_line = minimum(hunk->document_first_line, document_end_line);
    hunk->base_line_count = base_end_line - hunk->base_first_line;
    hunk->document_line_count = document_end_line - hunk->document_first_line;
    if (hunk->base_line_count == 0 && hunk->document_line_count == 0) hunks->count -= 1;
}

static bool hunks_are_equal(const DiffHunk *a, uint64_t a_count, const DiffHunk *b, uint64_t b_count) {
    return a_count == b_count && (a_count == 0 || memcmp(a, b, a_count * sizeof(DiffHunk)) == 0);
}

struct DiffState {
    Array<DiffHunk> hunks;
    bool has_hunks;
    bool needs_compute;
    uint64_t followed_change_sequence;
    uint64_t hunks_generation;
    DocumentLineRange touched_ranges[DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT];
    uint32_t touched_range_count;
};

static void diff_state_capture(DiffState *state, const DocumentDiff *diff) {
    array_clear(&state->hunks);
    DiffHunk *hunks = array_append(&state->hunks, diff->hunks.count);
    if (diff->hunks.count > 0) memcpy(hunks, diff->hunks.items, diff->hunks.count * sizeof(DiffHunk));
    state->has_hunks = diff->has_hunks;
    state->needs_compute = diff->needs_compute;
    state->followed_change_sequence = diff->followed_change_sequence;
    state->hunks_generation = diff->hunks_generation;
    memcpy(state->touched_ranges, diff->touched_ranges, sizeof(state->touched_ranges));
    state->touched_range_count = diff->touched_range_count;
}

static bool diff_state_has_same_hunks(const DiffState *state, const DocumentDiff *diff) {
    return state->has_hunks == diff->has_hunks &&
           hunks_are_equal(state->hunks.items, state->hunks.count, diff->hunks.items, diff->hunks.count);
}

static bool diff_state_has_same_touched_ranges(const DiffState *state, const DocumentDiff *diff) {
    return state->touched_range_count == diff->touched_range_count &&
           memcmp(state->touched_ranges, diff->touched_ranges, diff->touched_range_count * sizeof(DocumentLineRange)) == 0;
}

// A second diff in the state of `diff`, made through the members the header declares.
static void diff_copy(DocumentDiff *copy, const DocumentDiff *diff) {
    document_diff_create_with_hunk_capacity(copy, diff->hunks.capacity);
    DiffHunk *hunks = array_append(&copy->hunks, diff->hunks.count);
    if (diff->hunks.count > 0) memcpy(hunks, diff->hunks.items, diff->hunks.count * sizeof(DiffHunk));
    copy->base_kind = diff->base_kind;
    copy->base_line_count = diff->base_line_count;
    copy->has_hunks = diff->has_hunks;
    copy->followed_change_sequence = diff->followed_change_sequence;
    memcpy(copy->touched_ranges, diff->touched_ranges, sizeof(copy->touched_ranges));
    copy->touched_range_count = diff->touched_range_count;
    copy->needs_compute = diff->needs_compute;
    copy->hunks_generation = diff->hunks_generation;
}

struct PendingResult {
    bool is_waiting;
    uint64_t change_sequence;
    uint64_t line_count;
    Array<DiffHunk> hunks;
    // Had the result installed at once and only follows.
    DocumentDiff twin;
    bool does_twin_follow_every_step;
};

struct Harness {
    uint64_t seed;
    uint64_t step;
    const char *operation;
    uint64_t random_state;
    bool has_failed;
    uint64_t line_limit;

    uint8_t original_text[TEXT_CAPACITY];
    Document document;
    uint8_t text[TEXT_CAPACITY];
    uint64_t text_size;
    TextLines document_lines;
    uint64_t next_undo_group;

    uint8_t base_texts[BASE_COUNT][TEXT_CAPACITY];
    DiffBase bases[BASE_COUNT];
    TextLines base_lines[BASE_COUNT];
    uint32_t base_index;

    DocumentDiff diff;
    uint64_t hunk_capacity;
    // Per line of the document as the diff has followed it: changed since refine looked at it.
    bool is_line_touched[LINE_CAPACITY];
    uint64_t touched_line_count;
    PendingResult pending;

    DiffState before;
    Array<DiffHunk> expected_hunks;
    Array<DiffHunk> found_hunks;
    Arena scratch;
    Arena snapshot_arena;
};

static Harness harness_storage;

static void diff_state_print(const char *name, bool has_hunks, bool needs_compute, const DiffHunk *hunks,
                             uint64_t hunk_count, const DocumentLineRange *ranges, uint32_t range_count) {
    printf("  %s: has_hunks %d needs_compute %d hunks", name, has_hunks, needs_compute);
    for (uint64_t hunk_index = 0; hunk_index < hunk_count && hunk_index < 40; ++hunk_index) {
        printf(" [%llu+%llu|%llu+%llu]", (unsigned long long)hunks[hunk_index].base_first_line,
               (unsigned long long)hunks[hunk_index].base_line_count,
               (unsigned long long)hunks[hunk_index].document_first_line,
               (unsigned long long)hunks[hunk_index].document_line_count);
    }
    printf(" touched");
    for (uint32_t range_index = 0; range_index < range_count; ++range_index) {
        printf(" %llu+%llu", (unsigned long long)ranges[range_index].first_line,
               (unsigned long long)ranges[range_index].line_count);
    }
    printf("\n");
}

static void harness_fail(Harness *harness, const char *what) {
    if (!harness->has_failed) {
        printf("seed %llu step %llu %s: %s (hunk capacity %llu, line limit %llu, %llu base lines, %llu document lines)\n",
               (unsigned long long)harness->seed, (unsigned long long)harness->step, harness->operation, what,
               (unsigned long long)harness->hunk_capacity, (unsigned long long)harness->line_limit,
               (unsigned long long)harness->base_lines[harness->base_index].line_count,
               (unsigned long long)harness->document_lines.line_count);
        const DiffState *before = &harness->before;
        const DocumentDiff *diff = &harness->diff;
        diff_state_print("before", before->has_hunks, before->needs_compute, before->hunks.items, before->hunks.count,
                         before->touched_ranges, before->touched_range_count);
        diff_state_print("after", diff->has_hunks, diff->needs_compute, diff->hunks.items, diff->hunks.count,
                         diff->touched_ranges, diff->touched_range_count);
        printf("  expected:");
        for (uint64_t hunk_index = 0; hunk_index < harness->expected_hunks.count && hunk_index < 40; ++hunk_index) {
            const DiffHunk *hunk = &harness->expected_hunks.items[hunk_index];
            printf(" [%llu+%llu|%llu+%llu]", (unsigned long long)hunk->base_first_line,
                   (unsigned long long)hunk->base_line_count, (unsigned long long)hunk->document_first_line,
                   (unsigned long long)hunk->document_line_count);
        }
        printf("\n");
    }
    harness->has_failed = true;
    CHECK(false);
}

#define EXPECT(harness, condition)                                                                                          \
    do {                                                                                                                    \
        test_check_count += 1;                                                                                              \
        if (!(condition)) harness_fail(harness, #condition);                                                                \
    } while (false)

static uint64_t random_below(uint64_t *state, uint64_t limit) {
    return random_next(state) % limit;
}

static uint64_t text_generate(uint64_t *state, uint8_t *text, uint64_t line_limit) {
    static const char *const CONTENTS[] = {"", "a", "b", "c", "a", "b", "ab", "{", "}", "a\r", "\r"};
    uint64_t line_count = random_below(state, line_limit + 1);
    uint64_t size = 0;
    for (uint64_t line = 0; line < line_count; ++line) {
        const char *content = CONTENTS[random_below(state, sizeof(CONTENTS) / sizeof(CONTENTS[0]))];
        uint64_t content_size = strlen(content);
        memcpy(text + size, content, content_size);
        size += content_size;
        if (line + 1 == line_count && random_below(state, 3) == 0) break;
        if (random_below(state, 8) == 0) text[size++] = '\r';
        text[size++] = '\n';
    }
    return size;
}

// The lines of `text` with some of them left out, changed or given a line in front: many small hunks.
static uint64_t text_copy_with_changed_lines(uint64_t *state, const uint8_t *text, uint64_t size, uint8_t *copy) {
    uint64_t copy_size = 0;
    uint64_t line_start = 0;
    for (uint64_t offset = 0; offset < size; ++offset) {
        if (text[offset] != '\n' && offset + 1 < size) continue;
        uint64_t choice = random_below(state, 12);
        if (choice == 0) copy[copy_size++] = 'c';
        if (choice == 1) {
            copy[copy_size++] = 'a';
            copy[copy_size++] = '\n';
        }
        if (choice != 2) {
            memcpy(copy + copy_size, text + line_start, offset + 1 - line_start);
            copy_size += offset + 1 - line_start;
        }
        line_start = offset + 1;
    }
    return copy_size;
}

static void harness_read_document(Harness *harness) {
    ASSERT(harness->document.size <= TEXT_CAPACITY);
    harness->text_size = harness->document.size;
    document_read(&harness->document, 0, harness->text, harness->text_size);
    text_lines_split(&harness->document_lines, harness->text, harness->text_size);
    ASSERT(harness->document_lines.line_count == document_line_count(&harness->document));
}

static void touched_lines_reset(Harness *harness, uint64_t line_count) {
    memset(harness->is_line_touched, 0, sizeof(harness->is_line_touched));
    harness->touched_line_count = line_count;
}

static void touched_lines_apply_change(Harness *harness, const DocumentChange *change) {
    uint64_t removed_count = change->removed_newline_count + 1;
    uint64_t inserted_count = change->inserted_newline_count + 1;
    ASSERT(change->first_line + removed_count <= harness->touched_line_count);
    bool *first = harness->is_line_touched + change->first_line;
    memmove(first + inserted_count, first + removed_count,
            (harness->touched_line_count - change->first_line - removed_count) * sizeof(bool));
    memset(first, 1, inserted_count * sizeof(bool));
    harness->touched_line_count = harness->touched_line_count - removed_count + inserted_count;
}

static bool touched_ranges_have_line(const DocumentDiff *diff, uint64_t line) {
    for (uint32_t range_index = 0; range_index < diff->touched_range_count; ++range_index) {
        DocumentLineRange range = diff->touched_ranges[range_index];
        if (line >= range.first_line && line - range.first_line < range.line_count) return true;
    }
    return false;
}

// What must hold after every call, whatever it was. The diff has followed up to the text in
// document_lines when `is_current` is set.
static void harness_check_diff(Harness *harness, const DocumentDiff *diff, bool is_current) {
    const DiffState *before = &harness->before;
    EXPECT(harness, diff->staged_hunks.count == 0 && diff->refine_hashes.count == 0 && diff->refine_hunks.count == 0);
    EXPECT(harness, diff->hunks_generation >= before->hunks_generation);
    if (diff == &harness->diff && !diff_state_has_same_hunks(before, diff)) {
        EXPECT(harness, diff->hunks_generation > before->hunks_generation);
    }
    EXPECT(harness, diff->touched_range_count <= DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT);
    if (!diff->has_hunks) {
        EXPECT(harness, diff->hunks.count == 0);
        EXPECT(harness, diff->touched_range_count == 0);
    }
    if (diff->base_kind == DiffBaseKind::None) {
        EXPECT(harness, !diff->has_hunks && !diff->needs_compute);
    }
    if (diff->base_kind == DiffBaseKind::Absent) {
        EXPECT(harness, diff->has_hunks && !diff->needs_compute && diff->touched_range_count == 0);
        EXPECT(harness, diff->hunks.count <= 1);
        if (is_current) EXPECT(harness, diff->hunks.count == (harness->document_lines.diffed_line_count > 0 ? 1 : 0));
        if (diff->hunks.count == 1 && is_current) {
            DiffHunk hunk = diff->hunks.items[0];
            EXPECT(harness, hunk.base_first_line == 0 && hunk.base_line_count == 0 && hunk.document_first_line == 0);
            EXPECT(harness, hunk.document_line_count == harness->document_lines.diffed_line_count);
        }
    }
    if (diff->base_kind == DiffBaseKind::Present) {
        if (!diff->has_hunks && before->has_hunks && diff == &harness->diff) EXPECT(harness, diff->needs_compute);
        if (diff->has_hunks && is_current) {
            const char *fault = hunks_find_fault(diff->hunks.items, diff->hunks.count,
                                                 &harness->base_lines[harness->base_index], &harness->document_lines);
            if (fault != nullptr) harness_fail(harness, fault);
            uint64_t line_count = harness->document_lines.line_count;
            for (uint32_t range_index = 0; range_index < diff->touched_range_count; ++range_index) {
                DocumentLineRange range = diff->touched_ranges[range_index];
                EXPECT(harness, range.line_count > 0);
                EXPECT(harness, range.first_line < line_count && range.line_count <= line_count - range.first_line);
                if (range_index > 0) {
                    DocumentLineRange previous = diff->touched_ranges[range_index - 1];
                    EXPECT(harness, range.first_line > previous.first_line + previous.line_count);
                }
            }
        }
    }
}

// A touched empty last line is in no hunk: refine looks at the line in front of it instead.
static void touched_lines_keep_diffed(Harness *harness) {
    uint64_t diffed_line_count = harness->document_lines.diffed_line_count;
    if (diffed_line_count == harness->touched_line_count || !harness->is_line_touched[diffed_line_count]) return;
    harness->is_line_touched[diffed_line_count] = false;
    if (diffed_line_count > 0) harness->is_line_touched[diffed_line_count - 1] = true;
}

static void harness_check_touched_lines_are_in_ranges(Harness *harness) {
    const DocumentDiff *diff = &harness->diff;
    EXPECT(harness, harness->touched_line_count == harness->document_lines.line_count);
    for (uint64_t line = 0; line < harness->touched_line_count; ++line) {
        if (harness->is_line_touched[line] && !touched_ranges_have_line(diff, line)) {
            harness_fail(harness, "a changed line that refine has not looked at is in no touched range");
            return;
        }
    }
}

static void harness_create(Harness *harness, uint64_t seed) {
    memset((void *)harness, 0, sizeof(*harness));
    harness->seed = seed;
    harness->operation = "create";
    harness->random_state = seed * 0x9E3779B97F4A7C15ull + 1;
    uint64_t *state = &harness->random_state;
    uint64_t line_limit = random_below(state, 3) == 0 ? 4 : random_below(state, 3) == 0 ? 500 : 40;
    uint64_t original_size = text_generate(state, harness->original_text, line_limit);
    bool is_created =
        document_create(&harness->document, {harness->original_text, original_size}, 1 + random_below(state, 100), nullptr);
    ASSERT(is_created);
    harness_read_document(harness);
    harness->next_undo_group = 1;
    for (uint32_t base_index = 0; base_index < BASE_COUNT; ++base_index) {
        uint64_t size;
        uint64_t choice = random_below(state, 3);
        if (choice == 0) {
            size = text_generate(state, harness->base_texts[base_index], line_limit);
        } else if (choice == 1) {
            size = original_size;
            memcpy(harness->base_texts[base_index], harness->original_text, original_size);
        } else {
            size =
                text_copy_with_changed_lines(state, harness->original_text, original_size, harness->base_texts[base_index]);
        }
        DiffBaseResult result =
            diff_base_create(&harness->bases[base_index], {harness->base_texts[base_index], size}, nullptr);
        ASSERT(result == DiffBaseResult::Ok);
        text_lines_split(&harness->base_lines[base_index], harness->base_texts[base_index], size);
        EXPECT(harness, harness->bases[base_index].hashes.count == harness->base_lines[base_index].diffed_line_count);
        EXPECT(harness,
               document_line_count(&harness->bases[base_index].document) == harness->base_lines[base_index].line_count);
        EXPECT(harness, memcmp(harness->bases[base_index].hashes.items, harness->base_lines[base_index].hashes,
                               harness->base_lines[base_index].diffed_line_count * sizeof(uint64_t)) == 0);
    }
    harness->hunk_capacity = random_below(state, 4) == 0 ? 1 + random_below(state, 6) : DOCUMENT_DIFF_HUNK_LIMIT;
    document_diff_create_with_hunk_capacity(&harness->diff, harness->hunk_capacity);
    harness->before.hunks = array_create<DiffHunk>(HUNK_CAPACITY);
    harness->expected_hunks = array_create<DiffHunk>(HUNK_CAPACITY);
    harness->found_hunks = array_create<DiffHunk>(HUNK_CAPACITY);
    harness->pending.hunks = array_create<DiffHunk>(HUNK_CAPACITY);
    harness->scratch = arena_create(LINE_CAPACITY * 2 * DIFF_SCRATCH_SIZE_PER_LINE);
    harness->snapshot_arena = arena_create(1ull << 20);
}

static void harness_drop_pending(Harness *harness) {
    if (harness->pending.is_waiting) document_diff_destroy(&harness->pending.twin);
    harness->pending.is_waiting = false;
}

static void harness_destroy(Harness *harness) {
    harness_drop_pending(harness);
    document_diff_destroy(&harness->diff);
    for (uint32_t base_index = 0; base_index < BASE_COUNT; ++base_index) diff_base_destroy(&harness->bases[base_index]);
    document_destroy(&harness->document);
    array_destroy(&harness->before.hunks);
    array_destroy(&harness->expected_hunks);
    array_destroy(&harness->found_hunks);
    array_destroy(&harness->pending.hunks);
    arena_destroy(&harness->scratch);
    arena_destroy(&harness->snapshot_arena);
}

static const DiffBase *harness_base(const Harness *harness) {
    return harness->diff.base_kind == DiffBaseKind::Present ? &harness->bases[harness->base_index] : nullptr;
}

static void harness_set_base(Harness *harness) {
    harness->operation = "set_base";
    uint64_t *state = &harness->random_state;
    DocumentDiff *diff = &harness->diff;
    uint64_t choice = random_below(state, 8);
    DiffBaseKind kind = choice == 0 ? DiffBaseKind::None : choice == 1 ? DiffBaseKind::Absent : DiffBaseKind::Present;
    harness->base_index = (uint32_t)random_below(state, BASE_COUNT);
    harness_drop_pending(harness);
    diff_state_capture(&harness->before, diff);
    document_diff_set_base(diff, &harness->document, kind, harness->bases[harness->base_index].hashes.count);
    EXPECT(harness, diff->base_kind == kind);
    EXPECT(harness, diff->followed_change_sequence == harness->document.change_sequence);
    EXPECT(harness, diff->touched_range_count == 0);
    EXPECT(harness, diff->has_hunks == (kind == DiffBaseKind::Absent));
    EXPECT(harness, diff->needs_compute == (kind == DiffBaseKind::Present));
    // The lines inside the hunks are those of another base now, whatever the hunks are.
    EXPECT(harness, diff->hunks_generation > harness->before.hunks_generation);
    harness_check_diff(harness, diff, true);
    touched_lines_reset(harness, harness->document_lines.line_count);
}

static void harness_follow(Harness *harness) {
    harness->operation = "follow";
    DocumentDiff *diff = &harness->diff;
    DiffState *before = &harness->before;
    diff_state_capture(before, diff);
    const DocumentChange *changes;
    uint64_t change_count;
    bool has_changes = document_changes_since(&harness->document, diff->followed_change_sequence, &changes, &change_count);

    array_clear(&harness->expected_hunks);
    bool is_expected_to_fit = harness->hunk_capacity >= before->hunks.count;
    if (is_expected_to_fit && has_changes && before->has_hunks && diff->base_kind == DiffBaseKind::Present) {
        Array<DiffHunk> expected = harness->expected_hunks;
        expected.capacity = minimum(harness->hunk_capacity, HUNK_CAPACITY);
        memcpy(array_append(&expected, before->hunks.count), before->hunks.items, before->hunks.count * sizeof(DiffHunk));
        for (uint64_t change_index = 0; change_index < change_count && is_expected_to_fit; ++change_index) {
            const DocumentChange *change = &changes[change_index];
            is_expected_to_fit = diff_hunks_apply_change(&expected, change->first_line, change->removed_newline_count,
                                                         change->inserted_newline_count);
            touched_lines_apply_change(harness, change);
        }
        if (is_expected_to_fit && change_count > 0) {
            hunks_keep_diffed_lines(&expected, harness->base_lines[harness->base_index].diffed_line_count,
                                    harness->document_lines.diffed_line_count);
            touched_lines_keep_diffed(harness);
        }
        harness->expected_hunks.count = expected.count;
    }

    document_diff_follow(diff, &harness->document);

    EXPECT(harness, diff->followed_change_sequence == harness->document.change_sequence);
    harness_check_diff(harness, diff, true);
    if (diff->base_kind != DiffBaseKind::Present) {
        return;
    }
    if (!before->has_hunks) {
        EXPECT(harness, !diff->has_hunks);
        EXPECT(harness, diff->needs_compute || !before->needs_compute);
        return;
    }
    if (has_changes && change_count == 0) {
        EXPECT(harness, diff_state_has_same_hunks(before, diff) && diff_state_has_same_touched_ranges(before, diff));
        EXPECT(harness, diff->hunks_generation == before->hunks_generation && diff->needs_compute == before->needs_compute);
        return;
    }
    EXPECT(harness, diff->needs_compute);
    EXPECT(harness, diff->hunks_generation > before->hunks_generation);
    EXPECT(harness, diff->has_hunks == (has_changes && is_expected_to_fit));
    if (diff->has_hunks && has_changes && is_expected_to_fit) {
        if (!hunks_are_equal(diff->hunks.items, diff->hunks.count, harness->expected_hunks.items,
                             harness->expected_hunks.count)) {
            harness_fail(harness, "the hunks are not those of one diff_hunks_apply_change per change");
        }
        harness_check_touched_lines_are_in_ranges(harness);
    }
}

static bool range_overlaps_hunk(DocumentLineRange range, DiffHunk hunk) {
    return hunk.document_first_line < range.first_line + range.line_count &&
           range.first_line < hunk.document_first_line + hunk.document_line_count;
}

// The hunks a refine call without a line limit leaves, in expected_hunks. False when they are not
// known because they do not fit into the hunks array of the diff.
static bool harness_expect_refined_hunks(Harness *harness, const DiffState *before, bool *needs_compute) {
    const TextLines *base = &harness->base_lines[harness->base_index];
    const TextLines *document = &harness->document_lines;
    Array<DiffHunk> *expected = &harness->expected_hunks;
    array_clear(expected);
    *needs_compute = before->needs_compute;
    bool is_known = true;
    for (uint64_t hunk_index = 0; hunk_index < before->hunks.count; ++hunk_index) {
        DiffHunk hunk = before->hunks.items[hunk_index];
        bool is_touched = false;
        for (uint32_t range_index = 0; range_index < before->touched_range_count; ++range_index) {
            is_touched = is_touched || range_overlaps_hunk(before->touched_ranges[range_index], hunk);
        }
        if (!is_touched || hunk.base_line_count == 0 || hunk.document_line_count == 0) {
            *array_append(expected) = hunk;
            continue;
        }
        Array<DiffHunk> *found = &harness->found_hunks;
        array_clear(found);
        bool is_exact = diff_lines(base->hashes + hunk.base_first_line, hunk.base_line_count,
                                   document->hashes + hunk.document_first_line, hunk.document_line_count,
                                   DOCUMENT_DIFF_REFINE_WORK_LIMIT, &harness->scratch, found, nullptr);
        if (!is_exact) *needs_compute = true;
        uint64_t rest_count = before->hunks.count - hunk_index - 1;
        if (expected->count + found->count + rest_count > harness->hunk_capacity) {
            *needs_compute = true;
            is_known = false;
            *array_append(expected) = hunk;
            continue;
        }
        for (uint64_t found_index = 0; found_index < found->count; ++found_index) {
            DiffHunk found_hunk = found->items[found_index];
            found_hunk.base_first_line += hunk.base_first_line;
            found_hunk.document_first_line += hunk.document_first_line;
            *array_append(expected) = found_hunk;
        }
    }
    return is_known;
}

static bool hunk_is_one_of(DiffHunk hunk, const DiffHunk *hunks, uint64_t hunk_count) {
    for (uint64_t hunk_index = 0; hunk_index < hunk_count; ++hunk_index) {
        if (memcmp(&hunk, &hunks[hunk_index], sizeof(DiffHunk)) == 0) return true;
    }
    return false;
}

static bool hunk_is_inside_one_of(DiffHunk hunk, const DiffHunk *hunks, uint64_t hunk_count) {
    for (uint64_t hunk_index = 0; hunk_index < hunk_count; ++hunk_index) {
        DiffHunk outer = hunks[hunk_index];
        if (hunk.base_first_line >= outer.base_first_line &&
            hunk.base_first_line + hunk.base_line_count <= outer.base_first_line + outer.base_line_count &&
            hunk.document_first_line >= outer.document_first_line &&
            hunk.document_first_line + hunk.document_line_count <= outer.document_first_line + outer.document_line_count) {
            return true;
        }
    }
    return false;
}

static void harness_refine(Harness *harness) {
    harness->operation = "refine";
    static const uint64_t LINE_LIMITS[] = {0, 0, 1, 1, 2, 3, 5, 8, 20, 100, UINT64_MAX};
    uint64_t *state = &harness->random_state;
    uint64_t line_limit = LINE_LIMITS[random_below(state, sizeof(LINE_LIMITS) / sizeof(LINE_LIMITS[0]))];
    harness->line_limit = line_limit;
    DocumentDiff *diff = &harness->diff;
    DiffState *before = &harness->before;
    diff_state_capture(before, diff);
    uint64_t scratch_used_size = harness->scratch.used_size;
    bool is_current = diff->followed_change_sequence == harness->document.change_sequence;

    if (!is_current || diff->base_kind != DiffBaseKind::Present || !diff->has_hunks) {
        bool is_unfinished =
            document_diff_refine(diff, &harness->document, harness_base(harness), line_limit, &harness->scratch);
        EXPECT(harness, is_unfinished == (before->touched_range_count > 0));
        EXPECT(harness, diff_state_has_same_hunks(before, diff) && diff_state_has_same_touched_ranges(before, diff));
        EXPECT(harness, diff->hunks_generation == before->hunks_generation && diff->needs_compute == before->needs_compute);
        EXPECT(harness, diff->followed_change_sequence == before->followed_change_sequence);
        return;
    }

    bool expected_needs_compute;
    bool is_known = harness_expect_refined_hunks(harness, before, &expected_needs_compute);
    DocumentDiff whole;
    diff_copy(&whole, diff);
    bool is_whole_unfinished =
        document_diff_refine(&whole, &harness->document, harness_base(harness), UINT64_MAX, &harness->scratch);
    EXPECT(harness, !is_whole_unfinished && whole.touched_range_count == 0);
    EXPECT(harness, harness->scratch.used_size == scratch_used_size);
    harness_check_diff(harness, &whole, true);
    if (is_known) {
        if (!hunks_are_equal(whole.hunks.items, whole.hunks.count, harness->expected_hunks.items,
                             harness->expected_hunks.count)) {
            harness_fail(harness, "refine without a line limit did not leave diff_lines of every touched hunk");
        }
        EXPECT(harness, whole.needs_compute == expected_needs_compute);
    } else {
        EXPECT(harness, whole.needs_compute);
    }
    EXPECT(harness, (whole.hunks_generation > before->hunks_generation) || diff_state_has_same_hunks(before, &whole));

    uint64_t call_limit = random_below(state, 3) == 0 ? 1 : before->hunks.count + before->touched_range_count + 2;
    bool is_unfinished = true;
    for (uint64_t call = 0; call < call_limit && is_unfinished; ++call) {
        uint64_t generation = diff->hunks_generation;
        uint64_t hunk_count = diff->hunks.count;
        is_unfinished = document_diff_refine(diff, &harness->document, harness_base(harness), line_limit, &harness->scratch);
        EXPECT(harness, is_unfinished == (diff->touched_range_count > 0));
        EXPECT(harness, harness->scratch.used_size == scratch_used_size);
        EXPECT(harness, diff->needs_compute || !before->needs_compute);
        if (diff->hunks.count != hunk_count) EXPECT(harness, diff->hunks_generation > generation);
        harness_check_diff(harness, diff, true);
        for (uint64_t hunk_index = 0; hunk_index < diff->hunks.count; ++hunk_index) {
            if (!hunk_is_inside_one_of(diff->hunks.items[hunk_index], before->hunks.items, before->hunks.count)) {
                harness_fail(harness, "refine made a hunk that is not inside a hunk it started from");
            }
        }
    }
    if (line_limit == 0) {
        EXPECT(harness, diff_state_has_same_hunks(before, diff) && diff_state_has_same_touched_ranges(before, diff));
        EXPECT(harness, diff->hunks_generation == before->hunks_generation && diff->needs_compute == before->needs_compute);
    } else if (call_limit > 1) {
        EXPECT(harness, !is_unfinished);
        if (is_known && !is_unfinished) {
            if (!hunks_are_equal(whole.hunks.items, whole.hunks.count, diff->hunks.items, diff->hunks.count)) {
                harness_fail(harness, "refine in steps did not leave the hunks of refine without a line limit");
            }
            EXPECT(harness, diff->needs_compute == whole.needs_compute);
        }
    }
    document_diff_destroy(&whole);

    for (uint64_t line = 0; line < harness->touched_line_count; ++line) {
        if (!touched_ranges_have_line(diff, line)) harness->is_line_touched[line] = false;
    }
    // A hunk no touched range overlapped stays as it was.
    for (uint64_t hunk_index = 0; hunk_index < before->hunks.count; ++hunk_index) {
        DiffHunk hunk = before->hunks.items[hunk_index];
        bool is_touched = false;
        for (uint32_t range_index = 0; range_index < before->touched_range_count; ++range_index) {
            is_touched = is_touched || range_overlaps_hunk(before->touched_ranges[range_index], hunk);
        }
        if (!is_touched && !hunk_is_one_of(hunk, diff->hunks.items, diff->hunks.count)) {
            harness_fail(harness, "refine changed a hunk no touched range overlapped");
        }
    }
}

static void harness_compute(Harness *harness) {
    harness->operation = "compute";
    if (harness->diff.base_kind != DiffBaseKind::Present) return;
    static const uint64_t WORK_LIMITS[] = {UINT64_MAX, UINT64_MAX, UINT64_MAX, 1ull << 20, 64, 1, 0};
    uint64_t *state = &harness->random_state;
    uint64_t work_limit = WORK_LIMITS[random_below(state, sizeof(WORK_LIMITS) / sizeof(WORK_LIMITS[0]))];
    PendingResult *pending = &harness->pending;
    harness_drop_pending(harness);
    const TextLines *base = &harness->base_lines[harness->base_index];
    const TextLines *document = &harness->document_lines;

    arena_rewind(&harness->snapshot_arena, 0);
    DocumentSnapshot snapshot;
    bool has_snapshot = document_snapshot_create(&snapshot, &harness->document, &harness->snapshot_arena);
    ASSERT(has_snapshot);
    array_clear(&pending->hunks);
    JobControl control = {};
    DocumentDiffResult result =
        document_diff_compute(&snapshot, &harness->bases[harness->base_index], work_limit, &pending->hunks, &control);
    EXPECT(harness, control.total_size.load() == snapshot.size);
    EXPECT(harness, control.done_size.load() <= snapshot.size);

    array_clear(&harness->expected_hunks);
    bool is_exact = diff_lines(base->hashes, base->diffed_line_count, document->hashes, document->diffed_line_count,
                               work_limit, &harness->scratch, &harness->expected_hunks, nullptr);
    EXPECT(harness, result == (is_exact ? DocumentDiffResult::Ok : DocumentDiffResult::Coarse));
    if (!hunks_are_equal(pending->hunks.items, pending->hunks.count, harness->expected_hunks.items,
                         harness->expected_hunks.count)) {
        harness_fail(harness, "compute did not give the hunks of diff_lines over the two texts");
    }
    const char *fault = hunks_find_fault(pending->hunks.items, pending->hunks.count, base, document);
    if (fault != nullptr) harness_fail(harness, fault);

    pending->is_waiting = true;
    pending->change_sequence = snapshot.change_sequence;
    pending->line_count = document->line_count;
    pending->does_twin_follow_every_step = random_below(state, 2) == 0;
    harness->diff.needs_compute = false;

    document_diff_create_with_hunk_capacity(&pending->twin, harness->hunk_capacity);
    document_diff_set_base(&pending->twin, &harness->document, DiffBaseKind::Present,
                           harness->bases[harness->base_index].hashes.count);
    pending->twin.needs_compute = false;
    diff_state_capture(&harness->before, &pending->twin);
    bool is_installed = document_diff_set_hunks(&pending->twin, &harness->document, pending->hunks.items,
                                                pending->hunks.count, pending->change_sequence);
    EXPECT(harness, is_installed == (pending->hunks.count <= harness->hunk_capacity));
    if (is_installed) {
        EXPECT(harness, pending->twin.has_hunks && !pending->twin.needs_compute && pending->twin.touched_range_count == 0);
        EXPECT(harness, pending->twin.hunks_generation > harness->before.hunks_generation);
        EXPECT(harness, hunks_are_equal(pending->twin.hunks.items, pending->twin.hunks.count, pending->hunks.items,
                                        pending->hunks.count));
    } else {
        EXPECT(harness, !pending->twin.has_hunks && pending->twin.needs_compute);
    }
    harness_check_diff(harness, &pending->twin, true);
}

static void harness_install(Harness *harness) {
    harness->operation = "set_hunks";
    PendingResult *pending = &harness->pending;
    DocumentDiff *diff = &harness->diff;
    DiffState *before = &harness->before;
    if (!pending->is_waiting) return;

    const DocumentChange *changes;
    uint64_t change_count;
    bool has_changes = document_changes_since(&harness->document, pending->change_sequence, &changes, &change_count);
    diff_state_capture(before, &pending->twin);
    document_diff_follow(&pending->twin, &harness->document);
    harness_check_diff(harness, &pending->twin, true);

    diff_state_capture(before, diff);
    bool is_installed = document_diff_set_hunks(diff, &harness->document, pending->hunks.items, pending->hunks.count,
                                                pending->change_sequence);
    if (diff->base_kind != DiffBaseKind::Present) {
        EXPECT(harness, !is_installed);
        EXPECT(harness, diff_state_has_same_hunks(before, diff) && diff->needs_compute == before->needs_compute);
        EXPECT(harness, diff->hunks_generation == before->hunks_generation);
        EXPECT(harness, diff->followed_change_sequence == before->followed_change_sequence);
        harness_drop_pending(harness);
        return;
    }
    if (!has_changes) EXPECT(harness, !is_installed);
    if (pending->twin.has_hunks && has_changes) EXPECT(harness, is_installed);
    if (!pending->twin.has_hunks && !pending->does_twin_follow_every_step) EXPECT(harness, !is_installed);
    if (is_installed) {
        EXPECT(harness, diff->has_hunks && diff->followed_change_sequence == harness->document.change_sequence);
        EXPECT(harness, diff->hunks_generation > before->hunks_generation);
        EXPECT(harness, diff->needs_compute == (before->needs_compute || change_count > 0));
        harness_check_diff(harness, diff, true);
        if (pending->twin.has_hunks) {
            if (!hunks_are_equal(diff->hunks.items, diff->hunks.count, pending->twin.hunks.items,
                                 pending->twin.hunks.count)) {
                harness_fail(harness, "a result installed late is not what follow made of the result installed at once");
            }
        }
        touched_lines_reset(harness, pending->line_count);
        for (uint64_t change_index = 0; change_index < change_count; ++change_index) {
            touched_lines_apply_change(harness, &changes[change_index]);
        }
        if (change_count > 0) touched_lines_keep_diffed(harness);
        harness_check_touched_lines_are_in_ranges(harness);
        if (change_count == 0) EXPECT(harness, diff->touched_range_count == 0);
        // Only the lines of those changes are touched: a line no change replaced is in no range
        // unless ranges had to be joined, which takes more changes than there can be ranges.
        if (change_count <= DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT) {
            for (uint64_t line = 0; line < harness->touched_line_count; ++line) {
                if (!harness->is_line_touched[line] && touched_ranges_have_line(diff, line)) {
                    harness_fail(harness, "a line no change replaced since the snapshot is in a touched range");
                    break;
                }
            }
        }
    } else {
        EXPECT(harness, diff_state_has_same_hunks(before, diff) && diff_state_has_same_touched_ranges(before, diff));
        EXPECT(harness, diff->hunks_generation == before->hunks_generation);
        EXPECT(harness, diff->followed_change_sequence == before->followed_change_sequence);
        EXPECT(harness, diff->needs_compute);
        harness_check_diff(harness, diff, diff->followed_change_sequence == harness->document.change_sequence);
    }
    harness_drop_pending(harness);
}

static const char *const INSERTED_TEXTS[] = {"a",   "b",    "c",      "\n",   "\n",     "\r", "\r\n", "a\n",     "b\n",
                                             "\na", "\n\n", "a\nb\n", "ab\n", "\n\n\n", "{",  "}\n",  "c\na\nb", "\nb\n"};

static String random_inserted_text(uint64_t *state) {
    const char *text = INSERTED_TEXTS[random_below(state, sizeof(INSERTED_TEXTS) / sizeof(INSERTED_TEXTS[0]))];
    return {(const uint8_t *)text, strlen(text)};
}

static uint64_t harness_generate_edits(Harness *harness, DocumentEdit *edits) {
    uint64_t *state = &harness->random_state;
    const TextLines *lines = &harness->document_lines;
    uint64_t size = harness->text_size;
    uint64_t line = random_below(state, lines->line_count);
    uint64_t line_end = line + 1 < lines->line_count ? lines->starts[line + 1] : size;
    uint64_t content_end = lines->starts[line] + lines->content_sizes[line];
    uint64_t shape = random_below(state, size > TEXT_SIZE_GOAL ? 4 : 24);
    switch (shape) {
    case 0: edits[0] = {0, size, {}}; return 1;
    case 1: edits[0] = {lines->starts[line], size - lines->starts[line], {}}; return 1;
    case 2: edits[0] = {0, lines->starts[line], {}}; return 1;
    case 3: edits[0] = {content_end, size - content_end, {}}; return 1;
    case 4: edits[0] = {0, size, random_inserted_text(state)}; return 1;
    case 5: edits[0] = {content_end, line_end - content_end, {}}; return 1;
    case 6: edits[0] = {lines->starts[line], line_end - lines->starts[line], {}}; return 1;
    case 7: edits[0] = {lines->starts[line], 0, random_inserted_text(state)}; return 1;
    case 8: edits[0] = {content_end, 0, string_literal("\r")}; return 1;
    case 9: edits[0] = {content_end, 0, string_literal("\n")}; return 1;
    case 10: edits[0] = {size, 0, random_inserted_text(state)}; return 1;
    case 11: edits[0] = {0, 0, random_inserted_text(state)}; return 1;
    case 12: edits[0] = {lines->starts[line], lines->content_sizes[line], random_inserted_text(state)}; return 1;
    case 13: {
        uint64_t last_line = line + random_below(state, lines->line_count - line);
        uint64_t end = last_line + 1 < lines->line_count ? lines->starts[last_line + 1] : size;
        edits[0] = {lines->starts[line], end - lines->starts[line], {}};
        return 1;
    }
    default: break;
    }
    uint64_t edit_limit = shape < 20 ? 1 : shape < 23 ? 4 : EDIT_CAPACITY;
    uint64_t edit_count = 0;
    uint64_t offset = 0;
    while (edit_count < edit_limit) {
        uint64_t distance = random_below(state, 2) == 0 ? random_below(state, 6) : random_below(state, size - offset + 1);
        offset = minimum(offset + distance, size);
        DocumentEdit edit = {offset, 0, {}};
        if (random_below(state, 3) != 0) edit.removed_size = minimum(random_below(state, 5), size - offset);
        if (edit.removed_size == 0 || random_below(state, 2) == 0) edit.inserted = random_inserted_text(state);
        edits[edit_count++] = edit;
        offset += edit.removed_size;
        if (offset == size && random_below(state, 2) == 0) break;
    }
    return edit_count;
}

static void harness_after_document_change(Harness *harness) {
    harness_read_document(harness);
    PendingResult *pending = &harness->pending;
    if (pending->is_waiting && pending->does_twin_follow_every_step) {
        diff_state_capture(&harness->before, &pending->twin);
        document_diff_follow(&pending->twin, &harness->document);
        harness_check_diff(harness, &pending->twin, true);
    }
}

static void harness_edit(Harness *harness) {
    harness->operation = "edit";
    uint64_t *state = &harness->random_state;
    DocumentEdit edits[EDIT_CAPACITY];
    uint64_t edit_count = harness_generate_edits(harness, edits);
    if (random_below(state, 3) == 0) harness->next_undo_group += 1;
    document_apply_edits(&harness->document, edits, edit_count, harness->next_undo_group);
    harness_after_document_change(harness);
}

static void harness_undo_or_redo(Harness *harness, bool is_redo) {
    harness->operation = is_redo ? "redo" : "undo";
    uint64_t *state = &harness->random_state;
    uint64_t edit_limit = random_below(state, 2) == 0 ? 1 + random_below(state, 3) : 1000;
    uint64_t undo_group;
    if (is_redo) {
        document_redo(&harness->document, edit_limit, &undo_group);
    } else {
        document_undo(&harness->document, edit_limit, &undo_group);
    }
    harness_after_document_change(harness);
}

// What the document does when its change log is full, without the 2^18 changes that takes.
static void harness_cut_change_log(Harness *harness) {
    harness->operation = "cut change log";
    Array<DocumentChange> *changes = &harness->document.changes;
    if (changes->count == 0) return;
    array_remove(changes, 0, 1 + random_below(&harness->random_state, changes->count));
}

static void harness_run(uint64_t seed, uint64_t step_count) {
    Harness *harness = &harness_storage;
    harness_create(harness, seed);
    uint64_t *state = &harness->random_state;
    harness_set_base(harness);
    for (harness->step = 0; harness->step < step_count && !harness->has_failed; ++harness->step) {
        uint64_t choice = random_below(state, 100);
        if (choice < 30) {
            harness_edit(harness);
        } else if (choice < 38) {
            harness_undo_or_redo(harness, false);
        } else if (choice < 44) {
            harness_undo_or_redo(harness, true);
        } else if (choice < 64) {
            harness_follow(harness);
        } else if (choice < 80) {
            harness_refine(harness);
        } else if (choice < 88) {
            harness_compute(harness);
        } else if (choice < 96) {
            harness_install(harness);
        } else if (choice < 98) {
            harness_set_base(harness);
        } else {
            harness_cut_change_log(harness);
        }
    }
    harness_destroy(harness);
}

static void test_random_sequences() {
    uint64_t seed_count = memory_is_guarded() ? 30 : 300;
    for (uint64_t seed = 1; seed <= seed_count; ++seed) harness_run(seed, 200);
}

static uint64_t process_footprint_size() {
    task_vm_info_data_t info;
    mach_msg_type_number_t info_count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &info_count) != KERN_SUCCESS) return 0;
    return info.phys_footprint;
}

// A document of `line_count` empty lines whose diff has `hunk_count` hunks of one line against one.
struct ManyHunks {
    Array<uint8_t> text;
    Document document;
    DocumentDiff diff;
    Array<DiffHunk> hunks;
};

static void many_hunks_fill(Array<DiffHunk> *hunks, uint64_t line_count, uint64_t hunk_count) {
    array_clear(hunks);
    uint64_t interval = (line_count - 2) / hunk_count;
    ASSERT(interval >= 2);
    for (uint64_t hunk_index = 0; hunk_index < hunk_count; ++hunk_index) {
        *array_append(hunks) = {1 + hunk_index * interval, 1, 1 + hunk_index * interval, 1};
    }
}

static void many_hunks_create(ManyHunks *many, uint64_t line_count, uint64_t hunk_count) {
    *many = {};
    many->text = array_create<uint8_t>(line_count);
    memset(array_append(&many->text, line_count - 1), '\n', line_count - 1);
    bool is_created = document_create(&many->document, {many->text.items, many->text.count}, 0, nullptr);
    ASSERT(is_created);
    document_diff_create(&many->diff);
    document_diff_set_base(&many->diff, &many->document, DiffBaseKind::Present, UINT64_MAX);
    many->hunks = array_create<DiffHunk>(DOCUMENT_DIFF_HUNK_LIMIT);
    many_hunks_fill(&many->hunks, line_count, hunk_count);
}

static void many_hunks_destroy(ManyHunks *many) {
    document_diff_destroy(&many->diff);
    document_destroy(&many->document);
    array_destroy(&many->text);
    array_destroy(&many->hunks);
}

// The physical memory of hunks that are gone is returned however they went: dropped, replaced,
// joined into one by a change, or refined away one by one before the next result is installed.
static void test_memory_of_hunks_is_returned() {
    constexpr uint64_t LINE_COUNT = 1100000;
    constexpr uint64_t HUNK_COUNT = 500000;
    constexpr uint64_t HUNKS_SIZE = HUNK_COUNT * sizeof(DiffHunk);
    ManyHunks many;
    many_hunks_create(&many, LINE_COUNT, HUNK_COUNT);
    DocumentDiff *diff = &many.diff;
    Document *document = &many.document;
    DiffHunk one_hunk = {0, LINE_COUNT, 0, 1};
    for (uint32_t kind = 0; kind < 4; ++kind) {
        uint64_t footprint_size = process_footprint_size();
        CHECK(document_diff_set_hunks(diff, document, many.hunks.items, many.hunks.count, document->change_sequence));
        CHECK(process_footprint_size() >= footprint_size + HUNKS_SIZE / 2);
        if (kind == 0) {
            document_diff_set_base(diff, document, DiffBaseKind::Present, UINT64_MAX);
        } else if (kind == 1) {
            CHECK(document_diff_set_hunks(diff, document, &one_hunk, 1, document->change_sequence));
        } else {
            // Changes at both ends first, so that the hunks have waited at the end of the array;
            // then every line is replaced, which leaves one hunk, and the next result is installed.
            for (uint32_t edit_index = 0; edit_index < 4; ++edit_index) {
                DocumentEdit edit = {edit_index % 2 == 0 ? 0 : document->size, 0, string_literal("x")};
                CHECK(document_apply_edits(document, &edit, 1, edit_index));
            }
            if (kind == 2) document_diff_follow(diff, document);
            DocumentEdit replacement = {0, document->size, {many.text.items, many.text.count}};
            CHECK(document_apply_edits(document, &replacement, 1, 4));
            document_diff_follow(diff, document);
            CHECK(diff->has_hunks && diff->hunks.count == 1);
            CHECK(document_diff_set_hunks(diff, document, &one_hunk, 1, document->change_sequence));
        }
        uint64_t footprint_size_after = process_footprint_size();
        bool is_returned = footprint_size_after < footprint_size + HUNKS_SIZE / 4;
        CHECK(is_returned);
        if (!is_returned) {
            printf("test_memory_of_hunks_is_returned: kind %u keeps %llu KB\n", kind,
                   (unsigned long long)(footprint_size_after - footprint_size) / 1024);
        }
    }
    many_hunks_destroy(&many);
}

static uint64_t process_virtual_size() {
    task_vm_info_data_t info;
    mach_msg_type_number_t info_count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &info_count) != KERN_SUCCESS) return 0;
    return info.virtual_size;
}

// `line_count` lines drawn from `word_count` words, so that lines repeat and the diff has work to do.
static void text_fill_with_words(Array<uint8_t> *text, uint64_t line_count, uint64_t word_count, uint64_t *state) {
    array_clear(text);
    for (uint64_t line = 0; line < line_count; ++line) {
        char content[32];
        int32_t size =
            snprintf(content, sizeof(content), "word %llu\n", (unsigned long long)random_below(state, word_count));
        memcpy(array_append(text, (uint64_t)size), content, (uint64_t)size);
    }
}

struct ComputeJob {
    const DocumentSnapshot *snapshot;
    const DiffBase *base;
    uint64_t run_count;
    Array<DiffHunk> hunks;
    Array<DiffHunk> repeated_hunks;
    bool is_same_every_run;
    std::atomic<bool> is_finished;
};

static void *compute_job_run(void *argument) {
    ComputeJob *job = (ComputeJob *)argument;
    job->is_same_every_run = true;
    for (uint64_t run = 0; run < job->run_count; ++run) {
        Array<DiffHunk> *hunks = run == 0 ? &job->hunks : &job->repeated_hunks;
        array_clear(hunks);
        DocumentDiffResult result = document_diff_compute(job->snapshot, job->base, UINT64_MAX, hunks, nullptr);
        job->is_same_every_run = job->is_same_every_run && result == DocumentDiffResult::Ok &&
                                 hunks_are_equal(hunks->items, hunks->count, job->hunks.items, job->hunks.count);
    }
    job->is_finished.store(true);
    return nullptr;
}

// Two jobs compute against one base, each from its own snapshot, while this thread keeps editing
// the document and follows and refines against the same base.
static void test_jobs_and_refine_share_a_base() {
    constexpr uint64_t LINE_COUNT = 20000;
    constexpr uint32_t JOB_COUNT = 2;
    uint64_t round_count = memory_is_guarded() ? 3 : 8;
    uint64_t state = 2024;
    Array<uint8_t> base_text = array_create<uint8_t>(LINE_COUNT * 16);
    Array<uint8_t> snapshot_text = array_create<uint8_t>(LINE_COUNT * 64);
    Array<uint64_t> snapshot_hashes = array_create<uint64_t>(LINE_COUNT * 8);
    Array<DiffHunk> expected_hunks = array_create<DiffHunk>(LINE_COUNT * 8);
    text_fill_with_words(&base_text, LINE_COUNT, 3000, &state);
    DiffBase base;
    CHECK(diff_base_create(&base, {base_text.items, base_text.count}, nullptr) == DiffBaseResult::Ok);
    Document document;
    CHECK(document_create(&document, {base_text.items, base_text.count}, 0, nullptr));
    DocumentDiff diff;
    document_diff_create(&diff);
    document_diff_set_base(&diff, &document, DiffBaseKind::Present, base.hashes.count);
    CHECK(document_diff_set_hunks(&diff, &document, nullptr, 0, document.change_sequence));
    Arena scratch = arena_create(LINE_COUNT * 16 * DIFF_SCRATCH_SIZE_PER_LINE);
    Arena snapshot_arenas[JOB_COUNT];
    ComputeJob jobs[JOB_COUNT];
    for (uint32_t job_index = 0; job_index < JOB_COUNT; ++job_index) {
        snapshot_arenas[job_index] = arena_create(8ull << 20);
        jobs[job_index].hunks = array_create<DiffHunk>(LINE_COUNT * 8);
        jobs[job_index].repeated_hunks = array_create<DiffHunk>(LINE_COUNT * 8);
    }

    uint64_t edit_count_while_jobs_ran = 0;
    for (uint64_t round = 0; round < round_count; ++round) {
        DocumentSnapshot snapshots[JOB_COUNT];
        pthread_t threads[JOB_COUNT];
        bool is_right = true;
        for (uint32_t job_index = 0; job_index < JOB_COUNT; ++job_index) {
            arena_rewind(&snapshot_arenas[job_index], 0);
            is_right = is_right && document_snapshot_create(&snapshots[job_index], &document, &snapshot_arenas[job_index]);
            ComputeJob *job = &jobs[job_index];
            job->snapshot = &snapshots[job_index];
            job->base = &base;
            job->run_count = memory_is_guarded() ? 2 : 4;
            job->is_finished.store(false);
            if (job_index == 0) {
                array_clear(&snapshot_text);
                document_read(&document, 0, array_append(&snapshot_text, document.size), document.size);
            }
            int32_t create_result = pthread_create(&threads[job_index], nullptr, compute_job_run, job);
            ASSERT(create_result == 0);
        }
        diff.needs_compute = false;

        uint64_t round_edit_count = 0;
        while (!jobs[0].is_finished.load() || !jobs[1].is_finished.load()) {
            // Few enough edits for the change log to reach back to the snapshots.
            if (round_edit_count == 2000) {
                usleep(50);
                continue;
            }
            round_edit_count += 1;
            uint64_t line = random_below(&state, document_line_count(&document));
            LineRange range = document_line_range(&document, line);
            uint64_t choice = random_below(&state, 4);
            DocumentEdit edit = {range.start_offset, 0, string_literal("typed ")};
            if (choice == 1) edit = {range.start_offset, range.end_offset - range.start_offset, {}};
            if (choice == 2) edit = {range.start_offset, 0, string_literal("word 7\nword 8\n")};
            if (choice == 3) edit = {range.content_end_offset, range.end_offset - range.content_end_offset, {}};
            if (edit.removed_size > 0 || edit.inserted.size > 0) {
                is_right = is_right && document_apply_edits(&document, &edit, 1, edit_count_while_jobs_ran);
                edit_count_while_jobs_ran += 1;
            }
            document_diff_follow(&diff, &document);
            document_diff_refine(&diff, &document, &base, 64, &scratch);
            is_right = is_right && diff.has_hunks;
        }
        for (uint32_t job_index = 0; job_index < JOB_COUNT; ++job_index) pthread_join(threads[job_index], nullptr);

        // Both snapshots were taken of the same content, which diff_lines compares here from the bytes.
        array_clear(&snapshot_hashes);
        array_clear(&expected_hunks);
        is_right = is_right && text_hash_lines({snapshot_text.items, snapshot_text.count}, &snapshot_hashes, nullptr);
        // An empty last line is no line of a diff, and a last line without a newline is another line.
        if (snapshot_text.count == 0 || snapshot_text.items[snapshot_text.count - 1] == '\n') {
            snapshot_hashes.count -= 1;
        } else {
            snapshot_hashes.items[snapshot_hashes.count - 1] = ~snapshot_hashes.items[snapshot_hashes.count - 1];
        }
        is_right = is_right && diff_lines(base.hashes.items, base.hashes.count, snapshot_hashes.items, snapshot_hashes.count,
                                          UINT64_MAX, &scratch, &expected_hunks, nullptr);
        for (uint32_t job_index = 0; job_index < JOB_COUNT; ++job_index) {
            is_right = is_right && jobs[job_index].is_same_every_run &&
                       hunks_are_equal(jobs[job_index].hunks.items, jobs[job_index].hunks.count, expected_hunks.items,
                                       expected_hunks.count);
        }
        // The result goes in late, and the next round starts from hunks that came this way.
        is_right = is_right && document_diff_set_hunks(&diff, &document, jobs[1].hunks.items, jobs[1].hunks.count,
                                                       snapshots[1].change_sequence);
        is_right = is_right && round_edit_count > 0;
        is_right = is_right && diff.has_hunks && diff.followed_change_sequence == document.change_sequence;
        CHECK(is_right);
        if (!is_right) {
            printf(
                "test_jobs_and_refine_share_a_base: round %llu: has_hunks %d, jobs the same %d %d, %llu %llu hunks for %llu "
                "expected\n",
                (unsigned long long)round, diff.has_hunks, jobs[0].is_same_every_run, jobs[1].is_same_every_run,
                (unsigned long long)jobs[0].hunks.count, (unsigned long long)jobs[1].hunks.count,
                (unsigned long long)expected_hunks.count);
            break;
        }
    }
    CHECK(edit_count_while_jobs_ran > round_count);

    for (uint32_t job_index = 0; job_index < JOB_COUNT; ++job_index) {
        arena_destroy(&snapshot_arenas[job_index]);
        array_destroy(&jobs[job_index].hunks);
        array_destroy(&jobs[job_index].repeated_hunks);
    }
    arena_destroy(&scratch);
    document_diff_destroy(&diff);
    document_destroy(&document);
    diff_base_destroy(&base);
    array_destroy(&base_text);
    array_destroy(&snapshot_text);
    array_destroy(&snapshot_hashes);
    array_destroy(&expected_hunks);
}

struct CancelRequest {
    JobControl *control;
    uint64_t request_time;
};

static void *cancel_request_run(void *argument) {
    CancelRequest *request = (CancelRequest *)argument;
    // Sleeping is too coarse for jobs of a fraction of a millisecond.
    while (time_now_nanoseconds() < request->request_time) {}
    request->control->is_cancel_requested.store(true);
    return nullptr;
}

// Jobs that finish, that are cancelled before they start and that are cancelled anywhere on their
// way give back all the address space they reserved, and a cancelled one leaves `hunks` alone.
static void test_jobs_release_their_memory() {
    constexpr uint64_t LINE_COUNT = 30000;
    constexpr uint64_t COMPUTE_WORK_LIMIT = 1 << 16;
    uint64_t state = 77;
    Array<uint8_t> base_text = array_create<uint8_t>(LINE_COUNT * 16);
    Array<uint8_t> document_text = array_create<uint8_t>(LINE_COUNT * 16);
    text_fill_with_words(&base_text, LINE_COUNT, 40, &state);
    text_fill_with_words(&document_text, LINE_COUNT, 40, &state);
    DiffBase base;
    CHECK(diff_base_create(&base, {base_text.items, base_text.count}, nullptr) == DiffBaseResult::Ok);
    Document document;
    CHECK(document_create(&document, {document_text.items, document_text.count}, 0, nullptr));
    Arena arena = arena_create(1 << 20);
    DocumentSnapshot snapshot;
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    Array<DiffHunk> hunks = array_create<DiffHunk>(LINE_COUNT * 2);
    DiffHunk kept_hunk = {1, 2, 3, 4};

    // Cancelled from another thread after a delay that reaches every part of both jobs.
    uint64_t start_time = time_now_nanoseconds();
    *array_append(&hunks) = kept_hunk;
    CHECK(document_diff_compute(&snapshot, &base, COMPUTE_WORK_LIMIT, &hunks, nullptr) == DocumentDiffResult::Coarse);
    uint64_t compute_delay_limit = (time_now_nanoseconds() - start_time) * 3 / 2 + 1;
    // A text that takes diff_base_create a few milliseconds, far longer than a thread takes to start.
    constexpr uint64_t LONG_LINE_COUNT = 400000;
    Array<uint8_t> long_text = array_create<uint8_t>(LONG_LINE_COUNT * 16);
    text_fill_with_words(&long_text, memory_is_guarded() ? LONG_LINE_COUNT / 10 : LONG_LINE_COUNT, 40, &state);
    start_time = time_now_nanoseconds();
    DiffBase timed_base;
    CHECK(diff_base_create(&timed_base, {long_text.items, long_text.count}, nullptr) == DiffBaseResult::Ok);
    uint64_t long_line_count = timed_base.hashes.count;
    uint64_t base_delay_limit = (time_now_nanoseconds() - start_time) * 3 / 2 + 1;
    diff_base_destroy(&timed_base);
    uint64_t round_count = memory_is_guarded() ? 20 : 80;
    uint64_t result_counts[4] = {};
    uint64_t base_result_counts[3] = {};
    bool is_right = true;
    uint64_t virtual_size = 0;
    for (uint64_t round = 0; round < round_count && is_right; ++round) {
        // The first rounds let the process reach the size it keeps: thread stacks are reused.
        if (round == 10) virtual_size = process_virtual_size() - array_reserved_size(&long_text);
        for (uint32_t kind = 0; kind < 2; ++kind) {
            JobControl control = {};
            uint64_t delay = random_below(&state, kind == 0 ? compute_delay_limit : base_delay_limit);
            CancelRequest request = {&control, time_now_nanoseconds() + delay};
            pthread_t thread;
            int32_t create_result = pthread_create(&thread, nullptr, cancel_request_run, &request);
            ASSERT(create_result == 0);
            if (kind == 0) {
                array_clear(&hunks);
                *array_append(&hunks) = kept_hunk;
                DocumentDiffResult result = document_diff_compute(&snapshot, &base, COMPUTE_WORK_LIMIT, &hunks, &control);
                result_counts[(uint32_t)result] += 1;
                is_right = is_right && memcmp(&hunks.items[0], &kept_hunk, sizeof(DiffHunk)) == 0 &&
                           result != DocumentDiffResult::TooManyLines;
                if (result == DocumentDiffResult::Cancelled) is_right = is_right && hunks.count == 1;
                if (result != DocumentDiffResult::Cancelled) is_right = is_right && hunks.count > 1;
            } else {
                DiffBase other;
                memset((void *)&other, 0xff, sizeof(other));
                DiffBaseResult result = diff_base_create(&other, {long_text.items, long_text.count}, &control);
                base_result_counts[(uint32_t)result] += 1;
                DiffBase zero_base = {};
                if (result != DiffBaseResult::Ok) is_right = is_right && memcmp(&other, &zero_base, sizeof(other)) == 0;
                if (result == DiffBaseResult::Ok) is_right = is_right && other.hashes.count == long_line_count;
                diff_base_destroy(&other);
            }
            pthread_join(thread, nullptr);
        }
    }
    CHECK(is_right);
    array_destroy(&long_text);
    uint64_t virtual_size_after = process_virtual_size();
    CHECK(virtual_size != 0 && virtual_size_after <= virtual_size + (64ull << 20));
    printf("jobs cancelled after random delays: compute %llu finished, %llu cancelled; diff_base_create %llu finished, %llu "
           "cancelled; address space %+lld KB\n",
           (unsigned long long)(result_counts[0] + result_counts[1]), (unsigned long long)result_counts[3],
           (unsigned long long)base_result_counts[0], (unsigned long long)base_result_counts[2],
           ((long long)virtual_size_after - (long long)virtual_size) / 1024);
    if (!memory_is_guarded()) {
        CHECK(result_counts[3] > 0 && result_counts[0] + result_counts[1] > 0);
        CHECK(base_result_counts[2] > 0 && base_result_counts[0] > 0);
    }

    // Ten thousand runs of each kind without a thread in the way.
    uint64_t run_count = memory_is_guarded() ? 200 : 10000;
    Array<uint8_t> small_text = array_create<uint8_t>(1 << 12);
    text_fill_with_words(&small_text, 200, 100, &state);
    Document small_document;
    CHECK(document_create(&small_document, {small_text.items, small_text.count}, 0, nullptr));
    // The second half of the text against all of it, with a line in the middle left out: two hunks.
    uint64_t half_size = document_line_range(&small_document, 100).start_offset;
    uint64_t left_out_start = document_line_range(&small_document, 150).start_offset;
    uint64_t left_out_end = document_line_range(&small_document, 151).start_offset;
    Array<uint8_t> small_base_text = array_create<uint8_t>(1 << 12);
    memcpy(array_append(&small_base_text, left_out_start - half_size), small_text.items + half_size,
           left_out_start - half_size);
    memcpy(array_append(&small_base_text, small_text.count - left_out_end), small_text.items + left_out_end,
           small_text.count - left_out_end);
    DiffBase small_base;
    CHECK(diff_base_create(&small_base, {small_base_text.items, small_base_text.count}, nullptr) == DiffBaseResult::Ok);
    DocumentSnapshot small_snapshot;
    CHECK(document_snapshot_create(&small_snapshot, &small_document, &arena));
    virtual_size = process_virtual_size();
    is_right = true;
    for (uint64_t run = 0; run < run_count; ++run) {
        JobControl control = {};
        control.is_cancel_requested.store(run % 2 == 1);
        array_clear(&hunks);
        *array_append(&hunks) = kept_hunk;
        // Without room for all the hunks every other finished run.
        hunks.capacity = run % 4 == 0 ? 2 : LINE_COUNT * 2;
        DocumentDiffResult result = document_diff_compute(&small_snapshot, &small_base, UINT64_MAX, &hunks, &control);
        hunks.capacity = LINE_COUNT * 2;
        DocumentDiffResult expected_result = run % 2 == 1   ? DocumentDiffResult::Cancelled
                                             : run % 4 == 0 ? DocumentDiffResult::TooManyHunks
                                                            : DocumentDiffResult::Ok;
        is_right = is_right && result == expected_result && memcmp(&hunks.items[0], &kept_hunk, sizeof(DiffHunk)) == 0;
        if (run % 2 == 1) is_right = is_right && hunks.count == 1;
        DiffBase other;
        DiffBaseResult base_result = diff_base_create(&other, {small_text.items, small_text.count}, &control);
        is_right = is_right && base_result == (run % 2 == 1 ? DiffBaseResult::Cancelled : DiffBaseResult::Ok);
        diff_base_destroy(&other);
    }
    CHECK(is_right);
    virtual_size_after = process_virtual_size();
    CHECK(virtual_size != 0 && virtual_size_after <= virtual_size + (16ull << 20));

    diff_base_destroy(&small_base);
    document_destroy(&small_document);
    array_destroy(&small_text);
    array_destroy(&small_base_text);
    array_destroy(&hunks);
    arena_destroy(&arena);
    document_destroy(&document);
    diff_base_destroy(&base);
    array_destroy(&base_text);
    array_destroy(&document_text);
}

// A hunk at the refine limits whose document lines edits have cut into a piece per byte: the same
// hunks as from one piece, and the time the header states for it.
static void test_refine_lines_of_many_pieces() {
    uint64_t line_count = memory_is_guarded() ? 256 : DOCUMENT_DIFF_REFINE_LINE_LIMIT;
    constexpr uint64_t LINE_SIZE = DOCUMENT_DIFF_REFINE_SIZE_LIMIT / DOCUMENT_DIFF_REFINE_LINE_LIMIT;
    constexpr uint64_t FIRST_LINE_SIZE = 6;
    uint64_t state = 3;
    Array<uint8_t> texts[2];
    for (uint32_t side = 0; side < 2; ++side) {
        texts[side] = array_create<uint8_t>(DOCUMENT_DIFF_REFINE_SIZE_LIMIT + 64);
        memcpy(array_append(&texts[side], FIRST_LINE_SIZE), "first\n", FIRST_LINE_SIZE);
        for (uint64_t line = 0; line < line_count; ++line) {
            uint8_t *bytes = array_append(&texts[side], LINE_SIZE);
            memset(bytes, 'q', LINE_SIZE);
            bytes[LINE_SIZE - 2] = (uint8_t)('a' + random_below(&state, 2));
            bytes[LINE_SIZE - 1] = '\n';
        }
        memcpy(array_append(&texts[side], 5), "last\n", 5);
    }
    DiffBase base;
    CHECK(diff_base_create(&base, {texts[0].items, texts[0].count}, nullptr) == DiffBaseResult::Ok);
    Array<DocumentEdit> edits = array_create<DocumentEdit>(DOCUMENT_EDITS_PER_CALL_LIMIT);
    Array<uint64_t> hashes = array_create<uint64_t>(line_count + 3);
    Array<DiffHunk> expected_hunks = array_create<DiffHunk>(line_count + 1);
    Arena scratch = arena_create(4ull << 20);
    DiffHunk whole = {1, line_count, 1, line_count};
    double times[2] = {};
    uint64_t piece_counts[2] = {};
    for (uint32_t kind = 0; kind < 2; ++kind) {
        Document document;
        CHECK(document_create(&document, {texts[1].items, texts[1].count}, 0, nullptr));
        DocumentDiff diff;
        document_diff_create(&diff);
        document_diff_set_base(&diff, &document, DiffBaseKind::Present, base.hashes.count);
        CHECK(document_diff_set_hunks(&diff, &document, &whole, 1, document.change_sequence));
        if (kind == 1) {
            // Every second byte of the lines is replaced by itself, until the document refuses more pieces.
            uint64_t offset = FIRST_LINE_SIZE;
            uint64_t end_offset = FIRST_LINE_SIZE + line_count * LINE_SIZE;
            bool is_applied = true;
            for (uint64_t undo_group = 0; offset < end_offset && is_applied; ++undo_group) {
                array_clear(&edits);
                for (; edits.count < edits.capacity && offset < end_offset; offset += 2) {
                    *array_append(&edits) = {offset, 1, {texts[1].items + offset, 1}};
                }
                is_applied = document_apply_edits(&document, edits.items, edits.count, undo_group);
                document_diff_follow(&diff, &document);
            }
            CHECK(diff.has_hunks && hunks_are_equal(diff.hunks.items, diff.hunks.count, &whole, 1));
            diff.touched_range_count = 0;
        }
        piece_counts[kind] = document.piece_count;

        // The first of the lines becomes what it is in the base.
        DocumentEdit edit = {FIRST_LINE_SIZE + LINE_SIZE - 2, 1, {texts[0].items + FIRST_LINE_SIZE + LINE_SIZE - 2, 1}};
        texts[1].items[edit.offset] = texts[0].items[edit.offset];
        CHECK(document_apply_edits(&document, &edit, 1, 1000));
        document_diff_follow(&diff, &document);
        CHECK(diff.touched_range_count == 1);
        uint64_t start_time = time_now_nanoseconds();
        bool is_unfinished = document_diff_refine(&diff, &document, &base, 1, &scratch);
        times[kind] = (double)(time_now_nanoseconds() - start_time) / 1e6;
        CHECK(!is_unfinished && scratch.used_size == 0);

        array_clear(&hashes);
        array_clear(&expected_hunks);
        CHECK(text_hash_lines({texts[1].items, texts[1].count}, &hashes, nullptr));
        diff_lines(base.hashes.items + 1, line_count, hashes.items + 1, line_count, DOCUMENT_DIFF_REFINE_WORK_LIMIT,
                   &scratch, &expected_hunks, nullptr);
        for (uint64_t hunk_index = 0; hunk_index < expected_hunks.count; ++hunk_index) {
            expected_hunks.items[hunk_index].base_first_line += 1;
            expected_hunks.items[hunk_index].document_first_line += 1;
        }
        CHECK(hunks_are_equal(diff.hunks.items, diff.hunks.count, expected_hunks.items, expected_hunks.count));
        CHECK(diff.hunks.count > 1 && diff.hunks.items[0].document_first_line > 1);
        document_diff_destroy(&diff);
        document_destroy(&document);
    }
    printf("refine of one hunk at the refine limits: %.2f ms with %llu pieces, %.2f ms with %llu pieces\n", times[0],
           (unsigned long long)piece_counts[0], times[1], (unsigned long long)piece_counts[1]);
    CHECK(piece_counts[1] >= line_count * LINE_SIZE / 4);
    // Far above what was measured, 2.1 and 9.5 ms: a time that grows with something else would show.
    CHECK(times[0] < 500 && times[1] < 500);

    arena_destroy(&scratch);
    array_destroy(&expected_hunks);
    array_destroy(&hashes);
    array_destroy(&edits);
    diff_base_destroy(&base);
    array_destroy(&texts[0]);
    array_destroy(&texts[1]);
}

// A base that is not the one the hunks were made from is the caller's mistake; refine still reads
// nothing outside it, and leaves hunks that are hunks of the document.
static void test_refine_against_another_base() {
    constexpr uint64_t LINE_COUNT = 300;
    uint64_t state = 41;
    Array<uint8_t> base_text = array_create<uint8_t>(LINE_COUNT * 16);
    Array<uint8_t> other_text = array_create<uint8_t>(LINE_COUNT * 16);
    text_fill_with_words(&base_text, LINE_COUNT, 1000, &state);
    text_fill_with_words(&other_text, LINE_COUNT, 6, &state);
    DiffBase base;
    DiffBase same_size_base;
    DiffBase short_base;
    DiffBase zero_base = {};
    CHECK(diff_base_create(&base, {base_text.items, base_text.count}, nullptr) == DiffBaseResult::Ok);
    CHECK(diff_base_create(&same_size_base, {other_text.items, other_text.count}, nullptr) == DiffBaseResult::Ok);
    CHECK(diff_base_create(&short_base, {other_text.items, 40}, nullptr) == DiffBaseResult::Ok);
    const DiffBase *other_bases[3] = {&same_size_base, &short_base, &zero_base};
    Arena scratch = arena_create(1 << 20);
    DiffHunk hunks[4] = {{3, 4, 3, 4}, {100, 60, 100, 50}, {200, 0, 190, 5}, {LINE_COUNT - 9, 10, LINE_COUNT - 14, 10}};

    for (uint32_t base_index = 0; base_index < 3; ++base_index) {
        Document document;
        CHECK(document_create(&document, {base_text.items, base_text.count}, 0, nullptr));
        uint64_t line_count = document_line_count(&document);
        hunks[3].document_line_count = document_diffed_line_count(&document) - hunks[3].document_first_line;
        hunks[3].base_line_count = base.hashes.count - hunks[3].base_first_line;
        DocumentDiff diff;
        document_diff_create(&diff);
        document_diff_set_base(&diff, &document, DiffBaseKind::Present, base.hashes.count);
        CHECK(document_diff_set_hunks(&diff, &document, hunks, 4, document.change_sequence));
        diff.touched_ranges[0] = {0, line_count};
        diff.touched_range_count = 1;
        diff.needs_compute = false;
        CHECK(!document_diff_refine(&diff, &document, other_bases[base_index], UINT64_MAX, &scratch));
        CHECK(diff.touched_range_count == 0 && scratch.used_size == 0);
        bool is_inside = true;
        for (uint64_t hunk_index = 0; hunk_index < diff.hunks.count; ++hunk_index) {
            is_inside = is_inside && hunk_is_inside_one_of(diff.hunks.items[hunk_index], hunks, 4);
        }
        CHECK(is_inside);
        // Hunks whose base lines the other base does not have stay and wait for a compute job.
        if (base_index == 1)
            CHECK(diff.needs_compute && diff.hunks.count >= 2 &&
                  hunk_is_one_of(hunks[3], diff.hunks.items, diff.hunks.count));
        if (base_index == 2) CHECK(diff.needs_compute && hunks_are_equal(diff.hunks.items, diff.hunks.count, hunks, 4));
        document_diff_destroy(&diff);
        document_destroy(&document);
    }

    arena_destroy(&scratch);
    diff_base_destroy(&base);
    diff_base_destroy(&same_size_base);
    diff_base_destroy(&short_base);
    array_destroy(&base_text);
    array_destroy(&other_text);
}

int32_t main(int32_t argument_count, char **arguments) {
    line_hash_set_secret(0x6A09E667F3BCC908ull);
    if (argument_count == 4) {
        // first seed, seed count, steps: for hunting beyond the committed seeds
        uint64_t first_seed = strtoull(arguments[1], nullptr, 10);
        uint64_t seed_count = strtoull(arguments[2], nullptr, 10);
        uint64_t step_count = strtoull(arguments[3], nullptr, 10);
        for (uint64_t seed = first_seed; seed < first_seed + seed_count; ++seed) harness_run(seed, step_count);
        return test_finish("app_document_diff_model");
    }
    test_random_sequences();
    test_memory_of_hunks_is_returned();
    test_jobs_and_refine_share_a_base();
    test_jobs_release_their_memory();
    test_refine_lines_of_many_pieces();
    test_refine_against_another_base();
    return test_finish("app_document_diff_model");
}
