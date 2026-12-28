// 小聆 AI 后端：设备激活、Token 鉴权与绑定状态持久化。
#pragma once

#include <esp_err.h>
#include <stddef.h>
#include <string>

struct XiaolingActivationInfo {
    std::string message;
    std::string code;
    std::string challenge;
    std::string qrcode;
};

// 查询小聆平台激活信息；返回 true 表示已取得有效响应。
bool xiaoling_activation_fetch(XiaolingActivationInfo *info);
// 提交激活 challenge；ESP_ERR_TIMEOUT 表示等待用户在小程序中确认绑定。
esp_err_t xiaoling_activation_submit(const std::string &challenge);
// 使用 PID/SID 换取访问令牌，结果写入 token。
bool xiaoling_request_token(char *token, size_t token_len);

// NVS 持久化激活身份与访问令牌。
bool xiaoling_load_activation_token(char *token, size_t token_len);
bool xiaoling_save_activation_config(const char *token);
bool xiaoling_clear_activation_storage();

// 供 AI 任务周期性调用：恢复已绑定身份或驱动一次激活/绑定查询。
void xiaoling_activate_or_restore_session();
// 收到云端 401 时清除本地缓存令牌，下次会话重新鉴权。
void xiaoling_invalidate_token();
