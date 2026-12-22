#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// Random sessions of one document against a model: the files of a directory as byte arrays with
// their names, hard links and permissions, the document as a byte array with its undo history,
// and the unsaved mark. The model predicts every question a save asks and what each answer does;
// after every step the files on disk, the document and the mark are compared with it, and the
// directory holds nothing but the files of the model.

constexpr uint32_t MODEL_INODE_LIMIT = 64;
constexpr uint32_t MODEL_NAME_LIMIT = 8;
constexpr uint32_t MODEL_STATE_LIMIT = 512;

enum struct ModelEncoding : uint8_t {
    Utf8,
    Utf8WithMark,
    Utf16LittleEndian,
    Utf16BigEndian,
    Unconverted,   // starts with a UTF-16 byte order mark but is not UTF-16: kept byte for byte, read-only
};

struct ModelInode {
    bool is_used;
    String file_bytes;
    String text;   // what a document loaded from file_bytes holds
    ModelEncoding encoding;
    bool has_carriage_returns;
    uint32_t version;   // counts the writes to this inode
    bool is_read_only;
    uint32_t link_count;
};

struct ModelName {
    bool is_used;
    char name[32];
    uint32_t inode_index;
};

struct ModelState {
    String text;
    uint64_t id;
};

struct Model {
    String directory;
    ModelInode inodes[MODEL_INODE_LIMIT];
    ModelName names[MODEL_NAME_LIMIT];
    bool is_directory_writable;
    bool has_link;        // "link" is a symbolic link to `link_target`
    char link_target[32];

    bool is_open;
    uint32_t name_index;   // the name of the document's file
    ModelState states[MODEL_STATE_LIMIT];
    uint32_t state_count;
    uint32_t current_state;
    uint64_t saved_state_id;
    uint64_t next_state_id;
    bool is_missing;
    ModelEncoding encoding;
    bool has_carriage_returns;
    // What the next save expects on disk.
    bool is_expected_present;
    uint32_t expected_inode_index;
    uint32_t expected_version;
};

static Model model;
static uint64_t random_state;
static uint64_t step_number;

