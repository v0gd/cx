#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "text/document.h"

// Line hashes are what the diff compares. The hash of a line covers its content without the
// terminator ("\n" or "\r\n"), so files that differ only in line endings compare equal line by line.
// Equal content gives equal hashes no matter how the bytes are split into pieces or how long the
// line is; lines of any size are hashed in constant memory.

uint64_t line_hash(String line_content);

// Appends one hash per line of `text` (text with n '\n' bytes has n + 1 lines).
// Returns false, with `hashes` holding the lines hashed so far, when `hashes` is full.
bool line_hashes_of_text(String text, Array<uint64_t> *hashes);
bool line_hashes_of_snapshot(const DocumentSnapshot *snapshot, Array<uint64_t> *hashes);

// The hash of one line of a live document: O(log pieces + line size).
uint64_t line_hash_of_document_line(const Document *document, uint64_t line);
