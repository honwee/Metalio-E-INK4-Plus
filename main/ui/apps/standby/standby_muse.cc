#include "ui/apps/standby/standby_muse.h"

#include <cstdio>
#include <ctime>
#include <new>
#include <string>
#include <esp_log.h>
#include "sdkconfig.h"
#include "assets/lang_config.h"
#include "assets/lang_muse.h"
#include "boards/common/board/board.h"
#include "business/muse/muse_briefs.h"
#include "business/muse/muse_inbox.h"
#include "business/muse/muse_service.h"
#include "business/wallpaper/wallpaper_active.h"
#include "ui/common/drawing/display_orient.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/widgets/muse_board.h"

static constexpr const char* kTag = "StandbyMuse";

static lv_obj_t* s_root = nullptr;
static uint32_t s_shown_id = 0;  // 画面上那一期的 id

bool StandbyMuse_Enabled() {
    const int pref = MuseStandbyBriefPref();
#if CONFIG_DISPLAY_BACKEND_EPDIY
    // 用户没设过：只在没选待机壁纸时启用，不顶掉原来的选择
    return pref == 1 || (pref < 0 && !Wallpaper_HasStandbySelection());
#else
    // 其他显示后端的上墨流程仍按「是否选了壁纸」走，选了壁纸就不接管
    return pref != 0 && !Wallpaper_HasStandbySelection();
#endif
}

bool StandbyMuse_Available() {
    return StandbyMuse_Enabled() && MuseBriefsLatest() != nullptr;
}

int StandbyMuse_Orient() {
    const int pref = MuseBriefOrientPref();
    const int orient = pref == kMuseBriefOrientAuto ? MuseBriefLastOrient() : pref;
    return orient == kDisplayUiLandLeft || orient == kDisplayUiLandRight ? orient : kDisplayUiPortrait;
}

// 「豆米 (Doumi)」→「豆米」：刊头左侧只有一小格
static std::string ShortName(const char* name) {
    std::string text = name ? name : "";
    const size_t paren = text.find(" (");
    if (paren != std::string::npos && paren > 0) {
        text.resize(paren);
    }
    return text.empty() ? std::string("MUSE") : text;
}

// 底部一行：「期号 · 更新于 HH:MM · 电量 85%」
static std::string FooterText(const MuseBrief& brief) {
    std::string text = brief.issue;
    const auto append = [&text](const char* part) {
        if (!text.empty()) {
            text.append(" · ");
        }
        text.append(part);
    };
    if (brief.received_at >= kMuseMinValidEpoch) {
        const std::time_t when = static_cast<std::time_t>(brief.received_at);
        std::tm date{};
        localtime_r(&when, &date);
        char updated[48];
        std::snprintf(updated, sizeof(updated), LangString_MUSE_BRIEF_UPDATED_FMT, date.tm_hour, date.tm_min);
        append(updated);
    }
    int level = 0;
    bool charging = false;
    bool discharging = false;
    if (Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
        char battery[32];
        std::snprintf(battery, sizeof(battery), LangString_MUSE_BRIEF_BATTERY_FMT, level);
        append(battery);
    }
    return text;
}

static bool Render() try {
    if (s_root == nullptr) {
        return false;
    }
    const MuseBriefPtr brief = MuseBriefsLatest();
    if (!brief) {
        return false;
    }
    lv_obj_clean(s_root);
    const std::string left = ShortName(MuseServiceGetStatus().muse_name);
    const std::string footer = FooterText(*brief);
    MuseBoardRequest request;
    request.brief = brief.get();
    request.width = LV_HOR_RES;
    request.height = LV_VER_RES;
    request.mode = MuseBoardMode::Overview;
    request.left_text = left.c_str();
    request.footer_text = footer.c_str();
    request.show_page_number = false;
    MuseBoardResult result = MuseBoardBuild(s_root, request);
    if (result.page_count > 1) {
        // 一屏放不下：待机只显示第一页，状态行注明页数
        lv_obj_clean(s_root);
        request.show_page_number = true;
        result = MuseBoardBuild(s_root, request);
    }
    s_shown_id = brief->id;
    ESP_LOGI(kTag, "operation=render brief=%u pages=%d size=%dx%d", static_cast<unsigned>(brief->id),
             result.page_count, static_cast<int>(request.width), static_cast<int>(request.height));
    return result.root != nullptr;
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=render result=no_memory");
    return false;
}

void StandbyMuse_Build(lv_obj_t* root) {
    s_root = root;
    s_shown_id = 0;
    if (root == nullptr) {
        return;
    }
    // 先铺纸色：万一渲染失败也不会透出底层页面
    lv_obj_set_style_bg_color(root, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    Render();
}

void StandbyMuse_Teardown() {
    s_root = nullptr;
    s_shown_id = 0;
}

// 下一阶段（待机期间定时醒来取新简报）调用本函数前必须满足：
//   1. 在 UI 任务里调用（lv_epdiy_tick），且该任务在运行——浅睡期间它是停的，要先结束这一轮浅睡；
//   2. 面板已由 Park 上墨并冻结了 flush：要先让显示适配层解冻并重新进入「待机入场」状态
//      （相当于 WakeEpdFromStandby 之后再 BeginStandbyEnterPaint），否则这里改了控件树也不会落到帧缓冲；
//   3. 重画返回 true 后，等 StandbyPresentation::IsPaintReady()（本帧 flush 完成）再 EnterEpdSleep() 上墨；
//      standby_screen.cc 的 StandbyPresentation::RefreshMuseBrief() 已经在重画前换了新的绘制令牌；
//   4. 面板与字库所需的电源轨已恢复（power_hw_standby_rails_restore）；若系统字体来自 SD，还要先恢复 SD；
//   5. 新简报已经在内存里（MuseBriefsAdd 之后）——这里不读 SD、不联网。
bool StandbyMuseBriefRefresh() {
    if (s_root == nullptr) {
        return false;
    }
    const MuseBriefPtr brief = MuseBriefsLatest();
    if (!brief || brief->id == s_shown_id) {
        return false;
    }
    return Render();
}