static uint64_t random_next() {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

static uint32_t random_below(uint32_t limit) {
    return (uint32_t)((random_next() >> 16) % limit);
}

static String model_copy(String text) {
    String copy = string_copy(text, &files.arena);
    CHECK(copy.data != nullptr);
    return copy;
}

static String model_path(const char *name) {
    return path_join(model.directory, string_from_c_string(name), &files.arena);
}

static void append_utf16(StringBuilder *builder, uint32_t unit, bool is_big_endian) {
    string_builder_append_byte(builder, (uint8_t)(is_big_endian ? unit >> 8 : unit & 0xFF));
    string_builder_append_byte(builder, (uint8_t)(is_big_endian ? unit & 0xFF : unit >> 8));
}

// The bytes of a file that holds `text` in `encoding`. The text is valid UTF-8 where UTF-16 is asked for.
static String model_encode(String text, ModelEncoding encoding) {
    if (encoding == ModelEncoding::Utf8 || encoding == ModelEncoding::Unconverted) return model_copy(text);
    StringBuilder builder = string_builder_create(text.size * 2 + 8, &files.arena);
    if (encoding == ModelEncoding::Utf8WithMark) {
        string_builder_append(&builder, string_literal("\xEF\xBB\xBF"));
        string_builder_append(&builder, text);
        return string_builder_string(&builder);
    }
    bool is_big_endian = encoding == ModelEncoding::Utf16BigEndian;
    append_utf16(&builder, 0xFEFF, is_big_endian);
    uint64_t offset = 0;
    while (offset < text.size) {
        uint8_t first = text.data[offset];
        uint32_t size = first < 0x80 ? 1 : (first < 0xE0 ? 2 : (first < 0xF0 ? 3 : 4));
        uint32_t code_point = size == 1 ? first : first & (0xFFu >> (size + 1));
        for (uint32_t index = 1; index < size; index += 1) code_point = code_point << 6 | (text.data[offset + index] & 0x3F);
        offset += size;
        if (code_point < 0x10000) {
            append_utf16(&builder, code_point, is_big_endian);
        } else {
            append_utf16(&builder, 0xD800 + ((code_point - 0x10000) >> 10), is_big_endian);
            append_utf16(&builder, 0xDC00 + ((code_point - 0x10000) & 0x3FF), is_big_endian);
        }
    }
    CHECK(!builder.is_truncated);
    return string_builder_string(&builder);
}

static const char *const WORDS[] = {"a",  "b", "c",  " ", "x y", "\xC3\xA9", "\xE6\x97\xA5", "\xF0\x9F\x98\x80",
                                    "\t", "0", "--", "("};

static String random_words(uint32_t word_limit) {
    StringBuilder builder = string_builder_create(word_limit * 4 + 1, &files.arena);
    uint32_t word_count = 1 + random_below(word_limit);
    for (uint32_t index = 0; index < word_count; index += 1) {
        string_builder_append(&builder, string_from_c_string(WORDS[random_below(sizeof(WORDS) / sizeof(WORDS[0]))]));
    }
    return string_builder_string(&builder);
}

// New content for an inode: one of the kinds of file that the editor must hand back exactly.
static void model_fill_inode(ModelInode *inode) {
    uint32_t kind = random_below(10);
    StringBuilder text = string_builder_create(4096, &files.arena);
    inode->encoding = ModelEncoding::Utf8;
    inode->has_carriage_returns = kind == 2 || kind == 6;
    uint32_t line_count = kind == 0 ? 0 : 1 + random_below(6);
    for (uint32_t line = 0; line < line_count; line += 1) {
        string_builder_append(&text, random_words(6));
        if (kind == 3) string_builder_append(&text, string_literal("\xFF\xC0 caf\xE9 \xED\xA0\x80"));
        if (kind == 4) string_builder_append_byte(&text, 0);
        // Kind 1 has no newline at its end.
        if (kind == 1 && line + 1 == line_count) break;
        string_builder_append(&text, inode->has_carriage_returns ? string_literal("\r\n") : string_literal("\n"));
    }
    inode->text = string_builder_string(&text);
    if (kind == 5 || kind == 6) inode->encoding = ModelEncoding::Utf16LittleEndian;
    if (kind == 7) inode->encoding = ModelEncoding::Utf16BigEndian;
    if (kind == 8) inode->encoding = ModelEncoding::Utf8WithMark;
    if (kind == 9) {
        // A UTF-16 byte order mark in front of an odd number of bytes.
        StringBuilder bytes = string_builder_create(4096, &files.arena);
        string_builder_append(&bytes, string_literal("\xFF\xFE"));
        string_builder_append(&bytes, inode->text);
        if (bytes.size % 2 == 0) string_builder_append_byte(&bytes, 'x');
        inode->text = string_builder_string(&bytes);
        inode->encoding = ModelEncoding::Unconverted;
        inode->has_carriage_returns = false;
    }
    inode->file_bytes = model_encode(inode->text, inode->encoding);
    inode->version += 1;
}

static uint32_t model_find_name(const char *name) {
    for (uint32_t index = 0; index < MODEL_NAME_LIMIT; index += 1) {
        if (model.names[index].is_used && strcmp(model.names[index].name, name) == 0) return index;
    }
    return INVALID_INDEX;
}

// A name keeps its place when its file is removed, so that the model goes on saying that no such
// file exists and the document goes on having the name.
static uint32_t model_place_of_name(const char *name) {
    uint32_t free_index = INVALID_INDEX;
    for (uint32_t index = 0; index < MODEL_NAME_LIMIT; index += 1) {
        if (strcmp(model.names[index].name, name) == 0) return index;
        if (model.names[index].name[0] == 0 && free_index == INVALID_INDEX) free_index = index;
    }
    CHECK(free_index != INVALID_INDEX);
    snprintf(model.names[free_index].name, sizeof(model.names[free_index].name), "%s", name);
    return free_index;
}

static uint32_t model_add_name(const char *name, uint32_t inode_index) {
    uint32_t index = model_place_of_name(name);
    CHECK(!model.names[index].is_used);
    model.names[index].is_used = true;
    model.names[index].inode_index = inode_index;
    model.inodes[inode_index].link_count += 1;
    return index;
}

static uint32_t model_new_inode() {
    for (uint32_t index = 0; index < MODEL_INODE_LIMIT; index += 1) {
        if (model.inodes[index].is_used) continue;
        uint32_t version = model.inodes[index].version;
        model.inodes[index] = {};
        model.inodes[index].is_used = true;
        model.inodes[index].version = version + 1;
        return index;
    }
    CHECK(false);
    return 0;
}

static void model_drop_link(uint32_t inode_index) {
    ModelInode *inode = &model.inodes[inode_index];
    inode->link_count -= 1;
    if (inode->link_count == 0) inode->is_used = false;
}

static ModelInode *model_inode_of_name(uint32_t name_index) {
    return model.names[name_index].is_used ? &model.inodes[model.names[name_index].inode_index] : nullptr;
}

static bool write_whole_file(String path, String bytes, bool should_truncate) {
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | (should_truncate ? O_TRUNC : 0), 0644);
    if (descriptor < 0) return false;
    bool is_written = write(descriptor, bytes.data, bytes.size) == (ssize_t)bytes.size;
    is_written = is_written && ftruncate(descriptor, (off_t)bytes.size) == 0;
    return close(descriptor) == 0 && is_written;
}

