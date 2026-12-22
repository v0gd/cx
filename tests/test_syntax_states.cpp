#include "test_syntax_support.h"

// SyntaxStates is tested against a model that holds, for every line, the recorded start state and
// whether the line is stale. Each call has an exact effect on the model, and after every call the
// structure is compared with it and its own invariant is checked with the real lexers.

struct LinePool {
    Language language;
    const String *lines;
    uint32_t line_count;
};

// The first line of each pool leaves the state as it is in code, so that documents converge.
static const String CPP_LINES[] = {
    TEST_FRAGMENT("int x = 1;"),   TEST_FRAGMENT(""),           TEST_FRAGMENT("/* open"),      TEST_FRAGMENT("close */ x"),
    TEST_FRAGMENT("/* a */"),      TEST_FRAGMENT("// line \\"), TEST_FRAGMENT("R\"d(raw"),     TEST_FRAGMENT(")d\" y"),
    TEST_FRAGMENT("#define A \\"), TEST_FRAGMENT("\"str\\"),    TEST_FRAGMENT("R\"other(raw"), TEST_FRAGMENT(")other\""),
};
static const String JAVASCRIPT_LINES[] = {
    TEST_FRAGMENT("let a = b;"), TEST_FRAGMENT(""),     TEST_FRAGMENT("`tpl ${"), TEST_FRAGMENT("} more`"),
    TEST_FRAGMENT("`"),          TEST_FRAGMENT("/* c"), TEST_FRAGMENT("*/ / 2"),  TEST_FRAGMENT("x = {"),
    TEST_FRAGMENT("}"),          TEST_FRAGMENT("'s\\"), TEST_FRAGMENT("${ `"),    TEST_FRAGMENT("{"),
    TEST_FRAGMENT("}`"),         TEST_FRAGMENT("x"),
};
static const String BASH_LINES[] = {
    TEST_FRAGMENT("echo x"),
    TEST_FRAGMENT(""),
    TEST_FRAGMENT("cat <<EOF"),
    TEST_FRAGMENT("EOF"),
    TEST_FRAGMENT("cat <<-'A' <<B"),
    TEST_FRAGMENT("A"),
    TEST_FRAGMENT("B"),
    TEST_FRAGMENT("echo \"open"),
    TEST_FRAGMENT("close\" $("),
    TEST_FRAGMENT(")"),
    TEST_FRAGMENT("'"),
    TEST_FRAGMENT("${x:-"),
    TEST_FRAGMENT("}"),
    TEST_FRAGMENT("x=$(("),
    TEST_FRAGMENT("))"),
    TEST_FRAGMENT("foo \\"),
};
static const String PYTHON_LINES[] = {
    TEST_FRAGMENT("x = 1"), TEST_FRAGMENT(""),      TEST_FRAGMENT("'''"), TEST_FRAGMENT("\"\"\""),
    TEST_FRAGMENT("f'''{"), TEST_FRAGMENT("r'a\\"), TEST_FRAGMENT("# c"),
};
static const String GO_LINES[] = {
    TEST_FRAGMENT("x := 1"), TEST_FRAGMENT(""),   TEST_FRAGMENT("`"),
    TEST_FRAGMENT("/*"),     TEST_FRAGMENT("*/"), TEST_FRAGMENT("// c"),
};

#define LINE_POOL(language, lines)                                                                                          \
    LinePool {                                                                                                              \
        language, lines, sizeof(lines) / sizeof(lines[0])                                                                   \
    }
static const LinePool LINE_POOLS[] = {
    LINE_POOL(Language::Cpp, CPP_LINES),   LINE_POOL(Language::JavaScript, JAVASCRIPT_LINES),
    LINE_POOL(Language::Bash, BASH_LINES), LINE_POOL(Language::Python, PYTHON_LINES),
    LINE_POOL(Language::Go, GO_LINES),     LINE_POOL(Language::TypeScript, JAVASCRIPT_LINES),
};
constexpr uint32_t LINE_POOL_COUNT = sizeof(LINE_POOLS) / sizeof(LINE_POOLS[0]);

struct Model {
    LinePool pool;
    uint16_t *lines;         // index into the pool, per line
    SyntaxState *recorded;   // the start state SyntaxStates must report, per line
    uint8_t *is_stale;
    uint64_t line_count;
    uint64_t capacity;
    uint64_t lexed_line_count;
};

static void model_create(Model *model, LinePool pool, uint64_t capacity, Arena *arena) {
    *model = {};
    model->pool = pool;
    model->capacity = capacity;
    model->lines = arena_allocate_array<uint16_t>(arena, capacity);
    model->recorded = arena_allocate_array<SyntaxState>(arena, capacity);
    model->is_stale = arena_allocate_array<uint8_t>(arena, capacity);
    ASSERT(model->lines != nullptr && model->recorded != nullptr && model->is_stale != nullptr);
}

// As after syntax_states_create or syntax_states_reset; the lines themselves stay.
static void model_reset(Model *model, uint64_t line_count) {
    ASSERT(line_count >= 1 && line_count <= model->capacity);
    model->line_count = line_count;
    for (uint64_t line = 0; line < line_count; line += 1) {
        model->recorded[line] = {};
        model->is_stale[line] = line + 1 < line_count ? 1 : 0;
    }
}

static String model_line_text(const Model *model, uint64_t line) {
    return model->pool.lines[model->lines[line]];
}

static SyntaxState model_lex_line(const Model *model, uint64_t line, SyntaxState state) {
    uint32_t token_count = 0;
    return syntax_lex_line(model->pool.language, state, model_line_text(model, line), nullptr, 0, &token_count);
}

static uint16_t model_random_line(const Model *model, uint64_t *random_state) {
    if (random_next(random_state) % 100 < 55) return 0;
    return (uint16_t)(random_next(random_state) % model->pool.line_count);
}

