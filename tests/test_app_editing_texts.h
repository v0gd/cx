#pragma once

#include "base/string.h"

// The texts of the editing tests, as bytes.

// Lines of every kind of text the editor must take.
static const String TEXT_LINES[] = {
    {(const uint8_t *)"ASCII: The quick brown fox | 0123456789 |", 41},
    {(const uint8_t *)"Latin marks: e\xCC\x81 a\xCC\x88\xCC\x84 o\xCC\x82\xCC\x83 n\xCC\x83 Z\xCD\x91\xCD\x86\xCC\x84"
                      "a\xCC\xA8\xCC\x81l\xCC\xB8g\xCC\xA1o\xD2\x89 |",
     56},
    {(const uint8_t *)"Precomposed: \xC3\xA9 \xC3\xA4 \xC3\xB1 \xC3\xBC \xC3\x9F \xC5\x93 |", 32},
    {(const uint8_t
          *)"Hangul syllables: \xED\x95\x9C\xEA\xB8\x80 \xEC\x95\x88\xEB\x85\x95\xED\x95\x98\xEC\x84\xB8\xEC\x9A\x94 |",
     42},
    {(const uint8_t *)"Hangul jamo: \xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB \xE1\x84\x80\xE1\x85\xB3\xE1\x86\xAF "
                      "\xE1\x84\x92\xE1\x85\xA1 \xE1\x84\x92 \xE1\x86\xAB |",
     49},
    {(const uint8_t *)"Devanagari: \xE0\xA4\xA8\xE0\xA4\xAE\xE0\xA4\xB8\xE0\xA5\x8D\xE0\xA4\xA4\xE0\xA5\x87 "
                      "\xE0\xA4\x95\xE0\xA5\x8D\xE0\xA4\xB7\xE0\xA4\xBF "
                      "\xE0\xA4\xB9\xE0\xA4\xBF\xE0\xA4\xA8\xE0\xA5\x8D\xE0\xA4\xA6\xE0\xA5\x80 |",
     64},
    {(const uint8_t *)"Thai: \xE0\xB8\xAA\xE0\xB8\xA7\xE0\xB8\xB1\xE0\xB8\xAA\xE0\xB8\x94\xE0\xB8\xB5 "
                      "\xE0\xB8\x81\xE0\xB8\xB3 \xE0\xB8\x99\xE0\xB9\x89\xE0\xB8\xB3 |",
     43},
    {(const uint8_t *)"Arabic: \xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xD8\xA8\xD9\x90\xD8\xB3\xD9\x92\xD9\x85\xD9\x90 "
                      "\xD9\x84\xD8\xA7 |",
     38},
    {(const uint8_t *)"Hebrew: \xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D \xD7\xA9\xD6\xB8\xD7\x81\xD7\x9C\xD7\x95\xD6\xB9\xD7\x9D |",
     33},
    {(const uint8_t *)"CJK: \xE4\xB8\xAD\xE6\x96\x87\xE5\xAD\x97 \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E "
                      "\xE3\x81\x8B\xE3\x81\xAA \xE3\x82\xAB\xE3\x83\x8A \xE3\x80\x80 |",
     44},
    {(const uint8_t
          *)"Fullwidth: \xEF\xBC\xA1\xEF\xBC\xA2\xEF\xBC\xA3 \xEF\xBC\x91\xEF\xBC\x92 halfwidth \xEF\xBD\xB6\xEF\xBE\x85 |",
     46},
    {(const uint8_t *)"Emoji: \xF0\x9F\x98\x80 \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD "
                      "\xF0\x9F\x87\xA8\xF0\x9F\x87\xAD\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA\xF0\x9F\x87\xAB "
                      "1\xEF\xB8\x8F\xE2\x83\xA3 #\xEF\xB8\x8F\xE2\x83\xA3 |",
     59},
    {(const uint8_t
          *)"Joined: \xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7\xE2\x80\x8D\xF0\x9F\x91\xA6 "
            "\xF0\x9F\x8F\xB3\xEF\xB8\x8F\xE2\x80\x8D\xF0\x9F\x8C\x88 "
            "\xF0\x9F\xA7\x91\xF0\x9F\x8F\xBB\xE2\x80\x8D\xF0\x9F\x92\xBB "
            "\xF0\x9F\x8F\xB4\xF3\xA0\x81\xA7\xF3\xA0\x81\xA2\xF3\xA0\x81\xB3\xF3\xA0\x81\xA3\xF3\xA0\x81\xB4\xF3\xA0\x81"
            "\xBF |",
     95},
    {(const uint8_t *)"Variation: \xE2\x9D\xA4\xEF\xB8\x8F \xE2\x9D\xA4\xEF\xB8\x8E \xE2\x9D\xA4 \xE2\x98\xBA\xEF\xB8\x8F "
                      "a\xEF\xB8\x8F \xE4\xB8\xAD\xF3\xA0\x84\x80 |",
     50},
    {(const uint8_t *)"Tabs:\x09"
                      "a\x09"
                      "bb\x09"
                      "ccc\x09"
                      "dddd\x09"
                      "eeeee\x09|",
     27},
    {(const uint8_t *)"\x09\x09x = y;\x09// tab characters\x09\x09", 28},
    {(const uint8_t *)"Controls: \x01 \x1B \x7F \xC2\x85 \xC2\x9F |", 23},
    {(const uint8_t
          *)"Invisible: \xE2\x80\x8B \xE2\x80\x8D \xE2\x80\xAE \xEF\xBB\xBF \xC2\xA0 \xE2\x80\xA8 \xC2\xAD \xE2\x80\x8C |",
     42},
    {(const uint8_t *)"Noncharacters: \xEF\xBF\xBE \xEF\xBF\xBF \xF0\x9F\xBF\xBE \xEF\xB7\x90 \xF4\x8F\xBF\xBF |", 38},
    {(const uint8_t *)"Unassigned and private: \xEE\x80\x80 \xF3\xB0\x80\x80 \xCD\xB8 |", 37},
    {(const uint8_t
          *)"Long cluster: "
            "a\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC"
            "\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81"
            "\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81\xCC\x81 b |",
     99},
    {(const uint8_t *)"\xCC\x81 starts with a mark; \xE2\x80\x8D\xF0\x9F\x91\xA9 and a joiner", 43},
    {(const uint8_t *)"Invalid: \xFF \xC0\x80 \xED\xA0\x80 \xF8\x88 \xE2\x82 \xF4\x90\x80\x80 |", 30},
    {(const uint8_t *)"Zero byte: a\x00"
                      "b \x00\x00 |",
     19},
    {(const uint8_t *)"Lone carriage return: a\x0D"
                      "b |",
     27},
    {(const uint8_t *)"    if (ready) {", 16},
    {(const uint8_t *)"        values[index] = call(first, second);", 44},
    {(const uint8_t *)"\x09return;", 8},
    {(const uint8_t *)"  // a comment", 14},
    {(const uint8_t *)"//not spaced", 12},
    {(const uint8_t *)"}", 1},
    {(const uint8_t *)"", 0},
    {(const uint8_t *)"   ", 3},
    {(const uint8_t *)"def compute(value):", 19},
    {(const uint8_t *)"    return [1, 2,", 17},
    {(const uint8_t *)"# note", 6},
    {(const uint8_t *)"wide\xE4\xB8\xAD\xE6\x96\x87\x09"
                      "and\x09tab\xEF\xBC\xA1 mixed with a long tail of ordinary words that will need more than one row "
                      "when rows are narrow",
     116},
    {(const uint8_t *)"word word word word word word word word word word word word word word word word word word word word "
                      "word word word word word word word word word word end",
     153},
    {(const uint8_t *)"\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0"
                      "\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F"
                      "\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98"
                      "\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80",
     96},
    {(const uint8_t *)"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
     136},
};

