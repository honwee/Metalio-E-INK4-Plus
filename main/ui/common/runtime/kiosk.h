#pragma once

#include <cstddef>

// 网关连接层。交互界面（会话、额度等）是设备本地的原生页面，这里只负责两件事：
//   1. 定时向网关取数据（JSON），有变化时交给数据回调；
//   2. 按页面的要求全屏显示网关画好的一屏图（待机海报、终端画面这类「看的」内容）。
// 按键与触摸不再上报给网关：全部交给页面注册的输入钩子在本地处理。

/** @brief 连接网关。poll_url 形如 https://host/device/poll?k=令牌；连接后回调 on_ready（若已注册）。 */
void KioskStart(const char* poll_url);

/** @brief 断开网关并收起图片视图。 */
void KioskStop();

bool KioskActive();     // 已连接网关
int KioskFrames();      // 已显示的图片帧数
int KioskLastStatus();  // 最近一次请求的 HTTP 状态码；负数为本地错误（-3 网络未就绪，-4 连接失败）

/** @brief 开机后调用：SD 卡上存在网关地址文件时自动连接。 */
void KioskAutoStart();

/**
 * @brief 打开或收起全屏图片视图；须在 UI 任务调用。
 * @param query 追加到轮询地址的参数，如 "view=standby"、"view=term&sid=…"；空串或 nullptr 表示收起，回到原生页面。
 */
void KioskShowView(const char* query);

/** @brief 图片视图是否打开（图片可能还在路上）。 */
bool KioskImageShown();

/** @brief 让工作任务立即取一次数据或画面，不等下一个轮询周期。 */
void KioskKick();

/** @brief 注册数据回调：网关数据有变化时在工作任务里调用，json 以 NUL 结尾，回调返回后失效。 */
void KioskSetDataSink(void (*sink)(const char* json, size_t length));

/**
 * @brief 注册输入钩子，均在 UI 任务调用。
 * @param key 按键入口；返回 true 表示已消费，不再走系统默认分发。key/action 为 BindingKey / InputAction 的整数值
 * @param tap 图片视图打开时的屏幕点击（界面坐标）
 */
void KioskSetInputHook(bool (*key)(int key, int action), void (*tap)(int x, int y));

/** @brief 注册「已连接网关」回调（UI 任务里调用），用来进入自研系统的首页。 */
void KioskSetOnReady(void (*on_ready)());

/** @brief 按键分发入口调用；返回 true 表示已被输入钩子消费。 */
bool KioskHandleKey(int key, int action);

/** @brief 触摸读回调调用；返回 true 表示触摸已被图片视图接管（界面坐标）。 */
bool KioskHandleTouch(bool pressed, int x, int y);
