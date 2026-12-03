#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "rgb_lcd_port.h"
#include "gui_paint.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

// ---- M2 prototype: frames arrive over Wi-Fi from tools/send_frames.py ----
// The handheld runs its own network; the sender joins it and streams UDP.
#define AP_SSID  "tabella-dev"
#define AP_PASS  "tabella-dev-only"   // temporary dev network; pairing replaces this in M3
#define UDP_PORT 5000

#define VIDEO_W 800
#define VIDEO_H 600
#define VIDEO_X 0     // video on the left, one 224 px control strip on the right

// ---- Wire format (prototype, to be written into protocol/) ----
// A frame is 1-2 JPEG slices; a slice is sent as chunks of CHUNK_DATA bytes.
// Flow control: the handheld sends READY each time it starts decoding a frame,
// and the host answers with its newest frame. Unwanted frames never get sent.
#define TYPE_SLICE 1
#define TYPE_READY 2
typedef struct __attribute__((packed)) {
    char     magic[2];               // "TB"
    uint8_t  version;                // 1
    uint8_t  type;                   // TYPE_SLICE
    uint16_t frame_id;
    uint8_t  slice_idx, slice_cnt;
    uint16_t row;                    // first row of this slice in the video region
    uint16_t chunk_idx, chunk_cnt;
    uint32_t slice_len;              // total JPEG bytes in the slice
} pkt_hdr_t;                         // 18 bytes, little-endian
#define CHUNK_DATA 1382              // payload per packet (18 + 1382 = 1400 B)

typedef struct __attribute__((packed)) {
    char     magic[2];               // "TB"
    uint8_t  version;                // 1
    uint8_t  type;                   // TYPE_READY
    uint16_t frame_id;               // frame the handheld just started decoding
} ready_t;                           // 6 bytes, handheld -> host

#define MAX_SLICES 2
#define MAX_CHUNKS 64                // fits the 64-bit "chunks received" mask
#define SLICE_MAX  (MAX_CHUNKS * CHUNK_DATA)

typedef struct { const uint8_t *start, *end; } jpg_t;

// One frame being reassembled (or waiting, or being decoded)
typedef struct {
    uint8_t *data[MAX_SLICES];       // JPEG bytes, in PSRAM
    uint32_t len[MAX_SLICES];
    uint16_t row[MAX_SLICES];
    uint16_t chunk_cnt[MAX_SLICES];
    uint64_t got[MAX_SLICES];        // which chunks arrived
    uint8_t  slice_cnt;
    uint16_t frame_id;
} rx_frame_t;

// Three slots: receiving, ready, decoding. A newer ready frame replaces an
// older one (latest wins), so the screen never falls behind the sender.
static rx_frame_t slot[3];
static int s_rx = 0, s_ready = -1, s_dec = 1;   // slot 2 starts free
static portMUX_TYPE slot_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t ready_sem;

static struct sockaddr_in sender;    // where frames come from; READY goes back here
static bool have_sender;             // both guarded by slot_lock

// Stats, printed every 2 s
static volatile int n_shown, n_complete, n_dropped, n_stale, n_bad, n_err;
static volatile int64_t sum_c1, sum_c0;

static esp_lcd_panel_handle_t panel;
#define N_FB 3
static uint16_t *fb[N_FB];   // triple buffering: one on screen, one queued, one being decoded

#define BLOCK_MAX (VIDEO_W * 16 * 2)   // one strip: up to 16 rows of RGB565

// One slice of work for one core
typedef struct {
    jpeg_dec_handle_t dec;   // each core has its own decoder
    uint8_t *block;          // and its own strip buffer, in fast internal RAM
    jpg_t jpg;
    uint16_t *dst;
    int y0, h;               // where the slice goes, and how tall it must be
    jpeg_error_t err;
    int64_t us;
} job_t;

