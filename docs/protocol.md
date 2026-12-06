# CyberPet link protocol v1

Status: frame layout and 250 ms heartbeat timeout are **[РЕШЕНО]** (spec 8.2, ADR-015).
Everything else in this file is **[ПРЕДЛОЖЕНИЕ]** until the owner approves it.
This file is the normative contract for `components/cp_proto` (C), `tools/cpctl` (Python)
and every firmware. `CP_PROTO_VERSION = 1`.

## 1. Frame

```
[0xAA] [0x55] [TYPE:u8] [SEQ:u8] [LEN:u8] [PAYLOAD: LEN bytes] [CRC_HI] [CRC_LO]
```

- LEN = 0..255. Total frame size = LEN + 7.
- CRC: CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF, refin=false, refout=false, xorout 0x0000),
  computed over TYPE, SEQ, LEN, PAYLOAD. Transmitted high byte first.
  Check value: CRC of ASCII `123456789` = 0x29B1.
- All multi-byte payload fields are little-endian. Signed fields are two's complement.
- SEQ: per-sender counter, increments by 1 per sent frame, wraps 255 -> 0.
- Parser resynchronisation: on CRC failure the parser must rescan starting from the byte after the
  failed frame's first sync byte (no bytes inside a corrupt frame may be silently skipped as a whole),
  so a valid frame that begins inside garbage is still found. Boot ROM text on the same wire is garbage.
- Inter-byte timeout: a sender transmits each frame contiguously. A receiver that holds a partial candidate
  while the line has been idle for more than 5 ms must discard that candidate byte by byte and rescan
  (`cp_parser_flush`). Without this a false `AA 55` header with a large LEN would swallow up to 262 following
  bytes; on the PC->S3 direction (about 110 bytes/s) that hides heartbeats for seconds and causes a false ESTOP.
- A frame whose LEN does not match the fixed payload size of its TYPE is answered with
  NACK(BAD_LENGTH) by the S3 and never executed. Unknown TYPE -> NACK(UNKNOWN_TYPE).

## 2. Messages