// Replaces lines [first_line, first_line + removed_count] by inserted_count + 1 lines, which is the
// most a change with these counts can alter.
static void model_apply_change(Model *model, uint64_t first_line, uint64_t removed_count, uint64_t inserted_count,
                               uint64_t *random_state) {
    uint64_t old_line_count = model->line_count;
    uint64_t new_line_count = old_line_count - removed_count + inserted_count;
    ASSERT(first_line + removed_count < old_line_count && new_line_count <= model->capacity);
    uint64_t old_tail_line = first_line + removed_count + 1;
    uint64_t new_tail_line = first_line + inserted_count + 1;
    uint64_t tail_count = old_line_count - old_tail_line;
    memmove(model->lines + new_tail_line, model->lines + old_tail_line, tail_count * sizeof(uint16_t));
    memmove(model->recorded + new_tail_line, model->recorded + old_tail_line, tail_count * sizeof(SyntaxState));
    memmove(model->is_stale + new_tail_line, model->is_stale + old_tail_line, tail_count);
    for (uint64_t line = first_line; line < new_tail_line; line += 1) {
        model->lines[line] = model_random_line(model, random_state);
        model->recorded[line] = model->recorded[first_line];
        model->is_stale[line] = 1;
    }
    model->line_count = new_line_count;
}

static uint64_t model_next_line(const Model *model) {
    for (uint64_t line = 0; line < model->line_count; line += 1) {
        if (model->is_stale[line] != 0) return line;
    }
    return INVALID_LINE;
}

static uint32_t model_stale_range_count(const Model *model) {
    uint32_t count = 0;
    for (uint64_t line = 0; line < model->line_count; line += 1) {
        if (model->is_stale[line] != 0 && (line == 0 || model->is_stale[line - 1] == 0)) count += 1;
    }
    return count;
}

// What must hold for the structure by itself: the gap buffer is in order, no run is redundant (so
// that their number is the number of places where the state changes), and the stale ranges ascend
// without touching.
static bool states_are_well_formed(const SyntaxStates *states) {
    uint64_t capacity = states->runs.capacity;
    if (capacity != SYNTAX_RUN_LIMIT || states->gap_start > states->gap_end || states->gap_end > capacity) return false;
    if (states->line_count == 0) return false;
    uint64_t previous_line = 0;
    SyntaxState previous_state = {};
    for (uint64_t slot = 0; slot < capacity; slot += 1) {
        if (slot == states->gap_start) slot = states->gap_end;
        if (slot == capacity) break;
        const SyntaxRun *run = &states->runs.items[slot];
        if (slot >= states->gap_end && (run->line == 0 || run->line >= states->line_count)) return false;
        uint64_t line = slot < states->gap_start ? run->line : states->line_count - run->line;
        if (line <= previous_line || line >= states->line_count) return false;
        if (test_states_equal(run->state, previous_state)) return false;
        previous_line = line;
        previous_state = run->state;
    }
    if (states->stale_range_count > SYNTAX_STALE_RANGE_LIMIT) return false;
    for (uint32_t index = 0; index < SYNTAX_STALE_RANGE_LIMIT; index += 1) {
        SyntaxStaleRange range = states->stale_ranges[index];
        if (index >= states->stale_range_count) {
            if (range.first_line != 0 || range.end_line != 0) return false;
            continue;
        }
        if (range.first_line >= range.end_line || range.end_line > states->line_count) return false;
        if (index > 0 && states->stale_ranges[index - 1].end_line >= range.first_line) return false;
    }
    return true;
}

static uint64_t states_run_count(const SyntaxStates *states) {
    return states->gap_start + (states->runs.capacity - states->gap_end);
}

static bool states_line_is_stale(const SyntaxStates *states, uint64_t line) {
    for (uint32_t index = 0; index < states->stale_range_count; index += 1) {
        if (line >= states->stale_ranges[index].first_line && line < states->stale_ranges[index].end_line) return true;
    }
    return false;
}

// Compares the structure with the model line by line, and checks the invariant of the header:
// every line outside the stale ranges is linked. Where the structure joined stale ranges because
// there were too many, the model takes over the lines that became stale by it.
static bool states_match_model(const SyntaxStates *states, Model *model) {
    if (!states_are_well_formed(states)) return false;
    if (states->line_count != model->line_count) return false;
    bool is_exact = model_stale_range_count(model) <= SYNTAX_STALE_RANGE_LIMIT;
    for (uint64_t line = 0; line < model->line_count; line += 1) {
        if (!test_states_equal(syntax_states_at_line(states, line), model->recorded[line])) return false;
        bool is_stale = states_line_is_stale(states, line);
        if (model->is_stale[line] != 0 && !is_stale) return false;
        if (model->is_stale[line] == 0 && is_stale) {
            if (is_exact) return false;
            model->is_stale[line] = 1;
        }
    }
    uint64_t expected_next_line = states->is_truncated ? INVALID_LINE : model_next_line(model);
    if (syntax_states_next_line(states) != expected_next_line) return false;
    if (!test_state_is_zero(model->recorded[0])) return false;
    for (uint64_t line = 0; line + 1 < model->line_count; line += 1) {
        if (model->is_stale[line] != 0) continue;
        if (!test_states_equal(model_lex_line(model, line, model->recorded[line]), model->recorded[line + 1])) return false;
    }
    return true;
}

// Nothing is stale and every recorded state is what a fresh pass over the whole text gives.
static bool states_are_complete(const SyntaxStates *states, const Model *model) {
    if (states->stale_range_count != 0 || states->is_truncated || syntax_states_next_line(states) != INVALID_LINE)
        return false;
    SyntaxState state = {};
    for (uint64_t line = 0; line < model->line_count; line += 1) {
        if (!test_states_equal(syntax_states_at_line(states, line), state)) return false;
        state = model_lex_line(model, line, state);
    }
    return true;
}

struct Driver {
    SyntaxStates states;
    Model model;
    uint64_t random_state;
    uint64_t seed;
    uint64_t round;
    bool has_failed;
    // Off for long passes over long documents, where comparing every line after every step costs
    // too much: the comparison is then made once at the end of the pass.
    bool skips_check_after_lexing;
};

