#include <atomic>
#include <cstring>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <lvgl.h>
#include "ui/common/widgets/screen_frontlight.h"
#include "ui/apps/standby/standby_screen.h"
#include "ui/apps/standby/standby_classic.h"
#include "ui/apps/standby/standby_muse.h"
#include "ui/common/widgets/muse_desk.h"
#include "sysmgmt/power/standby_wallpaper.h"
#include "business/wallpaper/wallpaper_active.h"
#include "sysmgmt/power/power_lifecycle.h"
#include "ui/common/drawing/display_orient.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/adapter/lv_adapter_display.h"
#include "ui/common/drawing/rendering/wallpaper_frame.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"

static constexpr const char* TAG = "StandbyScreen";
static constexpr const char* kScreenId = "standby";

enum class StandbyVariant : uint8_t { None = 0, Classic = 1, Wallpaper = 2, MuseBrief = 3 };

static bool s_as_overlay = false;
static lv_obj_t* s_overlay_root = nullptr;
static lv_obj_t* s_underlying_scr = nullptr;
static StandbyVariant s_variant = StandbyVariant::None;
static int s_restore_orient = -1;  // 简报样式进待机前的方向，退出时还原；-1 = 不需要还原
static std::atomic<uint32_t> s_paint_token{0};
static std::atomic<uint32_t> s_paint_flushed{0};
static SemaphoreHandle_t s_park_done = nullptr;
static std::atomic<bool> s_park_ok{false};
static std::atomic<unsigned> s_wake_request{0};
static uint64_t s_standby_started_ms = 0; // 当前待机开始时刻，由界面上下文维护
static uint64_t s_standby_total_ms = 0; // 已结束的待机累计时长
static bool s_standby_timing = false;

static void BeginStandbyTiming() {
    if (!s_standby_timing) {
        s_standby_started_ms = esp_timer_get_time() / 1000;
        s_standby_timing = true;
    }
}

static void EndStandbyTiming() {
    if (s_standby_timing) {
        s_standby_total_ms += esp_timer_get_time() / 1000 - s_standby_started_ms;
        s_standby_timing = false;
    }
}

uint64_t StandbyPresentation::TotalDurationMs() {
    return s_standby_total_ms + (s_standby_timing ? esp_timer_get_time() / 1000 - s_standby_started_ms : 0);
}

static void EnsureStandbyPortrait() {
    DisplayUiSetFullScreen(true);
    if (DisplayUiSetOrient(kDisplayUiPortrait)) {
        if (auto* disp = LVAdapterDisplay::Instance()) {
            disp->RequestFullOnNextCommit();
        }
    }
}

// 简报样式：全屏，方向跟随「待机方向」设置；记下原方向，退出待机时还原给底层页面
static void EnterMuseBriefOrient() {
    s_restore_orient = DisplayUiGetOrient();
    DisplayUiSetFullScreen(true);
    if (DisplayUiSetOrient(StandbyMuse_Orient())) {
        if (auto* disp = LVAdapterDisplay::Instance()) {
            disp->RequestFullOnNextCommit();
        }
    }
}

static void RestoreOrientAfterMuseBrief() {
    const int orient = s_restore_orient;
    s_restore_orient = -1;
    if (orient >= 0 && DisplayUiSetOrient(orient)) {
        if (auto* disp = LVAdapterDisplay::Instance()) {
            disp->RequestFullOnNextCommit();
        }
    }
}

