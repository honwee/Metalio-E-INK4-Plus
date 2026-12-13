#include "ui/apps/standby/standby_muse.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>
#include <string>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include "sdkconfig.h"
#include "business/muse/muse_briefs.h"
#include "business/muse/muse_service.h"
#include "boards/common/sensor/sc7a20h/accelerometer.h"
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

// 一个方向族的全部页：竖屏族（竖 / 倒置竖）、横屏族（横 / 横反）。同族两个方向在面板上正好差 180°
// （见 display_orient.cc 的坐标换算，全屏时没有内缩与平移），所以每族只按其中一个方向画一次，
// 另一个方向在上墨前把帧缓冲整体旋转 180°。
struct FrameSet {
    int orient = -1;            // 这组位图按哪个方向画的；-1 = 没有
    std::vector<Frame> frames;  // 下标 = 页；data 为空表示这页没存
};

constexpr int kFamilyPortrait = 0;
constexpr int kFamilyLandscape = 1;

lv_obj_t* s_root = nullptr;
MuseBriefPtr s_brief;                  // 本次待机画的那一期（内容不可变）
MuseDeskChrome s_chrome;               // 进待机那一刻的日期、天气、电量
FrameSet s_sets[2];                    // [kFamilyPortrait] / [kFamilyLandscape]
int s_page = 0;                        // 屏上是第几页
int s_pages = 1;
int s_orient = kDisplayUiPortrait;     // 屏上画面的方向（UI 线程）
std::atomic<int> s_shown_orient{kDisplayUiPortrait};  // 同上，供待机任务读
std::atomic<int> s_ready_pages{0};     // 当前方向族存好的页数（0 = 没有位图，不能翻页）
std::atomic<bool> s_auto_orient{false};  // 两个方向族都存好了，待机期间可以按重力转向
std::atomic<int64_t> s_interval_us{0};
std::atomic<int64_t> s_due_us{0};      // 下次换页；0 = 不轮播
std::atomic<size_t> s_frame_bytes{0};  // 全部位图的字节数（日志与调试）
// 跨待机的位图缓存：退出待机后不释放，下次进待机时内容没变就直接用（不排版、不渲染）。
// 键里是会改变画面的全部输入（简报、刊头与底栏文字、方向、字体是否 SD 字体……），电量单独比：
// 只有电量变了时只重渲主方向第 1 页（其余页底栏电量稍旧，下一次内容变化时一起刷新）。
std::string s_cache_key;   // 空 = 缓存无效
int s_cache_battery = -1;

int Family(int orient) {
    return orient == kDisplayUiLandLeft || orient == kDisplayUiLandRight ? kFamilyLandscape : kFamilyPortrait;
}

void FreeSet(FrameSet& set) {
    for (Frame& frame : set.frames) {
        heap_caps_free(frame.data);
    }
    set.frames.clear();
    set.orient = -1;
}

size_t SetBytes(const FrameSet& set) {
    size_t total = 0;
    for (const Frame& frame : set.frames) {
        total += frame.data ? frame.size : 0;
    }
    return total;
}

void PublishState() {
    s_shown_orient.store(s_orient);
    const FrameSet& set = s_sets[Family(s_orient)];
    int ready = 0;
    for (const Frame& frame : set.frames) {
        ready += frame.data ? 1 : 0;
    }
    s_ready_pages.store(ready == static_cast<int>(set.frames.size()) ? ready : 0);
    s_frame_bytes.store(SetBytes(s_sets[0]) + SetBytes(s_sets[1]));
}

void FreeFrames() {
    FreeSet(s_sets[kFamilyPortrait]);
    FreeSet(s_sets[kFamilyLandscape]);
    s_ready_pages.store(0);
    s_auto_orient.store(false);
    s_frame_bytes.store(0);
    s_cache_key.clear();
    s_cache_battery = -1;
}

