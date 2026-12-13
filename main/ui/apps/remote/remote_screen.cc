// 「Mac 遥控器」页面（页面名 remote）。三个视图共用一个屏幕，切视图 / 转方向时整页重建：
//   - 遥控视图（固定竖屏）：连接状态与主机名、配对新设备、按键预设、上一页 / 下一页大按钮、黑屏、
//     开始 / 退出放映、本地计时与倒计时、触控板。
//   - 副屏「缩略图」视图：页码、计时、下一页缩略图（主体）、当前页小图、演讲者备注、翻页按钮。
//   - 副屏「口播稿」视图：大字口播稿（点下半屏 / 上滑翻屏），底部「下一页：标题」与翻页按钮。
// 副屏视图横屏优先，按重力自动转向（做法同 Muse 看板）；内容来自 Mac 伴侣程序（business/remote 收齐后发布快照，
// 本页 200 ms 轮询一次序号，只更新变化的控件，墨水屏只刷变化区域）。
//
// 墨水屏约束：按钮没有按下态样式（只振动反馈），触控板拖动只发 HID 位移、不改任何控件，计时标签
// 平时 30 秒才重画一次（最后一分钟 5 秒一次）。
#include "ui/apps/remote/remote_screen.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <esp_log.h>
#include <esp_timer.h>
#include "assets/lang_remote.h"
#include "boards/common/sensor/sc7a20h/accelerometer.h"
#include "business/remote/remote_service.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/adapter/lv_adapter_display.h"
#include "ui/common/drawing/display_orient.h"
#include "ui/common/drawing/font/font_awesome.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/rendering/epd_content_policy.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/screen_gesture.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_text.h"

LV_FONT_DECLARE(font_awesome_30_1);

static constexpr const char* kTag = "RemoteUi";
static constexpr const char* kScreenId = "remote";
static constexpr lv_coord_t kPad = UiSx(14);
static constexpr lv_coord_t kGap = UiSy(10);
static constexpr lv_coord_t kStroke = 2;
static constexpr lv_coord_t kRadius = UiSx(14);
static constexpr lv_coord_t kTitleH = UiSy(56);
static constexpr lv_coord_t kHeadH = UiSy(52);
static constexpr uint32_t kPollMs = 200;
static constexpr int64_t kTimerSlowUs = 30LL * 1000 * 1000;  // 计时标签平时 30 秒重画一次
static constexpr int64_t kTimerFastUs = 5LL * 1000 * 1000;   // 最后一分钟 5 秒一次
static constexpr int64_t kTapMaxUs = 350 * 1000;
static constexpr int kCountdownPresetsMin[] = {0, 10, 15, 20, 30, 45, 60};
static constexpr int kUnknownOrient = -2;
static constexpr uint32_t kOrientTickMs = 100;
static constexpr int64_t kOrientStableUs = 400000;

// 本文件私有的类型放匿名命名空间：别的页面也有同名的 struct Ui，LTO 下会触发 ODR 冲突
namespace {

enum class View : uint8_t { Remote, Slides, Script };

struct Ui {
    lv_obj_t* screen = nullptr;
    lv_coord_t top = 0;
    lv_coord_t head_h = 0;  // 副屏头部高度（竖屏两行）
    // 遥控视图
    lv_obj_t* status_main = nullptr;
    lv_obj_t* status_sub = nullptr;
    lv_obj_t* presets[static_cast<int>(remote::Preset::kCount)] = {};
    // 计时（两个视图都有）
    lv_obj_t* timer_box = nullptr;
    lv_obj_t* timer_label = nullptr;
    lv_obj_t* countdown_label = nullptr;
    // 副屏
    lv_obj_t* page_label = nullptr;
    lv_obj_t* head_next = nullptr;    // 头部「下一页：标题」
    lv_obj_t* footer_next = nullptr;  // 口播稿底部「下一页：标题」
    lv_obj_t* next_img = nullptr;
    lv_obj_t* next_empty = nullptr;
    lv_obj_t* cur_img = nullptr;
    lv_obj_t* cur_empty = nullptr;
    lv_obj_t* text_view = nullptr;    // 备注 / 口播稿的分页视口
    lv_obj_t* text_label = nullptr;
};

// 一块位图显示位：两份描述符轮换，换图时指针一定变化，避免 LVGL 按同一个 src 认为没变
struct ImageSlot {
    lv_image_dsc_t dsc[2] = {};
    std::shared_ptr<const remote::Bitmap> hold[2];
    int active = 0;
};

}  // namespace

static Ui s_ui;
static UiPageLifecycle s_page;
static View s_view = View::Remote;
static bool s_mode_user_chosen = false;  // 用户手动切过缩略图 / 口播稿：不再按有无口播稿自动切
static bool s_auto_presented = false;     // 本次伴侣程序连接已自动切到过副屏
static bool s_power_paused = false;
static bool s_rebuilding = false;         // 由本页自己发起的整页重建（切视图 / 转方向）
static bool s_reload_pending = false;     // 重建已排队：旧控件还在，暂停轮询更新
static int64_t s_reload_at_us = 0;
static int s_built_orient = kDisplayUiPortrait;
static int s_presenter_orient = kDisplayUiLandLeft;  // 副屏方向：横屏优先，重力自动转
static std::optional<PowerNeedHold> s_awake;

// 状态与内容的已显示序号
static uint32_t s_shown_status_seq = UINT32_MAX;
static uint32_t s_shown_state_seq = UINT32_MAX;
static uint32_t s_shown_cur_seq = UINT32_MAX;
static uint32_t s_shown_next_seq = UINT32_MAX;
static uint32_t s_timer_state_seq = UINT32_MAX;  // 计时器已经看过的 STATE 序号
static bool s_shown_companion = false;
static int s_shown_slide = -1;
static std::string s_shown_text;
static ImageSlot s_next_slot;
static ImageSlot s_cur_slot;

// 计时：页面关掉再进来也接着走（演讲中误退出不丢）
static remote::TalkTimer s_timer;
static bool s_last_playing = false;
static int64_t s_last_started_at = 0;
static int s_applied_countdown = -1;
static int64_t s_timer_drawn_us = 0;
static std::string s_timer_text;
static bool s_timer_inverted = false;
static lv_timer_t* s_tick = nullptr;

// 触控板
static int s_pad_travel = 0;
static int64_t s_pad_down_us = 0;

// 自动转向
static lv_timer_t* s_orient_timer = nullptr;
static int s_orient_candidate = kUnknownOrient;
static int64_t s_orient_candidate_since_us = 0;

