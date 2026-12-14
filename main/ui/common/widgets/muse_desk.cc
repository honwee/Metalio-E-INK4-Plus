#include "ui/common/widgets/muse_desk.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <set>
#include <string>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include "assets/lang_config.h"
#include "assets/lang_muse.h"
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "business/muse/muse_briefs.h"
#include "business/muse/muse_inbox.h"
#include "business/muse/muse_service.h"
#include "business/weather/weather_cache.h"
#include "infra/tasks/task_create.h"
#include "ui/common/drawing/font/muse_fonts.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/rendering/home_icon_source.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/widgets/screen_text.h"
#include "ui/common/widgets/text_flow.h"
#include "ui/common/widgets/weather_view.h"

static constexpr const char* kTag = "MuseDesk";

namespace {

// ---- 版面参数（按原型 gen.py；横竖屏各一组） ------------------------------------------

struct Geometry {
    bool land = false;
    MuseScene scene = MuseScene::StandbyPortrait;
    lv_coord_t w = 0, h = 0;
    lv_coord_t margin = 0;       // 左右留白
    lv_coord_t mast_h = 0;       // 刊头高（含下边 3px 线）
    lv_coord_t date_h = 0;       // 竖屏日期行高（含下边 2px 线）
    lv_coord_t foot_h = 0;       // 底栏高（含上边 3px 线）
    lv_coord_t hero_w = 0;       // 横屏头条栏宽（含右侧 36px 留白与 2px 竖线）
    lv_coord_t hero_top = 0;     // 头条上留白
    lv_coord_t label_h = 0;      // 分栏标签高
    lv_coord_t label_gap = 0;    // 标签到标题
    lv_coord_t body_gap = 0;     // 标题到正文
    lv_coord_t hero_bottom = 0;  // 头条下留白
    lv_coord_t rule = 0;         // 竖屏头条与条目之间的粗线
    lv_coord_t item_pad = 0;     // 条目上下内边距
    lv_coord_t col_top = 0;      // 横屏右栏上下留白
    lv_coord_t col_bottom = 0;
    int body_lines_max = 0;
    size_t body_chars = 0;       // 头条正文的字数上限（按句截断）
};

Geometry MakeGeometry(lv_coord_t w, lv_coord_t h) {
    Geometry g;
    g.w = w;
    g.h = h;
    g.land = w > h;
    g.label_h = 40;
    g.hero_top = 24;
    if (g.land) {
        g.scene = MuseScene::StandbyLandscape;
        g.margin = 40;
        g.mast_h = 72;
        g.foot_h = 60;
        g.hero_w = 600;
        g.label_gap = 18;
        g.body_gap = 16;
        g.hero_bottom = 12;
        g.item_pad = 12;
        g.col_top = 10;
        g.col_bottom = 14;
        g.body_lines_max = 10;   // 头条占半屏，正文给足：约 150 字
        g.body_chars = 150;
    } else {
        g.scene = MuseScene::StandbyPortrait;
        g.margin = 36;
        g.mast_h = 84;
        g.date_h = 54;
        g.foot_h = 64;
        g.hero_w = w - 2 * g.margin;
        g.label_gap = 16;
        g.body_gap = 14;
        g.hero_bottom = 22;
        g.rule = 6;
        g.item_pad = 14;
        g.body_lines_max = 7;    // 头条正文约 180 字（原 4 行 96 字，用户反馈太简单）
        g.body_chars = 180;
    }
    return g;
}

struct Ink {
    lv_color_t fg;
    lv_color_t bg;
};

lv_obj_t* Box(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, std::max<lv_coord_t>(1, w), std::max<lv_coord_t>(1, h));
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_CLICKABLE);
    return box;
}

