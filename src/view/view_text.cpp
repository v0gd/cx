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

// The segment of a line that contains `offset`, which lies in the line, by the rule of view_segment_load.
static void segment_load_in_line(const Document *document, uint64_t line, const LineRange *line_range, uint64_t offset,
                                 bool should_prefer_end, uint8_t *buffer, ViewSegment *segment) {
    offset = minimum(offset, line_range->content_end_offset);
    uint64_t content_size = line_range->content_end_offset - line_range->start_offset;
    uint64_t segment_count = line_segment_count(content_size);
    uint64_t segment_index = minimum((offset - line_range->start_offset) / SEGMENT_STRIDE, segment_count - 1);
    uint64_t start_offset = line_segment_start_offset(document, line_range, segment_index);
    if (segment_index + 1 < segment_count) {
        // A segment starts up to three bytes before its nominal start.
        uint64_t next_start_offset = line_segment_start_offset(document, line_range, segment_index + 1);
        if (offset >= next_start_offset) {
            segment_index += 1;
            start_offset = next_start_offset;
        }
    }
    if (should_prefer_end && segment_index > 0 && offset == start_offset) {
        segment_index -= 1;
        start_offset = line_segment_start_offset(document, line_range, segment_index);
    }
    segment_fill(document, line, line_range, segment_index, start_offset, buffer, segment);
}

