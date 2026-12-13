#include "ui/common/widgets/ui_c_style.h"

#include <cstdio>
#include <cstring>
#include "ui/common/drawing/font/font_awesome.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/rendering/home_icon_source.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"

LV_FONT_DECLARE(font_awesome_30_1);

namespace {

constexpr lv_coord_t kChevronW = UiSx(18);  // 右箭头占宽

// 分段控件：容器的子控件依次为各段胶囊，胶囊的第一个子控件为文字
void ApplySegmentLook(lv_obj_t* cell, bool active) {
    lv_obj_set_style_border_width(cell, active ? kUiCBorder : 0, 0);
    lv_obj_t* label = lv_obj_get_child(cell, 0);
    if (label != nullptr) {
        lv_obj_set_style_text_font(label, UiFont(active ? UiFontRole::TitleEmphasis : UiFontRole::Title), 0);
    }
}

}  // namespace

void UiCStyleCard(lv_obj_t* obj, lv_coord_t radius, lv_coord_t border) {
    lv_obj_set_style_bg_color(obj, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(obj, UiColorForeground(), 0);
    lv_obj_set_style_border_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, border, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t* UiCCreateCard(lv_obj_t* parent, lv_coord_t radius) {
    lv_obj_t* card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    UiCStyleCard(card, radius);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_CLICKABLE);
    return card;
}

lv_obj_t* UiCCreateIcon(lv_obj_t* parent, const char* path, lv_coord_t edge) {
    lv_obj_t* icon = lv_image_create(parent);
    lv_image_set_src(icon, HomeIconSource(path));
    lv_obj_set_size(icon, edge, edge);
    lv_image_header_t header{};
    const void* source = lv_image_get_src(icon);
    const bool native = source != nullptr && lv_image_decoder_get_info(source, &header) == LV_RESULT_OK &&
                        header.w > 0 && header.w <= edge && header.h <= edge;
    // 原尺寸放得下就保留原像素，避免缩放后二值化出现断线
    lv_image_set_inner_align(icon, native ? LV_IMAGE_ALIGN_CENTER : LV_IMAGE_ALIGN_CONTAIN);
    lv_image_set_antialias(icon, !native);
    lv_obj_set_style_image_recolor(icon, UiColorForeground(), 0);
    lv_obj_set_style_image_recolor_opa(icon, LV_OPA_COVER, 0);
    lv_obj_clear_flag(icon, LV_OBJ_FLAG_CLICKABLE);
    return icon;
}

lv_obj_t* UiCCreateArt(lv_obj_t* parent, const char* path) {
    lv_obj_t* art = lv_image_create(parent);
    lv_image_set_src(art, HomeIconSource(path));
    lv_obj_set_size(art, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_image_set_antialias(art, false);
    lv_obj_set_style_image_recolor(art, UiColorForeground(), 0);
    lv_obj_set_style_image_recolor_opa(art, LV_OPA_COVER, 0);
    lv_obj_clear_flag(art, LV_OBJ_FLAG_CLICKABLE);
    return art;
}

lv_obj_t* UiCCreateChevron(lv_obj_t* parent) {
    lv_obj_t* arrow = lv_label_create(parent);
    lv_label_set_text(arrow, FONT_AWESOME_ANGLE_RIGHT);
    lv_obj_set_style_text_font(arrow, &font_awesome_30_1, 0);
    lv_obj_set_style_text_color(arrow, UiColorForeground(), 0);
    lv_obj_set_style_text_align(arrow, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_width(arrow, kChevronW);
    lv_obj_clear_flag(arrow, LV_OBJ_FLAG_CLICKABLE);
    return arrow;
}

lv_obj_t* UiCCreateNavCard(lv_obj_t* parent, const char* icon_path, const char* title, const char* value,
                          lv_coord_t width, lv_coord_t height, lv_event_cb_t callback, void* user_data) {
    lv_obj_t* card = UiCCreateCard(parent);
    lv_obj_set_size(card, width, height);
    lv_obj_set_style_pad_hor(card, kUiCRowPadH + UiSx(4), 0);
    lv_obj_set_style_pad_column(card, kUiCIconGap, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    if (callback != nullptr) {
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        HapticAttachClick(card);
        lv_obj_add_event_cb(card, callback, LV_EVENT_CLICKED, user_data);
    }
    if (icon_path != nullptr) {
        UiCCreateIcon(card, icon_path, UiSx(36));
    }
    lv_obj_t* label = lv_label_create(card);
    lv_label_set_text(label, title != nullptr ? title : "");
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(label, 0);
    lv_obj_set_flex_grow(label, 1);
    lv_obj_set_style_text_font(label, UiFont(UiFontRole::TitleEmphasis), 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    if (value != nullptr && value[0] != '\0') {
        lv_obj_t* detail = lv_label_create(card);
        lv_label_set_text(detail, value);
        lv_label_set_long_mode(detail, LV_LABEL_LONG_DOT);
        lv_obj_set_style_max_width(detail, UiSx(150), 0);
        lv_obj_set_style_text_font(detail, UiFont(UiFontRole::Caption), 0);
        lv_obj_set_style_text_color(detail, UiColorForeground(), 0);
        lv_obj_clear_flag(detail, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(card, detail);
    }
    if (callback != nullptr) {
        UiCCreateChevron(card);
    }
    return card;
}

lv_obj_t* UiCNavCardValue(lv_obj_t* card) {
    return card != nullptr ? static_cast<lv_obj_t*>(lv_obj_get_user_data(card)) : nullptr;
}

lv_obj_t* UiCCreateDivider(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t width) {
    lv_obj_t* line = lv_obj_create(parent);
    lv_obj_remove_style_all(line);
    lv_obj_set_size(line, width, 1);
    lv_obj_set_pos(line, x, y);
    lv_obj_set_style_bg_color(line, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    lv_obj_clear_flag(line, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    return line;
}

lv_obj_t* UiCCreateOutlineButton(lv_obj_t* parent, const char* icon_path, const char* text, lv_event_cb_t callback,
                                void* user_data) {
    lv_obj_t* button = UiCCreateCard(parent);
    lv_obj_set_size(button, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(button, UiSx(16), 0);
    lv_obj_set_style_pad_ver(button, UiSy(9), 0);
    lv_obj_set_style_pad_column(button, UiSx(10), 0);
    lv_obj_set_flex_flow(button, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(button, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(button);
    if (callback != nullptr) {
        lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, user_data);
    }
    if (icon_path != nullptr) {
        UiCCreateIcon(button, icon_path, UiSx(26));
    }
    lv_obj_t* label = lv_label_create(button);
    lv_label_set_text(label, text != nullptr ? text : "");
    lv_obj_set_style_text_font(label, UiFont(UiFontRole::Emphasis), 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return button;
}

lv_obj_t* UiCCreateSegmented(lv_obj_t* parent, const char* const* labels, int count, int active, lv_coord_t width,
                            lv_coord_t height, lv_event_cb_t callback) {
    lv_obj_t* bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, width, height);
    lv_obj_clear_flag(bar, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    if (count <= 0) {
        return bar;
    }
    const lv_coord_t cell_w = width / count;
    const lv_coord_t pill_w = cell_w - UiSx(16);
    for (int i = 0; i < count; ++i) {
        lv_obj_t* cell = lv_obj_create(bar);
        lv_obj_remove_style_all(cell);
        lv_obj_set_size(cell, pill_w, height);
        lv_obj_set_pos(cell, i * cell_w + (cell_w - pill_w) / 2, 0);
        lv_obj_set_style_radius(cell, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_color(cell, UiColorForeground(), 0);
        lv_obj_set_style_bg_color(cell, UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
        lv_obj_clear_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
        HapticAttachClick(cell);
        if (callback != nullptr) {
            lv_obj_add_event_cb(cell, callback, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        }
        lv_obj_t* label = lv_label_create(cell);
        lv_label_set_text(label, labels[i] != nullptr ? labels[i] : "");
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        lv_obj_set_style_max_width(label, pill_w - UiSx(8), 0);
        lv_obj_set_style_text_color(label, UiColorForeground(), 0);
        lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_center(label);
        ApplySegmentLook(cell, i == active);
    }
    return bar;
}

void UiCSegmentedSetActive(lv_obj_t* segmented, int active) {
    if (segmented == nullptr) {
        return;
    }
    const uint32_t count = lv_obj_get_child_count(segmented);
    for (uint32_t i = 0; i < count; ++i) {
        ApplySegmentLook(lv_obj_get_child(segmented, i), static_cast<int>(i) == active);
    }
}

void UiCSegmentedSetText(lv_obj_t* segmented, int index, const char* text) {
    if (segmented == nullptr || index < 0 || static_cast<uint32_t>(index) >= lv_obj_get_child_count(segmented)) {
        return;
    }
    lv_obj_t* label = lv_obj_get_child(lv_obj_get_child(segmented, index), 0);
    if (label != nullptr && text != nullptr && std::strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

lv_obj_t* UiCCreateBadge(lv_obj_t* parent, unsigned count) {
    const lv_font_t* font = UiFont(UiFontRole::CaptionEmphasis);
    const lv_coord_t edge = font->line_height + UiSy(2);
    lv_obj_t* badge = lv_obj_create(parent);
    lv_obj_remove_style_all(badge);
    lv_obj_set_size(badge, LV_SIZE_CONTENT, edge);
    lv_obj_set_style_min_width(badge, edge, 0);
    lv_obj_set_style_pad_hor(badge, UiSx(6), 0);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_clear_flag(badge, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_t* label = lv_label_create(badge);
    char text[8];
    if (count > 99) {
        std::snprintf(text, sizeof(text), "99+");
    } else {
        std::snprintf(text, sizeof(text), "%u", count);
    }
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, UiColorBackground(), 0);
    lv_obj_center(label);
    return badge;
}
