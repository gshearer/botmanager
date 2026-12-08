// botmanager — MIT
// LLM client: Google's Interactions dialect (the image request and its reply).
#include "llm_priv.h"

#include "json.h"

#include <ctype.h>
#include <errno.h>
#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Google's own API is not OpenAI-shaped, and an image is the one thing this
// engine asks it for: every other kind on a google service still rides the
// OpenAI-compatible surface the same address publishes under /openai
// (llm_route() in llm.c). What differs for an image, all of it owned here:
//   - one endpoint, /interactions, for every model — the model is a field;
//   - the prompt is "input", and the picture is asked for by shape
//     (response_format.aspect_ratio), never by pixels;
//   - store is false, or Google keeps the interaction for 55 days;
//   - the reply is a timeline of steps. The picture is an "image" block in
//     a model_output step and names its own MIME type.
// Headers and the /interactions path belong to llm.c.

// "1536x1024" -> "3:2". The ratio is all of a size this API can be told;
// the resolution is the model's own default. FAIL on anything but two
// positive integers around an 'x' ("auto", say), which leaves the shape
// to the model as well. A ratio is never longer than the size it reduces.
static bool
llm_goog_aspect(const char *size, char *out, size_t cap)
{
  unsigned long w;
  unsigned long h;
  unsigned long a;
  unsigned long b;
  char         *end;

  if(!isdigit((unsigned char)size[0]))
    return(FAIL);

  errno = 0;
  w     = strtoul(size, &end, 10);

  if(errno != 0 || w == 0 || *end != 'x' || !isdigit((unsigned char)end[1]))
    return(FAIL);

  h = strtoul(end + 1, &end, 10);

  if(errno != 0 || h == 0 || *end != '\0')
    return(FAIL);

  // Euclid: a ends as the greatest common divisor.
  for(a = w, b = h; b != 0; )
  {
    unsigned long r = a % b;

    a = b;
    b = r;
  }

  snprintf(out, cap, "%lu:%lu", w / a, h / a);
  return(SUCCESS);
}

bool
llm_goog_build_image_prefix(llm_request_t *req, const char *prompt)
{
  llm_buf_t b;

  llm_buf_init(&b, 512);

  llm_buf_puts(&b, "{\"model\":");
  llm_json_str(&b, req->model_id);

  llm_buf_puts(&b, ",\"input\":");
  llm_json_str(&b, prompt);

  llm_buf_puts(&b, ",\"store\":false");

  if(req->body_prefix != NULL)
    mem_free(req->body_prefix);

  req->body_prefix     = b.buf;
  req->body_prefix_len = b.len;
  return(SUCCESS);
}

// An image format alone asks for the picture without the prose a model
// otherwise wraps around it.
void
llm_goog_append_image_params(llm_buf_t *b, const llm_request_t *req)
{
  char aspect[LLM_IMAGE_SIZE_SZ];

  llm_buf_puts(b, ",\"response_format\":{\"type\":\"image\"");

  if(llm_goog_aspect(req->image_size, aspect, sizeof(aspect)) == SUCCESS)
    llm_buf_printf(b, ",\"aspect_ratio\":\"%s\"", aspect);

  llm_buf_puts(b, "}}");
}

// Google bills a picture in output tokens, so they are worth counting.
static void
llm_goog_usage(llm_request_t *req, struct json_object *usage)
{
  int32_t v;

  if(json_get_int(usage, "total_input_tokens", &v) && v >= 0)
    req->prompt_tokens = (uint32_t)v;

  if(json_get_int(usage, "total_output_tokens", &v) && v >= 0)
    req->completion_tokens = (uint32_t)v;
}

// Say why a 2xx carried no picture, in the most specific words the reply
// has: a recorded error, then what the model said instead of drawing (a
// refusal is prose), then the bare status. One line, as it reaches IRC.
static void
llm_goog_no_image_err(llm_request_t *req, struct json_object *root,
    struct json_object *image, struct json_object *said)
{
  struct json_object *errors = json_get_array(root, "errors");
  char                why[LLM_ERR_SZ];

  why[0] = '\0';

  if(errors != NULL && json_object_array_length(errors) > 0)
    json_get_str(json_object_array_get_idx(errors, 0), "message", why,
        sizeof(why));

  if(why[0] == '\0' && said != NULL)
    json_get_str(said, "text", why, sizeof(why));

  if(why[0] != '\0')
    snprintf(req->errbuf, sizeof(req->errbuf),
        "provider returned no image: %.200s", why);

  else if(image != NULL)
    snprintf(req->errbuf, sizeof(req->errbuf),
        "provider returned an image by reference, not inline");

  else if(json_get_str(root, "status", why, sizeof(why)))
    snprintf(req->errbuf, sizeof(req->errbuf),
        "provider returned no image — status %.60s", why);

  else
    snprintf(req->errbuf, sizeof(req->errbuf), "provider returned no image");

  for(char *p = req->errbuf; *p != '\0'; p++)
    if(*p == '\n' || *p == '\r') *p = ' ';
}

// The picture is the LAST image block the model output — the one Google's
// own SDK returns as output_image. Only model_output steps are read: the
// thought step before it is the model's reasoning, not the answer. That
// step's signature is why a reply runs to more than twice its picture
// (measured: 1.28 MB of it beside a 1.0 MB JPEG), and nothing in the
// request can leave it out.
bool
llm_goog_parse_image_response(llm_request_t *req, const char *body, size_t len)
{
  struct json_object *root;
  struct json_object *steps;
  struct json_object *image = NULL;
  struct json_object *said  = NULL;
  struct json_object *data;
  char                type[32];
  size_t              n;

  root = json_parse_buf(body, len, "llm:google");

  if(root == NULL)
  {
    snprintf(req->errbuf, sizeof(req->errbuf), "response was not valid JSON");
    return(FAIL);
  }

  llm_goog_usage(req, json_get_obj(root, "usage"));
  steps = json_get_array(root, "steps");
  n     = steps != NULL ? json_object_array_length(steps) : 0;

  for(size_t i = 0; i < n; i++)
  {
    struct json_object *step = json_object_array_get_idx(steps, i);
    struct json_object *content;
    size_t              m;

    if(!json_get_str(step, "type", type, sizeof(type))
        || strcmp(type, "model_output") != 0)
      continue;

    content = json_get_array(step, "content");
    m       = content != NULL ? json_object_array_length(content) : 0;

    for(size_t k = 0; k < m; k++)
    {
      struct json_object *blk = json_object_array_get_idx(content, k);

      if(!json_get_str(blk, "type", type, sizeof(type)))
        continue;

      if(strcmp(type, "image") == 0)
        image = blk;

      else if(strcmp(type, "text") == 0 && said == NULL)
        said = blk;
    }
  }

  if(image == NULL || !json_object_object_get_ex(image, "data", &data)
      || json_object_get_string_len(data) == 0)
  {
    llm_goog_no_image_err(req, root, image, said);
    json_object_put(root);
    return(FAIL);
  }

  llm_assembled_append(req, json_object_get_string(data),
      (size_t)json_object_get_string_len(data));

  // Left empty when the block names none; delivery has the default.
  json_get_str(image, "mime_type", req->image_mime, sizeof(req->image_mime));

  clam(CLAM_DEBUG, "llm", "image %s: %zu base64 bytes (%s) of a %zu-byte reply",
      req->model_name, req->assembled_len,
      req->image_mime[0] != '\0' ? req->image_mime : "untyped", len);

  json_object_put(root);
  return(SUCCESS);
}
