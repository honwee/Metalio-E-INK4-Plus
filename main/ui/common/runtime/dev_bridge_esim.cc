#include "ui/common/runtime/dev_bridge_esim.h"

#include "sdkconfig.h"

#if CONFIG_METALIO_DEV_BRIDGE && CONFIG_DISPLAY_BACKEND_EPDIY

#include <cstdio>
#include <cstring>
#include <string>
#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "business/esim/esim_service.h"

static void ReplyObject(cJSON* obj, void (*reply)(const char*)) {
    char* printed = obj ? cJSON_PrintUnformatted(obj) : nullptr;
    reply(printed ? printed : "{\"ok\":false,\"detail\":\"no_memory\"}");
    if (printed) {
        cJSON_free(printed);
    }
    cJSON_Delete(obj);
}

static void ReplySimple(void (*reply)(const char*), const char* cmd, bool ok, const char* detail) {
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", cmd);
    cJSON_AddBoolToObject(obj, "ok", ok);
    cJSON_AddStringToObject(obj, "detail", detail);
    ReplyObject(obj, reply);
}

static const char* AidName(int index) {
    size_t count = 0;
    const esim::IsdrAid* table = esim::IsdrAidTable(count);
    return index >= 0 && static_cast<size_t>(index) < count ? table[index].name : "?";
}

static const char* AidLabel(int index) {
    size_t count = 0;
    const esim::IsdrAid* table = esim::IsdrAidTable(count);
    return index >= 0 && static_cast<size_t>(index) < count ? table[index].label : "?";
}

static const char* StateName(esim::ProfileState state) {
    return state == esim::ProfileState::Enabled ? "enabled" : state == esim::ProfileState::Disabled ? "disabled" : "?";
}

static const char* ClassName(esim::ProfileClass c) {
    switch (c) {
        case esim::ProfileClass::Test: return "test";
        case esim::ProfileClass::Provisioning: return "provisioning";
        case esim::ProfileClass::Operational: return "operational";
        default: return "?";
    }
}

// 等操作完成（或进入重启倒计时）；超时返回 false
static bool WaitRequest(const EsimRequestPtr& request, uint32_t timeout_ms) {
    const int64_t until = esp_timer_get_time() + int64_t(timeout_ms) * 1000;
    while (esp_timer_get_time() < until) {
        if (request->completed.load(std::memory_order_acquire) ||
            request->progress.load(std::memory_order_acquire) == EsimProgress::Restart) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

static void AddRequestResult(cJSON* obj, const EsimRequest& r) {
    cJSON_AddBoolToObject(obj, "ok", r.ok);
    cJSON_AddStringToObject(obj, "detail", EsimFailCode(r.fail));
    cJSON_AddNumberToObject(obj, "card_code", r.card_code);
    cJSON_AddNumberToObject(obj, "cme", r.cme);
    char sw[8];
    std::snprintf(sw, sizeof(sw), "%04X", r.sw);
    cJSON_AddStringToObject(obj, "sw", sw);
}

// {"cmd":"esim_probe"}：每个安全域一行 esim_probe_domain，最后一行 esim_probe
static void HandleProbe(void (*reply)(const char*)) {
    const int64_t started = esp_timer_get_time();
    const EsimRequestPtr request = EsimSubmitProbe();
    if (!request) {
        ReplySimple(reply, "esim_probe", false, "busy");
        return;
    }
    if (!WaitRequest(request, 60000)) {
        ReplySimple(reply, "esim_probe", false, "timeout");
        return;
    }
    int domains = 0;
    if (request->snapshot) {
        for (const auto& d : request->snapshot->domains) {
            cJSON* obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "cmd", "esim_probe_domain");
            cJSON_AddNumberToObject(obj, "card", ++domains);
            cJSON_AddStringToObject(obj, "aid", AidName(d.aid_index));
            cJSON_AddStringToObject(obj, "label", AidLabel(d.aid_index));
            cJSON_AddStringToObject(obj, "eid", esim::MaskMiddle(d.eid, 6, 4).c_str());
            cJSON_AddStringToObject(obj, "svn", d.info.svn.c_str());
            cJSON_AddStringToObject(obj, "profile_version", d.info.profile_version.c_str());
            cJSON_AddStringToObject(obj, "euicc_fw", d.info.firmware.c_str());
            if (d.info.has_resource) {
                cJSON_AddNumberToObject(obj, "free_nvm", d.info.free_nvm);
                cJSON_AddNumberToObject(obj, "free_vm", d.info.free_vm);
                cJSON_AddNumberToObject(obj, "installed_apps", d.info.installed_apps);
            }
            cJSON_AddNumberToObject(obj, "profiles", static_cast<double>(d.profiles.size()));
            cJSON_AddNumberToObject(obj, "profiles_error", d.profiles_error);
            cJSON_AddNumberToObject(obj, "notifications", d.notifications);
            ReplyObject(obj, reply);
        }
    }
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "esim_probe");
    AddRequestResult(obj, *request);
    cJSON_AddNumberToObject(obj, "domains", domains);
    if (request->snapshot) {
        cJSON_AddNumberToObject(obj, "tried", request->snapshot->tried);
        cJSON_AddStringToObject(obj, "estk_sku", request->snapshot->estk_sku.c_str());
        cJSON_AddStringToObject(obj, "estk_fw", request->snapshot->estk_firmware.c_str());
    }
    cJSON_AddNumberToObject(obj, "ms", static_cast<double>((esp_timer_get_time() - started) / 1000));
    ReplyObject(obj, reply);
}