static void ClearStatusBindings() {
    if (auto* disp = LVAdapterDisplay::Instance()) {
        disp->BindStatusWidgets(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    }
}

static bool PreferWallpaperVariant() {
    return Wallpaper_HasStandbySelection();
}

static void TeardownVariant() {
    if (s_variant == StandbyVariant::Classic) {
        StandbyClassic_Teardown();
    } else if (s_variant == StandbyVariant::Wallpaper) {
        StandbyWallpaper_Teardown();
    } else if (s_variant == StandbyVariant::MuseBrief) {
        StandbyMuse_Teardown();
    }
    s_variant = StandbyVariant::None;
}

// muse_brief：调用方已判定简报样式可用并切好了方向
static void MountVariant(lv_obj_t* root, bool as_overlay, bool muse_brief = false) {
    if (muse_brief) {
        s_variant = StandbyVariant::MuseBrief;
        ESP_LOGI(TAG, "variant=muse_brief orient=%d", DisplayUiGetOrient());
        StandbyMuse_Build(root);
    } else if (PreferWallpaperVariant()) {
        s_variant = StandbyVariant::Wallpaper;
        ESP_LOGI(TAG, "variant=wallpaper");
        StandbyWallpaper_Build(root);
        StandbyWallpaper_StartLoad();
    } else {
        s_variant = StandbyVariant::Classic;
        ESP_LOGI(TAG, "variant=classic");
        StandbyClassic_Build(root, as_overlay);
        StandbyClassic_StartRuntime();
    }
}

static void TeardownHostState() {
    EndStandbyTiming();
    TeardownVariant();
    WallpaperFrame_Clear();
    DisplayUiSetFullScreen(false);
    RestoreOrientAfterMuseBrief();
    PowerLifecycleSetStandby(false);
    s_as_overlay = false;
    s_overlay_root = nullptr;
    s_underlying_scr = nullptr;
}

static void OnOverlayDeleted(lv_event_t* /*e*/) {
    if (!PowerLifecycleIsStandby()) {
        return;
    }
    TeardownHostState();
}

static void OnScreenUnloaded(lv_event_t* /*e*/) {
    if (s_as_overlay) {
        return;
    }
    TeardownHostState();
}

static bool StandbyOnVkKey(const char* /*key_name*/) {
    return true;
}

lv_obj_t* StandbyScreen::Create() {
    BeginStandbyTiming();
    EnsureStandbyPortrait();
    lv_obj_t* scr = lv_obj_create(nullptr);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_CLICKABLE);
    ClearStatusBindings();
    s_as_overlay = false;
    PowerLifecycleSetStandby(true);
    MountVariant(scr, false);
    lv_obj_add_event_cb(scr, OnScreenUnloaded, LV_EVENT_SCREEN_UNLOADED, nullptr);
    VkKey_AttachScreen(scr, kScreenId,
                       VkKeyScreenDesc{StandbyScreen::Create, StandbyOnVkKey});
    return scr;
}

void StandbyPresentation::Show() {
    if (PowerLifecycleIsStandby()) {
        return;
    }
    ScreenFrontlightHide();
    s_wake_request.store(0);
    PowerLifecycleSetStandbyResuming(false);
    lv_obj_t* under = lv_screen_active();
    if (under == nullptr) {
        ESP_LOGW(TAG, "show: no active screen");
        return;
    }
    PowerLifecyclePrepareStandbyOverlay();
    ESP_LOGI(TAG, "show overlay on screen=%p", static_cast<void*>(under));
    // 有简报且用户没关：用简报样式；否则沿用原来的选择（壁纸或经典页）
    const bool muse_brief = StandbyMuse_Available();
    s_restore_orient = -1;
    if (muse_brief) {
        EnterMuseBriefOrient();
    } else if (!PreferWallpaperVariant()) {
        EnsureStandbyPortrait();
    }

    lv_obj_t* overlay = lv_obj_create(under);
    lv_obj_remove_style_all(overlay);
    // Standby covers the drawable screen, independently of the underlying
    // page's flex/grid placement and scroll offset.
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(overlay, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);

    s_underlying_scr = under;
    s_overlay_root = overlay;
    s_as_overlay = true;
    BeginStandbyTiming();
    PowerLifecycleSetStandby(true);
    s_paint_token.fetch_add(1, std::memory_order_relaxed);
    s_paint_flushed.store(0, std::memory_order_relaxed);

    MountVariant(overlay, true, muse_brief);
    lv_obj_move_foreground(overlay);
    lv_obj_add_event_cb(overlay, OnOverlayDeleted, LV_EVENT_DELETE, nullptr);

    // 前光关在 Park 上墨之后（见 ParkEpdForStandby），勿在此提前灭

    if (auto* disp = LVAdapterDisplay::Instance()) {
        disp->BeginStandbyEnterPaint();
    }
    if (muse_brief) {
        // 后台字形预热让路：进待机不等它、也不与这里的渲染抢字体任务；唤醒后由代次监视续上
        MuseDeskCancelPrepare();
        if (StandbyMuse_Prerender()) {
            // 帧缓冲里已是第一页（缓存命中时没有经过 flush）：直接算作已画好，待机任务不必再等
            s_paint_flushed.store(s_paint_token.load(std::memory_order_relaxed), std::memory_order_relaxed);
        } else {
            // 预渲染没成：等 LVGL 把第一页正常画一帧再让待机任务定格
            s_paint_flushed.store(0, std::memory_order_relaxed);
        }
    }

    PowerLifecyclePauseStandbyActivities();
}

