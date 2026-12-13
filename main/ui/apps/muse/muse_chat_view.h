#pragma once

#include <lvgl.h>

// Muse 应用的「对话」视图：会话列表、单个会话的对话、全屏语音模式三种模式。
// 只在 UI 任务里调用；数据全部来自 business/muse/muse_chat.h 的内存快照。

// 字号角色：现在都映射到内置 25/30px（UiFont），以后接 SD 上的 TTF 时只改 MuseUiFont 的映射。
enum class MuseFontRole : uint8_t {
    Title,      // 列表行标题（30 粗体）
    Body,       // 对话正文、预览（25）
    Strong,     // 发送者小标「豆米」、当前页签（25 粗体）
    Meta,       // 时间、标签、状态行（小号）
    Caption,    // 辅助说明（小号）
    VoiceHero,  // 语音模式的核心状态字「正在听…」（30 粗体）
    VoiceBody,  // 语音模式的回答正文（30 粗体）
};

const lv_font_t* MuseUiFont(MuseFontRole role);

struct MuseChatViewHost {
    void (*rebuild)() = nullptr;    // 请页面在下一轮 UI 重建「对话」视图（模式或全屏状态变了）
    void (*show_chat)() = nullptr;  // 请页面切到「对话」视图（从别的视图长按 AI 键进语音模式）
};

/** @brief 页面创建时登记回调。 */
void MuseChatViewSetHost(const MuseChatViewHost& host);

/** @brief 在 parent（页面的内容区）里搭当前模式的界面。 */
void MuseChatViewBuild(lv_obj_t* parent, lv_coord_t width, lv_coord_t height);

/** @brief 内容区要被清掉之前调用：丢掉控件指针（不改模式）。 */
void MuseChatViewDetach();

/**
 * @brief 页面的轮询（约 500ms），不管当前是不是「对话」视图都调用：visible 时按需局部刷新；
 *        另外取走业务层排着的界面请求（调试通道的切会话、进出语音模式）。
 */
void MuseChatViewPoll(bool visible);

/** @brief 语音模式全屏：页面要藏起标题行与底栏。 */
bool MuseChatViewFullscreen();

/** @brief 标题行文字（会话名、「会话」）。 */
const char* MuseChatViewTitle();

/** @brief 返回键：对话 → 会话列表，语音模式 → 退出；已在会话列表返回 false（离开页面）。 */
bool MuseChatViewBack();

/** @brief 翻页：delta < 0 往更早，> 0 往更新。翻不动返回 false。 */
bool MuseChatViewPage(int delta);

/**
 * @brief AI 键（「按住说话」键）的按下/抬起。visible 表示「对话」视图正在显示：
 *        对话模式里按住即录语音便签；语音模式里按住说话、朗读时按下即打断并开始下一轮；
 *        会话列表和 Muse 的其他视图里长按进入语音模式并开始说话。
 */
void MuseChatViewTalkKey(bool pressed, bool visible);

/** @brief 进入 / 退出语音模式（调试通道也用）。进入时若「对话」视图不在显示，会请页面切过来。 */
void MuseChatViewEnterVoice();
void MuseChatViewExitVoice();
bool MuseChatViewInVoice();

/** @brief 标题行右上角的「…」菜单是否可用（正在看某个会话时）。 */
bool MuseChatViewHasMenu();

/** @brief 打开当前会话的菜单：从列表移除（旁聊）、清空本机记录。 */
void MuseChatViewMenu();

/** @brief 离开页面或进待机：停录音、退出语音模式、归还电源需求。 */
void MuseChatViewLeave();
