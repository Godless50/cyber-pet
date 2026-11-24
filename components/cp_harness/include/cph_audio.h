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
 * Sink for synthesised PCM (the speaker). write() always receives whole sample frames (the TTS chain
 * re-assembles samples split across network chunks); returning false stops the synthesis.
 */
typedef struct {
    bool (*write)(void *user, const uint8_t *pcm, size_t len);
    void *user;
} cph_audio_sink_t;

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
