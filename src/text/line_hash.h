#pragma once

#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"
#include "text/document.h"

// Line hashes are what the diff compares. The hash of a line covers its content without the line
// terminator ("\n" or "\r\n"), so texts that differ only in line terminators compare equal line by
// line. Equal content gives equal hashes no matter how the bytes are split into pieces or how long
// the line is; lines of any size are hashed in constant memory.
//
// Hashes are keyed: every constant that is multiplied with input is derived from the secret, so no
// input block can cancel what precedes it and nobody can prepare two lines with equal hashes. They
// are comparable only under one secret and are never stored.

// The application calls this once at startup with random bits, before any thread hashes a line.
// Tests pass a fixed value. Without a call the secret is 0.
void line_hash_set_secret(uint64_t secret);

uint64_t line_hash(String line_content);

// Appends one hash per line of `text` (text with n '\n' bytes has n + 1 lines): O(text.size).
// Returns false, with `hashes` holding the lines hashed so far, when `hashes` is full or the job
// was cancelled. The bytes hashed are added to control->done_size; `control` may be null.
bool text_hash_lines(String text, Array<uint64_t> *hashes, JobControl *control);
bool document_snapshot_hash_lines(const DocumentSnapshot *snapshot, Array<uint64_t> *hashes, JobControl *control);

// The hash of one line of a document: O(log pieces + line size).
uint64_t document_hash_line(const Document *document, uint64_t line);