// {"cmd":"esim_list"}：用最近一次读取结果（没有则先读），每个配置一行 esim_list_item，最后 esim_list_end
static void HandleList(void (*reply)(const char*)) {
    auto snapshot = EsimLastSnapshot();
    if (!snapshot) {
        const EsimRequestPtr request = EsimSubmitProbe();
        if (!request || !WaitRequest(request, 60000) || !request->ok) {
            ReplySimple(reply, "esim_list_end", false,
                        !request ? "busy" : request->completed.load() ? EsimFailCode(request->fail) : "timeout");
            return;
        }
        snapshot = request->snapshot;
    }
    int index = 0;
    int card = 0;
    for (const auto& d : snapshot->domains) {
        ++card;
        for (const auto& p : d.profiles) {
            cJSON* obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "cmd", "esim_list_item");
            cJSON_AddNumberToObject(obj, "index", ++index);
            cJSON_AddNumberToObject(obj, "card", card);
            cJSON_AddStringToObject(obj, "label", AidLabel(d.aid_index));
            cJSON_AddStringToObject(obj, "iccid_tail", esim::LastChars(p.iccid, 4).c_str());
            cJSON_AddStringToObject(obj, "state", StateName(p.state));
            cJSON_AddStringToObject(obj, "class", ClassName(p.profile_class));
            cJSON_AddStringToObject(obj, "nickname", p.nickname.c_str());
            cJSON_AddStringToObject(obj, "provider", p.provider.c_str());
            cJSON_AddStringToObject(obj, "name", p.name.c_str());
            ReplyObject(obj, reply);
        }
    }
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "esim_list_end");
    cJSON_AddBoolToObject(obj, "ok", true);
    cJSON_AddNumberToObject(obj, "count", index);
    cJSON_AddNumberToObject(obj, "cards", card);
    ReplyObject(obj, reply);
}

// 按 {"index":N}（esim_list 的序号）或 {"tail":"1234"}（ICCID 后 4 位）在最近快照里找配置
static const char* Resolve(const cJSON* root, int& aid_index, std::string& iccid) {
    const auto snapshot = EsimLastSnapshot();
    if (!snapshot) {
        return "need_esim_list_first";
    }
    const cJSON* index = cJSON_GetObjectItemCaseSensitive(root, "index");
    const cJSON* tail = cJSON_GetObjectItemCaseSensitive(root, "tail");
    int n = 0;
    int matches = 0;
    for (const auto& d : snapshot->domains) {
        for (const auto& p : d.profiles) {
            ++n;
            const bool hit = (cJSON_IsNumber(index) && index->valueint == n) ||
                             (cJSON_IsString(tail) && std::strlen(tail->valuestring) == 4 &&
                              esim::LastChars(p.iccid, 4) == tail->valuestring);
            if (hit) {
                ++matches;
                aid_index = d.aid_index;
                iccid = p.iccid;
            }
        }
    }
    if (matches == 0) {
        return "not_found";
    }
    return matches > 1 ? "ambiguous_tail_use_index" : nullptr;
}

static bool Confirmed(const cJSON* root) {
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "confirm"));
}

