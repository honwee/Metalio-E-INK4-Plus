#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <string>
#include <esp_log.h>
#include "assets/lang_cellular.h"
#include "assets/lang_config.h"
#include "assets/lang_screen.h"
#include "assets/lang_sms.h"
#include "business/telephony/call_log.h"
#include "business/telephony/phone_contacts.h"
#include "business/telephony/sms_pdu.h"
#include "business/telephony/sms_service.h"
#include "business/telephony/sms_store.h"
#include "ui/apps/telephony/phone_views.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/screen_gesture.h"
#include "ui/common/widgets/ime/zh_CN/screen_pinyin_input.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/weather_view.h"

// 短信三页：会话列表（电话页第四个分栏）、会话详情（气泡，收到在左、发出在右）、写短信。
// 墨水屏友好：无动画；发出的气泡实心反白，收到的气泡描边。界面不记录号码与正文日志。

static constexpr const char* kLogTag = "SmsUi";
static constexpr lv_coord_t kPad = UiSx(14);
static constexpr lv_coord_t kAvatar = UiSx(40);
static constexpr lv_coord_t kRadius = UiSx(10);
static constexpr lv_coord_t kNewButtonW = UiSx(132);
static constexpr lv_coord_t kFieldH = UiSy(40);
static constexpr lv_coord_t kSendH = UiSy(46);
static constexpr lv_coord_t kBorder = 2;
static constexpr lv_coord_t kActiveBorder = 4;

std::string SmsDisplayName(const PhoneContactList& contacts, const std::string& address) {
    if (const PhoneContact* contact = PhoneFindContact(contacts, address)) {
        return contact->name;
    }
    if (address.empty()) {
        return "?";
    }
    return PhoneFormatNumber(address);
}

// 今天显示时刻，一周内显示星期，更早显示月日；未对时为空
static void FormatTime(int64_t epoch, char* out, size_t size, bool with_clock = false) {
    out[0] = '\0';
    if (epoch < kCallLogMinValidEpoch) {
        return;
    }
    const std::time_t when = static_cast<std::time_t>(epoch);
    const std::time_t now = std::time(nullptr);
    std::tm date{};
    std::tm today{};
    localtime_r(&when, &date);
    localtime_r(&now, &today);
    today.tm_hour = today.tm_min = today.tm_sec = 0;
    const std::time_t midnight = std::mktime(&today);
    char clock[8];
    std::snprintf(clock, sizeof(clock), "%02d:%02d", date.tm_hour, date.tm_min);
    if (when >= midnight) {
        std::snprintf(out, size, "%s", clock);
    } else if (when >= midnight - 6 * 86400) {
        std::snprintf(out, size, with_clock ? "%s %s" : "%s", WeatherView_WeekdayShortName(date.tm_wday), clock);
    } else {
        std::snprintf(out, size, LangString_HOME_DATE_FMT, date.tm_mon + 1, date.tm_mday);
        if (with_clock) {
            const size_t used = std::strlen(out);
            std::snprintf(out + used, size - used, " %s", clock);
        }
    }
}

