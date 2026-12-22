#include <cstdio>

#include "diff/diff.h"
#include "test.h"

// The model knows nothing of hunks: per document line it keeps whether the line counts as differing
// and, when it does not, which base line faces it. The hunks follow from that alone.
struct ModelLine {
    uint64_t base_line;
    bool is_differing;
};

struct Model {
    Array<ModelLine> lines;
    uint64_t base_line_count;
};

static void model_apply_change(Model *model, uint64_t first_line, uint64_t removed_newline_count,
                               uint64_t inserted_newline_count) {
    array_remove(&model->lines, first_line, removed_newline_count + 1);
    ModelLine *inserted = array_insert(&model->lines, first_line, inserted_newline_count + 1);
    ASSERT(inserted != nullptr);
    for (uint64_t index = 0; index <= inserted_newline_count; index++) inserted[index].is_differing = true;
}

static void model_derive_hunks(const Model *model, Array<DiffHunk> *hunks) {
    array_clear(hunks);
    uint64_t base_line = 0;
    uint64_t line = 0;
    for (;;) {
        uint64_t run_end = line;
        while (run_end < model->lines.count && model->lines.items[run_end].is_differing) run_end += 1;
        uint64_t base_end = run_end < model->lines.count ? model->lines.items[run_end].base_line : model->base_line_count;
        if (run_end > line || base_end > base_line) {
            DiffHunk *hunk = array_append(hunks);
            ASSERT(hunk != nullptr);
            *hunk = {base_line, base_end - base_line, line, run_end - line};
        }
        if (run_end == model->lines.count) break;
        base_line = base_end + 1;
        line = run_end + 1;
    }
}

// What view/layout.h relies on, checked without the model: every hunk inside both documents,
// ascending, apart, not empty, and the equal lines between hunks as many on one side as on the other.
static bool hunks_are_valid(const Array<DiffHunk> *hunks, uint64_t base_line_count, uint64_t document_line_count) {
    uint64_t base_line = 0;
    uint64_t document_line = 0;
    for (uint64_t index = 0; index < hunks->count; index++) {
        const DiffHunk *hunk = &hunks->items[index];
        if (hunk->base_line_count == 0 && hunk->document_line_count == 0) return false;
        if (hunk->base_first_line < base_line || hunk->document_first_line < document_line) return false;
        if (hunk->base_first_line - base_line != hunk->document_first_line - document_line) return false;
        if (index > 0 && hunk->base_first_line == base_line) return false;
        if (hunk->base_line_count > base_line_count - hunk->base_first_line) return false;
        if (hunk->document_line_count > document_line_count - hunk->document_first_line) return false;
        base_line = hunk->base_first_line + hunk->base_line_count;
        document_line = hunk->document_first_line + hunk->document_line_count;
    }
    return base_line <= base_line_count && base_line_count - base_line == document_line_count - document_line;
}

static bool hunks_are_equal(const Array<DiffHunk> *first, const Array<DiffHunk> *second) {
    if (first->count != second->count) return false;
    return first->count == 0 || memcmp(first->items, second->items, first->count * sizeof(DiffHunk)) == 0;
}

static void model_fill_randomly(Model *model, uint64_t step_count, uint64_t *random_state) {
    array_clear(&model->lines);
    model->base_line_count = 0;
    // Runs, not single steps, so that long equal stretches and wide hunks both occur.
    uint64_t kind = 0;
    for (uint64_t step = 0; step < step_count; step++) {
        if (random_next(random_state) % 3 == 0) kind = random_next(random_state) % 4;
        if (kind == 0) {
            model->base_line_count += 1;
        } else {
            ModelLine *line = array_append(&model->lines);
            ASSERT(line != nullptr);
            line->is_differing = kind == 1;
            if (kind != 1) {
                line->base_line = model->base_line_count;
                model->base_line_count += 1;
            }
        }
    }
    if (model->lines.count == 0) {
        ModelLine *line = array_append(&model->lines);
        ASSERT(line != nullptr);
        line->is_differing = true;
    }
}

constexpr uint64_t MODEL_LINE_CAPACITY = 1 << 16;

