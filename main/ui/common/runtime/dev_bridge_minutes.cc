#include "ui/common/runtime/dev_bridge_minutes.h"

#include "sdkconfig.h"

#if CONFIG_METALIO_DEV_BRIDGE && CONFIG_DISPLAY_BACKEND_EPDIY

#include <cstdlib>
#include <cstring>
#include <string>
#include <cJSON.h>
#include "business/minutes/minutes_service.h"
#include "ui/common/runtime/input/vk_key_handler.h"

// 处理函数在串口读取任务里串行执行：只读内存快照、投递请求，不做网络与 SD

static void ReplyObject(cJSON* obj, void (*reply)(const char*)) {
    char* printed = obj ? cJSON_PrintUnformatted(obj) : nullptr;
    reply(printed ? printed : "{\"ok\":false,\"detail\":\"no_memory\"}");
    if (printed) {
        cJSON_free(printed);
    }
    cJSON_Delete(obj);
}

static void AddState(cJSON* obj, const char* key, const MinutesFetchState& state) {
    cJSON* item = cJSON_AddObjectToObject(obj, key);
    if (item == nullptr) {
        return;
    }
    cJSON_AddBoolToObject(item, "loading", state.loading);
    cJSON_AddStringToObject(item, "error", MinutesErrorName(state.error));
    cJSON_AddNumberToObject(item, "ok_at", static_cast<double>(state.ok_epoch));
}

// {"cmd":"minutes_list"}：缓存里的列表概况；没有缓存时顺带请求一次
static void HandleList(const char* cmd, void (*reply)(const char*)) {
    const MinutesListPtr list = MinutesGetList();
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", cmd);
    cJSON_AddBoolToObject(obj, "ok", true);
    const char* screen = VkKey_ActiveScreen();
    cJSON_AddStringToObject(obj, "screen", screen ? screen : "");
    cJSON_AddStringToObject(obj, "config", MinutesConfigName(MinutesGetConfig()));
    AddState(obj, "state", MinutesListState());
    cJSON_AddBoolToObject(obj, "cached", list != nullptr);
    if (list) {
        cJSON_AddNumberToObject(obj, "count", static_cast<double>(list->rows.size()));
        cJSON_AddNumberToObject(obj, "total", list->total);
        cJSON_AddStringToObject(obj, "auth", MinutesAuthName(list->auth));
        cJSON_AddNumberToObject(obj, "synced_at", static_cast<double>(list->synced_at));
        cJSON_AddNumberToObject(obj, "devices", static_cast<double>(list->devices.size()));
        int processing = 0;
        for (const auto& row : list->rows) {
            processing += row.processing;
        }
        cJSON_AddNumberToObject(obj, "processing", processing);
        cJSON* top = cJSON_AddArrayToObject(obj, "top");
        for (size_t i = 0; i < list->rows.size() && i < 3 && top != nullptr; ++i) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "id", list->rows[i].id.c_str());
            cJSON_AddNumberToObject(item, "title_len", static_cast<double>(list->rows[i].title.size()));
            cJSON_AddBoolToObject(item, "processing", list->rows[i].processing);
            cJSON_AddNumberToObject(item, "todo_n", list->rows[i].todo_n);
            cJSON_AddBoolToObject(item, "fresh", MinutesIsFresh(list->rows[i].id));
            cJSON_AddItemToArray(top, item);
        }
    } else {
        MinutesRequestList();
    }
    ReplyObject(obj, reply);
}

// {"cmd":"minutes_open","id":"…"} 或 {"cmd":"minutes_open","index":0}（列表缓存里的第几条）
static void HandleOpen(const cJSON* root, void (*reply)(const char*)) {
    const cJSON* id = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON* index = cJSON_GetObjectItemCaseSensitive(root, "index");
    std::string target;
    if (cJSON_IsString(id) && id->valuestring != nullptr) {
        target = id->valuestring;
    } else if (cJSON_IsNumber(index)) {
        const MinutesListPtr list = MinutesGetList();
        const int i = index->valueint;
        if (list && i >= 0 && static_cast<size_t>(i) < list->rows.size()) {
            target = list->rows[static_cast<size_t>(i)].id;
        }
    }
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "minutes_open");
    cJSON_AddBoolToObject(obj, "ok", !target.empty());
    if (target.empty()) {
        cJSON_AddStringToObject(obj, "detail", "need_id_or_index");
    } else {
        MinutesPostOpenRequest(target);
        cJSON_AddStringToObject(obj, "detail", "requested");
        cJSON_AddStringToObject(obj, "id", target.c_str());
        const MinutesDetailPtr detail = MinutesGetDetail(target);
        cJSON_AddBoolToObject(obj, "cached", detail != nullptr);
        if (detail) {
            cJSON_AddNumberToObject(obj, "paragraphs", static_cast<double>(detail->paragraphs.size()));
            cJSON_AddNumberToObject(obj, "todos", static_cast<double>(detail->todos.size()));
        }
        AddState(obj, "state", MinutesDetailState(target));
    }
    ReplyObject(obj, reply);
}

bool DevBridgeMinutesHandle(const char* name, const cJSON* root, void (*reply)(const char* json)) {
    if (!std::strcmp(name, "minutes_list")) {
        HandleList("minutes_list", reply);
    } else if (!std::strcmp(name, "minutes_open")) {
        HandleOpen(root, reply);
    } else if (!std::strcmp(name, "minutes_refresh")) {
        // 刷新列表并看一次新纪要（改了 SD 上的 gateway.txt 之后也用它重读配置）
        MinutesRequestList();
        MinutesRequestEvents();
        HandleList("minutes_refresh", reply);
    } else {
        return false;
    }
    return true;
}

#else

bool DevBridgeMinutesHandle(const char*, const cJSON*, void (*)(const char*)) {
    return false;
}

#endif