void view_segment_load(const Document *document, uint64_t offset, bool should_prefer_end, uint8_t *buffer,
                       ViewSegment *segment) {
    offset = minimum(offset, document->size);
    uint64_t line = document_line_at_offset(document, offset);
    LineRange line_range = document_line_range(document, line);
    segment_load_in_line(document, line, &line_range, offset, should_prefer_end, buffer, segment);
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

void segment_scan_load(SegmentScan *scan, const Document *document, uint64_t offset, bool should_prefer_end) {
    offset = minimum(offset, document->size);
    bool is_in_line = false;
    if (scan->is_set) {
        const ViewSegment *segment = &scan->segment;
        const LineRange *line_range = &segment->line_range;
        is_in_line = offset >= line_range->start_offset &&
                     (offset < line_range->end_offset || line_range->end_offset == line_range->content_end_offset);
        uint64_t content_offset = minimum(offset, line_range->content_end_offset);
        bool is_at_start = content_offset == segment->start_offset && (!should_prefer_end || segment->is_line_start);
        bool is_at_end = content_offset == segment->end_offset && (should_prefer_end || segment->is_line_end);
        bool is_inside = content_offset > segment->start_offset && content_offset < segment->end_offset;
        if (is_in_line && (is_at_start || is_at_end || is_inside)) return;
    }
    if (is_in_line) {
        uint64_t line = scan->segment.line;
        LineRange line_range = scan->segment.line_range;
        segment_load_in_line(document, line, &line_range, offset, should_prefer_end, scan->buffer, &scan->segment);
    } else {
        view_segment_load(document, offset, should_prefer_end, scan->buffer, &scan->segment);
    }
    scan->is_set = true;
    scan->boundary_offset = 0;
    scan->runs_size = 0;
    scan->runs = {};
    scan->has_previous_runs = false;
    scan->has_word_end = false;
}

// How far back a cluster start is looked for before the walk from a boundary that is known, and how
// far the runs in front of an offset are followed back before the walk from the segment start.
constexpr uint64_t BOUNDARY_LOOKBEHIND_LIMIT = 64;
constexpr uint64_t RUN_LOOKBEHIND_LIMIT = 256;

// The largest cluster boundary of the segment of the scan at or before `offset_in_segment`, which
// is below the size of its text.
static uint64_t segment_scan_cluster_start(SegmentScan *scan, uint64_t offset_in_segment, ViewWork *work) {
    String text = scan->segment.text;
    uint64_t known_offset = scan->boundary_offset <= offset_in_segment ? scan->boundary_offset : 0;
    if (known_offset == offset_in_segment) return known_offset;
    uint64_t start = INVALID_OFFSET;
    for (uint64_t limit = BOUNDARY_LOOKBEHIND_LIMIT;
         start == INVALID_OFFSET && limit <= 8 * BOUNDARY_LOOKBEHIND_LIMIT && offset_in_segment - known_offset > limit / 8;
         limit *= 8) {
        start = cluster_certain_start_at_or_before(text, offset_in_segment, limit);
        uint64_t looked_size = start == INVALID_OFFSET ? limit : offset_in_segment - start + 1;
        view_work_spend(work, looked_size * VIEW_WORK_PER_WALKED_OTHER_BYTE);
    }
    if (start == INVALID_OFFSET || start < known_offset) start = known_offset;
    while (start < offset_in_segment && !work->is_exhausted) {
        Cluster cluster = cluster_next(text.data + start, text.size - start);
        if (start + cluster.size > offset_in_segment) break;
        start += cluster.size;
        view_work_spend_cluster(work, cluster);
    }
    scan->boundary_offset = start;
    return start;
}

uint64_t segment_scan_boundary_at_or_before(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work) {
    offset = minimum(offset, document->size);
    segment_scan_load(scan, document, offset, false);
    const ViewSegment *segment = &scan->segment;
    if (offset >= segment->end_offset) return segment->end_offset;
    return segment->start_offset + segment_scan_cluster_start(scan, offset - segment->start_offset, work);
}

uint64_t segment_scan_boundary_at_or_behind(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work) {
    offset = minimum(offset, document->size);
    segment_scan_load(scan, document, offset, false);
    const ViewSegment *segment = &scan->segment;
    // Inside a line terminator: the next boundary is the start of the next line.
    if (offset > segment->end_offset) return segment->line_range.end_offset;
    if (offset == segment->end_offset) return offset;
    uint64_t offset_in_segment = offset - segment->start_offset;
    uint64_t boundary = segment_scan_cluster_start(scan, offset_in_segment, work);
    if (boundary < offset_in_segment) {
        boundary += cluster_next(segment->text.data + boundary, segment->text.size - boundary).size;
    }
    return segment->start_offset + boundary;
}

uint64_t segment_scan_boundary_before(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work) {
    if (offset == 0) return 0;
    segment_scan_load(scan, document, offset, true);
    const ViewSegment *segment = &scan->segment;
    if (offset <= segment->start_offset) {
        if (segment->line == 0) return 0;
        return document_line_range(document, segment->line - 1).content_end_offset;
    }
    uint64_t offset_in_segment = minimum(offset, segment->end_offset) - segment->start_offset;
    return segment->start_offset + segment_scan_cluster_start(scan, offset_in_segment - 1, work);
}

uint64_t segment_scan_boundary_behind(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work) {
    if (offset >= document->size) return document->size;
    segment_scan_load(scan, document, offset, false);
    const ViewSegment *segment = &scan->segment;
    if (offset >= segment->end_offset) return segment->line_range.end_offset;
    uint64_t offset_in_segment = offset - segment->start_offset;
    Cluster cluster = cluster_next(segment->text.data + offset_in_segment, segment->text.size - offset_in_segment);
    view_work_spend_cluster(work, cluster);
    return offset + cluster.size;
}

// Goes on with a pass over the clusters of `text` from `start_offset`, up to which `runs` holds
// what the pass found, to `size`. One pass forward needs no step back to find a cluster start.
static void text_scan_runs(String text, uint64_t start_offset, uint64_t size, ViewWork *work, RunScan *runs) {
    uint64_t offset = start_offset;
    while (offset < size && !work->is_exhausted) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        CodePointClass cluster_class_here = cluster_class(cluster);
        if (!runs->has_cluster || cluster_class_here != runs->last_run_class) {
            runs->has_cluster = true;
            runs->last_run_start_offset = offset;
            runs->last_run_class = cluster_class_here;
            if (cluster_class_here != CodePointClass::Whitespace) {
                runs->has_word = true;
                runs->word_start_offset = offset;
                runs->word_class = cluster_class_here;
            }
        }
        offset += cluster.size;
        view_work_spend_cluster(work, cluster);
    }
}

