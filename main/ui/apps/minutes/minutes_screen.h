#pragma once

#include <lvgl.h>

class MinutesScreen {
   public:
    /** @brief 创建听记页面：会议列表（进入即刷新）；调试通道请求过打开某条时直接进详情。 */
    static lv_obj_t* Create();

    /** @brief 界面装配时调用一次：登记调试通道「打开某条听记」的钩子。 */
    static void InstallHooks();
};
