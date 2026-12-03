/**
 * Web radio player: HTTP(S) Icecast stream -> MP3/AAC/FLAC decode -> USB DAC.
 *
 * Two tasks connected by a byte buffer:
 *
 *   net_task  reads the HTTP body, strips ICY metadata, pushes audio bytes
 *   dec_task  pops bytes, decodes to PCM, resamples to the USB rate if needed,
 *             and writes to the USB output FIFO
 *
 * audio_output_write() never blocks, so dec_task paces itself against the FIFO
 * fill level.  That stalls the byte buffer, which stalls TCP, so the server is
 * read at playback speed.
 */

#include "radio_player.h"

#include "audio_output.h"
#include "audio_resample.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "stations.h"
#include "wifi_manager.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define TAG "radio"

#define OUT_RATE CONFIG_OUTPUT_SAMPLE_RATE_HZ

#define BUFFER_BYTES    ((size_t)CONFIG_RADIO_BUFFER_KB * 1024)
#define PREBUFFER_BYTES ((size_t)CONFIG_RADIO_PREBUFFER_KB * 1024)
/* FLAC is about 8x the bitrate of a 128 kbit/s MP3, so it needs more buffered
 * before playback starts to ride out the same Wi-Fi hiccups. */
#define FLAC_PREBUFFER_BYTES ((size_t)CONFIG_RADIO_FLAC_PREBUFFER_KB * 1024)

#if CONFIG_RADIO_PREBUFFER_KB >= CONFIG_RADIO_BUFFER_KB
#error "CONFIG_RADIO_PREBUFFER_KB must be smaller than CONFIG_RADIO_BUFFER_KB"
#endif
#if CONFIG_RADIO_FLAC_PREBUFFER_KB >= CONFIG_RADIO_BUFFER_KB
#error "CONFIG_RADIO_FLAC_PREBUFFER_KB must be smaller than CONFIG_RADIO_BUFFER_KB"
#endif

#define BITRATE_WINDOW_MS 4000
/* VBR detection: the measured bitrate of the last BR_HIST windows.  A constant
 * bitrate stream varies by only a few percent (chunk granularity); a VBR or
 * FLAC stream varies much more. */
#define BR_HIST          6
#define BR_MIN_SAMPLES   4
#define BR_VBR_SET_PCT   12 /* (max-min)/mean above this: variable */
#define BR_VBR_CLEAR_PCT 7  /* ...and below this again: constant */

#define NET_CHUNK_BYTES 2048
#define DEC_CHUNK_BYTES 2048
#define MAX_REDIRECTS   5
#define MAX_EAGAIN      3 /* consecutive read timeouts before reconnecting */
#define SLICE_FRAMES    256

/* The only resampler available is compiled out when the output is 44.1 kHz. */
#define CAN_RESAMPLE (OUT_RATE != 44100)

#if CONFIG_FREERTOS_UNICORE
#define NET_CORE 0
#define DEC_CORE 0
#else
#define NET_CORE 0
#define DEC_CORE 1
#endif

static StreamBufferHandle_t s_sb;

/* Incremented by the network task when the decoder must drop everything and
 * start fresh (first start, station change).  The decoder acknowledges by
 * copying it to s_dec_gen. */
static volatile uint32_t s_gen;
static volatile uint32_t s_dec_gen;
/* Incremented by radio_player_select() to make the network task switch. */
static volatile uint32_t s_select_gen;
static volatile size_t s_station;
static volatile bool s_paused; /* stopped from the web page; not saved */
static volatile esp_audio_simple_dec_type_t s_codec;

static volatile bool s_streaming;
static volatile uint32_t s_reconnects;
static volatile uint32_t s_decode_errors;
static volatile uint32_t s_rate;
static volatile uint8_t s_channels;
static volatile uint32_t s_bitrate_hdr;  /* icy-br header (kbit/s), 0 = none */
static volatile uint32_t s_bitrate_kbps; /* bitrate shown on the page */
static volatile bool s_vbr;              /* the stream has a variable bitrate */
static char s_title[96];

