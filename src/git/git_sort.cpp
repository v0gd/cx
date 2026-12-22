#include "git/git_sort.h"

#include "base/string.h"

void git_names_sort(const String *names, uint32_t *indices, uint32_t *temporary, uint64_t count) {
    uint32_t *source = indices;
    uint32_t *target = temporary;
    for (uint64_t run_size = 1; run_size < count; run_size *= 2) {
        for (uint64_t run_start = 0; run_start < count; run_start += 2 * run_size) {
            uint64_t middle = minimum(run_start + run_size, count);
            uint64_t end = minimum(run_start + 2 * run_size, count);
            uint64_t left = run_start;
            uint64_t right = middle;
            for (uint64_t position = run_start; position < end; position += 1) {
                bool takes_left =
                    right == end || (left < middle && string_compare(names[source[left]], names[source[right]]) <= 0);
                if (takes_left) {
                    target[position] = source[left];
                    left += 1;
                } else {
                    target[position] = source[right];
                    right += 1;
                }
            }
        }
        uint32_t *swapped = source;
        source = target;
        target = swapped;
    }
    if (source != indices && count > 0) memcpy(indices, source, count * sizeof(uint32_t));
}
