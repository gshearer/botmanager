#ifndef BM_INFERENCE_SHOW_PRIV_H
#define BM_INFERENCE_SHOW_PRIV_H

// The pieces every /show view in this plugin is drawn from: a titled card
// of "label : value" lines, and a table whose columns are measured from
// the rows about to be drawn. /show llm and /show acquire share them, so
// the two read as one surface. Engine-internal, like every _priv.h here.
//
// Every view draws to DISPLAY_COLS. A value or a cell arrives already
// coloured: the markers count no columns, so padding sees through them
// (include/display.h).

#include "cmd.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define INF_SHOW_LABEL  9      // "max reply", the widest card label
#define INF_SHOW_LINE   1024

// 1234567 -> "1,234,567".
void inf_show_num(uint64_t v, char *out, size_t cap);

// Milliseconds below a second, one decimal of seconds above.
void inf_show_ms(uint64_t ms, char *out, size_t cap);

// A span of seconds in its largest whole unit: "45s", "10m", "3h", "6d".
void inf_show_span(int64_t secs, char *out, size_t cap);

// How long ago `then` was, as a span and the word: "12m ago". "never"
// for a time that was not recorded (0), "now" for one not yet past.
void inf_show_ago(time_t then, time_t now, char *out, size_t cap);

// "counters since 17:07" for a window of process state, naming the day
// when it began on another. Empty when `since` is unknown.
void inf_show_since(time_t since, char *out, size_t cap);

// `left` as written, `right` in gray against the right margin.
void inf_show_title(const cmd_ctx_t *ctx, const char *left,
    const char *right);

// One card line: "  label     : value". An empty label continues the
// line above, under its value.
void inf_show_kv(const cmd_ctx_t *ctx, const char *label, const char *value);

// Append one fixed-width cell and the grid's two-space separator.
void inf_show_cell(char *line, size_t cap, const char *text, int width,
    bool right);

// Append a table's last, elastic cell: whatever DISPLAY_COLS leaves, in
// `clr`, cut with an ellipsis when `text` is longer than that.
void inf_show_tail(char *line, size_t cap, const char *text,
    const char *clr);

// Append "<sep><text>" to a list being built in `line`; the first item
// takes no separator.
void inf_show_join(char *line, size_t cap, bool *first, const char *sep,
    const char *text);

#endif // BM_INFERENCE_SHOW_PRIV_H
