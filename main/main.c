#include <stdio.h>
#include <string.h>
#include "rgb_lcd_port.h"
#include "gui_paint.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdlib.h>

// ---- Test frames (real camera crops, 800x600) ----
#define FRAME(n) \
    extern const uint8_t n##_start[] asm("_binary_" #n "_jpg_start"); \
    extern const uint8_t n##_end[]   asm("_binary_" #n "_jpg_end");

FRAME(crop_gray_q50_00)  FRAME(crop_gray_q50_01)  FRAME(crop_gray_q50_02)
FRAME(crop_gray_q50_03)  FRAME(crop_gray_q50_04)
FRAME(crop_color_q50_00) FRAME(crop_color_q50_01) FRAME(crop_color_q50_02)
FRAME(crop_color_q50_03) FRAME(crop_color_q50_04)

typedef struct { const char *name; const uint8_t *start, *end; } frame_t;

#define F(n) { #n, n##_start, n##_end }
static const frame_t frames[] = {
    F(crop_gray_q50_00),  F(crop_gray_q50_01),  F(crop_gray_q50_02),
    F(crop_gray_q50_03),  F(crop_gray_q50_04),
    F(crop_color_q50_00), F(crop_color_q50_01), F(crop_color_q50_02),
    F(crop_color_q50_03), F(crop_color_q50_04),
};
#define N_FRAMES (sizeof(frames) / sizeof(frames[0]))

#define VIDEO_W 800
#define VIDEO_H 600
#define VIDEO_X 0   // video on the left, one 224 px control strip on the right

static esp_lcd_panel_handle_t panel;
#define N_FB 3
static uint16_t *fb[N_FB];   // triple buffering: one on screen, one queued, one being decoded

#define BLOCK_MAX (VIDEO_W * 16 * 2)   // one strip: up to 16 rows of RGB565
static uint8_t *block;                 // strip buffer, in fast internal RAM
static int64_t copy_us;                // time spent copying strips (for the stats)

// Decode one frame into the video region of dst.
// CPU copy on purpose: a DMA copy here starved the screen of PSRAM bandwidth.
static jpeg_error_t decode_into(jpeg_dec_handle_t dec, const frame_t *f, uint16_t *dst)
{
    jpeg_dec_io_t io = { .inbuf = (uint8_t *)f->start, .inbuf_len = f->end - f->start };
    jpeg_dec_header_info_t info;

    jpeg_error_t err = jpeg_dec_parse_header(dec, &io, &info);
    if (err != JPEG_ERR_OK) return err;
    if (info.width != VIDEO_W || info.height != VIDEO_H) return JPEG_ERR_INVALID_PARAM;

    int len = 0, count = 0;
    jpeg_dec_get_outbuf_len(dec, &len);
    jpeg_dec_get_process_count(dec, &count);
    if (len > BLOCK_MAX) return JPEG_ERR_NO_MEM;

    io.outbuf = block;
    int y = 0;
    for (int i = 0; i < count; i++) {
        err = jpeg_dec_process(dec, &io);               // decode one strip
        if (err != JPEG_ERR_OK) return err;
        int rows = io.out_size / (VIDEO_W * 2);
        int64_t c0 = esp_timer_get_time();
        for (int r = 0; r < rows; r++, y++)              // copy each row into place
            memcpy(dst + y * EXAMPLE_LCD_H_RES + VIDEO_X,
                   block + r * VIDEO_W * 2, VIDEO_W * 2);
        copy_us += esp_timer_get_time() - c0;
    }
    return JPEG_ERR_OK;
}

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

static int cmp_i64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

// Print mean / p50 / p95 of n samples (in microseconds), as ms
static void stats(const char *label, int64_t *v, int n)
{
    int64_t sum = 0;
    for (int i = 0; i < n; i++) sum += v[i];
    qsort(v, n, sizeof(v[0]), cmp_i64);
    printf("%-8s mean %6.1f  p50 %6.1f  p95 %6.1f ms\n", label,
           sum / 1000.0 / n, v[n / 2] / 1000.0, v[n * 95 / 100] / 1000.0);
}

