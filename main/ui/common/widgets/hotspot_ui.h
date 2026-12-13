#pragma once

#include "business/network/hotspot_service.h"

// 个人热点的公共界面小工具（设置页与下拉面板共用）。

/** @brief 开关失败原因的提示文案，Ok 返回空指针。 */
const char* HotspotUiErrorText(HotspotResult result);

/** @brief 切换热点开关并在失败时弹出提示；须在 UI 线程调用。 */
void HotspotUiToggle();
