/*
 * CyberPet link protocol v1 - portable C99 codec. See docs/protocol.md and include/cp_proto.h.
 *
 * Parser behaviour (exact):
 *
 *  The parser keeps one candidate frame in p->buf, always starting at a 0xAA byte (buf[0] == 0xAA when
 *  fill > 0). After every appended byte it runs "resolve", which repeats:
 *    - buf[0] != AA              : drop leading bytes up to the next AA (all counted in dropped_bytes);
 *    - fill >= 2, buf[1] != 55   : drop that AA (1 byte), continue hunting;
 *    - fill < 5 or fill < LEN+7  : need more input, stop (no frame);
 *    - CRC ok                    : remove the frame from the buffer (the rest is kept), frames_ok++, emit;
 *    - CRC bad                   : crc_errors++, drop exactly ONE byte (the candidate's first sync byte)
 *                                  and continue; the buffered remainder is rescanned immediately.
 *  Rescanning therefore recovers a valid frame hidden inside a corrupt candidate, e.g. after a fake
 *  "AA 55 .. LEN=255" header, even when the whole valid frame is already in the buffer.
 *
 *  cp_parser_feed returns at most one frame per call. It first resolves what is already buffered:
 *  if a complete valid frame is waiting there (left over from a rescan or from an earlier emission),
 *  it is returned with *consumed == 0. Otherwise input bytes are consumed one at a time and the call
 *  returns as soon as one completes a frame (*consumed = bytes used up to and including it).
 *  Callers must therefore drain: after a true return keep calling (with the remaining input, or with
 *  len == 0 / data == NULL once it is exhausted) until false is returned. A call with len == 0 is
 *  valid and never loses a buffered frame. Behaviour does not depend on how the input is chunked.
 *  A candidate with a large LEN stays pending until LEN+7 bytes arrived (at most 262), so a valid
 *  frame inside it is released only once the candidate is complete and failed its CRC.
 *
 *  Accounting: bytes fed == bytes of emitted frames + dropped_bytes + p->fill.
 */
#include "cp_proto.h"

#include <string.h>

