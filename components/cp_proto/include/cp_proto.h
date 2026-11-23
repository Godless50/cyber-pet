/*
 * CyberPet link protocol v1 - portable C99 codec. Normative description: docs/protocol.md.
 * No dynamic memory, no platform headers, safe to call from any single task per parser instance.
 */
#ifndef CP_PROTO_H
#define CP_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CP_PROTO_VERSION 1u
#define CP_SYNC0 0xAAu
#define CP_SYNC1 0x55u
#define CP_MAX_PAYLOAD 255u
#define CP_FRAME_OVERHEAD 7u
#define CP_MAX_FRAME (CP_MAX_PAYLOAD + CP_FRAME_OVERHEAD)

#define CP_HEARTBEAT_PERIOD_MS 100u
#define CP_HEARTBEAT_TIMEOUT_MS 250u
#define CP_MOTION_MAX_DURATION_MS 2000u

typedef enum {
    CP_MSG_HEARTBEAT = 0x01,
    CP_MSG_MOTION_CMD = 0x02,
    CP_MSG_GESTURE = 0x03,
    CP_MSG_STOP = 0x04,
    CP_MSG_SERVICE = 0x06,
    CP_MSG_TELEMETRY = 0x10,
    CP_MSG_SECTORS = 0x11,
    CP_MSG_EVENT = 0x12,
    CP_MSG_INFO = 0x13,
    CP_MSG_LOG = 0x14,
    CP_MSG_MOOD = 0x20,
    CP_MSG_FACE = 0x21,
    CP_MSG_ACK = 0x7E,
    CP_MSG_NACK = 0x7F
} cp_msg_type_t;

/* Fixed payload sizes (bytes on the wire). */
#define CP_LEN_HEARTBEAT 4u
#define CP_LEN_MOTION_CMD 6u
#define CP_LEN_GESTURE 5u
#define CP_LEN_STOP 1u
#define CP_LEN_SERVICE 5u
#define CP_LEN_TELEMETRY 28u
#define CP_LEN_EVENT 9u
#define CP_LEN_INFO 12u
#define CP_LEN_ACK 2u
#define CP_LEN_NACK 3u

typedef enum {
    CP_STATE_BOOT = 0,
    CP_STATE_ARMING = 1,
    CP_STATE_IDLE = 2,
    CP_STATE_MOVING = 3,
    CP_STATE_ESTOP = 4,
    CP_STATE_FAULT = 5
} cp_state_t;

#define CP_FLAG_HEARTBEAT_OK (1u << 0)
#define CP_FLAG_STEER_CALIBRATED (1u << 1)
#define CP_FLAG_STEER_CALIBRATING (1u << 2)
#define CP_FLAG_DRIVE_BATT_WARN (1u << 3)
#define CP_FLAG_DRIVE_BATT_CUTOFF (1u << 4)
#define CP_FLAG_LOGIC_BATT_WARN (1u << 5)
#define CP_FLAG_LOGIC_BATT_CUTOFF (1u << 6)
#define CP_FLAG_ESC_ARMED (1u << 7)

#define CP_FAULT_STEER_STALL (1u << 0)
#define CP_FAULT_STEER_CALIB_FAILED (1u << 1)
#define CP_FAULT_STEER_ADC_RANGE (1u << 2)
#define CP_FAULT_LOOP_OVERRUN (1u << 3)
#define CP_FAULT_LINK_RX_OVERFLOW (1u << 4)

typedef enum {
    CP_SVC_STEER_CALIBRATE = 1,
    CP_SVC_CLEAR_FAULT = 2,
    CP_SVC_SET_THROTTLE_LIMIT = 3,
    CP_SVC_REQUEST_INFO = 4,
    CP_SVC_SET_TELEMETRY_PERIOD = 5
} cp_service_op_t;

typedef enum {
    CP_STOP_USER = 0,
    CP_STOP_UPPER_SAFETY = 1,
    CP_STOP_TEST = 2
} cp_stop_reason_t;

