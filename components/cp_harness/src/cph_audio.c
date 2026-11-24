#include <string.h>

#include "cph_audio.h"

cph_pcm_format_t cph_pcm_default(void)
{
    cph_pcm_format_t f;
    f.sample_rate = 16000;
    f.channels = 1;
    f.bits = 16;
    return f;
}

size_t cph_pcm_frame_bytes(cph_pcm_format_t f)
{
    if ((f.bits != 8 && f.bits != 16 && f.bits != 24 && f.bits != 32) || f.channels == 0 || f.channels > 8 ||
        f.sample_rate < 1000 || f.sample_rate > 192000) {
        return 0;
    }
    return (size_t)f.channels * (size_t)(f.bits / 8u);
}

uint32_t cph_pcm_ms(cph_pcm_format_t f, size_t bytes)
{
    size_t fb = cph_pcm_frame_bytes(f);
    uint64_t frames;
    if (fb == 0) {
        return 0;
    }
    frames = (uint64_t)(bytes / fb);
    return (uint32_t)(frames * 1000u / f.sample_rate);
}

static size_t mem_read(void *user, uint8_t *buf, size_t cap)
{
    cph_mem_audio_t *m = (cph_mem_audio_t *)user;
    size_t n = m->len - m->pos;
    if (n > cap) {
        n = cap;
    }
    memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return n;
}

static bool mem_rewind(void *user)
{
    ((cph_mem_audio_t *)user)->pos = 0;
    return true;
}

cph_audio_source_t cph_mem_audio_source(cph_mem_audio_t *m, const uint8_t *data, size_t len)
{
    cph_audio_source_t s;
    m->data = data;
    m->len = data != NULL ? len : 0;
    m->pos = 0;
    s.read = mem_read;
    s.rewind = mem_rewind;
    s.user = m;
    s.total_bytes = m->len;
    return s;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

size_t cph_wav_header(uint8_t out[CPH_WAV_HEADER_BYTES], cph_pcm_format_t f, uint32_t data_bytes)
{
    size_t fb = cph_pcm_frame_bytes(f);
    if (fb == 0 || data_bytes > 0xFFFFFFFFu - 36u) {
        return 0;
    }
    memcpy(out, "RIFF", 4);
    put_le32(out + 4, 36u + data_bytes);
    memcpy(out + 8, "WAVEfmt ", 8);
    put_le32(out + 16, 16);
    put_le16(out + 20, 1); /* PCM */
    put_le16(out + 22, f.channels);
    put_le32(out + 24, f.sample_rate);
    put_le32(out + 28, f.sample_rate * (uint32_t)fb);
    put_le16(out + 32, (uint16_t)fb);
    put_le16(out + 34, f.bits);
    memcpy(out + 36, "data", 4);
    put_le32(out + 40, data_bytes);
    return CPH_WAV_HEADER_BYTES;
}

bool cph_wav_parse(const uint8_t *file, size_t len, cph_pcm_format_t *fmt, size_t *data_off, size_t *data_len)
{
    size_t pos = 12;
    bool have_fmt = false;
    if (file == NULL || len < 12 || memcmp(file, "RIFF", 4) != 0 || memcmp(file + 8, "WAVE", 4) != 0) {
        return false;
    }
    while (pos + 8 <= len) {
        uint32_t csize = get_le32(file + pos + 4);
        const uint8_t *body = file + pos + 8;
        size_t avail = len - pos - 8;
        if (memcmp(file + pos, "fmt ", 4) == 0) {
            if (csize < 16 || avail < 16 || get_le16(body) != 1) {
                return false;
            }
            fmt->channels = get_le16(body + 2);
            fmt->sample_rate = get_le32(body + 4);
            fmt->bits = get_le16(body + 14);
            have_fmt = cph_pcm_frame_bytes(*fmt) != 0;
        } else if (memcmp(file + pos, "data", 4) == 0) {
            if (!have_fmt) {
                return false;
            }
            *data_off = pos + 8;
            *data_len = csize < avail ? csize : avail;
            return true;
        }
        if (csize > len) {
            return false;
        }
        pos += 8u + (size_t)csize + (csize & 1u);
    }
    return false;
}

void cph_audio_sink_init(cph_audio_sink_t *s, bool (*write)(void *user, const uint8_t *pcm, size_t len), void *user)
{
    memset(s, 0, sizeof(*s));
    s->magic = CPH_SINK_MAGIC;
    s->write = write;
    s->user = user;
}

bool cph_audio_sink_valid(const cph_audio_sink_t *s)
{
    return s != NULL && s->magic == CPH_SINK_MAGIC && s->write != NULL && (s->wait == NULL || s->space != NULL);
}

cph_sink_result_t cph_sink_put(const cph_audio_sink_t *s, const uint8_t *p, size_t n, size_t frame, cph_clock_t clock,
                               uint32_t deadline, size_t *done)
{
    *done = 0;
    if (frame == 0) {
        frame = 1;
    }
    if (s->space == NULL) {
        if (n > 0 && !s->write(s->user, p, n)) {
            return CPH_SINK_REFUSED;
        }
        *done = n;
        return CPH_SINK_OK;
    }
    while (*done < n) {
        size_t sp = s->space(s->user), k;
        int32_t left;
        sp -= sp % frame;
        if (sp == 0) {
            left = (int32_t)(deadline - clock.now_ms(clock.ctx));
            if (left <= 0 || s->wait == NULL) {
                return CPH_SINK_FULL;
            }
            if (!s->wait(s->user, (uint32_t)left < 50u ? (uint32_t)left : 50u)) {
                return CPH_SINK_FULL; /* the sink says no space will come (e.g. playback stopped) */
            }
            continue;
        }
        k = n - *done < sp ? n - *done : sp;
        if (!s->write(s->user, p + *done, k)) {
            return CPH_SINK_REFUSED;
        }
        *done += k;
    }
    return CPH_SINK_OK;
}
