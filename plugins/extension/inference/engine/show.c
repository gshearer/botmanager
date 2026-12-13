// botmanager — MIT
// Card and table pieces shared by this plugin's /show views.

#include "show_priv.h"

#include "colors.h"
#include "display.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

void
inf_show_num(uint64_t v, char *out, size_t cap)
{
  char   raw[24];
  size_t len;
  size_t o = 0;

  snprintf(raw, sizeof(raw), "%" PRIu64, v);
  len = strlen(raw);

  for(size_t i = 0; i < len && o + 1 < cap; i++)
  {
    if(i > 0 && (len - i) % 3 == 0 && o + 2 < cap)
      out[o++] = ',';

    out[o++] = raw[i];
  }

  out[o] = '\0';
}

void
inf_show_ms(uint64_t ms, char *out, size_t cap)
{
  if(ms < 1000)
    snprintf(out, cap, "%" PRIu64 "ms", ms);
  else
    snprintf(out, cap, "%.1fs", (double)ms / 1000.0);
}

void
inf_show_span(int64_t secs, char *out, size_t cap)
{
  if(secs < 0)
    secs = 0;

  if(secs < 60)
    snprintf(out, cap, "%" PRId64 "s", secs);
  else if(secs < 3600)
    snprintf(out, cap, "%" PRId64 "m", secs / 60);
  else if(secs < 86400)
    snprintf(out, cap, "%" PRId64 "h", secs / 3600);
  else
    snprintf(out, cap, "%" PRId64 "d", secs / 86400);
}

void
inf_show_ago(time_t then, time_t now, char *out, size_t cap)
{
  char span[24];

  if(then <= 0)
  {
    strlcpy(out, "never", cap);
    return;
  }

  if(then >= now)
  {
    strlcpy(out, "now", cap);
    return;
  }

  inf_show_span((int64_t)(now - then), span, sizeof span);
  snprintf(out, cap, "%s ago", span);
}

// Every counter on these views is process state that a /plugin reload
// inference zeroes, which is why a title says where its window starts.
void
inf_show_since(time_t since, char *out, size_t cap)
{
  struct tm tm;
  struct tm now_tm;
  time_t    now = time(NULL);

  out[0] = '\0';

  if(since <= 0 || localtime_r(&since, &tm) == NULL
      || localtime_r(&now, &now_tm) == NULL)
    return;

  if(tm.tm_yday == now_tm.tm_yday && tm.tm_year == now_tm.tm_year)
    strftime(out, cap, "counters since %H:%M", &tm);
  else
    strftime(out, cap, "counters since %b %d %H:%M", &tm);
}

void
inf_show_title(const cmd_ctx_t *ctx, const char *left, const char *right)
{
  char   line[INF_SHOW_LINE];
  size_t used = display_vis_len(left);
  size_t rlen = display_vis_len(right);
  int    pad  = 1;

  if(right[0] == '\0')
  {
    cmd_reply(ctx, left);
    return;
  }

  if(used + rlen + 1 < DISPLAY_COLS)
    pad = (int)(DISPLAY_COLS - used - rlen);

  snprintf(line, sizeof(line), "%s%*s" CLR_GRAY "%s" CLR_RESET,
      left, pad, "", right);
  cmd_reply(ctx, line);
}

void
inf_show_kv(const cmd_ctx_t *ctx, const char *label, const char *value)
{
  char line[INF_SHOW_LINE];

  snprintf(line, sizeof(line), "  %-*s %s ", INF_SHOW_LABEL, label,
      label[0] != '\0' ? ":" : " ");
  display_cat(line, sizeof(line), value);
  cmd_reply(ctx, line);
}

void
inf_show_cell(char *line, size_t cap, const char *text, int width,
    bool right)
{
  char cell[512];

  strlcpy(cell, text, sizeof cell);

  if(right)
    display_align_right(cell, sizeof cell, width);
  else
    display_align_left(cell, sizeof cell, width);

  display_cat(line, cap, cell);
  display_cat(line, cap, "  ");
}

// One column comes off the budget for the ellipsis display_fit may add
// (include/display.h).
void
inf_show_tail(char *line, size_t cap, const char *text, const char *clr)
{
  char cell[512];
  int  left = DISPLAY_COLS - (int)display_vis_len(line) - 1;

  display_fit(text, left > 1 ? left : 1, cell, sizeof(cell), "…");
  display_cat(line, cap, clr);
  display_cat(line, cap, cell);
  display_cat(line, cap, CLR_RESET);
}

void
inf_show_join(char *line, size_t cap, bool *first, const char *sep,
    const char *text)
{
  if(!*first)
    display_cat(line, cap, sep);

  display_cat(line, cap, text);
  *first = false;
}
