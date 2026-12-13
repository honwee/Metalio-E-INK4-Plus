#include "ui/common/widgets/muse_board.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>
#include "assets/lang_config.h"
#include "assets/lang_muse.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/widgets/muse_board_layout.h"
#include "ui/common/widgets/screen_text.h"
#include "ui/common/widgets/text_flow.h"

namespace {

// 版面尺寸都从字体行高推出来，不按板型写死像素
struct Style {
    const lv_font_t* small = nullptr;       // 条目、页签、状态行
    const lv_font_t* small_bold = nullptr;  // 条目标题、卡片标题栏
    const lv_font_t* body = nullptr;        // 详情正文
    const lv_font_t* body_bold = nullptr;   // 刊名、详情大标题
    lv_coord_t lh_small = 0;
    lv_coord_t lh_body = 0;
    lv_coord_t u = 0;                       // 基本间距单位
    lv_color_t fg{};
    lv_color_t bg{};
};

Style MakeStyle() {
    Style style;
    style.small = UiFont(UiFontRole::Caption);
    style.small_bold = UiFont(UiFontRole::CaptionEmphasis);
    style.body = UiFont(UiFontRole::Body);
    style.body_bold = UiFont(UiFontRole::Emphasis);
    style.lh_small = style.small->line_height;
    style.lh_body = style.body->line_height;
    style.u = std::max<lv_coord_t>(4, style.lh_small / 6);
    style.fg = UiColorForeground();
    style.bg = UiColorBackground();
    return style;
}

lv_obj_t* Box(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, std::max<lv_coord_t>(1, w), std::max<lv_coord_t>(1, h));
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_CLICKABLE);
    return box;
}