void StandbyPresentation::Dismiss() {
    if (!PowerLifecycleIsStandby()) {
        return;
    }
    ExitEpdSleep();
    // 唤醒推白帧完成前保持恢复窗口，前台应用业务等到画面落墨后再继续。
    PowerLifecycleSetStandbyResuming(true);
    PowerLifecycleResumeStandbyStorage();
    ESP_LOGI(TAG, "dismiss overlay (under=%p variant=%u)", static_cast<void*>(s_underlying_scr),
             static_cast<unsigned>(s_variant));

    if (s_variant == StandbyVariant::Classic) {
        StandbyClassic_StopRuntime();
    }

    lv_obj_t* overlay = s_overlay_root;
    s_overlay_root = nullptr;
    EndStandbyTiming();
    PowerLifecycleSetStandby(false);

    if (overlay != nullptr) {
        lv_obj_remove_event_cb(overlay, OnOverlayDeleted);
        // 先卸变体像素/timer，再删 overlay，避免 DELETE 回调二次 Teardown
        TeardownVariant();
        lv_obj_delete(overlay);
    } else {
        TeardownVariant();
    }

    s_as_overlay = false;
    s_underlying_scr = nullptr;

    DisplayUiSetFullScreen(false);
    // 简报样式可能把方向切成了横屏：先还原，底层页面在恢复事件里按自己的需要再调整
    RestoreOrientAfterMuseBrief();
    PowerLifecycleResumeStandbyActivities();
    // 勿在此 FullRefresh：会堵 LVGL 数秒，浅醒后侧键同步易把仍按下的电源当成已满长按→关机图
    // 底层下一帧落墨后再开前光（见 RequestRestoreFrontlightAfterCommit）
    if (auto* disp = LVAdapterDisplay::Instance()) {
        disp->RequestRestoreFrontlightAfterCommit();
        if (lv_screen_active() != nullptr) {
            lv_obj_invalidate(lv_screen_active());
        }
    }
    PowerLifecycleFinishStandbyResume();
}

bool StandbyPresentation::IsActive() {
    return PowerLifecycleIsStandby();
}

bool StandbyPresentation::IsResuming() {
    return PowerLifecycleIsStandbyResuming();
}

void StandbyPresentation::RequestWake() {
    s_wake_request.store(1, std::memory_order_release);
}

bool StandbyPresentation::HasWakeRequest() {
    return s_wake_request.load(std::memory_order_acquire) != 0;
}

void StandbyPresentation::FinishWake() {
    s_wake_request.store(0);
    Dismiss();
}

bool StandbyPresentation::IsPaintReady() {
    if (!PowerLifecycleIsStandby()) {
        return false;
    }
    if (s_variant == StandbyVariant::Wallpaper) {
        return StandbyWallpaper_IsContentReady();
    }
    // 经典页：须等至少一帧 flush 落地，避免 standby_lp 过早 Park 在 CPU0 上再次刷屏
    const uint32_t tok = s_paint_token.load(std::memory_order_relaxed);
    return tok != 0 && s_paint_flushed.load(std::memory_order_relaxed) == tok;
}

