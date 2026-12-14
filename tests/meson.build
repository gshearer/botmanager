# Cases for the silent-wrongness surfaces only: a wrong answer here is
# a secret in a log, a fetch of a private address, forged formatting,
# or a person's fact quietly overwritten. Everything else in the tree
# fails loudly and recoverably and is deliberately untested (SC-TEST).
test_harness = static_library('test_harness',
  'test.c',
  include_directories : include_directories('.'),
)

# The two core suites link only what they call; libcore resolves the
# clam() and allocator symbols util.c and colors.c reach for.
test_util = executable('test_util',
  'test_util.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

test_colors = executable('test_colors',
  'test_colors.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# Six renderers grew their own copy of this column arithmetic and the
# copies had started to disagree (OBS-8). One copy, one set of cases.
test_display = executable('test_display',
  'test_display.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

test_json = executable('test_json',
  'test_json.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The IRC parser is a plugin translation unit, so this suite compiles
# that one file directly — irc_parse.c calls nothing but clam() and libc,
# which is why it is a file of its own.
# The trust boundary the URL shortener rests on. token_parse decides what the
# off-host daemon will look up, url_valid decides what may reach a Location
# header, and both are compiled into the daemon and the plugin alike — so this
# is the one place a change to either is caught before it reaches two binaries.
test_shorturl_token = executable('test_shorturl_token',
  'test_shorturl_token.c',
  '../web/shorturl/src/token.c',
  '../web/shorturl/src/url.c',
  include_directories : [include_directories('.'),
                         include_directories('../web/shorturl')],
)

test_irc_parse = executable('test_irc_parse',
  'test_irc_parse.c',
  '../plugins/method/irc/irc_parse.c',
  include_directories : [include_directories('.'), inc_include, gen_include,
                         include_directories('../plugins/method/irc')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The third door onto the same defect the two wire folds closed: a clam
# message is framed as one line by every writer that takes it — the log
# file, the botmanctl stream, the no-subscriber printf — and its %s
# arguments carry whatever a caller had. A break in one forges a log
# entry, stamp and severity included. Driven through the public API,
# with a subscriber standing in for the writers.
test_clam = executable('test_clam',
  'test_clam.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The other half of the same wire irc_parse.c reads: what this driver
# hands the socket. A CR or an LF that survives the format ends the
# command there and the server runs the rest as a further one, from a
# bot that holds OPER, with nothing on the path reporting it. The fold
# has to be narrow — colour, bold and CTCP bytes are put in on purpose —
# so both directions are rows here. irc_protocol.c reaches for four
# symbols outside libc, so this suite stubs them and reads the bytes at
# the point they would leave the process; no core, no socket.
test_irc_protocol = executable('test_irc_protocol',
  'test_irc_protocol.c',
  '../plugins/method/irc/irc_protocol.c',
  include_directories : [include_directories('.'), inc_include, gen_include,
                         include_directories('../plugins/method/irc')],
  link_with : [test_harness],
)

# The DB facade decides things no engine ever sees — which statement it
# declined to send, which verb it sent instead. This suite drives it
# through a driver that runs no SQL and only records, so those decisions
# are what the cases read. No database is involved.
test_db_txn = executable('test_db_txn',
  'test_db_txn.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The cooldown ring is a plugin translation unit that calls nothing but
# libc, so this suite compiles that one file directly and links no core.
test_cooldown = executable('test_cooldown',
  'test_cooldown.c',
  '../plugins/bot/chat/cooldown.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/bot/chat')],
  link_with : [test_harness],
)

# The grammar /remind and /in read a moment with. A phrase read wrong
# stores a reminder for the wrong time and says nothing until it fires,
# so it is silent wrongness by construction; when.c is libc-only, so
# the one file compiles here directly.
test_when = executable('test_when',
  'test_when.c',
  '../plugins/bot/chat/when.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/bot/chat')],
  link_with : [test_harness],
)

# The chat plugin's drain for the async records core cannot see. A
# shutdown that returns early is silent until a reload lands on a
# running callback months later, which is exactly the silent-wrongness
# bar this directory is filtered to. hold.c includes no chat header —
# that is the property the whole scheme rests on — so this suite
# compiles the one file directly; inference_include is for the dlsym
# shim it calls llm_cancel_user through, and libcore resolves clam()
# and curl_request_cancel.
test_hold = executable('test_hold',
  'test_hold.c',
  '../plugins/bot/chat/hold.c',
  include_directories : [include_directories('.'), inc_include,
                         inference_include,
                         include_directories('../plugins/bot/chat')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The base prompt's block parser. It reads a file a human edits, which
# is the whole point of it existing, so malformed input is the expected
# case rather than the adversarial one — and a body that silently
# swallows the block below it reaches the model as prose. The suite
# compiles the one translation unit and stubs the single loader symbol
# it does not exercise; BASE_TXT_PATH makes the shipped document a case,
# because nothing else here would notice it stop validating.
test_baseprompt = executable('test_baseprompt',
  'test_baseprompt.c',
  '../plugins/bot/chat/baseprompt.c',
  c_args : ['-DBASE_TXT_PATH="' + meson.project_source_root()
            + '/personalities/base.txt"'],
  include_directories : [include_directories('.'), inc_include,
                         inference_include,
                         include_directories('../plugins/bot/chat')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The channel dossier's parse boundary: a model's answer in, checked
# changes out.
test_channel_answer = executable('test_channel_answer',
  'test_channel_answer.c',
  '../plugins/bot/chat/channel_answer.c',
  include_directories : [include_directories('.'), inc_include,
                         inference_include,
                         include_directories('../plugins/bot/chat')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# whenmoon's barrier for a deferred task that re-arms itself. A drain
# that returns while a body is still inside the plugin is a dlclose over
# live code and says nothing at the time — OBS-43 crashed a reload
# months after the chain was written. warm_chain.c includes no whenmoon
# header (that is the property the scheme rests on), so this suite
# compiles the one file directly; libcore is for the REAL task queues,
# and since no worker pool is started here a deferred sits in the timer
# queue and nothing runs it — exactly the determinism a drain test wants.
test_warm_chain = executable('test_warm_chain',
  'test_warm_chain.c',
  '../plugins/extension/whenmoon/warm_chain.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/extension/whenmoon')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The one predicate that decides whether a live WS subscription may be
# left alone (OBS-41). Both wrong answers are silent: "same" when the set
# changed leaves a market with no feed, and "differs" when it did not
# restores the ~17 s tick gap the diff exists to end. ws_binding.c
# includes no whenmoon header — the property that lets this suite compile
# it directly, as warm_chain.c does — and calls nothing but libc, so no
# core is linked.
test_ws_binding = executable('test_ws_binding',
  'test_ws_binding.c',
  '../plugins/extension/whenmoon/ws_binding.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/extension/whenmoon')],
  link_with : [test_harness],
)

# The satoshi arithmetic every armed whenmoon control is evaluated
# against (WM-NUMERAIRE-1). It decides how much real money a market may
# commit and every wrong answer it can give is silent: an inverted
# conversion, a leg misread as bitcoin, or a stack that moves with the
# bitcoin price and hands the drawdown breaker a dip to trip on.
# numeraire.c includes no whenmoon header — the leaf property
# warm_chain.c and ws_binding.c rest on — and calls nothing but libc and
# libm, so no core is linked.
test_numeraire = executable('test_numeraire',
  'test_numeraire.c',
  '../plugins/extension/whenmoon/numeraire.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/extension/whenmoon')],
  link_with : [test_harness],
  dependencies : [m_dep],
)

# The FACT-1 ladder is SQL, so its suite drives psql against the
# configured database inside a rolled-back transaction, and SKIPs when
# that database is unreachable. It needs no core symbols — only the
# statement, which memory.h carries.
test_fact_merge = executable('test_fact_merge',
  'test_fact_merge.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/bot/chat'),
                         include_directories(
                             '../plugins/extension/inference/engine')],
  link_with : [test_harness],
)

# Ingest idempotency (OBS-16) is one SQL statement and one unique index,
# so the only honest test of it runs them — same shape as fact_merge:
# psql inside a rolled-back transaction over TEMP tables that shadow the
# real ones, SKIP when the database is unreachable. The statement comes
# from knowledge_priv.h so it cannot drift from the one production
# sends, and that header is all this needs — no plugin symbols, hence
# no libcore.
# The two-channel merge. Both defects it guards aborted the daemon and
# neither was visible by reading, so the unit was split out of
# knowledge.c (knowledge_rank.c) to be compiled straight into this
# binary: it is pure, so no database, allocator or lock comes with it.
test_knowledge_rank = executable('test_knowledge_rank',
  'test_knowledge_rank.c',
  '../plugins/extension/inference/engine/knowledge_rank.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories(
                             '../plugins/extension/inference/engine')],
  link_with : [test_harness],
)

# The acquisition engine's HTML-to-text stripper. It fed every acquired
# chunk in the tree and spent months emitting 97-99% inline JavaScript
# without a word — a parser whose failure is a WEAKER DIGEST, never an
# error, which is why it needs rows. Pure but for core's entity decoder,
# so acquire_strip.c compiles straight in beside libcore; the image
# extractor it was split out of reaches the allocator, a lock and the
# config.
test_acq_strip = executable('test_acq_strip',
  'test_acq_strip.c',
  '../plugins/extension/inference/engine/acquire_strip.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories(
                             '../plugins/extension/inference/engine'),
                         include_directories('../plugins/service/searxng')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# When an article was published: the RSS/Atom/ISO shapes a feed writes,
# the page markup a link preview reads, and the URL path. Pure, so the one
# file links alone.
test_acq_date = executable('test_acq_date',
  'test_acq_date.c',
  '../plugins/extension/inference/engine/acquire_date.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories(
                             '../plugins/extension/inference/engine'),
                         include_directories('../plugins/service/searxng')],
  link_with : [test_harness],
)

