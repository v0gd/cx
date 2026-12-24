#include <cstdio>
#include <cstring>

#include "app/session.h"
#include "test.h"

// The format of the session file: a random session is written and read back and must be the same,
// member by member; a damaged text must never give anything that was not written.

static Arena arena;
static uint64_t random_state = 0x5E5510;

static uint64_t random_below(uint64_t limit) {
    return random_next(&random_state) % limit;
}

// Any bytes but a zero byte: paths with spaces at their ends, '%', newlines and invalid UTF-8.
static String random_text(uint64_t size, bool is_path) {
    uint8_t *bytes = arena_allocate(&arena, size + 1, 1);
    CHECK(bytes != nullptr);
    for (uint64_t index = 0; index < size; index += 1) {
        uint64_t choice = random_below(8);
        uint8_t byte = (uint8_t)('a' + random_below(26));
        if (choice == 0) byte = (uint8_t)random_below(256);
        if (choice == 1) byte = (uint8_t)" %=#\n\r\t/"[random_below(8)];
        if (byte == 0 && is_path) byte = '0';
        bytes[index] = byte;
    }
    if (is_path && size > 0) bytes[0] = '/';
    return {bytes, size};
}

static float random_float(float limit) {
    return (float)random_below(1u << 24) / (float)(1u << 24) * limit;
}

static SessionPositions random_positions() {
    SessionPositions positions = {};
    if (random_below(5) == 0) return positions;
    positions.top_line = random_below(4) == 0 ? random_next(&random_state) : random_below(100000);
    positions.top_line_offset = random_below(3) == 0 ? random_below(1ull << 40) : 0;
    positions.top_row_fraction = random_float(0.999f);
    positions.first_cell = random_below(2) == 0 ? 0.0f : random_float(5000.0f);
    positions.selection_count = 1 + (uint32_t)random_below(SESSION_SELECTION_LIMIT);
    positions.main_selection_index = (uint32_t)random_below(positions.selection_count);
    for (uint32_t index = 0; index < positions.selection_count; index += 1) {
        SessionSelection *selection = &positions.selections[index];
        selection->anchor_line = random_below(1000000);
        selection->anchor_line_offset = random_below(200);
        selection->caret_line = random_below(4) == 0 ? UINT64_MAX : selection->anchor_line + random_below(3);
        selection->caret_line_offset = random_below(200);
    }
    return positions;
}

static SessionContent random_content(uint32_t project_limit, uint32_t tab_limit, uint64_t path_size_limit) {
    SessionContent content = {};
    content.chosen_font_size = random_below(2) == 0 ? 0.0f : 6.0f + (float)random_below(180) / 2.0f;
    content.has_soft_wrap = random_below(2) == 0;
    content.should_wrap_lines = content.has_soft_wrap && random_below(2) == 0;
    content.has_side_panel = true;
    content.is_side_panel_visible = random_below(2) == 0;
    content.side_panel_cell_count = (uint32_t)random_below(SESSION_SIDE_PANEL_CELL_LIMIT + 1);
    content.project_count = (uint32_t)random_below(project_limit + 1);
    content.projects = arena_allocate_array<SessionProject>(&arena, SESSION_PROJECT_LIMIT);
    content.tabs = arena_allocate_array<SessionTab>(&arena, SESSION_TAB_LIMIT);
    CHECK(content.tabs != nullptr);
    uint32_t active_project = (uint32_t)random_below(content.project_count + 1);
    for (uint32_t project_index = 0; project_index < content.project_count; project_index += 1) {
        SessionProject *project = &content.projects[project_index];
        project->path = random_text(1 + random_below(path_size_limit), true);
        project->is_active = project_index == active_project;
        if (random_below(2) == 0) project->project_git_text = random_text(random_below(64), false);
        if (random_below(2) == 0) project->side_panel_text = random_text(random_below(2000), false);
        project->first_tab = content.tab_count;
        project->tab_count = (uint32_t)random_below(minimum(tab_limit, SESSION_TAB_LIMIT - content.tab_count) + 1);
        uint32_t active_tab = (uint32_t)random_below(project->tab_count + 1);
        for (uint32_t index = 0; index < project->tab_count; index += 1) {
            SessionTab *tab = &content.tabs[content.tab_count];
            content.tab_count += 1;
            tab->path = random_text(1 + random_below(path_size_limit), true);
            tab->is_active = index == active_tab;
            tab->is_preview = random_below(4) == 0;
            tab->use_sequence = random_below(1000);
            tab->positions = random_positions();
        }
    }
    return content;
}

