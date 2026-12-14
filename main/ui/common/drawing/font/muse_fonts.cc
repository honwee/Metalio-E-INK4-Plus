#include "ui/common/drawing/font/muse_fonts.h"

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <new>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_paths.h"
#include "infra/tasks/task_create.h"
#include "ui/common/drawing/font/ttf_runtime.h"
#include "ui/common/drawing/font/ui_fonts.h"

static constexpr const char* kTag = "MuseFonts";

namespace {

enum Slot : uint8_t { kBold60, kBold40, kBold36, kBold30, kSerif27, kSerif25, kSans30, kSlotCount, kBuiltin = 0xff };
enum FileId : uint8_t { kFileBold, kFileSerif, kFileRegular, kFileCount };

constexpr const char* kFiles[kFileCount] = {"NotoSansSC-Bold.otf", "NotoSerifSC-Regular.otf", "NotoSansSC-Regular.otf"};

struct SlotSpec {
    FileId file;
    int size;
};

constexpr SlotSpec kSlots[kSlotCount] = {
    {kFileBold, 60}, {kFileBold, 40}, {kFileBold, 36}, {kFileBold, 30},
    {kFileSerif, 27}, {kFileSerif, 25}, {kFileRegular, 30},
};

// 默认打开的字号：待机桌搭要用的全部；其余（应用内、语音）第一次被取用时再在后台打开
constexpr uint32_t kDefaultSlots = (1u << kBold60) | (1u << kBold40) | (1u << kBold36) | (1u << kSerif27) |
                                   (1u << kSerif25);

struct RoleSpec {
    uint8_t slot;        // kBuiltin = 只用内置字体
    lv_coord_t pitch;    // 设计行距
    UiFontRole builtin;  // 回退的内置字体
};

// 每个场景一张表，按 MuseFontRole 的顺序。应用内行距约 1.5 倍字号；待机按 design/muse/proto2/gen.py。
constexpr RoleSpec kApp[] = {
    {kBold40, 60, UiFontRole::LargeEmphasis},    // Hero
    {kBold36, 54, UiFontRole::LargeEmphasis},    // Masthead
    {kBold30, 46, UiFontRole::LargeEmphasis},    // Title
    {kSerif27, 42, UiFontRole::Caption},         // Body
    {kSerif25, 38, UiFontRole::Caption},         // Detail
    {kBuiltin, 36, UiFontRole::Caption},         // Meta
    {kBuiltin, 36, UiFontRole::CaptionEmphasis}, // MetaBold
    {kBuiltin, 36, UiFontRole::Caption},         // Caption
    {kBold40, 60, UiFontRole::LargeEmphasis},    // VoiceHero
    {kSans30, 46, UiFontRole::Body},             // VoiceBody
};
constexpr RoleSpec kStandbyPortrait[] = {
    {kBold60, 76, UiFontRole::LargeEmphasis},    // Hero
    {kBold40, 56, UiFontRole::LargeEmphasis},    // Masthead
    {kBold40, 54, UiFontRole::LargeEmphasis},    // Title
    {kSerif27, 42, UiFontRole::Caption},         // Body
    {kSerif27, 38, UiFontRole::Caption},         // Detail
    {kBuiltin, 32, UiFontRole::Caption},         // Meta
    {kBuiltin, 32, UiFontRole::CaptionEmphasis}, // MetaBold
    {kBuiltin, 32, UiFontRole::Caption},         // Caption
    {kBold60, 76, UiFontRole::LargeEmphasis},    // VoiceHero
    {kSans30, 46, UiFontRole::Body},             // VoiceBody
};
constexpr RoleSpec kStandbyLandscape[] = {
    {kBold60, 74, UiFontRole::LargeEmphasis},    // Hero
    {kBold36, 50, UiFontRole::LargeEmphasis},    // Masthead
    {kBold36, 48, UiFontRole::LargeEmphasis},    // Title
    {kSerif27, 42, UiFontRole::Caption},         // Body
    {kSerif25, 32, UiFontRole::Caption},         // Detail
    {kBuiltin, 32, UiFontRole::Caption},         // Meta
    {kBuiltin, 32, UiFontRole::CaptionEmphasis}, // MetaBold
    {kBuiltin, 32, UiFontRole::Caption},         // Caption
    {kBold60, 74, UiFontRole::LargeEmphasis},    // VoiceHero
    {kSans30, 46, UiFontRole::Body},             // VoiceBody
};
static_assert(sizeof(kApp) / sizeof(kApp[0]) == static_cast<size_t>(MuseFontRole::Count));
static_assert(sizeof(kStandbyPortrait) / sizeof(kStandbyPortrait[0]) == static_cast<size_t>(MuseFontRole::Count));
static_assert(sizeof(kStandbyLandscape) / sizeof(kStandbyLandscape[0]) == static_cast<size_t>(MuseFontRole::Count));

const RoleSpec& Spec(MuseFontRole role, MuseScene scene) {
    const size_t index = static_cast<size_t>(role) < static_cast<size_t>(MuseFontRole::Count) ? static_cast<size_t>(role) : 0;
    switch (scene) {
        case MuseScene::StandbyPortrait:
            return kStandbyPortrait[index];
        case MuseScene::StandbyLandscape:
            return kStandbyLandscape[index];
        case MuseScene::App:
        default:
            return kApp[index];
    }
}

// 一张介质上打开的字体；换卡（介质代次变化）后整组替换，旧组在最后一个使用者放手后关闭。
// 待机停放 SD 后原样恢复不换组：字体按次读文件（每次重开都复核大小与修改时间），字形缓存在 PSRAM。
struct FontSet {
    unsigned generation = 0;  // SdAccessMediaGeneration
    std::atomic<TtfRuntime*> fonts[kSlotCount] = {};