static void driver_check(Driver *driver, bool is_right, const char *what) {
    test_check_count += 1;
    if (is_right || driver->has_failed) return;
    // Only the first failure of a seed is reported: everything after it follows from it.
    driver->has_failed = true;
    test_report_failure(what, __FILE__, __LINE__);
    fprintf(stderr, "  language %.*s, seed %llu, round %llu, %llu lines\n",
            (int)language_name(driver->model.pool.language).size,
            (const char *)language_name(driver->model.pool.language).data, (unsigned long long)driver->seed,
            (unsigned long long)driver->round, (unsigned long long)driver->model.line_count);
}

static void driver_create(Driver *driver, LinePool pool, uint64_t line_count, uint64_t capacity, uint64_t seed,
                          Arena *arena) {
    *driver = {};
    driver->seed = seed;
    driver->random_state = seed;
    model_create(&driver->model, pool, capacity, arena);
    for (uint64_t line = 0; line < line_count; line += 1)
        driver->model.lines[line] = model_random_line(&driver->model, &driver->random_state);
    model_reset(&driver->model, line_count);
    syntax_states_create(&driver->states, line_count);
    driver_check(driver, states_match_model(&driver->states, &driver->model), "states after create match the model");
}

static void driver_destroy(Driver *driver) {
    syntax_states_destroy(&driver->states);
    *driver = {};
}

static void driver_apply_change(Driver *driver, uint64_t first_line, uint64_t removed_count, uint64_t inserted_count) {
    model_apply_change(&driver->model, first_line, removed_count, inserted_count, &driver->random_state);
    syntax_states_apply_change(&driver->states, first_line, removed_count, inserted_count);
    driver_check(driver, states_match_model(&driver->states, &driver->model), "states after apply_change match the model");
}

static void driver_apply_random_change(Driver *driver, uint64_t size_limit) {
    Model *model = &driver->model;
    uint64_t first_line = random_next(&driver->random_state) % model->line_count;
    uint64_t removed_limit = minimum(size_limit, model->line_count - 1 - first_line);
    uint64_t removed_count = random_next(&driver->random_state) % (removed_limit + 1);
    uint64_t inserted_limit = minimum(size_limit, model->capacity - (model->line_count - removed_count));
    uint64_t inserted_count = random_next(&driver->random_state) % (inserted_limit + 1);
    // Most changes are inside one line: a keystroke.
    if (random_next(&driver->random_state) % 3 == 0) {
        removed_count = 0;
        inserted_count = 0;
    }
    driver_apply_change(driver, first_line, removed_count, inserted_count);
}

// One step of the loop of the header. False when there was nothing to lex.
static bool driver_lex_line(Driver *driver) {
    Model *model = &driver->model;
    uint64_t line = syntax_states_next_line(&driver->states);
    driver_check(driver, line == model_next_line(model), "next_line is the first stale line");
    if (line == INVALID_LINE || line >= model->line_count) return false;
    SyntaxState end_state = model_lex_line(model, line, syntax_states_at_line(&driver->states, line));
    syntax_states_set_line_end_state(&driver->states, end_state);
    model->is_stale[line] = 0;
    if (line + 1 < model->line_count && !test_states_equal(model->recorded[line + 1], end_state)) {
        model->recorded[line + 1] = end_state;
        model->is_stale[line + 1] = 1;
    }
    model->lexed_line_count += 1;
    if (!driver->skips_check_after_lexing) {
        driver_check(driver, states_match_model(&driver->states, model), "states after set_line_end_state match the model");
    }
    return true;
}

static void driver_complete(Driver *driver) {
    while (driver_lex_line(driver)) {}
    driver_check(driver, states_match_model(&driver->states, &driver->model), "states after a pass match the model");
    driver_check(driver, states_are_complete(&driver->states, &driver->model), "completed states equal a fresh pass");
}

static void test_random_changes() {
    uint64_t seed_count = memory_is_guarded() ? 4 : 8;
    uint64_t round_count = memory_is_guarded() ? 500 : 1000;
    constexpr uint64_t CAPACITY = 160;
    Arena arena = arena_create(1 << 20);
    for (uint32_t pool_index = 0; pool_index < LINE_POOL_COUNT; pool_index += 1) {
        for (uint64_t seed = 1; seed <= seed_count; seed += 1) {
            Driver driver;
            uint64_t line_count = seed == 1 ? 1 : 1 + (seed * 37) % 120;
            driver_create(&driver, LINE_POOLS[pool_index], line_count, CAPACITY, seed * 100 + pool_index, &arena);
            for (driver.round = 0; driver.round < round_count && !driver.has_failed; driver.round += 1) {
                uint64_t choice = random_next(&driver.random_state) % 100;
                if (choice < 35) {
                    driver_apply_random_change(&driver, random_next(&driver.random_state) % 8 == 0 ? 40 : 3);
                } else if (choice < 40) {
                    // Several changes before any lexing.
                    uint64_t change_count = 2 + random_next(&driver.random_state) % 5;
                    for (uint64_t index = 0; index < change_count; index += 1) driver_apply_random_change(&driver, 3);
                } else if (choice < 90) {
                    // A pass that is stopped before it is done.
                    uint64_t step_count = 1 + random_next(&driver.random_state) % 12;
                    for (uint64_t index = 0; index < step_count && driver_lex_line(&driver); index += 1) {}
                } else {
                    driver_complete(&driver);
                }
            }
            driver_complete(&driver);
            driver_destroy(&driver);
            arena_rewind(&arena, 0);
        }
    }
    arena_destroy(&arena);
}