static bool positions_equal(const SessionPositions *a, const SessionPositions *b) {
    if (a->selection_count != b->selection_count || a->main_selection_index != b->main_selection_index) return false;
    if (a->top_line != b->top_line || a->top_line_offset != b->top_line_offset) return false;
    if (a->top_row_fraction != b->top_row_fraction || a->first_cell != b->first_cell) return false;
    return memcmp(a->selections, b->selections, sizeof(SessionSelection) * a->selection_count) == 0;
}

static bool tabs_equal(const SessionTab *a, const SessionTab *b) {
    return string_equals(a->path, b->path) && a->is_active == b->is_active && a->is_preview == b->is_preview &&
           a->use_sequence == b->use_sequence && positions_equal(&a->positions, &b->positions);
}

static bool projects_equal(const SessionProject *a, const SessionProject *b) {
    return string_equals(a->path, b->path) && a->is_active == b->is_active &&
           string_equals(a->project_git_text, b->project_git_text) && string_equals(a->side_panel_text, b->side_panel_text);
}

static bool headers_equal(const SessionContent *a, const SessionContent *b) {
    return a->chosen_font_size == b->chosen_font_size && a->has_soft_wrap == b->has_soft_wrap &&
           a->should_wrap_lines == b->should_wrap_lines && a->has_side_panel == b->has_side_panel &&
           a->is_side_panel_visible == b->is_side_panel_visible && a->side_panel_cell_count == b->side_panel_cell_count;
}

static bool contents_equal(const SessionContent *a, const SessionContent *b) {
    if (!headers_equal(a, b) || a->project_count != b->project_count || a->tab_count != b->tab_count) return false;
    for (uint32_t index = 0; index < a->project_count; index += 1) {
        if (!projects_equal(&a->projects[index], &b->projects[index])) return false;
        if (a->projects[index].first_tab != b->projects[index].first_tab) return false;
        if (a->projects[index].tab_count != b->projects[index].tab_count) return false;
    }
    for (uint32_t index = 0; index < a->tab_count; index += 1) {
        if (!tabs_equal(&a->tabs[index], &b->tabs[index])) return false;
    }
    return true;
}

// True when everything in `part` was in `whole`: its header is the one of `whole` or none, its
// projects are projects of `whole` in their order, and so are the tabs of each.
static bool content_is_part_of(const SessionContent *part, const SessionContent *whole) {
    SessionContent no_header = {};
    if (!headers_equal(part, whole) && !headers_equal(part, &no_header)) return false;
    uint32_t whole_project = 0;
    for (uint32_t index = 0; index < part->project_count; index += 1) {
        const SessionProject *project = &part->projects[index];
        while (whole_project < whole->project_count && !projects_equal(project, &whole->projects[whole_project])) {
            whole_project += 1;
        }
        if (whole_project == whole->project_count) return false;
        const SessionProject *whole_one = &whole->projects[whole_project];
        whole_project += 1;
        uint32_t whole_tab = 0;
        for (uint32_t tab = 0; tab < project->tab_count; tab += 1) {
            const SessionTab *part_tab = &part->tabs[project->first_tab + tab];
            while (whole_tab < whole_one->tab_count &&
                   !tabs_equal(part_tab, &whole->tabs[whole_one->first_tab + whole_tab])) {
                whole_tab += 1;
            }
            if (whole_tab == whole_one->tab_count) return false;
            whole_tab += 1;
        }
    }
    return true;
}