# Acquisition's page-skip rules: the host cut from a search result, the
# verdict a fetch earns, and the shipped regex. Pure, so the one file
# links alone; the learning itself is SQL and is checked against the DB.
test_acq_skip = executable('test_acq_skip',
  'test_acq_skip.c',
  '../plugins/extension/inference/engine/acquire_skip_rule.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories(
                             '../plugins/extension/inference/engine'),
                         include_directories('../plugins/service/searxng')],
  link_with : [test_harness],
)

# The corpus binding `bot.<n>.corpus` carries: names, and the weights
# that let two bots share one ingested corpus at opposite strengths. Its
# whole failure mode is silent — a misread weight answers out of the
# wrong corpus and errors nowhere — and two of its readings are
# outright opposite (an unwritten weight against a written zero). Same
# pure unit as the merge above, compiled in the same way.
test_knowledge_corpus = executable('test_knowledge_corpus',
  'test_knowledge_corpus.c',
  '../plugins/extension/inference/engine/knowledge_rank.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories(
                             '../plugins/extension/inference/engine')],
  link_with : [test_harness],
)

# Corpus vectors in memory. A row that should have gone, or a vector under
# the wrong id, answers confidently from the wrong page and errors nowhere.
test_knowledge_cache = executable('test_knowledge_cache',
  'test_knowledge_cache.c',
  '../plugins/extension/inference/engine/knowledge_cache.c',
  '../plugins/extension/inference/engine/knowledge_rank.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories(
                             '../plugins/extension/inference/engine')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The engine's workers. Two digests of one page stored side by side delete
