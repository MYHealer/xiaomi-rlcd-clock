// 内部 RAM 栈辅助执行器实现：把需要访问 Flash/NVS 的回调从 PSRAM 栈任务卸载。
#include "internal_stack_call.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace {
constexpr uint32_t kWorkerStackBytes = 8192;
constexpr UBaseType_t kWorkerPriority = 12;

StackType_t s_worker_stack[kWorkerStackBytes / sizeof(StackType_t)] = {};
StaticTask_t s_worker_tcb = {};
TaskHandle_t s_worker_task = nullptr;
SemaphoreHandle_t s_call_mutex = nullptr;
SemaphoreHandle_t s_request = nullptr;
SemaphoreHandle_t s_done = nullptr;

InternalStackCallFn s_fn = nullptr;
void *s_arg = nullptr;
bool s_result = false;

void worker_task(void *)
{
    for (;;) {
        if (xSemaphoreTake(s_request, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        s_result = s_fn ? s_fn(s_arg) : false;
        xSemaphoreGive(s_done);
    }
}
} // namespace

bool internal_stack_call_init()
{
    if (s_worker_task) {
        return true;
    }
    if (!s_call_mutex) {
        s_call_mutex = xSemaphoreCreateMutex();
    }
    if (!s_request) {
        s_request = xSemaphoreCreateBinary();
    }
    if (!s_done) {
        s_done = xSemaphoreCreateBinary();
    }
    if (!s_call_mutex || !s_request || !s_done) {
        return false;
    }
    s_worker_task = xTaskCreateStaticPinnedToCore(worker_task,
                                                  "int_stack",
                                                  kWorkerStackBytes,
                                                  nullptr,
                                                  kWorkerPriority,
                                                  s_worker_stack,
                                                  &s_worker_tcb,
                                                  tskNO_AFFINITY);
    return s_worker_task != nullptr;
}

bool internal_stack_call(InternalStackCallFn fn, void *arg)
{
    if (!fn) {
        return false;
    }
    if (!s_worker_task && !internal_stack_call_init()) {
        return fn(arg);
    }
    if (xTaskGetCurrentTaskHandle() == s_worker_task) {
        return fn(arg);
    }
    if (xSemaphoreTake(s_call_mutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    s_fn = fn;
    s_arg = arg;
    s_result = false;
    xSemaphoreGive(s_request);
    xSemaphoreTake(s_done, portMAX_DELAY);
    const bool ok = s_result;
    xSemaphoreGive(s_call_mutex);
    return ok;
}