// After one change to a document whose states are complete, exactly the changed lines are lexed
// and then the lines behind them up to the first whose state comes out as it was recorded.
static void test_lexed_line_count_after_change() {
    uint64_t round_count = memory_is_guarded() ? 300 : 1000;
    constexpr uint64_t CAPACITY = 160;
    Arena arena = arena_create(1 << 20);
    SyntaxState *fresh = arena_allocate_array<SyntaxState>(&arena, CAPACITY);
    ASSERT(fresh != nullptr);
    uint64_t used_size_before = arena.used_size;
    uint64_t propagated_total = 0;
    for (uint32_t pool_index = 0; pool_index < LINE_POOL_COUNT; pool_index += 1) {
        Driver driver;
        driver_create(&driver, LINE_POOLS[pool_index], 100, CAPACITY, 7000 + pool_index, &arena);
        driver_complete(&driver);
        Model *model = &driver.model;
        for (driver.round = 0; driver.round < round_count && !driver.has_failed; driver.round += 1) {
            uint64_t first_line = random_next(&driver.random_state) % model->line_count;
            uint64_t removed_count =
                random_next(&driver.random_state) % (minimum<uint64_t>(3, model->line_count - 1 - first_line) + 1);
            uint64_t inserted_count = model->line_count > 120 ? 0 : random_next(&driver.random_state) % 4;
            driver_apply_change(&driver, first_line, removed_count, inserted_count);

            SyntaxState state = {};
            for (uint64_t line = 0; line < model->line_count; line += 1) {
                fresh[line] = state;
                state = model_lex_line(model, line, state);
            }
            uint64_t expected_count = inserted_count + 1;
            for (uint64_t line = first_line + inserted_count + 1; line < model->line_count; line += 1) {
                if (test_states_equal(fresh[line], model->recorded[line])) break;
                expected_count += 1;
            }
            propagated_total += expected_count - (inserted_count + 1);

            uint64_t lexed_count_before = model->lexed_line_count;
            driver_complete(&driver);
            driver_check(&driver, model->lexed_line_count - lexed_count_before == expected_count,
                         "lexing stops at the first line whose state is as recorded");
        }
        driver_destroy(&driver);
        arena_rewind(&arena, used_size_before);
    }
    // The test means nothing unless changes do reach past the changed lines.
    CHECK(propagated_total > round_count);
    arena_destroy(&arena);
}

static void test_many_stale_ranges() {
    constexpr uint64_t LINE_COUNT = 1800;
    Arena arena = arena_create(1 << 20);
    for (uint32_t pool_index = 0; pool_index < LINE_POOL_COUNT; pool_index += 1) {
        Driver driver;
        driver_create(&driver, LINE_POOLS[pool_index], LINE_COUNT, LINE_COUNT + 400, 8000 + pool_index, &arena);
        driver.skips_check_after_lexing = true;
        driver_complete(&driver);

        // Sixteen separate ranges, then a seventeenth: the two nearest become one.
        for (uint64_t index = 1; index <= SYNTAX_STALE_RANGE_LIMIT; index += 1) {
            driver_apply_change(&driver, index * 100, 0, 0);
            CHECK(driver.states.stale_range_count == index);
        }
        driver_apply_change(&driver, 1650, 0, 0);
        CHECK(driver.states.stale_range_count == SYNTAX_STALE_RANGE_LIMIT);
        CHECK(driver.states.stale_ranges[15].first_line == 1600 && driver.states.stale_ranges[15].end_line == 1651);
        driver_apply_change(&driver, 30, 0, 0);
        CHECK(driver.states.stale_range_count == SYNTAX_STALE_RANGE_LIMIT);
        CHECK(driver.states.stale_ranges[0].first_line == 30 && driver.states.stale_ranges[0].end_line == 101);
        // Nearest are the two with the fewest lines between them, however long they are.
        driver_complete(&driver);
        for (uint64_t index = 1; index < SYNTAX_STALE_RANGE_LIMIT; index += 1)
            driver_apply_change(&driver, index * 100, 0, 0);
        driver_apply_change(&driver, 1600, 0, 199);
        CHECK(driver.states.stale_range_count == SYNTAX_STALE_RANGE_LIMIT);
        driver_apply_change(&driver, 1802, 0, 0);
        CHECK(driver.states.stale_range_count == SYNTAX_STALE_RANGE_LIMIT);
        CHECK(driver.states.stale_ranges[0].first_line == 100 && driver.states.stale_ranges[0].end_line == 101);
        CHECK(driver.states.stale_ranges[15].first_line == 1600 && driver.states.stale_ranges[15].end_line == 1803);
        // Many more, in no order, some with lines removed and inserted, and lexing in between.
        for (driver.round = 0; driver.round < 150 && !driver.has_failed; driver.round += 1) {
            uint64_t first_line = random_next(&driver.random_state) % (driver.model.line_count - 2);
            uint64_t kind = random_next(&driver.random_state) % 6;
            driver_apply_change(&driver, first_line, kind == 0 ? 1 : 0, kind == 1 ? 1 : 0);
            if (kind == 2) driver_lex_line(&driver);
        }
        driver_complete(&driver);
        driver_destroy(&driver);
        arena_rewind(&arena, 0);
    }
    arena_destroy(&arena);
}