lv_obj_t* Rect(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, lv_color_t color) {
    lv_obj_t* box = Box(parent, x, y, w, h);
    lv_obj_set_style_bg_color(box, color, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    return box;
}

lv_coord_t Width(const lv_font_t* font, const std::string& text) {
    return ScreenMeasureTextWidth(font, text.c_str());
}

// 单行文字：行盒高 pitch，按 CSS 的半行距规则垂直居中
lv_obj_t* Line(lv_obj_t* parent, const std::string& text, const lv_font_t* font, lv_color_t color, lv_coord_t x,
               lv_coord_t line_top, lv_coord_t pitch) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_size(label, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_label_set_text(label, text.c_str());
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(label, x, line_top + (pitch - font->line_height) / 2);
    return label;
}

// 已断好行（'\n' 分隔）的多行文字，每行一个标签，行距精确等于 pitch
void Lines(lv_obj_t* parent, const std::string& wrapped, const lv_font_t* font, lv_color_t color, lv_coord_t x,
           lv_coord_t top, lv_coord_t pitch) {
    size_t start = 0;
    for (int line = 0; start <= wrapped.size(); ++line) {
        size_t end = wrapped.find('\n', start);
        if (end == std::string::npos) {
            end = wrapped.size();
        }
        if (end > start) {
            Line(parent, wrapped.substr(start, end - start), font, color, x, top + line * pitch, pitch);
        }
        start = end + 1;
    }
}

struct Wrapped {
    std::string text;
    int lines = 0;
    const lv_font_t* font = nullptr;
    lv_coord_t pitch = 0;
};

// 头条大标题：超大粗体最多 3 行；放不下换成条目标题的字号最多 4 行（再放不下末行省略）
Wrapped WrapHeroTitle(const std::string& title, const Geometry& g, lv_coord_t width) {
    Wrapped out;
    out.font = MuseUiFont(MuseFontRole::Hero, g.scene);
    out.pitch = MuseUiLinePitch(MuseFontRole::Hero, g.scene);
    out.text = TextFlowWrap(title.c_str(), out.font, width, 0, &out.lines);
    if (out.lines <= 3) {
        return out;
    }
    out.font = MuseUiFont(MuseFontRole::Title, g.scene);
    out.pitch = MuseUiLinePitch(MuseFontRole::Title, g.scene) + 4;
    out.text = TextFlowWrap(title.c_str(), out.font, width, 4, &out.lines);
    return out;
}

// 次要条目标题单行：放不下逐档缩小字号，最小一档仍放不下就省略
void FitTitle(lv_obj_t* parent, const std::string& title, const Geometry& g, const Ink& ink, lv_coord_t x,
              lv_coord_t top, lv_coord_t width, lv_coord_t pitch) {
    const lv_font_t* candidates[] = {
        MuseUiFont(MuseFontRole::Title, g.scene),
        MuseUiFont(MuseFontRole::Title, MuseScene::StandbyLandscape),
        UiFont(UiFontRole::LargeEmphasis),
        UiFont(UiFontRole::CaptionEmphasis),
    };
    const lv_font_t* font = candidates[0];
    std::string text = title;
    bool fits = false;
    for (const lv_font_t* candidate : candidates) {  // 由大到小
        font = candidate;
        if (Width(font, title) <= width) {
            fits = true;
            break;
        }
    }
    if (!fits) {
        text = ScreenEllipsizeText(title, font, width);
    }
    Line(parent, text, font, ink.fg, x, top, pitch);
}

// 「02 | 社区」。x 是这一栏的左边（父容器内的绝对坐标），width 是栏宽
void Kicker(lv_obj_t* parent, int number, const std::string& section, const Geometry& g, const Ink& ink, lv_coord_t x,
            lv_coord_t top, lv_coord_t pitch, lv_coord_t width) {
    const lv_font_t* bold = MuseUiFont(MuseFontRole::MetaBold, g.scene);
    const lv_font_t* meta = MuseUiFont(MuseFontRole::Meta, g.scene);
    // 栏的右边界。原来拿栏宽直接减绝对 x：横屏右栏从 x≈674 起、栏宽只有 246，剩余宽度算成负数，
    // 分栏名整段变成「…」；竖屏也少算了一个左边距
    const lv_coord_t right = x + width;
    char text[8];
    std::snprintf(text, sizeof(text), "%02d", number);
    Line(parent, text, bold, ink.fg, x, top, pitch);
    x += Width(bold, text) + 12;
    const lv_coord_t bar_h = std::min<lv_coord_t>(pitch - 6, meta->line_height);
    Rect(parent, x, top + (pitch - bar_h) / 2, 2, bar_h, ink.fg);
    x += 2 + 12;
    Line(parent, ScreenEllipsizeText(section, meta, std::max<lv_coord_t>(1, right - x)), meta, ink.fg, x, top, pitch);
}

struct Rest {
    const MuseBriefItem* item = nullptr;
    const std::string* section = nullptr;
    int number = 0;
};

// 次要条目的疏密：说明几行、上下内边距多大
struct ItemFit {
    int detail_lines = 2;
    lv_coord_t pad = 0;
};

// 次要条目：编号行 + 单行标题 + 说明；返回条目高（含上下内边距）
lv_coord_t ItemHeight(const Geometry& g, const ItemFit& fit) {
    return 2 * fit.pad + MuseUiLinePitch(MuseFontRole::Meta, g.scene) + MuseUiLinePitch(MuseFontRole::Title, g.scene) +
           fit.detail_lines * MuseUiLinePitch(MuseFontRole::Detail, g.scene);
}

// 由松到紧的候选：说明两行 → 两行收紧间距 → 一行 → 一行收紧 → 不要说明
std::vector<ItemFit> ItemFits(const Geometry& g) {
    std::vector<ItemFit> fits;
    for (int lines = 2; lines >= 0; --lines) {
        fits.push_back({lines, g.item_pad});
        fits.push_back({lines, static_cast<lv_coord_t>(g.item_pad / 2)});
    }
    return fits;
}

void DrawItems(lv_obj_t* root, const std::vector<Rest>& rest, const Geometry& g, const Ink& ink, lv_coord_t x,
               lv_coord_t top, lv_coord_t width, lv_coord_t height, const ItemFit& fit) {
    const int n = static_cast<int>(rest.size());
    if (n == 0) {
        return;
    }
    const int detail_lines = fit.detail_lines;
    const lv_coord_t item_h = ItemHeight(g, fit);
    // 与原型的 justify-content: space-around 一致：余量均分到每条上下
    const lv_coord_t gap = std::max<lv_coord_t>(0, (height - n * item_h) / n);
    const lv_coord_t kp = MuseUiLinePitch(MuseFontRole::Meta, g.scene);
    const lv_coord_t tp = MuseUiLinePitch(MuseFontRole::Title, g.scene);
    const lv_coord_t dp = MuseUiLinePitch(MuseFontRole::Detail, g.scene);
    const lv_font_t* detail_font = MuseUiFont(MuseFontRole::Detail, g.scene);
    lv_coord_t y = top + gap / 2;
    for (int i = 0; i < n; ++i) {
        if (i > 0) {
            Rect(root, x, y, width, 2, ink.fg);
        }
        lv_coord_t line = y + fit.pad;
        Kicker(root, rest[i].number, *rest[i].section, g, ink, x, line, kp, width);
        line += kp;
        FitTitle(root, rest[i].item->title, g, ink, x, line, width, tp);
        line += tp;
        if (detail_lines > 0) {
            const std::string detail = MuseDeskDetail(*rest[i].item);
            if (!detail.empty()) {
                Lines(root, TextFlowWrap(detail.c_str(), detail_font, width, detail_lines), detail_font, ink.fg, x,
                      line, dp);
            }
        }
        y += item_h + gap;
    }
}

// 头条正文收进 max_lines 行：整段放得下就整段；否则取最长的、以句末标点（。！？；）结束且放得下的前缀；
// 一句都放不下时在词边界截断补「…」（不切断英文单词、数字串）。返回已断好行的文本。
std::string FitHeroBody(const std::string& body, const lv_font_t* font, lv_coord_t width, int max_lines) {
    int lines = 0;
    std::string wrapped = TextFlowWrap(body.c_str(), font, width, 0, &lines);
    if (max_lines <= 0 || lines <= max_lines) {
        return wrapped;
    }
    // 句末：从长到短试
    std::vector<size_t> ends = MuseSentenceEnds(body);
    for (auto it = ends.rbegin(); it != ends.rend(); ++it) {
        const std::string head = body.substr(0, *it);
        wrapped = TextFlowWrap(head.c_str(), font, width, 0, &lines);
        if (lines <= max_lines) {
            return wrapped;
        }
    }
    // 词边界：逐字缩短，直到「前缀 + …」放得下
    for (size_t limit = body.size(); limit > 0;) {
        const std::string head = MuseClipAtWord(body, limit);
        wrapped = TextFlowWrap(head.c_str(), font, width, 0, &lines);
        if (lines <= max_lines) {
            return wrapped;
        }
        // 往前退一个 UTF-8 字符
        do {
            --limit;
        } while (limit > 0 && (static_cast<uint8_t>(body[limit]) & 0xC0) == 0x80);
    }
    return TextFlowWrap(body.c_str(), font, width, max_lines);
}

// 头条：黑底白字分栏标签 + 大标题 + 正文；返回实际占用的高度
lv_coord_t DrawHero(lv_obj_t* root, const MuseBriefItem& item, const std::string& section, const Geometry& g,
                    const Ink& ink, lv_coord_t x, lv_coord_t top, const Wrapped& title, int body_lines,
                    lv_coord_t width) {
    lv_coord_t y = top + g.hero_top;
    const lv_font_t* label_font = MuseUiFont(MuseFontRole::MetaBold, g.scene);
    const std::string name = ScreenEllipsizeText(section, label_font, width - 32);
    lv_obj_t* label = Rect(root, x, y, Width(label_font, name) + 32, g.label_h, ink.fg);
    Line(label, name, label_font, ink.bg, 16, 0, g.label_h);
    y += g.label_h + g.label_gap;
    Lines(root, title.text, title.font, ink.fg, x, y, title.pitch);
    y += title.lines * title.pitch;
    if (body_lines > 0) {
        const lv_font_t* body_font = MuseUiFont(MuseFontRole::Body, g.scene);
        const lv_coord_t bp = MuseUiLinePitch(MuseFontRole::Body, g.scene);
        y += g.body_gap;
        const std::string body = MuseDeskHeroBody(item, g.body_chars);
        Lines(root, FitHeroBody(body, body_font, width, body_lines), body_font, ink.fg, x, y, bp);
        y += body_lines * bp;
    }
    return y + g.hero_bottom - top;
}

int BodyLinesNeeded(const MuseBriefItem& item, const Geometry& g, lv_coord_t width) {
    const std::string body = MuseDeskHeroBody(item, g.body_chars);
    if (body.empty()) {
        return 0;
    }
    int lines = 0;
    TextFlowWrap(body.c_str(), MuseUiFont(MuseFontRole::Body, g.scene), width, 0, &lines);
    return std::min(lines, g.body_lines_max);
}

// 天气：图标 + 「8° 雾」，右对齐到 right。max_w > 0 时限宽（待机里重画头部用）：放不下图标就不画图标，
// 文字也放不下就截断
void DrawWeather(lv_obj_t* root, const MuseDeskChrome& chrome, const Ink& ink, lv_coord_t right, lv_coord_t top,
                 lv_coord_t height, lv_coord_t icon_size, lv_coord_t max_w = 0) {
    if (chrome.weather.empty()) {
        return;
    }
    const lv_font_t* font = UiFont(UiFontRole::Large);
    std::string text = chrome.weather;
    lv_coord_t text_w = Width(font, text);
    bool with_icon = !chrome.weather_icon.empty();
    if (max_w > 0) {
        if (text_w > max_w) {
            text = ScreenEllipsizeText(text, font, max_w);
            text_w = Width(font, text);
            with_icon = false;
        } else if (text_w + 12 + icon_size > max_w) {
            with_icon = false;
        }
    }
    Line(root, text, font, ink.fg, right - text_w, top, height);
    if (!with_icon) {
        return;
    }
    char path[48];
    std::snprintf(path, sizeof(path), "A:ic_s_weather_%s.spng", chrome.weather_icon.c_str());
    lv_obj_t* icon = lv_image_create(root);
    lv_obj_clear_flag(icon, LV_OBJ_FLAG_CLICKABLE);
    if (!HomeIconSetFullSource(icon, path)) {
        lv_obj_delete(icon);
        return;
    }
    const int32_t src_w = std::max<int32_t>(1, lv_image_get_src_width(icon));
    lv_obj_set_size(icon, icon_size, icon_size);
    lv_image_set_inner_align(icon, LV_IMAGE_ALIGN_CENTER);
    lv_image_set_scale(icon, static_cast<uint32_t>(LV_SCALE_NONE * icon_size / src_w));
    lv_obj_set_pos(icon, right - text_w - 12 - icon_size, top + (height - icon_size) / 2);
}

// 底栏：「1 / 3」+ 圆点；右侧「每 5 分钟轮播 | 更新于 00:02 · 96%」
void DrawFooter(lv_obj_t* root, const MuseDeskChrome& chrome, const Geometry& g, const Ink& ink, int page, int pages) {
    const lv_coord_t top = g.h - g.foot_h;
    Rect(root, g.margin, top, g.w - 2 * g.margin, 3, ink.fg);
    const lv_coord_t row = top + 3;
    const lv_coord_t row_h = g.foot_h - 3;
    const lv_font_t* number_font = UiFont(UiFontRole::LargeEmphasis);
    char number[24];
    std::snprintf(number, sizeof(number), "%d / %d", page + 1, pages);
    Line(root, number, number_font, ink.fg, g.margin, row, row_h);
    lv_coord_t x = g.margin + Width(number_font, number) + 12;
    for (int i = 0; i < pages; ++i) {
        x += 8;
        lv_obj_t* dot = Box(root, x, row + (row_h - 14) / 2, 14, 14);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(dot, 2, 0);
        lv_obj_set_style_border_color(dot, ink.fg, 0);
        if (i == page) {
            lv_obj_set_style_bg_color(dot, ink.fg, 0);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        }
        x += 14;
    }
    const lv_font_t* font = MuseUiFont(MuseFontRole::Caption, g.scene);
    std::string right = chrome.updated;
    if (chrome.battery >= 0) {
        char battery[16];
        std::snprintf(battery, sizeof(battery), "%d%%", chrome.battery);
        right += right.empty() ? battery : std::string(" · ") + battery;
    }
    std::string carousel;
    if (chrome.carousel_minutes > 0 && pages > 1) {
        char text[48];
        std::snprintf(text, sizeof(text), LangString_MUSE_DESK_CAROUSEL_FMT, chrome.carousel_minutes);
        carousel = text;
    }
    const lv_coord_t limit = std::max<lv_coord_t>(1, g.w - g.margin - x - 24);
    const lv_coord_t end = g.w - g.margin;
    if (g.land && !carousel.empty() && !right.empty() &&
        Width(font, carousel) + 2 * 20 + 2 + Width(font, right) <= limit) {
        // 横屏：两段之间一条竖线
        const lv_coord_t right_w = Width(font, right);
        Line(root, right, font, ink.fg, end - right_w, row, row_h);
        const lv_coord_t bar_x = end - right_w - 20 - 2;
        Rect(root, bar_x, row + (row_h - 28) / 2, 2, 28, ink.fg);
        Line(root, carousel, font, ink.fg, bar_x - 20 - Width(font, carousel), row, row_h);
        return;
    }
    // 放不下时依次省掉：轮播说明 → 电量；最后才截断
    std::string full = carousel;
    if (!right.empty()) {
        full += full.empty() ? right : " · " + right;
    }
    std::string text = full;
    for (const std::string& candidate : {full, right, chrome.updated}) {
        text = candidate;
        if (Width(font, candidate) <= limit) {
            break;
        }
    }
    text = ScreenEllipsizeText(text, font, limit);
    Line(root, text, font, ink.fg, end - Width(font, text), row, row_h);
}

// 竖屏刊名可用宽度（右侧给天气留 220）
lv_coord_t PortraitTitleLimit(const MuseDeskChrome& chrome, const Geometry& g) {
    return g.w - 2 * g.margin - (chrome.weather.empty() ? 0 : 220);
}

// 横屏日期框：宽（含两侧竖线与留白）
lv_coord_t LandDateWidth(const MuseDeskChrome& chrome) {
    return chrome.date.empty() ? 0 : Width(UiFont(UiFontRole::LargeEmphasis), chrome.date) + 2 * 34;
}

// 横屏日期框（两侧竖线 + 居中文字），左边在 x
void DrawLandDate(lv_obj_t* root, const MuseDeskChrome& chrome, const Ink& ink, lv_coord_t x, lv_coord_t date_w,
                  lv_coord_t top, lv_coord_t inner) {
    if (date_w <= 0) {
        return;
    }
    const lv_coord_t bar_h = 42;
    Rect(root, x, top + (inner - bar_h) / 2, 2, bar_h, ink.fg);
    Rect(root, x + date_w - 2, top + (inner - bar_h) / 2, 2, bar_h, ink.fg);
    Line(root, chrome.date, UiFont(UiFontRole::LargeEmphasis), ink.fg, x + 34, top, inner);
}

// 竖屏日期行文字：「12月13日 周六 · 冬月初五」
std::string PortraitDateText(const MuseDeskChrome& chrome) {
    std::string date = chrome.date;
    if (!chrome.lunar.empty()) {
        date += date.empty() ? chrome.lunar : " · " + chrome.lunar;
    }
    return date;
}

void DrawMasthead(lv_obj_t* root, const MuseDeskChrome& chrome, const Geometry& g, const Ink& ink) {
    const lv_coord_t inner = g.mast_h - 3;
    Rect(root, g.margin, inner, g.w - 2 * g.margin, 3, ink.fg);
    const lv_font_t* mast = MuseUiFont(MuseFontRole::Masthead, g.scene);
    char title[96];
    std::snprintf(title, sizeof(title), LangString_MUSE_DESK_MASTHEAD_FMT, chrome.name.c_str());
    if (g.land) {
        // 左：刊名；中：日期（两侧竖线）；右：天气
        const lv_coord_t date_w = LandDateWidth(chrome);
        const lv_coord_t date_x = (g.w - date_w) / 2;
        Line(root, ScreenEllipsizeText(title, mast, std::max<lv_coord_t>(1, date_x - g.margin - 12)), mast, ink.fg,
             g.margin, 0, inner);
        DrawLandDate(root, chrome, ink, date_x, date_w, 0, inner);
        DrawWeather(root, chrome, ink, g.w - g.margin, 0, inner, 44);
        return;
    }
    // 竖屏：刊名 + 天气；下面一行日期与农历
    Line(root, ScreenEllipsizeText(title, mast, PortraitTitleLimit(chrome, g)), mast, ink.fg, g.margin, 0, inner);
    DrawWeather(root, chrome, ink, g.w - g.margin, 0, inner, 44);
    const lv_font_t* font = MuseUiFont(MuseFontRole::Body, g.scene);
    Line(root, ScreenEllipsizeText(PortraitDateText(chrome), font, g.w - 2 * g.margin), font, ink.fg, g.margin,
         g.mast_h, g.date_h - 2);
    Rect(root, g.margin, g.mast_h + g.date_h - 2, g.w - 2 * g.margin, 2, ink.fg);
}

}  // namespace

