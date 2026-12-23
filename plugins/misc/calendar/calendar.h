#ifndef BM_CALENDAR_H
#define BM_CALENDAR_H

#ifdef CALENDAR_INTERNAL

#include <time.h>

#include "bot.h"
#include "clam.h"
#include "cmd.h"
#include "common.h"
#include "display.h"
#include "plugin.h"

#define CALENDAR_CTX       "calendar"

#define CALENDAR_YEAR_MIN  1
#define CALENDAR_YEAR_MAX  9999

// A month block is seven two-column days with a space between them. As
// many blocks stand side by side as the house width has room for.
#define CALENDAR_DAYS      7
#define CALENDAR_WEEKS     6
#define CALENDAR_COLS      (CALENDAR_DAYS * 3 - 1)
#define CALENDAR_GAP       3
#define CALENDAR_ACROSS \
  ((DISPLAY_COLS + CALENDAR_GAP) / (CALENDAR_COLS + CALENDAR_GAP))

// One rendered row: every cell may carry a pair of color markers.
#define CALENDAR_LINE_SZ   512
#define CALENDAR_CELL_SZ   64

typedef enum
{
  CALENDAR_ONE   = 0,   // the month named
  CALENDAR_THREE = 1,   // that month between its two neighbours
  CALENDAR_YEAR  = 2,   // January to December; `month` is unused
} calendar_span_t;

// What was asked for, in range by construction: calendar_parse is its
// only producer.
typedef struct
{
  int             year;    // CALENDAR_YEAR_MIN..CALENDAR_YEAR_MAX
  int             month;   // 0..11
  calendar_span_t span;
} calendar_spec_t;

// One month laid out by week, Sunday first. 0 is an empty cell.
typedef struct
{
  int     year;
  int     month;
  uint8_t day[CALENDAR_WEEKS][CALENDAR_DAYS];
} calendar_month_t;

static bool  calendar_arg_month(const char *, int *);
static bool  calendar_arg_uint(const char *, int, int, int *);
static bool  calendar_parse(const cmd_args_t *, const struct tm *,
    calendar_spec_t *);
static int   calendar_first_weekday(int, int);
static int   calendar_month_days(int, int);
static void  calendar_fill(int, calendar_month_t *);
static void  calendar_center(char *, size_t, const char *, int);
static void  calendar_draw(const cmd_ctx_t *, int, int, bool,
    const struct tm *);
static void  calendar_cmd(const cmd_ctx_t *);
static bool  calendar_init(void);
static void  calendar_deinit(void);

#endif // CALENDAR_INTERNAL

#endif // BM_CALENDAR_H