static void test_one_line_document() {
    Arena arena = arena_create(1 << 20);
    for (uint32_t pool_index = 0; pool_index < LINE_POOL_COUNT; pool_index += 1) {
        Driver driver;
        driver_create(&driver, LINE_POOLS[pool_index], 1, 64, 9000 + pool_index, &arena);
        CHECK(syntax_states_next_line(&driver.states) == INVALID_LINE);
        CHECK(test_state_is_zero(syntax_states_at_line(&driver.states, 0)));
        // Without a stale line the call changes nothing.
        syntax_states_set_line_end_state(&driver.states, SyntaxState{1, 0, {}, 0, 0, 0});
        driver_check(&driver, states_match_model(&driver.states, &driver.model), "set_line_end_state without a stale line");
        driver_apply_change(&driver, 0, 0, 0);
        CHECK(syntax_states_next_line(&driver.states) == 0);
        driver_complete(&driver);
        for (driver.round = 0; driver.round < 40; driver.round += 1) {
            driver_apply_change(&driver, 0, 0, 1 + driver.round % 3);
            if (driver.round % 2 == 0) driver_lex_line(&driver);
            driver_apply_change(&driver, 0, driver.model.line_count - 1, 0);
            CHECK(driver.states.line_count == 1);
            if (driver.round % 3 == 0) driver_complete(&driver);
        }
        driver_complete(&driver);
        CHECK(driver.states.gap_start == 0 && driver.states.gap_end == driver.states.runs.capacity);
        driver_destroy(&driver);
        arena_rewind(&arena, 0);
    }
    // A document has at least one line, whatever the caller says.
    SyntaxStates states;
    syntax_states_create(&states, 0);
    CHECK(states.line_count == 1 && syntax_states_next_line(&states) == INVALID_LINE && states_are_well_formed(&states));
    // Counts that no document has are cut to what there is, and no line number reaches INVALID_LINE.
    syntax_states_apply_change(&states, 5, 3, 2);
    CHECK(states.line_count == 3 && states_are_well_formed(&states) && syntax_states_next_line(&states) == 0);
    syntax_states_set_line_end_state(&states, SyntaxState{1, 0, {}, 0, 0, 0});
    CHECK(syntax_states_at_line(&states, 1).mode == 1 && syntax_states_at_line(&states, 2).mode == 0);
    syntax_states_apply_change(&states, 1, 0, UINT64_MAX);
    CHECK(states.line_count == INVALID_LINE - 1 && states_are_well_formed(&states) && syntax_states_next_line(&states) == 1);
    CHECK(syntax_states_at_line(&states, 1).mode == 1 && syntax_states_at_line(&states, 1ull << 60).mode == 1);
    CHECK(syntax_states_at_line(&states, INVALID_LINE - 2).mode == 0 &&
          syntax_states_at_line(&states, INVALID_LINE - 3).mode == 1);
    syntax_states_apply_change(&states, UINT64_MAX, UINT64_MAX, 0);
    CHECK(states.line_count == INVALID_LINE - 1 && states_are_well_formed(&states));
    syntax_states_apply_change(&states, 0, UINT64_MAX, 0);
    CHECK(states.line_count == 1 && states_are_well_formed(&states) && states_run_count(&states) == 0);
    CHECK(syntax_states_next_line(&states) == 0 && test_state_is_zero(syntax_states_at_line(&states, 0)));
    syntax_states_destroy(&states);
    CHECK(states.runs.items == nullptr && states.line_count == 0);
    syntax_states_destroy(&states);
    arena_destroy(&arena);
}

static void test_remove_all_lines() {
    Arena arena = arena_create(1 << 20);
    for (uint32_t pool_index = 0; pool_index < LINE_POOL_COUNT; pool_index += 1) {
        for (uint64_t lexed_count = 0; lexed_count <= 240; lexed_count += 60) {
            Driver driver;
            driver_create(&driver, LINE_POOLS[pool_index], 200, 300, 9500 + pool_index, &arena);
            // Everything is removed while the first pass is at any place, and after it.
            for (uint64_t index = 0; index < lexed_count && driver_lex_line(&driver); index += 1) {}
            driver_apply_change(&driver, 0, driver.model.line_count - 1, 0);
            CHECK(driver.states.line_count == 1 && test_state_is_zero(syntax_states_at_line(&driver.states, 0)));
            CHECK(driver.states.gap_start == 0 && driver.states.gap_end == driver.states.runs.capacity);
            driver_complete(&driver);
            // And everything behind the first line of a document that has runs again.
            driver_apply_change(&driver, 0, 0, 150);
            driver_complete(&driver);
            driver_apply_change(&driver, 1, driver.model.line_count - 2, 0);
            CHECK(driver.states.line_count == 2);
            driver_complete(&driver);
            driver_apply_change(&driver, 0, 0, 150);
            for (uint64_t index = 0; index < lexed_count && driver_lex_line(&driver); index += 1) {}
            driver_apply_change(&driver, 75, driver.model.line_count - 76, 0);
            driver_complete(&driver);
            driver_destroy(&driver);
            arena_rewind(&arena, 0);
        }
    }
    arena_destroy(&arena);
}

// A document too long for the model: its lines are computed from the line number.
enum struct LongDocumentKind : uint8_t {
    Repeated,   // every line is lines[0]
    Cycle,      // line L is lines[L % cycle_size]
    Text,       // lines of `text`, with one line replaced by `changed_text`
};

struct LongDocument {
    LongDocumentKind kind;
    Language language;
    String lines[4];
    uint64_t cycle_size;
    String text;
    uint64_t *line_start_offsets;   // line_count + 1 of them; a line ends one byte before the next starts
    uint64_t changed_line;
    String changed_text;
    uint64_t line_count;
};

static String long_document_line(const LongDocument *document, uint64_t line) {
    switch (document->kind) {
    case LongDocumentKind::Repeated: return document->lines[0];
    case LongDocumentKind::Cycle: return document->lines[line % document->cycle_size];
    case LongDocumentKind::Text: break;
    }
    if (line == document->changed_line) return document->changed_text;
    uint64_t start_offset = document->line_start_offsets[line];
    return String{document->text.data + start_offset, document->line_start_offsets[line + 1] - 1 - start_offset};
}

// The loop of the header. Returns the number of lines lexed.
static uint64_t long_document_lex(const LongDocument *document, SyntaxStates *states) {
    uint64_t lexed_count = 0;
    for (;;) {
        uint64_t line = syntax_states_next_line(states);
        if (line == INVALID_LINE) break;
        uint32_t token_count = 0;
        SyntaxState state = syntax_lex_line(document->language, syntax_states_at_line(states, line),
                                            long_document_line(document, line), nullptr, 0, &token_count);
        syntax_states_set_line_end_state(states, state);
        lexed_count += 1;
    }
    return lexed_count;
}

// The recorded states equal a fresh pass over lines [0, line_count), and every line outside the
// stale ranges is linked.
static bool long_document_states_are_exact(const LongDocument *document, const SyntaxStates *states, uint64_t line_count) {
    if (!states_are_well_formed(states) || states->line_count != document->line_count) return false;
    SyntaxState state = {};
    for (uint64_t line = 0; line < document->line_count; line += 1) {
        SyntaxState recorded = syntax_states_at_line(states, line);
        if (line < line_count && !test_states_equal(recorded, state)) return false;
        uint32_t token_count = 0;
        state = syntax_lex_line(document->language, line < line_count ? state : recorded, long_document_line(document, line),
                                nullptr, 0, &token_count);
        bool is_linked =
            line + 1 == document->line_count || test_states_equal(syntax_states_at_line(states, line + 1), state);
        if (!is_linked && !states_line_is_stale(states, line)) return false;
    }
    return true;
}

