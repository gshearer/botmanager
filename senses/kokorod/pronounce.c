// botmanager — MIT
// Text to Kokoro phonemes: the lexicon first, espeak-ng for everything else.

#define PRONOUNCE_INTERNAL
#include "pronounce.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <espeak-ng/speak_lib.h>

// espeak-ng's IPA (with '^' tying diphthongs and affricates) to the symbols
// Kokoro knows. After misaki's EspeakFallback, the American column, except
// that ɾ and ʔ stay: this model's lexicon uses them. Longest match first.
static const pron_map_t pron_ipa_map[] =
{
  { "ɜːɹ",  "ɜɹ" },
  { "a^ɪ",  "I"  }, { "a^ʊ", "W"  }, { "e^ɪ", "A" }, { "o^ʊ", "O" },
  { "ɔ^ɪ",  "Y"  }, { "d^ʒ", "ʤ"  }, { "t^ʃ", "ʧ" }, { "ə^l", "ᵊl" },
  { "ɜː",   "ɜɹ" }, { "ɪə",  "iə" },
  { "e",    "A"  }, { "o",   "ɔ"  }, { "ɚ",   "əɹ" }, { "r",  "ɹ" },
  { "x",    "k"  }, { "ç",   "k"  }, { "ɐ",   "ə" }, { "ɬ",  "l" },
  { "ʲ",    "j"  },
  { "ː",    ""   }, { "^",   ""   }, { "-",   ""  }, { "_",  "" },
  { "̃", "" }, { "‍", "" },
  { NULL,   NULL },
};

static const pron_money_t pron_money_tbl[] =
{
  { "$", "dollar", "dollars" },
  { "€", "euro",   "euros"   },
  { "£", "pound",  "pounds"  },
  { NULL, NULL,    NULL      },
};

static int
pron_entry_cmp(const void *a, const void *b)
{
  const pron_entry_t *x = a;
  const pron_entry_t *y = b;
  const int c = strcmp(x->word, y->word);

  if(c != 0)
    return(c);

  return((x->order > y->order) - (x->order < y->order));
}

static int
pron_word_cmp(const void *key, const void *entry)
{
  return(strcmp(key, ((const pron_entry_t *)entry)->word));
}

static const char *
pron_lex_find(const pron_t *p, const char *word)
{
  const pron_entry_t *e = bsearch(word, p->lex, p->lex_n, sizeof(*p->lex),
    pron_word_cmp);

  return((e != NULL) ? e->phones : NULL);
}

// One "word phone phone ..." line per entry. The buffer is cut up in place
// and entries point into it.
static bool
pron_lex_parse(pron_t *p, char *buf)
{
  char *save = NULL;
  char *line;

  for(line = strtok_r(buf, "\r\n", &save); line != NULL;
      line = strtok_r(NULL, "\r\n", &save))
  {
    char *phones = strchr(line, ' ');

    if(phones == NULL || line[0] == '#')
      continue;

    *phones++ = '\0';

    if(p->lex_n == p->lex_cap)
    {
      const size_t cap = (p->lex_cap > 0) ? p->lex_cap * 2 : 4096;
      pron_entry_t *grown = realloc(p->lex, cap * sizeof(*grown));

      if(grown == NULL)
        return(false);

      p->lex = grown;
      p->lex_cap = cap;
    }

    p->lex[p->lex_n].word = line;
    p->lex[p->lex_n].phones = phones;
    p->lex[p->lex_n].order = p->lex_n;
    p->lex_n++;
  }

  return(true);
}

static bool
pron_lex_load(pron_t *p, const char *path, size_t path_len)
{
  char name[4096];
  char **files;
  char *buf = NULL;
  FILE *f;
  long sz;

  if((size_t)snprintf(name, sizeof(name), "%.*s", (int)path_len, path) >= sizeof(name))
    return(false);

  if((f = fopen(name, "rb")) == NULL)
  {
    fprintf(stderr, "kokorod: lexicon %s: %s\n", name, strerror(errno));
    return(false);
  }

  if(fseek(f, 0, SEEK_END) == 0 && (sz = ftell(f)) >= 0 &&
     fseek(f, 0, SEEK_SET) == 0 && (buf = malloc((size_t)sz + 1)) != NULL)
  {
    if(fread(buf, 1, (size_t)sz, f) == (size_t)sz)
      buf[sz] = '\0';

    else
    {
      free(buf);
      buf = NULL;
    }
  }

  fclose(f);

  if(buf == NULL)
  {
    fprintf(stderr, "kokorod: lexicon %s: read failed\n", name);
    return(false);
  }

  if((files = realloc(p->files, (p->files_n + 1) * sizeof(*files))) == NULL)
  {
    free(buf);
    return(false);
  }

  p->files = files;
  p->files[p->files_n++] = buf;

  return(pron_lex_parse(p, buf));
}