static void set_file_read_only(const char *name, bool is_read_only) {
    CHECK(chmod(test_c_string(model_path(name)), is_read_only ? 0444 : 0644) == 0);
}

// What another program does to the files behind the editor's back.
static void external_rewrite_in_place(uint32_t name_index) {
    ModelInode *inode = model_inode_of_name(name_index);
    model_fill_inode(inode);
    const char *name = model.names[name_index].name;
    if (inode->is_read_only) set_file_read_only(name, false);
    CHECK(write_whole_file(model_path(name), inode->file_bytes, random_below(2) == 0));
    if (inode->is_read_only) set_file_read_only(name, true);
}

static void external_replace(uint32_t name_index) {
    ModelName *name = &model.names[name_index];
    uint32_t inode_index = model_new_inode();
    model_fill_inode(&model.inodes[inode_index]);
    String temporary_path = model_path("other-program.tmp");
    CHECK(write_whole_file(temporary_path, model.inodes[inode_index].file_bytes, true));
    CHECK(rename(test_c_string(temporary_path), test_c_string(model_path(name->name))) == 0);
    if (name->is_used) {
        model_drop_link(name->inode_index);
    } else {
        name->is_used = true;
    }
    name->inode_index = inode_index;
    model.inodes[inode_index].link_count = 1;
}

static void external_remove(uint32_t name_index) {
    ModelName *name = &model.names[name_index];
    CHECK(unlink(test_c_string(model_path(name->name))) == 0);
    model_drop_link(name->inode_index);
    name->is_used = false;
}

static AppDocument *app_entry() {
    return &app.documents[active_document()];
}

static bool asks(DocumentQuestion question) {
    return app.question.is_open && question_open_topic(&app, QuestionOwner::Core) == (uint32_t)question;
}

static void fail(const char *what) {
    fprintf(stderr, "seed step %llu: %s\n", (unsigned long long)step_number, what);
    CHECK(false);
}