// True when every project of `part` is a project of `whole` and every tab of it a tab of that
// project, in whatever order and however often.
static bool content_is_made_of(const SessionContent *part, const SessionContent *whole) {
    SessionContent no_header = {};
    if (!headers_equal(part, whole) && !headers_equal(part, &no_header)) return false;
    for (uint32_t index = 0; index < part->project_count; index += 1) {
        const SessionProject *project = &part->projects[index];
        const SessionProject *whole_one = nullptr;
        for (uint32_t other = 0; other < whole->project_count && whole_one == nullptr; other += 1) {
            if (projects_equal(project, &whole->projects[other])) whole_one = &whole->projects[other];
        }
        if (whole_one == nullptr) return false;
        for (uint32_t tab = 0; tab < project->tab_count; tab += 1) {
            bool is_found = false;
            for (uint32_t other = 0; other < whole_one->tab_count && !is_found; other += 1) {
                is_found = tabs_equal(&part->tabs[project->first_tab + tab], &whole->tabs[whole_one->first_tab + other]);
            }
            if (!is_found) return false;
        }
    }
    return true;
}

static void test_round_trips() {
    for (uint32_t round = 0; round < 300; round += 1) {
        arena_rewind(&arena, 0);
        SessionContent content = random_content(round % 3 == 0 ? SESSION_PROJECT_LIMIT : 3, round % 7 == 0 ? 200 : 6, 80);
        String text = {};
        uint32_t left_out_tab_count = 0;
        CHECK(session_content_format(&content, UINT64_MAX, &arena, &text, &left_out_tab_count));
        CHECK(left_out_tab_count == 0);
        SessionContent parsed = {};
        uint32_t left_out_block_count = 0;
        CHECK(session_content_parse(text, &arena, &parsed, &left_out_block_count) == SessionParseResult::Ok);
        CHECK(left_out_block_count == 0);
        CHECK(contents_equal(&content, &parsed));

        // The same text again from what was read: the format has one spelling.
        String second_text = {};
        CHECK(session_content_format(&parsed, UINT64_MAX, &arena, &second_text, &left_out_tab_count));
        CHECK(string_equals(text, second_text));
    }
}

static void check_damaged(String text, const SessionContent *content, bool is_order_kept) {
    uint64_t used_size = arena.used_size;
    SessionContent parsed = {};
    uint32_t left_out_block_count = 0;
    SessionParseResult result = session_content_parse(text, &arena, &parsed, &left_out_block_count);
    if (result != SessionParseResult::Ok) {
        CHECK(parsed.project_count == 0 && parsed.tab_count == 0 && parsed.chosen_font_size == 0.0f);
    }
    CHECK(is_order_kept ? content_is_part_of(&parsed, content) : content_is_made_of(&parsed, content));
    arena_rewind(&arena, used_size);
}

static void test_damaged_texts() {
    for (uint32_t round = 0; round < 6; round += 1) {
        arena_rewind(&arena, 0);
        SessionContent content = random_content(3, 3, 24);
        String text = {};
        uint32_t left_out_tab_count = 0;
        CHECK(session_content_format(&content, UINT64_MAX, &arena, &text, &left_out_tab_count));
        uint8_t *damaged = arena_allocate(&arena, text.size + 1, 1);
        CHECK(damaged != nullptr);

        for (uint64_t size = 0; size < text.size; size += 1) check_damaged({text.data, size}, &content, true);
        const uint8_t replacements[] = {'\n', ' ', '=', '%', '0', 'f', 0, 0xFF};
        for (uint64_t offset = 0; offset < text.size; offset += 1) {
            memcpy(damaged, text.data, text.size);
            for (uint32_t index = 0; index < sizeof(replacements); index += 1) {
                if (text.data[offset] == replacements[index]) continue;
                damaged[offset] = replacements[index];
                check_damaged({damaged, text.size}, &content, true);
            }
            damaged[offset] = (uint8_t)(text.data[offset] ^ (1u << random_below(8)));
            check_damaged({damaged, text.size}, &content, true);
            // A byte removed and a byte doubled.
            memcpy(damaged + offset, text.data + offset + 1, text.size - offset - 1);
            check_damaged({damaged, text.size - 1}, &content, true);
            memcpy(damaged + offset + 1, text.data + offset, text.size - offset);
            check_damaged({damaged, text.size + 1}, &content, true);
        }
        // Two blocks exchanged, a block doubled: lines that are valid, in a place they were not written.
        for (uint32_t swap = 0; swap < 200; swap += 1) {
            uint64_t first_offset = random_below(text.size);
            uint64_t second_offset = random_below(text.size);
            uint64_t size = random_below(minimum<uint64_t>(text.size - maximum(first_offset, second_offset), 300) + 1);
            memcpy(damaged, text.data, text.size);
            memmove(damaged + first_offset, text.data + second_offset, size);
            check_damaged({damaged, text.size}, &content, false);
        }
    }
}

