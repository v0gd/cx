#pragma once

#include "base/base.h"

// Sorts `indices` so that names[indices[i]] ascends by string_compare; equal names keep their
// order. `temporary` holds `count` indices. Private to src/git, for names read from a repository:
// O(count * log(count)) comparisons whatever their order, which the quicksort of base does not promise.
void git_names_sort(const String *names, uint32_t *indices, uint32_t *temporary, uint64_t count);