// Disk, document and mark against the model.
static void model_check() {
    uint64_t used_size = files.arena.used_size;
    uint32_t expected_entry_count = model.has_link ? 1 : 0;
    for (uint32_t index = 0; index < MODEL_NAME_LIMIT; index += 1) {
        const ModelName *name = &model.names[index];
        if (name->name[0] == 0) continue;
        String path = model_path(name->name);
        struct stat status;
        bool is_present = lstat(test_c_string(path), &status) == 0;
        if (is_present != name->is_used) fail("a file exists that should not, or the other way around");
        if (!name->is_used) continue;
        expected_entry_count += 1;
        const ModelInode *inode = &model.inodes[name->inode_index];
        if (!test_file_equals(path, inode->file_bytes)) fail("a file does not hold what the model holds");
        if (!S_ISREG(status.st_mode) || status.st_nlink != inode->link_count) fail("link count");
        if (((status.st_mode & 0200) == 0) != inode->is_read_only) fail("permission bits");
    }
    if (model.has_link) {
        char target[64] = {};
        ssize_t size = readlink(test_c_string(model_path("link")), target, sizeof(target) - 1);
        if (size <= 0 || strcmp(target, model.link_target) != 0) fail("the symbolic link is not what it was");
    }
    if (test_directory_entry_count(model.directory) != expected_entry_count) fail("the directory holds something else");
    // Of a rewrite or a save, that is: the lock file of the editor that runs and the recovery
    // files of its unsaved documents (file/file.h) are there while it runs.
    DIR *recovery_directory = opendir(test_c_string(test_user_path(&files, "state/recovery")));
    for (struct dirent *entry = recovery_directory != nullptr ? readdir(recovery_directory) : nullptr; entry != nullptr;
         entry = readdir(recovery_directory)) {
        String name = {(const uint8_t *)entry->d_name, entry->d_namlen};
        bool is_expected = string_equals(name, string_literal(".")) || string_equals(name, string_literal("..")) ||
                           string_ends_with(name, string_literal(".owner")) ||
                           string_ends_with(name, string_literal(".unsaved"));
        if (!is_expected) fail("a recovery file was left");
    }
    if (recovery_directory != nullptr) closedir(recovery_directory);

    if (app.question.is_open || app.question.has_answer) fail("a question is open");
    if (app_wait_timeout_seconds(&app) >= 0.0 || app.jobs.started_count != 0) fail("the application is not idle");
    if (app.closing.kind != ClosingKind::None) fail("a closing runs");
    if (model.is_open != (app_active_tab(&app) != INVALID_INDEX)) fail("the tab");
    if (model.is_open && app_active_tab(&app) != INVALID_INDEX) {
        const AppDocument *entry = app_entry();
        const ModelState *state = &model.states[model.current_state];
        if (!string_equals(document_bytes(&entry->document, &files.arena), state->text)) fail("the document");
        bool is_unsaved = state->id != model.saved_state_id || model.is_missing;
        if (app_document_is_unsaved(&app, active_document()) != is_unsaved) fail("the unsaved mark");
        if (!string_equals(app_document_name(&app, active_document()),
                           string_from_c_string(model.names[model.name_index].name)))
            fail("the name of the document");
        if (entry->pending_question != DocumentQuestion::None || entry->job_count != 0) fail("the entry is not at rest");
        if (entry->is_read_only != (model.encoding == ModelEncoding::Unconverted)) fail("read-only");
    }
    arena_rewind(&files.arena, used_size);
}

// The document is what a load of its file gives now.
static void model_load_document() {
    const ModelInode *inode = model_inode_of_name(model.name_index);
    CHECK(inode != nullptr);
    model.state_count = 1;
    model.current_state = 0;
    model.states[0] = {inode->text, model.next_state_id};
    model.saved_state_id = model.next_state_id;
    model.next_state_id += 1;
    model.is_missing = false;
    model.encoding = inode->encoding;
    model.has_carriage_returns = inode->has_carriage_returns;
    model.is_expected_present = true;
    model.expected_inode_index = model.names[model.name_index].inode_index;
    model.expected_version = inode->version;
}

static void model_insert(String inserted, bool is_at_start) {
    if (model.encoding == ModelEncoding::Unconverted) return;
    String before = model.states[model.current_state].text;
    StringBuilder text = string_builder_create(before.size + inserted.size + 1, &files.arena);
    string_builder_append(&text, is_at_start ? inserted : before);
    string_builder_append(&text, is_at_start ? before : inserted);
    if (model.current_state + 1 == MODEL_STATE_LIMIT) return;
    model.current_state += 1;
    model.state_count = model.current_state + 1;
    model.states[model.current_state] = {string_builder_string(&text), model.next_state_id};
    model.next_state_id += 1;
}

static void step_type() {
    bool is_at_start = random_below(2) == 0;
    if (model.current_state + 1 == MODEL_STATE_LIMIT) return;
    if (is_at_start && random_below(4) == 0) {
        CHECK(run("key Command+Up\nkey Return\nwait"));
        model_insert(model.has_carriage_returns ? string_literal("\r\n") : string_literal("\n"), true);
        return;
    }
    String words = random_words(4);
    StringBuilder script = string_builder_create(words.size + 64, &files.arena);
    string_builder_append(&script,
                          is_at_start ? string_literal("key Command+Up\ntext ") : string_literal("key Command+Down\ntext "));
    string_builder_append(&script, words);
    string_builder_append(&script, string_literal("\nwait"));
    string_builder_append_byte(&script, 0);
    CHECK(run((const char *)script.data));
    model_insert(words, is_at_start);
}

