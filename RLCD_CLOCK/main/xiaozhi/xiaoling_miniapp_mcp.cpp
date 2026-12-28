// 小聆小应用 MCP 工具的请求处理与工具表注入。
#include "xiaoling_miniapp_mcp.h"

#include "app_metadata.h"
#include "miniapp/miniapp.h"

#include <esp_log.h>
#include <esp_heap_caps.h>

#include <cstdio>
#include <cstring>
#include <string>

// 由 miniapp_install.cpp 提供。
bool miniapp_install_from_url(const char *id,
                              const char *version,
                              const char *name,
                              const char *url,
                              uint32_t size,
                              const char *hash,
                              char *error,
                              size_t error_size);

namespace xiaoling_miniapp {
namespace {

constexpr const char *kTag = "Xiaoling";
constexpr const char *kCapabilitiesTool = "ls.built_in.get_device_capabilities";
constexpr const char *kInstallTool = "ls.built_in.miniapp_install";
constexpr const char *kExitTool = "ls.built_in.miniapp_exit";
constexpr const char *kDescribeTool = "ls.built_in.miniapp_describe";
constexpr const char *kActionTool = "ls.built_in.miniapp_action";

const char *json_string(const cJSON *object, const char *key)
{
    if (!cJSON_IsObject(object)) {
        return nullptr;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) ? item->valuestring : nullptr;
}

cJSON *make_text_result(const char *text, bool is_error)
{
    cJSON *result = cJSON_CreateObject();
    cJSON *content = cJSON_CreateArray();
    cJSON *item = cJSON_CreateObject();
    if (!result || !content || !item) {
        cJSON_Delete(result);
        cJSON_Delete(content);
        cJSON_Delete(item);
        return nullptr;
    }
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text ? text : "");
    cJSON_AddItemToArray(content, item);
    cJSON_AddItemToObject(result, "content", content);
    cJSON_AddBoolToObject(result, "isError", is_error);
    return result;
}

bool print_cjson(cJSON *object, char *out, size_t out_len)
{
    if (!object || !out || out_len == 0) {
        return false;
    }
    out[0] = '\0';
    return cJSON_PrintPreallocated(object, out, static_cast<int>(out_len), false);
}

std::string capabilities_text()
{
    cJSON *caps = miniapp_capabilities();
    if (!caps) {
        return "{\"error\":\"capabilities unavailable\"}";
    }
    char *raw = cJSON_PrintUnformatted(caps);
    std::string text = raw ? raw : "{\"error\":\"capabilities unavailable\"}";
    if (raw) {
        cJSON_free(raw);
    }
    cJSON_Delete(caps);
    return text;
}

bool handle_tool(const char *name,
                 const cJSON *arguments,
                 std::string *text,
                 bool *is_error)
{
    *is_error = false;
    if (std::strcmp(name, kCapabilitiesTool) == 0) {
        *text = capabilities_text();
        return true;
    }
    if (std::strcmp(name, kInstallTool) == 0) {
        const char *id = json_string(arguments, "id");
        const char *version = json_string(arguments, "version");
        const char *app_name = json_string(arguments, "name");
        const char *url = json_string(arguments, "url");
        const char *hash = json_string(arguments, "hash");
        const cJSON *size_item = cJSON_IsObject(arguments)
                                     ? cJSON_GetObjectItemCaseSensitive(arguments, "size")
                                     : nullptr;
        if (!id || !version || !app_name || !url || !hash || !cJSON_IsNumber(size_item)) {
            *text = "expected id, version, name, url, size and hash";
            *is_error = true;
            return true;
        }
        const double size_value = size_item->valuedouble;
        if (size_value < 1 || size_value > MINIAPP_SOURCE_MAX) {
            *text = "invalid source size";
            *is_error = true;
            return true;
        }
        char error[160] = {};
        const bool ok = miniapp_install_from_url(id,
                                                 version,
                                                 app_name,
                                                 url,
                                                 static_cast<uint32_t>(size_value),
                                                 hash,
                                                 error,
                                                 sizeof(error));
        *text = ok ? "miniapp installed" : (error[0] ? error : "miniapp install failed");
        *is_error = !ok;
        return true;
    }
    if (std::strcmp(name, kExitTool) == 0) {
        if (!miniapp_is_active()) {
            *text = "no miniapp is running";
            return true;
        }
        const bool ok = miniapp_exit() == 0;
        *text = ok ? "miniapp exit requested" : "miniapp queue is busy";
        *is_error = !ok;
        return true;
    }
    if (std::strcmp(name, kDescribeTool) == 0) {
        if (!miniapp_is_active()) {
            *text = "{\"running\":false}";
            return true;
        }
        char error[128] = {};
        cJSON *description = miniapp_describe(error, sizeof(error));
        if (!description) {
            *text = error[0] ? error : "miniapp describe failed";
            *is_error = true;
            return true;
        }
        char *raw = cJSON_PrintUnformatted(description);
        *text = raw ? raw : "{}";
        if (raw) {
            cJSON_free(raw);
        }
        cJSON_Delete(description);
        return true;
    }
    if (std::strcmp(name, kActionTool) == 0) {
        const char *action = json_string(arguments, "action");
        const cJSON *action_args = cJSON_IsObject(arguments)
                                       ? cJSON_GetObjectItemCaseSensitive(arguments, "arguments")
                                       : nullptr;
        if (!action || !cJSON_IsObject(action_args)) {
            *text = "expected action and arguments object";
            *is_error = true;
            return true;
        }
        char error[128] = {};
        cJSON *result = miniapp_action(action, action_args, error, sizeof(error));
        if (!result) {
            *text = error[0] ? error : "miniapp action failed";
            *is_error = true;
            return true;
        }
        const cJSON *ok = cJSON_GetObjectItemCaseSensitive(result, "ok");
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(result, "message");
        *text = cJSON_IsString(message) ? message->valuestring : "invalid action result";
        *is_error = !cJSON_IsTrue(ok);
        cJSON_Delete(result);
        return true;
    }
    return false;
}

const char *const kBuiltinToolsJson = R"JSON([
{"name":"ls.built_in.get_device_capabilities","description":"查询实际板型硬件和 Lua 小应用能力。","inputSchema":{"type":"object","properties":{}}},
{"name":"ls.built_in.miniapp_install","description":"下载、验证并启动 Lua 小应用，失败时保留当前应用。","inputSchema":{"type":"object","properties":{"id":{"type":"string"},"version":{"type":"string"},"name":{"type":"string"},"url":{"type":"string"},"size":{"type":"integer"},"hash":{"type":"string"}},"required":["id","version","name","url","size","hash"]}},
{"name":"ls.built_in.miniapp_exit","description":"退出小应用并返回桌面。","inputSchema":{"type":"object","properties":{}}},
{"name":"ls.built_in.miniapp_describe","description":"查询前台小应用的身份、状态和可用操作。","inputSchema":{"type":"object","properties":{}}},
{"name":"ls.built_in.miniapp_action","description":"根据 miniapp_describe 的声明执行操作。","inputSchema":{"type":"object","properties":{"action":{"type":"string"},"arguments":{"type":"object"}},"required":["action"]}}
])JSON";

} // namespace

