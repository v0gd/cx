#include "view/view_internal.h"

static uint64_t line_segment_count(uint64_t content_size) {
    return clamp<uint64_t>((content_size + SEGMENT_STRIDE - 1) / SEGMENT_STRIDE, 1, LINE_SEGMENT_LIMIT);
}

// `segment_index` may be the segment count, which gives the end of the last segment.
static uint64_t line_segment_start_offset(const Document *document, const LineRange *line_range, uint64_t segment_index) {
    if (segment_index == 0) return line_range->start_offset;
    uint64_t content_size = line_range->content_end_offset - line_range->start_offset;
    if (segment_index >= line_segment_count(content_size)) return line_range->content_end_offset;
    return document_utf8_step_start(document, line_range->start_offset + segment_index * SEGMENT_STRIDE);
}

static void segment_fill(const Document *document, uint64_t line, const LineRange *line_range, uint64_t segment_index,
                         uint64_t start_offset, uint8_t *buffer, ViewSegment *segment) {
    uint64_t content_size = line_range->content_end_offset - line_range->start_offset;
    segment->line = line;
    segment->line_range = *line_range;
    segment->start_offset = start_offset;
    segment->end_offset = line_segment_start_offset(document, line_range, segment_index + 1);
    segment->is_line_start = segment_index == 0;
    segment->is_line_end = segment_index + 1 >= line_segment_count(content_size);
    uint64_t size = segment->end_offset - segment->start_offset;
    ASSERT(size <= SEGMENT_SIZE_LIMIT);
    String contiguous = document_contiguous_bytes(document, start_offset);
    if (contiguous.size >= size) {
        segment->text = {contiguous.data, size};
    } else {
        document_read(document, start_offset, buffer, size);
        segment->text = {buffer, size};
    }
}

void view_segment_load(const Document *document, uint64_t offset, bool should_prefer_end, uint8_t *buffer,
                       ViewSegment *segment) {
    offset = minimum(offset, document->size);
    uint64_t line = document_line_at_offset(document, offset);
    LineRange line_range = document_line_range(document, line);
    offset = minimum(offset, line_range.content_end_offset);
    uint64_t content_size = line_range.content_end_offset - line_range.start_offset;
    uint64_t segment_count = line_segment_count(content_size);
    uint64_t segment_index = minimum((offset - line_range.start_offset) / SEGMENT_STRIDE, segment_count - 1);
    uint64_t start_offset = line_segment_start_offset(document, &line_range, segment_index);
    if (segment_index + 1 < segment_count) {
        // A segment starts up to three bytes before its nominal start.
        uint64_t next_start_offset = line_segment_start_offset(document, &line_range, segment_index + 1);
        if (offset >= next_start_offset) {
            segment_index += 1;
            start_offset = next_start_offset;
        }
    }
    if (should_prefer_end && segment_index > 0 && offset == start_offset) {
        segment_index -= 1;
        start_offset = line_segment_start_offset(document, &line_range, segment_index);
    }
    segment_fill(document, line, &line_range, segment_index, start_offset, buffer, segment);
}

static uint64_t segment_index_of(const ViewSegment *segment) {
    // Exact because a segment starts at most three bytes before its nominal start.
    return (segment->start_offset - segment->line_range.start_offset + SEGMENT_STRIDE - 1) / SEGMENT_STRIDE;
}

bool view_segment_load_previous(const Document *document, const ViewSegment *segment, uint8_t *buffer,
                                ViewSegment *previous) {
    if (segment->is_line_start) return false;
    uint64_t segment_index = segment_index_of(segment) - 1;
    LineRange line_range = segment->line_range;
    uint64_t line = segment->line;
    segment_fill(document, line, &line_range, segment_index, line_segment_start_offset(document, &line_range, segment_index),
                 buffer, previous);
    return true;
}

bool view_segment_load_next(const Document *document, const ViewSegment *segment, uint8_t *buffer, ViewSegment *next) {
    if (segment->is_line_end) return false;
    uint64_t segment_index = segment_index_of(segment) + 1;
    LineRange line_range = segment->line_range;
    uint64_t line = segment->line;
    segment_fill(document, line, &line_range, segment_index, segment->end_offset, buffer, next);
    return true;
}

uint64_t view_boundary_at_or_before(const Document *document, uint64_t offset) {
    offset = minimum(offset, document->size);
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    ViewSegment segment;
    view_segment_load(document, offset, false, buffer, &segment);
    if (offset >= segment.end_offset) return segment.end_offset;
    return segment.start_offset + cluster_start_at_or_before(segment.text, offset - segment.start_offset);
}

