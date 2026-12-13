#include "ui/apps/minutes/minutes_doc.h"

#include <algorithm>
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/widgets/text_flow.h"

static constexpr lv_coord_t kBulletIndent = UiSx(26);
static constexpr lv_coord_t kTodoIndent = UiSx(44);
static constexpr lv_coord_t kTodoBox = UiSx(26);
static constexpr lv_coord_t kIconIndent = UiSx(44);   // 分节图标所占宽度
static constexpr lv_coord_t kIconSize = UiSx(28);
static constexpr lv_coord_t kCardPadH = UiSx(20);
static constexpr lv_coord_t kCardPadV = UiSy(16);
static constexpr lv_coord_t kCardGap = UiSy(14);
static constexpr lv_coord_t kCardRadius = UiSx(16);
static constexpr lv_coord_t kStroke = 2;

void MinutesDoc::Clear() {
    blocks_.clear();
    lines_.clear();
    page_starts_.clear();
    card_ = -1;
    dirty_ = true;
}

void MinutesDoc::Add(MinutesBlockKind kind, std::string text, int anchor) {
    MinutesBlock block;
    block.kind = kind;
    block.text = std::move(text);
    block.anchor = anchor;
    block.card = card_;
    blocks_.push_back(std::move(block));
    dirty_ = true;
}

void MinutesDoc::AddSection(std::string text, MinutesIcon icon, int anchor) {
    Add(MinutesBlockKind::Section, std::move(text), anchor);
    blocks_.back().icon = icon;
}

void MinutesDoc::AddTodo(std::string text, std::string sub, bool done) {
    Add(MinutesBlockKind::Todo, std::move(text));
    blocks_.back().sub = std::move(sub);
    blocks_.back().done = done;
}

const lv_font_t* MinutesDoc::FontOf(const MinutesBlock& block, bool sub) const {
    if (sub) {
        return UiFont(UiFontRole::Caption);
    }
    switch (block.kind) {
        case MinutesBlockKind::Section:
            return UiFont(UiFontRole::TitleEmphasis);
        case MinutesBlockKind::Heading:
            return UiFont(UiFontRole::Emphasis);
        case MinutesBlockKind::Meta:
            return UiFont(UiFontRole::Caption);
        default:
            return UiFont(UiFontRole::Body);
    }
}

lv_coord_t MinutesDoc::IndentOf(const MinutesBlock& block) const {
    switch (block.kind) {
        case MinutesBlockKind::Bullet:
            return kBulletIndent;
        case MinutesBlockKind::Todo:
            return kTodoIndent;
        case MinutesBlockKind::Section:
            return block.icon == MinutesIcon::None ? 0 : kIconIndent;
        default:
            return 0;
    }
}

// 同一容器里与上一块的间距（页首、卡片首块不计）
lv_coord_t MinutesDoc::GapOf(const MinutesBlock& block) const {
    switch (block.kind) {
        case MinutesBlockKind::Section:
            return UiSy(20);
        case MinutesBlockKind::Heading:
            return UiSy(22);
        case MinutesBlockKind::Todo:
            return UiSy(12);
        case MinutesBlockKind::Bullet:
        case MinutesBlockKind::Meta:
            return UiSy(6);
        default:
            return UiSy(10);
    }
}

// 从游标位置到第 index 行顶部的距离：上一张卡片的底边距、卡片间距、卡片顶边距、块间距。
// card_top 非空且这一行开启新卡片时，写入卡片外框的顶部（相对游标所在坐标系）。
lv_coord_t MinutesDoc::Advance(const Cursor& cursor, size_t index, lv_coord_t* card_top) const {
    const Line& line = lines_[index];
    const MinutesBlock& block = blocks_[line.block];
    lv_coord_t delta = 0;
    if (cursor.open_card >= 0 && block.card != cursor.open_card) {
        delta += kCardPadV;  // 收上一张卡片
    }
    const bool starting = block.card >= 0 && block.card != cursor.open_card;
    if (starting) {
        if (cursor.y + delta > 0) {
            delta += kCardGap;
        }
        if (card_top != nullptr) {
            *card_top = cursor.y + delta;
        }
        delta += kCardPadV;
    } else if (block.card < 0 && cursor.open_card >= 0) {
        delta += kCardGap;
    } else if (line.first && cursor.y > 0) {
        delta += GapOf(block);
    }
    return delta;
}

