// botmanager — MIT
// earbridge: the robot's ear. Shared microphone capture on the Reachy Mini's
// CM4, segmented into utterances by the XMOS hardware VAD and served to
// botman over HTTP long-poll.

#define EARBRIDGE_INTERNAL
#include "earbridge.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static eb_slot_t       eb_slots[EB_SLOTS];
static pthread_mutex_t eb_mtx;
static pthread_cond_t  eb_cv;
static uint32_t        eb_seq;

// Written by the VAD thread every poll, read by the capture thread every
// 20 ms period. The angle is only ever consumed at utterance open.
static atomic_bool  eb_vad_speech;
static _Atomic float eb_vad_angle;

// Set by the signal handler and read by every thread. A lock-free C11
// atomic, not volatile sig_atomic_t: that type is safe between a handler and
// the thread it interrupted, and says nothing about the other five (TSan
// flagged the VAD thread's read, 2026-09-28).
static atomic_int eb_stop;
static eb_stats_t eb_stats;

// Sized from --max-s at startup and reused; see eb_slot_t on why nothing
// here is allocated per utterance.
static size_t   eb_wav_max;
static uint8_t *eb_send_buf;

static eb_lane_t eb_utt_lane = {
  .mtx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER
};
static eb_lane_t eb_frame_lane = {
  .mtx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER
};

// The one buffer a frame is encoded into; the frame lane is its only user.
static uint8_t *eb_frame_buf;

static void
eb_usage(const char *argv0)
{
  fprintf(stderr,
    "usage: %s [options]\n"
    "\n"
    "  --daemon-url URL  reachy daemon, for the VAD   (default %s)\n"
    "  --port N          listen port                  (default %d)\n"
    "  --take MODE       ch0 | ch1 | mix              (default ch0)\n"
    "  --pre-ms N        pre-roll kept before speech  (default %d)\n"
    "  --hang-ms N       silence that ends utterance  (default %d)\n"
    "  --min-ms N        discard utterances shorter   (default %d)\n"
    "  --max-s N         force-close after            (default %d)\n"
    "  --poll-hz N       VAD polls per second         (default %d)\n"
    "  --floor-db N      discard utterances quieter,  (default %.0f)\n"
    "                    measured as the loudest %d ms window in dBFS;\n"
    "                    -90 or below passes everything\n"
    "  --open-db N       loudness that also opens an  (default %.0f)\n"
    "                    utterance, beside the VAD; 0 = VAD only\n"
    "  --camera PATH     camera IPC socket            (default %s)\n"
    "\n"
    "Serves GET /utt?after=<seq>&wait=<ms>, GET /frame.jpg and GET /health.\n"
    "Captures via the shared dsnoop PCM and the daemon's camera socket:\n"
    "the robot daemon keeps the mic and the camera.\n",
    argv0, EB_DAEMON_DEFAULT, EB_PORT_DEFAULT, EB_PRE_MS_DEFAULT,
    EB_HANG_MS_DEFAULT, EB_MIN_MS_DEFAULT, EB_MAX_S_DEFAULT,
    EB_POLL_HZ_DEFAULT, (double)EB_FLOOR_DB_DEFAULT, EB_FLOOR_WIN_MS,
    (double)EB_OPEN_DB_DEFAULT, EB_CAMERA_SOCKET_DEFAULT);
}

static bool
eb_parse_daemon_url(const char *url, eb_cfg_t *cfg)
{
  const char *host = url;
  const char *colon;
  size_t len;

  if(strncmp(host, "http://", 7) == 0)
    host += 7;

  cfg->daemon_port = 80;

  if((colon = strchr(host, ':')) != NULL)
  {
    cfg->daemon_port = (uint16_t)strtoul(colon + 1, NULL, 10);
    len = (size_t)(colon - host);
  }

  else
    len = strlen(host);

  if(len == 0 || len >= sizeof(cfg->daemon_host))
    return(false);

  memcpy(cfg->daemon_host, host, len);
  cfg->daemon_host[len] = '\0';

  if(cfg->daemon_port == 0)
    return(false);

  return(true);
}

