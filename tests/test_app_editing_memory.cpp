#include <sys/mman.h>

#include "app_test_helpers.h"

// The memory a copy and a paste at EDITING_CLIPBOARD_SIZE_LIMIT take for the call is given back
// when the call ends: the clipboard arena and the arena of the frame hold none of it afterwards.

// The bytes of the arena's reservation that are backed by physical memory.
static uint64_t arena_resident_size(const Arena *arena) {
    uint64_t page_size = (uint64_t)getpagesize();
    uint64_t resident_size = 0;
    for (uint64_t offset = 0; offset + page_size <= arena->reserved_size; offset += page_size) {
        char is_in_memory = 0;
        if (mincore(arena->memory + offset, page_size, &is_in_memory) == 0 && (is_in_memory & MINCORE_INCORE) != 0) {
            resident_size += page_size;
        }
    }
    return resident_size;
}

static void test_large_clipboard_text() {
    uint64_t size = EDITING_CLIPBOARD_SIZE_LIMIT;
    uint8_t *bytes = memory_reserve(size);
    for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = offset % 64 == 63 ? '\n' : 'a';
    String path = test_path(&files, "large.txt");
    CHECK(test_file_write(path, string_literal("first line\r\n")));
    app_begin(1200, 600, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    CHECK(document_index != INVALID_INDEX && app.documents[document_index].is_loaded);
    const Document *document = &app.documents[document_index].document;

    // The line terminators of the pasted text become those of the document, in the arena of the frame.
    CHECK(platform_write_clipboard_text({bytes, size}) == ClipboardResult::Ok);
    CHECK(run("key Command+V\nwait"));
    CHECK(document->size == 12 + size + size / 64);
    if (!memory_is_guarded()) {
        CHECK(arena_resident_size(&app.editing.clipboard_arena) <= EDITING_CLIPBOARD_KEPT_SIZE);
        CHECK(arena_resident_size(&app.frame_arena) <= EDITING_CLIPBOARD_KEPT_SIZE);
    }

    // A copy of 5 MB: the lines above line 80,000, of 65 bytes each.
    CHECK(run("key Control+G\ntext 80000\nkey Return\nkey Shift+Command+Up\nwait"));
    CHECK(platform_write_clipboard_text(string_literal("small")) == ClipboardResult::Ok);
    CHECK(run("key Command+C\nwait") && message_is(""));
    String text = {};
    uint64_t used_size = files.arena.used_size;
    CHECK(platform_read_clipboard_text(&files.arena, &text) == ClipboardResult::Ok &&
          text.size > 4 * EDITING_CLIPBOARD_KEPT_SIZE);
    arena_rewind(&files.arena, used_size);
    if (!memory_is_guarded()) CHECK(arena_resident_size(&app.editing.clipboard_arena) <= EDITING_CLIPBOARD_KEPT_SIZE);
    app_end();
    memory_release(bytes, size);
}

int main() {
    app_tests_begin();
    platform_test_silence_watches(true);
    test_large_clipboard_text();
    test_files_end(&files);
    return test_finish("app_editing_memory");
}
