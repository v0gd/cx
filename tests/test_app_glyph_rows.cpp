#include <sys/stat.h>

#include "test_app_side_panel_fixture.h"

// A glyph stays in the row of its cluster, whatever the cluster stacks on its base: a frame with
// clusters of many combining marks, in the files tree and in the editor area, differs from the
// frame of the same text without the marks in the pixels of the rows that hold the marks and
// nowhere else, and the rows above and below are those of the frame without them.

constexpr uint32_t STACK_MARK_COUNT = 20;   // 2 bytes each: a cluster of CLUSTER_SIZE_LIMIT with its base

static void append_stack(StringBuilder *text, const char *base, const char *marks, bool has_marks) {
    string_builder_append(text, string_from_c_string(base));
    uint32_t mark_size = (uint32_t)strlen(marks);
    uint32_t count = has_marks ? STACK_MARK_COUNT * 2 / mark_size : 0;
    for (uint32_t index = 0; index < count; index += 1) string_builder_append(text, string_from_c_string(marks));
}

// A row of bases, each with marks above, below, or both; with a Thai and a Devanagari base, whose
// marks come from a fallback font.
static void append_stacks(StringBuilder *text, bool has_marks) {
    append_stack(text, "a", "\xCC\x81", has_marks);
    append_stack(text, "b", "\xCC\x96", has_marks);
    append_stack(text, "c", "\xCC\x81\xCC\x96", has_marks);
    append_stack(text, "g", "\xCC\x8A\xCC\xA5", has_marks);
}

static void make_project(const char *name, bool has_marks) {
    String parent = test_path(&files, name);
    CHECK(mkdir(test_c_string(parent), 0755) == 0);
    project_directory = join(parent, "project");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    make_file("0||||||||||||||||.txt", "x\n");
    make_file("z||||||||||||||||.txt", "x\n");
    StringBuilder file_name = string_builder_create(512, &files.arena);
    append_stacks(&file_name, has_marks);
    string_builder_append(&file_name, string_literal(".txt"));
    string_builder_append_byte(&file_name, 0);
    make_file((const char *)file_name.data, "x\n");

    StringBuilder text = string_builder_create(4096, &files.arena);
    const char *const neighbors[2] = {"||||||||||||||||||||||||\n", "MMMMMMMMMMMMMMMMMMMMMMMM\n"};
    for (uint32_t block = 0; block < 2; block += 1) {
        string_builder_append(&text, string_from_c_string(neighbors[block]));
        string_builder_append(&text, string_literal("MM "));
        append_stacks(&text, has_marks);
        if (has_marks) {
            append_stack(&text, " \xE0\xB8\x81", "\xE0\xB9\x89", true);
            append_stack(&text, " \xE0\xA4\x95", "\xE0\xA5\x87", true);
        } else {
            string_builder_append(&text, string_literal(" \xE0\xB8\x81 \xE0\xA4\x95"));
        }
        string_builder_append(&text, string_literal(" MM\n"));
        string_builder_append(&text, string_from_c_string(neighbors[block]));
    }
    CHECK(test_file_write(join(project_directory, "text.txt"), string_builder_string(&text)));
}

static bool rectangle_has_pixel(Rectangle rectangle, uint32_t x, uint32_t y) {
    return (float)x >= rectangle.x && (float)x < rectangle.x + rectangle.width && (float)y >= rectangle.y &&
           (float)y < rectangle.y + rectangle.height;
}

struct RowFrame {
    String pixels;
    Rectangle mark_rows[3];   // of the files tree, and the two of the editor area
    uint32_t width;
    uint32_t height;
};

