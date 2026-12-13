#include "ui/common/runtime/dev_bridge_sms.h"

#include "sdkconfig.h"

#if CONFIG_METALIO_DEV_BRIDGE && CONFIG_DISPLAY_BACKEND_EPDIY

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <cJSON.h>
#include <driver/usb_serial_jtag.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "boards/common/board/board.h"
#include "boards/common/board/dual_network_board.h"
#include "boards/common/board/nt26_board.h"
#include "business/network/network_settings.h"
#include "business/telephony/sms_at_policy.h"
#include "business/telephony/sms_pdu.h"
#include "business/telephony/sms_service.h"
#include "business/telephony/sms_store.h"
#include "boards/common/power/bq27220/bq27220_gauge.h"
#include "sysmgmt/power/policy/power_policy.h"

static constexpr const char* kTag = "DevBridgeSms";
static constexpr int kCglaLimitPerBoot = 10;  // AT+CGLA（鉴权相关）每次开机的放行上限
static constexpr size_t kLineChunk = 360;     // 单行回显上限：转义后仍须放进 1KB 的输出缓冲

static std::atomic<int> s_cgla_count{0};
static std::atomic<bool> s_tap_on{false};

static Nt26Board* CellularBoard() {
    auto& board = Board::GetInstance();
    auto* dual = dynamic_cast<DualNetworkBoard*>(&board);
    return dynamic_cast<Nt26Board*>(dual ? &dual->GetCurrentBoard() : &board);
}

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

static const char* ErrName(esp_err_t err) {
    switch (err) {
        case ESP_OK:
            return "ok";
        case ESP_ERR_TIMEOUT:
            return "timeout";
        case ESP_ERR_INVALID_STATE:
            return "not_ready";
        case ESP_FAIL:
            return "error";
        default:
            return "failed";
    }
}

// {"cmd":"at","line":"AT+CSMS?","timeout_ms":5000,"until":"OK"}
// 先逐行回 at_line（已脱敏），最后回 at（结果、耗时、原始字节数）
static void HandleAt(const cJSON* root, void (*reply)(const char*)) try {
    const cJSON* line = cJSON_GetObjectItemCaseSensitive(root, "line");
    const cJSON* timeout = cJSON_GetObjectItemCaseSensitive(root, "timeout_ms");
    const cJSON* until = cJSON_GetObjectItemCaseSensitive(root, "until");
    if (!cJSON_IsString(line)) {
        ReplySimple(reply, "at", false, "need_line");
        return;
    }
    const std::string command = line->valuestring;
    const sms::AtCheck check = sms::CheckDebugAt(command);
    if (check.verdict == sms::AtVerdict::Deny) {
        ReplySimple(reply, "at", false, check.reason);
        return;
    }
    if (check.verdict == sms::AtVerdict::AllowRateLimited && s_cgla_count.load() >= kCglaLimitPerBoot) {
        ReplySimple(reply, "at", false, "rate_limited");
        return;
    }
    Nt26Board* nt26 = CellularBoard();
    if (nt26 == nullptr) {
        ReplySimple(reply, "at", false, "no_cellular");
        return;
    }
    const uint32_t timeout_ms =
        cJSON_IsNumber(timeout) && timeout->valueint >= 100 && timeout->valueint <= 30000 ? timeout->valueint : 5000;
    const std::string marker = cJSON_IsString(until) && until->valuestring[0] != '\0' ? until->valuestring : "OK\r\n";
    std::string response;
    esp_err_t err;
    const int64_t started = esp_timer_get_time();
    {
        NetworkModemSession session;
        if (!session) {
            ReplySimple(reply, "at", false, "busy");
            return;
        }
        if (check.verdict == sms::AtVerdict::AllowRateLimited) {
            s_cgla_count.fetch_add(1);
        }
        err = nt26->SendAtCommandCollectUntil(command, response, timeout_ms, marker.c_str());
    }
    const unsigned elapsed = static_cast<unsigned>((esp_timer_get_time() - started) / 1000);
    ESP_LOGI(kTag, "operation=at code=%d bytes=%u elapsed_ms=%u", int(err), static_cast<unsigned>(response.size()), elapsed);
    const std::string redacted = sms::RedactAtText(command, response);
    int lines = 0;
    size_t start = 0;
    while (start < redacted.size()) {
        size_t end = redacted.find('\n', start);
        if (end == std::string::npos) {
            end = redacted.size();
        }
        size_t pos = start;
        do {
            // 过长的行按 UTF-8 字符边界切块
            size_t take = std::min(kLineChunk, end - pos);
            while (take > 0 && pos + take < end && (static_cast<unsigned char>(redacted[pos + take]) & 0xC0) == 0x80) {
                --take;
            }
            if (take == 0) {
                take = std::min(kLineChunk, end - pos);
            }
            cJSON* obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "cmd", "at_line");
            cJSON_AddNumberToObject(obj, "i", lines++);
            cJSON_AddStringToObject(obj, "text", redacted.substr(pos, take).c_str());
            ReplyObject(obj, reply);
            pos += take;
        } while (pos < end);
        start = end + 1;
    }
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "at");
    cJSON_AddBoolToObject(obj, "ok", err == ESP_OK);
    cJSON_AddStringToObject(obj, "detail", ErrName(err));
    cJSON_AddNumberToObject(obj, "code", err);
    cJSON_AddNumberToObject(obj, "bytes", static_cast<double>(response.size()));
    cJSON_AddNumberToObject(obj, "lines", lines);
    cJSON_AddNumberToObject(obj, "ms", elapsed);
    if (check.verdict == sms::AtVerdict::AllowRateLimited) {
        cJSON_AddNumberToObject(obj, "cgla_left", kCglaLimitPerBoot - s_cgla_count.load());
    }
    ReplyObject(obj, reply);
} catch (const std::bad_alloc&) {
    ReplySimple(reply, "at", false, "no_memory");
}