bool StandbyPresentation::UsesWallpaper() {
    return s_variant != StandbyVariant::MuseBrief && Wallpaper_HasStandbySelection();
}

int64_t StandbyPresentation::MuseCarouselDueUs() {
    return StandbyMuse_CarouselDueUs();
}

void StandbyPresentation::MuseCarouselPostpone() {
    StandbyMuse_CarouselPostpone();
}

int StandbyPresentation::MuseReadyPages() {
    return StandbyMuse_ReadyPages();
}

bool StandbyPresentation::MuseAutoOrient() {
    return StandbyMuse_AutoOrient();
}

int StandbyPresentation::MuseShownOrient() {
    return StandbyMuse_ShownOrient();
}

// 轮播、按键翻页、按重力转向共用：参数经静态量交给 LVGL 线程（同一时间只有待机任务一个调用方）
enum class MuseStepKind : uint8_t { Carousel, Present, Header };
static SemaphoreHandle_t s_carousel_done = nullptr;
static std::atomic<bool> s_carousel_ok{false};
static MuseStepKind s_step_kind = MuseStepKind::Carousel;
static int s_step_delta = 0;
static int s_step_orient = -1;
static bool s_step_restart = false;

static void MuseStepAsync(void* /*arg*/) {
    bool ok = false;
    if (PowerLifecycleIsStandby() && s_variant == StandbyVariant::MuseBrief) {
        if (s_step_kind == MuseStepKind::Carousel) {
            ok = StandbyMuse_CarouselStep();
        } else if (s_step_kind == MuseStepKind::Header) {
            ok = StandbyMuse_UpdateHeader(true, false).ok;
        } else {
            ok = StandbyMuse_Present(s_step_delta, s_step_orient);
            if (ok && s_step_restart) {
                StandbyMuse_CarouselRestart();
            }
        }
    }
    s_carousel_ok.store(ok);
    if (s_carousel_done != nullptr) {
        xSemaphoreGive(s_carousel_done);
    }
}

