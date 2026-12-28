// 小米便签页面 — 从 noteapi 同步笔记列表，墨水屏显示。
#include "ui_xiaomi_notes.h"
#include "ui_work_pages.h"
#include "ui_work_status.h"
#include "ui_widgets.h"
#include "ui_battery.h"
#include "ui_fonts.h"
#include "ui_page_state.h"
#include "ui_work_page_layout.h"
#include "work_page_ids.h"
#include "xiaomi_note_state.h"
#include "xiaomi_note_client.h"
#include "app_event_group.h"

#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

namespace {
constexpr char kTag[] = "ui_notes";

// 布局常量（400x300 反射式 LCD）
constexpr int kTitleX = 16;
constexpr int kTitleY = 62;
constexpr int kStatsX = 300;  // 统计/状态文字 X（右对齐）
constexpr int kScrollX = 12;
constexpr int kScrollY = 82;
constexpr int kScrollW = 376;
constexpr int kScrollH = 210;  // 微调: 82+210=292, 底部留 8px
constexpr int kCardPadX = 8;
constexpr int kCardPadY = 8;  // 增大防圆角截断
constexpr int kCardBorderW = 1;
constexpr int kCardRadius = 4;
constexpr int kIndexW = 22;  // 序号列宽
// zh_font_16 实测行高 17px；文本框高度按行高算，文字才不会偏上/偏下。
constexpr int kTextLineH = 17;
constexpr int kSubjectH = kTextLineH;
constexpr int kSnippetH = kTextLineH;
constexpr int kDateW = 56;
constexpr int kCardGap = 4;  // 卡片间距
// 卡片略窄于滚动容器，两侧各留 4px 呼吸；x 取对称偏移保证水平居中。
constexpr int kCardW = kScrollW - 8;
constexpr int kCardX = (kScrollW - kCardW) / 2;
constexpr int kPageItems = 4;  // 每页显示条数
// Card total height = pad_top + subject + gap + snippet + pad_bottom
constexpr int kCardH = kCardPadY + kSubjectH + 3 + kSnippetH + kCardPadY;
// One page scroll step
constexpr int kPageScrollStep = (kCardH + kCardGap) * kPageItems;

// ★ 建卡上限：视口只容得下 kPageItems 条，多建的在屏幕外纯属浪费。
//   实测便签缓存有 116 条 → 原实现建 116 张卡（每卡 4 个 LVGL 对象 ≈ 464 个），
//   在持 LVGL 锁的渲染线程里同步建，就是"切到便签页卡好几秒"的主因。
//   留 2 页余量（选中项翻页时下一屏已经就绪），其余靠 pad_bottom 撑出滚动高度。
//   代价从 O(条目数) 降到 O(1) —— 116 条和 1000 条一样快。
constexpr int kMaxBuiltCards = kPageItems * 2;

lv_obj_t *s_screen = nullptr;
lv_obj_t *s_title_label = nullptr;
lv_obj_t *s_stats_label = nullptr;  // 右侧统计/状态
lv_obj_t *s_empty_label = nullptr;
lv_obj_t *s_scroll = nullptr;

// 选中项状态
int s_selected_index = 0;           // 当前选中的可见卡片索引
// 按 kXiaomiNoteMaxEntries(=500) 开的表一律放 PSRAM，不占内部 SRAM。
// 只被 UI 任务读写，UI 任务不写 flash，PSRAM 不会遭遇 cache 关闭。
int *s_visible_indices = nullptr;   // [kMaxCards]，可见条目 → snapshot 索引映射
bool s_detail_open = false;
// 详情浮层控件
lv_obj_t *s_detail_overlay = nullptr;
lv_obj_t *s_detail_subject = nullptr;
lv_obj_t *s_detail_snippet = nullptr;
lv_obj_t *s_detail_date = nullptr;
lv_obj_t *s_detail_hint = nullptr;
XiaomiNoteEntry s_detail_entry = {};  // 缓存当前查看的条目
bool s_content_displayed = false;     // 是否已显示完整内容

struct NoteCardWidgets {
    lv_obj_t *card;
    lv_obj_t *index_label;   // 序号 "1." —— 选中态也要反色，否则黑底上看不清
    lv_obj_t *subject;
    lv_obj_t *snippet;
    lv_obj_t *date_label;
};
constexpr size_t kMaxCards = kXiaomiNoteMaxEntries;
NoteCardWidgets *s_cards = nullptr;    // [kMaxCards]，PSRAM
size_t s_card_count = 0;               // 实际建出的 LVGL 卡片数（≤ kMaxBuiltCards）
// ★ 可见条目总数（= 该建多少张卡，但实际只建前 kMaxBuiltCards 张）。
//   s_card_count 不能再兼职"列表长度"：窗口化之后它恒 ≤ 8，
//   而 ensure_visible()/统计标签需要的是真实条目数。
size_t s_visible_total = 0;
XiaomiNoteSyncStatus s_last_status = XiaomiNoteSyncStatus::kIdle;
uint32_t s_last_snapshot_version = 0;
TickType_t s_last_periodic_sync_tick = 0;
constexpr TickType_t kPeriodicSyncIntervalTicks = pdMS_TO_TICKS(60000);

// 两个大表从 PSRAM 惰性分配。失败不致命：取用点都有 nullptr 保护。
void ensure_psram_tables()
{
    if (!s_cards) {
        s_cards = static_cast<NoteCardWidgets *>(heap_caps_calloc(
            kMaxCards, sizeof(NoteCardWidgets), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!s_cards) {
            ESP_LOGE(kTag, "s_cards PSRAM alloc failed (%u bytes)",
                     static_cast<unsigned>(kMaxCards * sizeof(NoteCardWidgets)));
        }
    }
    if (!s_visible_indices) {
        s_visible_indices = static_cast<int *>(heap_caps_malloc(
            kMaxCards * sizeof(int), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (s_visible_indices) {
            for (size_t i = 0; i < kMaxCards; i++) s_visible_indices[i] = -1;
        } else {
            ESP_LOGE(kTag, "s_visible_indices PSRAM alloc failed");
        }
    }
}

void destroy_cards()
{
    if (!s_cards) return;
    for (size_t i = 0; i < s_card_count; i++) {
        if (s_cards[i].card) {
            lv_obj_del(s_cards[i].card);
        }
    }
    memset(s_cards, 0, sizeof(NoteCardWidgets) * kMaxCards);
    s_card_count = 0;
}

void format_date(char *buf, size_t buf_size, uint32_t epoch_sec)
{
    if (epoch_sec == 0) {
        buf[0] = '\0';
        return;
    }
    struct tm t = {};
    time_t tt = static_cast<time_t>(epoch_sec);
    localtime_r(&tt, &t);
    snprintf(buf, buf_size, "%02d-%02d %02d:%02d",
             t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
}

// 将 snippet 中的 [图片] 标记替换为 [图片N]（递增序号）
void replace_image_markers(char *out, size_t out_size, const char *in)
{
    size_t di = 0;
    int img_count = 0;
    const char marker[] = "[图片]";
    for (const char *p = in; *p && di < out_size - 1; ) {
        if (*p == '\n' || *p == '\r') {
            out[di++] = ' ';
            p++;
        } else if (strncmp(p, marker, sizeof(marker) - 1) == 0) {
            img_count++;
            int n = snprintf(out + di, out_size - di, "[图片%d]", img_count);
            if (n > 0 && di + n < out_size) di += n;
            p += sizeof(marker) - 1;
        } else {
            out[di++] = *p++;
        }
    }
    out[di] = '\0';
}

void apply_card_styles()
{
    if (!s_cards) return;
    for (size_t i = 0; i < s_card_count; i++) {
        if (!s_cards[i].card) continue;
        bool sel = (static_cast<int>(i) == s_selected_index);

        lv_obj_set_style_bg_color(s_cards[i].card, sel ? lv_color_black() : lv_color_white(), LV_PART_MAIN);
        lv_obj_set_style_border_color(s_cards[i].card,
            sel ? lv_color_black() : lv_color_make(0xBB, 0xBB, 0xBB), LV_PART_MAIN);

        // ★ 遍历卡片全部子对象统一反色，而不是逐个字段手动设。
        //   原因：子对象的 text_color 在创建时已显式设过，父对象改背景
        //   不会覆盖它们，漏掉任何一个都会"只反色一部分"。
        //   之前序号 "1." 就被漏成 0xBB，在黑底上几乎看不见。
        //   统一给白字，与待办页保持完全一致。
        const uint32_t child_cnt = lv_obj_get_child_cnt(s_cards[i].card);
        for (uint32_t c = 0; c < child_cnt; c++) {
            lv_obj_t *child = lv_obj_get_child(s_cards[i].card, c);
            if (!child || !lv_obj_check_type(child, &lv_label_class)) continue;
            lv_obj_set_style_text_color(child,
                sel ? lv_color_white() : lv_color_black(), 0);
        }

        // 非选中态恢复各自的层次色（这几档灰是刻意的视觉分级）
        if (!sel) {
            if (s_cards[i].index_label) lv_obj_set_style_text_color(s_cards[i].index_label, lv_color_make(0x99, 0x99, 0x99), 0);
            if (s_cards[i].snippet) lv_obj_set_style_text_color(s_cards[i].snippet, lv_color_make(0x55, 0x55, 0x55), 0);
            if (s_cards[i].date_label) lv_obj_set_style_text_color(s_cards[i].date_label, lv_color_make(0x66, 0x66, 0x66), 0);
        }
    }
}

// ★ 窗口起点（第一个已建卡对应的可见条目下标）。
//   窗口化后需要它来知道"现在建的是哪一段"，光标滑出窗口时整体平移。
int s_win_base = 0;

void reposition_cards(int scroll_offset)
{
    for (size_t i = 0; i < s_card_count; i++) {
        if (!s_cards[i].card) continue;
        // ★ 卡片在内容坐标系里的槽位 = 窗口起点 + 卡内序号。
        int slot = s_win_base + static_cast<int>(i);
        int base_y = slot * (kCardH + kCardGap);
        lv_obj_set_pos(s_cards[i].card, kCardX, base_y - scroll_offset);
    }
}

// ★ 按当前窗口起点重建卡片（销毁 + 只建 kMaxBuiltCards 张）。
//   光标滑出窗口时调用，代价 O(窗口) 而非 O(条目数)。
void create_note_card(lv_obj_t *parent, const XiaomiNoteEntry *entry,
                      int y_offset, int index);

void build_note_window(int new_base)
{
    if (!s_scroll || !s_cards) return;
    if (new_base < 0) new_base = 0;
    const int max_base = static_cast<int>(s_visible_total) - kMaxBuiltCards;
    if (new_base > max_base) new_base = max_base > 0 ? max_base : 0;
    if (new_base == s_win_base && s_card_count > 0) return;

    s_win_base = new_base;
    destroy_cards();
    if (s_visible_total == 0) return;

    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    if (!snap.entries) return;

    int y_offset = 0;
    for (size_t k = 0; k < static_cast<size_t>(kMaxBuiltCards); k++) {
        const size_t vis = static_cast<size_t>(s_win_base) + k;
        if (vis >= s_visible_total) break;
        const int si = s_visible_indices[vis];
        if (si < 0 || static_cast<size_t>(si) >= snap.count) break;
        create_note_card(s_scroll, &snap.entries[si], y_offset, static_cast<int>(vis));
        y_offset += kCardH + kCardGap;
    }
}

void ensure_visible(int index)
{
    if (!s_scroll || !s_cards || s_card_count == 0) return;
    // ★ 边界用【可见条目总数】而非已建卡数：窗口化后 s_card_count 恒 ≤ 8，
    //   用它算 max_scroll 会导致滚不到底部、光标越过第 8 条后无法高亮。
    if (index < 0 || index >= static_cast<int>(s_visible_total)) return;

    int step = kCardH + kCardGap;
    int total = static_cast<int>(s_visible_total);
    int max_scroll = (total - kPageItems) * step;
    if (max_scroll < 0) max_scroll = 0;

    // ★ 光标滑出已建窗口 → 平移窗口，让它重新落在窗口内。
    //   留 1 页余量（kPageItems），避免刚好走到边界就重建。
    if (index < s_win_base) {
        build_note_window(index);
    } else if (index >= s_win_base + kMaxBuiltCards) {
        build_note_window(index - kMaxBuiltCards + 1);
    }

    // 光标居中：选中项始终出现在屏幕中间行（row 2）
    int center_row = kPageItems / 2;  // 2
    int scroll_target = (index - center_row) * step;
    if (scroll_target < 0) scroll_target = 0;
    if (scroll_target > max_scroll) scroll_target = max_scroll;

    reposition_cards(scroll_target);
}

void build_notes_detail_overlay()
{
    if (s_detail_overlay) return;

    s_detail_overlay = lv_obj_create(s_screen);
    lv_obj_set_pos(s_detail_overlay, 0, 0);
    lv_obj_set_size(s_detail_overlay, 400, 300);
    lv_obj_set_style_bg_color(s_detail_overlay, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_detail_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_detail_overlay, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_detail_overlay, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_detail_overlay, 0, LV_PART_MAIN);
    lv_obj_clear_flag(s_detail_overlay, LV_OBJ_FLAG_SCROLLABLE);

    s_detail_subject = lv_label_create(s_detail_overlay);
    lv_obj_set_pos(s_detail_subject, 16, 16);
    lv_obj_set_width(s_detail_subject, 320);
    lv_label_set_long_mode(s_detail_subject, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_detail_subject, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_detail_subject, lv_color_white(), 0);

    s_detail_date = lv_label_create(s_detail_overlay);
    lv_obj_set_style_text_font(s_detail_date, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_detail_date, lv_color_make(0xAA, 0xAA, 0xAA), 0);
    lv_obj_align(s_detail_date, LV_ALIGN_TOP_RIGHT, -16, 16);

    // Content scroll area below title — 尽量铺满屏幕
    lv_obj_t *content_scroll = lv_obj_create(s_detail_overlay);
    lv_obj_set_pos(content_scroll, 0, 36);
    lv_obj_set_size(content_scroll, 400, 264);
    lv_obj_set_style_bg_opa(content_scroll, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(content_scroll, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(content_scroll, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(content_scroll, 2, LV_PART_MAIN);
    lv_obj_set_scroll_dir(content_scroll, LV_DIR_VER);

    s_detail_snippet = lv_label_create(content_scroll);
    lv_obj_set_width(s_detail_snippet, 368);
    lv_label_set_long_mode(s_detail_snippet, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_detail_snippet, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_detail_snippet, lv_color_white(), 0);

    lv_obj_add_flag(s_detail_overlay, LV_OBJ_FLAG_HIDDEN);
}


void open_notes_detail()
{
    if (s_visible_total == 0 || !s_visible_indices) return;
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    int snap_idx = s_visible_indices[s_selected_index];
    if (snap_idx < 0 || static_cast<size_t>(snap_idx) >= snap.count || !snap.entries) return;
    s_detail_entry = snap.entries[snap_idx];
    s_detail_open = true;
    s_content_displayed = false;  // Reset for new note
    build_notes_detail_overlay();
    if (s_detail_subject) {
        lv_label_set_text(s_detail_subject,
                          s_detail_entry.subject[0] ? s_detail_entry.subject : "(无标题)");
    }
    if (s_detail_snippet) {
        // Clear any previous fetched content
        xiaomi_note_clear_fetched_content();

        // Show snippet immediately, then request full content async
        char buf[384];
        replace_image_markers(buf, sizeof(buf), s_detail_entry.snippet);
        lv_label_set_text(s_detail_snippet, buf[0] ? buf : " ");

        // Request full content fetch (will be processed by network task)
        if (s_detail_entry.id[0]) {
            xiaomi_note_request_content(s_detail_entry.id);
            ESP_LOGI(kTag, "detail: requesting content for id=%s", s_detail_entry.id);
        }
    }
    if (s_detail_date) {
        char date_buf[32];
        format_date(date_buf, sizeof(date_buf), s_detail_entry.modify_date);
        lv_label_set_text(s_detail_date, date_buf);
    }
    if (s_detail_overlay) {
        lv_obj_clear_flag(s_detail_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}

void close_notes_detail()
{
    s_detail_open = false;
    if (s_detail_overlay) {
        lv_obj_add_flag(s_detail_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    // Free fetched content buffer
    xiaomi_note_clear_fetched_content();
}

void create_note_card(lv_obj_t *parent, const XiaomiNoteEntry *entry,
                      int y_offset, int index)
{
    NoteCardWidgets w = {};

    int card_w = kCardW;  // 两侧留 4px 呼吸（配套 kCardX 居中）

    // Card background — 白色底 + 浅灰边框 + 圆角
    w.card = lv_obj_create(parent);
    lv_obj_set_pos(w.card, kCardX, y_offset);
    lv_obj_set_size(w.card, card_w, kCardH);
    lv_obj_set_style_pad_all(w.card, kCardPadX, LV_PART_MAIN);
    lv_obj_set_style_border_width(w.card, kCardBorderW, LV_PART_MAIN);
    lv_obj_set_style_border_color(w.card, lv_color_make(0xBB, 0xBB, 0xBB), LV_PART_MAIN);
    lv_obj_set_style_radius(w.card, kCardRadius, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(w.card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(w.card, lv_color_white(), LV_PART_MAIN);
    lv_obj_clear_flag(w.card, LV_OBJ_FLAG_SCROLLABLE);

    // 内容区坐标已排除 pad，inner_y 从 0 起算；配合上方 pad 形成对称留白。
    int inner_y = 0;
    int inner_w = card_w - kCardPadX * 2;

    // 序号 "1." "2." ...
    // ★ 缓冲 16 而非 6：条目数上限 kXiaomiNoteMaxEntries=500，序号最多 4 位，
    //   但 index 现在来自 s_win_base + k（编译器无法证明范围），
    //   窄缓冲会触发 -Werror=format-truncation 直接编译失败。
    lv_obj_t *idx_label = lv_label_create(w.card);
    lv_obj_set_pos(idx_label, 0, inner_y);
    char idx_buf[16];
    snprintf(idx_buf, sizeof(idx_buf), "%d.", index + 1);
    lv_label_set_text(idx_label, idx_buf);
    lv_obj_set_style_text_font(idx_label, &zh_font_16, 0);
    lv_obj_set_style_text_color(idx_label, lv_color_make(0x99, 0x99, 0x99), 0);
    w.index_label = idx_label;   // 记录以便选中态反色

    // Subject (右侧偏移序号宽度)
    w.subject = lv_label_create(w.card);
    lv_obj_set_pos(w.subject, kIndexW, inner_y);
    lv_obj_set_width(w.subject, inner_w - kIndexW - kDateW - 4);
    lv_label_set_long_mode(w.subject, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(w.subject, &zh_font_16, 0);
    lv_obj_set_style_text_color(w.subject, lv_color_black(), 0);
    lv_label_set_text(w.subject, entry->subject[0] ? entry->subject : "(无标题)");

    // Date (右对齐)
    w.date_label = lv_label_create(w.card);
    lv_obj_set_style_text_font(w.date_label, &zh_font_16, 0);
    lv_obj_set_style_text_color(w.date_label, lv_color_make(0x66, 0x66, 0x66), 0);
    char date_buf[32];
    format_date(date_buf, sizeof(date_buf), entry->modify_date);
    lv_label_set_text(w.date_label, date_buf);
    lv_obj_align(w.date_label, LV_ALIGN_TOP_RIGHT, 0, inner_y);

    inner_y += kSubjectH + 3;

    // Snippet (序号列留空)
    w.snippet = lv_label_create(w.card);
    lv_obj_set_pos(w.snippet, kIndexW, inner_y);
    lv_obj_set_width(w.snippet, inner_w - kIndexW);
    lv_label_set_long_mode(w.snippet, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(w.snippet, &zh_font_16, 0);
    lv_obj_set_style_text_color(w.snippet, lv_color_make(0x55, 0x55, 0x55), 0);
    char snippet_buf[128];
    size_t di = 0;
    for (const char *p = entry->snippet; *p && di < sizeof(snippet_buf) - 1; p++) {
        snippet_buf[di++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
    }
    snippet_buf[di] = '\0';
    lv_label_set_text(w.snippet, snippet_buf[0] ? snippet_buf : " ");

    if (s_cards && s_card_count < kMaxBuiltCards) {
        s_cards[s_card_count++] = w;
    }
}

void update_stats_label(size_t count, const char *text)
{
    if (!s_stats_label) return;
    if (text && text[0]) {
        lv_label_set_text(s_stats_label, text);
        lv_obj_clear_flag(s_stats_label, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_stats_label, LV_OBJ_FLAG_HIDDEN);
    }
}

void show_empty_state(const char *message)
{
    destroy_cards();
    if (s_scroll) {
        lv_obj_add_flag(s_scroll, LV_OBJ_FLAG_HIDDEN);
    }
    if (!s_empty_label) {
        s_empty_label = lv_label_create(s_screen);
        lv_obj_set_style_text_font(s_empty_label, &zh_font_16, 0);
        lv_obj_set_style_text_color(s_empty_label, lv_color_black(), 0);
        lv_obj_align(s_empty_label, LV_ALIGN_CENTER, 0, 20);
    }
    lv_label_set_text(s_empty_label, message);
    lv_obj_clear_flag(s_empty_label, LV_OBJ_FLAG_HIDDEN);
}

// Sort snapshot entries by modify_date descending (newest first).
// Simple insertion sort — fine for ≤50 entries.
void sort_entries_by_date(XiaomiNoteEntry *entries, size_t count)
{
    for (size_t i = 1; i < count; i++) {
        XiaomiNoteEntry key = entries[i];
        size_t j = i;
        while (j > 0 && entries[j - 1].modify_date < key.modify_date) {
            entries[j] = entries[j - 1];
            j--;
        }
        entries[j] = key;
    }
}

void show_note_list()
{
    // ★ 内容重建前补一次整屏 invalidate。
    //
    // 注意：这不是残留问题的根治手段 —— 根治在 show_page 的
    //   RLCD_ColorClear + RLCD_Display（帧缓冲残留才是真因，见那里的注释）。
    //   这里只保证内容从 HIDDEN 启用、卡片数量大幅变化时，LVGL 会重画整屏。
    lv_obj_invalidate(lv_scr_act());

    if (s_empty_label) {
        lv_obj_add_flag(s_empty_label, LV_OBJ_FLAG_HIDDEN);
    }
    if (!s_scroll) {
        return;
    }
    if (!s_cards || !s_visible_indices) {
        // PSRAM 分配失败：给个明确提示，不要静默空白
        show_empty_state("内存不足");
        return;
    }
    lv_obj_clear_flag(s_scroll, LV_OBJ_FLAG_HIDDEN);

#if CONFIG_UI_PAGE_PERF_PROBE
    const int64_t t_build0 = esp_timer_get_time();
#endif
    XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
#if CONFIG_UI_PAGE_PERF_PROBE
    const int64_t t_snap = esp_timer_get_time();
#endif
    if (snap.version == s_last_snapshot_version && s_visible_total > 0) {
        return;
    }
    s_last_snapshot_version = snap.version;

    destroy_cards();

    if (!snap.entries || snap.count == 0) {
        show_empty_state("暂无便签");
        update_stats_label(0, "");
        return;
    }

    // Sort by date (newest first) for better UX
    sort_entries_by_date(const_cast<XiaomiNoteEntry *>(snap.entries), snap.count);
#if CONFIG_UI_PAGE_PERF_PROBE
    const int64_t t_sort = esp_timer_get_time();
#endif

    int y_offset = 0;
    size_t visible_count = 0;
    // 注意用元素数而非 sizeof(指针)，否则只清 8 字节
    for (size_t i = 0; i < kMaxCards; i++) s_visible_indices[i] = -1;
    for (size_t i = 0; i < snap.count && visible_count < kMaxCards; i++) {
        const XiaomiNoteEntry &entry = snap.entries[i];
        if (entry.status != 0) continue;
        if (entry.type != 0) continue;  // 只显示笔记（type=0），待办/清单在 todo 页显示
        s_visible_indices[visible_count] = static_cast<int>(i);
        // ★ 只给前 kMaxBuiltCards 条建 LVGL 对象，其余仅登记下标。
        //   一个卡片要 4 个 LVGL 对象 + 4 次样式设置，116 条就是 460+ 次
        //   malloc/invalidate；而视口只有 4 行。
        if (visible_count < static_cast<size_t>(kMaxBuiltCards)) {
            create_note_card(s_scroll, &entry, y_offset, static_cast<int>(visible_count));
            y_offset += kCardH + kCardGap;
        }
        visible_count++;
    }
    s_visible_total = visible_count;
    s_win_base = 0;   // 整页重建 → 窗口回到顶端
    // ★ 用 pad_bottom 撑出"未被建卡的那部分"的滚动高度。
    //   LVGL8 陷阱：set_content_height 设的是容器高度、不是内容高度；
    //   对不可滚动的容器 + 绝对定位子对象，唯一可靠的撑高手段是 pad_bottom。
    if (s_scroll) {
        const int full_h = static_cast<int>(visible_count) * (kCardH + kCardGap);
        const int built_h = static_cast<int>(s_card_count) * (kCardH + kCardGap);
        lv_obj_set_style_pad_bottom(s_scroll,
            full_h > built_h ? (full_h - built_h) : 0, LV_PART_MAIN);
    }
#if CONFIG_UI_PAGE_PERF_PROBE
    const int64_t t_cards = esp_timer_get_time();
#endif

    if (visible_count > 0) {
        // 手动管理滚动，不需要设置 LVGL 滚动参数
    }

    // 应用选中样式
    if (s_selected_index >= static_cast<int>(visible_count)) {
        s_selected_index = visible_count > 0 ? static_cast<int>(visible_count) - 1 : 0;
    }
    apply_card_styles();
#if CONFIG_UI_PAGE_PERF_PROBE
    const int64_t t_styles = esp_timer_get_time();
#endif
#if CONFIG_UI_PAGE_PERF_PROBE
    // ★ 归因埋点，默认【关闭】。
    //   为什么必须编译期关掉：UDP 日志钩子（udp_log_hook）会在每条日志上
    //   做一次 sendto()。一旦 PC 端握过手（s_udp_peer_valid=true），
    //   这段日志就变成 UI 线程里的网络 I/O —— 会拖慢【所有】界面，
    //   而不只是本页。要测性能时再单独打开。
    //   built = 实际建的 LVGL 卡数（窗口化后应恒 ≤ kMaxBuiltCards=8）。
    ESP_LOGI(kTag,
             "[perf] notes WINDOWED v2: n=%u built=%u win_base=%d snapshot=%lldus "
             "sort=%lldus cards=%lldus styles=%lldus total=%lldus",
             static_cast<unsigned>(visible_count),
             static_cast<unsigned>(s_card_count), s_win_base,
             (long long)(t_snap - t_build0),
             (long long)(t_sort - t_snap),
             (long long)(t_cards - t_sort),
             (long long)(t_styles - t_cards),
             (long long)(t_styles - t_build0));
#endif
    char stats[32];
    snprintf(stats, sizeof(stats), "共%d条", static_cast<int>(visible_count));
    update_stats_label(visible_count, stats);

    if (visible_count == 0) {
        show_empty_state("暂无便签");
    }
}

} // namespace

void build_xiaomi_notes_page()
{
    lv_obj_t *screen = work_page_root(kWorkPageXiaomiNotes);
    if (screen) {
        return;
    }

    screen = create_page_root();
    if (!screen) {
        return;
    }
    s_screen = screen;
    set_work_page_root(kWorkPageXiaomiNotes, screen);

    // 大表从 PSRAM 惰性分配（首次建页时），避免占用内部 SRAM。
    ensure_psram_tables();

    build_work_page_battery_icon(screen, kWorkPageXiaomiNotes);
    build_work_page_status_bar(screen, kWorkPageXiaomiNotes, false, true);

    // Separator line
    lv_obj_t *sep = lv_obj_create(screen);
    lv_obj_set_pos(sep, ui_work_page_layout::kTopSeparatorX,
                   ui_work_page_layout::kTopSeparatorY);
    lv_obj_set_size(sep, ui_work_page_layout::kTopSeparatorWidth,
                    ui_work_page_layout::kTopSeparatorHeight);
    lv_obj_set_style_bg_color(sep, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(sep, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(sep, 2, LV_PART_MAIN);
    lv_obj_clear_flag(sep, LV_OBJ_FLAG_SCROLLABLE);

    // Title
    s_title_label = lv_label_create(screen);
    lv_obj_set_pos(s_title_label, kTitleX, kTitleY);
    lv_label_set_text(s_title_label, "小米笔记");
    lv_obj_set_style_text_font(s_title_label, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_title_label, lv_color_black(), 0);

    // Stats label (右侧: 共N条 / 同步状态)
    s_stats_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_stats_label, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_stats_label, lv_color_make(0x66, 0x66, 0x66), 0);
    lv_obj_align(s_stats_label, LV_ALIGN_TOP_RIGHT, -16, kTitleY);
    lv_obj_add_flag(s_stats_label, LV_OBJ_FLAG_HIDDEN);

    // Scroll container for note cards
    s_scroll = lv_obj_create(screen);
    lv_obj_set_pos(s_scroll, kScrollX, kScrollY);
    lv_obj_set_size(s_scroll, kScrollW, kScrollH);
    lv_obj_set_style_pad_all(s_scroll, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_scroll, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scroll, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_scroll_dir(s_scroll, LV_DIR_NONE);  // 禁用滚动，手动管理位置
    lv_obj_add_flag(s_scroll, LV_OBJ_FLAG_HIDDEN);

    // ★ 本地优先：开机时 network_services 已把 SD 卡缓存载入快照。
    //   有缓存就直接渲染，不先摆"加载中..."——否则紧接着的云端同步一旦
    //   失败，kFailed 分支会把"加载中/同步失败"糊在已有数据上。
    XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    if (snap.count > 0) {
        show_note_list();
    } else {
        show_empty_state("加载中...");
    }

    // 云端同步静默进行：上面的列表已经渲染好，同步状态变化不动它。
    if (xiaomi_note_credentials_configured()) {
        ESP_LOGI(kTag, "credentials configured, triggering sync");
        app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);
        s_last_periodic_sync_tick = xTaskGetTickCount();
    } else {
        ESP_LOGW(kTag, "credentials NOT configured, sync skipped");
    }
}

bool update_xiaomi_notes_page(const struct tm &local)
{
    update_work_page_status_time(kWorkPageXiaomiNotes, local);

    if (!s_screen) {
        return false;
    }

    XiaomiNoteSyncStatus status = xiaomi_note_sync_status_load();

    // Trigger sync if idle and no data loaded
    if (status == XiaomiNoteSyncStatus::kIdle &&
        xiaomi_note_credentials_configured()) {
        XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
        if (snap.count == 0) {
            app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);
        }
    }

    // 周期同步：停留在笔记页时每 60 秒自动拉一次
    {
        const TickType_t now = xTaskGetTickCount();
        if (status == XiaomiNoteSyncStatus::kIdle &&
            (now - s_last_periodic_sync_tick) >= kPeriodicSyncIntervalTicks) {
            s_last_periodic_sync_tick = now;
            app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);
        }
    }

    // Update display based on status change
    if (status != s_last_status) {
        s_last_status = status;
        switch (status) {
        case XiaomiNoteSyncStatus::kNoCredentials:
            show_empty_state("未配置凭据");
            update_stats_label(0, "未配置");
            break;
        case XiaomiNoteSyncStatus::kSyncing:
            update_stats_label(0, "同步中...");
            break;
        case XiaomiNoteSyncStatus::kFailed: {
            // ★ 本地优先/静默同步：已有缓存数据时，云端失败不该盖掉列表。
            //   只把状态记在 stats 角标（不遮列表），下一轮照常自动重试。
            const bool has_cache = xiaomi_note_snapshot_read().count > 0;
            if (has_cache) {
                update_stats_label(0, "离线(缓存)");
                if (s_empty_label) {
                    lv_obj_add_flag(s_empty_label, LV_OBJ_FLAG_HIDDEN);
                }
            } else {
                show_empty_state("同步失败，请重试");
                update_stats_label(0, "同步失败");
            }
            break;
        }
        case XiaomiNoteSyncStatus::kSuccess:
        case XiaomiNoteSyncStatus::kIdle:
            // ★ 成功/空闲必须【主动清掉】失败态残留。
            //   原实现少了这两个分支：一次失败 show_empty_state 留下的
            //   "同步失败，请重试" 会永久霸屏 —— 因为 show_note_list() 只在
            //   版本变化时隐藏 s_empty_label，版本没变时它被版本守卫早退。
            if (s_empty_label) {
                lv_obj_add_flag(s_empty_label, LV_OBJ_FLAG_HIDDEN);
            }
            break;
        default:
            break;
        }
    }

    if (status == XiaomiNoteSyncStatus::kSuccess ||
        status == XiaomiNoteSyncStatus::kIdle) {
        show_note_list();
    }

    // Check if async content fetch has completed (only update once)
    if (s_detail_open && s_detail_snippet && !s_content_displayed) {
        if (xiaomi_note_content_loading()) {
            // Show loading indicator only once
            lv_label_set_text(s_detail_snippet, "加载中...");
        } else {
            const char *content = xiaomi_note_get_fetched_content();
            if (content && content[0]) {
                // Full content arrived — display it
                lv_label_set_text(s_detail_snippet, content);
                s_content_displayed = true;
            } else {
                // Fetch failed or empty — fall back to the snippet so the UI
                // never stays stuck on "加载中...".
                char buf[384];
                replace_image_markers(buf, sizeof(buf), s_detail_entry.snippet);
                lv_label_set_text(s_detail_snippet, buf[0] ? buf : "(内容加载失败)");
                s_content_displayed = true;
            }
        }
    }

    return false;
}

void clear_xiaomi_notes_object_refs()
{
    s_screen = nullptr;
    s_title_label = nullptr;
    s_stats_label = nullptr;
    s_empty_label = nullptr;
    s_scroll = nullptr;
    s_card_count = 0;
    s_visible_total = 0;
    s_win_base = 0;
    s_last_status = XiaomiNoteSyncStatus::kIdle;
    s_last_snapshot_version = 0;
    s_selected_index = 0;
    s_detail_open = false;
    s_detail_overlay = nullptr;
    s_detail_subject = nullptr;
    s_detail_snippet = nullptr;
    s_detail_date = nullptr;
    s_detail_hint = nullptr;
    s_content_displayed = false;
    if (s_cards) memset(s_cards, 0, sizeof(NoteCardWidgets) * kMaxCards);
    if (s_visible_indices) {
        for (size_t i = 0; i < kMaxCards; i++) s_visible_indices[i] = -1;
    }
}

void move_notes_selection(int direction)
{
    // ★ 边界用可见条目总数：窗口化后 s_card_count 恒 ≤ 8，
    //   光标必须能走到第 116 条（只是那时会触发重建把窗口搬过去）。
    if (s_visible_total == 0 || s_detail_open) return;
    int new_idx = s_selected_index + direction;
    if (new_idx < 0) new_idx = 0;
    if (new_idx >= static_cast<int>(s_visible_total)) {
        new_idx = static_cast<int>(s_visible_total) - 1;
    }
    if (new_idx == s_selected_index) return;
    s_selected_index = new_idx;
    apply_card_styles();
    ensure_visible(s_selected_index);
}

void handle_notes_selection_request(int request)
{
    if (request == -1) {  // 确认/OK：打开或关闭详情
        if (s_detail_open) {
            close_notes_detail();
        } else {
            open_notes_detail();
        }
    } else if (request == -2) {  // 关闭详情
        if (s_detail_open) {
            close_notes_detail();
        }
    }
}

bool notes_detail_is_open()
{
    return s_detail_open;
}

void scroll_notes_detail(int direction)
{
    if (!s_detail_open || !s_detail_overlay) return;
    // Find the scroll container (vertical-scroll child of the overlay)
    lv_obj_t *scroll = nullptr;
    for (int i = 0; i < lv_obj_get_child_cnt(s_detail_overlay); i++) {
        lv_obj_t *child = lv_obj_get_child(s_detail_overlay, i);
        if (lv_obj_get_scroll_dir(child) == LV_DIR_VER) {
            scroll = child;
            break;
        }
    }
    if (!scroll) return;
    int32_t scroll_y = lv_obj_get_scroll_y(scroll);
    // 一次翻约 3/4 屏（内容区高 264），减少反复按键次数
    constexpr int32_t step = 200;
    // 禁用动画：长文本 LABEL_LONG_WRAP 标签极高，动画逐帧重算布局导致卡顿
    if (direction < 0) {
        lv_obj_scroll_to_y(scroll, scroll_y - step, LV_ANIM_OFF);
    } else {
        lv_obj_scroll_to_y(scroll, scroll_y + step, LV_ANIM_OFF);
    }
}
