#pragma once

#include <lvgl.h>

class MuseScreen {
   public:
    /** @brief 创建 Muse 页面，默认显示最新一期简报的概览（没有简报则最新一条推送）；未配对时显示配对引导。 */
    static lv_obj_t* Create();

    /** @brief Muse 页是否为当前页面，仅在 UI 线程调用。 */
    static bool IsActive();

    /**
     * @brief 导航切到别的页面之前调用：看板可能把屏幕转成了横屏，这里停掉方向采样并恢复竖屏。
     *        Muse 页不在前台时是空操作。仅在 UI 线程调用。
     */
    static void PrepareLeave();

    /**
     * @brief 「按住说话」键（默认 BOOT 长按绑定）在 Muse 页面前台时的按下/抬起，成对交付，仅在 UI 线程调用。
     *        目前是空实现：留给 Muse 对话（录音 → 16kHz PCM16 WAV 上传）接管。
     */
    static void OnTalkKey(bool pressed);

    /** @brief 界面装配时调用一次：登记紧急推送在其他页面上的顶部提示。 */
    static void InstallNotifications();
};
