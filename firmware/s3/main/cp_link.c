/* Link layer implementation; design and concurrency rules in cp_link.h. */
#include "cp_link.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#define RX_TASK_STACK 4096
#define TX_TASK_STACK 4096
#define RX_TASK_PRIO 12
#define TX_TASK_PRIO 10
#define LINK_TASK_CORE 0
#define RX_READ_TIMEOUT_MS 1   /* short, so the 5 ms idle flush is measured with ~1 ms granularity */
#define RX_MAX_BUSY_US 10000   /* under a flood, block for a tick at least this often (IDLE / TWDT) */
#define UART_RX_BUF 4096
#define UART_TX_BUF 4096
#define UART_EVT_QUEUE 32
#define USB_TX_TIMEOUT_MS 5
#define TX_QUEUE_LEN 48
#define LOG_RING_BYTES 4096
#define LOG_LINE_MAX 256

static const char *TAG = "link";

typedef struct cp_link cp_link_t;

typedef struct {
    esp_err_t (*start)(cp_link_t *l);
    /* Reads up to cap bytes, waiting at most timeout_ms. Returns bytes read (0 on timeout) or -1. */
    int (*read)(cp_link_t *l, uint8_t *buf, size_t cap, uint32_t timeout_ms);
    /* Writes len bytes (TX task only). Returns bytes written or -1. */
    int (*write)(cp_link_t *l, const uint8_t *buf, size_t len);
} cp_link_ops_t;

struct cp_link {
    const char *name;
    uint8_t id;
    const cp_link_ops_t *ops;
    /* UART specifics */
    uart_port_t port;
    int tx_pin, rx_pin, baud;
    QueueHandle_t uart_events;
    /* RX side (RX task only) */
    cp_parser_t parser;
    /* TX side (TX task only) */
    uint8_t tx_seq;
    /* shared */
    atomic_bool overflow;
    atomic_uint st_rx_bytes, st_rx_frames, st_rx_crc, st_rx_dropped, st_rx_ovf, st_flush, st_tx, st_tx_err;
    bool up;
};

static cp_link_t s_links[CP_LINK_MAX];
static QueueHandle_t s_rx_queue;
static QueueHandle_t s_tx_queue;
static RingbufHandle_t s_log_ring;
static atomic_uint s_tx_drops;
static atomic_uint s_log_drops;

/* ---------------- UART transport ---------------- */

#if CONFIG_CP_PC_LINK_UART0 || CONFIG_CP_P4_LINK_ENABLE
#define CP_HAVE_UART_LINK 1

static esp_err_t uart_start(cp_link_t *l)
{
    uart_config_t cfg = {
        .baud_rate = l->baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    int intr_flags = 0;
#if CONFIG_UART_ISR_IN_IRAM
    intr_flags = ESP_INTR_FLAG_IRAM;
#endif
    esp_err_t err = uart_driver_install(l->port, UART_RX_BUF, UART_TX_BUF, UART_EVT_QUEUE, &l->uart_events, intr_flags);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s: uart_driver_install: %s", l->name, esp_err_to_name(err));
        return err;
    }
    err = uart_param_config(l->port, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s: uart_param_config: %s", l->name, esp_err_to_name(err));
        return err;
    }
    err = uart_set_pin(l->port, l->tx_pin, l->rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s: uart_set_pin: %s", l->name, esp_err_to_name(err));
    }
    return err;
}

