#include <algorithm>
#include <cstring>
#include <string>
#include <esp_log.h>
#include "assets/lang_config.h"
#include "boards/common/audio/audio_codec.h"
#include "boards/common/board/board.h"
#include "boards/common/display/frontlight.h"
#include "business/telephony/phone_call.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/common/drawing/adapter/lv_adapter_display.h"
#include "ui/common/runtime/input/binding_dispatch.h"
#include "ui/common/runtime/input/boot_key_handler.h"
#include "ui/common/runtime/input/input_dispatch.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/input/vk_page_repeat.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/modal.h"
#include "ui/common/runtime/screen_common_nav.h"

struct BindingPendingCallAction {
    BindingMask mask = 0; // 仅保留最新一次功能意图，不重放按下和松开事件
    BindingKey key = BindingKey::Count; // 原始绑定来源
    bool long_press = false; // 原始功能触发方式
    uint32_t call_id = 0; // 防止上次来电的意图作用于下一次来电
    lv_obj_t* origin = nullptr; // 仅比较页面身份，不解引用
};

static BindingPendingCallAction s_pending_call;
static uint32_t s_held = 0;
static uint32_t s_ptt = 0; // 已向 AI 页面交付「按下」、还欠一次「抬起」的按键
static BindingAiHooks s_ai;
static uint32_t s_long = 0;
static uint32_t s_cancelled = 0;
static int s_unmuted_volume = 50;
static BindingKey s_repeat_key = BindingKey::Count;

static bool Has(BindingMask mask, BindingAction action) {
    return (mask & BindingBit(action)) != 0;
}

static bool IsAiPage() {
    return s_ai.is_active != nullptr && s_ai.is_active();
}

void BindingDispatchConfigureAi(const BindingAiHooks& hooks) {
    s_ai = hooks;
}

static void EndTalk(uint32_t bit) {
    if ((s_ptt & bit) == 0) {
        return;
    }
    s_ptt &= ~bit;
    if (s_ptt == 0 && s_ai.talk_key != nullptr) {
        s_ai.talk_key(false);
    }
}

// 长按绑定了「按住说话」的键在 AI 页面按下：立即把按下交给页面，抬起/取消时配对交付。
static void BeginTalk(BindingKey key) {
    const uint32_t bit = uint32_t{1} << static_cast<unsigned>(key);
    if ((s_ptt & bit) != 0 || !Has(KeyBindingsGet(key, true), BindingAction::Record) || !IsAiPage()) {
        return;
    }
    if (s_ptt == 0 && s_ai.talk_key != nullptr) {
        s_ai.talk_key(true);
    }
    s_ptt |= bit;
}

static void Release(BindingKey key) {
    const uint32_t bit = uint32_t{1} << static_cast<unsigned>(key);
    s_held &= ~bit;
    EndTalk(bit);
    if (s_repeat_key == key) {
        VkPageRepeatStop();
        s_repeat_key = BindingKey::Count;
    }
}

