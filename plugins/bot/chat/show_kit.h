#ifndef BM_CHAT_SHOW_KIT_H
#define BM_CHAT_SHOW_KIT_H

// The pieces this plugin's newer /show views are drawn from: a titled
// card of "label : value" lines, and a table whose columns are measured
// from the rows about to be drawn. A leaf — it includes no chat header —
// so dossier_show.c can use it as readily as show_verbs.c.
//
// Every view draws to DISPLAY_COLS. A value or a cell arrives already
// coloured: the markers count no columns, so padding sees through them
// (include/display.h).
//
// The inference engine draws from the same pieces under other names
// (engine/show_priv.h). Root TODO.md §SHOW-KIT moves both into core.

#include "cmd.h"
#include "colors.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define CHAT_SHOW_LABEL  9      // the card's label column
#define CHAT_SHOW_LINE   1024
#define CHAT_SHOW_NONE   CLR_GRAY "—" CLR_RESET

// 1234567 -> "1,234,567".
void chat_show_num(uint64_t v, char *out, size_t cap);

// A span of seconds in its largest whole unit: "45s", "10m", "3h", "6d".
void chat_show_span(int64_t secs, char *out, size_t cap);

// How long ago `then` was: "12m ago". "never" for a time of 0, in gray.
void chat_show_ago(time_t then, time_t now, char *out, size_t cap);

// "counters since 17:07", or with the date when that was another day.
// Empty for a time of 0. A plugin reload zeroes process counters, which
// is why a title says where its window starts.
void chat_show_since(time_t since, char *out, size_t cap);

// The line that heads a view: `left` as written, `right` in gray and
// flush with DISPLAY_COLS. An empty `right` is left off.
void chat_show_title(const cmd_ctx_t *ctx, const char *left,
    const char *right);

// One "  label     : value" line.
void chat_show_kv(const cmd_ctx_t *ctx, const char *label,
    const char *value);

// Append `text` to `line` padded to `width` columns, and the two spaces
// that part it from the next cell.
void chat_show_cell(char *line, size_t cap, const char *text, int width,
    bool right);

#endif