static lv_obj_t* CreatePill(lv_obj_t* parent, const char* text, bool filled) {
    lv_obj_t* pill = lv_obj_create(parent);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(pill, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(pill, filled ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(pill, UiColorForeground(), 0);
    lv_obj_set_style_border_width(pill, filled ? 0 : kBorder, 0);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(pill, UiSx(8), 0);
    lv_obj_set_style_pad_ver(pill, UiSy(1), 0);
    lv_obj_clear_flag(pill, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_t* label = lv_label_create(pill);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, UiFont(UiFontRole::CaptionEmphasis), 0);
    lv_obj_set_style_text_color(label, filled ? UiColorBackground() : UiColorForeground(), 0);
    return pill;
}

// ======================= 会话列表 =======================

namespace {
struct SmsListUi {
    lv_obj_t* list = nullptr;
    lv_coord_t width = 0;
};
}  // namespace

static SmsListUi s_list_ui;
static SmsThreadList s_threads;
static PhoneContactList s_list_contacts;
static uint32_t s_list_seen_version = UINT32_MAX;
static uint32_t s_list_seen_contacts = UINT32_MAX;
static bool s_list_seen_loaded = false;

static void OnThreadClicked(lv_event_t* e) {
    const size_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    if (s_threads && index < s_threads->size()) {
        const SmsThreadSummary& thread = (*s_threads)[index];
        PhoneShellShowSmsThread(thread.key, thread.address);
    }
}

static void CreateThreadRow(size_t index, lv_coord_t y) {
    const SmsThreadSummary& thread = (*s_threads)[index];
    const PhoneContact* contact = PhoneFindContact(s_list_contacts, thread.address);
    const bool alnum = std::any_of(thread.address.begin(), thread.address.end(),
                                   [](char c) { return std::isalpha(static_cast<unsigned char>(c)); });
    const std::string avatar_name = contact ? contact->name : alnum ? thread.address : std::string();
    const lv_coord_t width = s_list_ui.width;
    lv_obj_t* row = PhoneCreateListRow(s_list_ui.list, avatar_name, width, kPhoneListRowH, y, kPad, kAvatar);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(row);
    lv_obj_add_event_cb(row, OnThreadClicked, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<uintptr_t>(index)));

    char time_text[32];
    FormatTime(thread.last_time, time_text, sizeof(time_text));
    lv_obj_t* time_lbl = lv_label_create(row);
    lv_label_set_text(time_lbl, time_text);
    lv_obj_set_style_text_font(time_lbl, UiFont(UiFontRole::Caption), 0);
    lv_obj_align(time_lbl, LV_ALIGN_TOP_RIGHT, -kPad, kPhoneListTitleTop);

    const lv_coord_t text_x = kPad + kAvatar + UiSx(10);
    const lv_coord_t text_w = width - text_x - kPad - UiSx(96);
    PhoneCreateListTitle(row, SmsDisplayName(s_list_contacts, thread.address).c_str(), text_x, kPhoneListTitleTop, text_w);

    const lv_coord_t sub_y = kPhoneListRowH / 2 + UiSy(4);
    std::string preview = thread.preview;
    if (thread.last_outgoing && thread.last_state == SmsSendState::Failed) {
        preview = std::string("[") + LangString_SMS_STATE_FAILED + "] " + preview;
    }
    lv_obj_t* sub = lv_label_create(row);
    lv_label_set_text(sub, preview.c_str());
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(sub, text_w);
    lv_obj_set_style_text_font(sub, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_pos(sub, text_x, sub_y);
    for (uint32_t c = 0; c < lv_obj_get_child_count(row); ++c) {
        lv_obj_clear_flag(lv_obj_get_child(row, c), LV_OBJ_FLAG_CLICKABLE);
    }
    if (thread.unread > 0) {
        char count[8];
        std::snprintf(count, sizeof(count), "%u", static_cast<unsigned>(thread.unread));
        lv_obj_t* tag = CreatePill(row, count, true);
        lv_obj_align(tag, LV_ALIGN_TOP_RIGHT, -kPad, sub_y);
    }
    PhoneCreateListDivider(row, kPad, kPhoneListRowH - 1, width - 2 * kPad);
}

static void ListRebuild(bool reset_scroll) {
    s_threads = SmsStoreThreads();
    s_list_contacts = PhoneContactsGet();
    const int32_t scroll_y = reset_scroll ? 0 : lv_obj_get_scroll_y(s_list_ui.list);
    lv_obj_clean(s_list_ui.list);
    lv_obj_scroll_to_y(s_list_ui.list, 0, LV_ANIM_OFF);
    if (!SmsStoreIndexLoaded()) {
        PhoneCreateEmptyHint(s_list_ui.list, LangString_SMS_LOADING);
        return;
    }
    if (!s_threads || s_threads->empty()) {
        PhoneCreateEmptyHint(s_list_ui.list, LangString_SMS_EMPTY);
        return;
    }
    for (size_t i = 0; i < s_threads->size(); ++i) {
        CreateThreadRow(i, static_cast<lv_coord_t>(i * kPhoneListRowH));
    }
    PhoneRestoreListScroll(s_list_ui.list, scroll_y);
}

void SmsListViewCreate(const PhoneViewArea& area) try {
    s_list_ui = {};
    PhoneContactsRequestLoad();
    s_list_ui.width = area.width;

    lv_obj_t* compose = PhoneCreateFilledButton(area.root, kNewButtonW, kPhoneListBarH, LV_RADIUS_CIRCLE);
    lv_obj_set_pos(compose, kPad, kPhoneListBarTop);
    lv_obj_add_event_cb(compose, [](lv_event_t*) { PhoneShellShowSmsCompose(std::string()); }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* label = lv_label_create(compose);
    lv_label_set_text(label, LangString_SMS_NEW);
    lv_obj_set_style_text_font(label, UiFont(UiFontRole::CaptionEmphasis), 0);
    lv_obj_set_style_text_color(label, UiColorBackground(), 0);
    lv_obj_center(label);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);

    const lv_coord_t line_y = kPhoneListBarTop + kPhoneListBarH + kPhoneListBarGap - 1;
    PhoneCreateListDivider(area.root, kPad, line_y, area.width - 2 * kPad);
    const lv_coord_t list_top = line_y + 1;
    s_list_ui.list = lv_obj_create(area.root);
    lv_obj_remove_style_all(s_list_ui.list);
    lv_obj_set_size(s_list_ui.list, area.width, area.height - list_top);
    lv_obj_set_pos(s_list_ui.list, 0, list_top);
    ScreenConfigurePagedViewport(s_list_ui.list, false, PhoneListGesture);

    s_list_seen_version = SmsStoreVersion();
    s_list_seen_contacts = PhoneContactsVersion();
    s_list_seen_loaded = SmsStoreIndexLoaded();
    ListRebuild(true);
} catch (const std::bad_alloc&) {
    ESP_LOGE(kLogTag, "operation=list result=no_memory");
    ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
}

void SmsListViewPoll() try {
    if (s_list_ui.list == nullptr) {
        return;
    }
    const uint32_t version = SmsStoreVersion();
    const uint32_t contacts = PhoneContactsVersion();
    const bool loaded = SmsStoreIndexLoaded();
    if (version != s_list_seen_version || contacts != s_list_seen_contacts || loaded != s_list_seen_loaded) {
        s_list_seen_version = version;
        s_list_seen_contacts = contacts;
        s_list_seen_loaded = loaded;
        ListRebuild(false);
    }
} catch (const std::bad_alloc&) {
    ESP_LOGE(kLogTag, "operation=list result=no_memory");
}

bool SmsListViewPage(int delta) {
    return PhoneListPage(s_list_ui.list, delta);
}

void SmsListViewDestroy() {
    s_list_ui = {};
    s_threads.reset();
    s_list_contacts.reset();
}

// ======================= 会话详情 =======================

namespace {
struct SmsThreadUi {
    lv_obj_t* list = nullptr;
    lv_coord_t width = 0;
    std::string key;
    std::string address;
};
}  // namespace

static SmsThreadUi s_thread_ui;
static SmsMessageList s_messages;
static uint32_t s_thread_seen_version = UINT32_MAX;
static size_t s_thread_shown = SIZE_MAX;  // 已显示的条数，变化时滚到底部

static std::string MessageMeta(const SmsMessage& message, int64_t now) {
    char time_text[40];
    FormatTime(message.timestamp, time_text, sizeof(time_text), true);
    std::string meta = time_text;
    char status[64] = "";
    if (message.outgoing) {
        if (message.state == SmsSendState::Sending) {
            std::snprintf(status, sizeof(status), "%s", LangString_SMS_STATE_SENDING);
        } else if (message.state == SmsSendState::Failed) {
            if (message.parts_sent > 0) {
                std::snprintf(status, sizeof(status), LangString_SMS_STATE_PARTIAL_FMT, unsigned(message.parts_sent),
                              unsigned(message.parts));
            } else {
                std::snprintf(status, sizeof(status), "%s", LangString_SMS_STATE_FAILED);
            }
        }
    } else {
        const SmsCompleteness completeness = SmsMessageCompleteness(message, now);
        if (completeness != SmsCompleteness::Complete) {
            std::snprintf(status, sizeof(status),
                          completeness == SmsCompleteness::Incomplete ? LangString_SMS_INCOMPLETE_FMT
                                                                      : LangString_SMS_RECEIVING_FMT,
                          unsigned(SmsMessageSegmentsHave(message)), unsigned(message.concat_total));
        }
    }
    if (status[0] != '\0') {
        if (!meta.empty()) {
            meta += " · ";
        }
        meta += status;
    }
    return meta;
}

static void CreateBubble(const SmsMessage& message, int64_t now) {
    lv_obj_t* row = lv_obj_create(s_thread_ui.list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
    const lv_flex_align_t side = message.outgoing ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START;
    lv_obj_set_flex_align(row, side, side, side);
    lv_obj_set_style_pad_row(row, UiSy(4), 0);
    lv_obj_clear_flag(row, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    const std::string text = message.raw.empty() ? SmsMessageText(message) : std::string(LangString_SMS_UNDECODABLE);
    const lv_font_t* font = UiFont();
    const lv_coord_t pad_h = UiSx(12);
    const lv_coord_t pad_v = UiSy(8);
    const lv_coord_t max_text_w = s_thread_ui.width * 78 / 100 - 2 * pad_h;
    lv_point_t extent{};
    lv_text_get_size(&extent, text.c_str(), font, 0, 0, max_text_w, LV_TEXT_FLAG_NONE);

    lv_obj_t* bubble = lv_obj_create(row);
    lv_obj_remove_style_all(bubble);
    lv_obj_set_size(bubble, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(bubble, pad_h, 0);
    lv_obj_set_style_pad_ver(bubble, pad_v, 0);
    lv_obj_set_style_radius(bubble, kRadius * 2, 0);
    lv_obj_set_style_bg_color(bubble, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(bubble, message.outgoing ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(bubble, UiColorForeground(), 0);
    lv_obj_set_style_border_width(bubble, message.outgoing ? 0 : kBorder, 0);
    lv_obj_clear_flag(bubble, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_t* label = lv_label_create(bubble);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(label, std::min<lv_coord_t>(extent.x + 1, max_text_w));
    lv_label_set_text(label, text.c_str());
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, message.outgoing ? UiColorBackground() : UiColorForeground(), 0);

    const std::string meta = MessageMeta(message, now);
    if (!meta.empty()) {
        lv_obj_t* meta_label = lv_label_create(row);
        lv_label_set_text(meta_label, meta.c_str());
        lv_obj_set_style_text_font(meta_label, UiFont(UiFontRole::Caption), 0);
    }
}

static void ThreadRebuild() {
    std::string key;
    SmsMessageList messages = SmsStoreOpenMessages(&key);
    if (key != s_thread_ui.key) {
        return;  // 后台还没切到本会话
    }
    s_messages = messages;
    const int32_t scroll_y = lv_obj_get_scroll_y(s_thread_ui.list);
    lv_obj_clean(s_thread_ui.list);
    if (!s_messages) {
        PhoneCreateEmptyHint(s_thread_ui.list, LangString_SMS_LOADING);
        return;
    }
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    bool unread = false;
    for (const auto& message : *s_messages) {
        CreateBubble(message, now);
        unread = unread || (!message.outgoing && !message.read);
    }
    lv_obj_update_layout(s_thread_ui.list);
    if (s_messages->size() != s_thread_shown) {
        // 新消息：停在最底部
        s_thread_shown = s_messages->size();
        lv_obj_scroll_to_y(s_thread_ui.list, std::max<int32_t>(0, lv_obj_get_scroll_bottom(s_thread_ui.list)), LV_ANIM_OFF);
    } else {
        PhoneRestoreListScroll(s_thread_ui.list, scroll_y);
    }
    if (unread) {
        SmsRequestOpenThread(s_thread_ui.key);  // 会话打开期间新到的短信直接标为已读
    }
}

static void OnReplyClicked(lv_event_t*) {
    PhoneShellShowSmsCompose(s_thread_ui.address);
}

static void OnDeleteClicked(lv_event_t*) {
    if (s_thread_ui.list == nullptr) {
        return;
    }
    const std::string key = s_thread_ui.key;
    ScreenConfirmDelete(lv_obj_get_screen(s_thread_ui.list), [key]() {
        SmsRequestDeleteThread(key);
        PhoneShellShowSmsList();
    });
}

void SmsThreadViewCreate(const PhoneViewArea& area, lv_coord_t footer_height, const std::string& key,
                         const std::string& address) try {
    s_thread_ui = {};
    s_thread_ui.key = key;
    s_thread_ui.address = address;
    s_thread_ui.width = area.width;
    s_thread_shown = SIZE_MAX;
    SmsRequestOpenThread(key);

    const lv_coord_t footer_top = area.height - footer_height;
    s_thread_ui.list = lv_obj_create(area.root);
    lv_obj_remove_style_all(s_thread_ui.list);
    lv_obj_set_size(s_thread_ui.list, area.width, footer_top);
    lv_obj_set_pos(s_thread_ui.list, 0, 0);
    lv_obj_set_flex_flow(s_thread_ui.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(s_thread_ui.list, kPad, 0);
    lv_obj_set_style_pad_ver(s_thread_ui.list, UiSy(10), 0);
    lv_obj_set_style_pad_row(s_thread_ui.list, UiSy(14), 0);
    ScreenConfigurePagedViewport(s_thread_ui.list, false, PhoneListGesture);

    PhoneCreateFooterRule(area.root, area.width, footer_top);
    const lv_coord_t gap = UiSx(12);
    const lv_coord_t delete_w = UiSx(120);
    lv_obj_t* remove = PhoneCreateOutlinedButton(area.root, delete_w, kSendH, kRadius * 2);
    lv_obj_set_pos(remove, kPad, footer_top + (footer_height - kSendH) / 2);
    lv_obj_add_event_cb(remove, OnDeleteClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* remove_label = lv_label_create(remove);
    lv_label_set_text(remove_label, LangString_SMS_DELETE_THREAD);
    lv_obj_set_style_text_font(remove_label, UiFont(UiFontRole::Emphasis), 0);
    lv_obj_center(remove_label);
    lv_obj_clear_flag(remove_label, LV_OBJ_FLAG_CLICKABLE);

    // 字母数字发件方（如运营商通知）无法回复
    const bool can_reply = std::none_of(address.begin(), address.end(),
                                        [](char c) { return std::isalpha(static_cast<unsigned char>(c)); }) &&
                           !address.empty();
    if (can_reply) {
        lv_obj_t* reply = PhoneCreateFilledButton(area.root, area.width - 2 * kPad - delete_w - gap, kSendH, kRadius * 2);
        lv_obj_set_pos(reply, kPad + delete_w + gap, footer_top + (footer_height - kSendH) / 2);
        lv_obj_add_event_cb(reply, OnReplyClicked, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* reply_label = lv_label_create(reply);
        lv_label_set_text(reply_label, LangString_SMS_REPLY);
        lv_obj_set_style_text_font(reply_label, UiFont(UiFontRole::LargeEmphasis), 0);
        lv_obj_set_style_text_color(reply_label, UiColorBackground(), 0);
        lv_obj_center(reply_label);
        lv_obj_clear_flag(reply_label, LV_OBJ_FLAG_CLICKABLE);
    }

    s_thread_seen_version = SmsStoreVersion();
    PhoneCreateEmptyHint(s_thread_ui.list, LangString_SMS_LOADING);
    ThreadRebuild();
} catch (const std::bad_alloc&) {
    ESP_LOGE(kLogTag, "operation=thread result=no_memory");
    ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
}

void SmsThreadViewPoll() try {
    if (s_thread_ui.list == nullptr) {
        return;
    }
    const uint32_t version = SmsStoreVersion();
    if (version != s_thread_seen_version) {
        s_thread_seen_version = version;
        ThreadRebuild();
    }
} catch (const std::bad_alloc&) {
    ESP_LOGE(kLogTag, "operation=thread result=no_memory");
}

bool SmsThreadViewPage(int delta) {
    return PhoneListPage(s_thread_ui.list, delta);
}

void SmsThreadViewDestroy() {
    if (!s_thread_ui.key.empty()) {
        SmsRequestCloseThread();
    }
    s_thread_ui = {};
    s_messages.reset();
}

// ======================= 写短信 =======================

namespace {
struct SmsComposeUi {
    lv_obj_t* to_box = nullptr;
    lv_obj_t* to_input = nullptr;
    lv_obj_t* body_box = nullptr;
    lv_obj_t* body_input = nullptr;
    lv_obj_t* counter = nullptr;
    lv_obj_t* keyboard_panel = nullptr;  // 挂在屏幕上，切页由 SmsComposeViewCloseOverlay 关闭
    lv_obj_t* active_input = nullptr;
    lv_obj_t* confirm_mask = nullptr;    // 发送确认浮层
};
}  // namespace

static SmsComposeUi s_compose;
static std::string s_pending_number;
static std::string s_pending_text;

static void SetFieldActive(lv_obj_t* input, bool active) {
    lv_obj_set_style_border_width(lv_obj_get_parent(input), active ? kActiveBorder : kBorder, 0);
    lv_obj_set_style_opa(input, active ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_CURSOR);
    if (active) {
        lv_obj_add_state(input, LV_STATE_FOCUSED);
    } else {
        lv_obj_remove_state(input, LV_STATE_FOCUSED);
    }
}

static void CloseKeyboard() {
    if (s_compose.keyboard_panel == nullptr) {
        return;
    }
    if (s_compose.active_input != nullptr) {
        SetFieldActive(s_compose.active_input, false);
    }
    lv_obj_delete(s_compose.keyboard_panel);
    s_compose.keyboard_panel = nullptr;
    s_compose.active_input = nullptr;
}

static void OpenKeyboard(lv_obj_t* input, lv_obj_t* box) {
    if (s_compose.keyboard_panel != nullptr) {
        if (s_compose.active_input == input) {
            return;
        }
        CloseKeyboard();
    }
    s_compose.keyboard_panel = PhoneCreateKeyboardOverlay(input, box, [](lv_event_t*) { CloseKeyboard(); }, CloseKeyboard);
    if (s_compose.keyboard_panel == nullptr) {
        return;
    }
    s_compose.active_input = input;
    SetFieldActive(input, true);
}

static void UpdateCounter() {
    if (s_compose.counter == nullptr) {
        return;
    }
    const sms::TextPlan plan = sms::PlanText(lv_textarea_get_text(s_compose.body_input));
    char text[64];
    std::snprintf(text, sizeof(text), LangString_SMS_COUNTER_FMT, unsigned(plan.chars), unsigned(plan.parts));
    lv_label_set_text(s_compose.counter, text);
}

static void OnSendConfirmed() try {
    const SmsSendRequest request = SmsSend(s_pending_number, s_pending_text);
    switch (request) {
        case SmsSendRequest::Queued: {
            ScreenShowToast(LangString_SMS_SENDING);
            std::string normalized;
            sms::NormalizeNumber(s_pending_number, normalized);
            PhoneShellShowSmsThread(SmsThreadKey(normalized), normalized);
            break;
        }
        case SmsSendRequest::Busy:
            ScreenShowToast(LangString_SMS_PREVIOUS_SENDING);
            break;
        case SmsSendRequest::InvalidNumber:
            ScreenShowToast(LangString_PHONE_NUMBER_INVALID);
            break;
        case SmsSendRequest::Empty:
            ScreenShowToast(LangString_SMS_TEXT_EMPTY);
            break;
        case SmsSendRequest::TooLong:
            ScreenShowToast(LangString_SMS_TOO_LONG);
            break;
        case SmsSendRequest::Unavailable:
            ScreenShowToast(LangString_SMS_SEND_NOT_READY);
            break;
    }
} catch (const std::bad_alloc&) {
    ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
}

static void OnSendClicked(lv_event_t*) try {
    if (s_compose.confirm_mask != nullptr) {
        return;
    }
    CloseKeyboard();
    std::string normalized;
    const std::string number = lv_textarea_get_text(s_compose.to_input);
    const std::string text = lv_textarea_get_text(s_compose.body_input);
    if (!sms::NormalizeNumber(number, normalized)) {
        ScreenShowToast(LangString_PHONE_NUMBER_INVALID);
        return;
    }
    const sms::TextPlan plan = sms::PlanText(text);
    if (plan.parts == 0) {
        ScreenShowToast(LangString_SMS_TEXT_EMPTY);
        return;
    }
    if (plan.parts > sms::kMaxSubmitParts) {
        ScreenShowToast(LangString_SMS_TOO_LONG);
        return;
    }
    s_pending_number = normalized;
    s_pending_text = text;
    // 发送前必须确认：条数与漫游费用提示
    char title[256];
    std::snprintf(title, sizeof(title), LangString_SMS_CONFIRM_FMT, unsigned(plan.parts));
    ScreenDialogAction actions[] = {
        {LangString_SMS_SEND, []() { OnSendConfirmed(); }},
        {LangString_COMMON_CANCEL, {}},
    };
    s_compose.confirm_mask = ScreenShowChoiceDialog(lv_obj_get_screen(s_compose.body_box), title, actions, 2);
    if (s_compose.confirm_mask != nullptr) {
        lv_obj_add_event_cb(s_compose.confirm_mask, [](lv_event_t*) { s_compose.confirm_mask = nullptr; },
                            LV_EVENT_DELETE, nullptr);
    }
} catch (const std::bad_alloc&) {
    ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
}

static lv_obj_t* CreateBox(lv_obj_t* root, lv_coord_t y, lv_coord_t width, lv_coord_t height) {
    lv_obj_t* box = lv_obj_create(root);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, width - 2 * kPad, height);
    lv_obj_set_pos(box, kPad, y);
    lv_obj_set_style_border_color(box, UiColorForeground(), 0);
    lv_obj_set_style_border_width(box, kBorder, 0);
    lv_obj_set_style_radius(box, kRadius, 0);
    lv_obj_set_style_pad_hor(box, UiSx(10), 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(box);
    return box;
}

static void OnFieldClicked(lv_event_t* e) {
    lv_obj_t* box = static_cast<lv_obj_t*>(lv_event_get_user_data(e));
    OpenKeyboard(box == s_compose.to_box ? s_compose.to_input : s_compose.body_input, box);
}

static lv_coord_t CreateCaption(lv_obj_t* root, const char* text, lv_coord_t y) {
    lv_obj_t* label = lv_label_create(root);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, UiFont(UiFontRole::Emphasis), 0);
    lv_obj_set_pos(label, kPad, y);
    return y + UiFont(UiFontRole::Emphasis)->line_height + UiSy(8);
}

void SmsComposeViewCreate(const PhoneViewArea& area, lv_coord_t footer_height, const std::string& address) try {
    s_compose = {};
    lv_coord_t y = CreateCaption(area.root, LangString_SMS_TO, UiSy(14));
    s_compose.to_box = CreateBox(area.root, y, area.width, kFieldH);
    lv_obj_add_event_cb(s_compose.to_box, OnFieldClicked, LV_EVENT_CLICKED, s_compose.to_box);
    s_compose.to_input = PhoneCreateSingleLineInput(s_compose.to_box, LangString_SMS_TO_HINT, lv_pct(100), kFieldH - UiSy(8), 3);
    lv_obj_align(s_compose.to_input, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_add_event_cb(s_compose.to_input, OnFieldClicked, LV_EVENT_CLICKED, s_compose.to_box);
    lv_textarea_set_text(s_compose.to_input, address.c_str());
    lv_textarea_set_max_length(s_compose.to_input, 24);
    y += kFieldH + UiSy(18);

    y = CreateCaption(area.root, LangString_SMS_BODY, y);
    // 正文框高度：留出拼音键盘的空间，键盘弹出时正文仍可见
    const lv_coord_t keyboard_h = ScreenPinyinInputPreferredHeight();
    const lv_coord_t screen_h = lv_obj_get_height(lv_obj_get_screen(area.root));
    lv_area_t root_area{};
    lv_obj_update_layout(area.root);
    lv_obj_get_coords(area.root, &root_area);
    const lv_coord_t room = screen_h - keyboard_h - root_area.y1 - y - UiSy(12);
    const lv_coord_t body_h = std::max<lv_coord_t>(UiSy(96), std::min<lv_coord_t>(room, UiSy(260)));
    s_compose.body_box = CreateBox(area.root, y, area.width, body_h);
    lv_obj_set_style_pad_ver(s_compose.body_box, UiSy(6), 0);
    lv_obj_add_event_cb(s_compose.body_box, OnFieldClicked, LV_EVENT_CLICKED, s_compose.body_box);
    s_compose.body_input = lv_textarea_create(s_compose.body_box);
    lv_obj_remove_style_all(s_compose.body_input);
    lv_obj_set_size(s_compose.body_input, lv_pct(100), lv_pct(100));
    lv_obj_set_style_text_font(s_compose.body_input, UiFont(), LV_PART_MAIN);
    lv_textarea_set_placeholder_text(s_compose.body_input, LangString_SMS_BODY_HINT);
    lv_obj_set_style_border_color(s_compose.body_input, UiColorForeground(), LV_PART_CURSOR);
    lv_obj_set_style_border_width(s_compose.body_input, 3, LV_PART_CURSOR);
    lv_obj_set_style_border_side(s_compose.body_input, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
    lv_obj_set_style_anim_duration(s_compose.body_input, 0, LV_PART_CURSOR);
    lv_obj_set_style_opa(s_compose.body_input, LV_OPA_TRANSP, LV_PART_CURSOR);
    lv_textarea_set_max_length(s_compose.body_input, 700);
    lv_obj_add_event_cb(s_compose.body_input, OnFieldClicked, LV_EVENT_CLICKED, s_compose.body_box);
    lv_obj_add_event_cb(s_compose.body_input, [](lv_event_t*) { UpdateCounter(); }, LV_EVENT_VALUE_CHANGED, nullptr);
    y += body_h + UiSy(8);

    s_compose.counter = lv_label_create(area.root);
    lv_obj_set_style_text_font(s_compose.counter, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_pos(s_compose.counter, kPad, y);
    UpdateCounter();

    const lv_coord_t footer_top = area.height - footer_height;
    PhoneCreateFooterRule(area.root, area.width, footer_top);
    lv_obj_t* send = PhoneCreateFilledButton(area.root, area.width - 2 * kPad, kSendH, kRadius * 2);
    lv_obj_set_pos(send, kPad, footer_top + (footer_height - kSendH) / 2);
    lv_obj_add_event_cb(send, OnSendClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* text = lv_label_create(send);
    lv_label_set_text(text, LangString_SMS_SEND);
    lv_obj_set_style_text_font(text, UiFont(UiFontRole::LargeEmphasis), 0);
    lv_obj_set_style_text_color(text, UiColorBackground(), 0);
    lv_obj_center(text);
    lv_obj_clear_flag(text, LV_OBJ_FLAG_CLICKABLE);
} catch (const std::bad_alloc&) {
    ESP_LOGE(kLogTag, "operation=compose result=no_memory");
    ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
}

void SmsComposeViewCloseOverlay() {
    CloseKeyboard();
    if (s_compose.confirm_mask != nullptr) {
        lv_obj_delete(s_compose.confirm_mask);
    }
}

void SmsComposeViewDestroy() {
    s_compose = {};
}
