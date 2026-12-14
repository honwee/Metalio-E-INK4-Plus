#pragma once

#include <cstdint>

/** @brief 持有界面锁时采样并分发公共按键业务；待机电源键由低功耗任务独占。 */
void UiInputPoll();

/** @brief 当前系统状态是否阻止侧键导航；普通窗口由公共模态策略处理。 */
bool UiInputNavigationBlocked();

/** @brief 仅升级执行阶段禁止下拉菜单，不与普通弹窗及按键策略绑定。 */
bool UiInputQuickPanelBlocked();

/**
 * @brief 触摸原始采样旁路：触摸采样任务每次采样（按住期间约 100 Hz）都会以界面坐标调用钩子，
 *        不经过 LVGL 输入设备的读取周期。只在采样任务里调用，钩子必须短小、不阻塞。
 *        用于需要低延迟的触摸（遥控器触控板）；业务仍须用 LVGL 事件确认触摸确实落在自己的控件上。
 * @param pressed 手指按着为 true；抬起或被取消为 false（此时坐标无意义）
 */
using UiTouchRawHook = void (*)(bool pressed, int x, int y, int64_t time_us);

/** @brief 设置 / 清除（nullptr）原始采样钩子，同时只有一个。 */
void UiInputSetTouchRawHook(UiTouchRawHook hook);

/** @brief 触摸驱动调用：分发一次原始采样。 */
void UiInputDispatchTouchRaw(bool pressed, int x, int y, int64_t time_us);

/** @brief 触摸驱动启动时声明支持原始采样；不支持的后端上业务退回 LVGL 事件。 */
void UiInputMarkTouchRawSupported();
bool UiInputTouchRawSupported();