void MinutesDoc::Layout(lv_coord_t width, lv_coord_t height) {
    if (!dirty_ && width == width_ && height == height_) {
        return;
    }
    width_ = width;
    height_ = height;
    dirty_ = false;
    lines_.clear();
    page_starts_.clear();
    const lv_coord_t body_space = UiSy(8);
    const lv_coord_t small_space = UiSy(2);
    for (uint32_t b = 0; b < blocks_.size(); ++b) {
        const MinutesBlock& block = blocks_[b];
        const lv_coord_t inset = block.card >= 0 ? kCardPadH : 0;
        const lv_coord_t avail = std::max<lv_coord_t>(UiSx(40), width - 2 * inset - IndentOf(block));
        for (int part = 0; part < 2; ++part) {
            const bool sub = part == 1;
            const std::string& text = sub ? block.sub : block.text;
            if (sub && text.empty()) {
                continue;
            }
            const lv_font_t* font = FontOf(block, sub);
            const lv_coord_t space = font == UiFont(UiFontRole::Caption) ? small_space : body_space;
            std::vector<TextFlowLine> broken = TextFlowBreak(text.c_str(), font, avail);
            if (broken.empty()) {
                broken.push_back({});
            }
            for (size_t i = 0; i < broken.size(); ++i) {
                Line line;
                line.block = b;
                line.start = broken[i].start;
                line.length = broken[i].length;
                line.sub = sub;
                line.first = !sub && i == 0;
                line.height = font->line_height + space;
                lines_.push_back(line);
            }
        }
    }
    // 整页切分：卡片标题与小标题至少带上下一行，不孤悬页底；卡片的底边距预留在页内
    Cursor cursor;
    page_starts_.push_back(0);
    for (size_t i = 0; i < lines_.size(); ++i) {
        const Line& line = lines_[i];
        const MinutesBlock& block = blocks_[line.block];
        lv_coord_t delta = Advance(cursor, i, nullptr);
        lv_coord_t need = delta + line.height + (block.card >= 0 ? kCardPadV : 0);
        const bool keep = line.first && (block.kind == MinutesBlockKind::Section ||
                                         block.kind == MinutesBlockKind::Heading) && i + 1 < lines_.size();
        if (keep) {
            need += lines_[i + 1].height;
        }
        if (cursor.y > 0 && cursor.y + need > height) {
            page_starts_.push_back(static_cast<uint32_t>(i));
            cursor = {};
            delta = Advance(cursor, i, nullptr);
        }
        cursor.y += delta + line.height;
        cursor.open_card = block.card;
    }
}

int MinutesDoc::AnchorPage(int anchor) const {
    for (size_t i = 0; i < lines_.size(); ++i) {
        if (!lines_[i].first || blocks_[lines_[i].block].anchor != anchor) {
            continue;
        }
        const auto it = std::upper_bound(page_starts_.begin(), page_starts_.end(), static_cast<uint32_t>(i));
        return static_cast<int>(it - page_starts_.begin()) - 1;
    }
    return -1;
}

static lv_obj_t* Rect(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_style_bg_color(obj, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_GESTURE_BUBBLE);
    return obj;
}

