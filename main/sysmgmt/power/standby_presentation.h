#pragma once

#include <cstdint>

// 待机 Overlay：叠加在当前页面之上，不销毁底层页面。
class StandbyPresentation {
public:
    /** @brief 在当前 active screen 上叠加全屏待机页；须在 LVGL 线程调用 */
    static void Show();

    /** @brief 关闭待机 Overlay，并恢复进入前页面 */
    static void Dismiss();

    /** @brief Overlay 是否处于显示状态 */
    static bool IsActive();

    /** @brief 已退出待机但唤醒画面尚未物理完成；期间前台业务保持暂停 */
    static bool IsResuming();

    /** @brief 获取累计待机毫秒数，包含当前尚未结束的待机区间；须在界面上下文调用 */
    static uint64_t TotalDurationMs();

    /** @brief 保存唤醒请求；请求保留至硬件恢复完成。 */
    static void RequestWake();

    /** @brief 查询是否存在尚未消费的唤醒请求。 */
    static bool HasWakeRequest();

    /** @brief 硬件及 SD 恢复后，在 LVGL 上下文消费唤醒请求并关闭待机页面。 */
    static void FinishWake();

    /** @brief 待机内容是否已就绪（经典页：至少完成一帧 flush；壁纸：解码就绪） */
    static bool IsPaintReady();

    /**
     * @brief 本次待机画面是否由待机壁纸提供（已选壁纸，且没有被「Muse 简报」样式取代）。
     *        显示适配层据此决定进待机时冻结 flush 还是让 LVGL 把待机页画进帧缓冲。
     */
    static bool UsesWallpaper();

    /**
     * @brief 「Muse 简报」待机轮播下次换页的时刻（esp_timer 微秒）；0 = 不轮播（关闭、只有一页、
     *        没进简报待机或预渲染失败）。任意任务可调。
     */
    static int64_t MuseCarouselDueUs();

    /**
     * @brief 待机期间换到下一页：在 LVGL 线程把预渲染好的下一页位图写进帧缓冲并上墨，等物理刷新完成。
     *        不重排版、不读 SD、不联网；调用方须已恢复面板电源轨（power_hw_standby_rails_restore）。
     *        无论成败都把下次换页顺延一个间隔。不能在 LVGL 线程调用（会排队并等待它）。
     * @return 换页并刷新成功返回 true
     */
    static bool MuseCarouselStep();

    /** @brief 这次不换页，把下次换页顺延一个间隔（面板电源轨没恢复时用）。任意任务可调。 */
    static void MuseCarouselPostpone();

    /** @brief 简报待机已存好的页数（当前方向族）；0 = 不能翻页。任意任务可调。 */
    static int MuseReadyPages();

    /** @brief 简报待机可按重力转向（方向设为自动且两个方向族都预渲染成功）。任意任务可调。 */
    static bool MuseAutoOrient();

    /** @brief 简报待机屏上画面的方向（display_orient.h 取值）。任意任务可调。 */
    static int MuseShownOrient();

    /**
     * @brief 待机期间翻页（delta，可为负）和/或换方向（orient，<0 = 不变）：与 MuseCarouselStep 一样在 LVGL 线程
     *        解压位图上墨并等物理刷新；调用方须已恢复面板电源轨。不能在 LVGL 线程调用。
     *        restart_carousel：成功后从现在起重新计轮播间隔（手动翻页用）。
     * @return 刷新成功返回 true；失败时屏上维持原画面
     */
    static bool MusePresent(int delta, int orient, bool restart_carousel);

    struct MusePreviewInfo {
        bool ok = false;
        int page = 0;
        int pages = 0;
        int orient = 0;
        bool ttf = false;          // 用上了 SD 大字体
        unsigned frame_bytes = 0;  // 预渲染位图压缩后的字节数
        bool roundtrip = false;    // 压缩再解压与帧缓冲逐字节一致
        unsigned render_ms = 0;
    };

    /**
     * @brief 调试：不进待机，把待机简报的某一页按指定方向画到屏上（与待机同一套版式与预渲染压缩），
     *        点屏幕或调用 MusePreviewClose() 关闭。须在 LVGL 线程调用。
     * @param orient -1 = 按「简报方向」设置；0 竖屏；1 横屏；2 横屏反向
     */
    static MusePreviewInfo MusePreview(int page, int orient);