Direction: `U` = upper level (PC in phase 1, P4 #2 in phase 2), `S` = ESP32-S3.

| TYPE | Name | Dir | LEN | ACK? |
|---|---|---|---|---|
| 0x01 | HEARTBEAT | U->S | 4 | no |
| 0x02 | MOTION_CMD | U->S | 6 | yes |
| 0x03 | GESTURE | U->S | 5 | yes |
| 0x04 | STOP | any->S | 1 | yes |
| 0x06 | SERVICE | U->S | 5 | yes |
| 0x10 | TELEMETRY | S->U | 28 | no |
| 0x11 | SECTORS | S->U | 1 + 2*N | no |
| 0x12 | EVENT | S->U | 9 | no |
| 0x13 | INFO | S->U | 12 | no |
| 0x14 | LOG | S->U | 1..255 | no |
| 0x20 | MOOD | P4#2->P4#1 | reserved (stage 4) | |
| 0x21 | FACE | P4#1->P4#2 | reserved (stage 4) | |
| 0x7E | ACK | S->U | 2 | |
| 0x7F | NACK | S->U | 3 | |

### 0x01 HEARTBEAT
| off | type | field |
|---|---|---|
| 0 | u32 | sender_uptime_ms |

Nominal period 100 ms. S3 emergency-stops when no valid HEARTBEAT frame arrived for 250 ms.
Only HEARTBEAT frames feed the watchdog (a stuck sender repeating MOTION_CMD must not keep the motor alive).

### 0x02 MOTION_CMD
| off | type | field | range |
|---|---|---|---|
| 0 | i16 | throttle_permille | -1000..1000, + = forward |
| 2 | i16 | steer_permille | -1000..1000, + = right, 0 = centre |
| 4 | u16 | duration_ms | 1..2000 |

Out-of-range values -> NACK(BAD_VALUE), nothing is executed. The command expires after `duration_ms`
(throttle target returns to 0, steering holds last target). A new MOTION_CMD replaces the previous one.
`throttle_permille` is a fraction of the firmware throttle limit, never a raw pulse width.

### 0x03 GESTURE
| off | type | field |
|---|---|---|
| 0 | u8 | gesture_id (1 steer_look, 2 pet_wiggle, 3 suspension_nod, 4 sly_creep, 5 startled_back, 6 air_panic_wiggle, 7 grumpy_shimmy) |
| 1 | i16 | param |
| 3 | u16 | duration_ms |

Stage 1 firmware answers NACK(UNSUPPORTED). Implemented in stage 2.

### 0x04 STOP
| off | type | field |
|---|---|---|
| 0 | u8 | reason (0 user, 1 upper-level safety, 2 test) |

Immediate: throttle to neutral without ramp, pending motion cancelled, steering drive released to hold.

### 0x06 SERVICE
| off | type | field |
|---|---|---|
| 0 | u8 | op |
| 1 | i32 | arg |

| op | Name | arg |
|---|---|---|
| 1 | STEER_CALIBRATE | 0 |
| 2 | CLEAR_FAULT | 0 |
| 3 | SET_THROTTLE_LIMIT | permille of full ESC range, 0..1000 (firmware clamps to its compile-time ceiling) |
| 4 | REQUEST_INFO | 0 -> S3 sends INFO |
| 5 | SET_TELEMETRY_PERIOD | ms, 20..1000 |

### 0x10 TELEMETRY (default period 50 ms)
| off | type | field |
|---|---|---|
| 0 | u32 | uptime_ms |
| 4 | u16 | vbat_drive_mv (filtered) |
| 6 | u16 | vbat_logic_mv (filtered) |
| 8 | i16 | throttle_target_permille |
| 10 | i16 | throttle_applied_permille (after ramp, limit, inhibits) |
| 12 | u16 | esc_pulse_us |
| 14 | i16 | steer_target_permille |
| 16 | i16 | steer_pos_permille (INT16_MIN when not calibrated) |
| 18 | u16 | steer_adc_raw |
| 20 | i16 | steer_drive_permille (signed H-bridge duty) |
| 22 | i16 | speed_mm_s (0 until the encoder exists) |
| 24 | u8 | state |
| 25 | u8 | flags |
| 26 | u16 | fault_flags |

`state`: 0 BOOT, 1 ARMING (ESC neutral hold), 2 IDLE, 3 MOVING, 4 ESTOP (heartbeat lost), 5 FAULT.

`flags` bits: 0 heartbeat_ok, 1 steer_calibrated, 2 steer_calibrating, 3 drive_batt_warn,
4 drive_batt_cutoff (motion inhibited), 5 logic_batt_warn, 6 logic_batt_cutoff, 7 esc_armed.

`fault_flags` bits: 0 steer_stall, 1 steer_calib_failed, 2 steer_adc_out_of_range (pot wire broken),
3 control_loop_overrun, 4 link_rx_overflow. Faults latch until SERVICE CLEAR_FAULT.

### 0x11 SECTORS (stage 2)
`u8 N`, then N × `u16 min_distance_mm` (0xFFFF = no return), sector 0 centred on straight ahead, clockwise.

### 0x12 EVENT
| off | type | field |
|---|---|---|
| 0 | u32 | uptime_ms |
| 4 | u8 | event_id |
| 5 | i32 | arg |

| id | Event | arg |
|---|---|---|
| 1 | BOOT | reset reason (esp_reset_reason_t) |
| 2 | ESC_ARMED | 0 |
| 3 | HEARTBEAT_LOST | ms since last heartbeat |
| 4 | HEARTBEAT_RESTORED | 0 |
| 5 | STEER_STALL | adc raw |
| 6 | STEER_CALIB_DONE | (adc_min << 16) \| adc_max |
| 7 | STEER_CALIB_FAILED | failure code |
| 8 | DRIVE_BATT_WARN | mV |
| 9 | DRIVE_BATT_CUTOFF | mV |
| 10 | LOGIC_BATT_WARN | mV |
| 11 | LOGIC_BATT_CUTOFF | mV |
| 12 | FAULT_CLEARED | previous fault_flags |
| 13 | MOTION_EXPIRED | 0 |
| 14..19 | reserved stage 2: CLIFF, OBSTACLE, IMPACT, LIFTED, PUT_DOWN, TILT | |

### 0x13 INFO
| off | type | field |
|---|---|---|
| 0 | u8 | proto_version |
| 1 | u8 | fw_major |
| 2 | u8 | fw_minor |
| 3 | u8 | fw_patch |
| 4 | u32 | git_sha_short: numeric value whose `%08x` rendering equals the first 8 hex digits of the commit hash (sent little-endian like every other field; 0 if unknown) |
| 8 | u16 | throttle_limit_permille (current) |
| 10 | u8 | reset_reason |
| 11 | u8 | board_role (1 = S3 spine) |

### 0x14 LOG
Payload: UTF-8 text without terminator, at most 255 bytes, one log line per frame (long lines are split).

### 0x7E ACK
`u8 acked_type, u8 acked_seq`

### 0x7F NACK
`u8 nacked_type, u8 nacked_seq, u8 reason`

reason: 1 BAD_LENGTH, 2 BAD_VALUE, 3 UNKNOWN_TYPE, 4 UNSUPPORTED, 5 NOT_READY (ESC not armed / steering
not calibrated for a steering request), 6 INHIBITED (ESTOP, FAULT or battery cutoff), 7 BUSY (calibration running).

## 3. Behaviour rules

- SEQ is one counter per sender per link, shared by all frame types; it restarts at 0 after a reboot.
- The S3 sends INFO (SEQ 0) and then EVENT BOOT unprompted once after start-up, on every link. A receiver
  resets its SEQ expectation on either of them.
- ESTOP is left automatically when heartbeats resume (state returns to IDLE, EVENT HEARTBEAT_RESTORED);
  the interrupted motion is never resumed.
- STOP is always executed and ACKed, in every state including ESTOP and FAULT.
- MOTION_CMD with `steer_permille != 0` while steering is not calibrated -> NACK(NOT_READY), nothing executed.
  `steer_permille == 0` is not a steering request and is accepted.
- ESC neutral is 1500 us in telemetry whenever the motor is commanded to stop.
- Steering calibration is ACKed when it starts; completion is reported by EVENT STEER_CALIB_DONE /
  STEER_CALIB_FAILED and the telemetry flags.

## 4. Host cross-check tool contract

`cp_frame_dump` (built from `components/cp_proto/tools/cp_frame_dump.c` by the host CMake build) reads
lines of hex bytes (any amount of whitespace, case-insensitive) from stdin; each line is fed through a fresh
parser. For every valid frame it prints one line `OK <TYPE> <SEQ> <LEN> <PAYLOADHEX>` (two-digit lowercase hex
for TYPE/SEQ, decimal LEN, lowercase payload hex, `-` when empty). If an input line yields no valid frame
it prints exactly `ERR`. Empty input lines are ignored. Exit code 0.
