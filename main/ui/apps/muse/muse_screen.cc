// Muse 页面：对话（默认首页，见 muse_chat_view.h）、阅读（简报看板或纯文本）、历史列表、蓝牙配对、设置
// 几个视图共用一个屏幕（页面名 muse）。
// 全部在 UI 任务里运行；业务数据只读内存快照，NVS、SD、蓝牙都在业务层的后台任务里。
//
// 方向：只有简报看板会横屏（按「简报方向」设置，自动时看重力方向），其余视图一律竖屏。
// 方向一变整个页面重建（ScreenNavigateReplace），要保留的视图状态先存进 s_restore；
// 离开页面前由导航的 prepare 钩子（MuseScreen::PrepareLeave）恢复竖屏。
#include "ui/apps/muse/muse_screen.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <optional>
#include <string>
#include <vector>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_timer.h>
#include "assets/lang_config.h"
#include "assets/lang_muse.h"
#include "assets/lang_screen.h"
#include "boards/common/sensor/sc7a20h/accelerometer.h"
#include "business/muse/muse_briefs.h"
#include "business/muse/muse_chat.h"
#include "business/muse/muse_inbox.h"
#include "business/muse/muse_pairing.h"
#include "business/muse/muse_service.h"
#include "business/muse/muse_store.h"
#include "infra/storage/sd_paths.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/apps/muse/muse_chat_view.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/apps/standby/standby_muse.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/adapter/lv_adapter_display.h"
#include "ui/common/drawing/display_orient.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/muse_board.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_text.h"
#include "ui/common/widgets/text_flow.h"

static constexpr const char* kTag = "MuseUi";
static constexpr const char* kScreenId = "muse";
static constexpr lv_coord_t kPad = UiSx(18);
static constexpr lv_coord_t kTitleH = UiSy(52);
static constexpr lv_coord_t kFooterH = UiSy(60);
static constexpr lv_coord_t kButtonH = UiSy(52);
static constexpr lv_coord_t kConfirmH = UiSy(84);
static constexpr lv_coord_t kRadius = UiSx(10);
static constexpr lv_coord_t kTitleMenuW = UiSx(56);  // 标题行最右「…」的点按宽度
static constexpr uint32_t kPollMs = 500;

enum class MuseView : uint8_t {
    Reader,   // 最新一期简报的看板，或选中的一条推送；未配对时为配对引导
    History,  // 最近的推送列表
    Pairing,  // 蓝牙配对
    About,    // 设备信息与解除配对
    Chat,     // 对话（已配对时的默认首页）：会话列表 / 对话 / 语音模式
};
static constexpr int kFooterCells = 4;  // 底栏：对话 · 简报 · 消息 · 设置

// 阅读视图当前显示的内容种类，用来判断是否需要重建
enum class ReaderKind : uint8_t {
    None,
    Guide,    // 未配对引导
    Empty,    // 已配对但还没有推送
    Message,  // 一条纯文本推送
    Brief,    // 一期简报（看板）
};

struct MuseUi {
    lv_obj_t* screen = nullptr;        // 页面根控件
    lv_obj_t* title_row = nullptr;     // 标题行（看板视图里隐藏，由看板的刊头代替）
    lv_obj_t* title = nullptr;         // 标题
    lv_obj_t* title_status = nullptr;  // 标题行右侧的连接状态
    lv_obj_t* title_menu = nullptr;    // 标题行最右的「…」：对话视图里当前会话的菜单
    lv_obj_t* status = nullptr;        // 当前显示连接状态的标签：标题行右侧，或看板刊头左侧
    lv_obj_t* content = nullptr;       // 当前视图的容器
    lv_obj_t* footer = nullptr;        // 对话与阅读视图的底栏（对话、简报、消息、设置）
    lv_obj_t* footer_cells[kFooterCells] = {};
    lv_obj_t* scroll = nullptr;        // 当前视图里可分页滚动的视口，没有则为空
    lv_obj_t* pair_dynamic = nullptr;  // 配对视图里随状态重建的部分
    lv_obj_t* empty_status = nullptr;  // 空收件箱视图里的连接状态，随状态只改这一个标签
    lv_obj_t* about_state = nullptr;   // 设置视图「连接状态」行右侧的标签
    lv_obj_t* about_vm = nullptr;      // 设置视图「当前 Muse」行右侧的标签
    lv_obj_t* keep_online = nullptr;   // 设置视图「保持在线」开关
    lv_obj_t* standby_brief = nullptr; // 设置视图「待机显示简报」开关
    lv_obj_t* orient_value = nullptr;  // 设置视图「应用内简报方向」行右侧的标签
    lv_obj_t* standby_orient_value = nullptr;  // 设置视图「待机方向」行右侧的标签
    lv_obj_t* carousel_value = nullptr;  // 设置视图「待机轮播」行右侧的标签
    lv_coord_t status_bar_h = 0;
    lv_coord_t content_top = 0;        // 有标题行时内容区的起点
    lv_coord_t content_h = 0;          // 有标题行、不含底栏时的内容高度
    lv_coord_t view_h = 0;             // 当前视图实际可用的高度
};

static MuseUi s_ui;
static UiPageLifecycle s_page;
static MuseView s_view = MuseView::Reader;
static MuseView s_pending_view = MuseView::Reader;
static uint32_t s_current_id = 0;       // 阅读视图选中的消息；0 = 默认（最新一期简报，没有简报则最新一条）
static ReaderKind s_shown_kind = ReaderKind::None;
static uint32_t s_shown_id = 0;         // 正在显示的消息 id（简报没有对应记录时为 0）
static uint32_t s_shown_brief_id = 0;   // 正在显示的简报 id
static MuseBriefPtr s_brief;            // 看板正在显示的那一期（页面持有，后台清理不影响）
static MuseBoardMode s_board_mode = MuseBoardMode::Overview;
static MuseBoardMode s_detail_from = MuseBoardMode::Overview;  // 详情是从哪个视图点进来的
static int s_board_section = 0;
static int s_board_item = 0;
static int s_board_page = 0;
static int s_board_pages = 1;
static int s_text_page = 0;             // 纯文本阅读的页码
static int s_text_pages = 1;
static uint32_t s_seen_brief_version = 0;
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
static std::string s_about_orient;          // 设置视图「应用内简报方向」当前显示的文字
static std::string s_about_standby_orient;  // 设置视图「待机方向」当前显示的文字
static std::string s_about_carousel;        // 设置视图「待机轮播」当前显示的文字
static bool s_about_restore = false;        // 设置视图正在显示「恢复已移除/已清空的会话」列表

// 方向切换要重建页面：重建前把视图状态存在这里，Create() 里取回
struct MuseRestore {
    bool valid = false;
    MuseView view = MuseView::Reader;
    uint32_t current_id = 0;
    MuseBoardMode mode = MuseBoardMode::Overview;
    MuseBoardMode detail_from = MuseBoardMode::Overview;
    int section = 0;
    int item = 0;
    int page = 0;
    int text_page = 0;
};
static MuseRestore s_restore;
static int s_built_orient = kDisplayUiPortrait;  // 当前页面是按哪个方向搭的