static int uart_read(cp_link_t *l, uint8_t *buf, size_t cap, uint32_t timeout_ms)
{
    uart_event_t ev;
    int total = 0;
    if (xQueueReceive(l->uart_events, &ev, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        switch (ev.type) {
        case UART_FIFO_OVF:
        case UART_BUFFER_FULL:
            atomic_store(&l->overflow, true);
            atomic_fetch_add(&l->st_rx_ovf, 1u);
            if (uart_flush_input(l->port) != ESP_OK) {
                return -1;
            }
            xQueueReset(l->uart_events);
            return 0;
        case UART_DATA:
        default:
            break; /* data is read below; other events (break, frame/parity errors) only mean garbage */
        }
    }
    size_t avail = 0;
    if (uart_get_buffered_data_len(l->port, &avail) != ESP_OK) {
        return -1;
    }
    if (avail > 0) {
        total = uart_read_bytes(l->port, buf, (uint32_t)(avail < cap ? avail : cap), 0);
    }
    return total;
}

static int uart_write(cp_link_t *l, const uint8_t *buf, size_t len)
{
    return uart_write_bytes(l->port, buf, len);
}

static const cp_link_ops_t s_uart_ops = {uart_start, uart_read, uart_write};
#endif /* UART links */

/* ---------------- USB Serial/JTAG transport ---------------- */

#if CONFIG_CP_PC_LINK_USB_SERIAL_JTAG
static esp_err_t usj_start(cp_link_t *l)
{
    usb_serial_jtag_driver_config_t cfg = {.tx_buffer_size = 2048, .rx_buffer_size = 2048};
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s: usb_serial_jtag_driver_install: %s", l->name, esp_err_to_name(err));
    }
    return err;
}

static int usj_read(cp_link_t *l, uint8_t *buf, size_t cap, uint32_t timeout_ms)
{
    (void)l;
    return usb_serial_jtag_read_bytes(buf, (uint32_t)cap, pdMS_TO_TICKS(timeout_ms));
}

static int usj_write(cp_link_t *l, const uint8_t *buf, size_t len)
{
    (void)l;
    /* Without a host the TX FIFO never drains: bounded wait, then the frame is dropped. */
    return usb_serial_jtag_write_bytes(buf, len, pdMS_TO_TICKS(USB_TX_TIMEOUT_MS));
}

static const cp_link_ops_t s_usj_ops = {usj_start, usj_read, usj_write};
#endif

/* ---------------- RX task ---------------- */

static void dispatch(cp_link_t *l, const cp_frame_t *f, int64_t rx_us)
{
    static cp_rx_item_t item[CP_LINK_MAX]; /* one per RX task: large struct kept off the stack */
    item[l->id].link = l->id;
    item[l->id].rx_ms = (uint32_t)((uint64_t)rx_us / 1000u);
    item[l->id].frame = *f;
    atomic_fetch_add(&l->st_rx_frames, 1u);
    if (xQueueSend(s_rx_queue, &item[l->id], 0) != pdTRUE) {
        atomic_fetch_add(&l->st_rx_dropped, 1u);
        atomic_store(&l->overflow, true);
    }
}

