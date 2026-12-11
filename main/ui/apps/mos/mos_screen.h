#pragma once

#include <lvgl.h>

// Metalio OS 首页：会话列表与额度两个原生页面，按键、选中、翻页都在设备本地完成，
// 数据由网关以 JSON 提供；待机海报与终端画面是网关画好的整屏图，由本页决定何时显示。
namespace MosScreen {

/** @brief 页面工厂。 */
lv_obj_t* Create();

/** @brief 开机初始化时调用一次：向网关连接层注册数据回调、输入钩子与入口。 */
void Init();

}  // namespace MosScreen
