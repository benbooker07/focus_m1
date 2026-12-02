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
// Each frame is split losslessly into two JPEG slices (jpegtran -crop),
// so the two cores can decode one frame in parallel.
#define SLICE(n) \
    extern const uint8_t n##_start[] asm("_binary_" #n "_jpg_start"); \
    extern const uint8_t n##_end[]   asm("_binary_" #n "_jpg_end");
#define FRAME(n) SLICE(n##_top) SLICE(n##_bot)

FRAME(crop_gray_q50_00)  FRAME(crop_gray_q50_01)  FRAME(crop_gray_q50_02)
FRAME(crop_gray_q50_03)  FRAME(crop_gray_q50_04)
FRAME(crop_color_q50_00) FRAME(crop_color_q50_01) FRAME(crop_color_q50_02)
FRAME(crop_color_q50_03) FRAME(crop_color_q50_04)

typedef struct { const uint8_t *start, *end; } jpg_t;
typedef struct { const char *name; jpg_t top, bot; } frame_t;

#define F(n) { #n, { n##_top_start, n##_top_end }, { n##_bot_start, n##_bot_end } }
static const frame_t frames[] = {
    F(crop_gray_q50_00),  F(crop_gray_q50_01),  F(crop_gray_q50_02),
    F(crop_gray_q50_03),  F(crop_gray_q50_04),
    F(crop_color_q50_00), F(crop_color_q50_01), F(crop_color_q50_02),
    F(crop_color_q50_03), F(crop_color_q50_04),
};
#define N_FRAMES (sizeof(frames) / sizeof(frames[0]))

#define USE_COLOR 0   // loop only one kind: 1 = the 5 color frames, 0 = the 5 gray frames
#define SET_FIRST (USE_COLOR ? 5 : 0)
#define SET_N     5

#define VIDEO_W 800
#define VIDEO_H 600
#define VIDEO_X 0     // video on the left, one 224 px control strip on the right
#define SPLIT_Y 336   // top slice rows (core 1); core 0 is slower, so it gets fewer

static esp_lcd_panel_handle_t panel;
#define N_FB 3
static uint16_t *fb[N_FB];   // triple buffering: one on screen, one queued, one being decoded

#define BLOCK_MAX (VIDEO_W * 16 * 2)   // one strip: up to 16 rows of RGB565

// One slice of work for one core
typedef struct {
    jpeg_dec_handle_t dec;   // each core has its own decoder
    uint8_t *block;          // and its own strip buffer, in fast internal RAM
    const jpg_t *jpg;
    uint16_t *dst;
    int y0, h;               // where the slice goes, and how tall it must be
    jpeg_error_t err;
    int64_t us, copy_us;     // timings for the stats
} job_t;

