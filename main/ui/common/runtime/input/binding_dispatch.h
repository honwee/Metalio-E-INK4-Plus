#pragma once
#include "boards/common/input/input.h"
#include "infra/storage/key_bindings.h"

struct BindingAiHooks {
    bool (*is_active)() = nullptr;            // AI 页面（Muse）是否在前台
    void (*open)() = nullptr;                 // 打开 AI 页面（Muse）
    void (*talk_key)(bool pressed) = nullptr; // AI 页面在前台时，「按住说话」键的按下(true)/抬起(false)，成对交付
};

/** @brief 界面装配时登记 AI 键的去向；回调都在界面线程调用。 */
void BindingDispatchConfigureAi(const BindingAiHooks& hooks);

/** @brief 在界面线程执行自定义按键事件；按下、松开及取消须成对交付。 */
void BindingDispatch(BindingKey key, InputAction action);

/** @brief 在界面线程继续执行等待来电清理的功能，每轮输入处理前调用。 */
void BindingDispatchPoll();

/** @brief 取消所有在途按住操作，队列溢出或切换设置时调用。 */
void BindingDispatchCancelAll();
