#include "diff/diff.h"

// The base line facing `document_line`, an equal line behind the first `hunk_count_before` hunks and
// not behind the hunk after them.
static uint64_t diff_hunks_base_line(const Array<DiffHunk> *hunks, uint64_t hunk_count_before, uint64_t document_line) {
    if (hunk_count_before == 0) return document_line;
    const DiffHunk *hunk = &hunks->items[hunk_count_before - 1];
    return hunk->base_first_line + hunk->base_line_count +
           (document_line - (hunk->document_first_line + hunk->document_line_count));
}

bool diff_hunks_apply_change(Array<DiffHunk> *hunks, uint64_t first_line, uint64_t removed_newline_count,
                             uint64_t inserted_newline_count) {
    uint64_t removed_end_line;
    uint64_t inserted_end_line;
    if (__builtin_add_overflow(first_line, removed_newline_count, &removed_end_line) ||
        __builtin_add_overflow(removed_end_line, 1, &removed_end_line) ||
        __builtin_add_overflow(first_line, inserted_newline_count, &inserted_end_line) ||
        __builtin_add_overflow(inserted_end_line, 1, &inserted_end_line)) {
        return false;
    }
    // The last hunk ends at the highest line number there is to move.
    uint64_t moved_end_line = removed_end_line;
    if (hunks->count > 0) {
        const DiffHunk *last = &hunks->items[hunks->count - 1];
        moved_end_line = maximum(moved_end_line, last->document_first_line + last->document_line_count);
    }
    if (__builtin_add_overflow(moved_end_line - removed_end_line, inserted_end_line, &moved_end_line)) return false;

    // A hunk is touched when no equal line separates it from the replaced lines.
    uint64_t first_touched = 0;
    uint64_t search_end = hunks->count;
    while (first_touched < search_end) {
        uint64_t middle = first_touched + (search_end - first_touched) / 2;
        const DiffHunk *hunk = &hunks->items[middle];
        if (hunk->document_first_line + hunk->document_line_count < first_line) {
            first_touched = middle + 1;
        } else {
            search_end = middle;
        }
    }
    uint64_t touched_end = first_touched;
    search_end = hunks->count;
    while (touched_end < search_end) {
        uint64_t middle = touched_end + (search_end - touched_end) / 2;
        if (hunks->items[middle].document_first_line <= removed_end_line) {
            touched_end = middle + 1;
        } else {
            search_end = middle;
        }
    }
    uint64_t touched_count = touched_end - first_touched;

    uint64_t document_start_line = first_line;
    uint64_t document_end_line = removed_end_line;
    uint64_t base_start_line;
    uint64_t base_end_line;
    if (touched_count > 0 && hunks->items[first_touched].document_first_line < first_line) {
        document_start_line = hunks->items[first_touched].document_first_line;
        base_start_line = hunks->items[first_touched].base_first_line;
    } else {
        base_start_line = diff_hunks_base_line(hunks, first_touched, first_line);
    }
    const DiffHunk *last_touched = touched_count > 0 ? &hunks->items[touched_end - 1] : nullptr;
    if (last_touched != nullptr &&
        last_touched->document_first_line + last_touched->document_line_count > removed_end_line) {
        document_end_line = last_touched->document_first_line + last_touched->document_line_count;
        base_end_line = last_touched->base_first_line + last_touched->base_line_count;
    } else {
        base_end_line = diff_hunks_base_line(hunks, touched_end, removed_end_line);
    }

    DiffHunk *merged;
    if (touched_count == 0) {
        merged = array_insert(hunks, first_touched);
        if (merged == nullptr) return false;
    } else {
        merged = &hunks->items[first_touched];
        if (touched_count > 1) array_remove(hunks, first_touched + 1, touched_count - 1);
    }
    merged->base_first_line = base_start_line;
    merged->base_line_count = base_end_line - base_start_line;
    merged->document_first_line = document_start_line;
    merged->document_line_count = (document_end_line - removed_end_line) + (inserted_end_line - document_start_line);

    if (inserted_newline_count != removed_newline_count) {
        // Unsigned wrap-around makes one addition serve both directions.
        uint64_t line_shift = inserted_newline_count - removed_newline_count;
        for (uint64_t index = first_touched + 1; index < hunks->count; index++) {
            hunks->items[index].document_first_line += line_shift;
        }
    }
    return true;
}