// 在模组主任务中执行：脱敏后直接写串口，不等待（主机没在读时丢弃）
static void TapUrc(const std::string& urc) {
    try {
        cJSON* obj = cJSON_CreateObject();
        if (obj == nullptr) {
            return;
        }
        cJSON_AddStringToObject(obj, "urc", sms::RedactUrc(urc).c_str());
        cJSON_AddNumberToObject(obj, "t_ms", static_cast<double>(esp_timer_get_time() / 1000));
        char* printed = cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
        if (printed == nullptr) {
            return;
        }
        std::string line = std::string("\r\n@URC ") + printed + "\r\n";
        cJSON_free(printed);
        usb_serial_jtag_write_bytes(line.data(), line.size(), 0);
    } catch (const std::bad_alloc&) {
    }
}

// {"cmd":"urc_tap","on":true|false}
static void HandleUrcTap(const cJSON* root, void (*reply)(const char*)) {
    Nt26Board* nt26 = CellularBoard();
    if (nt26 == nullptr) {
        ReplySimple(reply, "urc_tap", false, "no_cellular");
        return;
    }
    const bool on = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "on"));
    s_tap_on.store(on);
    nt26->SetUrcTapCallback(on ? TapUrc : nullptr);
    ReplySimple(reply, "urc_tap", true, on ? "on" : "off");
}

static const char* SendEndName(SmsSendEnd end) {
    switch (end) {
        case SmsSendEnd::None:
            return "none";
        case SmsSendEnd::Sent:
            return "sent";
        case SmsSendEnd::Failed:
            return "failed";
        case SmsSendEnd::Timeout:
            return "timeout";
        case SmsSendEnd::ModemBusy:
            return "modem_busy";
        case SmsSendEnd::NotReady:
            return "not_ready";
    }
    return "?";
}

