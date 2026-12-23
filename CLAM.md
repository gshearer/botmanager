# CLAM Context Registry

CLAM is botmanager's internal log/event bus. Every line emitted via
`clam(sev, ctx, fmt, ...)` carries a **context string** (≤60 chars,
per `CLAM_CTX_SZ`) and a **message body** (≤1000 chars, per
`CLAM_MSG_SZ`). The body is **one line**: `clam()` drops a trailing
CR/LF and folds an interior one to a space, because every writer that
frames a message appends the newline itself — so a subscriber may frame
`m->msg` as a line without scrubbing it, and a `%s` argument cannot
forge one. Subscribers register a POSIX ERE that is matched
against `"<context> <body>"`; matching subscribers receive the
event via their callback. FATAL messages bypass the filter.

This file is the authoritative registry of every context string
emitted in the codebase — a map of where to point a subscriber
regex to watch a given subsystem. **Convention:** whenever a commit
introduces a new CLAM context, it updates this file in the same
commit, so the registry never drifts from the source.

## Subscriber API

```c
#include "clam.h"

static void my_cb(const clam_msg_t *m) {
  // m->sev, m->context[CLAM_CTX_SZ], m->msg[CLAM_MSG_SZ]
}

// Receive INFO + WARN + FATAL; only contexts starting "mw.coinbase.":
clam_subscribe("hotbot-coinbase", CLAM_INFO,
    "^mw\\.coinbase\\.", my_cb);
```

Pass `NULL` for the regex to receive every context. Use the
**second column** of the entries below as the basis for your
regex (the literal context portion, before any `<placeholder>`).

## Core (`core/`)