static bool
eb_parse_args(int argc, char **argv, eb_cfg_t *cfg)
{
  int i = 1;

  memset(cfg, 0, sizeof(*cfg));
  cfg->port = EB_PORT_DEFAULT;
  cfg->pre_ms = EB_PRE_MS_DEFAULT;
  cfg->hang_ms = EB_HANG_MS_DEFAULT;
  cfg->min_ms = EB_MIN_MS_DEFAULT;
  cfg->max_s = EB_MAX_S_DEFAULT;
  cfg->poll_hz = EB_POLL_HZ_DEFAULT;
  cfg->floor_db = EB_FLOOR_DB_DEFAULT;
  cfg->open_db = EB_OPEN_DB_DEFAULT;
  cfg->take = EB_TAKE_CH0;
  strlcpy(cfg->camera_socket, EB_CAMERA_SOCKET_DEFAULT,
      sizeof(cfg->camera_socket));

  if(!eb_parse_daemon_url(EB_DAEMON_DEFAULT, cfg))
    return(false);

  while(i < argc)
  {
    const char *arg = argv[i];
    const char *val = (i + 1 < argc) ? argv[i + 1] : NULL;

    if(val == NULL)
    {
      fprintf(stderr, "earbridge: %s requires a value\n", arg);
      return(false);
    }

    if(strcmp(arg, "--daemon-url") == 0)
    {
      if(!eb_parse_daemon_url(val, cfg))
      {
        fprintf(stderr, "earbridge: cannot parse --daemon-url %s\n", val);
        return(false);
      }
    }

    else if(strcmp(arg, "--port") == 0)     cfg->port = (uint16_t)strtoul(val, NULL, 10);
    else if(strcmp(arg, "--pre-ms") == 0)   cfg->pre_ms = (uint32_t)strtoul(val, NULL, 10);
    else if(strcmp(arg, "--hang-ms") == 0)  cfg->hang_ms = (uint32_t)strtoul(val, NULL, 10);
    else if(strcmp(arg, "--min-ms") == 0)   cfg->min_ms = (uint32_t)strtoul(val, NULL, 10);
    else if(strcmp(arg, "--max-s") == 0)    cfg->max_s = (uint32_t)strtoul(val, NULL, 10);
    else if(strcmp(arg, "--poll-hz") == 0)  cfg->poll_hz = (uint32_t)strtoul(val, NULL, 10);
    else if(strcmp(arg, "--floor-db") == 0) cfg->floor_db = strtof(val, NULL);
    else if(strcmp(arg, "--open-db") == 0)  cfg->open_db = strtof(val, NULL);

    else if(strcmp(arg, "--camera") == 0)
    {
      if(strlcpy(cfg->camera_socket, val, sizeof(cfg->camera_socket))
          >= sizeof(cfg->camera_socket))
      {
        fprintf(stderr, "earbridge: --camera path is too long for a socket\n");
        return(false);
      }
    }

    else if(strcmp(arg, "--take") == 0)
    {
      if(strcmp(val, "ch0") == 0)      cfg->take = EB_TAKE_CH0;
      else if(strcmp(val, "ch1") == 0) cfg->take = EB_TAKE_CH1;
      else if(strcmp(val, "mix") == 0) cfg->take = EB_TAKE_MIX;

      else
      {
        fprintf(stderr, "earbridge: --take must be ch0, ch1 or mix\n");
        return(false);
      }
    }

    else
    {
      fprintf(stderr, "earbridge: unknown option %s\n", arg);
      return(false);
    }

    i += 2;
  }

  if(cfg->port == 0 || cfg->max_s == 0 || cfg->poll_hz == 0)
  {
    fprintf(stderr, "earbridge: --port, --max-s and --poll-hz must be non-zero\n");
    return(false);
  }

  // A pre-roll at or beyond the cap would leave no room for live audio.
  if(cfg->pre_ms >= cfg->max_s * 1000)
  {
    fprintf(stderr, "earbridge: --pre-ms must be less than --max-s\n");
    return(false);
  }

  // dBFS is measured against full scale, so a positive floor is unreachable
  // by construction and would silently discard every utterance forever.
  if(cfg->floor_db > 0.0f || cfg->open_db > 0.0f)
  {
    fprintf(stderr, "earbridge: --floor-db and --open-db are dBFS and must be <= 0\n");
    return(false);
  }

  return(true);
}

static void
eb_on_signal(int sig)
{
  (void)sig;

  eb_stop = 1;
}

static bool
eb_install_signals(void)
{
  struct sigaction sa;

  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = eb_on_signal;

  // No SA_RESTART: a blocked accept() must return EINTR so the loop can see
  // eb_stop rather than waiting for a client that will never arrive.
  if(sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGTERM, &sa, NULL) != 0)
  {
    perror("earbridge: sigaction");
    return(false);
  }

  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SIG_IGN;

  if(sigaction(SIGPIPE, &sa, NULL) != 0)
  {
    perror("earbridge: sigaction(SIGPIPE)");
    return(false);
  }

  return(true);
}

static void
eb_wav_put32(uint8_t *p, uint32_t v)
{
  p[0] = (uint8_t)(v & 0xFF);
  p[1] = (uint8_t)((v >> 8) & 0xFF);
  p[2] = (uint8_t)((v >> 16) & 0xFF);
  p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void
eb_wav_put16(uint8_t *p, uint16_t v)
{
  p[0] = (uint8_t)(v & 0xFF);
  p[1] = (uint8_t)((v >> 8) & 0xFF);
}

// Mono 16 kHz S16LE — whisper's native form, so nothing downstream resamples.
static void
eb_wav_header(uint8_t *buf, size_t data_len)
{
  memcpy(buf + 0, "RIFF", 4);
  eb_wav_put32(buf + 4, (uint32_t)(EB_WAV_HEADER_SZ + data_len - 8));
  memcpy(buf + 8, "WAVEfmt ", 8);
  eb_wav_put32(buf + 16, 16);
  eb_wav_put16(buf + 20, 1);
  eb_wav_put16(buf + 22, 1);
  eb_wav_put32(buf + 24, EB_RATE);
  eb_wav_put32(buf + 28, EB_RATE * 2);
  eb_wav_put16(buf + 32, 2);
  eb_wav_put16(buf + 34, 16);
  memcpy(buf + 36, "data", 4);
  eb_wav_put32(buf + 40, (uint32_t)data_len);
}

static snd_pcm_t *
eb_pcm_open(void)
{
  snd_pcm_t *pcm = NULL;
  snd_pcm_hw_params_t *hw = NULL;
  unsigned int rate = EB_RATE;
  snd_pcm_uframes_t period = EB_PERIOD_FRAMES;
  int err;

  // Never hw:0,0 — that is the exclusive default PCM and opening it steals
  // the dsnoop slave out from under the robot daemon.
  if((err = snd_pcm_open(&pcm, EB_PCM_DEVICE, SND_PCM_STREAM_CAPTURE, 0)) < 0)
  {
    fprintf(stderr, "earbridge: snd_pcm_open(%s): %s\n", EB_PCM_DEVICE, snd_strerror(err));
    return(NULL);
  }

  // snd_pcm_hw_params_alloca() expands to alloca(), which -std=c11 does not
  // declare; the malloc form is explicit about the lifetime regardless.
  if((err = snd_pcm_hw_params_malloc(&hw)) < 0)
  {
    fprintf(stderr, "earbridge: hw_params_malloc: %s\n", snd_strerror(err));
    snd_pcm_close(pcm);
    return(NULL);
  }

  if((err = snd_pcm_hw_params_any(pcm, hw)) < 0
     || (err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0
     || (err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE)) < 0
     || (err = snd_pcm_hw_params_set_channels(pcm, hw, EB_CHANNELS_IN)) < 0
     || (err = snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL)) < 0
     || (err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL)) < 0
     || (err = snd_pcm_hw_params(pcm, hw)) < 0)
  {
    fprintf(stderr, "earbridge: hw_params: %s\n", snd_strerror(err));
    snd_pcm_hw_params_free(hw);
    snd_pcm_close(pcm);
    return(NULL);
  }

  snd_pcm_hw_params_free(hw);

  if(rate != EB_RATE)
  {
    fprintf(stderr, "earbridge: device gave %u Hz, need %d — refusing to ship "
                    "audio whisper would mis-hear\n", rate, EB_RATE);
    snd_pcm_close(pcm);
    return(NULL);
  }

  return(pcm);
}