// What a TextInput brings: valid UTF-8, also parts of a cluster.
static const String TYPED_TEXTS[] = {
    {(const uint8_t *)"a", 1},
    {(const uint8_t *)"Z", 1},
    {(const uint8_t *)"_", 1},
    {(const uint8_t *)"9", 1},
    {(const uint8_t *)" ", 1},
    {(const uint8_t *)"  ", 2},
    {(const uint8_t *)"(", 1},
    {(const uint8_t *)")", 1},
    {(const uint8_t *)"{", 1},
    {(const uint8_t *)"}", 1},
    {(const uint8_t *)"[", 1},
    {(const uint8_t *)";", 1},
    {(const uint8_t *)".", 1},
    {(const uint8_t *)"-", 1},
    {(const uint8_t *)":", 1},
    {(const uint8_t *)"//", 2},
    {(const uint8_t *)"#", 1},
    {(const uint8_t *)"\x09", 1},
    {(const uint8_t *)"ab cd", 5},
    {(const uint8_t *)"foo_bar", 7},
    {(const uint8_t *)"x = 1;", 6},
    {(const uint8_t *)"\xC3\xA9", 2},
    {(const uint8_t *)"\xCC\x81", 2},
    {(const uint8_t *)"\xCC\x88", 2},
    {(const uint8_t *)"\xED\x95\x9C", 3},
    {(const uint8_t *)"\xE1\x84\x92", 3},
    {(const uint8_t *)"\xE1\x85\xA1", 3},
    {(const uint8_t *)"\xE1\x86\xAB", 3},
    {(const uint8_t *)"\xE0\xA4\xA8", 3},
    {(const uint8_t *)"\xE0\xA5\x8D", 3},
    {(const uint8_t *)"\xE0\xA4\xBF", 3},
    {(const uint8_t *)"\xE0\xB8\xAA", 3},
    {(const uint8_t *)"\xE0\xB8\xB1", 3},
    {(const uint8_t *)"\xE0\xB8\xB3", 3},
    {(const uint8_t *)"\xD8\xA8", 2},
    {(const uint8_t *)"\xD9\x90", 2},
    {(const uint8_t *)"\xD7\xA9", 2},
    {(const uint8_t *)"\xD6\xB8", 2},
    {(const uint8_t *)"\xE4\xB8\xAD", 3},
    {(const uint8_t *)"\xEF\xBC\xA1", 3},
    {(const uint8_t *)"\xF0\x9F\x98\x80", 4},
    {(const uint8_t *)"\xF0\x9F\x91\x8D", 4},
    {(const uint8_t *)"\xF0\x9F\x8F\xBD", 4},
    {(const uint8_t *)"\xF0\x9F\x87\xA8", 4},
    {(const uint8_t *)"\xF0\x9F\x87\xAD", 4},
    {(const uint8_t *)"1", 1},
    {(const uint8_t *)"\xEF\xB8\x8F", 3},
    {(const uint8_t *)"\xE2\x83\xA3", 3},
    {(const uint8_t *)"\xE2\x80\x8D", 3},
    {(const uint8_t *)"\xF0\x9F\x91\xA9", 4},
    {(const uint8_t *)"\xE2\x80\x8B", 3},
    {(const uint8_t *)"\xC2\xA0", 2},
    {(const uint8_t *)"\xE2\x80\xAE", 3},
    {(const uint8_t *)"\xEF\xBF\xBE", 3},
    {(const uint8_t *)"\xEE\x80\x80", 3},
    {(const uint8_t *)"\xF4\x8F\xBF\xBF", 4},
    {(const uint8_t *)"\xC2\x85", 2},
    {(const uint8_t *)"\x0A", 1},
};

