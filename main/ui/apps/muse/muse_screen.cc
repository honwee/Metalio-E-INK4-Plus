// Muse 页面：收件箱阅读、历史列表、蓝牙配对、设置四个视图共用一个屏幕（页面名 muse）。
// 全部在 UI 任务里运行；业务数据只读内存快照，NVS、SD、蓝牙都在业务层的后台任务里。
#include "ui/apps/muse/muse_screen.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <optional>
#include <string>
#include <esp_app_desc.h>
#include <esp_log.h>
#include "assets/lang_config.h"
#include "assets/lang_muse.h"
#include "assets/lang_screen.h"
#include "business/muse/muse_inbox.h"
#include "business/muse/muse_pairing.h"
#include "business/muse/muse_service.h"
#include "business/muse/muse_store.h"
#include "infra/storage/sd_paths.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_text.h"

static constexpr const char* kTag = "MuseUi";
static constexpr const char* kScreenId = "muse";
static constexpr lv_coord_t kPad = UiSx(18);
static constexpr lv_coord_t kTitleH = UiSy(52);
static constexpr lv_coord_t kFooterH = UiSy(60);
static constexpr lv_coord_t kButtonH = UiSy(52);
static constexpr lv_coord_t kConfirmH = UiSy(84);
static constexpr lv_coord_t kRadius = UiSx(10);
static constexpr uint32_t kPollMs = 500;

enum class MuseView : uint8_t {
    Reader,   // 最新（或选中）一条推送的全文；未配对时为配对引导
    History,  // 最近的推送列表
    Pairing,  // 蓝牙配对
    About,    // 设备信息与解除配对
};

// 阅读视图当前显示的内容种类，用来判断是否需要重建
enum class ReaderKind : uint8_t {
    None,
    Guide,    // 未配对引导
    Empty,    // 已配对但还没有推送
    Message,
};

struct MuseUi {
    lv_obj_t* screen = nullptr;        // 页面根控件
    lv_obj_t* title = nullptr;         // 标题
    lv_obj_t* status = nullptr;        // 右上角的连接状态
    lv_obj_t* content = nullptr;       // 当前视图的容器
    lv_obj_t* footer = nullptr;        // 阅读视图的底栏（历史、设置）
    lv_obj_t* scroll = nullptr;        // 当前视图里可分页滚动的视口，没有则为空
    lv_obj_t* pair_dynamic = nullptr;  // 配对视图里随状态重建的部分
    lv_obj_t* empty_status = nullptr;  // 空收件箱视图里的连接状态，随状态只改这一个标签
    lv_obj_t* about_state = nullptr;   // 设置视图「连接状态」行右侧的标签
    lv_obj_t* about_vm = nullptr;      // 设置视图「当前 Muse」行右侧的标签
    lv_obj_t* keep_online = nullptr;   // 设置视图「保持在线」开关
    lv_coord_t content_top = 0;
    lv_coord_t content_h = 0;          // 不含底栏时的内容高度
    lv_coord_t view_h = 0;             // 当前视图实际可用的高度
};

static MuseUi s_ui;
static UiPageLifecycle s_page;
static MuseView s_view = MuseView::Reader;
static MuseView s_pending_view = MuseView::Reader;
static uint32_t s_current_id = 0;       // 阅读视图选中的消息；0 = 最新一条
static ReaderKind s_shown_kind = ReaderKind::None;
static uint32_t s_shown_id = 0;
static MuseLinkState s_shown_guide_state = MuseLinkState::NotStarted;
static uint32_t s_seen_version = 0;
static uint32_t s_seen_arrival = 0;
static uint32_t s_pair_sequence = UINT32_MAX;
static bool s_pair_wanted = false;      // 配对视图在前台，需要配对任务在跑
static MuseLinkState s_about_state = MuseLinkState::NotStarted;
static bool s_about_paired = false;
static std::string s_about_vm;
static std::string s_status_text;
static const char* s_empty_text = nullptr;  // 空收件箱视图当前显示的状态文案
// 页面在前台时向电源策略声明的需求，只在 UI 任务里增减：
// 联网需求使空闲时不停网（Wi-Fi 与蜂窝都一样）；「保持在线」打开时再加一条禁止无操作自动待机。
static std::optional<PowerNeedHold> s_network_hold;
static std::optional<PowerNeedHold> s_awake_hold;
static bool s_power_paused = false;         // 系统正在待机（PauseApplications 到 ResumeApplications 之间）

static void ShowView(MuseView view);

// 推迟到下一轮 UI 再切视图，避免在按钮自己的事件里删除它
static void RequestView(MuseView view) {
    s_pending_view = view;
    if (!ScreenLvAsync([](void*) {
            if (s_ui.screen != nullptr) {
                ShowView(s_pending_view);
            }
        })) {
        ESP_LOGW(kTag, "operation=switch_view stage=schedule result=unavailable");
    }
}

