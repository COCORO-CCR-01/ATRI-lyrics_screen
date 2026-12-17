/*
 * ESP32-P4 歌词终端（横屏 1280x452）
 * 面板：HL062CTIPS-M 452x1280 AXS15260，2-lane DSI，RGB888
 * LVGL 9.6，软件旋转 90° 得到 1280x452 横屏
 * 字体：lyrics_font_40 / lyrics_font_24（ASCII + 中文 + 日文，共 10460 字）
 *
 * 本文件先做“显示链路 + 横屏 + 中英日字库”的实物验证：定时循环示例歌词，后续接入 TCP/UDP 歌词来源。 */

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_ldo_regulator.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/usb_serial_jtag.h"
#include "cJSON.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_axs15260.h"
#include "esp_lcd_touch_axs15260.h"
#include "driver/i2c_master.h"
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "battery.h"
#include "imu.h"
#include "esp_wifi.h"
#include "esp_netif_sntp.h"
#include "mbedtls/base64.h"
#include <time.h>
#include <stdlib.h>
#include <math.h>
#include "lvgl.h"

static lv_obj_t *cc_label(lv_obj_t *parent, const char *text, int x, int y, uint32_t color);
static lv_obj_t *cc_surface(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color);
static lv_obj_t *cc_button(lv_obj_t *parent, const char *text, int x, int y, int w, lv_event_cb_t cb);
static void cc_page(bool details);
static void cc_controls_enabled(void);
static void cc_scan_cb(lv_event_t *e);
static void cc_animate_to(int target);
static void cc_open_wifi_page(void);
static void wifi_level_refresh(void);
static void battery_apply(void);
static void screen_off_cb(lv_event_t *e);
static void reboot_cb(lv_event_t *e);
static void poweroff_cb(lv_event_t *e);
static void power_menu_open_cb(lv_event_t *e);
static void open_settings_cb(lv_event_t *e);
static void create_level_screen(void);
static void imu_ui_timer_cb(lv_timer_t *t);
static void level_open_cb(lv_event_t *e);
static void playlist_open_cb(lv_event_t *e);
static void playlist_populate(void);
static void playlist_timer_cb(lv_timer_t *t);
static void search_open_cb(lv_event_t *e);
static void search_submit(void);

#include "fonts/fonts.h"
#include "wifi_manager.h"
#include "lyrics_feed.h"
#include "net_lyrics.h"

static const char *TAG = "p4_lyrics";

#define LCD_H_RES               452
#define LCD_V_RES               1280

#define LCD_RST_GPIO            26
#define LCD_BL_GPIO             30

#define LCD_DSI_LANE_MBPS       1000
#define LCD_DPI_CLOCK_MHZ       61

#define LCD_BL_PWM_HZ           20000
#define LCD_BL_DUTY_PERCENT     100

/* 横屏逻辑分辨率 */
#define UI_H_RES                1280
#define UI_V_RES                452

/* 整屏缓冲：LVGL 直接渲染 1280x452 横屏，flush 时软件旋转成 452x1280 给面板 */
#define LVGL_BUF_SIZE           (UI_H_RES * UI_V_RES * 2)

static uint8_t *s_fbs[2];
static ppa_client_handle_t s_ppa;
static volatile int s_active_fb;
static volatile int s_pending_fb;
static volatile bool s_pending_valid;
static SemaphoreHandle_t s_frame_done;
static lv_area_t s_current_dirty;
static lv_area_t s_previous_dirty = {0, 0, UI_H_RES - 1, UI_V_RES - 1};
static bool s_collecting_dirty;
static uint16_t s_brightness = 255;  /* 0..255，内容调光，背光常亮避免 PWM 闪烁 */

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_handle_t s_dpi_panel;
static lv_display_t *s_disp;
static lv_obj_t *s_cover_img;
static lv_image_dsc_t s_cover_dsc;
static uint8_t *s_cover_buf;
#define ART_SIZE 160
#define ART_BYTES (ART_SIZE * ART_SIZE * 2)
#define GLOW_W 160
#define GLOW_H 57
static uint8_t *s_cover_pending;
static bool s_cover_dirty;
static uint32_t s_pal[3] = {0x668BE0, 0x9661A8, 0x389AAB};
static lv_obj_t *s_track_title, *s_track_status, *s_cover_placeholder;
static lv_obj_t *s_progress, *s_play_label, *s_play_button, *s_time_pos;
static lv_obj_t *s_bg_img;
static lv_image_dsc_t s_bg_dsc;
static uint8_t *s_bg_buf;
static bool s_playing, s_state_dirty, s_lyrics_dirty;
static uint32_t s_state_tick;
static int s_pending_pos, s_pending_dur;
static bool s_pending_playing;
static uint32_t s_command_tick;
static bool s_command_pending;
static int s_state_pos, s_state_dur;
static int s_pending_track, s_pending_lrc_track, s_track, s_lrc_track;
static bool s_lrc_dirty;
static char s_cover_title[128];
static char s_pending_title[128];
#define PL_MAX 60
#define PL_ITEM_LEN 128
static char s_pl_items[PL_MAX][PL_ITEM_LEN];
static char s_pl_pending[PL_MAX][PL_ITEM_LEN];
static int s_pl_count, s_pl_current, s_pl_pending_count, s_pl_pending_current;
static bool s_pl_dirty;
static lv_obj_t *s_pl_panel, *s_pl_list;
static bool s_seeking;
static bool s_seek_set;
static lv_obj_t *s_search_panel, *s_search_ta, *s_search_kb, *s_search_mode_label;
static bool s_search_zh = true;
static lv_obj_t *s_pl_title;
static bool s_pl_is_search;
static bool s_pl_search_wait;

typedef struct { int t; char text[160]; char trans[160]; } lrc_line_t;
#define LRC_MAX 200
static lrc_line_t *s_lrc, *s_lrc_pending;
static int s_lrc_pending_count;
static int s_lrc_count, s_lrc_index = -1;
static bool s_screen_off;
static lv_obj_t *s_lyric_label;
static lv_obj_t *s_trans_label;
enum { LYRIC_VIEW_W = 872, LYRIC_VIEW_H = 372, LYRIC_ROWS = 7 };
static lv_obj_t *s_lyric_view, *s_lyric_idle;
static struct { lv_obj_t *box, *text, *trans; int index; } s_rows[LYRIC_ROWS];

/* Second screen: clock, weather, one-liner and a compact now-playing strip. */
static lv_obj_t *s_scr_main, *s_scr2, *s2_clock, *s2_date, *s2_city, *s2_temp, *s2_text;
static lv_obj_t *s2_range, *s2_saying, *s2_say_box, *s2_cover, *s2_line, *s2_trans, *s2_wall;
static int s2_say_width, s2_say_off, s2_say_dir;
static uint32_t s2_say_prev, s2_say_next;
#define SAY_BOX_W 438
static lv_image_dsc_t s2_wall_dsc[2];
static lv_obj_t *s2_default, *s2_note, *s2_weather_icon;
typedef struct {
    lv_obj_t *label;
    int box_w, text_w, off, dir;
    uint32_t prev, next;
} marquee_t;
static marquee_t s_mq_title, s_mq_note;
static lv_obj_t *s2_sun, *s2_cloud[3], *s2_rain[3], *s2_moon, *s2_moon_cut, *s2_bolt, *s2_fog[3];
static lv_point_precise_t s2_bolt_pts[4];
static lv_obj_t *s2_fc_date[3], *s2_fc_text[3], *s2_fc_temp[3];
static lv_obj_t *s2_fc_sun[3], *s2_fc_cloud[3], *s2_fc_drop[3];
static lv_obj_t *s_scr3, *s_imu_hint, *s_level_deg, *s_horizon_img;
static lv_image_dsc_t s_horizon_dsc;
static uint16_t *s_horizon_buf;
static volatile bool s_imu_cal_req;
#define HORIZON_W 320
#define HORIZON_H 113
static int s_wx_code = -1;
enum { WALL_W = 640, WALL_H = 226, WALL_BYTES = WALL_W * WALL_H * 2 };
static uint8_t *s_wall_buf;
static size_t s_wall_size, s_wall_off;
static bool s_wx_dirty, s_saying_dirty;
static uint8_t *s_wall_commit, *s_wall_shown;
static unsigned s_wall_seq;
static unsigned s_wall_slot;
static volatile bool s_wall_saving;
static const esp_partition_t *s_wall_part;
#define WALL_MAGIC 0x4C4C4157u
typedef struct { uint32_t magic, bytes, sum, reserved; } wall_header_t;
static char s_wx_city[40] = "未设置城市", s_wx_text[32] = "--", s_wx_temp[12] = "--";
static char s_wx_high[12] = "--", s_wx_low[12] = "--", s_saying[256] = "";
typedef struct { char date[10], text[24], high[8], low[8]; int code; } wday_t;
static wday_t s_wx_days[3];
static int s_wx_day_count;
static lv_point_t s_swipe_start;
static bool s_swipe_track;
static SemaphoreHandle_t s_msg_mutex;

static axs15260_touch_handle_t s_touch;
static lv_indev_t *s_indev;
static TaskHandle_t s_touch_task;
static volatile int16_t s_touch_x;
static volatile int16_t s_touch_y;
static volatile bool s_touch_pressed;

typedef struct {
    char text[768];
    char trans[768];
} lyric_msg_t;
static lyric_msg_t s_msg;

/* ------------------------------------------------------------------ */
static void backlight_set_percent(int percent);

static void backlight_ramp_task(void *arg)
{
    (void)arg;
    int target = LCD_BL_DUTY_PERCENT;
    for (int pct = 5; pct < target; pct += 5) {
        backlight_set_percent(pct);
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    backlight_set_percent(target);
    vTaskDelete(NULL);
}

static void backlight_init(void)
{
    ledc_timer_config_t timer_cfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = LCD_BL_PWM_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));

    ledc_channel_config_t ch_cfg = {
        .gpio_num = LCD_BL_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&ch_cfg));
}

static void backlight_set_percent(int percent)
{
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    uint32_t duty = (1023 * percent) / 100;
    ESP_ERROR_CHECK(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty));
    ESP_ERROR_CHECK(ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0));
}

/* ------------------------------------------------------------------ */
static uint32_t lv_tick_get_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static bool on_frame_buf_complete(esp_lcd_panel_handle_t panel,
                                  esp_lcd_dpi_panel_event_data_t *edata,
                                  void *user_ctx)
{
    (void)panel;
    (void)edata;
    (void)user_ctx;
    if (!s_pending_valid) return false;
    s_active_fb = s_pending_fb;
    s_pending_valid = false;
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(s_frame_done, &wake);
    return wake == pdTRUE;
}

static void wait_for_frame(lv_display_t *disp)
{
    (void)disp;
    /* Never hang the UI forever if a flip never completes. */
    xSemaphoreTake(s_frame_done, pdMS_TO_TICKS(200));
}

static void join_dirty(lv_area_t *dst, const lv_area_t *src)
{
    if (src->x1 < dst->x1) dst->x1 = src->x1;
    if (src->y1 < dst->y1) dst->y1 = src->y1;
    if (src->x2 > dst->x2) dst->x2 = src->x2;
    if (src->y2 > dst->y2) dst->y2 = src->y2;
}

static void lv_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    if (!s_collecting_dirty) {
        s_current_dirty = *area;
        s_collecting_dirty = true;
    } else {
        join_dirty(&s_current_dirty, area);
    }
    if (!lv_display_flush_is_last(disp)) {
        lv_display_flush_ready(disp);
        return;
    }
    s_collecting_dirty = false;

    /* The back buffer is one frame behind. Reapply the last dirty region too. */
    lv_area_t dirty = s_current_dirty;
    join_dirty(&dirty, &s_previous_dirty);
    int dst_idx = 1 - s_active_fb;
    uint8_t *dst = s_fbs[dst_idx];
    int x = LCD_H_RES - 1 - dirty.y2;
    int y = dirty.x1;
    int w = dirty.y2 - dirty.y1 + 1;
    int h = dirty.x2 - dirty.x1 + 1;
    ppa_srm_oper_config_t op = {
        .in = {
            .buffer = px_map, .pic_w = UI_H_RES, .pic_h = UI_V_RES,
            .block_w = h, .block_h = w,
            .block_offset_x = dirty.x1, .block_offset_y = dirty.y1,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = dst, .buffer_size = UI_H_RES * UI_V_RES * 3,
            .pic_w = LCD_H_RES, .pic_h = LCD_V_RES,
            .block_offset_x = x, .block_offset_y = y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB888,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
        .scale_x = 1.0f, .scale_y = 1.0f,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    esp_err_t err = ppa_do_scale_rotate_mirror(s_ppa, &op);
    if (err != ESP_OK) {
        static bool warned;
        if (!warned) {
            ESP_LOGW(TAG, "PPA region fallback: %s", esp_err_to_name(err));
            warned = true;
        }
        for (int u = dirty.x1; u <= dirty.x2; u++) {
            uint8_t *d = dst + ((size_t)u * LCD_H_RES + x) * 3;
            for (int v = dirty.y2; v >= dirty.y1; v--, d += 3) {
                uint16_t px = ((const uint16_t *)px_map)[(size_t)v * UI_H_RES + u];
                d[0] = (uint8_t)(((px >> 11) & 0x1F) * 255 / 31);
                d[1] = (uint8_t)(((px >> 5) & 0x3F) * 255 / 63);
                d[2] = (uint8_t)((px & 0x1F) * 255 / 31);
            }
        }
    }
    /* Leave the persistent LVGL buffer unmodified for subsequent dirty updates. */
    unsigned brightness = s_brightness;
    if (brightness < 255) {
        for (int row = y; row < y + h; row++) {
            uint8_t *d = dst + ((size_t)row * LCD_H_RES + x) * 3;
            for (int i = 0; i < w * 3; i++) d[i] = (uint8_t)(d[i] * brightness >> 8);
        }
    }

    /* Passing a driver-owned buffer flips on DMA completion; no copy request. */
    err = esp_lcd_panel_draw_bitmap(s_dpi_panel, x, y, x + w, y + h, dst);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "draw_bitmap failed: %s", esp_err_to_name(err));
        s_previous_dirty = (lv_area_t){0, 0, UI_H_RES - 1, UI_V_RES - 1};
        xSemaphoreGive(s_frame_done);
        lv_display_flush_ready(disp);
        return;
    }
    s_previous_dirty = s_current_dirty;
    s_pending_fb = dst_idx;
    s_pending_valid = true;
}

static void lvgl_port_init(void)
{
    lv_init();
    lv_tick_set_cb(lv_tick_get_ms);

    ppa_client_config_t ppa_cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
    };
    ESP_ERROR_CHECK(ppa_register_client(&ppa_cfg, &s_ppa));

    /* LVGL 直接按横屏 1280x452 渲染，旋转由 flush 里的软件旋转完成 */
    s_disp = lv_display_create(UI_H_RES, UI_V_RES);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);

    s_lrc = heap_caps_malloc(sizeof(lrc_line_t) * LRC_MAX, MALLOC_CAP_SPIRAM);
    s_lrc_pending = heap_caps_malloc(sizeof(lrc_line_t) * LRC_MAX, MALLOC_CAP_SPIRAM);
    s_cover_buf = heap_caps_malloc(ART_BYTES, MALLOC_CAP_SPIRAM);
    s_cover_pending = heap_caps_malloc(ART_BYTES, MALLOC_CAP_SPIRAM);
    void *buf1 = heap_caps_aligned_alloc(64, LVGL_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!buf1) {
        ESP_LOGE(TAG, "no memory for LVGL buffers (%d bytes each)", LVGL_BUF_SIZE);
        abort();
    }
    s_frame_done = xSemaphoreCreateBinary();
    assert(s_frame_done);
    lv_display_set_buffers(s_disp, buf1, NULL, LVGL_BUF_SIZE, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(s_disp, lv_flush_cb);
    lv_display_set_flush_wait_cb(s_disp, wait_for_frame);
}

/* ------------------------------------------------------------------ */
static void display_init(void)
{
    backlight_set_percent(0);

    esp_ldo_channel_handle_t ldo_mipi_phy = NULL;
    esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = 3,
        .voltage_mv = 2500,
    };
    ESP_ERROR_CHECK(esp_ldo_acquire_channel(&ldo_cfg, &ldo_mipi_phy));

    gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << LCD_RST_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&rst_cfg));
    gpio_set_level(LCD_RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(LCD_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(170));

    esp_lcd_dsi_bus_handle_t dsi_bus = NULL;
    esp_lcd_dsi_bus_config_t bus_cfg = AXS15260_PANEL_BUS_DSI_2CH_CONFIG();
    /* rev3.x 必须让 IDF 自己选 XTAL；组件宏里的 legacy F20M 会 abort */
    bus_cfg.phy_clk_src = 0;
    bus_cfg.lane_bit_rate_mbps = LCD_DSI_LANE_MBPS;
    ESP_ERROR_CHECK(esp_lcd_new_dsi_bus(&bus_cfg, &dsi_bus));

    esp_lcd_panel_io_handle_t dbi_io = NULL;
    esp_lcd_dbi_io_config_t dbi_cfg = AXS15260_PANEL_IO_DBI_CONFIG();
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_dbi(dsi_bus, &dbi_cfg, &dbi_io));

    esp_lcd_dpi_panel_config_t dpi_cfg =
        AXS15260_452_1280_PANEL_60HZ_DPI_CONFIG(LCD_COLOR_PIXEL_FORMAT_RGB888);
    dpi_cfg.dpi_clock_freq_mhz = LCD_DPI_CLOCK_MHZ;
    dpi_cfg.num_fbs = 2;
    dpi_cfg.in_color_format = LCD_COLOR_FMT_RGB888;
    dpi_cfg.out_color_format = LCD_COLOR_FMT_RGB888;
    /* 旋转后 LVGL 的源缓冲可能是内部 RAM（不可 cache msync），关掉 DMA2D 走 CPU 拷贝 */
    dpi_cfg.flags.use_dma2d = 0;

    axs15260_vendor_config_t vendor_cfg = {
        .mipi_config = {
            .dsi_bus = dsi_bus,
            .dpi_config = &dpi_cfg,
            .lane_num = 2,
        },
        .flags = { .use_mipi_interface = 1 },
    };
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 24,
        .vendor_config = &vendor_cfg,
    };

    ESP_ERROR_CHECK(esp_lcd_new_panel_axs15260(dbi_io, &panel_cfg, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    s_dpi_panel = esp_lcd_axs15260_get_dpi_panel(s_panel);
    if (s_dpi_panel == NULL) {
        ESP_LOGE(TAG, "get DPI panel failed");
        abort();
    }

    ESP_ERROR_CHECK(esp_lcd_dpi_panel_get_frame_buffer(s_dpi_panel, 2,
                                                       (void **)&s_fbs[0], (void **)&s_fbs[1]));
    s_active_fb = 0;
    s_pending_valid = false;
    esp_lcd_dpi_panel_event_callbacks_t cbs = {
        .on_frame_buf_complete = on_frame_buf_complete,
    };
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_register_event_callbacks(s_dpi_panel, &cbs, s_disp));

    ESP_LOGI(TAG, "panel ready: 452x1280 -> landscape 1280x452, RGB888");
}