bool is_builtin_tool(const char *name)
{
    if (!name) {
        return false;
    }
    return std::strcmp(name, kCapabilitiesTool) == 0 ||
           std::strcmp(name, kInstallTool) == 0 ||
           std::strcmp(name, kExitTool) == 0 ||
           std::strcmp(name, kDescribeTool) == 0 ||
           std::strcmp(name, kActionTool) == 0;
}

bool handle_tool_call(const cJSON *mcp_obj, char *out, size_t out_len)
{
    if (!mcp_obj || !out || out_len == 0) {
        return false;
    }
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(mcp_obj, "params");
    const char *name = json_string(params, "name");
    if (!is_builtin_tool(name)) {
        return false;
    }
    const cJSON *arguments = cJSON_GetObjectItemCaseSensitive(params, "arguments");
    std::string text;
    bool is_error = false;
    if (!handle_tool(name, arguments, &text, &is_error)) {
        return false;
    }
    ESP_LOGI(kTag, "小应用 MCP 工具 %s -> %s", name, text.c_str());

    cJSON *flat = cJSON_CreateObject();
    cJSON *data = cJSON_CreateObject();
    if (!flat || !data) {
        cJSON_Delete(flat);
        cJSON_Delete(data);
        return false;
    }
    cJSON_AddStringToObject(flat, "action", "mcp");
    cJSON_AddStringToObject(data, "jsonrpc", "2.0");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(mcp_obj, "id");
    if (id) {
        cJSON_AddItemToObject(data, "id", cJSON_Duplicate(id, true));
    }
    cJSON_AddStringToObject(data, "method", "tools/call");
    cJSON *result = make_text_result(text.c_str(), is_error);
    if (!result) {
        cJSON_Delete(flat);
        cJSON_Delete(data);
        return false;
    }
    cJSON_AddItemToObject(data, "result", result);
    cJSON_AddItemToObject(flat, "data", data);
    const bool ok = print_cjson(flat, out, out_len);
    cJSON_Delete(flat);
    return ok;
}

bool append_tools_to_tools_list(cJSON *payload_obj)
{
    if (!cJSON_IsObject(payload_obj)) {
        return false;
    }
    cJSON *result = cJSON_GetObjectItemCaseSensitive(payload_obj, "result");
    cJSON *tools = cJSON_IsObject(result) ? cJSON_GetObjectItemCaseSensitive(result, "tools") : nullptr;
    if (!cJSON_IsArray(tools)) {
        return false;
    }
    cJSON *extra = cJSON_Parse(kBuiltinToolsJson);
    if (!cJSON_IsArray(extra)) {
        cJSON_Delete(extra);
        return false;
    }
    while (cJSON_GetArraySize(extra) > 0) {
        cJSON *item = cJSON_DetachItemFromArray(extra, 0);
        if (!item) {
            break;
        }
        cJSON_AddItemToArray(tools, item);
    }
    cJSON_Delete(extra);
    return true;
}

} // namespace xiaoling_miniapp