uint16_t cp_crc16(uint16_t crc, const uint8_t *data, size_t len)
{
    size_t i;
    if (data == NULL) {
        return crc;
    }
    for (i = 0; i < len; i++) {
        int b;
        crc = (uint16_t)(crc ^ ((uint16_t)data[i] << 8));
        for (b = 0; b < 8; b++) {
            if (crc & 0x8000u) {
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

size_t cp_frame_encode(uint8_t type, uint8_t seq, const uint8_t *payload, size_t len,
                       uint8_t *out, size_t out_cap)
{
    uint16_t crc;
    if (out == NULL || len > CP_MAX_PAYLOAD || (payload == NULL && len > 0) ||
        out_cap < len + CP_FRAME_OVERHEAD) {
        return 0;
    }
    out[0] = CP_SYNC0;
    out[1] = CP_SYNC1;
    out[2] = type;
    out[3] = seq;
    out[4] = (uint8_t)len;
    if (len > 0) {
        memcpy(&out[5], payload, len);
    }
    crc = cp_crc16(0xFFFFu, &out[2], len + 3u);
    out[5 + len] = (uint8_t)(crc >> 8);
    out[6 + len] = (uint8_t)(crc & 0xFFu);
    return len + CP_FRAME_OVERHEAD;
}

/* ---- parser ---- */

void cp_parser_init(cp_parser_t *p)
{
    if (p == NULL) {
        return;
    }
    memset(p, 0, sizeof(*p));
}

/* Drops n bytes from the front of the buffer. */
static void parser_drop(cp_parser_t *p, uint16_t n)
{
    if (n >= p->fill) {
        p->dropped_bytes += p->fill;
        p->fill = 0;
        return;
    }
    memmove(p->buf, p->buf + n, (size_t)(p->fill - n));
    p->fill = (uint16_t)(p->fill - n);
    p->dropped_bytes += n;
}

static bool parser_resolve(cp_parser_t *p, cp_frame_t *out)
{
    for (;;) {
        uint16_t total;
        uint16_t crc_calc;
        uint16_t crc_rx;
        uint16_t i;

        if (p->fill == 0) {
            return false;
        }
        if (p->buf[0] != CP_SYNC0) {
            for (i = 1; i < p->fill && p->buf[i] != CP_SYNC0; i++) {
            }
            parser_drop(p, i);
            continue;
        }
        if (p->fill >= 2 && p->buf[1] != CP_SYNC1) {
            parser_drop(p, 1);
            continue;
        }
        if (p->fill < 5) {
            return false;
        }
        total = (uint16_t)(p->buf[4] + CP_FRAME_OVERHEAD);
        if (p->fill < total) {
            return false;
        }
        crc_calc = cp_crc16(0xFFFFu, &p->buf[2], (size_t)(total - 4u));
        crc_rx = (uint16_t)(((uint16_t)p->buf[total - 2] << 8) | p->buf[total - 1]);
        if (crc_calc != crc_rx) {
            p->crc_errors++;
            parser_drop(p, 1);
            continue;
        }
        out->type = p->buf[2];
        out->seq = p->buf[3];
        out->len = p->buf[4];
        memset(out->payload, 0, sizeof(out->payload));
        if (out->len > 0) {
            memcpy(out->payload, &p->buf[5], out->len);
        }
        p->frames_ok++;
        if (total < p->fill) {
            memmove(p->buf, p->buf + total, (size_t)(p->fill - total));
        }
        p->fill = (uint16_t)(p->fill - total);
        return true;
    }
}

bool cp_parser_feed(cp_parser_t *p, const uint8_t *data, size_t len, size_t *consumed, cp_frame_t *out)
{
    size_t i;
    if (consumed != NULL) {
        *consumed = 0;
    }
    if (p == NULL || consumed == NULL || out == NULL) {
        return false;
    }
    if (parser_resolve(p, out)) {
        return true;
    }
    if (data == NULL) {
        return false;
    }
    for (i = 0; i < len; i++) {
        p->buf[p->fill++] = data[i];
        if (parser_resolve(p, out)) {
            *consumed = i + 1u;
            return true;
        }
    }
    *consumed = len;
    return false;
}

/* ---- little-endian helpers ---- */

bool cp_parser_flush(cp_parser_t *p, cp_frame_t *out)
{
    if (p == NULL || out == NULL) {
        return false;
    }
    for (;;) {
        if (parser_resolve(p, out)) {
            return true;
        }
        if (p->fill == 0u) {
            return false;
        }
        /* The pending candidate is stale: discard its first sync byte and rescan the rest. */
        parser_drop(p, 1u);
    }
}

static void put_u16(uint8_t *o, uint16_t v)
{
    o[0] = (uint8_t)(v & 0xFFu);
    o[1] = (uint8_t)(v >> 8);
}

static void put_u32(uint8_t *o, uint32_t v)
{
    o[0] = (uint8_t)(v & 0xFFu);
    o[1] = (uint8_t)((v >> 8) & 0xFFu);
    o[2] = (uint8_t)((v >> 16) & 0xFFu);
    o[3] = (uint8_t)(v >> 24);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_i16(uint8_t *o, int16_t v) { put_u16(o, (uint16_t)v); }
static void put_i32(uint8_t *o, int32_t v) { put_u32(o, (uint32_t)v); }

static int16_t get_i16(const uint8_t *p)
{
    uint16_t u = get_u16(p);
    return u <= 0x7FFFu ? (int16_t)u : (int16_t)((int32_t)u - 65536);
}

static int32_t get_i32(const uint8_t *p)
{
    uint32_t u = get_u32(p);
    return u <= 0x7FFFFFFFu ? (int32_t)u : (int32_t)(-(int32_t)(~u) - 1);
}

/* ---- payload codecs ---- */

size_t cp_heartbeat_encode(const cp_heartbeat_t *m, uint8_t *out)
{
    if (m == NULL || out == NULL) {
        return 0;
    }
    put_u32(out, m->sender_uptime_ms);
    return CP_LEN_HEARTBEAT;
}

bool cp_heartbeat_decode(const uint8_t *payload, size_t len, cp_heartbeat_t *m)
{
    if (payload == NULL || m == NULL || len != CP_LEN_HEARTBEAT) {
        return false;
    }
    m->sender_uptime_ms = get_u32(payload);
    return true;
}

size_t cp_motion_cmd_encode(const cp_motion_cmd_t *m, uint8_t *out)
{
    if (m == NULL || out == NULL) {
        return 0;
    }
    put_i16(out, m->throttle_permille);
    put_i16(out + 2, m->steer_permille);
    put_u16(out + 4, m->duration_ms);
    return CP_LEN_MOTION_CMD;
}

bool cp_motion_cmd_decode(const uint8_t *payload, size_t len, cp_motion_cmd_t *m)
{
    if (payload == NULL || m == NULL || len != CP_LEN_MOTION_CMD) {
        return false;
    }
    m->throttle_permille = get_i16(payload);
    m->steer_permille = get_i16(payload + 2);
    m->duration_ms = get_u16(payload + 4);
    return true;
}

bool cp_motion_cmd_valid(const cp_motion_cmd_t *m)
{
    if (m == NULL) {
        return false;
    }
    return m->throttle_permille >= -1000 && m->throttle_permille <= 1000 &&
           m->steer_permille >= -1000 && m->steer_permille <= 1000 &&
           m->duration_ms >= 1u && m->duration_ms <= CP_MOTION_MAX_DURATION_MS;
}

size_t cp_gesture_encode(const cp_gesture_t *m, uint8_t *out)
{
    if (m == NULL || out == NULL) {
        return 0;
    }
    out[0] = m->gesture_id;
    put_i16(out + 1, m->param);
    put_u16(out + 3, m->duration_ms);
    return CP_LEN_GESTURE;
}

bool cp_gesture_decode(const uint8_t *payload, size_t len, cp_gesture_t *m)
{
    if (payload == NULL || m == NULL || len != CP_LEN_GESTURE) {
        return false;
    }
    m->gesture_id = payload[0];
    m->param = get_i16(payload + 1);
    m->duration_ms = get_u16(payload + 3);
    return true;
}

size_t cp_stop_encode(const cp_stop_t *m, uint8_t *out)
{
    if (m == NULL || out == NULL) {
        return 0;
    }
    out[0] = m->reason;
    return CP_LEN_STOP;
}

bool cp_stop_decode(const uint8_t *payload, size_t len, cp_stop_t *m)
{
    if (payload == NULL || m == NULL || len != CP_LEN_STOP) {
        return false;
    }
    m->reason = payload[0];
    return true;
}

size_t cp_service_encode(const cp_service_t *m, uint8_t *out)
{
    if (m == NULL || out == NULL) {
        return 0;
    }
    out[0] = m->op;
    put_i32(out + 1, m->arg);
    return CP_LEN_SERVICE;
}

bool cp_service_decode(const uint8_t *payload, size_t len, cp_service_t *m)
{
    if (payload == NULL || m == NULL || len != CP_LEN_SERVICE) {
        return false;
    }
    m->op = payload[0];
    m->arg = get_i32(payload + 1);
    return true;
}

size_t cp_telemetry_encode(const cp_telemetry_t *m, uint8_t *out)
{
    if (m == NULL || out == NULL) {
        return 0;
    }
    put_u32(out + 0, m->uptime_ms);
    put_u16(out + 4, m->vbat_drive_mv);
    put_u16(out + 6, m->vbat_logic_mv);
    put_i16(out + 8, m->throttle_target_permille);
    put_i16(out + 10, m->throttle_applied_permille);
    put_u16(out + 12, m->esc_pulse_us);
    put_i16(out + 14, m->steer_target_permille);
    put_i16(out + 16, m->steer_pos_permille);
    put_u16(out + 18, m->steer_adc_raw);
    put_i16(out + 20, m->steer_drive_permille);
    put_i16(out + 22, m->speed_mm_s);
    out[24] = m->state;
    out[25] = m->flags;
    put_u16(out + 26, m->fault_flags);
    return CP_LEN_TELEMETRY;
}

bool cp_telemetry_decode(const uint8_t *payload, size_t len, cp_telemetry_t *m)
{
    if (payload == NULL || m == NULL || len != CP_LEN_TELEMETRY) {
        return false;
    }
    m->uptime_ms = get_u32(payload + 0);
    m->vbat_drive_mv = get_u16(payload + 4);
    m->vbat_logic_mv = get_u16(payload + 6);
    m->throttle_target_permille = get_i16(payload + 8);
    m->throttle_applied_permille = get_i16(payload + 10);
    m->esc_pulse_us = get_u16(payload + 12);
    m->steer_target_permille = get_i16(payload + 14);
    m->steer_pos_permille = get_i16(payload + 16);
    m->steer_adc_raw = get_u16(payload + 18);
    m->steer_drive_permille = get_i16(payload + 20);
    m->speed_mm_s = get_i16(payload + 22);
    m->state = payload[24];
    m->flags = payload[25];
    m->fault_flags = get_u16(payload + 26);
    return true;
}

size_t cp_event_encode(const cp_event_t *m, uint8_t *out)
{
    if (m == NULL || out == NULL) {
        return 0;
    }
    put_u32(out, m->uptime_ms);
    out[4] = m->event_id;
    put_i32(out + 5, m->arg);
    return CP_LEN_EVENT;
}

bool cp_event_decode(const uint8_t *payload, size_t len, cp_event_t *m)
{
    if (payload == NULL || m == NULL || len != CP_LEN_EVENT) {
        return false;
    }
    m->uptime_ms = get_u32(payload);
    m->event_id = payload[4];
    m->arg = get_i32(payload + 5);
    return true;
}

size_t cp_info_encode(const cp_info_t *m, uint8_t *out)
{
    if (m == NULL || out == NULL) {
        return 0;
    }
    out[0] = m->proto_version;
    out[1] = m->fw_major;
    out[2] = m->fw_minor;
    out[3] = m->fw_patch;
    put_u32(out + 4, m->git_sha_short);
    put_u16(out + 8, m->throttle_limit_permille);
    out[10] = m->reset_reason;
    out[11] = m->board_role;
    return CP_LEN_INFO;
}

bool cp_info_decode(const uint8_t *payload, size_t len, cp_info_t *m)
{
    if (payload == NULL || m == NULL || len != CP_LEN_INFO) {
        return false;
    }
    m->proto_version = payload[0];
    m->fw_major = payload[1];
    m->fw_minor = payload[2];
    m->fw_patch = payload[3];
    m->git_sha_short = get_u32(payload + 4);
    m->throttle_limit_permille = get_u16(payload + 8);
    m->reset_reason = payload[10];
    m->board_role = payload[11];
    return true;
}

size_t cp_ack_encode(const cp_ack_t *m, uint8_t *out)
{
    if (m == NULL || out == NULL) {
        return 0;
    }
    out[0] = m->type;
    out[1] = m->seq;
    return CP_LEN_ACK;
}

bool cp_ack_decode(const uint8_t *payload, size_t len, cp_ack_t *m)
{
    if (payload == NULL || m == NULL || len != CP_LEN_ACK) {
        return false;
    }
    m->type = payload[0];
    m->seq = payload[1];
    return true;
}

size_t cp_nack_encode(const cp_nack_t *m, uint8_t *out)
{
    if (m == NULL || out == NULL) {
        return 0;
    }
    out[0] = m->type;
    out[1] = m->seq;
    out[2] = m->reason;
    return CP_LEN_NACK;
}

bool cp_nack_decode(const uint8_t *payload, size_t len, cp_nack_t *m)
{
    if (payload == NULL || m == NULL || len != CP_LEN_NACK) {
        return false;
    }
    m->type = payload[0];
    m->seq = payload[1];
    m->reason = payload[2];
    return true;
}
