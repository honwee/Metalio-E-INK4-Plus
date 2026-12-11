#pragma once

// 开发调试通道：通过 USB Serial/JTAG 上的 "@DEV {json}" 行读回屏幕、注入按键与触摸。
// 仅用于自研固件开发，量产前应移除或加开关。

/** @brief 注册串口行扩展；重复调用无副作用。 */
void DevBridgeInit();

/**
 * @brief 供触摸读回调查询合成触摸。
 * @return true 表示本次读取由合成触摸接管，x/y 为界面坐标，pressed 为按下状态。
 */
bool DevBridgeTouchOverride(int* x, int* y, bool* pressed);
