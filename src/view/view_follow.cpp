#include "view/view_internal.h"

// The selection ends as one ascending list of offsets that a change moves in O(log count): the list
// is kept as its differences in a Fenwick tree. A change adds to all offsets behind it, which is
// one difference, and sets the offsets inside the bytes it removed to one value, which makes their
// differences zero. Offsets that are equal once stay equal under every later change, so each
// difference is set to zero at most once, and `next_candidates` skips the ones that were.
struct OffsetList {
    uint64_t count;
    uint64_t *differences;
    uint64_t *sums;               // the Fenwick tree, 1-based
    uint32_t *next_candidates;    // union-find: the first index at or behind an index whose difference was not zeroed
};

static void offset_list_add(OffsetList *list, uint64_t index, uint64_t amount) {
    list->differences[index] += amount;
    for (uint64_t node = index + 1; node <= list->count; node += node & (~node + 1)) list->sums[node] += amount;
}

static uint64_t offset_list_offset(const OffsetList *list, uint64_t index) {
    uint64_t offset = 0;
    for (uint64_t node = index + 1; node > 0; node -= node & (~node + 1)) offset += list->sums[node];
    return offset;
}

// The number of offsets that are at most `limit`, which is the index of the first one above it.
static uint64_t offset_list_count_at_most(const OffsetList *list, uint64_t limit) {
    uint64_t step = 1;
    while (step * 2 <= list->count) step *= 2;
    uint64_t index = 0;
    for (; step > 0; step /= 2) {
        if (index + step <= list->count && list->sums[index + step] <= limit) {
            index += step;
            limit -= list->sums[index];
        }
    }
    return index;
}

static uint64_t offset_list_next_candidate(OffsetList *list, uint64_t index) {
    uint64_t root = index;
    while (list->next_candidates[root] != root) root = list->next_candidates[root];
    while (list->next_candidates[index] != root) {
        uint64_t next = list->next_candidates[index];
        list->next_candidates[index] = (uint32_t)root;
        index = next;
    }
    return root;
}

static void offset_list_apply_change(OffsetList *list, const DocumentChange *change) {
    uint64_t first_inside = offset_list_count_at_most(list, change->offset);
    uint64_t removed_end_offset = change->offset + change->removed_size;
    uint64_t first_behind = maximum(first_inside, offset_list_count_at_most(list, removed_end_offset - 1));
    if (change->removed_size == 0) first_behind = first_inside;
    uint64_t size_change = change->inserted_size - change->removed_size;
    if (first_behind < list->count) {
        // The offset in front of the first one behind the change is at change->offset now when it
        // was inside, and where it was otherwise.
        uint64_t offset_before = first_behind > 0 ? offset_list_offset(list, first_behind - 1) : 0;
        uint64_t moved_offset_before = first_behind > first_inside ? change->offset : offset_before;
        offset_list_add(list, first_behind, size_change + (offset_before - moved_offset_before));
    }
    if (first_behind > first_inside) {
        offset_list_add(list, first_inside, change->offset - offset_list_offset(list, first_inside));
        for (uint64_t index = offset_list_next_candidate(list, first_inside + 1); index < first_behind;
             index = offset_list_next_candidate(list, index + 1)) {
            offset_list_add(list, index, 0 - list->differences[index]);
            list->next_candidates[index] = (uint32_t)(index + 1);
        }
    }
}

uint64_t view_offset_after_change(const DocumentChange *change, uint64_t offset) {
    if (offset <= change->offset) return offset;
    if (offset < change->offset + change->removed_size) return change->offset;
    return offset + change->inserted_size - change->removed_size;
}

// The three arrays of the offset list.
static_assert((2 * VIEW_SELECTION_LIMIT + 1) * (2 * sizeof(uint64_t) + sizeof(uint32_t)) + VIEW_SCRATCH_SHARED_SIZE <=
              VIEW_SCRATCH_SIZE);

static void view_move_selections_with_changes(View *view, const DocumentChange *changes, uint64_t change_count) {
    uint64_t selection_count = view->selections.count;
    OffsetList list = {};
    list.count = selection_count * 2;
    list.differences = arena_allocate_array<uint64_t>(&view->scratch, list.count);
    list.sums = arena_allocate_array<uint64_t>(&view->scratch, list.count + 1);
    list.next_candidates = arena_allocate_array<uint32_t>(&view->scratch, list.count + 1);
    ASSERT(list.differences != nullptr && list.sums != nullptr && list.next_candidates != nullptr);
    uint64_t previous_offset = 0;
    for (uint64_t index = 0; index < selection_count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        list.differences[2 * index] = selection_start_offset(selection) - previous_offset;
        list.differences[2 * index + 1] = selection_end_offset(selection) - selection_start_offset(selection);
        previous_offset = selection_end_offset(selection);
    }
    for (uint64_t index = 0; index <= list.count; index += 1) list.next_candidates[index] = (uint32_t)index;
    for (uint64_t index = 0; index < list.count; index += 1) {
        list.sums[index + 1] += list.differences[index];
        uint64_t parent = index + 1 + ((index + 1) & (~(index + 1) + 1));
        if (parent <= list.count) list.sums[parent] += list.sums[index + 1];
    }
    for (uint64_t index = 0; index < change_count; index += 1) offset_list_apply_change(&list, &changes[index]);
    uint64_t offset = 0;
    for (uint64_t index = 0; index < selection_count; index += 1) {
        Selection *selection = &view->selections.items[index];
        uint64_t start_offset = offset + list.differences[2 * index];
        uint64_t end_offset = start_offset + list.differences[2 * index + 1];
        offset = end_offset;
        bool is_caret_at_end = selection->caret_offset >= selection->anchor_offset;
        selection->anchor_offset = is_caret_at_end ? start_offset : end_offset;
        selection->caret_offset = is_caret_at_end ? end_offset : start_offset;
    }
    arena_rewind(&view->scratch, 0);
}

void view_move_scroll_and_pointer(View *view, const Document *document, uint64_t after_change_sequence) {
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    if (document_changes_since(document, after_change_sequence, &changes, &change_count)) {
        for (uint64_t index = 0; index < change_count; index += 1) {
            view->scroll.top_offset = view_offset_after_change(&changes[index], view->scroll.top_offset);
            view->pointer_anchor_start_offset = view_offset_after_change(&changes[index], view->pointer_anchor_start_offset);
            view->pointer_anchor_end_offset = view_offset_after_change(&changes[index], view->pointer_anchor_end_offset);
        }
    }
    view->scroll.top_offset = minimum(view->scroll.top_offset, document->size);
    view->pointer_anchor_start_offset = view_boundary_at_or_before(document, view->pointer_anchor_start_offset);
    view->pointer_anchor_end_offset =
        maximum(view->pointer_anchor_start_offset, view_boundary_at_or_before(document, view->pointer_anchor_end_offset));
}

void view_follow_document(View *view, const Document *document) {
    if (view->followed_change_sequence == document->change_sequence) return;
    view->last_edit_kind = ViewEditKind::None;
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    if (document_changes_since(document, view->followed_change_sequence, &changes, &change_count)) {
        view_move_selections_with_changes(view, changes, change_count);
    }
    view_move_scroll_and_pointer(view, document, view->followed_change_sequence);
    view_snap_selections(view, document, false);
    view->followed_change_sequence = document->change_sequence;
}