/* ── HTTP ────────────────────────────────────────────────────────────────── */

typedef struct {
  char content_type[64];
  int metaint;
  int bitrate_kbps; /* icy-br, 0 if the server did not say */
} http_info_t;

static esp_err_t http_event(esp_http_client_event_t *evt) {
  http_info_t *info = evt->user_data;
  if (evt->event_id == HTTP_EVENT_ON_HEADER && info) {
    if (strcasecmp(evt->header_key, "Content-Type") == 0) {
      strlcpy(info->content_type, evt->header_value,
              sizeof(info->content_type));
    } else if (strcasecmp(evt->header_key, "icy-metaint") == 0) {
      info->metaint = atoi(evt->header_value);
    } else if (strcasecmp(evt->header_key, "icy-br") == 0) {
      info->bitrate_kbps = atoi(evt->header_value); /* "128" or "128,128" */
    }
  }
  return ESP_OK;
}

static esp_audio_simple_dec_type_t codec_from_content_type(const char *ct) {
  if (strcasestr(ct, "flac") != NULL) {
    return ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC; /* native FLAC (not Ogg FLAC) */
  }
  if (strcasestr(ct, "aac") != NULL) {
    return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
  }
  if (ct[0] == '\0' || strcasestr(ct, "mpeg") != NULL ||
      strcasestr(ct, "mp3") != NULL) {
    return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3; /* default when unspecified */
  }
  return ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
}

/* ── ICY metadata ────────────────────────────────────────────────────────── */

/* Icecast interleaves a metadata block every `metaint` audio bytes when asked
 * with "Icy-MetaData: 1".  Layout: metaint audio bytes, 1 length byte (x16),
 * length bytes of text, repeat. */
typedef struct {
  int metaint;   /* 0 = stream carries no metadata */
  int to_meta;   /* audio bytes left before the next metadata block */
  int meta_left; /* metadata bytes left to skip in the current block */
  char meta[256];
  size_t meta_len;
} icy_t;

static void icy_parse_title(icy_t *icy) {
  icy->meta[icy->meta_len < sizeof(icy->meta) ? icy->meta_len
                                              : sizeof(icy->meta) - 1] = '\0';
  const char *start = strstr(icy->meta, "StreamTitle='");
  if (!start) {
    return;
  }
  start += strlen("StreamTitle='");
  const char *end = strstr(start, "';");
  size_t len = end ? (size_t)(end - start) : strlen(start);
  if (len >= sizeof(s_title)) {
    len = sizeof(s_title) - 1;
  }
  if (len == 0 ||
      (strlen(s_title) == len && strncmp(s_title, start, len) == 0)) {
    return;
  }
  memcpy(s_title, start, len);
  s_title[len] = '\0';
  ESP_LOGI(TAG, "Now playing: %s", s_title);
}

/* Queue bytes for the decoder.  Returns false if the station was changed. */
static bool buffer_send(const uint8_t *data, size_t len, uint32_t sel) {
  while (len > 0) {
    if (sel != s_select_gen) {
      return false;
    }
    size_t sent = xStreamBufferSend(s_sb, data, len, pdMS_TO_TICKS(100));
    data += sent;
    len -= sent;
  }
  return true;
}

/* Split metadata from audio and queue the audio. */
static bool push_audio(icy_t *icy, const uint8_t *data, size_t len,
                       uint32_t sel) {
  while (len > 0) {
    if (icy->meta_left > 0) {
      size_t k = len < (size_t)icy->meta_left ? len : (size_t)icy->meta_left;
      size_t room = sizeof(icy->meta) - 1 - icy->meta_len;
      size_t copy = k < room ? k : room;
      memcpy(icy->meta + icy->meta_len, data, copy);
      icy->meta_len += copy;
      data += k;
      len -= k;
      icy->meta_left -= (int)k;
      if (icy->meta_left == 0) {
        icy_parse_title(icy);
      }
      continue;
    }
    if (icy->metaint > 0 && icy->to_meta == 0) {
      icy->meta_left = data[0] * 16;
      icy->meta_len = 0;
      icy->to_meta = icy->metaint;
      data++;
      len--;
      continue;
    }
    size_t k = len;
    if (icy->metaint > 0 && k > (size_t)icy->to_meta) {
      k = (size_t)icy->to_meta;
    }
    if (!buffer_send(data, k, sel)) {
      return false;
    }
    if (icy->metaint > 0) {
      icy->to_meta -= (int)k;
    }
    data += k;
    len -= k;
  }
  return true;
}

