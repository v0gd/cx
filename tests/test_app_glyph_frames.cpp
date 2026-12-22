#include "test_app_measure.h"

// Frames that need glyphs the atlas does not hold yet: what a page of a thousand never-seen
// clusters costs when nothing limits the rasterization (a headless run) and with the budget of a
// window, what is on screen meanwhile, and what fifty thousand distinct clusters do to the atlas
// and to the memory of the process. The times that are judged are processor time of the main
// loop thread. CX_MEASURE_FULL=1 scrolls through all fifty thousand; with CX_FRAME_DIRECTORY the
// first and the last frame of a page that is filled under the budget are saved there.

constexpr uint32_t LINE_CLUSTER_COUNT = 25;
// The budget of a frame (app.cpp), the glyph that is being made when it runs out, and the rest of
// the frame.
constexpr uint64_t BUDGET_FRAME_NANOSECONDS_LIMIT = 8000000;

// The index-th of the wide clusters: ideographs, Hangul syllables, ideographs of extension A and
// then of extension B.
static uint32_t cluster_code_point(uint32_t index) {
    if (index < 0x5200) return 0x4E00 + index;
    index -= 0x5200;
    if (index < 11172) return 0xAC00 + index;
    index -= 11172;
    if (index < 0x19C0) return 0x3400 + index;
    index -= 0x19C0;
    return 0x20000 + index;
}

static String clusters_file_write(uint32_t cluster_count) {
    String path = test_path(&files, "clusters.txt");
    FILE *file = fopen(test_c_string(path), "w");
    ASSERT(file != nullptr);
    for (uint32_t index = 0; index < cluster_count; index += 1) {
        uint32_t code_point = cluster_code_point(index);
        uint8_t bytes[4];
        uint32_t size = 0;
        if (code_point < 0x10000) {
            bytes[size++] = (uint8_t)(0xE0 | (code_point >> 12));
        } else {
            bytes[size++] = (uint8_t)(0xF0 | (code_point >> 18));
            bytes[size++] = (uint8_t)(0x80 | ((code_point >> 12) & 0x3F));
        }
        bytes[size++] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
        bytes[size++] = (uint8_t)(0x80 | (code_point & 0x3F));
        fwrite(bytes, 1, size, file);
        if (index % LINE_CLUSTER_COUNT == LINE_CLUSTER_COUNT - 1) fputc('\n', file);
    }
    fclose(file);
    return path;
}

static void save_page_frame(const char *name) {
    if (getenv("CX_FRAME_DIRECTORY") == nullptr) return;
    uint64_t used_size = git_arena.used_size;
    CHECK(platform_save_frame(path_in(frame_directory, name)));
    arena_rewind(&git_arena, used_size);
}

static double megabytes(uint64_t size) {
    return (double)size / (double)(1ull << 20);
}

