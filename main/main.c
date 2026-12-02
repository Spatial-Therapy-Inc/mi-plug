// home-switch（家电开关）: switches the user's own Xiaomi Wi-Fi devices (plugs, lights, fans…) on and off from the round
// screen, straight over the home network with the miIO protocol. The pilot HTTPS service or USB companion obtains
// a Xiaomi authorization QR. The round screen displays it, checks the account's devices over the LAN and adds the
// reachable switches. Devices can also be managed over USB.
//
// One device a page: tap the big circle or the side key to switch it, swipe left or right for the next one. Yay can
// open the app with {"action":"on|off|toggle","device":"台灯"}.
//
// Start-up follows the template: NVS -> yk_app_start -> board -> side key -> Yaykit Link -> screen -> console ->
// yk_app_ready -> Wi-Fi.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "cJSON.h"
#include "cjk_font.h"
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mi_plug.h"
#include "miio_lan.h"
#include "mijia.h"
#include "mijia_net.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "plug_logic.h"
#include "sdkconfig.h"
#include "yaykit_app.h"
#include "yaykit_key.h"
#include "yaykit_link.h"
#include "yaykit_ui.h"
#include "yaykit_wifi.h"
#include "yk_hint.h"

#define APP_SLUG "home-switch"
static const char *TAG = "home-switch";

#define NVS_NS "yk_homeswitch"
#define CIRCLE_D 212
#define CIRCLE_CY 216
#define SWIPE_PX 60
#define CFG_QR_CY 211
#define CFG_QR_PLATE 272
#define CFG_FEEDBACK_D 214
#define CFG_TIMEOUT_MS (10 * 60 * 1000)

// ---------------------------------------------------------------- state (s_lock guards it; the UI reads a copy)

typedef enum { POWER_UNKNOWN, POWER_ON, POWER_OFF } power_t;
typedef enum { NOTE_NONE, NOTE_BUSY, NOTE_UNREACHABLE, NOTE_TOKEN, NOTE_REFUSED } note_t;

static SemaphoreHandle_t s_lock;
static plug_list_t s_list;
static power_t s_power[PLUG_MAX];
static note_t s_note[PLUG_MAX];
static int s_current;
static volatile bool s_dirty = true, s_rebuild = true;  // redraw the page / the whole screen
static bool s_en;                                          // English text (the account's language)
static char s_result[80];                                  // what Yay says when it is back ("" when nothing happened)

typedef enum { JOB_READ, JOB_SET, JOB_TOGGLE } job_type_t;
typedef struct {
    job_type_t type;
    int index;
    bool on;
} job_t;
static QueueHandle_t s_jobs;
static volatile bool s_key_tap;

static const char *T(const char *zh, const char *en) { return s_en ? en : zh; }

// ---------------------------------------------------------------- NVS (written only when the list changes)

static void store_load(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_list);
    if (nvs_get_blob(h, "devices", &s_list, &len) != ESP_OK || len != sizeof(s_list) || s_list.count > PLUG_MAX)
        memset(&s_list, 0, sizeof(s_list));
    uint8_t current = 0;
    if (nvs_get_u8(h, "current", &current) == ESP_OK && current < s_list.count) s_current = current;
    nvs_close(h);
}

/** Called with s_lock held, from a task whose stack is in internal RAM (flash writes). */
static void store_save(void) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, "devices", &s_list, sizeof(s_list));
        if (err == ESP_OK) err = nvs_set_u8(h, "current", (uint8_t)s_current);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "saving the devices failed: %s", esp_err_to_name(err));
}

// ---------------------------------------------------------------- the worker: all network work happens here

static void post(job_type_t type, int index, bool on) {
    const job_t job = {.type = type, .index = index, .on = on};
    if (xQueueSend(s_jobs, &job, 0) != pdTRUE) ESP_LOGW(TAG, "busy: job dropped");
}

static void run_job(const job_t *job) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (job->index < 0 || job->index >= s_list.count) {
        xSemaphoreGive(s_lock);
        return;
    }
    plug_t p = s_list.items[job->index];  // a copy: the network call runs without the lock
    const power_t before = s_power[job->index];
    s_note[job->index] = NOTE_BUSY;
    s_dirty = true;
    xSemaphoreGive(s_lock);

    if (!yk_wifi_wait_connected(15000)) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_note[job->index] = NOTE_UNREACHABLE;
        s_dirty = true;
        xSemaphoreGive(s_lock);
        return;
    }
    const bool set = job->type != JOB_READ;
    const bool want = job->type == JOB_TOGGLE ? before != POWER_ON : job->on;
    bool now = false;
    const uint32_t old_id = p.device_id;
    char old_ip[16];
    strcpy(old_ip, p.ip);
    esp_err_t err = miio_lan_power(&p, set, want, &now);
    if (err == ESP_ERR_TIMEOUT && p.device_id) {
        // No answer: the router may have given it a new address. Look for it by its device id.
        char ip[16];
        if (miio_lan_find(p.device_id, ip, 2500) == ESP_OK && strcmp(ip, p.ip)) {
            ESP_LOGI(TAG, "device %d moved to a new address", job->index);
            strcpy(p.ip, ip);
            err = miio_lan_power(&p, set, want, &now);
        }
    }
    ESP_LOGI(TAG, "%s device %d: %s", set ? "set" : "read", job->index, esp_err_to_name(err));

    xSemaphoreTake(s_lock, portMAX_DELAY);
    // The list may have changed meanwhile (yk cmd): only write back to the same device.
    if (job->index < s_list.count && !strcmp(s_list.items[job->index].name, p.name) &&
        s_list.items[job->index].device_id == old_id && !strcmp(s_list.items[job->index].ip, old_ip) &&
        !strcmp(s_list.items[job->index].token, p.token)) {
        plug_t *kept = &s_list.items[job->index];
        if (err == ESP_OK) {
            s_power[job->index] = now ? POWER_ON : POWER_OFF;
            s_note[job->index] = NOTE_NONE;
            if (set) snprintf(s_result, sizeof(s_result), T("%s已%s", "%s is %s"), p.name, now ? T("打开", "on") : T("关闭", "off"));
        } else {
            s_note[job->index] = err == ESP_ERR_INVALID_CRC        ? NOTE_TOKEN
                                 : err == ESP_ERR_INVALID_RESPONSE ? NOTE_REFUSED
                                                                   : NOTE_UNREACHABLE;
        }
        if (p.device_id != old_id || strcmp(p.ip, old_ip)) {  // learnt the id, or found it at a new address
            kept->device_id = p.device_id;
            strcpy(kept->ip, p.ip);
            store_save();
        }
        s_dirty = true;
    }
    xSemaphoreGive(s_lock);
}

