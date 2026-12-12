#pragma once

#include "lvgl.h"

// 「Muse 简报」待机样式：进入待机时画最新一期简报的概览（与 Muse 页面共用看板渲染）。
// 数据取自内存里的最新一期（muse_briefs），不读 SD、不联网。仅由 StandbyScreen 入口调用，全部在 UI 任务。

/**
 * @brief 「待机显示简报」当前是否生效：用户打开了，或用户没设过且没有选待机壁纸。
 *        Muse 设置视图的开关显示的就是这个值。
 */
bool StandbyMuse_Enabled();

/**
 * @brief 本次待机是否该用简报样式：「待机显示简报」已开（或用户没设过且没选待机壁纸），并且内存里有简报。
 *        不满足时沿用原来的待机样式（壁纸或经典页）。
 */
bool StandbyMuse_Available();

/** @brief 待机画面的方向：简报方向设为自动时取最近一次在 Muse 页面确认的方向，否则取设置值。 */
int StandbyMuse_Orient();

/** @brief 在 root（已是全屏尺寸）上构建简报概览；不可点击、没有页签。 */
void StandbyMuse_Build(lv_obj_t* root);

/** @brief 清 UI 指针（Overlay 删除或页卸载后）；可重复调用。 */
void StandbyMuse_Teardown();

/**
 * @brief 待机画面还在时，按内存里最新一期简报重画（数据没变则不动）。
 * @return 重画了返回 true：调用方要等这一帧 flush 完成（StandbyPresentation::IsPaintReady）再让面板上墨。
 * @note 下一阶段「待机期间醒来取新简报」的入口；本身只改控件树，不负责唤醒面板，调用条件见 standby_muse.cc。
 */
bool StandbyMuseBriefRefresh();