// {"cmd":"sms_send","to":"+44…","text":"…","confirm":true}：必须显式确认，默认拒绝；等结果最多 150 秒
static void HandleSmsSend(const cJSON* root, void (*reply)(const char*)) try {
    const cJSON* to = cJSON_GetObjectItemCaseSensitive(root, "to");
    const cJSON* text = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "confirm"))) {
        ReplySimple(reply, "sms_send", false, "need_confirm");
        return;
    }
    if (!cJSON_IsString(to) || !cJSON_IsString(text)) {
        ReplySimple(reply, "sms_send", false, "need_to_and_text");
        return;
    }
    static const char* const kRequest[] = {"queued", "busy", "invalid_number", "empty", "too_long", "unavailable"};
    const SmsSendRequest request = SmsSend(to->valuestring, text->valuestring);
    if (request != SmsSendRequest::Queued) {
        ReplySimple(reply, "sms_send", false, kRequest[static_cast<int>(request)]);
        return;
    }
    const sms::TextPlan plan = sms::PlanText(text->valuestring);
    const int64_t deadline = esp_timer_get_time() + 150LL * 1000000;
    SmsSendSnapshot snap = SmsGetSendSnapshot();
    while (snap.running && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(200));
        snap = SmsGetSendSnapshot();
    }
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "sms_send");
    cJSON_AddBoolToObject(obj, "ok", !snap.running && snap.end == SmsSendEnd::Sent);
    cJSON_AddStringToObject(obj, "detail", snap.running ? "still_running" : SendEndName(snap.end));
    cJSON_AddStringToObject(obj, "to", sms::MaskNumber(to->valuestring).c_str());
    cJSON_AddStringToObject(obj, "alphabet", plan.alphabet == sms::Alphabet::Gsm7 ? "gsm7" : "ucs2");
    cJSON_AddNumberToObject(obj, "text_chars", static_cast<double>(plan.chars));
    cJSON_AddNumberToObject(obj, "parts", snap.parts);
    cJSON_AddNumberToObject(obj, "parts_sent", snap.parts_sent);
    cJSON_AddNumberToObject(obj, "cms_error", snap.cms_error);
    ReplyObject(obj, reply);
} catch (const std::bad_alloc&) {
    ReplySimple(reply, "sms_send", false, "no_memory");
}

static void HandleSmsStatus(const char* cmd, void (*reply)(const char*)) {
    const SmsServiceStatus st = SmsGetStatus();
    const SmsThreadList threads = SmsStoreThreads();
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", cmd);
    cJSON_AddBoolToObject(obj, "ok", true);
    cJSON_AddBoolToObject(obj, "running", st.running);
    cJSON_AddBoolToObject(obj, "configured", st.configured);
    cJSON_AddNumberToObject(obj, "cnmi_mode", st.cnmi_mode);
    cJSON_AddNumberToObject(obj, "csms_service", st.csms_service);
    cJSON_AddStringToObject(obj, "mem", st.mem);
    cJSON_AddNumberToObject(obj, "mem_used", st.mem_used);
    cJSON_AddNumberToObject(obj, "mem_total", st.mem_total);
    cJSON_AddNumberToObject(obj, "urc_cmti", st.urc_cmti);
    cJSON_AddNumberToObject(obj, "urc_cmt", st.urc_cmt);
    cJSON_AddNumberToObject(obj, "urc_cds", st.urc_cds);
    cJSON_AddNumberToObject(obj, "stored", st.stored);
    cJSON_AddNumberToObject(obj, "duplicates", st.duplicates);
    cJSON_AddNumberToObject(obj, "deleted", st.deleted);
    cJSON_AddNumberToObject(obj, "undecodable", st.undecodable);
    cJSON_AddNumberToObject(obj, "store_failures", st.store_failures);
    cJSON_AddNumberToObject(obj, "polls", st.polls);
    cJSON_AddNumberToObject(obj, "sent_parts", st.sent_parts);
    cJSON_AddNumberToObject(obj, "send_failures", st.send_failures);
    cJSON_AddNumberToObject(obj, "last_cms_error", st.last_cms_error);
    cJSON_AddNumberToObject(obj, "last_at_error", st.last_at_error);
    cJSON_AddBoolToObject(obj, "index_loaded", SmsStoreIndexLoaded());
    cJSON_AddNumberToObject(obj, "threads", threads ? static_cast<double>(threads->size()) : 0);
    cJSON_AddNumberToObject(obj, "unread", SmsStoreUnreadTotal());
    cJSON_AddBoolToObject(obj, "urc_tap", s_tap_on.load());
    cJSON_AddNumberToObject(obj, "cgla_used", s_cgla_count.load());
    ReplyObject(obj, reply);
}