static void worker(void *arg) {
    (void)arg;
    job_t job;
    for (;;) {
        if (xQueueReceive(s_jobs, &job, portMAX_DELAY) == pdTRUE) run_job(&job);
    }
}

// ---------------------------------------------------------------- the screen (LVGL task / board lock only)

static lv_obj_t *s_screen, *s_name, *s_circle, *s_big, *s_status, *s_swipe, *s_manage, *s_empty[3];
static lv_obj_t *s_cfg, *s_cfg_plate, *s_cfg_scan, *s_cfg_title, *s_cfg_addr, *s_cfg_action, *s_cfg_done_label;
static lv_obj_t *s_cfg_feedback, *s_cfg_count, *s_cfg_caption;
static lv_draw_buf_t *s_cfg_qr_buf;
static lv_point_t s_press;
static uint32_t s_press_ms;
static bool s_pressing_circle;
static bool s_control_on;
static bool s_cfg_open;
static bool s_registration_open;
static uint32_t s_cfg_opened_ms;
static mijia_status_t s_cfg_last;
static volatile bool s_want_cfg_toggle;  // the side key held: open / close the config page

static void open_cfg(void);

static bool pairing_available(void) {
#if CONFIG_YAY_DEV
    return true;  // Development builds can also use the USB companion.
#else
    return mijia_net_configured();
#endif
}

static bool in_circle(const lv_point_t *p) {
    const int dx = p->x - YK_CX, dy = p->y - CIRCLE_CY;
    return dx * dx + dy * dy <= (CIRCLE_D / 2) * (CIRCLE_D / 2);
}

static void select_page(int index) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int count = s_list.count;
    if (count > 0) s_current = (index % count + count) % count;
    const bool unknown = count > 0 && s_power[s_current] == POWER_UNKNOWN;
    s_dirty = true;
    xSemaphoreGive(s_lock);
    if (unknown) post(JOB_READ, s_current, false);
}

static void control_current(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int index = s_current;
    const bool ready = index < s_list.count && s_note[index] != NOTE_BUSY;
    const bool known = ready && s_power[index] != POWER_UNKNOWN;
    xSemaphoreGive(s_lock);
    if (ready) post(known ? JOB_TOGGLE : JOB_READ, index, false);
}

static void on_touch(lv_event_t *e) {
    const lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev || s_cfg_open || s_registration_open) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (code == LV_EVENT_PRESSED) {
        s_press = p;
        s_press_ms = lv_tick_get();
        // Pulled down from the top edge: the system's, never ours (review rule F-05).
        s_pressing_circle = p.y > 40 && in_circle(&p) && s_list.count > 0;
        if (s_pressing_circle) lv_obj_set_style_bg_opa(s_circle, LV_OPA_70, 0);  // shows within 100 ms
        yk_app_input();
        return;
    }
    const int dx = p.x - s_press.x, dy = p.y - s_press.y;
    if (code == LV_EVENT_PRESSING || code == LV_EVENT_PRESS_LOST) {
        if (s_pressing_circle && (abs(dx) > 10 || abs(dy) > 10 || code == LV_EVENT_PRESS_LOST)) {
            s_pressing_circle = false;
            lv_obj_set_style_bg_opa(s_circle, LV_OPA_COVER, 0);
        }
        return;
    }
    if (code != LV_EVENT_RELEASED) return;
    const bool tap = s_pressing_circle && in_circle(&p) && abs(dx) <= 10 && abs(dy) <= 10 &&
                     lv_tick_elaps(s_press_ms) < 1500;
    s_pressing_circle = false;
    lv_obj_set_style_bg_opa(s_circle, LV_OPA_COVER, 0);
    if (s_press.y <= 40) return;
    if (dx > SWIPE_PX || dx < -SWIPE_PX) {
        if ((dx > 0 ? dx : -dx) > (dy > 0 ? dy : -dy)) select_page(s_current + (dx < 0 ? 1 : -1));
        return;
    }
    if (tap) control_current();
}

static void on_cfg_button(lv_event_t *e) {
    (void)e;
    yk_app_input();
    s_want_cfg_toggle = true;  // acted on in the LVGL timer
}

static void on_cfg_action(lv_event_t *e) {
    if (s_cfg_last.phase == MIJIA_FAILED && mijia_net_configured()) {
        yk_app_input();
        open_cfg();
    } else {
        on_cfg_button(e);
    }
}

static void arc(lv_layer_t *layer, int x, int y, int radius, int width, uint32_t color, int start, int end) {
    lv_draw_arc_dsc_t draw;
    lv_draw_arc_dsc_init(&draw);
    draw.center = (lv_point_t){x, y};
    draw.radius = radius;
    draw.width = width;
    draw.color = lv_color_hex(color);
    draw.rounded = true;
    draw.start_angle = start;
    draw.end_angle = end;
    lv_draw_arc(layer, &draw);
}

static void draw_cfg_ring(lv_event_t *e) {
    if (lv_obj_is_hidden(s_cfg_plate)) return;
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t bounds;
    lv_obj_get_coords(s_cfg, &bounds);
    const int cx = bounds.x1 + YK_CX, cy = bounds.y1 + CFG_QR_CY;

    arc(layer, cx, cy, 186, 2, YK_PANEL, 141, 219);
    arc(layer, cx, cy, 186, 2, YK_PANEL, 321, 399);

    // The bars sit beside the QR plate, outside the scanner's quiet zone.
    static const int bars[][3] = {{148, -70, 5}, {158, -48, 9}, {163, -25, 6}, {165, 0, 10},
                                  {163, 25, 7}, {158, 48, 10}, {148, 70, 5}};
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.width = 3;
    line.round_start = line.round_end = true;
    for (int side = -1; side <= 1; side += 2) {
        for (size_t i = 0; i < sizeof(bars) / sizeof(bars[0]); i++) {
            const int x = bars[i][0], y = bars[i][1], half = bars[i][2];
            const int slope = y * half / x;
            line.p1.x = cx + side * (x - half);
            line.p1.y = cy + y - slope;
            line.p2.x = cx + side * (x + half);
            line.p2.y = cy + y + slope;
            line.color = lv_color_hex(i == 3 ? YK_SAGE : YK_INK3);
            lv_draw_line(layer, &line);
        }
    }
}