MuseDeskHeaderLayout MuseDeskMeasureHeader(const MuseDeskChrome& chrome, lv_coord_t width, lv_coord_t height) {
    MuseDeskHeaderLayout layout;
    if (width <= 0 || height <= 0) {
        return layout;
    }
    const Geometry g = MakeGeometry(width, height);
    layout.w = width;
    layout.h = height;
    const lv_coord_t inner = g.mast_h - 3;
    const lv_font_t* mast = MuseUiFont(MuseFontRole::Masthead, g.scene);
    char title[96];
    std::snprintf(title, sizeof(title), LangString_MUSE_DESK_MASTHEAD_FMT, chrome.name.c_str());
    lv_coord_t limit = 0;
    if (g.land) {
        const lv_coord_t date_w = LandDateWidth(chrome);
        limit = std::max<lv_coord_t>(1, (g.w - date_w) / 2 - g.margin - 12);
    } else {
        limit = PortraitTitleLimit(chrome, g);
    }
    // 刊名右端（与 DrawMasthead 同样的截断）；刊名本身不重画，动态部分从它右边 12px 开始
    const lv_coord_t title_right = g.margin + Width(mast, ScreenEllipsizeText(title, mast, limit));
    const lv_coord_t left = title_right + 12;
    const lv_coord_t right = g.w - g.margin - 1;
    if (left < right) {
        layout.areas[layout.count++] = {left, 0, right, inner - 1};
    }
    if (!g.land) {
        layout.areas[layout.count++] = {g.margin, g.mast_h, right, g.mast_h + g.date_h - 2 - 1};
    }
    layout.valid = layout.count > 0;
    return layout;
}

