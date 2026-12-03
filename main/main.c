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

// ---- Test frames (real camera crops, 800x600, gray q50) ----
// Each frame is split losslessly into two JPEG slices (jpegtran -crop),
// once per split point under test. Core 1 decodes the top, core 0 the bottom.
#define SLICE(n) \
    extern const uint8_t n##_start[] asm("_binary_" #n "_jpg_start"); \
    extern const uint8_t n##_end[]   asm("_binary_" #n "_jpg_end");
#define DECL(i, S) SLICE(crop_gray_q50_##i##_s##S##_top) SLICE(crop_gray_q50_##i##_s##S##_bot)
#define DECL_SET(S) DECL(00, S) DECL(01, S) DECL(02, S) DECL(03, S) DECL(04, S)

DECL_SET(312) DECL_SET(320) DECL_SET(328) DECL_SET(336) DECL_SET(344)

typedef struct { const uint8_t *start, *end; } jpg_t;
typedef struct { jpg_t top, bot; } frame_t;
#define SET_N 5
typedef struct { int split; frame_t f[SET_N]; } set_t;   // split = top slice rows

#define FR(i, S) { { crop_gray_q50_##i##_s##S##_top_start, crop_gray_q50_##i##_s##S##_top_end }, \
                   { crop_gray_q50_##i##_s##S##_bot_start, crop_gray_q50_##i##_s##S##_bot_end } }
#define SET(S) { S, { FR(00, S), FR(01, S), FR(02, S), FR(03, S), FR(04, S) } }
static const set_t sets[] = { SET(312), SET(320), SET(328), SET(336), SET(344) };
#define N_SETS (sizeof(sets) / sizeof(sets[0]))

#define VIDEO_W 800
#define VIDEO_H 600
#define VIDEO_X 0     // video on the left, one 224 px control strip on the right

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

#define N_RUNS 150   // frames per split point
static int64_t t_top[N_RUNS], t_bot[N_RUNS], t_join[N_RUNS];

static double mean_ms(const int64_t *v, int n)
{
    int64_t sum = 0;
    for (int i = 0; i < n; i++) sum += v[i];
    return sum / 1000.0 / n;
}

static void bench_task(void *arg)
{
    int back = 1;                       // fb[0] is on screen at start
    uint32_t queued_at = vsync_count;   // refresh count when we last queued a frame

    for (int s = 0; s < N_SETS; s++) {
        const set_t *set = &sets[s];
        job1.y0 = 0;          job1.h = set->split;             // core 1: top
        job0.y0 = set->split; job0.h = VIDEO_H - set->split;   // core 0: bottom
        int n_err = 0;
        int64_t start = esp_timer_get_time();

        for (int n = 0; n < N_RUNS; n++) {
            const frame_t *f = &set->f[n % SET_N];

            job0.jpg = &f->bot; job0.dst = fb[back];
            job1.jpg = &f->top; job1.dst = fb[back];
            xSemaphoreGive(go0);
            decode_slice(&job1);
            int64_t t1 = esp_timer_get_time();
            xSemaphoreTake(done0, portMAX_DELAY);       // wait for core 0 to finish
            int64_t t2 = esp_timer_get_time();
            if (job0.err != JPEG_ERR_OK || job1.err != JPEG_ERR_OK) n_err++;

            // Only queue once the last queued frame is on screen
            while (vsync_count == queued_at)
                xSemaphoreTake(vsync_sem, pdMS_TO_TICKS(50));
            esp_lcd_panel_draw_bitmap(panel, 0, 0, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES, fb[back]);
            queued_at = vsync_count;

            t_top[n] = job1.us; t_bot[n] = job0.us; t_join[n] = t2 - t1;
            back = (back + 1) % N_FB;   // next buffer: not on screen, not queued
        }

        int64_t elapsed = esp_timer_get_time() - start;
        printf("split %d/%d: %5.2f fps  core1 %5.1f  core0 %5.1f  join %4.1f ms  errors %d\n",
               set->split, VIDEO_H - set->split, N_RUNS * 1e6 / elapsed,
               mean_ms(t_top, N_RUNS), mean_ms(t_bot, N_RUNS), mean_ms(t_join, N_RUNS), n_err);
    }
    vTaskDelete(NULL);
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
    for (int s = 0; s < N_SETS; s++)
        printf("split %d: frame 0 = %d + %d B\n", sets[s].split,
               (int)(sets[s].f[0].top.end - sets[s].f[0].top.start),
               (int)(sets[s].f[0].bot.end - sets[s].f[0].bot.start));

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

    vsync_sem = xSemaphoreCreateBinary();
    go0 = xSemaphoreCreateBinary();
    done0 = xSemaphoreCreateBinary();
    esp_lcd_rgb_panel_event_callbacks_t cbs = { .on_bounce_frame_finish = on_frame_done };
    esp_lcd_rgb_panel_register_event_callbacks(panel, &cbs, NULL);

    xTaskCreatePinnedToCore(worker_task, "dec0", 8192, NULL, 5, NULL, 0);   // core 0
    xTaskCreatePinnedToCore(bench_task, "bench", 8192, NULL, 5, NULL, 1);   // core 1
}