| Context | Source | Description |
|---|---|---|
| `bconf` | core/bconf.c | bot config IO |
| `bconf_exit` | core/bconf.c | bconf subsystem teardown |
| `bconf_init` | core/bconf.c | bconf subsystem init |
| `bot` | core/bot.c | bot lifecycle (generic) |
| `bot_add` | core/bot_cmd.c | `/bot add` command |
| `bot_bind` | core/bot_cmd.c | `/bot bind` command |
| `bot_bind_method` | core/bot.c | method-binding step on a bot |
| `bot_clear_namespace` | core/bot.c | clearing a bot's namespace binding |
| `bot_create` | core/bot.c | bot create path |
| `bot_del` | core/bot_cmd.c | `/bot del` command |
| `bot_destroy` | core/bot.c | bot destroy path |
| `bot_discover_user` | core/bot.c | per-bot user discovery |
| `bot_exit` | core/bot.c | bot subsystem teardown |
| `bot_init` | core/bot.c | bot subsystem init |
| `bot_msg` | core/bot.c | inbound message routed to a bot |
| `bot_reclaim` | core/bot.c | Class-A reclamation of a plugin's KV contributors and situation providers |
| `bot_register_driver_kv` | core/bot.c | per-driver KV registration |
| `bot_register_method_kv` | core/bot.c | per-method KV registration |
| `bot_release` | core/bot.c | a delivery running the driver teardown a reload deferred to it |
| `bot_restore` | core/bot.c | bot restore from persistent store |
| `bot_resume` | core/bot.c | re-attaching a bot to a reloaded driver/method |
| `bot_say` | core/bot_cmd.c | `/say` command (bot emits to a channel) |
| `bot_set_namespace` | core/bot.c | binding a namespace to a bot |
| `bot_start` | core/bot.c | bot start lifecycle hook |
| `bot_stop` | core/bot.c | bot stop lifecycle hook |
| `bot_suspend` | core/bot.c | detaching a bot across a plugin reload |
| `bot_unbind` | core/bot_cmd.c | `/bot unbind` command |
| `bot_unbind_method` | core/bot.c | method-unbinding step on a bot |
| `botmanctl` | core/botmanctl.c | botmanctl method driver |
| `clam_exit` | core/clam.c | clam subsystem teardown |
| `clam_init` | core/clam.c | clam subsystem init |
| `clam_reclaim` | core/clam.c | Class-A reclamation of a plugin's log subscribers |
| `clam_subscribe` | core/clam.c | clam subscribe surface |
| `clam_unsubscribe` | core/clam.c | clam unsubscribe surface |
| `cmd_bot_cleanup` | core/cmd.c | per-bot command-tree cleanup |
| `cmd_dispatch` | core/cmd.c | command dispatch (resolution + walk) |
| `cmd_dispatch_as` | core/cmd.c | dispatch on behalf of identity |
| `cmd_dispatch_resolved` | core/cmd.c | dispatch from pre-resolved node (NB1) |
| `cmd_exit` | core/cmd.c | command subsystem teardown |
| `cmd_init` | core/cmd.c | command subsystem init |
| `cmd_reclaim` | core/cmd.c | Class-A reclamation of a plugin's command subtrees |
| `cmd_register` | core/cmd.c | command-tree registration |
| `cmd_set_prefix` | core/cmd.c | command prefix change |
| `cmd_unregister` | core/cmd.c | command-tree unregistration |
| `curl` | core/curl.c | libcurl pool + sync/async events |
| `db` | core/db.c | DB subsystem events (driver-agnostic) |
| `db_exit` | core/db.c | DB subsystem teardown |
| `db_init` | core/db.c | DB subsystem init |
| `db_query` | core/db.c | synchronous DB query path |
| `db_query_async` | core/db.c | asynchronous DB query path |
| `db_query_stream` | core/db.c | streaming (row-callback) DB read path |
| `db_txn` | core/db.c | transaction path: statements, commit, rollback |
| `kv_bot_key` | core/kv.c | per-bot key composition refused as too long |
| `kv_claim_orphans` | core/kv.c | materialize schema-less DB KV rows |
| `kv_delete` | core/kv.c | single-key KV delete (admin `/db delete kv`) |
| `kv_delete_prefix` | core/kv.c | bulk KV delete |
| `kv_exit` | core/kv.c | KV subsystem teardown |
| `kv_flush` | core/kv.c | KV flush to DB |
| `kv_init` | core/kv.c | KV subsystem init |
| `kv_load` | core/kv.c | KV load from DB |
| `kv_orphans` | core/kv.c | orphaned-row report (admin `/db orphans kv`) |
| `kv_reclaim` | core/kv.c | Class-A reclamation of a plugin's KV entries |
| `kv_register` | core/kv.c | KV registration |
| `kv_register_nl` | core/kv.c | NL responder attach |
| `kv_reset` | core/kv.c | revert to the declared default (admin `set kv --delete`) |
| `main` | core/main.c | daemon entry / startup banner |
| `mem_exit` | core/alloc.c | tracked-allocator shutdown: per-block leak report + total |
| `method_capture` | core/method.c | a still-image capture orphaned by its consumer's unload |
| `method_eject` | core/method.c | participant removal (KICK/KILL) issued |
| `method_exit` | core/method.c | method subsystem teardown |
| `method_init` | core/method.c | method subsystem init |
| `method_register` | core/method.c | method driver registration |
| `method_release` | core/method.c | last reference gone, instance freed |
| `method_send` | core/method.c | method send (text) |
| `method_send_emote` | core/method.c | method send (emote) |
| `namespace` | core/namespace_util.c | namespace helpers |
| `namespace_auth` | core/namespace.c | namespace auth events |
| `namespace_delete` | core/namespace.c | namespace delete |
| `namespace_exit` | core/namespace.c | namespace subsystem teardown |
| `namespace_get` | core/namespace.c | namespace lookup |
| `namespace_group_create` | core/namespace.c | group create |
| `namespace_group_create_desc` | core/namespace.c | group description set on create |
| `namespace_group_delete` | core/namespace.c | group delete |
| `namespace_group_set_desc` | core/namespace.c | group description set |
| `namespace_init` | core/namespace.c | namespace subsystem init |
| `namespace_member_add` | core/namespace.c | group member add |
| `namespace_member_remove` | core/namespace.c | group member remove |
| `namespace_member_set_level` | core/namespace.c | group member level set |
| `namespace_tmfa` | core/namespace_tmfa.c | temporary MFA mint/refresh/expiry/eviction, QUIT drop, presence sweep |
| `namespace_user_add_mfa` | core/namespace_mfa.c | per-user MFA enroll |
| `namespace_user_create` | core/namespace.c | user create |
| `namespace_user_create_nopass` | core/namespace.c | user create (no password) |
| `namespace_user_delete` | core/namespace.c | user delete |
| `namespace_user_remove_mfa` | core/namespace_mfa.c | per-user MFA unenroll |
| `namespace_user_reset_password` | core/namespace.c | password reset |
| `namespace_user_set_password` | core/namespace.c | password set |
| `method_set_state` | core/method.c | method state transition |
| `method_subscribe` | core/method.c | method subscribe |
| `method_unregister` | core/method.c | method driver unregistration |
| `method_unsubscribe` | core/method.c | method unsubscribe |
| `plugin` | core/plugin.c | plugin discovery + load + lifecycle |
| `plugin_audit` | core/plugin.c | teardown audit: references still pointing into a plugin's mapping |
| `plugin_reclaim` | core/plugin.c | teardown sweep: mapping lookup for the Class-A reclamation |
| `pool` | core/pool.c | worker pool runtime events |
| `pool_exit` | core/pool.c | worker pool teardown |
| `pool_init` | core/pool.c | worker pool init |
| `pool_shutdown` | core/pool.c | worker pool shutdown drain |
| `proc` | core/proc.c | child-process spawn / wait (`PROC_CTX`) |
| `resolve` | core/resolve.c | identity resolution path |
| `set user pass` | core/namespace_cmd.c | admin password reset — the actor of a reset, and a reset refused for being asked in public |
| `sig_exit` | core/sig.c | signal subsystem teardown |
| `sig_init` | core/sig.c | signal subsystem init |
| `sock` | core/sock.c | core socket helpers |
| `task_add_persist` | core/task.c | persistent task registration |
| `task_cancel` | core/task.c | task cancel surface |
| `task_exit` | core/task.c | task scheduler teardown |
| `task_finish` | core/task.c | task completion path |
| `task_init` | core/task.c | task scheduler init |
| `task_submit` | core/task.c | task submit surface |
| `urlgrabber` | plugins/feature/urlgrabber/*.c | URL-title watcher (detect, fetch, announce) |
| `util` | core/util.c | shared utility helpers |

## Cross-plugin contracts (`include/`)

| Context | Source | Description |
|---|---|---|
| `stockquote` | include/stockquote.h | provider-neutral stock-quote contract; capability-resolution shims (no provider loaded / missing symbol) |
| `url_offer` | emitted: any plugin · consumed: plugins/feature/urlgrabber | a plugin offers a URL **it just printed** for title-grabbing. Payload is exactly `<bot> <method> <channel> <url>`, all four fields space-free, at `CLAM_INFO`. It is an event rather than a call because `PLUGIN.md §Layer Rules` forbids an extension from depending on a feature (searxng, the first offerer, may not call urlgrabber). An offer is a **candidate, not an order**: the consumer still applies its own per-channel opt-in, media-extension and private-host filters, so offering costs nothing and guarantees nothing. Offerers must not exceed `CLAM_MSG_SZ` — clam truncates silently, and half a URL is worse than none |

## Service plugins (`plugins/service/`)

| Context | Source | Description |
|---|---|---|
| `coinbase` | plugins/service/coinbase/ | top-level coinbase plugin (`CB_CTX`) |
| `coinmarketcap` | plugins/service/coinmarketcap/coinmarketcap.c | CMC client (`CMC_CTX`) |
| `gemini` | plugins/service/gemini/gemini_sign.c | top-level gemini plugin (`GEM_CTX`) |
| `gemini.ws` | plugins/service/gemini/gemini_ws_channels.c | gemini WS transport (generic) |
| `gemini.ws.md` | plugins/service/gemini/gemini_ws_channels.c | gemini WS Market Data v2 |
| `gemini.ws.oe` | plugins/service/gemini/gemini_ws_channels.c | gemini WS Order Events |
| `giphy` | plugins/service/giphy/giphy.c | Giphy GIF API client (`GIPHY_CTX`) |
| `giphy.cmd` | plugins/service/giphy/giphy_cmd.c | `!giphy` GIF search, the giphy plugin's own command surface (`GIPHY_CMD_CTX`) |
| `kraken` | plugins/service/kraken/kraken_sign.c | top-level kraken plugin (`KR_CTX`) |
| `nylottery` | plugins/service/nylottery/nylottery.c | Powerball / Mega Millions draws from data.ny.gov, keyless (`NYLOTTERY_CTX`) |
| `nylottery.cmd` | plugins/service/nylottery/nylottery_cmd.c | `!lotto` winning numbers, the nylottery plugin's own command surface (`NYLOTTERY_CMD_CTX`) |
| `oddsapi` | plugins/service/oddsapi/oddsapi.c | The Odds API — betting lines, futures, scores; one INFO line per paid pull (`ODDSAPI_CTX`) |
| `openweather` | plugins/service/openweather/openweather.c | OpenWeather API (`OW_CTX`) |
| `rawg` | plugins/service/rawg/rawg.c | RAWG video-games database API (`RAWG_CTX`) |
| `reachyapi` | plugins/service/reachyapi/reachyapi.c | Reachy Mini robot daemon REST client — moves, motors, volume, sound, tracking, DoA (`REACHYAPI_CTX`) |
| `oddsapi.cmd` | plugins/service/oddsapi/oddsapi_cmd.c | `show odds` (and `!odds` / `!scores` as they land), the oddsapi plugin's own command surface (`ODDSAPI_CMD_CTX`) |
| `rawg.cmd` | plugins/service/rawg/rawg_cmd.c | `!rawg` video-game info, the rawg plugin's own command surface (`RAWGCMD_CTX`) |
| `searxng` | plugins/service/searxng/searxng.c | SearXNG service client (`SXNG_CTX`) |
| `shorturl` | plugins/service/shorturl/shorturl.c | mints short links into the `urls` table an off-host FastCGI daemon resolves (`SU_CTX`) |
| `tmdb` | plugins/service/tmdb/tmdb.c | The Movie Database API (`TMDB_CTX`) |
| `tmdb.cmd` | plugins/service/tmdb/tmdb_cmd.c | `!tmdb` movie/TV/actor info, the tmdb plugin's own command surface (`TMDBCMD_CTX`) |
| `weathergov` | plugins/service/weathergov/weathergov.c | National Weather Service (weather.gov) API client (`WXG_CTX`) |
| `wikimedia` | plugins/service/wikimedia/wikimedia.c | Wikidata claims + Wikipedia prose, keyless (`WIKIMEDIA_CTX`) |
| `wordnik` | plugins/service/wordnik/wordnik.c | Wordnik word-of-the-day API (`WORDNIK_CTX`) |
| `wordnik.cmd` | plugins/service/wordnik/wordnik_cmd.c | `!wotd` word of the day, the wordnik plugin's own command surface (`WORDNIK_CMD_CTX`) |
| `yahoofinance` | plugins/service/yahoofinance/yahoofinance.c | Yahoo Finance stock-quote provider (`YF_CTX`) |

## Command-surface plugins

Filed by domain, not by bucket — see `PLUGIN.md §Layer Rules`. The source
column is authoritative; paths span `plugins/extension/`, `plugins/feature/`,
and `plugins/misc/` now that the PTREE reorg has dissolved the legacy `cmd/`
bucket.

A **leaf service that carries its own command surface** is listed under
Service plugins above, not here: its command TU emits a dotted sub-context
beneath the plugin's root (`giphy.cmd`), so one `^giphy` subscriber sees both
halves. Same shape as `gemini` / `gemini.ws`.

| Context | Source | Description |
|---|---|---|
| `ask` | plugins/extension/inference/ask/ask_cmd.c | `!ask` one-shot LLM command (`ASK_CMD_CTX`) |
| `claude` | plugins/extension/inference/claude/claude.c | `/claude` bridge command (`CLAUDE_CTX`) |
| `crypto` | plugins/feature/crypto/crypto.c · plugins/feature/crypto/crypto_lists.c | `/crypto` price command and its per-namespace symbol lists (`CRYPTO_CTX`) |
| `imagine` | plugins/extension/inference/imagine/imagine_cmd.c (`IMG_CMD_CTX`) | `!imagine` text-to-image command, over the inference engine's `image` kind |
| `reachycmd` | plugins/feature/reachycmd/reachycmd.c | `/bot <name> …` and `/show bot <name> robot\|moves` — the Reachy Mini's bot-scoped verbs (`REACHYCMD_CTX`) |
| `searxng` | plugins/extension/inference/search/searxng_cmd.c | `!search` / `!image` / `!news` / `!video` / `!music` command surface (`SEARXNG_CMD_CTX`) — shares the root context with the `searxng` service above |
| `stock` | plugins/feature/stock/stock.c · plugins/feature/stock/stock_lists.c | `!stock` quote command and its per-namespace symbol lists (`STOCK_CTX`) |
| `weather` | plugins/feature/weather/weather.c | `/weather` command (`WEATHER_CTX`) |
| `wiki` | plugins/feature/wiki/wiki.c · plugins/feature/wiki/wiki_render.c | `!wiki` — the deterministic Wikidata / Wikipedia surface over the `wikimedia` service (`WIKI_CTX`) |

## Method plugins (`plugins/method/`)

| Context | Source | Description |
|---|---|---|
| `chandoss` | plugins/bot/chat/channel_dossier.c | the channel dossier — each weekly reading, and every one that failed or answered unusably (`CHANDOSS_CTX`) |
| `chatbot` | plugins/bot/chat/chatbot.c · plugins/bot/chat/reply.c · plugins/bot/chat/volunteer.c · plugins/bot/chat/baseprompt.c · plugins/bot/chat/personality.c | conversational observe/classify trace + volunteer-to-speak path + the base-prompt loader's refusals + `send_reply_line`'s wire gates (line budget, SKIP, CV-13, borrowed speaker tag, room echo) |
| `deauth` | plugins/bot/chat/dispatch.c | temp-MFA drop for the caller's hostmask |
| `deferred` | plugins/bot/chat/deferred.c | the deferred spine — schedule, claim, delivery and fire-time permission refusals for `chat_deferred` (`DEFERRED_CTX`) |
| `dossier` | plugins/bot/chat/dossier.c | dossier subsystem |
| `extract` | plugins/bot/chat/extract.c | LLM-driven fact extraction |
| `persona_reply` | plugins/bot/chat/persona_reply.c | the `bot_driver_t.persona_reply` slot — a command surface borrowing the bot's voice; logs a declined model, an unloadable persona and an unbound chat model (`PERSONA_REPLY_CTX`) |
| `followups` | plugins/bot/chat/followups.c | the follow-ups chore — a plan whose date has passed claimed once, and the question held until its subject turns up (`FOLLOWUPS_CTX`) |
| `identify` | plugins/bot/chat/dispatch.c | `!identify` auth + temp-MFA mint |
| `interject` | plugins/bot/chat/volunteer.c | chatbot interjection scoring |
| `interpret` | plugins/bot/chat/interpret.c | interpreted command output — reply-sink capture open/close + cue hand-off (`INTERPRET_CTX`) |
| `irc` | plugins/method/irc/irc_protocol.c | IRC method driver |
| `memory` | plugins/bot/chat/memory_rag.c | chat memory subsystem + RAG |
| `nl_bridge` | plugins/bot/chat/reply.c | natural-language bridge surface |
| `rag` | plugins/bot/chat/reply.c | what retrieval actually put in the prompt. Conversation memory: one `trace=inject` line per surviving RECENT CONVERSATION row (`src=recall` vs `src=mention`, with cosine) plus a `trace=block` summary. Knowledge: one `trace=kinject` line per surviving chunk carrying `corpus=` and `age=` plus a `trace=kblock` summary — **`corpus` has no other reporter**, since a bot's corpora are ranked as one pool and the block itself names only the list |
| `nl_observe` | plugins/bot/chat/nl_observe.c | post-dispatch chat observer (`OBS_CTX`) |
| `occasions` | plugins/bot/chat/occasions.c | the occasions chore — a birthday claimed for the year and the wish held until its subject turns up (`OCCASIONS_CTX`) |
| `pricewatch` | plugins/bot/chat/pricewatch.c | the price watch — watchlist curation, the ticker sweep, and each crossing claimed once into a deferred report (`PRICEWATCH_CTX`) |
| `reachy` | plugins/method/reachy/reachy.c | Reachy Mini method driver — the ear (bridge long-poll, transcription, attention gate, delivery) and the mouth (speech queue, synthesis, upload, playback pacing) (`REACHY_CTX`) |
| `reception` | plugins/bot/chat/reception.c | the reception chore — each verdict, and every judge call that failed or answered unusably (`RECEPTION_CTX`) |
| `register` | plugins/bot/chat/dispatch.c | `/register` user creation |
| `soul` | plugins/bot/chat/soul.c | per-bot heartbeat — chore scheduling, the weather watch, the generic claim ledger, mute skips (`SOUL_CTX`) |
| `vision` | plugins/bot/chat/vision.c | image-intent path |
| `linkread` | plugins/bot/chat/link.c | the link reader — each page read or not, with the reason the model was given (`LINK_CTX`) |
| `look` | plugins/bot/chat/look.c | `/look`: a camera frame that could not be shown to the model |
| `voice` | plugins/bot/chat/voice.c | the voice governor — every unprompted cue a budget or a quiet window held back, and why (`VOICE_CTX`) |

## Extension plugins (`plugins/extension/`)

The command surfaces filed beside these engines (`ask`, `claude`,
`imagine`, `searxng`) are listed under Command-surface plugins above.

| Context | Source | Description |
|---|---|---|
| `acquire` | plugins/extension/inference/engine/acquire_digest.c | autonomous knowledge acquire (`ACQUIRE_CTX`) |
| `inference` | plugins/extension/inference/engine/inference.c | inference engine top-level (`INFERENCE_CTX`) |
| `knowledge` | plugins/extension/inference/engine/knowledge_file.c | knowledge corpus subsystem |
| `llm` | plugins/extension/inference/engine/llm.c, llm_cmd.c, llm_usage.c | LLM engine and the `/llm` command surface |
| `llm:refresh`, `llm:probe_dim`, `llm:anthropic`, `llm:anthropic:sse`, `llm:google`, `llm:usage` | plugins/extension/inference/engine/llm_cmd.c, llm_anthropic.c, llm_google.c, llm_usage_rule.c | a provider reply that was not valid JSON — the context names the reader that was handed it (`json_parse_buf`) |
| `llm.unmap` | plugins/extension/inference/engine/llm.c | replies dropped because their requester was unloaded, and callbacks still running in a departing mapping (`LLM_UNMAP_CTX`). **Its own context so it can be subscribed without the engine's other forty lines** — a dropped reply has no path back to its caller, so this bus is the notification |

## Feature plugins (`plugins/feature/`)

| Context | Source | Description |
|---|---|---|
| `attack` | plugins/feature/attack/ | duelling pit: schema, turn engine, round/score SQL (`ATK_CTX`) |
| `exchange` | plugins/feature/exchange/ | feature_exchange abstraction (`EXCHANGE_CTX`) |
| `featreq` | plugins/feature/featreq/ | feature-request board: schema, file, status, note, list (`FR_CTX`) |
| `note` | plugins/feature/note/ | user-to-user notes: schema, leave, claim + deliver (`NOTE_CTX`) |
| `strategy.example_sma_cross` | plugins/extension/whenmoon/strategy/example_sma_cross/ | example SMA strategy log (`ESC_LOG_CTX`) |
| `strategy.juggernaut` | plugins/extension/whenmoon/strategy/juggernaut/ | juggernaut strategy log (`JUG_LOG_CTX`) |
| `strategy.mako` | plugins/extension/whenmoon/strategy/mako/ | mako strategy log (`MAKO_LOG_CTX`) |
| `strategy.squall` | plugins/extension/whenmoon/strategy/squall/ | squall strategy log (`SQUALL_LOG_CTX`) |
| `strategy.keel` | plugins/extension/whenmoon/strategy/keel/ | keel strategy log (`KEEL_LOG_CTX`) |
| `strategy.capstan` | plugins/extension/whenmoon/strategy/capstan/ | capstan strategy log (`CAPSTAN_LOG_CTX`) |
| `strategy.fathom` | plugins/extension/whenmoon/strategy/fathom/ | fathom strategy log (`FATHOM_LOG_CTX`) |
| `strategy.kedge` | plugins/extension/whenmoon/strategy/kedge/ | kedge strategy log (`KDG_LOG_CTX`) |
| `strategy.sextant` | plugins/extension/whenmoon/strategy/sextant/ | sextant census-probe strategy log (`SXT_LOG_CTX`) |
| `strategy.testing` | plugins/extension/whenmoon/strategy/testing/ | testing strategy log (`TST_LOG_CTX`) |
| `strategy.gale` | plugins/extension/whenmoon/strategy/gale/ | gale strategy log (`GALE_LOG_CTX`) |
| `userquote` | plugins/feature/userquote/ | quote book: schema, add/recall/del, migration (`UQ_CTX`) |
| `whenmoon` | plugins/extension/whenmoon/ | top-level whenmoon (`WHENMOON_CTX`) |
| `whenmoon mw` | plugins/extension/whenmoon/mw.c | marketwatch subsystem op log (`MW_CTX`) |
| `whenmoon.backtest` | plugins/extension/whenmoon/backtest.c | backtest engine (`WM_BT_CTX`) |
| `whenmoon.bt.report` | plugins/extension/whenmoon/wm_bt_report.c | backtest report emit warnings (`WM_BT_REPORT_CTX`) |
| `whenmoon.dl` | plugins/extension/whenmoon/dl_coverage.c | download / job-table events (`WM_DL_CTX`) |
| `whenmoon.live` | plugins/extension/whenmoon/live.c | live-trading runtime (`WM_LIVE_CTX`) |
| `whenmoon.sweep` | plugins/extension/whenmoon/sweep.c | strategy sweep runner (`WM_SWEEP_CTX`) |

## Misc plugins (`plugins/misc/`)

| Context | Source | Description |
|---|---|---|
| `calendar` | plugins/misc/calendar/calendar.c | `!calendar` toy; context declared for the plugin's command registration (`CALENDAR_CTX`) — the toy itself logs nothing |
| `coinflip` | plugins/misc/coinflip/coinflip.c | `!coinflip` toy; context declared for the plugin's command registration (`COINFLIP_CTX`) — the toy itself logs nothing |
| `dice` | plugins/misc/dice/dice.c | `!dice` toy; context declared for the plugin's command registration (`DICE_CTX`) — the toy itself logs nothing |
| `roulette` | plugins/misc/roulette/roulette.c | `!roulette` toy; logs only the IRC-operator KILL branch (`ROULETTE_CTX`) |

## Marketwatch event topics — `mw.<exch>.<event>.<id>`

These are emitted at `CLAM_INFO` with a single-line JSON body in
the message. Subscribe with regexes anchored at `^mw\.`. The
exchange name uses canonical lowercase form (`coinbase`, `kraken`,
`gemini`); product ids use canonical hyphenated form (`BTC-USD`,
not Kraken's `XXBTZUSD` or Gemini's `btcusd`). Every body field
named `ts` is wall-clock epoch milliseconds (via `wm_now_ms()`),
not the monotonic clock.

### Price-move detectors (MW-3 / MW-4)

| Context pattern | When emitted | Body fields |
|---|---|---|
| `mw.<exch>.hot.<id>` | Pair entered HOT state (one or more signals crossed). | `ts, exch, id, price, pct_24h, vel_pct, vel_window_min, vol_z, hi_24h, lo_24h, vol_24h_q, trigger, state="hot"` |
| `mw.<exch>.cool.<id>` | Pair returned to baseline (post-hysteresis + cooldown). | Same shape; `trigger=""`, `state="cool"`. |
| `mw.<exch>.upd.<id>` | Pair still HOT; throttled re-emit (interval = `upd_throttle_sec`). | Same shape; `state="upd"`. |

`vol_z` is the rolling-mean+stdev z-score of the just-pushed
`vol_24h_quote` against the per-pair ring history (excluding the
just-pushed entry). One-sided (positive z only). Renders as `null`
when the exchange does not ship `vol_24h_quote` (Gemini pricefeed)
or the ring holds fewer than `MW_VOL_Z_MIN_SAMPLES` finite samples.

#### Trigger token values

`trigger` is a `+`-joined string built from the bitset of signals
that fired on the emitting tick. Possible tokens:

- `pct_24h` — `|pct_24h|` crossed the `pct_24h_thresh_x100` threshold.
- `velocity` — short-window % change crossed `vel_pct_thresh_x100`.
- `brk_hi` — this tick set a new 24h high.
- `brk_lo` — this tick set a new 24h low.
- `vol_z` — positive volume z-score crossed `vol_z_thresh_x100`.

### Lifecycle detectors (MW-5)

Pure edge triggers — no state machine, no hysteresis, no
cooldown — driven by per-pair `last_seen_tick` comparison against
a monotonic per-exchange tick counter. Emits on the **second** tick
after a listing/status change is observed; the bootstrap tick on
enable suppresses all three event types (every pair would
otherwise emit `add`). A disable + re-enable cycle re-triggers the
bootstrap path (`tick_id` resets to 0 on disable).

| Context pattern | When emitted | Body fields |
|---|---|---|
| `mw.<exch>.add.<id>` | New listing appeared (slot inserted on a non-bootstrap tick). | `ts, exch, id, price, status, pct_24h, vol_24h_q, state="add"` |
| `mw.<exch>.rem.<id>` | Listing disappeared (populated slot not refreshed this tick). | `ts, exch, id, last_price, last_status, last_seen_polls, state="rem"` |
| `mw.<exch>.stat.<id>` | Per-pair status flipped (`status` differs from the previous observation). | `ts, exch, id, price, prev_status, new_status, state="stat"` |

`status`, `prev_status`, `new_status`, `last_status` use the
canonical token set from `exchange_ticker_status_t`: `online`,
`offline`, `limit_only`, `post_only`, `unknown`.

`last_price` reads from the newest entry in the pair's ring at
the time of removal (the pair's last successful tick). It renders
`null` when the ring was empty (vanishingly rare — would require
removal on the very tick the pair was inserted, which is
suppressed by bootstrap).

`last_seen_polls` is the count of consecutive missed ticks at
which the REM fired — typically `1`, because the rem-sweep
tombstones a slot on the first missed tick.

If `n == 0` for a tick but the previous tick observed ≥100 pairs,
the rem-sweep is **skipped** and a single `WARN` is logged instead
(treated as a likely API outage rather than a mass-delisting).

### Example subscriber: IRC channel announcer

```c
// Receive all marketwatch HOT events from any exchange; format
// for an arbitrary IRC channel.
clam_subscribe("hotbot", CLAM_INFO, "^mw\\.[^.]+\\.hot\\.",
    my_irc_emit_cb);

// Subscribe to lifecycle events (listings) on a single exchange:
clam_subscribe("listings-kraken", CLAM_INFO,
    "^mw\\.kraken\\.(add|rem|stat)\\.", my_listing_cb);
```
