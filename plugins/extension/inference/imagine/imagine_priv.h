#ifndef BM_IMAGINE_PRIV_H
#define BM_IMAGINE_PRIV_H

// What the imagine plugin's files share.

#include "cmd.h"
#include "common.h"
#include "method.h"
#include "namespace.h"

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define IMG_CMD_CTX        "imagine"
#define IMG_CMD_REPLY_SZ   640
#define IMG_PROMPT_SZ      1200   // cap on the assembled prompt sent to the model
#define IMG_MODEL_SZ       64     // logical model name (llm registry handle)
#define IMG_MODELS_MAX     4      // entries in an imagine.models list

// A fitted cell: display_fit bounds it by columns, this bounds it by
// bytes, and 90 columns of UTF-8 fits inside either way.
#define IMG_CELL_SZ        256

// "irc/#botman", or "irc/" for a private message.
#define IMG_ROOM_SZ        (METHOD_NAME_SZ + METHOD_CHANNEL_SZ + 2)

// One request as the history keeps it. A `-n` is one of these however many
// models drew it.
typedef struct
{
  char      ns      [NAMESPACE_NAME_SZ];
  char      room    [IMG_ROOM_SZ];
  char      username[NAMESPACE_USER_SZ];       // "" = not identified
  char      nick    [METHOD_NICKNAME_SZ];
  char      prompt  [IMG_PROMPT_SZ];           // as typed, without the style
  char      models  [IMG_MODELS_MAX * (IMG_MODEL_SZ + 1)];  // that drew it
  bool      shared;                         // asked where anyone could read it
  uint32_t  legs;
  uint32_t  drawn;
  uint32_t  secs;                           // the slowest leg
  time_t    asked;                          // 0 = refused; never recorded
} img_hist_t;

// Fill in who asked and where. Reads the live context, so call it from the
// command handler.
void imagine_history_who(const cmd_ctx_t *ctx, img_hist_t *h);

// Store one finished request. Copies `h` and hands it to a task, so it is
// safe on the thread that carries web requests.
void imagine_history_add(const img_hist_t *h);

bool imagine_history_start(void);
void show_imagine_history_handler(const cmd_ctx_t *ctx);

// One fixed-width cell plus the grid's separator. The cell arrives already
// coloured: markers count no columns, so padding sees through them.
void imagine_cell(char *line, size_t cap, const char *text, int width,
    bool right);

#endif // BM_IMAGINE_PRIV_H
