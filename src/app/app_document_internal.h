#pragma once

#include "app/app_document.h"

// What the files of the document table share: app_document.cpp (the table, loading, syntax),
// app_document_save.cpp (saving and what it asks) and app_document_reload.cpp (changes on disk).

// A message that names the document: `prefix`, its name, `suffix`.
void app_document_report(App *app, MessageKind kind, String prefix, uint32_t document_index, String suffix);
// Frees the entry when it is closing and no job reads it any more.
void app_document_finish_closing(App *app, uint32_t document_index);
// Destroys a Document and its FileContent that nobody uses any more, in a job where one is free,
// and leaves both zero-filled.
void app_document_dispose(App *app, Document *document, FileContent *content);
// Makes `document` and `content` the document of the entry: what the file is like, language,
// syntax states, indentation. The entry held none, or its old one was moved out.
void app_document_install(App *app, uint32_t document_index, Document *document, FileContent *content,
                          IndentationStyle indentation);
// The document has been saved to another file: it takes that path and the language that goes with it.
void app_document_set_path(App *app, uint32_t document_index, String resolved_path);
// The load job of a loaded entry has finished: a reload. After Ok the result owns a Document and
// a FileContent, which this function takes or destroys.
void app_document_handle_reload_result(App *app, uint32_t document_index, DocumentLoadResult *result);
void app_document_handle_check_job(App *app, uint32_t job_index);
// After a save: reloads a document that has no room left for edits, unless it is unsaved again.
void app_document_reload_for_room(App *app, uint32_t document_index);
void app_document_handle_load_job(App *app, uint32_t job_index);
void app_document_handle_save_job(App *app, uint32_t job_index);