// Decode one slice into rows y0..y0+h of dst.
// CPU copy on purpose: a DMA copy here starved the screen of PSRAM bandwidth.
static void decode_slice(job_t *j)
{
    int64_t t0 = esp_timer_get_time();
    jpeg_dec_io_t io = { .inbuf = (uint8_t *)j->jpg.start, .inbuf_len = j->jpg.end - j->jpg.start };
    jpeg_dec_header_info_t info;

    j->err = jpeg_dec_parse_header(j->dec, &io, &info);
    if (j->err != JPEG_ERR_OK) goto out;
    if (info.width != VIDEO_W || info.height != j->h) { j->err = JPEG_ERR_INVALID_PARAM; goto out; }

    int len = 0, count = 0;
    jpeg_dec_get_outbuf_len(j->dec, &len);
    jpeg_dec_get_process_count(j->dec, &count);
    if (len > BLOCK_MAX) { j->err = JPEG_ERR_NO_MEM; goto out; }

    io.outbuf = j->block;
    int y = j->y0;
    for (int i = 0; i < count; i++) {
        j->err = jpeg_dec_process(j->dec, &io);         // decode one strip
        if (j->err != JPEG_ERR_OK) goto out;
        int rows = io.out_size / (VIDEO_W * 2);
        for (int r = 0; r < rows; r++, y++)              // copy each row into place
            memcpy(j->dst + y * EXAMPLE_LCD_H_RES + VIDEO_X,
                   j->block + r * VIDEO_W * 2, VIDEO_W * 2);
    }
out:
    j->us = esp_timer_get_time() - t0;
}

// ---- Core 0 helper: decodes the bottom slice when told to ----
static job_t job0, job1;
static SemaphoreHandle_t go0, done0;

static void worker_task(void *arg)
{
    for (;;) {
        xSemaphoreTake(go0, portMAX_DELAY);
        decode_slice(&job0);
        xSemaphoreGive(done0);
    }
}

// ---- Receive task (core 0): UDP chunks -> whole frames ----
// True if frame a is the same as, or slightly older than, frame b (with wraparound).
// Much older means the sender restarted, so that counts as new.
static bool old_or_same(uint16_t a, uint16_t b) { int16_t d = a - b; return d <= 0 && d > -100; }
static uint64_t all_chunks(int n) { return n == 64 ? ~0ull : (1ull << n) - 1; }

static void rx_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(UDP_PORT),
                                .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        printf("UDP socket failed\n");
        vTaskDelete(NULL);
    }

    static uint8_t pkt[1500];
    struct sockaddr_in src;
    bool active = false;             // a frame is being received in slot[s_rx]
    bool any_done = false;
    uint16_t last_done = 0;

    for (;;) {
        socklen_t src_len = sizeof(src);
        int n = recvfrom(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&src, &src_len);
        pkt_hdr_t h;
        if (n < (int)sizeof(h)) { n_bad++; continue; }
        memcpy(&h, pkt, sizeof(h));
        int payload = n - sizeof(h);
        if (h.magic[0] != 'T' || h.magic[1] != 'B' || h.version != 1 || h.type != TYPE_SLICE ||
            h.slice_cnt == 0 || h.slice_cnt > MAX_SLICES || h.slice_idx >= h.slice_cnt ||
            h.chunk_cnt == 0 || h.chunk_cnt > MAX_CHUNKS || h.chunk_idx >= h.chunk_cnt ||
            h.slice_len > SLICE_MAX || h.chunk_idx * CHUNK_DATA + payload > h.slice_len) {
            n_bad++;
            continue;
        }
        taskENTER_CRITICAL(&slot_lock);
        sender = src;
        have_sender = true;
        taskEXIT_CRITICAL(&slot_lock);

        // Ignore leftovers of frames already shown or abandoned
        if (any_done && old_or_same(h.frame_id, last_done)) continue;

        rx_frame_t *f = &slot[s_rx];   // only this task changes s_rx, so no lock to read it
        if (active && h.frame_id != f->frame_id) {
            if (old_or_same(h.frame_id, f->frame_id)) continue;   // late packet from an old frame
            n_dropped++;                                     // a newer frame started: give up on this one
            active = false;
        }
        if (!active) {
            f->frame_id = h.frame_id;
            f->slice_cnt = h.slice_cnt;
            memset(f->got, 0, sizeof(f->got));
            memset(f->chunk_cnt, 0, sizeof(f->chunk_cnt));
            active = true;
        }

        int i = h.slice_idx;
        memcpy(f->data[i] + h.chunk_idx * CHUNK_DATA, pkt + sizeof(h), payload);
        f->got[i] |= 1ull << h.chunk_idx;
        f->len[i] = h.slice_len;
        f->row[i] = h.row;
        f->chunk_cnt[i] = h.chunk_cnt;

        bool complete = true;
        for (int s = 0; s < f->slice_cnt; s++)
            if (f->chunk_cnt[s] == 0 || f->got[s] != all_chunks(f->chunk_cnt[s])) complete = false;
        if (!complete) continue;

        // Hand the frame to the decoder and grab a free slot
        n_complete++;
        any_done = true;
        last_done = f->frame_id;
        active = false;
        taskENTER_CRITICAL(&slot_lock);
        int done = s_rx;
        if (s_ready >= 0) { n_stale++; s_rx = s_ready; }     // replace the frame nobody showed yet
        else s_rx = 3 - done - s_dec;                         // the free slot
        s_ready = done;
        taskEXIT_CRITICAL(&slot_lock);
        xSemaphoreGive(ready_sem);
    }
}

