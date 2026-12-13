#pragma once
#include <lvgl.h>
#include "business/muse/muse_brief.h"

/**
 * 简报看板：报纸版面风格的三种视图，Muse 页面与待机页共用。须在 UI 任务调用。
 *
 * 版面完全按传入的宽高排：宽度够两栏（横屏）时卡片分两列流动，否则单列。
 * 分页以条目为最小单位：一张卡片放不下时在条目之间断开，下一页（或下一列）接着排并在
 * 标题栏注明「续」，页与页之间没有重复内容。正文分页以行为单位，同样整页不重叠。
 * 所有文字先按禁则断好行（见 text_flow.h），标点不会出现在行首。
 */

enum class MuseBoardMode : uint8_t {
    Overview,  // 概览：每个分栏一张卡片，条目「▪ 标题｜一句话」
    Section,   // 分栏：该栏所有条目，标题 + 一句话 + 说明（detail，没有时取正文）前两行
    Detail,    // 详情：一条的完整正文
};

struct MuseBoardButton {
    const char* text = nullptr;       // 空 = 不显示
    lv_event_cb_t on_click = nullptr;
};

struct MuseBoardRequest {
    const MuseBrief* brief = nullptr;  // 构建期间必须有效；构建后不再引用
    lv_coord_t width = 0;
    lv_coord_t height = 0;
    MuseBoardMode mode = MuseBoardMode::Overview;
    int section = 0;                   // Section / Detail：分栏下标
    int item = 0;                      // Detail：条目下标
    int page = 0;                      // 从 0 起；越界时取最后一页
    const char* left_text = "";        // 刊头左侧（Muse 的名字、连接状态）
    lv_coord_t left_inset = 0;         // 刊头左侧给调用方留的宽度（放返回键）
    const char* footer_text = "";      // 底部状态行里页码之后的文字（到达时间、电量等）
    bool show_page_number = true;      // 底部状态行是否以「第 1/2 页」开头
    // 以下为交互：全部为空即纯展示（待机页），也不画页签
    bool show_tabs = false;
    lv_event_cb_t on_tab = nullptr;    // user_data：0 = 概览，1 起 = 分栏下标 + 1
    lv_event_cb_t on_item = nullptr;   // user_data：分栏下标 << 8 | 条目下标
    MuseBoardButton buttons[2];        // 底部状态行右侧的按钮
};

struct MuseBoardResult {
    lv_obj_t* root = nullptr;        // 整个看板的容器
    lv_obj_t* masthead = nullptr;    // 刊头，调用方可往 left_inset 里放控件
    lv_obj_t* left_label = nullptr;  // 刊头左侧的标签，调用方可随连接状态改文字
    int page = 0;                    // 实际显示的页
    int page_count = 1;
};

/** @brief 在 parent 的 (0,0) 处构建一页看板。可能抛 std::bad_alloc。 */
MuseBoardResult MuseBoardBuild(lv_obj_t* parent, const MuseBoardRequest& request);