static double milliseconds_since(TestTimes start_time) {
    return (double)test_times_since(start_time).clock_nanoseconds / 1e6;
}

// What a CHECK judges: the processor time of this thread since `start_time`.
static double thread_milliseconds_since(TestTimes start_time) {
    return (double)test_times_since(start_time).thread_nanoseconds / 1e6;
}

// Far above what any step here takes, and far below what it would take if it were quadratic.
constexpr double PASS_TIME_LIMIT_MILLISECONDS = 60000;

// A million lines that each open a block comment, or whatever of the language stays open.
static void test_lines_that_all_open() {
    uint64_t line_count = memory_is_guarded() ? 300000 : 1000000;
    static const LongDocument DOCUMENTS[] = {
        {LongDocumentKind::Repeated, Language::Cpp, {TEST_FRAGMENT("int x; /* open")}, 0, {}, nullptr, 0, {}, 0},
        {LongDocumentKind::Repeated, Language::Go, {TEST_FRAGMENT("x := 1 /* open")}, 0, {}, nullptr, 0, {}, 0},
        {LongDocumentKind::Repeated, Language::JavaScript, {TEST_FRAGMENT("let x = 1 /* open")}, 0, {}, nullptr, 0, {}, 0},
        {LongDocumentKind::Repeated, Language::TypeScript, {TEST_FRAGMENT("`${")}, 0, {}, nullptr, 0, {}, 0},
        {LongDocumentKind::Repeated, Language::Python, {TEST_FRAGMENT("x = '''")}, 0, {}, nullptr, 0, {}, 0},
        {LongDocumentKind::Repeated, Language::Bash, {TEST_FRAGMENT("x=$(")}, 0, {}, nullptr, 0, {}, 0},
        {LongDocumentKind::Repeated, Language::Bash, {TEST_FRAGMENT("cat <<EOF")}, 0, {}, nullptr, 0, {}, 0},
        {LongDocumentKind::Repeated, Language::Cpp, {TEST_FRAGMENT("R\"x(")}, 0, {}, nullptr, 0, {}, 0},
    };
    for (LongDocument document : DOCUMENTS) {
        document.line_count = line_count;
        SyntaxStates states;
        syntax_states_create(&states, line_count);
        TestTimes start_time = test_times_now();
        uint64_t lexed_count = long_document_lex(&document, &states);
        double pass_time = milliseconds_since(start_time);
        double pass_time_of_thread = thread_milliseconds_since(start_time);
        // Either the pass is done or it ran into the run limit; what it recorded is exact.
        uint64_t exact_line_count = states.is_truncated ? states.stale_ranges[0].first_line + 1 : line_count;
        CHECK(states.is_truncated || states.stale_range_count == 0);
        // The last line is lexed too: its state was recorded anew, which made it stale. So is the
        // line whose end state found no room.
        CHECK(lexed_count == exact_line_count);
        CHECK(long_document_states_are_exact(&document, &states, exact_line_count));
        CHECK(pass_time_of_thread < PASS_TIME_LIMIT_MILLISECONDS);
        printf("%-10.*s %llu lines of \"%.*s\": pass %8.2f ms, %llu runs%s\n", (int)language_name(document.language).size,
               (const char *)language_name(document.language).data, (unsigned long long)line_count,
               (int)document.lines[0].size, (const char *)document.lines[0].data, pass_time,
               (unsigned long long)states_run_count(&states), states.is_truncated ? ", truncated" : "");
        syntax_states_destroy(&states);
    }
}