// ---- Show task (core 1): decode the newest frame and put it on screen ----
static SemaphoreHandle_t vsync_sem;
static volatile uint32_t vsync_count;   // refreshes so far

// Runs in an interrupt each time the screen finishes a refresh.
// The driver switches to a queued framebuffer at this same moment.
static bool IRAM_ATTR on_frame_done(esp_lcd_panel_handle_t p,
                                    const esp_lcd_rgb_panel_event_data_t *e, void *ctx)
{
    BaseType_t woken = pdFALSE;
    vsync_count++;
    xSemaphoreGiveFromISR(vsync_sem, &woken);
    return woken == pdTRUE;
}

// Tell the host we're ready for its next (newest) frame
static void send_ready(int sock, uint16_t frame_id)
{
    taskENTER_CRITICAL(&slot_lock);
    struct sockaddr_in to = sender;
    bool ok = have_sender;
    taskEXIT_CRITICAL(&slot_lock);
    if (!ok) return;
    ready_t r = { { 'T', 'B' }, 1, TYPE_READY, frame_id };
    sendto(sock, &r, sizeof(r), 0, (struct sockaddr *)&to, sizeof(to));
}

static void show_task(void *arg)
{
    int back = 1;                       // fb[0] is on screen at start
    uint32_t queued_at = vsync_count;   // refresh count when we last queued a frame
    int tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);   // separate socket for READY

    for (;;) {
        xSemaphoreTake(ready_sem, portMAX_DELAY);
        taskENTER_CRITICAL(&slot_lock);
        bool have = s_ready >= 0;
        if (have) { s_dec = s_ready; s_ready = -1; }
        taskEXIT_CRITICAL(&slot_lock);
        if (!have) continue;

        rx_frame_t *f = &slot[s_dec];
        send_ready(tx, f->frame_id);    // the next frame arrives while this one decodes
        job1.dst = job0.dst = fb[back];
        job1.jpg = (jpg_t){ f->data[0], f->data[0] + f->len[0] };
        job1.y0 = 0;
        if (f->slice_cnt == 2) {
            if (f->row[0] != 0 || f->row[1] == 0 || f->row[1] >= VIDEO_H) { n_err++; continue; }
            job1.h = f->row[1];                                  // core 1: top slice
            job0.jpg = (jpg_t){ f->data[1], f->data[1] + f->len[1] };
            job0.y0 = f->row[1];
            job0.h = VIDEO_H - f->row[1];                        // core 0: bottom slice
            xSemaphoreGive(go0);
            decode_slice(&job1);
            xSemaphoreTake(done0, portMAX_DELAY);
            if (job0.err != JPEG_ERR_OK || job1.err != JPEG_ERR_OK) { n_err++; continue; }
            sum_c0 += job0.us;
        } else {
            job1.h = VIDEO_H;                                    // one slice: core 1 alone
            decode_slice(&job1);
            if (job1.err != JPEG_ERR_OK) { n_err++; continue; }
        }
        sum_c1 += job1.us;

        // Only queue once the last queued frame is on screen
        while (vsync_count == queued_at)
            xSemaphoreTake(vsync_sem, pdMS_TO_TICKS(50));
        esp_lcd_panel_draw_bitmap(panel, 0, 0, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES, fb[back]);
        queued_at = vsync_count;
        n_shown++;
        back = (back + 1) % N_FB;       // next buffer: not on screen, not queued
    }
}