static void test_new_glyphs() {
    uint32_t cluster_count = (uint32_t)measure_scale(50000, 12000, 6000);
    String path = clusters_file_write(cluster_count);
    String ascii_path = test_path(&files, "plain.cpp");
    uint64_t used_size = git_arena.used_size;
    CHECK(test_file_write(ascii_path, measure_source_text(&git_arena, 400, 0)));
    arena_rewind(&git_arena, used_size);
    String paths[] = {ascii_path, path};
    app_begin(2400, 1600, 2.0f, paths, 2);
    CHECK(run("wait") && active_file_is("clusters.txt"));
    const GlyphAtlas *atlas = &app.atlas;
    uint64_t start_footprint = settled_footprint();
    printf("  the first page is shown: %u glyphs in %u rows of the coverage texture, footprint %.1f MB\n",
           atlas->glyph_count, atlas->coverage.shelf_y + atlas->coverage.shelf_height, megabytes(start_footprint));

    // A page of new glyphs in one frame, as a headless run makes them.
    uint32_t glyphs_before = atlas->glyph_count;
    PlatformEvent page_down = key_event(Key::PageDown, 0, false);
    uint64_t processor_start = thread_processor_nanoseconds();
    app_run_frame(&app, &page_down, 1);
    uint64_t page_nanoseconds = thread_processor_nanoseconds() - processor_start;
    uint32_t page_glyph_count = atlas->glyph_count - glyphs_before;
    CHECK(page_glyph_count >= 500 && !app.needs_another_frame);
    printf("  a page of %u new glyphs without a budget: one frame of %.1f ms, %.0f us for a glyph\n", page_glyph_count,
           (double)page_nanoseconds / 1e6, (double)page_nanoseconds / 1e3 / page_glyph_count);

    // The same under the budget of a window: the glyphs arrive over several frames, and none of
    // them takes the main loop thread longer than the budget and a glyph.
    constexpr uint32_t BUDGET_PAGE_COUNT = 3;
    uint64_t worst_nanoseconds = 0;
    uint64_t frame_nanoseconds_sum = 0;
    uint32_t frame_count = 0;
    uint32_t frame_count_maximum = 0;
    uint32_t budget_glyph_count = 0;
    for (uint32_t page = 0; page < BUDGET_PAGE_COUNT; page += 1) {
        glyphs_before = atlas->glyph_count;
        app.is_headless = false;
        processor_start = thread_processor_nanoseconds();
        app_run_frame(&app, &page_down, 1);
        uint64_t nanoseconds = thread_processor_nanoseconds() - processor_start;
        worst_nanoseconds = maximum(worst_nanoseconds, nanoseconds);
        frame_nanoseconds_sum += nanoseconds;
        uint32_t page_frame_count = 1;
        bool is_first_incomplete = atlas->is_frame_incomplete && app.needs_another_frame;
        uint32_t first_glyph_count = atlas->glyph_count - glyphs_before;
        if (page == 0) save_page_frame("glyphs-first-frame.png");
        while (app.needs_another_frame && page_frame_count < 1000) {
            processor_start = thread_processor_nanoseconds();
            app_run_frame(&app, nullptr, 0);
            nanoseconds = thread_processor_nanoseconds() - processor_start;
            worst_nanoseconds = maximum(worst_nanoseconds, nanoseconds);
            frame_nanoseconds_sum += nanoseconds;
            page_frame_count += 1;
        }
        app.is_headless = true;
        if (page == 0) save_page_frame("glyphs-last-frame.png");
        CHECK(is_first_incomplete && first_glyph_count >= 1 && !atlas->is_frame_incomplete && !app.needs_another_frame);
        CHECK(atlas->glyph_count - glyphs_before >= 500);
        budget_glyph_count += atlas->glyph_count - glyphs_before;
        frame_count += page_frame_count;
        frame_count_maximum = maximum(frame_count_maximum, page_frame_count);
        if (page == 0) {
            printf("  the first frame of such a page under the budget shows %u of its %u new glyphs\n", first_glyph_count,
                   atlas->glyph_count - glyphs_before);
        }
    }
    printf("  %u pages of %u new glyphs under the budget of a window: %u frames for a page at most, a frame %.2f ms on "
           "average and %.2f ms at worst\n",
           BUDGET_PAGE_COUNT, budget_glyph_count / BUDGET_PAGE_COUNT, frame_count_maximum,
           (double)frame_nanoseconds_sum / 1e6 / frame_count, (double)worst_nanoseconds / 1e6);
    if (test_is_measuring()) CHECK(worst_nanoseconds < BUDGET_FRAME_NANOSECONDS_LIMIT);

    // On through every cluster of the file: the textures grow to their limits, the atlas discards
    // what the frame does not show, and no frame is left incomplete.
    uint32_t discard_count = 0;
    uint32_t glyph_count_maximum = 0;
    uint32_t coverage_height_maximum = 0;
    uint32_t color_height_maximum = 0;
    uint32_t incomplete_count = 0;
    uint64_t page_nanoseconds_maximum = 0;
    uint64_t footprint_maximum = 0;
    uint32_t page_count = 0;
    const View *view = &app.tabs[app_active_tab(&app)].view;
    uint64_t document_size = app.documents[active_document()].document.size;
    for (uint32_t page = 0; page < 4096 && view->selections.items[view->main_selection_index].caret_offset < document_size;
         page += 1) {
        glyphs_before = atlas->glyph_count;
        processor_start = thread_processor_nanoseconds();
        app_run_frame(&app, &page_down, 1);
        page_nanoseconds_maximum = maximum(page_nanoseconds_maximum, thread_processor_nanoseconds() - processor_start);
        measure_owed_frames(8);
        discard_count += atlas->glyph_count < glyphs_before ? 1 : 0;
        incomplete_count += atlas->is_frame_incomplete || app.needs_another_frame ? 1 : 0;
        glyph_count_maximum = maximum(glyph_count_maximum, atlas->glyph_count);
        coverage_height_maximum = maximum(coverage_height_maximum, atlas->coverage.height);
        color_height_maximum = maximum(color_height_maximum, atlas->color.height);
        if (page % 8 == 0) footprint_maximum = maximum(footprint_maximum, physical_footprint());
        page_count += 1;
    }
    uint64_t end_footprint = settled_footprint();
    printf("  %u clusters scrolled through in %u pages: at most %u glyphs held, the coverage texture %u and the color "
           "texture %u rows high, %u discards, %u pages left incomplete; the slowest page %.1f ms without a budget\n",
           cluster_count, page_count, glyph_count_maximum, coverage_height_maximum, color_height_maximum, discard_count,
           incomplete_count, (double)page_nanoseconds_maximum / 1e6);
    printf("  footprint at the end %.1f MB (%+.1f MB against the first page), %.1f MB at most on the way\n",
           megabytes(end_footprint), megabytes(end_footprint) - megabytes(start_footprint), megabytes(footprint_maximum));
    CHECK(incomplete_count == 0 && page_count >= 1);
    // What the textures may hold bounds what the atlas adds: both at their limits, in memory and
    // on the GPU.
    uint64_t atlas_size_limit = 2 * ((uint64_t)GLYPH_ATLAS_COVERAGE_WIDTH * GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT +
                                     (uint64_t)GLYPH_ATLAS_COLOR_WIDTH * GLYPH_ATLAS_COLOR_HEIGHT_LIMIT * 4);
    if (test_is_measuring()) CHECK(end_footprint < start_footprint + atlas_size_limit + (32ull << 20));

    // Back in plain source text.
    CHECK(run("key Control+Tab\nwait") && active_file_is("plain.cpp"));
    uint64_t plain_footprint = settled_footprint();
    printf("  back in a file of plain source text: %u glyphs held in textures of %u and %u rows, footprint %.1f MB\n",
           atlas->glyph_count, atlas->coverage.height, atlas->color.height, megabytes(plain_footprint));
    app_end();
}

int main() {
    project_git_tests_begin();
    platform_test_silence_watches(true);
    measure_print_load();
    test_new_glyphs();
    measure_print_load();
    project_git_tests_end();
    return test_finish("app_glyph_frames");
}