static void
eb_publish(const int16_t *pcm, size_t samples, float doa, bool clipped)
{
  const size_t data_len = samples * sizeof(int16_t);
  eb_slot_t *slot;

  pthread_mutex_lock(&eb_mtx);

  eb_seq++;
  slot = &eb_slots[eb_seq % EB_SLOTS];

  // Recycling a slot nobody ever read means a client fell behind; that is a
  // real signal (botman stalled) and worth a counter rather than silence.
  if(slot->seq != 0 && !slot->delivered)
    atomic_fetch_add(&eb_stats.dropped, 1);

  slot->seq = eb_seq;
  slot->doa = doa;
  slot->ms = (uint32_t)((samples * 1000) / EB_RATE);
  slot->clipped = clipped;
  slot->delivered = false;
  slot->wav_len = EB_WAV_HEADER_SZ + data_len;

  eb_wav_header(slot->wav, data_len);
  memcpy(slot->wav + EB_WAV_HEADER_SZ, pcm, data_len);

  atomic_fetch_add(&eb_stats.utterances, 1);

  if(clipped)
    atomic_fetch_add(&eb_stats.clipped, 1);

  pthread_cond_broadcast(&eb_cv);
  pthread_mutex_unlock(&eb_mtx);

  fprintf(stderr, "earbridge: utterance seq=%u %u ms doa=%.3f%s\n",
    slot->seq, slot->ms, (double)doa, clipped ? " CLIPPED" : "");
}

static uint64_t
eb_floor_thresh(float floor_db)
{
  const double amp = pow(10.0, (double)floor_db / 20.0) * 32768.0;

  return((uint64_t)(amp * amp));
}

// True if ANY window reaches the threshold — deliberately not the mean. The
// artefacts run one to eight seconds and a mean is dominated by their silence,
// but so is a real one-word answer: "stop" inside a five-second segment means
// nothing to a mean and everything to a peak. Windows overlap by half so a
// word straddling a boundary is not halved into silence.
static bool
eb_loud_enough(const int16_t *pcm, size_t samples, uint64_t thresh)
{
  const size_t win = ((size_t)EB_RATE * EB_FLOOR_WIN_MS) / 1000;
  const size_t step = win / 2;
  size_t start;

  if(samples == 0)
    return(false);

  for(start = 0; ; start += step)
  {
    const size_t n = (samples - start < win) ? samples - start : win;
    uint64_t sum = 0;
    size_t i;

    for(i = 0; i < n; i++)
    {
      const int64_t s = pcm[start + i];

      sum += (uint64_t)(s * s);
    }

    if(n > 0 && (sum / n) >= thresh)
      return(true);

    // The tail is measured as a short window rather than dropped: a quiet
    // utterance whose only real sound is its last 100 ms is still a sound.
    if(start + win >= samples)
      break;
  }

  return(false);
}

static int
eb_u64_cmp(const void *a, const void *b)
{
  const uint64_t x = *(const uint64_t *)a;
  const uint64_t y = *(const uint64_t *)b;

  return((x > y) - (x < y));
}

static uint64_t
eb_median(const uint64_t *v, size_t n)
{
  uint64_t sorted[EB_BG_SLOTS];

  memcpy(sorted, v, n * sizeof(*v));
  qsort(sorted, n, sizeof(*sorted), eb_u64_cmp);

  return(sorted[n / 2]);
}

