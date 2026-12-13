#include <cstring>
#include <esp_log.h>
#include <lvgl.h>
#include "boards/common/board/board.h"
#include "ui/apps/cloud/cloud_screen.h"
#include "ui/apps/cloud/usb/cloud_usb_panel.h"
#include "ui/common/drawing/display.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"

static constexpr const char* TAG = "CloudScreen";
static constexpr const char* kScreenId = "cloud";

static constexpr lv_coord_t kPad = UiSx(12);
static constexpr lv_coord_t kFrameBorderW = UiSx(2);
static constexpr lv_coord_t kFrameRadius = UiSx(10);
static constexpr lv_coord_t kFramePad = UiSx(10);
static constexpr lv_coord_t kPanelGap = UiSy(12);

static lv_obj_t* s_screen = nullptr;  // 仅认指针：删除时置空
static UiPageLifecycle s_page;

static void DisableScroll(lv_obj_t* obj) {
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(obj, LV_DIR_NONE);
}

static void NavigateBackAsync() {
    ScreenLvAsync([](void*) {
        if (s_screen == nullptr) {
            return;
        }
        const char* active = VkKey_ActiveScreen();
        if (active == nullptr || std::strcmp(active, kScreenId) != 0) {
            ESP_LOGI(TAG, "skip stale back: active=%s", active != nullptr ? active : "null");
            return;
        }
        ScreenNavigateBack();
    });
}

static bool Cloud_OnVkKey(const char* key) {
    if (key != nullptr && (std::strcmp(key, "vk_home") == 0 || std::strcmp(key, "vk_prev") == 0)) {
        NavigateBackAsync();
    }
    return true;
}

static void Cloud_OnScreenDeleted(lv_event_t* e) {
    if (lv_event_get_target(e) != s_screen) {
        return;
    }
    CloudUsbPanelReset();
    if (auto* disp = Board::GetInstance().GetDisplay()) {
        disp->SetIdleStatusMode(IdleStatusMode::kClock);
    }
    s_screen = nullptr;
}

lv_obj_t* CloudScreen::Create() {
    CloudUsbPanelReset();
    ScreenSetIsHome(false);

    lv_obj_t* scr = lv_obj_create(nullptr);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(scr, UiFont(), 0);
    lv_obj_set_style_text_color(scr, UiColorForeground(), 0);
    s_screen = scr;
    lv_obj_add_event_cb(scr, Cloud_OnScreenDeleted, LV_EVENT_DELETE, nullptr);

    EpdStatusBar status = ScreenCreateStatusBar(scr);
    // 顶栏保持时钟（勿改成「传输」）
    if (auto* disp = Board::GetInstance().GetDisplay()) {
        disp->SetIdleStatusMode(IdleStatusMode::kClock);
    }
    if (status.notification_label) {
        lv_obj_add_flag(status.notification_label, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_t* body = lv_obj_create(scr);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, LV_HOR_RES, LV_VER_RES - status.height);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, status.height);
    lv_obj_set_style_pad_all(body, kPad, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    DisableScroll(body);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_CLICKABLE);

    // 模拟 U 盘面板直接占满内容区
    lv_obj_t* panel = lv_obj_create(body);
    lv_obj_remove_style_all(panel);
    lv_obj_set_width(panel, lv_pct(100));
    lv_obj_set_flex_grow(panel, 1);
    lv_obj_set_style_bg_color(panel, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(panel, kFrameBorderW, 0);
    lv_obj_set_style_border_color(panel, UiColorForeground(), 0);
    lv_obj_set_style_radius(panel, kFrameRadius, 0);
    lv_obj_set_style_pad_ver(panel, kFramePad, 0);
    lv_obj_set_style_pad_hor(panel, kFramePad + UiSx(24), 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(panel, kPanelGap, 0);
    DisableScroll(panel);
    CloudUsbPanelBuild(panel);

    VkKey_AttachScreen(scr, kScreenId, VkKeyScreenDesc{CloudScreen::Create, Cloud_OnVkKey});
    s_page.Bind(scr, {nullptr, nullptr, CloudUsbPanelReset, 0});
    return scr;
}