static void test_random_texts() {
    SessionContent nothing = {};
    for (uint32_t round = 0; round < 2000; round += 1) {
        arena_rewind(&arena, 0);
        uint64_t size = random_below(600);
        uint8_t *bytes = arena_allocate(&arena, size + 1, 1);
        CHECK(bytes != nullptr);
        const char *words[] = {"version", "project", "tab", "check", "selection", "scroll", " = ", "1", "\n", "%", "true"};
        uint64_t offset = 0;
        while (offset < size) {
            if (round % 2 == 0) {
                bytes[offset] = (uint8_t)random_below(256);
                offset += 1;
                continue;
            }
            const char *word = words[random_below(sizeof(words) / sizeof(words[0]))];
            uint64_t word_size = minimum<uint64_t>(strlen(word), size - offset);
            memcpy(bytes + offset, word, word_size);
            offset += word_size;
        }
        if (round % 4 == 1) memcpy(bytes, "version = 1\n", minimum<uint64_t>(size, 12));
        check_damaged({bytes, size}, &nothing, true);
    }
    SessionContent parsed = {};
    uint32_t left_out_block_count = 0;
    CHECK(session_content_parse({}, &arena, &parsed, &left_out_block_count) == SessionParseResult::Damaged);
    CHECK(session_content_parse(string_literal("project = /a\n"), &arena, &parsed, &left_out_block_count) ==
          SessionParseResult::Damaged);
    CHECK(session_content_parse(string_literal("version = 2\ncheck = 0\n"), &arena, &parsed, &left_out_block_count) ==
          SessionParseResult::OtherVersion);
    CHECK(session_content_parse(string_literal("version = one\n"), &arena, &parsed, &left_out_block_count) ==
          SessionParseResult::Damaged);
    Arena small_arena = arena_create(4096);
    CHECK(session_content_parse(string_literal("version = 1\n"), &small_arena, &parsed, &left_out_block_count) ==
          SessionParseResult::ArenaFull);
    CHECK(small_arena.used_size == 0);
    arena_destroy(&small_arena);
}

