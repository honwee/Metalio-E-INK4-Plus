// Muse 应用的「对话」视图：会话列表 / 对话 / 语音模式，见 muse_chat_view.h。
// 全部在 UI 任务里运行；数据只读 business/muse/muse_chat.h 的内存快照，网络、音频、NVS 都在业务层的任务里。
//
// 墨水屏的刷新策略：
//   - 对话正文只在内容变化时重画，流式回复节流到每 1.5 秒一次（新消息、回复完成这类结构变化立即画）；
//   - 翻到较早的页时不跟着新内容重画，只在状态行提示「有新消息」；
//   - 状态行（思考中、录音中 N 秒）与语音模式的音量条只改自己的小控件，随页面轮询（约 500ms）更新。
#include "ui/apps/muse/muse_chat_view.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <new>
#include <optional>
#include <string>
#include <vector>
#include <esp_log.h>
#include <esp_timer.h>
#include "assets/lang_config.h"
#include "business/muse/muse_chat.h"
#include "business/muse/muse_service.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/screen_gesture.h"
#include "ui/common/widgets/ime/zh_CN/screen_pinyin_input.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_text.h"
#include "ui/common/widgets/text_flow.h"

static constexpr const char* kTag = "MuseChatUi";
static constexpr lv_coord_t kPad = UiSx(18);
static constexpr lv_coord_t kGap = UiSy(16);
static constexpr int64_t kRenderThrottleUs = 1500000;   // 流式回复最多每 1.5 秒重画一次
static constexpr uint32_t kLongPressMs = 600;            // 会话列表等处长按 AI 键进语音模式
static constexpr int kBars = 12;

// ---- 字号 ---------------------------------------------------------------------------

const lv_font_t* MuseUiFont(MuseFontRole role) {
    switch (role) {
        case MuseFontRole::Title:
        case MuseFontRole::VoiceHero:
        case MuseFontRole::VoiceBody:
            return UiFont(UiFontRole::LargeEmphasis);
        case MuseFontRole::Strong:
            return UiFont(UiFontRole::Emphasis);
        case MuseFontRole::Meta:
        case MuseFontRole::Caption:
            return UiFont(UiFontRole::Caption);
        case MuseFontRole::Body:
        default:
            return UiFont(UiFontRole::Body);
    }
}

// ---- 文案（只有这个视图用，不进全局语言表，免得和别的改动冲突） ------------------------

static bool Zh() {
    const char* lang = LangCurrent();
    return !lang || std::strncmp(lang, "zh", 2) == 0;
}
static const char* T(const char* zh, const char* en) {
    return Zh() ? zh : en;
}

// ---- 状态 ---------------------------------------------------------------------------

enum class Mode : uint8_t { Conversation, Sessions, Voice };

struct Ui {
    lv_obj_t* root = nullptr;
    lv_coord_t width = 0;
    lv_coord_t height = 0;
    // 对话
    lv_obj_t* conv = nullptr;          // 消息区
    lv_obj_t* status = nullptr;        // 状态行左侧
    lv_obj_t* status_right = nullptr;  // 状态行右侧（翻页、语音模式入口）
    lv_obj_t* mic = nullptr;
    lv_obj_t* mic_label = nullptr;
    lv_obj_t* keyboard_panel = nullptr;
    lv_obj_t* input = nullptr;
    // 会话列表
    lv_obj_t* list = nullptr;
    lv_obj_t* list_status = nullptr;
    // 语音模式
    lv_obj_t* voice_bars[kBars] = {};
    lv_obj_t* voice_detail = nullptr;  // 聆听：秒数；思考：活动状态
    lv_obj_t* voice_foot = nullptr;    // 回答：朗读中 / 接收中
    lv_obj_t* voice_user = nullptr;    // 思考：你：……（语音转写到了再补上）
    lv_obj_t* voice_answer = nullptr;  // 回答：正文末尾几行
};

static Ui s_ui;
static Mode s_mode = Mode::Conversation;
static Mode s_mode_before_voice = Mode::Conversation;
static MuseChatViewHost s_host;
static int s_page = 0;                 // 对话分页：0 = 最新一页
static int s_page_count = 1;
static lv_coord_t s_conv_h = 0;        // 消息区高度
static uint32_t s_rendered_version = 0;
static int64_t s_rendered_us = 0;
static size_t s_rendered_entries = 0;
static bool s_rendered_last_done = true;
static MuseChatPhase s_rendered_phase = MuseChatPhase::Idle;
static bool s_new_below = false;       // 看较早的页时来了新内容
static std::string s_status_text;
static std::string s_status_right_text;
static std::string s_title;
static uint32_t s_sessions_sig = 0;    // 会话列表内容的签名，变了才重建
static bool s_sessions_loading_shown = false;
// 语音模式
enum class VoiceState : uint8_t { Idle, Listening, Thinking, Answering };
static VoiceState s_voice_state = VoiceState::Idle;
static uint32_t s_voice_sig = 0;
static int64_t s_voice_rendered_us = 0;
static uint8_t s_levels[kBars] = {};
static std::string s_voice_user_text;
static std::string s_voice_detail_text;
static std::string s_voice_foot_text;
static std::string s_voice_answer_text;
static int s_voice_answer_lines = 4;
static lv_coord_t s_bar_base = 0;                     // 音量条的底边
static std::optional<PowerNeedHold> s_voice_awake;  // 语音模式期间禁止无操作待机
static bool s_mic_held = false;                       // 屏幕上的麦克风/圆环正按着
// AI 键长按
static lv_timer_t* s_long_timer = nullptr;
static bool s_key_down = false;
static bool s_key_recording = false;  // 这次按键开始了录音

static void Rebuild() {
    if (s_host.rebuild) {
        s_host.rebuild();
    }
}

static std::string ShortMuseName() {
    const MuseServiceStatus status = MuseServiceGetStatus();
    std::string name = status.muse_name;
    const size_t paren = name.find(" (");
    if (paren != std::string::npos && paren > 0) {
        name.resize(paren);
    }
    return name.empty() ? std::string(T("Muse", "Muse")) : name;
}

static std::string SessionTitle(const MuseChatStatus& status) {
    if (status.session.empty()) {
        return T("主聊天", "Main chat");
    }
    std::string title = status.title.empty() ? std::string(T("旁聊", "Side chat")) : status.title;
    // 标题行左边只有半屏：最多约 10 个汉字
    constexpr size_t kMaxBytes = 30;
    if (title.size() > kMaxBytes) {
        size_t n = kMaxBytes;
        while (n > 0 && (static_cast<unsigned char>(title[n]) & 0xC0) == 0x80) {
            --n;
        }
        title.resize(n);
        title.append("…");
    }
    return title;
}

static const char* ErrorText(MuseChatError error) {
    switch (error) {
        case MuseChatError::NotConnected:
            return T("Muse 未连接", "Muse is not connected");
        case MuseChatError::Busy:
            return T("上一条还在发送", "Still sending the last message");
        case MuseChatError::MicUnavailable:
            return T("麦克风暂不可用", "Microphone unavailable");
        case MuseChatError::TooShort:
            return T("说话时间太短", "Too short");
        case MuseChatError::SendFailed:
            return T("发送失败，请重试", "Send failed, try again");
        case MuseChatError::Rejected:
            return T("Muse 没有接受这条消息", "Muse refused the message");
        case MuseChatError::NoReply:
            return T("没有等到回复", "No reply");
        case MuseChatError::NoMemory:
            return T("内存不足", "Out of memory");
        case MuseChatError::TooLong:
            return T("内容太长", "Too long");
        case MuseChatError::None:
        default:
            return "";
    }
}

static lv_obj_t* Box(lv_obj_t* parent, lv_coord_t w, lv_coord_t h) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, w, h);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_CLICKABLE);
    return box;
}

static lv_obj_t* Label(lv_obj_t* parent, const char* text, const lv_font_t* font) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}

