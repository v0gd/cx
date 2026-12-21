#include "view/view_internal.h"

bool view_copy_text(const View *view, const Document *document, const ViewOptions *options, Arena *arena, String *text) {
    String terminator = view_options_line_terminator(options);
    bool has_only_carets = true;
    for (uint64_t index = 0; index < view->selections.count && has_only_carets; index += 1) {
        has_only_carets = view->selections.items[index].anchor_offset == view->selections.items[index].caret_offset;
    }
    // The first pass adds up the size, the second copies.
    uint8_t *bytes = nullptr;
    uint64_t size = 0;
    *text = {};
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        size = 0;
        uint64_t previous_line = INVALID_LINE;
        for (uint64_t index = 0; index < view->selections.count; index += 1) {
            const Selection *selection = &view->selections.items[index];
            uint64_t start_offset = minimum(selection_start_offset(selection), document->size);
            uint64_t end_offset = minimum(selection_end_offset(selection), document->size);
            String appended_terminator = {};
            if (has_only_carets) {
                uint64_t line = document_line_at_offset(document, start_offset);
                if (line == previous_line) continue;
                previous_line = line;
                LineRange line_range = document_line_range(document, line);
                start_offset = line_range.start_offset;
                end_offset = line_range.end_offset;
                if (line_range.end_offset == line_range.content_end_offset) appended_terminator = terminator;
            } else if (start_offset == end_offset) {
                continue;
            } else if (size > 0) {
                if (pass == 1) memcpy(bytes + size, terminator.data, terminator.size);
                size += terminator.size;
            }
            if (pass == 1) {
                document_read(document, start_offset, bytes + size, end_offset - start_offset);
                if (appended_terminator.size > 0) {
                    memcpy(bytes + size + (end_offset - start_offset), appended_terminator.data, appended_terminator.size);
                }
            }
            size += end_offset - start_offset + appended_terminator.size;
        }
        if (pass == 0) {
            bytes = arena_allocate(arena, size, 1);
            if (bytes == nullptr) return false;
        }
    }
    *text = {bytes, size};
    return true;
}

// The converted text is in the caller's arena; the view's own holds an edit and a selection for
// every selection.
static_assert(VIEW_SELECTION_LIMIT * (sizeof(DocumentEdit) + sizeof(Selection)) + VIEW_SCRATCH_SHARED_SIZE <=
              VIEW_SCRATCH_SIZE);

ViewResult view_paste_text(View *view, Document *document, const ViewOptions *options, String text, Arena *scratch) {
    view_follow_document(view, document);
    if (document->is_undo_unfinished || document->is_redo_unfinished) return ViewResult::Refused;
    if (text.size > DOCUMENT_ADDED_SIZE_LIMIT) return ViewResult::Refused;
    // The converted text is at least half as large ("\r\n" to "\n"): a text that cannot fit is
    // refused before a pass over it.
    if (text.size / 2 > scratch->reserved_size - scratch->used_size) return ViewResult::Refused;
    String terminator = view_options_line_terminator(options);
    uint64_t selection_count = view->selections.count;

    // The first pass counts the lines and the converted size, the second converts.
    uint64_t scratch_used_size = scratch->used_size;
    uint8_t *bytes = nullptr;
    uint64_t size = 0;
    uint64_t line_count = 0;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        size = 0;
        line_count = 0;
        uint64_t offset = 0;
        while (offset < text.size) {
            uint64_t content_end_offset = offset;
            while (content_end_offset < text.size && text.data[content_end_offset] != '\n' &&
                   text.data[content_end_offset] != '\r') {
                content_end_offset += 1;
            }
            uint64_t line_end_offset = content_end_offset;
            if (line_end_offset < text.size) {
                bool is_pair = text.data[line_end_offset] == '\r' && line_end_offset + 1 < text.size &&
                               text.data[line_end_offset + 1] == '\n';
                line_end_offset += is_pair ? 2 : 1;
            }
            bool has_terminator = line_end_offset > content_end_offset;
            if (pass == 1) {
                memcpy(bytes + size, text.data + offset, content_end_offset - offset);
                if (has_terminator) memcpy(bytes + size + (content_end_offset - offset), terminator.data, terminator.size);
            }
            size += content_end_offset - offset + (has_terminator ? terminator.size : 0);
            line_count += 1;
            offset = line_end_offset;
        }
        if (pass == 0 && size > 0) {
            bytes = arena_allocate(scratch, size, 1);
            if (bytes == nullptr) return ViewResult::Refused;
        }
    }

    bool is_line_per_selection = selection_count > 1 && line_count == selection_count;
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&view->scratch, selection_count);
    Selection *selections_after = arena_allocate_array<Selection>(&view->scratch, selection_count);
    ASSERT(edits != nullptr && selections_after != nullptr);
    uint64_t edit_count = 0;
    uint64_t inserted_size = 0;
    uint64_t removed_size = 0;
    uint64_t line_start_offset = 0;
    for (uint64_t index = 0; index < selection_count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        uint64_t start_offset = selection_start_offset(selection);
        uint64_t end_offset = selection_end_offset(selection);
        String inserted = {bytes, size};
        if (is_line_per_selection) {
            const uint8_t *newline = (const uint8_t *)memchr(bytes + line_start_offset, '\n', size - line_start_offset);
            uint64_t line_end_offset = newline != nullptr ? (uint64_t)(newline - bytes) : size;
            inserted = {bytes + line_start_offset,
                        line_end_offset - (newline != nullptr ? terminator.size - 1 : 0) - line_start_offset};
            line_start_offset = newline != nullptr ? line_end_offset + 1 : size;
        }
        if (end_offset > start_offset || inserted.size > 0) {
            edits[edit_count] = {start_offset, end_offset - start_offset, inserted};
            edit_count += 1;
        }
        inserted_size += inserted.size;
        selections_after[index].caret_offset = start_offset + inserted_size - removed_size;
        selections_after[index].anchor_offset = selections_after[index].caret_offset;
        removed_size += end_offset - start_offset;
    }
    ViewEditKind run_kind = view->last_edit_kind;
    view->last_edit_kind = ViewEditKind::None;
    ViewResult result = ViewResult::NothingToDo;
    if (edit_count > 0) {
        result = view_apply_edits(view, document, edits, edit_count, ViewEditKind::Other, selections_after, selection_count,
                                  view->main_selection_index, true);
    }
    if (result == ViewResult::Refused) view->last_edit_kind = run_kind;
    if (result != ViewResult::Refused) view_drop_preferred_cells(view);
    arena_rewind(&view->scratch, 0);
    arena_rewind(scratch, scratch_used_size);
    return result;
}
