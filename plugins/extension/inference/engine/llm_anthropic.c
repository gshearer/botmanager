// botmanager — MIT
// LLM client: the Anthropic Messages dialect (body, reply, streamed events).
#include "llm_priv.h"

#include "json.h"

#include <json-c/json.h>
#include <stdio.h>
#include <string.h>

// The Messages API differs from /chat/completions in four places this file
// owns, and nowhere else:
//   - system text is a top-level "system" field, never a message;
//   - an image is {"type":"image","source":{"type":"base64",...}};
//   - max_tokens is required, and temperature is refused (LLM_ANTH_VERSION);
//   - effort is output_config.effort, and the answer is the "text" blocks
//     of a content ARRAY, beside thinking blocks that are not the answer.
// Headers and the /messages path belong to llm.c (llm_auth_headers).

// Append one message's text to the system buffer, a blank line between
// messages. Image blocks have no place in a system prompt and are dropped.
static void
llm_anth_system_add(llm_buf_t *sys, const llm_message_t *m)
{
  if(m->blocks == NULL)
  {
    if(m->content == NULL || m->content[0] == '\0')
      return;

    if(sys->len > 0)
      llm_buf_puts(sys, "\n\n");

    llm_buf_puts(sys, m->content);
    return;
  }

  for(size_t k = 0; k < m->n_blocks; k++)
  {
    const llm_content_block_t *blk = &m->blocks[k];

    if(blk->kind != LLM_CONTENT_TEXT || blk->text == NULL
        || blk->text[0] == '\0')
      continue;

    if(sys->len > 0)
      llm_buf_puts(sys, "\n\n");

    llm_buf_puts(sys, blk->text);
  }
}

static void
llm_anth_block(llm_buf_t *b, const llm_content_block_t *blk)
{
  switch(blk->kind)
  {
    case LLM_CONTENT_TEXT:
      llm_buf_puts(b, "{\"type\":\"text\",\"text\":");
      llm_json_str(b, blk->text != NULL ? blk->text : "");
      llm_buf_putc(b, '}');
      return;

    case LLM_CONTENT_IMAGE_BASE64:
      // mime is from a fixed allowlist and b64 is [A-Za-z0-9+/=]: both are
      // JSON-safe bare, as in llm_build_chat_prefix().
      llm_buf_puts(b, "{\"type\":\"image\",\"source\":{\"type\":\"base64\","
          "\"media_type\":\"");
      llm_buf_puts(b, blk->image_mime != NULL ? blk->image_mime : "image/png");
      llm_buf_puts(b, "\",\"data\":\"");
      llm_buf_puts(b, blk->image_b64 != NULL ? blk->image_b64 : "");
      llm_buf_puts(b, "\"}}");
      return;
  }
}

bool
llm_anth_build_chat_prefix(llm_request_t *req, const llm_message_t *msgs,
    size_t n_msgs)
{
  llm_buf_t b;
  llm_buf_t sys;
  bool      first = true;

  llm_buf_init(&b, 512);
  llm_buf_init(&sys, 256);

  for(size_t i = 0; i < n_msgs; i++)
    if(msgs[i].role == LLM_ROLE_SYSTEM)
      llm_anth_system_add(&sys, &msgs[i]);

  llm_buf_puts(&b, "{\"model\":");
  llm_json_str(&b, req->model_id);

  if(sys.len > 0)
  {
    llm_buf_puts(&b, ",\"system\":");
    llm_json_str(&b, sys.buf);
  }

  mem_free(sys.buf);
  llm_buf_puts(&b, ",\"messages\":[");

  for(size_t i = 0; i < n_msgs; i++)
  {
    if(msgs[i].role == LLM_ROLE_SYSTEM)
      continue;

    if(!first)
      llm_buf_putc(&b, ',');

    first = false;
    llm_buf_puts(&b, msgs[i].role == LLM_ROLE_ASSISTANT
        ? "{\"role\":\"assistant\",\"content\":"
        : "{\"role\":\"user\",\"content\":");

    if(msgs[i].blocks != NULL)
    {
      llm_buf_putc(&b, '[');

      for(size_t k = 0; k < msgs[i].n_blocks; k++)
      {
        if(k > 0)
          llm_buf_putc(&b, ',');

        llm_anth_block(&b, &msgs[i].blocks[k]);
      }

      llm_buf_putc(&b, ']');
    }

    else
      llm_json_str(&b, msgs[i].content != NULL ? msgs[i].content : "");

    llm_buf_putc(&b, '}');
  }

  llm_buf_putc(&b, ']');

  if(req->body_prefix != NULL)
    mem_free(req->body_prefix);

  req->body_prefix     = b.buf;
  req->body_prefix_len = b.len;
  return(SUCCESS);
}