// Undo and redo revert or reapply whole groups of edits: the document is at one of the states
// the model has on that side, and every state of the model has another size.
static void step_undo_or_redo(bool is_redo) {
    CHECK(run(is_redo ? "key Shift+Command+Z\nwait" : "key Command+Z\nwait"));
    uint64_t size = app_entry()->document.size;
    uint32_t first = is_redo ? model.current_state : 0;
    uint32_t end = is_redo ? model.state_count : model.current_state + 1;
    for (uint32_t index = first; index < end; index += 1) {
        if (model.states[index].text.size != size) continue;
        model.current_state = index;
        return;
    }
    fail("undo or redo led to a state the model does not have");
}

// A save has succeeded: the file of the document holds its text.
static void model_write_document(uint32_t name_index, bool is_in_place) {
    ModelName *name = &model.names[name_index];
    bool was_read_only = name->is_used && model.inodes[name->inode_index].is_read_only;
    if (!(is_in_place && name->is_used)) {
        uint32_t inode_index = model_new_inode();
        if (name->is_used) model_drop_link(name->inode_index);
        name->is_used = true;
        name->inode_index = inode_index;
        model.inodes[inode_index].link_count = 1;
        model.inodes[inode_index].is_read_only = was_read_only;
    }
    ModelInode *inode = &model.inodes[name->inode_index];
    inode->text = model.states[model.current_state].text;
    inode->encoding = model.encoding;
    inode->has_carriage_returns = model.has_carriage_returns;
    inode->file_bytes = model_encode(inode->text, inode->encoding);
    inode->version += 1;
    model.name_index = name_index;
    model.saved_state_id = model.states[model.current_state].id;
    model.is_missing = false;
    model.is_expected_present = true;
    model.expected_inode_index = name->inode_index;
    model.expected_version = inode->version;
}

enum struct SaveEnd : uint8_t {
    Saved,
    Cancelled,
    Reloaded,
};

// A save of the document to `name_index` has been asked for and the application is idle: answers
// the questions the model expects, in the order file_save finds their reasons, each at random.
static SaveEnd follow_save(uint32_t name_index, bool is_save_as) {
    bool may_overwrite = is_save_as;
    bool may_replace = false;
    bool may_rewrite = false;
    for (;;) {
        const ModelInode *inode = model_inode_of_name(name_index);
        bool is_expected = !is_save_as && inode != nullptr && model.is_expected_present &&
                           model.names[name_index].inode_index == model.expected_inode_index &&
                           inode->version == model.expected_version;
        bool is_changed = inode != nullptr && !is_expected;
        bool needs_rewrite = (inode != nullptr && inode->link_count > 1) || !model.is_directory_writable;
        const char *accepting_answer = nullptr;
        if (is_changed && !may_overwrite) {
            if (!asks(DocumentQuestion::ChangedOnDisk)) fail("expected the question about a changed file");
            uint32_t answer = random_below(4);
            if (answer == 1) {
                CHECK(run("answer Reload\nwait"));
                model.name_index = name_index;
                model_load_document();
                return SaveEnd::Reloaded;
            }
            may_overwrite = answer != 0;
            accepting_answer = "answer Overwrite\nwait";
        } else if (inode != nullptr && inode->is_read_only && !may_replace) {
            if (!asks(DocumentQuestion::ReadOnlyFile)) fail("expected the question about a read-only file");
            may_replace = random_below(4) != 0;
            accepting_answer = "answer Replace\nwait";
        } else if (needs_rewrite && !may_rewrite) {
            if (!asks(DocumentQuestion::InPlaceRewrite)) fail("expected the question about rewriting in place");
            may_rewrite = random_below(4) != 0;
            accepting_answer = "answer Rewrite in place\nwait";
        } else {
            if (app.question.is_open) fail("a question the model did not expect");
            model_write_document(name_index, needs_rewrite);
            return SaveEnd::Saved;
        }
        bool is_accepted = is_changed && !is_expected && accepting_answer[7] == 'O'
                               ? may_overwrite
                               : (accepting_answer[9] == 'p' ? may_replace : may_rewrite);
        if (!is_accepted) {
            CHECK(run(random_below(2) == 0 ? "answer Cancel\nwait" : "key Escape\nwait"));
            return SaveEnd::Cancelled;
        }
        CHECK(run(accepting_answer));
    }
}