// 自动方向（做法与阅读器一致）：看板在前台时定时看重力方向，候选方向连续稳定才切，
// 免得墨水屏来回整屏重刷。离开看板、进待机、离开页面时停止采样。
// 换方向走整页重建：导航里只请求一次全刷（GC16，RequestFullOnNextCommit），不叠加推白。
static constexpr int kUnknownOrient = -2;
// 自动旋转：传感器按快速档 50ms 采样，这里每 kOrientTickMs 看一次，新方向连续 kOrientStableUs 才转。
// 防抖靠 Accelerometer_ClassifyOrientation 的死区（约 51° 才进入新方向、回到 39° 以内才回原方向，
// 中间与平放都算「不明确」，会让候选重新计时），斜放、手持轻晃不会来回翻。
static constexpr uint32_t kOrientTickMs = 100;
static constexpr int64_t kOrientStableUs = 400000;
static lv_timer_t* s_orient_timer = nullptr;
static int s_auto_orient = kDisplayUiPortrait;  // 自动模式最近确认的方向
static int s_orient_candidate = kUnknownOrient;
static bool s_orient_trace_pending = false;  // 自动旋转触发了重建，等新页面上墨完成后结束耗时记录
static int64_t s_orient_candidate_since_us = 0;

static void ShowView(MuseView view);
static void SyncFooter(MuseView view);

// 首页：已配对是对话，未配对是阅读视图（显示配对引导）
static MuseView HomeView() {
    const MuseStoreInfo info = MuseStoreGetInfo();
    return info.loaded && !info.paired && !info.read_failed ? MuseView::Reader : MuseView::Chat;
}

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

// 带上服务器故障判断：Muse 网关拒绝（5xx）时不只显示「连接中」
static const char* StateText(const MuseServiceStatus& status) {
    if (status.state == MuseLinkState::Waiting && status.server_unavailable) {
        return LangString_MUSE_STATE_SERVER_DOWN;
    }
    return StateText(status.state);
}

// 「豆米 (Doumi)」→「豆米」：标题行与刊头都只有一小格
static std::string ShortMuseName(const MuseServiceStatus& status) {
    std::string name = status.muse_name;
    const size_t paren = name.find(" (");
    if (paren != std::string::npos && paren > 0) {
        name.resize(paren);
    }
    return name;
}

// 连接状态：有名字时「豆米 · 已连接」，没取到名字只显示状态（不再显示 VM 的 UUID）
static std::string StatusText(const MuseServiceStatus& status) {
    const std::string name = ShortMuseName(status);
    const bool show_name = !name.empty() &&
                           (status.state == MuseLinkState::Connected || status.state == MuseLinkState::Connecting ||
                            status.state == MuseLinkState::Waiting);
    if (!show_name) {
        return StateText(status);
    }
    char text[160];
    std::snprintf(text, sizeof(text), LangString_MUSE_STATE_NAMED_FMT, name.c_str(), StateText(status));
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

// ---- 方向 -------------------------------------------------------------------------

// 看板应该用的方向：设置为自动时取最近确认的重力方向
static int BriefOrient() {
    const int pref = MuseAppBriefOrientPref();
    const int orient = pref == kMuseBriefOrientAuto ? s_auto_orient : pref;
    return orient == kDisplayUiLandLeft || orient == kDisplayUiLandRight ? orient : kDisplayUiPortrait;
}

static int WantedOrient(MuseView view, ReaderKind kind) {
    return view == MuseView::Reader && kind == ReaderKind::Brief ? BriefOrient() : kDisplayUiPortrait;
}

static void StopAutoOrient() {
    if (s_orient_timer != nullptr) {
        lv_timer_delete(s_orient_timer);
        s_orient_timer = nullptr;
        Accelerometer_SetReadingTracking(false, false);
    }
    s_orient_candidate = kUnknownOrient;
}

static void ReloadPage();

static void OnOrientTick(lv_timer_t*) {
    if (s_ui.screen == nullptr || lv_screen_active() != s_ui.screen || s_power_paused ||
        StandbyPresentation::IsActive() || s_view != MuseView::Reader || s_shown_kind != ReaderKind::Brief ||
        MuseAppBriefOrientPref() != kMuseBriefOrientAuto) {
        StopAutoOrient();
        return;
    }
    Accelerometer_SetReadingTracking(true, true);
    int x = 0;
    int y = 0;
    if (!Accelerometer_GetReadingGravity(&x, &y, nullptr)) {
        s_orient_candidate = kUnknownOrient;
        return;
    }
    int orient = kUnknownOrient;
    switch (Accelerometer_GetReadingOrientation()) {
        case AccelerometerOrientationPortrait:
            orient = kDisplayUiPortrait;
            break;
        case AccelerometerOrientationLeft:
            orient = kDisplayUiLandLeft;
            break;
        case AccelerometerOrientationRight:
            orient = kDisplayUiLandRight;
            break;
        default:
            break;
    }
    const int64_t now = esp_timer_get_time();
    if (orient == kUnknownOrient || orient != s_orient_candidate) {
        s_orient_candidate = orient;
        s_orient_candidate_since_us = now;
        return;
    }
    if (orient == DisplayUiGetOrient() || now - s_orient_candidate_since_us < kOrientStableUs) {
        return;
    }
    // 手指还按着或面板正在刷新时不切，等下一拍
    if (TouchUiFingerIsDown() || EpdGetStats().busy) {
        return;
    }
    ESP_LOGI(kTag, "operation=auto_orient from=%d to=%d", DisplayUiGetOrient(), orient);
    Accelerometer_OrientTraceBegin(0, DisplayUiGetOrient(), orient, 0, false, s_orient_candidate_since_us);
    Accelerometer_OrientTraceMark(AccelOrientStageConfirm, now);
    s_orient_trace_pending = true;
    s_auto_orient = orient;
    MuseSetBriefLastOrient(orient);
    ReloadPage();
}

// 看板在前台且设置为自动时采样，其余情况停掉
static void SyncAutoOrient() {
    const bool wanted = s_ui.screen != nullptr && !s_power_paused && s_view == MuseView::Reader &&
                        s_shown_kind == ReaderKind::Brief && MuseAppBriefOrientPref() == kMuseBriefOrientAuto &&
                        Accelerometer_Ok();
    if (!wanted) {
        StopAutoOrient();
        return;
    }
    if (s_orient_timer == nullptr) {
        s_orient_candidate = kUnknownOrient;
        s_orient_timer = lv_timer_create(OnOrientTick, kOrientTickMs, nullptr);
        if (s_orient_timer == nullptr) {
            ESP_LOGE(kTag, "operation=auto_orient stage=timer result=no_memory");
        }
    }
}

// 方向变了（或要变）：保存视图状态，整页重建。重建由导航队列执行，这里立即返回。
static void ReloadPage() {
    StopAutoOrient();
    s_restore.valid = true;
    s_restore.view = s_view;
    s_restore.current_id = s_current_id;
    s_restore.mode = s_board_mode;
    s_restore.detail_from = s_detail_from;
    s_restore.section = s_board_section;
    s_restore.item = s_board_item;
    s_restore.page = s_board_page;
    s_restore.text_page = s_text_page;
    ScreenNavigateReplace(MuseScreen::Create);
}

// ---- 阅读视图 ---------------------------------------------------------------------

struct ReaderTarget {
    ReaderKind kind = ReaderKind::Empty;
    MuseLinkState state = MuseLinkState::NotStarted;
    MuseMessagePtr message;  // 简报没有对应的收件箱记录时为空
    MuseBriefPtr brief;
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
    if (s_current_id != 0) {
        // 从历史里选中的（或刚到达的）那一条：是简报且还在就用看板，否则按纯文本读
        for (const auto& message : *list) {
            if (message->id != s_current_id) {
                continue;
            }
            target.message = message;
            target.brief = MuseBriefsFind(message->brief_id);
            target.kind = target.brief ? ReaderKind::Brief : ReaderKind::Message;
            return target;
        }
    }
    // 默认：有简报就显示最新一期的概览
    target.brief = MuseBriefsLatest();
    if (target.brief) {
        target.kind = ReaderKind::Brief;
        for (const auto& message : *list) {
            if (message->brief_id == target.brief->id) {
                target.message = message;
                break;
            }
        }
        return target;
    }
    if (list->empty()) {
        target.kind = ReaderKind::Empty;
        return target;
    }
    target.kind = ReaderKind::Message;
    target.message = list->front();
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

// 纯文本阅读：正文先按禁则断行（标点不落在行首），再按「每页整数行」分页，页与页之间不重叠。
// 第一页带标题、来源与时间；翻页键翻整页，右下角是页码。
static void BuildMessage(const MuseMessage& message) {
    lv_obj_t* page = lv_obj_create(s_ui.content);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, LV_HOR_RES, s_ui.view_h);
    lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(page, LV_OBJ_FLAG_CLICKABLE);
    const lv_coord_t width = LV_HOR_RES - 2 * kPad;
    const lv_font_t* body_font = UiFont(UiFontRole::Body);
    const lv_font_t* caption_font = UiFont(UiFontRole::Caption);
    const lv_coord_t line_space = UiSy(6);
    const lv_coord_t pitch = body_font->line_height + line_space;
    const lv_coord_t top = UiSy(12);
    const lv_coord_t bottom = caption_font->line_height + UiSy(8);  // 页码一行
    const auto place = [&](const std::string& text, const lv_font_t* font, lv_coord_t y, lv_coord_t space) {
        lv_obj_t* label = TextFlowLabel(page, text.c_str(), font, space);
        lv_obj_set_pos(label, kPad, y);
        return label;
    };

    // 第一页的题头
    int title_lines = 0;
    std::string title;
    lv_coord_t head_h = 0;
    const lv_font_t* title_font = UiFont(UiFontRole::LargeEmphasis);
    if (!message.title.empty()) {
        title = TextFlowWrap(message.title.c_str(), title_font, width, 3, &title_lines);
        head_h += title_lines * title_font->line_height + (title_lines - 1) * UiSy(4) + UiSy(8);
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
        head_h += caption_font->line_height + UiSy(8);
    }
    head_h += 1 + UiSy(10);  // 分隔线

    const std::vector<TextFlowLine> lines = TextFlowBreak(message.text.c_str(), body_font, width);
    const int total = static_cast<int>(lines.size());
    const lv_coord_t usable = s_ui.view_h - top - bottom;
    const int first_capacity = std::max<int>(1, static_cast<int>((usable - head_h + line_space) / pitch));
    const int later_capacity = std::max<int>(1, static_cast<int>((usable + line_space) / pitch));
    s_text_pages = total <= first_capacity ? 1 : 1 + (total - first_capacity + later_capacity - 1) / later_capacity;
    s_text_page = std::clamp(s_text_page, 0, s_text_pages - 1);

    lv_coord_t y = top;
    if (s_text_page == 0) {
        if (title_lines > 0) {
            place(title, title_font, y, UiSy(4));
            y += title_lines * title_font->line_height + (title_lines - 1) * UiSy(4) + UiSy(8);
        }
        if (!meta.empty()) {
            place(ScreenEllipsizeText(meta, caption_font, width), caption_font, y, 0);
            y += caption_font->line_height + UiSy(8);
        }
        lv_obj_t* rule = lv_obj_create(page);
        lv_obj_remove_style_all(rule);
        lv_obj_set_size(rule, width, 1);
        lv_obj_set_pos(rule, kPad, y);
        lv_obj_set_style_bg_color(rule, UiColorForeground(), 0);
        lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
        y += 1 + UiSy(10);
    }
    const int first_line = s_text_page == 0 ? 0 : first_capacity + (s_text_page - 1) * later_capacity;
    const int count = std::min(total - first_line, s_text_page == 0 ? first_capacity : later_capacity);
    if (count > 0) {
        place(TextFlowJoin(message.text.c_str(), lines, first_line, count), body_font, y, line_space);
    }
    if (s_text_pages > 1) {
        char number[24];
        std::snprintf(number, sizeof(number), "%d / %d", s_text_page + 1, s_text_pages);
        lv_obj_t* label = TextFlowLabel(page, number, caption_font, 0);
        lv_obj_align(label, LV_ALIGN_BOTTOM_RIGHT, -kPad, -UiSy(4));
    }
}

// ---- 简报看板 ---------------------------------------------------------------------

static void OnBackClicked(lv_event_t*);

static void ShowBoard(MuseBoardMode mode, int section, int item, int page) {
    s_board_mode = mode;
    s_board_section = section;
    s_board_item = item;
    s_board_page = page;
    RequestView(MuseView::Reader);
}

// 页签：0 = 概览，1 起 = 分栏
static void OnBoardTab(lv_event_t* event) {
    const int tab = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(event)));
    if (tab <= 0) {
        ShowBoard(MuseBoardMode::Overview, 0, 0, 0);
    } else {
        ShowBoard(MuseBoardMode::Section, tab - 1, 0, 0);
    }
}