    ~FontSet() {
        for (auto& font : fonts) {
            TtfRuntimeClose(font.exchange(nullptr));
        }
    }
};

std::mutex s_mutex;                 // 保护 s_set 指针本身
std::shared_ptr<FontSet> s_set;
std::mutex s_open_mutex;            // 串行化打开
std::atomic<uint32_t> s_wanted{kDefaultSlots};
std::atomic<uint32_t> s_failed{0};  // 打不开的字号（文件不在等）；换卡后清零重试
std::atomic<bool> s_file_missing[kFileCount] = {};
std::atomic<bool> s_open_running{false};
lv_font_t s_views[kSlotCount];
std::atomic<bool> s_view_ready[kSlotCount] = {};

std::shared_ptr<FontSet> CurrentSet() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_set;
}

const lv_font_t* SlotSource(const lv_font_t* view, std::shared_ptr<FontSet>& owner) {
    const auto* spec = static_cast<const SlotSpec*>(view->dsc);
    const size_t slot = static_cast<size_t>(spec - kSlots);
    if (slot >= kSlotCount) {
        return nullptr;
    }
    owner = CurrentSet();
    TtfRuntime* runtime = owner ? owner->fonts[slot].load(std::memory_order_acquire) : nullptr;
    return runtime ? TtfRuntimeFont(runtime) : nullptr;
}

bool ViewMetrics(const lv_font_t* view, lv_font_glyph_dsc_t* out, uint32_t letter, uint32_t next) {
    std::shared_ptr<FontSet> owner;
    const lv_font_t* source = SlotSource(view, owner);
    return source != nullptr && source->get_glyph_dsc(source, out, letter, next);
}

const void* ViewBitmap(lv_font_glyph_dsc_t* glyph, lv_draw_buf_t* out) {
    std::shared_ptr<FontSet> owner;
    const lv_font_t* source = SlotSource(glyph->resolved_font, owner);
    if (source == nullptr) {
        return nullptr;
    }
    lv_font_glyph_dsc_t original = *glyph;
    original.resolved_font = source;
    return source->get_glyph_bitmap(&original, out);
}

std::atomic<bool> s_force_builtin{false};  // 调试：当作 SD 字体不可用（模拟待机）