static void test_random_changes_against_model() {
    Model model = {};
    model.lines = array_create<ModelLine>(MODEL_LINE_CAPACITY);
    Array<DiffHunk> hunks = array_create<DiffHunk>(MODEL_LINE_CAPACITY);
    Array<DiffHunk> expected = array_create<DiffHunk>(MODEL_LINE_CAPACITY);
    uint64_t seed_count = memory_is_guarded() ? 1000 : 2000;
    uint64_t failure_count = 0;
    for (uint64_t seed = 1; seed <= seed_count && failure_count < 5; seed++) {
        uint64_t random_state = seed;
        model_fill_randomly(&model, random_next(&random_state) % 200, &random_state);
        model_derive_hunks(&model, &hunks);
        CHECK(hunks_are_valid(&hunks, model.base_line_count, model.lines.count));
        for (uint64_t round = 0; round < 200; round++) {
            uint64_t line_count = model.lines.count;
            uint64_t first_line = random_next(&random_state) % line_count;
            uint64_t removed_newline_limit = line_count - 1 - first_line;
            uint64_t removed_newline_count = 0;
            uint64_t inserted_newline_count = 0;
            uint64_t shape = random_next(&random_state) % 8;
            if (shape == 0) removed_newline_count = random_next(&random_state) % (removed_newline_limit + 1);
            if (shape == 1 || shape == 2) removed_newline_count = random_next(&random_state) % 3;
            if (shape == 2 || shape == 3) inserted_newline_count = random_next(&random_state) % 3;
            if (shape == 4 && line_count < 300) inserted_newline_count = random_next(&random_state) % 40;
            removed_newline_count = minimum(removed_newline_count, removed_newline_limit);

            model_apply_change(&model, first_line, removed_newline_count, inserted_newline_count);
            bool is_applied = diff_hunks_apply_change(&hunks, first_line, removed_newline_count, inserted_newline_count);
            model_derive_hunks(&model, &expected);
            bool is_right = is_applied && hunks_are_valid(&hunks, model.base_line_count, model.lines.count) &&
                            hunks_are_equal(&hunks, &expected);
            CHECK(is_right);
            if (!is_right) {
                printf("test_random_changes_against_model: seed %llu round %llu\n", (unsigned long long)seed,
                       (unsigned long long)round);
                failure_count += 1;
                break;
            }
        }
    }
    array_destroy(&model.lines);
    array_destroy(&hunks);
    array_destroy(&expected);
}

static void test_single_changes() {
    Array<DiffHunk> hunks = array_create<DiffHunk>(8);

    // Typing in a line of a document that equals its base.
    CHECK(diff_hunks_apply_change(&hunks, 5, 0, 0));
    CHECK(hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 5 && hunks.items[0].base_line_count == 1);
    CHECK(hunks.items[0].document_first_line == 5 && hunks.items[0].document_line_count == 1);

    // Typing in the same line again changes nothing.
    CHECK(diff_hunks_apply_change(&hunks, 5, 0, 0));
    CHECK(hunks.count == 1 && hunks.items[0].base_line_count == 1 && hunks.items[0].document_line_count == 1);

    // A newline typed in line 2 moves the hunk down.
    CHECK(diff_hunks_apply_change(&hunks, 2, 0, 1));
    CHECK(hunks.count == 2);
    CHECK(hunks.items[0].base_first_line == 2 && hunks.items[0].base_line_count == 1);
    CHECK(hunks.items[0].document_first_line == 2 && hunks.items[0].document_line_count == 2);
    CHECK(hunks.items[1].base_first_line == 5 && hunks.items[1].document_first_line == 6);

    // The line between the hunks touches both: they become one.
    CHECK(diff_hunks_apply_change(&hunks, 4, 0, 0));
    CHECK(hunks.count == 2);
    CHECK(diff_hunks_apply_change(&hunks, 5, 0, 0));
    CHECK(hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 2 && hunks.items[0].base_line_count == 4);
    CHECK(hunks.items[0].document_first_line == 2 && hunks.items[0].document_line_count == 5);

    // Joining lines 0 and 1 leaves no equal line in front of the hunk.
    CHECK(diff_hunks_apply_change(&hunks, 0, 1, 0));
    CHECK(hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 0 && hunks.items[0].base_line_count == 6);
    CHECK(hunks.items[0].document_first_line == 0 && hunks.items[0].document_line_count == 6);
    array_destroy(&hunks);
}