static void *
eb_capture_thread(void *arg)
{
  const eb_cfg_t *cfg = arg;
  const uint64_t floor_thresh = eb_floor_thresh(cfg->floor_db);
  const uint64_t open_min = eb_floor_thresh(cfg->open_db)
      * EB_LOUD_PERIODS * EB_PERIOD_FRAMES;
  const size_t pre_cap = ((size_t)EB_RATE * cfg->pre_ms) / 1000;
  const size_t max_samples = (size_t)EB_RATE * cfg->max_s;
  const size_t min_samples = ((size_t)EB_RATE * cfg->min_ms) / 1000;
  const size_t hang_samples = ((size_t)EB_RATE * cfg->hang_ms) / 1000;
  int16_t *pre = NULL;
  int16_t *utt = NULL;
  int16_t *raw = NULL;
  snd_pcm_t *pcm = NULL;
  size_t pre_head = 0;
  size_t pre_fill = 0;
  size_t utt_len = 0;
  size_t silence = 0;
  uint64_t loud[EB_LOUD_PERIODS] = { 0 };   // energy per period, a ring
  uint64_t loud_sum = 0;
  size_t loud_head = 0;
  uint64_t bg[EB_BG_SLOTS];                 // loud_sum every 260 ms, a ring
  size_t bg_head = 0;
  size_t bg_fill = 0;
  uint64_t open_sum = open_min;
  float open_angle = 0.0f;
  bool open = false;

  if(pre_cap > 0)
    pre = calloc(pre_cap, sizeof(int16_t));

  utt = malloc(max_samples * sizeof(int16_t));
  raw = malloc((size_t)EB_PERIOD_FRAMES * EB_CHANNELS_IN * sizeof(int16_t));

  if((pre_cap > 0 && pre == NULL) || utt == NULL || raw == NULL)
  {
    fprintf(stderr, "earbridge: out of memory sizing capture buffers\n");
    free(pre);
    free(utt);
    free(raw);
    return(NULL);
  }

  while(eb_stop == 0)
  {
    snd_pcm_sframes_t got;
    uint64_t energy = 0;
    bool speech;
    size_t i;

    if(pcm == NULL)
    {
      if((pcm = eb_pcm_open()) == NULL)
      {
        sleep(1);
        continue;
      }

      // A reopen means we lost an unknown amount of audio; anything half
      // captured is no longer a trustworthy utterance.
      open = false;
      utt_len = 0;
      pre_fill = 0;
      pre_head = 0;
    }

    if((got = snd_pcm_readi(pcm, raw, EB_PERIOD_FRAMES)) < 0)
    {
      if(snd_pcm_recover(pcm, (int)got, 1) == 0)
      {
        atomic_fetch_add(&eb_stats.alsa_recovered, 1);
        continue;
      }

      fprintf(stderr, "earbridge: capture failed (%s), reopening\n",
        snd_strerror((int)got));
      snd_pcm_close(pcm);
      pcm = NULL;
      atomic_fetch_add(&eb_stats.alsa_reopened, 1);
      sleep(1);
      continue;
    }

    for(i = 0; i < (size_t)got; i++)
    {
      const int16_t l = raw[(i * EB_CHANNELS_IN) + 0];
      const int16_t r = raw[(i * EB_CHANNELS_IN) + 1];
      int16_t s;

      if(cfg->take == EB_TAKE_CH0)      s = l;
      else if(cfg->take == EB_TAKE_CH1) s = r;
      else                              s = (int16_t)(((int32_t)l + (int32_t)r) / 2);

      energy += (uint64_t)((int64_t)s * s);

      if(!open)
      {
        if(pre_cap > 0)
        {
          pre[pre_head] = s;
          pre_head = (pre_head + 1) % pre_cap;

          if(pre_fill < pre_cap)
            pre_fill++;
        }

        continue;
      }

      if(utt_len < max_samples)
        utt[utt_len++] = s;
    }

    loud_sum += energy - loud[loud_head];
    loud[loud_head] = energy;
    loud_head = (loud_head + 1) % EB_LOUD_PERIODS;

    if(loud_head == 0)
    {
      uint64_t over;

      bg[bg_head] = loud_sum;
      bg_head = (bg_head + 1) % EB_BG_SLOTS;

      if(bg_fill < EB_BG_SLOTS)
        bg_fill++;

      over = (uint64_t)((double)eb_median(bg, bg_fill) * EB_OPEN_OVER_BG);
      open_sum = (over > open_min) ? over : open_min;
    }

    speech = atomic_load(&eb_vad_speech)
        || (cfg->open_db < 0.0f && loud_sum >= open_sum);

    if(!open && speech)
    {
      size_t start;
      size_t n;

      // Drain the pre-roll oldest-first so the utterance carries the moment
      // before the VAD noticed — speech onset is always clipped otherwise.
      open_angle = atomic_load(&eb_vad_angle);
      start = (pre_head + pre_cap - pre_fill) % (pre_cap > 0 ? pre_cap : 1);
      utt_len = 0;

      for(n = 0; n < pre_fill && utt_len < max_samples; n++)
        utt[utt_len++] = pre[(start + n) % pre_cap];

      pre_fill = 0;
      pre_head = 0;
      silence = 0;
      open = true;
      continue;
    }

    if(!open)
      continue;

    if(speech)
      silence = 0;

    else
      silence += (size_t)got;

    if(silence >= hang_samples || utt_len >= max_samples)
    {
      // The trailing silence is hang-time, not speech; keep it out of the
      // length test so --min-ms means "this much voice". The floor test sees
      // all of it: across a room the VAD fires for a moment and drops, so the
      // word itself can land in the hang, and a loudest-window measure is not
      // dragged down by the quiet around it.
      const bool clipped = (utt_len >= max_samples);
      const size_t voiced = (utt_len > silence) ? utt_len - silence : 0;

      if(voiced < min_samples)
        atomic_fetch_add(&eb_stats.short_discards, 1);

      else if(!eb_loud_enough(utt, utt_len, floor_thresh))
        atomic_fetch_add(&eb_stats.quiet_discards, 1);

      else
        eb_publish(utt, utt_len, open_angle, clipped);

      open = false;
      utt_len = 0;
      silence = 0;
    }
  }

  if(pcm != NULL)
    snd_pcm_close(pcm);

  free(pre);
  free(utt);
  free(raw);
  return(NULL);
}

// One blocking HTTP/1.0 GET, no libcurl: the only endpoint is on loopback and
// the response is a two-field JSON object.
static int
eb_vad_fetch(const eb_cfg_t *cfg, float *angle, bool *speech)
{
  struct sockaddr_in addr;
  struct timeval tv;
  char req[256];
  char buf[1024];
  const char *p;
  size_t used = 0;
  int fd;
  int n;

  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(cfg->daemon_port);

  if(inet_pton(AF_INET, cfg->daemon_host, &addr.sin_addr) != 1)
    return(-1);

  if((fd = socket(AF_INET, SOCK_STREAM, 0)) < 0)
    return(-1);

  tv.tv_sec = EB_VAD_TIMEOUT;
  tv.tv_usec = 0;
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  if(connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0)
  {
    close(fd);
    return(-1);
  }

  n = snprintf(req, sizeof(req),
    "GET /api/state/doa HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
    cfg->daemon_host);

  if(n < 0 || (size_t)n >= sizeof(req) || !eb_send_all(fd, req, (size_t)n))
  {
    close(fd);
    return(-1);
  }

  while(used < sizeof(buf) - 1)
  {
    const ssize_t got = read(fd, buf + used, sizeof(buf) - 1 - used);

    if(got < 0)
    {
      if(errno == EINTR)
        continue;

      break;
    }

    if(got == 0)
      break;

    used += (size_t)got;
  }

  close(fd);
  buf[used] = '\0';

  if(strstr(buf, "\"angle\"") == NULL)
    return(-1);

  *speech = (strstr(buf, "\"speech_detected\":true") != NULL);
  *angle = 0.0f;

  if((p = strstr(buf, "\"angle\":")) != NULL)
    (void)sscanf(p + 8, "%f", angle);

  return(0);
}