// 按「页面是否在前台、是否待机、开关」对齐两条电源需求；重复调用无副作用。
// 待机前必须全部归还：还持有联网需求时，待机任务会一直等它（最后放弃入睡）。
// 顺序有讲究：禁待机需求的增减会在当前任务里同步执行待处理的网络动作，联网需求的增减则交给网络任务。
// 所以申请时先禁待机、后联网，归还时也先禁待机、后联网，让恢复或暂停网络的动作不落在 UI 任务上。
static void SyncPowerHolds() {
    const bool foreground = s_ui.screen != nullptr && !s_power_paused;
    const bool awake = foreground && MuseKeepOnlineEnabled();
    if (awake && !s_awake_hold) {
        s_awake_hold.emplace(PowerNeed::StandbyInhibit);
    } else if (!awake) {
        s_awake_hold.reset();
    }
    if (foreground && !s_network_hold) {
        s_network_hold.emplace(PowerNeed::ForegroundNetwork);
    } else if (!foreground) {
        s_network_hold.reset();
    }
}

// ---- 小工具 -----------------------------------------------------------------------

static const char* StateText(MuseLinkState state) {
    switch (state) {
        case MuseLinkState::Unpaired:
            return LangString_MUSE_STATE_UNPAIRED;
        case MuseLinkState::Connecting:
        case MuseLinkState::Waiting:
            return LangString_MUSE_STATE_CONNECTING;
        case MuseLinkState::Connected:
            return LangString_MUSE_STATE_CONNECTED;
        case MuseLinkState::AuthFailed:
            return LangString_MUSE_STATE_AUTH_FAILED;
        case MuseLinkState::Removed:
            return LangString_MUSE_STATE_REMOVED;
        case MuseLinkState::ConfigError:
            return LangString_MUSE_STATE_CONFIG_ERROR;
        case MuseLinkState::NotStarted:
        default:
            return LangString_MUSE_STATE_NOT_STARTED;
    }
}

static std::string StatusText(const MuseServiceStatus& status) {
    std::string text = StateText(status.state);
    if (status.state == MuseLinkState::Connected && status.vm_name[0] != '\0') {
        text.append(" · ").append(status.vm_name);
    }
    return text;
}

static void FormatTime(int64_t epoch, char* out, size_t size) {
    out[0] = '\0';
    if (epoch < kMuseMinValidEpoch) {
        return;
    }
    const std::time_t when = static_cast<std::time_t>(epoch);
    std::tm date{};
    localtime_r(&when, &date);
    char day[24];
    std::snprintf(day, sizeof(day), LangString_HOME_DATE_FMT, date.tm_mon + 1, date.tm_mday);
    std::snprintf(out, size, "%s %02d:%02d", day, date.tm_hour, date.tm_min);
}

// 取正文第一行的前若干字节作为无标题消息的标题
static std::string Preview(const std::string& text, size_t max_bytes) {
    const size_t line = text.find('\n');
    std::string first = text.substr(0, line == std::string::npos ? text.size() : line);
    if (first.size() > max_bytes) {
        first.resize(SdUtf8PrefixLength(first.c_str(), max_bytes));
        first.append("…");
    }
    return first;
}