uint64_t view_boundary_at_or_behind(const Document *document, uint64_t offset) {
    offset = minimum(offset, document->size);
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    ViewSegment segment;
    view_segment_load(document, offset, false, buffer, &segment);
    // Inside a line terminator: the next boundary is the start of the next line.
    if (offset > segment.end_offset) return segment.line_range.end_offset;
    if (offset == segment.end_offset) return offset;
    uint64_t offset_in_segment = offset - segment.start_offset;
    uint64_t boundary = cluster_start_at_or_before(segment.text, offset_in_segment);
    if (boundary < offset_in_segment) {
        boundary += cluster_next(segment.text.data + boundary, segment.text.size - boundary).size;
    }
    return segment.start_offset + boundary;
}

uint64_t view_boundary_before(const Document *document, uint64_t offset) {
    if (offset == 0) return 0;
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    ViewSegment segment;
    view_segment_load(document, offset, true, buffer, &segment);
    if (offset <= segment.start_offset) {
        if (segment.line == 0) return 0;
        return document_line_range(document, segment.line - 1).content_end_offset;
    }
    uint64_t offset_in_segment = minimum(offset, segment.end_offset) - segment.start_offset;
    return segment.start_offset + cluster_start_before(segment.text, offset_in_segment);
}

uint64_t view_boundary_behind(const Document *document, uint64_t offset) {
    if (offset >= document->size) return document->size;
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    ViewSegment segment;
    view_segment_load(document, offset, false, buffer, &segment);
    if (offset >= segment.end_offset) return segment.line_range.end_offset;
    uint64_t offset_in_segment = offset - segment.start_offset;
    return offset + cluster_next(segment.text.data + offset_in_segment, segment.text.size - offset_in_segment).size;
}

// The runs of clusters of one class in the first bytes of a text.
struct RunScan {
    bool has_word;                   // a run that is not whitespace
    uint64_t word_start_offset;      // of the last such run
    CodePointClass word_class;
    bool has_cluster;
    uint64_t last_run_start_offset;
    CodePointClass last_run_class;
};

// One pass forward, so that no step back has to find a cluster start on its own: that would cost
// O(size) per step inside a long run of combining marks or joiners.
static RunScan text_scan_runs(String text, uint64_t size) {
    RunScan scan = {};
    uint64_t offset = 0;
    while (offset < size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        CodePointClass cluster_class_here = cluster_class(cluster);
        if (!scan.has_cluster || cluster_class_here != scan.last_run_class) {
            scan.has_cluster = true;
            scan.last_run_start_offset = offset;
            scan.last_run_class = cluster_class_here;
            if (cluster_class_here != CodePointClass::Whitespace) {
                scan.has_word = true;
                scan.word_start_offset = offset;
                scan.word_class = cluster_class_here;
            }
        }
        offset += cluster.size;
    }
    return scan;
}

// The start of the run of class `run_class` that ends at `offset`, which lies in `segment` and
// behind its start; `offset` itself when no such cluster ends there. The run is followed into the
// segment before `segment` when `should_follow`.
static uint64_t run_start_before(const Document *document, const ViewSegment *segment, uint64_t offset,
                                 CodePointClass run_class, bool should_follow) {
    RunScan scan = text_scan_runs(segment->text, offset - segment->start_offset);
    if (!scan.has_cluster || scan.last_run_class != run_class) return offset;
    if (scan.last_run_start_offset > 0 || segment->is_line_start || !should_follow) {
        return segment->start_offset + scan.last_run_start_offset;
    }
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    ViewSegment previous;
    view_segment_load_previous(document, segment, buffer, &previous);
    RunScan previous_scan = text_scan_runs(previous.text, previous.text.size);
    if (!previous_scan.has_cluster || previous_scan.last_run_class != run_class) return segment->start_offset;
    return previous.start_offset + previous_scan.last_run_start_offset;
}

