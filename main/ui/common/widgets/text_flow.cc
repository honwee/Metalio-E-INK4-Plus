#include "ui/common/widgets/text_flow.h"

#include <cstring>
#include "ui/common/widgets/screen_text.h"

std::vector<TextFlowLine> TextFlowBreak(const char* text, const lv_font_t* font, lv_coord_t max_w) {
    if (text == nullptr || font == nullptr) {
        return {};
    }
    return TextFlowBreakLines(text, std::strlen(text), max_w, [font](uint32_t cp) {
        const int width = lv_font_get_glyph_width(font, cp, 0);
        return width > 0 ? width : 1;
    });
}

std::string TextFlowJoin(const char* text, const std::vector<TextFlowLine>& lines, size_t first, size_t count) {
    std::string out;
    for (size_t i = first; i < lines.size() && i < first + count; ++i) {
        if (i != first) {
            out.push_back('\n');
        }
        out.append(text + lines[i].start, lines[i].length);
    }
    return out;
}

std::string TextFlowWrap(const char* text, const lv_font_t* font, lv_coord_t max_w, int max_lines, int* lines_out) {
    const std::vector<TextFlowLine> lines = TextFlowBreak(text, font, max_w);
    const size_t keep = max_lines > 0 && lines.size() > static_cast<size_t>(max_lines) ? static_cast<size_t>(max_lines)
                                                                                       : lines.size();
    if (lines_out) {
        *lines_out = static_cast<int>(keep);
    }
    if (keep == lines.size()) {
        return TextFlowJoin(text, lines, 0, keep);
    }
    // 截断：末行连同省略号不超过行宽
    std::string out = TextFlowJoin(text, lines, 0, keep - 1);
    if (keep > 1) {
        out.push_back('\n');
    }
    std::string last(text + lines[keep - 1].start, lines[keep - 1].length);
    last.append("…");
    if (ScreenMeasureTextWidth(font, last.c_str()) > max_w) {
        last.resize(last.size() - std::strlen("…"));
        // 加一个字再交给省略函数，保证它一定截断并补省略号
        last = ScreenEllipsizeText(last + "…", font, max_w);
    }
    out.append(last);
    return out;
}

lv_obj_t* TextFlowLabel(lv_obj_t* parent, const char* wrapped, const lv_font_t* font, lv_coord_t line_space) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_line_space(label, line_space, 0);
    lv_obj_set_size(label, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_label_set_text(label, wrapped);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}