// The runs in the first `size` bytes of `text`, which end at a cluster boundary, found by stepping
// back from there cluster by cluster: what a caret in ordinary text needs costs the word in front
// of it and not the segment. False when the text does not tell within RUN_LOOKBEHIND_LIMIT bytes
// where the runs start, as inside a long word or a long run of combining marks or joiners.
static bool text_scan_runs_backward(String text, uint64_t size, ViewWork *work, RunScan *runs) {
    *runs = {};
    uint64_t offset = size;
    while (offset > 0) {
        if (size - offset > RUN_LOOKBEHIND_LIMIT || work->is_exhausted) return false;
        uint64_t start = cluster_certain_start_at_or_before(text, offset - 1, BOUNDARY_LOOKBEHIND_LIMIT);
        if (start == INVALID_OFFSET) {
            view_work_spend(work, BOUNDARY_LOOKBEHIND_LIMIT * VIEW_WORK_PER_WALKED_OTHER_BYTE);
            return false;
        }
        view_work_spend(work, (offset - start) * VIEW_WORK_PER_WALKED_OTHER_BYTE);
        Cluster cluster = cluster_next(text.data + start, text.size - start);
        while (start + cluster.size < offset) {
            start += cluster.size;
            cluster = cluster_next(text.data + start, text.size - start);
        }
        CodePointClass cluster_class_here = cluster_class(cluster);
        if (!runs->has_cluster) {
            runs->has_cluster = true;
            runs->last_run_class = cluster_class_here;
            runs->last_run_start_offset = start;
        }
        if (!runs->has_word) {
            if (cluster_class_here != CodePointClass::Whitespace) {
                runs->has_word = true;
                runs->word_class = cluster_class_here;
                runs->word_start_offset = start;
            } else {
                runs->last_run_start_offset = start;
            }
        } else if (cluster_class_here == runs->word_class) {
            runs->word_start_offset = start;
        } else {
            break;
        }
        offset = start;
    }
    if (runs->has_word && runs->last_run_class != CodePointClass::Whitespace) {
        runs->last_run_start_offset = runs->word_start_offset;
    }
    return true;
}

// The runs in the first `size` bytes of the segment of the scan, which end at a cluster boundary.
static RunScan segment_scan_runs(SegmentScan *scan, uint64_t size, ViewWork *work) {
    String text = scan->segment.text;
    bool is_pass_near = scan->runs_size > 0 && size >= scan->runs_size && size - scan->runs_size <= RUN_LOOKBEHIND_LIMIT;
    RunScan runs;
    if (!is_pass_near && text_scan_runs_backward(text, size, work, &runs)) return runs;
    if (size < scan->runs_size) {
        scan->runs_size = 0;
        scan->runs = {};
    }
    text_scan_runs(text, scan->runs_size, size, work, &scan->runs);
    scan->runs_size = size;
    return scan->runs;
}

// The runs in the segment before the segment of the scan, which is not the first of its line, and
// where that segment starts.
static RunScan segment_scan_previous_runs(SegmentScan *scan, const Document *document, ViewWork *work,
                                          uint64_t *previous_start_offset) {
    if (!scan->has_previous_runs) {
        uint8_t buffer[SEGMENT_SIZE_LIMIT];
        ViewSegment previous;
        view_segment_load_previous(document, &scan->segment, buffer, &previous);
        if (!text_scan_runs_backward(previous.text, previous.text.size, work, &scan->previous_runs)) {
            scan->previous_runs = {};
            text_scan_runs(previous.text, 0, previous.text.size, work, &scan->previous_runs);
        }
        scan->has_previous_runs = true;
        scan->previous_start_offset = previous.start_offset;
    }
    *previous_start_offset = scan->previous_start_offset;
    return scan->previous_runs;
}