static void stats_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        int shown = n_shown;
        if (shown || n_complete || n_bad)
            printf("shown %4.1f fps | rx %d complete, %d dropped, %d stale, %d bad | errors %d | core1 %.1f core0 %.1f ms\n",
                   shown / 2.0, n_complete, n_dropped, n_stale, n_bad, n_err,
                   shown ? sum_c1 / 1000.0 / shown : 0, shown ? sum_c0 / 1000.0 / shown : 0);
        n_shown = n_complete = n_dropped = n_stale = n_bad = n_err = 0;
        sum_c1 = sum_c0 = 0;
    }
}

// ---- Wi-Fi: the handheld runs its own network ----
static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED)    printf("sender joined %s\n", AP_SSID);
    if (id == WIFI_EVENT_AP_STADISCONNECTED) printf("sender left %s\n", AP_SSID);
}

static void wifi_start(void)
{
    esp_err_t err = nvs_flash_init();   // Wi-Fi stores calibration data in NVS
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();   // handheld is 192.168.4.1

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));

    wifi_config_t ap = { .ap = {
        .ssid = AP_SSID, .ssid_len = sizeof(AP_SSID) - 1,
        .password = AP_PASS, .authmode = WIFI_AUTH_WPA2_PSK,
        .channel = 6, .max_connection = 1,
    } };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);                        // power saving adds lag
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT40);     // wider channel, more throughput
    printf("Wi-Fi %s up, send to 192.168.4.1:%d\n", AP_SSID, UDP_PORT);
}

static bool job_init(job_t *j)
{
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.block_enable = true;
    if (jpeg_dec_open(&config, &j->dec) != JPEG_ERR_OK) return false;
    j->block = heap_caps_aligned_alloc(16, BLOCK_MAX, MALLOC_CAP_INTERNAL);
    return j->block != NULL;
}

void app_main(void)
{
    DEV_I2C_Init();
    IO_EXTENSION_Init();
    panel = waveshare_esp32_s3_rgb_lcd_init();
    wavesahre_rgb_lcd_bl_on();

    ESP_ERROR_CHECK(esp_lcd_rgb_panel_get_frame_buffer(panel, N_FB,
                    (void **)&fb[0], (void **)&fb[1], (void **)&fb[2]));

    // Start all buffers black, so the control strip is clean
    size_t fb_bytes = EXAMPLE_LCD_H_RES * EXAMPLE_LCD_V_RES * 2;
    for (int i = 0; i < N_FB; i++) memset(fb[i], 0, fb_bytes);

    // One decoder + strip buffer per core
    if (!job_init(&job1) || !job_init(&job0)) {
        printf("decoder setup failed\n");
        return;
    }

    // Reassembly buffers for received JPEGs, in PSRAM
    for (int i = 0; i < 3; i++)
        for (int s = 0; s < MAX_SLICES; s++) {
            slot[i].data[s] = heap_caps_malloc(SLICE_MAX, MALLOC_CAP_SPIRAM);
            if (slot[i].data[s] == NULL) { printf("rx buffer alloc failed\n"); return; }
        }

    vsync_sem = xSemaphoreCreateBinary();
    ready_sem = xSemaphoreCreateBinary();
    go0 = xSemaphoreCreateBinary();
    done0 = xSemaphoreCreateBinary();
    esp_lcd_rgb_panel_event_callbacks_t cbs = { .on_bounce_frame_finish = on_frame_done };
    esp_lcd_rgb_panel_register_event_callbacks(panel, &cbs, NULL);

    wifi_start();

    // Core 0: receive above decode, so incoming packets are never starved
    xTaskCreatePinnedToCore(rx_task, "rx", 4096, NULL, 6, NULL, 0);
    xTaskCreatePinnedToCore(worker_task, "dec0", 8192, NULL, 5, NULL, 0);
    xTaskCreatePinnedToCore(stats_task, "stats", 4096, NULL, 1, NULL, 0);
    // Core 1: decode the top slice and drive the screen
    xTaskCreatePinnedToCore(show_task, "show", 8192, NULL, 5, NULL, 1);
}
