#pragma once

#include <lvgl.h>

class MuseScreen {
   public:
    /** @brief 创建 Muse 页面，默认显示最新一条推送；未配对时显示配对引导。 */
    static lv_obj_t* Create();

    /** @brief Muse 页是否为当前页面，仅在 UI 线程调用。 */
    static bool IsActive();

    /** @brief 界面装配时调用一次：登记紧急推送在其他页面上的顶部提示。 */
    static void InstallNotifications();
};