pron_t *
pron_create(const char *lexicons)
{
  pron_t *p = calloc(1, sizeof(*p));
  size_t i;
  size_t kept = 0;

  if(p == NULL)
    return(NULL);

  while(*lexicons != '\0')
  {
    const size_t len = strcspn(lexicons, ",");

    if(len > 0 && !pron_lex_load(p, lexicons, len))
    {
      pron_destroy(p);
      return(NULL);
    }

    lexicons += len + (lexicons[len] == ',');
  }

  if(p->lex_n == 0)
  {
    fprintf(stderr, "kokorod: the lexicon is empty\n");
    pron_destroy(p);
    return(NULL);
  }

  qsort(p->lex, p->lex_n, sizeof(*p->lex), pron_entry_cmp);

  for(i = 1; i < p->lex_n; i++)
  {
    if(strcmp(p->lex[i].word, p->lex[kept].word) != 0)
      p->lex[++kept] = p->lex[i];
  }

  p->lex_n = kept + 1;

  if(espeak_Initialize(AUDIO_OUTPUT_RETRIEVAL, 0, NULL,
       espeakINITIALIZE_DONT_EXIT) < 0 ||
     espeak_SetVoiceByName("en-us") != EE_OK)
  {
    fprintf(stderr, "kokorod: espeak-ng did not start — is its en-us voice installed?\n");
    pron_destroy(p);
    return(NULL);
  }

  return(p);
}

void
pron_destroy(pron_t *p)
{
  size_t i;

  if(p == NULL)
    return;

  espeak_Terminate();

  for(i = 0; i < p->files_n; i++)
    free(p->files[i]);

  free(p->files);
  free(p->lex);
  free(p);
}

void
pron_out_free(pron_out_t *out)
{
  free(out->cp);
  free(out->lens);
  memset(out, 0, sizeof(*out));
}

// Bytes consumed, always >= 1 on a non-empty string. A malformed sequence
// costs its first byte and decodes as U+FFFD, never reads past the NUL.
static size_t
pron_utf8_next(const char *s, uint32_t *cp)
{
  const uint8_t *u = (const uint8_t *)s;
  const size_t len = (u[0] < 0x80) ? 1 : (u[0] >= 0xF0) ? 4
                   : (u[0] >= 0xE0) ? 3 : (u[0] >= 0xC0) ? 2 : 0;
  size_t i;

  *cp = 0xFFFD;

  if(len == 0)
    return(1);

  if(len == 1)
  {
    *cp = u[0];
    return(1);
  }

  for(i = 1; i < len; i++)
  {
    if((u[i] & 0xC0) != 0x80)
      return(1);
  }

  *cp = u[0] & (0xFFu >> (len + 1));

  for(i = 1; i < len; i++)
    *cp = (*cp << 6) | (u[i] & 0x3Fu);

  return(len);
}

static void
pron_put(pron_t *p, uint32_t cp)
{
  pron_out_t *out = p->out;

  if(p->oom)
    return;

  if(out->cp_n == out->cp_cap)
  {
    const size_t cap = (out->cp_cap > 0) ? out->cp_cap * 2 : 1024;
    int32_t *grown = realloc(out->cp, cap * sizeof(*grown));

    if(grown == NULL)
    {
      p->oom = true;
      return;
    }

    out->cp = grown;
    out->cp_cap = cap;
  }

  out->cp[out->cp_n++] = (int32_t)cp;
}

// Lexicon phones are already Kokoro's, one symbol per space-separated field.
static void
pron_put_ipa(pron_t *p, const char *s)
{
  while(*s != '\0')
  {
    uint32_t cp;

    s += pron_utf8_next(s, &cp);

    if(cp != ' ')
      pron_put(p, cp);
  }
}

static void
pron_put_espeak(pron_t *p, const char *s)
{
  while(*s != '\0')
  {
    const pron_map_t *m;
    uint32_t cp;
    size_t len;

    // "(fr)dˈeɪ(en-us)": a language switch, not something to say.
    if(*s == '(')
    {
      s += strcspn(s, ")");
      s += (*s == ')');
      continue;
    }

    for(m = pron_ipa_map; m->from != NULL; m++)
    {
      if(strncmp(s, m->from, strlen(m->from)) == 0)
        break;
    }

    if(m->from != NULL)
    {
      pron_put_ipa(p, m->to);
      s += strlen(m->from);
      continue;
    }

    len = pron_utf8_next(s, &cp);
    s += len;

    // Syllabic mark: Kokoro writes the schwa before the consonant it follows.
    if(cp == 0x0329)
    {
      if(!p->oom && p->out->cp_n > p->sent_start)
      {
        const int32_t last = p->out->cp[p->out->cp_n - 1];

        p->out->cp[p->out->cp_n - 1] = 0x1D4A;
        pron_put(p, (uint32_t)last);
      }

      continue;
    }

    pron_put(p, (cp == '\n') ? ' ' : cp);
  }
}