// A million lines that alternate between two states need a run per line, which is more than
// SYNTAX_RUN_LIMIT.
static void test_run_limit() {
    uint64_t line_count = memory_is_guarded() ? 400000 : 1000000;
    LongDocument document = {};
    document.kind = LongDocumentKind::Cycle;
    document.language = Language::Cpp;
    document.lines[0] = string_literal("/* open");
    document.lines[1] = string_literal("close */ x");
    document.cycle_size = 2;
    document.line_count = line_count;

    SyntaxStates states;
    syntax_states_create(&states, line_count);
    TestTimes start_time = test_times_now();
    uint64_t lexed_count = long_document_lex(&document, &states);
    double pass_time = milliseconds_since(start_time);
    double pass_time_of_thread = thread_milliseconds_since(start_time);
    CHECK(states.is_truncated && syntax_states_next_line(&states) == INVALID_LINE);
    CHECK(states_run_count(&states) == SYNTAX_RUN_LIMIT);
    // Every line from 1 to SYNTAX_RUN_LIMIT has a run, and the end state of the last of them found no room.
    CHECK(lexed_count == SYNTAX_RUN_LIMIT + 1 && states.stale_range_count == 1 &&
          states.stale_ranges[0].first_line == SYNTAX_RUN_LIMIT);
    CHECK(long_document_states_are_exact(&document, &states, SYNTAX_RUN_LIMIT + 1));
    CHECK(pass_time_of_thread < PASS_TIME_LIMIT_MILLISECONDS);
    printf("run limit: %llu lines alternating between two states: pass stops after %llu lines and %8.2f ms\n",
           (unsigned long long)line_count, (unsigned long long)lexed_count, pass_time);

    // Nothing is recorded any more until a change, which lets lexing try again.
    SyntaxStates before = states;
    syntax_states_set_line_end_state(&states, SyntaxState{});
    CHECK(memcmp(&before, &states, sizeof(SyntaxStates)) == 0);
    // Whole cycles are removed and inserted, so that the document stays the one it is computed as.
    // 2000 runs less: the pass goes on where it ended and ends again 2000 lines further on.
    syntax_states_apply_change(&states, 1000, 2000, 0);
    document.line_count -= 2000;
    CHECK(!states.is_truncated && syntax_states_next_line(&states) == 1000 && states_are_well_formed(&states));
    CHECK(states_run_count(&states) == SYNTAX_RUN_LIMIT - 2000);
    long_document_lex(&document, &states);
    CHECK(states.is_truncated && states_run_count(&states) == SYNTAX_RUN_LIMIT && states_are_well_formed(&states));
    CHECK(states.stale_ranges[0].first_line == SYNTAX_RUN_LIMIT);
    CHECK(long_document_states_are_exact(&document, &states, SYNTAX_RUN_LIMIT + 1));
    // A change behind that line: the pass ends at the same line again.
    syntax_states_apply_change(&states, SYNTAX_RUN_LIMIT + 1000, 0, 4000);
    document.line_count += 4000;
    CHECK(!states.is_truncated && states_are_well_formed(&states));
    long_document_lex(&document, &states);
    CHECK(states.is_truncated && states.stale_ranges[0].first_line == SYNTAX_RUN_LIMIT && states_are_well_formed(&states));
    CHECK(long_document_states_are_exact(&document, &states, SYNTAX_RUN_LIMIT + 1));
    // With all lines but eleven removed the pass reaches the last line.
    syntax_states_apply_change(&states, 10, document.line_count - 11, 0);
    document.line_count = 11;
    CHECK(!states.is_truncated && states_are_well_formed(&states) && states.line_count == 11);
    long_document_lex(&document, &states);
    CHECK(!states.is_truncated && states.stale_range_count == 0 && long_document_states_are_exact(&document, &states, 11));

    // Reset starts over, and a document within the limit is lexed to its end.
    document.line_count = SYNTAX_RUN_LIMIT + 1;
    syntax_states_reset(&states, document.line_count);
    CHECK(!states.is_truncated && states_run_count(&states) == 0 && syntax_states_next_line(&states) == 0);
    CHECK(test_state_is_zero(syntax_states_at_line(&states, document.line_count - 1)));
    lexed_count = long_document_lex(&document, &states);
    CHECK(!states.is_truncated && lexed_count == SYNTAX_RUN_LIMIT && states_run_count(&states) == SYNTAX_RUN_LIMIT);
    CHECK(long_document_states_are_exact(&document, &states, document.line_count));
    // One more line whose state differs does not fit.
    syntax_states_apply_change(&states, document.line_count - 1, 0, 1);
    document.line_count += 1;
    long_document_lex(&document, &states);
    CHECK(states.is_truncated && states.stale_ranges[0].first_line == SYNTAX_RUN_LIMIT);
    CHECK(long_document_states_are_exact(&document, &states, SYNTAX_RUN_LIMIT + 1));
    syntax_states_destroy(&states);
}

// One change in `document` at its changed line, followed until nothing is stale. Prints what it cost.
static void long_document_change_line(LongDocument *document, SyntaxStates *states, String changed_text, const char *what) {
    document->changed_text = changed_text;
    TestTimes start_time = test_times_now();
    syntax_states_apply_change(states, document->changed_line, 0, 0);
    double change_time = milliseconds_since(start_time);
    double change_time_of_thread = thread_milliseconds_since(start_time);
    start_time = test_times_now();
    uint64_t lexed_count = long_document_lex(document, states);
    double lex_time = milliseconds_since(start_time);
    double lex_time_of_thread = thread_milliseconds_since(start_time);
    CHECK(states->stale_range_count == 0 && !states->is_truncated);
    CHECK(change_time_of_thread + lex_time_of_thread < PASS_TIME_LIMIT_MILLISECONDS);
    printf("  %-46s apply_change %9.4f ms, lexing loop %9.4f ms for %llu lines, %llu runs\n", what, change_time, lex_time,
           (unsigned long long)lexed_count, (unsigned long long)states_run_count(states));
}

// Code written without semicolons: what a line ends with makes no run, so a generated file of
// 600,000 lines stays far from SYNTAX_RUN_LIMIT.
static void test_javascript_without_semicolons() {
    uint64_t line_count = memory_is_guarded() ? 200000 : 600000;
    static const Language LANGUAGES[] = {Language::JavaScript, Language::TypeScript};
    for (Language language : LANGUAGES) {
        LongDocument document = {};
        document.kind = LongDocumentKind::Cycle;
        document.language = language;
        document.lines[0] = string_literal("const total = items.length");
        document.lines[1] = string_literal("let ratio = total /");
        document.lines[2] = string_literal("  count");
        document.lines[3] = string_literal("render(<Item key={id} />)");
        document.cycle_size = 4;
        document.line_count = line_count;

        SyntaxStates states;
        syntax_states_create(&states, line_count);
        TestTimes start_time = test_times_now();
        uint64_t lexed_count = long_document_lex(&document, &states);
        double pass_time = milliseconds_since(start_time);
        double pass_time_of_thread = thread_milliseconds_since(start_time);
        CHECK(lexed_count == line_count - 1 && !states.is_truncated && states_run_count(&states) == 0);
        CHECK(long_document_states_are_exact(&document, &states, line_count));
        CHECK(pass_time_of_thread < PASS_TIME_LIMIT_MILLISECONDS);
        printf("%.*s %llu lines without semicolons: pass %8.2f ms, %llu runs\n", (int)language_name(language).size,
               (const char *)language_name(language).data, (unsigned long long)line_count, pass_time,
               (unsigned long long)states_run_count(&states));
        syntax_states_destroy(&states);
    }
}