// 线框：透明底、2px 边
static lv_obj_t* Frame(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, lv_coord_t radius) {
    lv_obj_t* obj = Rect(parent, x, y, w, h);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(obj, UiColorForeground(), 0);
    lv_obj_set_style_border_width(obj, kStroke, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    return obj;
}

static void DrawCheck(lv_obj_t* parent, bool inverse) {
    // 勾的折点按 26px 方框设计；用线段画，不依赖字体里有没有 ✓
    static const lv_point_precise_t kCheck[] = {{UiSx(6), UiSx(13)}, {UiSx(11), UiSx(18)}, {UiSx(20), UiSx(8)}};
    lv_obj_t* check = lv_line_create(parent);
    lv_line_set_points(check, kCheck, 3);
    lv_obj_set_style_line_color(check, inverse ? UiColorBackground() : UiColorForeground(), 0);
    lv_obj_set_style_line_width(check, UiSx(3), 0);
    lv_obj_set_style_line_rounded(check, true, 0);
    lv_obj_clear_flag(check, LV_OBJ_FLAG_CLICKABLE);
}

static void DrawTodoBox(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, bool done) {
    lv_obj_t* box = Frame(parent, x, y, kTodoBox, kTodoBox, UiSx(5));
    if (done) {
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        DrawCheck(box, true);
    }
}

void MinutesDoc::DrawIcon(lv_obj_t* parent, MinutesIcon icon, lv_coord_t x, lv_coord_t y, lv_coord_t size) {
    const lv_coord_t s = size;
    switch (icon) {
        case MinutesIcon::Summary: {
            // 文稿：圆角框 + 三道横线
            Frame(parent, x + s / 8, y, s * 3 / 4, s, UiSx(4));
            for (int i = 0; i < 3; ++i) {
                Rect(parent, x + s / 8 + UiSx(6), y + s / 4 + i * (s / 4), s * 3 / 4 - UiSx(12) - (i == 2 ? s / 6 : 0),
                     kStroke);
            }
            break;
        }
        case MinutesIcon::Points: {
            // 列表：三行「点 + 线」
            for (int i = 0; i < 3; ++i) {
                const lv_coord_t row = y + s / 6 + i * (s / 3);
                lv_obj_t* dot = Rect(parent, x, row - UiSx(2), UiSx(5), UiSx(5));
                lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
                Rect(parent, x + UiSx(10), row, s - UiSx(10), kStroke);
            }
            break;
        }
        case MinutesIcon::Todo: {
            // 夹板 + 勾
            lv_obj_t* board = Frame(parent, x + s / 10, y + UiSx(3), s * 4 / 5, s - UiSx(3), UiSx(4));
            Rect(parent, x + s * 3 / 10, y, s * 2 / 5, UiSx(6));
            lv_obj_t* holder = Rect(board, 0, 0, s * 4 / 5, s - UiSx(3));
            lv_obj_set_style_bg_opa(holder, LV_OPA_TRANSP, 0);
            static const lv_point_precise_t kTick[] = {{UiSx(5), UiSx(13)}, {UiSx(9), UiSx(17)}, {UiSx(17), UiSx(8)}};
            lv_obj_t* tick = lv_line_create(holder);
            lv_line_set_points(tick, kTick, 3);
            lv_obj_set_style_line_color(tick, UiColorForeground(), 0);
            lv_obj_set_style_line_width(tick, kStroke, 0);
            lv_obj_clear_flag(tick, LV_OBJ_FLAG_CLICKABLE);
            break;
        }
        case MinutesIcon::Keywords: {
            // 标签：圆角框 + 小圆孔
            Frame(parent, x, y + s / 6, s, s * 2 / 3, UiSx(6));
            lv_obj_t* hole = Rect(parent, x + UiSx(6), y + s / 2 - UiSx(3), UiSx(6), UiSx(6));
            lv_obj_set_style_radius(hole, LV_RADIUS_CIRCLE, 0);
            break;
        }
        case MinutesIcon::None:
        default:
            break;
    }
}

void MinutesDoc::Render(lv_obj_t* parent, int page, lv_coord_t x, lv_coord_t y0) const {
    if (page_starts_.empty() || page < 0 || page >= PageCount()) {
        return;
    }
    const uint32_t begin = page_starts_[page];
    const uint32_t end = page + 1 < PageCount() ? page_starts_[page + 1] : static_cast<uint32_t>(lines_.size());
    Cursor cursor;
    lv_coord_t card_top = 0;
    const auto close_card = [&]() {
        Frame(parent, x, y0 + card_top, width_, cursor.y + kCardPadV - card_top, kCardRadius);
    };
    for (uint32_t i = begin; i < end; ++i) {
        const Line& line = lines_[i];
        const MinutesBlock& block = blocks_[line.block];
        if (cursor.open_card >= 0 && block.card != cursor.open_card) {
            close_card();
        }
        const lv_coord_t delta = Advance(cursor, i, &card_top);
        const lv_coord_t top = y0 + cursor.y + delta;
        const lv_font_t* font = FontOf(block, line.sub);
        const lv_coord_t left = x + (block.card >= 0 ? kCardPadH : 0);
        if (line.first && block.kind == MinutesBlockKind::Bullet) {
            const lv_coord_t dot = UiSx(7);
            lv_obj_t* mark = Rect(parent, left + UiSx(6), top + (font->line_height - dot) / 2, dot, dot);
            lv_obj_set_style_radius(mark, LV_RADIUS_CIRCLE, 0);
        } else if (line.first && block.kind == MinutesBlockKind::Todo) {
            DrawTodoBox(parent, left + UiSx(2), top + (font->line_height - kTodoBox) / 2, block.done);
        } else if (line.first && block.kind == MinutesBlockKind::Section) {
            DrawIcon(parent, block.icon, left, top + (font->line_height - kIconSize) / 2, kIconSize);
        }
        const std::string& text = line.sub ? block.sub : block.text;
        if (line.length > 0) {
            const std::string piece = text.substr(line.start, line.length);
            lv_obj_t* label = TextFlowLabel(parent, piece.c_str(), font, 0);
            if (block.kind == MinutesBlockKind::Notice) {
                lv_obj_set_width(label, width_ - (left - x) * 2);
                lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_set_pos(label, left, top);
            } else {
                lv_obj_set_pos(label, left + IndentOf(block), top);
            }
        }
        cursor.y += delta + line.height;
        cursor.open_card = block.card;
    }
    if (cursor.open_card >= 0) {
        close_card();
    }
}
