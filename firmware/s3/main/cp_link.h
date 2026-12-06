/*
 * Link layer (ADR-021: the command source is swappable without rework).
 *
 * A cp_link_t is one byte transport (UART or USB Serial/JTAG) with its own frame parser, RX task and
 * TX SEQ counter. Built by default: link 0 = PC (UART0 at GPIO43/44 or USB Serial/JTAG, Kconfig),
 * link 1 = P4 (UART1 at GPIO17/18). All links are equal: frames from any link go to the control task,
 * replies go back to the link the request came from.
 *
 * Concurrency (no shared mutable state without a queue or an atomic):
 *   RX task per link  --(cp_rx_item_t, FreeRTOS queue, non-blocking send)-->  control task
 *   control task      --(cp_tx_item_t, FreeRTOS queue, non-blocking send)-->  TX task --> link writes
 *   any task ESP_LOG  --(vprintf hook -> ring buffer, non-blocking)-------->  TX task --> LOG frames
 * Only the TX task writes to the transports, so SEQ counters and writes need no locks. The control
 * task never blocks on a link: a full queue drops the item and counts it.
 */
#ifndef CP_LINK_H
#define CP_LINK_H

#include <stdbool.h>
#include <stdint.h>

#include "cp_proto.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CP_LINK_MAX 2u
#define CP_LINK_PC 0u
#define CP_LINK_P4 1u
#define CP_LINK_MASK_ALL 0xFFu

typedef struct {
    uint8_t link;
    uint32_t rx_ms;   /* esp_timer time (ms) when the frame's bytes were read: heartbeat watchdog time */
    cp_frame_t frame;
} cp_rx_item_t;

/* Max payload queued by the control task (TELEMETRY is the largest at 28 bytes). */
#define CP_TX_ITEM_PAYLOAD 32u

typedef struct {
    uint8_t mask;   /* bit n = link n */
    uint8_t type;
    uint8_t len;
    uint8_t payload[CP_TX_ITEM_PAYLOAD];
} cp_tx_item_t;

typedef struct {
    uint32_t rx_bytes;
    uint32_t rx_frames;
    uint32_t rx_crc_errors;
    uint32_t rx_dropped_frames;  /* RX queue to the control task was full */
    uint32_t rx_overflows;       /* UART FIFO / ring buffer overflow events */
    uint32_t idle_flushes;
    uint32_t tx_frames;
    uint32_t tx_errors;
} cp_link_stats_t;

/* Creates the links, the RX/TX tasks and the log redirection. rx_queue receives cp_rx_item_t. */
esp_err_t cp_link_start(QueueHandle_t rx_queue);
/* Bit mask of the links that are up. */
uint8_t cp_link_mask_up(void);
/* Queues a frame for the links in mask (non-blocking; false = dropped). */
bool cp_link_send(uint8_t mask, uint8_t type, const uint8_t *payload, uint8_t len);
/* Returns and clears the "RX overflow happened" flag of a link. */
bool cp_link_take_overflow(uint8_t link);
void cp_link_get_stats(uint8_t link, cp_link_stats_t *out);
uint32_t cp_link_tx_queue_drops(void);
uint32_t cp_link_log_drops(void);

#ifdef __cplusplus
}
#endif

#endif /* CP_LINK_H */