// The text of a small session, byte for byte: what the header of the part promises.
static void test_format() {
    arena_rewind(&arena, 0);
    SessionProject project = {};
    project.path = string_literal("/p %\n");
    project.is_active = true;
    project.side_panel_text = string_literal(" files ");
    project.tab_count = 1;
    SessionTab tab = {};
    tab.path = string_literal("/p %\n/a\xFF.txt ");
    tab.use_sequence = 7;
    tab.positions.top_line = 120;
    tab.positions.top_row_fraction = 0.5f;
    tab.positions.selection_count = 2;
    tab.positions.main_selection_index = 1;
    tab.positions.selections[0] = {1, 2, 3, 4};
    tab.positions.selections[1] = {5, 0, 5, 0};
    SessionContent content = {};
    content.chosen_font_size = 15.0f;
    content.has_side_panel = true;
    content.side_panel_cell_count = 30;
    content.projects = &project;
    content.project_count = 1;
    content.tabs = &tab;
    content.tab_count = 1;
    String text = {};
    uint32_t left_out_tab_count = 0;
    CHECK(session_content_format(&content, UINT64_MAX, &arena, &text, &left_out_tab_count));
    const char *expected = "version = 1\n"
                           "font_size = 41700000\n"
                           "side_panel_visible = false\n"
                           "side_panel_cells = 30\n"
                           "check = 68C8B073DC09B0F6\n"
                           "project = /p %25%0A\n"
                           "active = true\n"
                           "side_panel = %20files%20\n"
                           "check = 83F2652AA862FCE9\n"
                           "tab = /p %25%0A/a\xFF.txt%20\n"
                           "used = 7\n"
                           "scroll = 120 0 3F000000 0\n"
                           "selection = 1 2 3 4\n"
                           "selection = 5 0 5 0\n"
                           "main_selection = 1\n"
                           "check = 9F4F3EBB4A91BEFB\n"
                           "end = 1 1\n"
                           "check = C42D3A7628ABF2BF\n";
    if (!string_equals(text, string_from_c_string(expected))) {
        fprintf(stderr, "the text is:\n%.*s", (int)text.size, (const char *)text.data);
    }
    CHECK(string_equals(text, string_from_c_string(expected)));
}

static void test_size_limit() {
    arena_rewind(&arena, 0);
    random_state = 77;
    SessionContent content = random_content(4, 100, 300);
    while (content.tab_count < 50) content = random_content(4, 100, 300);
    for (uint32_t index = 0; index < content.tab_count; index += 1) content.tabs[index].use_sequence = index * 7919 % 1009;
    String whole_text = {};
    uint32_t left_out_tab_count = 0;
    CHECK(session_content_format(&content, UINT64_MAX, &arena, &whole_text, &left_out_tab_count));
    uint64_t limits[] = {whole_text.size, whole_text.size - 1, whole_text.size / 2, whole_text.size / 10};
    for (uint32_t round = 0; round < 4; round += 1) {
        String text = {};
        CHECK(session_content_format(&content, limits[round], &arena, &text, &left_out_tab_count));
        CHECK(text.size <= limits[round]);
        CHECK((left_out_tab_count == 0) == (round == 0));
        SessionContent parsed = {};
        uint32_t left_out_block_count = 0;
        CHECK(session_content_parse(text, &arena, &parsed, &left_out_block_count) == SessionParseResult::Ok);
        CHECK(left_out_block_count == 0 && parsed.project_count == content.project_count);
        CHECK(parsed.tab_count == content.tab_count - left_out_tab_count);
        CHECK(content_is_part_of(&parsed, &content));
        // What is kept was shown more recently than everything that is left out.
        uint64_t kept_minimum = UINT64_MAX;
        for (uint32_t index = 0; index < parsed.tab_count; index += 1) {
            kept_minimum = minimum(kept_minimum, parsed.tabs[index].use_sequence);
        }
        uint32_t older_count = 0;
        for (uint32_t index = 0; index < content.tab_count; index += 1) {
            older_count += content.tabs[index].use_sequence < kept_minimum ? 1 : 0;
        }
        CHECK(older_count <= left_out_tab_count);
    }
    String text = {};
    uint64_t used_size = arena.used_size;
    CHECK(!session_content_format(&content, 10, &arena, &text, &left_out_tab_count));
    CHECK(arena.used_size == used_size && text.size == 0);
    Arena small_arena = arena_create(4096);
    CHECK(!session_content_format(&content, UINT64_MAX, &small_arena, &text, &left_out_tab_count));
    CHECK(small_arena.used_size == 0);
    arena_destroy(&small_arena);
}

int main() {
    arena = arena_create(256ull << 20);
    test_round_trips();
    test_format();
    test_damaged_texts();
    test_random_texts();
    test_size_limit();
    arena_destroy(&arena);
    return test_finish("app_session");
}