# each other, so "one at a time" is a data-loss promise, and a piece lost at
# stop is a job ctx nobody frees.
test_inf_work = executable('test_inf_work',
  'test_inf_work.c',
  '../plugins/extension/inference/engine/work.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories(
                             '../plugins/extension/inference/engine')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# What a reply cost. A misread field is a wrong bill and never an error.
test_llm_usage = executable('test_llm_usage',
  'test_llm_usage.c',
  '../plugins/extension/inference/engine/llm_usage_rule.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories(
                             '../plugins/extension/inference/engine')],
  link_with : [test_harness, libcore],
  dependencies : core_deps + [m_dep],
)

test_knowledge_dedup = executable('test_knowledge_dedup',
  'test_knowledge_dedup.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories(
                             '../plugins/extension/inference/engine')],
  link_with : [test_harness],
)

# The per-bot key accessors compose a key for ~110 call sites. Their one
# silent failure is a key too long to compose reading as the shorter key
# it truncates onto, so this suite drives kv.c's own table through the
# public accessors — kv_init() is DB-free, and nothing here flushes.
# `set bot` decides which real KV key a write lands on, and that pick has
# been wrong twice (OBS-54). A wrong form is a silent write to an
# adjacent registered knob, so the parse is a pure function and this is
# its table. No bot subsystem, no KV store, no daemon.
test_set_bot = executable('test_set_bot',
  'test_set_bot.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../core')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