typedef enum {
    CP_EVT_BOOT = 1,
    CP_EVT_ESC_ARMED = 2,
    CP_EVT_HEARTBEAT_LOST = 3,
    CP_EVT_HEARTBEAT_RESTORED = 4,
    CP_EVT_STEER_STALL = 5,
    CP_EVT_STEER_CALIB_DONE = 6,
    CP_EVT_STEER_CALIB_FAILED = 7,
    CP_EVT_DRIVE_BATT_WARN = 8,
    CP_EVT_DRIVE_BATT_CUTOFF = 9,
    CP_EVT_LOGIC_BATT_WARN = 10,
    CP_EVT_LOGIC_BATT_CUTOFF = 11,
    CP_EVT_FAULT_CLEARED = 12,
    CP_EVT_MOTION_EXPIRED = 13
} cp_event_id_t;

typedef enum {
    CP_NACK_BAD_LENGTH = 1,
    CP_NACK_BAD_VALUE = 2,
    CP_NACK_UNKNOWN_TYPE = 3,
    CP_NACK_UNSUPPORTED = 4,
    CP_NACK_NOT_READY = 5,
    CP_NACK_INHIBITED = 6,
    CP_NACK_BUSY = 7
} cp_nack_reason_t;

typedef enum {
    CP_GESTURE_STEER_LOOK = 1,
    CP_GESTURE_PET_WIGGLE = 2,
    CP_GESTURE_SUSPENSION_NOD = 3,
    CP_GESTURE_SLY_CREEP = 4,
    CP_GESTURE_STARTLED_BACK = 5,
    CP_GESTURE_AIR_PANIC_WIGGLE = 6,
    CP_GESTURE_GRUMPY_SHIMMY = 7
} cp_gesture_id_t;

#define CP_STEER_POS_UNKNOWN INT16_MIN

/* ---- Decoded message structs (host representation, NOT wire layout) ---- */

typedef struct { uint32_t sender_uptime_ms; } cp_heartbeat_t;

typedef struct {
    int16_t throttle_permille;
    int16_t steer_permille;
    uint16_t duration_ms;
} cp_motion_cmd_t;

typedef struct {
    uint8_t gesture_id;
    int16_t param;
    uint16_t duration_ms;
} cp_gesture_t;

typedef struct { uint8_t reason; } cp_stop_t;

typedef struct {
    uint8_t op;
    int32_t arg;
} cp_service_t;

typedef struct {
    uint32_t uptime_ms;
    uint16_t vbat_drive_mv;
    uint16_t vbat_logic_mv;
    int16_t throttle_target_permille;
    int16_t throttle_applied_permille;
    uint16_t esc_pulse_us;
    int16_t steer_target_permille;
    int16_t steer_pos_permille;
    uint16_t steer_adc_raw;
    int16_t steer_drive_permille;
    int16_t speed_mm_s;
    uint8_t state;
    uint8_t flags;
    uint16_t fault_flags;
} cp_telemetry_t;

typedef struct {
    uint32_t uptime_ms;
    uint8_t event_id;
    int32_t arg;
} cp_event_t;

typedef struct {
    uint8_t proto_version;
    uint8_t fw_major;
    uint8_t fw_minor;
    uint8_t fw_patch;
    uint32_t git_sha_short;
    uint16_t throttle_limit_permille;
    uint8_t reset_reason;
    uint8_t board_role;
} cp_info_t;

typedef struct {
    uint8_t type;
    uint8_t seq;
} cp_ack_t;

typedef struct {
    uint8_t type;
    uint8_t seq;
    uint8_t reason;
} cp_nack_t;

/* ---- CRC ---- */

/* CRC-16/CCITT-FALSE. Pass 0xFFFF as crc for the first chunk. */
uint16_t cp_crc16(uint16_t crc, const uint8_t *data, size_t len);

/* ---- Frame encode ---- */

/*
 * Builds a complete frame into out. Returns the frame size (len + CP_FRAME_OVERHEAD),
 * or 0 when out_cap is too small, len > CP_MAX_PAYLOAD, or payload is NULL with len > 0.
 */
size_t cp_frame_encode(uint8_t type, uint8_t seq, const uint8_t *payload, size_t len,
                       uint8_t *out, size_t out_cap);

/* ---- Streaming parser ---- */

