// 小米笔记/待办 开机自测后门 —— 仅用于开发期验证，验完可整文件删除。
//
// 设计约束（务必遵守，否则会把诊断代码变成新的故障源）：
//   1. **只读内存快照，绝不发起网络请求** —— 不与同步任务争 TLS，
//      数据本身就是云端真实拉取的结果，足以验证"解析"正确性。
//   2. **任务栈用内部 RAM** —— 本任务要读 NVS（xiaomi_note_load_* 系列），
//      PSRAM 栈碰 flash 会触发 esp_task_stack_is_sane_cache_disabled()
//      断言崩溃（cache_utils.c:127）。
//   3. **等同步完成再测** —— 早于同步会看到空快照，得出假阴性结论。
//
// 触发：main.cpp 启动末尾调 xiaomi_note_selftest_start()。
#pragma once

// 启动自测任务（幂等，重复调用无副作用）。
// 任务会等待同步完成后打印快照统计与清单子项解析结果。
void xiaomi_note_selftest_start();

// ★ 按需创建自测任务（UDP 命令 'x' 触发）。
// 与开机常驻的区别：它占 16KB 内部连续 RAM，与 todo_writer(12KB) 互斥
// （两者需求相加超出开机可用的连续块，谁后创建谁失败）。writer 是写回
// 关键路径，故自测改为按需。返回 true 表示任务已建、跑完自删。
bool xiaomi_note_selftest_request();