// {"cmd":"power_current"}：电量计当前电流（正值充电）与最近一次待机会话统计，用于对比「待机时保持信号」开/关的待机耗电。
// 接着 USB 时读到的是充电电流；待机统计是待机期间（电池供电）采的，待机结束后再接 USB 读即可。
static void HandlePowerCurrent(void (*reply)(const char*)) {
    auto& gauge = Bq27220Gauge::GetInstance();
    int16_t current = 0;
    int16_t average = 0;
    uint16_t capacity = 0;
    uint16_t mv = 0;
    const bool has_current = gauge.ReadCurrentMa(current);
    const bool has_average = gauge.ReadAverageCurrentMa(average);
    const bool has_capacity = gauge.ReadRemainingCapacityMah(capacity);
    const bool has_voltage = gauge.ReadVoltageMv(mv);
    auto& pp = PowerPolicy::GetInstance();
    const StandbyPowerStats st = pp.GetStandbyPowerStats();
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "power_current");
    cJSON_AddBoolToObject(obj, "ok", has_current || has_average);
    if (has_current) cJSON_AddNumberToObject(obj, "current_ma", current);
    if (has_average) cJSON_AddNumberToObject(obj, "avg_current_ma", average);
    if (has_capacity) cJSON_AddNumberToObject(obj, "remaining_mah", capacity);
    if (has_voltage) cJSON_AddNumberToObject(obj, "voltage_mv", mv);
    cJSON_AddBoolToObject(obj, "keep_signal_pref", pp.GetStandbyKeepCellular());
    cJSON_AddBoolToObject(obj, "keep_signal_effective", pp.StandbyKeepsCellular());
    cJSON_AddNumberToObject(obj, "keep_signal_fallback", static_cast<int>(pp.GetStandbyKeepCellularFallback()));
    cJSON* sb = cJSON_AddObjectToObject(obj, "standby");
    if (sb != nullptr && st.valid) {
        cJSON_AddBoolToObject(sb, "active", st.active);
        cJSON_AddBoolToObject(sb, "keep_signal", st.keep_cellular);
        cJSON_AddNumberToObject(sb, "duration_s", static_cast<double>(st.duration_ms) / 1000.0);
        cJSON_AddNumberToObject(sb, "slices", st.slices);
        cJSON_AddNumberToObject(sb, "timer_wakes", st.timer_wakes);
        cJSON_AddNumberToObject(sb, "key_wakes", st.key_wakes);
        cJSON_AddNumberToObject(sb, "modem_wakes", st.modem_wakes);
        cJSON_AddNumberToObject(sb, "aborted", st.aborted);
        cJSON_AddNumberToObject(sb, "capacity_start_mah", st.capacity_start_mah);
        cJSON_AddNumberToObject(sb, "capacity_end_mah", st.capacity_end_mah);
        if (st.capacity_start_mah >= 0 && st.capacity_end_mah >= 0 && st.duration_ms >= 60000) {
            // 剩余容量差折算平均电流（分辨率 1 mAh，待机越久越准）
            const double used = st.capacity_start_mah - st.capacity_end_mah;
            cJSON_AddNumberToObject(sb, "est_avg_ma_from_capacity", used * 3600000.0 / static_cast<double>(st.duration_ms));
        }
        if (st.avg_current_samples > 0) {
            cJSON_AddNumberToObject(sb, "avg_current_ma_at_timer_wakes",
                                    static_cast<double>(st.avg_current_sum_ma) / st.avg_current_samples);
            cJSON_AddNumberToObject(sb, "avg_current_samples", st.avg_current_samples);
        }
    }
    ReplyObject(obj, reply);
}

bool DevBridgeSmsHandle(const char* name, const cJSON* root, void (*reply)(const char* json)) {
    if (!std::strcmp(name, "power_current")) {
        HandlePowerCurrent(reply);
        return true;
    }
    if (!std::strcmp(name, "at")) {
        HandleAt(root, reply);
    } else if (!std::strcmp(name, "urc_tap")) {
        HandleUrcTap(root, reply);
    } else if (!std::strcmp(name, "sms_send")) {
        HandleSmsSend(root, reply);
    } else if (!std::strcmp(name, "sms_status")) {
        HandleSmsStatus("sms_status", reply);
    } else if (!std::strcmp(name, "sms_poll")) {
        SmsRequestPoll();
        HandleSmsStatus("sms_poll", reply);
    } else {
        return false;
    }
    return true;
}

#else

bool DevBridgeSmsHandle(const char*, const cJSON*, void (*)(const char*)) {
    return false;
}

#endif