void Fill(lv_obj_t* obj, lv_color_t color) {
    lv_obj_set_style_bg_color(obj, color, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
}

void Outline(lv_obj_t* obj, lv_coord_t width, lv_color_t color, lv_border_side_t sides = LV_BORDER_SIDE_FULL) {
    lv_obj_set_style_border_width(obj, width, 0);
    lv_obj_set_style_border_color(obj, color, 0);
    lv_obj_set_style_border_side(obj, sides, 0);
}

lv_obj_t* Text(lv_obj_t* parent, const std::string& text, const lv_font_t* font, lv_color_t color, lv_coord_t x,
               lv_coord_t y, lv_coord_t line_space = 0) {
    lv_obj_t* label = TextFlowLabel(parent, text.c_str(), font, line_space);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_pos(label, x, y);
    return label;
}

void MakeClickable(lv_obj_t* obj, lv_event_cb_t callback, intptr_t data) {
    if (callback == nullptr) {
        return;
    }
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(obj);
    lv_obj_add_event_cb(obj, callback, LV_EVENT_CLICKED, reinterpret_cast<void*>(data));
}

lv_coord_t TextWidth(const lv_font_t* font, const std::string& text) {
    return ScreenMeasureTextWidth(font, text.c_str());
}

// 圆角小框（「5 条」、来源标签）；inverted = 实心反色。返回宽度。
lv_coord_t Chip(lv_obj_t* parent, const Style& style, const std::string& text, lv_coord_t x, lv_coord_t y,
                lv_coord_t height, bool inverted, lv_color_t ink, lv_color_t paper) {
    const lv_coord_t width = TextWidth(style.small, text) + 2 * style.u + 2;
    lv_obj_t* chip = Box(parent, x, y, width, height);
    lv_obj_set_style_radius(chip, style.u, 0);
    if (inverted) {
        Fill(chip, ink);
    } else {
        Outline(chip, 1, ink);
    }
    lv_obj_t* label = Text(chip, text, style.small, inverted ? paper : ink, 0, 0);
    lv_obj_center(label);
    return width;
}

// ---- 条目排版 ---------------------------------------------------------------------

struct ItemLayout {
    std::string title;           // 已断行
    int title_lines = 1;
    std::string summary;         // 已断行；inline_summary 时是单行（含分隔的竖线）
    int summary_lines = 0;
    bool inline_summary = false; // 一句话接在标题同一行
    lv_coord_t title_width = 0;
    std::string preview;         // 分栏视图：正文前两行
    int preview_lines = 0;
    lv_coord_t height = 0;
};

// 标题与一句话之间的分隔：字库里有全角竖线就用它，否则退回 ASCII
const char* Separator(const Style& style) {
    static constexpr const char kWide[] = "\xEF\xBD\x9C";  // ｜
    return ScreenFontHasText(style.small, kWide) ? kWide : " | ";
}

// 概览里的一条：「▪ 标题｜一句话」，一行放不下就把一句话换到第二行
ItemLayout LayoutOverviewItem(const Style& style, const MuseBriefItem& item, lv_coord_t text_width) {
    ItemLayout layout;
    const lv_coord_t line_gap = style.u / 2;
    layout.title_width = TextWidth(style.small_bold, item.title);
    if (!item.summary.empty()) {
        const std::string tail = std::string(Separator(style)) + item.summary;
        if (layout.title_width + TextWidth(style.small, tail) <= text_width) {
            layout.title = item.title;
            layout.summary = tail;
            layout.summary_lines = 1;
            layout.inline_summary = true;
            layout.height = style.lh_small;
            return layout;
        }
    }
    layout.title = TextFlowWrap(item.title.c_str(), style.small_bold, text_width, 2, &layout.title_lines);
    layout.height = layout.title_lines * style.lh_small + (layout.title_lines - 1) * line_gap;
    if (!item.summary.empty()) {
        layout.summary = TextFlowWrap(item.summary.c_str(), style.small, text_width, 2, &layout.summary_lines);
        layout.height += line_gap + layout.summary_lines * style.lh_small + (layout.summary_lines - 1) * line_gap;
    }
    return layout;
}

// 分栏视图里的一条：标题（加粗）+ 一句话 + 正文前两行
ItemLayout LayoutSectionItem(const Style& style, const MuseBriefItem& item, lv_coord_t text_width) {
    ItemLayout layout;
    const lv_coord_t line_gap = style.u / 2;
    layout.title = TextFlowWrap(item.title.c_str(), style.body_bold, text_width, 2, &layout.title_lines);
    layout.height = layout.title_lines * style.lh_body + (layout.title_lines - 1) * line_gap;
    if (!item.summary.empty()) {
        layout.summary = TextFlowWrap(item.summary.c_str(), style.small_bold, text_width, 2, &layout.summary_lines);
        layout.height += line_gap + layout.summary_lines * style.lh_small + (layout.summary_lines - 1) * line_gap;
    }
    // 两行预览：有 detail（一到两句、含关键事实）就用它，否则取正文开头
    const std::string& preview = item.detail.empty() ? item.body : item.detail;
    if (!preview.empty()) {
        layout.preview = TextFlowWrap(preview.c_str(), style.small, text_width, 2, &layout.preview_lines);
        layout.height += line_gap + layout.preview_lines * style.lh_small + (layout.preview_lines - 1) * line_gap;
    }
    layout.height += 2 * style.u;  // 条目上下的留白（下方有分隔线）
    return layout;
}

// ---- 版面骨架：刊头、页签、底部一句话、状态行 --------------------------------------

struct Frame {
    lv_obj_t* root = nullptr;
    lv_obj_t* masthead = nullptr;
    lv_obj_t* left_label = nullptr;
    lv_obj_t* status_label = nullptr;
    lv_coord_t pad = 0;        // 左右留白
    lv_coord_t body_y = 0;
    lv_coord_t body_h = 0;
    lv_coord_t status_text_w = 0;
};

void BuildMasthead(Frame& frame, const Style& style, const MuseBoardRequest& request, lv_coord_t height) {
    const lv_coord_t w = request.width;
    frame.masthead = Box(frame.root, 0, 0, w, height);
    Outline(frame.masthead, 3, style.fg, LV_BORDER_SIDE_BOTTOM);
    const lv_coord_t inner_h = height - 3;
    const std::string title = ScreenEllipsizeText(request.brief->title, style.body_bold, w / 2);
    const lv_coord_t title_w = TextWidth(style.body_bold, title);
    lv_obj_t* title_label = Text(frame.masthead, title, style.body_bold, style.fg, (w - title_w) / 2,
                                 (inner_h - style.lh_body) / 2);
    (void)title_label;
    const lv_coord_t side_w = std::max<lv_coord_t>(0, (w - title_w) / 2 - frame.pad - 2 * style.u);
    // 左：Muse 的名字或连接状态。调用方会改文字，所以给定宽度、放不下时省略
    const lv_coord_t left_w = std::max<lv_coord_t>(1, side_w - request.left_inset);
    frame.left_label = lv_label_create(frame.masthead);
    lv_obj_set_style_text_font(frame.left_label, style.small, 0);
    lv_obj_set_style_text_color(frame.left_label, style.fg, 0);
    lv_label_set_long_mode(frame.left_label, LV_LABEL_LONG_DOT);
    lv_obj_set_size(frame.left_label, left_w, style.lh_small);
    lv_obj_set_pos(frame.left_label, frame.pad + request.left_inset, (inner_h - style.lh_small) / 2);
    lv_label_set_text(frame.left_label, request.left_text ? request.left_text : "");
    lv_obj_clear_flag(frame.left_label, LV_OBJ_FLAG_CLICKABLE);
    // 右：期号
    if (!request.brief->issue.empty() && side_w > 0) {
        const std::string issue = ScreenEllipsizeText(request.brief->issue, style.small, side_w);
        Text(frame.masthead, issue, style.small, style.fg, w - frame.pad - TextWidth(style.small, issue),
             (inner_h - style.lh_small) / 2);
    }
}

// 页签行：「概览 + 各分栏名」，当前页签黑底白字；放不下时只显示当前页签附近的一段，两端用「…」示意
void BuildTabs(Frame& frame, const Style& style, const MuseBoardRequest& request, lv_coord_t y, lv_coord_t height,
               int active) {
    const lv_coord_t w = request.width;
    lv_obj_t* row = Box(frame.root, 0, y, w, height);
    Outline(row, 1, style.fg, LV_BORDER_SIDE_BOTTOM);
    std::vector<std::string> names;
    names.emplace_back(LangString_MUSE_BRIEF_OVERVIEW);
    for (const auto& section : request.brief->sections) {
        names.push_back(section.name);
    }
    const lv_coord_t cell_pad = 2 * style.u + style.u / 2;
    std::vector<lv_coord_t> widths;
    for (const auto& name : names) {
        widths.push_back(TextWidth(style.small, name) + 2 * cell_pad);
    }
    const lv_coord_t more_w = TextWidth(style.small, "…") + 2 * style.u;
    const lv_coord_t avail = w - 2 * frame.pad;
    // 从 first 起尽量多放；当前页签不在窗口里就把窗口右移
    const int count = static_cast<int>(names.size());
    int first = 0;
    int last = 0;  // 不含
    for (;;) {
        lv_coord_t used = first > 0 ? more_w : 0;
        last = first;
        while (last < count && used + widths[last] + (last + 1 < count ? more_w : 0) <= avail) {
            used += widths[last++];
        }
        if (last == first) {
            last = first + 1;  // 一个都放不下也至少放一个
        }
        if (active < last || first >= count - 1) {
            break;
        }
        ++first;
    }
    lv_coord_t x = frame.pad;
    const lv_coord_t cell_h = height - 1;
    if (first > 0) {
        Text(row, "…", style.small, style.fg, x + style.u, (cell_h - style.lh_small) / 2);
        x += more_w;
    }
    for (int i = first; i < last; ++i) {
        lv_obj_t* cell = Box(row, x, 0, widths[i], cell_h);
        const bool current = i == active;
        if (current) {
            Fill(cell, style.fg);
        }
        lv_obj_t* label = Text(cell, names[i], current ? style.small_bold : style.small, current ? style.bg : style.fg,
                               0, 0);
        lv_obj_center(label);
        MakeClickable(cell, request.on_tab, i);
        x += widths[i];
    }
    if (last < count) {
        Text(row, "…", style.small, style.fg, x + style.u, (cell_h - style.lh_small) / 2);
    }
}

// 搭好骨架并算出正文区域；状态行的文字在知道页数之后由 FinishStatus 填
Frame BuildFrame(lv_obj_t* parent, const Style& style, const MuseBoardRequest& request, bool tabs, int active_tab) {
    Frame frame;
    const lv_coord_t w = request.width;
    const lv_coord_t h = request.height;
    frame.pad = 2 * style.u + style.u / 2;
    frame.root = Box(parent, 0, 0, w, h);
    Fill(frame.root, style.bg);
    lv_obj_set_style_text_color(frame.root, style.fg, 0);
    lv_obj_set_style_text_font(frame.root, style.small, 0);

    const lv_coord_t mast_h = style.lh_body + 3 * style.u + 3;
    BuildMasthead(frame, style, request, mast_h);
    lv_coord_t y = mast_h;
    if (tabs) {
        const lv_coord_t tab_h = style.lh_small + 3 * style.u + 1;
        BuildTabs(frame, style, request, y, tab_h, active_tab);
        y += tab_h;
    }
    y += 2 * style.u;

    // 自下而上：状态行、底部一句话
    const bool has_buttons = request.buttons[0].text != nullptr || request.buttons[1].text != nullptr;
    const lv_coord_t status_h = has_buttons ? style.lh_small + 5 * style.u : style.lh_small + 2 * style.u;
    lv_obj_t* status = Box(frame.root, 0, h - status_h, w, status_h);
    Outline(status, 1, style.fg, LV_BORDER_SIDE_TOP);
    lv_coord_t right = w - frame.pad;
    for (int i = 1; i >= 0; --i) {
        const MuseBoardButton& button = request.buttons[i];
        if (button.text == nullptr) {
            continue;
        }
        const lv_coord_t button_w = TextWidth(style.small, button.text) + 6 * style.u;
        const lv_coord_t button_h = status_h - 1 - 2 * style.u + style.u / 2;
        lv_obj_t* cell = Box(status, right - button_w, (status_h - 1 - button_h) / 2, button_w, button_h);
        Outline(cell, 1, style.fg);
        lv_obj_set_style_radius(cell, style.u, 0);
        lv_obj_t* label = Text(cell, button.text, style.small, style.fg, 0, 0);
        lv_obj_center(label);
        MakeClickable(cell, button.on_click, 0);
        lv_obj_set_ext_click_area(cell, style.u);
        right -= button_w + 2 * style.u;
    }
    frame.status_text_w = std::max<lv_coord_t>(1, right - frame.pad);
    frame.status_label = lv_label_create(status);
    lv_obj_set_style_text_font(frame.status_label, style.small, 0);
    lv_obj_set_style_text_color(frame.status_label, style.fg, 0);
    lv_label_set_long_mode(frame.status_label, LV_LABEL_LONG_DOT);
    lv_obj_set_size(frame.status_label, frame.status_text_w, style.lh_small);
    lv_obj_set_pos(frame.status_label, frame.pad, (status_h - 1 - style.lh_small) / 2);
    lv_obj_clear_flag(frame.status_label, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text(frame.status_label, "");

    lv_coord_t bottom = h - status_h;
    if (!request.brief->note.empty()) {
        const lv_coord_t note_h = style.lh_small + 2 * style.u;
        lv_obj_t* note = Box(frame.root, 0, bottom - note_h, w, note_h);
        Outline(note, 1, style.fg, LV_BORDER_SIDE_TOP);
        Text(note, ScreenEllipsizeText(request.brief->note, style.small, w - 2 * frame.pad), style.small, style.fg,
             frame.pad, (note_h - 1 - style.lh_small) / 2);
        bottom -= note_h;
    }
    frame.body_y = y;
    frame.body_h = std::max<lv_coord_t>(style.lh_small, bottom - 2 * style.u - y);
    return frame;
}

void FinishStatus(const Frame& frame, const MuseBoardRequest& request, int page, int page_count,
                  const std::string& extra) {
    std::string text;
    if (request.show_page_number) {
        char pages[48];
        std::snprintf(pages, sizeof(pages), LangString_MUSE_BRIEF_PAGE_FMT, page + 1, page_count);
        text = pages;
    }
    for (const std::string& part : {extra, std::string(request.footer_text ? request.footer_text : "")}) {
        if (part.empty()) {
            continue;
        }
        if (!text.empty()) {
            text.append(" · ");
        }
        text.append(part);
    }
    lv_label_set_text(frame.status_label, text.c_str());
}

int ClampPage(int page, int count) {
    return std::clamp(page, 0, std::max(1, count) - 1);
}

int ColumnCount(const Style& style, lv_coord_t width) {
    // 每列至少放得下 22 个汉字宽的条目才分两栏（横屏），否则单列
    const lv_coord_t glyph = std::max<lv_coord_t>(1, lv_font_get_glyph_width(style.small, 0x4E2D, 0));
    return width >= 44 * glyph ? 2 : 1;
}

// ---- 概览 -------------------------------------------------------------------------

MuseBoardResult BuildOverview(lv_obj_t* parent, const Style& style, const MuseBoardRequest& request) {
    const MuseBrief& brief = *request.brief;
    Frame frame = BuildFrame(parent, style, request, request.show_tabs, 0);
    const int columns = ColumnCount(style, request.width);
    const lv_coord_t column_gap = 3 * style.u;
    const lv_coord_t column_w = (request.width - 2 * frame.pad - (columns - 1) * column_gap) / columns;
    const lv_coord_t border = 2;
    const lv_coord_t card_pad = 2 * style.u;
    const lv_coord_t bullet_w = 3 * style.u;
    const lv_coord_t text_w = column_w - 2 * border - 2 * card_pad - bullet_w;
    const lv_coord_t head_h = style.lh_small + 2 * style.u;
    const lv_coord_t item_gap = style.u + style.u / 2;
    const lv_coord_t overhead = 2 * border + head_h + 1 + 2 * (style.u + style.u / 2);

    std::vector<std::vector<ItemLayout>> layouts(brief.sections.size());
    std::vector<std::vector<int>> heights(brief.sections.size());
    for (size_t s = 0; s < brief.sections.size(); ++s) {
        for (const auto& item : brief.sections[s].items) {
            layouts[s].push_back(LayoutOverviewItem(style, item, text_w));
            heights[s].push_back(layouts[s].back().height);
        }
    }
    const std::vector<MuseBoardPage> pages = MuseBoardPaginate(heights, overhead, item_gap, 2 * style.u, frame.body_h, columns);
    const int page = ClampPage(request.page, static_cast<int>(pages.size()));

    lv_obj_t* body = Box(frame.root, frame.pad, frame.body_y, request.width - 2 * frame.pad, frame.body_h);
    for (const MuseBoardFragment& fragment : pages[page]) {
        const MuseBriefSection& section = brief.sections[fragment.section];
        const bool lead = fragment.section == 0;  // 第一栏：反色标题栏、加粗外框
        const lv_coord_t frame_w = lead ? border + 1 : border;
        lv_obj_t* card = Box(body, fragment.column * (column_w + column_gap), fragment.y, column_w, fragment.height);
        Outline(card, frame_w, style.fg);
        const lv_coord_t inner_w = column_w - 2 * frame_w;
        // 标题栏：「01 主线」+ 右侧「5 条」
        // 标题栏高度随外框粗细微调，使各卡片的总高度一致（分页按同一个固定开销算）
        const lv_coord_t head_box_h = head_h + 1 + 2 * (border - frame_w);
        lv_obj_t* head = Box(card, 0, 0, inner_w, head_box_h);
        if (lead) {
            Fill(head, style.fg);
        } else {
            Outline(head, 1, style.fg, LV_BORDER_SIDE_BOTTOM);
        }
        const lv_color_t ink = lead ? style.bg : style.fg;
        const lv_color_t paper = lead ? style.fg : style.bg;
        char number[16];
        std::snprintf(number, sizeof(number), "%02d ", fragment.section + 1);
        std::string heading = number + section.name;
        if (fragment.first > 0) {
            heading.append(LangString_MUSE_BRIEF_CONTINUED);
        }
        char count[24];
        std::snprintf(count, sizeof(count), LangString_MUSE_BRIEF_COUNT_FMT, static_cast<int>(section.items.size()));
        const lv_coord_t chip_h = style.lh_small + 2;
        const lv_coord_t chip_w = TextWidth(style.small, count) + 2 * style.u + 2;
        const lv_coord_t head_inner = head_h;
        heading = ScreenEllipsizeText(heading, style.small_bold, inner_w - 2 * card_pad - chip_w - style.u);
        Text(head, heading, style.small_bold, ink, card_pad, (head_inner - style.lh_small) / 2);
        // 反色标题栏里的小框用纸色描边
        Chip(head, style, count, inner_w - card_pad - chip_w, (head_inner - chip_h) / 2, chip_h, false, ink, paper);
        MakeClickable(head, request.on_tab, fragment.section + 1);

        lv_coord_t y = head_box_h + style.u + style.u / 2;
        for (int i = 0; i < fragment.count; ++i) {
            const int index = fragment.first + i;
            const ItemLayout& layout = layouts[fragment.section][index];
            lv_obj_t* row = Box(card, card_pad, y, inner_w - 2 * card_pad, layout.height);
            const lv_coord_t dot = std::max<lv_coord_t>(5, style.u + 2);
            lv_obj_t* bullet = Box(row, 0, (style.lh_small - dot) / 2, dot, dot);
            Fill(bullet, style.fg);
            const lv_coord_t line_gap = style.u / 2;
            Text(row, layout.title, style.small_bold, style.fg, bullet_w, 0, line_gap);
            if (layout.inline_summary) {
                Text(row, layout.summary, style.small, style.fg, bullet_w + layout.title_width, 0);
            } else if (layout.summary_lines > 0) {
                Text(row, layout.summary, style.small, style.fg, bullet_w,
                     layout.title_lines * style.lh_small + layout.title_lines * line_gap, line_gap);
            }
            MakeClickable(row, request.on_item, (static_cast<intptr_t>(fragment.section) << 8) | index);
            y += layout.height + item_gap;
        }
    }
    FinishStatus(frame, request, page, static_cast<int>(pages.size()), "");
    return {frame.root, frame.masthead, frame.left_label, page, static_cast<int>(pages.size())};
}

// ---- 分栏视图 ---------------------------------------------------------------------

MuseBoardResult BuildSection(lv_obj_t* parent, const Style& style, const MuseBoardRequest& request) {
    const MuseBrief& brief = *request.brief;
    const int section_index = std::clamp(request.section, 0, static_cast<int>(brief.sections.size()) - 1);
    const MuseBriefSection& section = brief.sections[section_index];
    Frame frame = BuildFrame(parent, style, request, request.show_tabs, section_index + 1);
    const int columns = ColumnCount(style, request.width);
    const lv_coord_t column_gap = 4 * style.u;
    const lv_coord_t column_w = (request.width - 2 * frame.pad - (columns - 1) * column_gap) / columns;
    const lv_coord_t number_w = TextWidth(style.small_bold, "00") + 2 * style.u;
    const lv_coord_t text_w = column_w - number_w;

    std::vector<ItemLayout> layouts;
    std::vector<std::vector<int>> heights(1);
    for (const auto& item : section.items) {
        layouts.push_back(LayoutSectionItem(style, item, text_w));
        heights[0].push_back(layouts.back().height);
    }
    const std::vector<MuseBoardPage> pages = MuseBoardPaginate(heights, 0, 0, 0, frame.body_h, columns);
    const int page = ClampPage(request.page, static_cast<int>(pages.size()));

    lv_obj_t* body = Box(frame.root, frame.pad, frame.body_y, request.width - 2 * frame.pad, frame.body_h);
    const lv_coord_t line_gap = style.u / 2;
    for (const MuseBoardFragment& fragment : pages[page]) {
        lv_coord_t y = fragment.y;
        for (int i = 0; i < fragment.count; ++i) {
            const int index = fragment.first + i;
            const ItemLayout& layout = layouts[index];
            lv_obj_t* row = Box(body, fragment.column * (column_w + column_gap), y, column_w, layout.height);
            Outline(row, 1, style.fg, LV_BORDER_SIDE_BOTTOM);
            char number[16];
            std::snprintf(number, sizeof(number), "%02d", index + 1);
            Text(row, number, style.small_bold, style.fg, 0, style.u + (style.lh_body - style.lh_small) / 2);
            lv_coord_t text_y = style.u;
            Text(row, layout.title, style.body_bold, style.fg, number_w, text_y, line_gap);
            text_y += layout.title_lines * style.lh_body + layout.title_lines * line_gap;
            if (layout.summary_lines > 0) {
                Text(row, layout.summary, style.small_bold, style.fg, number_w, text_y, line_gap);
                text_y += layout.summary_lines * style.lh_small + layout.summary_lines * line_gap;
            }
            if (layout.preview_lines > 0) {
                Text(row, layout.preview, style.small, style.fg, number_w, text_y, line_gap);
            }
            MakeClickable(row, request.on_item, (static_cast<intptr_t>(section_index) << 8) | index);
            y += layout.height;
        }
    }
    char count[24];
    std::snprintf(count, sizeof(count), LangString_MUSE_BRIEF_COUNT_FMT, static_cast<int>(section.items.size()));
    FinishStatus(frame, request, page, static_cast<int>(pages.size()), section.name + " " + count);
    return {frame.root, frame.masthead, frame.left_label, page, static_cast<int>(pages.size())};
}

// ---- 详情视图 ---------------------------------------------------------------------

MuseBoardResult BuildDetail(lv_obj_t* parent, const Style& style, const MuseBoardRequest& request) {
    const MuseBrief& brief = *request.brief;
    const int section_index = std::clamp(request.section, 0, static_cast<int>(brief.sections.size()) - 1);
    const MuseBriefSection& section = brief.sections[section_index];
    const int item_index = std::clamp(request.item, 0, static_cast<int>(section.items.size()) - 1);
    const MuseBriefItem& item = section.items[item_index];
    Frame frame = BuildFrame(parent, style, request, false, 0);
    const lv_coord_t width = request.width - 2 * frame.pad;
    lv_obj_t* body = Box(frame.root, frame.pad, frame.body_y, width, frame.body_h);

    // 顶部一行：黑底白字小标签「分栏名 · 2/5」，右侧来源小框（每页都有）
    const lv_coord_t chip_h = style.lh_small + style.u;
    char position[32];
    std::snprintf(position, sizeof(position), " · %d/%d", item_index + 1, static_cast<int>(section.items.size()));
    Chip(body, style, section.name + position, 0, 0, chip_h, true, style.fg, style.bg);
    lv_coord_t right = width;
    for (auto source = item.sources.rbegin(); source != item.sources.rend(); ++source) {
        const lv_coord_t chip_w = TextWidth(style.small, *source) + 2 * style.u + 2;
        if (right - chip_w < width / 2) {
            break;
        }
        Chip(body, style, *source, right - chip_w, 0, chip_h, false, style.fg, style.bg);
        right -= chip_w + style.u;
    }
    const lv_coord_t top_h = chip_h + 2 * style.u;

    // 第一页还有大标题与一句话
    const lv_coord_t title_gap = style.u;
    int title_lines = 0;
    const std::string title = TextFlowWrap(item.title.c_str(), style.body_bold, width, 4, &title_lines);
    lv_coord_t head_h = title_lines * style.lh_body + (title_lines - 1) * title_gap;
    int summary_lines = 0;
    std::string summary;
    if (!item.summary.empty()) {
        summary = TextFlowWrap(item.summary.c_str(), style.small_bold, width, 3, &summary_lines);
        head_h += 2 * style.u + summary_lines * style.lh_small + (summary_lines - 1) * (style.u / 2);
    }
    head_h += 3 * style.u;

    // 正文：左侧粗竖线，行距舒适；按行分页，整页不重叠
    const lv_coord_t bar_w = std::max<lv_coord_t>(4, style.u);
    const lv_coord_t text_x = bar_w + 3 * style.u;
    const lv_coord_t line_space = style.lh_body / 3;
    const lv_coord_t pitch = style.lh_body + line_space;
    const std::vector<TextFlowLine> lines =
        item.body.empty() ? std::vector<TextFlowLine>() : TextFlowBreak(item.body.c_str(), style.body, width - text_x);
    const int total = static_cast<int>(lines.size());
    const auto capacity = [&](lv_coord_t used) {
        return std::max<int>(1, static_cast<int>((frame.body_h - used + line_space) / pitch));
    };
    const int first_capacity = capacity(top_h + head_h);
    const int later_capacity = capacity(top_h);
    const int page_count = total <= first_capacity ? 1 : 1 + (total - first_capacity + later_capacity - 1) / later_capacity;
    const int page = ClampPage(request.page, page_count);

    lv_coord_t y = top_h;
    if (page == 0) {
        Text(body, title, style.body_bold, style.fg, 0, y, title_gap);
        y += title_lines * style.lh_body + (title_lines - 1) * title_gap;
        if (summary_lines > 0) {
            y += 2 * style.u;
            Text(body, summary, style.small_bold, style.fg, 0, y, style.u / 2);
            y += summary_lines * style.lh_small + (summary_lines - 1) * (style.u / 2);
        }
        y += 3 * style.u;
    }
    const int first_line = page == 0 ? 0 : first_capacity + (page - 1) * later_capacity;
    const int line_count = std::min(total - first_line, page == 0 ? first_capacity : later_capacity);
    if (line_count > 0) {
        lv_obj_t* bar = Box(body, 0, y, bar_w, line_count * pitch - line_space);
        Fill(bar, style.fg);
        Text(body, TextFlowJoin(item.body.c_str(), lines, first_line, line_count), style.body, style.fg, text_x, y,
             line_space);
    }
    FinishStatus(frame, request, page, page_count, "");
    return {frame.root, frame.masthead, frame.left_label, page, page_count};
}

}  // namespace

MuseBoardResult MuseBoardBuild(lv_obj_t* parent, const MuseBoardRequest& request) {
    if (parent == nullptr || request.brief == nullptr || request.brief->sections.empty() || request.width <= 0 ||
        request.height <= 0) {
        return {};
    }
    const Style style = MakeStyle();
    switch (request.mode) {
        case MuseBoardMode::Section:
            return BuildSection(parent, style, request);
        case MuseBoardMode::Detail:
            return BuildDetail(parent, style, request);
        case MuseBoardMode::Overview:
        default:
            return BuildOverview(parent, style, request);
    }
}
