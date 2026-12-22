#include "platform/platform_test.h"
#include "test_app_project_git_model.h"

// The diff on screen against the git program: sessions of edits in the editor and git commands
// beside it. Whenever the part says that the hunks of a tab are current, they turn the file at the
// base into the document; in every frame the layout of the editor area can be walked; and nothing
// below the git directory is ever written.

static DiffHunk expected_hunks[MODEL_HUNK_LIMIT];
// Two listings of a git directory: the one a step is compared with and the one taken after it.
static Arena listing_arena;
static Arena other_listing_arena;

static uint64_t random_state = 1;

static uint64_t random_next() {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

static uint32_t random_below(uint32_t limit) {
    return (uint32_t)(random_next() % limit);
}

// One frame with several events: "text:<text>" is a TextInput, everything else a key of the key table.
static void frame_with(const char *const *steps, uint32_t step_count) {
    static PlatformEvent events[32];
    ASSERT(step_count <= 32);
    for (uint32_t index = 0; index < step_count; index += 1) {
        String step = string_from_c_string(steps[index]);
        events[index] = {};
        if (string_starts_with(step, string_literal("text:"))) {
            events[index].kind = PlatformEventKind::TextInput;
            events[index].text = string_slice(step, 5, step.size);
        } else {
            events[index].kind = PlatformEventKind::KeyPress;
            CHECK(script_parse_key(step, &events[index].key, &events[index].modifiers));
        }
    }
    if (app_event_capacity(&app) < step_count) app_run_frame(&app, nullptr, 0);
    CHECK(app_event_capacity(&app) >= step_count);
    app_run_frame(&app, events, step_count);
}

// What must hold after every frame: the hunks have followed the document, the editor area gets
// them, and every row of its layout can be reached.
static void check_frame(uint32_t tab_index, const char *step) {
    const Tab *tab = &app.tabs[tab_index];
    const AppDocument *entry = &app.documents[tab->document_index];
    if (!entry->is_loaded) return;
    const DocumentDiff *diff = &tab->diff;
    bool is_followed =
        diff->base_kind == DiffBaseKind::None || diff->followed_change_sequence == entry->document.change_sequence;
    Settings settings = {};
    bool has_hunks = false;
    Layout layout = model_tab_layout(tab_index, &settings, &has_hunks);
    bool is_handed_out = has_hunks || !diff->has_hunks || diff->hunks.count == 0 || diff->base_kind == DiffBaseKind::None;
    ModelRowCounts counts = model_walk_rows(&layout);
    uint64_t base_line_count = 0;
    for (uint64_t index = 0; has_hunks && index < diff->hunks.count; index += 1)
        base_line_count += diff->hunks.items[index].base_line_count;
    bool has_rows = counts.document_row_count == document_line_count(&entry->document) &&
                    (!settings.should_show_ghost_rows || counts.ghost_row_count == base_line_count);
    CHECK(is_followed);
    CHECK(is_handed_out);
    CHECK(has_rows);
    if (!is_followed || !is_handed_out || !has_rows) {
        fprintf(stderr, "after %s: followed %d, handed out %d, %llu document rows of %llu lines, %llu ghost rows of %llu\n",
                step, is_followed, is_handed_out, (unsigned long long)counts.document_row_count,
                (unsigned long long)document_line_count(&entry->document), (unsigned long long)counts.ghost_row_count,
                (unsigned long long)base_line_count);
    }
}

static bool tab_is_current(uint32_t tab_index) {
    const Tab *tab = &app.tabs[tab_index];
    return app.documents[tab->document_index].is_loaded && tab->diff.base_kind == DiffBaseKind::Present &&
           tab->diff.has_hunks && !tab->diff.needs_compute && tab->git.compute_job_index == INVALID_INDEX &&
           tab->git.load_job_index == INVALID_INDEX && tab->git.next_diff_base_index == INVALID_INDEX;
}

// What must hold whenever the hunks of the tab are current: the base is the file `revision` has at
// `path`, the hunks turn it into the document, and when the document is saved and `is_alignment_unique`
// they are the hunks git finds.
static void check_current(uint32_t tab_index, String directory, const char *revision, const char *path,
                          bool is_alignment_unique, const char *step) {
    uint64_t used_size = git_arena.used_size;
    const Tab *tab = &app.tabs[tab_index];
    const DocumentDiff *diff = &tab->diff;
    bool is_current = tab_is_current(tab_index);
    CHECK(is_current);
    if (!is_current) {
        fprintf(stderr, "after %s: the hunks are not current (base kind %u, has hunks %d, needs compute %d)\n", step,
                (uint32_t)diff->base_kind, diff->has_hunks, diff->needs_compute);
        return;
    }
    const DiffBase *diff_base = project_git_tab_diff_base(&app, tab_index);
    String base_text = base_file_bytes(directory, revision, path);
    bool is_base_right = diff_base != nullptr && string_equals(document_bytes(&diff_base->document, &git_arena), base_text);
    CHECK(is_base_right);
    String document_text = document_bytes(&app.documents[tab->document_index].document, &git_arena);
    bool is_exact = model_hunks_apply(diff->hunks.items, diff->hunks.count, base_text, document_text);
    CHECK(is_exact);
    bool is_like_git = true;
    // A document that is back at what was loaded counts as saved although the file was replaced
    // meanwhile: only what is on disk is what git compares.
    String disk_text = {};
    test_file_read(path_in(directory, path), &git_arena, &disk_text);
    bool is_saved = !app_document_is_unsaved(&app, tab->document_index) && disk_text.data != nullptr &&
                    string_equals(disk_text, document_text);
    if (is_base_right && is_exact && is_saved) {
        uint32_t expected_count = model_git_hunks(base_text, document_text, expected_hunks);
        uint64_t expected_line_count = 0;
        uint64_t line_count = 0;
        for (uint32_t index = 0; index < expected_count; index += 1)
            expected_line_count += expected_hunks[index].base_line_count + expected_hunks[index].document_line_count;
        for (uint64_t index = 0; index < diff->hunks.count; index += 1)
            line_count += diff->hunks.items[index].base_line_count + diff->hunks.items[index].document_line_count;
        if (is_alignment_unique) {
            is_like_git = expected_count == diff->hunks.count &&
                          memcmp(expected_hunks, diff->hunks.items, expected_count * sizeof(DiffHunk)) == 0;
        } else {
            // Where lines repeat, several sets of hunks are right; none has fewer lines than the minimal one.
            is_like_git = line_count >= expected_line_count;
        }
        CHECK(is_like_git);
        if (!is_like_git) {
            fprintf(stderr, "git finds %u hunks with %llu lines, the tab has %llu with %llu\n", expected_count,
                    (unsigned long long)expected_line_count, (unsigned long long)diff->hunks.count,
                    (unsigned long long)line_count);
        }
    }
    if (!is_base_right || !is_exact || !is_like_git) {
        const ProjectGit *project_git = &app.projects[tab->project_index].git;
        uint8_t digits[3][65] = {};
        git_object_id_format(project_git->base_commit_id, 20, digits[0]);
        const ProjectGitBase *base =
            project_git->base_index != INVALID_INDEX ? &app.git_tables.bases[project_git->base_index] : nullptr;
        uint32_t file_index =
            base != nullptr ? git_tree_files_find(base->files, base->file_count, string_from_c_string(path)) : INVALID_INDEX;
        if (file_index != INVALID_INDEX) git_object_id_format(base->files[file_index].id, 20, digits[1]);
        if (tab->git.diff_base_index != INVALID_INDEX)
            git_object_id_format(app.git_tables.diff_bases[tab->git.diff_base_index].blob_id, 20, digits[2]);
        String expected_commit = git(directory, "git rev-parse '%s^{commit}'", revision);
        String expected_blob = git(directory, "git rev-parse '%s:%s'", revision, path);
        fprintf(stderr,
                "  after %s, against %s:\n  project: base state %u, commit %s (git: %.*s), blob of the file %s (git: %.*s), "
                "generation %llu\n  tab: generation %llu, blob %s, base right %d, exact %d, like git %d\n",
                step, revision, (uint32_t)project_git->base_state, (const char *)digits[0], (int)expected_commit.size,
                (const char *)expected_commit.data, (const char *)digits[1], (int)expected_blob.size,
                (const char *)expected_blob.data, (unsigned long long)project_git->base_generation,
                (unsigned long long)tab->git.base_generation, (const char *)digits[2], is_base_right, is_exact, is_like_git);
    }
    arena_rewind(&git_arena, used_size);
}

static void write_lines(String directory, const char *name, const char *prefix, uint32_t line_count) {
    uint64_t used_size = git_arena.used_size;
    StringBuilder text = string_builder_create(64 * (uint64_t)line_count + 64, &git_arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        string_builder_append(&text, string_from_c_string(prefix));
        string_builder_append_byte(&text, ' ');
        string_builder_append_uint64(&text, line);
        string_builder_append_byte(&text, '\n');
    }
    CHECK(test_file_write(path_in(directory, name), string_builder_string(&text)));
    arena_rewind(&git_arena, used_size);
}

// Ghost rows at the end of the document, and what a frame with several edits does to them.
static void test_ghost_rows_at_the_end() {
    String directory = repository_create("ghosts", "");
    write_lines(directory, "a.txt", "line", 30);
    commit_all(directory, "first");
    String listing = model_listing(path_in(directory, ".git"), &listing_arena);
    app_begin(900, 700, 1.0f, &directory, 1);
    uint32_t tab_index = open_file(directory, "a.txt");
    check_current(tab_index, directory, "HEAD", "a.txt", true, "opening");
    CHECK(app.tabs[tab_index].diff.hunks.count == 0);

    // Lines 20 to 22 go, and the last five lines with the line terminator in front of them.
    CHECK(run("key Command+Up"));
    for (uint32_t line = 0; line < 20; line += 1) CHECK(run("key Down"));
    CHECK(run("key Shift+Down\nkey Shift+Down\nkey Shift+Down\nkey Backspace"));
    check_frame(tab_index, "removing three lines");
    CHECK(run("key Command+Down\nkey Shift+Up\nkey Shift+Up\nkey Shift+Up\nkey Shift+Up\nkey Shift+Up\nkey Backspace"));
    check_frame(tab_index, "removing the last lines");
    CHECK(run("wait"));
    check_frame(tab_index, "waiting");
    check_current(tab_index, directory, "HEAD", "a.txt", true, "removing the last lines");
    CHECK(app.tabs[tab_index].diff.hunks.count == 2);

    // One frame: everything below line 10 goes, comes back, goes again; then everything is replaced.
    CHECK(platform_write_clipboard_text(string_literal("pasted 1\npasted 2\n")) == ClipboardResult::Ok);
    CHECK(run("key Command+Up"));
    for (uint32_t line = 0; line < 10; line += 1) CHECK(run("key Down"));
    const char *several[] = {"Shift+Command+Down", "Backspace", "Command+Z", "Shift+Command+Z", "text:x",
                             "Command+Z",          "Command+Z", "Command+A", "Command+V",       "Command+Z",
                             "Shift+Command+Z"};
    frame_with(several, 11);
    check_frame(tab_index, "a frame with several edits");
    CHECK(run("wait"));
    check_frame(tab_index, "waiting");
    check_current(tab_index, directory, "HEAD", "a.txt", true, "a paste that replaces everything");
    String text = document_bytes(&app.documents[app.tabs[tab_index].document_index].document, &git_arena);
    CHECK(string_equals(text, string_literal("pasted 1\npasted 2\n")));

    // Each of them in a frame of its own, with the ghost rows of the whole file above the caret.
    const char *single[] = {"Command+Z", "Command+Z", "Shift+Command+Z", "Command+Down", "Shift+Command+Up", "Backspace",
                            "Command+Z", "Command+Z", "Command+Z",       "Command+Z",    "Shift+Command+Z"};
    for (uint32_t index = 0; index < 11; index += 1) {
        frame_with(&single[index], 1);
        check_frame(tab_index, single[index]);
    }
    CHECK(run("wait"));
    check_current(tab_index, directory, "HEAD", "a.txt", true, "undo and redo");

    // The file is replaced on disk while the document has nothing unsaved: a reload.
    CHECK(run("key Command+S\nwait"));
    check_current(tab_index, directory, "HEAD", "a.txt", true, "saving");
    write_lines(directory, "a.txt", "line", 12);
    notice();
    check_frame(tab_index, "a reload");
    check_current(tab_index, directory, "HEAD", "a.txt", true, "a reload");
    CHECK(app.tabs[tab_index].diff.hunks.count == 1);
    CHECK(model_listings_equal(listing, model_listing(path_in(directory, ".git"), &other_listing_arena), "the session"));
    app_end();
    end_test("ghost_rows_at_the_end");
}

struct ModelSession {
    String directory;
    uint32_t project_index;
    uint32_t tab_index;
    // What the project is compared with, as the git program is asked for it.
    ProjectGitBaseKind base_kind;
    const char *ref_name;
    GitRefKind ref_kind;
    // No step has moved or repeated a line: the hunks git finds are the only right ones.
    bool is_alignment_unique;
    uint32_t token_count;
    uint32_t commit_count;
    String listing;   // of the git directory, as the last git command left it
};

static ModelSession session;

// Null when the ref and HEAD share no commit, which the commands of a session can bring about.
static const char *session_revision() {
    static char revision[128];
    if (session.base_kind == ProjectGitBaseKind::Head) return "HEAD";
    if (session.base_kind == ProjectGitBaseKind::RefTip) return session.ref_name;
    String merge_base = {};
    char command[256];
    snprintf(command, sizeof(command), "git merge-base HEAD '%s'", session.ref_name);
    int32_t status = test_git_command_run(&git_arena, session.directory, string_from_c_string(command), 256, &merge_base);
    if (status != 0) return nullptr;
    while (merge_base.size > 0 && merge_base.data[merge_base.size - 1] == '\n') merge_base.size -= 1;
    snprintf(revision, sizeof(revision), "%.*s", (int)merge_base.size, (const char *)merge_base.data);
    return revision;
}

static void session_check_listing(const char *step) {
    String listing = model_listing(path_in(session.directory, ".git"), &other_listing_arena);
    CHECK(model_listings_equal(session.listing, listing, step));
}

// The application has settled: the hunks are current and the git directory is as git left it.
static void session_check(const char *step) {
    uint64_t used_size = git_arena.used_size;
    if (app.question.is_open) {
        CHECK(run(random_below(2) == 0 ? "answer Overwrite\nwait" : "answer Reload\nwait"));
    }
    session_check_listing(step);
    check_frame(session.tab_index, step);
    const char *revision = session_revision();
    if (revision != nullptr) {
        check_current(session.tab_index, session.directory, revision, "a.txt", session.is_alignment_unique, step);
    } else {
        const ProjectGit *project_git = &app.projects[session.project_index].git;
        bool is_said = project_git->base_state == ProjectGitBaseState::Failed &&
                       project_git->problem == ProjectGitProblem::NoCommonCommit &&
                       app.tabs[session.tab_index].diff.base_kind == DiffBaseKind::None &&
                       status_has_item("no diff: no common commit");
        CHECK(is_said);
        if (!is_said) fprintf(stderr, "after %s: no common commit, and the project does not say so\n", step);
    }
    arena_rewind(&git_arena, used_size);
}

static void session_key(const char *key) {
    frame_with(&key, 1);
    check_frame(session.tab_index, key);
}

// Types text that no line holds yet, so that no two lines of the document are ever equal.
static void session_type_token() {
    char text[64];
    session.token_count += 1;
    snprintf(text, sizeof(text), "text:<%u>", session.token_count);
    session_key(text);
}

static void session_move_caret() {
    session_key(random_below(2) == 0 ? "Command+Up" : "Command+Down");
    uint32_t line_count = random_below(30);
    for (uint32_t index = 0; index < line_count; index += 1) session_key(random_below(4) == 0 ? "Up" : "Down");
    uint32_t cell_count = random_below(6);
    for (uint32_t index = 0; index < cell_count; index += 1) session_key("Right");
}

static void session_edit() {
    char text[256];
    session_move_caret();
    switch (random_below(14)) {
    case 0: session_type_token(); break;
    case 1:
        session_key("Return");
        session_type_token();
        break;
    case 2:
        for (uint32_t count = random_below(4) + 1; count > 0; count -= 1) session_key("Backspace");
        session_type_token();
        break;
    case 3:
        for (uint32_t count = random_below(4) + 1; count > 0; count -= 1) session_key("Shift+Down");
        session_key(random_below(2) == 0 ? "Backspace" : "Command+X");
        session_type_token();
        break;
    case 4:
        session_key("Command+L");
        session_key("Backspace");
        session_type_token();
        break;
    case 5:
        session.token_count += 1;
        snprintf(text, sizeof(text), "pasted <%u> a\npasted <%u> b\npasted <%u> c\n", session.token_count,
                 session.token_count, session.token_count);
        CHECK(platform_write_clipboard_text(string_from_c_string(text)) == ClipboardResult::Ok);
        if (random_below(4) == 0) session_key("Command+A");
        session_key("Command+V");
        break;
    case 6:
        for (uint32_t count = random_below(5) + 1; count > 0; count -= 1) session_key("Option+Command+Down");
        session_type_token();
        session_key("Escape");
        break;
    case 7:
        for (uint32_t count = random_below(6) + 1; count > 0; count -= 1) session_key("Command+Z");
        break;
    case 8:
        for (uint32_t count = random_below(6) + 1; count > 0; count -= 1) session_key("Shift+Command+Z");
        break;
    case 9: session_key(random_below(2) == 0 ? "Tab" : "Shift+Tab"); break;
    case 10: {
        // Several edits in one frame, the last lines of the document among them.
        const char *steps[] = {"Shift+Command+Down", "Backspace", "text:<several>", "Command+Z", "Command+Z",
                               "Shift+Command+Z",    "Return",    "text:<more>",    "Command+Z"};
        frame_with(steps, 9);
        check_frame(session.tab_index, "several edits in one frame");
        session_type_token();
        break;
    }
    case 11:
        if (random_below(3) != 0) break;
        session.is_alignment_unique = false;
        session_key(random_below(2) == 0 ? "Option+Up" : "Option+Down");
        session_key("Shift+Command+D");
        break;
    case 12:
        session_key("Command+Down");
        for (uint32_t count = random_below(3) + 1; count > 0; count -= 1) session_key("Shift+Up");
        session_key("Backspace");
        session_type_token();
        break;
    default: CHECK(run("key Command+S\nwait")); break;
    }
}

static void session_choose_base() {
    const char *names[3] = {"main", "feature", "v1"};
    uint32_t pick = random_below(7);
    session.base_kind =
        pick == 0 ? ProjectGitBaseKind::Head : (pick % 2 == 0 ? ProjectGitBaseKind::RefTip : ProjectGitBaseKind::MergeBase);
    session.ref_name = names[pick % 3];
    session.ref_kind = pick % 3 == 2 ? GitRefKind::Tag : GitRefKind::LocalBranch;
    CHECK(choose_base(session.project_index, session.base_kind, session.ref_kind, session.ref_name));
}

// A git command beside the editor, which then gets the focus back.
static void session_run_git() {
    String directory = session.directory;
    session.commit_count += 1;
    bool has_parent = test_git_status(&git_arena, directory, "git rev-parse -q --verify HEAD~1") == 0;
    switch (random_below(10)) {
    case 0: git(directory, "git commit -q -a --allow-empty -m 'session %u'", session.commit_count); break;
    case 1: git(directory, "git commit -q -a --amend --allow-empty -m 'amended %u'", session.commit_count); break;
    case 2: git(directory, "git checkout -q -f %s", random_below(2) == 0 ? "main" : "feature"); break;
    case 3: git(directory, "git checkout -q --detach || true"); break;
    case 4:
        if (has_parent) git(directory, "git reset -q --hard HEAD~1");
        break;
    case 5:
        if (has_parent) git(directory, "git reset -q %s HEAD~1", random_below(2) == 0 ? "--soft" : "--mixed");
        break;
    case 6:
        git(directory, "git commit -q -a --allow-empty -m 'before rebase %u'", session.commit_count);
        git(directory, "git rebase -q -X theirs %s || git rebase --abort", random_below(2) == 0 ? "main" : "feature");
        break;
    case 7:
        git(directory, "git stash -q || true");
        if (random_below(2) == 0)
            git(directory, "git stash pop -q || { git checkout -q -f . ; git stash drop -q ; } || true");
        break;
    case 8: git(directory, random_below(2) == 0 ? "git gc -q" : "git repack -q -a -d"); break;
    default:
        session.listing = model_listing(path_in(directory, ".git"), &listing_arena);
        session_choose_base();
        return;
    }
    session.listing = model_listing(path_in(directory, ".git"), &listing_arena);
    notice();
}

// A repository with two branches and a tag that differ in a.txt, and the application with that file open.
static void session_begin(const char *name, uint64_t seed, bool is_git_directory_read_only) {
    random_state = seed * 0x9E3779B97F4A7C15ull + 1;
    session = {};
    session.is_alignment_unique = true;
    String directory = repository_create(name, "");
    session.directory = directory;
    git(directory, "git config gc.auto 0 && git config maintenance.auto false");
    write_lines(directory, "a.txt", "first", 40);
    write_lines(directory, "b.txt", "other", 5);
    commit_all(directory, "first");
    git(directory, "git tag v1 && git checkout -q -b feature");
    git(directory, "sed -i '' -e 's/^first 7$/feature seven/' -e '/^first 2[0-3]$/d' a.txt && echo 'feature end' >> a.txt");
    commit_all(directory, "feature");
    git(directory, "git checkout -q main");
    git(directory, "sed -i '' -e 's/^first 30$/main thirty/' -e '/^first 1[0-2]$/d' a.txt");
    commit_all(directory, "main second");
    git(directory, "sed -i '' -e 's/^first 35$/main thirty-five/' a.txt");
    commit_all(directory, "main third");
    if (is_git_directory_read_only) git(directory, "chmod -R a-w .git");

    session.listing = model_listing(path_in(directory, ".git"), &listing_arena);
    app_begin(900, 700, 1.0f, &directory, 1);
    session.project_index = project_of(directory);
    session.tab_index = open_file(directory, "a.txt");
    session_check("opening");
}

static void test_session(uint64_t seed, uint32_t step_count) {
    char name[64];
    snprintf(name, sizeof(name), "session-%llu", (unsigned long long)seed);
    session_begin(name, seed, false);
    for (uint32_t step = 0; step < step_count; step += 1) {
        char step_name[64];
        bool is_edit = random_below(3) != 0;
        snprintf(step_name, sizeof(step_name), "step %u of seed %llu (%s)", step, (unsigned long long)seed,
                 is_edit ? "an edit" : "git");
        if (is_edit) {
            session_edit();
        } else {
            session_run_git();
        }
        CHECK(run("wait"));
        uint64_t failure_count = test_failure_count;
        session_check(step_name);
        // What follows a failure is its consequence.
        if (test_failure_count != failure_count) break;
    }
    app_end();
    session_check_listing("ending the application");
    end_test(name);
}

// Nothing below the git directory can be written: the editor works as it does otherwise.
static void test_read_only_git_directory() {
    session_begin("read-only", 77, true);
    String directory = session.directory;
    CHECK(test_git_status(&git_arena, directory, "touch .git/probe") != 0);
    for (uint32_t step = 0; step < 60; step += 1) {
        char step_name[64];
        snprintf(step_name, sizeof(step_name), "step %u with a read-only git directory", step);
        if (random_below(4) == 0) {
            session_choose_base();
        } else {
            session_edit();
        }
        CHECK(run("wait"));
        session_check(step_name);
    }
    // The changed files, the refs of the base picker and a look at HEAD need no write either.
    session.base_kind = ProjectGitBaseKind::Head;
    CHECK(choose_base(session.project_index, ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""));
    write_file(directory, "untracked.txt", "new\n");
    CHECK(run("key Command+S\nwait"));
    project_git_request_changed_files(&app, session.project_index);
    notice();
    CHECK(changed_files_equal_status(session.project_index, directory, "."));
    CHECK(project_git_changed_files(&app, session.project_index).count >= 1);
    CHECK(run("key Shift+Command+B\nwait"));
    CHECK(app.git_tables.base_picker.is_open && app.git_tables.base_picker.ref_count == 3);
    CHECK(run("key Escape\nwait"));
    session_check("the changed files and the base picker");
    app_end();
    session_check_listing("ending the application");
    git(directory, "chmod -R u+w .git");
    end_test("read_only_git_directory");
}

int main() {
    project_git_tests_begin();
    test_ghost_rows_at_the_end();
    for (uint64_t seed = 1; seed <= 6; seed += 1) test_session(seed, 60);
    test_read_only_git_directory();
    project_git_tests_end();
    return test_finish("app_project_git_model");
}