static void Execute(BindingKey key, BindingMask mask, bool long_press) {
    for (unsigned action = 1; action < static_cast<unsigned>(BindingAction::Count); ++action) {
        if ((mask & (BindingMask{1} << action)) && !KeyBindingsActionSupported(static_cast<BindingAction>(action))) {
            return;
        }
    }
    const BindingMask ai_actions = BindingBit(BindingAction::OpenAi) | BindingBit(BindingAction::Record) |
                                   BindingBit(BindingAction::Interrupt);
    if ((mask & ai_actions) && IsAiPage()) {
        // 已在 Muse 页面：不重复打开；按住说话的按下/抬起已由 BeginTalk/EndTalk 交给页面。
        // 同一按键若还组合了全局功能（如返回），继续执行那部分。
        mask &= ~ai_actions;
        if (mask == 0) {
            return;
        }
    }
    if (Has(mask, BindingAction::OpenAi)) {
        // 任何页面打开 Muse。页面登记了 BOOT 长按回调的（阅读器要先收尾）走页面自己的入口。
        if (auto open = VkKey_GetBootLongPress(VkKey_ActiveScreen())) {
            open();
        } else if (s_ai.open != nullptr) {
            s_ai.open();
        }
        return;
    }
    if (Has(mask, BindingAction::ReaderSettings) && (std::strcmp(VkKey_ActiveScreen(), "book_read") == 0)) {
        if (auto click = VkKey_GetBootClick(VkKey_ActiveScreen())) {
            click();
        }
        return;
    }
    if (Has(mask, BindingAction::Back) && Has(mask, BindingAction::Previous)) {
        if (long_press && VkKey_OnLongPress("vk_prev")) {
            s_repeat_key = key;
            return;
        }
        VkKey_Dispatch("vk_prev");
        return;
    }
    if (Has(mask, BindingAction::Previous) || Has(mask, BindingAction::Next)) {
        if (VkKey_DispatchPage(Has(mask, BindingAction::Previous) ? "vk_prev" : "vk_next", long_press)) {
            if (long_press && VkPageRepeatIsActive()) {
                s_repeat_key = key;
            }
            return;
        }
    }
    if (Has(mask, BindingAction::Back)) {
        VkKey_Dispatch("vk_home");
        return;
    }
    if (Has(mask, BindingAction::Home)) {
        ScreenRequestHome();
        return;
    }
    if (Has(mask, BindingAction::Shutdown)) {
        PowerPolicy::GetInstance().RequestPowerOff();
        return;
    }
    if (Has(mask, BindingAction::Standby)) {
        PowerKey_OnClick();
        return;
    }
    if (Has(mask, BindingAction::FullRefresh)) {
        if (auto *display = LVAdapterDisplay::Instance()) {
            display->RequestFullOnNextCommit();
            lv_obj_invalidate(lv_screen_active());
        }
        return;
    }
    auto &light = Frontlight::GetInstance();
    if (Has(mask, BindingAction::Light)) {
        light.SetEnabled(light.cct() == FrontlightCct::kOff);
        light.SavePreferences();
        return;
    }
    if (Has(mask, BindingAction::LightUp) || Has(mask, BindingAction::LightDown)) {
        light.SetBrightness(
            std::clamp<int>(light.target_brightness() + (Has(mask, BindingAction::LightUp) ? 10 : -10), 0, 100));
        light.SavePreferences();
        return;
    }
    auto *codec = Board::GetInstance().GetAudioCodec();
    const BindingMask volume_actions = BindingBit(BindingAction::VolumeUp) | BindingBit(BindingAction::VolumeDown) |
                                       BindingBit(BindingAction::VolumeMax) | BindingBit(BindingAction::VolumeMin) |
                                       BindingBit(BindingAction::Mute);
    if ((mask & volume_actions) == 0) {
        return;
    }
    if (!codec) {
        ESP_LOGE("BindingDispatch", "operation=volume result=codec_unavailable");
        return;
    }
    int volume = codec->output_volume();
    if (Has(mask, BindingAction::VolumeMax)) {
        volume = 100;
    }
    if (Has(mask, BindingAction::VolumeMin)) {
        volume = 0;
    }
    if (Has(mask, BindingAction::VolumeUp)) {
        volume = std::min(100, volume + 10);
    }
    if (Has(mask, BindingAction::VolumeDown)) {
        volume = std::max(0, volume - 10);
    }
    if (Has(mask, BindingAction::Mute)) {
        if (volume > 0) {
            s_unmuted_volume = volume;
            volume = 0;
        } else {
            volume = s_unmuted_volume;
        }
    }
    codec->SetOutputVolume(volume);
    if (Has(mask, BindingAction::Mute)) {
        return;
    }
    if (auto *display = Board::GetInstance().GetDisplay()) {
        display->ShowNotification(std::string(LangString_VOLUME) + std::to_string(volume));
    }
}

