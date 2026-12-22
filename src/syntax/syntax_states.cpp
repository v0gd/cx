#include "syntax/syntax.h"

static_assert(sizeof(SyntaxState) == 16);

static bool syntax_state_equals(SyntaxState a, SyntaxState b) {
    return memcmp(&a, &b, sizeof(SyntaxState)) == 0;
}

static uint64_t syntax_states_run_count(const SyntaxStates *states) {
    return states->gap_start + (states->runs.capacity - states->gap_end);
}

// `run_index` counts the runs in line order, as if there were no gap.
static const SyntaxRun *syntax_states_run(const SyntaxStates *states, uint64_t run_index) {
    uint64_t slot = run_index < states->gap_start ? run_index : run_index + (states->gap_end - states->gap_start);
    return &states->runs.items[slot];
}

static uint64_t syntax_states_run_first_line(const SyntaxStates *states, uint64_t run_index) {
    const SyntaxRun *run = syntax_states_run(states, run_index);
    return run_index < states->gap_start ? run->line : states->line_count - run->line;
}

// The state of the last run in front of the gap, which is the all-zero state when there is none.
static SyntaxState syntax_states_front_state(const SyntaxStates *states) {
    return states->gap_start == 0 ? SyntaxState{} : states->runs.items[states->gap_start - 1].state;
}

// Moves the gap so that the runs in front of it are exactly those that begin at or before `line`.
static void syntax_states_seek(SyntaxStates *states, uint64_t line) {
    SyntaxRun *items = states->runs.items;
    while (states->gap_start > 0 && items[states->gap_start - 1].line > line) {
        states->gap_start -= 1;
        states->gap_end -= 1;
        SyntaxRun run = items[states->gap_start];
        run.line = states->line_count - run.line;
        items[states->gap_end] = run;
    }
    while (states->gap_end < states->runs.capacity && states->line_count - items[states->gap_end].line <= line) {
        SyntaxRun run = items[states->gap_end];
        run.line = states->line_count - run.line;
        items[states->gap_start] = run;
        states->gap_start += 1;
        states->gap_end += 1;
    }
}

void syntax_states_create(SyntaxStates *states, uint64_t line_count) {
    *states = {};
    states->runs = array_create<SyntaxRun>(SYNTAX_RUN_LIMIT);
    syntax_states_reset(states, line_count);
}

void syntax_states_destroy(SyntaxStates *states) {
    array_destroy(&states->runs);
    *states = {};
}

void syntax_states_reset(SyntaxStates *states, uint64_t line_count) {
    states->runs.count = 0;
    array_release_unused(&states->runs);
    // Every slot belongs to the gap buffer: runs in front of the gap grow from the first slot, runs
    // behind it from the last.
    states->runs.count = states->runs.capacity;
    states->gap_start = 0;
    states->gap_end = states->runs.capacity;
    states->line_count = maximum<uint64_t>(line_count, 1);
    memset(states->stale_ranges, 0, sizeof(states->stale_ranges));
    states->stale_range_count = 0;
    if (states->line_count > 1) {
        states->stale_ranges[0] = SyntaxStaleRange{0, states->line_count - 1};
        states->stale_range_count = 1;
    }
    states->is_truncated = false;
}

static void syntax_states_remove_stale_range(SyntaxStates *states, uint32_t range_index) {
    for (uint32_t index = range_index; index + 1 < states->stale_range_count; index += 1) {
        states->stale_ranges[index] = states->stale_ranges[index + 1];
    }
    states->stale_range_count -= 1;
    states->stale_ranges[states->stale_range_count] = {};
}

void syntax_states_apply_change(SyntaxStates *states, uint64_t first_line, uint64_t removed_newline_count,
                                uint64_t inserted_newline_count) {
    uint64_t line_count = states->line_count;
    if (line_count == 0) return;
    states->is_truncated = false;
    first_line = minimum(first_line, line_count - 1);
    uint64_t removed_count = minimum(removed_newline_count, line_count - 1 - first_line);
    // INVALID_LINE must stay out of reach of every line number.
    uint64_t inserted_count = minimum(inserted_newline_count, INVALID_LINE - 1 - (line_count - removed_count));
    uint64_t removed_end_line = first_line + removed_count;
    uint64_t new_line_count = line_count - removed_count + inserted_count;

    syntax_states_seek(states, first_line);
    SyntaxRun *items = states->runs.items;
    uint64_t capacity = states->runs.capacity;
    // The runs that begin in a removed line are the first ones behind the gap. Their distances from
    // the end descend, so a binary search finds where they end.
    uint64_t removed_end_distance = line_count - removed_end_line;
    uint64_t low = states->gap_end;
    uint64_t high = capacity;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (items[middle].line >= removed_end_distance) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (low > states->gap_end) {
        // The line behind the change keeps the state that was recorded for it, which the last of
        // the dropped runs supplied unless a run begins at that very line.
        SyntaxState behind_state = items[low - 1].state;
        SyntaxState front_state = syntax_states_front_state(states);
        uint64_t behind_distance = removed_end_distance - 1;
        states->gap_end = low;
        bool has_run_behind = states->gap_end < capacity && items[states->gap_end].line == behind_distance;
        if (has_run_behind) {
            if (syntax_state_equals(items[states->gap_end].state, front_state)) states->gap_end += 1;
        } else if (behind_distance > 0 && !syntax_state_equals(behind_state, front_state)) {
            states->gap_end -= 1;
            items[states->gap_end] = SyntaxRun{behind_distance, behind_state};
        }
    }
    states->line_count = new_line_count;

    SyntaxStaleRange ranges[SYNTAX_STALE_RANGE_LIMIT + 1];
    uint32_t range_count = 0;
    SyntaxStaleRange changed = {first_line, first_line + inserted_count + 1};
    bool is_changed_added = false;
    for (uint32_t index = 0; index < states->stale_range_count; index += 1) {
        SyntaxStaleRange range = states->stale_ranges[index];
        if (range.end_line < first_line) {
            ranges[range_count] = range;
            range_count += 1;
        } else if (range.first_line > removed_end_line + 1) {
            if (!is_changed_added) {
                ranges[range_count] = changed;
                range_count += 1;
                is_changed_added = true;
            }
            ranges[range_count] = SyntaxStaleRange{range.first_line - removed_count + inserted_count,
                                                   range.end_line - removed_count + inserted_count};
            range_count += 1;
        } else {
            // It overlaps or touches the changed lines and becomes one range with them.
            changed.first_line = minimum(changed.first_line, range.first_line);
            if (range.end_line > removed_end_line + 1) {
                changed.end_line = maximum(changed.end_line, range.end_line - removed_count + inserted_count);
            }
        }
    }
    if (!is_changed_added) {
        ranges[range_count] = changed;
        range_count += 1;
    }
    if (range_count > SYNTAX_STALE_RANGE_LIMIT) {
        uint32_t nearest_index = 0;
        uint64_t nearest_distance = UINT64_MAX;
        for (uint32_t index = 0; index + 1 < range_count; index += 1) {
            uint64_t distance = ranges[index + 1].first_line - ranges[index].end_line;
            if (distance < nearest_distance) {
                nearest_distance = distance;
                nearest_index = index;
            }
        }
        ranges[nearest_index].end_line = ranges[nearest_index + 1].end_line;
        for (uint32_t index = nearest_index + 1; index + 1 < range_count; index += 1) ranges[index] = ranges[index + 1];
        range_count -= 1;
    }
    memset(states->stale_ranges, 0, sizeof(states->stale_ranges));
    memcpy(states->stale_ranges, ranges, range_count * sizeof(SyntaxStaleRange));
    states->stale_range_count = range_count;
}