static void ReloadPage();
static void SwitchView(View view);
static void UpdateTimerLabel(bool force);

// ---- 小工具 -----------------------------------------------------------------------

static lv_obj_t* Box(lv_obj_t* parent, lv_coord_t w, lv_coord_t h) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_GESTURE_BUBBLE);
    return obj;
}

static lv_obj_t* Label(lv_obj_t* parent, const char* text, const lv_font_t* font) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_label_set_text(label, text);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}

// 单行、超长省略的定宽标签
static lv_obj_t* LineLabel(lv_obj_t* parent, const lv_font_t* font, lv_coord_t width) {
    lv_obj_t* label = Label(parent, "", font);
    lv_obj_set_width(label, width);
    lv_obj_set_height(label, ScreenTextHeight(font));
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    return label;
}

static void SetText(lv_obj_t* label, const std::string& text) {
    if (label != nullptr && text != lv_label_get_text(label)) {
        lv_label_set_text(label, text.c_str());
    }
}

static void StyleFrame(lv_obj_t* obj, lv_coord_t radius, bool filled = false) {
    lv_obj_set_style_bg_color(obj, filled ? UiColorForeground() : UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(obj, UiColorForeground(), 0);
    lv_obj_set_style_border_width(obj, kStroke, 0);
    lv_obj_set_style_radius(obj, radius, 0);
}

static void MakeClickable(lv_obj_t* obj, lv_event_cb_t callback, void* user_data = nullptr) {
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    HapticAttachClick(obj);
    lv_obj_add_event_cb(obj, callback, LV_EVENT_CLICKED, user_data);
}

static void* IntArg(int value) {
    return reinterpret_cast<void*>(static_cast<intptr_t>(value));
}

static int ArgInt(lv_event_t* event) {
    return static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(event)));
}

// 线框按钮：可带左 / 右字体图标；返回按钮，文字标签可从 out_label 取
static lv_obj_t* Button(lv_obj_t* parent, const char* text, lv_coord_t w, lv_coord_t h, lv_event_cb_t callback,
                        void* user_data, const lv_font_t* font, const char* left_glyph = nullptr,
                        const char* right_glyph = nullptr, lv_obj_t** out_label = nullptr) {
    lv_obj_t* button = Box(parent, w, h);
    StyleFrame(button, kRadius);
    MakeClickable(button, callback, user_data);
    lv_obj_t* row = Box(button, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, UiSx(10), 0);
    if (left_glyph != nullptr) {
        Label(row, left_glyph, &font_awesome_30_1);
    }
    lv_obj_t* label = Label(row, text, font);
    if (right_glyph != nullptr) {
        Label(row, right_glyph, &font_awesome_30_1);
    }
    lv_obj_center(row);
    if (out_label != nullptr) {
        *out_label = label;
    }
    return button;
}

static void SetFilled(lv_obj_t* button, bool filled) {
    if (button == nullptr) {
        return;
    }
    const lv_color_t bg = filled ? UiColorForeground() : UiColorBackground();
    const lv_color_t fg = filled ? UiColorBackground() : UiColorForeground();
    if (lv_color_eq(lv_obj_get_style_bg_color(button, LV_PART_MAIN), bg)) {
        return;
    }
    lv_obj_set_style_bg_color(button, bg, 0);
    // 按钮里一层行容器，行里是标签
    for (uint32_t i = 0; i < lv_obj_get_child_count(button); ++i) {
        lv_obj_t* row = lv_obj_get_child(button, static_cast<int32_t>(i));
        for (uint32_t k = 0; k < lv_obj_get_child_count(row); ++k) {
            lv_obj_set_style_text_color(lv_obj_get_child(row, static_cast<int32_t>(k)), fg, 0);
        }
        lv_obj_set_style_text_color(row, fg, 0);
    }
}

// ---- 电源与转向 -----------------------------------------------------------------------

static void SyncPower() {
    const bool foreground = s_ui.screen != nullptr && !s_power_paused;
    // 遥控器页面期间不因无操作进待机；离开页面或手动待机时归还
    if (foreground && !s_awake) {
        s_awake.emplace(PowerNeed::StandbyInhibit);
    } else if (!foreground) {
        s_awake.reset();
    }
    RemoteServiceSetActive(foreground);
}

static void StopAutoOrient() {
    if (s_orient_timer != nullptr) {
        lv_timer_delete(s_orient_timer);
        s_orient_timer = nullptr;
        Accelerometer_SetReadingTracking(false, false);
    }
    s_orient_candidate = kUnknownOrient;
}

