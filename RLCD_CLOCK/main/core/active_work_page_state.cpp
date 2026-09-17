// 集中管理当前工作页，避免 UI、输入和后台任务间的数据竞争。
#include "active_work_page_state_internal.h"

#include "work_page_ids.h"

#include <atomic>

// 选中项请求：1=向下移动，2=向上移动，-1=确认/OK，-2=关闭详情
constexpr int kSelectionMoveDown = 1;
constexpr int kSelectionMoveUp = 2;
constexpr int kSelectionConfirm = -1;
constexpr int kSelectionCloseDetail = -2;

namespace {
std::atomic<int> s_active_work_page{0};
std::atomic<int> s_scroll_request{0};
std::atomic<int> s_selection_request{0};
}

int active_work_page_load()
{
    return s_active_work_page.load(std::memory_order_acquire);
}

void active_work_page_store(int page)
{
    if (!is_valid_work_page_id(page)) {
        return;
    }
    s_active_work_page.store(page, std::memory_order_release);
}

int work_page_scroll_request_consume()
{
    return s_scroll_request.exchange(0, std::memory_order_acq_rel);
}

void work_page_scroll_request_store(int direction)
{
    s_scroll_request.store(direction, std::memory_order_release);
}

int work_page_selection_request_consume()
{
    return s_selection_request.exchange(0, std::memory_order_acq_rel);
}

void work_page_selection_request_store(int value)
{
    s_selection_request.store(value, std::memory_order_release);
}
