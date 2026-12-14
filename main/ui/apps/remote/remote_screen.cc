// 「Mac 遥控器」页面（页面名 remote）。三个视图共用一个屏幕，切视图 / 转方向时整页重建：
//   - 遥控视图（固定竖屏）：连接状态与主机名、上一页 / 下一页大按钮、黑屏、开始 / 退出放映、本地计时与倒计时、
//     触控板；标题栏有「设置」和「副屏」入口。
//   - 设置视图（竖屏）：按键预设、副屏方向（自动 / 竖屏 / 横屏）、触控板速度、配对新设备 / 清除配对（二次确认）。
//   - 副屏视图：下一页缩略图与口播稿同屏显示（没有口播稿时显示备注），横屏 / 竖屏各自排版：
//       横屏：顶部一行页码、标题、计时、倒计时、连接状态；左侧下一页缩略图（大）+ 下方当前页小图与翻页；右侧口播稿。
//       竖屏（按设计稿 design/remote/presenter_portrait.png，方向 C 细线圆角卡片）：顶部信息条（返回 | 页码 |
//       计时 + 倒计时胶囊 | 蓝牙连接状态）；当前页标题；「下一页」卡片（缩略图 + 下一页标题）；「口播稿」卡片
//       （大字分段，占剩余高度）；底部上一页 / 下一页大按钮与「音量键翻页」。
//     方向来自设置（自动 = 按重力，做法同 Muse 看板）；内容来自 Mac 伴侣程序 / 网页副屏（business/remote 收齐后发布
//     快照，本页 200 ms 轮询一次序号，只更新变化的控件，墨水屏只刷变化区域）。
//
// 墨水屏约束：按钮没有按下态样式（只振动反馈）；触控板拖动只发 HID 位移、不改任何控件（触控板走触摸原始采样旁路，
// 见 remote_service.h）；计时标签平时 30 秒才重画一次（最后一分钟 5 秒一次）。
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
#include "assets/lang_config.h"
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
#include "ui/common/drawing/font/muse_fonts.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/rendering/epd_content_policy.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/input_dispatch.h"
#include "ui/common/runtime/input/screen_gesture.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_text.h"
#include "ui/common/widgets/ui_c_style.h"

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
static constexpr int kCountdownPresetsMin[] = {0, 10, 15, 20, 30, 45, 60};
static constexpr int kUnknownOrient = -2;
static constexpr uint32_t kOrientTickMs = 100;
static constexpr int64_t kOrientStableUs = 400000;

