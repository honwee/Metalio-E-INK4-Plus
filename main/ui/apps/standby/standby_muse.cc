#include "ui/apps/standby/standby_muse.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include "sdkconfig.h"
#include "business/muse/muse_briefs.h"
#include "business/muse/muse_service.h"
#include "business/wallpaper/wallpaper_active.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/adapter/lv_adapter_display.h"
#include "ui/common/drawing/display_orient.h"
#include "ui/common/drawing/font/muse_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/widgets/muse_desk.h"

static constexpr const char* kTag = "StandbyMuse";

namespace {

// 一页预渲染的位图：面板原生 4bpp 帧缓冲按 PackBits 压缩，放 PSRAM
struct Frame {
    uint8_t* data = nullptr;
    size_t size = 0;
};

lv_obj_t* s_root = nullptr;
MuseBriefPtr s_brief;                  // 本次待机画的那一期（内容不可变）
MuseDeskChrome s_chrome;               // 进待机那一刻的日期、天气、电量
std::vector<Frame> s_frames;           // 下标 = 页
int s_page = 0;                        // 屏上是第几页
int s_pages = 1;
std::atomic<int64_t> s_interval_us{0};
std::atomic<int64_t> s_due_us{0};      // 下次换页；0 = 不轮播
std::atomic<size_t> s_frame_bytes{0};  // 全部位图的字节数（日志与调试）

void FreeFrames() {
    for (Frame& frame : s_frames) {
        heap_caps_free(frame.data);
    }
    s_frames.clear();
    s_frame_bytes.store(0);
}

// PackBits：控制字节 0..127 = 后面 n+1 个原样字节；129..255 = 下一个字节重复 257-n 次
size_t PackBound(size_t bytes) {
    return bytes + bytes / 128 + 16;
}

size_t Pack(const uint8_t* in, size_t n, uint8_t* out) {
    size_t o = 0;
    size_t i = 0;
    while (i < n) {
        size_t run = 1;
        while (i + run < n && run < 128 && in[i + run] == in[i]) {
            ++run;
        }
        if (run >= 3) {
            out[o++] = static_cast<uint8_t>(257 - run);
            out[o++] = in[i];
            i += run;
            continue;
        }
        size_t j = i;
        while (j < n && j - i < 128) {
            if (j + 2 < n && in[j] == in[j + 1] && in[j] == in[j + 2]) {
                break;
            }
            ++j;
        }
        const size_t length = j - i;
        out[o++] = static_cast<uint8_t>(length - 1);
        std::memcpy(out + o, in + i, length);
        o += length;
        i = j;
    }
    return o;
}

bool Unpack(const uint8_t* in, size_t n, uint8_t* out, size_t capacity) {
    size_t i = 0;
    size_t o = 0;
    while (i < n) {
        const uint8_t control = in[i++];
        if (control < 128) {
            const size_t length = static_cast<size_t>(control) + 1;
            if (i + length > n || o + length > capacity) {
                return false;
            }
            std::memcpy(out + o, in + i, length);
            i += length;
            o += length;
        } else if (control > 128) {
            const size_t length = 257 - static_cast<size_t>(control);
            if (i >= n || o + length > capacity) {
                return false;
            }
            std::memset(out + o, in[i++], length);
            o += length;
        }
    }
    return o == capacity;
}

size_t FrameBytes(const EpdFrameBuffer& fb) {
    return fb.pixels ? static_cast<size_t>(fb.stride) * static_cast<size_t>(fb.height) : 0;
}

// 把当前帧缓冲压缩成一份位图
bool Capture(Frame& out) {
    const EpdFrameBuffer fb = EpdGetFrameBuffer();
    const size_t bytes = FrameBytes(fb);
    if (bytes == 0) {
        return false;
    }
    auto* scratch = static_cast<uint8_t*>(heap_caps_malloc(PackBound(bytes), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (scratch == nullptr) {
        return false;
    }
    const size_t packed = Pack(fb.pixels, bytes, scratch);
    auto* data = static_cast<uint8_t*>(heap_caps_realloc(scratch, packed, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    out.data = data ? data : scratch;
    out.size = packed;
    return true;
}

bool Restore(const Frame& frame) {
    const EpdFrameBuffer fb = EpdGetFrameBuffer();
    const size_t bytes = FrameBytes(fb);
    return bytes != 0 && frame.data != nullptr && Unpack(frame.data, frame.size, fb.pixels, bytes);
}

bool BuildPage(int page) try {
    if (s_root == nullptr || !s_brief) {
        return false;
    }
    lv_obj_clean(s_root);
    MuseDeskRequest request;
    request.brief = s_brief.get();
    request.chrome = &s_chrome;
    request.width = LV_HOR_RES;
    request.height = LV_VER_RES;
    request.page = page;
    const MuseDeskResult result = MuseDeskBuild(s_root, request);
    s_pages = result.page_count;
    return result.root != nullptr;
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=build result=no_memory");
    return false;
}

}  // namespace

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

void StandbyMuse_Build(lv_obj_t* root) {
    StandbyMuse_Teardown();
    s_root = root;
    if (root == nullptr) {
        return;
    }
    // 先铺纸色：万一渲染失败也不会透出底层页面
    lv_obj_set_style_bg_color(root, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    s_brief = MuseBriefsLatest();
    if (!s_brief) {
        return;
    }
    try {
        s_chrome = MuseDeskMakeChrome(*s_brief, MuseCarouselMinutes());
    } catch (const std::bad_alloc&) {
        s_chrome = {};
    }
    s_page = 0;
    BuildPage(0);
    ESP_LOGI(kTag, "operation=build brief=%u pages=%d size=%dx%d fonts=%s", static_cast<unsigned>(s_brief->id),
             s_pages, static_cast<int>(LV_HOR_RES), static_cast<int>(LV_VER_RES),
             MuseFontsUsable() ? "sd" : "builtin");
}

bool StandbyMuse_Prerender() {
#if CONFIG_DISPLAY_BACKEND_EPDIY
    auto* display = LVAdapterDisplay::Instance();
    if (s_root == nullptr || !s_brief || display == nullptr) {
        return false;
    }
    const int64_t started = esp_timer_get_time();
    // 字体还没打开（开机后还没准备过、或换过卡）：趁 SD 还在同步打开；文件不在时很快返回
    if (!MuseFontsUsable()) {
        MuseFontsOpen();
    }
    bool ok = true;
    try {
        s_frames.assign(static_cast<size_t>(std::max(1, s_pages)), Frame{});
        // 先画后面的页，最后画第一页：结束时帧缓冲与控件树都停在第一页
        for (int step = 1; ok && step <= s_pages; ++step) {
            const int page = step % s_pages;
            ok = BuildPage(page) && display->RenderScreenNow() && Capture(s_frames[page]);
        }
    } catch (const std::bad_alloc&) {
        ok = false;
    }
    size_t total = 0;
    for (const Frame& frame : s_frames) {
        total += frame.size;
    }
    if (!ok) {
        FreeFrames();
        BuildPage(0);
        ESP_LOGW(kTag, "operation=prerender result=failed pages=%d; LVGL paints page 1, no carousel", s_pages);
        return false;
    }
    s_frame_bytes.store(total);
    s_page = 0;
    // 冻结：之后 SD 停放、字体回退内置引起的重绘都不会再改动这一帧，Park 原样上墨
    display->FreezeFlush(true);
    const int minutes = MuseCarouselMinutes();
    s_interval_us.store(static_cast<int64_t>(minutes) * 60 * 1000000);
    s_due_us.store(minutes > 0 && s_pages > 1 ? esp_timer_get_time() + s_interval_us.load() : 0);
    ESP_LOGI(kTag, "operation=prerender result=ok pages=%d bytes=%u ms=%d carousel_min=%d fonts=%s", s_pages,
             static_cast<unsigned>(total), static_cast<int>((esp_timer_get_time() - started) / 1000), minutes,
             MuseFontsUsable() ? "sd" : "builtin");
    return true;
#else
    return false;
#endif
}

void StandbyMuse_Teardown() {
    s_due_us.store(0);
    FreeFrames();
    s_root = nullptr;
    s_brief.reset();
    s_page = 0;
    s_pages = 1;
}

int64_t StandbyMuse_CarouselDueUs() {
    return s_due_us.load();
}

void StandbyMuse_CarouselPostpone() {
    const int64_t interval = s_interval_us.load();
    int64_t due = s_due_us.load();
    // 只在仍在轮播时顺延（与 Teardown 清零竞争时不复活）
    while (due != 0 && interval > 0 && !s_due_us.compare_exchange_weak(due, esp_timer_get_time() + interval)) {
    }
}

bool StandbyMuse_CarouselStep() {
#if CONFIG_DISPLAY_BACKEND_EPDIY
    if (s_due_us.load() == 0 || s_frames.size() < 2 || s_root == nullptr) {
        return false;
    }
    // 先顺延：无论这次成败都不会在下一片浅睡里反复重试
    s_due_us.store(esp_timer_get_time() + s_interval_us.load());
    const int next = (s_page + 1) % static_cast<int>(s_frames.size());
    auto* display = LVAdapterDisplay::Instance();
    DisplayLockGuard lock(display);
    if (!lock) {
        return false;
    }
    display->FreezeFlush(true);  // 已冻结；防御：不让 LVGL 在这期间往帧缓冲里画
    if (!Restore(s_frames[next])) {
        // 帧缓冲内容可能已被改：把当前页写回，保持与屏上一致
        Restore(s_frames[s_page]);
        ESP_LOGW(kTag, "operation=carousel result=restore_failed page=%d", next);
        return false;
    }
    // 与待机定格同一种刷新（按「页面刷新方式」：直接刷新为差分、推白为先清再显）；
    // 每轮回到第一页时做一次完整全刷，残影最多留一轮。
    EpdRequestScreenChange(true);
    const bool full = next == 0;
    const int64_t started = esp_timer_get_time();
    const bool ok = EpdWait(EpdSubmit(full));
    ESP_LOGI(kTag, "operation=carousel page=%d/%d full=%d ok=%d ms=%d", next + 1, static_cast<int>(s_frames.size()),
             full, ok, static_cast<int>((esp_timer_get_time() - started) / 1000));
    if (ok) {
        s_page = next;
    } else {
        Restore(s_frames[s_page]);
    }
    return ok;
#else
    return false;
#endif
}

StandbyPresentation::MusePreviewInfo StandbyMuse_BuildPreview(lv_obj_t* root, int page) {
    StandbyPresentation::MusePreviewInfo info;
    StandbyMuse_Teardown();
    s_root = root;
    s_brief = MuseBriefsLatest();
    if (root == nullptr || !s_brief) {
        s_root = nullptr;
        return info;
    }
    try {
        s_chrome = MuseDeskMakeChrome(*s_brief, MuseCarouselMinutes());
    } catch (const std::bad_alloc&) {
        s_chrome = {};
    }
    lv_obj_set_style_bg_color(root, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    const int64_t started = esp_timer_get_time();
    s_pages = MuseDeskPageCount(*s_brief);
    info.pages = s_pages;
    info.page = std::clamp(page, 0, s_pages - 1);
    info.ok = BuildPage(info.page);
    info.ttf = MuseFontsUsable();
#if CONFIG_DISPLAY_BACKEND_EPDIY
    auto* display = LVAdapterDisplay::Instance();
    if (info.ok && display != nullptr) {
        // 立即画进帧缓冲（同时照常上屏），再自检压缩往返：与待机预渲染同一条路径
        EpdRequestScreenChange(true);
        if (display->RenderScreenNow()) {
            Frame frame;
            if (Capture(frame)) {
                const EpdFrameBuffer fb = EpdGetFrameBuffer();
                const size_t bytes = FrameBytes(fb);
                auto* check = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                info.frame_bytes = static_cast<unsigned>(frame.size);
                info.roundtrip = check != nullptr && Unpack(frame.data, frame.size, check, bytes) &&
                                 std::memcmp(check, fb.pixels, bytes) == 0;
                heap_caps_free(check);
                heap_caps_free(frame.data);
            }
        }
    }
#endif
    info.render_ms = static_cast<unsigned>((esp_timer_get_time() - started) / 1000);
    // 预览不轮播、不保留位图；控件树留在 root 上直到关闭
    s_brief.reset();
    return info;
}
