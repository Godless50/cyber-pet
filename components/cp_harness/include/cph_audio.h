/*
 * Audio plumbing shared by STT, TTS and the dialogue turn. Baseline format on the ESP32-P4 rev v1.3
 * boards (no OPUS codec assumed): PCM16 little-endian, mono, 16 kHz (32 000 bytes per second) in both
 * directions; sample rate / channels / bits are configuration.
 */
#ifndef CPH_AUDIO_H
#define CPH_AUDIO_H

#include "cph_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t sample_rate; /* default 16000 */
    uint16_t channels;    /* default 1 */
    uint16_t bits;        /* default 16 */
} cph_pcm_format_t;

cph_pcm_format_t cph_pcm_default(void);
/* Bytes per sample frame (channels * bits / 8), 0 if the format is unsupported. */
size_t cph_pcm_frame_bytes(cph_pcm_format_t f);
/* Duration of `bytes` of PCM in ms (rounded down). */
uint32_t cph_pcm_ms(cph_pcm_format_t f, size_t bytes);

/*
 * Pull source of recorded PCM. read() returns 1..cap bytes, or 0 at the end / on error. rewind()
 * restarts from the first byte (needed for retries and model fallback); a source that cannot rewind
 * returns false and the chain then does not retry. total_bytes is the exact length.
 */
typedef struct {
    size_t (*read)(void *user, uint8_t *buf, size_t cap);
    bool (*rewind)(void *user);
    void *user;
    size_t total_bytes;
} cph_audio_source_t;

/* Source over a memory buffer (e.g. the recording kept in PSRAM). */
typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
} cph_mem_audio_t;

cph_audio_source_t cph_mem_audio_source(cph_mem_audio_t *m, const uint8_t *data, size_t len);

/*
 * Sink for synthesised PCM (the speaker). Contract (review 3 #6), the same for HTTP and WebSocket TTS:
 *   - write() receives whole sample frames only; it must not block for the playback time. It returns
 *     true when it took ALL len bytes, false when it refuses (the audio is dropped: the reply becomes
 *     partial and the history keeps only what was voiced).
 *   - space() (optional): bytes write() can take right now. When given, the TTS chains never offer more,
 *     and stop reading the network (TCP back-pressure) while the sink is full.
 *   - wait() (optional, with space()): block until space is available or ms elapsed (e.g. a semaphore
 *     given by the I2S task); returns true if space may be available, false if none will come (the rest is
 *     dropped). wait() must really block (up to ms): it is called in a loop until the deadline. Without wait(), a full sink at the
 *     end of the reply ends the playback of the rest (dropped, partial).
 * Size guidance: PCM16 mono 16 kHz = 32 000 B/s. The WebSocket TTS delivers a whole reply much faster
 * than real time (18 s of speech ~ 576 KB in about a second); with space()/wait() a queue of 1..2 s
 * (32..64 KB) is enough, without them the queue must hold the longest reply (speech cap 280 chars
 * ~ 20 s = 640 KB in PSRAM).
 * cph_audio_sink_init() is mandatory (sets the guard checked by every TTS entry point).
 */
#define CPH_SINK_MAGIC 0x534E4B33u
typedef struct {
    uint32_t magic; /* set by cph_audio_sink_init */
    bool (*write)(void *user, const uint8_t *pcm, size_t len);
    size_t (*space)(void *user);
    bool (*wait)(void *user, uint32_t ms);
    void *user;
} cph_audio_sink_t;

void cph_audio_sink_init(cph_audio_sink_t *s, bool (*write)(void *user, const uint8_t *pcm, size_t len), void *user);
bool cph_audio_sink_valid(const cph_audio_sink_t *s);

typedef enum { CPH_SINK_OK = 0, CPH_SINK_FULL = 1, CPH_SINK_REFUSED = 2 } cph_sink_result_t;
/* Writes p[0..n) (n a multiple of frame) honouring space()/wait() until clock reaches `deadline` (a
 * deadline in the past = take only what fits now). *done = bytes accepted. */
cph_sink_result_t cph_sink_put(const cph_audio_sink_t *s, const uint8_t *p, size_t n, size_t frame, cph_clock_t clock,
                               uint32_t deadline, size_t *done);

#define CPH_WAV_HEADER_BYTES 44u
/* Canonical 44-byte RIFF/WAVE PCM header. Returns 44, or 0 for an unsupported format / size. */
size_t cph_wav_header(uint8_t out[CPH_WAV_HEADER_BYTES], cph_pcm_format_t f, uint32_t data_bytes);
/*
 * Finds the PCM data of a WAV file (format tag 1, any chunk order, odd chunk padding). Returns false if
 * it is not a PCM WAV. *data_len is clipped to the file length.
 */
bool cph_wav_parse(const uint8_t *file, size_t len, cph_pcm_format_t *fmt, size_t *data_off, size_t *data_len);

#ifdef __cplusplus
}
#endif

#endif