static void Rule(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t thickness) {
    lv_obj_t* rule = Box(parent, w, thickness);
    lv_obj_set_pos(rule, x, y);
    lv_obj_set_style_bg_color(rule, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
}

static void SetLabel(lv_obj_t* label, std::string& shown, const std::string& text) {
    if (label != nullptr && shown != text) {
        shown = text;
        lv_label_set_text(label, shown.c_str());
    }
}

// 服务端的时间文本 → 列表右侧的短时间：今天显示「时:分」，否则「月-日」
static std::string ShortWhen(const std::string& when) {
    if (when.empty()) {
        return {};
    }
    std::tm date{};
    bool have = false;
    if (when[0] == '0' && when.find('.') != std::string::npos) {
        // 本机把数字时间戳存成了补零的定长文本（muse_chat.cc）
        const double epoch = std::atof(when.c_str());
        std::time_t t = static_cast<std::time_t>(epoch > 1e11 ? epoch / 1000 : epoch);
        localtime_r(&t, &date);
        have = true;
    } else if (when.size() >= 16 && when[4] == '-' && (when[10] == 'T' || when[10] == ' ')) {
        date.tm_year = std::atoi(when.substr(0, 4).c_str()) - 1900;
        date.tm_mon = std::atoi(when.substr(5, 2).c_str()) - 1;
        date.tm_mday = std::atoi(when.substr(8, 2).c_str());
        date.tm_hour = std::atoi(when.substr(11, 2).c_str());
        date.tm_min = std::atoi(when.substr(14, 2).c_str());
        have = true;
    }
    if (!have) {
        return {};
    }
    const std::time_t now = std::time(nullptr);
    std::tm today{};
    localtime_r(&now, &today);
    char text[24];
    if (date.tm_year == today.tm_year && date.tm_yday == today.tm_yday && date.tm_mon == today.tm_mon &&
        date.tm_mday == today.tm_mday) {
        std::snprintf(text, sizeof(text), "%02d:%02d", date.tm_hour, date.tm_min);
    } else {
        std::snprintf(text, sizeof(text), "%02d-%02d", date.tm_mon + 1, date.tm_mday);
    }
    return text;
}

// ---- 文字输入（拼音键盘覆盖层） -------------------------------------------------------

using InputDone = void (*)(const std::string& text);
static InputDone s_input_done = nullptr;

static void CloseKeyboard() {
    if (s_ui.keyboard_panel != nullptr) {
        lv_obj_t* panel = s_ui.keyboard_panel;
        s_ui.keyboard_panel = nullptr;
        s_ui.input = nullptr;
        lv_obj_delete(panel);
    }
}

static void OpenKeyboard(const char* placeholder, InputDone done) {
    if (s_ui.root == nullptr || s_ui.keyboard_panel != nullptr) {
        return;
    }
    lv_obj_t* screen = lv_obj_get_screen(s_ui.root);
    lv_obj_t* panel = lv_obj_create(screen);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, lv_pct(100), lv_pct(100));
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    s_ui.keyboard_panel = panel;
    s_input_done = done;
    const lv_coord_t screen_h = lv_obj_get_height(screen);
    const lv_coord_t keyboard_top = screen_h - ScreenPinyinInputPreferredHeight();
    const lv_coord_t field_h = UiSy(72);
    // 输入框贴在键盘上方，白底黑框
    const lv_coord_t field_y = keyboard_top - field_h - 2 * UiSy(10);
    lv_obj_t* field = Box(panel, LV_HOR_RES, field_h + 2 * UiSy(10));
    lv_obj_set_pos(field, 0, field_y);
    lv_obj_set_style_bg_color(field, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(field, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(field, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(field, 2, 0);
    lv_obj_set_style_border_color(field, UiColorForeground(), 0);
    lv_obj_t* input = lv_textarea_create(field);
    lv_obj_remove_style_all(input);
    const lv_font_t* font = MuseUiFont(MuseFontRole::Body);
    lv_obj_set_style_text_font(input, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(input, UiColorForeground(), LV_PART_MAIN);
    const lv_coord_t space = std::max<lv_coord_t>(0, field_h - lv_font_get_line_height(font));
    lv_obj_set_style_pad_top(input, space / 2, LV_PART_MAIN);
    lv_obj_set_style_pad_bottom(input, space - space / 2, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(input, UiSx(12), LV_PART_MAIN);
    lv_obj_set_style_border_width(input, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(input, UiColorForeground(), LV_PART_MAIN);
    lv_obj_set_style_radius(input, UiSx(10), LV_PART_MAIN);
    lv_textarea_set_one_line(input, true);
    lv_textarea_set_max_length(input, 600);
    lv_obj_set_size(input, LV_HOR_RES - 2 * kPad, field_h);
    lv_obj_set_pos(input, kPad, UiSy(10));
    lv_obj_set_scroll_dir(input, LV_DIR_HOR);
    lv_textarea_set_placeholder_text(input, placeholder);
    lv_obj_set_style_border_color(input, UiColorForeground(), LV_PART_CURSOR);
    lv_obj_set_style_border_width(input, 2, LV_PART_CURSOR);
    lv_obj_set_style_border_side(input, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
    lv_obj_set_style_anim_duration(input, 0, LV_PART_CURSOR);
    lv_obj_add_state(input, LV_STATE_FOCUSED);
    s_ui.input = input;
    // 输入框上方点一下收起
    lv_obj_t* dismiss = Box(panel, LV_HOR_RES, field_y);
    lv_obj_add_flag(dismiss, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(dismiss, [](lv_event_t*) { CloseKeyboard(); }, LV_EVENT_CLICKED, nullptr);
    if (ScreenPinyinInputCreate(panel, input, [] {
            if (s_ui.input == nullptr) {
                return;
            }
            const std::string text = lv_textarea_get_text(s_ui.input);
            const InputDone done = s_input_done;
            CloseKeyboard();
            if (done) {
                done(text);
            }
        }) == nullptr) {
        CloseKeyboard();
        ScreenShowToast(T("内存不足", "Out of memory"));
    }
}

// ---- 对话：分页排版 ---------------------------------------------------------------------

// 一条消息排好的样子：头（发送者小标或状态）、断好的行
struct Block {
    const MuseChatEntry* entry = nullptr;
    bool user = false;
    std::string head;                  // 豆米的发送者小标；用户消息为空
    std::string foot;                  // 用户消息下的「发送中」「未发出」
    std::string text;                  // 断行用的正文（流式时可能是「…」）
    std::vector<TextFlowLine> lines;
};

// 一行：属于哪个块、块里第几行（-1 = 头，-2 = 尾），占多高
struct Row {
    int block = 0;
    int line = 0;
    lv_coord_t height = 0;
};

static lv_coord_t BubbleMaxWidth() {
    return s_ui.width * 3 / 4;
}

static lv_coord_t BubblePadX() {
    return UiSx(16);
}

static lv_coord_t BubblePadY() {
    return UiSy(10);
}

static lv_coord_t LineSpace() {
    return UiSy(8);
}

static std::vector<Block> BuildBlocks(const std::vector<MuseChatEntry>& entries, const std::string& name) {
    std::vector<Block> blocks;
    blocks.reserve(entries.size());
    const lv_font_t* body = MuseUiFont(MuseFontRole::Body);
    const lv_coord_t bot_w = s_ui.width - 2 * kPad;
    const lv_coord_t user_w = BubbleMaxWidth() - 2 * BubblePadX();
    for (const auto& entry : entries) {
        Block block;
        block.entry = &entry;
        block.user = entry.role == MuseChatRole::User;
        if (block.user) {
            block.text = entry.text;
            if (entry.voice && entry.text.find('"') != std::string::npos && entry.text.size() < 8) {
                // 还没有转写：显示「语音 N"」
                block.text = std::string(T("语音 ", "Voice ")) + entry.text;
            }
            if (entry.pending) {
                block.foot = T("发送中…", "Sending…");
            } else if (entry.failed) {
                block.foot = T("未发出", "Not sent");
            }
        } else {
            block.head = name;
            block.text = entry.text.empty() ? std::string("…") : entry.text;
        }
        block.lines = TextFlowBreak(block.text.c_str(), body, block.user ? user_w : bot_w);
        if (block.lines.empty()) {
            block.lines = TextFlowBreak(" ", body, bot_w);
        }
        blocks.push_back(std::move(block));
    }
    return blocks;
}

static std::vector<Row> BuildRows(const std::vector<Block>& blocks) {
    std::vector<Row> rows;
    const lv_coord_t pitch = MuseUiFont(MuseFontRole::Body)->line_height + LineSpace();
    const lv_coord_t head_h = MuseUiFont(MuseFontRole::Strong)->line_height + UiSy(4);
    const lv_coord_t foot_h = MuseUiFont(MuseFontRole::Meta)->line_height + UiSy(2);
    for (int b = 0; b < static_cast<int>(blocks.size()); ++b) {
        const Block& block = blocks[b];
        if (!block.head.empty()) {
            rows.push_back({b, -1, head_h});
        }
        const int n = static_cast<int>(block.lines.size());
        for (int i = 0; i < n; ++i) {
            lv_coord_t h = pitch;
            if (block.user && i == 0) {
                h += BubblePadY();
            }
            if (block.user && i == n - 1) {
                h += BubblePadY();
            }
            if (i == n - 1 && block.foot.empty()) {
                h += kGap;  // 块与块之间
            }
            rows.push_back({b, i, h});
        }
        if (!block.foot.empty()) {
            rows.push_back({b, -2, foot_h + kGap});
        }
    }
    return rows;
}

// 从末尾往前切页：pages[i] = 第 i 页（0 = 最新）的首行下标
static std::vector<int> SplitPages(const std::vector<Row>& rows, lv_coord_t height) {
    std::vector<int> starts;
    int end = static_cast<int>(rows.size());
    while (end > 0) {
        lv_coord_t used = 0;
        int start = end;
        while (start > 0 && used + rows[start - 1].height <= height) {
            used += rows[start - 1].height;
            --start;
        }
        if (start == end) {
            start = end - 1;  // 一行比整页还高：硬放
        }
        starts.push_back(start);
        end = start;
    }
    if (starts.empty()) {
        starts.push_back(0);
    }
    return starts;
}

static std::vector<std::string> s_render_ids;  // 这一页上可长按的消息 id（下标是控件的 user data）
static void OnMessageLongPressed(lv_event_t* event);

static void RenderConversation() {
    if (s_ui.conv == nullptr) {
        return;
    }
    s_render_ids.clear();
    lv_obj_clean(s_ui.conv);
    const std::vector<MuseChatEntry> entries = MuseChatGetEntries();
    const MuseChatStatus status = MuseChatGetStatus();
    s_rendered_version = status.version;
    s_rendered_us = esp_timer_get_time();
    s_rendered_entries = entries.size();
    s_rendered_last_done = entries.empty() || entries.back().done;
    s_rendered_phase = status.phase;
    s_new_below = false;
    const lv_coord_t area_h = s_conv_h;
    if (entries.empty()) {
        const char* hint = status.history_loading ? T("正在读取最近的对话…", "Loading recent messages…")
                                                   : T("还没有消息。输入文字，或按住麦克风 / AI 键说话。",
                                                       "No messages yet. Type, or hold the mic / AI key to talk.");
        lv_obj_t* label = Label(s_ui.conv, hint, MuseUiFont(MuseFontRole::Body));
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(label, s_ui.width - 2 * kPad);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
        s_page = 0;
        s_page_count = 1;
        return;
    }
    const std::vector<Block> blocks = BuildBlocks(entries, ShortMuseName());
    const std::vector<Row> rows = BuildRows(blocks);
    const std::vector<int> starts = SplitPages(rows, area_h - UiSy(8));
    s_page_count = static_cast<int>(starts.size());
    s_page = std::clamp(s_page, 0, s_page_count - 1);
    const int first = starts[s_page];
    const int last = s_page == 0 ? static_cast<int>(rows.size()) : starts[s_page - 1];
    const lv_font_t* body = MuseUiFont(MuseFontRole::Body);
    lv_coord_t y = UiSy(8);
    int r = first;
    while (r < last) {
        const int b = rows[r].block;
        const Block& block = blocks[b];
        // 这一页上属于同一块的连续行
        int line_first = -1;
        int line_count = 0;
        bool head = false;
        bool foot = false;
        lv_coord_t block_h = 0;
        while (r < last && rows[r].block == b) {
            if (rows[r].line == -1) {
                head = true;
            } else if (rows[r].line == -2) {
                foot = true;
            } else {
                if (line_first < 0) {
                    line_first = rows[r].line;
                }
                ++line_count;
            }
            block_h += rows[r].height;
            ++r;
        }
        lv_coord_t cy = y;
        if (head) {
            lv_obj_t* name = Label(s_ui.conv, block.head.c_str(), MuseUiFont(MuseFontRole::Strong));
            lv_obj_set_pos(name, kPad, cy);
            cy += MuseUiFont(MuseFontRole::Strong)->line_height + UiSy(4);
        }
        if (line_count > 0) {
            const std::string text = TextFlowJoin(block.text.c_str(), block.lines, line_first, line_count);
            if (block.user) {
                // 右对齐的黑底白字圆角块
                const bool top = line_first == 0;
                const bool bottom = line_first + line_count == static_cast<int>(block.lines.size());
                lv_obj_t* bubble = lv_obj_create(s_ui.conv);
                lv_obj_remove_style_all(bubble);
                lv_obj_clear_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_clear_flag(bubble, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_set_style_bg_color(bubble, block.entry->failed ? UiColorBackground() : UiColorForeground(), 0);
                lv_obj_set_style_bg_opa(bubble, LV_OPA_COVER, 0);
                lv_obj_set_style_border_width(bubble, 2, 0);
                lv_obj_set_style_border_color(bubble, UiColorForeground(), 0);
                lv_obj_set_style_radius(bubble, UiSx(14), 0);
                lv_obj_t* label = TextFlowLabel(bubble, text.c_str(), body, LineSpace());
                lv_obj_set_style_text_color(label, block.entry->failed ? UiColorForeground() : UiColorBackground(), 0);
                lv_obj_update_layout(label);
                const lv_coord_t text_w = lv_obj_get_width(label);
                const lv_coord_t text_h = line_count * (body->line_height + LineSpace()) - LineSpace();
                const lv_coord_t pad_top = top ? BubblePadY() : UiSy(4);
                const lv_coord_t pad_bottom = bottom ? BubblePadY() : UiSy(4);
                const lv_coord_t bubble_w = text_w + 2 * BubblePadX();
                lv_obj_set_size(bubble, bubble_w, text_h + pad_top + pad_bottom);
                lv_obj_set_pos(label, BubblePadX(), pad_top);
                lv_obj_set_pos(bubble, s_ui.width - kPad - bubble_w, cy);
            } else {
                lv_obj_t* label = TextFlowLabel(s_ui.conv, text.c_str(), body, LineSpace());
                lv_obj_set_pos(label, kPad, cy);
            }
        }
        if (foot) {
            lv_obj_t* note = Label(s_ui.conv, block.foot.c_str(), MuseUiFont(MuseFontRole::Meta));
            lv_obj_update_layout(note);
            lv_obj_set_pos(note, s_ui.width - kPad - lv_obj_get_width(note), y + block_h - kGap -
                                                                                MuseUiFont(MuseFontRole::Meta)->line_height);
        }
        // 长按这条消息 →「从本机隐藏」。透明的点按区，滑动手势照常交给消息区翻页
        if (!block.entry->id.empty() && !block.entry->pending) {
            lv_obj_t* hit = Box(s_ui.conv, s_ui.width, block_h);
            lv_obj_set_pos(hit, 0, y);
            lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_flag(hit, LV_OBJ_FLAG_GESTURE_BUBBLE);
            lv_obj_add_event_cb(hit, OnMessageLongPressed, LV_EVENT_LONG_PRESSED,
                                reinterpret_cast<void*>(static_cast<uintptr_t>(s_render_ids.size())));
            s_render_ids.push_back(block.entry->id);
        }
        y += block_h;
    }
}

static void ConvPageGesture(lv_event_t* event) {
    ScreenHandlePagedGesture(
        event, [](void*, int delta) { return MuseChatViewPage(delta); }, nullptr);
}

// 状态行：录音 > 发送 > 思考 > 回复 > 失败 > 订阅状态
static std::string StatusLine(const MuseChatStatus& status) {
    char text[200];
    switch (status.rec) {
        case MuseChatRecState::Starting:
            return T("准备录音…", "Starting the mic…");
        case MuseChatRecState::Recording:
            std::snprintf(text, sizeof(text), T("● 录音中 %u 秒 · 松开发送（最长 %u 秒）", "● Recording %us · release to send (max %us)"),
                          static_cast<unsigned>(status.record_ms / 1000),
                          static_cast<unsigned>(kMuseChatRecordMaxMs / 1000));
            return text;
        case MuseChatRecState::Stopping:
            return T("正在结束录音…", "Finishing…");
        case MuseChatRecState::Idle:
        default:
            break;
    }
    const std::string name = ShortMuseName();
    switch (status.phase) {
        case MuseChatPhase::Sending:
            return T("发送中…", "Sending…");
        case MuseChatPhase::Waiting:
            if (!status.activity_text.empty()) {
                return "··· " + status.activity_text;
            }
            std::snprintf(text, sizeof(text), T("··· %s正在思考…", "··· %s is thinking…"), name.c_str());
            return text;
        case MuseChatPhase::Replying:
            std::snprintf(text, sizeof(text), T("··· %s正在回复…", "··· %s is replying…"), name.c_str());
            return text;
        case MuseChatPhase::Failed:
            return ErrorText(status.error);
        case MuseChatPhase::Idle:
        default:
            break;
    }
    if (status.error != MuseChatError::None) {
        return ErrorText(status.error);
    }
    if (status.agent_busy) {
        // 别处（手机、电脑）发起的请求也会让它忙
        if (!status.activity_text.empty()) {
            return "··· " + status.activity_text;
        }
        std::snprintf(text, sizeof(text), T("··· %s正在忙…", "··· %s is working…"), name.c_str());
        return text;
    }
    if (status.tts_active) {
        return T("正在朗读 · 按 AI 键打断", "Speaking · press AI to stop");
    }
    switch (status.sub) {
        case MuseChatSubState::Opening:
        case MuseChatSubState::Retrying:
            return T("正在连接对话…", "Connecting to the chat…");
        case MuseChatSubState::Missing:
            return T("新旁聊：发出第一条消息后建立", "New side chat: starts with your first message");
        default:
            return "";
    }
}

static std::string StatusRight(const MuseChatStatus& status) {
    char text[64];
    if (s_page > 0) {
        if (s_new_below) {
            return T("有新消息 ↓", "New ↓");
        }
        std::snprintf(text, sizeof(text), "%d / %d", s_page_count - s_page, s_page_count);
        return text;
    }
    if (status.main_unseen > 0 && !status.session.empty()) {
        std::snprintf(text, sizeof(text), T("主聊天 %u 条新", "Main +%u"), static_cast<unsigned>(status.main_unseen));
        return text;
    }
    return T("语音模式", "Voice");
}

static void UpdateStatusLine(const MuseChatStatus& status) {
    SetLabel(s_ui.status, s_status_text, StatusLine(status));
    SetLabel(s_ui.status_right, s_status_right_text, StatusRight(status));
}

static void OnMicPressed(lv_event_t*) {
    s_mic_held = true;
    const MuseChatError error = MuseChatRecordStart();
    if (error != MuseChatError::None) {
        s_mic_held = false;
        ScreenShowToast(ErrorText(error));
    }
}

static void OnMicReleased(lv_event_t*) {
    if (s_mic_held) {
        s_mic_held = false;
        MuseChatRecordStop(true);
    }
}

static void OnSendText(const std::string& text) {
    const MuseChatError error = MuseChatSendText(text);
    if (error != MuseChatError::None && error != MuseChatError::TooShort) {
        ScreenShowToast(ErrorText(error));
    }
    s_page = 0;
}

static void BuildConversation() {
    const lv_coord_t width = s_ui.width;
    const lv_font_t* meta = MuseUiFont(MuseFontRole::Meta);
    const lv_coord_t input_h = UiSy(96);
    const lv_coord_t status_h = meta->line_height + UiSy(16);
    const lv_coord_t conv_h = s_ui.height - input_h - status_h;

    s_conv_h = conv_h;
    s_ui.conv = Box(s_ui.root, width, conv_h);
    lv_obj_set_pos(s_ui.conv, 0, 0);
    lv_obj_add_flag(s_ui.conv, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_ui.conv, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_ui.conv, ConvPageGesture, LV_EVENT_GESTURE, nullptr);

    // 状态行：上方一条细线
    Rule(s_ui.root, kPad, conv_h, width - 2 * kPad, 1);
    s_ui.status = Label(s_ui.root, "", meta);
    lv_label_set_long_mode(s_ui.status, LV_LABEL_LONG_DOT);
    lv_obj_set_size(s_ui.status, width * 2 / 3, meta->line_height);
    lv_obj_set_pos(s_ui.status, kPad, conv_h + UiSy(8));
    s_ui.status_right = Label(s_ui.root, "", meta);
    lv_obj_set_style_text_align(s_ui.status_right, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_size(s_ui.status_right, width / 3 - 2 * kPad + UiSx(20), meta->line_height);
    lv_obj_set_pos(s_ui.status_right, width * 2 / 3 + kPad - UiSx(20), conv_h + UiSy(8));
    lv_obj_add_flag(s_ui.status_right, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_ui.status_right, UiSy(14));
    HapticAttachClick(s_ui.status_right);
    lv_obj_add_event_cb(
        s_ui.status_right,
        [](lv_event_t*) {
            if (s_page > 0) {
                s_page = 0;
                RenderConversation();
                UpdateStatusLine(MuseChatGetStatus());
                return;
            }
            const MuseChatStatus status = MuseChatGetStatus();
            if (status.main_unseen > 0 && !status.session.empty()) {
                if (MuseChatOpenSession("")) {
                    s_page = 0;
                    Rebuild();
                }
                return;
            }
            MuseChatViewEnterVoice();
        },
        LV_EVENT_CLICKED, nullptr);
    s_status_text.clear();
    s_status_right_text.clear();

    // 输入条：圆角输入框（点开键盘）+ 圆形黑底麦克风（按住说话）
    const lv_coord_t bar_y = conv_h + status_h;
    const lv_coord_t mic_d = UiSy(72);
    const lv_coord_t field_w = width - 3 * kPad - mic_d;
    lv_obj_t* field = Box(s_ui.root, field_w, mic_d);
    lv_obj_set_pos(field, kPad, bar_y + (input_h - mic_d) / 2);
    lv_obj_set_style_border_width(field, 2, 0);
    lv_obj_set_style_border_color(field, UiColorForeground(), 0);
    lv_obj_set_style_radius(field, UiSx(12), 0);
    lv_obj_add_flag(field, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(field);
    lv_obj_add_event_cb(
        field, [](lv_event_t*) { OpenKeyboard(T("输入消息", "Message"), OnSendText); }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* hint = Label(field, T("输入或按住说话", "Type, or hold to talk"), MuseUiFont(MuseFontRole::Body));
    lv_obj_align(hint, LV_ALIGN_LEFT_MID, UiSx(16), 0);

    lv_obj_t* mic = Box(s_ui.root, mic_d, mic_d);
    s_ui.mic = mic;
    lv_obj_set_pos(mic, width - kPad - mic_d, bar_y + (input_h - mic_d) / 2);
    lv_obj_set_style_radius(mic, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(mic, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(mic, LV_OPA_COVER, 0);
    lv_obj_add_flag(mic, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(mic);
    lv_obj_add_event_cb(mic, OnMicPressed, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(mic, OnMicReleased, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(mic, OnMicReleased, LV_EVENT_PRESS_LOST, nullptr);
    // 麦克风图形：竖着的胶囊 + 底座
    lv_obj_t* capsule = Box(mic, mic_d / 4, mic_d * 2 / 5);
    lv_obj_set_style_radius(capsule, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(capsule, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(capsule, LV_OPA_COVER, 0);
    lv_obj_align(capsule, LV_ALIGN_CENTER, 0, -mic_d / 10);
    lv_obj_t* stand = Box(mic, 3, mic_d / 8);
    lv_obj_set_style_bg_color(stand, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(stand, LV_OPA_COVER, 0);
    lv_obj_align(stand, LV_ALIGN_CENTER, 0, mic_d / 5);
    lv_obj_t* base = Box(mic, mic_d / 4, 3);
    lv_obj_set_style_bg_color(base, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(base, LV_OPA_COVER, 0);
    lv_obj_align(base, LV_ALIGN_CENTER, 0, mic_d / 5 + mic_d / 16);

    RenderConversation();
    UpdateStatusLine(MuseChatGetStatus());
}

static void PollConversation(const MuseChatStatus& status) {
    UpdateStatusLine(status);
    if (status.version == s_rendered_version) {
        return;
    }
    const std::vector<MuseChatEntry> entries = MuseChatGetEntries();
    const bool structural = entries.size() != s_rendered_entries ||
                            (!entries.empty() && entries.back().done != s_rendered_last_done) ||
                            status.phase != s_rendered_phase;
    if (s_page > 0) {
        // 在看较早的内容：不重画，只提示
        if (structural && !s_new_below) {
            s_new_below = true;
            UpdateStatusLine(status);
        }
        s_rendered_version = status.version;
        return;
    }
    if (structural || esp_timer_get_time() - s_rendered_us >= kRenderThrottleUs) {
        RenderConversation();
        UpdateStatusLine(status);
    }
}

// ---- 会话列表 -------------------------------------------------------------------------

static std::vector<MuseChatSession> s_shown_sessions;

static uint32_t SessionsSignature(const std::vector<MuseChatSession>& sessions) {
    uint32_t h = 2166136261u;
    auto mix = [&h](const std::string& s) {
        for (unsigned char c : s) {
            h = (h ^ c) * 16777619u;
        }
        h = (h ^ 0xff) * 16777619u;
    };
    for (const auto& s : sessions) {
        mix(s.id);
        mix(s.title);
        mix(s.preview);
        mix(s.when);
    }
    return h;
}

static void OnSessionClicked(lv_event_t* event) {
    const size_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
    if (index >= s_shown_sessions.size()) {
        return;
    }
    const MuseChatSession session = s_shown_sessions[index];
    if (!MuseChatOpenSession(session.id, session.title)) {
        ScreenShowToast(T("上一条还在发送", "Still sending"));
        return;
    }
    s_mode = Mode::Conversation;
    s_page = 0;
    Rebuild();
}

// ---- 本机隐藏与清空（只影响本机显示，Muse 服务器上的记录不变） ---------------------------

static void FillSessionList();

static lv_obj_t* DialogParent() {
    return s_ui.root != nullptr ? lv_obj_get_screen(s_ui.root) : lv_screen_active();
}

static const char* HideErrorText(MuseChatHideResult result) {
    switch (result) {
        case MuseChatHideResult::Busy:
            return T("正在发送，请稍后再试", "Still sending, try again later");
        case MuseChatHideResult::NoClock:
            return T("时间还没同步，请稍后再试", "Clock not set yet, try again later");
        case MuseChatHideResult::Invalid:
        default:
            return T("这一项不能这样操作", "Can't do that here");
    }
}

static std::string Quoted(const std::string& title) {
    std::string shown = title;
    constexpr size_t kMaxBytes = 30;
    if (shown.size() > kMaxBytes) {
        size_t n = kMaxBytes;
        while (n > 0 && (static_cast<unsigned char>(shown[n]) & 0xC0) == 0x80) {
            --n;
        }
        shown.resize(n);
        shown.append("…");
    }
    return Zh() ? "「" + shown + "」" : "\"" + shown + "\"";
}

static void ConfirmRemove(const std::string& id, const std::string& title) {
    const std::string text =
        (Zh() ? "从列表移除" + Quoted(title) +
                    "？\n只是本机不再显示，即使之后有新消息也不会出现；不会删除 Muse 服务器上的记录，"
                    "如需彻底删除请在 Muse App 中操作。可在 Muse 设置里恢复。"
              : "Remove " + Quoted(title) +
                    " from the list?\nOnly this device stops showing it. Nothing is deleted on the Muse server; "
                    "to delete it for good, use the Muse app. You can restore it in Muse settings.");
    ScreenDialogAction actions[] = {
        {T("移除", "Remove"),
         [id] {
             const bool was_current = MuseChatGetStatus().session == id;
             const MuseChatHideResult result = MuseChatRemoveSession(id);
             if (result != MuseChatHideResult::Ok) {
                 ScreenShowToast(HideErrorText(result));
                 return;
             }
             ScreenShowToast(T("已从列表移除（服务器上的记录仍在）", "Removed from the list"));
             if (was_current && s_mode == Mode::Conversation) {
                 s_mode = Mode::Sessions;  // 正看着的会话被移除：回到会话列表
                 s_page = 0;
                 Rebuild();
             } else if (s_mode == Mode::Sessions) {
                 FillSessionList();
             }
         }},
        {T("取消", "Cancel"), {}},
    };
    ScreenShowChoiceDialog(DialogParent(), text.c_str(), actions, 2);
}

static void ConfirmClear(const std::string& id, const std::string& title) {
    const std::string text =
        (Zh() ? "清空" + Quoted(title) +
                    "的本机记录？\n设备上不再显示此前的消息，之后的新消息照常显示。不会删除 Muse 服务器上的记录，"
                    "如需彻底删除请在 Muse App 中操作。可在 Muse 设置里恢复。"
              : "Clear " + Quoted(title) +
                    " on this device?\nEarlier messages stop showing here; new ones still appear. Nothing is deleted "
                    "on the Muse server; to delete for good, use the Muse app. You can restore it in Muse settings.");
    ScreenDialogAction actions[] = {
        {T("清空", "Clear"),
         [id] {
             const MuseChatHideResult result = MuseChatClearSession(id);
             if (result != MuseChatHideResult::Ok) {
                 ScreenShowToast(HideErrorText(result));
                 return;
             }
             ScreenShowToast(T("已清空本机记录（服务器上的记录仍在）", "Cleared on this device"));
             s_page = 0;
             if (s_mode == Mode::Sessions) {
                 FillSessionList();
             }
         }},
        {T("取消", "Cancel"), {}},
    };
    ScreenShowChoiceDialog(DialogParent(), text.c_str(), actions, 2);
}

// 会话的菜单：旁聊可以「从列表移除」，任何会话都可以「清空本机记录」（都要二次确认）
static void ShowSessionMenu(const std::string& id, const std::string& title) {
    const std::string shown = id.empty() ? std::string(T("主聊天", "Main chat"))
                              : title.empty() ? std::string(T("旁聊", "Side chat"))
                                              : title;
    const std::string head = (Zh() ? "会话" : "Chat ") + Quoted(shown);
    if (id.empty()) {
        ScreenDialogAction actions[] = {
            {T("清空本机记录", "Clear on this device"), [shown] { ConfirmClear("", shown); }},
            {T("取消", "Cancel"), {}},
        };
        ScreenShowChoiceDialog(DialogParent(), head.c_str(), actions, 2);
        return;
    }
    ScreenDialogAction actions[] = {
        {T("从列表移除", "Remove from list"), [id, shown] { ConfirmRemove(id, shown); }},
        {T("清空本机记录", "Clear on this device"), [id, shown] { ConfirmClear(id, shown); }},
        {T("取消", "Cancel"), {}},
    };
    ScreenShowChoiceDialog(DialogParent(), head.c_str(), actions, 3);
}

static void OnSessionLongPressed(lv_event_t* event) try {
    const size_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
    if (index >= s_shown_sessions.size()) {
        return;
    }
    const MuseChatSession session = s_shown_sessions[index];
    ShowSessionMenu(session.main ? std::string() : session.id, session.title);
} catch (const std::bad_alloc&) {
    ScreenShowToast(T("内存不足", "Out of memory"));
}

static void OnMessageLongPressed(lv_event_t* event) try {
    const size_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
    if (index >= s_render_ids.size()) {
        return;
    }
    const std::string id = s_render_ids[index];
    const char* text = T("从本机隐藏这条消息？\n不会删除 Muse 服务器上的记录，如需彻底删除请在 Muse App 中操作。"
                         "可在 Muse 设置里恢复。",
                         "Hide this message on this device?\nNothing is deleted on the Muse server; to delete it for "
                         "good, use the Muse app. You can restore it in Muse settings.");
    ScreenDialogAction actions[] = {
        {T("隐藏", "Hide"),
         [id] {
             const MuseChatHideResult result = MuseChatHideMessage(id);
             if (result != MuseChatHideResult::Ok) {
                 ScreenShowToast(HideErrorText(result));
             }
         }},
        {T("取消", "Cancel"), {}},
    };
    ScreenShowChoiceDialog(DialogParent(), text, actions, 2);
} catch (const std::bad_alloc&) {
    ScreenShowToast(T("内存不足", "Out of memory"));
}

static void OnNewSideChat(const std::string& title) {
    const std::string id = MuseChatNewSideChat(title);
    if (id.empty()) {
        ScreenShowToast(T("现在不能新建，请稍后", "Can't create it now"));
        return;
    }
    s_mode = Mode::Conversation;
    s_page = 0;
    Rebuild();
}

static void FillSessionList() {
    if (s_ui.list == nullptr) {
        return;
    }
    lv_obj_clean(s_ui.list);
    s_shown_sessions = MuseChatGetSessions();
    s_sessions_sig = SessionsSignature(s_shown_sessions);
    const lv_font_t* title_font = MuseUiFont(MuseFontRole::Title);
    const lv_font_t* body = MuseUiFont(MuseFontRole::Body);
    const lv_font_t* meta = MuseUiFont(MuseFontRole::Meta);
    const lv_coord_t inner = s_ui.width - 2 * kPad;
    for (size_t i = 0; i < s_shown_sessions.size(); ++i) {
        const MuseChatSession& session = s_shown_sessions[i];
        lv_obj_t* row = lv_obj_create(s_ui.list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, inner, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_ver(row, UiSy(14), 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, UiColorForeground(), 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        HapticAttachClick(row);
        lv_obj_add_event_cb(row, OnSessionClicked, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
        // 长按 → 菜单：从列表移除（旁聊）、清空本机记录
        lv_obj_add_event_cb(row, OnSessionLongPressed, LV_EVENT_LONG_PRESSED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
        // 第一行：粗体标题 [置顶] ……… 时间
        const std::string when = ShortWhen(session.when);
        lv_obj_t* when_label = nullptr;
        lv_coord_t when_w = 0;
        if (!when.empty()) {
            when_label = Label(row, when.c_str(), meta);
            lv_obj_update_layout(when_label);
            when_w = lv_obj_get_width(when_label) + UiSx(12);
            lv_obj_set_pos(when_label, inner - lv_obj_get_width(when_label), (title_font->line_height - meta->line_height) / 2);
        }
        std::string title = session.main ? std::string(T("主聊天", "Main chat"))
                            : session.title.empty() ? std::string(T("旁聊", "Side chat"))
                                                    : session.title;
        const char* tag = session.main ? T("置顶", "Pinned") : session.local && session.messages == 0 ? T("新", "New") : nullptr;
        lv_coord_t tag_w = 0;
        lv_obj_t* tag_box = nullptr;
        if (tag) {
            tag_box = lv_obj_create(row);
            lv_obj_remove_style_all(tag_box);
            lv_obj_clear_flag(tag_box, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_clear_flag(tag_box, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_bg_color(tag_box, UiColorForeground(), 0);
            lv_obj_set_style_bg_opa(tag_box, LV_OPA_COVER, 0);
            lv_obj_set_style_pad_hor(tag_box, UiSx(8), 0);
            lv_obj_set_style_pad_ver(tag_box, UiSy(2), 0);
            lv_obj_set_size(tag_box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
            lv_obj_t* tag_label = Label(tag_box, tag, meta);
            lv_obj_set_style_text_color(tag_label, UiColorBackground(), 0);
            lv_obj_update_layout(tag_box);
            tag_w = lv_obj_get_width(tag_box) + UiSx(12);
        }
        lv_obj_t* title_label = Label(row, title.c_str(), title_font);
        lv_label_set_long_mode(title_label, LV_LABEL_LONG_DOT);
        lv_obj_update_layout(title_label);
        const lv_coord_t title_max = inner - when_w - tag_w;
        if (lv_obj_get_width(title_label) > title_max) {
            lv_obj_set_width(title_label, title_max);
        }
        lv_obj_set_height(title_label, ScreenTextHeight(title_font));
        lv_obj_set_pos(title_label, 0, 0);
        if (tag_box) {
            lv_obj_update_layout(title_label);
            lv_obj_set_pos(tag_box, lv_obj_get_width(title_label) + UiSx(12),
                           (title_font->line_height - lv_obj_get_height(tag_box)) / 2);
        }
        // 第二行：一行预览
        std::string preview = session.preview;
        if (preview.empty()) {
            preview = session.local ? T("（还没有消息）", "(no messages yet)") : "";
        }
        if (!session.channel.empty() && session.channel != "main" && !session.main) {
            preview = "[" + session.channel + "] " + preview;
        }
        if (!preview.empty()) {
            lv_obj_t* preview_label = Label(row, preview.c_str(), body);
            lv_label_set_long_mode(preview_label, LV_LABEL_LONG_DOT);
            lv_obj_set_size(preview_label, inner, ScreenTextHeight(body));
            lv_obj_set_pos(preview_label, 0, title_font->line_height + UiSy(6));
        }
        (void)when_label;
    }
}

static void BuildSessions() {
    const lv_coord_t button_h = UiSy(76);
    const lv_coord_t foot_h = button_h + 2 * kGap;
    const lv_font_t* meta = MuseUiFont(MuseFontRole::Meta);
    s_ui.list_status = Label(s_ui.root, "", meta);
    lv_obj_set_pos(s_ui.list_status, kPad, UiSy(6));
    s_sessions_loading_shown = false;
    const lv_coord_t list_top = meta->line_height + UiSy(10);
    lv_obj_t* list = lv_obj_create(s_ui.root);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, s_ui.width, s_ui.height - foot_h - list_top);
    lv_obj_set_pos(list, 0, list_top);
    lv_obj_set_style_pad_hor(list, kPad, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    SettingsAttachPagedScroll(list);
    s_ui.list = list;
    FillSessionList();

    // 底部：「+ 新建旁聊」大按钮
    lv_obj_t* button = Box(s_ui.root, s_ui.width - 2 * kPad, button_h);
    lv_obj_set_pos(button, kPad, s_ui.height - foot_h + kGap);
    lv_obj_set_style_border_width(button, 3, 0);
    lv_obj_set_style_border_color(button, UiColorForeground(), 0);
    lv_obj_set_style_radius(button, UiSx(6), 0);
    lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(button);
    lv_obj_add_event_cb(
        button,
        [](lv_event_t*) { OpenKeyboard(T("旁聊标题（可不填）", "Title (optional)"), OnNewSideChat); },
        LV_EVENT_CLICKED, nullptr);
    lv_obj_t* label = Label(button, T("+  新建旁聊", "+  New side chat"), MuseUiFont(MuseFontRole::Title));
    lv_obj_center(label);
    MuseChatRefreshSessions();
}

static void PollSessions(const MuseChatStatus& status) {
    if (s_ui.list_status != nullptr && s_sessions_loading_shown != status.sessions_loading) {
        s_sessions_loading_shown = status.sessions_loading;
        lv_label_set_text(s_ui.list_status, status.sessions_loading ? T("正在刷新会话…", "Refreshing…") : "");
    }
    const std::vector<MuseChatSession> sessions = MuseChatGetSessions();
    if (SessionsSignature(sessions) != s_sessions_sig) {
        FillSessionList();
    }
}

// ---- 语音模式 -------------------------------------------------------------------------

static VoiceState CurrentVoiceState(const MuseChatStatus& status) {
    if (status.rec != MuseChatRecState::Idle) {
        return VoiceState::Listening;
    }
    if (status.phase == MuseChatPhase::Sending || status.phase == MuseChatPhase::Waiting) {
        return VoiceState::Thinking;
    }
    if (status.phase == MuseChatPhase::Replying || status.tts_active) {
        return VoiceState::Answering;
    }
    return VoiceState::Idle;
}

// 最近一条用户消息与最近一条回复
static void LastExchange(std::string& user, std::string& reply) {
    const std::vector<MuseChatEntry> entries = MuseChatGetEntries();
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (reply.empty() && it->role == MuseChatRole::Assistant && user.empty()) {
            reply = it->text;
        }
        if (it->role == MuseChatRole::User) {
            user = it->voice && it->text.size() < 8 ? std::string(T("（语音）", "(voice)")) : it->text;
            break;
        }
    }
}

// 虚线圆与声波没有现成控件（LVGL 的 arc 控件没编进来）：在一个透明对象的绘制事件里直接画弧
enum : uintptr_t { kGlyphDashed = 1, kGlyphWaves = 2 };

static void OnGlyphDraw(lv_event_t* event) {
    lv_layer_t* layer = lv_event_get_layer(event);
    lv_obj_t* obj = lv_event_get_target_obj(event);
    const uintptr_t data = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
    const uintptr_t kind = data & 0xf;
    const lv_coord_t d = static_cast<lv_coord_t>(data >> 4);  // 圆的直径
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.color = UiColorForeground();
    arc.rounded = true;
    arc.center = {static_cast<lv_coord_t>((area.x1 + area.x2) / 2), static_cast<lv_coord_t>((area.y1 + area.y2) / 2)};
    if (kind == kGlyphDashed) {
        arc.width = UiSx(8);
        arc.radius = d / 2;
        for (int i = 0; i < 12; ++i) {
            arc.start_angle = i * 30;
            arc.end_angle = i * 30 + 16;
            lv_draw_arc(layer, &arc);
        }
    } else {
        arc.width = UiSx(7);
        for (int i = 1; i <= 3; ++i) {
            arc.radius = d / 2 + i * UiSx(22);
            arc.start_angle = 320;
            arc.end_angle = 360;
            lv_draw_arc(layer, &arc);
            arc.start_angle = 0;
            arc.end_angle = 40;
            lv_draw_arc(layer, &arc);
        }
    }
}

static void Glyph(lv_obj_t* parent, lv_coord_t cx, lv_coord_t cy, lv_coord_t d, uintptr_t kind) {
    const lv_coord_t size = kind == kGlyphDashed ? d + UiSx(10) : d + 6 * UiSx(22) + UiSx(10);
    lv_obj_t* obj = Box(parent, size, size);
    lv_obj_set_pos(obj, cx - size / 2, cy - size / 2);
    lv_obj_add_event_cb(obj, OnGlyphDraw, LV_EVENT_DRAW_MAIN, reinterpret_cast<void*>((static_cast<uintptr_t>(d) << 4) | kind));
}

static void Ring(lv_obj_t* parent, lv_coord_t cx, lv_coord_t cy, lv_coord_t d, bool dashed) {
    if (dashed) {
        Glyph(parent, cx, cy, d, kGlyphDashed);
        return;
    }
    lv_obj_t* ring = Box(parent, d, d);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(ring, UiSx(8), 0);
    lv_obj_set_style_border_color(ring, UiColorForeground(), 0);
    lv_obj_set_pos(ring, cx - d / 2, cy - d / 2);
}

static void Waves(lv_obj_t* parent, lv_coord_t cx, lv_coord_t cy, lv_coord_t d) {
    Glyph(parent, cx, cy, d, kGlyphWaves);
}

static lv_obj_t* CenteredText(lv_obj_t* parent, const std::string& text, const lv_font_t* font, lv_coord_t y,
                              int max_lines) {
    const std::string wrapped = TextFlowWrap(text.c_str(), font, s_ui.width - 2 * kPad, max_lines);
    lv_obj_t* label = TextFlowLabel(parent, wrapped.c_str(), font, UiSy(8));
    lv_obj_update_layout(label);
    lv_obj_set_pos(label, (s_ui.width - lv_obj_get_width(label)) / 2, y);
    return label;
}

// 末尾若干行（长回复只看最后一屏）
static std::string TailLines(const std::string& text, const lv_font_t* font, lv_coord_t width, int max_lines) {
    const std::vector<TextFlowLine> lines = TextFlowBreak(text.c_str(), font, width);
    const int total = static_cast<int>(lines.size());
    const int first = std::max(0, total - max_lines);
    return TextFlowJoin(text.c_str(), lines, first, total - first);
}

static void UpdateBars(const MuseChatStatus& status) {
    if (s_ui.voice_bars[0] == nullptr) {
        return;
    }
    std::memmove(s_levels, s_levels + 1, kBars - 1);
    s_levels[kBars - 1] = status.level;
    const lv_coord_t max_h = UiSy(64);
    for (int i = 0; i < kBars; ++i) {
        const lv_coord_t h = std::max<lv_coord_t>(UiSy(8), max_h * s_levels[i] / 100);
        if (lv_obj_get_height(s_ui.voice_bars[i]) != h) {
            lv_obj_set_height(s_ui.voice_bars[i], h);
            lv_obj_set_y(s_ui.voice_bars[i], s_bar_base - h);
        }
    }
}

static void BuildVoice() {
    const MuseChatStatus status = MuseChatGetStatus();
    s_voice_state = CurrentVoiceState(status);
    s_voice_rendered_us = esp_timer_get_time();
    s_ui.voice_detail = nullptr;
    s_ui.voice_foot = nullptr;
    s_ui.voice_user = nullptr;
    s_ui.voice_answer = nullptr;
    for (auto& bar : s_ui.voice_bars) {
        bar = nullptr;
    }
    const lv_coord_t w = s_ui.width;
    const lv_coord_t h = s_ui.height;
    // 整屏可点：轻点退出（圆环自己处理按住说话，不冒泡）
    lv_obj_add_flag(s_ui.root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_ui.root, [](lv_event_t*) { MuseChatViewExitVoice(); }, LV_EVENT_CLICKED, nullptr);

    // 头：「豆米 · 语音模式」……「主聊天」
    const lv_font_t* strong = MuseUiFont(MuseFontRole::Strong);
    const lv_font_t* body = MuseUiFont(MuseFontRole::Body);
    char head[96];
    std::snprintf(head, sizeof(head), T("%s · 语音模式", "%s · Voice"), ShortMuseName().c_str());
    lv_obj_t* left = Label(s_ui.root, head, strong);
    lv_obj_set_pos(left, kPad, UiSy(14));
    lv_obj_t* right = Label(s_ui.root, SessionTitle(status).c_str(), body);
    lv_label_set_long_mode(right, LV_LABEL_LONG_DOT);
    lv_obj_update_layout(right);
    const lv_coord_t right_w = std::min<lv_coord_t>(lv_obj_get_width(right), w / 2 - kPad);
    lv_obj_set_width(right, right_w);
    lv_obj_set_pos(right, w - kPad - right_w, UiSy(14));
    const lv_coord_t head_h = strong->line_height + UiSy(28);
    Rule(s_ui.root, kPad, head_h, w - 2 * kPad, 1);

    // 图形
    const lv_coord_t ring_d = UiSx(200);
    const lv_coord_t ring_cy = head_h + UiSy(60) + ring_d / 2;
    const lv_coord_t ring_cx = s_voice_state == VoiceState::Answering ? w / 2 - UiSx(50) : w / 2;
    // 圆环区：按住说话（也是 AI 键的替代）
    lv_obj_t* pad = Box(s_ui.root, ring_d + UiSx(80), ring_d + UiSy(40));
    lv_obj_set_pos(pad, w / 2 - (ring_d + UiSx(80)) / 2, ring_cy - (ring_d + UiSy(40)) / 2);
    lv_obj_add_flag(pad, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(
        pad,
        [](lv_event_t*) {
            MuseChatStopSpeaking();
            OnMicPressed(nullptr);
        },
        LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(pad, OnMicReleased, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(pad, OnMicReleased, LV_EVENT_PRESS_LOST, nullptr);
    Ring(s_ui.root, ring_cx, ring_cy, ring_d, s_voice_state == VoiceState::Thinking);
    if (s_voice_state == VoiceState::Listening) {
        lv_obj_t* dot = Box(s_ui.root, ring_d / 4, ring_d / 4);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, UiColorForeground(), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_pos(dot, ring_cx - ring_d / 8, ring_cy - ring_d / 8);
    } else if (s_voice_state == VoiceState::Answering) {
        Waves(s_ui.root, ring_cx, ring_cy, ring_d);
    }

    lv_coord_t y = ring_cy + ring_d / 2 + UiSy(48);
    const lv_font_t* hero = MuseUiFont(MuseFontRole::VoiceHero);
    const lv_font_t* answer = MuseUiFont(MuseFontRole::VoiceBody);
    std::string user;
    std::string reply;
    LastExchange(user, reply);
    const std::string name = ShortMuseName();
    char line[160];
    switch (s_voice_state) {
        case VoiceState::Listening: {
            CenteredText(s_ui.root, T("正在听…", "Listening…"), hero, y, 1);
            y += hero->line_height + UiSy(40);
            // 12 根竖条的音量条
            const lv_coord_t bar_w = UiSx(14);
            const lv_coord_t bar_gap = UiSx(14);
            const lv_coord_t total = kBars * bar_w + (kBars - 1) * bar_gap;
            const lv_coord_t base = y + UiSy(64);
            s_bar_base = base;
            for (int i = 0; i < kBars; ++i) {
                lv_obj_t* bar = Box(s_ui.root, bar_w, UiSy(8));
                lv_obj_set_style_bg_color(bar, UiColorForeground(), 0);
                lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
                lv_obj_set_pos(bar, (w - total) / 2 + i * (bar_w + bar_gap), base - UiSy(8));
                s_ui.voice_bars[i] = bar;
            }
            std::memset(s_levels, 0, sizeof(s_levels));
            y = base + UiSy(40);
            s_ui.voice_detail = Label(s_ui.root, "", body);
            lv_obj_set_width(s_ui.voice_detail, w - 2 * kPad);
            lv_obj_set_style_text_align(s_ui.voice_detail, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_pos(s_ui.voice_detail, kPad, y);
            break;
        }
        case VoiceState::Thinking: {
            std::snprintf(line, sizeof(line), T("%s在想…", "%s is thinking…"), name.c_str());
            CenteredText(s_ui.root, line, hero, y, 1);
            y += hero->line_height + UiSy(40);
            {
                // 固定留三行给「你：……」：语音便签的转写晚到时原地补上
                const std::string you = user.empty() ? std::string() : std::string(T("你：", "You: ")) + user;
                s_voice_user_text = you;
                s_ui.voice_user = Label(s_ui.root, TextFlowWrap(you.c_str(), body, w - 2 * kPad, 3).c_str(), body);
                lv_obj_set_width(s_ui.voice_user, w - 2 * kPad);
                lv_obj_set_style_text_align(s_ui.voice_user, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_set_style_text_line_space(s_ui.voice_user, UiSy(8), 0);
                lv_obj_set_pos(s_ui.voice_user, kPad, y);
                y += 3 * (body->line_height + UiSy(8)) + UiSy(24);
            }
            s_voice_detail_text = status.activity_text;
            s_ui.voice_detail = Label(s_ui.root, status.activity_text.c_str(), body);
            lv_label_set_long_mode(s_ui.voice_detail, LV_LABEL_LONG_DOT);
            lv_obj_set_size(s_ui.voice_detail, w - 2 * kPad, body->line_height);
            lv_obj_set_style_text_align(s_ui.voice_detail, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_pos(s_ui.voice_detail, kPad, y);
            break;
        }
        case VoiceState::Answering: {
            const lv_coord_t foot_y = h - UiSy(150);
            const int max_lines = std::max<int>(2, (foot_y - y - UiSy(20)) / (answer->line_height + UiSy(8)));
            s_voice_answer_lines = max_lines;
            const std::string tail = TailLines(reply.empty() ? std::string("…") : reply, answer, w - 2 * kPad, max_lines);
            s_ui.voice_answer = TextFlowLabel(s_ui.root, tail.c_str(), answer, UiSy(8));
            lv_obj_set_pos(s_ui.voice_answer, kPad, y);
            s_voice_answer_text = tail;
            s_ui.voice_foot = Label(s_ui.root, "", body);
            lv_obj_set_width(s_ui.voice_foot, w - 2 * kPad);
            lv_obj_set_style_text_align(s_ui.voice_foot, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_pos(s_ui.voice_foot, kPad, foot_y);
            s_voice_foot_text = status.tts_active ? T("正在朗读 · 按 AI 键打断", "Speaking · press AI to stop")
                                                  : T("正在接收回复…", "Receiving…");
            lv_label_set_text(s_ui.voice_foot, s_voice_foot_text.c_str());
            break;
        }
        case VoiceState::Idle:
        default: {
            CenteredText(s_ui.root, T("按住 AI 键说话", "Hold the AI key to talk"), hero, y, 1);
            y += hero->line_height + UiSy(36);
            Rule(s_ui.root, kPad, y, w - 2 * kPad, 1);
            y += UiSy(24);
            if (status.phase == MuseChatPhase::Failed || status.error != MuseChatError::None) {
                lv_obj_t* label = Label(s_ui.root, ErrorText(status.error), body);
                lv_obj_set_pos(label, kPad, y);
                y += body->line_height + UiSy(16);
            }
            if (!user.empty()) {
                const std::string you = std::string(T("你：", "You: ")) + user;
                const std::string wrapped = TextFlowWrap(you.c_str(), body, w - 2 * kPad, 2);
                lv_obj_t* label = TextFlowLabel(s_ui.root, wrapped.c_str(), body, UiSy(6));
                lv_obj_set_pos(label, kPad, y);
                lv_obj_update_layout(label);
                y += lv_obj_get_height(label) + UiSy(16);
            }
            if (!reply.empty()) {
                const std::string said = name + T("：", ": ") + reply;
                const int lines = std::max<int>(1, (h - UiSy(90) - y) / (answer->line_height + UiSy(8)));
                const std::string wrapped = TextFlowWrap(said.c_str(), answer, w - 2 * kPad, lines);
                lv_obj_t* label = TextFlowLabel(s_ui.root, wrapped.c_str(), answer, UiSy(8));
                lv_obj_set_pos(label, kPad, y);
            }
            break;
        }
    }
    Rule(s_ui.root, kPad, h - UiSy(76), w - 2 * kPad, 1);
    lv_obj_t* exit = Label(s_ui.root, T("轻点屏幕退出", "Tap to exit"), body);
    lv_obj_update_layout(exit);
    lv_obj_set_pos(exit, (w - lv_obj_get_width(exit)) / 2, h - UiSy(56));
}

static uint32_t VoiceSignature(const MuseChatStatus& status) {
    // 只有三态切换和待命态的出错提示要整屏重搭；其余（转写、活动文字、流式回复、朗读）原地改标签
    const VoiceState state = CurrentVoiceState(status);
    uint32_t sig = static_cast<uint32_t>(state) * 7919u;
    if (state == VoiceState::Idle) {
        sig ^= static_cast<uint32_t>(status.error) << 12;
        sig ^= static_cast<uint32_t>(status.phase) << 8;
    }
    return sig;
}

static void PollVoice(const MuseChatStatus& status) {
    const VoiceState state = CurrentVoiceState(status);
    const uint32_t sig = VoiceSignature(status);
    if (state != s_voice_state || sig != s_voice_sig) {
        s_voice_sig = sig;
        s_rendered_version = status.version;
        Rebuild();  // 三态切换：整屏重搭（一轮里只有几次）
        return;
    }
    if (state == VoiceState::Thinking) {
        std::string user;
        std::string reply;
        LastExchange(user, reply);
        const std::string you = user.empty() ? std::string() : std::string(T("你：", "You: ")) + user;
        if (s_ui.voice_user != nullptr && you != s_voice_user_text) {
            s_voice_user_text = you;
            const std::string wrapped = TextFlowWrap(you.c_str(), MuseUiFont(MuseFontRole::Body), s_ui.width - 2 * kPad, 3);
            lv_label_set_text(s_ui.voice_user, wrapped.c_str());
        }
        SetLabel(s_ui.voice_detail, s_voice_detail_text, status.activity_text);
    } else if (state == VoiceState::Answering) {
        SetLabel(s_ui.voice_foot, s_voice_foot_text,
                 status.tts_active ? T("正在朗读 · 按 AI 键打断", "Speaking · press AI to stop")
                                   : T("正在接收回复…", "Receiving…"));
        // 流式回复：节流后只改正文标签
        const int64_t now = esp_timer_get_time();
        if (s_ui.voice_answer != nullptr && status.version != s_rendered_version &&
            now - s_voice_rendered_us >= kRenderThrottleUs) {
            s_rendered_version = status.version;
            std::string user;
            std::string reply;
            LastExchange(user, reply);
            const std::string tail = TailLines(reply.empty() ? std::string("…") : reply,
                                               MuseUiFont(MuseFontRole::VoiceBody), s_ui.width - 2 * kPad,
                                               s_voice_answer_lines);
            if (tail != s_voice_answer_text) {
                s_voice_answer_text = tail;
                s_voice_rendered_us = now;
                lv_label_set_text(s_ui.voice_answer, tail.c_str());
            }
        }
    } else if (state == VoiceState::Listening) {
        UpdateBars(status);
        if (s_ui.voice_detail != nullptr) {
            char text[64];
            std::snprintf(text, sizeof(text), T("%u 秒 · 松开发送 · 最长 %u 秒", "%us · release to send · max %us"),
                          static_cast<unsigned>(status.record_ms / 1000),
                          static_cast<unsigned>(kMuseChatRecordMaxMs / 1000));
            lv_label_set_text(s_ui.voice_detail, text);
        }
    }
}

// ---- 对外接口 -------------------------------------------------------------------------

static void SetVoiceHolds(bool on);

void MuseChatViewSetHost(const MuseChatViewHost& host) {
    s_host = host;
}

void MuseChatViewDetach() {
    CloseKeyboard();
    s_ui = {};
}

void MuseChatViewBuild(lv_obj_t* parent, lv_coord_t width, lv_coord_t height) {
    CloseKeyboard();
    s_ui = {};
    s_ui.root = Box(parent, width, height);
    s_ui.width = width;
    s_ui.height = height;
    switch (s_mode) {
        case Mode::Voice:
            BuildVoice();
            s_voice_sig = VoiceSignature(MuseChatGetStatus());
            break;
        case Mode::Sessions:
            BuildSessions();
            break;
        case Mode::Conversation:
        default:
            BuildConversation();
            break;
    }
}

void MuseChatViewPoll(bool visible) {
    const MuseChatUiRequest request = MuseChatTakeUiRequest();
    switch (request) {
        case MuseChatUiRequest::ShowConversation:
        case MuseChatUiRequest::ShowSessions:
            if (s_mode == Mode::Voice) {
                MuseChatSetVoiceMode(false);
                SetVoiceHolds(false);
            }
            s_mode = request == MuseChatUiRequest::ShowSessions ? Mode::Sessions : Mode::Conversation;
            s_page = 0;
            if (visible) {
                Rebuild();
            } else if (s_host.show_chat) {
                s_host.show_chat();
            }
            return;
        case MuseChatUiRequest::VoiceEnter:
            MuseChatViewEnterVoice();
            if (!visible && s_host.show_chat) {
                s_host.show_chat();
            }
            return;
        case MuseChatUiRequest::VoiceExit:
            MuseChatViewExitVoice();
            return;
        case MuseChatUiRequest::None:
        default:
            break;
    }
    if (!visible || s_ui.root == nullptr) {
        return;
    }
    const MuseChatStatus status = MuseChatGetStatus();
    switch (s_mode) {
        case Mode::Voice:
            PollVoice(status);
            break;
        case Mode::Sessions:
            PollSessions(status);
            break;
        case Mode::Conversation:
        default:
            if (s_ui.keyboard_panel == nullptr) {
                PollConversation(status);
                // 标题（旁聊标题晚到）：标题行是页面的，整个重搭
                if (SessionTitle(status) != s_title) {
                    Rebuild();
                }
            }
            break;
    }
}

bool MuseChatViewFullscreen() {
    return s_mode == Mode::Voice;
}

const char* MuseChatViewTitle() {
    if (s_mode == Mode::Sessions) {
        s_title = T("会话", "Chats");
    } else {
        s_title = SessionTitle(MuseChatGetStatus());
    }
    return s_title.c_str();
}

bool MuseChatViewBack() {
    if (s_ui.keyboard_panel != nullptr) {
        CloseKeyboard();
        return true;
    }
    if (s_mode == Mode::Voice) {
        MuseChatViewExitVoice();
        return true;
    }
    if (s_mode == Mode::Conversation) {
        if (s_page > 0) {
            s_page = 0;
            RenderConversation();
            UpdateStatusLine(MuseChatGetStatus());
            return true;
        }
        s_mode = Mode::Sessions;
        Rebuild();
        return true;
    }
    return false;
}

bool MuseChatViewPage(int delta) {
    if (s_ui.root == nullptr) {
        return false;
    }
    if (s_mode == Mode::Sessions) {
        return s_ui.list != nullptr && SettingsScrollPage(s_ui.list, delta);
    }
    if (s_mode != Mode::Conversation) {
        return false;
    }
    // delta < 0：更早（页码变大）
    const int page = s_page - delta;
    if (page < 0 || page >= s_page_count) {
        return false;
    }
    s_page = page;
    RenderConversation();
    UpdateStatusLine(MuseChatGetStatus());
    return true;
}

static void SetVoiceHolds(bool on) {
    if (on && !s_voice_awake) {
        s_voice_awake.emplace(PowerNeed::StandbyInhibit);
    } else if (!on) {
        s_voice_awake.reset();
    }
}

void MuseChatViewEnterVoice() {
    if (s_mode != Mode::Voice) {
        s_mode_before_voice = s_mode;
        s_mode = Mode::Voice;
    }
    MuseChatSetVoiceMode(true);
    SetVoiceHolds(true);
    std::memset(s_levels, 0, sizeof(s_levels));
    if (s_ui.root != nullptr) {
        Rebuild();
    } else if (s_host.show_chat) {
        s_host.show_chat();
    }
}

void MuseChatViewExitVoice() {
    if (s_mode != Mode::Voice) {
        return;
    }
    MuseChatSetVoiceMode(false);
    SetVoiceHolds(false);
    s_mode = s_mode_before_voice == Mode::Voice ? Mode::Conversation : s_mode_before_voice;
    s_page = 0;
    Rebuild();
}

bool MuseChatViewHasMenu() {
    return s_mode == Mode::Conversation;
}

void MuseChatViewMenu() try {
    if (s_mode != Mode::Conversation) {
        return;
    }
    const MuseChatStatus status = MuseChatGetStatus();
    ShowSessionMenu(status.session, status.session.empty() ? std::string() : status.title);
} catch (const std::bad_alloc&) {
    ScreenShowToast(T("内存不足", "Out of memory"));
}

bool MuseChatViewInVoice() {
    return s_mode == Mode::Voice;
}

static void CancelLongPress() {
    if (s_long_timer != nullptr) {
        lv_timer_delete(s_long_timer);
        s_long_timer = nullptr;
    }
}

void MuseChatViewTalkKey(bool pressed, bool visible) {
    const bool direct = visible && (s_mode == Mode::Voice || s_mode == Mode::Conversation);
    if (pressed) {
        s_key_down = true;
        s_key_recording = false;
        CancelLongPress();
        if (direct) {
            // 语音模式：朗读中按下即打断，直接开始下一轮
            if (s_mode == Mode::Voice) {
                MuseChatStopSpeaking();
            }
            const MuseChatError error = MuseChatRecordStart();
            s_key_recording = error == MuseChatError::None;
            if (!s_key_recording) {
                ScreenShowToast(ErrorText(error));
            }
            return;
        }
        // 会话列表、简报等：长按进语音模式并开始说话
        s_long_timer = lv_timer_create(
            [](lv_timer_t*) {
                CancelLongPress();
                if (!s_key_down) {
                    return;
                }
                MuseChatViewEnterVoice();
                const MuseChatError error = MuseChatRecordStart();
                s_key_recording = error == MuseChatError::None;
                if (!s_key_recording) {
                    ScreenShowToast(ErrorText(error));
                }
            },
            kLongPressMs, nullptr);
        return;
    }
    s_key_down = false;
    CancelLongPress();
    if (s_key_recording) {
        s_key_recording = false;
        MuseChatRecordStop(true);
    }
}

void MuseChatViewLeave() {
    CancelLongPress();
    CloseKeyboard();
    s_key_down = false;
    s_key_recording = false;
    s_mic_held = false;
    MuseChatRecordStop(false);
    if (s_mode == Mode::Voice) {
        MuseChatSetVoiceMode(false);
        s_mode = s_mode_before_voice == Mode::Voice ? Mode::Conversation : s_mode_before_voice;
    }
    SetVoiceHolds(false);
    s_ui = {};
}