// 排到 LVGL 线程（CPU1）上刷，调用方（standby_lp，CPU0）只等结果
static bool RunMuseStep(MuseStepKind kind, int delta, int orient, bool restart) {
    if (s_carousel_done == nullptr) {
        s_carousel_done = xSemaphoreCreateBinary();
    }
    if (s_carousel_done == nullptr) {
        return false;
    }
    while (xSemaphoreTake(s_carousel_done, 0) == pdTRUE) {
    }
    s_carousel_ok.store(false);
    s_step_kind = kind;
    s_step_delta = delta;
    s_step_orient = orient;
    s_step_restart = restart;
    bool queued = false;
    for (int i = 0; i < 20 && !queued; ++i) {
        queued = ScreenLvAsyncUrgent(MuseStepAsync);
        if (!queued) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    if (!queued) {
        ESP_LOGW(TAG, "muse step: async queue full, skip");
        return false;
    }
    if (xSemaphoreTake(s_carousel_done, pdMS_TO_TICKS(30000)) != pdTRUE) {
        // 回调最终仍会执行并 Give；下次调用前会先清掉信号量
        ESP_LOGW(TAG, "muse step: timeout");
        return false;
    }
    return s_carousel_ok.load();
}

bool StandbyPresentation::MuseCarouselStep() {
    if (!PowerLifecycleIsStandby() || StandbyMuse_CarouselDueUs() == 0) {
        return false;
    }
    return RunMuseStep(MuseStepKind::Carousel, 1, -1, false);
}

bool StandbyPresentation::MusePresent(int delta, int orient, bool restart_carousel) {
    if (!PowerLifecycleIsStandby() || StandbyMuse_ReadyPages() <= 0) {
        return false;
    }
    return RunMuseStep(MuseStepKind::Present, delta, orient, restart_carousel);
}

bool StandbyPresentation::MuseHeaderStale() {
    return PowerLifecycleIsStandby() && StandbyMuse_HeaderStale();
}

bool StandbyPresentation::MuseHeaderUpdate() {
    if (!PowerLifecycleIsStandby() || StandbyMuse_ReadyPages() <= 0) {
        return false;
    }
    return RunMuseStep(MuseStepKind::Header, 0, -1, false);
}

void StandbyPresentation::MuseHeaderForceNext() {
    StandbyMuse_HeaderForceNext();
}

// ---- 调试：不进待机预览桌搭简报 -------------------------------------------------------

static lv_obj_t* s_preview_root = nullptr;
static int s_preview_restore_orient = -1;

static bool s_preview_frozen = false;  // standby_orient_sim 走位图路径后冻结了 LVGL 绘制

static void UnfreezePreview() {
    if (!s_preview_frozen) {
        return;
    }
    s_preview_frozen = false;
    if (auto* disp = LVAdapterDisplay::Instance()) {
        disp->FreezeFlush(false);
        disp->RequestFullOnNextCommit();
    }
}

static void OnPreviewDeleted(lv_event_t* /*e*/) {
    // 底层页面被整页重建时预览跟着被删：只清指针，方向与全屏在关闭时还原
    s_preview_root = nullptr;
    StandbyMuse_Teardown();
    if (!PowerLifecycleIsStandby()) {
        UnfreezePreview();
    }
}

static void OnPreviewClicked(lv_event_t* /*e*/) {
    // 不能在自己的事件回调里删自己：排到下一轮
    ScreenLvAsync([](void*) { StandbyPresentation::MusePreviewClose(); });
}

StandbyPresentation::MusePreviewInfo StandbyPresentation::MusePreview(int page, int orient) {
    MusePreviewInfo info;
    if (PowerLifecycleIsStandby()) {
        return info;
    }
    MusePreviewClose();
    lv_obj_t* under = lv_screen_active();
    if (under == nullptr) {
        return info;
    }
    const int target = orient == kDisplayUiPortrait || orient == kDisplayUiLandLeft || orient == kDisplayUiLandRight
                           ? orient
                           : StandbyMuse_Orient();
    s_preview_restore_orient = DisplayUiGetOrient();
    DisplayUiSetFullScreen(true);
    if (DisplayUiSetOrient(target)) {
        if (auto* disp = LVAdapterDisplay::Instance()) {
            disp->RequestFullOnNextCommit();
        }
    }
    lv_obj_t* overlay = lv_obj_create(under);
    lv_obj_remove_style_all(overlay);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(overlay, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(overlay);
    lv_obj_add_event_cb(overlay, OnPreviewClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(overlay, OnPreviewDeleted, LV_EVENT_DELETE, nullptr);
    s_preview_root = overlay;
    info = StandbyMuse_BuildPreview(overlay, page);
    info.orient = DisplayUiGetOrient();
    ESP_LOGI(TAG, "preview page=%d/%d orient=%d ok=%d ttf=%d bytes=%u roundtrip=%d ms=%u", info.page + 1, info.pages,
             info.orient, info.ok, info.ttf, info.frame_bytes, info.roundtrip, info.render_ms);
    return info;
}

StandbyPresentation::MuseHeaderInfo StandbyPresentation::MuseHeaderTest(bool force_builtin) {
    MuseHeaderInfo info;
    if (PowerLifecycleIsStandby() || s_preview_root == nullptr) {
        info.path = "no_preview";
        return info;
    }
    info = StandbyMuse_UpdateHeader(true, force_builtin);
    // 屏上（帧缓冲）已是改写后的位图，控件树仍是旧刊头：更新路径冻结了 LVGL 绘制，关闭预览时解冻
    if (std::strcmp(info.path, "updated") == 0 || std::strcmp(info.path, "failed") == 0) {
        s_preview_frozen = true;
    }
    return info;
}

void StandbyPresentation::MusePreviewClose() {
    lv_obj_t* overlay = s_preview_root;
    if (overlay != nullptr) {
        lv_obj_remove_event_cb(overlay, OnPreviewDeleted);
        s_preview_root = nullptr;
        StandbyMuse_Teardown();
        lv_obj_delete(overlay);
    }
    if (!PowerLifecycleIsStandby()) {
        UnfreezePreview();
    }
    if (s_preview_restore_orient < 0) {
        return;
    }
    const int orient = s_preview_restore_orient;
    s_preview_restore_orient = -1;
    if (PowerLifecycleIsStandby()) {
        return;  // 已进待机：方向由待机页管理，退出待机时还原
    }
    DisplayUiSetFullScreen(false);
    DisplayUiSetOrient(orient);
    if (auto* disp = LVAdapterDisplay::Instance()) {
        disp->RequestFullOnNextCommit();
    }
    EpdRequestScreenChange(true);
    if (lv_screen_active() != nullptr) {
        lv_obj_invalidate(lv_screen_active());
    }
}

StandbyPresentation::MuseOrientSimInfo StandbyPresentation::MuseOrientSim(int orient) {
    MuseOrientSimInfo info;
    info.orient = orient;
    if (PowerLifecycleIsStandby() || s_preview_root == nullptr) {
        info.path = "no_preview";
        return info;
    }
    info = StandbyMuse_PreviewOrient(orient);
    // 位图路径会冻结 LVGL 绘制（屏上是旋转后的位图，控件树仍是原方向）；重新排版路径已解冻
    if (std::strncmp(info.path, "bitmap", 6) == 0) {
        s_preview_frozen = true;
    } else if (std::strcmp(info.path, "render") == 0) {
        s_preview_frozen = false;
    }
    ESP_LOGI(TAG, "orient_sim from=%d to=%d shown=%d path=%s ok=%d ms=%u bytes=%u", info.from, info.orient, info.shown,
             info.path, info.ok, info.ms, info.bytes);
    return info;
}

void StandbyPresentation::NotifyFlushCompleted() {
    if (!PowerLifecycleIsStandby()) {
        return;
    }
    const uint32_t tok = s_paint_token.load(std::memory_order_relaxed);
    if (tok != 0) {
        s_paint_flushed.store(tok, std::memory_order_relaxed);
    }
}

static void ParkEpdAsync(void* /*arg*/) {
    if (auto* disp = LVAdapterDisplay::Instance()) {
        s_park_ok.store(disp->ParkEpdForStandby());
    }
    if (s_park_done != nullptr) {
        xSemaphoreGive(s_park_done);
    }
}

bool StandbyPresentation::EnterEpdSleep() {
    if (!PowerLifecycleIsStandby()) {
        return false;
    }
    // Park 刷屏放到 lv_epdiy_tick（CPU1）执行，避免 standby_lp（CPU0）堵死 IDLE0→WDT
    if (s_park_done == nullptr) {
        s_park_done = xSemaphoreCreateBinary();
    }
    if (s_park_done == nullptr) {
        return false;
    }
    s_park_ok.store(false);
    while (xSemaphoreTake(s_park_done, 0) == pdTRUE) {
    }
    ESP_LOGI(TAG, "park: queue on LVGL tick");
    bool queued = false;
    for (int i = 0; i < 40 && !queued; ++i) {
        queued = ScreenLvAsyncUrgent(ParkEpdAsync);
        if (!queued) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    if (!queued) {
        ESP_LOGW(TAG, "park: async fail, direct on caller");
        if (auto* disp = LVAdapterDisplay::Instance()) {
            return disp->ParkEpdForStandby();
        }
        return false;
    }
    // 等待已排队的回调结束，避免超时后重入 Park 或与唤醒竞争。
    xSemaphoreTake(s_park_done, portMAX_DELAY);
    return s_park_ok.load();
}

void StandbyPresentation::ExitEpdSleep() {
    if (auto* disp = LVAdapterDisplay::Instance()) {
        disp->WakeEpdFromStandby();
    }
}