static lv_obj_t* CreateButton(lv_obj_t* parent, const char* text, bool filled, lv_event_cb_t callback,
                              lv_coord_t width, lv_coord_t height) {
    lv_obj_t* button = lv_obj_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_size(button, width, height);
    lv_obj_set_style_radius(button, kRadius, 0);
    lv_obj_set_style_bg_color(button, filled ? UiColorForeground() : UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(button, 2, 0);
    lv_obj_set_style_border_color(button, UiColorForeground(), 0);
    lv_obj_clear_flag(button, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(button);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, UiFont(filled ? UiFontRole::Emphasis : UiFontRole::Body), 0);
    lv_obj_set_style_text_color(label, filled ? UiColorBackground() : UiColorForeground(), 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(label);
    return button;
}

static lv_obj_t* CreateText(lv_obj_t* parent, const char* text, UiFontRole role, lv_text_align_t align) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(label, lv_pct(100));
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, UiFont(role), 0);
    lv_obj_set_style_text_align(label, align, 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}

static void CreateRule(lv_obj_t* parent) {
    lv_obj_t* rule = lv_obj_create(parent);
    lv_obj_remove_style_all(rule);
    lv_obj_set_size(rule, lv_pct(100), 1);
    lv_obj_set_style_bg_color(rule, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
    lv_obj_clear_flag(rule, LV_OBJ_FLAG_CLICKABLE);
}

// 占满内容区、纵向排列的容器；paged 为 true 时可按页滚动（翻页键、上下滑）
static lv_obj_t* CreateColumn(bool paged) {
    lv_obj_t* column = lv_obj_create(s_ui.content);
    lv_obj_remove_style_all(column);
    lv_obj_set_size(column, lv_pct(100), s_ui.view_h);
    lv_obj_set_style_pad_hor(column, kPad, 0);
    lv_obj_set_style_pad_ver(column, UiSy(12), 0);
    lv_obj_set_flex_flow(column, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(column, UiSy(10), 0);
    if (paged) {
        SettingsAttachPagedScroll(column);
        s_ui.scroll = column;
    } else {
        lv_obj_clear_flag(column, LV_OBJ_FLAG_SCROLLABLE);
    }
    return column;
}

// ---- 阅读视图 ---------------------------------------------------------------------

struct ReaderTarget {
    ReaderKind kind = ReaderKind::Empty;
    MuseLinkState state = MuseLinkState::NotStarted;
    MuseMessagePtr message;
};

static ReaderTarget ResolveReader() {
    ReaderTarget target;
    const MuseStoreInfo info = MuseStoreGetInfo();
    target.state = MuseServiceGetStatus().state;
    if (info.loaded && !info.paired && !info.read_failed) {
        target.kind = ReaderKind::Guide;
        return target;
    }
    const MuseInboxList list = MuseInboxGet();
    if (list->empty()) {
        target.kind = ReaderKind::Empty;
        return target;
    }
    target.kind = ReaderKind::Message;
    target.message = list->front();
    if (s_current_id != 0) {
        for (const auto& message : *list) {
            if (message->id == s_current_id) {
                target.message = message;
                break;
            }
        }
    }
    return target;
}

static void BuildGuide(MuseLinkState state) {
    lv_obj_t* column = CreateColumn(false);
    lv_obj_set_flex_align(column, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(column, UiSy(28), 0);
    const char* guide = state == MuseLinkState::AuthFailed ? LangString_MUSE_AUTH_FAILED_GUIDE
                        : state == MuseLinkState::Removed ? LangString_MUSE_REMOVED_GUIDE
                                                          : LangString_MUSE_UNPAIRED_GUIDE;
    CreateText(column, guide, UiFontRole::Body, LV_TEXT_ALIGN_CENTER);
    CreateButton(column, LangString_MUSE_PAIR_START, true, [](lv_event_t*) { RequestView(MuseView::Pairing); },
                 UiSx(240), kButtonH);
}

// 已配对但收件箱为空时的一句连接状态
static const char* EmptyStatusText(MuseLinkState state) {
    switch (state) {
        case MuseLinkState::Connected:
            return LangString_MUSE_EMPTY_CONNECTED;
        case MuseLinkState::Connecting:
            return LangString_MUSE_EMPTY_CONNECTING;
        case MuseLinkState::Waiting:
            return LangString_MUSE_EMPTY_WAITING;
        default:
            return StateText(state);
    }
}

static void BuildEmpty(MuseLinkState state) {
    lv_obj_t* column = CreateColumn(false);
    lv_obj_set_flex_align(column, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(column, UiSy(20), 0);
    s_empty_text = EmptyStatusText(state);
    s_ui.empty_status = CreateText(column, s_empty_text, UiFontRole::Emphasis, LV_TEXT_ALIGN_CENTER);
    CreateText(column, LangString_MUSE_EMPTY, UiFontRole::Caption, LV_TEXT_ALIGN_CENTER);
}

static void BuildMessage(const MuseMessage& message) {
    lv_obj_t* column = CreateColumn(true);
    if (!message.title.empty()) {
        CreateText(column, message.title.c_str(), UiFontRole::LargeEmphasis, LV_TEXT_ALIGN_LEFT);
    }
    char when[48];
    FormatTime(message.received_at, when, sizeof(when));
    std::string meta = message.source;
    if (when[0] != '\0') {
        if (!meta.empty()) {
            meta.append(" · ");
        }
        meta.append(when);
    }
    if (!meta.empty()) {
        CreateText(column, meta.c_str(), UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    }
    CreateRule(column);
    lv_obj_t* body = CreateText(column, message.text.c_str(), UiFontRole::Body, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_text_line_space(body, UiSy(6), 0);
}

static void BuildReader() {
    const ReaderTarget target = ResolveReader();
    s_shown_kind = target.kind;
    s_shown_id = target.message ? target.message->id : 0;
    s_shown_guide_state = target.state;
    switch (target.kind) {
        case ReaderKind::Guide:
            BuildGuide(target.state);
            break;
        case ReaderKind::Message:
            BuildMessage(*target.message);
            if (!target.message->read) {
                MuseInboxMarkRead(target.message->id);
            }
            break;
        case ReaderKind::Empty:
        default:
            BuildEmpty(target.state);
            break;
    }
}

// 阅读视图要显示的内容是否已经变了（配对状态变化、历史读入、消息被挤出收件箱）
static bool ReaderOutdated() {
    const ReaderTarget target = ResolveReader();
    if (target.kind != s_shown_kind) {
        return true;
    }
    if (target.kind == ReaderKind::Message) {
        return target.message->id != s_shown_id;
    }
    if (target.kind == ReaderKind::Guide) {
        // 引导文案只区分失效、被移除与其他
        const auto bucket = [](MuseLinkState state) {
            return state == MuseLinkState::AuthFailed ? 1 : state == MuseLinkState::Removed ? 2 : 0;
        };
        return bucket(target.state) != bucket(s_shown_guide_state);
    }
    return false;
}

// ---- 历史视图 ---------------------------------------------------------------------

static void OnHistoryRowClicked(lv_event_t* event) {
    s_current_id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    RequestView(MuseView::Reader);
}

static void BuildHistory() {
    const MuseInboxList list = MuseInboxGet();
    if (list->empty()) {
        lv_obj_t* column = CreateColumn(false);
        lv_obj_set_flex_align(column, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        CreateText(column, LangString_MUSE_HISTORY_EMPTY, UiFontRole::Body, LV_TEXT_ALIGN_CENTER);
        return;
    }
    lv_obj_t* column = CreateColumn(true);
    lv_obj_set_style_pad_row(column, 0, 0);
    const lv_coord_t dot = UiSx(8);
    for (const auto& message : *list) {
        lv_obj_t* row = lv_obj_create(column);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_pad_ver(row, UiSy(10), 0);
        lv_obj_set_style_pad_left(row, dot + UiSx(10), 0);
        lv_obj_set_style_pad_row(row, UiSy(2), 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, UiColorForeground(), 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        HapticAttachClick(row);
        lv_obj_add_event_cb(row, OnHistoryRowClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(message->id)));
        const std::string title = message->title.empty() ? Preview(message->text, 60) : message->title;
        lv_obj_t* title_label =
            CreateText(row, title.c_str(), message->read ? UiFontRole::Body : UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
        lv_label_set_long_mode(title_label, LV_LABEL_LONG_DOT);
        lv_obj_set_height(title_label, ScreenTextHeight(UiFont()));
        char when[48];
        FormatTime(message->received_at, when, sizeof(when));
        std::string meta = when;
        if (!message->source.empty()) {
            if (!meta.empty()) {
                meta.append(" · ");
            }
            meta.append(message->source);
        }
        if (!meta.empty()) {
            lv_obj_t* meta_label = CreateText(row, meta.c_str(), UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
            lv_label_set_long_mode(meta_label, LV_LABEL_LONG_DOT);
            lv_obj_set_height(meta_label, ScreenTextHeight(UiFont(UiFontRole::Caption)));
        }
        if (!message->read) {
            // 未读标记：行首的小实心点，不参与行内排版
            lv_obj_t* mark = lv_obj_create(row);
            lv_obj_remove_style_all(mark);
            lv_obj_add_flag(mark, LV_OBJ_FLAG_IGNORE_LAYOUT);
            lv_obj_set_size(mark, dot, dot);
            lv_obj_set_style_radius(mark, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(mark, UiColorForeground(), 0);
            lv_obj_set_style_bg_opa(mark, LV_OPA_COVER, 0);
            lv_obj_clear_flag(mark, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_pos(mark, -(dot + UiSx(6)), (ScreenTextHeight(UiFont()) - dot) / 2);
        }
    }
}

// ---- 配对视图 ---------------------------------------------------------------------

static const char* PairErrorText(MusePairError error) {
    switch (error) {
        case MusePairError::Dismissed:
            return LangString_MUSE_PAIR_ERR_DISMISSED;
        case MusePairError::Timeout:
            return LangString_MUSE_PAIR_ERR_TIMEOUT;
        case MusePairError::Storage:
            return LangString_MUSE_PAIR_ERR_STORAGE;
        case MusePairError::Offline:
            return LangString_MUSE_PAIR_ERR_OFFLINE;
        case MusePairError::Bluetooth:
            return LangString_MUSE_PAIR_ERR_BLUETOOTH;
        case MusePairError::SdCard:
            return LangString_MUSE_PAIR_ERR_SD;
        case MusePairError::NoMemory:
            return LangString_MUSE_PAIR_ERR_NO_MEMORY;
        case MusePairError::Standby:
            return LangString_MUSE_PAIR_ERR_STANDBY;
        case MusePairError::None:
        default:
            return "";
    }
}

static void StartPairing() {
    MusePairCancel();  // 收起上一次的终态；任务还在收尾时由轮询稍后重新发起
    s_pair_wanted = true;
    if (!MusePairIsActive()) {
        MusePairBegin();
    }
    s_pair_sequence = UINT32_MAX;
}

static void OnPairRetry(lv_event_t*) {
    StartPairing();
}

static void OnPairConfirm(lv_event_t*) {
    // 只有屏幕上的这个按钮会确认配对
    MusePairConfirm();
}

static void OnPairDismiss(lv_event_t*) {
    MusePairDismiss();
}

static void OnPairDone(lv_event_t*) {
    s_current_id = 0;
    RequestView(MuseView::Reader);
}

static void RebuildPairDynamic(const MusePairSnapshot& snapshot) {
    lv_obj_t* box = s_ui.pair_dynamic;
    if (box == nullptr) {
        return;
    }
    lv_obj_clean(box);
    const lv_coord_t width = LV_HOR_RES - 2 * kPad;
    if (snapshot.device_name[0] != '\0') {
        char line[96];
        std::snprintf(line, sizeof(line), "%s：%s", LangString_MUSE_PAIR_DEVICE, snapshot.device_name);
        CreateText(box, line, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    }
    switch (snapshot.phase) {
        case MusePairPhase::MissingSdkToken: {
            char text[400];
            std::snprintf(text, sizeof(text), LangString_MUSE_PAIR_MISSING_TOKEN_FMT,
                          SdUserPath(SD_PATH_MUSE_SDK_TOKEN));
            CreateText(box, text, UiFontRole::Body, LV_TEXT_ALIGN_LEFT);
            CreateButton(box, LangString_MUSE_RETRY, false, OnPairRetry, UiSx(200), kButtonH);
            break;
        }
        case MusePairPhase::AwaitConfirm:
            CreateText(box, LangString_MUSE_PAIR_AWAIT, UiFontRole::Body, LV_TEXT_ALIGN_LEFT);
            CreateButton(box, LangString_MUSE_PAIR_CONFIRM, true, OnPairConfirm, width, kConfirmH);
            CreateButton(box, LangString_COMMON_CANCEL, false, OnPairDismiss, width, kButtonH);
            break;
        case MusePairPhase::Succeeded:
            CreateText(box, LangString_MUSE_PAIR_SUCCEEDED, UiFontRole::LargeEmphasis, LV_TEXT_ALIGN_LEFT);
            CreateButton(box, LangString_MUSE_DONE, true, OnPairDone, UiSx(200), kButtonH);
            break;
        case MusePairPhase::Failed:
            CreateText(box, PairErrorText(snapshot.error), UiFontRole::Body, LV_TEXT_ALIGN_LEFT);
            CreateButton(box, LangString_MUSE_RETRY, false, OnPairRetry, UiSx(200), kButtonH);
            break;
        case MusePairPhase::Idle:
        case MusePairPhase::Preparing:
        case MusePairPhase::Advertising:
        case MusePairPhase::Connected:
        case MusePairPhase::Handshaking:
        case MusePairPhase::Confirmed:
        default: {
            const char* progress = snapshot.phase == MusePairPhase::Advertising ? LangString_MUSE_PAIR_ADVERTISING
                                   : snapshot.phase == MusePairPhase::Connected ? LangString_MUSE_PAIR_CONNECTED
                                   : snapshot.phase == MusePairPhase::Handshaking ? LangString_MUSE_PAIR_HANDSHAKING
                                   : snapshot.phase == MusePairPhase::Confirmed ? LangString_MUSE_PAIR_CONFIRMED
                                                                                 : LangString_MUSE_PAIR_PREPARING;
            CreateText(box, progress, UiFontRole::Body, LV_TEXT_ALIGN_LEFT);
            // 手机还可以重试：把上一次尝试的失败原因留在进度下面
            if (snapshot.error != MusePairError::None) {
                CreateText(box, PairErrorText(snapshot.error), UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
            }
            if (snapshot.no_sdk_token_seen) {
                CreateText(box, LangString_MUSE_PAIR_NO_TOKEN_NOTE, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
            }
            break;
        }
    }
}

static void BuildPairing() {
    lv_obj_t* column = CreateColumn(false);
    lv_obj_set_style_pad_row(column, UiSy(16), 0);
    lv_obj_t* steps = CreateText(column, LangString_MUSE_PAIR_STEPS, UiFontRole::Body, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_text_line_space(steps, UiSy(6), 0);
    CreateRule(column);
    lv_obj_t* box = lv_obj_create(column);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, lv_pct(100));
    lv_obj_set_flex_grow(box, 1);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, UiSy(16), 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    s_ui.pair_dynamic = box;
    StartPairing();
    const MusePairSnapshot snapshot = MusePairGetSnapshot();
    s_pair_sequence = snapshot.sequence;
    RebuildPairDynamic(snapshot);
}

static void PollPairing() {
    const MusePairSnapshot snapshot = MusePairGetSnapshot();
    if (s_pair_wanted && !snapshot.running && snapshot.phase == MusePairPhase::Idle) {
        // 上一个配对任务刚收尾（例如离开后马上又进来）：现在可以重新开始了
        MusePairBegin();
        return;
    }
    if (snapshot.sequence != s_pair_sequence) {
        s_pair_sequence = snapshot.sequence;
        RebuildPairDynamic(snapshot);
    }
}

// ---- 设置视图 ---------------------------------------------------------------------

static void OnUnpairClicked(lv_event_t*) try {
    ScreenDialogAction actions[] = {
        {LangString_MUSE_ABOUT_UNPAIR,
         [] {
             if (MuseUnpair()) {
                 ScreenShowToast(LangString_MUSE_UNPAIR_DONE);
                 s_current_id = 0;
                 RequestView(MuseView::Reader);
             } else {
                 ScreenShowToast(LangString_MUSE_BUSY);
             }
         }},
        {LangString_COMMON_CANCEL, {}},
    };
    ScreenShowChoiceDialog(s_ui.screen, LangString_MUSE_UNPAIR_CONFIRM, actions, 2);
} catch (const std::bad_alloc&) {
    ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
}

static void OnKeepOnlineChanged(lv_event_t* event) {
    const bool enabled = lv_obj_has_state(lv_event_get_current_target_obj(event), LV_STATE_CHECKED);
    if (MuseKeepOnlineEnabled() == enabled) {
        return;
    }
    MuseSetKeepOnline(enabled);
    SyncPowerHolds();
}

static void BuildAbout() {
    const MuseServiceStatus status = MuseServiceGetStatus();
    const MuseStoreInfo info = MuseStoreGetInfo();
    s_about_state = status.state;
    s_about_paired = info.paired;
    s_about_vm = status.vm_name[0] != '\0' ? status.vm_name : "-";
    lv_obj_t* column = CreateColumn(true);
    lv_obj_set_style_pad_row(column, UiSy(18), 0);
    lv_obj_t* group = SettingsCreateListGroup(column);
    // 不带箭头的行：第二个子控件是右侧的值标签，连接状态变化时只改它
    lv_obj_t* state_row = SettingsCreateListRow(group, LangString_MUSE_ABOUT_STATE, StateText(status.state), nullptr, 0, false);
    s_ui.about_state = lv_obj_get_child(state_row, 1);
    lv_obj_t* vm_row = SettingsCreateListRow(group, LangString_MUSE_ABOUT_VM, s_about_vm.c_str(), nullptr, 0, false);
    s_ui.about_vm = lv_obj_get_child(vm_row, 1);
    const std::string node_id = info.paired ? std::string(info.node_id) : MuseStoreDefaultNodeId();
    SettingsCreateListRow(group, LangString_MUSE_ABOUT_NODE, node_id.c_str(), nullptr, 0, false);
    SettingsCreateListRow(group, LangString_MUSE_ABOUT_FIRMWARE, esp_app_get_description()->version, nullptr, 0, false);

    lv_obj_t* actions = SettingsCreateListGroup(column);
    SettingsCreateListRow(actions, info.paired ? LangString_MUSE_PAIR_AGAIN : LangString_MUSE_PAIR_START, "",
                          [](lv_event_t*) { RequestView(MuseView::Pairing); });
    if (info.paired) {
        SettingsCreateListRow(actions, LangString_MUSE_ABOUT_UNPAIR, "", OnUnpairClicked);
    }

    lv_obj_t* power = SettingsCreateSection(column);
    s_ui.keep_online = SettingsCreateToggle(SettingsCreateListGroup(power), LangString_MUSE_KEEP_ONLINE, OnKeepOnlineChanged);
    lv_obj_set_state(s_ui.keep_online, LV_STATE_CHECKED, MuseKeepOnlineEnabled());
    SettingsCreateSectionHint(power, LangString_MUSE_KEEP_ONLINE_HINT);
}

// ---- 视图切换与页面外壳 -----------------------------------------------------------

static const char* ViewTitle(MuseView view) {
    switch (view) {
        case MuseView::History:
            return LangString_MUSE_HISTORY;
        case MuseView::Pairing:
            return LangString_MUSE_PAIR_TITLE;
        case MuseView::About:
            return LangString_MUSE_SETTINGS;
        case MuseView::Reader:
        default:
            return LangString_HOME_APP_MUSE;
    }
}

static void ShowView(MuseView view) try {
    if (s_ui.screen == nullptr) {
        return;
    }
    if (s_view == MuseView::Pairing && view != MuseView::Pairing) {
        // 离开配对视图即取消配对并释放蓝牙
        s_pair_wanted = false;
        MusePairCancel();
    }
    lv_obj_clean(s_ui.content);
    s_ui.scroll = nullptr;
    s_ui.pair_dynamic = nullptr;
    s_ui.empty_status = nullptr;
    s_ui.about_state = nullptr;
    s_ui.about_vm = nullptr;
    s_ui.keep_online = nullptr;
    s_view = view;
    lv_label_set_text(s_ui.title, ViewTitle(view));
    const bool footer = view == MuseView::Reader;
    lv_obj_set_flag(s_ui.footer, LV_OBJ_FLAG_HIDDEN, !footer);
    s_ui.view_h = s_ui.content_h - (footer ? kFooterH : 0);
    lv_obj_set_height(s_ui.content, s_ui.view_h);
    switch (view) {
        case MuseView::History:
            BuildHistory();
            break;
        case MuseView::Pairing:
            BuildPairing();
            break;
        case MuseView::About:
            BuildAbout();
            break;
        case MuseView::Reader:
        default:
            BuildReader();
            break;
    }
    s_seen_version = MuseInboxVersion();
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=update_ui result=no_memory");
    ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
}

static void OnBackClicked(lv_event_t*) {
    if (s_view != MuseView::Reader) {
        RequestView(MuseView::Reader);
    } else {
        ScreenNavigateBack();
    }
}

static void Poll() try {
    if (s_ui.screen == nullptr) {
        return;
    }
    SyncPowerHolds();  // 开关的开机读盘晚于进页面时，在这里补齐
    const MuseServiceStatus status = MuseServiceGetStatus();
    // 连接状态只改对应的那个标签（文案真的变了才改），不重建视图：墨水屏上重建就是一次大面积刷新
    std::string text = StatusText(status);
    if (text != s_status_text) {
        s_status_text = std::move(text);
        lv_label_set_text(s_ui.status, s_status_text.c_str());
    }
    // 页面在前台时，新推送到达就自动显示（配对与设置视图不打断）
    const uint32_t arrival = MuseInboxLatestArrivalId();
    if (arrival != s_seen_arrival) {
        s_seen_arrival = arrival;
        if (s_view == MuseView::Reader || s_view == MuseView::History) {
            s_current_id = 0;
            ShowView(MuseView::Reader);
            return;
        }
    }
    switch (s_view) {
        case MuseView::Reader:
            if (ReaderOutdated()) {
                ShowView(MuseView::Reader);
            } else if (s_ui.empty_status != nullptr && EmptyStatusText(status.state) != s_empty_text) {
                s_empty_text = EmptyStatusText(status.state);
                lv_label_set_text(s_ui.empty_status, s_empty_text);
            }
            break;
        case MuseView::History: {
            const uint32_t version = MuseInboxVersion();
            if (version != s_seen_version) {
                ShowView(MuseView::History);
            }
            break;
        }
        case MuseView::Pairing:
            PollPairing();
            break;
        case MuseView::About: {
            if (MuseStoreGetInfo().paired != s_about_paired) {
                ShowView(MuseView::About);  // 可用的操作变了（多出或少了「解除配对」），需要重建
                break;
            }
            if (status.state != s_about_state && s_ui.about_state != nullptr) {
                s_about_state = status.state;
                lv_label_set_text(s_ui.about_state, StateText(status.state));
            }
            const char* vm = status.vm_name[0] != '\0' ? status.vm_name : "-";
            if (s_ui.about_vm != nullptr && s_about_vm != vm) {
                s_about_vm = vm;
                lv_label_set_text(s_ui.about_vm, vm);
            }
            if (s_ui.keep_online != nullptr &&
                lv_obj_has_state(s_ui.keep_online, LV_STATE_CHECKED) != MuseKeepOnlineEnabled()) {
                lv_obj_set_state(s_ui.keep_online, LV_STATE_CHECKED, MuseKeepOnlineEnabled());
            }
            break;
        }
    }
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=poll result=no_memory");
}

static void OnPower(UiPagePowerEvent event) {
    if (event == UiPagePowerEvent::PauseApplications) {
        MuseSetPageForeground(false);
        s_power_paused = true;
        SyncPowerHolds();  // 进待机：归还联网与禁待机需求（电源键手动待机也走这里）
        if (s_view == MuseView::Pairing) {
            // 进待机前停掉蓝牙（配对任务自己也会发现待机并停止）；唤醒后轮询会重新发起配对
            MusePairCancel();
        }
    } else if (event == UiPagePowerEvent::ResumeApplications) {
        MuseSetPageForeground(s_ui.screen != nullptr);
        s_power_paused = false;
        SyncPowerHolds();
    }
}

static void OnLeave() {
    if (s_view == MuseView::Pairing || s_pair_wanted) {
        s_pair_wanted = false;
        MusePairCancel();
    }
    MuseSetPageForeground(false);
    s_ui = {};
    s_status_text.clear();
    SyncPowerHolds();  // 页面已不在：归还全部电源需求
}

static bool PageBy(int delta) {
    return s_ui.scroll != nullptr && SettingsScrollPage(s_ui.scroll, delta);
}

static bool OnVkKey(const char* key) {
    if (std::strcmp(key, "vk_home") == 0) {
        if (s_view != MuseView::Reader) {
            RequestView(MuseView::Reader);
            return true;
        }
        return false;  // 阅读视图：默认返回上一页
    }
    const bool prev = std::strcmp(key, "vk_prev") == 0;
    const bool next = std::strcmp(key, "vk_next") == 0;
    if (!prev && !next) {
        return false;
    }
    if (s_view == MuseView::Pairing) {
        if (prev) {
            RequestView(MuseView::Reader);
        }
        return true;
    }
    if (PageBy(prev ? -1 : 1) || next) {
        return true;
    }
    // 已在顶部再按上一页：子视图回到阅读视图，阅读视图交给默认的返回
    if (s_view != MuseView::Reader) {
        RequestView(MuseView::Reader);
        return true;
    }
    return false;
}

static bool OnPageKey(const char* key, bool long_press) {
    if (s_view == MuseView::Pairing) {
        return false;
    }
    if (!long_press) {
        PageBy(std::strcmp(key, "vk_next") == 0 ? 1 : -1);
    }
    return true;  // 到头也算已消费，不触发返回
}

static bool VolumeKeysTurnPages() {
    return s_ui.screen != nullptr && (s_view == MuseView::Reader || s_view == MuseView::History);
}

static void CreateFooter(lv_obj_t* screen) {
    lv_obj_t* footer = lv_obj_create(screen);
    lv_obj_remove_style_all(footer);
    lv_obj_set_size(footer, LV_HOR_RES, kFooterH);
    lv_obj_align(footer, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_clear_flag(footer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_border_side(footer, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(footer, 1, 0);
    lv_obj_set_style_border_color(footer, UiColorForeground(), 0);
    struct Item {
        const char* text;
        MuseView view;
    };
    const Item items[] = {{LangString_MUSE_HISTORY, MuseView::History}, {LangString_MUSE_SETTINGS, MuseView::About}};
    const lv_coord_t cell_w = LV_HOR_RES / 2;
    for (int i = 0; i < 2; ++i) {
        lv_obj_t* cell = lv_obj_create(footer);
        lv_obj_remove_style_all(cell);
        lv_obj_set_size(cell, cell_w, kFooterH);
        lv_obj_set_pos(cell, i * cell_w, 0);
        lv_obj_clear_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
        HapticAttachClick(cell);
        lv_obj_add_event_cb(
            cell,
            [](lv_event_t* event) {
                ShowView(static_cast<MuseView>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event))));
            },
            LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<uintptr_t>(items[i].view)));
        lv_obj_t* label = lv_label_create(cell);
        lv_label_set_text(label, items[i].text);
        lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_center(label);
    }
    s_ui.footer = footer;
}

bool MuseScreen::IsActive() {
    return s_ui.screen != nullptr;
}

lv_obj_t* MuseScreen::Create() {
    s_ui = {};
    s_view = MuseView::Reader;
    s_current_id = 0;
    s_shown_kind = ReaderKind::None;
    s_pair_wanted = false;
    s_status_text.clear();
    ScreenSetIsHome(false);

    lv_obj_t* scr = lv_obj_create(nullptr);
    s_ui.screen = scr;
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(scr, UiFont(), 0);
    lv_obj_set_style_text_color(scr, UiColorForeground(), 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    const EpdStatusBar status_bar = ScreenCreateStatusBar(scr);

    lv_obj_t* title_row = lv_obj_create(scr);
    lv_obj_remove_style_all(title_row);
    lv_obj_set_size(title_row, LV_HOR_RES, kTitleH);
    lv_obj_set_pos(title_row, 0, status_bar.height);
    lv_obj_clear_flag(title_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_border_side(title_row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(title_row, 1, 0);
    lv_obj_set_style_border_color(title_row, UiColorForeground(), 0);
    lv_obj_t* back = SettingsCreateBackButton(title_row, OnBackClicked);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, UiSx(6), 0);
    s_ui.title = lv_label_create(title_row);
    lv_obj_set_style_text_font(s_ui.title, UiFont(UiFontRole::TitleEmphasis), 0);
    lv_label_set_text(s_ui.title, LangString_HOME_APP_MUSE);
    lv_obj_align_to(s_ui.title, back, LV_ALIGN_OUT_RIGHT_MID, UiSx(8), 0);
    s_ui.status = lv_label_create(title_row);
    lv_obj_set_style_text_font(s_ui.status, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_width(s_ui.status, LV_HOR_RES / 2);
    lv_obj_set_height(s_ui.status, ScreenTextHeight(UiFont(UiFontRole::Caption)));
    lv_label_set_long_mode(s_ui.status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_ui.status, LV_TEXT_ALIGN_RIGHT, 0);
    s_status_text = StatusText(MuseServiceGetStatus());
    lv_label_set_text(s_ui.status, s_status_text.c_str());
    lv_obj_align(s_ui.status, LV_ALIGN_RIGHT_MID, -kPad, 0);

    s_ui.content_top = status_bar.height + kTitleH;
    s_ui.content_h = LV_VER_RES - s_ui.content_top;
    s_ui.content = lv_obj_create(scr);
    lv_obj_remove_style_all(s_ui.content);
    lv_obj_set_size(s_ui.content, LV_HOR_RES, s_ui.content_h - kFooterH);
    lv_obj_set_pos(s_ui.content, 0, s_ui.content_top);
    lv_obj_clear_flag(s_ui.content, LV_OBJ_FLAG_SCROLLABLE);

    CreateFooter(scr);
    // 进入页面时已有的推送不算「新到达」；阅读视图默认就是最新一条
    s_seen_arrival = MuseInboxLatestArrivalId();
    MuseSetPageForeground(true);
    // 待机期间重建页面（例如换语言）时不抢在唤醒之前申请
    s_power_paused = StandbyPresentation::IsActive();
    SyncPowerHolds();
    ShowView(MuseView::Reader);

    VkKeyScreenDesc keys{MuseScreen::Create, OnVkKey};
    keys.on_page_key = OnPageKey;
    keys.volume_keys_turn_pages = VolumeKeysTurnPages;
    VkKey_AttachScreen(scr, kScreenId, keys);
    s_page.Bind(scr, {Poll, OnPower, OnLeave, kPollMs});
    return scr;
}

// ---- 紧急推送在其他页面上的提示 -----------------------------------------------------

static void ShowUrgentToast(void* context) try {
    const uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context));
    // Muse 页面在前台时消息本身会立刻显示；待机时屏幕不刷新，不提示
    if (MuseScreen::IsActive() || StandbyPresentation::IsActive()) {
        return;
    }
    const MuseInboxList list = MuseInboxGet();
    for (const auto& message : *list) {
        if (message->id != id) {
            continue;
        }
        const std::string headline = message->title.empty() ? Preview(message->text, 48) : Preview(message->title, 48);
        char text[96];
        std::snprintf(text, sizeof(text), LangString_MUSE_URGENT_FMT, headline.c_str());
        ScreenShowToast(text);
        return;
    }
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=urgent_toast result=no_memory");
}

void MuseScreen::InstallNotifications() {
    // 回调在 Muse 会话任务里执行：只投递到 UI 任务
    MuseInboxSetUrgentListener([](uint32_t id) {
        if (!ScreenLvAsync(ShowUrgentToast, reinterpret_cast<void*>(static_cast<uintptr_t>(id)))) {
            ESP_LOGW(kTag, "operation=urgent_toast stage=schedule result=unavailable");
        }
    });
}