static void OnOrientTick(lv_timer_t*) {
    if (s_ui.screen == nullptr || lv_screen_active() != s_ui.screen || s_power_paused ||
        StandbyPresentation::IsActive() || s_view == View::Remote) {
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
    s_presenter_orient = orient;
    ReloadPage();
}

static void SyncAutoOrient() {
    const bool wanted = s_ui.screen != nullptr && !s_power_paused && s_view != View::Remote && Accelerometer_Ok();
    if (!wanted) {
        StopAutoOrient();
        return;
    }
    if (s_orient_timer == nullptr) {
        s_orient_candidate = kUnknownOrient;
        s_orient_timer = lv_timer_create(OnOrientTick, kOrientTickMs, nullptr);
    }
}

// 切视图 / 转方向：整页重建（由导航队列执行，这里立即返回）
static void ReloadPage() {
    StopAutoOrient();
    s_rebuilding = true;
    s_reload_pending = true;
    s_reload_at_us = esp_timer_get_time();
    ScreenNavigateReplace(RemoteScreen::Create);
}

static void SwitchView(View view) {
    if (view == s_view) {
        return;
    }
    s_view = view;
    ReloadPage();
}

// ---- 计时 -----------------------------------------------------------------------

static int EffectiveCountdown(const RemotePresenterSnapshot& snap) {
    const int pref = RemoteServiceGetCountdownPref();
    if (pref > 0) {
        return pref;  // 设备本地设置优先
    }
    return snap.state ? snap.state->countdown_s : 0;
}

// Mac 给的 started_at（Unix 秒）换算成单调时钟；本机时间不可信或差得离谱时返回 0
static int64_t MonotonicFromUnix(int64_t started_at) {
    const std::time_t now = std::time(nullptr);
    if (started_at <= 0 || now < 1700000000) {
        return 0;
    }
    const int64_t ago = static_cast<int64_t>(now) - started_at;
    if (ago < 0 || ago > 24 * 3600) {
        return 0;
    }
    return std::max<int64_t>(1, esp_timer_get_time() - ago * 1000000);
}

static void SyncTimerWithState(const RemotePresenterSnapshot& snap) {
    const int64_t now = esp_timer_get_time();
    const int countdown = EffectiveCountdown(snap);
    bool changed = false;
    if (countdown != s_applied_countdown) {
        s_applied_countdown = countdown;
        s_timer.SetCountdown(countdown, now);
        changed = true;
    }
    if (snap.state_seq != s_timer_state_seq && snap.state) {
        s_timer_state_seq = snap.state_seq;
        const auto& state = *snap.state;
        if (state.started_at > 0 && state.started_at != s_last_started_at) {
            // Mac 告知了开始放映的时刻：以它为准（中途接手时已经过去的提醒不补）
            const int64_t start = MonotonicFromUnix(state.started_at);
            if (start != 0) {
                s_timer.StartAt(start, now);
                changed = true;
            }
        } else if (state.playing && !s_last_playing && !s_timer.Ticking()) {
            s_timer.Start(now);  // 进入放映时起算
            changed = true;
        }
        s_last_started_at = state.started_at;
        s_last_playing = state.playing;
    }
    if (changed) {
        UpdateTimerLabel(true);
    }
}

static std::string CountdownText(const RemotePresenterSnapshot& snap) {
    char text[64];
    const int pref = RemoteServiceGetCountdownPref();
    const int mac = snap.state ? snap.state->countdown_s : 0;
    if (pref > 0) {
        std::snprintf(text, sizeof(text), LangString_REMOTE_COUNTDOWN_FMT, pref / 60);
    } else if (mac > 0) {
        std::snprintf(text, sizeof(text), LangString_REMOTE_COUNTDOWN_MAC_FMT, (mac + 59) / 60);
    } else {
        return LangString_REMOTE_COUNTDOWN_OFF;
    }
    return text;
}

static void UpdateTimerLabel(bool force) {
    if (s_ui.timer_label == nullptr) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    const bool overtime = s_timer.Overtime(now);
    const int remaining = s_timer.RemainingS(now);
    const bool last_minute = s_timer.Ticking() && s_timer.Countdown() > 0 && remaining >= 0 && remaining <= 60;
    const int64_t period = last_minute ? kTimerFastUs : kTimerSlowUs;
    if (!force && overtime == s_timer_inverted && now - s_timer_drawn_us < period) {
        return;
    }
    s_timer_drawn_us = now;
    const std::string text = s_timer.Text(now);
    if (text != s_timer_text) {
        s_timer_text = text;
        lv_label_set_text(s_ui.timer_label, text.c_str());
    }
    if (overtime != s_timer_inverted || force) {
        // 超时：计时反显
        s_timer_inverted = overtime;
        lv_obj_set_style_bg_color(s_ui.timer_box, overtime ? UiColorForeground() : UiColorBackground(), 0);
        lv_obj_set_style_text_color(s_ui.timer_label, overtime ? UiColorBackground() : UiColorForeground(), 0);
    }
}

static void UpdateCountdownLabel() {
    if (s_ui.countdown_label != nullptr) {
        SetText(s_ui.countdown_label, CountdownText(RemoteServiceGetPresenter()));
    }
}

static void OnTick(lv_timer_t*) {
    if (s_ui.screen == nullptr || s_power_paused) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    switch (s_timer.Poll(now)) {
        case remote::TalkTimer::kAlertFiveMin:
            RemoteServiceVibrate(1, 400);
            break;
        case remote::TalkTimer::kAlertOneMin:
            RemoteServiceVibrate(2, 400);
            break;
        case remote::TalkTimer::kAlertOvertime:
            RemoteServiceVibrate(3, 700);
            UpdateTimerLabel(true);
            break;
        default:
            break;
    }
    UpdateTimerLabel(false);
}

// 点计时：没在走就开始（从零），在走就停住；「重置」清零
static void OnTimerClicked(lv_event_t*) {
    const int64_t now = esp_timer_get_time();
    if (s_timer.Ticking()) {
        s_timer.Stop(now);
    } else {
        s_timer.Start(now);
    }
    UpdateTimerLabel(true);
}

static void OnTimerReset(lv_event_t*) {
    s_timer.Reset();
    UpdateTimerLabel(true);
}

static void OnCountdownClicked(lv_event_t*) {
    const int current = RemoteServiceGetCountdownPref() / 60;
    size_t index = 0;
    for (size_t i = 0; i < sizeof(kCountdownPresetsMin) / sizeof(kCountdownPresetsMin[0]); ++i) {
        if (kCountdownPresetsMin[i] == current) {
            index = i;
            break;
        }
    }
    const size_t count = sizeof(kCountdownPresetsMin) / sizeof(kCountdownPresetsMin[0]);
    RemoteServiceSetCountdownPref(kCountdownPresetsMin[(index + 1) % count] * 60);
    const RemotePresenterSnapshot snap = RemoteServiceGetPresenter();
    SyncTimerWithState(snap);
    UpdateCountdownLabel();
    UpdateTimerLabel(true);
}

// 计时块：[计时 mm:ss] [倒计时 N 分] [重置]，宽度按给定总宽分配
static void BuildTimerRow(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, bool compact) {
    const lv_coord_t reset_w = compact ? 0 : UiSx(80);
    const lv_coord_t countdown_w = compact ? UiSx(150) : UiSx(170);
    const lv_coord_t timer_w = w - countdown_w - (compact ? 0 : reset_w + kGap) - kGap;
    s_ui.timer_box = Box(parent, timer_w, h);
    lv_obj_set_pos(s_ui.timer_box, x, y);
    StyleFrame(s_ui.timer_box, kRadius);
    MakeClickable(s_ui.timer_box, OnTimerClicked);
    s_ui.timer_label = Label(s_ui.timer_box, "--:--", UiFont(UiFontRole::LargeEmphasis));
    lv_obj_center(s_ui.timer_label);
    s_timer_text = "--:--";
    s_timer_inverted = false;

    lv_obj_t* countdown = Button(parent, "", countdown_w, h, OnCountdownClicked, nullptr,
                                 UiFont(UiFontRole::Caption), nullptr, nullptr, &s_ui.countdown_label);
    lv_obj_set_pos(countdown, x + timer_w + kGap, y);
    if (!compact) {
        lv_obj_t* reset = Button(parent, LangString_REMOTE_RESET, reset_w, h, OnTimerReset, nullptr,
                                 UiFont(UiFontRole::Caption));
        lv_obj_set_pos(reset, x + w - reset_w, y);
    }
    UpdateCountdownLabel();
    UpdateTimerLabel(true);
}

// ---- 按键 -----------------------------------------------------------------------

static void SendAction(remote::Action action) {
    if (!RemoteServiceSendAction(action)) {
        ScreenShowToast(LangString_REMOTE_NOT_CONNECTED);
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (action == remote::Action::Start && !s_timer.Ticking()) {
        s_timer.Start(now);
        UpdateTimerLabel(true);
    } else if (action == remote::Action::Stop && s_timer.Ticking()) {
        s_timer.Stop(now);
        UpdateTimerLabel(true);
    }
}

static void OnActionClicked(lv_event_t* event) {
    SendAction(static_cast<remote::Action>(ArgInt(event)));
}

static bool OnPageKey(const char* key, bool long_press) {
    if (!long_press) {
        SendAction(std::strcmp(key, "vk_next") == 0 ? remote::Action::Next : remote::Action::Prev);
    }
    return true;
}

static bool OnVkKey(const char* key) {
    if (std::strcmp(key, "vk_home") == 0) {
        if (s_view != View::Remote) {
            SwitchView(View::Remote);  // 副屏的返回先回遥控视图
            return true;
        }
        return false;  // 系统返回
    }
    if (std::strcmp(key, "vk_next") == 0 || std::strcmp(key, "vk_prev") == 0) {
        return OnPageKey(key, false);
    }
    return false;
}

static bool VolumeKeysTurnPages() {
    return s_ui.screen != nullptr;  // 页面期间音量键翻页（音量上 = 上一页，音量下 = 下一页）
}

// ---- 遥控视图 ---------------------------------------------------------------------

static std::string StatusMainText(const RemoteStatus& status) {
    char text[160];
    switch (status.state) {
        case RemoteLinkState::Off:
            return LangString_REMOTE_STATE_OFF;
        case RemoteLinkState::Starting:
            return LangString_REMOTE_STATE_STARTING;
        case RemoteLinkState::Advertising:
            return LangString_REMOTE_STATE_ADVERTISING;
        case RemoteLinkState::Pairing:
            return LangString_REMOTE_STATE_PAIRING;
        case RemoteLinkState::Connected:
            return LangString_REMOTE_STATE_CONNECTED;
        case RemoteLinkState::Ready:
            std::snprintf(text, sizeof(text), LangString_REMOTE_STATE_READY_FMT,
                          status.host_name.empty() ? LangString_REMOTE_HOST_UNKNOWN : status.host_name.c_str());
            return text;
        case RemoteLinkState::Suspended:
            return LangString_REMOTE_STATE_SUSPENDED;
        case RemoteLinkState::Error:
        default:
            return LangString_REMOTE_STATE_ERROR;
    }
}

static std::string StatusSubText(const RemoteStatus& status) {
    char text[160];
    if (status.state != RemoteLinkState::Ready && !status.host_name.empty()) {
        std::snprintf(text, sizeof(text), LangString_REMOTE_LAST_HOST_FMT, status.host_name.c_str());
        return text;
    }
    if (status.bonded > 0) {
        std::snprintf(text, sizeof(text), LangString_REMOTE_BONDS_FMT, status.bonded);
        return text;
    }
    return status.state == RemoteLinkState::Off || status.state == RemoteLinkState::Starting
               ? std::string()
               : std::string(LangString_REMOTE_NO_BOND);
}

static void UpdatePresetButtons() {
    const remote::Preset preset = RemoteServiceGetPreset();
    for (int i = 0; i < static_cast<int>(remote::Preset::kCount); ++i) {
        SetFilled(s_ui.presets[i], static_cast<int>(preset) == i);
    }
}

static void OnPresetClicked(lv_event_t* event) {
    RemoteServiceSetPreset(remote::PresetFromInt(ArgInt(event)));
    UpdatePresetButtons();
}

static void OnPairClicked(lv_event_t*) {
    RemoteServiceStartPairing();
    ScreenShowToast(LangString_REMOTE_PAIRING_STARTED);
}

// 长按「配对新设备」：清除全部配对
static void OnPairLongPressed(lv_event_t*) {
    RemoteServiceForgetAll();
    ScreenShowToast(LangString_REMOTE_FORGOT);
}

static void OnBackClicked(lv_event_t*) {
    if (s_view != View::Remote) {
        SwitchView(View::Remote);
    } else {
        ScreenNavigateBack();
    }
}

static void OnPresenterClicked(lv_event_t*) {
    const RemotePresenterSnapshot snap = RemoteServiceGetPresenter();
    SwitchView(snap.state && !snap.state->script.empty() ? View::Script : View::Slides);
}

// 触控板：拖动发相对位移，轻点 = 左键单击。整个过程不改控件，墨水屏不重画。
static void OnPadEvent(lv_event_t* event) {
    const lv_event_code_t code = lv_event_get_code(event);
    lv_indev_t* indev = lv_indev_active();
    if (code == LV_EVENT_PRESSED) {
        s_pad_travel = 0;
        s_pad_down_us = esp_timer_get_time();
    } else if (code == LV_EVENT_PRESSING && indev != nullptr) {
        lv_point_t vect;
        lv_indev_get_vect(indev, &vect);
        if (vect.x != 0 || vect.y != 0) {
            s_pad_travel += std::abs(vect.x) + std::abs(vect.y);
            RemoteServiceMouseMove(remote::AccelerateDelta(vect.x), remote::AccelerateDelta(vect.y));
        }
    } else if (code == LV_EVENT_RELEASED) {
        if (s_pad_travel < UiSx(12) && esp_timer_get_time() - s_pad_down_us < kTapMaxUs) {
            if (!RemoteServiceMouseClick()) {
                ScreenShowToast(LangString_REMOTE_NOT_CONNECTED);
            }
        }
    }
}

static void BuildRemoteView(lv_obj_t* scr) {
    const lv_coord_t W = LV_HOR_RES;
    const lv_coord_t H = LV_VER_RES;
    const lv_coord_t inner = W - 2 * kPad;

    // 标题行：返回、标题、「副屏」
    lv_obj_t* title_row = Box(scr, W, kTitleH);
    lv_obj_set_pos(title_row, 0, s_ui.top);
    lv_obj_t* back = SettingsCreateBackButton(title_row, OnBackClicked);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, UiSx(4), 0);
    lv_obj_t* title = Label(title_row, LangString_REMOTE_TITLE, UiFont(UiFontRole::TitleEmphasis));
    lv_obj_align_to(title, back, LV_ALIGN_OUT_RIGHT_MID, UiSx(6), 0);
    lv_obj_t* presenter = Button(title_row, LangString_REMOTE_PRESENTER, UiSx(120), UiSy(42), OnPresenterClicked,
                                 nullptr, UiFont(UiFontRole::Body), nullptr, FONT_AWESOME_ANGLE_RIGHT);
    lv_obj_align(presenter, LV_ALIGN_RIGHT_MID, -kPad, 0);
    lv_coord_t y = s_ui.top + kTitleH + kGap / 2;

    // 连接状态卡片 + 配对新设备
    const lv_coord_t status_h = UiSy(84);
    lv_obj_t* card = Box(scr, inner, status_h);
    lv_obj_set_pos(card, kPad, y);
    StyleFrame(card, kRadius);
    const lv_coord_t pair_w = UiSx(140);
    lv_obj_t* pair = Button(card, LangString_REMOTE_PAIR_NEW, pair_w, status_h - UiSy(24), OnPairClicked, nullptr,
                            UiFont(UiFontRole::Caption));
    lv_obj_add_event_cb(pair, OnPairLongPressed, LV_EVENT_LONG_PRESSED, nullptr);
    lv_obj_align(pair, LV_ALIGN_RIGHT_MID, -UiSx(8), 0);
    const lv_coord_t text_w = inner - pair_w - UiSx(36);
    s_ui.status_main = LineLabel(card, UiFont(UiFontRole::Body), text_w);
    lv_obj_align(s_ui.status_main, LV_ALIGN_TOP_LEFT, UiSx(12), UiSy(10));
    s_ui.status_sub = LineLabel(card, UiFont(UiFontRole::Caption), text_w);
    lv_obj_align(s_ui.status_sub, LV_ALIGN_BOTTOM_LEFT, UiSx(12), -UiSy(10));
    y += status_h + kGap;

    // 按键预设
    const lv_coord_t preset_h = UiSy(46);
    const int preset_count = static_cast<int>(remote::Preset::kCount);
    const lv_coord_t preset_w = (inner - (preset_count - 1) * kGap) / preset_count;
    for (int i = 0; i < preset_count; ++i) {
        s_ui.presets[i] = Button(scr, remote::PresetName(static_cast<remote::Preset>(i)), preset_w, preset_h,
                                 OnPresetClicked, IntArg(i), UiFont(UiFontRole::Body));
        lv_obj_set_pos(s_ui.presets[i], kPad + i * (preset_w + kGap), y);
    }
    UpdatePresetButtons();
    y += preset_h + kGap;

    // 上一页 / 下一页（下一页更大）
    const lv_coord_t big_h = UiSy(150);
    const lv_coord_t prev_w = (inner - kGap) * 2 / 5;
    lv_obj_t* prev = Button(scr, LangString_REMOTE_PREV, prev_w, big_h, OnActionClicked,
                            IntArg(static_cast<int>(remote::Action::Prev)), UiFont(UiFontRole::LargeEmphasis),
                            FONT_AWESOME_ANGLE_LEFT);
    lv_obj_set_pos(prev, kPad, y);
    lv_obj_t* next = Button(scr, LangString_REMOTE_NEXT, inner - prev_w - kGap, big_h, OnActionClicked,
                            IntArg(static_cast<int>(remote::Action::Next)), UiFont(UiFontRole::LargeEmphasis),
                            nullptr, FONT_AWESOME_ANGLE_RIGHT);
    lv_obj_set_style_border_width(next, kStroke * 2, 0);
    lv_obj_set_pos(next, kPad + prev_w + kGap, y);
    y += big_h + kGap;

    // 黑屏 / 开始放映 / 退出放映
    const lv_coord_t small_h = UiSy(52);
    const remote::Action small_actions[] = {remote::Action::Black, remote::Action::Start, remote::Action::Stop};
    const char* small_texts[] = {LangString_REMOTE_BLACK, LangString_REMOTE_START, LangString_REMOTE_STOP};
    const lv_coord_t small_w = (inner - 2 * kGap) / 3;
    for (int i = 0; i < 3; ++i) {
        lv_obj_t* button = Button(scr, small_texts[i], small_w, small_h, OnActionClicked,
                                  IntArg(static_cast<int>(small_actions[i])), UiFont(UiFontRole::Body));
        lv_obj_set_pos(button, kPad + i * (small_w + kGap), y);
    }
    y += small_h + kGap;

    // 计时
    BuildTimerRow(scr, kPad, y, inner, small_h, false);
    y += small_h + kGap;

    // 触控板：占满剩余高度
    const lv_coord_t pad_h = std::max<lv_coord_t>(UiSy(120), H - y - kPad);
    lv_obj_t* pad = Box(scr, inner, pad_h);
    lv_obj_set_pos(pad, kPad, y);
    lv_obj_set_style_border_color(pad, UiColorForeground(), 0);
    lv_obj_set_style_border_width(pad, kStroke, 0);
    lv_obj_set_style_radius(pad, kRadius, 0);
    lv_obj_add_flag(pad, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(pad, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_clear_flag(pad, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_clear_flag(pad, LV_OBJ_FLAG_GESTURE_BUBBLE);
    // 横向拖动不触发全局翻页手势，纵向拖动不拉出快捷面板
    lv_obj_add_flag(pad, kTouchUiOwnsHorizontalDrag);
    lv_obj_add_flag(pad, kTouchUiPagedVerticalDrag);
    lv_obj_add_event_cb(pad, OnPadEvent, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(pad, OnPadEvent, LV_EVENT_PRESSING, nullptr);
    lv_obj_add_event_cb(pad, OnPadEvent, LV_EVENT_RELEASED, nullptr);
    lv_obj_t* hint = Label(pad, LangString_REMOTE_TOUCHPAD_HINT, UiFont(UiFontRole::Caption));
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(hint);
}

static void UpdateRemoteStatus(const RemoteStatus& status) {
    SetText(s_ui.status_main, StatusMainText(status));
    SetText(s_ui.status_sub, StatusSubText(status));
}

// ---- 副屏视图 ---------------------------------------------------------------------

static void SetBitmap(ImageSlot& slot, lv_obj_t* image, lv_obj_t* empty,
                      const std::shared_ptr<const remote::Bitmap>& bitmap) {
    if (image == nullptr) {
        return;
    }
    const bool has = bitmap && bitmap->width > 0 && bitmap->height > 0 && !bitmap->l8.empty();
    if (!has) {
        lv_obj_add_flag(image, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(empty, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const int index = 1 - slot.active;
    lv_image_cache_drop(&slot.dsc[index]);
    slot.hold[index] = bitmap;
    lv_image_dsc_t& dsc = slot.dsc[index];
    dsc = {};
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = LV_COLOR_FORMAT_L8;
    dsc.header.w = bitmap->width;
    dsc.header.h = bitmap->height;
    dsc.header.stride = bitmap->width;
    dsc.data_size = static_cast<uint32_t>(bitmap->l8.size());
    dsc.data = bitmap->l8.data();
    lv_image_set_src(image, &dsc);
    lv_obj_center(image);
    // 旧图不再显示：释放它的缓存与位图
    lv_image_cache_drop(&slot.dsc[slot.active]);
    slot.hold[slot.active].reset();
    slot.active = index;
    lv_obj_clear_flag(image, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(empty, LV_OBJ_FLAG_HIDDEN);
}

static void ReleaseImages() {
    for (ImageSlot* slot : {&s_next_slot, &s_cur_slot}) {
        for (int i = 0; i < 2; ++i) {
            lv_image_cache_drop(&slot->dsc[i]);
            slot->dsc[i] = {};
            slot->hold[i].reset();
        }
    }
}

// 图像框：线框 + 居中的图 + 「无预览」占位
static lv_obj_t* ImageFrame(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h,
                            lv_obj_t** image, lv_obj_t** empty) {
    lv_obj_t* frame = Box(parent, w + 2 * kStroke, h + 2 * kStroke);
    lv_obj_set_pos(frame, x, y);
    StyleFrame(frame, 0);
    *image = lv_image_create(frame);
    lv_obj_clear_flag(*image, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(*image, LV_OBJ_FLAG_HIDDEN);
    EpdSetContentRole(*image, EpdContentRole::Monochrome);
    *empty = Label(frame, LangString_REMOTE_NO_IMAGE, UiFont(UiFontRole::Caption));
    lv_obj_center(*empty);
    return frame;
}

// 备注 / 口播稿视口：按视口翻页；点上半区往回翻、下半区往后翻
static void OnTextClicked(lv_event_t* event) {
    lv_obj_t* view = static_cast<lv_obj_t*>(lv_event_get_current_target(event));
    lv_indev_t* indev = lv_indev_active();
    if (indev == nullptr) {
        return;
    }
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    lv_area_t area;
    lv_obj_get_coords(view, &area);
    SettingsScrollPage(view, point.y < (area.y1 + area.y2) / 2 ? -1 : 1);
}

static void BuildTextView(lv_obj_t* scr, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, bool script) {
    lv_obj_t* view = lv_obj_create(scr);
    lv_obj_remove_style_all(view);
    lv_obj_set_pos(view, x, y);
    lv_obj_set_size(view, w, h);
    lv_obj_set_style_border_color(view, UiColorForeground(), 0);
    lv_obj_set_style_border_width(view, script ? 0 : kStroke, 0);
    lv_obj_set_style_radius(view, kRadius, 0);
    lv_obj_set_style_pad_all(view, script ? UiSx(4) : UiSx(12), 0);
    lv_obj_set_scroll_dir(view, LV_DIR_VER);
    lv_obj_add_flag(view, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(view, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    SettingsAttachPagedScroll(view);
    lv_obj_add_event_cb(view, OnTextClicked, LV_EVENT_SHORT_CLICKED, nullptr);
    s_ui.text_view = view;
    const lv_font_t* font = UiFont(script ? UiFontRole::Large : UiFontRole::Body);
    s_ui.text_label = Label(view, "", font);
    lv_obj_set_width(s_ui.text_label, lv_pct(100));
    lv_label_set_long_mode(s_ui.text_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_line_space(s_ui.text_label, script ? UiSy(14) : UiSy(6), 0);
    s_shown_text.clear();
    s_shown_slide = -1;
}

static void OnModeClicked(lv_event_t*) {
    s_mode_user_chosen = true;
    SwitchView(s_view == View::Script ? View::Slides : View::Script);
}

static void BuildHeader(lv_obj_t* scr) {
    const lv_coord_t W = LV_HOR_RES;
    const bool landscape = DisplayUiIsLandscape();
    // 横屏一行；竖屏放不下，「下一页：标题」换到第二行
    s_ui.head_h = landscape ? kHeadH : kHeadH + ScreenTextHeight(UiFont(UiFontRole::Caption)) + UiSy(6);
    lv_obj_t* head = Box(scr, W - 2 * kPad, s_ui.head_h);
    lv_obj_set_pos(head, kPad, s_ui.top);
    lv_obj_set_flex_flow(head, landscape ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(head, landscape ? UiSx(10) : UiSx(5), 0);
    lv_obj_set_style_pad_row(head, UiSy(2), 0);
    lv_obj_t* back = SettingsCreateBackButton(head, OnBackClicked);
    (void)back;
    s_ui.page_label =
        Label(head, LangString_REMOTE_PAGE_UNKNOWN, UiFont(landscape ? UiFontRole::LargeEmphasis : UiFontRole::TitleEmphasis));
    // 计时（点按开始 / 停止）与倒计时设置
    const lv_coord_t timer_w = UiSx(landscape ? 150 : 110);
    s_ui.timer_box = Box(head, timer_w, kHeadH - UiSy(8));
    StyleFrame(s_ui.timer_box, kRadius);
    MakeClickable(s_ui.timer_box, OnTimerClicked);
    s_ui.timer_label = Label(s_ui.timer_box, "--:--", UiFont(UiFontRole::LargeEmphasis));
    lv_obj_center(s_ui.timer_label);
    s_timer_text = "--:--";
    s_timer_inverted = false;
    lv_obj_t* countdown = Button(head, "", UiSx(landscape ? 160 : 100), kHeadH - UiSy(8), OnCountdownClicked,
                                 nullptr, UiFont(UiFontRole::Caption), nullptr, nullptr, &s_ui.countdown_label);
    (void)countdown;
    // 横屏：中间放下一页标题（占满剩余宽度），右边是缩略图 / 口播稿切换；竖屏：切换按钮在第一行，标题在第二行
    auto add_next = [&] {
        s_ui.head_next = Label(head, "", UiFont(UiFontRole::Caption));
        if (landscape) {
            lv_obj_set_flex_grow(s_ui.head_next, 1);
        } else {
            lv_obj_set_width(s_ui.head_next, lv_pct(100));
        }
        lv_obj_set_height(s_ui.head_next, ScreenTextHeight(UiFont(UiFontRole::Caption)));
        lv_label_set_long_mode(s_ui.head_next, LV_LABEL_LONG_DOT);
    };
    if (landscape) {
        add_next();
    }
    Button(head, s_view == View::Script ? LangString_REMOTE_VIEW_SLIDES : LangString_REMOTE_VIEW_SCRIPT,
           UiSx(landscape ? 110 : 76), kHeadH - UiSy(8), OnModeClicked, nullptr, UiFont(UiFontRole::Caption));
    if (!landscape) {
        add_next();
    }
    UpdateCountdownLabel();
    UpdateTimerLabel(true);
}

static void BuildSlidesView(lv_obj_t* scr) {
    const lv_coord_t W = LV_HOR_RES;
    const lv_coord_t H = LV_VER_RES;
    const lv_coord_t y0 = s_ui.top + s_ui.head_h + kGap;
    const lv_coord_t frame_w = kRemoteNextW + 2 * kStroke;
    const lv_coord_t frame_h = kRemoteNextH + 2 * kStroke;
    const lv_coord_t cur_w = kRemoteThumbW + 2 * kStroke;
    const lv_coord_t cur_h = kRemoteThumbH + 2 * kStroke;
    const bool landscape = DisplayUiIsLandscape();
    const lv_coord_t left_x = landscape ? kPad : (W - frame_w) / 2;
    ImageFrame(scr, left_x, y0, kRemoteNextW, kRemoteNextH, &s_ui.next_img, &s_ui.next_empty);
    const lv_coord_t row_y = y0 + frame_h + kGap;
    ImageFrame(scr, left_x, row_y, kRemoteThumbW, kRemoteThumbH, &s_ui.cur_img, &s_ui.cur_empty);
    const lv_coord_t button_w = (frame_w - cur_w - 2 * kGap) / 2;
    lv_obj_t* prev = Button(scr, LangString_REMOTE_PREV, button_w, cur_h, OnActionClicked,
                            IntArg(static_cast<int>(remote::Action::Prev)), UiFont(UiFontRole::Body),
                            FONT_AWESOME_ANGLE_LEFT);
    lv_obj_set_pos(prev, left_x + cur_w + kGap, row_y);
    lv_obj_t* next = Button(scr, LangString_REMOTE_NEXT, button_w, cur_h, OnActionClicked,
                            IntArg(static_cast<int>(remote::Action::Next)), UiFont(UiFontRole::Body), nullptr,
                            FONT_AWESOME_ANGLE_RIGHT);
    lv_obj_set_style_border_width(next, kStroke * 2, 0);
    lv_obj_set_pos(next, left_x + cur_w + 2 * kGap + button_w, row_y);
    // 备注：横屏在右栏，竖屏在下方
    if (landscape) {
        const lv_coord_t x = left_x + frame_w + 2 * kGap;
        BuildTextView(scr, x, y0, W - x - kPad, H - y0 - kPad, false);
    } else {
        const lv_coord_t y = row_y + cur_h + kGap;
        BuildTextView(scr, kPad, y, W - 2 * kPad, H - y - kPad, false);
    }
}

static void BuildScriptView(lv_obj_t* scr) {
    const lv_coord_t W = LV_HOR_RES;
    const lv_coord_t H = LV_VER_RES;
    const lv_coord_t y0 = s_ui.top + s_ui.head_h + kGap;
    const lv_coord_t footer_h = UiSy(56);
    const lv_coord_t footer_y = H - kPad - footer_h;
    BuildTextView(scr, kPad, y0, W - 2 * kPad, footer_y - kGap - y0, true);
    const lv_coord_t button_w = UiSx(120);
    lv_obj_t* prev = Button(scr, LangString_REMOTE_PREV, button_w, footer_h, OnActionClicked,
                            IntArg(static_cast<int>(remote::Action::Prev)), UiFont(UiFontRole::Body),
                            FONT_AWESOME_ANGLE_LEFT);
    lv_obj_set_pos(prev, kPad, footer_y);
    lv_obj_t* next = Button(scr, LangString_REMOTE_NEXT, button_w, footer_h, OnActionClicked,
                            IntArg(static_cast<int>(remote::Action::Next)), UiFont(UiFontRole::Body), nullptr,
                            FONT_AWESOME_ANGLE_RIGHT);
    lv_obj_set_style_border_width(next, kStroke * 2, 0);
    lv_obj_set_pos(next, W - kPad - button_w, footer_y);
    const lv_coord_t mid_w = W - 2 * kPad - 2 * button_w - 2 * kGap;
    s_ui.footer_next = LineLabel(scr, UiFont(UiFontRole::Caption), mid_w);
    lv_obj_set_style_text_align(s_ui.footer_next, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_ui.footer_next, kPad + button_w + kGap,
                   footer_y + (footer_h - ScreenTextHeight(UiFont(UiFontRole::Caption))) / 2);
}

static std::string NextTitleText(const remote::PresenterState* state) {
    if (state == nullptr) {
        return {};
    }
    if (state->total > 0 && state->slide >= state->total) {
        return LangString_REMOTE_LAST_SLIDE;
    }
    if (state->next_title.empty()) {
        return {};
    }
    char text[320];
    std::snprintf(text, sizeof(text), LangString_REMOTE_NEXT_TITLE_FMT, state->next_title.c_str());
    return text;
}

static std::string PageText(const remote::PresenterState* state) {
    char text[48];
    if (state == nullptr || state->slide <= 0) {
        return LangString_REMOTE_PAGE_UNKNOWN;
    }
    if (state->total > 0) {
        std::snprintf(text, sizeof(text), LangString_REMOTE_PAGE_FMT, state->slide, state->total);
    } else {
        std::snprintf(text, sizeof(text), LangString_REMOTE_PAGE_ONLY_FMT, state->slide);
    }
    return text;
}

// 把快照里变了的部分画上去；force 时全部重画（刚建好页面）
static void ApplyPresenter(bool force) {
    const RemotePresenterSnapshot snap = RemoteServiceGetPresenter();
    const RemoteStatus status = RemoteServiceGetStatus();
    SyncTimerWithState(snap);
    if (s_view == View::Remote) {
        if (snap.state_seq != s_shown_state_seq) {
            s_shown_state_seq = snap.state_seq;
            UpdateCountdownLabel();  // Mac 改了倒计时
        }
        return;
    }
    const remote::PresenterState* state = snap.state.get();
    const bool companion = status.companion;
    if (force || snap.state_seq != s_shown_state_seq || companion != s_shown_companion) {
        s_shown_state_seq = snap.state_seq;
        s_shown_companion = companion;
        SetText(s_ui.page_label, PageText(state));
        const std::string next_title = NextTitleText(state);
        SetText(s_ui.head_next, next_title);
        SetText(s_ui.footer_next, next_title);
        UpdateCountdownLabel();
        std::string text;
        if (!companion && state == nullptr) {
            text = LangString_REMOTE_COMPANION_OFF;
        } else if (s_view == View::Script) {
            text = state && !state->script.empty() ? state->script
                   : state && !state->notes.empty() ? state->notes  // 没有口播稿时退回备注
                                                     : std::string(LangString_REMOTE_NO_SCRIPT);
        } else {
            text = state && !state->notes.empty() ? state->notes : std::string(LangString_REMOTE_NO_NOTES);
        }
        const int slide = state ? state->slide : -1;
        if (text != s_shown_text) {
            s_shown_text = text;
            if (s_ui.text_label != nullptr) {
                lv_label_set_text(s_ui.text_label, text.c_str());
            }
        }
        if (slide != s_shown_slide && s_ui.text_view != nullptr) {
            lv_obj_scroll_to_y(s_ui.text_view, 0, LV_ANIM_OFF);  // 翻页后稿子回到顶部
        }
        s_shown_slide = slide;
        // 没手动选过时：有口播稿就切到口播稿视图
        if (!s_mode_user_chosen && s_view == View::Slides && state != nullptr && !state->script.empty()) {
            SwitchView(View::Script);
            return;
        }
    }
    if (force || snap.next_seq != s_shown_next_seq) {
        s_shown_next_seq = snap.next_seq;
        SetBitmap(s_next_slot, s_ui.next_img, s_ui.next_empty, snap.next);
    }
    if (force || snap.current_seq != s_shown_cur_seq) {
        s_shown_cur_seq = snap.current_seq;
        SetBitmap(s_cur_slot, s_ui.cur_img, s_ui.cur_empty, snap.current);
    }
}

// ---- 生命周期 ---------------------------------------------------------------------

static void Poll() {
    if (s_reload_pending && esp_timer_get_time() - s_reload_at_us > 3LL * 1000 * 1000) {
        s_reload_pending = false;  // 导航被拦下（例如弹窗）：恢复轮询，控件为空的部分会跳过
        s_rebuilding = false;
    }
    if (s_ui.screen == nullptr || s_power_paused || s_reload_pending) {
        return;
    }
    const RemoteStatus status = RemoteServiceGetStatus();
    if (status.sequence != s_shown_status_seq) {
        s_shown_status_seq = status.sequence;
        if (s_view == View::Remote) {
            UpdateRemoteStatus(status);
        }
        // 伴侣程序连上：自动切到副屏一次（之后用户切回遥控视图不再强切）
        if (!status.companion) {
            s_auto_presented = false;
        } else if (!s_auto_presented) {
            s_auto_presented = true;
            if (s_view == View::Remote) {
                OnPresenterClicked(nullptr);
                return;
            }
        }
    }
    ApplyPresenter(false);
}

static void OnPower(UiPagePowerEvent event) {
    if (event == UiPagePowerEvent::PauseApplications) {
        s_power_paused = true;
        StopAutoOrient();
        SyncPower();  // 进待机：释放蓝牙、归还禁待机
    } else if (event == UiPagePowerEvent::ResumeApplications) {
        s_power_paused = false;
        SyncPower();
        // 待机页可能改过方向：还原成本页搭建时的方向
        if (s_ui.screen != nullptr && DisplayUiSetOrient(s_built_orient)) {
            if (auto* disp = LVAdapterDisplay::Instance()) {
                disp->RequestFullOnNextCommit();
            }
        }
        SyncAutoOrient();
        UpdateTimerLabel(true);
    }
}

static void OnLeave() {
    StopAutoOrient();
    if (s_tick != nullptr) {
        lv_timer_delete(s_tick);
        s_tick = nullptr;
    }
    s_ui = {};
    ReleaseImages();
    if (!s_rebuilding) {
        // 真正离开页面：释放蓝牙与禁待机。整页重建（切视图 / 转方向）时不断开，避免 Mac 掉线。
        SyncPower();
    }
}

lv_obj_t* RemoteScreen::Create() {
    const bool rebuilding = s_rebuilding;
    s_rebuilding = false;
    s_reload_pending = false;
    if (!rebuilding) {
        s_view = View::Remote;
        s_mode_user_chosen = false;
        s_auto_presented = RemoteServiceGetStatus().companion;  // 进来时已在线：不强切
    }
    s_ui = {};
    s_shown_status_seq = UINT32_MAX;
    s_shown_state_seq = UINT32_MAX;
    s_shown_cur_seq = UINT32_MAX;
    s_shown_next_seq = UINT32_MAX;
    s_shown_text.clear();
    s_shown_slide = -1;
    ScreenSetIsHome(false);

    // 先定方向再搭页面：后面的尺寸都取自当前逻辑分辨率
    s_built_orient = s_view == View::Remote ? kDisplayUiPortrait : s_presenter_orient;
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
    s_ui.top = status_bar.height;

    if (s_view == View::Remote) {
        BuildRemoteView(scr);
    } else {
        BuildHeader(scr);
        if (s_view == View::Script) {
            BuildScriptView(scr);
        } else {
            BuildSlidesView(scr);
        }
    }

    VkKeyScreenDesc keys{RemoteScreen::Create, OnVkKey};
    keys.on_page_key = OnPageKey;
    keys.volume_keys_turn_pages = VolumeKeysTurnPages;
    VkKey_AttachScreen(scr, kScreenId, keys);
    s_page.Bind(scr, {Poll, OnPower, OnLeave, kPollMs});

    s_power_paused = StandbyPresentation::IsActive();
    SyncPower();
    if (s_tick == nullptr) {
        s_tick = lv_timer_create(OnTick, 1000, nullptr);
    }
    if (s_view == View::Remote) {
        UpdateRemoteStatus(RemoteServiceGetStatus());
    }
    ApplyPresenter(true);
    SyncAutoOrient();
    ESP_LOGI(kTag, "operation=create view=%d orient=%d rebuild=%d", static_cast<int>(s_view), s_built_orient,
             rebuilding);
    return scr;
}
