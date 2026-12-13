#pragma once

#include <lvgl.h>

// eSIM 配置页（设置 → 蜂窝网络 → eSIM 配置，首页「eSIM」进入同一页面）。
class EsimScreen {
public:
    /** @brief 创建 eSIM 配置页，打开时自动读取卡片 */
    static lv_obj_t* Create();
};

/**
 * @brief 在蜂窝网络设置页的列表分组里追加「eSIM 配置」入口行
 * @note 外置卡槽未激活时灰显并提示先切外置卡，行删除时自动停止刷新。
 */
lv_obj_t* EsimSettingsAppendEntry(lv_obj_t* list);

/** @brief 应用启动时注册「切换后超时未联网」的全局提示 */
void EsimUiInstallNotifications();