// 本文件私有的类型放匿名命名空间：别的页面也有同名的 struct Ui，LTO 下会触发 ODR 冲突
namespace {

enum class View : uint8_t { Remote, Presenter, Settings };

struct Ui {
    lv_obj_t* screen = nullptr;
    lv_coord_t top = 0;
    lv_coord_t head_h = 0;
    // 遥控视图
    lv_obj_t* status_main = nullptr;
    lv_obj_t* status_sub = nullptr;
    lv_obj_t* pad = nullptr;
    // 设置视图
    lv_obj_t* presets[static_cast<int>(remote::Preset::kCount)] = {};
    lv_obj_t* orients[3] = {};
    lv_obj_t* speeds[static_cast<int>(remote::TouchpadSpeed::kCount)] = {};
    // 计时（遥控与副屏都有）
    lv_obj_t* timer_box = nullptr;
    lv_obj_t* timer_label = nullptr;
    lv_obj_t* countdown_label = nullptr;
    lv_obj_t* countdown_box = nullptr;  // 竖屏副屏的倒计时胶囊（非空即为竖屏副屏的计时显示方式）
    // 副屏
    lv_obj_t* page_label = nullptr;
    lv_obj_t* title_label = nullptr;  // 当前页标题（横屏在头部，竖屏单独一行）
    lv_obj_t* link_label = nullptr;   // 头部：已连接 / 未连接
    lv_obj_t* link_dot = nullptr;     // 竖屏头部连接圆点：实心 = 已连接
    lv_obj_t* mid_next = nullptr;     // 竖屏「下一页」卡片底部「下一页：标题」
    lv_obj_t* next_img = nullptr;
    lv_obj_t* next_empty = nullptr;   // 没有缩略图时的占位：「下一页：标题」大字
    lv_obj_t* cur_img = nullptr;
    lv_obj_t* cur_empty = nullptr;
    lv_obj_t* text_view = nullptr;    // 口播稿 / 备注的分页视口
    lv_obj_t* text_label = nullptr;   // 横屏：整段一个标签；竖屏为空，按段落各建一个标签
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
static bool s_auto_presented = false;     // 本次伴侣程序连接已自动切到过副屏
static bool s_power_paused = false;
static bool s_rebuilding = false;         // 由本页自己发起的整页重建（切视图 / 转方向）
static bool s_reload_pending = false;     // 重建已排队：旧控件还在，暂停轮询更新
static int64_t s_reload_at_us = 0;
static int s_built_orient = kDisplayUiPortrait;
static int s_auto_orient = kDisplayUiLandLeft;  // 「自动」方向下按重力得到的方向（横屏优先）
static uint32_t s_seen_view_request = 0;          // 已处理的「切到副屏」调试请求序号
static std::optional<PowerNeedHold> s_awake;

// 状态与内容的已显示序号
static uint32_t s_shown_status_seq = UINT32_MAX;
static bool s_shown_link = false;
static uint32_t s_shown_state_seq = UINT32_MAX;
static uint32_t s_shown_cur_seq = UINT32_MAX;
static uint32_t s_shown_next_seq = UINT32_MAX;
static uint32_t s_timer_state_seq = UINT32_MAX;  // 计时器已经看过的 STATE 序号
static bool s_shown_companion = false;
static int s_shown_slide = -1;
static std::string s_shown_text;
static ImageSlot s_next_slot;
static ImageSlot s_cur_slot;
static bool s_big_digits_builtin = false;  // 竖屏页码 / 计时暂用内置字体，SD 粗体打开后换上

// 计时：页面关掉再进来也接着走（演讲中误退出不丢）
static remote::TalkTimer s_timer;
static bool s_last_playing = false;
static int64_t s_last_started_at = 0;
static int s_applied_countdown = -1;
static int64_t s_timer_drawn_us = 0;
static std::string s_timer_text;
static bool s_timer_inverted = false;
static lv_timer_t* s_tick = nullptr;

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

// 副屏实际用的方向：设置里固定竖屏 / 横屏，或「自动」时按重力
static int PresenterOrient() {
    switch (RemoteServiceGetPresenterOrient()) {
        case RemotePresenterOrient::Portrait:
            return kDisplayUiPortrait;
        case RemotePresenterOrient::Landscape:
            return s_auto_orient == kDisplayUiLandRight ? kDisplayUiLandRight : kDisplayUiLandLeft;
        case RemotePresenterOrient::Auto:
        default:
            return s_auto_orient;
    }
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
        StandbyPresentation::IsActive() || s_view != View::Presenter ||
        RemoteServiceGetPresenterOrient() != RemotePresenterOrient::Auto) {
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
    s_auto_orient = orient;
    ReloadPage();
}

static void SyncAutoOrient() {
    const bool wanted = s_ui.screen != nullptr && !s_power_paused && s_view == View::Presenter &&
                        RemoteServiceGetPresenterOrient() == RemotePresenterOrient::Auto && Accelerometer_Ok();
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
static void SetPadActive(bool active);

static void ReloadPage() {
    StopAutoOrient();
    SetPadActive(false);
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

// 竖屏副屏倒计时胶囊：设了倒计时显示「剩 mm:ss」，超时「+mm:ss」；没设显示「倒计时」（点按设时长）
static std::string PillText(int64_t now) {
    if (s_timer.Countdown() <= 0) {
        return LangString_REMOTE_COUNTDOWN_SHORT;
    }
    if (s_timer.Overtime(now)) {
        return "+" + remote::FormatClock(-s_timer.RemainingS(now));
    }
    char text[48];
    std::snprintf(text, sizeof(text), LangString_REMOTE_COUNTDOWN_LEFT_FMT,
                  remote::FormatClock(s_timer.RemainingS(now)).c_str());
    return text;
}

// 竖屏副屏：大号计时显示已用时间，倒计时放在胶囊里，超时时胶囊反显
static void DrawPortraitTimer(int64_t now, bool overtime, bool force) {
    const std::string text = s_timer.Running() ? remote::FormatClock(s_timer.ElapsedS(now)) : std::string("--:--");
    if (text != s_timer_text) {
        s_timer_text = text;
        lv_label_set_text(s_ui.timer_label, text.c_str());
    }
    SetText(s_ui.countdown_label, PillText(now));
    if (overtime != s_timer_inverted || force) {
        s_timer_inverted = overtime;
        lv_obj_set_style_bg_color(s_ui.countdown_box, overtime ? UiColorForeground() : UiColorBackground(), 0);
        lv_obj_set_style_text_color(s_ui.countdown_label, overtime ? UiColorBackground() : UiColorForeground(), 0);
    }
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
    if (s_ui.countdown_box != nullptr) {
        DrawPortraitTimer(now, overtime, force);
        return;
    }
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
    // 竖屏胶囊显示的是剩余时间，随计时一起画（倒计时长度变化时 SyncTimerWithState 会强制重画），这里不动
    if (s_ui.countdown_box == nullptr && s_ui.countdown_label != nullptr) {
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

static std::string StatusLinkText(const RemoteStatus& status) {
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

// 副行：配对 / 上次主机 · 当前按键预设
static std::string StatusSubText(const RemoteStatus& status) {
    char preset[64];
    std::snprintf(preset, sizeof(preset), LangString_REMOTE_PRESET_FMT, remote::PresetName(RemoteServiceGetPreset()));
    const std::string link = StatusLinkText(status);
    return link.empty() ? std::string(preset) : link + " · " + preset;
}

static void OnSettingsClicked(lv_event_t*) {
    SwitchView(View::Settings);
}

static void OnPresenterClicked(lv_event_t*) {
    SwitchView(View::Presenter);
}

static void OnBackClicked(lv_event_t*) {
    if (s_view != View::Remote) {
        SwitchView(View::Remote);
    } else {
        ScreenNavigateBack();
    }
}

// 触控板：位移、轻点、长按拖拽都在 business/remote 里按触摸原始采样处理（约 100 Hz，不等 LVGL 33 ms 的读取周期）；
// 这里只在 LVGL 确认按在触控板上时通知一声。不支持原始采样的显示后端由这里喂 LVGL 的点。整个过程不改控件。
static void OnPadEvent(lv_event_t* event) {
    const lv_event_code_t code = lv_event_get_code(event);
    if (UiInputTouchRawSupported()) {
        if (code == LV_EVENT_PRESSED) {
            RemoteServicePadConfirm();
        }
        return;
    }
    lv_indev_t* indev = lv_indev_active();
    if ((code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) && indev != nullptr) {
        lv_point_t point;
        lv_indev_get_point(indev, &point);
        RemoteServicePadLvglSample(true, point.x, point.y);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        RemoteServicePadLvglSample(false, 0, 0);
    }
}

// 触控板区域交给 business/remote，并挂上触摸原始采样钩子；离开遥控视图 / 待机时撤掉
static void SetPadActive(bool active) {
    if (active && s_ui.pad != nullptr && s_view == View::Remote && !s_power_paused) {
        lv_obj_update_layout(s_ui.pad);
        lv_area_t area;
        lv_obj_get_coords(s_ui.pad, &area);
        RemoteServicePadSetArea(true, area.x1, area.y1, area.x2, area.y2);
        UiInputSetTouchRawHook(RemoteServicePadRawSample);
        return;
    }
    UiInputSetTouchRawHook(nullptr);
    RemoteServicePadSetArea(false, 0, 0, -1, -1);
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
    lv_obj_t* presenter = Button(title_row, LangString_REMOTE_PRESENTER, UiSx(110), UiSy(42), OnPresenterClicked,
                                 nullptr, UiFont(UiFontRole::Body), nullptr, FONT_AWESOME_ANGLE_RIGHT);
    lv_obj_align(presenter, LV_ALIGN_RIGHT_MID, -kPad, 0);
    lv_obj_t* settings = Button(title_row, LangString_REMOTE_SETTINGS, UiSx(96), UiSy(42), OnSettingsClicked, nullptr,
                                UiFont(UiFontRole::Body), FONT_AWESOME_GEAR);
    lv_obj_align_to(settings, presenter, LV_ALIGN_OUT_LEFT_MID, -UiSx(8), 0);
    lv_coord_t y = s_ui.top + kTitleH + kGap / 2;

    // 连接状态卡片（配对、清除配对、按键预设都在「设置」里）
    const lv_coord_t status_h = UiSy(76);
    lv_obj_t* card = Box(scr, inner, status_h);
    lv_obj_set_pos(card, kPad, y);
    StyleFrame(card, kRadius);
    const lv_coord_t text_w = inner - UiSx(24);
    s_ui.status_main = LineLabel(card, UiFont(UiFontRole::Body), text_w);
    lv_obj_align(s_ui.status_main, LV_ALIGN_TOP_LEFT, UiSx(12), UiSy(10));
    s_ui.status_sub = LineLabel(card, UiFont(UiFontRole::Caption), text_w);
    lv_obj_align(s_ui.status_sub, LV_ALIGN_BOTTOM_LEFT, UiSx(12), -UiSy(10));
    y += status_h + kGap;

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
    lv_obj_add_event_cb(pad, OnPadEvent, LV_EVENT_PRESS_LOST, nullptr);
    s_ui.pad = pad;
    lv_obj_t* hint = Label(pad, LangString_REMOTE_TOUCHPAD_HINT, UiFont(UiFontRole::Caption));
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(hint);
}

static void UpdateRemoteStatus(const RemoteStatus& status) {
    SetText(s_ui.status_main, StatusMainText(status));
    SetText(s_ui.status_sub, StatusSubText(status));
}

// ---- 设置视图 ---------------------------------------------------------------------

static void UpdateSettingsButtons() {
    const int preset = static_cast<int>(RemoteServiceGetPreset());
    for (int i = 0; i < static_cast<int>(remote::Preset::kCount); ++i) {
        SetFilled(s_ui.presets[i], preset == i);
    }
    const int orient = static_cast<int>(RemoteServiceGetPresenterOrient());
    for (int i = 0; i < 3; ++i) {
        SetFilled(s_ui.orients[i], orient == i);
    }
    const int speed = static_cast<int>(RemoteServiceGetPadSpeed());
    for (int i = 0; i < static_cast<int>(remote::TouchpadSpeed::kCount); ++i) {
        SetFilled(s_ui.speeds[i], speed == i);
    }
}

static void OnPresetClicked(lv_event_t* event) {
    RemoteServiceSetPreset(remote::PresetFromInt(ArgInt(event)));
    UpdateSettingsButtons();
}

static void OnOrientClicked(lv_event_t* event) {
    RemoteServiceSetPresenterOrient(static_cast<RemotePresenterOrient>(std::clamp(ArgInt(event), 0, 2)));
    UpdateSettingsButtons();
}

static void OnSpeedClicked(lv_event_t* event) {
    RemoteServiceSetPadSpeed(static_cast<remote::TouchpadSpeed>(std::clamp(ArgInt(event), 0, 2)));
    UpdateSettingsButtons();
}

static void OnPairClicked(lv_event_t*) {
    RemoteServiceStartPairing();
    ScreenShowToast(LangString_REMOTE_PAIRING_STARTED);
}

// 清除配对：明确的按钮 + 二次确认
static void OnForgetClicked(lv_event_t*) {
    if (s_ui.screen == nullptr) {
        return;
    }
    ScreenDialogAction actions[] = {
        {LangString_REMOTE_FORGET,
         [] {
             RemoteServiceForgetAll();
             ScreenShowToast(LangString_REMOTE_FORGOT);
         }},
        {LangString_COMMON_CANCEL, {}},
    };
    ScreenShowChoiceDialog(s_ui.screen, LangString_REMOTE_FORGET_CONFIRM, actions, 2);
}

static void BuildSettingsView(lv_obj_t* scr) {
    const lv_coord_t W = LV_HOR_RES;
    const lv_coord_t inner = W - 2 * kPad;
    lv_obj_t* title_row = Box(scr, W, kTitleH);
    lv_obj_set_pos(title_row, 0, s_ui.top);
    lv_obj_t* back = SettingsCreateBackButton(title_row, OnBackClicked);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, UiSx(4), 0);
    lv_obj_t* title = Label(title_row, LangString_REMOTE_SETTINGS_TITLE, UiFont(UiFontRole::TitleEmphasis));
    lv_obj_align_to(title, back, LV_ALIGN_OUT_RIGHT_MID, UiSx(6), 0);
    lv_coord_t y = s_ui.top + kTitleH + kGap;

    const lv_font_t* section_font = UiFont(UiFontRole::Body);
    const lv_font_t* hint_font = UiFont(UiFontRole::Caption);
    const lv_coord_t option_h = UiSy(52);
    auto section = [&](const char* text) {
        lv_obj_t* label = Label(scr, text, section_font);
        lv_obj_set_pos(label, kPad, y);
        y += ScreenTextHeight(section_font) + UiSy(8);
    };
    auto hint = [&](const char* text) {
        lv_obj_t* label = Label(scr, text, hint_font);
        lv_obj_set_width(label, inner);
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_obj_set_pos(label, kPad, y);
        lv_obj_update_layout(label);
        y += lv_obj_get_height(label) + UiSy(4);
    };
    // 一行 count 个等宽选项按钮
    auto options = [&](lv_obj_t** out, const char* const* texts, int count, lv_event_cb_t callback) {
        const lv_coord_t w = (inner - (count - 1) * kGap) / count;
        for (int i = 0; i < count; ++i) {
            lv_obj_t* button = Button(scr, texts[i], w, option_h, callback, IntArg(i), UiFont(UiFontRole::Body));
            lv_obj_set_pos(button, kPad + i * (w + kGap), y);
            if (out != nullptr) {
                out[i] = button;
            }
        }
        y += option_h + kGap;
    };

    section(LangString_REMOTE_SECTION_PRESET);
    const char* presets[] = {remote::PresetName(remote::Preset::Keynote), remote::PresetName(remote::Preset::PowerPoint),
                             remote::PresetName(remote::Preset::Generic)};
    options(s_ui.presets, presets, 3, OnPresetClicked);
    y += kGap;

    section(LangString_REMOTE_SECTION_ORIENT);
    const char* orients[] = {LangString_REMOTE_ORIENT_AUTO, LangString_REMOTE_ORIENT_PORTRAIT,
                             LangString_REMOTE_ORIENT_LANDSCAPE};
    options(s_ui.orients, orients, 3, OnOrientClicked);
    hint(LangString_REMOTE_ORIENT_HINT);
    y += kGap;

    section(LangString_REMOTE_SECTION_PAD_SPEED);
    const char* speeds[] = {LangString_REMOTE_SPEED_SLOW, LangString_REMOTE_SPEED_MEDIUM, LangString_REMOTE_SPEED_FAST};
    options(s_ui.speeds, speeds, 3, OnSpeedClicked);
    y += kGap;

    section(LangString_REMOTE_SECTION_PAIRING);
    const lv_event_cb_t pair_callbacks[] = {OnPairClicked, OnForgetClicked};
    const char* pair_texts[] = {LangString_REMOTE_PAIR_NEW, LangString_REMOTE_FORGET};
    const lv_coord_t pair_w = (inner - kGap) / 2;
    for (int i = 0; i < 2; ++i) {
        lv_obj_t* button = Button(scr, pair_texts[i], pair_w, option_h, pair_callbacks[i], nullptr,
                                  UiFont(UiFontRole::Body));
        lv_obj_set_pos(button, kPad + i * (pair_w + kGap), y);
    }
    y += option_h + kGap;
    hint(LangString_REMOTE_PAIRING_HINT);
    UpdateSettingsButtons();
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

// 图像框：线框 + 居中的图 + 占位文字（big = 大字、可换行，用于下一页「下一页：标题」）
static lv_obj_t* ImageFrame(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h,
                            lv_obj_t** image, lv_obj_t** empty, bool big = false) {
    lv_obj_t* frame = Box(parent, w + 2 * kStroke, h + 2 * kStroke);
    lv_obj_set_pos(frame, x, y);
    StyleFrame(frame, 0);
    *image = lv_image_create(frame);
    lv_obj_clear_flag(*image, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(*image, LV_OBJ_FLAG_HIDDEN);
    EpdSetContentRole(*image, EpdContentRole::Monochrome);
    *empty = Label(frame, LangString_REMOTE_NO_IMAGE, UiFont(big ? UiFontRole::LargeEmphasis : UiFontRole::Caption));
    if (big) {
        lv_obj_set_width(*empty, w - 2 * kPad);
        lv_label_set_long_mode(*empty, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(*empty, LV_TEXT_ALIGN_CENTER, 0);
    }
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

// 口播稿（没有时显示备注）：大字，按视口翻页
static void BuildTextView(lv_obj_t* scr, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h) {
    lv_obj_t* view = lv_obj_create(scr);
    lv_obj_remove_style_all(view);
    lv_obj_set_pos(view, x, y);
    lv_obj_set_size(view, w, h);
    lv_obj_set_style_pad_all(view, UiSx(4), 0);
    lv_obj_set_scroll_dir(view, LV_DIR_VER);
    lv_obj_add_flag(view, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(view, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    SettingsAttachPagedScroll(view);
    lv_obj_add_event_cb(view, OnTextClicked, LV_EVENT_SHORT_CLICKED, nullptr);
    s_ui.text_view = view;
    s_ui.text_label = Label(view, "", UiFont(UiFontRole::Large));
    lv_obj_set_width(s_ui.text_label, lv_pct(100));
    lv_label_set_long_mode(s_ui.text_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_line_space(s_ui.text_label, UiSy(14), 0);
    s_shown_text.clear();
    s_shown_slide = -1;
}

// 横屏头部一行：「返回 页码 标题… 计时 倒计时 连接」（竖屏见 BuildPortraitHeader）
static void BuildHeader(lv_obj_t* scr) {
    const lv_coord_t W = LV_HOR_RES;
    s_ui.head_h = kHeadH;
    lv_obj_t* head = Box(scr, W - 2 * kPad, s_ui.head_h);
    lv_obj_set_pos(head, kPad, s_ui.top);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(head, UiSx(10), 0);
    SettingsCreateBackButton(head, OnBackClicked);
    s_ui.page_label = Label(head, LangString_REMOTE_PAGE_UNKNOWN, UiFont(UiFontRole::LargeEmphasis));
    s_ui.title_label = Label(head, "", UiFont(UiFontRole::Body));
    lv_obj_set_flex_grow(s_ui.title_label, 1);
    lv_obj_set_height(s_ui.title_label, ScreenTextHeight(UiFont(UiFontRole::Body)));
    lv_label_set_long_mode(s_ui.title_label, LV_LABEL_LONG_DOT);
    // 计时（点按开始 / 停止）与倒计时设置
    s_ui.timer_box = Box(head, UiSx(130), kHeadH - UiSy(8));
    StyleFrame(s_ui.timer_box, kRadius);
    MakeClickable(s_ui.timer_box, OnTimerClicked);
    s_ui.timer_label = Label(s_ui.timer_box, "--:--", UiFont(UiFontRole::LargeEmphasis));
    lv_obj_center(s_ui.timer_label);
    s_timer_text = "--:--";
    s_timer_inverted = false;
    Button(head, "", UiSx(150), kHeadH - UiSy(8), OnCountdownClicked, nullptr, UiFont(UiFontRole::Caption), nullptr,
           nullptr, &s_ui.countdown_label);
    s_ui.link_label = Label(head, LangString_REMOTE_LINK_OFF, UiFont(UiFontRole::Caption));
    s_shown_link = false;
    UpdateCountdownLabel();
    UpdateTimerLabel(true);
}

// 横屏：左栏下一页（大）+ 当前页小图与翻页；右栏口播稿
static void BuildLandscapeBody(lv_obj_t* scr) {
    const lv_coord_t W = LV_HOR_RES;
    const lv_coord_t H = LV_VER_RES;
    const lv_coord_t y0 = s_ui.top + s_ui.head_h + kGap;
    const lv_coord_t frame_w = kRemoteNextW + 2 * kStroke;
    const lv_coord_t frame_h = kRemoteNextH + 2 * kStroke;
    const lv_coord_t left_x = kPad;
    ImageFrame(scr, left_x, y0, kRemoteNextW, kRemoteNextH, &s_ui.next_img, &s_ui.next_empty, true);
    const lv_coord_t cur_w = kRemoteThumbW + 2 * kStroke;
    const lv_coord_t cur_h = kRemoteThumbH + 2 * kStroke;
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
    const lv_coord_t x = left_x + frame_w + 2 * kGap;
    BuildTextView(scr, x, y0, W - x - kPad, H - y0 - kPad);
}

// ---- 竖屏副屏（设计稿 design/remote/presenter_portrait.png，方向 C 细线圆角卡片） ----------------
//   顶部信息条：‹ | 页码 | 计时 [倒计时胶囊] | 蓝牙 ● 已连接
//   当前页标题（粗体一行，超长省略）
//   「下一页」卡片：缩略图原尺寸居中（1bpp 位图缩放会断线、糊字，不缩放）+ 底部「下一页：标题」
//   「口播稿」卡片：占剩余高度，大字分段，右侧细滚动条；点下半部翻一屏、上半部回一屏
//   底部：等宽「‹ 上一页」「下一页 ›」+「音量键翻页」

// 页码与计时用的大号粗体：SD 上的 Noto 粗体 36（Muse 同款，这里只用到数字），不可用时用内置粗体 30
static const lv_font_t* BigDigitsFont() {
    s_big_digits_builtin = !MuseUiFontIsTtf(MuseFontRole::Masthead);
    return MuseUiFont(MuseFontRole::Masthead);
}

// SD 粗体在后台打开好之后，把页码与计时换成大字（只改这两个标签，信息条局部重画）
static void UpgradeBigDigits() {
    if (!s_big_digits_builtin || s_ui.page_label == nullptr || s_ui.countdown_box == nullptr ||
        !MuseUiFontIsTtf(MuseFontRole::Masthead)) {
        return;
    }
    const lv_font_t* font = BigDigitsFont();
    lv_obj_set_style_text_font(s_ui.page_label, font, 0);
    lv_obj_set_style_text_font(s_ui.timer_label, font, 0);
}

// 信息条里的竖分隔线
static void HeadDivider(lv_obj_t* parent, lv_coord_t h) {
    lv_obj_t* line = Box(parent, kStroke, h);
    lv_obj_set_style_bg_color(line, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
}

static void SetLinkDot(bool link) {
    if (s_ui.link_dot != nullptr) {
        lv_obj_set_style_bg_opa(s_ui.link_dot, link ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }
}

static void BuildPortraitHeader(lv_obj_t* scr, lv_coord_t y, lv_coord_t h) {
    const lv_coord_t inner = LV_HOR_RES - 2 * kPad;
    lv_obj_t* head = UiCCreateCard(scr);
    lv_obj_set_size(head, inner, h);
    lv_obj_set_pos(head, kPad, y);
    lv_obj_add_flag(head, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_pad_hor(head, UiSx(6), 0);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    // 各项按内容宽度排开，余量均分到间隔里：不压缩、不截断
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(head, UiSx(4), 0);
    const lv_coord_t item_h = h - 2 * kStroke;
    const lv_coord_t divider_h = h / 2;

    lv_obj_t* back = SettingsCreateBackButton(head, OnBackClicked);
    lv_obj_set_size(back, UiSx(30), item_h);
    lv_obj_set_ext_click_area(back, UiSx(8));
    HeadDivider(head, divider_h);

    const lv_font_t* big = BigDigitsFont();
    s_ui.page_label = Label(head, LangString_REMOTE_PAGE_UNKNOWN, big);
    HeadDivider(head, divider_h);

    // 计时（点按开始 / 停止）
    s_ui.timer_box = Box(head, LV_SIZE_CONTENT, item_h);
    lv_obj_set_style_pad_hor(s_ui.timer_box, UiSx(2), 0);
    MakeClickable(s_ui.timer_box, OnTimerClicked);
    s_ui.timer_label = Label(s_ui.timer_box, "--:--", big);
    lv_obj_center(s_ui.timer_label);
    s_timer_text = "--:--";
    s_timer_inverted = false;

    // 倒计时胶囊（点按依次切换时长：关 / 10 / 15 / 20 / 30 / 45 / 60 分）
    s_ui.countdown_box = Box(head, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    StyleFrame(s_ui.countdown_box, LV_RADIUS_CIRCLE);
    lv_obj_set_style_pad_hor(s_ui.countdown_box, UiSx(8), 0);
    lv_obj_set_style_pad_ver(s_ui.countdown_box, UiSy(3), 0);
    MakeClickable(s_ui.countdown_box, OnCountdownClicked);
    lv_obj_set_ext_click_area(s_ui.countdown_box, UiSy(10));
    s_ui.countdown_label = Label(s_ui.countdown_box, LangString_REMOTE_COUNTDOWN_SHORT, UiFont(UiFontRole::Caption));
    HeadDivider(head, divider_h);

    // 连接状态：蓝牙图标 + 圆点（实心 = 已连接）+ 文字
    lv_obj_t* link = Box(head, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(link, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(link, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(link, UiSx(4), 0);
    Label(link, FONT_AWESOME_BLUETOOTH, &font_awesome_30_1);
    const lv_coord_t dot = UiSx(9);
    s_ui.link_dot = Box(link, dot, dot);
    lv_obj_set_style_radius(s_ui.link_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_color(s_ui.link_dot, UiColorForeground(), 0);
    lv_obj_set_style_border_width(s_ui.link_dot, kStroke, 0);
    lv_obj_set_style_bg_color(s_ui.link_dot, UiColorForeground(), 0);
    s_ui.link_label = Label(link, LangString_REMOTE_LINK_OFF, UiFont(UiFontRole::Caption));
    s_shown_link = false;
    SetLinkDot(false);
    UpdateTimerLabel(true);
}

static constexpr lv_coord_t kCardPadV = UiSy(6);  // 竖屏卡片上下内边距
static constexpr lv_coord_t kCardRowGap = UiSy(2);

// 「下一页」卡片的高度：小标题 + 图框 + 底部一行
static lv_coord_t NextCardHeight() {
    const lv_coord_t text_h = ScreenTextHeight(UiFont(UiFontRole::Caption));
    return 2 * kCardPadV + 2 * text_h + 2 * kCardRowGap + kRemoteNextH + 2 + 2 * kStroke;
}

// 「下一页」卡片：左上小标题，中间缩略图（原尺寸居中），底部「下一页：标题」；没有缩略图时中间显示大字占位
static void BuildNextCard(lv_obj_t* scr, lv_coord_t y) {
    const lv_coord_t inner = LV_HOR_RES - 2 * kPad;
    lv_obj_t* card = UiCCreateCard(scr);
    lv_obj_set_size(card, inner, NextCardHeight());
    lv_obj_set_pos(card, kPad, y);
    lv_obj_add_flag(card, LV_OBJ_FLAG_GESTURE_BUBBLE);
    const lv_font_t* caption = UiFont(UiFontRole::Caption);
    const lv_coord_t text_h = ScreenTextHeight(caption);
    const lv_coord_t content_w = inner - 2 * kStroke;
    lv_obj_t* heading = Label(card, LangString_REMOTE_NEXT_LABEL, UiFont(UiFontRole::CaptionEmphasis));
    lv_obj_set_pos(heading, kUiCRowPadH, kCardPadV);

    // 图框：1 像素细线，图按原尺寸放在正中（576 宽正好放得下，不缩放）
    const lv_coord_t frame_w = kRemoteNextW + 2;
    const lv_coord_t frame_h = kRemoteNextH + 2;
    const lv_coord_t frame_y = kCardPadV + text_h + kCardRowGap;
    lv_obj_t* frame = Box(card, frame_w, frame_h);
    lv_obj_set_style_border_color(frame, UiColorForeground(), 0);
    lv_obj_set_style_border_width(frame, 1, 0);
    lv_obj_set_pos(frame, (content_w - frame_w) / 2, frame_y);
    s_ui.next_img = lv_image_create(frame);
    lv_obj_clear_flag(s_ui.next_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_ui.next_img, LV_OBJ_FLAG_HIDDEN);
    EpdSetContentRole(s_ui.next_img, EpdContentRole::Monochrome);
    s_ui.next_empty = Label(frame, LangString_REMOTE_NO_IMAGE, UiFont(UiFontRole::LargeEmphasis));
    lv_obj_set_width(s_ui.next_empty, frame_w - 4 * kPad);
    lv_label_set_long_mode(s_ui.next_empty, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_ui.next_empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_ui.next_empty);

    s_ui.mid_next = LineLabel(card, caption, content_w - 2 * kUiCRowPadH);
    lv_obj_set_style_text_align(s_ui.mid_next, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_ui.mid_next, kUiCRowPadH, frame_y + frame_h + kCardRowGap);
}

// 「口播稿」卡片：麦克风图标 + 标题，下面是按视口翻页的大字稿子（每段一个标签，段间留白）
static void BuildScriptCard(lv_obj_t* scr, lv_coord_t y, lv_coord_t h) {
    const lv_coord_t inner = LV_HOR_RES - 2 * kPad;
    lv_obj_t* card = UiCCreateCard(scr);
    lv_obj_set_size(card, inner, h);
    lv_obj_set_pos(card, kPad, y);
    lv_obj_add_flag(card, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_t* heading = Box(card, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(heading, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(heading, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(heading, UiSx(8), 0);
    lv_obj_set_pos(heading, kUiCRowPadH, kCardPadV);
    Label(heading, FONT_AWESOME_MICROPHONE, &font_awesome_30_1);
    Label(heading, LangString_REMOTE_VIEW_SCRIPT, UiFont(UiFontRole::CaptionEmphasis));
    lv_obj_update_layout(heading);
    const lv_coord_t view_y = kCardPadV + lv_obj_get_height(heading) + UiSy(4);

    lv_obj_t* view = lv_obj_create(card);
    lv_obj_remove_style_all(view);
    lv_obj_set_pos(view, 0, view_y);
    lv_obj_set_size(view, inner - 2 * kStroke, h - 2 * kStroke - view_y - kCardPadV);
    lv_obj_set_style_pad_left(view, kUiCRowPadH, 0);
    lv_obj_set_style_pad_right(view, kUiCRowPadH + UiSx(6), 0);  // 右侧给滚动条留位
    lv_obj_set_style_pad_ver(view, UiSy(2), 0);
    lv_obj_set_flex_flow(view, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(view, UiSy(14), 0);  // 段间距
    lv_obj_set_scroll_dir(view, LV_DIR_VER);
    lv_obj_add_flag(view, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(view, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    SettingsAttachPagedScroll(view);
    lv_obj_add_event_cb(view, OnTextClicked, LV_EVENT_SHORT_CLICKED, nullptr);
    s_ui.text_view = view;
    s_ui.text_label = nullptr;
    s_shown_text.clear();
    s_shown_slide = -1;
}

// 竖屏稿子按段落重建标签（空行合并，段间距由视口的行距给出）
static void SetScriptParagraphs(const std::string& text) {
    lv_obj_t* view = s_ui.text_view;
    lv_obj_clean(view);
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.find_first_not_of(" \t") != std::string::npos) {
            lv_obj_t* label = Label(view, line.c_str(), UiFont(UiFontRole::Large));
            lv_obj_set_width(label, lv_pct(100));
            lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_line_space(label, UiSy(10), 0);
        }
        start = end + 1;
    }
}

static void BuildPortraitPresenter(lv_obj_t* scr) {
    const lv_coord_t W = LV_HOR_RES;
    const lv_coord_t H = LV_VER_RES;
    const lv_coord_t inner = W - 2 * kPad;
    const lv_coord_t gap = UiSy(8);
    lv_coord_t y = s_ui.top + UiSy(4);

    s_ui.head_h = UiSy(42);
    BuildPortraitHeader(scr, y, s_ui.head_h);
    y += s_ui.head_h + gap;

    const lv_font_t* title_font = UiFont(UiFontRole::TitleEmphasis);
    s_ui.title_label = LineLabel(scr, title_font, inner - 2 * UiSx(4));
    lv_obj_set_pos(s_ui.title_label, kPad + UiSx(4), y);
    y += ScreenTextHeight(title_font) + gap;

    BuildNextCard(scr, y);
    y += NextCardHeight() + gap;

    // 底部自下而上：「音量键翻页」、上一页 / 下一页
    const lv_font_t* caption = UiFont(UiFontRole::Caption);
    const lv_coord_t hint_y = H - UiSy(4) - ScreenTextHeight(caption);
    lv_obj_t* hint = Label(scr, LangString_REMOTE_VOLUME_HINT, caption);
    lv_obj_set_width(hint, inner);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(hint, kPad, hint_y);
    const lv_coord_t button_h = UiSy(50);
    const lv_coord_t button_y = hint_y - UiSy(4) - button_h;
    const lv_coord_t button_w = (inner - kGap) / 2;
    lv_obj_t* prev = Button(scr, LangString_REMOTE_PREV, button_w, button_h, OnActionClicked,
                            IntArg(static_cast<int>(remote::Action::Prev)), UiFont(UiFontRole::LargeEmphasis),
                            FONT_AWESOME_ANGLE_LEFT);
    lv_obj_set_pos(prev, kPad, button_y);
    lv_obj_t* next = Button(scr, LangString_REMOTE_NEXT, button_w, button_h, OnActionClicked,
                            IntArg(static_cast<int>(remote::Action::Next)), UiFont(UiFontRole::LargeEmphasis),
                            nullptr, FONT_AWESOME_ANGLE_RIGHT);
    lv_obj_set_pos(next, W - kPad - button_w, button_y);

    // 口播稿占中间剩下的全部高度
    BuildScriptCard(scr, y, std::max<lv_coord_t>(UiSy(160), button_y - gap - y));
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
    if (s_view != View::Presenter) {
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
        SetText(s_ui.title_label, state ? state->title : std::string());
        const std::string next_title = NextTitleText(state);
        SetText(s_ui.mid_next, next_title);
        // 没有缩略图时框里显示「下一页：标题」大字
        SetText(s_ui.next_empty, next_title.empty() ? std::string(LangString_REMOTE_NO_IMAGE) : next_title);
        UpdateCountdownLabel();
        std::string text;
        if (!companion && state == nullptr) {
            text = LangString_REMOTE_COMPANION_OFF;
        } else {
            text = state && !state->script.empty() ? state->script
                   : state && !state->notes.empty() ? state->notes  // 没有口播稿时退回备注
                                                     : std::string(LangString_REMOTE_NO_SCRIPT);
        }
        const int slide = state ? state->slide : -1;
        if (text != s_shown_text) {
            s_shown_text = text;
            if (s_ui.text_label != nullptr) {
                lv_label_set_text(s_ui.text_label, text.c_str());
            } else if (s_ui.text_view != nullptr) {
                SetScriptParagraphs(text);  // 竖屏：分段显示
            }
        }
        if (slide != s_shown_slide && s_ui.text_view != nullptr) {
            lv_obj_scroll_to_y(s_ui.text_view, 0, LV_ANIM_OFF);  // 翻页后稿子回到顶部
        }
        s_shown_slide = slide;
    }
    if (force || snap.next_seq != s_shown_next_seq) {
        s_shown_next_seq = snap.next_seq;
        SetBitmap(s_next_slot, s_ui.next_img, s_ui.next_empty, snap.next);
        if (s_ui.mid_next != nullptr) {
            // 竖屏：没有缩略图时图框里已是「下一页：标题」大字，底部这行不再重复
            if (lv_obj_has_flag(s_ui.next_img, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_add_flag(s_ui.mid_next, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_clear_flag(s_ui.mid_next, LV_OBJ_FLAG_HIDDEN);
            }
        }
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
    if (RemoteServicePadTakeClickFailed()) {
        ScreenShowToast(LangString_REMOTE_NOT_CONNECTED);
    }
    // 调试通道请求切到副屏（presenter_inject），或在副屏时设置里的方向变了
    const uint32_t view_request = RemoteServicePresenterViewRequest();
    if (view_request != s_seen_view_request) {
        s_seen_view_request = view_request;
        if (s_view != View::Presenter || DisplayUiGetOrient() != PresenterOrient()) {
            s_view = View::Presenter;
            ReloadPage();
            return;
        }
    }
    const RemoteStatus status = RemoteServiceGetStatus();
    if (status.sequence != s_shown_status_seq) {
        s_shown_status_seq = status.sequence;
        if (s_view == View::Remote) {
            UpdateRemoteStatus(status);
        }
        const bool link = status.state == RemoteLinkState::Ready;
        if (s_ui.link_label != nullptr && link != s_shown_link) {
            s_shown_link = link;
            SetText(s_ui.link_label, link ? LangString_REMOTE_LINK_ON : LangString_REMOTE_LINK_OFF);
            SetLinkDot(link);
        }
        // 伴侣程序连上：自动切到副屏一次（之后用户切回遥控视图不再强切）
        if (!status.companion) {
            s_auto_presented = false;
        } else if (!s_auto_presented) {
            s_auto_presented = true;
            if (s_view == View::Remote) {
                SwitchView(View::Presenter);
                return;
            }
        }
    }
    ApplyPresenter(false);
    UpgradeBigDigits();
}

static void OnPower(UiPagePowerEvent event) {
    if (event == UiPagePowerEvent::PauseApplications) {
        s_power_paused = true;
        StopAutoOrient();
        SetPadActive(false);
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
        SetPadActive(true);
        UpdateTimerLabel(true);
    }
}

static void OnLeave() {
    StopAutoOrient();
    SetPadActive(false);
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
        s_auto_presented = RemoteServiceGetStatus().companion;  // 进来时已在线：不强切
        // 页面没开时来过「切到副屏」的调试请求：直接进副屏
        const uint32_t view_request = RemoteServicePresenterViewRequest();
        if (view_request != s_seen_view_request) {
            s_seen_view_request = view_request;
            s_view = View::Presenter;
        }
    }
    s_ui = {};
    s_shown_status_seq = UINT32_MAX;
    s_shown_link = false;
    s_shown_state_seq = UINT32_MAX;
    s_shown_cur_seq = UINT32_MAX;
    s_shown_next_seq = UINT32_MAX;
    s_shown_text.clear();
    s_shown_slide = -1;
    ScreenSetIsHome(false);

    // 先定方向再搭页面：后面的尺寸都取自当前逻辑分辨率
    s_built_orient = s_view == View::Presenter ? PresenterOrient() : kDisplayUiPortrait;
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
    } else if (s_view == View::Settings) {
        BuildSettingsView(scr);
    } else if (DisplayUiIsLandscape()) {
        BuildHeader(scr);
        BuildLandscapeBody(scr);
    } else {
        BuildPortraitPresenter(scr);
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
    SetPadActive(true);
    ESP_LOGI(kTag, "operation=create view=%d orient=%d rebuild=%d", static_cast<int>(s_view), s_built_orient,
             rebuilding);
    return scr;
}