static void
pron_sentence_end(pron_t *p)
{
  pron_out_t *out = p->out;

  if(p->oom || out->cp_n == p->sent_start)
    return;

  if(out->lens_n == out->lens_cap)
  {
    const size_t cap = (out->lens_cap > 0) ? out->lens_cap * 2 : 16;
    int32_t *grown = realloc(out->lens, cap * sizeof(*grown));

    if(grown == NULL)
    {
      p->oom = true;
      return;
    }

    out->lens = grown;
    out->lens_cap = cap;
  }

  out->lens[out->lens_n++] = (int32_t)(out->cp_n - p->sent_start);
  p->sent_start = out->cp_n;
  p->sent_words = 0;
}

// One bare word: no spaces, no surrounding punctuation.
static void
pron_word(pron_t *p, const char *word)
{
  char low[PRON_WORD_SZ];
  const char *phones;
  const char *hyphen;
  size_t before;
  size_t i;

  for(i = 0; word[i] != '\0' && i < sizeof(low) - 1; i++)
    low[i] = (char)tolower((unsigned char)word[i]);

  low[i] = '\0';

  phones = pron_lex_find(p, low);

  // "two-thirds", "10-12": the halves, each with its own chance at the
  // lexicon. Not a leading sign, which belongs to its number.
  if(phones == NULL && (hyphen = strchr(low + (low[0] == '-'), '-')) != NULL)
  {
    char half[PRON_WORD_SZ];

    snprintf(half, sizeof(half), "%.*s", (int)(hyphen - low), low);

    if(half[0] != '\0')
      pron_word(p, half);

    if(hyphen[1] != '\0')
      pron_word(p, hyphen + 1);

    return;
  }

  if(p->out->cp_n > p->sent_start)
    pron_put(p, ' ');

  before = p->out->cp_n;
  p->sent_words++;

  if(phones != NULL)
    pron_put_ipa(p, phones);

  else
  {
    const void *next = low;

    while(next != NULL)
    {
      const char *ipa = espeak_TextToPhonemes(&next, espeakCHARS_UTF8,
        ('^' << 8) | 0x80 | espeakPHONEMES_IPA);

      if(ipa == NULL)
        break;

      if(p->out->cp_n > before)
        pron_put(p, ' ');

      pron_put_espeak(p, ipa);
    }

    if(!p->oom && p->out->cp_n == before)
      fprintf(stderr, "kokorod: nothing to say for '%s'\n", low);
  }
}

static void
pron_say(pron_t *p, const char *words)
{
  while(*words != '\0')
  {
    char word[PRON_WORD_SZ];
    const size_t len = strcspn(words, " ");

    snprintf(word, sizeof(word), "%.*s", (int)len, words);
    pron_word(p, word);
    words += len + (words[len] == ' ');
  }
}

// "5:00" is "five o'clock" and "12:05" is "twelve oh five"; espeak-ng reads
// out every zero. Any other minute it reads correctly.
static bool
pron_clock(pron_t *p, const char *w)
{
  const size_t h = strspn(w, "0123456789");
  char said[PRON_WORD_SZ];

  if(h < 1 || h > 2 || w[h] != ':' || w[h + 1] != '0' ||
     !isdigit((unsigned char)w[h + 2]) || w[h + 3] != '\0')
    return(false);

  if(w[h + 2] == '0')
    snprintf(said, sizeof(said), "%.*s o'clock", (int)h, w);

  else
    snprintf(said, sizeof(said), "%.*s oh %c", (int)h, w, w[h + 2]);

  pron_say(p, said);
  return(true);
}

static bool
pron_is_magnitude(const char *w)
{
  return(strcasecmp(w, "hundred") == 0 || strcasecmp(w, "thousand") == 0 ||
         strcasecmp(w, "million") == 0 || strcasecmp(w, "billion") == 0 ||
         strcasecmp(w, "trillion") == 0);
}

// The full stop of "Mr." or "U.S." belongs to the word, not the sentence.
static bool
pron_is_abbrev(const char *s, size_t len)
{
  static const char *const tbl[] = { "mr", "mrs", "ms", "dr", "vs", "e.g", "i.e" };
  size_t i;

  for(i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++)
  {
    if(strlen(tbl[i]) == len && strncasecmp(s, tbl[i], len) == 0)
      return(true);
  }

  return(len == 3 && s[1] == '.' && isupper((unsigned char)s[0]) &&
         isupper((unsigned char)s[2]));
}

static void
pron_unit_flush(pron_t *p)
{
  const char *unit = p->unit;

  p->unit = NULL;

  if(unit != NULL)
    pron_word(p, unit);
}

