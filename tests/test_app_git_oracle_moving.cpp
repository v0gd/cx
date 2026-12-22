#include "test_app_git_oracle.h"

// git gc, git repack and git prune beside the editor while it reads the objects they move.

// Every object of the packs goes into a file of its own, and the packs go away.
static void history_objects_unpack(String directory) {
    git(directory, "mkdir ../packs && mv .git/objects/pack/*.pack ../packs/ && rm -f .git/objects/pack/* && "
                   "for pack in ../packs/*.pack; do git unpack-objects -q < $pack; done; rm -r ../packs");
}

// One file with a long history, every object in a file of its own.
static String history_repository_create(const char *name, uint32_t commit_count) {
    String directory = repository_create(name, "");
    git(directory, "git config gc.auto 0");
    git(directory,
        "awk -v count=%u 'BEGIN { for (c = 1; c <= count; c += 1) { data = \"\"; "
        "for (l = 0; l < 40; l += 1) data = data sprintf(\"line %%d of version %%d\\n\", l, (l %% 7 == c %% 7) ? c : 0); "
        "printf \"commit refs/heads/main\\nmark :%%d\\ncommitter Test Committer <committer@example.com> %%d +0000\\n"
        "data 7\\ncommit\\n\", c, 1700000000 + c; if (c > 1) printf \"from :%%d\\n\", c - 1; "
        "printf \"M 100644 inline history.txt\\ndata %%d\\n%%s\\n\", length(data), data } }' | git fast-import --quiet",
        commit_count);
    history_objects_unpack(directory);
    git(directory, "git reset -q --hard");
    return directory;
}

// git gc, git repack and git prune run beside the editor, which reads commits, trees and blobs of
// one base after the other meanwhile: every look gives the base and the text that the base has,
// whether the object is in its file, in a pack that is being written, or in one that is gone.
static void test_objects_move_while_read() {
    uint32_t commit_count = getenv("CX_SOAK") != nullptr ? 30000 : (uint32_t)test_git_scale(1000, 200);
    String directory = history_repository_create("history", commit_count);
    constexpr uint32_t REF_COUNT = 8;
    static String base_texts[REF_COUNT];
    for (uint32_t index = 0; index < REF_COUNT; index += 1) {
        git(directory, "git tag at-%u main~%u", index, index * (commit_count / 10) + 1);
        char revision[32];
        snprintf(revision, sizeof(revision), "at-%u", index);
        base_texts[index] = base_file_bytes(directory, revision, "history.txt");
    }
    write_file(directory, "history.txt", "line 0 of version 0\nrewritten\n");
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, "history.txt");
    const char *const commands[] = {
        "git gc -q --prune=now",
        "git repack -q -a -d -f --depth=50 --window=50",
        "git repack -q -a -d && git prune --expire=now && git prune-packed",
        "git gc -q --aggressive --prune=now",
    };
    for (const char *command : commands) {
        // Objects in files of their own again, some of them unreachable, for the command to move.
        history_objects_unpack(directory);
        git(directory,
            "for i in 1 2 3 4 5 6 7 8; do echo \"$i %s\" | git hash-object -w --stdin >/dev/null; "
            "git commit -q --allow-empty -m \"empty $i\"; done; rm -f ../moved",
            command);
        git(directory, "((%s; touch ../moved) >/dev/null 2>&1 &)", command);
        uint64_t start_nanoseconds = time_now_nanoseconds();
        uint32_t look_count = 0;
        bool is_over = false;
        while (!is_over && time_now_nanoseconds() - start_nanoseconds < 60000000000ull) {
            is_over = test_path_exists(test_path(&files, "moved"));
            uint32_t ref_index = look_count % REF_COUNT;
            char name[32];
            snprintf(name, sizeof(name), "at-%u", ref_index);
            CHECK(choose_base(project_index,
                              look_count % 3 == 0 ? ProjectGitBaseKind::MergeBase : ProjectGitBaseKind::RefTip,
                              GitRefKind::Tag, name));
            oracle_settle(project_index);
            bool is_right =
                base_commit_is(project_index, directory, name) && tab_hunks_are_exact(tab_index, base_texts[ref_index]);
            CHECK(is_right);
            if (!is_right) {
                String message = status_line_message(&app);
                printf("  look %u during `%s`: %.*s\n", look_count, command, (int)message.size, (const char *)message.data);
            }
            look_count += 1;
        }
        CHECK(is_over);
        printf("  %-62s %5.0f ms, %3u looks meanwhile\n", command,
               (double)(time_now_nanoseconds() - start_nanoseconds) / 1e6, look_count);
        const char *const paths[] = {"history.txt"};
        CHECK(oracle_project_is_expected(directory, ORACLE_HEAD, paths, 1));
    }
    app_end();
}

int main() {
    platform_test_silence_watches(true);
    project_git_tests_begin();
    test_objects_move_while_read();
    end_test("objects move while they are read");
    project_git_tests_end();
    return test_finish("app_git_oracle_moving");
}