bool SetUsable(const std::shared_ptr<FontSet>& set) {
    return set && set->generation == SdAccessMediaGeneration() && !SdAccessIsQuiescing() &&
           !s_force_builtin.load(std::memory_order_relaxed);
}

bool SlotUsable(uint8_t slot) {
    if (slot >= kSlotCount || !s_view_ready[slot].load(std::memory_order_acquire)) {
        return false;
    }
    const auto set = CurrentSet();
    return SetUsable(set) && set->fonts[slot].load(std::memory_order_acquire) != nullptr;
}

void OpenTask(void*) {
    MuseFontsOpen();
    s_open_running.store(false);
    vTaskDeleteWithCaps(nullptr);
}

// 有被取用但没打开的字号：起后台任务打开（UI 任务里不读卡）
void RequestSlot(uint8_t slot) {
    if (slot >= kSlotCount) {
        return;
    }
    const uint32_t bit = 1u << slot;
    const auto set = CurrentSet();
    if (set && set->generation == SdAccessMediaGeneration() &&
        ((s_failed.load() & bit) != 0 || s_file_missing[kSlots[slot].file].load())) {
        return;  // 这张卡上已经试过：文件不在或打不开
    }
    s_wanted.fetch_or(bit);
    // 排版时会连着取很多次字体：限频，SD 暂时不可用时也不至于反复起任务
    static std::atomic<int64_t> last_us{0};
    const int64_t now = esp_timer_get_time();
    const int64_t last = last_us.load();
    if (SdAccessIsQuiescing() || (last != 0 && now - last < 10LL * 1000000) || s_open_running.exchange(true)) {
        return;
    }
    last_us.store(now);
    if (FirmwareCreateTask(OpenTask, "muse_font", 6 * 1024, nullptr, tskIDLE_PRIORITY + 1, nullptr, tskNO_AFFINITY,
                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_open_running.store(false);
    }
}

}  // namespace

const lv_font_t* MuseUiFont(MuseFontRole role, MuseScene scene) {
    const RoleSpec& spec = Spec(role, scene);
    if (spec.slot != kBuiltin) {
        if (SlotUsable(spec.slot)) {
            return &s_views[spec.slot];
        }
        RequestSlot(spec.slot);
    }
    return UiFont(spec.builtin);
}

lv_coord_t MuseUiLinePitch(MuseFontRole role, MuseScene scene) {
    const RoleSpec& spec = Spec(role, scene);
    if (spec.slot != kBuiltin && SlotUsable(spec.slot)) {
        return spec.pitch;
    }
    const lv_font_t* font = UiFont(spec.builtin);
    const int builtin_px = spec.builtin == UiFontRole::Caption || spec.builtin == UiFontRole::CaptionEmphasis ? 25 : 30;
    const int design_px = spec.slot != kBuiltin ? kSlots[spec.slot].size : builtin_px;
    const lv_coord_t scaled = static_cast<lv_coord_t>((spec.pitch * builtin_px + design_px / 2) / design_px);
    return scaled > font->line_height ? scaled : font->line_height;
}

bool MuseUiFontIsTtf(MuseFontRole role, MuseScene scene) {
    const RoleSpec& spec = Spec(role, scene);
    return spec.slot != kBuiltin && SlotUsable(spec.slot);
}

void MuseFontsForceBuiltin(bool on) {
    s_force_builtin.store(on, std::memory_order_relaxed);
}

bool MuseFontsUsable() {
    const auto set = CurrentSet();
    return SetUsable(set) && set->fonts[kBold60].load() != nullptr && set->fonts[kSerif27].load() != nullptr;
}