static void draw_feedback(lv_event_t *e) {
    lv_area_t box;
    lv_obj_get_coords(s_cfg_feedback, &box);
    lv_layer_t *layer = lv_event_get_layer(e);
    const int x = box.x1 + CFG_FEEDBACK_D / 2, y = box.y1 + CFG_FEEDBACK_D / 2;
    const mijia_phase_t phase = s_cfg_last.phase;
    const bool success = phase == MIJIA_READY && s_cfg_last.synced > 0;
    arc(layer, x, y, CFG_FEEDBACK_D / 2 - 2, 2, success ? YK_SAGE : YK_INK3, 0, 360);
    if (success) {
        lv_draw_line_dsc_t tick;
        lv_draw_line_dsc_init(&tick);
        tick.width = 3;
        tick.color = lv_color_hex(YK_SAGE_TEXT);
        tick.round_start = tick.round_end = true;
        tick.p1 = (lv_point_precise_t){x - 8, y - 77};
        tick.p2 = (lv_point_precise_t){x - 2, y - 71};
        lv_draw_line(layer, &tick);
        tick.p1 = tick.p2;
        tick.p2 = (lv_point_precise_t){x + 9, y - 82};
        lv_draw_line(layer, &tick);
    } else if (phase == MIJIA_FAILED) {
        arc(layer, x, y, CFG_FEEDBACK_D / 2 - 2, 3, YK_CORAL, 227, 313);
    } else if (phase == MIJIA_STARTING || phase == MIJIA_VERIFY) {
        arc(layer, x, y, CFG_FEEDBACK_D / 2 - 2, 3, YK_SAGE, 228, 312);
    }
}

static bool draw_provider_qr(const mijia_qr_t *qr) {
    if (!s_cfg_qr_buf || !qr->size) return false;
    // Scale by whole pixels and keep at least four blank modules on every side.
    const int scale = CFG_QR_PLATE / (qr->size + 8);
    const int margin = (CFG_QR_PLATE - qr->size * scale) / 2;
    for (int y = 0; y < CFG_QR_PLATE; y++) {
        uint8_t *row = lv_draw_buf_goto_xy(s_cfg_qr_buf, 0, y);
        memset(row, 0, s_cfg_qr_buf->header.stride);
        if (y < margin || y >= margin + qr->size * scale) continue;
        const int sy = (y - margin) / scale;
        for (int x = 0; x < qr->size * scale; x++) {
            const int bit = sy * qr->size + x / scale;
            if (qr->bits[bit / 8] & (0x80 >> (bit % 8)))
                row[(margin + x) / 8] |= 0x80 >> ((margin + x) % 8);
        }
    }
    lv_canvas_set_draw_buf(s_cfg_scan, s_cfg_qr_buf);
    lv_obj_invalidate(s_cfg_scan);
    return true;
}

static void show_cfg(void) {
    lv_obj_set_hidden(s_cfg, !s_cfg_open);
    if (!s_cfg_open) return;
    mijia_qr_t qr = {0};
    s_cfg_last = mijia_status(&qr);
    const mijia_phase_t phase = s_cfg_last.phase;
    yk_app_keep_screen_on(phase != MIJIA_READY && phase != MIJIA_FAILED);
    bool shown = false;
    const char *button = T("完成", "Done");
    uint32_t button_color = YK_PANEL;
    lv_obj_set_hidden(s_cfg_feedback, phase == MIJIA_SCAN);
    lv_obj_set_hidden(s_cfg_scan, phase != MIJIA_SCAN);
    if (phase == MIJIA_SCAN) {
        button = T("取消", "Cancel");
        lv_label_set_text(s_cfg_title, T("米家扫码授权", "Scan with Xiaomi Home"));
        shown = draw_provider_qr(&qr);
        lv_label_set_text(s_cfg_addr, shown ? T("用米家 App 扫码并确认登录", "Scan and approve in Xiaomi Home")
                                           : T("二维码无法显示，请重试", "QR unavailable. Try again."));
        memset(&qr, 0, sizeof(qr));
    } else if (phase == MIJIA_FAILED) {
        lv_label_set_text(s_cfg_title, T("米家授权未完成", "Authorization incomplete"));
        lv_label_set_text(s_cfg_count, "!");
        lv_obj_set_style_text_color(s_cfg_count, lv_color_hex(YK_CORAL_TEXT), 0);
        const bool standalone = mijia_net_configured();
        lv_label_set_text(s_cfg_caption, standalone ? "" : T("请重新授权", "Try again"));
        lv_label_set_text(s_cfg_addr, standalone ? "" : T("在电脑上重新启动扫码工具", "Restart the setup tool on your computer"));
        button = standalone ? T("重新授权", "Try again") : T("返回", "Back");
        if (standalone) button_color = YK_CORAL;
    } else if (phase != MIJIA_IDLE) {
        const bool done = phase == MIJIA_READY;
        char count[16], hint[96] = "";
        snprintf(count, sizeof(count), "%d", s_cfg_last.synced);
        lv_label_set_text(s_cfg_title, done ? T("米家授权完成", "Xiaomi Home connected")
                                           : phase == MIJIA_VERIFY ? T("正在识别设备", "Finding devices")
                                                             : T("正在连接米家", "Connecting to Xiaomi Home"));
        lv_label_set_text(s_cfg_count, done ? count : "…");
        lv_label_set_text(s_cfg_caption, done ? T("台设备可控制", s_cfg_last.synced == 1 ? "Device ready" : "Devices ready")
                                              : phase == MIJIA_VERIFY ? T("验证局域网连接", "Checking local access")
                                                                : T("获取授权二维码", "Getting a sign-in code"));
        lv_obj_set_style_text_color(s_cfg_count, lv_color_hex(done ? YK_SAGE_TEXT : YK_INK2), 0);
        if (done) {
            const int waiting = s_cfg_last.found - s_cfg_last.synced;
            if (waiting > 0) snprintf(hint, sizeof(hint), T("列表已满，另有 %d 台", "List full · %d more found"), waiting);
            else if (!s_cfg_last.synced) snprintf(hint, sizeof(hint), "%s", T("检查设备是否在同一 Wi-Fi", "Check the devices' Wi-Fi"));
            if (s_cfg_last.synced) {
                button = T("开始控制", "Start controlling");
                button_color = YK_SAGE;
            }
        } else {
            button = T("取消", "Cancel");
        }
        lv_label_set_text(s_cfg_addr, hint);
    } else {
        const bool online = yk_wifi_state() == YK_WIFI_CONNECTED;
        const bool standalone = mijia_net_configured();
        lv_label_set_text(s_cfg_title, T("连接米家设备", "Connect Xiaomi Home"));
        lv_label_set_text(s_cfg_count, online && !standalone ? "USB" : "…");
        lv_obj_set_style_text_color(s_cfg_count, lv_color_hex(YK_INK), 0);
        lv_label_set_text(s_cfg_caption, !online ? T("等待 Wi-Fi", "Waiting for Wi-Fi")
                         : standalone ? T("准备授权", "Preparing authorization") : T("连接电脑", "Connect to a computer"));
        lv_label_set_text(s_cfg_addr, !online ? T("回 Tikpal 设置网络", "Set up Wi-Fi in Tikpal")
                         : standalone ? "" : T("启动电脑端米家授权工具", "Start the Xiaomi Home setup tool"));
        button = T("返回", "Back");
    }
    lv_label_set_text(s_cfg_done_label, button);
    lv_obj_set_style_bg_color(s_cfg_action, lv_color_hex(button_color), 0);
    lv_obj_set_style_text_color(s_cfg_done_label, lv_color_hex(button_color == YK_PANEL ? YK_INK : YK_PAPER), 0);
    lv_obj_set_hidden(s_cfg_plate, !shown);
    lv_obj_invalidate(s_cfg);
}

