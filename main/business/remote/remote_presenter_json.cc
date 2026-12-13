// 副屏协议 JSON 负载的解析与组包（cJSON）。
#include "business/remote/remote_presenter_json.h"

#include <cJSON.h>
#include <cstdio>
#include <memory>

namespace remote {

namespace {
struct JsonDeleter {
    void operator()(cJSON* json) const { cJSON_Delete(json); }
};
using JsonPtr = std::unique_ptr<cJSON, JsonDeleter>;

void ReadString(const cJSON* root, const char* key, size_t max_bytes, std::string& out) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsString(item) && item->valuestring != nullptr) {
        out = item->valuestring;
        TruncateUtf8(out, max_bytes);
    }
}

void ReadInt(const cJSON* root, const char* key, int& out) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsNumber(item)) {
        const double value = item->valuedouble;
        out = value < -2147483647.0 ? -2147483647 : value > 2147483647.0 ? 2147483647 : static_cast<int>(value);
    }
}
}  // namespace

void TruncateUtf8(std::string& text, size_t max_bytes) {
    if (text.size() <= max_bytes) {
        return;
    }
    size_t cut = max_bytes;
    // 退到一个字符的开头（不是 10xxxxxx 续字节）
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    text.resize(cut);
}

bool ParsePresenterState(const char* json, size_t length, PresenterState& out) {
    JsonPtr root(cJSON_ParseWithLength(json, length));
    if (!root || !cJSON_IsObject(root.get())) {
        return false;
    }
    PresenterState state;
    const cJSON* r = root.get();
    ReadString(r, "app", 32, state.app);
    ReadString(r, "source", 32, state.source);
    const cJSON* playing = cJSON_GetObjectItemCaseSensitive(r, "playing");
    if (cJSON_IsBool(playing)) {
        state.playing = cJSON_IsTrue(playing);
    }
    ReadInt(r, "slide", state.slide);
    ReadInt(r, "total", state.total);
    ReadString(r, "title", kMaxTitleBytes, state.title);
    ReadString(r, "notes", kMaxNotesBytes, state.notes);
    ReadString(r, "script", kMaxScriptBytes, state.script);
    ReadString(r, "next_title", kMaxTitleBytes, state.next_title);
    const cJSON* started = cJSON_GetObjectItemCaseSensitive(r, "started_at");
    if (cJSON_IsNumber(started) && started->valuedouble > 0) {
        state.started_at = static_cast<int64_t>(started->valuedouble);
    }
    ReadInt(r, "countdown_s", state.countdown_s);
    if (state.slide < 0) {
        state.slide = 0;
    }
    if (state.total < 0) {
        state.total = 0;
    }
    if (state.countdown_s < 0) {
        state.countdown_s = 0;
    }
    out = std::move(state);
    return true;
}

bool ParseHello(const char* json, size_t length, int& version, std::string& name) {
    JsonPtr root(cJSON_ParseWithLength(json, length));
    if (!root || !cJSON_IsObject(root.get())) {
        return false;
    }
    version = 0;
    ReadInt(root.get(), "ver", version);
    name.clear();
    ReadString(root.get(), "name", kMaxHostNameBytes, name);
    return true;
}

static std::string Print(cJSON* object) {
    JsonPtr holder(object);
    if (!holder) {
        return {};
    }
    char* text = cJSON_PrintUnformatted(holder.get());
    if (text == nullptr) {
        return {};
    }
    std::string result(text);
    cJSON_free(text);
    return result;
}

std::string BuildHelloAck(int thumb_w, int thumb_h, int next_w, int next_h, int mtu) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return {};
    }
    cJSON_AddNumberToObject(root, "ver", 1);
    cJSON_AddNumberToObject(root, "thumb_w", thumb_w);
    cJSON_AddNumberToObject(root, "thumb_h", thumb_h);
    cJSON_AddNumberToObject(root, "next_w", next_w);
    cJSON_AddNumberToObject(root, "next_h", next_h);
    cJSON_AddNumberToObject(root, "mtu", mtu);
    return Print(root);
}

std::string BuildCmd(const char* cmd) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return {};
    }
    cJSON_AddStringToObject(root, "cmd", cmd);
    return Print(root);
}

std::string BuildGotoCmd(int slide) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return {};
    }
    cJSON_AddStringToObject(root, "cmd", "goto");
    cJSON_AddNumberToObject(root, "slide", slide);
    return Print(root);
}

std::string BuildCountdownCmd(int seconds) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return {};
    }
    cJSON_AddStringToObject(root, "cmd", "countdown");
    cJSON_AddNumberToObject(root, "seconds", seconds);
    return Print(root);
}

}  // namespace remote