static void step_save() {
    CHECK(run("key Command+S\nwait"));
    follow_save(model.name_index, false);
}

static void step_save_as() {
    // An existing file that no document shows, the own file, or a new one.
    static const char *const TARGETS[] = {"other.txt", "copy.txt", "third.txt"};
    const char *target = TARGETS[random_below(3)];
    if (random_below(5) == 0) target = model.names[model.name_index].name;
    uint32_t name_index = model_place_of_name(target);
    // A new file cannot be made in a directory that takes none, and the model stays out of that.
    if (!model.names[name_index].is_used && !model.is_directory_writable) return;
    StringBuilder script = string_builder_create(4096, &files.arena);
    string_builder_append(&script, string_literal("choose "));
    string_builder_append(&script, model_path(target));
    string_builder_append(&script, string_literal("\nkey Shift+Command+S\nwait"));
    string_builder_append_byte(&script, 0);
    CHECK(run((const char *)script.data));
    bool is_own_file = name_index == model.name_index;
    if (is_own_file && !model.names[name_index].is_used) {
        // The own file is gone: the save panel allowed whatever is there, and nothing is.
        model_write_document(name_index, false);
        if (app.question.is_open) fail("a question about a file that is gone");
        return;
    }
    follow_save(name_index, true);
}

// The window gets the focus, or the watch reports the directory: the document looks at its file.
static void step_focus() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = true;
    if (random_below(2) == 0) {
        event.kind = PlatformEventKind::DirectoryChange;
        event.watch_id = app.projects[app.active_project_index].watch_id;
    }
    app_run_frame(&app, &event, 1);
    CHECK(run("wait"));
    const ModelInode *inode = model_inode_of_name(model.name_index);
    if (inode == nullptr) {
        model.is_missing = true;
        return;
    }
    bool is_expected = model.is_expected_present &&
                       model.names[model.name_index].inode_index == model.expected_inode_index &&
                       inode->version == model.expected_version;
    if (is_expected) {
        model.is_missing = false;
    } else if (model.states[model.current_state].id == model.saved_state_id) {
        model_load_document();
    }
}

static void model_open_document() {
    const char *name = model.names[model.name_index].name;
    bool is_through_link = model.has_link && strcmp(model.link_target, name) == 0 && random_below(2) == 0;
    CHECK(app_open_path(&app, model_path(is_through_link ? "link" : name)) && run("wait"));
    model.is_open = true;
    model_load_document();
}

static void step_close_and_open() {
    CHECK(run("key Command+W\nwait"));
    bool is_unsaved = model.states[model.current_state].id != model.saved_state_id || model.is_missing;
    if (is_unsaved) {
        if (!asks(DocumentQuestion::CloseUnsaved)) fail("closing did not ask");
        uint32_t answer = random_below(3);
        if (answer == 2) {
            CHECK(run("answer Cancel\nwait"));
            return;
        }
        if (answer == 0) {
            CHECK(run("answer Save\nwait"));
            if (follow_save(model.name_index, false) != SaveEnd::Saved) return;
            CHECK(run("wait"));
        } else {
            CHECK(run("answer Discard\nwait"));
        }
    }
    model.is_open = false;
    model_check();
    if (!model.names[model.name_index].is_used) {
        if (!model.is_directory_writable) return;
        external_replace(model.name_index);
    }
    model_open_document();
}

static void step_external() {
    uint32_t name_index = model.name_index;
    const ModelName *name = &model.names[name_index];
    ModelInode *inode = model_inode_of_name(name_index);
    uint32_t link_name_index = model_find_name("second-name.txt");
    switch (random_below(8)) {
    case 0:
    case 1:
        if (inode != nullptr) external_rewrite_in_place(name_index);
        break;
    case 2:
        if (model.is_directory_writable) external_replace(name_index);
        break;
    case 3:
        if (model.is_directory_writable && inode != nullptr) external_remove(name_index);
        break;
    case 4:
        if (inode == nullptr) break;
        inode->is_read_only = !inode->is_read_only;
        set_file_read_only(name->name, inode->is_read_only);
        break;
    case 5:
        if (!model.is_directory_writable) break;
        if (link_name_index != INVALID_INDEX) {
            external_remove(link_name_index);
        } else if (inode != nullptr) {
            CHECK(link(test_c_string(model_path(name->name)), test_c_string(model_path("second-name.txt"))) == 0);
            model_add_name("second-name.txt", name->inode_index);
        }
        break;
    case 6:
        // A directory that takes no new files; the file of the document stays where it is.
        if (inode == nullptr && model.is_directory_writable) break;
        model.is_directory_writable = !model.is_directory_writable;
        CHECK(chmod(test_c_string(model.directory), model.is_directory_writable ? 0755 : 0555) == 0);
        break;
    default: break;
    }
}

