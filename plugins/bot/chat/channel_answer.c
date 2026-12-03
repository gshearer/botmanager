// botmanager — MIT
// The channel dossier's parse boundary: what the reading model wrote,
// turned into operations that name only ids it was shown.

#define CHATBOT_INTERNAL
#include "chatbot.h"

#include "channel_dossier.h"

#include "alloc.h"
#include "common.h"
#include "display.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <json-c/json.h>

typedef struct
{
  const chandoss_note_t *notes;
  size_t                 n_notes;
  const int64_t         *lines;
  size_t                 n_lines;
} chandoss_shown_t;

void
chatbot_flatten_line(const char *src, int cols, char *dst, size_t cap)
{
  char *flat = mem_strdup("chat", "flat_line", src);

  for(unsigned char *p = (unsigned char *)flat; *p != '\0'; p++)
    if(*p < 0x20 || *p == 0x7f)
      *p = ' ';

  display_fit(flat, cols, dst, cap, "…");
  mem_free(flat);
}

bool
chandoss_kind_valid(const char *kind)
{
  static const char *const kinds[] = {
    "language", "joke", "ritual", "taste", "history", "people", "storyline",
    "norm",
  };

  for(size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++)
    if(strcmp(kind, kinds[i]) == 0)
      return(true);

  return(false);
}

static int
answer_id_cmp(const void *a, const void *b)
{
  int64_t x = *(const int64_t *)a;
  int64_t y = *(const int64_t *)b;

  return((x > y) - (x < y));
}

static void
answer_text(struct json_object *item, char *dst, size_t cap)
{
  struct json_object *v;

  dst[0] = '\0';

  if(json_object_object_get_ex(item, "text", &v)
      && json_object_is_type(v, json_type_string))
    chatbot_flatten_line(json_object_get_string(v), CHANDOSS_TEXT_COLS, dst,
        cap);
}

// Keep the cited lines that were on the page, each once.
static void
answer_lines(struct json_object *item, const chandoss_shown_t *shown,
    chandoss_op_t *op)
{
  struct json_object *v;
  size_t              n;

  if(!json_object_object_get_ex(item, "lines", &v)
      || !json_object_is_type(v, json_type_array))
    return;

  n = json_object_array_length(v);

  for(size_t i = 0; i < n && op->n_lines < CHANDOSS_OP_LINES_MAX; i++)
  {
    int64_t id   = json_object_get_int64(json_object_array_get_idx(v, i));
    size_t  have = 0;

    while(have < op->n_lines && op->lines[have] != id)
      have++;

    if(have == op->n_lines && bsearch(&id, shown->lines, shown->n_lines,
        sizeof(id), answer_id_cmp) != NULL)
      op->lines[op->n_lines++] = id;
  }
}

static const chandoss_note_t *
answer_note(struct json_object *item, const chandoss_shown_t *shown)
{
  struct json_object *v;
  int64_t             id;

  if(!json_object_object_get_ex(item, "n", &v))
    return(NULL);

  id = json_object_get_int64(v);

  for(size_t i = 0; i < shown->n_notes; i++)
    if(shown->notes[i].id == id)
      return(&shown->notes[i]);

  return(NULL);
}

static bool
answer_op(struct json_object *item, const char *list,
    const chandoss_shown_t *shown, chandoss_op_t *op)
{
  struct json_object *v;

  memset(op, 0, sizeof(*op));

  if(!json_object_is_type(item, json_type_object))
    return(FAIL);

  answer_lines(item, shown, op);

  if(strcmp(list, "seen") != 0)
  {
    answer_text(item, op->text, sizeof(op->text));

    if(op->text[0] == '\0')
      return(FAIL);
  }

  if(strcmp(list, "add") == 0)
  {
    if(json_object_object_get_ex(item, "kind", &v))
      strlcpy(op->kind, json_object_get_string(v), sizeof(op->kind));

    if(!chandoss_kind_valid(op->kind))
      return(FAIL);
  }

  else
  {
    const chandoss_note_t *note = answer_note(item, shown);

    if(note == NULL)
      return(FAIL);

    op->note_id = note->id;

    // The operator's sentence stands; the lines still show it in use.
    if(note->state == CHANDOSS_PINNED)
      op->text[0] = '\0';
  }

  return(op->n_lines > 0 ? SUCCESS : FAIL);
}

bool
chandoss_answer_parse(char *reply, const chandoss_note_t *notes,
    size_t n_notes, const int64_t *lines, size_t n_lines,
    chandoss_answer_t *out)
{
  static const char *const lists[] = { "add", "seen", "revise" };
  const chandoss_shown_t   shown   = { notes, n_notes, lines, n_lines };
  struct json_object      *obj;
  char                    *open    = reply != NULL ? strchr(reply, '{') : NULL;
  char                    *close   = reply != NULL ? strrchr(reply, '}') : NULL;
  bool                     any     = false;

  out->n_ops   = 0;
  out->refused = 0;

  if(open == NULL || close == NULL || close < open)
    return(FAIL);

  close[1] = '\0';
  obj      = json_tokener_parse(open);

  if(!json_object_is_type(obj, json_type_object))
  {
    json_object_put(obj);
    return(FAIL);
  }

  for(size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++)
  {
    struct json_object *list;
    size_t              n;
    size_t              kept = 0;
    size_t              most = i == 0 ? CHANDOSS_ADDS_MAX : CHANDOSS_OPS_MAX;

    if(!json_object_object_get_ex(obj, lists[i], &list)
        || !json_object_is_type(list, json_type_array))
      continue;

    any = true;
    n   = json_object_array_length(list);

    for(size_t k = 0; k < n; k++)
      if(kept < most && out->n_ops < CHANDOSS_OPS_MAX
          && answer_op(json_object_array_get_idx(list, k), lists[i], &shown,
              &out->ops[out->n_ops]) == SUCCESS)
      {
        out->n_ops++;
        kept++;
      }

      else
        out->refused++;
  }

  json_object_put(obj);
  return(any ? SUCCESS : FAIL);
}