// "$4.50" is "four dollars fifty", "$3 million" is "three million dollars".
static bool
pron_money(pron_t *p, const char *w)
{
  const pron_money_t *m;
  const char *amount;
  size_t whole;
  char said[PRON_WORD_SZ];

  for(m = pron_money_tbl; m->sign != NULL; m++)
  {
    if(strncmp(w, m->sign, strlen(m->sign)) == 0)
      break;
  }

  if(m->sign == NULL)
    return(false);

  amount = w + strlen(m->sign);
  whole = strspn(amount, "0123456789,");

  if(whole == 0)
    return(false);

  snprintf(said, sizeof(said), "%.*s", (int)whole, amount);

  if(amount[whole] == '.' && isdigit((unsigned char)amount[whole + 1]) &&
     isdigit((unsigned char)amount[whole + 2]) && amount[whole + 3] == '\0')
  {
    const char *cents = amount + whole + 1;

    pron_say(p, said);
    pron_word(p, (strcmp(said, "1") == 0) ? m->one : m->many);

    if(strcmp(cents, "00") != 0)
    {
      if(cents[0] == '0')
        pron_say(p, "oh");

      pron_word(p, cents + (cents[0] == '0'));
    }

    return(true);
  }

  pron_word(p, amount);
  p->unit = (strcmp(amount, "1") == 0) ? m->one : m->many;
  return(true);
}

// One whitespace-delimited piece of the reply, punctuation and all. Only
// punctuation at its edges is punctuation: inside, it is "12:42" or "4.50".
static void
pron_token(pron_t *p, const char *s, size_t len)
{
  char word[PRON_WORD_SZ];
  char mark = '\0';

  while(len > 0 && strchr("\"'([{<*_~`.,;:!?", s[0]) != NULL)
  {
    // ".5" keeps its point.
    if(s[0] == '.' && len > 1 && isdigit((unsigned char)s[1]))
      break;

    // Punctuation standing alone, as a spaced dash leaves it, still pauses.
    if(len == 1 && strchr(".,;:!?", s[0]) != NULL)
      mark = s[0];

    s++;
    len--;
  }

  while(len > 0 && strchr("\"')]}>*_~`.,;:!?", s[len - 1]) != NULL)
  {
    len--;

    if(strchr(".,;:!?", s[len]) != NULL)
      mark = s[len];
  }

  if(mark == '.' && pron_is_abbrev(s, len))
    mark = '\0';

  if(len > 0 && !(len == 1 && s[0] == '-'))
  {
    snprintf(word, sizeof(word), "%.*s", (int)len, s);

    if(p->unit != NULL && !pron_is_magnitude(word))
      pron_unit_flush(p);

    if(!pron_clock(p, word) && !pron_money(p, word))
      pron_word(p, word);
  }

  else if(len == 1)
    mark = ',';

  if(mark == '\0' || p->out->cp_n == p->sent_start)
    return;

  pron_unit_flush(p);
  pron_put(p, (uint32_t)mark);

  if((p->sent_words >= PRON_SENTENCE_MIN && strchr(".!?", mark) != NULL) ||
     p->sent_words >= PRON_SENTENCE_LONG)
    pron_sentence_end(p);
}

bool
pron_text(pron_t *p, const char *text, pron_out_t *out)
{
  const size_t len = strlen(text);
  char *clean = malloc(len + 1);
  size_t used = 0;
  const char *s = text;

  memset(out, 0, sizeof(*out));

  if(clean == NULL)
    return(false);

  p->out = out;
  p->sent_start = 0;
  p->sent_words = 0;
  p->unit = NULL;
  p->oom = false;

  // Typographic punctuation to ASCII; emoji, symbols and malformed bytes to
  // a space. Every replacement is no longer than what it replaces.
  while(*s != '\0')
  {
    uint32_t cp;
    const size_t n = pron_utf8_next(s, &cp);

    if(cp == 0x2018 || cp == 0x2019)
      clean[used++] = '\'';

    else if(cp == 0x201C || cp == 0x201D)
      clean[used++] = '"';

    else if(cp == 0x2013)
      clean[used++] = '-';

    else if(cp == 0x2014 || cp == 0x2026)
    {
      clean[used++] = ',';
      clean[used++] = ' ';
    }

    else if(cp < 0x20 || (cp >= 0x2000 && cp != 0x20AC))
      clean[used++] = ' ';

    else
    {
      memcpy(clean + used, s, n);
      used += n;
    }

    s += n;
  }

  clean[used] = '\0';

  for(s = clean; *s != '\0'; )
  {
    const size_t n = strcspn(s, " ");

    if(n > 0)
      pron_token(p, s, n);

    s += n + (s[n] == ' ');
  }

  pron_unit_flush(p);
  pron_sentence_end(p);
  free(clean);

  if(p->oom)
    pron_out_free(out);

  return(!p->oom);
}