typedef struct {
    uint8_t type;
    uint8_t seq;
    uint8_t len;
    uint8_t payload[CP_MAX_PAYLOAD];
} cp_frame_t;

typedef struct {
    uint8_t buf[CP_MAX_FRAME]; /* bytes of the candidate frame, starting at its first sync byte */
    uint16_t fill;
    uint32_t frames_ok;
    uint32_t crc_errors;
    uint32_t dropped_bytes; /* bytes discarded while hunting for sync or after a CRC failure */
} cp_parser_t;

void cp_parser_init(cp_parser_t *p);

/*
 * Feeds bytes [data, data+len). Consumes input until one valid frame is completed or input is exhausted.
 * *consumed receives the number of input bytes taken; the caller re-calls with the remainder.
 * Returns true when *out holds a new valid frame. On CRC failure the parser rescans its buffered bytes
 * from the byte after the failed frame's first sync byte (see docs/protocol.md, section 1).
 */
bool cp_parser_feed(cp_parser_t *p, const uint8_t *data, size_t len, size_t *consumed, cp_frame_t *out);

/*
 * Inter-byte timeout handling. Senders transmit a frame contiguously, so when the line has been idle for
 * longer than CP_PARSER_IDLE_TIMEOUT_MS while the parser still holds a partial candidate, that candidate
 * is garbage (e.g. a false AA 55 header with a large LEN that would otherwise swallow up to 262 following
 * bytes and hide valid heartbeats). Call this repeatedly until it returns false: each true return delivers
 * a valid frame recovered from the buffered bytes; when it returns false the parser buffer is empty.
 */
#define CP_PARSER_IDLE_TIMEOUT_MS 5u
bool cp_parser_flush(cp_parser_t *p, cp_frame_t *out);

/* ---- Payload codecs ----
 * encode: writes exactly CP_LEN_<NAME> bytes to out (caller guarantees capacity), returns that size.
 * decode: returns false when len != CP_LEN_<NAME> or a pointer is NULL; performs no range validation.
 */
size_t cp_heartbeat_encode(const cp_heartbeat_t *m, uint8_t *out);
bool cp_heartbeat_decode(const uint8_t *payload, size_t len, cp_heartbeat_t *m);

size_t cp_motion_cmd_encode(const cp_motion_cmd_t *m, uint8_t *out);
bool cp_motion_cmd_decode(const uint8_t *payload, size_t len, cp_motion_cmd_t *m);
/* Range check per docs/protocol.md: throttle/steer within +-1000, duration 1..CP_MOTION_MAX_DURATION_MS. */
bool cp_motion_cmd_valid(const cp_motion_cmd_t *m);

size_t cp_gesture_encode(const cp_gesture_t *m, uint8_t *out);
bool cp_gesture_decode(const uint8_t *payload, size_t len, cp_gesture_t *m);

size_t cp_stop_encode(const cp_stop_t *m, uint8_t *out);
bool cp_stop_decode(const uint8_t *payload, size_t len, cp_stop_t *m);

size_t cp_service_encode(const cp_service_t *m, uint8_t *out);
bool cp_service_decode(const uint8_t *payload, size_t len, cp_service_t *m);

size_t cp_telemetry_encode(const cp_telemetry_t *m, uint8_t *out);
bool cp_telemetry_decode(const uint8_t *payload, size_t len, cp_telemetry_t *m);

size_t cp_event_encode(const cp_event_t *m, uint8_t *out);
bool cp_event_decode(const uint8_t *payload, size_t len, cp_event_t *m);

size_t cp_info_encode(const cp_info_t *m, uint8_t *out);
bool cp_info_decode(const uint8_t *payload, size_t len, cp_info_t *m);

size_t cp_ack_encode(const cp_ack_t *m, uint8_t *out);
bool cp_ack_decode(const uint8_t *payload, size_t len, cp_ack_t *m);

size_t cp_nack_encode(const cp_nack_t *m, uint8_t *out);
bool cp_nack_decode(const uint8_t *payload, size_t len, cp_nack_t *m);

#ifdef __cplusplus
}
#endif

#endif /* CP_PROTO_H */