static void rx_task(void *arg)
{
    cp_link_t *l = (cp_link_t *)arg;
    uint8_t buf[256];
    static cp_frame_t frame[CP_LINK_MAX];
    cp_frame_t *f = &frame[l->id];
    int64_t last_byte_us = esp_timer_get_time();
    int64_t last_block_us = last_byte_us;
    uint32_t crc_seen = 0;

    cp_parser_init(&l->parser);
    for (;;) {
        int n = l->ops->read(l, buf, sizeof(buf), RX_READ_TIMEOUT_MS);
        int64_t t = esp_timer_get_time();
        if (n < 0) {
            ESP_LOGW(TAG, "%s: read error", l->name);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (n == 0) {
            last_block_us = t; /* the read waited its full timeout: lower priorities could run */
        } else if (t - last_block_us > RX_MAX_BUSY_US) {
            vTaskDelay(1); /* flood: give IDLE (and its task watchdog) a tick; the UART ring buffers */
            last_block_us = esp_timer_get_time();
        }
        if (n > 0) {
            last_byte_us = t;
            atomic_fetch_add(&l->st_rx_bytes, (unsigned)n);
            size_t off = 0;
            while (off < (size_t)n) {
                size_t used = 0;
                bool got = cp_parser_feed(&l->parser, buf + off, (size_t)n - off, &used, f);
                if (got) {
                    dispatch(l, f, t);
                }
                if (used == 0) {
                    break; /* parser made no progress: cannot happen per its contract, never spin */
                }
                off += used;
            }
        } else if (l->parser.fill > 0 && (t - last_byte_us) > (int64_t)CP_PARSER_IDLE_TIMEOUT_MS * 1000) {
            /* docs/protocol.md section 1: inter-byte timeout, discard the stale candidate and rescan. */
            atomic_fetch_add(&l->st_flush, 1u);
            while (cp_parser_flush(&l->parser, f)) {
                dispatch(l, f, last_byte_us); /* its bytes arrived before the idle gap */
            }
        }
        if (l->parser.crc_errors != crc_seen) {
            atomic_fetch_add(&l->st_rx_crc, l->parser.crc_errors - crc_seen);
            crc_seen = l->parser.crc_errors;
        }
    }
}

/* ---------------- TX task ---------------- */

static void write_frame(cp_link_t *l, uint8_t type, const uint8_t *payload, size_t len)
{
    uint8_t out[CP_MAX_FRAME];
    size_t n = cp_frame_encode(type, l->tx_seq, payload, len, out, sizeof(out));
    if (n == 0) {
        atomic_fetch_add(&l->st_tx_err, 1u);
        return;
    }
    l->tx_seq++; /* one counter per link, shared by all frame types */
    int w = l->ops->write(l, out, n);
    if (w != (int)n) {
        atomic_fetch_add(&l->st_tx_err, 1u);
    } else {
        atomic_fetch_add(&l->st_tx, 1u);
    }
}

static void send_to_mask(uint8_t mask, uint8_t type, const uint8_t *payload, size_t len)
{
    for (uint8_t i = 0; i < CP_LINK_MAX; i++) {
        if (s_links[i].up && (mask & (1u << i))) {
            write_frame(&s_links[i], type, payload, len);
        }
    }
}

static void send_log_text(const char *txt, size_t len)
{
    while (len > 0) {
        size_t chunk = len > CP_MAX_PAYLOAD ? CP_MAX_PAYLOAD : len;
        send_to_mask(CP_LINK_MASK_ALL, CP_MSG_LOG, (const uint8_t *)txt, chunk);
        txt += chunk;
        len -= chunk;
    }
}

static void tx_task(void *arg)
{
    (void)arg;
    cp_tx_item_t it;
    unsigned reported_log_drops = 0;
    for (;;) {
        if (xQueueReceive(s_tx_queue, &it, pdMS_TO_TICKS(10)) == pdTRUE) {
            do {
                send_to_mask(it.mask, it.type, it.payload, it.len);
            } while (xQueueReceive(s_tx_queue, &it, 0) == pdTRUE);
        }
        size_t sz = 0;
        char *line;
        int budget = 8; /* keep latency of control frames low when logs flood */
        while (budget-- > 0 && (line = (char *)xRingbufferReceive(s_log_ring, &sz, 0)) != NULL) {
            send_log_text(line, sz);
            vRingbufferReturnItem(s_log_ring, line);
        }
        unsigned drops = atomic_load(&s_log_drops);
        if (drops != reported_log_drops) {
            char msg[64];
            int m = snprintf(msg, sizeof(msg), "W log: %u lines dropped (total)", drops);
            if (m > 0) {
                send_log_text(msg, (size_t)(m < (int)sizeof(msg) ? m : (int)sizeof(msg) - 1));
            }
            reported_log_drops = drops;
        }
    }
}

/* ---------------- ESP_LOG redirection ---------------- */

/* Runs in the context of whichever task logs. Never blocks, never logs, never touches a link. */
static int log_vprintf(const char *fmt, va_list ap)
{
    char line[LOG_LINE_MAX];
    if (xPortInIsrContext() || s_log_ring == NULL) {
        atomic_fetch_add(&s_log_drops, 1u);
        return 0;
    }
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    if (n <= 0) {
        return n;
    }
    size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        len--;
    }
    if (len == 0) {
        return n;
    }
    if (xRingbufferSend(s_log_ring, line, len, 0) != pdTRUE) {
        atomic_fetch_add(&s_log_drops, 1u);
    }
    return n;
}

/* ---------------- public ---------------- */