/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* 触摸（AXS15260，I2C0，地址 0x3B，INT 事件模式）                     */
/* ------------------------------------------------------------------ */
static void touch_isr(axs15260_touch_handle_t handle, void *user_data)
{
    (void)handle;
    (void)user_data;
    if (s_touch_task) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(s_touch_task, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

static void touch_task(void *arg)
{
    (void)arg;
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        do {
            axs15260_touch_data_t td = { 0 };
            if (axs15260_touch_read(s_touch, &td) != ESP_OK || td.point_num == 0) {
                continue;
            }
            /* 物理 452x1280 -> 逻辑 1280x452：x_l = y_p, y_l = 451 - x_p */
            int32_t lx = td.points[0].y;
            int32_t ly = (LCD_H_RES - 1) - td.points[0].x;
            if (lx < 0) lx = 0;
            if (lx >= UI_H_RES) lx = UI_H_RES - 1;
            if (ly < 0) ly = 0;
            if (ly >= UI_V_RES) ly = UI_V_RES - 1;
            s_touch_x = (int16_t)lx;
            s_touch_y = (int16_t)ly;
            s_touch_pressed = td.points[0].event != AXS15260_TOUCH_EVT_UP;
        } while (ulTaskNotifyTake(pdTRUE, 0) > 0);
    }
}

static void indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point.x = s_touch_x;
    data->point.y = s_touch_y;
    if (s_screen_off && s_touch_pressed) {
        s_screen_off = false;
        backlight_set_percent(LCD_BL_DUTY_PERCENT);
    }
    data->state = s_touch_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void touch_init(void)
{
    axs15260_touch_config_t cfg = {
        .i2c_sda = GPIO_NUM_28,
        .i2c_scl = GPIO_NUM_29,
        .rst_gpio = GPIO_NUM_NC,
        .int_gpio = GPIO_NUM_27,
        .i2c_port = I2C_NUM_0,
        .i2c_freq_hz = AXS15260_TOUCH_I2C_FREQ_HZ,
        .x_max = LCD_H_RES,
        .y_max = LCD_V_RES,
    };
    if (axs15260_touch_new(&cfg, &s_touch) != ESP_OK) {
        ESP_LOGW(TAG, "touch init failed (SDA28/SCL29/INT27)");
        return;
    }
    if (xTaskCreate(touch_task, "touch", 4096, NULL, 6, &s_touch_task) != pdPASS) {
        ESP_LOGW(TAG, "touch task create failed");
        return;
    }
    s_indev = lv_indev_create();
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, indev_read_cb);
    lv_indev_set_display(s_indev, s_disp);
    if (axs15260_touch_register_cb(s_touch, touch_isr, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "touch int register failed");
        return;
    }
    ESP_LOGI(TAG, "touch ready");
}

/* ------------------------------------------------------------------ */
/* Control center: both pages live in one sliding panel. */
enum { CC_HEIGHT = 432, CC_CLOSED_Y = -CC_HEIGHT, CC_AP_MAX = 24 };
typedef enum { CC_IDLE, CC_SCAN, CC_CONNECT } cc_op_t;
typedef struct { cc_op_t op; unsigned generation; int result; } cc_result_t;
static lv_obj_t *s_cc_panel, *s_cc_quick, *s_cc_detail, *s_cc_wifi_status;
static lv_obj_t *s_wifi_dots[4], *s_batt_fill, *s_power_menu;
static lv_obj_t *s_sb_batt, *s_batt_card;
static void screen_off_cb(lv_event_t *e);
static void reboot_cb(lv_event_t *e);
static void poweroff_cb(lv_event_t *e);
static void battery_apply(void);
static void power_menu_open_cb(lv_event_t *e);
static void power_close_cb(lv_event_t *e);
static void power_action_cb(lv_event_t *e);
static void settings_close_cb(lv_event_t *e)
{
    lv_obj_t *panel = (lv_obj_t *)lv_event_get_user_data(e);
    if (panel) lv_obj_delete(panel);
    s_batt_card = NULL;
}

static void settings_wifi_cb(lv_event_t *e)
{
    lv_obj_t *panel = (lv_obj_t *)lv_event_get_user_data(e);
    if (panel) lv_obj_delete(panel);
    s_batt_card = NULL;
    cc_open_wifi_page();
}

static void settings_brightness_cb(lv_event_t *e)
{
    int pct = (int)lv_slider_get_value(lv_event_get_target(e));
    s_brightness = (uint16_t)((pct * 255 + 50) / 100);
    lv_obj_invalidate(lv_screen_active());
}

static void settings_level_cb(lv_event_t *e)
{
    lv_obj_t *panel = (lv_obj_t *)lv_event_get_user_data(e);
    if (panel) lv_obj_delete(panel);
    s_batt_card = NULL;
    if (lv_screen_active() != s_scr3) lv_screen_load_anim(s_scr3, LV_SCR_LOAD_ANIM_MOVE_LEFT, 320, 0, false);
}

static void open_settings_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_t *panel = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, UI_H_RES, UI_V_RES);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x0A1220), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_fade_in(panel, 160, 0);

    lv_obj_t *title = cc_label(panel, "设置", 36, 22, 0xF5F7FF);
    lv_obj_set_style_text_font(title, &lyrics_font_40, 0);
    cc_button(panel, "关闭", 1120, 16, 120, NULL);
    lv_obj_t *close = lv_obj_get_child(panel, -1);
    lv_obj_add_event_cb(close, settings_close_cb, LV_EVENT_CLICKED, panel);
    cc_button(panel, "水平仪 (不完整)", 860, 16, 250, NULL);
    lv_obj_t *level_btn = lv_obj_get_child(panel, -1);
    lv_obj_add_event_cb(level_btn, settings_level_cb, LV_EVENT_CLICKED, panel);

    lv_obj_t *batt = cc_surface(panel, 36, 102, 400, 250, 0x16233A);
    lv_obj_t *bt = cc_label(batt, "电池状态", 24, 18, 0xB5D8FF);
    lv_obj_set_style_text_font(bt, &lyrics_font_24, 0);
    s_batt_card = cc_label(batt, "读取中…", 24, 52, 0xEAF1FB);
    lv_obj_set_width(s_batt_card, 360);
    lv_obj_set_style_text_font(s_batt_card, &lyrics_font_24, 0);
    lv_label_set_long_mode(s_batt_card, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_line_space(s_batt_card, 2, 0);

    lv_obj_t *wifi = cc_surface(panel, 456, 102, 400, 186, 0x16233A);
    lv_obj_t *wt = cc_label(wifi, "Wi-Fi", 24, 18, 0xB5D8FF);
    lv_obj_set_style_text_font(wt, &lyrics_font_24, 0);
    char ip[16], ssid[33], line[64];
    wifi_manager_ip(ip, sizeof(ip));
    wifi_manager_ssid(ssid, sizeof(ssid));
    snprintf(line, sizeof(line), "%s", wifi_manager_connected() ? (ssid[0] ? ssid : "已连接") : "未连接");
    lv_obj_t *wl = cc_label(wifi, line, 24, 62, 0xEAF1FB);
    lv_obj_set_width(wl, 352);
    lv_label_set_long_mode(wl, LV_LABEL_LONG_DOT);
    cc_button(wifi, "管理网络", 24, 118, 160, NULL);
    lv_obj_t *manage = lv_obj_get_child(wifi, -1);
    lv_obj_add_event_cb(manage, settings_wifi_cb, LV_EVENT_CLICKED, panel);

    lv_obj_t *bright = cc_surface(panel, 876, 102, 368, 186, 0x16233A);
    lv_obj_t *brt = cc_label(bright, "亮度", 24, 18, 0xB5D8FF);
    lv_obj_set_style_text_font(brt, &lyrics_font_24, 0);
    lv_obj_t *slider = lv_slider_create(bright);
    lv_obj_set_pos(slider, 24, 78);
    lv_obj_set_size(slider, 320, 28);
    lv_slider_set_range(slider, 20, 100);
    lv_slider_set_value(slider, (s_brightness * 100 + 127) / 255, LV_ANIM_OFF);
    lv_obj_add_event_cb(slider, settings_brightness_cb, LV_EVENT_VALUE_CHANGED, NULL);

    battery_apply();
}

static void settings_entry_cb(lv_event_t *e);
static void wifi_level_refresh(void);
static lv_obj_t *cc_label(lv_obj_t *parent, const char *text, int x, int y, uint32_t color);
static lv_obj_t *cc_surface(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color);
static lv_obj_t *cc_button(lv_obj_t *parent, const char *text, int x, int y, int w, lv_event_cb_t cb);
static void cc_page(bool details);
static void cc_controls_enabled(void);
static void cc_scan_cb(lv_event_t *e);
static void cc_animate_to(int target);
static void cc_open_wifi_page(void);
static void open_settings_cb(lv_event_t *e);
static lv_obj_t *s_cc_wifi_card, *s_cc_slider, *s_cc_percent, *s_cc_list;
static lv_obj_t *s_cc_info, *s_cc_result, *s_cc_selected, *s_cc_pwd, *s_cc_keyboard;
static lv_obj_t *s_cc_scan_button, *s_cc_connect_button, *s_cc_edit_button, *s_cc_key_backdrop;
static lv_obj_t *s_cc_ap_selected;
static bool s_cc_secure;
static void cc_show_keyboard(void);
static lv_obj_t *s_time_label, *s_sb_wifi;
static bool s_sntp_started;
static volatile bool s_sntp_failed;
static int s_cc_y = CC_CLOSED_Y, s_cc_start_y, s_cc_press_y;
static bool s_cc_dragging, s_cc_tracking, s_cc_details;
static unsigned s_cc_generation;
static cc_op_t s_cc_busy;
static QueueHandle_t s_cc_results;
static wifi_ap_record_t s_cc_aps[CC_AP_MAX];
static int s_cc_ap_count;
static char s_cc_ssid[33], s_cc_job_ssid[33], s_cc_job_pass[65];
static unsigned s_cc_job_generation;

static lv_obj_t *cc_label(lv_obj_t *parent, const char *text, int x, int y, uint32_t color)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_style_text_font(obj, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_label_set_text(obj, text);
    lv_obj_set_pos(obj, x, y);
    return obj;
}

static lv_obj_t *cc_surface(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, false);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, 20, 0);
    return obj;
}

static lv_obj_t *cc_button(lv_obj_t *parent, const char *text, int x, int y, int w, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, 46);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x26344A), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x3D5374), LV_STATE_PRESSED);
    lv_obj_set_style_opa(btn, LV_OPA_50, LV_STATE_DISABLED);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_t *label = cc_label(btn, text, 0, 0, 0xF3F5FF);
    lv_obj_center(label);
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

static void cc_set_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text)) lv_label_set_text(label, text);
}

static void cc_hide_keyboard(void)
{
    lv_keyboard_set_textarea(s_cc_keyboard, NULL);
    lv_obj_set_hidden(s_cc_keyboard, true);
    lv_obj_set_hidden(s_cc_key_backdrop, true);
    lv_obj_set_height(s_cc_list, 294);
    lv_obj_remove_state(s_cc_pwd, LV_STATE_FOCUSED);
}

static void cc_page(bool details)
{
    ++s_cc_generation;
    s_cc_details = details;
    cc_hide_keyboard();
    lv_textarea_set_text(s_cc_pwd, "");
    s_cc_ssid[0] = 0;
    s_cc_ap_count = 0;
    s_cc_ap_selected = NULL;
    lv_obj_clean(s_cc_list);
    s_cc_secure = false;
    lv_textarea_set_placeholder_text(s_cc_pwd, "先从左侧选择网络");
    cc_set_text(s_cc_selected, "请选择网络");
    cc_set_text(s_cc_result, s_cc_busy == CC_IDLE ? "" : "等待上次操作结束");
    lv_obj_set_hidden(s_cc_detail, !details);
    lv_obj_set_hidden(s_cc_quick, details);
    cc_controls_enabled();
}

static void cc_controls_enabled(void)
{
    if (s_cc_busy == CC_IDLE && s_cc_results) lv_obj_remove_state(s_cc_scan_button, LV_STATE_DISABLED);
    else lv_obj_add_state(s_cc_scan_button, LV_STATE_DISABLED);
    if (s_cc_busy == CC_IDLE && s_cc_results && s_cc_ssid[0]) lv_obj_remove_state(s_cc_connect_button, LV_STATE_DISABLED);
    else lv_obj_add_state(s_cc_connect_button, LV_STATE_DISABLED);
    bool edit = s_cc_busy == CC_IDLE && s_cc_ssid[0] && s_cc_secure;
    if (edit) {
        lv_obj_remove_state(s_cc_pwd, LV_STATE_DISABLED);
        lv_obj_remove_state(s_cc_edit_button, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(s_cc_pwd, LV_STATE_DISABLED);
        lv_obj_add_state(s_cc_edit_button, LV_STATE_DISABLED);
    }
}

static void cc_worker(void *arg)
{
    cc_op_t op = (cc_op_t)(intptr_t)arg;
    cc_result_t result = { .op = op, .generation = s_cc_job_generation };
    if (op == CC_SCAN) result.result = wifi_manager_scan(s_cc_aps, CC_AP_MAX);
    else {
        result.result = wifi_manager_connect(s_cc_job_ssid, s_cc_job_pass, 16000);
        memset(s_cc_job_pass, 0, sizeof(s_cc_job_pass));
    }
    xQueueSend(s_cc_results, &result, portMAX_DELAY);
    vTaskDelete(NULL);
}

static void cc_begin(cc_op_t op)
{
    if (s_cc_busy != CC_IDLE || !s_cc_results) return;
    s_cc_busy = op;
    s_cc_job_generation = s_cc_generation;
    cc_set_text(s_cc_result, op == CC_SCAN ? "正在扫描…" : "正在连接…");
    if (xTaskCreate(cc_worker, "cc_wifi", 4096, (void *)(intptr_t)op, 4, NULL) != pdPASS) {
        if (op == CC_CONNECT) memset(s_cc_job_pass, 0, sizeof(s_cc_job_pass));
        s_cc_busy = CC_IDLE;
        cc_set_text(s_cc_result, "无法启动，请重试");
    }
    cc_controls_enabled();
}

static void cc_scan_cb(lv_event_t *e)
{
    (void)e;
    if (s_cc_busy != CC_IDLE) return;
    cc_hide_keyboard();
    s_cc_ap_selected = NULL;
    lv_obj_clean(s_cc_list);
    s_cc_ap_count = 0;
    s_cc_ssid[0] = 0;
    lv_textarea_set_text(s_cc_pwd, "");
    s_cc_secure = false;
    lv_textarea_set_placeholder_text(s_cc_pwd, "先从左侧选择网络");
    cc_set_text(s_cc_selected, "请选择网络");
    cc_begin(CC_SCAN);
}

static void cc_open_wifi_page(void)
{
    cc_animate_to(0);
    cc_page(true);
    cc_controls_enabled();
    if (s_cc_busy == CC_IDLE) cc_scan_cb(NULL);
}

static void cc_ap_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_cc_busy != CC_IDLE || i < 0 || i >= s_cc_ap_count) return;
    lv_obj_t *row = lv_event_get_current_target(e);
    if (s_cc_ap_selected != row) {
        if (s_cc_ap_selected) lv_obj_remove_state(s_cc_ap_selected, LV_STATE_CHECKED);
        s_cc_ap_selected = row;
        lv_obj_add_state(row, LV_STATE_CHECKED);
        memcpy(s_cc_ssid, s_cc_aps[i].ssid, 32);
        s_cc_ssid[32] = 0;
        s_cc_secure = s_cc_aps[i].authmode != WIFI_AUTH_OPEN;
        cc_set_text(s_cc_selected, s_cc_ssid);
        lv_textarea_set_text(s_cc_pwd, "");
    }
    lv_textarea_set_placeholder_text(s_cc_pwd, s_cc_secure ? "点击输入密码" : "开放网络，无需密码");
    cc_set_text(s_cc_result, s_cc_secure ? "输入密码后点连接" : "点连接加入网络");
    cc_controls_enabled();
    if (s_cc_secure) cc_show_keyboard();
    else cc_hide_keyboard();
}

static void cc_connect_cb(lv_event_t *e)
{
    (void)e;
    if (s_cc_busy != CC_IDLE || !s_cc_ssid[0]) return;
    const char *password = lv_textarea_get_text(s_cc_pwd);
    if (s_cc_secure && !password[0]) {
        cc_show_keyboard();
        return;
    }
    if (strlen(password) > 64) {
        cc_set_text(s_cc_result, "密码最多 64 字节");
        return;
    }
    snprintf(s_cc_job_ssid, sizeof(s_cc_job_ssid), "%s", s_cc_ssid);
    snprintf(s_cc_job_pass, sizeof(s_cc_job_pass), "%s", password);
    cc_hide_keyboard();
    cc_begin(CC_CONNECT);
}

static void cc_wifi_tick(lv_timer_t *t)
{
    (void)t;
    cc_result_t result;
    if (s_cc_results && xQueueReceive(s_cc_results, &result, 0) == pdTRUE) {
        s_cc_busy = CC_IDLE;
        if (s_cc_details && result.generation == s_cc_generation) {
            if (result.op == CC_SCAN) {
                s_cc_ap_count = result.result > 0 ? result.result : 0;
                for (int i = 0; i < s_cc_ap_count; i++) {
                    if (!s_cc_aps[i].ssid[0]) continue;
                    lv_obj_t *row = lv_button_create(s_cc_list);
                    lv_obj_set_size(row, LV_PCT(100), 48);
                    lv_obj_set_style_bg_color(row, lv_color_hex(0x233046), 0);
                    lv_obj_set_style_bg_color(row, lv_color_hex(0x375779), LV_STATE_CHECKED);
                    lv_obj_set_style_bg_color(row, lv_color_hex(0x344661), LV_STATE_PRESSED);
                    lv_obj_set_style_shadow_width(row, 0, 0);
                    lv_obj_add_event_cb(row, cc_ap_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
                    char line[64];
                    snprintf(line, sizeof(line), "%.32s", (const char *)s_cc_aps[i].ssid);
                    lv_obj_t *label = cc_label(row, line, 0, 0, 0xE7EDFA);
                    lv_obj_set_width(label, 350);
                    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
                    lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);
                    snprintf(line, sizeof(line), "%d dBm", s_cc_aps[i].rssi);
                    lv_obj_t *signal = cc_label(row, line, 0, 0, 0xAFC7E4);
                    lv_obj_align(signal, LV_ALIGN_RIGHT_MID, 0, 0);
                }
                cc_set_text(s_cc_result, s_cc_ap_count > 0 ? "请选择要连接的网络" : result.result < 0 ? "扫描暂不可用，请重试" : "没有可用结果，请重新扫描");
            } else {
                cc_set_text(s_cc_result, result.result == ESP_OK ? "已连接" : result.result == ESP_ERR_INVALID_STATE ? "网络繁忙，请重试" : "连接失败，请检查密码后重试");
                if (result.result == ESP_OK) lv_textarea_set_text(s_cc_pwd, "");
            }
        } else if (s_cc_details) cc_set_text(s_cc_result, "可重新扫描网络");
        cc_controls_enabled();
    }
    if (s_cc_y == CC_CLOSED_Y) return;
    bool online = wifi_manager_connected();
    char ip[16], ssid[33], info[96];
    wifi_manager_ip(ip, sizeof(ip));
    wifi_manager_ssid(ssid, sizeof(ssid));
    cc_set_text(s_cc_wifi_status, online ? (ssid[0] ? ssid : "已连接") : "未连接");
    if (online) snprintf(info, sizeof(info), "IP  %s", ip);
    else snprintf(info, sizeof(info), "未连接");
    cc_set_text(s_cc_info, info);
}