uint64_t syntax_states_next_line(const SyntaxStates *states) {
    if (states->is_truncated || states->stale_range_count == 0) return INVALID_LINE;
    return states->stale_ranges[0].first_line;
}

void syntax_states_set_line_end_state(SyntaxStates *states, SyntaxState line_end_state) {
    if (syntax_states_next_line(states) == INVALID_LINE) return;
    SyntaxStaleRange *range = &states->stale_ranges[0];
    uint64_t line = range->first_line;
    uint64_t next_line = line + 1;
    bool is_next_line_stale = range->end_line > next_line;
    bool makes_next_line_stale = false;

    if (next_line < states->line_count) {
        syntax_states_seek(states, line);
        SyntaxRun *items = states->runs.items;
        uint64_t capacity = states->runs.capacity;
        SyntaxState line_state = syntax_states_front_state(states);
        // A run that begins at the next line, and one at the line behind it, are the first behind the gap.
        uint64_t next_distance = states->line_count - next_line;
        uint64_t replaced_count = 0;
        SyntaxState recorded_state = line_state;
        if (states->gap_end < capacity && items[states->gap_end].line == next_distance) {
            recorded_state = items[states->gap_end].state;
            replaced_count = 1;
        }
        if (!syntax_state_equals(line_end_state, recorded_state)) {
            bool has_following_line = next_distance > 1;
            SyntaxState following_state = recorded_state;
            uint64_t following_slot = states->gap_end + replaced_count;
            if (has_following_line && following_slot < capacity && items[following_slot].line == next_distance - 1) {
                following_state = items[following_slot].state;
                replaced_count += 1;
            }
            // Only the next line takes the new state: the lines behind it keep what is recorded.
            bool needs_run = !syntax_state_equals(line_end_state, line_state);
            bool needs_following_run = has_following_line && !syntax_state_equals(following_state, line_end_state);
            uint64_t added_count = (needs_run ? 1 : 0) + (needs_following_run ? 1 : 0);
            if (added_count > states->gap_end - states->gap_start + replaced_count) {
                states->is_truncated = true;
                return;
            }
            states->gap_end += replaced_count;
            if (needs_following_run) {
                states->gap_end -= 1;
                items[states->gap_end] = SyntaxRun{next_distance - 1, following_state};
            }
            if (needs_run) {
                items[states->gap_start] = SyntaxRun{next_line, line_end_state};
                states->gap_start += 1;
            }
            makes_next_line_stale = !is_next_line_stale;
        }
    }

    range->first_line = next_line;
    if (makes_next_line_stale) {
        range->end_line = next_line + 1;
        if (states->stale_range_count > 1 && states->stale_ranges[1].first_line == range->end_line) {
            range->end_line = states->stale_ranges[1].end_line;
            syntax_states_remove_stale_range(states, 1);
        }
    } else if (range->first_line >= range->end_line) {
        syntax_states_remove_stale_range(states, 0);
    }
}

SyntaxState syntax_states_at_line(const SyntaxStates *states, uint64_t line) {
    const SyntaxRun *items = states->runs.items;
    // The place of work first: a pass asks for the line it just recorded.
    bool is_behind_front = states->gap_start == 0 || items[states->gap_start - 1].line <= line;
    bool is_before_back =
        states->gap_end == states->runs.capacity || states->line_count - items[states->gap_end].line > line;
    if (is_behind_front && is_before_back) return syntax_states_front_state(states);

    uint64_t low = 0;
    uint64_t high = syntax_states_run_count(states);
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (syntax_states_run_first_line(states, middle) <= line) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low == 0 ? SyntaxState{} : syntax_states_run(states, low - 1)->state;
}