static void test_removed_lines_at_document_end() {
    Array<DiffHunk> hunks = array_create<DiffHunk>(8);
    // The base has ten lines, the document its first four.
    *array_append(&hunks) = {4, 6, 4, 0};

    // A change of line 2 does not touch the hunk; a change of line 3 does.
    CHECK(diff_hunks_apply_change(&hunks, 2, 0, 0));
    CHECK(hunks.count == 2 && hunks.items[1].document_first_line == 4 && hunks.items[1].document_line_count == 0);
    CHECK(diff_hunks_apply_change(&hunks, 3, 0, 2));
    CHECK(hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 2 && hunks.items[0].base_line_count == 8);
    CHECK(hunks.items[0].document_first_line == 2 && hunks.items[0].document_line_count == 4);
    array_destroy(&hunks);
}

static void test_full_array() {
    Array<DiffHunk> hunks = array_create<DiffHunk>(2);
    *array_append(&hunks) = {10, 1, 10, 1};
    *array_append(&hunks) = {20, 1, 20, 1};
    DiffHunk before[2] = {hunks.items[0], hunks.items[1]};

    CHECK(!diff_hunks_apply_change(&hunks, 5, 0, 3));
    CHECK(!diff_hunks_apply_change(&hunks, 15, 2, 0));
    CHECK(!diff_hunks_apply_change(&hunks, 30, 0, 0));
    CHECK(hunks.count == 2 && memcmp(hunks.items, before, sizeof(before)) == 0);

    // Changes that touch a hunk need no room.
    CHECK(diff_hunks_apply_change(&hunks, 11, 0, 1));
    CHECK(hunks.count == 2 && hunks.items[0].document_line_count == 3 && hunks.items[1].document_first_line == 21);
    CHECK(diff_hunks_apply_change(&hunks, 12, 9, 0));
    CHECK(hunks.count == 1);
    CHECK(hunks.items[0].base_first_line == 10 && hunks.items[0].base_line_count == 11);
    CHECK(hunks.items[0].document_first_line == 10 && hunks.items[0].document_line_count == 3);

    // Line numbers no document can have are refused instead of wrapping around.
    CHECK(!diff_hunks_apply_change(&hunks, UINT64_MAX, 0, 0));
    CHECK(!diff_hunks_apply_change(&hunks, 1, UINT64_MAX - 1, 0));
    CHECK(!diff_hunks_apply_change(&hunks, 1, 0, UINT64_MAX - 1));
    CHECK(hunks.count == 1 && hunks.items[0].document_line_count == 3);
    array_destroy(&hunks);

    Array<DiffHunk> none = {};
    CHECK(!diff_hunks_apply_change(&none, 0, 0, 0));
}

// A second model that shares nothing with the first: the difference as one script, a symbol per step.
// A change turns the equal steps of the lines it replaces into removed base lines, drops the added
// ones and adds its own lines; the hunks are the runs between equal steps.
enum struct ScriptStep : uint8_t {
    Equal,     // one base line facing one document line
    Removed,   // one base line
    Added,     // one document line
};

static void script_apply_change(Array<ScriptStep> *script, uint64_t first_line, uint64_t removed_newline_count,
                                uint64_t inserted_newline_count) {
    uint64_t document_line = 0;
    uint64_t index = 0;
    while (document_line < first_line || script->items[index] == ScriptStep::Removed) {
        if (script->items[index] != ScriptStep::Removed) document_line += 1;
        index += 1;
    }
    uint64_t insert_index = index;
    uint64_t replaced_line_count = 0;
    while (replaced_line_count <= removed_newline_count) {
        if (script->items[index] == ScriptStep::Added) {
            array_remove(script, index);
            replaced_line_count += 1;
        } else {
            if (script->items[index] == ScriptStep::Equal) replaced_line_count += 1;
            script->items[index] = ScriptStep::Removed;
            index += 1;
        }
    }
    ScriptStep *inserted = array_insert(script, insert_index, inserted_newline_count + 1);
    ASSERT(inserted != nullptr);
    for (uint64_t step = 0; step <= inserted_newline_count; step++) inserted[step] = ScriptStep::Added;
}