static void cc_brightness_cb(lv_event_t *e)
{
    int pct = (int)lv_slider_get_value(lv_event_get_target(e));
    uint16_t value = (uint16_t)((pct * 255 + 50) / 100);
    lv_label_set_text_fmt(s_cc_percent, "%d%%", pct);
    if (s_brightness != value) {
        s_brightness = value;
        lv_obj_invalidate(lv_screen_active());
    }
}

static void cc_show_keyboard(void)
{
    if (!s_cc_details || !s_cc_ssid[0] || !s_cc_secure || s_cc_busy != CC_IDLE) return;
    lv_obj_set_height(s_cc_list, 108);
    lv_obj_set_hidden(s_cc_key_backdrop, false);
    lv_obj_set_hidden(s_cc_keyboard, false);
    lv_keyboard_set_textarea(s_cc_keyboard, s_cc_pwd);
    lv_obj_add_state(s_cc_pwd, LV_STATE_FOCUSED);
    lv_textarea_set_cursor_pos(s_cc_pwd, LV_TEXTAREA_CURSOR_LAST);
}

static void cc_pwd_cb(lv_event_t *e)
{
    (void)e;
    cc_show_keyboard();
}

static void cc_keyboard_done_cb(lv_event_t *e)
{
    (void)e;
    cc_hide_keyboard();
}

static void cc_anim_y_cb(void *obj, int32_t y)
{
    if (y != CC_CLOSED_Y) lv_obj_set_hidden(obj, false);
    s_cc_y = y;
    lv_obj_set_y(obj, y);
    if (y == CC_CLOSED_Y) lv_obj_set_hidden(obj, true);
}

static void cc_animate_to(int target)
{
    lv_anim_delete(s_cc_panel, cc_anim_y_cb);
    if (target == CC_CLOSED_Y && s_cc_details) cc_page(false);
    if (target == s_cc_y) return;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_cc_panel);
    lv_anim_set_values(&a, s_cc_y, target);
    lv_anim_set_duration(&a, 190);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, cc_anim_y_cb);
    lv_anim_start(&a);
}

static void cc_drag_start_cb(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_anim_delete(s_cc_panel, cc_anim_y_cb);
    s_cc_start_y = s_cc_y;
    s_cc_press_y = p.y;
    s_cc_tracking = true;
    s_cc_dragging = false;
}

static void cc_drag_cb(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (!indev || !s_cc_tracking) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    int dy = p.y - s_cc_press_y;
    if (!s_cc_dragging && abs(dy) <= 7) return;
    s_cc_dragging = true;
    int y = s_cc_start_y + dy;
    cc_anim_y_cb(s_cc_panel, y < CC_CLOSED_Y ? CC_CLOSED_Y : y > 0 ? 0 : y);
}

static void cc_drag_end_cb(lv_event_t *e)
{
    (void)e;
    if (!s_cc_tracking) return;
    s_cc_tracking = false;
    bool open = s_cc_start_y >= CC_CLOSED_Y / 2;
    if (s_cc_dragging) {
        if (s_cc_y - s_cc_start_y > 85) open = true;
        if (s_cc_start_y - s_cc_y > 85) open = false;
    }
    s_cc_dragging = false;
    cc_animate_to(open ? 0 : CC_CLOSED_Y);
}

static void cc_wifi_cb(lv_event_t *e)
{
    (void)e;
    cc_page(true);
    cc_controls_enabled();
    if (s_cc_busy == CC_IDLE) cc_scan_cb(NULL);
    cc_wifi_tick(NULL);
}

static void cc_back_cb(lv_event_t *e)
{
    (void)e;
    cc_page(false);
}

