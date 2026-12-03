// botmanager — MIT
// What a model wrote about a channel, held to the ids it was shown.

#include "test.h"
#include "channel_dossier.h"

#include "alloc.h"
#include "common.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static const chandoss_note_t notes[] = {
  { 7, CHANDOSS_LEARNED }, { 9, CHANDOSS_PINNED },
};
static const int64_t lines[] = { 100, 105, 230 };

// Each kept operation is rendered "id/kind/text/line+line".
static const struct
{
  const char *name;
  const char *reply;
  bool        rc;
  uint32_t    refused;
  const char *want;
} cases[] = {
  { "all three lists, inside a fence",
    "```json\n{\"add\":[{\"kind\":\"joke\",\"text\":\"a\",\"lines\":[100,230]}],"
    "\"seen\":[{\"n\":7,\"lines\":[105]}],"
    "\"revise\":[{\"n\":7,\"text\":\"b\",\"lines\":[105]}]}\n```",
    SUCCESS, 0, "0/joke/a/100+230 7///105 7//b/105" },
  { "nothing to say is an answer",
    "{\"add\":[],\"seen\":[],\"revise\":[]}", SUCCESS, 0, "" },
  { "a line it was not shown is dropped, and a repeat",
    "{\"seen\":[{\"n\":7,\"lines\":[100,101,100]}]}", SUCCESS, 0, "7///100" },
  { "no line left refuses the entry",
    "{\"add\":[{\"kind\":\"joke\",\"text\":\"a\",\"lines\":[101]}]}",
    SUCCESS, 1, "" },
  { "an entry it was not shown",
    "{\"revise\":[{\"n\":8,\"text\":\"b\",\"lines\":[100]}]}", SUCCESS, 1, "" },
  { "a pinned entry is seen, never revised",
    "{\"revise\":[{\"n\":9,\"text\":\"b\",\"lines\":[100]}]}",
    SUCCESS, 0, "9///100" },
  { "a kind nobody defined",
    "{\"add\":[{\"kind\":\"gossip\",\"text\":\"a\",\"lines\":[100]}]}",
    SUCCESS, 1, "" },
  { "no sentence, and the wrong types",
    "{\"add\":[{\"kind\":\"joke\",\"lines\":[100]},3,null],\"seen\":7}",
    SUCCESS, 3, "" },
  { "line breaks and controls cannot leave the sentence",
    "{\"add\":[{\"kind\":\"norm\",\"text\":\"a\\nb\\u0003c\",\"lines\":[100]}]}",
    SUCCESS, 0, "0/norm/a b c/100" },
  { "a seventh new entry",
    "{\"add\":["
    "{\"kind\":\"joke\",\"text\":\"1\",\"lines\":[100]},"
    "{\"kind\":\"joke\",\"text\":\"2\",\"lines\":[100]},"
    "{\"kind\":\"joke\",\"text\":\"3\",\"lines\":[100]},"
    "{\"kind\":\"joke\",\"text\":\"4\",\"lines\":[100]},"
    "{\"kind\":\"joke\",\"text\":\"5\",\"lines\":[100]},"
    "{\"kind\":\"joke\",\"text\":\"6\",\"lines\":[100]},"
    "{\"kind\":\"joke\",\"text\":\"7\",\"lines\":[100]}]}", SUCCESS, 1,
    "0/joke/1/100 0/joke/2/100 0/joke/3/100 0/joke/4/100 0/joke/5/100"
    " 0/joke/6/100" },
  { "cut off mid-object", "{\"add\":[{\"kind\":\"joke\"}", FAIL, 0, "" },
  { "an object that answers something else", "{\"notes\":[]}", FAIL, 0, "" },
  { "prose", "Nothing new this week.", FAIL, 0, "" },
  { "no reply at all", NULL, FAIL, 0, "" },
};

static void
render(const chandoss_answer_t *a, char *dst, size_t cap)
{
  size_t pos = 0;

  dst[0] = '\0';

  for(size_t i = 0; i < a->n_ops; i++)
  {
    const chandoss_op_t *op = &a->ops[i];

    pos += (size_t)snprintf(dst + pos, cap - pos, "%s%" PRId64 "/%s/%s/",
        i > 0 ? " " : "", op->note_id, op->kind, op->text);

    for(size_t k = 0; k < op->n_lines; k++)
      pos += (size_t)snprintf(dst + pos, cap - pos, "%s%" PRId64,
          k > 0 ? "+" : "", op->lines[k]);
  }
}

int
main(void)
{
  static chandoss_answer_t answer;

  mem_init();

  for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
  {
    char reply[1024];
    char got[512];
    bool rc;

    if(cases[i].reply != NULL)
      strlcpy(reply, cases[i].reply, sizeof(reply));

    rc = chandoss_answer_parse(cases[i].reply != NULL ? reply : NULL,
        notes, sizeof(notes) / sizeof(notes[0]),
        lines, sizeof(lines) / sizeof(lines[0]), &answer);
    render(&answer, got, sizeof(got));

    test_check_bool("answer rc", cases[i].name, cases[i].rc, rc);
    test_check_sz("answer refused", cases[i].name, cases[i].refused,
        answer.refused);
    test_check_str("answer kept", cases[i].name, cases[i].want, got);
  }

  return(test_report("channel_answer"));
}