// What a clipboard holds besides lines and typed text: line terminators of every kind and bytes that are not text.
static const String PASTED_TEXTS[] = {
    {(const uint8_t *)"line one\x0Aline two\x0A", 18},
    {(const uint8_t *)"a\x0D\x0A"
                      "b\x0D\x0A"
                      "c",
     7},
    {(const uint8_t *)"x\x0Dy", 3},
    {(const uint8_t *)"\x0A", 1},
    {(const uint8_t *)"\x0D\x0A", 2},
    {(const uint8_t *)"\x0D", 1},
    {(const uint8_t *)"\xFF", 1},
    {(const uint8_t *)"\xC0\x80", 2},
    {(const uint8_t *)"\xED\xA0\x80", 3},
    {(const uint8_t *)"\xE2\x82", 2},
    {(const uint8_t *)"a\x00"
                      "b",
     3},
    {(const uint8_t *)"\x01\x1B\x7F", 3},
    {(const uint8_t *)"\x09", 1},
    {(const uint8_t *)"    ", 4},
    {(const uint8_t *)"tail \xCC\x81", 7},
    {(const uint8_t *)"\xE2\x80\x8D", 3},
    {(const uint8_t *)"one\x0Atwo\x0Athree", 13},
    {(const uint8_t *)"\x0A\x0A", 2},
    {(const uint8_t *)"{\x0A", 2},
    {(const uint8_t *)"x\x0D\x0A", 3},
};