// The start of the run of class `run_class` that ends at `offset`, which lies in the segment of
// the scan and behind its start; `offset` itself when no such cluster ends there. The run is
// followed into the segment before when `should_follow`.
static uint64_t segment_scan_run_start_before(SegmentScan *scan, const Document *document, uint64_t offset,
                                              CodePointClass run_class, bool should_follow, ViewWork *work) {
    const ViewSegment *segment = &scan->segment;
    RunScan runs = segment_scan_runs(scan, offset - segment->start_offset, work);
    if (!runs.has_cluster || runs.last_run_class != run_class) return offset;
    if (runs.last_run_start_offset > 0 || segment->is_line_start || !should_follow) {
        return segment->start_offset + runs.last_run_start_offset;
    }
    uint64_t previous_start_offset = 0;
    RunScan previous_runs = segment_scan_previous_runs(scan, document, work, &previous_start_offset);
    if (!previous_runs.has_cluster || previous_runs.last_run_class != run_class) return segment->start_offset;
    return previous_start_offset + previous_runs.last_run_start_offset;
}

uint64_t segment_scan_word_start_before(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work) {
    offset = minimum(offset, document->size);
    segment_scan_load(scan, document, offset, true);
    if (offset <= scan->segment.start_offset) {
        if (scan->segment.line == 0) return 0;
        offset = document_line_range(document, scan->segment.line - 1).content_end_offset;
        segment_scan_load(scan, document, offset, true);
    }
    const ViewSegment *segment = &scan->segment;
    offset = minimum(offset, segment->end_offset);
    RunScan runs = segment_scan_runs(scan, offset - segment->start_offset, work);
    if (runs.has_word && (runs.word_start_offset > 0 || segment->is_line_start)) {
        return segment->start_offset + runs.word_start_offset;
    }
    if (segment->is_line_start) return segment->start_offset;
    uint64_t previous_start_offset = 0;
    RunScan previous_runs = segment_scan_previous_runs(scan, document, work, &previous_start_offset);
    if (runs.has_word) {
        bool is_continued = previous_runs.has_cluster && previous_runs.last_run_class == runs.word_class;
        return is_continued ? previous_start_offset + previous_runs.last_run_start_offset : segment->start_offset;
    }
    return previous_start_offset + (previous_runs.has_word ? previous_runs.word_start_offset : 0);
}

// From `offset`, which lies in the segment of the scan: skips whitespace unless `is_in_word`, then
// the clusters of one class (`word_class` when `is_in_word`), through the segment and the one
// behind it.
static uint64_t segment_scan_word_end_from(SegmentScan *scan, const Document *document, uint64_t offset, bool is_in_word,
                                           CodePointClass word_class, ViewWork *work) {
    // Every boundary between the start of a walk and its end comes to the same end.
    if (scan->has_word_end && offset < scan->word_end_offset &&
        offset >= (is_in_word ? scan->word_end_word_start_offset : scan->word_end_from_offset)) {
        return scan->word_end_offset;
    }
    uint64_t from_offset = offset;
    uint64_t word_start_offset = is_in_word ? offset : INVALID_OFFSET;
    uint64_t end_offset = INVALID_OFFSET;
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    ViewSegment current = scan->segment;
    for (uint32_t segment_count = 1; end_offset == INVALID_OFFSET; segment_count += 1) {
        String text = current.text;
        uint64_t offset_in_segment = offset - current.start_offset;
        while (offset_in_segment < text.size && end_offset == INVALID_OFFSET) {
            if (work->is_exhausted) return from_offset;
            Cluster cluster = cluster_next(text.data + offset_in_segment, text.size - offset_in_segment);
            CodePointClass cluster_class_here = cluster_class(cluster);
            view_work_spend_cluster(work, cluster);
            if (!is_in_word) {
                if (cluster_class_here != CodePointClass::Whitespace) {
                    is_in_word = true;
                    word_class = cluster_class_here;
                    word_start_offset = current.start_offset + offset_in_segment;
                }
            } else if (cluster_class_here != word_class) {
                end_offset = current.start_offset + offset_in_segment;
                break;
            }
            offset_in_segment += cluster.size;
        }
        if (end_offset != INVALID_OFFSET) break;
        ViewSegment next;
        if (segment_count == 2 || !view_segment_load_next(document, &current, buffer, &next)) {
            end_offset = current.end_offset;
            break;
        }
        current = next;
        offset = current.start_offset;
    }
    scan->has_word_end = true;
    scan->word_end_from_offset = from_offset;
    scan->word_end_word_start_offset = minimum(word_start_offset, end_offset);
    scan->word_end_offset = end_offset;
    return end_offset;
}

