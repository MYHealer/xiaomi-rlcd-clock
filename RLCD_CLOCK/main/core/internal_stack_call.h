// 在内部 RAM 栈的辅助任务上执行回调。
//
// 背景：为缓解内部 SRAM 紧张，部分任务（如小智 AI 任务、小应用 Lua 任务）
// 的任务栈被放进了 PSRAM。这类任务不能直接调用会关闭 Flash cache 的操作
// （NVS 写入/擦除等），否则访问 PSRAM 栈会触发 Exception。
// 通过本模块把这类调用转交到固定内部栈的小任务上执行，调用方同步等待结果。
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 回调在内部栈任务上执行，返回结果透传给调用方。
typedef bool (*InternalStackCallFn)(void *arg);

// 提前创建辅助任务（建议在启动早期调用；内部也会在首次调用时惰性初始化）。
bool internal_stack_call_init(void);

// 同步在内部栈任务上执行 fn(arg)，返回 fn 的返回值。
// 若辅助任务创建失败或已在辅助任务内调用，则直接在当前栈执行。
bool internal_stack_call(InternalStackCallFn fn, void *arg);

#ifdef __cplusplus
}
#endif