static void *
eb_vad_thread(void *arg)
{
  const eb_cfg_t *cfg = arg;
  const long interval_ns = 1000000000L / (long)cfg->poll_hz;

  while(eb_stop == 0)
  {
    struct timespec ts;
    float angle = 0.0f;
    bool speech = false;

    if(eb_vad_fetch(cfg, &angle, &speech) == 0)
    {
      atomic_store(&eb_vad_angle, angle);
      atomic_store(&eb_vad_speech, speech);
    }

    else
    {
      // The robot daemon outlives us but also boots slower; an unreachable
      // daemon means "no speech", never a crash and never a stale true.
      atomic_store(&eb_vad_speech, false);
      atomic_fetch_add(&eb_stats.vad_failures, 1);
    }

    atomic_fetch_add(&eb_stats.vad_polls, 1);

    ts.tv_sec = interval_ns / 1000000000L;
    ts.tv_nsec = interval_ns % 1000000000L;
    (void)nanosleep(&ts, NULL);
  }

  return(NULL);
}

static int
eb_listen(uint16_t port)
{
  struct sockaddr_in addr;
  int fd;
  int on = 1;

  if((fd = socket(AF_INET, SOCK_STREAM, 0)) < 0)
  {
    perror("earbridge: socket");
    return(-1);
  }

  if(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != 0)
  {
    perror("earbridge: SO_REUSEADDR");
    close(fd);
    return(-1);
  }

  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);

  if(bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0)
  {
    perror("earbridge: bind");
    close(fd);
    return(-1);
  }

  if(listen(fd, EB_BACKLOG) != 0)
  {
    perror("earbridge: listen");
    close(fd);
    return(-1);
  }

  return(fd);
}

static bool
eb_send_all(int fd, const void *buf, size_t len)
{
  const uint8_t *p = buf;
  size_t sent = 0;

  while(sent < len)
  {
    const ssize_t n = write(fd, p + sent, len - sent);

    if(n < 0)
    {
      if(errno == EINTR)
        continue;

      return(false);
    }

    if(n == 0)
      return(false);

    sent += (size_t)n;
  }

  return(true);
}

static bool
eb_query_uint(const char *query, const char *key, uint32_t *out)
{
  char pattern[32];
  const char *p;

  if((size_t)snprintf(pattern, sizeof(pattern), "%s=", key) >= sizeof(pattern))
    return(false);

  if((p = strstr(query, pattern)) == NULL)
    return(false);

  *out = (uint32_t)strtoul(p + strlen(pattern), NULL, 10);
  return(true);
}