static void draw_power(lv_event_t *e) {
    lv_area_t box;
    lv_obj_get_coords(s_circle, &box);
    lv_layer_t *layer = lv_event_get_layer(e);
    const int cx = box.x1 + CIRCLE_D / 2, cy = box.y1 + 81;
    const uint32_t color = s_control_on ? YK_SAGE_TEXT : YK_INK;
    arc(layer, cx, box.y1 + CIRCLE_D / 2, CIRCLE_D / 2 - 3, 2, s_control_on ? YK_SAGE : YK_INK3, 0, 360);
    arc(layer, cx, cy, 32, 5, color, 305, 595);
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.p1.x = line.p2.x = cx;
    line.p1.y = cy - 33;
    line.p2.y = cy - 5;
    line.width = 5;
    line.round_start = line.round_end = true;
    line.color = lv_color_hex(color);
    lv_draw_line(layer, &line);
}

static void build(void) {
    lv_obj_clean(s_screen);
    if (s_cfg_qr_buf) lv_draw_buf_destroy(s_cfg_qr_buf);
    s_name = yk_ui_label(s_screen, "", 105, 59, 256, YK_SIZE_HEADING, YK_INK);
    lv_label_set_long_mode(s_name, LV_LABEL_LONG_DOT);

    s_circle = lv_obj_create(s_screen);
    lv_obj_set_size(s_circle, CIRCLE_D, CIRCLE_D);
    lv_obj_set_pos(s_circle, YK_CX - CIRCLE_D / 2, CIRCLE_CY - CIRCLE_D / 2);
    lv_obj_set_style_radius(s_circle, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(s_circle, 0, 0);
    lv_obj_set_style_shadow_width(s_circle, 0, 0);
    lv_obj_set_style_pad_all(s_circle, 0, 0);
    lv_obj_set_clickable(s_circle, false);  // touches go to the screen (on_touch)
    lv_obj_set_scrollable(s_circle, false);
    lv_obj_add_event_cb(s_circle, draw_power, LV_EVENT_DRAW_MAIN, NULL);
    s_big = yk_ui_label(s_circle, "", 0, 127, CIRCLE_D, YK_SIZE_HEADING, YK_INK);

    s_status = yk_ui_label(s_screen, "", 58, 330, 350, YK_SIZE_STATUS, YK_INK2);
    s_swipe = yk_ui_label(s_screen, "", 93, 354, 280, YK_SIZE_MIN, YK_INK2);
    s_manage = yk_ui_button(s_screen, T("+  添加设备", "+  Add devices"), 145, 375, 176, YK_TOUCH_MIN_H, on_cfg_button, NULL, YK_PANEL);
    s_empty[0] = yk_ui_label(s_screen, "", 53, 150, 360, YK_SIZE_HEADING, YK_INK);
    s_empty[1] = yk_ui_label(s_screen, "", 53, 194, 360, YK_SIZE_STATUS, YK_INK2);
    s_empty[2] = yk_ui_button(s_screen, T("添加设备", "Add a device"), 143, 250, 180, 64, on_cfg_button, NULL, YK_CORAL);

    // Pairing overlay, from the authorization QR through the number of devices synced.
    s_cfg = lv_obj_create(s_screen);
    lv_obj_set_size(s_cfg, 466, 466);
    lv_obj_set_pos(s_cfg, 0, 0);
    lv_obj_set_style_bg_color(s_cfg, lv_color_hex(YK_PAPER), 0);
    lv_obj_set_style_border_width(s_cfg, 0, 0);
    lv_obj_set_style_radius(s_cfg, 0, 0);
    lv_obj_set_style_pad_all(s_cfg, 0, 0);
    lv_obj_set_scrollable(s_cfg, false);  // clickable: touches here do not reach the page under it
    lv_obj_add_event_cb(s_cfg, draw_cfg_ring, LV_EVENT_DRAW_MAIN, NULL);
    s_cfg_title = yk_ui_label(s_cfg, "", 95, 42, 276, YK_SIZE_HEADING, YK_INK);
    s_cfg_plate = lv_obj_create(s_cfg);
    lv_obj_remove_style_all(s_cfg_plate);
    lv_obj_set_size(s_cfg_plate, CFG_QR_PLATE, CFG_QR_PLATE);
    lv_obj_set_pos(s_cfg_plate, YK_CX - CFG_QR_PLATE / 2, CFG_QR_CY - CFG_QR_PLATE / 2);
    lv_obj_set_style_bg_color(s_cfg_plate, lv_color_hex(YK_INK), 0);
    lv_obj_set_style_bg_opa(s_cfg_plate, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_cfg_plate, 12, 0);
    lv_obj_set_style_clip_corner(s_cfg_plate, true, 0);
    lv_obj_set_scrollable(s_cfg_plate, false);
    s_cfg_scan = lv_canvas_create(s_cfg_plate);
    s_cfg_qr_buf = lv_draw_buf_create(CFG_QR_PLATE, CFG_QR_PLATE, LV_COLOR_FORMAT_I1, LV_STRIDE_AUTO);
    if (s_cfg_qr_buf) {
        lv_canvas_set_draw_buf(s_cfg_scan, s_cfg_qr_buf);
        lv_canvas_set_palette(s_cfg_scan, 0, lv_color_to_32(lv_color_hex(YK_INK), LV_OPA_COVER));
        lv_canvas_set_palette(s_cfg_scan, 1, lv_color_to_32(lv_color_hex(YK_NIGHT), LV_OPA_COVER));
        lv_obj_center(s_cfg_scan);
    }
    s_cfg_feedback = lv_obj_create(s_cfg);
    lv_obj_remove_style_all(s_cfg_feedback);
    lv_obj_set_size(s_cfg_feedback, CFG_FEEDBACK_D, CFG_FEEDBACK_D);
    lv_obj_set_pos(s_cfg_feedback, YK_CX - CFG_FEEDBACK_D / 2, 221 - CFG_FEEDBACK_D / 2);
    lv_obj_set_style_bg_color(s_cfg_feedback, lv_color_hex(YK_PANEL), 0);
    lv_obj_set_style_bg_opa(s_cfg_feedback, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_cfg_feedback, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_scrollable(s_cfg_feedback, false);
    lv_obj_add_event_cb(s_cfg_feedback, draw_feedback, LV_EVENT_DRAW_MAIN, NULL);
    s_cfg_count = yk_ui_label(s_cfg_feedback, "", 0, 18, CFG_FEEDBACK_D, YK_SIZE_HERO_MIN, YK_SAGE_TEXT);
    s_cfg_caption = yk_ui_label(s_cfg_feedback, "", 0, 152, CFG_FEEDBACK_D, YK_SIZE_STATUS, YK_INK);
    s_cfg_addr = yk_ui_label(s_cfg, "", 80, 351, 306, YK_SIZE_MIN, YK_INK2);
    s_cfg_action = yk_ui_button(s_cfg, T("完成", "Done"), 136, 375, 194, YK_TOUCH_MIN_H, on_cfg_action, NULL, YK_PANEL);
    s_cfg_done_label = lv_obj_get_child(s_cfg_action, 0);
    show_cfg();
}

static void show(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int count = s_list.count, current = s_current;
    char name[PLUG_NAME_MAX];
    snprintf(name, sizeof(name), "%s", count ? s_list.items[current].name : "");
    const power_t power = count ? s_power[current] : POWER_UNKNOWN;
    const note_t note = count ? s_note[current] : NOTE_NONE;
    xSemaphoreGive(s_lock);

    const bool can_add = pairing_available();
    if (can_add || count == 0) s_registration_open = false;
    const bool empty = count == 0 || s_registration_open;
    lv_obj_t *const page[] = {s_name, s_circle, s_status, s_manage};
    for (size_t i = 0; i < sizeof(page) / sizeof(page[0]); i++) lv_obj_set_hidden(page[i], empty);
    lv_obj_set_hidden(s_empty[0], !empty);
    lv_obj_set_hidden(s_empty[1], !empty);
    lv_obj_set_hidden(s_empty[2], !empty || (!can_add && !s_registration_open));
    lv_obj_set_hidden(s_swipe, empty || count < 2);
    if (empty) {
        lv_label_set_text_static(s_empty[0], can_add ? T("还没有设备", "No devices yet")
                                                    : T("请先登记这台设备", "Register this Tikpal Voice"));
        lv_label_set_text_static(s_empty[1], can_add ? T("授权米家，识别局域网设备", "Connect Xiaomi Home to find devices")
                                                    : T("通过 Tikpal 帮助中心\n联系家电开关团队登记",
                                                        "Contact Home Switch support\nthrough the Tikpal Help Center"));
        lv_label_set_text_static(lv_obj_get_child(s_empty[2], 0), can_add ? T("添加设备", "Add a device") : T("返回", "Back"));
        return;
    }

    lv_label_set_text_static(lv_obj_get_child(s_manage, 0), can_add ? T("+  添加设备", "+  Add devices")
                                                                  : T("登记说明", "Registration"));
    lv_label_set_text(s_name, name);
    const bool on = power == POWER_ON;
    s_control_on = on;
    const lv_color_t panel = lv_color_hex(YK_PANEL);
    lv_obj_set_style_bg_color(s_circle, on ? lv_color_mix(lv_color_hex(YK_SAGE), panel, LV_OPA_20) : panel, 0);
    lv_label_set_text(s_big, power == POWER_UNKNOWN ? T("未读取", "Unknown") : on ? T("已开启", "On") : T("已关闭", "Off"));
    lv_obj_set_style_text_color(s_big, lv_color_hex(on ? YK_SAGE_TEXT : YK_INK), 0);
    lv_obj_invalidate(s_circle);

    const yk_wifi_state_t wifi = yk_wifi_state();
    const char *status;
    uint32_t color = YK_INK2;
    if (wifi == YK_WIFI_UNCONFIGURED) status = T("回 Tikpal 设置网络", "Set up Wi-Fi in Tikpal");
    else if (wifi != YK_WIFI_CONNECTED) status = T("正在连网络", "Connecting…");
    else if (note == NOTE_BUSY) status = power == POWER_UNKNOWN ? T("正在读取", "Checking…") : T("正在切换", "Switching…");
    else if (note == NOTE_UNREACHABLE) status = T("连不上这台设备", "Can't reach it"), color = YK_CORAL_TEXT;
    else if (note == NOTE_TOKEN) status = T("无法验证设备，请重新添加", "Couldn't verify. Add it again."), color = YK_CORAL_TEXT;
    else if (note == NOTE_REFUSED) status = T("设备拒绝了开关操作", "The device refused the command"), color = YK_CORAL_TEXT;
    else status = on ? T("点按关闭", "Tap to turn off")
                : power == POWER_OFF ? T("点按开启", "Tap to turn on")
                                     : T("点按读取状态", "Tap to check");
    lv_label_set_text(s_status, status);
    lv_obj_set_style_text_color(s_status, lv_color_hex(color), 0);
    if (count > 1) {
        char pages[40];
        snprintf(pages, sizeof(pages), T("左右滑动  ·  %d/%d", "Swipe  ·  %d/%d"), current + 1, count);
        lv_label_set_text(s_swipe, pages);
    }
}

/** Opens one authorization attempt. */
static void open_cfg(void) {
    mijia_reset(true);
    s_cfg_opened_ms = lv_tick_get();
    s_cfg_open = true;
    show_cfg();
}

static void close_cfg(void) {
    mijia_reset(false);
    s_cfg_open = false;
    yk_app_keep_screen_on(false);
    show_cfg();
    s_dirty = true;
}

/** LVGL timer: runs with the board lock held. */
static void tick(lv_timer_t *timer) {
    (void)timer;
    static yk_wifi_state_t last_wifi = YK_WIFI_OFF;
    const yk_wifi_state_t wifi = yk_wifi_state();
    if (wifi != last_wifi) {
        // Connected now: read the page we are on.
        if (wifi == YK_WIFI_CONNECTED && s_list.count && s_power[s_current] == POWER_UNKNOWN) post(JOB_READ, s_current, false);
        if (s_cfg_open) show_cfg();
        last_wifi = wifi;
        s_dirty = true;
    }
    if (s_key_tap) {
        s_key_tap = false;
        if (s_cfg_open) close_cfg();
        else if (s_registration_open) {
            s_registration_open = false;
            s_dirty = true;
        }
        else control_current();
    }
    if (s_want_cfg_toggle) {
        s_want_cfg_toggle = false;
        if (s_cfg_open) close_cfg();
        else if (pairing_available()) open_cfg();
        else {
            s_registration_open = !s_registration_open;
            s_dirty = true;
        }
    }
    if (s_cfg_open && lv_tick_elaps(s_cfg_opened_ms) >= CFG_TIMEOUT_MS) close_cfg();
    if (s_cfg_open) {
        const mijia_status_t status = mijia_status(NULL);
        if (status.phase == MIJIA_IDLE && wifi == YK_WIFI_CONNECTED) mijia_net_start();
        if (status.phase != s_cfg_last.phase || status.run != s_cfg_last.run || status.synced != s_cfg_last.synced)
            show_cfg();
    }
    if (s_rebuild) {
        s_rebuild = false;
        build();
        s_dirty = true;
    }
    if (s_dirty) {
        s_dirty = false;
        show();
    }
}

// ---------------------------------------------------------------- side key, leaving, launch

static bool on_key(const yk_key_event_t *ev, void *ctx) {
    (void)ctx;
    if (ev->type == YK_KEY_TAP) {
        s_key_tap = true;  // acted on in the LVGL timer: switch (or close the config page)
        return true;
    }
    if (ev->type == YK_KEY_HOLD) {
        s_want_cfg_toggle = true;  // the config page
        return true;
    }
    return false;  // the double click is the app ring
}

static void on_leave(void *ctx) {
    (void)ctx;
    if (s_result[0]) yk_app_set_result(s_result, NULL);  // what was switched, for Yay to say
}

/** {"action":"on|off|toggle","device":"台灯"} from Yay. */
static void apply_launch(const yk_launch_t *launch) {
    cJSON *params = cJSON_Parse(launch->params);
    const char *action = cJSON_GetStringValue(cJSON_GetObjectItem(params, "action"));
    const char *device = cJSON_GetStringValue(cJSON_GetObjectItem(params, "device"));
    int index = s_current;
    if (device) {
        const int found = plug_list_find(&s_list, device);
        if (found >= 0) index = found;
    }
    if (s_list.count) {
        s_current = index;
        if (action && !strcmp(action, "on")) post(JOB_SET, index, true);
        else if (action && !strcmp(action, "off")) post(JOB_SET, index, false);
        else if (action && !strcmp(action, "toggle")) post(JOB_TOGGLE, index, false);
    }
    printf("HOME_SWITCH_LAUNCH action=%s found=%d\n", action ? action : "-", device ? plug_list_find(&s_list, device) >= 0 : -1);
    cJSON_Delete(params);
}

// ---------------------------------------------------------------- managing devices (mi_plug.h): USB

static const char *const NOTES[] = {[NOTE_BUSY] = "busy", [NOTE_UNREACHABLE] = "unreachable", [NOTE_TOKEN] = "token",
                                    [NOTE_REFUSED] = "refused"};

/** With s_lock held. */
static void describe_locked(cJSON *reply) {
    cJSON *arr = cJSON_AddArrayToObject(reply, "devices");
    for (int i = 0; i < s_list.count; i++) {
        const plug_t *p = &s_list.items[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", p->name);
        cJSON_AddStringToObject(o, "ip", p->ip);
        cJSON_AddStringToObject(o, "model", p->model);
        cJSON_AddNumberToObject(o, "siid", p->siid);
        cJSON_AddNumberToObject(o, "piid", p->piid);
        cJSON_AddStringToObject(o, "power", s_power[i] == POWER_ON ? "on" : s_power[i] == POWER_OFF ? "off" : "unknown");
        if (s_note[i] != NOTE_NONE) cJSON_AddStringToObject(o, "note", NOTES[s_note[i]]);
        cJSON_AddItemToArray(arr, o);  // the token never goes out
    }
    cJSON_AddNumberToObject(reply, "current", s_current);
}

void mp_describe(cJSON *reply) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    describe_locked(reply);
    xSemaphoreGive(s_lock);
}

static int number_or(const cJSON *args, const char *key, int fallback) {
    const cJSON *v = cJSON_GetObjectItem(args, key);
    return cJSON_IsNumber(v) ? v->valueint : fallback;
}

esp_err_t mp_add(const cJSON *args, const char **field, bool *replaced) {
    plug_t p = {0};
    const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(args, "name"));
    const char *ip = cJSON_GetStringValue(cJSON_GetObjectItem(args, "ip"));
    const char *token = cJSON_GetStringValue(cJSON_GetObjectItem(args, "token"));
    const char *model = cJSON_GetStringValue(cJSON_GetObjectItem(args, "model"));
    snprintf(p.name, sizeof(p.name), "%s", n ? n : "");
    snprintf(p.ip, sizeof(p.ip), "%s", ip ? ip : "");
    snprintf(p.token, sizeof(p.token), "%s", token ? token : "");
    snprintf(p.model, sizeof(p.model), "%s", model ? model : "");
    const int siid = number_or(args, "siid", 2), piid = number_or(args, "piid", 1);
    p.siid = (uint8_t)(siid > 0 && siid < 256 ? siid : 0);
    p.piid = (uint8_t)(piid > 0 && piid < 256 ? piid : 0);
    const char *bad = plug_check(&p);
    if (bad || (n && strlen(n) >= PLUG_NAME_MAX) || (token && strlen(token) != 32)) {
        if (field) *field = bad ? bad : (token && strlen(token) != 32) ? "token" : "name";
        memset(&p, 0, sizeof(p));
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int before = plug_list_find(&s_list, p.name);
    const bool same = before >= 0 && !strcmp(s_list.items[before].name, p.name);
    const bool ok = plug_list_put(&s_list, &p);
    int at = -1;
    if (ok) {
        for (int i = 0; i < s_list.count; i++)
            if (!strcmp(s_list.items[i].name, p.name)) at = i;
        s_power[at] = POWER_UNKNOWN, s_note[at] = NOTE_NONE;
        s_current = at;
        store_save();
    }
    xSemaphoreGive(s_lock);
    memset(&p, 0, sizeof(p));
    if (!ok) return ESP_ERR_NO_MEM;
    if (replaced) *replaced = same;
    s_rebuild = true;
    post(JOB_READ, at, false);
    return ESP_OK;
}

/** Exact match only. A spoken shortcut can still match another device's alias. */
static int exact_name(const char *name) {
    for (int i = 0; i < s_list.count; i++)
        if (!strcmp(s_list.items[i].name, name)) return i;
    return -1;
}

esp_err_t mp_add_verified(const plug_t *p, bool on) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int at = -1;
    for (int i = 0; i < s_list.count; i++) {
        const plug_t *kept = &s_list.items[i];
        if (kept->device_id == p->device_id ||
            (!kept->device_id && !strcmp(kept->ip, p->ip) && !strcasecmp(kept->token, p->token))) at = i;
    }
    esp_err_t err = ESP_OK;
    if (at < 0 && s_list.count == PLUG_MAX) err = ESP_ERR_NO_MEM;
    else {
        char alias[PLUG_NAME_MAX];
        snprintf(alias, sizeof(alias), "%s", at < 0 ? p->name : s_list.items[at].name);
        if (at < 0) {
            for (int suffix = 2; exact_name(alias) >= 0; suffix++) {
                int len = (int)sizeof(alias) - 4;  // room for the space and up to two digits (PLUG_MAX)
                while (((unsigned char)p->name[len] & 0xc0) == 0x80) len--;
                snprintf(alias, sizeof(alias), "%.*s %d", len, p->name, suffix);
            }
        }
        if (at < 0) at = s_list.count++;
        s_list.items[at] = *p;
        strcpy(s_list.items[at].name, alias);
        s_power[at] = on ? POWER_ON : POWER_OFF;
        s_note[at] = NOTE_NONE;
        if (s_list.count == 1) s_current = at;
        store_save();
        s_rebuild = true;
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t mp_remove(const char *name) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int at = -1;
    for (int i = 0; i < s_list.count; i++)
        if (!strcmp(s_list.items[i].name, name)) at = i;
    const bool ok = at >= 0 && plug_list_remove(&s_list, name);
    if (ok) {
        for (int i = at; i < PLUG_MAX - 1; i++) s_power[i] = s_power[i + 1], s_note[i] = s_note[i + 1];
        s_power[PLUG_MAX - 1] = POWER_UNKNOWN, s_note[PLUG_MAX - 1] = NOTE_NONE;
        if (s_current >= s_list.count) s_current = s_list.count ? s_list.count - 1 : 0;
        store_save();
    }
    xSemaphoreGive(s_lock);
    if (!ok) return ESP_ERR_NOT_FOUND;
    s_rebuild = true;
    return ESP_OK;
}

esp_err_t mp_rename(const char *name, const char *new_name) {
    if (!new_name[0] || strlen(new_name) >= PLUG_NAME_MAX) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int at = -1, taken = -1;
    for (int i = 0; i < s_list.count; i++) {
        if (!strcmp(s_list.items[i].name, name)) at = i;
        if (!strcmp(s_list.items[i].name, new_name)) taken = i;
    }
    esp_err_t err = at < 0 ? ESP_ERR_NOT_FOUND : taken >= 0 && taken != at ? ESP_ERR_INVALID_STATE : ESP_OK;
    if (err == ESP_OK) {
        snprintf(s_list.items[at].name, sizeof(s_list.items[at].name), "%s", new_name);
        store_save();
    }
    xSemaphoreGive(s_lock);
    if (err == ESP_OK) s_dirty = true;
    return err;
}

esp_err_t mp_switch(const char *name, int on) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int at = name ? plug_list_find(&s_list, name) : (s_list.count ? s_current : -1);
    xSemaphoreGive(s_lock);
    if (at < 0) return ESP_ERR_NOT_FOUND;
    if (on < 0) post(JOB_TOGGLE, at, false);
    else post(JOB_SET, at, on == 1);
    return ESP_OK;
}

// ---------------------------------------------------------------- yk cmd homeswitch.*: the same over USB

static esp_err_t plug_command(const char *name, const cJSON *args, cJSON *reply, const char **code) {
    if (!strcmp(name, "homeswitch.mijia.ca")) {
        esp_err_t err = mijia_net_prepare_ca(args);
        if (err != ESP_OK) *code = "BAD_PAIRING_DATA";
        return err;
    }
    if (!strcmp(name, "homeswitch.mijia.configure")) {
        esp_err_t err = mijia_net_configure(args);
        if (err == ESP_OK) s_dirty = true;
        else *code = err == ESP_ERR_INVALID_ARG ? "BAD_PAIRING_DATA" : "SAVE_FAILED";
        return err;
    }
    if (!strcmp(name, "homeswitch.mijia")) {
        const char *op = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "op"));
        if (op && !strcmp(op, "start") && yk_wifi_state() != YK_WIFI_CONNECTED) {
            *code = "WIFI_NOT_READY";
            return ESP_ERR_INVALID_STATE;
        }
        return mijia_command(args, reply, code);
    }
    const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(args, "name"));
    esp_err_t err;
    if (!strcmp(name, "homeswitch.add")) {
        const char *field = NULL;
        bool replaced = false;
        err = mp_add(args, &field, &replaced);
        if (err == ESP_ERR_INVALID_ARG) cJSON_AddStringToObject(reply, "field", field ? field : "name");
        if (err == ESP_OK) cJSON_AddBoolToObject(reply, "replaced", replaced);
    } else if (!strcmp(name, "homeswitch.remove")) {
        err = n ? mp_remove(n) : ESP_ERR_INVALID_ARG;
    } else if (!strcmp(name, "homeswitch.rename")) {
        const char *to = cJSON_GetStringValue(cJSON_GetObjectItem(args, "to"));
        err = n && to ? mp_rename(n, to) : ESP_ERR_INVALID_ARG;
    } else if (!strcmp(name, "homeswitch.set")) {  // {"name"?, "on": true|false}; no "on": the other way
        const cJSON *on = cJSON_GetObjectItem(args, "on");
        err = mp_switch(n, cJSON_IsBool(on) ? cJSON_IsTrue(on) : -1);
    } else if (!strcmp(name, "homeswitch.list")) {
        err = ESP_OK;
    } else {
        *code = "UNKNOWN_COMMAND";
        return ESP_ERR_NOT_SUPPORTED;
    }
    switch (err) {
    case ESP_OK: mp_describe(reply); break;
    case ESP_ERR_INVALID_ARG: *code = "BAD_DEVICE"; break;
    case ESP_ERR_INVALID_STATE: *code = "NAME_TAKEN"; break;
    case ESP_ERR_NO_MEM: *code = "FULL"; break;
    default: *code = "NOT_FOUND"; break;
    }
    return err;
}