static bool OpenLocked() try {
    if (SdAccessIsQuiescing()) {
        return false;
    }
    const unsigned generation = SdAccessMediaGeneration();
    std::shared_ptr<FontSet> set = CurrentSet();
    if (!set || set->generation != generation) {
        set = std::make_shared<FontSet>();
        set->generation = generation;
        s_failed.store(0);
        for (auto& missing : s_file_missing) {
            missing.store(false);
        }
    }
    const uint32_t wanted = s_wanted.load();
    bool changed = false;
    for (uint8_t slot = 0; slot < kSlotCount; ++slot) {
        const uint32_t bit = 1u << slot;
        if (!(wanted & bit) || set->fonts[slot].load() != nullptr || (s_failed.load() & bit) ||
            s_file_missing[kSlots[slot].file].load()) {
            continue;
        }
        SdAccessTransaction access;
        if (!access || SdAccessMediaGeneration() != generation) {
            ESP_LOGW(kTag, "operation=open result=sd_unavailable");
            return false;
        }
        char path[SD_FILE_PATH_CAPACITY];
        std::snprintf(path, sizeof(path), "%s/%s", SD_PATH_FONT_SRC, kFiles[kSlots[slot].file]);
        FILE* probe = std::fopen(path, "rb");
        if (probe == nullptr) {
            s_file_missing[kSlots[slot].file].store(true);
            ESP_LOGW(kTag, "operation=open file=%s result=missing", kFiles[kSlots[slot].file]);
            continue;
        }
        std::fclose(probe);
        int error = 0;
        TtfRuntime* runtime = TtfRuntimeOpen(path, kSlots[slot].size, TtfRuntimeUse::Display, &error);
        if (runtime == nullptr) {
            s_failed.fetch_or(bit);
            ESP_LOGW(kTag, "operation=open file=%s size=%d result=failed error=%d", kFiles[kSlots[slot].file],
                     kSlots[slot].size, error);
            continue;
        }
        const lv_font_t* source = TtfRuntimeFont(runtime);
        lv_font_t& view = s_views[slot];
        if (!s_view_ready[slot].load()) {
            // 视图地址永久不变；度量取第一次打开的实例（同一文件同一字号，换卡后也一样）
            view = *source;
            view.dsc = &kSlots[slot];
            view.get_glyph_dsc = ViewMetrics;
            view.get_glyph_bitmap = ViewBitmap;
            view.release_glyph = nullptr;
            view.fallback = UiFont(kSlots[slot].size >= 30 ? UiFontRole::Large : UiFontRole::Caption);
            view.static_bitmap = 0;
        }
        set->fonts[slot].store(runtime, std::memory_order_release);
        s_view_ready[slot].store(true, std::memory_order_release);
        changed = true;
        ESP_LOGI(kTag, "operation=open file=%s size=%d line_height=%d", kFiles[kSlots[slot].file], kSlots[slot].size,
                 static_cast<int>(source->line_height));
    }
    if (changed || CurrentSet() != set) {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_set = set;
    }
    return MuseFontsUsable();
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=open result=no_memory");
    return false;
}

bool MuseFontsOpen() {
    std::lock_guard<std::mutex> open_lock(s_open_mutex);
    return OpenLocked();
}

bool MuseFontsTryOpen() {
    std::unique_lock<std::mutex> open_lock(s_open_mutex, std::try_to_lock);
    if (!open_lock.owns_lock()) {
        return MuseFontsUsable();  // 后台正在打开：不等
    }
    return OpenLocked();
}

bool MuseFontsPrewarm(MuseFontRole role, MuseScene scene, const uint32_t* codepoints, size_t count,
                      const std::atomic<bool>* cancelled) {
    const RoleSpec& spec = Spec(role, scene);
    if (spec.slot == kBuiltin || count == 0) {
        return true;
    }
    const auto set = CurrentSet();
    TtfRuntime* runtime = SetUsable(set) ? set->fonts[spec.slot].load() : nullptr;
    return runtime == nullptr || TtfRuntimePrewarm(runtime, codepoints, count, cancelled);
}

MuseFontsStatus MuseFontsGetStatus() {
    MuseFontsStatus status;
    status.usable = MuseFontsUsable();
    status.bold_missing = s_file_missing[kFileBold].load();
    status.serif_missing = s_file_missing[kFileSerif].load();
    status.regular_missing = s_file_missing[kFileRegular].load();
    if (const auto set = CurrentSet()) {
        for (const auto& font : set->fonts) {
            status.opened += font.load() != nullptr ? 1 : 0;
        }
    }
    return status;
}