static void
eb_handle_utt(int fd, uint32_t after, uint32_t wait_ms)
{
  struct timespec deadline;
  char head[512];
  size_t len = 0;
  uint32_t seq = 0;
  uint32_t ms = 0;
  float doa = 0.0f;
  bool clipped = false;
  bool found = false;
  int n;

  if(wait_ms > EB_WAIT_MS_MAX)
    wait_ms = EB_WAIT_MS_MAX;

  clock_gettime(CLOCK_MONOTONIC, &deadline);
  deadline.tv_sec += (time_t)(wait_ms / 1000);
  deadline.tv_nsec += (long)(wait_ms % 1000) * 1000000L;

  if(deadline.tv_nsec >= 1000000000L)
  {
    deadline.tv_sec++;
    deadline.tv_nsec -= 1000000000L;
  }

  pthread_mutex_lock(&eb_mtx);

  while(eb_stop == 0)
  {
    struct timespec now;
    struct timespec slice;
    eb_slot_t *best = NULL;
    size_t i;

    // Oldest slot newer than `after`, so a client walks the ring forward in
    // order rather than skipping to the newest and losing the middle.
    for(i = 0; i < EB_SLOTS; i++)
    {
      if(eb_slots[i].seq > after && (best == NULL || eb_slots[i].seq < best->seq))
        best = &eb_slots[i];
    }

    if(best != NULL)
    {
      memcpy(eb_send_buf, best->wav, best->wav_len);
      len = best->wav_len;
      seq = best->seq;
      ms = best->ms;
      doa = best->doa;
      clipped = best->clipped;
      best->delivered = true;
      found = true;
      break;
    }

    clock_gettime(CLOCK_MONOTONIC, &now);

    if(now.tv_sec > deadline.tv_sec
       || (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
      break;

    // Wake at least every 250 ms even with a 30 s deadline, so SIGTERM is
    // observed promptly instead of after the client's full wait.
    slice = now;
    slice.tv_nsec += 250000000L;

    if(slice.tv_nsec >= 1000000000L)
    {
      slice.tv_sec++;
      slice.tv_nsec -= 1000000000L;
    }

    if(slice.tv_sec > deadline.tv_sec
       || (slice.tv_sec == deadline.tv_sec && slice.tv_nsec > deadline.tv_nsec))
      slice = deadline;

    (void)pthread_cond_timedwait(&eb_cv, &eb_mtx, &slice);
  }

  pthread_mutex_unlock(&eb_mtx);

  if(!found)
  {
    const char *empty =
      "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";

    (void)eb_send_all(fd, empty, strlen(empty));
    return;
  }

  n = snprintf(head, sizeof(head),
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: audio/wav\r\n"
    "Content-Length: %zu\r\n"
    "X-Utt-Seq: %u\r\n"
    "X-Utt-DoA: %.3f\r\n"
    "X-Utt-Ms: %u\r\n"
    "X-Utt-Clipped: %d\r\n"
    "Connection: close\r\n"
    "\r\n",
    len, seq, (double)doa, ms, clipped ? 1 : 0);

  if(n < 0 || (size_t)n >= sizeof(head))
    return;

  if(eb_send_all(fd, head, (size_t)n))
    (void)eb_send_all(fd, eb_send_buf, len);
}

static void
eb_handle_health(int fd, const eb_cfg_t *cfg)
{
  char body[768];
  char head[256];
  uint32_t seq;
  int n;
  int h;

  pthread_mutex_lock(&eb_mtx);
  seq = eb_seq;
  pthread_mutex_unlock(&eb_mtx);

  n = snprintf(body, sizeof(body),
    "{\"ok\":true,\"seq\":%u,\"speech\":%s,\"doa\":%.3f,"
    "\"utterances\":%llu,\"dropped\":%llu,\"short_discards\":%llu,"
    "\"quiet_discards\":%llu,"
    "\"clipped\":%llu,\"alsa_recovered\":%llu,\"alsa_reopened\":%llu,"
    "\"vad_polls\":%llu,\"vad_failures\":%llu,"
    "\"frames\":%llu,\"frame_failures\":%llu,\"lane_busy\":%llu,"
    "\"take\":\"%s\",\"pre_ms\":%u,\"hang_ms\":%u,\"min_ms\":%u,\"max_s\":%u,"
    "\"floor_db\":%.1f,\"open_db\":%.1f}\n",
    seq,
    atomic_load(&eb_vad_speech) ? "true" : "false",
    (double)atomic_load(&eb_vad_angle),
    (unsigned long long)atomic_load(&eb_stats.utterances),
    (unsigned long long)atomic_load(&eb_stats.dropped),
    (unsigned long long)atomic_load(&eb_stats.short_discards),
    (unsigned long long)atomic_load(&eb_stats.quiet_discards),
    (unsigned long long)atomic_load(&eb_stats.clipped),
    (unsigned long long)atomic_load(&eb_stats.alsa_recovered),
    (unsigned long long)atomic_load(&eb_stats.alsa_reopened),
    (unsigned long long)atomic_load(&eb_stats.vad_polls),
    (unsigned long long)atomic_load(&eb_stats.vad_failures),
    (unsigned long long)atomic_load(&eb_stats.frames),
    (unsigned long long)atomic_load(&eb_stats.frame_failures),
    (unsigned long long)atomic_load(&eb_stats.lane_busy),
    (cfg->take == EB_TAKE_CH0) ? "ch0" : ((cfg->take == EB_TAKE_CH1) ? "ch1" : "mix"),
    cfg->pre_ms, cfg->hang_ms, cfg->min_ms, cfg->max_s,
    (double)cfg->floor_db, (double)cfg->open_db);

  if(n < 0 || (size_t)n >= sizeof(body))
    return;

  h = snprintf(head, sizeof(head),
    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
    "Content-Length: %d\r\nConnection: close\r\n\r\n", n);

  if(h < 0 || (size_t)h >= sizeof(head))
    return;

  if(eb_send_all(fd, head, (size_t)h))
    (void)eb_send_all(fd, body, (size_t)n);
}

// True when `fd` was handed to a worker lane, which closes it; the accept
// loop closes every other one.
static bool
eb_serve(int fd, const eb_cfg_t *cfg)
{
  char buf[EB_REQUEST_MAX];
  size_t used = 0;

  while(used < sizeof(buf) - 1)
  {
    const ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);

    if(n < 0)
    {
      if(errno == EINTR)
        continue;

      return(false);
    }

    if(n == 0)
      break;

    used += (size_t)n;
    buf[used] = '\0';

    if(strstr(buf, "\r\n") != NULL)
      break;
  }

  buf[used] = '\0';

  if(strncmp(buf, "GET /utt", 8) == 0)
  {
    eb_job_t job = { .fd = fd, .after = 0, .wait_ms = 0 };

    (void)eb_query_uint(buf, "after", &job.after);
    (void)eb_query_uint(buf, "wait", &job.wait_ms);

    if(eb_lane_push(&eb_utt_lane, &job))
      return(true);

    eb_refuse_busy(fd);
    return(false);
  }

  if(strncmp(buf, "GET /frame.jpg", 14) == 0)
  {
    const eb_job_t job = { .fd = fd, .after = 0, .wait_ms = 0 };

    if(eb_lane_push(&eb_frame_lane, &job))
      return(true);

    eb_refuse_busy(fd);
    return(false);
  }

  if(strncmp(buf, "GET /health", 11) == 0)
  {
    eb_handle_health(fd, cfg);
    return(false);
  }

  {
    const char *nf =
      "HTTP/1.1 404 Not Found\r\nContent-Type: application/json\r\n"
      "Content-Length: 64\r\nConnection: close\r\n\r\n"
      "{\"error\":\"try GET /utt?after=N&wait=MS, /frame.jpg or /health\"}\n";

    (void)eb_send_all(fd, nf, strlen(nf));
  }

  return(false);
}

// ----------------------------------------------------------------------
// The eye
// ----------------------------------------------------------------------

static void
eb_refuse_busy(int fd)
{
  const char *busy =
    "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\n"
    "Content-Length: 17\r\nConnection: close\r\n\r\n"
    "{\"error\":\"busy\"}\n";

  atomic_fetch_add(&eb_stats.lane_busy, 1);
  (void)eb_send_all(fd, busy, strlen(busy));
}

// Accept loop. False when the lane is full; `job->fd` is still the
// caller's to answer and close.
static bool
eb_lane_push(eb_lane_t *lane, const eb_job_t *job)
{
  bool queued = false;

  pthread_mutex_lock(&lane->mtx);

  if(lane->count < EB_LANE_DEPTH)
  {
    lane->jobs[(lane->head + lane->count) % EB_LANE_DEPTH] = *job;
    lane->count++;
    queued = true;
    pthread_cond_signal(&lane->cv);
  }

  pthread_mutex_unlock(&lane->mtx);

  return(queued);
}

// Worker thread. Blocks for the next job; false once shutting down, after
// closing whatever was still queued — nobody waits out a capture or a
// long-poll on the way down.
static bool
eb_lane_pop(eb_lane_t *lane, eb_job_t *job)
{
  pthread_mutex_lock(&lane->mtx);

  while(lane->count == 0 && eb_stop == 0)
    pthread_cond_wait(&lane->cv, &lane->mtx);

  if(eb_stop != 0)
  {
    while(lane->count > 0)
    {
      close(lane->jobs[lane->head].fd);
      lane->head = (lane->head + 1) % EB_LANE_DEPTH;
      lane->count--;
    }

    pthread_mutex_unlock(&lane->mtx);
    return(false);
  }

  *job = lane->jobs[lane->head];
  lane->head = (lane->head + 1) % EB_LANE_DEPTH;
  lane->count--;

  pthread_mutex_unlock(&lane->mtx);

  return(true);
}

static void
eb_lane_wake(eb_lane_t *lane)
{
  pthread_mutex_lock(&lane->mtx);
  pthread_cond_broadcast(&lane->cv);
  pthread_mutex_unlock(&lane->mtx);
}

static void *
eb_utt_thread(void *arg)
{
  eb_job_t job;

  (void)arg;

  while(eb_lane_pop(&eb_utt_lane, &job))
  {
    eb_handle_utt(job.fd, job.after, job.wait_ms);
    close(job.fd);
  }

  return(NULL);
}

static void *
eb_frame_thread(void *arg)
{
  const eb_cfg_t *cfg = arg;
  eb_job_t        job;

  while(eb_lane_pop(&eb_frame_lane, &job))
  {
    eb_handle_frame(job.fd, cfg);
    close(job.fd);
  }

  return(NULL);
}

// One JPEG into `buf` (EB_FRAME_MAX bytes), made by a gst-launch child
// reading the daemon's camera socket and writing to our pipe. The child
// inherits nothing of ours past stdio, and is killed if it outlives
// EB_FRAME_TIMEOUT_MS — a pipeline that never produces a buffer blocks
// forever, and the camera is a device we do not control.
static bool
eb_frame_capture(const eb_cfg_t *cfg, uint8_t *buf, size_t *len)
{
  char                       sock_arg[sizeof(cfg->camera_socket) + 16];
  char                       quality_arg[16];
  char                      *argv[] = {
    "gst-launch-1.0", "-q", "unixfdsrc", sock_arg, "num-buffers=1",
    "!", "videoconvert", "!", "jpegenc", quality_arg,
    "!", "fdsink", "fd=1", NULL
  };
  posix_spawn_file_actions_t fa;
  struct timespec            deadline;
  int                        pipefd[2];
  pid_t                      pid;
  size_t                     used = 0;
  bool                       eof = false;
  int                        status = 0;
  int                        rc;

  snprintf(sock_arg, sizeof(sock_arg), "socket-path=%s", cfg->camera_socket);
  snprintf(quality_arg, sizeof(quality_arg), "quality=%d", EB_JPEG_QUALITY);

  if(pipe2(pipefd, O_CLOEXEC) != 0)
    return(false);

  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, pipefd[1], STDOUT_FILENO);
  posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null",
      O_WRONLY, 0);
  posix_spawn_file_actions_addclosefrom_np(&fa, STDERR_FILENO + 1);

  rc = posix_spawn(&pid, EB_GST_LAUNCH, &fa, NULL, argv, environ);

  posix_spawn_file_actions_destroy(&fa);
  close(pipefd[1]);

  if(rc != 0)
  {
    close(pipefd[0]);
    fprintf(stderr, "earbridge: cannot run %s: %s\n", EB_GST_LAUNCH,
        strerror(rc));
    return(false);
  }

  clock_gettime(CLOCK_MONOTONIC, &deadline);
  deadline.tv_sec  += EB_FRAME_TIMEOUT_MS / 1000;
  deadline.tv_nsec += (long)(EB_FRAME_TIMEOUT_MS % 1000) * 1000000L;

  if(deadline.tv_nsec >= 1000000000L)
  {
    deadline.tv_sec++;
    deadline.tv_nsec -= 1000000000L;
  }

  while(!eof && used < EB_FRAME_MAX && eb_stop == 0)
  {
    struct pollfd   pfd = { .fd = pipefd[0], .events = POLLIN };
    struct timespec now;
    long            left_ms;
    ssize_t         n;

    clock_gettime(CLOCK_MONOTONIC, &now);
    left_ms = (deadline.tv_sec - now.tv_sec) * 1000L
            + (deadline.tv_nsec - now.tv_nsec) / 1000000L;

    if(left_ms <= 0)
      break;

    rc = poll(&pfd, 1, (int)left_ms);

    if(rc < 0 && errno == EINTR)
      continue;

    if(rc <= 0)
      break;

    n = read(pipefd[0], buf + used, EB_FRAME_MAX - used);

    if(n < 0 && errno == EINTR)
      continue;

    if(n < 0)
      break;

    if(n == 0)
      eof = true;

    used += (size_t)n;
  }

  close(pipefd[0]);

  // Anything short of a clean end of stream means the child is still
  // there, or about to be; it is ours to reap either way.
  if(!eof)
    kill(pid, SIGKILL);

  while(waitpid(pid, &status, 0) < 0 && errno == EINTR)
    ;

  if(!eof || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    return(false);

  // A JPEG starts with an SOI marker; anything else is not a frame.
  if(used < 3 || buf[0] != 0xff || buf[1] != 0xd8 || buf[2] != 0xff)
    return(false);

  *len = used;
  return(true);
}