// {"cmd":"esim_enable","index":2,"confirm":true}：成功时在设备重启前回复
static void HandleEnable(const cJSON* root, void (*reply)(const char*)) {
    if (!Confirmed(root)) {
        ReplySimple(reply, "esim_enable", false, "need_confirm");
        return;
    }
    int aid_index = -1;
    std::string iccid;
    if (const char* error = Resolve(root, aid_index, iccid)) {
        ReplySimple(reply, "esim_enable", false, error);
        return;
    }
    const EsimRequestPtr request = EsimSubmitEnable(aid_index, iccid);
    if (!request) {
        ReplySimple(reply, "esim_enable", false, "busy");
        return;
    }
    const bool finished = WaitRequest(request, 90000);
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "esim_enable");
    if (!finished) {
        cJSON_AddBoolToObject(obj, "ok", false);
        cJSON_AddStringToObject(obj, "detail", "timeout");
    } else {
        AddRequestResult(obj, *request);
        if (request->progress.load() == EsimProgress::Restart) {
            cJSON_ReplaceItemInObject(obj, "ok", cJSON_CreateBool(true));
            const int64_t left = request->reboot_at_us.load() - esp_timer_get_time();
            cJSON_AddNumberToObject(obj, "reboot_in_ms", static_cast<double>(left > 0 ? left / 1000 : 0));
        }
        cJSON_AddNumberToObject(obj, "attempts", request->attempts);
        cJSON_AddStringToObject(obj, "iccid_tail", esim::LastChars(iccid, 4).c_str());
        cJSON_AddStringToObject(obj, "label", AidLabel(aid_index));
    }
    ReplyObject(obj, reply);
}

// {"cmd":"esim_nick","index":1,"nickname":"工作","confirm":true}
static void HandleNick(const cJSON* root, void (*reply)(const char*)) {
    if (!Confirmed(root)) {
        ReplySimple(reply, "esim_nick", false, "need_confirm");
        return;
    }
    const cJSON* nickname = cJSON_GetObjectItemCaseSensitive(root, "nickname");
    if (!cJSON_IsString(nickname)) {
        ReplySimple(reply, "esim_nick", false, "need_nickname");
        return;
    }
    int aid_index = -1;
    std::string iccid;
    if (const char* error = Resolve(root, aid_index, iccid)) {
        ReplySimple(reply, "esim_nick", false, error);
        return;
    }
    const EsimRequestPtr request = EsimSubmitNickname(aid_index, iccid, nickname->valuestring);
    if (!request) {
        ReplySimple(reply, "esim_nick", false, "busy");
        return;
    }
    if (!WaitRequest(request, 30000)) {
        ReplySimple(reply, "esim_nick", false, "timeout");
        return;
    }
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "esim_nick");
    AddRequestResult(obj, *request);
    cJSON_AddStringToObject(obj, "iccid_tail", esim::LastChars(iccid, 4).c_str());
    ReplyObject(obj, reply);
}

// {"cmd":"esim_guard"} 查看；{"act":"keep"} 保留当前；{"act":"rollback","confirm":true} 切回原配置
static void HandleGuard(const cJSON* root, void (*reply)(const char*)) {
    static const char* const kStates[] = {"idle", "watching", "offered", "rolling_back"};
    const cJSON* act = cJSON_GetObjectItemCaseSensitive(root, "act");
    const char* action = cJSON_IsString(act) ? act->valuestring : "";
    const char* detail = "";
    bool ok = true;
    if (!std::strcmp(action, "keep")) {
        EsimGuardKeep();
        detail = "kept";
    } else if (!std::strcmp(action, "rollback")) {
        if (!Confirmed(root)) {
            ok = false;
            detail = "need_confirm";
        } else {
            const EsimRequestPtr request = EsimSubmitRollback();
            ok = request && !(request->completed.load() && !request->ok);
            detail = !request ? "busy" : ok ? "submitted" : EsimFailCode(request->fail);
        }
    } else if (action[0] != '\0') {
        ok = false;
        detail = "bad_act";
    }
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "esim_guard");
    cJSON_AddBoolToObject(obj, "ok", ok);
    cJSON_AddStringToObject(obj, "detail", detail);
    cJSON_AddStringToObject(obj, "state", kStates[static_cast<int>(EsimGuardGetState()) & 3]);
    cJSON_AddNumberToObject(obj, "seconds_left", EsimGuardSecondsLeft());
    cJSON_AddNumberToObject(obj, "timeout_s", kEsimGuardSeconds);
    cJSON_AddBoolToObject(obj, "auto", EsimAutoRollbackEnabled());
    ReplyObject(obj, reply);
}

bool DevBridgeEsimHandle(const char* name, const cJSON* root, void (*reply)(const char* json)) {
    if (!std::strcmp(name, "esim_probe")) {
        HandleProbe(reply);
    } else if (!std::strcmp(name, "esim_list")) {
        HandleList(reply);
    } else if (!std::strcmp(name, "esim_enable")) {
        HandleEnable(root, reply);
    } else if (!std::strcmp(name, "esim_nick")) {
        HandleNick(root, reply);
    } else if (!std::strcmp(name, "esim_guard")) {
        HandleGuard(root, reply);
    } else {
        return false;
    }
    return true;
}

#else

bool DevBridgeEsimHandle(const char*, const cJSON*, void (*)(const char*)) {
    return false;
}

#endif