static RowFrame frame_of_project(const char *name, bool has_marks, const char *theme, float scale_factor, Arena *arena) {
    make_project(name, has_marks);
    String paths[2] = {project_directory, join(project_directory, "text.txt")};
    RowFrame frame = {};
    frame.width = (uint32_t)(700.0f * scale_factor);
    frame.height = (uint32_t)(300.0f * scale_factor);
    app_begin(frame.width, frame.height, scale_factor, paths, 2);
    CHECK(theme_set_built_in(&app.theme, string_from_c_string(theme)));
    CHECK(run("wait"));
    app.is_draw_needed = true;
    app_run_until_idle(&app);
    CHECK(active_file_is("text.txt"));

    uint32_t row_count = 0;
    side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    CHECK(row_count == 4);
    ListView view = list_view(row_count);
    frame.mark_rows[0] = {view.list.x, row_y(&view, 1), view.list.width, view.row_height};
    const UiMetrics *metrics = &app.ui.metrics;
    EditorAreaGeometry geometry = editor_area_geometry(metrics, app.layout.editor_area, 7, &app.settings);
    for (uint32_t block = 0; block < 2; block += 1) {
        frame.mark_rows[1 + block] = {geometry.viewport.x,
                                      geometry.viewport.y + (float)(1 + block * 3) * metrics->cell_height,
                                      geometry.viewport.width, metrics->cell_height};
    }
    // No picture of a glyph is higher than a cell.
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle) continue;
        CHECK(instance->height <= metrics->cell_height);
    }
    if (has_marks) {
        char frame_name[64];
        snprintf(frame_name, sizeof(frame_name), "glyph_rows_%s_%ux", theme, (uint32_t)scale_factor);
        save_frame(frame_name);
    }
    frame.pixels = frame_pixels(arena);
    CHECK(frame.pixels.size == (uint64_t)frame.width * frame.height * 4);
    app_end();
    return frame;
}

static void test_marks_stay_in_their_row(const char *theme, float scale_factor) {
    Arena arena = arena_create(64 << 20);
    char plain_name[64];
    char marked_name[64];
    snprintf(plain_name, sizeof(plain_name), "plain %s", theme);
    snprintf(marked_name, sizeof(marked_name), "marked %s", theme);
    RowFrame plain = frame_of_project(plain_name, false, theme, scale_factor, &arena);
    RowFrame marked = frame_of_project(marked_name, true, theme, scale_factor, &arena);
    CHECK(plain.pixels.size == marked.pixels.size && plain.width == marked.width);
    uint64_t differing_count[3] = {};
    uint64_t outside_count = 0;
    if (plain.pixels.size == marked.pixels.size) {
        for (uint32_t y = 0; y < plain.height; y += 1) {
            for (uint32_t x = 0; x < plain.width; x += 1) {
                uint64_t offset = ((uint64_t)y * plain.width + x) * 4;
                if (memcmp(plain.pixels.data + offset, marked.pixels.data + offset, 4) == 0) continue;
                bool is_inside = false;
                for (uint32_t row = 0; row < 3; row += 1) {
                    CHECK(plain.mark_rows[row].y == marked.mark_rows[row].y);
                    if (!rectangle_has_pixel(marked.mark_rows[row], x, y)) continue;
                    differing_count[row] += 1;
                    is_inside = true;
                }
                outside_count += is_inside ? 0 : 1;
            }
        }
    }
    CHECK(outside_count == 0);
    // The marks are drawn: the comparison is not one of two equal frames.
    CHECK(differing_count[0] > 10 && differing_count[1] > 10 && differing_count[2] > 10);
    printf("%s at scale %u: %llu, %llu and %llu pixels differ in the rows with marks, %llu outside them\n", theme,
           (uint32_t)scale_factor, (unsigned long long)differing_count[0], (unsigned long long)differing_count[1],
           (unsigned long long)differing_count[2], (unsigned long long)outside_count);
    arena_destroy(&arena);
}

int main() {
    app_tests_begin();
    test_marks_stay_in_their_row("dark", 1.0f);
    test_marks_stay_in_their_row("light", 2.0f);
    test_files_end(&files);
    return test_finish("app_glyph_rows");
}