static void OnBoardItem(lv_event_t* event) {
    const intptr_t data = reinterpret_cast<intptr_t>(lv_event_get_user_data(event));
    s_detail_from = s_board_mode == MuseBoardMode::Section ? MuseBoardMode::Section : MuseBoardMode::Overview;
    ShowBoard(MuseBoardMode::Detail, static_cast<int>(data >> 8), static_cast<int>(data & 0xff), 0);
}

static void BuildBoard(const MuseBrief& brief) {
    char when[48];
    FormatTime(brief.received_at, when, sizeof(when));
    const int sections = static_cast<int>(brief.sections.size());
    s_board_section = std::clamp(s_board_section, 0, sections - 1);
    s_board_item = std::clamp(s_board_item, 0, static_cast<int>(brief.sections[s_board_section].items.size()) - 1);
    MuseBoardRequest request;
    request.brief = &brief;
    request.width = LV_HOR_RES;
    request.height = s_ui.view_h;
    request.mode = s_board_mode;
    request.section = s_board_section;
    request.item = s_board_item;
    request.page = s_board_page;
    request.left_text = s_status_text.c_str();
    request.left_inset = kSettingsRoundButtonSize + UiSx(4);
    request.footer_text = when;
    request.show_tabs = true;
    request.on_tab = OnBoardTab;
    request.on_item = OnBoardItem;
    request.buttons[0] = {LangString_MUSE_HISTORY, [](lv_event_t*) { RequestView(MuseView::History); }};
    request.buttons[1] = {LangString_MUSE_SETTINGS, [](lv_event_t*) { RequestView(MuseView::About); }};
    const MuseBoardResult result = MuseBoardBuild(s_ui.content, request);
    s_board_page = result.page;
    s_board_pages = result.page_count;
    if (result.masthead != nullptr) {
        // 标题行隐藏了：返回键与连接状态放在刊头左侧
        lv_obj_t* back = SettingsCreateBackButton(result.masthead, OnBackClicked);
        lv_obj_align(back, LV_ALIGN_LEFT_MID, UiSx(2), 0);
        s_ui.status = result.left_label;
    }
}

