#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/base.h"
#include "base/memory.h"
#include "base/string.h"

// What a file must hold after edits, said without any code of the editor: the bytes of the file as
// it was (read from a copy the test keeps) and the bytes that were typed, as a list of runs that
// every edit cuts and splices by a walk from its start. Comparing reads both sides in blocks, so a
// file of many gigabytes is compared in a few megabytes of memory.

struct HugeModelRun {
    uint64_t offset;   // in the file as it was, or in HugeModel.typed
    uint64_t size;
    bool is_typed;
};

constexpr uint64_t HUGE_MODEL_RUN_LIMIT = 1ull << 16;
constexpr uint64_t HUGE_MODEL_TYPED_SIZE_LIMIT = 256ull << 20;
constexpr uint64_t HUGE_MODEL_BLOCK_SIZE = 1ull << 20;

struct HugeModel {
    int32_t descriptor;   // the file as it was
    Array<HugeModelRun> runs;
    Array<HugeModelRun> kept_runs;   // what huge_model_keep kept, for huge_model_restore
    uint64_t kept_size;
    uint8_t *typed;
    uint64_t typed_size;
    uint64_t size;
};

static inline bool huge_model_open(HugeModel *model, const char *original_path) {
    *model = {};
    model->descriptor = open(original_path, O_RDONLY);
    struct stat status;
    if (model->descriptor < 0 || fstat(model->descriptor, &status) != 0) return false;
    model->runs = array_create<HugeModelRun>(HUGE_MODEL_RUN_LIMIT);
    model->kept_runs = array_create<HugeModelRun>(HUGE_MODEL_RUN_LIMIT);
    model->typed = memory_reserve(HUGE_MODEL_TYPED_SIZE_LIMIT);
    model->size = (uint64_t)status.st_size;
    if (model->size > 0) *array_append(&model->runs) = {0, model->size, false};
    return true;
}

static inline void huge_model_close(HugeModel *model) {
    if (model->descriptor >= 0) close(model->descriptor);
    array_destroy(&model->runs);
    array_destroy(&model->kept_runs);
    if (model->typed != nullptr) memory_release(model->typed, HUGE_MODEL_TYPED_SIZE_LIMIT);
    *model = {};
    model->descriptor = -1;
}

// Makes `offset` the start of a run and returns the index of that run (runs.count at the end).
static inline uint64_t huge_model_cut(HugeModel *model, uint64_t offset) {
    uint64_t run_start = 0;
    for (uint64_t index = 0; index < model->runs.count; index += 1) {
        HugeModelRun *run = &model->runs.items[index];
        if (offset == run_start) return index;
        if (offset < run_start + run->size) {
            uint64_t head_size = offset - run_start;
            HugeModelRun tail = {run->offset + head_size, run->size - head_size, run->is_typed};
            run->size = head_size;
            HugeModelRun *inserted = array_insert(&model->runs, index + 1);
            if (inserted == nullptr) return UINT64_MAX;
            *inserted = tail;
            return index + 1;
        }
        run_start += run->size;
    }
    return model->runs.count;
}

// False when the model has no room, which fails the test that uses it.
static inline bool huge_model_replace(HugeModel *model, uint64_t offset, uint64_t removed_size, String inserted) {
    if (offset > model->size || removed_size > model->size - offset) return false;
    if (inserted.size > HUGE_MODEL_TYPED_SIZE_LIMIT - model->typed_size) return false;
    uint64_t first = huge_model_cut(model, offset);
    uint64_t end = huge_model_cut(model, offset + removed_size);
    if (first == UINT64_MAX || end == UINT64_MAX) return false;
    array_remove(&model->runs, first, end - first);
    if (inserted.size > 0) {
        HugeModelRun *run = array_insert(&model->runs, first);
        if (run == nullptr) return false;
        memcpy(model->typed + model->typed_size, inserted.data, inserted.size);
        *run = {model->typed_size, inserted.size, true};
        model->typed_size += inserted.size;
    }
    model->size = model->size - removed_size + inserted.size;
    return true;
}

