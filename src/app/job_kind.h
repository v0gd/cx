#pragma once

#include "base/base.h"

// The kind of a job is a number. Each part of the application owns a range of kinds and declares
// its own in its header as an enum that starts at the first value of its range (app/job.h).

constexpr uint8_t JOB_KIND_NONE = 0;
constexpr uint8_t JOB_KIND_CORE_FIRST = 1;
constexpr uint8_t JOB_KIND_PROJECT_FILES_FIRST = 32;
constexpr uint8_t JOB_KIND_PROJECT_GIT_FIRST = 64;
constexpr uint8_t JOB_KIND_SIDE_PANEL_FIRST = 96;
constexpr uint8_t JOB_KIND_FIND_STRIP_FIRST = 128;
constexpr uint8_t JOB_KIND_QUICK_OPEN_FIRST = 160;
constexpr uint8_t JOB_KIND_SESSION_FIRST = 192;
constexpr uint8_t JOB_KIND_END = 224;