lv_obj_t* MuseDeskBuildHeaderStrip(lv_obj_t* parent, const MuseDeskChrome& chrome, const MuseDeskHeaderLayout& layout) {
    if (parent == nullptr || !layout.valid || layout.count <= 0) {
        return nullptr;
    }
    const Geometry g = MakeGeometry(layout.w, layout.h);
    const Ink ink{UiColorForeground(), UiColorBackground()};
    lv_area_t box = layout.areas[0];
    for (int i = 1; i < layout.count; ++i) {
        box.x1 = std::min(box.x1, layout.areas[i].x1);
        box.y1 = std::min(box.y1, layout.areas[i].y1);
        box.x2 = std::max(box.x2, layout.areas[i].x2);
        box.y2 = std::max(box.y2, layout.areas[i].y2);
    }
    lv_obj_t* root = Box(parent, box.x1, box.y1, lv_area_get_width(&box), lv_area_get_height(&box));
    lv_obj_set_style_bg_color(root, ink.bg, 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    // 子控件坐标相对条带左上角
    const lv_coord_t ox = box.x1;
    const lv_coord_t oy = box.y1;
    const lv_coord_t inner = g.mast_h - 3;
    const lv_area_t& mast = layout.areas[0];
    const lv_coord_t end = g.w - g.margin;
    if (mast.y1 == 0) {
        lv_coord_t weather_left = mast.x1;
        if (g.land) {
            // 日期框居中；刊名过长挤到中线左侧时贴着刊名放
            const lv_coord_t date_w = LandDateWidth(chrome);
            const lv_coord_t date_x = std::max<lv_coord_t>((g.w - date_w) / 2, mast.x1);
            DrawLandDate(root, chrome, ink, date_x - ox, date_w, -oy, inner);
            if (date_w > 0) {
                weather_left = date_x + date_w + 12;
            }
        }
        DrawWeather(root, chrome, ink, end - ox, -oy, inner, 44, std::max<lv_coord_t>(1, end - weather_left));
    }
    if (!g.land) {
        const lv_font_t* font = MuseUiFont(MuseFontRole::Body, g.scene);
        Line(root, ScreenEllipsizeText(PortraitDateText(chrome), font, g.w - 2 * g.margin), font, ink.fg,
             g.margin - ox, g.mast_h - oy, g.date_h - 2);
    }
    return root;
}

int MuseDeskPageCount(const MuseBrief& brief) {
    return MuseDeskPaginate(brief.ItemCount()).pages;
}

MuseDeskResult MuseDeskBuild(lv_obj_t* parent, const MuseDeskRequest& request) {
    MuseDeskResult result;
    if (parent == nullptr || request.brief == nullptr || request.chrome == nullptr || request.width <= 0 ||
        request.height <= 0) {
        return result;
    }
    const MuseBrief& brief = *request.brief;
    const std::vector<MuseDeskEntry> order = MuseDeskOrder(brief);
    if (order.empty()) {
        return result;
    }
    const MuseDeskPaging paging = MuseDeskPaginate(order.size());
    const int page = std::clamp(request.page, 0, paging.pages - 1);
    result.page = page;
    result.page_count = paging.pages;
    const Geometry g = MakeGeometry(request.width, request.height);
    result.ttf = MuseUiFontIsTtf(MuseFontRole::Hero, g.scene);
    const Ink ink{UiColorForeground(), UiColorBackground()};

    lv_obj_t* root = Box(parent, 0, 0, g.w, g.h);
    lv_obj_set_style_bg_color(root, ink.bg, 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    result.root = root;

    // 这一页的条目：第一条做头条，其余是次要条目
    const size_t first = static_cast<size_t>(page) * paging.per_page;
    const size_t last = std::min(order.size(), first + paging.per_page);
    const MuseDeskEntry& hero_entry = order[first];
    const MuseBriefSection& hero_section = brief.sections[hero_entry.section];
    const MuseBriefItem& hero = hero_section.items[hero_entry.item];
    std::vector<Rest> rest;
    for (size_t i = first + 1; i < last; ++i) {
        const MuseBriefSection& section = brief.sections[order[i].section];
        rest.push_back({&section.items[order[i].item], &section.name, static_cast<int>(i + 1)});
    }

    DrawMasthead(root, *request.chrome, g, ink);
    DrawFooter(root, *request.chrome, g, ink, page, paging.pages);

    const lv_coord_t body_top = g.mast_h + g.date_h;
    const lv_coord_t body_bottom = g.h - g.foot_h;
    const lv_coord_t bp = MuseUiLinePitch(MuseFontRole::Body, g.scene);
    const int n = static_cast<int>(rest.size());
    if (g.land) {
        const lv_coord_t hero_text_w = g.hero_w - 36 - 2;
        const Wrapped title = WrapHeroTitle(MuseDeskHeroTitle(hero), g, hero_text_w);
        const lv_coord_t room =
            body_bottom - body_top - g.hero_top - g.label_h - g.label_gap - title.lines * title.pitch - g.hero_bottom;
        const int body_lines =
            std::min(BodyLinesNeeded(hero, g, hero_text_w), std::max(0, static_cast<int>((room - g.body_gap) / bp)));
        DrawHero(root, hero, hero_section.name, g, ink, g.margin, body_top, title, body_lines, hero_text_w);
        if (n > 0) {
            Rect(root, g.margin + g.hero_w - 2, body_top, 2, body_bottom - body_top, ink.fg);
        }
        const lv_coord_t col_x = g.margin + g.hero_w + 34;
        const lv_coord_t col_w = g.w - g.margin - col_x;
        const lv_coord_t col_top = body_top + g.col_top;
        const lv_coord_t col_h = body_bottom - g.col_bottom - col_top;
        const std::vector<ItemFit> fits = ItemFits(g);
        ItemFit fit = fits.back();
        for (const ItemFit& candidate : fits) {
            if (n * ItemHeight(g, candidate) <= col_h) {
                fit = candidate;
                break;
            }
        }
        DrawItems(root, rest, g, ink, col_x, col_top, col_w, col_h, fit);
    } else {
        const lv_coord_t width = g.w - 2 * g.margin;
        Wrapped title = WrapHeroTitle(MuseDeskHeroTitle(hero), g, width);
        const int needed = BodyLinesNeeded(hero, g, width);
        const lv_coord_t avail = body_bottom - body_top;
        const lv_coord_t fixed = g.hero_top + g.label_h + g.label_gap + g.hero_bottom + g.rule;
        // 头条正文与条目说明争地方：头条占半屏，正文优先——由松到紧找第一个能让正文至少留 5 行的疏密，
        // 都不够就取正文行数最多的那档（条目说明收紧/去掉）
        const std::vector<ItemFit> fits = ItemFits(g);
        const int target = std::min(needed, 5);
        ItemFit fit = fits.back();
        int body_lines = -1;
        for (const ItemFit& candidate : fits) {
            const lv_coord_t room = avail - fixed - title.lines * title.pitch - n * ItemHeight(g, candidate);
            const int lines = std::min(needed, room > g.body_gap ? static_cast<int>((room - g.body_gap) / bp) : 0);
            if (lines > body_lines) {
                fit = candidate;
                body_lines = lines;
            }
            if (lines >= target) {
                fit = candidate;
                body_lines = lines;
                break;
            }
        }
        body_lines = std::max(body_lines, 0);
        // 极端情况（标题很长、条目很多）：标题再少一行
        while (title.lines > 1 && avail - fixed - title.lines * title.pitch - n * ItemHeight(g, fit) < 0) {
            title.text = TextFlowWrap(MuseDeskHeroTitle(hero).c_str(), title.font, width, title.lines - 1, &title.lines);
        }
        const lv_coord_t hero_h = DrawHero(root, hero, hero_section.name, g, ink, g.margin, body_top, title,
                                           body_lines, width);
        const lv_coord_t rule_y = body_top + hero_h;
        if (n > 0) {
            Rect(root, g.margin, rule_y, width, g.rule, ink.fg);
        }
        const lv_coord_t items_top = rule_y + g.rule;
        DrawItems(root, rest, g, ink, g.margin, items_top, width, body_bottom - items_top, fit);
    }
    return result;
}

MuseDeskChrome MuseDeskMakeChrome(const MuseBrief& brief, int carousel_minutes) {
    MuseDeskChrome chrome;
    // 「豆米 (Doumi)」→「豆米」
    std::string name = MuseServiceGetStatus().muse_name;
    const size_t paren = name.find(" (");
    if (paren != std::string::npos && paren > 0) {
        name.resize(paren);
    }
    chrome.name = name.empty() ? std::string("Muse") : name;
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    if (now >= kMuseMinValidEpoch && localtime_r(&now, &local) != nullptr) {
        char date[48];
        std::snprintf(date, sizeof(date), LangString_MUSE_DESK_DATE_FMT, local.tm_mon + 1, local.tm_mday,
                      WeatherView_WeekdayShortName(local.tm_wday));
        chrome.date = date;
    }
    const WeatherSnap snap = WeatherCacheSnapshot();
    if (std::strcmp(LangCode, "zh-CN") == 0) {
        chrome.lunar = snap.lunar;
    }
    if (snap.valid && snap.has_temp) {
        char weather[64];
        std::snprintf(weather, sizeof(weather), "%d° %s", snap.temp, WeatherView_LocalizedPhenomText(snap));
        chrome.weather = weather;
        while (!chrome.weather.empty() && chrome.weather.back() == ' ') {
            chrome.weather.pop_back();
        }
        chrome.weather_icon = snap.icon_code;
    }
    chrome.carousel_minutes = carousel_minutes;
    if (brief.received_at >= kMuseMinValidEpoch) {
        const std::time_t when = static_cast<std::time_t>(brief.received_at);
        std::tm date{};
        localtime_r(&when, &date);
        char updated[48];
        std::snprintf(updated, sizeof(updated), LangString_MUSE_BRIEF_UPDATED_FMT, date.tm_hour, date.tm_min);
        chrome.updated = updated;
    }
    int level = 0;
    bool charging = false;
    bool discharging = false;
    if (Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
        chrome.battery = level;
    }
    return chrome;
}

// ---- 后台准备：打开字体、预热最新一期的字形 ------------------------------------------

namespace {

std::atomic<bool> s_hooked{false};
std::atomic<bool> s_running{false};
std::atomic<bool> s_again{false};
std::atomic<uint32_t> s_warm_brief{0};
std::atomic<unsigned> s_warm_generation{UINT32_MAX};
std::atomic<unsigned> s_warm_glyphs{0};
std::atomic<unsigned> s_warm_ms{0};
std::atomic<bool> s_warm_ok{false};
std::atomic<bool> s_cancel{false};  // 进待机时置位：预热让路（不与待机渲染抢字体任务），唤醒后再续

// 介质代次监视：换卡、退出 U 盘模式等介质变化后，旧的字体实例按代次作废，
// 以前要等有人取字体或来新简报才会重开，Muse 页面与下次待机就一直用内置字体。这里每 3 秒看一眼代次，
// 变了且 SD 可用就重新打开字体并预热最新一期。待机停放 SD 后原样恢复不改介质代次（SdAccessMediaGeneration），
// 字体与字形缓存照用，唤醒后不再重开、不再全量预热。
constexpr int64_t kWatchPeriodUs = 3 * 1000000;
constexpr int kOpenRetries = 3;                      // 同一代次里打开失败（非文件缺失）的重试次数
esp_timer_handle_t s_watch_timer = nullptr;
std::atomic<unsigned> s_tried_generation{UINT32_MAX};  // 已为哪一代次做过准备
std::atomic<unsigned> s_retry_generation{UINT32_MAX};
std::atomic<int> s_retries{0};

void WatchMount(void*) {
    // 待机停放、U 盘模式（介质交给电脑）、没卡：等挂好再说
    if (SdAccessIsQuiescing() || static_cast<bool>(SdAccessStatus())) {
        return;
    }
    const unsigned generation = SdAccessMediaGeneration();
    if (s_tried_generation.load() == generation) {
        return;
    }
    s_tried_generation.store(generation);
    ESP_LOGI(kTag, "operation=prepare trigger=media generation=%u", generation);
    MuseDeskPrepare();
}

void Collect(std::set<uint32_t>& out, const std::string& text) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(text.data());
    size_t at = 0;
    while (at < text.size()) {
        const uint8_t c = bytes[at];
        uint32_t cp = c;
        size_t n = 1;
        if (c >= 0xf0 && at + 3 < text.size()) {
            cp = ((c & 0x07u) << 18) | ((bytes[at + 1] & 0x3fu) << 12) | ((bytes[at + 2] & 0x3fu) << 6) | (bytes[at + 3] & 0x3fu);
            n = 4;
        } else if (c >= 0xe0 && at + 2 < text.size()) {
            cp = ((c & 0x0fu) << 12) | ((bytes[at + 1] & 0x3fu) << 6) | (bytes[at + 2] & 0x3fu);
            n = 3;
        } else if (c >= 0xc0 && at + 1 < text.size()) {
            cp = ((c & 0x1fu) << 6) | (bytes[at + 1] & 0x3fu);
            n = 2;
        }
        if (cp > 0x20) {
            out.insert(cp);
        }
        at += n;
    }
}

bool Warm(MuseFontRole role, MuseScene scene, const std::set<uint32_t>& codepoints, unsigned& total) {
    if (s_cancel.load()) {
        return false;
    }
    const std::vector<uint32_t> list(codepoints.begin(), codepoints.end());
    total += static_cast<unsigned>(list.size());
    return MuseFontsPrewarm(role, scene, list.data(), list.size(), &s_cancel);
}

void RunPrepare() {
    const int64_t started = esp_timer_get_time();
    const unsigned generation = SdAccessMediaGeneration();
    s_tried_generation.store(generation);
    if (s_cancel.load()) {
        s_tried_generation.store(UINT32_MAX);  // 待机里不做；唤醒后由代次监视再触发
        return;
    }
    MuseFontsOpen();
    const MuseBriefPtr brief = MuseBriefsLatest();
    if (!MuseFontsUsable()) {
        // 文件确实不在：这一代次不再试（等换卡 / 退出 U 盘后代次变了再试）；否则多半是介质正忙，过一会儿再试
        const MuseFontsStatus fonts = MuseFontsGetStatus();
        if (s_retry_generation.exchange(generation) != generation) {
            s_retries.store(0);
        }
        if (!fonts.bold_missing && !fonts.serif_missing && s_retries.fetch_add(1) < kOpenRetries) {
            s_tried_generation.store(UINT32_MAX);
        }
        return;
    }
    if (!brief) {
        return;
    }
    if (s_warm_brief.load() == brief->id && s_warm_generation.load() == generation && s_warm_ok.load()) {
        return;  // 这一期在这张卡上已经预热过
    }
    const std::vector<MuseDeskEntry> order = MuseDeskOrder(*brief);
    const MuseDeskPaging paging = MuseDeskPaginate(order.size());
    std::set<uint32_t> heroes, titles, bodies, details;
    const MuseDeskChrome chrome = MuseDeskMakeChrome(*brief, 0);
    char masthead[96];
    std::snprintf(masthead, sizeof(masthead), LangString_MUSE_DESK_MASTHEAD_FMT, chrome.name.c_str());
    Collect(titles, masthead);
    Collect(bodies, chrome.date + " · " + chrome.lunar + "0123456789…");
    for (size_t i = 0; i < order.size(); ++i) {
        const MuseBriefItem& item = brief->sections[order[i].section].items[order[i].item];
        if (paging.per_page > 0 && i % static_cast<size_t>(paging.per_page) == 0) {
            const std::string title = MuseDeskHeroTitle(item) + "…";
            Collect(heroes, title);
            Collect(titles, title);  // 头条太长时换成条目标题字号
            Collect(bodies, MuseDeskHeroBody(item, 96) + "…");
        } else {
            Collect(titles, item.title + "…");
            Collect(details, MuseDeskDetail(item) + "…");
        }
    }
    std::set<uint32_t> serif27 = bodies;
    serif27.insert(details.begin(), details.end());  // 竖屏的条目说明也是衬线 27
    unsigned total = 0;
    bool ok = Warm(MuseFontRole::Hero, MuseScene::StandbyPortrait, heroes, total);
    ok = Warm(MuseFontRole::Title, MuseScene::StandbyPortrait, titles, total) && ok;
    ok = Warm(MuseFontRole::Title, MuseScene::StandbyLandscape, titles, total) && ok;
    ok = Warm(MuseFontRole::Body, MuseScene::StandbyPortrait, serif27, total) && ok;
    ok = Warm(MuseFontRole::Detail, MuseScene::StandbyLandscape, details, total) && ok;
    if (s_cancel.load()) {
        // 被进待机打断：不记作预热完成，唤醒后由代次监视重新触发（已预热的字形仍在缓存里，补齐很快）
        s_warm_ok.store(false);
        s_tried_generation.store(UINT32_MAX);
        ESP_LOGI(kTag, "operation=prewarm brief=%u result=cancelled ms=%u", static_cast<unsigned>(brief->id),
                 static_cast<unsigned>((esp_timer_get_time() - started) / 1000));
        return;
    }
    s_warm_brief.store(brief->id);
    s_warm_generation.store(generation);
    s_warm_glyphs.store(total);
    s_warm_ok.store(ok);
    s_warm_ms.store(static_cast<unsigned>((esp_timer_get_time() - started) / 1000));
    ESP_LOGI(kTag, "operation=prewarm brief=%u glyphs=%u ok=%d ms=%u", static_cast<unsigned>(brief->id), total, ok,
             s_warm_ms.load());
}

void PrepareTask(void*) {
    do {
        s_again.store(false);
        try {
            RunPrepare();
        } catch (const std::bad_alloc&) {
            ESP_LOGW(kTag, "operation=prewarm result=no_memory");
        }
    } while (s_again.exchange(false));
    s_running.store(false);
    vTaskDeleteWithCaps(nullptr);
}

}  // namespace

void MuseDeskCancelPrepare() {
    s_cancel.store(true);
}

void MuseDeskPrepare() {
    if (!s_hooked.exchange(true)) {
        MuseBriefsSetLatestHook(MuseDeskPrepare);
        const esp_timer_create_args_t args = {
            .callback = WatchMount,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "muse_font_watch",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&args, &s_watch_timer) == ESP_OK) {
            esp_timer_start_periodic(s_watch_timer, kWatchPeriodUs);
        } else {
            s_watch_timer = nullptr;
            ESP_LOGW(kTag, "operation=prepare stage=watch_timer result=failed");
        }
    }
    // 待机中（SD 停放）不准备；唤醒后代次监视会再调用
    if (SdAccessIsQuiescing()) {
        s_tried_generation.store(UINT32_MAX);
        return;
    }
    s_cancel.store(false);
    if (s_running.exchange(true)) {
        s_again.store(true);
        return;
    }
    // PSRAM 栈、低优先级：字形栅格化在字体自己的任务里做，这里只投递请求
    if (FirmwareCreateTask(PrepareTask, "muse_desk", 8 * 1024, nullptr, tskIDLE_PRIORITY + 1, nullptr, tskNO_AFFINITY,
                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_running.store(false);
        ESP_LOGW(kTag, "operation=prepare stage=create_task result=no_memory");
    }
}

MuseDeskPrepareStatus MuseDeskGetPrepareStatus() {
    MuseDeskPrepareStatus status;
    status.busy = s_running.load();
    status.brief = s_warm_brief.load();
    status.glyphs = s_warm_glyphs.load();
    status.ms = s_warm_ms.load();
    status.ok = s_warm_ok.load();
    return status;
}