static inline void huge_model_keep(HugeModel *model) {
    array_clear(&model->kept_runs);
    memcpy(array_append(&model->kept_runs, model->runs.count), model->runs.items, model->runs.count * sizeof(HugeModelRun));
    model->kept_size = model->size;
}

static inline void huge_model_restore(HugeModel *model) {
    array_clear(&model->runs);
    memcpy(array_append(&model->runs, model->kept_runs.count), model->kept_runs.items,
           model->kept_runs.count * sizeof(HugeModelRun));
    model->size = model->kept_size;
}

// Bytes [offset, offset + size) of the model, which must lie inside it.
static inline bool huge_model_read(const HugeModel *model, uint64_t offset, uint8_t *bytes, uint64_t size) {
    uint64_t run_start = 0;
    for (uint64_t index = 0; index < model->runs.count && size > 0; index += 1) {
        const HugeModelRun *run = &model->runs.items[index];
        if (offset < run_start + run->size) {
            uint64_t skipped_size = offset - run_start;
            uint64_t part = minimum(size, run->size - skipped_size);
            if (run->is_typed) {
                memcpy(bytes, model->typed + run->offset + skipped_size, part);
            } else {
                uint64_t read_size = 0;
                while (read_size < part) {
                    ssize_t result = pread(model->descriptor, bytes + read_size, part - read_size,
                                           (off_t)(run->offset + skipped_size + read_size));
                    if (result <= 0) return false;
                    read_size += (uint64_t)result;
                }
            }
            bytes += part;
            offset += part;
            size -= part;
        }
        run_start += run->size;
    }
    return size == 0;
}

// True when the file at `path` holds exactly the bytes of the model. `first_difference` receives
// the offset of the first byte that differs, or the smaller of the two sizes.
static inline bool huge_model_equals_file(const HugeModel *model, const char *path, uint64_t *first_difference) {
    static uint8_t model_block[HUGE_MODEL_BLOCK_SIZE];
    static uint8_t file_block[HUGE_MODEL_BLOCK_SIZE];
    *first_difference = 0;
    int32_t descriptor = open(path, O_RDONLY);
    struct stat status;
    if (descriptor < 0 || fstat(descriptor, &status) != 0) return false;
    uint64_t file_size = (uint64_t)status.st_size;
    uint64_t common_size = minimum(file_size, model->size);
    bool is_equal = true;
    // Walks the runs once: reading every block from the start of the model would be quadratic.
    uint64_t run_index = 0;
    uint64_t run_start = 0;
    for (uint64_t offset = 0; offset < common_size && is_equal;) {
        uint64_t block_size = minimum(HUGE_MODEL_BLOCK_SIZE, common_size - offset);
        while (run_index < model->runs.count && run_start + model->runs.items[run_index].size <= offset) {
            run_start += model->runs.items[run_index].size;
            run_index += 1;
        }
        HugeModel rest = *model;
        rest.runs.items = model->runs.items + run_index;
        rest.runs.count = model->runs.count - run_index;
        is_equal = huge_model_read(&rest, offset - run_start, model_block, block_size);
        uint64_t read_size = 0;
        while (is_equal && read_size < block_size) {
            ssize_t result = pread(descriptor, file_block + read_size, block_size - read_size, (off_t)(offset + read_size));
            if (result <= 0) is_equal = false;
            read_size += result > 0 ? (uint64_t)result : 0;
        }
        if (is_equal && memcmp(model_block, file_block, block_size) != 0) {
            is_equal = false;
            for (uint64_t index = 0; index < block_size && model_block[index] == file_block[index]; index += 1) {
                *first_difference = offset + index + 1;
            }
            if (model_block[0] != file_block[0]) *first_difference = offset;
        } else {
            offset += block_size;
            *first_difference = offset;
        }
    }
    close(descriptor);
    return is_equal && file_size == model->size;
}