// 这一族的位图是否齐全（页数与当前一期一致、每页都有）
bool SetComplete(const FrameSet& set, int pages) {
    if (set.orient < 0 || static_cast<int>(set.frames.size()) != pages) {
        return false;
    }
    for (const Frame& frame : set.frames) {
        if (frame.data == nullptr) {
            return false;
        }
    }
    return true;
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

// 帧缓冲能否整体旋转 180°：4bpp、每行没有填充字节时，像素倒序 = 字节倒序且每个字节内两个像素对调
bool CanRotate(const EpdFrameBuffer& fb) {
    return fb.pixels != nullptr && fb.bits_per_pixel == 4 && fb.stride * 2 == fb.width;
}

void Rotate180(const EpdFrameBuffer& fb) {
    const size_t bytes = FrameBytes(fb);
    uint8_t* p = fb.pixels;
    const auto swap = [](uint8_t b) { return static_cast<uint8_t>((b << 4) | (b >> 4)); };
    for (size_t i = 0, j = bytes - 1; i < j; ++i, --j) {
        const uint8_t a = swap(p[i]);
        p[i] = swap(p[j]);
        p[j] = a;
    }
    if (bytes % 2 == 1) {
        p[bytes / 2] = swap(p[bytes / 2]);
    }
}

// 把第 page 页按 orient 方向写进帧缓冲；这一族没存这页、或需要旋转而帧缓冲不支持时返回 false
bool Restore(int page, int orient) {
    const FrameSet& set = s_sets[Family(orient)];
    if (set.orient < 0 || page < 0 || page >= static_cast<int>(set.frames.size())) {
        return false;
    }
    const Frame& frame = set.frames[page];
    const EpdFrameBuffer fb = EpdGetFrameBuffer();
    const size_t bytes = FrameBytes(fb);
    const bool rotate = orient != set.orient;
    if (bytes == 0 || frame.data == nullptr || (rotate && !CanRotate(fb))) {
        return false;
    }
    if (!Unpack(frame.data, frame.size, fb.pixels, bytes)) {
        return false;
    }
    if (rotate) {
        Rotate180(fb);
    }
    return true;
}

// 能否按 orient 显示第 page 页（不碰帧缓冲）
bool CanShow(int page, int orient) {
    const FrameSet& set = s_sets[Family(orient)];
    if (set.orient < 0 || page < 0 || page >= static_cast<int>(set.frames.size()) ||
        set.frames[page].data == nullptr) {
        return false;
    }
    return orient == set.orient || CanRotate(EpdGetFrameBuffer());
}

bool BuildPage(int page) try {
    if (s_root == nullptr || !s_brief) {
        return false;
    }
    lv_obj_clean(s_root);
    if (lv_obj_get_width(s_root) != LV_HOR_RES || lv_obj_get_height(s_root) != LV_VER_RES) {
        lv_obj_set_size(s_root, LV_HOR_RES, LV_VER_RES);  // 预渲染另一方向族时分辨率变了
    }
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
    const int pref = MuseStandbyOrientPref();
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
    s_orient = DisplayUiGetOrient();
    s_shown_orient.store(s_orient);
    BuildPage(0);
    ESP_LOGI(kTag, "operation=build brief=%u pages=%d size=%dx%d fonts=%s", static_cast<unsigned>(s_brief->id),
             s_pages, static_cast<int>(LV_HOR_RES), static_cast<int>(LV_VER_RES),
             MuseFontsUsable() ? "sd" : "builtin");
}

// 把一个方向族的全部页画进帧缓冲并压缩保存。end_on_first：最后画第一页（结束时帧缓冲与控件树停在第一页）
static bool RenderFamily(int orient, bool end_on_first) {
#if CONFIG_DISPLAY_BACKEND_EPDIY
    auto* display = LVAdapterDisplay::Instance();
    if (display == nullptr) {
        return false;
    }
    FrameSet& set = s_sets[Family(orient)];
    FreeSet(set);
    if (DisplayUiGetOrient() != orient) {
        DisplayUiSetOrient(orient);
    }
    set.orient = orient;
    set.frames.assign(static_cast<size_t>(std::max(1, s_pages)), Frame{});
    bool ok = true;
    for (int step = 1; ok && step <= s_pages; ++step) {
        const int page = end_on_first ? step % s_pages : step - 1;
        ok = BuildPage(page) && display->RenderScreenNow() && Capture(set.frames[page]);
    }
    if (!ok) {
        FreeSet(set);
    }
    return ok;
#else
    (void)orient;
    (void)end_on_first;
    return false;
#endif
}

// 缓存键：会改变待机画面的全部输入（电量除外，见 s_cache_battery）
static std::string MakeCacheKey(int main_orient, bool want_other, bool ttf) {
    std::string key;
    key.reserve(256);
    key += std::to_string(s_brief ? static_cast<unsigned long>(s_brief->id) : 0ul);
    key += '|';
    key += std::to_string(Family(main_orient));
    key += want_other ? "|o1|" : "|o0|";
    key += ttf ? "sd|" : "builtin|";
    key += std::to_string(static_cast<int>(LV_HOR_RES)) + 'x' + std::to_string(static_cast<int>(LV_VER_RES));
    for (const std::string* part : {&s_chrome.name, &s_chrome.date, &s_chrome.lunar, &s_chrome.weather,
                                    &s_chrome.weather_icon, &s_chrome.updated}) {
        key += '|';
        key += *part;
    }
    key += '|';
    key += std::to_string(s_chrome.carousel_minutes);
    return key;
}

// 把当前帧缓冲（按 orient 方向画好的）存成 set 的第 page 页；set 按同族另一方向存时先整体旋转 180° 再存
static bool CaptureInto(FrameSet& set, int page, int orient) {
    if (page < 0 || page >= static_cast<int>(set.frames.size())) {
        return false;
    }
    const EpdFrameBuffer fb = EpdGetFrameBuffer();
    const bool rotate = set.orient != orient;
    if (rotate && !CanRotate(fb)) {
        return false;
    }
    Frame frame;
    if (rotate) {
        Rotate180(fb);
    }
    const bool ok = Capture(frame);
    if (rotate) {
        Rotate180(fb);
    }
    if (!ok) {
        return false;
    }
    heap_caps_free(set.frames[page].data);
    set.frames[page] = frame;
    return true;
}

bool StandbyMuse_Prerender() {
#if CONFIG_DISPLAY_BACKEND_EPDIY
    auto* display = LVAdapterDisplay::Instance();
    if (s_root == nullptr || !s_brief || display == nullptr) {
        return false;
    }
    const int64_t started = esp_timer_get_time();
    // 字体还没打开（开机后还没准备过、或换过卡）：趁 SD 还在打开；后台准备正在打开时不等，这次用内置字体
    if (!MuseFontsUsable()) {
        MuseFontsTryOpen();
    }
    const int main_orient = DisplayUiGetOrient();
    // 方向设为自动：另一方向族也画好，待机期间按重力转向时只解压、不排版（那时 SD 与 TTF 都不可用）。
    // 帧缓冲不能整体旋转时同族的反向用不了，仍只画一族。
    const bool want_other = MuseStandbyOrientPref() == kMuseBriefOrientAuto && CanRotate(EpdGetFrameBuffer());
    const bool ttf = MuseFontsUsable();
    std::string key;
    try {
        key = MakeCacheKey(main_orient, want_other, ttf);
    } catch (const std::bad_alloc&) {
        key.clear();
    }
    FrameSet& main_set = s_sets[Family(main_orient)];
    const int other = Family(main_orient) == kFamilyLandscape ? kDisplayUiPortrait : kDisplayUiLandLeft;
    const bool cached = !key.empty() && key == s_cache_key && SetComplete(main_set, s_pages) &&
                        (!want_other || SetComplete(s_sets[Family(other)], s_pages));
    const char* path = "full";
    bool ok = false;
    bool other_ok = false;
    int64_t first_us = 0;  // 第一页提交上墨的时刻

    if (cached && s_chrome.battery == s_cache_battery && Restore(0, main_orient)) {
        // 1) 缓存命中：解压第一页立即上墨，不排版、不渲染
        path = "cache";
        ok = true;
        other_ok = want_other;
        display->CommitStandbyFrameEarly();
        first_us = esp_timer_get_time();
    } else if (cached) {
        // 2) 只有电量变了：重渲主方向第 1 页（控件树已是第 1 页）、上墨并替换缓存里的这一页
        path = "battery";
        ok = display->RenderScreenNow();
        if (ok) {
            display->CommitStandbyFrameEarly();
            first_us = esp_timer_get_time();
            try {
                if (CaptureInto(main_set, 0, main_orient)) {
                    s_cache_battery = s_chrome.battery;
                }
            } catch (const std::bad_alloc&) {
            }
            other_ok = want_other;
        }
    } else {
        // 3) 没有可用缓存：先只画主方向第 1 页并立即上墨，其余页（含另一方向族）在面板刷新期间离屏补画
        FreeFrames();
        try {
            main_set.orient = main_orient;
            main_set.frames.assign(static_cast<size_t>(std::max(1, s_pages)), Frame{});
            ok = display->RenderScreenNow() && Capture(main_set.frames[0]);
        } catch (const std::bad_alloc&) {
            ok = false;
        }
        if (ok) {
            display->CommitStandbyFrameEarly();
            first_us = esp_timer_get_time();
            bool rest_ok = true;
            try {
                for (int page = 1; rest_ok && page < s_pages; ++page) {
                    rest_ok = BuildPage(page) && display->RenderScreenNow() && Capture(main_set.frames[page]);
                }
            } catch (const std::bad_alloc&) {
                rest_ok = false;
            }
            if (rest_ok && want_other) {
                try {
                    other_ok = RenderFamily(other, false);
                } catch (const std::bad_alloc&) {
                    other_ok = false;
                }
                if (!other_ok) {
                    FreeSet(s_sets[Family(other)]);
                    ESP_LOGW(kTag, "operation=prerender family=%d result=failed; no auto rotate this standby",
                             Family(other));
                }
            }
            if (!rest_ok) {
                // 其余页没画成：只留第 1 页（不轮播、不转向），屏上已是第 1 页
                for (size_t i = 1; i < main_set.frames.size(); ++i) {
                    heap_caps_free(main_set.frames[i].data);
                    main_set.frames[i] = Frame{};
                }
                FreeSet(s_sets[Family(other)]);
                other_ok = false;
                ESP_LOGW(kTag, "operation=prerender stage=rest result=failed; page 1 only");
            }
            // 回到进待机时的状态：方向、控件树第 1 页、帧缓冲第 1 页（与屏上一致，Park 不再提交）
            if (DisplayUiGetOrient() != main_orient) {
                DisplayUiSetOrient(main_orient);
            }
            if (s_pages > 1 || other_ok) {
                BuildPage(0);
            }
            if (!Restore(0, main_orient)) {
                // 解压不了第 1 页（不该发生）：重画一遍第 1 页，保证帧缓冲与屏上一致
                ok = BuildPage(0) && display->RenderScreenNow();
            }
            if (ok && rest_ok && (!want_other || other_ok)) {
                s_cache_key = key;
                s_cache_battery = s_chrome.battery;
            }
        }
    }
    if (DisplayUiGetOrient() != main_orient) {
        DisplayUiSetOrient(main_orient);
    }
    if (!ok) {
        FreeFrames();
        s_orient = main_orient;
        BuildPage(0);
        PublishState();
        ESP_LOGW(kTag, "operation=prerender result=failed pages=%d; LVGL paints page 1, no carousel", s_pages);
        return false;
    }
    s_page = 0;
    s_orient = main_orient;
    s_auto_orient.store(other_ok && SetComplete(main_set, s_pages));
    PublishState();
    // 冻结：之后 SD 停放、字体回退内置引起的重绘都不会再改动这一帧，Park 原样上墨（已提前提交时只等那次刷新）
    display->FreezeFlush(true);
    const int minutes = MuseCarouselMinutes();
    s_interval_us.store(static_cast<int64_t>(minutes) * 60 * 1000000);
    s_due_us.store(minutes > 0 && s_ready_pages.load() > 1 ? esp_timer_get_time() + s_interval_us.load() : 0);
    ESP_LOGI(kTag,
             "operation=prerender result=ok path=%s pages=%d ready=%d orient=%d auto=%d bytes_portrait=%u "
             "bytes_landscape=%u psram_free=%u first_ms=%d ms=%d carousel_min=%d fonts=%s",
             path, s_pages, s_ready_pages.load(), main_orient, s_auto_orient.load() ? 1 : 0,
             static_cast<unsigned>(SetBytes(s_sets[kFamilyPortrait])),
             static_cast<unsigned>(SetBytes(s_sets[kFamilyLandscape])),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
             first_us != 0 ? static_cast<int>((first_us - started) / 1000) : -1,
             static_cast<int>((esp_timer_get_time() - started) / 1000), minutes, ttf ? "sd" : "builtin");
    return true;
#else
    return false;
#endif
}

void StandbyMuse_Teardown() {
    s_due_us.store(0);
    if (s_cache_key.empty()) {
        FreeFrames();
    } else {
        // 位图留作下次进待机的缓存；待机外不能翻页 / 转向
        s_ready_pages.store(0);
        s_auto_orient.store(false);
    }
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

bool StandbyMuse_AutoOrient() {
    return s_auto_orient.load();
}

int StandbyMuse_ShownOrient() {
    return s_shown_orient.load();
}

int StandbyMuse_ReadyPages() {
    return s_ready_pages.load();
}

bool StandbyMuse_Present(int delta, int orient) {
#if CONFIG_DISPLAY_BACKEND_EPDIY
    const int n = s_ready_pages.load();
    if (s_root == nullptr || n <= 0) {
        return false;
    }
    const int target = orient < 0 ? s_orient : orient;
    const int page = ((s_page + delta) % n + n) % n;
    if (page == s_page && target == s_orient) {
        return true;
    }
    if (!CanShow(page, target)) {
        ESP_LOGW(kTag, "operation=present result=no_frame page=%d orient=%d", page, target);
        return false;
    }
    auto* display = LVAdapterDisplay::Instance();
    DisplayLockGuard lock(display);
    if (!lock) {
        return false;
    }
    display->FreezeFlush(true);  // 已冻结；防御：不让 LVGL 在这期间往帧缓冲里画
    const int64_t started = esp_timer_get_time();
    const bool turn = target != s_orient;
    if (turn) {
        Accelerometer_OrientTraceMark(AccelOrientStageRender, started);
    }
    if (!Restore(page, target)) {
        // 帧缓冲内容可能已被改：把当前页写回，保持与屏上一致
        Restore(s_page, s_orient);
        ESP_LOGW(kTag, "operation=present result=restore_failed page=%d orient=%d", page, target);
        return false;
    }
    // 翻页与待机定格同一种刷新（按「页面刷新方式」：直接刷新为差分、推白为先清再显）；翻页回到第一页时全刷，
    // 残影最多留一轮。换方向整屏都变：直接做一次全刷（GC16），不走推白（推白是先清屏再显现，要刷两遍）。
    if (!turn) {
        EpdRequestScreenChange(true);
    }
    const bool full = turn || (delta != 0 && page == 0);
    if (turn) {
        Accelerometer_OrientTraceMark(AccelOrientStagePaint, 0);
    }
    const bool ok = EpdWait(EpdSubmit(full));
    if (turn) {
        Accelerometer_OrientTraceMark(AccelOrientStageDone, 0);
    }
    ESP_LOGI(kTag, "operation=present page=%d/%d orient=%d->%d rotated=%d full=%d ok=%d ms=%d", page + 1, n, s_orient,
             target, target != s_sets[Family(target)].orient, full, ok,
             static_cast<int>((esp_timer_get_time() - started) / 1000));
    if (ok) {
        s_page = page;
        s_orient = target;
        PublishState();
    } else {
        Restore(s_page, s_orient);
    }
    return ok;
#else
    (void)delta;
    (void)orient;
    return false;
#endif
}

void StandbyMuse_CarouselRestart() {
    const int64_t interval = s_interval_us.load();
    int64_t due = s_due_us.load();
    while (due != 0 && interval > 0 && !s_due_us.compare_exchange_weak(due, esp_timer_get_time() + interval)) {
    }
}

bool StandbyMuse_CarouselStep() {
    if (s_due_us.load() == 0 || s_ready_pages.load() < 2 || s_root == nullptr) {
        return false;
    }
    // 先顺延：无论这次成败都不会在下一片浅睡里反复重试
    s_due_us.store(esp_timer_get_time() + s_interval_us.load());
    return StandbyMuse_Present(1, -1);
}

StandbyPresentation::MusePreviewInfo StandbyMuse_BuildPreview(lv_obj_t* root, int page) {
    StandbyPresentation::MusePreviewInfo info;
    StandbyMuse_Teardown();
    FreeFrames();  // 预览会按自己的方式改写位图：作废进待机缓存
    s_root = root;
    s_brief = MuseBriefsLatest();
    if (root == nullptr || !s_brief) {
        s_root = nullptr;
        s_brief.reset();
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
    s_page = info.page;
    s_orient = DisplayUiGetOrient();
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
                // 留着这一页：standby_orient_sim 用它走待机转向的同一条恢复 / 旋转 / 上墨路径
                FrameSet& set = s_sets[Family(s_orient)];
                set.orient = s_orient;
                set.frames.assign(static_cast<size_t>(s_pages), Frame{});
                set.frames[info.page] = frame;
            }
        }
    }
#endif
    info.render_ms = static_cast<unsigned>((esp_timer_get_time() - started) / 1000);
    s_shown_orient.store(s_orient);
    s_frame_bytes.store(SetBytes(s_sets[0]) + SetBytes(s_sets[1]));
    // 预览不轮播；控件树、这一页的位图和这一期留到关闭
    return info;
}

