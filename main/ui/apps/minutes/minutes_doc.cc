#include "ui/apps/minutes/minutes_doc.h"

#include <algorithm>
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/widgets/text_flow.h"

static constexpr lv_coord_t kBulletIndent = UiSx(26);
static constexpr lv_coord_t kTodoIndent = UiSx(42);
static constexpr lv_coord_t kTodoBox = UiSx(24);

void MinutesDoc::Clear() {
    blocks_.clear();
    lines_.clear();
    page_starts_.clear();
    dirty_ = true;
}

void MinutesDoc::Add(MinutesBlockKind kind, std::string text, int anchor) {
    MinutesBlock block;
    block.kind = kind;
    block.text = std::move(text);
    block.anchor = anchor;
    blocks_.push_back(std::move(block));
    dirty_ = true;
}

void MinutesDoc::AddTodo(std::string text, std::string sub, bool done, int anchor) {
    MinutesBlock block;
    block.kind = MinutesBlockKind::Todo;
    block.text = std::move(text);
    block.sub = std::move(sub);
    block.done = done;
    block.anchor = anchor;
    blocks_.push_back(std::move(block));
    dirty_ = true;
}

const lv_font_t* MinutesDoc::FontOf(const MinutesBlock& block, bool sub) const {
    if (sub) {
        return UiFont(UiFontRole::Caption);
    }
    switch (block.kind) {
        case MinutesBlockKind::Title:
            return UiFont(UiFontRole::LargeEmphasis);
        case MinutesBlockKind::Meta:
            return UiFont(UiFontRole::Caption);
        case MinutesBlockKind::Section:
            return UiFont(UiFontRole::TitleEmphasis);
        case MinutesBlockKind::Heading:
            return UiFont(UiFontRole::Emphasis);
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
        default:
            return 0;
    }
}

// 与上一块的间距（页首不计）
lv_coord_t MinutesDoc::GapOf(const MinutesBlock& block) const {
    switch (block.kind) {
        case MinutesBlockKind::Section:
            return UiSy(26);
        case MinutesBlockKind::Heading:
            return UiSy(16);
        case MinutesBlockKind::Todo:
            return UiSy(12);
        case MinutesBlockKind::Meta:
            return UiSy(6);
        case MinutesBlockKind::Bullet:
            return UiSy(6);
        default:
            return UiSy(10);
    }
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
    const lv_coord_t body_space = UiSy(6);
    const lv_coord_t small_space = UiSy(2);
    for (uint32_t b = 0; b < blocks_.size(); ++b) {
        const MinutesBlock& block = blocks_[b];
        const lv_coord_t avail = std::max<lv_coord_t>(UiSx(40), width - IndentOf(block));
        for (int part = 0; part < 2; ++part) {
            const bool sub = part == 1;
            const std::string& text = sub ? block.sub : block.text;
            if (sub && text.empty()) {
                continue;
            }
            const lv_font_t* font = FontOf(block, sub);
            const lv_coord_t space = font == UiFont(UiFontRole::Caption) ? small_space : body_space;
            // 分节标题上方的细线算进它第一行的高度
            const lv_coord_t extra = block.kind == MinutesBlockKind::Section ? UiSy(12) : 0;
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
                line.height = font->line_height + space + (line.first ? extra : 0);
                lines_.push_back(line);
            }
        }
    }
    // 整页切分：分节与小标题至少带上下一行，不孤悬页底
    lv_coord_t y = 0;
    page_starts_.push_back(0);
    for (size_t i = 0; i < lines_.size(); ++i) {
        const Line& line = lines_[i];
        const MinutesBlock& block = blocks_[line.block];
        const lv_coord_t gap = line.first && y > 0 ? GapOf(block) : 0;
        lv_coord_t need = gap + line.height;
        const bool keep = line.first && (block.kind == MinutesBlockKind::Section ||
                                         block.kind == MinutesBlockKind::Heading) && i + 1 < lines_.size();
        if (keep) {
            const Line& next = lines_[i + 1];
            need += (next.first ? GapOf(blocks_[next.block]) : 0) + next.height;
        }
        if (y > 0 && y + need > height) {
            page_starts_.push_back(static_cast<uint32_t>(i));
            y = line.height;
        } else {
            y += gap + line.height;
        }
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
    return obj;
}

static void DrawTodoBox(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, bool done) {
    lv_obj_t* box = Rect(parent, x, y, kTodoBox, kTodoBox);
    lv_obj_set_style_bg_opa(box, done ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(box, UiColorForeground(), 0);
    lv_obj_set_style_border_width(box, 2, 0);
    lv_obj_set_style_radius(box, UiSx(4), 0);
    if (!done) {
        return;
    }
    // 实心方框里一个反色的勾（不依赖字体里有没有 ✓）
    static const lv_point_precise_t kCheck[] = {
        {UiSx(5), UiSx(12)}, {UiSx(10), UiSx(17)}, {UiSx(19), UiSx(7)}};
    lv_obj_t* check = lv_line_create(box);
    lv_line_set_points(check, kCheck, 3);
    lv_obj_set_style_line_color(check, UiColorBackground(), 0);
    lv_obj_set_style_line_width(check, UiSx(3), 0);
    lv_obj_set_style_line_rounded(check, true, 0);
    lv_obj_clear_flag(check, LV_OBJ_FLAG_CLICKABLE);
}

void MinutesDoc::Render(lv_obj_t* parent, int page, lv_coord_t x, lv_coord_t y0) const {
    if (page_starts_.empty() || page < 0 || page >= PageCount()) {
        return;
    }
    const uint32_t begin = page_starts_[page];
    const uint32_t end = page + 1 < PageCount() ? page_starts_[page + 1] : static_cast<uint32_t>(lines_.size());
    lv_coord_t y = 0;
    for (uint32_t i = begin; i < end; ++i) {
        const Line& line = lines_[i];
        const MinutesBlock& block = blocks_[line.block];
        if (line.first && y > 0) {
            y += GapOf(block);
        }
        lv_coord_t top = y0 + y;
        if (line.first && block.kind == MinutesBlockKind::Section) {
            Rect(parent, x, top, width_, 1);
            top += UiSy(12);
        }
        const lv_font_t* font = FontOf(block, line.sub);
        const lv_coord_t indent = IndentOf(block);
        if (line.first && block.kind == MinutesBlockKind::Bullet) {
            const lv_coord_t dot = UiSx(7);
            lv_obj_t* mark = Rect(parent, x + UiSx(6), top + (font->line_height - dot) / 2, dot, dot);
            lv_obj_set_style_radius(mark, LV_RADIUS_CIRCLE, 0);
        } else if (line.first && block.kind == MinutesBlockKind::Todo) {
            DrawTodoBox(parent, x + UiSx(2), top + (font->line_height - kTodoBox) / 2, block.done);
        }
        const std::string& text = line.sub ? block.sub : block.text;
        if (line.length > 0) {
            const std::string piece = text.substr(line.start, line.length);
            lv_obj_t* label = TextFlowLabel(parent, piece.c_str(), font, 0);
            if (block.kind == MinutesBlockKind::Notice) {
                lv_obj_set_width(label, width_);
                lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_set_pos(label, x, top);
            } else {
                lv_obj_set_pos(label, x + indent, top);
            }
        }
        y += line.height;
    }
}