static void script_derive_hunks(const Array<ScriptStep> *script, Array<DiffHunk> *hunks) {
    array_clear(hunks);
    DiffHunk hunk = {};
    for (uint64_t index = 0; index <= script->count; index++) {
        if (index < script->count && script->items[index] == ScriptStep::Removed) {
            hunk.base_line_count += 1;
        } else if (index < script->count && script->items[index] == ScriptStep::Added) {
            hunk.document_line_count += 1;
        } else {
            if (hunk.base_line_count + hunk.document_line_count > 0) *array_append(hunks) = hunk;
            hunk = {hunk.base_first_line + hunk.base_line_count + 1, 0,
                    hunk.document_first_line + hunk.document_line_count + 1, 0};
        }
    }
}

static uint64_t script_document_line_count(const Array<ScriptStep> *script) {
    uint64_t line_count = 0;
    for (uint64_t index = 0; index < script->count; index++) line_count += script->items[index] != ScriptStep::Removed;
    return line_count;
}

// Changes of every shape, chosen by where they lie relative to the hunks rather than at random
// lines only: at line 0, at the last line, at the first and the last line of a hunk, on the lines
// next to a hunk, and reaching from one hunk into the next ones.
static void test_changes_against_script_model() {
    constexpr uint64_t STEP_CAPACITY = 1 << 12;
    Array<ScriptStep> script = array_create<ScriptStep>(STEP_CAPACITY);
    Array<DiffHunk> hunks = array_create<DiffHunk>(STEP_CAPACITY);
    Array<DiffHunk> expected = array_create<DiffHunk>(STEP_CAPACITY);
    uint64_t seed_count = memory_is_guarded() ? 300 : 3000;
    uint64_t failure_count = 0;
    for (uint64_t seed = 1; seed <= seed_count && failure_count < 5; seed++) {
        uint64_t random_state = seed * 2654435761ull;
        array_clear(&script);
        uint64_t step_count = 1 + random_next(&random_state) % 120;
        uint64_t equal_share = 1 + random_next(&random_state) % 6;
        for (uint64_t step = 0; step < step_count; step++) {
            uint64_t choice = random_next(&random_state) % (equal_share + 2);
            *array_append(&script) = choice == 0 ? ScriptStep::Removed : choice == 1 ? ScriptStep::Added : ScriptStep::Equal;
        }
        // A document has at least one line.
        if (script_document_line_count(&script) == 0) *array_append(&script) = ScriptStep::Equal;
        script_derive_hunks(&script, &hunks);
        for (uint64_t round = 0; round < 60; round++) {
            uint64_t line_count = script_document_line_count(&script);
            uint64_t first_line = random_next(&random_state) % line_count;
            uint64_t place = random_next(&random_state) % 8;
            if (place == 0) first_line = 0;
            if (place == 1) first_line = line_count - 1;
            if (place >= 2 && place <= 5 && hunks.count > 0) {
                const DiffHunk *hunk = &hunks.items[random_next(&random_state) % hunks.count];
                uint64_t hunk_end_line = hunk->document_first_line + hunk->document_line_count;
                if (place == 2) first_line = hunk->document_first_line;
                if (place == 3) first_line = hunk_end_line;
                if (place == 4)
                    first_line = hunk->document_first_line - minimum<uint64_t>(hunk->document_first_line, 1 + round % 2);
                if (place == 5) first_line = hunk_end_line + round % 2;
                first_line = minimum(first_line, line_count - 1);
            }
            uint64_t removed_newline_limit = line_count - 1 - first_line;
            uint64_t removed_newline_count = 0;
            uint64_t reach = random_next(&random_state) % 6;
            if (reach == 1) removed_newline_count = random_next(&random_state) % 3;
            if (reach == 2) removed_newline_count = random_next(&random_state) % 20;
            if (reach == 3) removed_newline_count = removed_newline_limit;
            if (reach == 4 && removed_newline_limit > 0) removed_newline_count = removed_newline_limit - 1;
            removed_newline_count = minimum(removed_newline_count, removed_newline_limit);
            uint64_t inserted_newline_count = random_next(&random_state) % 4 == 0 ? random_next(&random_state) % 5 : 0;
            if (script.count + inserted_newline_count + 1 > STEP_CAPACITY) inserted_newline_count = 0;

            script_apply_change(&script, first_line, removed_newline_count, inserted_newline_count);
            bool is_applied = diff_hunks_apply_change(&hunks, first_line, removed_newline_count, inserted_newline_count);
            script_derive_hunks(&script, &expected);
            bool is_right = is_applied && hunks_are_equal(&hunks, &expected);
            CHECK(is_right);
            if (!is_right) {
                printf("test_changes_against_script_model: seed %llu round %llu\n", (unsigned long long)seed,
                       (unsigned long long)round);
                failure_count += 1;
                break;
            }
        }
    }
    array_destroy(&script);
    array_destroy(&hunks);
    array_destroy(&expected);
}