static esp_err_t on_command(const char *name, const cJSON *args, cJSON *reply, const char **code, void *ctx) {
    (void)ctx;
    yk_app_input();
    esp_err_t err = yk_app_command(name, args, reply, code);  // app.exit, app.recovery, app.status
    if (err != ESP_ERR_NOT_SUPPORTED) return err;
    err = yk_wifi_command(name, args, reply, code);  // wifi.scan, wifi.join (the shared network)
    if (err != ESP_ERR_NOT_FOUND) return err;
    return plug_command(name, args, reply, code);
}

// ---------------------------------------------------------------- console, start-up

static int heap_cmd(int argc, char **argv) {
    (void)argc, (void)argv;
    printf("HEAP internal=%u internal_min=%u psram=%u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

static void start_console(void) {
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    cfg.prompt = APP_SLUG ">";
    cfg.task_stack_size = 8192;
    cfg.max_cmdline_length = 1024;  // public base64 CA certificate during USB enrollment
    esp_console_dev_usb_serial_jtag_config_t usb = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&usb, &cfg, &repl));
    esp_console_register_help_command();
    ESP_ERROR_CHECK(yk_link_register_console());
    ESP_ERROR_CHECK(yk_app_register_console());
    ESP_ERROR_CHECK(yk_wifi_register_console());
    yk_ui_register_snapshot();
    const esp_console_cmd_t heap = {.command = "heap", .help = "available memory", .func = heap_cmd};
    ESP_ERROR_CHECK(esp_console_cmd_register(&heap));
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
}

