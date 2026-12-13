#pragma once

#include <lvgl.h>

// 「Mac 遥控器」页面：遥控视图（大按钮翻页、黑屏、开始/退出放映、触控板、按键预设、配对）与
// 演讲者副屏视图（缩略图 / 口播稿，需 Mac 伴侣程序 Metalio Presenter）。
class RemoteScreen {
   public:
    /** @brief 创建遥控器页面；进入即打开蓝牙（离开 / 待机时释放）。 */
    static lv_obj_t* Create();
};