uint64_t view_word_start_before(const Document *document, uint64_t offset) {
    offset = minimum(offset, document->size);
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    ViewSegment segment;
    view_segment_load(document, offset, true, buffer, &segment);
    if (offset <= segment.start_offset) {
        if (segment.line == 0) return 0;
        offset = document_line_range(document, segment.line - 1).content_end_offset;
        view_segment_load(document, offset, true, buffer, &segment);
    }
    offset = minimum(offset, segment.end_offset);
    RunScan scan = text_scan_runs(segment.text, offset - segment.start_offset);
    if (scan.has_word && (scan.word_start_offset > 0 || segment.is_line_start)) {
        return segment.start_offset + scan.word_start_offset;
    }
    if (segment.is_line_start) return segment.start_offset;
    uint8_t previous_buffer[SEGMENT_SIZE_LIMIT];
    ViewSegment previous;
    view_segment_load_previous(document, &segment, previous_buffer, &previous);
    RunScan previous_scan = text_scan_runs(previous.text, previous.text.size);
    if (scan.has_word) {
        bool is_continued = previous_scan.has_cluster && previous_scan.last_run_class == scan.word_class;
        return is_continued ? previous.start_offset + previous_scan.last_run_start_offset : segment.start_offset;
    }
    return previous.start_offset + (previous_scan.has_word ? previous_scan.word_start_offset : 0);
}

// From `offset`, which lies in `segment`: skips whitespace unless `is_in_word`, then the clusters of
// one class (`word_class` when `is_in_word`), through `segment` and the segment behind it.
// `buffer` is the one `segment` was loaded with.
static uint64_t word_end_from(const Document *document, const ViewSegment *segment, uint8_t *buffer, uint64_t offset,
                              bool is_in_word, CodePointClass word_class) {
    ViewSegment current = *segment;
    for (uint32_t segment_count = 1;; segment_count += 1) {
        String text = current.text;
        uint64_t offset_in_segment = offset - current.start_offset;
        while (offset_in_segment < text.size) {
            Cluster cluster = cluster_next(text.data + offset_in_segment, text.size - offset_in_segment);
            CodePointClass cluster_class_here = cluster_class(cluster);
            if (!is_in_word) {
                if (cluster_class_here != CodePointClass::Whitespace) {
                    is_in_word = true;
                    word_class = cluster_class_here;
                }
            } else if (cluster_class_here != word_class) {
                return current.start_offset + offset_in_segment;
            }
            offset_in_segment += cluster.size;
        }
        ViewSegment next;
        if (segment_count == 2 || !view_segment_load_next(document, &current, buffer, &next)) return current.end_offset;
        current = next;
        offset = current.start_offset;
    }
}

uint64_t view_word_end_behind(const Document *document, uint64_t offset) {
    offset = minimum(offset, document->size);
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    ViewSegment segment;
    view_segment_load(document, offset, false, buffer, &segment);
    if (offset >= segment.end_offset) {
        if (segment.line_range.end_offset == segment.line_range.content_end_offset) return segment.end_offset;
        offset = segment.line_range.end_offset;
        view_segment_load(document, offset, false, buffer, &segment);
    }
    return word_end_from(document, &segment, buffer, offset, false, CodePointClass::Whitespace);
}

void view_word_range(const Document *document, uint64_t offset, uint64_t *start_offset, uint64_t *end_offset) {
    offset = minimum(offset, document->size);
    *start_offset = offset;
    *end_offset = offset;
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    ViewSegment segment;
    view_segment_load(document, offset, false, buffer, &segment);
    bool is_at_segment_start = offset == segment.start_offset;
    if (offset < segment.end_offset) {
        uint64_t offset_in_segment = offset - segment.start_offset;
        Cluster cluster = cluster_next(segment.text.data + offset_in_segment, segment.text.size - offset_in_segment);
        CodePointClass class_behind = cluster_class(cluster);
        if (class_behind != CodePointClass::Whitespace) {
            if (!is_at_segment_start) {
                *start_offset = run_start_before(document, &segment, offset, class_behind, true);
            } else if (!segment.is_line_start) {
                view_segment_load(document, offset, true, buffer, &segment);
                *start_offset = run_start_before(document, &segment, offset, class_behind, false);
                view_segment_load(document, offset, false, buffer, &segment);
            }
            *end_offset = word_end_from(document, &segment, buffer, offset, true, class_behind);
            return;
        }
    }
    view_segment_load(document, offset, true, buffer, &segment);
    if (offset <= segment.start_offset || offset > segment.end_offset) return;
    RunScan scan = text_scan_runs(segment.text, offset - segment.start_offset);
    if (scan.last_run_class == CodePointClass::Whitespace) return;
    *start_offset = run_start_before(document, &segment, offset, scan.last_run_class, !is_at_segment_start);
}