void BindingDispatch(BindingKey key, InputAction action) {
    if (static_cast<unsigned>(key) >= static_cast<unsigned>(BindingKey::Count)) {
        return;
    }
    const uint32_t bit = uint32_t{1} << static_cast<unsigned>(key);
    if (action == InputCancel) {
        s_cancelled |= bit;
        Release(key);
        return;
    }
    if (action == InputPressDown) {
        s_cancelled &= ~bit;
        s_held |= bit;
        s_long &= ~bit;
        if (!UiInputNavigationBlocked()) {
            PowerPolicy::GetInstance().NotifyUserActivity();
            BeginTalk(key);
        }
        return;
    }
    if (action == InputPressUp) {
        Release(key);
        return;
    }
    if ((s_cancelled & bit) || UiInputNavigationBlocked()) {
        return;
    }
    const bool long_press = action == InputLongPress;
    if (!long_press && action != InputClick && action != InputDoubleClick) {
        return;
    }
    if (!long_press && (s_long & bit)) {
        return;
    }
    if (long_press) {
        s_long |= bit;
    }
    BindingMask mask = KeyBindingsGet(key, long_press);
    const bool reader_volume_key = VkKey_VolumeKeysTurnPages() &&
        ((key == BindingKey::VolumeUp &&
          mask == BindingBit(long_press ? BindingAction::VolumeMax : BindingAction::VolumeUp)) ||
         (key == BindingKey::VolumeDown &&
          mask == BindingBit(long_press ? BindingAction::VolumeMin : BindingAction::VolumeDown)));
    if (reader_volume_key) {
        mask = BindingBit(key == BindingKey::VolumeUp ? BindingAction::Previous : BindingAction::Next);
    }
    const auto call = PhoneCallGetSnapshot();
    if (call.incoming && call.phase != PhoneCallPhase::Idle &&
        call.phase != PhoneCallPhase::Active && call.phase != PhoneCallPhase::Answering) {
        if (call.phase == PhoneCallPhase::Incoming && Has(mask, BindingAction::RejectCall)) {
            if (KeyBindingsRejectKeepsAwake()) {
                s_pending_call = {};
            } else {
                s_pending_call = {BindingBit(BindingAction::Standby), key, false, call.call_id, lv_screen_active()};
            }
            PhoneCallReject();
            return;
        }
        const BindingMask navigation = BindingBit(BindingAction::Back) | BindingBit(BindingAction::Home) |
            BindingBit(BindingAction::Standby) | BindingBit(BindingAction::Shutdown);
        const bool opens_reader_settings = Has(mask, BindingAction::ReaderSettings) &&
            std::strcmp(VkKey_ActiveScreen(), "book_read") == 0;
        if ((mask & navigation) || opens_reader_settings) {
            s_pending_call = {mask, key, long_press, call.call_id, lv_screen_active()};
            PhoneCallReject();
            return;
        }
        if (Has(mask, BindingAction::OpenAi)) {
            // 振铃中 AI 键既不拒接也不离开来电页
            return;
        }
    }
    int direction = 0;
    if (Has(mask, BindingAction::Previous)) {
        direction = -1;
    } else if (Has(mask, BindingAction::Next)) {
        direction = 1;
    }
    if (UiModal::HandleInput(Has(mask, BindingAction::Back) ? UiModalInput::Back : UiModalInput::Other, direction)) {
        return;
    }
    PowerPolicy::GetInstance().NotifyUserActivity();
    // 未配置长按时，只继承短按的翻页功能，不执行短按的全局回退。
    if (long_press && mask == 0) {
        mask = KeyBindingsGet(key, false) & (BindingBit(BindingAction::Previous) | BindingBit(BindingAction::Next));
    }
    PowerCpuWorkHold cpu_work;
    Execute(key, mask, long_press);
    if (reader_volume_key && action == InputDoubleClick) {
        Execute(key, mask, long_press);
    }
}

void BindingDispatchPoll() {
    if (s_pending_call.mask == 0) {
        return;
    }
    const auto call = PhoneCallGetSnapshot();
    if (call.call_id != s_pending_call.call_id || UiInputNavigationBlocked() ||
        call.phase == PhoneCallPhase::Active || call.phase == PhoneCallPhase::Answering) {
        s_pending_call = {};
        return;
    }
    if (call.phase != PhoneCallPhase::Idle) {
        return;
    }
    auto pending = s_pending_call;
    s_pending_call = {};
    // 电话页已自动返回时，不再重复执行一次返回。
    if (pending.origin != lv_screen_active() && Has(pending.mask, BindingAction::Back)) {
        pending.mask &= ~(BindingBit(BindingAction::Back) | BindingBit(BindingAction::Previous));
    }
    if (pending.mask == 0 || UiModal::HandleInput(Has(pending.mask, BindingAction::Back)
                                                   ? UiModalInput::Back : UiModalInput::Other)) {
        return;
    }
    PowerCpuWorkHold cpu_work;
    Execute(pending.key, pending.mask, pending.long_press);
}

void BindingDispatchCancelAll() {
    s_pending_call = {};
    s_held = 0;
    s_long = 0;
    s_cancelled = UINT32_MAX;
    s_repeat_key = BindingKey::Count;
    EndTalk(s_ptt);
    VkPageRepeatStop();
}
