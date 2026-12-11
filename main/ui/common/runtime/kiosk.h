#pragma once

// 看板模式：设备全屏显示网关渲染的画面，按键与触摸上报给网关，由网关决定下一屏。
// 这是自研系统的第一版运行方式；官方界面仍在底下，关闭看板模式即恢复。

/** @brief 以给定的网关轮询地址启动看板模式（形如 http://host:8765/device/poll?k=令牌）。 */
void KioskStart(const char* poll_url);

/** @brief 退出看板模式，恢复官方界面。 */
void KioskStop();

bool KioskActive();
int KioskFrames();      // 已显示的帧数
int KioskLastStatus();  // 最近一次轮询的 HTTP 状态码；负数为本地错误（-3 网络未就绪，-4 连接失败）

/** @brief 开机后调用：SD 卡上存在网关地址文件时自动进入看板模式。 */
void KioskAutoStart();

/** @brief 按键分发入口调用；返回 true 表示已被看板模式接管。key/action 为 BindingKey / InputAction 的整数值。 */
bool KioskHandleKey(int key, int action);

/** @brief 触摸读回调调用；返回 true 表示触摸已被看板模式接管（界面坐标）。 */
bool KioskHandleTouch(bool pressed, int x, int y);
