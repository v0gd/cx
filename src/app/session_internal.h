#pragma once

#include "app/session.h"
#include "app/status_line.h"

// What the files of the session share.

// The path of the session file, in `arena`. Creates the user's state directory when it is missing.
FileResult session_file_path(Arena *arena, String *path);
// Writes `text`, followed by the words for `result` unless it is Ok, to the status line.
void session_report(App *app, MessageKind kind, String text, FileResult result);
// What the session keeps, as the application is now, with every string copied into `arena`.
// False, with the arena as it was, when the arena is full.
// O(projects + tabs + size of their paths and texts).
bool session_content_gather(App *app, Arena *arena, SessionContent *content);

// Reads the session file and opens what it names (session.h, "Restoring").
void session_restore(App *app);
// Opens tabs that are still waiting and gives the tabs whose documents have loaded their positions.
void session_update_restore(App *app);
// The order in which the tabs of Session.restore_content are opened (session.h, "Restoring"): the
// tab in restore_content.tabs that is opened as number `order_position`, and the number of the tab
// `tab_position`. A tab waits to be opened while its number is at least Session.restore_next_tab.
uint32_t session_restore_tab_position(const Session *session, uint32_t order_position);
uint32_t session_restore_order_position(const Session *session, uint32_t tab_position);
// Keeps the name of the file `path` for the message of the restore when `name` holds none yet
// (Session.restore_missing_file_name, restore_unloadable_file_name).
void session_keep_reported_name(uint8_t *name, uint32_t *name_size, String path);

// The two jobs of a start (app/session.h): session_begin_start starts the first, whose result
// starts the second.
void session_begin_start(App *app);
void session_execute_owner(Job *job);
void session_handle_owner(App *app, uint32_t job_index);
void session_execute_start(Job *job);
void session_handle_start(App *app, uint32_t job_index);
// Takes the answer to the question about an unfinished rewrite or about the recovery file of an
// unsaved document, asks about the next one, and goes on with the restore that runs.
void session_update_recoveries(App *app);
// The job that reads the recovery file the user chose to restore.
void session_execute_load_recovery(Job *job);
void session_handle_load_recovery(App *app, uint32_t job_index);
// Destroys what a restore that did not end holds.
void session_destroy_restore(App *app);