uint64_t segment_scan_word_end_behind(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work) {
    offset = minimum(offset, document->size);
    segment_scan_load(scan, document, offset, false);
    if (offset >= scan->segment.end_offset) {
        const LineRange *line_range = &scan->segment.line_range;
        if (line_range->end_offset == line_range->content_end_offset) return scan->segment.end_offset;
        offset = line_range->end_offset;
        segment_scan_load(scan, document, offset, false);
    }
    return segment_scan_word_end_from(scan, document, offset, false, CodePointClass::Whitespace, work);
}

void segment_scan_word_range(SegmentScan *scan, const Document *document, uint64_t offset, ViewWork *work,
                             uint64_t *start_offset, uint64_t *end_offset) {
    offset = minimum(offset, document->size);
    *start_offset = offset;
    *end_offset = offset;
    segment_scan_load(scan, document, offset, false);
    const ViewSegment *segment = &scan->segment;
    bool is_at_segment_start = offset == segment->start_offset;
    if (offset < segment->end_offset) {
        uint64_t offset_in_segment = offset - segment->start_offset;
        Cluster cluster = cluster_next(segment->text.data + offset_in_segment, segment->text.size - offset_in_segment);
        CodePointClass class_behind = cluster_class(cluster);
        if (class_behind != CodePointClass::Whitespace) {
            if (!is_at_segment_start) {
                *start_offset = segment_scan_run_start_before(scan, document, offset, class_behind, true, work);
            } else if (!segment->is_line_start) {
                segment_scan_load(scan, document, offset, true);
                *start_offset = segment_scan_run_start_before(scan, document, offset, class_behind, false, work);
                segment_scan_load(scan, document, offset, false);
            }
            *end_offset = segment_scan_word_end_from(scan, document, offset, true, class_behind, work);
            return;
        }
    }
    segment_scan_load(scan, document, offset, true);
    if (offset <= segment->start_offset || offset > segment->end_offset) return;
    RunScan runs = segment_scan_runs(scan, offset - segment->start_offset, work);
    if (runs.last_run_class == CodePointClass::Whitespace) return;
    *start_offset = segment_scan_run_start_before(scan, document, offset, runs.last_run_class, !is_at_segment_start, work);
}

bool view_offset_is_near_certain_start(const Document *document, uint64_t offset) {
    // Longer than the lookbehind and the UTF-8 sequence it starts from, so that a start that is
    // found does not lie at the start of the bytes read, where it would only seem certain.
    constexpr uint64_t SIZE_BEFORE = BOUNDARY_LOOKBEHIND_LIMIT + 8;
    constexpr uint64_t SIZE_BEHIND = 4;
    offset = minimum(offset, document->size);
    uint64_t start_offset = offset - minimum(offset, SIZE_BEFORE);
    uint64_t end_offset = minimum(offset + SIZE_BEHIND, document->size);
    uint8_t bytes[SIZE_BEFORE + SIZE_BEHIND];
    document_read(document, start_offset, bytes, end_offset - start_offset);
    String text = {bytes, end_offset - start_offset};
    return cluster_certain_start_at_or_before(text, offset - start_offset, BOUNDARY_LOOKBEHIND_LIMIT) != INVALID_OFFSET;
}

uint64_t view_boundary_at_or_before(const Document *document, uint64_t offset) {
    SegmentScan scan;
    scan.is_set = false;
    ViewWork work = {UINT64_MAX, false};
    return segment_scan_boundary_at_or_before(&scan, document, offset, &work);
}

uint64_t view_boundary_at_or_behind(const Document *document, uint64_t offset) {
    SegmentScan scan;
    scan.is_set = false;
    ViewWork work = {UINT64_MAX, false};
    return segment_scan_boundary_at_or_behind(&scan, document, offset, &work);
}

void view_word_range(const Document *document, uint64_t offset, uint64_t *start_offset, uint64_t *end_offset) {
    SegmentScan scan;
    scan.is_set = false;
    ViewWork work = {UINT64_MAX, false};
    segment_scan_word_range(&scan, document, offset, &work, start_offset, end_offset);
}
