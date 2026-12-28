// 小应用场景在 RLCD（400x300 单色）上的 LVGL 8 画布渲染与顶层覆盖层。
#include "miniapp.h"
#include "miniapp_platform.h"

#include "app_display_config.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "ui_fonts.h"
#include "ui_task_notify.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <mutex>

namespace {

constexpr const char *kTag = "miniapp_ui";
constexpr int64_t kMinFrameIntervalUs = 33000;  // 约 30fps 上限，保护 RLCD 刷新

std::mutex s_scene_mutex;
miniapp_scene_t *s_pending = nullptr;
miniapp_scene_t *s_visible = nullptr;
std::atomic<uint32_t> s_submitted{0};
std::atomic<uint32_t> s_applied{0};
std::atomic<bool> s_frame_pending{false};
std::atomic<bool> s_overlay_open{false};

lv_obj_t *s_canvas = nullptr;
lv_color_t *s_canvas_buf = nullptr;
std::atomic<bool> s_overlay_created{false};
int64_t s_last_render_us = 0;

lv_color_t map_color(uint32_t rgb)
{
    const uint32_t r = (rgb >> 16) & 0xFF;
    const uint32_t g = (rgb >> 8) & 0xFF;
    const uint32_t b = rgb & 0xFF;
    // 反射式单色屏：亮色 -> 白，暗色 -> 黑
    const uint32_t luma = (r * 299 + g * 587 + b * 114) / 1000;
    return luma >= 128 ? lv_color_white() : lv_color_black();
}

void draw_shape(const miniapp_shape_t &s)
{
    if (!s_canvas || s.opacity == 0) {
        return;
    }
    if (s.kind == MINIAPP_SHAPE_LINE) {
        lv_draw_line_dsc_t d;
        lv_draw_line_dsc_init(&d);
        lv_point_t pts[2] = {
            {static_cast<lv_coord_t>(s.x), static_cast<lv_coord_t>(s.y)},
            {static_cast<lv_coord_t>(s.w), static_cast<lv_coord_t>(s.h)},
        };
        d.color = map_color(s.color);
        d.opa = LV_OPA_COVER;
        d.width = s.width > 0 ? s.width : 1;
        lv_canvas_draw_line(s_canvas, pts, 2, &d);
    } else if (s.kind == MINIAPP_SHAPE_ARC) {
        if (s.start_angle == s.end_angle) {
            return;
        }
        lv_draw_arc_dsc_t d;
        lv_draw_arc_dsc_init(&d);
        d.color = map_color(s.color);
        d.opa = LV_OPA_COVER;
        d.width = s.width > 0 ? s.width : 1;
        d.rounded = s.rounded;
        lv_canvas_draw_arc(s_canvas,
                           s.x,
                           s.y,
                           s.w,
                           s.start_angle,
                           s.end_angle,
                           &d);
    } else {
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = map_color(s.color);
        d.bg_opa = s.fill ? LV_OPA_COVER : LV_OPA_TRANSP;
        d.border_color = map_color(s.border_color);
        d.border_width = s.fill ? 0 : (s.width > 0 ? s.width : 1);
        d.border_opa = LV_OPA_COVER;
        d.radius = s.kind == MINIAPP_SHAPE_CIRCLE ? LV_RADIUS_CIRCLE
                                                  : (s.rounded ? s.radius : 0);
        if (s.kind == MINIAPP_SHAPE_CIRCLE) {
            lv_canvas_draw_rect(s_canvas,
                                s.x - s.w,
                                s.y - s.w,
                                2 * s.w,
                                2 * s.w,
                                &d);
        } else {
            lv_canvas_draw_rect(s_canvas, s.x, s.y, s.w, s.h, &d);
        }
    }
}

void draw_text(const miniapp_text_t &t)
{
    if (!s_canvas || t.opacity == 0 || t.text[0] == '\0') {
        return;
    }
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.font = &zh_font_16;
    d.color = map_color(t.color);
    d.opa = LV_OPA_COVER;
    lv_point_t size = {};
    const lv_coord_t max_w = t.width > 0 ? t.width : LV_COORD_MAX;
    lv_txt_get_size(&size, t.text, d.font, 0, 0, max_w, LV_TEXT_FLAG_NONE);
    lv_coord_t x = t.x;
    if (t.align == 1) {  // center
        x = t.x + (static_cast<lv_coord_t>(t.width) - size.x) / 2;
    } else if (t.align == 2) {  // right
        x = t.x + static_cast<lv_coord_t>(t.width) - size.x;
    }
    if (x < 0) {
        x = 0;
    }
    lv_canvas_draw_text(s_canvas,
                        x,
                        t.y,
                        t.width > 0 ? t.width : size.x,
                        &d,
                        t.text);
}

void render_scene(const miniapp_scene_t *scene)
{
    if (!s_canvas || !scene) {
        return;
    }
    lv_canvas_fill_bg(s_canvas, map_color(scene->background), LV_OPA_COVER);
    unsigned shape = 0;
    unsigned text = 0;
    while (shape < scene->shape_count || text < scene->text_count) {
        const bool take_shape =
            shape < scene->shape_count &&
            (text == scene->text_count || !scene->ordered ||
             scene->shapes[shape].order < scene->texts[text].order);
        if (take_shape) {
            draw_shape(scene->shapes[shape++]);
        } else {
            draw_text(scene->texts[text++]);
        }
    }
}

void create_overlay()
{
    if (s_overlay_created) {
        return;
    }
    if (!s_canvas_buf) {
        s_canvas_buf = static_cast<lv_color_t *>(heap_caps_malloc(
            static_cast<size_t>(kDisplayWidth) * kDisplayHeight * sizeof(lv_color_t),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (!s_canvas_buf) {
        ESP_LOGW(kTag, "小应用画布缓冲分配失败");
        return;
    }
    s_canvas = lv_canvas_create(lv_layer_top());
    if (!s_canvas) {
        return;
    }
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_canvas_set_buffer(s_canvas,
                         s_canvas_buf,
                         kDisplayWidth,
                         kDisplayHeight,
                         LV_IMG_CF_TRUE_COLOR);
    lv_obj_clear_flag(s_canvas, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_canvas);
    s_overlay_created = true;
    ESP_LOGI(kTag, "小应用覆盖层已创建");
}

void destroy_overlay()
{
    if (s_canvas) {
        lv_obj_del(s_canvas);
        s_canvas = nullptr;
    }
    s_overlay_created = false;
    ESP_LOGI(kTag, "小应用覆盖层已关闭");
}

} // namespace

extern "C" int miniapp_ui_init(void)
{
    if (!s_pending) {
        s_pending = static_cast<miniapp_scene_t *>(miniapp_calloc(1, sizeof(miniapp_scene_t)));
    }
    if (!s_visible) {
        s_visible = static_cast<miniapp_scene_t *>(miniapp_calloc(1, sizeof(miniapp_scene_t)));
    }
    if (!s_pending || !s_visible) {
        free(s_pending);
        free(s_visible);
        s_pending = nullptr;
        s_visible = nullptr;
        return -1;
    }
    return 0;
}

extern "C" int miniapp_ui_open(void)
{
    s_overlay_open.store(true, std::memory_order_release);
    notify_ui_task();
    return 0;
}

extern "C" int miniapp_ui_close(void)
{
    s_overlay_open.store(false, std::memory_order_release);
    notify_ui_task();
    return 0;
}

extern "C" int miniapp_ui_present(const miniapp_scene_t *scene)
{
    if (!s_pending || !scene) {
        return -1;
    }
    {
        std::lock_guard<std::mutex> lock(s_scene_mutex);
        miniapp_scene_copy(s_pending, scene);
        s_submitted.fetch_add(1, std::memory_order_acq_rel);
        s_frame_pending.store(true, std::memory_order_release);
    }
    notify_ui_task();
    return 0;
}

extern "C" int miniapp_ui_wait_frame(uint32_t timeout_ms)
{
    const TickType_t start = xTaskGetTickCount();
    const TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
    while ((xTaskGetTickCount() - start) <= timeout) {
        if (s_applied.load(std::memory_order_acquire) >= s_submitted.load(std::memory_order_acquire) &&
            s_overlay_created) {
            return 0;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return -1;
}

// 由 ui_task 在持有 Lvgl_lock 时调用；返回 true 表示需要 lv_refr_now。
extern "C" bool miniapp_ui_service(void)
{
    bool refresh = false;
    if (!s_overlay_open.load(std::memory_order_acquire)) {
        if (s_overlay_created) {
            destroy_overlay();
            refresh = true;
        }
        return refresh;
    }
    if (!s_overlay_created) {
        create_overlay();
        refresh = true;
    }
    if (!s_overlay_created) {
        return refresh;
    }
    if (!s_frame_pending.load(std::memory_order_acquire)) {
        return refresh;
    }
    const int64_t now = esp_timer_get_time();
    if (s_last_render_us != 0 && now - s_last_render_us < kMinFrameIntervalUs &&
        s_applied.load(std::memory_order_acquire) > 0) {
        // 让 Lua 下一帧合并刷新，不阻塞 Lua 任务
        return refresh;
    }
    {
        std::lock_guard<std::mutex> lock(s_scene_mutex);
        miniapp_scene_copy(s_visible, s_pending);
        s_frame_pending.store(false, std::memory_order_release);
        s_applied.store(s_submitted.load(std::memory_order_acquire), std::memory_order_release);
    }
    render_scene(s_visible);
    lv_obj_invalidate(s_canvas);
    s_last_render_us = now;
    refresh = true;
    return refresh;
}