// 看板里往前（-1）或往后（+1）一步：先翻页；页翻到头，详情换到上一条或下一条，
// 概览与分栏则沿「概览 → 第一栏 → 第二栏 …」换视图。返回 false 表示已经到头。
static bool BoardStep(int delta) {
    if (!s_brief) {
        return false;
    }
    const MuseBrief& brief = *s_brief;
    const int sections = static_cast<int>(brief.sections.size());
    const int page = s_board_page + delta;
    if (page >= 0 && page < s_board_pages) {
        ShowBoard(s_board_mode, s_board_section, s_board_item, page);
        return true;
    }
    switch (s_board_mode) {
        case MuseBoardMode::Detail: {
            int section = s_board_section;
            int item = s_board_item + delta;
            if (item < 0) {
                if (--section < 0) {
                    return false;
                }
                item = static_cast<int>(brief.sections[section].items.size()) - 1;
            } else if (item >= static_cast<int>(brief.sections[section].items.size())) {
                if (++section >= sections) {
                    return false;
                }
                item = 0;
            }
            ShowBoard(MuseBoardMode::Detail, section, item, 0);
            return true;
        }
        case MuseBoardMode::Section: {
            const int section = s_board_section + delta;
            if (section < 0) {
                ShowBoard(MuseBoardMode::Overview, 0, 0, 0);
                return true;
            }
            if (section >= sections) {
                return false;
            }
            ShowBoard(MuseBoardMode::Section, section, 0, 0);
            return true;
        }
        case MuseBoardMode::Overview:
        default:
            if (delta > 0) {
                ShowBoard(MuseBoardMode::Section, 0, 0, 0);
                return true;
            }
            return false;
    }
}

// 看板里的「返回」：详情回到点进来的视图，分栏回概览。返回 false 表示已在概览。
static bool BoardBack() {
    if (s_board_mode == MuseBoardMode::Detail) {
        ShowBoard(s_detail_from, s_board_section, 0, 0);
        return true;
    }
    if (s_board_mode == MuseBoardMode::Section) {
        ShowBoard(MuseBoardMode::Overview, 0, 0, 0);
        return true;
    }
    return false;
}