static void cc_build(void)
{
    s_cc_results = xQueueCreate(1, sizeof(cc_result_t));
    s_cc_panel = cc_surface(lv_layer_top(), 0, CC_CLOSED_Y, UI_H_RES, CC_HEIGHT, 0x101723);
    lv_obj_set_style_bg_opa(s_cc_panel, LV_OPA_90, 0);
    lv_obj_set_clickable(s_cc_panel, true); /* block touches from reaching the player */
    lv_obj_set_hidden(s_cc_panel, true);
    s_cc_quick = cc_surface(s_cc_panel, 0, 0, UI_H_RES, 384, 0);
    s_cc_detail = cc_surface(s_cc_panel, 0, 0, UI_H_RES, 384, 0);
    lv_obj_set_style_bg_opa(s_cc_quick, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(s_cc_detail, LV_OPA_TRANSP, 0);
    lv_obj_t *heading = cc_label(s_cc_quick, "控制中心", 48, 30, 0xF5F7FF);
    lv_obj_set_style_text_font(heading, &lyrics_font_40, 0);
    cc_label(s_cc_quick, "网络与显示", 50, 306, 0x9FB6D4);
    s_cc_wifi_card = cc_surface(s_cc_quick, 48, 116, 438, 174, 0x1D293C);
    lv_obj_set_clickable(s_cc_wifi_card, true);
    lv_obj_set_style_bg_color(s_cc_wifi_card, lv_color_hex(0x2A3C57), LV_STATE_PRESSED);
    lv_obj_add_event_cb(s_cc_wifi_card, cc_wifi_cb, LV_EVENT_CLICKED, NULL);
    cc_label(s_cc_wifi_card, "Wi-Fi", 24, 23, 0xF5F7FF);
    lv_obj_t *wifi_arrow = cc_label(s_cc_wifi_card, LV_SYMBOL_RIGHT, 377, 29, 0xCCD7EC);
    lv_obj_set_style_text_font(wifi_arrow, &lv_font_montserrat_28, 0);
    s_cc_wifi_status = cc_label(s_cc_wifi_card, "未连接", 24, 91, 0xC3D0E7);
    lv_obj_set_width(s_cc_wifi_status, 378);
    lv_label_set_long_mode(s_cc_wifi_status, LV_LABEL_LONG_DOT);
    lv_obj_t *brightness = cc_surface(s_cc_quick, 510, 116, 722, 174, 0x1D293C);
    cc_label(brightness, "亮度", 24, 23, 0xF5F7FF);
    s_cc_percent = cc_label(brightness, "", 608, 23, 0xC3D0E7);
    s_cc_slider = lv_slider_create(brightness);
    lv_obj_set_pos(s_cc_slider, 36, 100);
    lv_obj_set_size(s_cc_slider, 650, 30);
    lv_slider_set_range(s_cc_slider, 20, 100);
    int pct = (s_brightness * 100 + 127) / 255;
    lv_slider_set_value(s_cc_slider, pct, LV_ANIM_OFF);
    lv_label_set_text_fmt(s_cc_percent, "%d%%", pct);
    lv_obj_add_event_cb(s_cc_slider, cc_brightness_cb, LV_EVENT_VALUE_CHANGED, NULL);
    cc_button(s_cc_quick, "设置", 990, 26, 110, settings_entry_cb);
    cc_button(s_cc_quick, "电源", 1112, 26, 110, power_menu_open_cb);

    cc_button(s_cc_detail, "返回", 40, 17, 102, cc_back_cb);
    cc_label(s_cc_detail, "Wi-Fi", 170, 24, 0xF5F7FF);
    s_cc_info = cc_label(s_cc_detail, "未连接", 330, 24, 0xC3D0E7);
    s_cc_scan_button = cc_button(s_cc_detail, "重新扫描", 1070, 17, 170, cc_scan_cb);
    cc_label(s_cc_detail, "可用网络", 52, 68, 0xB5D8FF);
    s_cc_list = cc_surface(s_cc_detail, 40, 100, 550, 294, 0x192336);
    lv_obj_set_scrollable(s_cc_list, true);
    lv_obj_set_scroll_dir(s_cc_list, LV_DIR_VER);
    lv_obj_set_style_pad_all(s_cc_list, 10, 0);
    lv_obj_set_style_pad_row(s_cc_list, 6, 0);
    lv_obj_set_flex_flow(s_cc_list, LV_FLEX_FLOW_COLUMN);
    cc_surface(s_cc_detail, 610, 68, 630, 136, 0x192336);
    s_cc_selected = cc_label(s_cc_detail, "请选择网络", 628, 74, 0xF5F7FF);
    lv_obj_set_width(s_cc_selected, 600);
    lv_label_set_long_mode(s_cc_selected, LV_LABEL_LONG_DOT);
    s_cc_pwd = lv_textarea_create(s_cc_detail);
    lv_obj_set_pos(s_cc_pwd, 628, 112);
    lv_obj_set_size(s_cc_pwd, 346, 47);
    lv_obj_set_style_bg_color(s_cc_pwd, lv_color_hex(0x0E192A), 0);
    lv_obj_set_style_text_color(s_cc_pwd, lv_color_hex(0xF1F5FC), 0);
    lv_obj_set_style_text_color(s_cc_pwd, lv_color_hex(0x92ABC9), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_border_color(s_cc_pwd, lv_color_hex(0x698CB9), LV_STATE_FOCUSED);
    lv_obj_set_style_text_font(s_cc_pwd, &lyrics_font_24, 0);
    lv_textarea_set_one_line(s_cc_pwd, true);
    lv_textarea_set_password_mode(s_cc_pwd, true);
    lv_textarea_set_placeholder_text(s_cc_pwd, "输入 Wi-Fi 密码");
    lv_obj_add_event_cb(s_cc_pwd, cc_pwd_cb, LV_EVENT_CLICKED, NULL);
    s_cc_edit_button = cc_button(s_cc_detail, "键盘", 984, 112, 98, cc_pwd_cb);
    s_cc_connect_button = cc_button(s_cc_detail, "连接", 1092, 112, 130, cc_connect_cb);
    lv_obj_set_style_bg_color(s_cc_connect_button, lv_color_hex(0x345A87), 0);
    s_cc_result = cc_label(s_cc_detail, "", 628, 164, 0xC3D0E7);
    s_cc_key_backdrop = cc_surface(s_cc_detail, 40, 216, 1200, 163, 0x101B2C);
    s_cc_keyboard = lv_keyboard_create(s_cc_key_backdrop);
    lv_obj_set_size(s_cc_keyboard, 1190, 157);
    lv_obj_center(s_cc_keyboard);
    lv_obj_set_style_bg_color(s_cc_keyboard, lv_color_hex(0x101B2C), 0);
    lv_obj_set_style_bg_color(s_cc_keyboard, lv_color_hex(0x283C57), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_cc_keyboard, lv_color_hex(0x476A95), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(s_cc_keyboard, lv_color_hex(0xF1F5FC), LV_PART_ITEMS);
    lv_obj_set_style_text_font(s_cc_keyboard, &lv_font_montserrat_28, LV_PART_ITEMS);
    lv_obj_add_event_cb(s_cc_keyboard, cc_keyboard_done_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_cc_keyboard, cc_keyboard_done_cb, LV_EVENT_CANCEL, NULL);

    lv_obj_t *handle = cc_surface(s_cc_panel, 396, 384, 488, 48, 0);
    lv_obj_set_style_bg_opa(handle, LV_OPA_TRANSP, 0);
    lv_obj_set_clickable(handle, true);
    lv_obj_add_flag(handle, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_t *pill = cc_surface(handle, 179, 21, 130, 5, 0xCBD3E2);
    lv_obj_set_style_radius(pill, 3, 0);
    lv_obj_add_event_cb(handle, cc_drag_start_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(handle, cc_drag_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(handle, cc_drag_end_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(handle, cc_drag_end_cb, LV_EVENT_PRESS_LOST, NULL);
    cc_page(false);
    lv_timer_create(cc_wifi_tick, 160, NULL);
}

static void sntp_task(void *arg)
{
    (void)arg;
    static const char *servers[] = { "cn.pool.ntp.org", "ntp.aliyun.com", "pool.ntp.org" };
    for (int i = 0; i < 3; i++) {
        esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(servers[i]);
        esp_err_t err = esp_netif_sntp_init(&cfg);
        ESP_LOGI(TAG, "sntp %s: %s", servers[i], esp_err_to_name(err));
        for (int w = 0; w < 20; w++) {
            vTaskDelay(pdMS_TO_TICKS(500));
            if (time(NULL) > 1600000000) {
                ESP_LOGI(TAG, "sntp synced, epoch=%ld", (long)time(NULL));
                vTaskDelete(NULL);
            }
        }
        esp_netif_sntp_deinit();
    }
    ESP_LOGW(TAG, "sntp failed");
    s_sntp_failed = true;
    vTaskDelete(NULL);
}

static void status_bar_timer_cb(lv_timer_t *t)
{
    (void)t;
    time_t now = time(NULL);
    if (now > 1600000000) {
        struct tm tm_now;
        localtime_r(&now, &tm_now);
        lv_label_set_text_fmt(s_time_label, "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
    }
    wifi_level_refresh();
    if (!s_sntp_started && wifi_manager_connected()) {
        s_sntp_started = true;
        xTaskCreate(sntp_task, "sntp", 4096, NULL, 2, NULL);
    }
}

static void send_player_action(const char *command)
{
    bool sent = net_lyrics_send(command);
    s_command_pending = sent;
    s_command_tick = lv_tick_get();
    lv_label_set_text(s_track_status, sent ? "等待播放器响应" : "播放器未连接");
}

static void cmd_prev_cb(lv_event_t *e)
{
    (void)e;
    send_player_action("{\"type\":\"cmd\",\"action\":\"prev\"}");
}

static void cmd_play_cb(lv_event_t *e)
{
    (void)e;
    send_player_action("{\"type\":\"cmd\",\"action\":\"toggle\"}");
}

static void cmd_next_cb(lv_event_t *e)
{
    (void)e;
    send_player_action("{\"type\":\"cmd\",\"action\":\"next\"}");
}

static void seek_event_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (s_state_dur <= 0) return;
    if (code == LV_EVENT_PRESSED) {
        s_seeking = true;
        return;
    }
    if (code == LV_EVENT_VALUE_CHANGED) {
        if (s_seek_set) return;
        s_seeking = true;
        int v = lv_slider_get_value(obj);
        int ms = (int)((int64_t)v * s_state_dur);
        int sec = ms / 1000;
        lv_label_set_text_fmt(s_time_pos, "%02d:%02d   /   %02d:%02d",
                              sec / 60, sec % 60, s_state_dur / 60, s_state_dur % 60);
        return;
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (!s_seeking) return;
        s_seeking = false;
        int v = lv_slider_get_value(obj);
        int ms = (int)((int64_t)v * s_state_dur);
        if (ms < 0) ms = 0;
        s_state_pos = ms;
        s_state_tick = lv_tick_get();
        char cmd[96];
        snprintf(cmd, sizeof(cmd), "{\"type\":\"cmd\",\"action\":\"seek\",\"pos\":%d.%03d}", ms / 1000, ms % 1000);
        send_player_action(cmd);
    }
}

/* Keep centers subpixel so slow movement does not jump a texture pixel. */
static unsigned bubble_axis(int pixel, float center, int radius)
{
    float d = ((float)pixel - center) / (float)radius;
    float dist = d * d * 256.0f;
    return dist < 256.0f ? (unsigned)dist : 256;
}

static void render_bg(void)
{
    if (!s_bg_buf) return;
    uint64_t now = (uint64_t)esp_timer_get_time() / 1000U;
    const float turn = 6.2831853f;
    float a = (now % 120000U) * (turn / 120000.0f);
    float b = (now % 145000U) * (turn / 145000.0f);
    float c = (now % 105000U) * (turn / 105000.0f);
    float cx[3] = {36 + 30 * sinf(a), 117 + 46 * cosf(b), 83 + 61 * sinf(c)};
    float cy[3] = {19 + 16 * cosf(a), 45 + 17 * sinf(b), 6 + 12 * cosf(c)};
    const int rx[3] = {32, 42, 26};
    const int ry[3] = {30, 38, 24};
    uint16_t dx[3][GLOW_W];
    unsigned colors[3][3];
    for (int k = 0; k < 3; k++) {
        for (int x = 0; x < GLOW_W; x++) dx[k][x] = (uint16_t)bubble_axis(x, cx[k], rx[k]);
        for (int ch = 0; ch < 3; ch++) colors[k][ch] = (s_pal[k] >> (ch * 8)) & 255;
    }

    /* Dim center and broad, blurred shoulder, tapered to zero at the edge. */
    uint8_t weights[3][257];
    for (int i = 0; i <= 256; i++) {
        int body = 256 - i;
        int shoulder = 128 - abs(i - 117);
        if (shoulder < 0) shoulder = 0;
        unsigned shape = (unsigned)((body * body * 44 >> 16) + (shoulder * shoulder * 198 >> 14));
        for (int k = 0; k < 3; k++) weights[k][i] = (uint8_t)(shape * (k == 2 ? 155 : 205) >> 8);
    }
    /* Group dirty samples into horizontal bands; include the bilinear halo. */
    enum { BAND_ROWS = 10, BANDS = (GLOW_H + BAND_ROWS - 1) / BAND_ROWS };
    int min_x[BANDS], max_x[BANDS];
    for (int i = 0; i < BANDS; i++) { min_x[i] = GLOW_W; max_x[i] = -1; }
    uint8_t *out = s_bg_buf;
    for (int y = 0; y < GLOW_H; y++) {
        unsigned dy[3];
        for (int k = 0; k < 3; k++) dy[k] = bubble_axis(y, cy[k], ry[k]);
        int shade_y = 23 - abs(y - 29);
        for (int x = 0; x < GLOW_W; x++) {
            unsigned w[3];
            for (int k = 0; k < 3; k++) {
                unsigned d = dx[k][x] + dy[k];
                w[k] = weights[k][d < 256 ? d : 256];
            }
            /* Keep contrast in the lyric area without drawing a rectangle. */
            int shade_x = 62 - abs(x - 101);
            unsigned gain = 256;
            if (shade_x > 0 && shade_y > 0) gain -= (unsigned)(shade_x * shade_y / 7);
            unsigned ch[3];
            for (int c = 0; c < 3; c++) {
                unsigned v = 2 + ((w[0] * colors[0][c] + w[1] * colors[1][c] +
                                   w[2] * colors[2][c]) * gain >> 16);
                ch[c] = v > 255 ? 255 : v;
            }
            uint16_t px = (uint16_t)(((ch[0] >> 3) << 11) | ((ch[1] >> 2) << 5) | (ch[2] >> 3));
            bool changed = out[0] != (uint8_t)(px & 0xFF) || out[1] != (uint8_t)(px >> 8);
            out[0] = (uint8_t)(px & 0xFF);
            out[1] = (uint8_t)(px >> 8);
            out += 2;
            if (changed) {
                int band = y / BAND_ROWS;
                if (x < min_x[band]) min_x[band] = x;
                if (x > max_x[band]) max_x[band] = x;
            }
        }
    }
    lv_area_t origin;
    lv_obj_get_coords(s_bg_img, &origin);
    lv_point_t pivot;
    lv_image_get_pivot(s_bg_img, &pivot);
    int left = origin.x1 - pivot.x * 7;
    int top = origin.y1 - pivot.y * 7;
    for (int i = 0; i < BANDS; i++) {
        if (max_x[i] < 0) continue;
        lv_area_t dirty = {left + (min_x[i] - 1) * 8, top + (i * BAND_ROWS - 1) * 8,
                           left + (max_x[i] + 2) * 8 - 1, top + ((i + 1) * BAND_ROWS + 1) * 8 - 1};
        lv_obj_invalidate_area(lv_screen_active(), &dirty);
    }
}

static void fluid_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (lv_screen_active() == s_scr_main && !s_cc_tracking && s_cc_y == CC_CLOSED_Y) {
        render_bg();
    }
}

static lv_obj_t *player_label(lv_obj_t *parent, const char *text,
                              const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static void player_button(lv_obj_t *parent, const char *icon, int x,
                               bool primary, lv_event_cb_t click)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_size(button, primary ? 68 : 58, 52);
    lv_obj_align(button, LV_ALIGN_TOP_MID, x, 304);
    lv_obj_set_style_radius(button, 26, 0);
    lv_obj_set_style_transform_width(button, -3, LV_STATE_PRESSED);
    lv_obj_set_style_transform_height(button, -3, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(button, lv_color_hex(primary ? 0xE5EDFF : 0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(button, primary ? LV_OPA_COVER : LV_OPA_10, 0);
    lv_obj_set_style_bg_opa(button, primary ? LV_OPA_80 : LV_OPA_30, LV_STATE_PRESSED);
    lv_obj_add_event_cb(button, click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = player_label(button, icon, &lv_font_montserrat_20,
                                   primary ? 0x152035 : 0xEDF2FF);
    lv_obj_center(label);
    if (primary) {
        s_play_button = button;
        s_play_label = label;
    }
}

static void lyric_row_move(void *obj, int32_t y)
{
    lv_obj_set_y(obj, y);
}

static void lyric_place_row(lv_obj_t *box, int y, bool animate)
{
    lv_anim_delete(box, lyric_row_move);
    int from = lv_obj_get_y(box);
    if (!animate || from == y) {
        lv_obj_set_y(box, y);
        return;
    }
    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, box);
    lv_anim_set_values(&anim, from, y);
    lv_anim_set_duration(&anim, 260);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&anim, lyric_row_move);
    lv_anim_start(&anim);
}

static bool lrc_active(void)
{
    return s_lrc_count > 0 && s_lrc_track == s_track;
}

static void lrc_update(int64_t pos_ms, bool snap)
{
    bool active = lrc_active();
    if (lv_obj_has_flag(s_lyric_idle, LV_OBJ_FLAG_HIDDEN) != active) lv_obj_set_hidden(s_lyric_idle, active);
    if (!active) {
        if (s_lrc_index == -2 && !snap) return;
        for (int i = 0; i < LYRIC_ROWS; i++) {
            lyric_place_row(s_rows[i].box, 0, false);
            lv_obj_set_hidden(s_rows[i].box, true);
            s_rows[i].index = -1;
        }
        s_lrc_index = -2;
        return;
    }
    int lo = 0, hi = s_lrc_count;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (s_lrc[mid].t <= pos_ms) lo = mid + 1;
        else hi = mid;
    }
    int idx = lo - 1;
    if (!snap && idx == s_lrc_index) return;
    bool animate = !snap && s_lrc_index >= -1 && abs(idx - s_lrc_index) == 1;
    int previous = s_lrc_index;
    int anchor_y = animate && previous >= 0 ? lv_obj_get_y(s_rows[previous % LYRIC_ROWS].box) : LYRIC_VIEW_H / 2;
    s_lrc_index = idx;
    int first = idx > 2 ? idx - 3 : 0;
    int end = idx + 4 < s_lrc_count ? idx + 4 : s_lrc_count;
    for (int i = 0; i < LYRIC_ROWS; i++) {
        int n = s_rows[i].index;
        if (n < first || n >= end) {
            lv_anim_delete(s_rows[i].box, lyric_row_move);
            lv_obj_set_hidden(s_rows[i].box, true);
            s_rows[i].index = -1;
        }
    }
    for (int n = first; n < end; n++) {
        int slot = n % LYRIC_ROWS;
        bool entering = s_rows[slot].index != n;
        s_rows[slot].index = n;
        lv_obj_t *text = s_rows[slot].text, *trans = s_rows[slot].trans;
        bool focus = n == idx;
        const lv_font_t *font = focus ? &lyrics_font_40 : &lyrics_font_24;
        uint32_t color = focus ? 0xFCFAFF : abs(n - idx) == 1 ? 0xA9B7CB : 0x65738C;
        if (entering || snap) {
            lv_label_set_text(text, s_lrc[n].text);
            lv_label_set_text(trans, s_lrc[n].trans);
        }
        lv_obj_set_style_text_font(text, font, 0);
        lv_obj_set_style_max_height(text, focus ? font->line_height * 2 + 4 : font->line_height, 0);
        lv_obj_set_style_text_color(text, lv_color_hex(color), 0);
        lv_obj_set_hidden(trans, !focus || !s_lrc[n].trans[0]);
        lv_obj_set_hidden(s_rows[slot].box, false);
        lv_obj_update_layout(s_rows[slot].box);
    }
    int focus_y = LYRIC_VIEW_H / 2;
    if (idx >= 0) focus_y -= lv_obj_get_height(s_rows[idx % LYRIC_ROWS].box) / 2;
    int target[LYRIC_ROWS];
    for (int n = idx, y = focus_y; n >= first; n--) {
        lv_obj_t *box = s_rows[n % LYRIC_ROWS].box;
        if (n != idx) y -= lv_obj_get_height(box) + 17;
        target[n - first] = y;
    }
    int y = idx < 0 ? LYRIC_VIEW_H / 2 : focus_y + lv_obj_get_height(s_rows[idx % LYRIC_ROWS].box) + 22;
    for (int n = idx + 1; n < end; n++) {
        target[n - first] = y;
        y += lv_obj_get_height(s_rows[n % LYRIC_ROWS].box) + 17;
    }
    /* Start all rows with the new spacing and the same displacement so
     * the old focus and the freshly expanded bilingual row never overlap. */
    int delta = animate && previous >= first && previous < end ? anchor_y - target[previous - first] : 0;
    for (int n = first; n < end; n++) {
        lv_obj_t *box = s_rows[n % LYRIC_ROWS].box;
        if (delta) {
            lv_obj_set_y(box, target[n - first] + delta);
            lv_obj_update_layout(box);
        }
        lyric_place_row(box, target[n - first], delta != 0);
    }
}

static void progress_timer_cb(lv_timer_t *t);

static lv_obj_t *s2_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                          uint32_t color, int x, int y, int width)
{
    lv_obj_t *label = player_label(parent, text, font, color);
    lv_obj_set_pos(label, x, y);
    if (width > 0) {
        lv_obj_set_width(label, width);
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    }
    return label;
}

static lv_obj_t *s2_plate(lv_obj_t *root, int x, int y, int w, int h, int radius,
                          uint32_t color, lv_opa_t opacity)
{
    lv_obj_t *obj = cc_surface(root, x, y, w, h, color);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_bg_opa(obj, opacity, 0);
    return obj;
}

/* Small baked background; movement and rendering never depend on a timer. */
static void s2_make_background(void)
{
    enum { W = 320, H = 113 };
    static lv_image_dsc_t dsc;
    uint16_t *pixels = heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
    if (!pixels) return;
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float u = x / (float)(W - 1), v = y / (float)(H - 1);
            float dx = u - .75f, dy = v - .22f;
            float light = fmaxf(0, 1 - 4 * dx * dx - 2 * dy * dy);
            float band = 1 - fabsf(v - (.81f - .43f * u + .12f * u * u)) * 4;
            band = fmaxf(0, band);
            light *= light; band *= band;
            unsigned r = (unsigned)(8 + 34 * light + 24 * band);
            unsigned g = (unsigned)(15 + 16 * light + 36 * band);
            unsigned b = (unsigned)(27 + 52 * light + 49 * band);
            pixels[y * W + x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
    dsc = (lv_image_dsc_t){ .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                                      .w = W, .h = H, .stride = W * 2 },
                            .data = (uint8_t *)pixels, .data_size = W * H * 2 };
    lv_image_set_src(s2_default, &dsc);
    lv_image_set_pivot(s2_default, 0, 0);
    lv_image_set_scale(s2_default, 1024);
}

static void marquee_set(marquee_t *m, const char *text)
{
    if (!m->label) return;
    if (m->text_w > 0 && !strcmp(lv_label_get_text(m->label), text)) return;
    lv_label_set_text(m->label, text);
    lv_label_set_long_mode(m->label, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(m->label, LV_SIZE_CONTENT);
    lv_obj_set_x(m->label, 0);
    lv_obj_update_layout(m->label);
    m->text_w = lv_obj_get_width(m->label);
    m->off = 0;
    m->dir = 0;
    m->prev = 0;
    m->next = lv_tick_get() + 1200;
    if (m->text_w <= m->box_w) {
        lv_obj_set_width(m->label, m->box_w);
        lv_obj_set_style_text_align(m->label, LV_TEXT_ALIGN_CENTER, 0);
    } else {
        lv_obj_set_style_text_align(m->label, LV_TEXT_ALIGN_LEFT, 0);
    }
}

static void marquee_tick(marquee_t *m, int speed)
{
    if (!m->label || m->text_w <= m->box_w) return;
    uint32_t now = lv_tick_get();
    if ((int32_t)(now - m->next) < 0) return;
    uint32_t dt = (m->prev && now - m->prev <= 150) ? now - m->prev : 16;
    m->prev = now;
    int max = m->text_w - m->box_w;
    int step = (int)(dt * speed / 1000);
    if (step < 1) step = 1;
    if (m->dir == 0) {
        m->dir = 1;
        m->next = now;
    } else if (m->dir == 1) {
        m->off += step;
        if (m->off >= max) {
            m->off = max;
            m->dir = 2;
            m->next = now + 600;
        }
    } else {
        m->off -= step;
        if (m->off <= 0) {
            m->off = 0;
            m->dir = 0;
            m->next = now + 1500;
        }
    }
    lv_obj_set_x(m->label, -m->off);
}

static void title_marquee_timer(lv_timer_t *t)
{
    (void)t;
    marquee_tick(&s_mq_title, 40);
    marquee_tick(&s_mq_note, 36);
}

static void second_media_update(void)
{
    if (!s2_line || lv_screen_active() != s_scr2) return;
    const char *text = "", *trans = "";
    if (lrc_active()) {
        if (s_lrc_index >= 0 && s_lrc_index < s_lrc_count) {
            text = s_lrc[s_lrc_index].text;
            trans = s_lrc[s_lrc_index].trans;
        }
    } else {
        text = lv_label_get_text(s_lyric_label);
        trans = lv_obj_has_flag(s_trans_label, LV_OBJ_FLAG_HIDDEN) ? "" : lv_label_get_text(s_trans_label);
        if (!strcmp(text, "等待歌词") || !strcmp(text, "…")) text = "";
    }
    const char *title = lv_label_get_text(s_track_title);
    if (title[0]) marquee_set(&s_mq_title, title);
    cc_set_text(s2_line, text[0] ? text : s_state_dur > 0 ? title : "等待播放");
    cc_set_text(s2_trans, text[0] ? trans : s_state_dur > 0 ? "等待歌词" : "播放后在这里显示歌词");
    marquee_set(&s_mq_note, title[0] && strcmp(title, "GD 音乐台") ? title : s_state_dur > 0 ? (s_playing ? "正在播放" : "已暂停") : "音乐");
}

static void s2_weather_draw(int code, const char *city, const char *temp, const char *condition,
                            const char *high, const char *low, const wday_t *days, int ndays)
{
    bool known = strcmp(temp, "--") != 0 && temp[0];
    cc_set_text(s2_city, known ? city : "天气");
    cc_set_text(s2_temp, known ? temp : "—");
    cc_set_text(s2_text, known ? condition : "暂无实况");
    char buf[80];
    if (!known) snprintf(buf, sizeof(buf), "在电脑端配置心知天气");
    else if (!strcmp(high, "--") || !strcmp(low, "--")) snprintf(buf, sizeof(buf), "今日高低温暂无");
    else snprintf(buf, sizeof(buf), "最高 %s°   最低 %s°", high, low);
    cc_set_text(s2_range, buf);
    if (!known) code = -1;
    bool sunny = code >= 0 && code <= 3;
    bool rain = (code >= 9 && code <= 20) || (code >= 26 && code <= 30);
    bool snow = (code >= 21 && code <= 25) || (code >= 31 && code <= 34);
    bool thunder = code == 11 || code == 12 || code == 13;
    bool fog = code >= 35;
    bool cloudy = (code >= 4 && code <= 8) || rain || snow || thunder || fog || code == 1 || code == 3;
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    bool night = tm_now.tm_hour < 6 || tm_now.tm_hour >= 18;
    lv_obj_set_hidden(s2_sun, !(sunny && !night));
    lv_obj_set_hidden(s2_moon, !(sunny && night));
    lv_obj_set_hidden(s2_moon_cut, !(sunny && night));
    for (int i = 0; i < 3; ++i) {
        lv_obj_set_hidden(s2_cloud[i], !cloudy);
        lv_obj_set_hidden(s2_rain[i], !(rain || snow));
        lv_obj_set_size(s2_rain[i], snow ? 7 : 4, snow ? 7 : 12);
        lv_obj_set_style_bg_color(s2_rain[i], lv_color_hex(snow ? 0xE5F6FF : 0x88C9FF), 0);
        lv_obj_set_hidden(s2_fog[i], !fog);
    }
    lv_obj_set_hidden(s2_bolt, !thunder);
    lv_obj_set_style_bg_color(s2_sun, lv_color_hex(night ? 0xAEC7FF : 0xFFCE85), 0);
    for (int i = 0; i < 3; ++i) {
        if (!s2_fc_date[i]) continue;
        if (days && i < ndays) {
            if (i == 0) snprintf(buf, sizeof(buf), "%s  今天", days[i].date);
            else snprintf(buf, sizeof(buf), "%s", days[i].date);
            cc_set_text(s2_fc_date[i], buf);
            cc_set_text(s2_fc_text[i], days[i].text);
            snprintf(buf, sizeof(buf), "%s° / %s°", days[i].low, days[i].high);
            cc_set_text(s2_fc_temp[i], buf);
            int c = days[i].code;
            bool fsun = c >= 0 && c <= 3;
            bool fcloud = c >= 4;
            bool frain = (c >= 9 && c <= 20) || (c >= 26 && c <= 30);
            bool fsnow = (c >= 21 && c <= 25) || (c >= 31 && c <= 34);
            lv_obj_set_hidden(s2_fc_sun[i], !fsun || c == 1 || c == 3);
            lv_obj_set_hidden(s2_fc_cloud[i], !fcloud && c != 1 && c != 3);
            lv_obj_set_hidden(s2_fc_drop[i], !(frain || fsnow));
            lv_obj_set_style_bg_color(s2_fc_drop[i], lv_color_hex(fsnow ? 0xEAF6FF : 0x88C9FF), 0);
        } else {
            cc_set_text(s2_fc_date[i], "");
            cc_set_text(s2_fc_text[i], "");
            cc_set_text(s2_fc_temp[i], "");
            lv_obj_set_hidden(s2_fc_sun[i], true);
            lv_obj_set_hidden(s2_fc_cloud[i], true);
            lv_obj_set_hidden(s2_fc_drop[i], true);
        }
    }
}

static void s2_weather_anim_cb(lv_timer_t *t)
{
    (void)t;
    if (!s2_weather_icon || lv_screen_active() != s_scr2) return;
    uint32_t ms = lv_tick_get();
    lv_obj_set_style_opa(s2_sun, 170 + (int)(85 * (1 + sinf(ms / 1200.0f)) / 2), 0);
    int cloud_dx = (int)(4 * sinf(ms / 1500.0f));
    for (int i = 0; i < 3; i++) lv_obj_set_x(s2_cloud[i], cloud_dx + (i == 0 ? 12 : i == 1 ? 20 : 35));
    bool snow = lv_obj_get_style_bg_color(s2_rain[0], 0).red > 200;
    for (int i = 0; i < 3; i++) {
        int drop = (int)((ms / 90 + i * 7) % 20);
        if (snow) lv_obj_set_pos(s2_rain[i], 22 + 13 * i + (int)(3 * sinf((ms + i * 300) / 400.0f)), 54 + drop / 2);
        else lv_obj_set_pos(s2_rain[i], 22 + 13 * i, 55 + drop);
    }
    lv_obj_set_style_opa(s2_bolt, (ms / 250) % 2 ? 255 : 60, 0);
    for (int i = 0; i < 3; i++) lv_obj_set_x(s2_fog[i], 14 + (int)(5 * sinf(ms / 900.0f + i * 0.8f)));
}

static uint32_t wall_sum(const uint8_t *data, size_t len)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

static void wall_save_task(void *arg)
{
    uint8_t *data = (uint8_t *)arg;
    if (!s_wall_part) s_wall_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "wall");
    if (s_wall_part && esp_partition_erase_range(s_wall_part, 0, s_wall_part->size) == ESP_OK) {
        wall_header_t header = { WALL_MAGIC, WALL_BYTES, wall_sum(data, WALL_BYTES), 0 };
        esp_err_t err = esp_partition_write(s_wall_part, 0, &header, sizeof(header));
        if (err == ESP_OK) err = esp_partition_write(s_wall_part, sizeof(header), data, WALL_BYTES);
        if (err == ESP_OK) ESP_LOGI(TAG, "wallpaper saved to flash");
        else ESP_LOGW(TAG, "wallpaper save failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGW(TAG, "wallpaper partition unavailable");
    }
    heap_caps_free(data);
    s_wall_saving = false;
    vTaskDelete(NULL);
}

static uint8_t *wall_store_load(void)
{
    if (!s_wall_part) s_wall_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "wall");
    if (!s_wall_part) return NULL;
    wall_header_t header;
    if (esp_partition_read(s_wall_part, 0, &header, sizeof(header)) != ESP_OK ||
        header.magic != WALL_MAGIC || header.bytes != WALL_BYTES) {
        const esp_partition_t *old = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, "factory");
        if (old && old->size >= 0x800000 + sizeof(header) + WALL_BYTES &&
            esp_partition_read(old, 0x800000, &header, sizeof(header)) == ESP_OK &&
            header.magic == WALL_MAGIC && header.bytes == WALL_BYTES) {
            uint8_t *mig = heap_caps_malloc(WALL_BYTES, MALLOC_CAP_SPIRAM);
            if (mig && esp_partition_read(old, 0x800000 + sizeof(header), mig, WALL_BYTES) == ESP_OK &&
                wall_sum(mig, WALL_BYTES) == header.sum) {
                esp_partition_erase_range(s_wall_part, 0, s_wall_part->size);
                esp_partition_write(s_wall_part, 0, &header, sizeof(header));
                esp_partition_write(s_wall_part, sizeof(header), mig, WALL_BYTES);
                ESP_LOGI(TAG, "wallpaper migrated to new partition");
                return mig;
            }
            if (mig) heap_caps_free(mig);
        }
        if (header.magic != WALL_MAGIC || header.bytes != WALL_BYTES) return NULL;
    }
    uint8_t *data = heap_caps_malloc(WALL_BYTES, MALLOC_CAP_SPIRAM);
    if (!data) return NULL;
    if (esp_partition_read(s_wall_part, sizeof(header), data, WALL_BYTES) != ESP_OK ||
        wall_sum(data, WALL_BYTES) != header.sum) {
        heap_caps_free(data);
        return NULL;
    }
    ESP_LOGI(TAG, "wallpaper restored from flash");
    return data;
}

static void wall_show(uint8_t *data, bool persist)
{
    if (!data || !s2_wall) return;
    s_wall_slot ^= 1;
    s2_wall_dsc[s_wall_slot] = (lv_image_dsc_t){
        .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                    .w = WALL_W, .h = WALL_H, .stride = WALL_W * 2 },
        .data = data, .data_size = WALL_BYTES,
    };
    lv_image_set_src(s2_wall, &s2_wall_dsc[s_wall_slot]);
    lv_image_set_pivot(s2_wall, 0, 0);
    lv_image_set_scale(s2_wall, 512);
    lv_obj_set_hidden(s2_default, true);
    lv_obj_set_hidden(s2_wall, false);
    if (s_wall_shown && s_wall_shown != data) heap_caps_free(s_wall_shown);
    s_wall_shown = data;
    if (persist && !s_wall_saving) {
        uint8_t *copy = heap_caps_malloc(WALL_BYTES, MALLOC_CAP_SPIRAM);
        if (copy) {
            memcpy(copy, data, WALL_BYTES);
            s_wall_saving = true;
            if (xTaskCreate(wall_save_task, "wall_save", 4096, copy, 2, NULL) != pdPASS) {
                s_wall_saving = false;
                heap_caps_free(copy);
            }
        }
    }
}

static void s2_say_set(const char *text)
{
    if (!s2_saying) return;
    lv_label_set_text(s2_saying, text);
    lv_obj_set_width(s2_saying, LV_SIZE_CONTENT);
    lv_obj_set_x(s2_saying, 0);
    lv_obj_update_layout(s2_saying);
    s2_say_width = lv_obj_get_width(s2_saying);
    s2_say_off = 0;
    s2_say_dir = 0;
    s2_say_prev = 0;
    s2_say_next = lv_tick_get() + 1500;
    lv_label_set_long_mode(s2_saying, LV_LABEL_LONG_CLIP);
    if (s2_say_width <= SAY_BOX_W) lv_obj_set_width(s2_saying, SAY_BOX_W);
}

static void s2_marquee_cb(lv_timer_t *t)
{
    (void)t;
    if (!s2_saying || s2_say_width <= SAY_BOX_W) return;
    uint32_t now = lv_tick_get();
    if ((int32_t)(now - s2_say_next) < 0) return;
    uint32_t dt = s2_say_prev ? now - s2_say_prev : 16;
    s2_say_prev = now;
    int max = s2_say_width - SAY_BOX_W;
    int step = (int)(dt * 46 / 1000);
    if (step < 1) step = 1;
    if (s2_say_dir == 0) {
        s2_say_dir = 1;
        s2_say_next = now;
    } else if (s2_say_dir == 1) {
        s2_say_off += step;
        if (s2_say_off >= max) {
            s2_say_off = max;
            s2_say_dir = 2;
            s2_say_next = now + 700;
        }
    } else {
        s2_say_off -= step;
        if (s2_say_off <= 0) {
            s2_say_off = 0;
            s2_say_dir = 0;
            s2_say_next = now + 1500;
        }
    }
    lv_obj_set_x(s2_saying, -s2_say_off);
}

static void second_apply_timer(lv_timer_t *t)
{
    (void)t;
    char city[sizeof(s_wx_city)], temp[sizeof(s_wx_temp)], desc[sizeof(s_wx_text)];
    char high[sizeof(s_wx_high)], low[sizeof(s_wx_low)], saying[sizeof(s_saying)];
    if (xSemaphoreTake(s_msg_mutex, 0) != pdTRUE) return;
    bool wx = s_wx_dirty, say = s_saying_dirty;
    int code = s_wx_code;
    if (wx) {
        memcpy(city, s_wx_city, sizeof(city)); memcpy(temp, s_wx_temp, sizeof(temp));
        memcpy(desc, s_wx_text, sizeof(desc)); memcpy(high, s_wx_high, sizeof(high));
        memcpy(low, s_wx_low, sizeof(low));
    }
    if (say) memcpy(saying, s_saying, sizeof(saying));
    wday_t days[3];
    int ndays = s_wx_day_count;
    memcpy(days, s_wx_days, sizeof(days));
    uint8_t *wall = s_wall_commit;
    s_wall_commit = NULL;
    s_wx_dirty = s_saying_dirty = false;
    xSemaphoreGive(s_msg_mutex);
    if (wx) s2_weather_draw(code, city, temp, desc, high, low, days, ndays);
    if (say) s2_say_set(saying[0] ? saying : "暂无一言");
    if (wall) wall_show(wall, true);
}

static void second_clock_cb(lv_timer_t *t)
{
    (void)t;
    time_t now = time(NULL);
    if (now < 1600000000) return;
    struct tm local;
    if (!localtime_r(&now, &local)) return;
    char buf[48];
    snprintf(buf, sizeof(buf), "%02d:%02d", local.tm_hour, local.tm_min);
    cc_set_text(s2_clock, buf);
    static const char *week[] = { "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六" };
    snprintf(buf, sizeof(buf), "%d月%d日   %s", local.tm_mon + 1, local.tm_mday, week[local.tm_wday]);
    cc_set_text(s2_date, buf);
}

static void s2_return_cb(lv_event_t *e)
{
    (void)e;
    if (lv_screen_active() == s_scr2) lv_screen_load_anim(s_scr_main, LV_SCR_LOAD_ANIM_MOVE_LEFT, 320, 0, false);
}

static void swipe_pressed_cb(lv_event_t *e)
{
    (void)e;
    if (s_cc_y != CC_CLOSED_Y) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_indev_get_point(indev, &s_swipe_start);
    s_swipe_track = s_swipe_start.y >= 46 || lv_screen_active() == s_scr2;
}

static void swipe_released_cb(lv_event_t *e)
{
    if (!s_swipe_track) return;
    s_swipe_track = false;
    if (lv_event_get_code(e) != LV_EVENT_RELEASED) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    int dx = p.x - s_swipe_start.x, dy = p.y - s_swipe_start.y;
    if (abs(dx) < 85 || abs(dx) < 2 * abs(dy)) return;
    if (dx > 0 && lv_screen_active() == s_scr_main) {
        second_clock_cb(NULL);
        lv_screen_load_anim(s_scr2, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 320, 0, false);
    } else if (dx < 0 && lv_screen_active() == s_scr2) {
        s2_return_cb(NULL);
    } else if (lv_screen_active() == s_scr3 && s_scr3) {
        lv_screen_load_anim(s_scr_main, dx > 0 ? LV_SCR_LOAD_ANIM_MOVE_RIGHT : LV_SCR_LOAD_ANIM_MOVE_LEFT, 300, 0, false);
    }
}

static void s2_loaded_cb(lv_event_t *e)
{
    (void)e;
    second_media_update();
}

static void create_second_screen(void)
{
    s_scr2 = lv_obj_create(NULL);
    lv_obj_remove_style_all(s_scr2);
    lv_obj_set_style_bg_color(s_scr2, lv_color_hex(0x111A29), 0);
    lv_obj_set_style_bg_opa(s_scr2, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr2, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_scr2, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);

    s2_default = lv_image_create(s_scr2);
    s2_make_background();
    s2_wall = lv_image_create(s_scr2);
    lv_obj_set_hidden(s2_wall, true);
    s2_plate(s_scr2, 0, 0, UI_H_RES, UI_V_RES, 0, 0x09101B, LV_OPA_20);

    lv_obj_t *clock = s2_plate(s_scr2, 758, 28, 486, 151, 24, 0x101A2A, LV_OPA_30);
    s2_label(clock, "桌面时钟", &lyrics_font_24, 0xB5D8FF, 24, 10, 0);
    s2_clock = s2_label(clock, "--:--", &lv_font_montserrat_48, 0xFFFFFF, 22, 34, 0);
    lv_obj_set_style_transform_scale(s2_clock, 380, 0);
    lv_obj_set_style_transform_pivot_x(s2_clock, 0, 0);
    lv_obj_set_style_transform_pivot_y(s2_clock, 0, 0);
    s2_date = s2_label(clock, "等待校时", &lyrics_font_24, 0xE2EBF9, 24, 100, 440);

    lv_obj_t *weather = s2_plate(s_scr2, 36, 28, 706, 292, 26, 0x132033, LV_OPA_40);
    s2_city = s2_label(weather, "天气", &lyrics_font_24, 0xD5E6FE, 24, 14, 300);
    s2_temp = s2_label(weather, "—", &lv_font_montserrat_48, 0xFFFFFF, 24, 42, 160);
    s2_text = s2_label(weather, "暂无实况", &lyrics_font_24, 0xE5EEF8, 190, 56, 230);
    s2_range = s2_label(weather, "在电脑端配置心知天气", &lyrics_font_24, 0xB0C4DF, 24, 108, 430);
    s2_label(weather, "°C", &lv_font_montserrat_14, 0xBCD1EA, 132, 52, 0);
    s2_weather_icon = s2_plate(weather, 605, 18, 75, 78, 18, 0x263B56, LV_OPA_COVER);
    s2_sun = s2_plate(s2_weather_icon, 20, 13, 34, 34, LV_RADIUS_CIRCLE, 0xFFCE85, LV_OPA_COVER);
    s2_cloud[0] = s2_plate(s2_weather_icon, 12, 35, 51, 20, LV_RADIUS_CIRCLE, 0xBDD5F8, LV_OPA_COVER);
    s2_cloud[1] = s2_plate(s2_weather_icon, 20, 27, 22, 22, LV_RADIUS_CIRCLE, 0xBDD5F8, LV_OPA_COVER);
    s2_cloud[2] = s2_plate(s2_weather_icon, 35, 22, 23, 25, LV_RADIUS_CIRCLE, 0xBDD5F8, LV_OPA_COVER);
    for (int i = 0; i < 3; ++i) s2_rain[i] = s2_plate(s2_weather_icon, 22 + 13 * i, 57, 4, 12, 4, 0x88C9FF, LV_OPA_COVER);
    s2_moon = s2_plate(s2_weather_icon, 23, 8, 30, 30, LV_RADIUS_CIRCLE, 0xE8EEFF, LV_OPA_COVER);
    s2_moon_cut = s2_plate(s2_weather_icon, 33, 3, 26, 26, LV_RADIUS_CIRCLE, 0x263B56, LV_OPA_COVER);
    lv_obj_add_flag(s2_moon, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s2_moon_cut, LV_OBJ_FLAG_HIDDEN);
    s2_bolt = lv_line_create(s2_weather_icon);
    s2_bolt_pts[0] = (lv_point_precise_t){ 42, 8 };
    s2_bolt_pts[1] = (lv_point_precise_t){ 29, 38 };
    s2_bolt_pts[2] = (lv_point_precise_t){ 41, 38 };
    s2_bolt_pts[3] = (lv_point_precise_t){ 31, 68 };
    lv_line_set_points(s2_bolt, s2_bolt_pts, 4);
    lv_obj_set_style_line_width(s2_bolt, 5, 0);
    lv_obj_set_style_line_color(s2_bolt, lv_color_hex(0xFFE08A), 0);
    lv_obj_add_flag(s2_bolt, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < 3; ++i) {
        s2_fog[i] = s2_plate(s2_weather_icon, 14, 28 + i * 16, i == 1 ? 44 : 38, 5, 3, 0xC7D9F2, LV_OPA_COVER);
        lv_obj_add_flag(s2_fog[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < 3; ++i) {
        int x = 24 + i * 224;
        s2_fc_date[i] = s2_label(weather, "", &lyrics_font_24, 0x9FB6D4, x, 152, 200);
        s2_fc_sun[i] = s2_plate(weather, x + 2, 188, 16, 16, LV_RADIUS_CIRCLE, 0xFFCE85, LV_OPA_COVER);
        s2_fc_cloud[i] = s2_plate(weather, x, 192, 26, 12, 6, 0xD5E3F8, LV_OPA_COVER);
        s2_fc_drop[i] = s2_plate(weather, x + 4, 204, 4, 8, 3, 0x88C9FF, LV_OPA_COVER);
        s2_fc_text[i] = s2_label(weather, "", &lyrics_font_24, 0xE5EEF8, x + 32, 182, 168);
        s2_fc_temp[i] = s2_label(weather, "", &lyrics_font_24, 0xD5E6FE, x, 220, 200);
        lv_obj_add_flag(s2_fc_sun[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s2_fc_cloud[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s2_fc_drop[i], LV_OBJ_FLAG_HIDDEN);
    }
    s2_weather_draw(-1, "", "--", "", "--", "--", NULL, 0);

    lv_obj_t *quote = s2_plate(s_scr2, 758, 195, 486, 125, 24, 0x132033, LV_OPA_40);
    s2_label(quote, "一言", &lyrics_font_24, 0xB5D8FF, 24, 14, 0);
    s2_say_box = s2_plate(quote, 24, 50, SAY_BOX_W, 30, 0, 0x000000, LV_OPA_TRANSP);
    lv_obj_clear_flag(s2_say_box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    s2_saying = s2_label(s2_say_box, "等待一言", &lyrics_font_24, 0xF1F5FB, 0, 0, 0);
    lv_obj_set_height(s2_saying, 30);
    s2_say_set("等待一言");

    lv_obj_t *strip = s2_plate(s_scr2, 36, 336, 1208, 88, 22, 0x101B2A, LV_OPA_50);
    lv_obj_t *art = s2_plate(strip, 15, 12, 64, 64, 12, 0x2B4260, LV_OPA_COVER);
    lv_obj_set_style_clip_corner(art, true, 0);
    lv_obj_center(s2_label(art, LV_SYMBOL_AUDIO, &lv_font_montserrat_28, 0xBEDCFF, 0, 0, 0));
    s2_cover = lv_image_create(art);
    lv_image_set_pivot(s2_cover, 0, 0);
    lv_image_set_scale(s2_cover, 103);
    lv_obj_set_hidden(s2_cover, true);
    s2_line = s2_label(strip, "等待播放", &lyrics_font_24, 0xF6F8FF, 98, 13, 917);
    s2_trans = s2_label(strip, "播放后在这里显示歌词", &lyrics_font_24, 0xB6CCE8, 98, 48, 917);
    lv_obj_t *note_box = s2_plate(strip, 1033, 25, 151, 34, 0, 0x000000, LV_OPA_TRANSP);
    lv_obj_clear_flag(note_box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    s2_note = s2_label(note_box, "音乐", &lyrics_font_24, 0xBCD6F5, 0, 2, 0);
    s_mq_note.label = s2_note;
    s_mq_note.box_w = 151;

    lv_obj_t *top = cc_surface(s_scr2, 0, 0, UI_H_RES, 52, 0);
    lv_obj_set_style_bg_opa(top, LV_OPA_TRANSP, 0);
    lv_obj_set_clickable(top, true);
    lv_obj_add_flag(top, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_add_event_cb(top, cc_drag_start_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(top, cc_drag_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(top, cc_drag_end_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(top, cc_drag_end_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_move_foreground(top);

    lv_obj_add_event_cb(s_scr2, swipe_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_scr2, swipe_released_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_scr2, swipe_released_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(s_scr2, s2_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
    lv_timer_create(second_clock_cb, 1000, NULL);
    lv_timer_create(second_apply_timer, 120, NULL);
    lv_timer_create(s2_marquee_cb, 40, NULL);
    lv_timer_create(title_marquee_timer, 40, NULL);
    lv_timer_create(s2_weather_anim_cb, 90, NULL);
    second_clock_cb(NULL);
    wall_show(wall_store_load(), false);
}

static void level_cal_cb(lv_event_t *e)
{
    (void)e;
    imu_calibrate();
    s_imu_cal_req = true;
    if (s_imu_hint) lv_label_set_text(s_imu_hint, "已校准，当前姿态设为水平");
}

static void level_open_cb(lv_event_t *e)
{
    (void)e;
    cc_animate_to(CC_CLOSED_Y);
    if (lv_screen_active() != s_scr3) lv_screen_load_anim(s_scr3, LV_SCR_LOAD_ANIM_MOVE_LEFT, 320, 0, false);
}

static void horizon_draw(float roll, float pitch)
{
    if (!s_horizon_buf) return;
    static bool horiz = false;
    static bool init = false;
    if (!init) { horiz = fabsf(roll) > fabsf(pitch); init = true; }
    if (fabsf(roll) > fabsf(pitch) + 3.0f) horiz = true;
    else if (fabsf(pitch) > fabsf(roll) + 3.0f) horiz = false;
    uint32_t top = horiz ? 0xFF6FA8 : 0x000000;
    uint32_t bot = horiz ? 0xFFD25F : 0xFFFFFF;
    int rt = (top >> 16) & 255, gt = (top >> 8) & 255, bt = top & 255;
    int rb = (bot >> 16) & 255, gb = (bot >> 8) & 255, bb = bot & 255;
    float slope = tanf(roll * 0.0174533f);
    float y0 = HORIZON_H * 0.5f + pitch * (HORIZON_H * 0.5f) / 35.0f;
    for (int x = 0; x < HORIZON_W; x++) {
        float line = y0 + (x - HORIZON_W * 0.5f) * slope;
        uint16_t *row = s_horizon_buf + x;
        for (int y = 0; y < HORIZON_H; y++) {
            float d = (float)y - line;
            int t = (int)((d + 1.0f) * 127.5f);
            if (t < 0) t = 0;
            if (t > 255) t = 255;
            int r = rt + ((rb - rt) * t >> 8);
            int g = gt + ((gb - gt) * t >> 8);
            int bl = bt + ((bb - bt) * t >> 8);
            *row = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (bl >> 3));
            row += HORIZON_W;
        }
    }
    lv_obj_invalidate(s_horizon_img);
}

static void create_level_screen(void)
{
    s_scr3 = lv_obj_create(NULL);
    lv_obj_remove_style_all(s_scr3);
    lv_obj_set_style_bg_color(s_scr3, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_scr3, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr3, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_scr3, LV_OBJ_FLAG_CLICKABLE);
    s_horizon_buf = heap_caps_malloc(HORIZON_W * HORIZON_H * 2, MALLOC_CAP_SPIRAM);
    if (s_horizon_buf) {
        s_horizon_dsc = (lv_image_dsc_t){
            .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                        .w = HORIZON_W, .h = HORIZON_H, .stride = HORIZON_W * 2 },
            .data = (const uint8_t *)s_horizon_buf, .data_size = HORIZON_W * HORIZON_H * 2,
        };
        s_horizon_img = lv_image_create(s_scr3);
        lv_image_set_src(s_horizon_img, &s_horizon_dsc);
        lv_image_set_pivot(s_horizon_img, 0, 0);
        lv_image_set_scale(s_horizon_img, 1024);
        lv_obj_set_pos(s_horizon_img, 0, 0);
        lv_obj_clear_flag(s_horizon_img, LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_t *pill = s2_plate(s_scr3, 490, 182, 300, 88, 44, 0x000000, LV_OPA_40);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE);
    s_level_deg = s2_label(pill, "0.0°", &lyrics_font_40, 0xFFFFFF, 0, 20, 300);
    lv_obj_set_style_text_align(s_level_deg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *hint = s2_plate(s_scr3, 440, 396, 400, 38, 19, 0x000000, LV_OPA_40);
    lv_obj_clear_flag(hint, LV_OBJ_FLAG_CLICKABLE);
    s_imu_hint = s2_label(hint, "点击校准 · 左右滑动返回", &lyrics_font_24, 0xFFFFFF, 0, 4, 400);
    lv_obj_set_style_text_align(s_imu_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_event_cb(s_scr3, level_cal_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_scr3, swipe_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_scr3, swipe_released_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_scr3, swipe_released_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_timer_create(imu_ui_timer_cb, 50, NULL);
}

static void imu_ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    imu_data_t imu;
    imu_get(&imu);
    if (!imu.valid) return;
    if (s_screen_off && imu.rel_magnitude > 0.22f) {
        s_screen_off = false;
        backlight_set_percent(LCD_BL_DUTY_PERCENT);
    }
    if (lv_screen_active() == s_scr3 && s_level_deg) {
        static float ref_roll, ref_pitch;
        float roll = atan2f(imu.ay, imu.az) * 57.29578f;
        float pitch = atan2f(-imu.ax, sqrtf(imu.ay * imu.ay + imu.az * imu.az)) * 57.29578f;
        if (s_imu_cal_req) {
            ref_roll = roll;
            ref_pitch = pitch;
            s_imu_cal_req = false;
        }
        float dx = roll - ref_roll, dy = pitch - ref_pitch;
        horizon_draw(dx, dy);
        bool level = fabsf(dx) < 0.5f && fabsf(dy) < 0.5f;
        char buf[24];
        snprintf(buf, sizeof(buf), "%+.1f°", fabsf(dx) >= fabsf(dy) ? dx : dy);
        lv_label_set_text(s_level_deg, level ? "水平" : buf);
        lv_obj_set_style_text_color(s_level_deg, lv_color_hex(level ? 0x35D07F : 0xFFFFFF), 0);
    }
}

static void battery_apply(void)
{
    battery_state_t st;
    battery_read(&st);
    if (!battery_available() || st.millivolts < 0) {
        if (s_sb_batt) lv_label_set_text(s_sb_batt, "—%");
        if (s_batt_card) lv_label_set_text(s_batt_card, "未检测到电量计");
        return;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "%d%%", st.percent);
    if (s_sb_batt) {
        lv_label_set_text(s_sb_batt, buf);
        lv_obj_set_style_text_color(s_sb_batt,
            lv_color_hex(st.percent <= 15 ? 0xFF8A8A : st.charging ? 0x9FE6B0 : 0x9FB6D4), 0);
    }
    if (s_batt_fill) {
        int w = 34 * st.percent / 100;
        if (w < 3) w = 3;
        lv_obj_set_width(s_batt_fill, w);
        lv_obj_set_style_bg_color(s_batt_fill,
            lv_color_hex(st.percent <= 15 ? 0xFF8A8A : st.charging ? 0x9FE6B0 : 0xD5E2F4), 0);
    }
    if (s_batt_card) {
        static const char *states[] = { "涓流充电", "预充电", "恒流充电", "恒压充电", "已充满", "未充电" };
        const char *state = st.vbus_in && st.charge_state <= 5 ? states[st.charge_state] : "未充电";
        char temp[24] = "—";
        if (st.temp_c10 != -32768) snprintf(temp, sizeof(temp), "%d.%d°C", st.temp_c10 / 10, abs(st.temp_c10 % 10));
        char vbus[24] = "未接入";
        if (st.vbus_mv >= 0) snprintf(vbus, sizeof(vbus), "%d.%02dV", st.vbus_mv / 1000, (st.vbus_mv % 1000) / 10);
        snprintf(buf, sizeof(buf),
                 "电量 %d%%  (%s)\n电池 %d.%03dV\n系统 %d.%03dV\nVBUS %s\n电池温度 %s\n充电状态 %s\n电池 %s",
                 st.percent, st.full ? "满" : st.charging ? "充" : "放",
                 st.millivolts / 1000, st.millivolts % 1000,
                 st.sys_mv >= 0 ? st.sys_mv / 1000 : 0, st.sys_mv >= 0 ? st.sys_mv % 1000 : 0,
                 vbus, temp, state, st.present ? "已连接" : "未连接");
        lv_label_set_text(s_batt_card, buf);
    }
}

static void battery_timer_cb(lv_timer_t *t)
{
    (void)t;
    battery_apply();
}

static void screen_off_cb(lv_event_t *e)
{
    (void)e;
    if (s_screen_off) return;
    s_screen_off = true;
    backlight_set_percent(0);
}

static void reboot_cb(lv_event_t *e)
{
    (void)e;
    esp_restart();
}

static void poweroff_cb(lv_event_t *e)
{
    (void)e;
    if (battery_power_off() != ESP_OK) {
        lv_label_set_text(s_batt_card ? s_batt_card : s_track_status, "电源芯片不支持关机");
    }
}


static void settings_entry_cb(lv_event_t *e)
{
    (void)e;
    cc_animate_to(CC_CLOSED_Y);
    open_settings_cb(NULL);
}

static void power_close_cb(lv_event_t *e)
{
    (void)e;
    if (s_power_menu) {
        lv_obj_delete(s_power_menu);
        s_power_menu = NULL;
    }
}

static void power_action_cb(lv_event_t *e)
{
    int action = (int)(intptr_t)lv_event_get_user_data(e);
    power_close_cb(e);
    if (action == 0) screen_off_cb(NULL);
    else if (action == 1) reboot_cb(NULL);
    else poweroff_cb(NULL);
}

static void power_menu_open_cb(lv_event_t *e)
{
    (void)e;
    if (s_power_menu) return;
    cc_animate_to(CC_CLOSED_Y);
    lv_obj_t *root = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, UI_H_RES, UI_V_RES);
    lv_obj_set_style_bg_color(root, lv_color_hex(0x05070C), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_60, 0);
    lv_obj_set_clickable(root, true);
    lv_obj_add_event_cb(root, power_close_cb, LV_EVENT_CLICKED, NULL);
    s_power_menu = root;

    lv_obj_t *card = cc_surface(root, 380, 66, 520, 320, 0x16233A);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_clickable(card, true);
    lv_obj_fade_in(card, 180, 0);
    lv_obj_t *title = cc_label(card, "电源", 28, 20, 0xF5F7FF);
    lv_obj_set_style_text_font(title, &lyrics_font_24, 0);
    lv_obj_t *hint = cc_label(card, "选择要执行的操作", 28, 52, 0x9FB6D4);
    lv_obj_set_style_text_font(hint, &lyrics_font_24, 0);
    cc_button(card, "熄屏", 60, 96, 400, NULL);
    lv_obj_t *b0 = lv_obj_get_child(card, -1);
    lv_obj_add_event_cb(b0, power_action_cb, LV_EVENT_CLICKED, (void *)(intptr_t)0);
    cc_button(card, "重启", 60, 156, 400, NULL);
    lv_obj_t *b1 = lv_obj_get_child(card, -1);
    lv_obj_add_event_cb(b1, power_action_cb, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    lv_obj_t *b2 = cc_button(card, "关机", 60, 216, 400, NULL);
    lv_obj_set_style_bg_color(b2, lv_color_hex(0x563448), 0);
    lv_obj_add_event_cb(b2, power_action_cb, LV_EVENT_CLICKED, (void *)(intptr_t)2);
    cc_button(card, "取消", 60, 268, 400, power_close_cb);
}

static void wifi_level_refresh(void)
{
    int level = 0;
    if (wifi_manager_connected()) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            level = ap.rssi > -55 ? 4 : ap.rssi > -65 ? 3 : ap.rssi > -75 ? 2 : 1;
        } else {
            level = 4;
        }
    }
    for (int i = 0; i < 4; i++) {
        if (!s_wifi_dots[i]) continue;
        lv_obj_set_style_bg_opa(s_wifi_dots[i], i < level ? LV_OPA_COVER : LV_OPA_20, 0);
    }
}

static void playlist_close_cb(lv_event_t *e)
{
    (void)e;
    if (s_pl_panel) {
        lv_obj_delete(s_pl_panel);
        s_pl_panel = NULL;
        s_pl_list = NULL;
        s_pl_title = NULL;
    }
}

static void playlist_item_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "{\"type\":\"cmd\",\"action\":\"playlistPlay\",\"pos\":%d}", idx);
    send_player_action(cmd);
    playlist_close_cb(NULL);
}

static void playlist_populate(void)
{
    if (!s_pl_list) return;
    lv_obj_clean(s_pl_list);
    if (s_pl_count <= 0) {
        const char *msg = "播放列表为空，或正在读取…";
        if (s_pl_is_search) msg = s_pl_search_wait ? "正在搜索…" : "没有找到结果";
        cc_label(s_pl_list, msg, 16, 12, 0x9FB6D4);
        return;
    }
    for (int i = 0; i < s_pl_count; i++) {
        lv_obj_t *row = cc_surface(s_pl_list, 0, 0, 740, 44, i == s_pl_current ? 0x2A4E78 : 0x1B2A42);
        lv_obj_set_width(row, lv_pct(100));
        lv_obj_set_style_radius(row, 12, 0);
        lv_obj_set_clickable(row, true);
        lv_obj_add_event_cb(row, playlist_item_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        char buf[PL_ITEM_LEN + 16];
        snprintf(buf, sizeof(buf), "%02d  %.100s", i + 1, s_pl_items[i]);
        lv_obj_t *l = cc_label(row, buf, 16, 6, i == s_pl_current ? 0xFFFFFF : 0xD7E3F7);
        lv_obj_set_width(l, 704);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
}

static void playlist_show_panel(bool request, const char *title_text, bool is_search)
{
    if (s_pl_panel) return;
    s_pl_is_search = is_search;
    s_pl_panel = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_pl_panel);
    lv_obj_set_size(s_pl_panel, UI_H_RES, UI_V_RES);
    lv_obj_set_style_bg_color(s_pl_panel, lv_color_hex(0x05070C), 0);
    lv_obj_set_style_bg_opa(s_pl_panel, LV_OPA_60, 0);
    lv_obj_set_clickable(s_pl_panel, true);
    lv_obj_add_event_cb(s_pl_panel, playlist_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = cc_surface(s_pl_panel, 240, 46, 800, 360, 0x16233A);
    lv_obj_set_clickable(card, true);
    s_pl_title = cc_label(card, title_text, 28, 14, 0xF5F7FF);
    lv_obj_set_style_text_font(s_pl_title, &lyrics_font_40, 0);
    cc_button(card, "关闭", 660, 14, 110, NULL);
    lv_obj_t *close = lv_obj_get_child(card, -1);
    lv_obj_add_event_cb(close, playlist_close_cb, LV_EVENT_CLICKED, NULL);

    s_pl_list = lv_obj_create(card);
    lv_obj_remove_style_all(s_pl_list);
    lv_obj_set_pos(s_pl_list, 20, 72);
    lv_obj_set_size(s_pl_list, 760, 272);
    lv_obj_set_flex_flow(s_pl_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_pl_list, 6, 0);
    lv_obj_set_style_pad_all(s_pl_list, 4, 0);
    lv_obj_set_scrollbar_mode(s_pl_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_add_flag(s_pl_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_pl_list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_fade_in(card, 160, 0);
    playlist_populate();
    if (request) send_player_action("{\"type\":\"cmd\",\"action\":\"playlist\"}");
}

static void playlist_open_cb(lv_event_t *e)
{
    (void)e;
    playlist_show_panel(true, "播放列表", false);
}

static void search_close_cb(lv_event_t *e)
{
    (void)e;
    if (s_search_panel) {
        lv_obj_delete(s_search_panel);
        s_search_panel = NULL;
        s_search_ta = NULL;
        s_search_kb = NULL;
        s_search_mode_label = NULL;
    }
}

static void search_submit(void)
{
    if (!s_search_ta) return;
    char q[96];
    snprintf(q, sizeof(q), "%s", lv_textarea_get_text(s_search_ta));
    if (!q[0]) {
        if (s_search_kb) lv_obj_clear_flag(s_search_kb, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    bool zh = s_search_zh;
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "type", "cmd");
    cJSON_AddStringToObject(root, "action", zh ? "searchZh" : "searchEn");
    cJSON_AddStringToObject(root, "query", q);
    char *js = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!js) return;
    search_close_cb(NULL);
    s_pl_count = 0;
    s_pl_search_wait = true;
    playlist_show_panel(false, "搜索结果", true);
    send_player_action(js);
    cJSON_free(js);
}

static void search_btn_cb(lv_event_t *e)
{
    (void)e;
    search_submit();
}

static void search_mode_cb(lv_event_t *e)
{
    (void)e;
    s_search_zh = !s_search_zh;
    if (s_search_mode_label) lv_label_set_text(s_search_mode_label, s_search_zh ? "拼音输入" : "英文输入");
}

static void search_ta_click_cb(lv_event_t *e)
{
    (void)e;
    if (s_search_kb) lv_obj_clear_flag(s_search_kb, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *kb_row_create(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, lv_pct(100), 43);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 5, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return row;
}

static void kb_char_cb(lv_event_t *e)
{
    char ch[2] = { (char)(intptr_t)lv_event_get_user_data(e), 0 };
    if (s_search_ta) lv_textarea_add_text(s_search_ta, ch);
}

static void kb_space_cb(lv_event_t *e)
{
    (void)e;
    if (s_search_ta) lv_textarea_add_text(s_search_ta, " ");
}

static void kb_backspace_cb(lv_event_t *e)
{
    (void)e;
    if (s_search_ta) lv_textarea_delete_char(s_search_ta);
}

static void kb_clear_cb(lv_event_t *e)
{
    (void)e;
    if (s_search_ta) lv_textarea_set_text(s_search_ta, "");
}

static void kb_search_cb(lv_event_t *e)
{
    (void)e;
    search_submit();
}

static void kb_add_key(lv_obj_t *row, const char *label, int grow, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_button_create(row);
    lv_obj_remove_style_all(b);
    lv_obj_set_flex_grow(b, grow);
    lv_obj_set_height(b, 43);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x24344D), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x3D5374), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    lv_obj_t *l = cc_label(b, label, 0, 0, 0xF3F5FF);
    lv_obj_center(l);
}

static void search_show_kb_cb(lv_event_t *e)
{
    (void)e;
    if (s_search_kb) {
        lv_obj_clear_flag(s_search_kb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_search_kb);
    }
}

static void search_kb_keep_cb(lv_timer_t *t)
{
    (void)t;
    if (s_search_panel && s_search_kb) lv_obj_clear_flag(s_search_kb, LV_OBJ_FLAG_HIDDEN);
}

static void search_kb_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) search_submit();
    else if (code == LV_EVENT_CANCEL) search_close_cb(NULL);
}

static void search_open_cb(lv_event_t *e)
{
    (void)e;
    if (s_search_panel) return;
    s_search_zh = true;
    s_search_panel = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_search_panel);
    lv_obj_set_size(s_search_panel, UI_H_RES, UI_V_RES);
    lv_obj_set_style_bg_color(s_search_panel, lv_color_hex(0x05070C), 0);
    lv_obj_set_style_bg_opa(s_search_panel, LV_OPA_70, 0);
    lv_obj_set_clickable(s_search_panel, true);
    lv_obj_add_event_cb(s_search_panel, search_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = cc_surface(s_search_panel, 30, 14, 1220, 180, 0x16233A);
    lv_obj_set_style_radius(card, 22, 0);
    lv_obj_set_clickable(card, true);
    lv_obj_t *title = cc_label(card, "搜索歌曲", 30, 10, 0xF5F7FF);
    lv_obj_set_style_text_font(title, &lyrics_font_40, 0);

    cc_button(card, "键盘", 740, 8, 110, NULL);
    lv_obj_t *kbb = lv_obj_get_child(card, -1);
    lv_obj_add_event_cb(kbb, search_show_kb_cb, LV_EVENT_CLICKED, NULL);
    cc_button(card, "拼音输入", 870, 8, 170, NULL);
    lv_obj_t *mode_btn = lv_obj_get_child(card, -1);
    s_search_mode_label = lv_obj_get_child(mode_btn, -1);
    lv_obj_add_event_cb(mode_btn, search_mode_cb, LV_EVENT_CLICKED, NULL);
    cc_button(card, "取消", 1060, 8, 140, NULL);
    lv_obj_t *cancel = lv_obj_get_child(card, -1);
    lv_obj_add_event_cb(cancel, search_close_cb, LV_EVENT_CLICKED, NULL);

    s_search_ta = lv_textarea_create(card);
    lv_obj_set_pos(s_search_ta, 30, 62);
    lv_obj_set_size(s_search_ta, 1160, 50);
    lv_obj_set_style_bg_color(s_search_ta, lv_color_hex(0x0F1B2C), 0);
    lv_obj_set_style_bg_opa(s_search_ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_search_ta, 0, 0);
    lv_obj_set_style_radius(s_search_ta, 14, 0);
    lv_obj_set_style_pad_all(s_search_ta, 12, 0);
    lv_obj_set_style_text_font(s_search_ta, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(s_search_ta, lv_color_hex(0xF5F7FF), 0);
    lv_textarea_set_one_line(s_search_ta, true);
    lv_textarea_set_max_length(s_search_ta, 64);
    lv_textarea_set_placeholder_text(s_search_ta, "输入歌名、歌手或拼音");
    lv_obj_add_event_cb(s_search_ta, search_kb_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_search_ta, search_kb_cb, LV_EVENT_CANCEL, NULL);
    lv_obj_add_event_cb(s_search_ta, search_ta_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_search_ta, search_ta_click_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_search_ta, search_ta_click_cb, LV_EVENT_FOCUSED, NULL);

    cc_button(card, "搜索", 30, 122, 150, NULL);
    lv_obj_t *go = lv_obj_get_child(card, -1);
    lv_obj_add_event_cb(go, search_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *hint = cc_label(card, "中文用拼音，电脑端自动转换；英文直接搜索", 200, 132, 0x8FA6C4);
    lv_obj_set_style_text_font(hint, &lyrics_font_24, 0);

    s_search_kb = lv_obj_create(s_search_panel);
    lv_obj_remove_style_all(s_search_kb);
    lv_obj_set_pos(s_search_kb, 20, 196);
    lv_obj_set_size(s_search_kb, 1240, 250);
    lv_obj_set_flex_flow(s_search_kb, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_search_kb, 5, 0);
    lv_obj_set_style_pad_all(s_search_kb, 4, 0);
    lv_obj_clear_flag(s_search_kb, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    const char *rows[4] = { "qwertyuiop", "asdfghjkl", "zxcvbnm", "1234567890" };
    for (int ri = 0; ri < 4; ri++) {
        lv_obj_t *row = kb_row_create(s_search_kb);
        for (const char *p = rows[ri]; *p; p++) {
            char ch[2] = { *p, 0 };
            kb_add_key(row, ch, 1, kb_char_cb, (void *)(intptr_t)*p);
        }
        if (ri == 2) kb_add_key(row, "退格", 2, kb_backspace_cb, NULL);
    }
    lv_obj_t *last = kb_row_create(s_search_kb);
    kb_add_key(last, "空格", 6, kb_space_cb, NULL);
    kb_add_key(last, "清空", 2, kb_clear_cb, NULL);
    kb_add_key(last, "搜索", 2, kb_search_cb, NULL);
    lv_obj_fade_in(card, 160, 0);
}

static void playlist_timer_cb(lv_timer_t *t)
{
    (void)t;
    bool changed = false;
    if (xSemaphoreTake(s_msg_mutex, 0) == pdTRUE) {
        if (s_pl_dirty) {
            memcpy(s_pl_items, s_pl_pending, sizeof(s_pl_items));
            s_pl_count = s_pl_pending_count;
            s_pl_current = s_pl_pending_current;
            s_pl_dirty = false;
            s_pl_search_wait = false;
            changed = true;
        }
        xSemaphoreGive(s_msg_mutex);
    }
    if (changed && s_pl_panel) playlist_populate();
}

static void create_ui(void)
{
    lv_obj_t *scr = lv_screen_active();
    s_scr_main = scr;
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x090A10), 0);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    s_bg_buf = heap_caps_calloc(1, GLOW_W * GLOW_H * 2, MALLOC_CAP_SPIRAM);
    if (s_bg_buf) {
        s_bg_dsc = (lv_image_dsc_t){
            .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                        .w = GLOW_W, .h = GLOW_H, .stride = GLOW_W * 2 },
            .data = s_bg_buf, .data_size = GLOW_W * GLOW_H * 2,
        };
        s_bg_img = lv_image_create(scr);
        lv_image_set_src(s_bg_img, &s_bg_dsc);
        /* 160 × 57 → 1280 × 456; center-crop two pixels at each vertical edge. */
        lv_image_set_scale(s_bg_img, 8 * LV_SCALE_NONE);
        lv_obj_center(s_bg_img);
        lv_obj_clear_flag(s_bg_img, LV_OBJ_FLAG_CLICKABLE);
    }

    lv_obj_t *left = lv_obj_create(scr);
    lv_obj_remove_style_all(left);
    lv_obj_set_size(left, 300, UI_V_RES);
    lv_obj_set_pos(left, 34, 0);
    lv_obj_clear_flag(left, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *art = lv_obj_create(left);
    lv_obj_remove_style_all(art);
    lv_obj_set_size(art, 176, 176);
    lv_obj_align(art, LV_ALIGN_TOP_MID, 0, 60);
    lv_obj_set_style_radius(art, 20, 0);
    lv_obj_set_style_clip_corner(art, true, 0);
    lv_obj_set_style_bg_color(art, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(art, LV_OPA_10, 0);
    lv_obj_set_style_shadow_width(art, 20, 0);
    lv_obj_set_style_shadow_opa(art, LV_OPA_50, 0);
    lv_obj_set_style_shadow_offset_y(art, 7, 0);
    lv_obj_clear_flag(art, LV_OBJ_FLAG_SCROLLABLE);
    s_cover_placeholder = player_label(art, LV_SYMBOL_AUDIO, &lv_font_montserrat_28, 0xC8D4EB);
    lv_obj_center(s_cover_placeholder);
    s_cover_img = lv_image_create(art);
    lv_image_set_scale(s_cover_img, 282);
    lv_obj_center(s_cover_img);
    lv_obj_add_flag(s_cover_img, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title_box = lv_obj_create(left);
    lv_obj_remove_style_all(title_box);
    lv_obj_set_size(title_box, 288, 32);
    lv_obj_align(title_box, LV_ALIGN_TOP_MID, 0, 241);
    lv_obj_clear_flag(title_box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    s_track_title = player_label(title_box, "等待播放", &lyrics_font_24, 0xF6F7FC);
    s_mq_title.label = s_track_title;
    s_mq_title.box_w = 288;
    s_track_status = player_label(left, "等待播放器", &lyrics_font_24, 0xCFD7E6);
    lv_obj_align(s_track_status, LV_ALIGN_TOP_MID, 0, 276);

    player_button(left, LV_SYMBOL_PREV, -76, false, cmd_prev_cb);
    player_button(left, LV_SYMBOL_PLAY, 0, true, cmd_play_cb);
    player_button(left, LV_SYMBOL_NEXT, 76, false, cmd_next_cb);

    s_progress = lv_slider_create(left);
    lv_obj_set_size(s_progress, 244, 14);
    lv_obj_align(s_progress, LV_ALIGN_TOP_MID, 0, 368);
    lv_slider_set_range(s_progress, 0, 1000);
    lv_obj_set_style_bg_color(s_progress, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_progress, LV_OPA_20, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_progress, lv_color_hex(0xB3C9FD), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_progress, lv_color_hex(0xF2F6FF), LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_progress, 2, LV_PART_KNOB);
    lv_obj_set_ext_click_area(s_progress, 14);
    lv_obj_add_event_cb(s_progress, seek_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_progress, seek_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_progress, seek_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_progress, seek_event_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_flag(s_progress, LV_OBJ_FLAG_HIDDEN);
    s_time_pos = player_label(left, "", &lv_font_montserrat_14, 0xBDC8DB);
    lv_obj_align(s_time_pos, LV_ALIGN_TOP_MID, 0, 386);

    lv_obj_t *plb = cc_surface(left, 80, 406, 140, 36, 0x1B2A42);
    lv_obj_set_style_radius(plb, 18, 0);
    lv_obj_set_clickable(plb, true);
    lv_obj_add_event_cb(plb, playlist_open_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *plbl = cc_label(plb, "播放列表", 0, 3, 0xD7E3F7);
    lv_obj_set_width(plbl, 140);
    lv_obj_set_style_text_align(plbl, LV_TEXT_ALIGN_CENTER, 0);

    s_lyric_view = lv_obj_create(scr);
    lv_obj_remove_style_all(s_lyric_view);
    lv_obj_set_size(s_lyric_view, LYRIC_VIEW_W, LYRIC_VIEW_H);
    lv_obj_set_pos(s_lyric_view, 370, 55);
    lv_obj_clear_flag(s_lyric_view, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_lyric_idle = lv_obj_create(s_lyric_view);
    lv_obj_remove_style_all(s_lyric_idle);
    lv_obj_set_size(s_lyric_idle, LYRIC_VIEW_W, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_lyric_idle, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_lyric_idle, 8, 0);
    lv_obj_align(s_lyric_idle, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_clear_flag(s_lyric_idle, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    s_lyric_label = player_label(s_lyric_idle, "等待歌词", &lyrics_font_40, 0xFCFAFF);
    s_trans_label = player_label(s_lyric_idle, "", &lyrics_font_40, 0xBFCCDF);
    lv_obj_set_width(s_lyric_label, LYRIC_VIEW_W);
    lv_obj_set_width(s_trans_label, LYRIC_VIEW_W);
    lv_obj_set_hidden(s_trans_label, true);

    for (int i = 0; i < LYRIC_ROWS; i++) {
        lv_obj_t *box = lv_obj_create(s_lyric_view);
        lv_obj_remove_style_all(box);
        lv_obj_set_size(box, LYRIC_VIEW_W, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(box, 6, 0);
        lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        s_rows[i].box = box;
        s_rows[i].text = player_label(box, "", &lyrics_font_24, 0xA9B7CB);
        s_rows[i].trans = player_label(box, "", &lyrics_font_40, 0xBFCCDF);
        s_rows[i].index = -1;
        lv_obj_set_width(s_rows[i].text, LYRIC_VIEW_W);
        lv_obj_set_width(s_rows[i].trans, LYRIC_VIEW_W);
        lv_obj_set_style_text_line_space(s_rows[i].text, 4, 0);
        lv_obj_set_style_text_line_space(s_rows[i].trans, 4, 0);
        lv_obj_set_style_max_height(s_rows[i].trans, lyrics_font_40.line_height * 2 + 4, 0);
        lv_label_set_long_mode(s_rows[i].text, LV_LABEL_LONG_DOT);
        lv_label_set_long_mode(s_rows[i].trans, LV_LABEL_LONG_DOT);
        lv_obj_set_hidden(box, true);
    }

    /* 顶部状态栏：时间 + WiFi，整条可拖动打开控制中心 */
    lv_obj_t *sb = lv_obj_create(scr);
    lv_obj_set_size(sb, LV_PCT(100), 46);
    lv_obj_align(sb, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(sb, lv_color_hex(0x0B1424), 0);
    lv_obj_set_style_bg_opa(sb, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sb, 0, 0);
    lv_obj_set_style_radius(sb, 0, 0);
    lv_obj_set_style_pad_all(sb, 0, 0);
    lv_obj_clear_flag(sb, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(sb, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_add_event_cb(sb, cc_drag_start_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(sb, cc_drag_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(sb, cc_drag_end_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(sb, cc_drag_end_cb, LV_EVENT_PRESS_LOST, NULL);

    s_time_label = lv_label_create(sb);
    lv_label_set_text(s_time_label, "--:--");
    lv_obj_set_style_text_font(s_time_label, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_time_label, lv_color_white(), 0);
    lv_obj_align(s_time_label, LV_ALIGN_LEFT_MID, 28, 0);

    lv_obj_t *search_btn = cc_surface(sb, 420, 6, 360, 34, 0x1B2A42);
    lv_obj_set_style_bg_opa(search_btn, LV_OPA_40, 0);
    lv_obj_set_style_radius(search_btn, 17, 0);
    lv_obj_set_clickable(search_btn, true);
    lv_obj_add_event_cb(search_btn, search_open_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *search_lbl = cc_label(search_btn, "搜索歌曲…", 0, 3, 0x9FB6D4);
    lv_obj_set_width(search_lbl, 360);
    lv_obj_set_style_text_align(search_lbl, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *dots = lv_obj_create(sb);
    lv_obj_remove_style_all(dots);
    lv_obj_set_size(dots, 66, 26);
    lv_obj_align(dots, LV_ALIGN_RIGHT_MID, -24, 0);
    lv_obj_clear_flag(dots, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    int dot_x = 0;
    for (int i = 0; i < 4; i++) {
        int d = 6 + i * 3;
        lv_obj_t *dot = lv_obj_create(dots);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, d, d);
        lv_obj_set_pos(dot, dot_x, 22 - d);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_20, 0);
        dot_x += d + 4;
        s_wifi_dots[i] = dot;
    }
    s_sb_wifi = dots;

    lv_obj_t *batt = lv_obj_create(sb);
    lv_obj_remove_style_all(batt);
    lv_obj_set_size(batt, 112, 26);
    lv_obj_align(batt, LV_ALIGN_RIGHT_MID, -112, 0);
    lv_obj_clear_flag(batt, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *body = lv_obj_create(batt);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, 40, 20);
    lv_obj_set_pos(body, 0, 3);
    lv_obj_set_style_radius(body, 5, 0);
    lv_obj_set_style_border_width(body, 2, 0);
    lv_obj_set_style_border_color(body, lv_color_hex(0xB9C8DD), 0);
    lv_obj_set_style_bg_color(body, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(body, LV_OPA_20, 0);
    s_batt_fill = lv_obj_create(body);
    lv_obj_remove_style_all(s_batt_fill);
    lv_obj_set_pos(s_batt_fill, 3, 3);
    lv_obj_set_size(s_batt_fill, 30, 10);
    lv_obj_set_style_radius(s_batt_fill, 2, 0);
    lv_obj_set_style_bg_color(s_batt_fill, lv_color_hex(0x9FE6B0), 0);
    lv_obj_set_style_bg_opa(s_batt_fill, LV_OPA_COVER, 0);
    lv_obj_t *tip = lv_obj_create(batt);
    lv_obj_remove_style_all(tip);
    lv_obj_set_size(tip, 4, 8);
    lv_obj_set_pos(tip, 42, 9);
    lv_obj_set_style_radius(tip, 2, 0);
    lv_obj_set_style_bg_color(tip, lv_color_hex(0xB9C8DD), 0);
    lv_obj_set_style_bg_opa(tip, LV_OPA_COVER, 0);
    s_sb_batt = lv_label_create(batt);
    lv_label_set_text(s_sb_batt, "—%");
    lv_obj_set_style_text_font(s_sb_batt, &lyrics_font_24, 0);
    lv_obj_set_style_text_color(s_sb_batt, lv_color_hex(0x9FB6D4), 0);
    lv_obj_align(s_sb_batt, LV_ALIGN_RIGHT_MID, 0, 0);

    lv_timer_create(status_bar_timer_cb, 5000, NULL);
    lv_timer_create(battery_timer_cb, 3000, NULL);
    battery_apply();

    cc_build();
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_add_event_cb(scr, swipe_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(scr, swipe_released_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(scr, swipe_released_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_flag(s_lyric_view, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(left, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_timer_create(fluid_timer_cb, 72, NULL);
    lv_timer_create(progress_timer_cb, 50, NULL);
    lv_timer_create(playlist_timer_cb, 200, NULL);
    lv_timer_create(search_kb_keep_cb, 250, NULL);
    render_bg();
}

/* ------------------------------------------------------------------ */
/* USB-Serial-JTAG 接收上位机 JSON 歌词                                */
/* ------------------------------------------------------------------ */
/* Artwork from older hosts has no palette: sample independently on the screen. */
static void sample_palette(void)
{
    uint16_t bins[64] = {0};
    for (int i = 0; i < ART_BYTES; i += 10) {
        unsigned p = s_cover_buf[i] | ((unsigned)s_cover_buf[i + 1] << 8);
        unsigned r = p >> 14, g = (p >> 9) & 3, b = (p >> 3) & 3;
        bins[(r << 4) | (g << 2) | b]++;
    }
    int picked[3];
    for (int k = 0; k < 3; k++) {
        unsigned best_score = 0;
        int best = -1;
        for (int i = 0; i < 64; i++) {
            int r = i >> 4, g = (i >> 2) & 3, b = i & 3;
            bool distinct = true;
            for (int j = 0; j < k; j++) {
                int p = picked[j];
                if (abs(r - (p >> 4)) + abs(g - ((p >> 2) & 3)) + abs(b - (p & 3)) < 3)
                    distinct = false;
            }
            unsigned chroma = abs(r - g) + abs(g - b) + abs(b - r);
            unsigned score = bins[i] * (1 + 2 * chroma);
            if (distinct && i != 0 && score > best_score) {
                best = i;
                best_score = score;
            }
        }
        if (best < 0) best = k ? picked[0] : 21;
        picked[k] = best;
        s_pal[k] = ((uint32_t)((best >> 4) * 70 + 27) << 16)
                 | ((uint32_t)(((best >> 2) & 3) * 70 + 27) << 8)
                 | (uint32_t)((best & 3) * 70 + 27);
    }
}

static void progress_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s_command_pending && lv_tick_get() - s_command_tick >= 3000U) {
        s_command_pending = false;
        lv_label_set_text(s_track_status, "未收到状态更新");
    }
    static int last_sec = -1, last_dur = -1;
    int64_t pos_ms = s_state_pos;
    if (s_playing) pos_ms += (uint32_t)(lv_tick_get() - s_state_tick);
    if (pos_ms < 0) pos_ms = 0;
    if (s_state_dur > 0 && pos_ms > (int64_t)s_state_dur * 1000) pos_ms = (int64_t)s_state_dur * 1000;
    lrc_update(pos_ms, false);
    second_media_update();
    if (s_state_dur <= 0) {
        last_sec = last_dur = -1;
        return;
    }
    int64_t dur_ms = (int64_t)s_state_dur * 1000;
    if (pos_ms > dur_ms) pos_ms = dur_ms;
    if (pos_ms < 0) pos_ms = 0;
    if (s_seeking) return;
    s_seek_set = true;
    lv_slider_set_value(s_progress, (int)(pos_ms * 1000 / dur_ms), LV_ANIM_OFF);
    s_seek_set = false;
    int sec = (int)(pos_ms / 1000);
    if (sec != last_sec || s_state_dur != last_dur) {
        last_sec = sec;
        last_dur = s_state_dur;
        lv_label_set_text_fmt(s_time_pos, "%02d:%02d   /   %02d:%02d",
                              sec / 60, sec % 60, s_state_dur / 60, s_state_dur % 60);
    }
}

static void apply_media_updates(void)
{
    if (xSemaphoreTake(s_msg_mutex, 0) != pdTRUE) return;
    bool lyrics = s_lyrics_dirty, cover = s_cover_dirty, state = s_state_dirty;
    lyric_msg_t text;
    char title[sizeof(s_cover_title)];
    bool playing = s_pending_playing;
    int pos = s_pending_pos, dur = s_pending_dur, track = s_pending_track;
    bool lrc = s_lrc_dirty;
    if (lrc) {
        lrc_line_t *old = s_lrc;
        s_lrc = s_lrc_pending;
        s_lrc_pending = old;
        s_lrc_count = s_lrc_pending_count;
        s_lrc_track = s_pending_lrc_track;
        s_lrc_dirty = false;
    }
    if (lyrics) text = s_msg;
    if (cover) {
        memcpy(s_cover_buf, s_cover_pending, ART_BYTES);
        memcpy(title, s_cover_title, sizeof(title));
    }
    s_lyrics_dirty = s_cover_dirty = s_state_dirty = false;
    xSemaphoreGive(s_msg_mutex);
    if (lyrics) {
        bool empty = !text.text[0] && !text.trans[0];
        lv_label_set_text(s_lyric_label, empty ? "…" : text.text);
        lv_label_set_text(s_trans_label, text.trans);
        if (text.text[0] || empty) lv_obj_clear_flag(s_lyric_label, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_lyric_label, LV_OBJ_FLAG_HIDDEN);
        if (text.trans[0]) lv_obj_clear_flag(s_trans_label, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_trans_label, LV_OBJ_FLAG_HIDDEN);
    }
    if (cover) {
        bool page_title = strstr(title, "GD Studio") || strstr(title, "GD音乐台") || strstr(title, "Online Music Platform");
        if (page_title) cover = false;
    }
    if (cover) {
        s_cover_dsc = (lv_image_dsc_t){
            .header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                        .w = ART_SIZE, .h = ART_SIZE, .stride = ART_SIZE * 2 },
            .data = s_cover_buf, .data_size = ART_BYTES,
        };
        lv_image_set_src(s_cover_img, &s_cover_dsc);
        lv_obj_center(s_cover_img);
        lv_obj_set_hidden(s_cover_img, false);
        lv_obj_set_hidden(s_cover_placeholder, true);
        if (s2_cover) {
            lv_image_set_src(s2_cover, &s_cover_dsc);
            lv_obj_clear_flag(s2_cover, LV_OBJ_FLAG_HIDDEN);
            lv_obj_invalidate(s2_cover);
        }
        lv_obj_invalidate(s_cover_img);
        marquee_set(&s_mq_title, title[0] ? title : "GD 音乐台");
        sample_palette();
        lv_color_t tint = lv_color_mix(lv_color_hex(s_pal[0]), lv_color_hex(0xFFFFFF), 88);
        lv_obj_set_style_bg_color(s_progress, tint, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(s_play_button, tint, 0);
        lv_obj_set_style_bg_color(s_cc_slider, tint, LV_PART_INDICATOR);
    }
    bool snap = lrc;
    if (state) {
        int64_t predicted = s_state_pos;
        if (s_playing) predicted += (uint32_t)(lv_tick_get() - s_state_tick);
        bool changed_track = track != s_track;
        snap |= changed_track || llabs(pos - predicted) > 1400;
        if (changed_track && !lyrics) {
            lv_label_set_text(s_lyric_label, "等待歌词");
            lv_obj_set_hidden(s_lyric_label, false);
            lv_obj_set_hidden(s_trans_label, true);
        }
        s_track = track;
        /* Never run backward across a lyric boundary on a small clock correction. */
        if (!snap && playing && s_playing && pos < predicted) pos = (int)predicted;
        s_state_pos = pos;
        s_state_tick = lv_tick_get();
        s_state_dur = dur;
        s_playing = playing;
        lv_label_set_text(s_play_label, playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
        s_command_pending = false;
        lv_label_set_text(s_track_status, playing ? "正在播放" : "已暂停");
        if (s_pending_title[0]) {
            marquee_set(&s_mq_title, s_pending_title);
        }
        if (dur > 0) {
            lv_obj_clear_flag(s_progress, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_progress, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_time_pos, "");
        }
    }
    if (snap) lrc_update(s_state_pos, true);
}

static void normalize_spaces_inplace(char *s)
{
    if (!s) return;
    unsigned char *r = (unsigned char *)s, *w = (unsigned char *)s;
    while (*r) {
        if (r[0] == 0xC2 && r[1] == 0xA0) { *w++ = ' '; r += 2; continue; }
        if (r[0] == 0xE1 && r[1] == 0x9A && r[2] == 0x80) { *w++ = ' '; r += 3; continue; }
        if (r[0] == 0xE2 && r[1] == 0x80) {
            unsigned c = r[2];
            if ((c >= 0x80 && c <= 0x8A) || c == 0xA8 || c == 0xA9 || c == 0xAF) {
                *w++ = ' '; r += 3; continue;
            }
            if (c >= 0x8B && c <= 0x8D) { r += 3; continue; }
        }
        if (r[0] == 0xE2 && r[1] == 0x81 && (r[2] == 0x9F || r[2] == 0xA0)) {
            if (r[2] == 0x9F) *w++ = ' ';
            r += 3; continue;
        }
        if (r[0] == 0xE3 && r[1] == 0x80 && r[2] == 0x80) { *w++ = ' '; r += 3; continue; }
        if (r[0] == 0xEF && r[1] == 0xBB && r[2] == 0xBF) { r += 3; continue; }
        *w++ = *r++;
    }
    *w = 0;
}

void lyrics_feed_json(const char *line)
{
    cJSON *root = cJSON_Parse(line);
    if (!root) {
        return;
    }
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type)) {
        cJSON_Delete(root);
        return;
    }

    if (strcmp(type->valuestring, "lyric") == 0) {
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
        const cJSON *trans = cJSON_GetObjectItemCaseSensitive(root, "trans");
        xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
        snprintf(s_msg.text, sizeof(s_msg.text), "%s",
                 cJSON_IsString(text) ? text->valuestring : "");
        snprintf(s_msg.trans, sizeof(s_msg.trans), "%s",
                 cJSON_IsString(trans) ? trans->valuestring : "");
        normalize_spaces_inplace(s_msg.text);
        normalize_spaces_inplace(s_msg.trans);
        s_lyrics_dirty = true;
        xSemaphoreGive(s_msg_mutex);
    } else if (strcmp(type->valuestring, "clear") == 0) {
        xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
        s_msg.text[0] = 0;
        s_msg.trans[0] = 0;
        s_lyrics_dirty = true;
        xSemaphoreGive(s_msg_mutex);
    } else if (strcmp(type->valuestring, "lyrics") == 0) {
        const cJSON *lines = cJSON_GetObjectItemCaseSensitive(root, "lines");
        if (cJSON_IsArray(lines) && s_lrc && s_lrc_pending) {
            const cJSON *track = cJSON_GetObjectItemCaseSensitive(root, "track");
            int n = 0;
            const cJSON *it = NULL;
            xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
            cJSON_ArrayForEach(it, lines) {
                if (n >= LRC_MAX) break;
                const cJSON *t = cJSON_GetObjectItemCaseSensitive(it, "t");
                const cJSON *tx = cJSON_GetObjectItemCaseSensitive(it, "text");
                const cJSON *tr = cJSON_GetObjectItemCaseSensitive(it, "trans");
                if (!cJSON_IsNumber(t) || !cJSON_IsString(tx)) continue;
                s_lrc_pending[n].t = t->valueint;
                snprintf(s_lrc_pending[n].text, sizeof(s_lrc_pending[n].text), "%s", tx->valuestring);
                normalize_spaces_inplace(s_lrc_pending[n].text);
                s_lrc_pending[n].trans[0] = 0;
                if (cJSON_IsString(tr)) snprintf(s_lrc_pending[n].trans, sizeof(s_lrc_pending[n].trans), "%s", tr->valuestring);
                normalize_spaces_inplace(s_lrc_pending[n].trans);
                n++;
            }
            s_lrc_pending_count = n;
            s_pending_lrc_track = cJSON_IsNumber(track) ? track->valueint : 0;
            s_lrc_dirty = true;
            xSemaphoreGive(s_msg_mutex);
        }
    } else if (strcmp(type->valuestring, "playlist") == 0) {
        const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
        const cJSON *cur = cJSON_GetObjectItemCaseSensitive(root, "current");
        if (cJSON_IsArray(items)) {
            const cJSON *it = NULL;
            int n = 0;
            xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
            cJSON_ArrayForEach(it, items) {
                if (n >= PL_MAX) break;
                if (cJSON_IsString(it)) snprintf(s_pl_pending[n], PL_ITEM_LEN, "%s", it->valuestring);
                else if (cJSON_IsObject(it)) {
                    const cJSON *tt = cJSON_GetObjectItemCaseSensitive(it, "title");
                    snprintf(s_pl_pending[n], PL_ITEM_LEN, "%s", cJSON_IsString(tt) ? tt->valuestring : "");
                } else continue;
                normalize_spaces_inplace(s_pl_pending[n]);
                n++;
            }
            s_pl_pending_count = n;
            s_pl_pending_current = cJSON_IsNumber(cur) ? cur->valueint : -1;
            s_pl_dirty = true;
            xSemaphoreGive(s_msg_mutex);
        }
    } else if (strcmp(type->valuestring, "meta") == 0) {
        const cJSON *title = cJSON_GetObjectItemCaseSensitive(root, "title");
        if (cJSON_IsString(title) && title->valuestring[0]) {
            xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
            snprintf(s_pending_title, sizeof(s_pending_title), "%s", title->valuestring);
            normalize_spaces_inplace(s_pending_title);
            s_state_dirty = true;
            xSemaphoreGive(s_msg_mutex);
        }
    } else if (strcmp(type->valuestring, "state") == 0) {
        const cJSON *playing = cJSON_GetObjectItemCaseSensitive(root, "playing");
        const cJSON *pos = cJSON_GetObjectItemCaseSensitive(root, "pos");
        const cJSON *dur = cJSON_GetObjectItemCaseSensitive(root, "dur");
        const cJSON *title = cJSON_GetObjectItemCaseSensitive(root, "title");
        xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
        s_pending_playing = cJSON_IsTrue(playing);
        const cJSON *ms = cJSON_GetObjectItemCaseSensitive(root, "pos_ms");
        const cJSON *track = cJSON_GetObjectItemCaseSensitive(root, "track");
        s_pending_pos = cJSON_IsNumber(ms) ? ms->valueint :
                        cJSON_IsNumber(pos) && pos->valueint >= 0 && pos->valueint <= INT32_MAX / 1000 ? pos->valueint * 1000 : 0;
        s_pending_track = cJSON_IsNumber(track) ? track->valueint : 0;
        s_pending_dur = cJSON_IsNumber(dur) ? dur->valueint : 0;
        if (cJSON_IsString(title) && title->valuestring[0]) {
            snprintf(s_pending_title, sizeof(s_pending_title), "%s", title->valuestring);
            normalize_spaces_inplace(s_pending_title);
        }
        s_state_dirty = true;
        xSemaphoreGive(s_msg_mutex);
    } else if (strcmp(type->valuestring, "weather") == 0) {
        const cJSON *city = cJSON_GetObjectItemCaseSensitive(root, "city");
        const cJSON *temp = cJSON_GetObjectItemCaseSensitive(root, "temp");
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
        const cJSON *high = cJSON_GetObjectItemCaseSensitive(root, "high");
        const cJSON *low = cJSON_GetObjectItemCaseSensitive(root, "low");
        xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
        if (cJSON_IsString(city)) snprintf(s_wx_city, sizeof(s_wx_city), "%s", city->valuestring);
        if (cJSON_IsString(temp)) snprintf(s_wx_temp, sizeof(s_wx_temp), "%s", temp->valuestring);
        if (cJSON_IsString(text)) snprintf(s_wx_text, sizeof(s_wx_text), "%s", text->valuestring);
        if (cJSON_IsString(high)) snprintf(s_wx_high, sizeof(s_wx_high), "%s", high->valuestring);
        if (cJSON_IsString(low)) snprintf(s_wx_low, sizeof(s_wx_low), "%s", low->valuestring);
        normalize_spaces_inplace(s_wx_city);
        normalize_spaces_inplace(s_wx_temp);
        normalize_spaces_inplace(s_wx_text);
        normalize_spaces_inplace(s_wx_high);
        normalize_spaces_inplace(s_wx_low);
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
        s_wx_code = cJSON_IsNumber(code) ? code->valueint : cJSON_IsString(code) ? atoi(code->valuestring) : -1;
        const cJSON *days = cJSON_GetObjectItemCaseSensitive(root, "days");
        int nd = 0;
        if (cJSON_IsArray(days)) {
            const cJSON *it = NULL;
            cJSON_ArrayForEach(it, days) {
                if (nd >= 3) break;
                const cJSON *dt = cJSON_GetObjectItemCaseSensitive(it, "date");
                const cJSON *tx = cJSON_GetObjectItemCaseSensitive(it, "text");
                const cJSON *hi = cJSON_GetObjectItemCaseSensitive(it, "high");
                const cJSON *lo = cJSON_GetObjectItemCaseSensitive(it, "low");
                if (cJSON_IsString(dt)) snprintf(s_wx_days[nd].date, sizeof(s_wx_days[nd].date), "%s", dt->valuestring);
                else s_wx_days[nd].date[0] = 0;
                if (cJSON_IsString(tx)) snprintf(s_wx_days[nd].text, sizeof(s_wx_days[nd].text), "%s", tx->valuestring);
                else s_wx_days[nd].text[0] = 0;
                if (cJSON_IsString(hi)) snprintf(s_wx_days[nd].high, sizeof(s_wx_days[nd].high), "%s", hi->valuestring);
                else s_wx_days[nd].high[0] = 0;
                if (cJSON_IsString(lo)) snprintf(s_wx_days[nd].low, sizeof(s_wx_days[nd].low), "%s", lo->valuestring);
                else s_wx_days[nd].low[0] = 0;
                normalize_spaces_inplace(s_wx_days[nd].date);
                normalize_spaces_inplace(s_wx_days[nd].text);
                normalize_spaces_inplace(s_wx_days[nd].high);
                normalize_spaces_inplace(s_wx_days[nd].low);
                const cJSON *cd = cJSON_GetObjectItemCaseSensitive(it, "code");
                s_wx_days[nd].code = cJSON_IsNumber(cd) ? cd->valueint : cJSON_IsString(cd) ? atoi(cd->valuestring) : -1;
                nd++;
            }
        }
        s_wx_day_count = nd;
        s_wx_dirty = true;
        xSemaphoreGive(s_msg_mutex);
    } else if (strcmp(type->valuestring, "saying") == 0) {
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (cJSON_IsString(text)) {
            xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
            snprintf(s_saying, sizeof(s_saying), "%s", text->valuestring);
            normalize_spaces_inplace(s_saying);
            s_saying_dirty = true;
            xSemaphoreGive(s_msg_mutex);
        }
    } else if (strcmp(type->valuestring, "wall_begin") == 0) {
        const cJSON *bytes = cJSON_GetObjectItemCaseSensitive(root, "bytes");
        xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
        if (s_wall_buf) heap_caps_free(s_wall_buf);
        s_wall_buf = cJSON_IsNumber(bytes) && bytes->valueint == WALL_BYTES ?
                     heap_caps_malloc(WALL_BYTES, MALLOC_CAP_SPIRAM) : NULL;
        s_wall_size = s_wall_buf ? WALL_BYTES : 0;
        s_wall_off = s_wall_seq = 0;
        xSemaphoreGive(s_msg_mutex);
    } else if (strcmp(type->valuestring, "wall_chunk") == 0) {
        const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
        const cJSON *seq = cJSON_GetObjectItemCaseSensitive(root, "seq");
        xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
        if (s_wall_buf) {
            size_t out = 0;
            if (cJSON_IsString(data) && cJSON_IsNumber(seq) && seq->valueint == (int)s_wall_seq &&
                mbedtls_base64_decode(s_wall_buf + s_wall_off, s_wall_size - s_wall_off, &out,
                                     (const unsigned char *)data->valuestring, strlen(data->valuestring)) == 0 && out) {
                s_wall_off += out;
                s_wall_seq++;
            } else {
                heap_caps_free(s_wall_buf);
                s_wall_buf = NULL;
            }
        }
        xSemaphoreGive(s_msg_mutex);
    } else if (strcmp(type->valuestring, "wall_end") == 0) {
        xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
        if (s_wall_buf && s_wall_off == WALL_BYTES) {
            if (s_wall_commit) heap_caps_free(s_wall_commit);
            s_wall_commit = s_wall_buf;
        } else {
            if (s_wall_buf) heap_caps_free(s_wall_buf);
            ESP_LOGW(TAG, "wallpaper incomplete: %u/%u", (unsigned)s_wall_off, (unsigned)WALL_BYTES);
        }
        s_wall_buf = NULL;
        xSemaphoreGive(s_msg_mutex);
    } else if (strcmp(type->valuestring, "cover") == 0) {
        const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
        const cJSON *w = cJSON_GetObjectItemCaseSensitive(root, "w");
        const cJSON *h = cJSON_GetObjectItemCaseSensitive(root, "h");
        const cJSON *title = cJSON_GetObjectItemCaseSensitive(root, "title");
        if (cJSON_IsString(data) && s_cover_buf && s_cover_pending &&
            cJSON_IsNumber(w) && cJSON_IsNumber(h) && w->valueint == ART_SIZE && h->valueint == ART_SIZE) {
            xSemaphoreTake(s_msg_mutex, portMAX_DELAY);
            size_t olen = 0;
            int rc = mbedtls_base64_decode(s_cover_pending, ART_BYTES, &olen,
                                           (const unsigned char *)data->valuestring,
                                           strlen(data->valuestring));
            s_cover_dirty = rc == 0 && olen == ART_BYTES;
            if (s_cover_dirty) {
                snprintf(s_cover_title, sizeof(s_cover_title), "%s", cJSON_IsString(title) ? title->valuestring : "");
                normalize_spaces_inplace(s_cover_title);
            }
            xSemaphoreGive(s_msg_mutex);
        }
    }
    cJSON_Delete(root);
}

static void serial_rx_task(void *arg)
{
    (void)arg;
    usb_serial_jtag_driver_config_t cfg = {
        .rx_buffer_size = 4096,
        .tx_buffer_size = 1024,
    };
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "usb_serial_jtag install: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "serial rx task ready");

    char line[1024];
    size_t len = 0;
    while (1) {
        uint8_t buf[128];
        int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(100));
        for (int i = 0; i < n; i++) {
            char ch = (char)buf[i];
            if (ch == '\n' || ch == '\r') {
                if (len > 0) {
                    line[len] = 0;
                    lyrics_feed_json(line);
                    len = 0;
                }
            } else if (len < sizeof(line) - 1) {
                line[len++] = ch;
            } else {
                len = 0;
            }
        }
    }
}

static void lvgl_task(void *arg)
{
    while (1) {
        apply_media_updates();
        uint32_t delay_ms = lv_timer_handler();
        if (delay_ms == LV_NO_TIMER_READY) {
            delay_ms = 100;
        }
        if (delay_ms < 2) {
            delay_ms = 2;
        }
        if (delay_ms > 20) {
            delay_ms = 20;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "ESP32-P4 lyrics screen bring-up");
    setenv("TZ", "CST-8", 1);
    tzset();
    esp_log_level_set("axs15260", ESP_LOG_WARN);
    esp_log_level_set("axs15260_touch", ESP_LOG_WARN);
    esp_log_level_set("eh_sdio", ESP_LOG_WARN);
    esp_log_level_set("eh_init_evt", ESP_LOG_WARN);
    esp_log_level_set("eh_auto_init", ESP_LOG_WARN);
    esp_log_level_set("eh_wifi", ESP_LOG_WARN);
    esp_log_level_set("eh_mcu_transport", ESP_LOG_WARN);
    esp_log_level_set("eh_host_port_reset", ESP_LOG_WARN);
    esp_log_level_set("eh_host_port_sdio", ESP_LOG_WARN);
    esp_log_level_set("eh_host_port_xport_defaults", ESP_LOG_WARN);

    s_msg_mutex = xSemaphoreCreateMutex();
    backlight_init();
    lvgl_port_init();
    display_init();
    create_ui();
    create_second_screen();
    create_level_screen();
    touch_init();
    if (s_touch) {
        i2c_master_bus_handle_t bbus = axs15260_touch_get_bus(s_touch);
        ESP_LOGI(TAG, "battery bus %p", (void *)bbus);
        esp_err_t berr = battery_init(bbus);
        ESP_LOGI(TAG, "battery init %s", esp_err_to_name(berr));
        esp_err_t ierr = imu_init();
        ESP_LOGI(TAG, "imu init %s", esp_err_to_name(ierr));
    }
    /* Ramp the boost converter instead of switching it on in one step:
     * the inrush was triggering the brownout detector during boot. */
    xTaskCreate(backlight_ramp_task, "bl_ramp", 2048, NULL, 3, NULL);

    /* C5 WiFi（ESP-Hosted）初始化 + 自动连接已保存的账号 */
    if (wifi_manager_init() == ESP_OK) {
        wifi_manager_start_auto_connect();
    } else {
        ESP_LOGW(TAG, "wifi init failed");
    }

    xTaskCreatePinnedToCore(lvgl_task, "lvgl", 8192, NULL, 4, NULL, xPortGetCoreID());
    xTaskCreate(serial_rx_task, "serrx", 4096, NULL, 5, NULL);
    net_lyrics_start();

    ESP_LOGI(TAG, "ui running: 1280x452 landscape, CJK fonts loaded");
}
