#ifndef BM_CHATBOT_LINK_H
#define BM_CHATBOT_LINK_H

#ifndef CHATBOT_INTERNAL
#error "link.h is internal to the chat bot plugin (define CHATBOT_INTERNAL before inclusion)"
#endif

#include "chatbot.h"
#include "method.h"

// The link reader (featreq #123): a line that addresses the bot and
// carries a web link gets that page opened before the bot answers, and
// the reply is assembled with what the page said — or, when it could not
// be read, with why not, in words the model can use. Not a search: the
// person named the page.
//
// Called from chatbot_consider_speaking in place of its own submit, for
// a direct address the speak policy already chose to answer. True when
// the reader took the turn: a fetch is on the wire and its completion
// submits the reply. False — off, no link, an image link (vision's), or
// the fetch could not be put on the wire — and the caller answers as it
// would have.
bool chatbot_link_maybe_submit(chatbot_state_t *st, const method_msg_t *msg);

// Free a page handed to chatbot_reply_submit. NULL is a no-op.
void chatbot_link_free(chatbot_link_t *link);

#endif // BM_CHATBOT_LINK_H