static void BuildReader(const ReaderTarget& target) {
    const uint32_t message_id = target.message ? target.message->id : 0;
    const uint32_t brief_id = target.brief ? target.brief->id : 0;
    if (target.kind != s_shown_kind || message_id != s_shown_id || brief_id != s_shown_brief_id) {
        // 换了一条：从头读
        s_text_page = 0;
        if (brief_id != s_shown_brief_id || target.kind != ReaderKind::Brief) {
            s_board_mode = MuseBoardMode::Overview;
            s_board_section = s_board_item = s_board_page = 0;
        }
    }
    s_shown_kind = target.kind;
    s_shown_id = message_id;
    s_shown_brief_id = brief_id;
    s_shown_guide_state = target.state;
    s_brief = target.kind == ReaderKind::Brief ? target.brief : nullptr;
    switch (target.kind) {
        case ReaderKind::Guide:
            BuildGuide(target.state);
            break;
        case ReaderKind::Brief:
            BuildBoard(*target.brief);
            MuseBriefsMarkRead(brief_id);
            if (target.message && !target.message->read) {
                MuseInboxMarkRead(target.message->id);
            }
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

// 阅读视图要显示的内容是否已经变了（配对状态变化、历史读入、消息被挤出收件箱、来了新简报）
static bool ReaderOutdated() {
    const ReaderTarget target = ResolveReader();
    if (target.kind != s_shown_kind) {
        return true;
    }
    if (target.kind == ReaderKind::Brief) {
        return target.brief->id != s_shown_brief_id;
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
        // 简报在历史里是一条记录：标题 + 期号（期号存在 source 里）
        const bool brief = message->brief_id != 0;
        std::string title = message->title.empty() ? Preview(message->text, 60) : message->title;
        if (brief && !message->source.empty() && !message->title.empty()) {
            title.append(" ").append(message->source);
        }
        lv_obj_t* title_label =
            CreateText(row, title.c_str(), message->read ? UiFontRole::Body : UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
        lv_label_set_long_mode(title_label, LV_LABEL_LONG_DOT);
        lv_obj_set_height(title_label, ScreenTextHeight(UiFont()));
        char when[48];
        FormatTime(message->received_at, when, sizeof(when));
        std::string meta = when;
        if (!brief && !message->source.empty()) {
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

// 「待机显示简报」：打开即下次待机用简报样式（有简报时），关闭恢复原来的待机样式。
// 只存自己的开关，不动待机壁纸的选择。
static void OnStandbyBriefChanged(lv_event_t* event) {
    const bool enabled = lv_obj_has_state(lv_event_get_current_target_obj(event), LV_STATE_CHECKED);
    if (StandbyMuse_Enabled() != enabled) {
        MuseSetStandbyBriefPref(enabled);
    }
}

static const char* OrientText(int pref) {
    switch (pref) {
        case kMuseBriefOrientPortrait:
            return LangString_MUSE_BRIEF_ORIENT_PORTRAIT;
        case kMuseBriefOrientLandLeft:
            return LangString_MUSE_BRIEF_ORIENT_LANDSCAPE;
        case kMuseBriefOrientLandRight:
            return LangString_MUSE_BRIEF_ORIENT_LANDSCAPE_FLIPPED;
        case kMuseBriefOrientAuto:
        default:
            return LangString_MUSE_BRIEF_ORIENT_AUTO;
    }
}

// 「应用内简报方向」点一下换一档：竖屏 → 自动 → 横屏 → 竖屏。回到看板时按新设置切方向。
static void OnAppOrientClicked(lv_event_t*) {
    const int current = MuseAppBriefOrientPref();
    const int next = current == kMuseBriefOrientPortrait ? kMuseBriefOrientAuto
                     : current == kMuseBriefOrientAuto   ? kMuseBriefOrientLandLeft
                                                         : kMuseBriefOrientPortrait;
    MuseSetAppBriefOrientPref(next);
    if (next != kMuseBriefOrientAuto) {
        // 之后改回自动时先沿用手动选的方向，等重力判定确认再换（只在本页内存里，不影响待机）
        s_auto_orient = next;
    }
    if (s_ui.orient_value != nullptr) {
        s_about_orient = OrientText(next);
        lv_label_set_text(s_ui.orient_value, s_about_orient.c_str());
    }
}

// 「待机方向」点一下换一档：自动 → 竖屏 → 横屏 → 横屏（反向）→ 自动。下次进待机时生效。
static void OnStandbyOrientClicked(lv_event_t*) {
    const int current = MuseStandbyOrientPref();
    const int next = current >= kMuseBriefOrientLandRight ? kMuseBriefOrientAuto : current + 1;
    MuseSetStandbyOrientPref(next);
    if (s_ui.standby_orient_value != nullptr) {
        s_about_standby_orient = OrientText(next);
        lv_label_set_text(s_ui.standby_orient_value, s_about_standby_orient.c_str());
    }
}

static std::string CarouselText(int minutes) {
    if (minutes <= 0) {
        return LangString_MUSE_BRIEF_CAROUSEL_OFF;
    }
    char text[48];
    std::snprintf(text, sizeof(text), LangString_MUSE_BRIEF_CAROUSEL_FMT, minutes);
    return text;
}

// 点一下换一档：关闭 → 2 → 5 → 10 → 15 分钟 → 关闭。下次进待机时生效。
static void OnCarouselClicked(lv_event_t*) {
    const int current = MuseCarouselMinutes();
    constexpr size_t kCount = sizeof(kMuseCarouselOptions) / sizeof(kMuseCarouselOptions[0]);
    size_t index = 0;
    while (index < kCount && kMuseCarouselOptions[index] != current) {
        ++index;
    }
    const int next = kMuseCarouselOptions[(index + 1) % kCount];
    MuseSetCarouselMinutes(next);
    if (s_ui.carousel_value != nullptr) {
        s_about_carousel = CarouselText(next);
        lv_label_set_text(s_ui.carousel_value, s_about_carousel.c_str());
    }
}

static std::string AboutMuseName(const MuseServiceStatus& status) {
    return status.muse_name[0] != '\0' ? status.muse_name : status.vm_name[0] != '\0' ? status.vm_name : "-";
}

static void BuildAbout() {
    const MuseServiceStatus status = MuseServiceGetStatus();
    const MuseStoreInfo info = MuseStoreGetInfo();
    s_about_state = status.state;
    s_about_paired = info.paired;
    s_about_vm = AboutMuseName(status);
    lv_obj_t* column = CreateColumn(true);
    lv_obj_set_style_pad_row(column, UiSy(18), 0);
    lv_obj_t* group = SettingsCreateListGroup(column);
    // 不带箭头的行：第二个子控件是右侧的值标签，连接状态变化时只改它
    lv_obj_t* state_row = SettingsCreateListRow(group, LangString_MUSE_ABOUT_STATE, StateText(status), nullptr, 0, false);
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

    // 应用内简报看板的方向（与待机方向分开设）
    lv_obj_t* board = SettingsCreateSection(column);
    s_about_orient = OrientText(MuseAppBriefOrientPref());
    lv_obj_t* orient_row = SettingsCreateListRow(SettingsCreateListGroup(board), LangString_MUSE_BRIEF_ORIENT,
                                                 s_about_orient.c_str(), OnAppOrientClicked, 0, false);
    s_ui.orient_value = lv_obj_get_child(orient_row, 1);
    SettingsCreateSectionHint(board, LangString_MUSE_BRIEF_ORIENT_HINT);

    lv_obj_t* brief = SettingsCreateSection(column);
    lv_obj_t* brief_group = SettingsCreateListGroup(brief);
    s_ui.standby_brief = SettingsCreateToggle(brief_group, LangString_MUSE_STANDBY_BRIEF, OnStandbyBriefChanged);
    lv_obj_set_state(s_ui.standby_brief, LV_STATE_CHECKED, StandbyMuse_Enabled());
    s_about_standby_orient = OrientText(MuseStandbyOrientPref());
    lv_obj_t* standby_orient_row = SettingsCreateListRow(brief_group, LangString_MUSE_STANDBY_ORIENT,
                                                         s_about_standby_orient.c_str(), OnStandbyOrientClicked, 0,
                                                         false);
    s_ui.standby_orient_value = lv_obj_get_child(standby_orient_row, 1);
    s_about_carousel = CarouselText(MuseCarouselMinutes());
    lv_obj_t* carousel_row = SettingsCreateListRow(brief_group, LangString_MUSE_BRIEF_CAROUSEL,
                                                   s_about_carousel.c_str(), OnCarouselClicked, 0, false);
    s_ui.carousel_value = lv_obj_get_child(carousel_row, 1);
    SettingsCreateSectionHint(brief, LangString_MUSE_STANDBY_BRIEF_HINT);
    SettingsCreateSectionHint(brief, LangString_MUSE_STANDBY_ORIENT_HINT);
    SettingsCreateSectionHint(brief, LangString_MUSE_BRIEF_CAROUSEL_HINT);

    lv_obj_t* power = SettingsCreateSection(column);
    s_ui.keep_online = SettingsCreateToggle(SettingsCreateListGroup(power), LangString_MUSE_KEEP_ONLINE, OnKeepOnlineChanged);
    lv_obj_set_state(s_ui.keep_online, LV_STATE_CHECKED, MuseKeepOnlineEnabled());
    SettingsCreateSectionHint(power, LangString_MUSE_KEEP_ONLINE_HINT);

    // Muse 对话：回复完成后朗读（以 voice 模态请求回复；语音模式里总是朗读）
    const bool zh = std::strncmp(LangCurrent(), "zh", 2) == 0;
    lv_obj_t* chat = SettingsCreateSection(column);
    lv_obj_t* tts = SettingsCreateToggle(SettingsCreateListGroup(chat), zh ? "朗读回复" : "Read replies aloud",
                                         [](lv_event_t* event) {
                                             MuseChatSetTtsEnabled(lv_obj_has_state(
                                                 lv_event_get_current_target_obj(event), LV_STATE_CHECKED));
                                         });
    lv_obj_set_state(tts, LV_STATE_CHECKED, MuseChatTtsEnabled());
    SettingsCreateSectionHint(chat, zh ? "打开后，对话里的回复完成时用喇叭读出来。语音模式里总是朗读。"
                                       : "Speak each reply when it finishes. Voice mode always speaks.");

    // 本机隐藏与清空的恢复入口
    lv_obj_t* hidden = SettingsCreateSection(column);
    char restore_title[96];
    std::snprintf(restore_title, sizeof(restore_title), zh ? "恢复已移除/已清空的会话（%u）" : "Restore removed/cleared chats (%u)",
                  static_cast<unsigned>(MuseChatGetHidden().size()));
    SettingsCreateListRow(SettingsCreateListGroup(hidden), restore_title, "", [](lv_event_t*) {
        s_about_restore = true;
        RequestView(MuseView::About);
    });
    SettingsCreateSectionHint(hidden, zh ? "会话的「从列表移除」「清空本机记录」和单条消息的「隐藏」都只影响本机显示，"
                                           "不会删除 Muse 服务器上的记录；如需彻底删除，请在 Muse App 中操作。"
                                         : "Removing, clearing and hiding only change what this device shows. Nothing "
                                           "is deleted on the Muse server; to delete for good, use the Muse app.");
}

// 设置里的「恢复已移除/已清空的会话」：逐个恢复或全部恢复。恢复 = 撤销移除、清空点与隐藏的消息。
static void BuildRestoreList() {
    const bool zh = std::strncmp(LangCurrent(), "zh", 2) == 0;
    lv_obj_t* column = CreateColumn(true);
    lv_obj_set_style_pad_row(column, UiSy(18), 0);
    lv_obj_t* section = SettingsCreateSection(column);
    SettingsCreateSectionHint(section, zh ? "这些只是在本机移除或清空了，Muse 服务器上的记录一直都在。点一项即恢复显示。"
                                            "如需彻底删除，请在 Muse App 中操作。"
                                          : "These were only removed or cleared on this device; the Muse server still "
                                            "has them. Tap one to show it again. To delete for good, use the Muse app.");
    const std::vector<MuseChatHiddenInfo> items = MuseChatGetHidden();
    if (items.empty()) {
        SettingsCreateSectionHint(section, zh ? "没有已移除或已清空的会话。" : "Nothing removed or cleared.");
        return;
    }
    lv_obj_t* group = SettingsCreateListGroup(section);
    static std::vector<std::string> s_restore_ids;  // 行的 user data 是下标
    s_restore_ids.clear();
    for (const auto& item : items) {
        std::string title = item.other ? std::string(zh ? "其他会话里隐藏的消息" : "Hidden messages in other chats")
                            : item.main ? std::string(zh ? "主聊天" : "Main chat")
                            : !item.title.empty() ? item.title
                                                  : (zh ? "旁聊 " : "Side chat ") + item.id.substr(0, 8);
        std::string value;
        auto add = [&](const std::string& part) {
            value += value.empty() ? part : (zh ? "·" : ", ") + part;
        };
        if (item.removed) {
            add(zh ? "已移除" : "removed");
        }
        if (item.cleared) {
            add(zh ? "已清空" : "cleared");
        }
        if (item.hidden_messages) {
            char text[40];
            std::snprintf(text, sizeof(text), zh ? "隐藏 %u 条" : "%u hidden", static_cast<unsigned>(item.hidden_messages));
            add(text);
        }
        const intptr_t index = item.other ? -1 : static_cast<intptr_t>(s_restore_ids.size());
        if (!item.other) {
            s_restore_ids.push_back(item.id);
        }
        SettingsCreateListRow(
            group, title.c_str(), value.c_str(),
            [](lv_event_t* event) {
                const intptr_t i = reinterpret_cast<intptr_t>(lv_event_get_user_data(event));
                const bool zh_now = std::strncmp(LangCurrent(), "zh", 2) == 0;
                if (i >= 0 && static_cast<size_t>(i) < s_restore_ids.size()) {
                    MuseChatRestoreSession(s_restore_ids[i]);
                } else {
                    MuseChatRestoreAll();  // 认不出会话的那些只能一起恢复
                }
                ScreenShowToast(zh_now ? "已恢复" : "Restored");
                RequestView(MuseView::About);
            },
            index, false);
    }
    lv_obj_t* all = SettingsCreateListGroup(section);
    SettingsCreateListRow(all, zh ? "全部恢复" : "Restore all", "", [](lv_event_t*) {
        const size_t n = MuseChatRestoreAll();
        const bool zh_now = std::strncmp(LangCurrent(), "zh", 2) == 0;
        char text[48];
        std::snprintf(text, sizeof(text), zh_now ? "已全部恢复（%u 项）" : "Restored %u", static_cast<unsigned>(n));
        ScreenShowToast(text);
        RequestView(MuseView::About);
    });
}

// ---- 视图切换与页面外壳 -----------------------------------------------------------

static const char* ViewTitle(MuseView view) {
    switch (view) {
        case MuseView::History:
            return LangString_MUSE_HISTORY;
        case MuseView::Pairing:
            return LangString_MUSE_PAIR_TITLE;
        case MuseView::About:
            if (s_about_restore) {
                return std::strncmp(LangCurrent(), "zh", 2) == 0 ? "恢复会话" : "Restore chats";
            }
            return LangString_MUSE_SETTINGS;
        case MuseView::Chat:
            return MuseChatViewTitle();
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
    ReaderTarget target;
    if (view == MuseView::Reader) {
        target = ResolveReader();
    }
    if (view != MuseView::About) {
        s_about_restore = false;
    }
    s_view = view;
    if (DisplayUiGetOrient() != WantedOrient(view, target.kind)) {
        // 这个视图要换方向（看板可以横屏，其余一律竖屏）：整页按新方向重建
        ReloadPage();
        return;
    }
    MuseChatViewDetach();  // 对话视图的控件随内容区一起清掉
    lv_obj_clean(s_ui.content);
    s_ui.scroll = nullptr;
    s_ui.pair_dynamic = nullptr;
    s_ui.empty_status = nullptr;
    s_ui.about_state = nullptr;
    s_ui.about_vm = nullptr;
    s_ui.keep_online = nullptr;
    s_ui.standby_brief = nullptr;
    s_ui.orient_value = nullptr;
    s_ui.standby_orient_value = nullptr;
    s_ui.carousel_value = nullptr;
    s_ui.status = s_ui.title_status;
    lv_label_set_text(s_ui.title, ViewTitle(view));
    lv_label_set_text(s_ui.title_status, s_status_text.c_str());
    // 看板自带刊头与底部状态行（含「历史 / 设置」），占满状态栏以下的全部区域
    const bool board = view == MuseView::Reader && target.kind == ReaderKind::Brief;
    const bool chat_full = view == MuseView::Chat && MuseChatViewFullscreen();  // 语音模式全屏
    const bool footer = (view == MuseView::Reader && !board) || (view == MuseView::Chat && !chat_full);
    lv_obj_set_flag(s_ui.title_row, LV_OBJ_FLAG_HIDDEN, board || chat_full);
    lv_obj_set_flag(s_ui.footer, LV_OBJ_FLAG_HIDDEN, !footer);
    SyncFooter(view);
    const lv_coord_t top = board || chat_full ? s_ui.status_bar_h : s_ui.content_top;
    s_ui.view_h = LV_VER_RES - top - (footer ? kFooterH : 0);
    lv_obj_set_pos(s_ui.content, 0, top);
    lv_obj_set_height(s_ui.content, s_ui.view_h);
    switch (view) {
        case MuseView::History:
            BuildHistory();
            break;
        case MuseView::Pairing:
            BuildPairing();
            break;
        case MuseView::About:
            if (s_about_restore) {
                BuildRestoreList();
            } else {
                BuildAbout();
            }
            break;
        case MuseView::Chat:
            MuseChatViewBuild(s_ui.content, LV_HOR_RES, s_ui.view_h);
            break;
        case MuseView::Reader:
        default:
            BuildReader(target);
            break;
    }
    // 标题行最右的「…」：只在看某个会话时出现，连接状态让到它左边
    const bool menu = view == MuseView::Chat && !chat_full && MuseChatViewHasMenu();
    lv_obj_set_flag(s_ui.title_menu, LV_OBJ_FLAG_HIDDEN, !menu);
    lv_obj_align(s_ui.title_status, LV_ALIGN_RIGHT_MID, menu ? -kPad - kTitleMenuW : -kPad, 0);
    s_seen_version = MuseInboxVersion();
    s_seen_brief_version = MuseBriefsVersion();
    SyncAutoOrient();
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=update_ui result=no_memory");
    ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
}

static bool InBoard() {
    return s_view == MuseView::Reader && s_shown_kind == ReaderKind::Brief && s_brief != nullptr;
}

// 正在看从历史里选中的某一条时，「返回」先回到默认内容（最新一期简报）；已经是默认内容则返回 false。
static bool BackToDefault() {
    if (s_current_id == 0) {
        return false;
    }
    s_current_id = 0;
    const ReaderTarget target = ResolveReader();
    const uint32_t message_id = target.message ? target.message->id : 0;
    const uint32_t brief_id = target.brief ? target.brief->id : 0;
    if (target.kind == s_shown_kind && message_id == s_shown_id && brief_id == s_shown_brief_id) {
        return false;  // 选中的本来就是默认那一条
    }
    RequestView(MuseView::Reader);
    return true;
}

// 阅读视图里的「返回」：看板的详情与分栏先回上一层，再回默认内容；都不是则返回 false（离开页面）
static bool ReaderBack() {
    return (InBoard() && BoardBack()) || BackToDefault();
}

static void OnBackClicked(lv_event_t*) {
    if (s_view == MuseView::About && s_about_restore) {
        s_about_restore = false;  // 恢复列表 → 设置
        RequestView(MuseView::About);
        return;
    }
    if (s_view == MuseView::Chat) {
        if (!MuseChatViewBack()) {
            ScreenNavigateBack();
        }
    } else if (s_view != MuseView::Reader) {
        RequestView(HomeView());
    } else if (!ReaderBack()) {
        if (HomeView() == MuseView::Chat) {
            RequestView(MuseView::Chat);
        } else {
            ScreenNavigateBack();
        }
    }
}

static void Poll() try {
    if (s_ui.screen == nullptr) {
        return;
    }
    SyncPowerHolds();  // 开关的开机读盘晚于进页面时，在这里补齐
    MuseChatSetForeground(!s_power_paused);  // 页面在前台时保持当前会话的订阅
    MuseChatViewPoll(s_view == MuseView::Chat);  // 对话视图的局部刷新；也取走调试通道的界面请求
    // 只持有联网需求不够：策略没停过网时它不会去恢复网络（开机拉网失败、蜂窝中途掉线）。这里限频主动拉一把。
    MuseServiceEnsureNetwork();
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
            // 选中刚到的这一条：是简报就进它的概览，普通消息就读全文
            s_current_id = arrival;
            s_board_mode = MuseBoardMode::Overview;
            s_board_section = s_board_item = s_board_page = 0;
            s_text_page = 0;
            ShowView(MuseView::Reader);
            return;
        }
    }
    // 方向与当前视图不符（重建请求被别的导航挤掉、返回被取消等）：再走一遍切视图，它会按需重建
    if (s_view != MuseView::Reader && DisplayUiGetOrient() != kDisplayUiPortrait) {
        ShowView(s_view);
        return;
    }
    switch (s_view) {
        case MuseView::Reader:
            if (ReaderOutdated() || DisplayUiGetOrient() != WantedOrient(MuseView::Reader, s_shown_kind)) {
                ShowView(MuseView::Reader);
            } else if (s_ui.empty_status != nullptr && EmptyStatusText(status.state) != s_empty_text) {
                s_empty_text = EmptyStatusText(status.state);
                lv_label_set_text(s_ui.empty_status, s_empty_text);
            } else {
                SyncAutoOrient();  // 「简报方向」的开机读盘晚于进页面时在这里补齐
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
        case MuseView::Chat:
            break;  // 已在轮询开头调用 MuseChatViewPoll
        case MuseView::About: {
            if (MuseStoreGetInfo().paired != s_about_paired) {
                ShowView(MuseView::About);  // 可用的操作变了（多出或少了「解除配对」），需要重建
                break;
            }
            if (status.state != s_about_state && s_ui.about_state != nullptr) {
                s_about_state = status.state;
                lv_label_set_text(s_ui.about_state, StateText(status));
            }
            const std::string vm = AboutMuseName(status);
            if (s_ui.about_vm != nullptr && s_about_vm != vm) {
                s_about_vm = vm;
                lv_label_set_text(s_ui.about_vm, s_about_vm.c_str());
            }
            if (s_ui.keep_online != nullptr &&
                lv_obj_has_state(s_ui.keep_online, LV_STATE_CHECKED) != MuseKeepOnlineEnabled()) {
                lv_obj_set_state(s_ui.keep_online, LV_STATE_CHECKED, MuseKeepOnlineEnabled());
            }
            if (s_ui.standby_brief != nullptr &&
                lv_obj_has_state(s_ui.standby_brief, LV_STATE_CHECKED) != StandbyMuse_Enabled()) {
                lv_obj_set_state(s_ui.standby_brief, LV_STATE_CHECKED, StandbyMuse_Enabled());
            }
            if (s_ui.orient_value != nullptr && s_about_orient != OrientText(MuseAppBriefOrientPref())) {
                s_about_orient = OrientText(MuseAppBriefOrientPref());
                lv_label_set_text(s_ui.orient_value, s_about_orient.c_str());
            }
            if (s_ui.standby_orient_value != nullptr &&
                s_about_standby_orient != OrientText(MuseStandbyOrientPref())) {
                s_about_standby_orient = OrientText(MuseStandbyOrientPref());
                lv_label_set_text(s_ui.standby_orient_value, s_about_standby_orient.c_str());
            }
            if (s_ui.carousel_value != nullptr && s_about_carousel != CarouselText(MuseCarouselMinutes())) {
                s_about_carousel = CarouselText(MuseCarouselMinutes());
                lv_label_set_text(s_ui.carousel_value, s_about_carousel.c_str());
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
        MuseChatViewLeave();  // 停录音、退出语音模式
        MuseChatSetForeground(false);
        s_power_paused = true;
        StopAutoOrient();  // 待机期间不采样、不旋转
        SyncPowerHolds();  // 进待机：归还联网与禁待机需求（电源键手动待机也走这里）
        if (s_view == MuseView::Pairing) {
            // 进待机前停掉蓝牙（配对任务自己也会发现待机并停止）；唤醒后轮询会重新发起配对
            MusePairCancel();
        }
    } else if (event == UiPagePowerEvent::ResumeApplications) {
        MuseSetPageForeground(s_ui.screen != nullptr);
        s_power_paused = false;
        SyncPowerHolds();
        // 待机页可能改过方向（经典样式固定竖屏）：还原成本页搭建时的方向
        if (s_ui.screen != nullptr && DisplayUiSetOrient(s_built_orient)) {
            if (auto* disp = LVAdapterDisplay::Instance()) {
                disp->RequestFullOnNextCommit();
            }
        }
        SyncAutoOrient();
        if (s_ui.screen != nullptr && s_view == MuseView::Chat) {
            RequestView(MuseView::Chat);  // 待机时对话视图放掉了控件：重搭
        }
    }
}

static void OnLeave() {
    if (s_view == MuseView::Pairing || s_pair_wanted) {
        s_pair_wanted = false;
        MusePairCancel();
    }
    StopAutoOrient();
    MuseSetPageForeground(false);
    MuseChatViewLeave();
    MuseChatSetForeground(false);
    s_ui = {};
    s_restore = {};
    s_brief.reset();
    s_status_text.clear();
    SyncPowerHolds();  // 页面已不在：归还全部电源需求
}

// 往前或往后翻一整页；翻不动返回 false
static bool PageBy(int delta) {
    if (s_view == MuseView::Chat) {
        return MuseChatViewPage(delta);
    }
    if (s_view == MuseView::Reader) {
        if (InBoard()) {
            return BoardStep(delta);
        }
        if (s_shown_kind != ReaderKind::Message) {
            return false;
        }
        const int page = s_text_page + delta;
        if (page < 0 || page >= s_text_pages) {
            return false;
        }
        s_text_page = page;
        RequestView(MuseView::Reader);
        return true;
    }
    return s_ui.scroll != nullptr && SettingsScrollPage(s_ui.scroll, delta);
}

static bool OnVkKey(const char* key) {
    if (std::strcmp(key, "vk_home") == 0) {
        if (s_view == MuseView::Chat) {
            return MuseChatViewBack();  // 对话 → 会话列表；已在会话列表交给默认的返回
        }
        // 看板的详情与分栏先回上一层，历史里选中的一条先回最新一期
        if (s_view == MuseView::Reader && ReaderBack()) {
            return true;
        }
        if (s_view != HomeView()) {
            RequestView(HomeView());
            return true;
        }
        return false;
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
    if (PageBy(prev ? -1 : 1) || next || s_view == MuseView::Chat) {
        return true;  // 对话里翻到头也算已消费，不离开页面
    }
    // 已在顶部再按上一页：子视图回到首页，阅读视图交给默认的返回
    if (s_view != MuseView::Reader) {
        RequestView(HomeView());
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
    return s_ui.screen != nullptr && (s_view == MuseView::Reader || s_view == MuseView::History ||
                                      (s_view == MuseView::Chat && !MuseChatViewInVoice()));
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
    // 对话 · 简报 · 消息 · 设置（简报 = 阅读视图的默认内容）
    const bool zh = std::strncmp(LangCurrent(), "zh", 2) == 0;
    const Item items[kFooterCells] = {{zh ? "对话" : "Chat", MuseView::Chat},
                                      {zh ? "简报" : "Briefs", MuseView::Reader},
                                      {zh ? "消息" : "Messages", MuseView::History},
                                      {LangString_MUSE_SETTINGS, MuseView::About}};
    const lv_coord_t cell_w = LV_HOR_RES / kFooterCells;
    for (int i = 0; i < kFooterCells; ++i) {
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
                const auto view = static_cast<MuseView>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
                if (view == MuseView::Reader) {
                    s_current_id = 0;  // 简报：最新一期
                }
                RequestView(view);
            },
            LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<uintptr_t>(items[i].view)));
        lv_obj_t* label = lv_label_create(cell);
        lv_label_set_text(label, items[i].text);
        lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_center(label);
        s_ui.footer_cells[i] = cell;
    }
    s_ui.footer = footer;
}

// 底栏里当前视图那一格反色
static void SyncFooter(MuseView view) {
    static constexpr MuseView kCells[kFooterCells] = {MuseView::Chat, MuseView::Reader, MuseView::History,
                                                      MuseView::About};
    for (int i = 0; i < kFooterCells; ++i) {
        lv_obj_t* cell = s_ui.footer_cells[i];
        if (cell == nullptr) {
            continue;
        }
        const bool current = kCells[i] == view;
        lv_obj_set_style_bg_color(cell, current ? UiColorForeground() : UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(cell, current ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        if (lv_obj_t* label = lv_obj_get_child(cell, 0)) {
            lv_obj_set_style_text_color(label, current ? UiColorBackground() : UiColorForeground(), 0);
            lv_obj_set_style_text_font(label, UiFont(current ? UiFontRole::Emphasis : UiFontRole::Body), 0);
        }
    }
}

bool MuseScreen::IsActive() {
    return s_ui.screen != nullptr;
}

void MuseScreen::OnTalkKey(bool pressed) {
    // 对话里按住即录语音便签；语音模式里按住说话、朗读时按下打断；其余视图长按进语音模式
    MuseChatViewTalkKey(pressed, s_ui.screen != nullptr && s_view == MuseView::Chat);
}

void MuseScreen::PrepareLeave() {
    if (s_ui.screen == nullptr) {
        return;
    }
    // 下一个页面一律按竖屏搭建：在它的工厂函数运行之前把方向还原
    StopAutoOrient();
    if (DisplayUiSetOrient(kDisplayUiPortrait)) {
        if (auto* disp = LVAdapterDisplay::Instance()) {
            disp->RequestFullOnNextCommit();
        }
    }
}

// 自动旋转的耗时记录：新页面建好后看刷新计数，记下上墨开始与完成（不碰界面对象，离页也安全）
static void WatchOrientPaint() {
    struct Watch {
        uint32_t base = 0;     // 建页前已提交的刷新数
        uint32_t target = 0;   // 新页面的那次提交
        int64_t until_us = 0;
    };
    static Watch s_watch;
    static lv_timer_t* s_timer = nullptr;
    s_watch.base = EpdGetStats().submitted;
    s_watch.target = 0;
    s_watch.until_us = esp_timer_get_time() + 8000000;
    if (s_timer != nullptr) {
        return;
    }
    s_timer = lv_timer_create(
        [](lv_timer_t* timer) {
            const EpdRefreshStats stats = EpdGetStats();
            bool finished = false;
            bool ok = false;
            if (s_watch.target == 0 && stats.submitted != s_watch.base) {
                s_watch.target = stats.submitted;
                Accelerometer_OrientTraceMark(AccelOrientStagePaint, 0);
            }
            if (s_watch.target != 0 && stats.completed - s_watch.target < 0x80000000u && !stats.busy) {
                Accelerometer_OrientTraceMark(AccelOrientStageDone, 0);
                finished = true;
                ok = true;
            } else if (esp_timer_get_time() > s_watch.until_us) {
                finished = true;
            }
            if (finished) {
                Accelerometer_OrientTraceEnd(ok);
                lv_timer_delete(timer);
                s_timer = nullptr;
            }
        },
        10, nullptr);
}

lv_obj_t* MuseScreen::Create() {
    // 方向切换引起的重建带着原来的视图状态；从别的页面进来则从默认状态开始
    const MuseRestore restore = s_restore;
    if (s_orient_trace_pending) {
        s_orient_trace_pending = false;
        Accelerometer_OrientTraceMark(AccelOrientStageRender, 0);
        WatchOrientPaint();
    }
    s_restore = {};
    StopAutoOrient();
    s_ui = {};
    s_view = restore.valid ? restore.view : HomeView();
    s_current_id = restore.valid ? restore.current_id : 0;
    s_board_mode = restore.valid ? restore.mode : MuseBoardMode::Overview;
    s_detail_from = restore.valid ? restore.detail_from : MuseBoardMode::Overview;
    s_board_section = restore.valid ? restore.section : 0;
    s_board_item = restore.valid ? restore.item : 0;
    s_board_page = restore.valid ? restore.page : 0;
    s_text_page = restore.valid ? restore.text_page : 0;
    if (!restore.valid) {
        s_shown_kind = ReaderKind::None;
        s_shown_id = 0;
        s_shown_brief_id = 0;
        s_brief.reset();
        s_auto_orient = MuseBriefLastOrient();
    }
    s_pair_wanted = false;
    s_status_text.clear();
    ScreenSetIsHome(false);
    MuseChatViewSetHost({[] { RequestView(MuseView::Chat); }, [] { RequestView(MuseView::Chat); }});

    // 先定方向再搭页面：后面的尺寸都取自当前逻辑分辨率（做法同阅读器）
    ReaderTarget target;
    if (s_view == MuseView::Reader) {
        target = ResolveReader();
    }
    s_built_orient = WantedOrient(s_view, target.kind);
    if (DisplayUiSetOrient(s_built_orient)) {
        if (auto* disp = LVAdapterDisplay::Instance()) {
            disp->RequestFullOnNextCommit();
        }
    }

    lv_obj_t* scr = lv_obj_create(nullptr);
    s_ui.screen = scr;
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(scr, UiFont(), 0);
    lv_obj_set_style_text_color(scr, UiColorForeground(), 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    const EpdStatusBar status_bar = ScreenCreateStatusBar(scr);
    s_ui.status_bar_h = status_bar.height;

    lv_obj_t* title_row = lv_obj_create(scr);
    s_ui.title_row = title_row;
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
    s_ui.title_status = lv_label_create(title_row);
    s_ui.status = s_ui.title_status;
    lv_obj_set_style_text_font(s_ui.title_status, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_width(s_ui.title_status, LV_HOR_RES / 2);
    lv_obj_set_height(s_ui.title_status, ScreenTextHeight(UiFont(UiFontRole::Caption)));
    lv_label_set_long_mode(s_ui.title_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_ui.title_status, LV_TEXT_ALIGN_RIGHT, 0);
    s_status_text = StatusText(MuseServiceGetStatus());
    lv_label_set_text(s_ui.title_status, s_status_text.c_str());
    lv_obj_align(s_ui.title_status, LV_ALIGN_RIGHT_MID, -kPad, 0);
    s_ui.title_menu = lv_label_create(title_row);
    lv_obj_set_style_text_font(s_ui.title_menu, UiFont(UiFontRole::TitleEmphasis), 0);
    lv_label_set_text(s_ui.title_menu, "…");
    lv_obj_set_style_text_align(s_ui.title_menu, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_size(s_ui.title_menu, kTitleMenuW, kTitleH);
    lv_obj_align(s_ui.title_menu, LV_ALIGN_RIGHT_MID, -UiSx(4), 0);
    lv_obj_add_flag(s_ui.title_menu, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_ui.title_menu, LV_OBJ_FLAG_HIDDEN);
    HapticAttachClick(s_ui.title_menu);
    lv_obj_add_event_cb(
        s_ui.title_menu, [](lv_event_t*) { MuseChatViewMenu(); }, LV_EVENT_CLICKED, nullptr);

    s_ui.content_top = status_bar.height + kTitleH;
    s_ui.content_h = LV_VER_RES - s_ui.content_top;
    s_ui.content = lv_obj_create(scr);
    lv_obj_remove_style_all(s_ui.content);
    lv_obj_set_size(s_ui.content, LV_HOR_RES, s_ui.content_h - kFooterH);
    lv_obj_set_pos(s_ui.content, 0, s_ui.content_top);
    lv_obj_clear_flag(s_ui.content, LV_OBJ_FLAG_SCROLLABLE);

    CreateFooter(scr);
    // 进入页面时已有的推送不算「新到达」
    if (!restore.valid) {
        s_seen_arrival = MuseInboxLatestArrivalId();
    }
    MuseSetPageForeground(true);
    // 待机期间重建页面（例如换语言）时不抢在唤醒之前申请
    s_power_paused = StandbyPresentation::IsActive();
    SyncPowerHolds();
    ShowView(s_view);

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