static void
eb_handle_frame(int fd, const eb_cfg_t *cfg)
{
  const char *fail =
    "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\n"
    "Content-Length: 21\r\nConnection: close\r\n\r\n"
    "{\"error\":\"no frame\"}\n";
  char   head[192];
  size_t len;
  int    h;

  if(!eb_frame_capture(cfg, eb_frame_buf, &len))
  {
    atomic_fetch_add(&eb_stats.frame_failures, 1);
    (void)eb_send_all(fd, fail, strlen(fail));
    return;
  }

  atomic_fetch_add(&eb_stats.frames, 1);

  h = snprintf(head, sizeof(head),
    "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\n"
    "Content-Length: %zu\r\nCache-Control: no-store\r\n"
    "Connection: close\r\n\r\n", len);

  if(h < 0 || (size_t)h >= sizeof(head))
    return;

  if(eb_send_all(fd, head, (size_t)h))
    (void)eb_send_all(fd, eb_frame_buf, len);
}

int
main(int argc, char **argv)
{
  eb_cfg_t cfg;
  pthread_condattr_t cattr;
  pthread_t capture_tid;
  pthread_t vad_tid;
  pthread_t frame_tid;
  pthread_t utt_tid;
  int listen_fd;
  size_t i;

  if(!eb_parse_args(argc, argv, &cfg))
  {
    eb_usage(argv[0]);
    return(EXIT_FAILURE);
  }

  if(!eb_install_signals())
    return(EXIT_FAILURE);

  eb_wav_max = EB_WAV_HEADER_SZ + ((size_t)EB_RATE * cfg.max_s * sizeof(int16_t));

  for(i = 0; i < EB_SLOTS; i++)
  {
    if((eb_slots[i].wav = malloc(eb_wav_max)) == NULL)
    {
      fprintf(stderr, "earbridge: out of memory allocating slot buffers\n");
      return(EXIT_FAILURE);
    }
  }

  if((eb_send_buf = malloc(eb_wav_max)) == NULL)
  {
    fprintf(stderr, "earbridge: out of memory allocating the send buffer\n");
    return(EXIT_FAILURE);
  }

  if((eb_frame_buf = malloc(EB_FRAME_MAX)) == NULL)
  {
    fprintf(stderr, "earbridge: out of memory allocating the frame buffer\n");
    return(EXIT_FAILURE);
  }

  if(pthread_mutex_init(&eb_mtx, NULL) != 0)
  {
    perror("earbridge: pthread_mutex_init");
    return(EXIT_FAILURE);
  }

  // CLOCK_MONOTONIC so a wall-clock step (this box runs NTP) cannot turn a
  // 3 s long-poll into a 3 hour one.
  if(pthread_condattr_init(&cattr) != 0
     || pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) != 0
     || pthread_cond_init(&eb_cv, &cattr) != 0)
  {
    perror("earbridge: pthread_cond_init");
    return(EXIT_FAILURE);
  }

  pthread_condattr_destroy(&cattr);

  if((listen_fd = eb_listen(cfg.port)) < 0)
    return(EXIT_FAILURE);

  if(pthread_create(&vad_tid, NULL, eb_vad_thread, &cfg) != 0)
  {
    perror("earbridge: pthread_create(vad)");
    close(listen_fd);
    return(EXIT_FAILURE);
  }

  if(pthread_create(&capture_tid, NULL, eb_capture_thread, &cfg) != 0)
  {
    perror("earbridge: pthread_create(capture)");
    eb_stop = 1;
    pthread_join(vad_tid, NULL);
    close(listen_fd);
    return(EXIT_FAILURE);
  }

  if(pthread_create(&frame_tid, NULL, eb_frame_thread, &cfg) != 0)
  {
    perror("earbridge: pthread_create(frame)");
    eb_stop = 1;
    pthread_mutex_lock(&eb_mtx);
    pthread_cond_broadcast(&eb_cv);
    pthread_mutex_unlock(&eb_mtx);
    pthread_join(capture_tid, NULL);
    pthread_join(vad_tid, NULL);
    close(listen_fd);
    return(EXIT_FAILURE);
  }

  if(pthread_create(&utt_tid, NULL, eb_utt_thread, NULL) != 0)
  {
    perror("earbridge: pthread_create(utt)");
    eb_stop = 1;
    pthread_mutex_lock(&eb_mtx);
    pthread_cond_broadcast(&eb_cv);
    pthread_mutex_unlock(&eb_mtx);
    eb_lane_wake(&eb_frame_lane);
    pthread_join(frame_tid, NULL);
    pthread_join(capture_tid, NULL);
    pthread_join(vad_tid, NULL);
    close(listen_fd);
    return(EXIT_FAILURE);
  }

  fprintf(stderr, "earbridge: listening on 0.0.0.0:%u — take=%s, vad via %s:%u, "
                  "pre=%ums hang=%ums min=%ums max=%us floor=%.1fdBFS open=%.1fdBFS\n",
    cfg.port,
    (cfg.take == EB_TAKE_CH0) ? "ch0" : ((cfg.take == EB_TAKE_CH1) ? "ch1" : "mix"),
    cfg.daemon_host, cfg.daemon_port,
    cfg.pre_ms, cfg.hang_ms, cfg.min_ms, cfg.max_s, (double)cfg.floor_db,
    (double)cfg.open_db);

  while(eb_stop == 0)
  {
    struct timeval tv;
    int fd = accept(listen_fd, NULL, NULL);

    if(fd < 0)
    {
      if(errno == EINTR)
        continue;

      perror("earbridge: accept");
      break;
    }

    // Generous: a long-poll legitimately holds the connection open for up to
    // EB_WAIT_MS_MAX before answering 204.
    tv.tv_sec = EB_CLIENT_TIMEOUT;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if(!eb_serve(fd, &cfg))
      close(fd);
  }

  fprintf(stderr, "earbridge: shutting down\n");
  eb_stop = 1;
  close(listen_fd);

  pthread_mutex_lock(&eb_mtx);
  pthread_cond_broadcast(&eb_cv);
  pthread_mutex_unlock(&eb_mtx);

  eb_lane_wake(&eb_utt_lane);
  eb_lane_wake(&eb_frame_lane);

  pthread_join(utt_tid, NULL);
  pthread_join(frame_tid, NULL);
  pthread_join(capture_tid, NULL);
  pthread_join(vad_tid, NULL);

  free(eb_frame_buf);

  for(i = 0; i < EB_SLOTS; i++)
    free(eb_slots[i].wav);

  free(eb_send_buf);
  pthread_cond_destroy(&eb_cv);
  pthread_mutex_destroy(&eb_mtx);

  return(EXIT_SUCCESS);
}
