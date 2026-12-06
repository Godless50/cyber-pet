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
 *  Implementation note: consecutive drops of the hunting rules are merged into one memmove
 *  (next_start) and the CRC is table driven, so the pathological stream (AA 55 00 00 FF)* costs one
 *  ~260-byte CRC + one memmove per 5 input bytes; counters and results are identical.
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

/* CRC-16/CCITT-FALSE, table driven (poly 0x1021, MSB first): table[i] = CRC register after shifting
 * the byte i (in the high byte) through 8 rounds. */
static const uint16_t s_crc_table[256] = {
    0x0000u, 0x1021u, 0x2042u, 0x3063u, 0x4084u, 0x50A5u, 0x60C6u, 0x70E7u,
    0x8108u, 0x9129u, 0xA14Au, 0xB16Bu, 0xC18Cu, 0xD1ADu, 0xE1CEu, 0xF1EFu,
    0x1231u, 0x0210u, 0x3273u, 0x2252u, 0x52B5u, 0x4294u, 0x72F7u, 0x62D6u,
    0x9339u, 0x8318u, 0xB37Bu, 0xA35Au, 0xD3BDu, 0xC39Cu, 0xF3FFu, 0xE3DEu,
    0x2462u, 0x3443u, 0x0420u, 0x1401u, 0x64E6u, 0x74C7u, 0x44A4u, 0x5485u,
    0xA56Au, 0xB54Bu, 0x8528u, 0x9509u, 0xE5EEu, 0xF5CFu, 0xC5ACu, 0xD58Du,
    0x3653u, 0x2672u, 0x1611u, 0x0630u, 0x76D7u, 0x66F6u, 0x5695u, 0x46B4u,
    0xB75Bu, 0xA77Au, 0x9719u, 0x8738u, 0xF7DFu, 0xE7FEu, 0xD79Du, 0xC7BCu,
    0x48C4u, 0x58E5u, 0x6886u, 0x78A7u, 0x0840u, 0x1861u, 0x2802u, 0x3823u,
    0xC9CCu, 0xD9EDu, 0xE98Eu, 0xF9AFu, 0x8948u, 0x9969u, 0xA90Au, 0xB92Bu,
    0x5AF5u, 0x4AD4u, 0x7AB7u, 0x6A96u, 0x1A71u, 0x0A50u, 0x3A33u, 0x2A12u,
    0xDBFDu, 0xCBDCu, 0xFBBFu, 0xEB9Eu, 0x9B79u, 0x8B58u, 0xBB3Bu, 0xAB1Au,
    0x6CA6u, 0x7C87u, 0x4CE4u, 0x5CC5u, 0x2C22u, 0x3C03u, 0x0C60u, 0x1C41u,
    0xEDAEu, 0xFD8Fu, 0xCDECu, 0xDDCDu, 0xAD2Au, 0xBD0Bu, 0x8D68u, 0x9D49u,
    0x7E97u, 0x6EB6u, 0x5ED5u, 0x4EF4u, 0x3E13u, 0x2E32u, 0x1E51u, 0x0E70u,
    0xFF9Fu, 0xEFBEu, 0xDFDDu, 0xCFFCu, 0xBF1Bu, 0xAF3Au, 0x9F59u, 0x8F78u,
    0x9188u, 0x81A9u, 0xB1CAu, 0xA1EBu, 0xD10Cu, 0xC12Du, 0xF14Eu, 0xE16Fu,
    0x1080u, 0x00A1u, 0x30C2u, 0x20E3u, 0x5004u, 0x4025u, 0x7046u, 0x6067u,
    0x83B9u, 0x9398u, 0xA3FBu, 0xB3DAu, 0xC33Du, 0xD31Cu, 0xE37Fu, 0xF35Eu,
    0x02B1u, 0x1290u, 0x22F3u, 0x32D2u, 0x4235u, 0x5214u, 0x6277u, 0x7256u,
    0xB5EAu, 0xA5CBu, 0x95A8u, 0x8589u, 0xF56Eu, 0xE54Fu, 0xD52Cu, 0xC50Du,
    0x34E2u, 0x24C3u, 0x14A0u, 0x0481u, 0x7466u, 0x6447u, 0x5424u, 0x4405u,
    0xA7DBu, 0xB7FAu, 0x8799u, 0x97B8u, 0xE75Fu, 0xF77Eu, 0xC71Du, 0xD73Cu,
    0x26D3u, 0x36F2u, 0x0691u, 0x16B0u, 0x6657u, 0x7676u, 0x4615u, 0x5634u,
    0xD94Cu, 0xC96Du, 0xF90Eu, 0xE92Fu, 0x99C8u, 0x89E9u, 0xB98Au, 0xA9ABu,
    0x5844u, 0x4865u, 0x7806u, 0x6827u, 0x18C0u, 0x08E1u, 0x3882u, 0x28A3u,
    0xCB7Du, 0xDB5Cu, 0xEB3Fu, 0xFB1Eu, 0x8BF9u, 0x9BD8u, 0xABBBu, 0xBB9Au,
    0x4A75u, 0x5A54u, 0x6A37u, 0x7A16u, 0x0AF1u, 0x1AD0u, 0x2AB3u, 0x3A92u,
    0xFD2Eu, 0xED0Fu, 0xDD6Cu, 0xCD4Du, 0xBDAAu, 0xAD8Bu, 0x9DE8u, 0x8DC9u,
    0x7C26u, 0x6C07u, 0x5C64u, 0x4C45u, 0x3CA2u, 0x2C83u, 0x1CE0u, 0x0CC1u,
    0xEF1Fu, 0xFF3Eu, 0xCF5Du, 0xDF7Cu, 0xAF9Bu, 0xBFBAu, 0x8FD9u, 0x9FF8u,
    0x6E17u, 0x7E36u, 0x4E55u, 0x5E74u, 0x2E93u, 0x3EB2u, 0x0ED1u, 0x1EF0u,
};

uint16_t cp_crc16(uint16_t crc, const uint8_t *data, size_t len)
{
    size_t i;
    if (data == NULL) {
        return crc;
    }
    for (i = 0; i < len; i++) {
        crc = (uint16_t)((uint16_t)(crc << 8) ^ s_crc_table[(uint8_t)((crc >> 8) ^ data[i])]);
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

/*
 * Index of the first byte at or after 'from' where a candidate can start: buf[i] == AA and either
 * buf[i+1] == 55 or i is the last buffered byte. Dropping everything before it in ONE memmove is
 * exactly what the rule-by-rule hunt (drop non-AA bytes, drop an AA not followed by 55) would do
 * one byte at a time; dropped_bytes is counted identically.
 */
static uint16_t next_start(const cp_parser_t *p, uint16_t from)
{
    uint16_t i = from;
    while (i < p->fill) {
        if (p->buf[i] == CP_SYNC0 && (i + 1u >= p->fill || p->buf[i + 1u] == CP_SYNC1)) {
            return i;
        }
        i++;
    }
    return p->fill;
}

static bool parser_resolve(cp_parser_t *p, cp_frame_t *out)
{
    for (;;) {
        uint16_t total;
        uint16_t crc_calc;
        uint16_t crc_rx;
        uint16_t start;

        if (p->fill == 0) {
            return false;
        }
        start = next_start(p, 0);
        if (start != 0u) {
            parser_drop(p, start);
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
            /* drop the failed candidate's first sync byte and everything up to the next possible
             * start in one step (rescan semantics unchanged, see next_start) */
            parser_drop(p, next_start(p, 1));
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