static void run_session(uint64_t seed, uint32_t step_count) {
    uint64_t used_size = files.arena.used_size;
    random_state = seed * 0x9E3779B97F4A7C15ull + 1;
    model = {};
    model.next_state_id = 1;
    model.is_directory_writable = true;
    StringBuilder directory_name = string_builder_create(64, &files.arena);
    string_builder_append(&directory_name, string_literal("session-"));
    string_builder_append_uint64(&directory_name, seed);
    model.directory = path_join(files.directory, string_builder_string(&directory_name), &files.arena);
    CHECK(mkdir(test_c_string(model.directory), 0755) == 0);

    uint32_t inode_index = model_new_inode();
    model_fill_inode(&model.inodes[inode_index]);
    model.name_index = model_add_name("document.txt", inode_index);
    CHECK(write_whole_file(model_path("document.txt"), model.inodes[inode_index].file_bytes, true));
    uint32_t other_inode_index = model_new_inode();
    model_fill_inode(&model.inodes[other_inode_index]);
    model_add_name("other.txt", other_inode_index);
    CHECK(write_whole_file(model_path("other.txt"), model.inodes[other_inode_index].file_bytes, true));
    if (random_below(2) == 0) {
        model.has_link = true;
        snprintf(model.link_target, sizeof(model.link_target), "document.txt");
        CHECK(symlink("document.txt", test_c_string(model_path("link"))) == 0);
    }

    app_begin(900, 400, 1.0f, &model.directory, 1);
    // The watch reports a change a quarter of a second later, in the middle of some later step: the
    // session reports the directory itself instead (step_focus), so that every run is the same.
    platform_unwatch_directory(app.projects[app.active_project_index].watch_id);
    step_number = 0;
    model_open_document();
    model_check();
    for (uint32_t step = 0; step < step_count && test_failure_count == 0; step += 1) {
        step_number = step + 1;
        uint32_t choice = random_below(20);
        if (choice < 6) {
            step_type();
        } else if (choice < 8) {
            step_undo_or_redo(false);
        } else if (choice < 9) {
            step_undo_or_redo(true);
        } else if (choice < 12) {
            step_save();
        } else if (choice < 13) {
            step_save_as();
        } else if (choice < 16) {
            step_external();
        } else if (choice < 19) {
            step_focus();
        } else {
            step_close_and_open();
        }
        if (test_failure_count == 0) model_check();
    }
    if (test_failure_count > 0) fprintf(stderr, "session with seed %llu failed\n", (unsigned long long)seed);
    app_end();
    CHECK(chmod(test_c_string(model.directory), 0755) == 0);
    arena_rewind(&files.arena, used_size);
}

int main(int argument_count, char **arguments) {
    line_hash_set_secret(0x5EC2E7);
    test_files_begin(&files, 1ull << 30);

    // With arguments: <first seed> <session count> <steps>, to run other seeds than the fixed ones.
    uint64_t first_seed = argument_count > 1 ? strtoull(arguments[1], nullptr, 10) : 1;
    uint32_t session_count =
        argument_count > 2 ? (uint32_t)strtoul(arguments[2], nullptr, 10) : (memory_is_guarded() ? 6 : 40);
    uint32_t step_count = argument_count > 3 ? (uint32_t)strtoul(arguments[3], nullptr, 10) : 120;
    for (uint64_t seed = first_seed; seed < first_seed + session_count && test_failure_count == 0; seed += 1) {
        run_session(seed, step_count);
    }

    test_files_end(&files);
    return test_finish("app_core_saving_model");
}