// Hunks and changes whose line numbers are near the end of 64 bits: exact where the result fits,
// refused with the hunks as they were where it does not.
static void test_line_numbers_near_limit() {
    constexpr uint64_t FAR = UINT64_MAX - 1000;
    Array<DiffHunk> hunks = array_create<DiffHunk>(8);
    *array_append(&hunks) = {10, 1, 10, 1};
    *array_append(&hunks) = {FAR, 5, FAR, 2};
    DiffHunk before[2] = {hunks.items[0], hunks.items[1]};

    // Inserting so many lines that the last hunk would leave 64 bits, in front of the hunks, inside
    // one and between them.
    CHECK(!diff_hunks_apply_change(&hunks, 1, 0, 999));
    CHECK(!diff_hunks_apply_change(&hunks, 1, 0, UINT64_MAX - 2));
    CHECK(!diff_hunks_apply_change(&hunks, 10, 0, 2000));
    CHECK(!diff_hunks_apply_change(&hunks, FAR - 5, 0, 999));
    CHECK(!diff_hunks_apply_change(&hunks, FAR + 1, 0, 999));
    CHECK(hunks.count == 2 && memcmp(hunks.items, before, sizeof(before)) == 0);

    // The most that fits: the last hunk ends at line 2^64 - 1.
    CHECK(diff_hunks_apply_change(&hunks, 1, 0, 998));
    CHECK(hunks.count == 3);
    CHECK(hunks.items[0].base_first_line == 1 && hunks.items[0].base_line_count == 1);
    CHECK(hunks.items[0].document_first_line == 1 && hunks.items[0].document_line_count == 999);
    CHECK(hunks.items[1].base_first_line == 10 && hunks.items[1].document_first_line == 1008);
    CHECK(hunks.items[2].base_first_line == FAR && hunks.items[2].document_first_line == UINT64_MAX - 2);
    CHECK(hunks_are_valid(&hunks, FAR + 5, UINT64_MAX));

    // A change two lines in front of the far hunk, then one that joins the two.
    CHECK(diff_hunks_apply_change(&hunks, UINT64_MAX - 4, 0, 0));
    CHECK(hunks.count == 4 && hunks.items[2].base_first_line == FAR - 2 &&
          hunks.items[2].document_first_line == UINT64_MAX - 4);
    CHECK(diff_hunks_apply_change(&hunks, UINT64_MAX - 3, 2, 0));
    CHECK(hunks.count == 3);
    CHECK(hunks.items[2].base_first_line == FAR - 2 && hunks.items[2].base_line_count == 7);
    CHECK(hunks.items[2].document_first_line == UINT64_MAX - 4 && hunks.items[2].document_line_count == 2);
    CHECK(hunks_are_valid(&hunks, FAR + 5, UINT64_MAX - 2));

    // Removing more than a thousand lines at line 0 moves the far hunk up.
    CHECK(diff_hunks_apply_change(&hunks, 0, 1007, 0));
    CHECK(hunks.count == 2);
    CHECK(hunks.items[0].base_first_line == 0 && hunks.items[0].base_line_count == 11);
    CHECK(hunks.items[0].document_first_line == 0 && hunks.items[0].document_line_count == 2);
    CHECK(hunks.items[1].base_first_line == FAR - 2 && hunks.items[1].document_first_line == FAR - 11);
    CHECK(hunks_are_valid(&hunks, FAR + 5, UINT64_MAX - 1009));
    array_destroy(&hunks);

    // A base of nearly 2^64 lines against a document of one line.
    Array<DiffHunk> removed = array_create<DiffHunk>(4);
    *array_append(&removed) = {1, UINT64_MAX - 1, 1, 0};
    CHECK(diff_hunks_apply_change(&removed, 0, 0, 3));
    CHECK(removed.count == 1);
    CHECK(removed.items[0].base_first_line == 0 && removed.items[0].base_line_count == UINT64_MAX);
    CHECK(removed.items[0].document_first_line == 0 && removed.items[0].document_line_count == 4);
    array_destroy(&removed);
}

