#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <lvgl.h>

/**
 * Muse 界面字体：按「角色 × 场景」取字体。大字号来自 SD 上的 Noto 字体（运行时 TTF，按次读文件，
 * 不长期占用 SD 句柄），字体文件不在或 SD 不可用时回退内置 25/30px（版式不变，只是字小）。
 *
 * SD 文件（放在 metalio/e-ink/fonts_ttf/）：
 *   NotoSansSC-Bold.otf      粗体 60 / 40 / 36 / 30
 *   NotoSerifSC-Regular.otf  衬线 27 / 25
 *   NotoSansSC-Regular.otf   黑体常规 30（只给 VoiceBody；可选）
 *
 * 返回的 lv_font_t 指针在整个运行期稳定（换卡后重新打开也不变），控件可以长期引用。
 * MuseUiFont 等取字体的接口只在 UI 任务调用；打开与预热在后台任务里做（见 MuseFontsOpen）。
 */

enum class MuseFontRole : uint8_t {
    Hero,       // 头条大标题
    Masthead,   // 刊头（「豆米 · 每日要点」）
    Title,      // 次要条目标题、详情标题
    Body,       // 头条正文、详情正文（衬线）
    Detail,     // 次要条目的两行说明（衬线）
    Meta,       // 编号、分栏小标、日期等（内置 25）
    MetaBold,   // 黑底白字分栏标签、编号（内置 25 粗）
    Caption,    // 状态行、页签等辅助文字（内置 25）
    VoiceHero,  // 语音对话里的大字（粗体 40）
    VoiceBody,  // 语音对话正文（黑体常规 30）
    Count,
};

enum class MuseScene : uint8_t {
    App,               // Muse 应用内：近距离手持阅读，字号克制（头条 40、条目标题 30、说明 25）
    StandbyPortrait,   // 待机桌搭（竖屏）：远看，原型的大字号（头条 60、条目标题 40）
    StandbyLandscape,  // 待机桌搭（横屏）：头条 60、条目标题 36
};

/** @brief 取字体；SD 字体不可用时返回内置回退。只在 UI 任务调用。 */
const lv_font_t* MuseUiFont(MuseFontRole role, MuseScene scene = MuseScene::App);

/**
 * @brief 该角色建议的行距（相邻两行基线间距，像素）：应用内约 1.5～1.6 倍字号，待机按原型。
 *        回退到内置字体时不小于其行高。
 */
lv_coord_t MuseUiLinePitch(MuseFontRole role, MuseScene scene = MuseScene::App);

/** @brief 该角色当前是否用上了 SD 字体。 */
bool MuseUiFontIsTtf(MuseFontRole role, MuseScene scene = MuseScene::App);

/**
 * @brief SD 字体能否用于渲染：已打开、介质未换过、未在待机停放。任意任务可调。
 *        「介质」按 SdAccessMediaGeneration 判断：待机停放 SD 后原样恢复不算换卡，已打开的字体与字形缓存继续用。
 */
bool MuseFontsUsable();

/** @brief 调试：on 期间按 SD 字体不可用处理（MuseUiFont 全部回退内置字体），模拟待机里 SD 停放后的样子。 */
void MuseFontsForceBuiltin(bool on);

/**
 * @brief 打开 SD 字体（已打开且 SD 没换过则直接返回）。同步执行，可能耗时数百毫秒；
 *        须在后台任务里调用（PSRAM 栈即可，不碰 NVS）。
 * @return 至少粗体与衬线可用时返回 true
 */
bool MuseFontsOpen();

/** @brief 同 MuseFontsOpen，但已有打开在进行（后台准备）时不等待、直接返回当前是否可用。进待机路径用。 */
bool MuseFontsTryOpen();

/**
 * @brief 把码点预热进某个角色所用字体的字形缓存（同步；后台任务调用）。角色用的是内置字体时直接返回 true。
 *        预热后渲染这些字不再读卡。
 */
bool MuseFontsPrewarm(MuseFontRole role, MuseScene scene, const uint32_t* codepoints, size_t count,
                      const std::atomic<bool>* cancelled = nullptr);

struct MuseFontsStatus {
    bool usable = false;
    bool bold_missing = false;     // NotoSansSC-Bold.otf 打不开
    bool serif_missing = false;    // NotoSerifSC-Regular.otf 打不开
    bool regular_missing = false;  // NotoSansSC-Regular.otf 打不开（只影响 VoiceBody）
    unsigned opened = 0;           // 已打开的字号实例数
};

MuseFontsStatus MuseFontsGetStatus();
