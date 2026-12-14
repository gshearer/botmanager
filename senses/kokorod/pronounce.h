#ifndef PRONOUNCE_H
#define PRONOUNCE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Text to Kokoro phonemes, so that no word is ever dropped. sherpa-onnx 2.0.0
// removed espeak-ng and its own text path silently SKIPS any word outside the
// lexicon: every digit, plus ordinary words ("degrees", "penguins"). The
// robot answered "what time is it" with "PM" for weeks and nothing logged it
// where anybody looked (2026-12-14). So kokorod never hands sherpa text.
//
// A word is looked up in the lexicon first (those are the phonemes Kokoro was
// trained on) and otherwise read by espeak-ng, translated to the same set.

typedef struct pron pron_t;

// Phonemes of one reply, in the flat layout SherpaOnnxGenerationConfig takes:
// `lens[i]` codepoints of `cp` per sentence, each > 0.
typedef struct
{
  int32_t *cp;
  size_t   cp_n;
  size_t   cp_cap;
  int32_t *lens;
  size_t   lens_n;
  size_t   lens_cap;
} pron_out_t;

// `lexicons` is comma separated and the EARLIER file wins. Not thread-safe:
// espeak-ng is one global instance, so one pron_t per process, one caller.
pron_t *pron_create(const char *lexicons);
void    pron_destroy(pron_t *);

// False only when out of memory. Text with nothing to say yields lens_n 0.
bool    pron_text(pron_t *, const char *text, pron_out_t *out);
void    pron_out_free(pron_out_t *);

#ifdef PRONOUNCE_INTERNAL

#define PRON_WORD_SZ          128
#define PRON_SENTENCE_MIN     5     // words; Kokoro mumbles shorter chunks
#define PRON_SENTENCE_LONG    20    // words; from here a comma ends a chunk too

typedef struct
{
  const char *word;
  const char *phones;
  size_t      order;
} pron_entry_t;

struct pron
{
  char        **files;
  size_t        files_n;
  pron_entry_t *lex;
  size_t        lex_n;
  size_t        lex_cap;

  // One reply's state, reset by pron_text.
  pron_out_t   *out;
  size_t        sent_start;
  size_t        sent_words;
  const char   *unit;               // currency waiting for its amount's end
  bool          oom;
};

typedef struct
{
  const char *from;
  const char *to;
} pron_map_t;

typedef struct
{
  const char *sign;
  const char *one;
  const char *many;
} pron_money_t;

static bool   pron_lex_load(pron_t *, const char *, size_t);
static bool   pron_lex_parse(pron_t *, char *);
static int    pron_entry_cmp(const void *, const void *);
static int    pron_word_cmp(const void *, const void *);
static const char *pron_lex_find(const pron_t *, const char *);

static size_t pron_utf8_next(const char *, uint32_t *);
static void   pron_put(pron_t *, uint32_t);
static void   pron_put_ipa(pron_t *, const char *);
static void   pron_put_espeak(pron_t *, const char *);
static void   pron_sentence_end(pron_t *);

static void   pron_say(pron_t *, const char *);
static void   pron_word(pron_t *, const char *);
static bool   pron_clock(pron_t *, const char *);
static bool   pron_money(pron_t *, const char *);
static bool   pron_is_magnitude(const char *);
static bool   pron_is_abbrev(const char *, size_t);
static void   pron_unit_flush(pron_t *);
static void   pron_token(pron_t *, const char *, size_t);

#endif // PRONOUNCE_INTERNAL
#endif // PRONOUNCE_H
