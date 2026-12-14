#pragma once

#include <cstdint>
#include "lvgl.h"
#include "sysmgmt/power/standby_presentation.h"

// 「Muse 简报」待机样式（桌搭简报）：进入待机时按最新一期排出全部页面，趁 SD 还在把每一页离屏渲染成位图
// （面板原生 4bpp，行程压缩后放 PSRAM），之后待机期间轮播、按键翻页、按重力转向都只把位图写回帧缓冲上墨，
// 不排版、不读卡、不联网。方向设为自动时竖屏族与横屏族各画一份；同族的反向（横反 / 倒置竖）在上墨前把
// 帧缓冲整体旋转 180° 得到。数据取自内存里的最新一期（muse_briefs）。除特别注明外都只在 UI 任务调用。
// 刊头的日期与天气会过时（跨午夜、保持信号时待机里按小时取到新天气）：待机循环发现变了且距上次画刊头满 30 分钟时，
// 只离屏重画刊头动态部分（内置位图字体）、改写各页位图并局部刷新，见 StandbyMuse_UpdateHeader。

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

/** @brief 在 root（已是全屏尺寸）上构建第一页；不可点击。 */
void StandbyMuse_Build(lv_obj_t* root);

/**
 * @brief 进待机攒帧期间（BeginStandbyEnterPaint 之后、SD 停放之前）把所有页依次画进帧缓冲并压缩保存，
 *        最后帧缓冲里是第一页、控件树也是第一页，并冻结 LVGL 绘制（之后 SD 停放、字体切回内置都不会
 *        再改动这一帧）。成功时按设置开始计轮播。
 * @return 全部页面都存好返回 true；失败时已释放位图、没有冻结，待机照常由 LVGL 画第一页（不轮播）
 */
bool StandbyMuse_Prerender();

/** @brief 清 UI 指针、释放位图、停止轮播（Overlay 删除或页卸载后）；可重复调用。 */
void StandbyMuse_Teardown();

/** @brief 下次换页时刻（esp_timer 微秒），0 = 不轮播。任意任务可调。 */
int64_t StandbyMuse_CarouselDueUs();

/** @brief 把下次换页顺延一个间隔（不轮播时为空操作）。任意任务可调。 */
void StandbyMuse_CarouselPostpone();

/** @brief 换到下一页并上墨（同步等物理刷新）。须在 LVGL 线程、待机冻结状态下调用。 */
bool StandbyMuse_CarouselStep();

/** @brief 两个方向族都存好了位图，待机期间可以按重力转向。任意任务可调。 */
bool StandbyMuse_AutoOrient();

/** @brief 屏上画面的方向（display_orient.h 的取值）。任意任务可调。 */
int StandbyMuse_ShownOrient();

/** @brief 当前方向族存好的页数；0 = 没有位图（预渲染失败或不在简报待机），不能翻页。任意任务可调。 */
int StandbyMuse_ReadyPages();

/**
 * @brief 相对当前页翻 delta 页（可为 0、可为负，循环），并换到 orient 方向（<0 = 不变），解压位图上墨并同步等
 *        物理刷新。缺位图或刷新失败时帧缓冲写回当前页、返回 false（屏上维持原画面）。
 *        须在 LVGL 线程、待机冻结状态下调用；不动轮播计时（需要时调用方另行 StandbyMuse_CarouselRestart）。
 */
bool StandbyMuse_Present(int delta, int orient);

/** @brief 手动翻页后从现在起重新计一个轮播间隔（不轮播时为空操作）。任意任务可调。 */
void StandbyMuse_CarouselRestart();

/** @brief 刊头（日期、天气）该更新了：内容与位图里的不同，且距上次画刊头满 30 分钟。任意任务可调。 */
bool StandbyMuse_HeaderStale();

/** @brief 下一次 StandbyMuse_HeaderStale 忽略 30 分钟间隔（调试）。任意任务可调。 */
void StandbyMuse_HeaderForceNext();

/**
 * @brief 用当前日期与天气重画刊头动态部分，改写全部预渲染位图，帧缓冲写回屏上这一页；paint 时再做一次差分局部
 *        刷新并等物理完成。不排版正文、不读卡。force_builtin：刊头强制内置字体（调试模拟待机）。
 *        须在 LVGL 线程、待机冻结（或预览）状态下调用；之后进待机不再沿用这套缓存。
 */
StandbyPresentation::MuseHeaderInfo StandbyMuse_UpdateHeader(bool paint, bool force_builtin);

/**
 * @brief 调试预览：在 root（全屏尺寸，已按方向切好）上构建指定页并立即上屏，再自检位图压缩往返。
 *        root 为空时只返回页数。
 */
StandbyPresentation::MusePreviewInfo StandbyMuse_BuildPreview(lv_obj_t* root, int page);

/**
 * @brief 调试：在预览里模拟重力方向变成 orient。目标方向族已有这一页的位图时走待机转向的同一条路径
 *        （解压、需要时旋转 180°、上墨，帧缓冲冻结）；没有时按目标方向重新排版画一次并存下。
 */
StandbyPresentation::MuseOrientSimInfo StandbyMuse_PreviewOrient(int orient);