esp_err_t cp_link_start(QueueHandle_t rx_queue)
{
    s_rx_queue = rx_queue;
    s_tx_queue = xQueueCreate(TX_QUEUE_LEN, sizeof(cp_tx_item_t));
    s_log_ring = xRingbufferCreate(LOG_RING_BYTES, RINGBUF_TYPE_NOSPLIT);
    if (s_tx_queue == NULL || s_log_ring == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_log_set_vprintf(log_vprintf);

    cp_link_t *pc = &s_links[CP_LINK_PC];
    pc->name = "pc";
    pc->id = CP_LINK_PC;
#if CONFIG_CP_PC_LINK_USB_SERIAL_JTAG
    pc->ops = &s_usj_ops;
#else
    pc->ops = &s_uart_ops;
    pc->port = UART_NUM_0;
    pc->tx_pin = CONFIG_CP_PIN_PC_TX;
    pc->rx_pin = CONFIG_CP_PIN_PC_RX;
    pc->baud = CONFIG_CP_PC_LINK_BAUD;
#endif
#if CONFIG_CP_P4_LINK_ENABLE
    cp_link_t *p4 = &s_links[CP_LINK_P4];
    p4->name = "p4";
    p4->id = CP_LINK_P4;
    p4->ops = &s_uart_ops;
    p4->port = UART_NUM_1;
    p4->tx_pin = CONFIG_CP_PIN_P4_TX;
    p4->rx_pin = CONFIG_CP_PIN_P4_RX;
    p4->baud = CONFIG_CP_P4_LINK_BAUD;
#endif

    esp_err_t first_err = ESP_OK;
    for (uint8_t i = 0; i < CP_LINK_MAX; i++) {
        cp_link_t *l = &s_links[i];
        if (l->ops == NULL) {
            continue;
        }
        esp_err_t err = l->ops->start(l);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "link %s not started: %s", l->name, esp_err_to_name(err));
            if (first_err == ESP_OK) {
                first_err = err;
            }
            continue;
        }
        char tname[12];
        snprintf(tname, sizeof(tname), "rx_%s", l->name);
        if (xTaskCreatePinnedToCore(rx_task, tname, RX_TASK_STACK, l, RX_TASK_PRIO, NULL, LINK_TASK_CORE) != pdPASS) {
            ESP_LOGE(TAG, "link %s: RX task not created", l->name);
            if (first_err == ESP_OK) {
                first_err = ESP_ERR_NO_MEM;
            }
            continue;
        }
        l->up = true;
        ESP_LOGI(TAG, "link %s up", l->name);
    }
    if (xTaskCreatePinnedToCore(tx_task, "link_tx", TX_TASK_STACK, NULL, TX_TASK_PRIO, NULL, LINK_TASK_CORE) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return first_err;
}

uint8_t cp_link_mask_up(void)
{
    uint8_t m = 0;
    for (uint8_t i = 0; i < CP_LINK_MAX; i++) {
        if (s_links[i].up) {
            m |= (uint8_t)(1u << i);
        }
    }
    return m;
}

bool cp_link_send(uint8_t mask, uint8_t type, const uint8_t *payload, uint8_t len)
{
    cp_tx_item_t it;
    if (s_tx_queue == NULL || len > CP_TX_ITEM_PAYLOAD) {
        return false;
    }
    it.mask = mask;
    it.type = type;
    it.len = len;
    if (len > 0) {
        memcpy(it.payload, payload, len);
    }
    if (xQueueSend(s_tx_queue, &it, 0) != pdTRUE) {
        atomic_fetch_add(&s_tx_drops, 1u);
        return false;
    }
    return true;
}

bool cp_link_take_overflow(uint8_t link)
{
    if (link >= CP_LINK_MAX) {
        return false;
    }
    return atomic_exchange(&s_links[link].overflow, false);
}

void cp_link_get_stats(uint8_t link, cp_link_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    if (link >= CP_LINK_MAX) {
        return;
    }
    cp_link_t *l = &s_links[link];
    out->rx_bytes = atomic_load(&l->st_rx_bytes);
    out->rx_frames = atomic_load(&l->st_rx_frames);
    out->rx_crc_errors = atomic_load(&l->st_rx_crc);
    out->rx_dropped_frames = atomic_load(&l->st_rx_dropped);
    out->rx_overflows = atomic_load(&l->st_rx_ovf);
    out->idle_flushes = atomic_load(&l->st_flush);
    out->tx_frames = atomic_load(&l->st_tx);
    out->tx_errors = atomic_load(&l->st_tx_err);
}

uint32_t cp_link_tx_queue_drops(void)
{
    return atomic_load(&s_tx_drops);
}

uint32_t cp_link_log_drops(void)
{
    return atomic_load(&s_log_drops);
}