    struct MuseOrientSimInfo {
        bool ok = false;
        const char* path = "";  // same / bitmap / bitmap_rotated / render / no_preview
        int from = 0;           // 模拟前屏上的方向
        int orient = 0;         // 请求的方向
        int shown = 0;          // 模拟后屏上的方向
        int page = 0;
        unsigned ms = 0;
        unsigned bytes = 0;     // 目前存着的全部位图字节数
    };

    /**
     * @brief 调试：在 MusePreview 打开的预览里模拟重力方向变成 orient（0 竖 / 1 横 / 2 横反 / 3 倒置竖），
     *        验证待机转向的重绘路径。须在 LVGL 线程调用。
     */
    static MuseOrientSimInfo MuseOrientSim(int orient);

    /**
     * @brief 简报待机的刊头（日期、天气）是否该更新：屏上画的日期或天气（温度、现象）与当前不同，且距上次画刊头
     *        （进待机预渲染或上次更新）已满 30 分钟。不在简报待机（没有位图）时为 false。任意任务可调。
     */
    static bool MuseHeaderStale();

    /**
     * @brief 待机期间更新刊头：在 LVGL 线程用当前日期与天气重画刊头动态部分，改写全部预渲染位图（两个方向族、
     *        每一页），屏上这一页做一次局部差分刷新并等物理完成。调用方须已恢复面板电源轨。不能在 LVGL 线程调用。
     *        无论成败都从现在起重新计 30 分钟。
     * @return 刷新成功（或内容其实没变）返回 true
     */
    static bool MuseHeaderUpdate();

    struct MuseHeaderInfo {
        bool ok = false;
        const char* path = "";   // updated / same / no_brief / no_frames / no_preview / failed
        int frames = 0;          // 改写的位图页数（各方向族合计）
        bool painted = false;    // 屏上这一页局部刷新成功
        unsigned ms = 0;
        bool builtin = false;    // 刊头用的是内置字体
        uint32_t updates = 0;    // 本次开机刊头更新次数（含调试）
        int since_s = -1;        // 距上次画刊头的秒数；-1 = 没画过
        char weather[48] = {};   // 更新后刊头上的天气文字
        char date[48] = {};      // 更新后刊头上的日期
    };

    /**
     * @brief 调试：在 MusePreview 打开的预览里走一遍待机刊头更新的同一条路径（离屏重画动态部分、改写位图、局部刷新），
     *        不受 30 分钟限制。force_builtin：刊头强制用内置字体（模拟待机里 SD 字体不可用）。须在 LVGL 线程调用。
     */
    static MuseHeaderInfo MuseHeaderTest(bool force_builtin);

    /** @brief 让下一次 MuseHeaderStale 忽略 30 分钟间隔（只生效一次；调试用）。任意任务可调。 */
    static void MuseHeaderForceNext();

    /** @brief 关闭调试预览并恢复原页面与方向；没有预览时为空操作。须在 LVGL 线程调用。 */
    static void MusePreviewClose();

    /** @brief LVGL flush 末包完成时调用（供 epdiy flush_cb） */
    static void NotifyFlushCompleted();

    /** @brief 待机 UI 就绪后推白定格画面，成功返回 true */
    static bool EnterEpdSleep();

    /** @brief 退出待机前恢复 EPD flush；未冻结则为空操作 */
    static void ExitEpdSleep();
};

/** @brief 关机失败后恢复输入及首页，界面任务调用。 */
void UiRollbackPowerOff();

/** @brief 准备待机底图并暂停校准，界面任务调用。 */
void UiPrepareStandbyOverlay();

/** @brief 在关闭存储准入前暂停应用活动，界面任务调用。 */
void UiPauseStandbyApplications();

/** @brief 存储准入关闭后暂停界面后台任务，界面任务调用。 */
void UiPauseStandbyViews();

/** @brief 恢复待机前的校准状态，界面任务调用。 */
void UiResumeStandbyCalibration();

/** @brief 恢复应用活动，界面任务调用。 */
void UiResumeStandbyApplications();

/** @brief 存储恢复后更新页面并恢复界面后台任务。 */
void UiResumeStandbyViews();

/** @brief 设置壁纸解码暂停状态，界面任务调用。 */
void UiPauseWallpaperDecode(bool paused);

/** @brief 完成唤醒后恢复壁纸及传输视图。 */
void UiFinishStandbyResume();

/** @brief 进入待机前停止传输视图。 */
void UiStopTransferForStandby();
