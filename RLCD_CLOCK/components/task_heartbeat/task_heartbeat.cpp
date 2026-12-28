#include "task_heartbeat.h"

#include <atomic>

namespace task_heartbeat {
namespace {
std::atomic<uint32_t> s_lvgl{0};
std::atomic<uint32_t> s_ui{0};
std::atomic<uint32_t> s_button{0};
} // namespace

void bump_lvgl()
{
    s_lvgl.fetch_add(1, std::memory_order_relaxed);
}

void bump_ui()
{
    s_ui.fetch_add(1, std::memory_order_relaxed);
}

void bump_button()
{
    s_button.fetch_add(1, std::memory_order_relaxed);
}

uint32_t lvgl_count()
{
    return s_lvgl.load(std::memory_order_relaxed);
}

uint32_t ui_count()
{
    return s_ui.load(std::memory_order_relaxed);
}

uint32_t button_count()
{
    return s_button.load(std::memory_order_relaxed);
}

} // namespace task_heartbeat