test_kv_bot = executable('test_kv_bot',
  'test_kv_bot.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# 28 read sites wrote a knob's default a second time, downstream of the
# schema that already declared it (OBS-13). The pairs agreed, so what
# these cases hold is the property that made them agree by hand: a
# declaration is what the read answers with.
test_kv_default = executable('test_kv_default',
  'test_kv_default.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# kv_reset's correctness is a negative — the entry must be left CLEAN —
# and the flush that would expose it is the same flush the command
# issues on success, so a revert routed through apply_val re-persists the
# row it just dropped and says nothing at the time. These cases install a
# db driver that runs no SQL and records what the facade asked of it, so
# the statements are what they read; no database is involved.
test_kv_reset = executable('test_kv_reset',
  'test_kv_reset.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# kv_set() marks an entry dirty and returns; kv_flush() is the only
# writer, and a plugin unload's kv_reclaim_owned() used to free the entry
# without consulting the flag — so a value a plugin set reached no row
# and the free took the evidence. The failure is silent in both
# directions, and the worse one is the second: a cleared value that never
# landed leaves the older row to be adopted, so a strategy an operator
# DETACHED re-attaches itself on the next reload (OBS-59). Same recording
# driver as kv_reset above — the statements sent are the subject.
# The pull seam a mind uses to learn it is standing in a fight (#88).
# A registry holding a plugin's function pointer, joined into a prompt
# block: the join, the buffer-bounded length and the unload reclaim all
# fail silently, and the last one fails into freed memory.
test_bot_situation = executable('test_bot_situation',
  'test_bot_situation.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The pit's chatter ring, compiled straight in: it is plugin-internal and
# its arithmetic slices bytes into a prompt buffer, which is the one way
# it can be wrong without anybody noticing. libcore is here for
# color_translate and nothing else.
test_attack_chatter = executable('test_attack_chatter',
  'test_attack_chatter.c',
  '../plugins/feature/attack/attack_chatter.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/feature/attack')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

test_kv_reclaim = executable('test_kv_reclaim',
  'test_kv_reclaim.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# kv_get_str hands ~205 sites a pointer they use after the lock is
# gone. Both ways that promise can break are silent — a value rewritten
# under a reader, an entry freed under one — so this suite states the
# lifetime as pointer identity, which is red without a sanitizer.
test_kv_str = executable('test_kv_str',
  'test_kv_str.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The backpressure submit is the one call in the tree that parks a
# caller on a condition another host controls. Its bound is the whole
# protection and its failure is silent — a parked thread logs nothing —
# so this suite states the bound as elapsed milliseconds. It runs the
# real subsystem with the drain disabled (core.curl.max_active = 0), so
# no case touches the network.
test_curl_submit_wait = executable('test_curl_submit_wait',
  'test_curl_submit_wait.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# A plugin's stop() proves the negative core cannot: that no completion
# callback of its own is running or ever will be. The failure mode is
# silent in both directions — a drain that returns early lets deinit()
# tear down under a live callback, and a drain that never returns turns
# an unload into a hang — so this suite states both halves in elapsed
# milliseconds. Same fixture as curl_submit_wait: the real subsystem
# with core.curl.max_active = 0, so no case touches the network.
test_curl_flight = executable('test_curl_flight',
  'test_curl_flight.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The quiescence barrier asks cmd_inflight_owned() whether a command
# handler is running inside the mapping it is about to unmap. A wrong
# answer has no error path: the unload proceeds and the handler resumes
# at an address that is no longer code — measured as a SIGSEGV whose
# fault site was inside libc. A mapping is just an address range, so
# these cases need no dlopen; they drive cmd_invoke() and let a handler
# ask about its own address.
# The tokenizer takes a descriptor's maxlen on trust and fills one
# CMD_ARG_SZ row per argument, so registration is the only place that
# can establish maxlen fits the row. A missing gate has no error path:
# an over-declared argument writes into the next argument's row and the
# handler reads an argv the token after it overwrote.
test_cmd_argspec = executable('test_cmd_argspec',
  'test_cmd_argspec.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

test_cmd_inflight = executable('test_cmd_inflight',
  'test_cmd_inflight.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

test_cmd_usage_line = executable('test_cmd_usage_line',
  'test_cmd_usage_line.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The kraken WS multiplexer names a slot by its index in two places that
# outlive the lock hold which made the index true — across the reconcile
# emit window and across the ack round trip — while compaction reshuffles
# by swap-with-last. Every wrong answer is silent: fanout reads the
# subscriber list and never the slot table, so the damage lands on what
# the next reconcile decides to emit — a feed that never subscribes, an
# unsubscribe that never goes out. These cases drive the public surface
# only; the send stub is the interleaving control point.
# Gemini's slot table carries the same subject as kraken's — what the
# table BELIEVES the gateway holds against what it actually holds — but
# arrives at it through four divergences kraken does not have, because
# Gemini MD v2 echoes no req_id and so has no correlator ring. Every
# consequence is silent: fan-out never reads slot state, so a wrong
# belief corrupts only what the NEXT pass emits (OBS-42).
test_gemini_ws_channels = executable('test_gemini_ws_channels',
  'test_gemini_ws_channels.c',
  '../plugins/service/gemini/gemini_ws_channels.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/service/gemini'),
                         include_directories('../plugins/feature/exchange')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The alert geometry is a pure function of its arguments — no KV, no
# curl, no module state — which is the whole reason it is its own
# translation unit, and it is the one layer in that plugin whose wrong
# answer reaches a channel without a log line.
test_wxg_geo = executable('test_wxg_geo',
  'test_wxg_geo.c',
  '../plugins/service/weathergov/weathergov_geo.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/service/weathergov')],
  link_with : [test_harness, libcore],
  dependencies : core_deps + [m_dep],
)

test_coinbase_ws_channels = executable('test_coinbase_ws_channels',
  'test_coinbase_ws_channels.c',
  '../plugins/service/coinbase/coinbase_ws_channels.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/service/coinbase'),
                         include_directories('../plugins/feature/exchange')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The wikimedia parse layer is a pure function of its arguments — no
# KV, no curl, no module state — which is the whole reason it is its own
# translation unit.
test_wikimedia_parse = executable('test_wikimedia_parse',
  'test_wikimedia_parse.c',
  '../plugins/service/wikimedia/wikimedia_parse.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/service/wikimedia')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The oddsapi parse layer prices a game from its books, which is where a
# wrong number would be plausible. Fixtures are files, because the live
# replies recorded beside them are too large to inline.
test_oddsapi_parse = executable('test_oddsapi_parse',
  'test_oddsapi_parse.c',
  '../plugins/service/oddsapi/oddsapi_parse.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/service/oddsapi')],
  c_args : ['-DODDSAPI_FIXTURE_DIR="' + (meson.current_source_dir() / 'oddsapi') + '"'],
  link_with : [test_harness, libcore],
  dependencies : core_deps + [m_dep],
)

test_kraken_ws_channels = executable('test_kraken_ws_channels',
  'test_kraken_ws_channels.c',
  '../plugins/service/kraken/kraken_ws_channels.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/service/kraken'),
                         include_directories('../plugins/feature/exchange')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# A protocol plugin's deinit frees every WS subscriber node it issued,
# and the registry entry naming that plugin survives the unload — so
# after a reload the consumer's handle resolves to a live exchange again
# and a freed pointer reaches the revived driver. The second free has no
# error path: it is a [FATAL] on a stderr that is /dev/null, or, once the
# address has been reused, an innocent block released in silence. These
# cases drive the abstraction's public surface with a driver stub whose
# teardown frees what it issued, which is the whole mechanism.
test_exchange_ws_gen = executable('test_exchange_ws_gen',
  'test_exchange_ws_gen.c',
  '../plugins/feature/exchange/exchange_caps.c',
  '../plugins/feature/exchange/exchange_registry.c',
  '../plugins/feature/exchange/exchange_limiter.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/feature/exchange')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# Dropping a stale handle safely is not the same as coming back: after a
# provider reload the revived registration owns an empty slot table, and
# a consumer whose state is keyed to that registration is never told —
# whenmoon's market feed streamed nothing until an unrelated market
# command happened to rebuild it. The registration watch is that
# telling. These cases hold the contract the consumer leans on: fires on
# SUCCESS only, fresh and revived alike, and with no lock held, so the
# callback may subscribe again from inside the fire.
test_exchange_watch = executable('test_exchange_watch',
  'test_exchange_watch.c',
  '../plugins/feature/exchange/exchange_caps.c',
  '../plugins/feature/exchange/exchange_registry.c',
  '../plugins/feature/exchange/exchange_limiter.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/feature/exchange')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The method traffic counters are written by whatever thread replies —
# method_send holds no lock — and read under method_mutex into
# /show methods. A lost increment is silent and permanent, so these
# rows state the contract as exact arithmetic over the public surface:
# red under a plain -O2 build (lost updates) and red under
# -fsanitize=thread, with no daemon and no network.
test_method_stats = executable('test_method_stats',
  'test_method_stats.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The control socket serves several sessions at once and an async verb
# answers long after the dispatch that asked for it returned. Handing
# that answer to whoever the driver is serving at that instant is silent
# wrongness across a session boundary — one operator's output printed
# into another's terminal, on a path that runs with the credential
# context open. These cases drive the real driver over real AF_UNIX
# clients with three test verbs: one that answers from a pool worker,
# one that holds a dispatch window open while it does, and one that
# replies with the CR and LF a fetched title or a stored value carries
# — the frame is a line, so a reply that keeps them draws operator
# output of its own.
test_botmanctl_route = executable('test_botmanctl_route',
  'test_botmanctl_route.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# The shutdown reason is operator text that ends up on a wire where the
# line ending IS the message boundary — an IRC QUIT. A CR or LF that
# survived the copy would close that QUIT and deliver everything after
# it as a further command from an owner-level bot, and nothing on the
# path would report it. These cases hold the boundary that folds them.
test_shutdown_reason = executable('test_shutdown_reason',
  'test_shutdown_reason.c',
  include_directories : [include_directories('.'), inc_include],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

# A capability shim is told the vtable is present and then dereferences
# it again to reach the hook, both times unlocked, while the unloading
# plugin's deinit NULLs that field under the exchange lock. `/plugin
# reload kraken` cycles no dependent, so whenmoon dispatches straight
# through the window and the daemon dies on a stderr that is /dev/null.
# These cases race a dispatch pair against a registration cycle: SEGV
# pre-fix on a plain build, a reported read/write pair under TSan.
test_exchange_vt_race = executable('test_exchange_vt_race',
  'test_exchange_vt_race.c',
  '../plugins/feature/exchange/exchange_caps.c',
  '../plugins/feature/exchange/exchange_registry.c',
  '../plugins/feature/exchange/exchange_request.c',
  '../plugins/feature/exchange/exchange_retry.c',
  '../plugins/feature/exchange/exchange_limiter.c',
  include_directories : [include_directories('.'), inc_include,
                         include_directories('../plugins/feature/exchange')],
  link_with : [test_harness, libcore],
  dependencies : core_deps,
)

test('util', test_util)
test('colors', test_colors)
test('display', test_display)
test('json', test_json)
test('irc_parse', test_irc_parse)
test('irc_protocol', test_irc_protocol)
test('clam', test_clam)
test('shorturl_token', test_shorturl_token)
test('db_txn', test_db_txn)
test('cooldown', test_cooldown)
test('when', test_when)
test('hold', test_hold)
test('baseprompt', test_baseprompt)
test('channel_answer', test_channel_answer)
test('warm_chain', test_warm_chain)
test('fact_merge', test_fact_merge)
test('knowledge_rank', test_knowledge_rank)
test('knowledge_corpus', test_knowledge_corpus)
test('acq_strip', test_acq_strip)
test('acq_skip', test_acq_skip)
test('acq_date', test_acq_date)
test('knowledge_dedup', test_knowledge_dedup)
test('inf_work', test_inf_work)
test('llm_usage', test_llm_usage)
test('knowledge_cache', test_knowledge_cache)
test('kv_bot', test_kv_bot)
test('set_bot', test_set_bot)
test('kv_str', test_kv_str)
test('kv_default', test_kv_default)
test('kv_reset', test_kv_reset)
test('bot_situation', test_bot_situation)
test('attack_chatter', test_attack_chatter)
test('kv_reclaim', test_kv_reclaim)
test('curl_submit_wait', test_curl_submit_wait)
test('curl_flight', test_curl_flight)
test('cmd_argspec', test_cmd_argspec)
test('cmd_inflight', test_cmd_inflight)
test('cmd_usage_line', test_cmd_usage_line)
test('kraken_ws_channels', test_kraken_ws_channels)
test('wikimedia_parse', test_wikimedia_parse)
test('oddsapi_parse', test_oddsapi_parse)
test('gemini_ws_channels', test_gemini_ws_channels)
test('coinbase_ws_channels', test_coinbase_ws_channels)
test('wxg_geo', test_wxg_geo)
test('exchange_ws_gen', test_exchange_ws_gen)
test('exchange_watch', test_exchange_watch)
test('exchange_vt_race', test_exchange_vt_race)
test('method_stats', test_method_stats)
test('botmanctl_route', test_botmanctl_route)
test('shutdown_reason', test_shutdown_reason)
test('ws_binding', test_ws_binding)
test('numeraire', test_numeraire)
