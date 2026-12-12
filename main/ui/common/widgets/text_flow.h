#pragma once
#include <string>
#include <vector>
#include <lvgl.h>
#include "ui/common/widgets/text_flow_core.h"

// 按字体实际宽度做禁则断行（规则见 text_flow_core.h）。须在 UI 任务调用。

/** @brief 把文本切成不超过 max_w 的行。 */
std::vector<TextFlowLine> TextFlowBreak(const char* text, const lv_font_t* font, lv_coord_t max_w);

/** @brief 把第 first 行起的 count 行用 '\n' 拼起来。 */
std::string TextFlowJoin(const char* text, const std::vector<TextFlowLine>& lines, size_t first, size_t count);

/**
 * @brief 断行并拼成带 '\n' 的文本；max_lines > 0 时最多保留这么多行，被截断时末行以省略号结尾。
 * @param lines_out 非空时写入实际行数
 */
std::string TextFlowWrap(const char* text, const lv_font_t* font, lv_coord_t max_w, int max_lines = 0,
                         int* lines_out = nullptr);

/** @brief 创建显示已断行文本的标签：宽度取内容宽度，LVGL 不再二次换行。 */
lv_obj_t* TextFlowLabel(lv_obj_t* parent, const char* wrapped, const lv_font_t* font, lv_coord_t line_space = 0);