static void test_many_hunks_timing() {
    uint64_t hunk_count = 100000;
    uint64_t change_count = 10000;
    Array<DiffHunk> hunks = array_create<DiffHunk>(hunk_count + change_count);
    for (uint64_t index = 0; index < hunk_count; index++) *array_append(&hunks) = {index * 4, 1, index * 4, 1};
    uint64_t line_count = hunk_count * 4;
    uint64_t random_state = 7;

    TestTimes start = test_times_now();
    for (uint64_t change = 0; change < change_count; change++) {
        diff_hunks_apply_change(&hunks, random_next(&random_state) % hunk_count * 4, 0, 0);
    }
    uint64_t inside_time = test_times_since(start).clock_nanoseconds;
    CHECK(hunks.count == hunk_count && hunks_are_valid(&hunks, line_count, line_count));

    start = test_times_now();
    for (uint64_t change = 0; change < change_count; change++) {
        diff_hunks_apply_change(&hunks, random_next(&random_state) % 64, 0, 1);
        line_count += 1;
    }
    TestTimes shift_times = test_times_since(start);
    uint64_t shift_time = shift_times.clock_nanoseconds;
    CHECK(hunks_are_valid(&hunks, hunk_count * 4, line_count));

    start = test_times_now();
    uint64_t applied_count = 0;
    for (uint64_t change = 0; change < change_count; change++) {
        uint64_t first_line = random_next(&random_state) % line_count;
        uint64_t removed_newline_count = minimum<uint64_t>(random_next(&random_state) % 3, line_count - 1 - first_line);
        uint64_t inserted_newline_count = random_next(&random_state) % 3;
        if (diff_hunks_apply_change(&hunks, first_line, removed_newline_count, inserted_newline_count)) {
            line_count = line_count - removed_newline_count + inserted_newline_count;
            applied_count += 1;
        }
    }
    uint64_t random_time = test_times_since(start).clock_nanoseconds;
    CHECK(applied_count == change_count);
    CHECK(hunks_are_valid(&hunks, hunk_count * 4, line_count));

    printf("diff_hunks_apply_change with %llu hunks, nanoseconds per change: %llu inside a hunk, "
           "%llu inserting a line near the start, %llu random\n",
           (unsigned long long)hunk_count, (unsigned long long)(inside_time / change_count),
           (unsigned long long)(shift_time / change_count), (unsigned long long)(random_time / change_count));
    // The unoptimized build needs about half a millisecond to move 100 thousand hunks.
    CHECK(memory_is_guarded() || shift_times.thread_nanoseconds / change_count < 25000000);
    array_destroy(&hunks);
}

int32_t main() {
    test_single_changes();
    test_removed_lines_at_document_end();
    test_full_array();
    test_random_changes_against_model();
    test_changes_against_script_model();
    test_line_numbers_near_limit();
    test_many_hunks_timing();
    return test_finish("diff_hunks");
}
