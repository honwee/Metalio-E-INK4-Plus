#pragma once

#include <lvgl.h>
#include "ui/common/drawing/ui_scale.h"

/**
 * @file ui_c_style.h
 * @brief 设计方向 C（暖白细线）公共样式：圆角细线卡片、列表行、胶囊分段、描边按钮、线性图标。
 *
 * 只用前景/背景两色（深色模式自动反色），不使用灰阶填充，墨水屏局部刷新友好。
 * 线性图标为 main/assets/embedded/ic_app_home_*.png 打包的 A1 蒙版，按前景色着色。
 */

constexpr lv_coord_t kUiCRadius = UiSx(11);      // 卡片圆角（约 16px）
constexpr lv_coord_t kUiCBorder = 2;             // 卡片描边
constexpr lv_coord_t kUiCMargin = UiSx(20);      // 页面左右留白
constexpr lv_coord_t kUiCGap = UiSy(10);         // 卡片之间的间距
constexpr lv_coord_t kUiCRowPadH = UiSx(14);     // 行内左右内边距
constexpr lv_coord_t kUiCIconGap = UiSx(14);     // 图标与文字的间距

/** @brief 把已有控件设为 C 风格卡片：背景色填充、细线描边、圆角，不可滚动。 */
void UiCStyleCard(lv_obj_t* obj, lv_coord_t radius = kUiCRadius, lv_coord_t border = kUiCBorder);

/** @brief 创建 C 风格卡片容器（无布局，尺寸由调用方设置）。 */
lv_obj_t* UiCCreateCard(lv_obj_t* parent, lv_coord_t radius = kUiCRadius);

/**
 * @brief 创建线性图标。
 * @param path 资源名，如 "A:ic_app_home_set_net.spng"
 * @param edge 控件边长；图标原尺寸不大于边长时按原像素居中，否则等比缩小
 */
lv_obj_t* UiCCreateIcon(lv_obj_t* parent, const char* path, lv_coord_t edge);

/** @brief 创建原尺寸点缀插画（网点山丘、地平线、小芽等 A1 资源），按前景色着色，不缩放。 */
lv_obj_t* UiCCreateArt(lv_obj_t* parent, const char* path);

/** @brief 右箭头（Font Awesome 尖括号），按前景色绘制。 */
lv_obj_t* UiCCreateChevron(lv_obj_t* parent);

/**
 * @brief 创建一张独立的导航卡片：左线性图标、名称、可选右侧摘要、右箭头；整卡可点。
 * @param width/height 卡片尺寸；width 可传 lv_pct(100)
 * @return 卡片控件；摘要标签可用 UiCNavCardValue 取回
 */
lv_obj_t* UiCCreateNavCard(lv_obj_t* parent, const char* icon_path, const char* title, const char* value,
                          lv_coord_t width, lv_coord_t height, lv_event_cb_t callback, void* user_data);

/** @brief 取导航卡片右侧摘要标签（创建时 value 为空则返回 nullptr）。 */
lv_obj_t* UiCNavCardValue(lv_obj_t* card);

/** @brief 创建一条 1px 分隔线（绝对定位）。 */
lv_obj_t* UiCCreateDivider(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t width);

/**
 * @brief 创建描边按钮：可选左侧图标 + 文字，圆角细线；尺寸按内容。
 * @param icon_path 为空时只有文字
 */
lv_obj_t* UiCCreateOutlineButton(lv_obj_t* parent, const char* icon_path, const char* text, lv_event_cb_t callback,
                                void* user_data);

/**
 * @brief 创建胶囊式分段控件：各段等宽，选中段为细线胶囊 + 粗体字。
 * @param labels 各段文字（调用期间有效即可）
 * @param callback 点击回调，user_data 为段序号（intptr_t）
 */
lv_obj_t* UiCCreateSegmented(lv_obj_t* parent, const char* const* labels, int count, int active, lv_coord_t width,
                            lv_coord_t height, lv_event_cb_t callback);

/** @brief 切换分段选中项，只改样式不重建。 */
void UiCSegmentedSetActive(lv_obj_t* segmented, int active);

/** @brief 改写某一段的文字（如附未读数）。 */
void UiCSegmentedSetText(lv_obj_t* segmented, int index, const char* text);

/** @brief 创建实心圆形数字角标（前景色底、背景色字），用于未读数。 */
lv_obj_t* UiCCreateBadge(lv_obj_t* parent, unsigned count);
