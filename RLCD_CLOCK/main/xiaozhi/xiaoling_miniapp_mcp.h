// 小聆小应用（Lua）相关 MCP 工具：能力上报、安装、退出、描述与动作。
#pragma once

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>

namespace xiaoling_miniapp {

// 是否为小聆小应用内置工具（ls.built_in.get_device_capabilities / miniapp_*）。
bool is_builtin_tool(const char *name);

// 处理小聆 tools/call 请求里的内置小应用工具；返回 true 表示已处理并写入扁平 MCP 响应。
bool handle_tool_call(const cJSON *mcp_obj, char *out, size_t out_len);

// 向小智 MCP tools/list 的 payload 对象（含 result.tools）追加 ls.built_in.* 工具定义。
bool append_tools_to_tools_list(cJSON *payload_obj);

} // namespace xiaoling_miniapp