StandbyPresentation::MuseOrientSimInfo StandbyMuse_PreviewOrient(int orient) {
    StandbyPresentation::MuseOrientSimInfo info;
    info.from = s_orient;
    info.orient = orient;
    info.page = s_page;
#if CONFIG_DISPLAY_BACKEND_EPDIY
    auto* display = LVAdapterDisplay::Instance();
    if (s_root == nullptr || !s_brief || display == nullptr || orient < 0 || orient >= kDisplayUiOrientCount) {
        info.path = "no_preview";
        return info;
    }
    const int64_t started = esp_timer_get_time();
    if (orient == s_orient) {
        info.ok = true;
        info.path = "same";
    } else if (CanShow(s_page, orient)) {
        // 待机里按重力转向走的就是这条：位图解压（同族反向时整体旋转 180°）后上墨，不排版
        info.path = orient == s_sets[Family(orient)].orient ? "bitmap" : "bitmap_rotated";
        // 预览里每族只存了当前页：直接按页号恢复，不走翻页
        const int n = static_cast<int>(s_sets[Family(orient)].frames.size());
        s_ready_pages.store(n);
        info.ok = StandbyMuse_Present(0, orient);
        PublishState();
    } else {
        // 这一族还没存：按目标方向重新排版画一次并存下（待机里这一步在进待机时就做完了）
        info.path = "render";
        display->FreezeFlush(false);
        DisplayUiSetOrient(orient);
        display->RequestFullOnNextCommit();
        EpdRequestScreenChange(true);
        FrameSet& set = s_sets[Family(orient)];
        FreeSet(set);
        try {
            info.ok = BuildPage(s_page) && display->RenderScreenNow();
            Frame frame;
            if (info.ok && Capture(frame)) {
                set.orient = orient;
                set.frames.assign(static_cast<size_t>(s_pages), Frame{});
                set.frames[s_page] = frame;
            }
        } catch (const std::bad_alloc&) {
            info.ok = false;
        }
        if (info.ok) {
            s_orient = orient;
        }
        PublishState();
    }
    info.ms = static_cast<unsigned>((esp_timer_get_time() - started) / 1000);
    info.bytes = static_cast<unsigned>(s_frame_bytes.load());
    info.shown = s_orient;
#else
    info.path = "unsupported";
#endif
    return info;
}