void
llm_anth_append_chat_params(llm_buf_t *b, const llm_request_t *req,
    const char *effort)
{
  llm_buf_printf(b, ",\"max_tokens\":%u", req->params.max_tokens > 0
      ? req->params.max_tokens : (uint32_t)LLM_ANTH_MAX_TOKENS);

  if(effort != NULL)
  {
    llm_buf_puts(b, ",\"output_config\":{\"effort\":");
    llm_json_str(b, effort);
    llm_buf_putc(b, '}');
  }

  if(req->params.stream)
    llm_buf_puts(b, ",\"stream\":true");

  llm_buf_putc(b, '}');
}

// Record a stop_reason in the engine's finish_reason vocabulary, which the
// cut-off WARN and every consumer read: "length" and "stop" are OpenAI's
// words for max_tokens and a natural end. Anything else ("refusal",
// "pause_turn") is kept as Anthropic said it.
static void
llm_anth_finish(llm_request_t *req, const char *stop)
{
  const char *fr = stop;

  if(strcmp(stop, "max_tokens") == 0)
    fr = "length";

  else if(strcmp(stop, "end_turn") == 0 || strcmp(stop, "stop_sequence") == 0)
    fr = "stop";

  snprintf(req->finish_reason, sizeof(req->finish_reason), "%s", fr);
}

static void
llm_anth_usage(llm_request_t *req, struct json_object *usage)
{
  int32_t v;

  if(usage == NULL)
    return;

  if(json_get_int(usage, "input_tokens", &v) && v >= 0)
    req->prompt_tokens = (uint32_t)v;

  if(json_get_int(usage, "output_tokens", &v) && v >= 0)
    req->completion_tokens = (uint32_t)v;
}

bool
llm_anth_parse_chat_response(llm_request_t *req, const char *body, size_t len)
{
  struct json_object *root;
  struct json_object *content;
  char                stop[LLM_FINISH_SZ];
  bool                any = false;
  size_t              n;

  root = json_parse_buf(body, len, "llm:anthropic");

  if(root == NULL)
  {
    snprintf(req->errbuf, sizeof(req->errbuf), "response was not valid JSON");
    return(FAIL);
  }

  stop[0] = '\0';

  if(json_get_str(root, "stop_reason", stop, sizeof(stop)) && stop[0] != '\0')
    llm_anth_finish(req, stop);

  llm_anth_usage(req, json_get_obj(root, "usage"));
  content = json_get_array(root, "content");
  n       = content != NULL ? json_object_array_length(content) : 0;

  for(size_t i = 0; i < n; i++)
  {
    struct json_object *blk = json_object_array_get_idx(content, i);
    struct json_object *text;
    char                type[16];

    if(blk == NULL || !json_get_str(blk, "type", type, sizeof(type))
        || strcmp(type, "text") != 0
        || !json_object_object_get_ex(blk, "text", &text))
      continue;

    llm_assembled_append(req, json_object_get_string(text),
        (size_t)json_object_get_string_len(text));
    any = true;
  }

  json_object_put(root);

  // A 200 with no text block is not an answer. Say which kind of nothing
  // it was: a refusal, or thinking that spent the whole max_tokens.
  if(!any)
  {
    snprintf(req->errbuf, sizeof(req->errbuf), "no answer in response%s%s",
        stop[0] != '\0' ? " — stop_reason " : "", stop);
    return(FAIL);
  }

  return(SUCCESS);
}

size_t
llm_anth_sse_text(llm_request_t *req, const char *data, size_t len,
    char *out, size_t cap)
{
  struct json_object *root;
  struct json_object *delta;
  struct json_object *text;
  char                type[32];
  char                val[LLM_ERR_SZ];
  size_t              n = 0;

  out[0] = '\0';
  root   = json_parse_buf(data, len, "llm:anthropic:sse");

  if(root == NULL)
    return(0);

  if(!json_get_str(root, "type", type, sizeof(type)))
    type[0] = '\0';

  delta = json_get_obj(root, "delta");

  if(strcmp(type, "content_block_delta") == 0 && delta != NULL
      && json_get_str(delta, "type", val, sizeof(val))
      && strcmp(val, "text_delta") == 0
      && json_object_object_get_ex(delta, "text", &text))
  {
    n = strlcpy(out, json_object_get_string(text), cap);

    if(n >= cap)
      n = cap - 1;
  }

  else if(strcmp(type, "message_start") == 0)
    llm_anth_usage(req, json_get_obj(json_get_obj(root, "message"), "usage"));

  else if(strcmp(type, "message_delta") == 0)
  {
    if(delta != NULL && json_get_str(delta, "stop_reason", val, sizeof(val))
        && val[0] != '\0')
      llm_anth_finish(req, val);

    llm_anth_usage(req, json_get_obj(root, "usage"));
  }

  else if(strcmp(type, "error") == 0
      && json_get_str(json_get_obj(root, "error"), "message", val, sizeof(val)))
    snprintf(req->errbuf, sizeof(req->errbuf), "stream error: %.200s", val);

  json_object_put(root);
  return(n);
}