void app_main(void) {
    // 1. NVS: never erased (shared with every app; it holds the Wi-Fi credentials).
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) ESP_LOGE(TAG, "NVS unavailable (%s); running without saved devices", esp_err_to_name(err));
    // 2. yaykit_app first (crash loop guard, the double click home, the battery guard).
    ESP_ERROR_CHECK(yk_app_start(&(yk_app_config_t){.slug = APP_SLUG, .version = APP_VERSION}));
    yk_app_on_leave(on_leave, NULL);
    s_en = yk_app_english();
    s_lock = xSemaphoreCreateMutex();
    mijia_init();
    mijia_net_init();
    s_jobs = xQueueCreate(4, sizeof(job_t));
    store_load();
    // 3. Board and screen (dark until the first frame), then the side key.
    if (!board_display_start_opts(&(board_display_opts_t){.start_dark = true})) {
        ESP_LOGE(TAG, "display failed");
        return;
    }
    board_rtc_init();
    ESP_ERROR_CHECK(yk_key_init(&(yk_key_config_t){.delay_tap = true}));
    ESP_ERROR_CHECK(yk_app_on_key(on_key, NULL));
    // 4. Yaykit Link: `yk info` and `yk cmd` over USB (BLE stays off).
    const yk_link_config_t link = {.board = "tikpal-r1", .app_slug = APP_SLUG, .app_version = APP_VERSION,
                                   .layout = "yaykit-v1", .idle_seconds = 90, .on_command = on_command};
    ESP_ERROR_CHECK(yk_link_init(&link));
    // 5. Launch parameters from Yay (read once; acted on by the worker once Wi-Fi is up).
    yk_launch_t launch;
    const bool launched = yk_app_launch(&launch) == ESP_OK && launch.present;

    // 6. The screen; then confirm the image.
    board_lock(-1);
    ESP_ERROR_CHECK(cjk_font_init());
    s_screen = lv_obj_create(NULL);
    lv_obj_set_scrollable(s_screen, false);
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(YK_PAPER), 0);
    lv_obj_add_event_cb(s_screen, on_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_screen, on_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_screen, on_touch, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(s_screen, on_touch, LV_EVENT_RELEASED, NULL);
    s_rebuild = false;
    build();
    show();
    lv_screen_load(s_screen);
    lv_refr_now(NULL);
    board_brightness_set(yk_app_brightness());
    if (yk_hint_should(YK_HINT_APPS)) yk_hint_show(s_screen, YK_HINT_APPS, NULL);
    lv_timer_create(tick, 50, NULL);
    board_unlock();
    // 7. The console, then ready; the worker (its stack in internal RAM: it writes NVS) and Wi-Fi last.
    start_console();
    yk_app_ready();
    xTaskCreate(worker, "homeswitch", 6144, NULL, 4, NULL);
    ESP_ERROR_CHECK(yk_wifi_start());
    if (launched) apply_launch(&launch);
}