/* Open the station URL, following redirects.  On success the headers have
 * been read and the body is ready for esp_http_client_read(). */
static bool http_open(esp_http_client_handle_t client, http_info_t *info) {
  for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
    memset(info, 0, sizeof(*info));
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "Connect failed: %s", esp_err_to_name(err));
      return false;
    }
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status == 200) {
      return true;
    }
    if (status == 301 || status == 302 || status == 303 || status == 307 ||
        status == 308) {
      esp_http_client_set_redirection(client);
      esp_http_client_close(client);
      continue;
    }
    ESP_LOGW(TAG, "Server answered HTTP %d", status);
    return false;
  }
  ESP_LOGW(TAG, "Too many redirects");
  return false;
}

/* Ask the decoder to drop its state and wait until it has. */
static void flush_decoder(void) {
  uint32_t gen = ++s_gen;
  for (int i = 0; i < 200 && s_dec_gen != gen; i++) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

/* Stream one station until it fails, ends or the selection changes. */
static void stream_once(size_t idx, uint32_t sel) {
  const radio_station_t *st = &g_stations[idx];
  http_info_t info;
  icy_t icy = {0};

  esp_http_client_config_t cfg = {
      .url = st->url,
      .event_handler = http_event,
      .user_data = &info,
      .timeout_ms = CONFIG_RADIO_HTTP_TIMEOUT_MS,
      .buffer_size = 2048,
      .buffer_size_tx = 1024,
      .crt_bundle_attach = esp_crt_bundle_attach,
      .disable_auto_redirect = true,
  };
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  uint8_t *buf = malloc(NET_CHUNK_BYTES);
  if (!client || !buf) {
    ESP_LOGE(TAG, "Out of memory");
    goto done;
  }
  esp_http_client_set_header(client, "Icy-MetaData", "1");
  /* "Mozilla" makes SHOUTcast servers answer with a normal HTTP reply
   * instead of "ICY 200 OK", which the HTTP client cannot parse. */
  esp_http_client_set_header(client, "User-Agent",
                             "Mozilla/5.0 (compatible; esp32-webradio/1.0)");

  if (!http_open(client, &info)) {
    goto done;
  }

  esp_audio_simple_dec_type_t codec =
      codec_from_content_type(info.content_type);
  if (codec == ESP_AUDIO_SIMPLE_DEC_TYPE_NONE) {
    ESP_LOGE(TAG, "Unsupported stream type \"%s\" (need MP3, AAC or native FLAC)",
             info.content_type);
    /* Keep the connection pointless to retry quickly: caller backs off. */
    goto done;
  }
  s_codec = codec;
  s_bitrate_hdr = info.bitrate_kbps > 0 ? (uint32_t)info.bitrate_kbps : 0;
  s_bitrate_kbps = s_bitrate_hdr;
  icy.metaint = info.metaint;
  icy.to_meta = info.metaint;
  ESP_LOGI(TAG, "Streaming \"%s\" (%s, metadata every %d bytes)", st->name,
           info.content_type[0] ? info.content_type : "unknown type",
           info.metaint);
  s_streaming = true;

  int timeouts = 0;
  while (sel == s_select_gen) {
    int n = esp_http_client_read(client, (char *)buf, NET_CHUNK_BYTES);
    if (n > 0) {
      timeouts = 0;
      if (!push_audio(&icy, buf, (size_t)n, sel)) {
        break;
      }
    } else if (n == 0) {
      ESP_LOGW(TAG, "Server closed the stream");
      break;
    } else if (n == -ESP_ERR_HTTP_EAGAIN) {
      if (++timeouts >= MAX_EAGAIN) {
        ESP_LOGW(TAG, "Stream stalled, reconnecting");
        break;
      }
    } else {
      ESP_LOGW(TAG, "Read error %d, reconnecting", n);
      break;
    }
  }

done:
  s_streaming = false;
  free(buf);
  if (client) {
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
  }
}

static void net_task(void *arg) {
  (void)arg;
  uint32_t flushed_for = UINT32_MAX;
  uint32_t backoff_ms = 1000;
  bool first = true;

  bool stopped_flushed = false;

  while (true) {
    if (s_paused) {
      /* Stopped: drop what is buffered once, then idle until resumed. */
      s_streaming = false;
      if (!stopped_flushed) {
        stopped_flushed = true;
        flush_decoder();
        audio_output_flush();
        s_title[0] = '\0';
        flushed_for = UINT32_MAX; /* force a clean start when resumed */
      }
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    stopped_flushed = false;

    if (!wifi_manager_is_connected()) {
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    uint32_t sel = s_select_gen;
    size_t idx = s_station;
    if (sel != flushed_for) {
      /* New station: discard everything from the previous one. */
      flush_decoder();
      s_title[0] = '\0';
      flushed_for = sel;
      backoff_ms = 1000;
    }
    if (!first) {
      s_reconnects++;
    }
    first = false;

    TickType_t started = xTaskGetTickCount();
    stream_once(idx, sel);

    if (sel != s_select_gen) {
      continue; /* switching station: reconnect straight away */
    }
    /* Back off, but start over if the stream had been healthy for a while. */
    if ((xTaskGetTickCount() - started) > pdMS_TO_TICKS(15000)) {
      backoff_ms = 1000;
    }
    vTaskDelay(pdMS_TO_TICKS(backoff_ms));
    if (backoff_ms < 10000) {
      backoff_ms *= 2;
    }
  }
}

/* ── Decoder ─────────────────────────────────────────────────────────────── */

/* Common CBR rates: a measured 127.6 kbit/s is shown as the 128 it really is. */
static uint32_t snap_bitrate(uint32_t kbps) {
  static const uint16_t k_rates[] = {32,  40,  48,  56,  64,  80,  96,
                                     112, 128, 160, 192, 224, 256, 320};
  for (size_t i = 0; i < sizeof(k_rates) / sizeof(k_rates[0]); i++) {
    uint32_t r = k_rates[i];
    uint32_t diff = kbps > r ? kbps - r : r - kbps;
    if (diff * 100 <= r * 4) { /* within 4 % */
      return r;
    }
  }
  return kbps;
}

typedef struct {
  uint32_t hist[BR_HIST];
  size_t n;    /* samples held */
  size_t head; /* next slot */
} br_state_t;

static void br_reset(br_state_t *b) {
  memset(b, 0, sizeof(*b));
  s_vbr = false;
  s_bitrate_kbps = s_bitrate_hdr;
}

/* Feed one measured window (kbit/s); updates s_vbr and s_bitrate_kbps.
 * Constant bitrate: a steady number (the icy-br value, else the snapped
 * average).  Variable bitrate: the live measured value, so it moves. */
static void br_update(br_state_t *b, uint32_t measured) {
  b->hist[b->head] = measured;
  b->head = (b->head + 1) % BR_HIST;
  if (b->n < BR_HIST) {
    b->n++;
  }
  uint32_t lo = UINT32_MAX, hi = 0;
  uint64_t sum = 0;
  for (size_t i = 0; i < b->n; i++) {
    uint32_t v = b->hist[i];
    lo = v < lo ? v : lo;
    hi = v > hi ? v : hi;
    sum += v;
  }
  uint32_t avg = (uint32_t)(sum / b->n);

  if (s_codec == ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC) {
    s_vbr = true; /* lossless: always variable */
  } else if (b->n >= BR_MIN_SAMPLES && avg > 0) {
    uint32_t spread_pct = (uint32_t)((uint64_t)(hi - lo) * 100 / avg);
    if (!s_vbr && spread_pct > BR_VBR_SET_PCT) {
      s_vbr = true;
    } else if (s_vbr && spread_pct < BR_VBR_CLEAR_PCT) {
      s_vbr = false;
    }
  }

  if (s_vbr) {
    s_bitrate_kbps = measured;
  } else if (s_bitrate_hdr > 0) {
    s_bitrate_kbps = s_bitrate_hdr;
  } else {
    s_bitrate_kbps = snap_bitrate(avg);
  }
}

typedef struct {
  esp_audio_simple_dec_handle_t dec;
  esp_audio_simple_dec_type_t type;
  uint8_t *pcm; /* decoder output */
  size_t pcm_cap;
  int16_t *conv;        /* 24/32-bit decoder output -> 16-bit */
  size_t conv_cap;      /* samples */
  int16_t *stereo;      /* mono/multichannel -> stereo scratch */
  size_t stereo_cap;    /* frames */
  int16_t *resampled;   /* resampler output */
  size_t resampled_cap; /* frames */
  uint32_t rate;
  uint8_t channels;
  uint8_t bits; /* bits per sample of the decoder output: 16, 24 or 32 */
  bool format_ok;
  bool resampling;
  uint32_t gen;
} dec_state_t;

static void dec_close(dec_state_t *d) {
  if (d->dec) {
    esp_audio_simple_dec_close(d->dec);
    d->dec = NULL;
  }
  d->rate = 0;
  d->channels = 0;
  d->bits = 16;
  d->format_ok = false;
  d->resampling = false;
  s_rate = 0;
  s_bitrate_kbps = 0;
  s_vbr = false;
  s_channels = 0;
  audio_resample_destroy();
}

static bool dec_open(dec_state_t *d, esp_audio_simple_dec_type_t type) {
  esp_audio_simple_dec_cfg_t cfg = {.dec_type = type};
  esp_audio_err_t err = esp_audio_simple_dec_open(&cfg, &d->dec);
  if (err != ESP_AUDIO_ERR_OK) {
    ESP_LOGE(TAG, "Cannot open %s decoder (%d)",
             esp_audio_simple_dec_get_name(type), err);
    d->dec = NULL;
    return false;
  }
  d->type = type;
  ESP_LOGI(TAG, "%s decoder ready", esp_audio_simple_dec_get_name(type));
  return true;
}

/* Prepare for a stream with this format.  Sets d->format_ok. */
static void dec_set_format(dec_state_t *d, uint32_t rate, uint8_t channels) {
  d->rate = rate;
  d->channels = channels;
  d->format_ok = false;
  d->resampling = false;
  audio_resample_destroy();

  if (rate != OUT_RATE) {
    if (!CAN_RESAMPLE) {
      ESP_LOGE(TAG,
               "Stream is %lu Hz but the USB output is fixed at %d Hz and "
               "resampling is not built in for that rate. Set the USB DAC "
               "sample rate to 48000 in menuconfig.",
               (unsigned long)rate, OUT_RATE);
      return;
    }
    if (!audio_resample_init(rate, OUT_RATE, 2)) {
      ESP_LOGE(TAG, "Resampler init failed (%lu -> %d Hz)", (unsigned long)rate,
               OUT_RATE);
      return;
    }
    size_t cap = (size_t)((double)SLICE_FRAMES * OUT_RATE / rate) + 32;
    if (cap > d->resampled_cap) {
      free(d->resampled);
      d->resampled = malloc(cap * 2 * sizeof(int16_t));
      d->resampled_cap = d->resampled ? cap : 0;
    }
    if (!d->resampled) {
      ESP_LOGE(TAG, "Out of memory for resampler buffer");
      return;
    }
    d->resampling = true;
  }
  d->format_ok = true;
  s_rate = rate;
  s_channels = channels;
  ESP_LOGI(TAG, "Stream: %lu Hz, %u ch%s", (unsigned long)rate, channels,
           d->resampling ? " (resampled)" : "");
}

/* Wait for room in the USB FIFO, then queue.  Returns false if the decoder
 * was told to start over. */
static bool write_paced(const dec_state_t *d, const int16_t *pcm,
                        size_t frames) {
  while (frames > 0) {
    if (s_gen != d->gen) {
      return false;
    }
    audio_output_stats_t st;
    audio_output_get_stats(&st);
    if (!st.connected) {
      /* No DAC: discard at real-time speed so the stream stays live. */
      TickType_t t = pdMS_TO_TICKS((uint64_t)frames * 1000 / OUT_RATE);
      vTaskDelay(t ? t : 1);
      return true;
    }
    size_t free_frames = (st.capacity_bytes - st.fill_bytes) / 4;
    if (free_frames == 0) {
      TickType_t t = pdMS_TO_TICKS(5);
      vTaskDelay(t ? t : 1);
      continue;
    }
    size_t n = frames < free_frames ? frames : free_frames;
    n = audio_output_write(pcm, n);
    pcm += n * 2;
    frames -= n;
  }
  return true;
}

/* Turn decoded PCM into stereo at the USB rate and queue it. */
static bool output_pcm(dec_state_t *d, const int16_t *pcm, size_t frames) {
  while (frames > 0) {
    size_t slice = frames < SLICE_FRAMES ? frames : SLICE_FRAMES;
    const int16_t *src = pcm;

    if (d->channels != 2) {
      for (size_t i = 0; i < slice; i++) {
        int16_t l = pcm[i * d->channels];
        int16_t r = d->channels > 1 ? pcm[i * d->channels + 1] : l;
        d->stereo[i * 2] = l;
        d->stereo[i * 2 + 1] = r;
      }
      src = d->stereo;
    }

    const int16_t *out = src;
    size_t out_frames = slice;
    if (d->resampling) {
      out_frames =
          audio_resample_process(src, slice, d->resampled, d->resampled_cap);
      out = d->resampled;
    }
    if (!write_paced(d, out, out_frames)) {
      return false;
    }
    pcm += slice * d->channels;
    frames -= slice;
  }
  return true;
}

static bool grow_pcm(dec_state_t *d, size_t needed) {
  uint8_t *p = realloc(d->pcm, needed);
  if (!p) {
    ESP_LOGE(TAG, "Out of memory for %u byte decode buffer", (unsigned)needed);
    return false;
  }
  d->pcm = p;
  d->pcm_cap = needed;
  return true;
}

/* FLAC can be 24-bit (or 32-bit): keep the top 16 bits, rounded.  24-bit
 * samples are packed in 3 bytes, 32-bit samples in 4 (little endian). */
static const int16_t *convert_to_16(dec_state_t *d, const uint8_t *src,
                                    size_t frames) {
  size_t samples = frames * d->channels;
  if (samples > d->conv_cap) {
    int16_t *p = realloc(d->conv, samples * sizeof(int16_t));
    if (!p) {
      ESP_LOGE(TAG, "Out of memory for the 16-bit conversion buffer");
      return NULL;
    }
    d->conv = p;
    d->conv_cap = samples;
  }
  for (size_t i = 0; i < samples; i++) {
    int32_t v;
    if (d->bits == 24) {
      const uint8_t *s = src + i * 3;
      v = (int32_t)(((uint32_t)s[0] << 8) | ((uint32_t)s[1] << 16) |
                    ((uint32_t)s[2] << 24)) >>
          8;
      v = (v + 128) >> 8;
    } else {
      const uint8_t *s = src + i * 4;
      v = (int32_t)((uint32_t)s[0] | ((uint32_t)s[1] << 8) |
                    ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24));
      v = (int32_t)(((int64_t)v + 32768) >> 16);
    }
    if (v > 32767) {
      v = 32767;
    } else if (v < -32768) {
      v = -32768;
    }
    d->conv[i] = (int16_t)v;
  }
  return d->conv;
}

static void decode_chunk(dec_state_t *d, uint8_t *data, size_t len) {
  esp_audio_simple_dec_raw_t raw = {.buffer = data, .len = (uint32_t)len};

  while (raw.len > 0) {
    esp_audio_simple_dec_out_t out = {.buffer = d->pcm,
                                      .len = (uint32_t)d->pcm_cap};
    esp_audio_err_t err = esp_audio_simple_dec_process(d->dec, &raw, &out);
    if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
      if (!grow_pcm(d, out.needed_size)) {
        return;
      }
      continue;
    }
    if (err != ESP_AUDIO_ERR_OK) {
      /* Bad frame or lost sync (e.g. after a reconnect); drop this chunk, the
       * parser finds the next frame header by itself. */
      s_decode_errors++;
      return;
    }

    if (out.decoded_size > 0) {
      esp_audio_simple_dec_info_t info;
      if (esp_audio_simple_dec_get_info(d->dec, &info) == ESP_AUDIO_ERR_OK &&
          info.channel > 0 &&
          (info.sample_rate != d->rate || info.channel != d->channels)) {
        if (info.bits_per_sample != 16 && info.bits_per_sample != 24 &&
            info.bits_per_sample != 32) {
          ESP_LOGE(TAG, "Unsupported %u-bit decoder output",
                   info.bits_per_sample);
          return;
        }
        d->bits = (uint8_t)info.bits_per_sample;
        size_t need = SLICE_FRAMES;
        if (need > d->stereo_cap) {
          free(d->stereo);
          d->stereo = malloc(need * 2 * sizeof(int16_t));
          d->stereo_cap = d->stereo ? need : 0;
        }
        if (!d->stereo) {
          ESP_LOGE(TAG, "Out of memory");
          return;
        }
        dec_set_format(d, info.sample_rate, info.channel);
      }
      if (d->format_ok) {
        size_t bytes_per_sample = d->bits / 8u;
        size_t frames = out.decoded_size / (bytes_per_sample * d->channels);
        const int16_t *pcm16 = (const int16_t *)out.buffer;
        if (d->bits != 16) {
          pcm16 = convert_to_16(d, out.buffer, frames);
          if (!pcm16) {
            return;
          }
        }
        if (!output_pcm(d, pcm16, frames)) {
          return;
        }
      }
    }

    if (raw.consumed == 0 && out.decoded_size == 0) {
      break; /* no progress */
    }
    raw.buffer += raw.consumed;
    raw.len -= raw.consumed;
  }
}

static void dec_task(void *arg) {
  (void)arg;
  esp_audio_dec_register_default();
  esp_audio_simple_dec_register_default();

  dec_state_t d = {0};
  d.pcm_cap = 0;
  if (!grow_pcm(&d, 8192)) {
    vTaskDelete(NULL);
    return;
  }
  uint8_t *in = malloc(DEC_CHUNK_BYTES);
  if (!in) {
    ESP_LOGE(TAG, "Out of memory");
    vTaskDelete(NULL);
    return;
  }

  bool prebuffering = true;
  uint32_t meas_bytes = 0;
  TickType_t meas_start = xTaskGetTickCount();
  br_state_t br;
  br_reset(&br);

  while (true) {
    if (s_gen != d.gen) {
      /* Fresh stream: drop old decoder, buffered bytes and queued audio. */
      d.gen = s_gen;
      dec_close(&d);
      while (xStreamBufferReceive(s_sb, in, DEC_CHUNK_BYTES, 0) > 0) {
      }
      audio_output_flush();
      prebuffering = true;
      meas_bytes = 0;
      meas_start = xTaskGetTickCount();
      br_reset(&br);
      s_dec_gen = d.gen;
      continue;
    }

    if (prebuffering) {
      size_t need = s_codec == ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC
                        ? FLAC_PREBUFFER_BYTES
                        : PREBUFFER_BYTES;
      if (xStreamBufferBytesAvailable(s_sb) >= need) {
        prebuffering = false;
        meas_bytes = 0;
        meas_start = xTaskGetTickCount();
        br_reset(&br);
        ESP_LOGI(TAG, "Buffered %u KB, starting playback",
                 (unsigned)(need / 1024));
      } else {
        vTaskDelay(pdMS_TO_TICKS(20));
        continue;
      }
    }

    size_t n =
        xStreamBufferReceive(s_sb, in, DEC_CHUNK_BYTES, pdMS_TO_TICKS(100));
    if (n == 0) {
      continue;
    }

    /* The decoder is paced to playback speed, so the bytes it consumes per
     * second are the stream's real bitrate.  br_update() tells constant from
     * variable bitrate and shows the live value only for variable streams. */
    meas_bytes += (uint32_t)n;
    TickType_t now = xTaskGetTickCount();
    if ((now - meas_start) >= pdMS_TO_TICKS(BITRATE_WINDOW_MS)) {
      uint32_t ms = (uint32_t)((now - meas_start) * portTICK_PERIOD_MS);
      uint32_t measured = (uint32_t)(((uint64_t)meas_bytes * 8 + ms / 2) / ms);
      meas_bytes = 0;
      meas_start = now;
      br_update(&br, measured);
    }

    if (!d.dec && !dec_open(&d, s_codec)) {
      vTaskDelay(pdMS_TO_TICKS(500)); /* drop data, retry on next chunk */
      continue;
    }
    decode_chunk(&d, in, n);
  }
}

/* ── Public API ──────────────────────────────────────────────────────────── */

esp_err_t radio_player_start(void) {
  if (g_station_count == 0) {
    ESP_LOGE(TAG, "No stations configured (see main/radio/stations.c)");
    return ESP_ERR_NOT_FOUND;
  }

  s_sb = xStreamBufferCreateWithCaps(BUFFER_BYTES, 1,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_sb) {
    s_sb = xStreamBufferCreateWithCaps(BUFFER_BYTES, 1, MALLOC_CAP_8BIT);
  }
  if (!s_sb) {
    ESP_LOGE(TAG, "Cannot allocate %u KB stream buffer",
             (unsigned)(BUFFER_BYTES / 1024));
    return ESP_ERR_NO_MEM;
  }

  BaseType_t ok = xTaskCreatePinnedToCore(dec_task, "radio_dec", 20480, NULL, 6,
                                          NULL, DEC_CORE);
  if (ok != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  ok = xTaskCreatePinnedToCore(net_task, "radio_net", 12288, NULL, 5, NULL,
                               NET_CORE);
  if (ok != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  ESP_LOGI(TAG, "Starting with \"%s\"", g_stations[0].name);
  return ESP_OK;
}

void radio_player_select(size_t index) {
  if (index >= g_station_count) {
    return;
  }
  ESP_LOGI(TAG, "Switching to \"%s\"", g_stations[index].name);
  s_station = index;
  s_paused = false; /* choosing a station starts playback */
  s_select_gen++;
}

void radio_player_set_paused(bool paused) {
  if (s_paused == paused) {
    return;
  }
  ESP_LOGI(TAG, "%s", paused ? "Stopped" : "Resumed");
  s_paused = paused;
  s_select_gen++; /* makes the network task leave the current stream */
}

bool radio_player_is_paused(void) {
  return s_paused;
}

void radio_player_next(void) {
  radio_player_select((s_station + 1) % g_station_count);
}

void radio_player_get_stats(radio_player_stats_t *stats) {
  if (!stats) {
    return;
  }
  memset(stats, 0, sizeof(*stats));
  stats->station = g_stations[s_station].name;
  stats->streaming = s_streaming;
  esp_audio_simple_dec_type_t codec = s_codec;
  stats->codec = (s_rate && codec != ESP_AUDIO_SIMPLE_DEC_TYPE_NONE)
                     ? esp_audio_simple_dec_get_name(codec)
                     : "-";
  stats->sample_rate = s_rate;
  stats->bitrate_kbps = s_rate ? s_bitrate_kbps : 0;
  stats->vbr = s_rate ? s_vbr : false;
  stats->channels = s_channels;
  stats->buffered_bytes =
      s_sb ? (uint32_t)xStreamBufferBytesAvailable(s_sb) : 0;
  stats->capacity_bytes = (uint32_t)BUFFER_BYTES;
  stats->reconnects = s_reconnects;
  stats->decode_errors = s_decode_errors;
  strlcpy(stats->title, s_title, sizeof(stats->title));
}