#define N_RUNS 300
static int64_t t_decode[N_RUNS], t_copy[N_RUNS], t_wait[N_RUNS], t_total[N_RUNS];
static int64_t t_gray[N_RUNS], t_color[N_RUNS];

static void bench_task(void *arg)
{
    jpeg_dec_handle_t dec = arg;
    int back = 1;                       // fb[0] is on screen at start
    int n_gray = 0, n_color = 0, n_err = 0;
    uint32_t queued_at = vsync_count;   // refresh count when we last queued a frame
    int64_t start = esp_timer_get_time();

    for (int n = 0; n < N_RUNS; n++) {
        const frame_t *f = &frames[n % N_FRAMES];
        copy_us = 0;
        int64_t t0 = esp_timer_get_time();
        if (decode_into(dec, f, fb[back]) != JPEG_ERR_OK) n_err++;
        int64_t t1 = esp_timer_get_time();

        // Only queue once the last queued frame is on screen.
        // Decode takes ~3 refreshes, so this almost never waits.
        while (vsync_count == queued_at)
            xSemaphoreTake(vsync_sem, pdMS_TO_TICKS(50));
        esp_lcd_panel_draw_bitmap(panel, 0, 0, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES, fb[back]);
        queued_at = vsync_count;
        int64_t t2 = esp_timer_get_time();

        t_decode[n] = t1 - t0 - copy_us;
        t_copy[n]   = copy_us;
        t_wait[n]   = t2 - t1;
        t_total[n]  = t2 - t0;
        if (strstr(f->name, "gray")) t_gray[n_gray++] = t1 - t0;
        else                         t_color[n_color++] = t1 - t0;
        back = (back + 1) % N_FB;       // next buffer: not on screen, not queued
    }

    int64_t elapsed = esp_timer_get_time() - start;
    printf("errors %d, %.2f fps over %d frames\n", n_err, N_RUNS * 1e6 / elapsed, N_RUNS);
    stats("decode", t_decode, N_RUNS);
    stats("copy", t_copy, N_RUNS);
    stats("wait", t_wait, N_RUNS);
    stats("total", t_total, N_RUNS);
    stats("gray", t_gray, n_gray);
    stats("color", t_color, n_color);
    vTaskDelete(NULL);
}

void app_main(void)
{
    for (int i = 0; i < N_FRAMES; i++)
        printf("%-18s %6d B\n", frames[i].name, (int)(frames[i].end - frames[i].start));

    DEV_I2C_Init();
    IO_EXTENSION_Init();
    panel = waveshare_esp32_s3_rgb_lcd_init();
    wavesahre_rgb_lcd_bl_on();

    ESP_ERROR_CHECK(esp_lcd_rgb_panel_get_frame_buffer(panel, N_FB,
                    (void **)&fb[0], (void **)&fb[1], (void **)&fb[2]));

    // Start all buffers black, so the control strip is clean
    size_t fb_bytes = EXAMPLE_LCD_H_RES * EXAMPLE_LCD_V_RES * 2;
    for (int i = 0; i < N_FB; i++) memset(fb[i], 0, fb_bytes);

    // Open the decoder once, in strip (block) mode
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.block_enable = true;
    jpeg_dec_handle_t dec = NULL;
    if (jpeg_dec_open(&config, &dec) != JPEG_ERR_OK) { printf("decoder open failed\n"); return; }

    block = heap_caps_aligned_alloc(16, BLOCK_MAX, MALLOC_CAP_INTERNAL);
    if (block == NULL) { printf("block alloc failed\n"); return; }

    vsync_sem = xSemaphoreCreateBinary();
    esp_lcd_rgb_panel_event_callbacks_t cbs = { .on_bounce_frame_finish = on_frame_done };
    esp_lcd_rgb_panel_register_event_callbacks(panel, &cbs, NULL);

    xTaskCreatePinnedToCore(bench_task, "bench", 8192, dec, 5, NULL, 1);   // core 1
}