// Decode one slice into rows y0..y0+h of dst.
// CPU copy on purpose: a DMA copy here starved the screen of PSRAM bandwidth.
static void decode_slice(job_t *j)
{
    int64_t t0 = esp_timer_get_time();
    j->copy_us = 0;
    jpeg_dec_io_t io = { .inbuf = (uint8_t *)j->jpg->start, .inbuf_len = j->jpg->end - j->jpg->start };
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
        int64_t c0 = esp_timer_get_time();
        for (int r = 0; r < rows; r++, y++)              // copy each row into place
            memcpy(j->dst + y * EXAMPLE_LCD_H_RES + VIDEO_X,
                   j->block + r * VIDEO_W * 2, VIDEO_W * 2);
        j->copy_us += esp_timer_get_time() - c0;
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
static int64_t t_top[N_RUNS], t_bot[N_RUNS], t_copy[N_RUNS], t_join[N_RUNS];
static int64_t t_total[N_RUNS], t_gray[N_RUNS], t_color[N_RUNS];

static void bench_task(void *arg)
{
    int back = 1;                       // fb[0] is on screen at start
    int n_gray = 0, n_color = 0, n_err = 0;
    uint32_t queued_at = vsync_count;   // refresh count when we last queued a frame
    int64_t start = esp_timer_get_time();

    for (int n = 0; n < N_RUNS; n++) {
        const frame_t *f = &frames[SET_FIRST + n % SET_N];
        int64_t t0 = esp_timer_get_time();

        // Core 0 takes the bottom slice, this core (1) takes the top
        job0.jpg = &f->bot; job0.dst = fb[back];
        job1.jpg = &f->top; job1.dst = fb[back];
        xSemaphoreGive(go0);
        decode_slice(&job1);
        int64_t t1 = esp_timer_get_time();
        xSemaphoreTake(done0, portMAX_DELAY);           // wait for core 0 to finish
        int64_t t2 = esp_timer_get_time();
        if (job0.err != JPEG_ERR_OK || job1.err != JPEG_ERR_OK) n_err++;

        // Only queue once the last queued frame is on screen.
        // Decode takes ~2 refreshes, so this almost never waits.
        while (vsync_count == queued_at)
            xSemaphoreTake(vsync_sem, pdMS_TO_TICKS(50));
        esp_lcd_panel_draw_bitmap(panel, 0, 0, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES, fb[back]);
        queued_at = vsync_count;
        int64_t t3 = esp_timer_get_time();

        t_top[n]   = job1.us;
        t_bot[n]   = job0.us;
        t_copy[n]  = job0.copy_us + job1.copy_us;
        t_join[n]  = t2 - t1;
        t_total[n] = t3 - t0;
        if (strstr(f->name, "gray")) t_gray[n_gray++] = t2 - t0;
        else                         t_color[n_color++] = t2 - t0;
        back = (back + 1) % N_FB;       // next buffer: not on screen, not queued
    }

    int64_t elapsed = esp_timer_get_time() - start;
    printf("errors %d, %.2f fps over %d frames\n", n_err, N_RUNS * 1e6 / elapsed, N_RUNS);
    stats("top/c1", t_top, N_RUNS);
    stats("bot/c0", t_bot, N_RUNS);
    stats("copy", t_copy, N_RUNS);
    stats("join", t_join, N_RUNS);
    stats("total", t_total, N_RUNS);
    if (n_gray)  stats("gray", t_gray, n_gray);
    if (n_color) stats("color", t_color, n_color);
    vTaskDelete(NULL);
}

static bool job_init(job_t *j, int y0, int h)
{
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.block_enable = true;
    if (jpeg_dec_open(&config, &j->dec) != JPEG_ERR_OK) return false;
    j->block = heap_caps_aligned_alloc(16, BLOCK_MAX, MALLOC_CAP_INTERNAL);
    j->y0 = y0;
    j->h = h;
    return j->block != NULL;
}

void app_main(void)
{
    for (int i = 0; i < N_FRAMES; i++)
        printf("%-18s %6d + %6d B\n", frames[i].name,
               (int)(frames[i].top.end - frames[i].top.start),
               (int)(frames[i].bot.end - frames[i].bot.start));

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
    if (!job_init(&job1, 0, SPLIT_Y) || !job_init(&job0, SPLIT_Y, VIDEO_H - SPLIT_Y)) {
        printf("decoder setup failed\n");
        return;
    }

    vsync_sem = xSemaphoreCreateBinary();
    go0 = xSemaphoreCreateBinary();
    done0 = xSemaphoreCreateBinary();
    esp_lcd_rgb_panel_event_callbacks_t cbs = { .on_bounce_frame_finish = on_frame_done };
    esp_lcd_rgb_panel_register_event_callbacks(panel, &cbs, NULL);

    xTaskCreatePinnedToCore(worker_task, "dec0", 8192, NULL, 5, NULL, 0);   // core 0
    xTaskCreatePinnedToCore(bench_task, "bench", 8192, NULL, 5, NULL, 1);   // core 1
}