// A full pass over a million lines of plausible C++ with a block comment every fifty lines, and
// single changes in its middle.
static void test_million_line_document() {
    uint64_t line_count = memory_is_guarded() ? 20000 : 1000000;
    Arena arena = arena_create(line_count * 160 + (1 << 20));
    LongDocument document = {};
    document.kind = LongDocumentKind::Text;
    document.language = Language::Cpp;
    document.line_count = line_count;
    document.changed_line = INVALID_LINE;
    document.line_start_offsets = arena_allocate_array<uint64_t>(&arena, line_count + 1);
    ASSERT(document.line_start_offsets != nullptr);
    StringBuilder text = string_builder_create(line_count * 128, &arena);
    TestSource source = {};
    source.language = Language::Cpp;
    source.random_state = 7;
    for (uint64_t line = 0; line < line_count; line += 1) {
        document.line_start_offsets[line] = text.size;
        if (line % 50 == 10) {
            string_builder_append(&text, string_literal("/* A note that goes on"));
        } else if (line % 50 == 13) {
            string_builder_append(&text, string_literal("   and ends here. */"));
        } else {
            test_source_append_line(&source, &text);
        }
        string_builder_append_byte(&text, '\n');
    }
    document.line_start_offsets[line_count] = text.size;
    CHECK(!text.is_truncated);
    document.text = string_builder_string(&text);

    SyntaxStates states;
    syntax_states_create(&states, line_count);
    TestTimes start_time = test_times_now();
    uint64_t lexed_count = long_document_lex(&document, &states);
    double pass_time = milliseconds_since(start_time);
    double pass_time_of_thread = thread_milliseconds_since(start_time);
    CHECK(lexed_count == line_count - 1 && states.stale_range_count == 0 && !states.is_truncated);
    CHECK(states_run_count(&states) == (line_count + 39) / 50 + (line_count + 36) / 50);
    CHECK(long_document_states_are_exact(&document, &states, line_count));
    CHECK(pass_time_of_thread < PASS_TIME_LIMIT_MILLISECONDS);
    printf("full pass over %llu lines (%.1f MB of C++): %8.2f ms, %.1f MB/s, %llu runs\n", (unsigned long long)line_count,
           (double)document.text.size / 1e6, pass_time, (double)document.text.size / 1e3 / maximum(pass_time, 0.001),
           (unsigned long long)states_run_count(&states));

    // Line 20 of a block of fifty is code, 40 lines in front of the next comment.
    document.changed_line = line_count / 2 / 50 * 50 + 20;
    printf("one change at line %llu:\n", (unsigned long long)document.changed_line);
    long_document_change_line(&document, &states, string_literal("int changed = 1;"),
                              "(states stay; the gap moves to the line)");
    long_document_change_line(&document, &states, string_literal("int changed = 2;"),
                              "(states stay; the gap is at the line)");
    long_document_change_line(&document, &states, string_literal("/* opened"), "(a comment opens and meets the next one)");
    CHECK(long_document_states_are_exact(&document, &states, line_count));
    long_document_change_line(&document, &states, string_literal("auto raw = R\"never(closed"),
                              "(a raw string opens for good)");
    CHECK(states_run_count(&states) < line_count / 50 + 4);
    CHECK(long_document_states_are_exact(&document, &states, line_count));
    long_document_change_line(&document, &states, string_literal("int changed = 3;"), "(and is removed again)");
    CHECK(long_document_states_are_exact(&document, &states, line_count));
    syntax_states_destroy(&states);
    arena_destroy(&arena);
}

// A pass and a batch of changes in line order cost O(runs + steps) in total, not O(runs) per step.
static void test_costs_with_many_runs() {
    constexpr uint64_t LINE_COUNT = 200000;
    constexpr uint64_t CHANGE_COUNT = 2000;
    LongDocument document = {};
    document.kind = LongDocumentKind::Cycle;
    document.language = Language::Cpp;
    document.lines[0] = string_literal("/* open");
    document.lines[1] = string_literal("close */ x");
    document.cycle_size = 2;
    document.line_count = LINE_COUNT;
    SyntaxStates states;
    syntax_states_create(&states, LINE_COUNT);
    TestTimes start_time = test_times_now();
    long_document_lex(&document, &states);
    double pass_time = milliseconds_since(start_time);
    CHECK(states_run_count(&states) == LINE_COUNT - 1 && !states.is_truncated);

    double batch_times[3] = {};
    uint64_t random_state = 11;
    for (uint32_t order = 0; order < 3; order += 1) {
        start_time = test_times_now();
        uint64_t lexed_count = 0;
        for (uint64_t index = 0; index < CHANGE_COUNT; index += 1) {
            uint64_t line = index * (LINE_COUNT / CHANGE_COUNT) + 7;
            if (order == 1) line = (CHANGE_COUNT - 1 - index) * (LINE_COUNT / CHANGE_COUNT) + 7;
            if (order == 2) line = random_next(&random_state) % LINE_COUNT;
            syntax_states_apply_change(&states, line, 0, 0);
            lexed_count += long_document_lex(&document, &states);
        }
        batch_times[order] = milliseconds_since(start_time);
        CHECK(lexed_count == CHANGE_COUNT);
    }
    CHECK(long_document_states_are_exact(&document, &states, LINE_COUNT));
    // Each change in no order moves the gap over a third of the runs on average: thousands of
    // times the work of a change in order.
    CHECK(batch_times[0] < 20 * pass_time + 100 && batch_times[1] < 20 * pass_time + 100);

    constexpr uint64_t LOOKUP_COUNT = 1000000;
    uint64_t state_sum = 0;
    start_time = test_times_now();
    for (uint64_t index = 0; index < LOOKUP_COUNT; index += 1) {
        state_sum += syntax_states_at_line(&states, random_next(&random_state) % LINE_COUNT).mode;
    }
    double lookup_time = milliseconds_since(start_time);
    CHECK(state_sum > LOOKUP_COUNT / 4 && state_sum < LOOKUP_COUNT);
    printf("%llu runs: pass %.2f ms; %llu changes ascending %.2f ms, descending %.2f ms, in no order %.2f ms; "
           "syntax_states_at_line %.1f ns\n",
           (unsigned long long)states_run_count(&states), pass_time, (unsigned long long)CHANGE_COUNT, batch_times[0],
           batch_times[1], batch_times[2], lookup_time * 1e6 / (double)LOOKUP_COUNT);
    syntax_states_destroy(&states);
}

int32_t main() {
    test_random_changes();
    test_lexed_line_count_after_change();
    test_many_stale_ranges();
    test_one_line_document();
    test_remove_all_lines();
    test_lines_that_all_open();
    test_run_limit();
    test_javascript_without_semicolons();
    test_million_line_document();
    test_costs_with_many_runs();
    return test_finish("syntax_states");
}
