#pragma once

// 开发调试通道：通过 USB Serial/JTAG 上的 "@DEV {json}" 行读回屏幕、注入按键与触摸、操作 Muse。
// 由 Kconfig METALIO_DEV_BRIDGE 控制（仅开发阶段打开，量产固件必须关闭）；关闭时两个入口都是空操作。

/** @brief 注册串口行扩展；重复调用无副作用。 */
void DevBridgeInit();

/**
 * @brief 供触摸读回调查询合成触摸。
 * @return true 表示本次读取由合成触摸接管，x/y 为界面坐标，pressed 为按下状态。
 */
bool DevBridgeTouchOverride(int* x, int* y, bool* pressed);
