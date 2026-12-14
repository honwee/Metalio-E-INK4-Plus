#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "infra/storage/key_bindings.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/system_state.h"
#include "sysmgmt/audio/audio_runtime.h"
#include "boards/common/input/input.h"
#include "boards/common/power/bq27220/bq27220_gauge.h"
#include "boards/common/power/power_hw.h"
#include "boards/common/sensor/sc7a20h/accelerometer.h"
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "business/weather/weather_cache.h"
#include "business/telephony/phone_call.h"
#include "power_policy_priv.h"
#include "sysmgmt/power/power_lifecycle.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"

constexpr const char* TAG = "PowerPolicy";

static uint32_t s_standby_consumed = 0;

// ---- 待机简报：音量键翻页 -----------------------------------------------------------
// 底部「上一页 / 下一页」是盖板上的触摸键：待机时触控采样暂停、触摸 INT 也不是浅睡唤醒源，按了不会醒，
// 所以待机翻页借用两个实体音量键（与阅读页「音量键翻页」一致：音量+ 上一页，音量- 下一页）。
// 只接管待机下没有绑定动作的音量键（绑定了退出待机 / 关机的照旧）；电源键始终按原绑定唤醒。
static uint32_t s_page_keys = 0;       // 本次待机接管翻页的键（位序同 InputKey）
static uint32_t s_page_keys_armed = 0;  // 上一片浅睡实际设成唤醒输入的翻页键（只有它们的唤醒锁存可信）
static int s_page_delta = 0;           // 已按下、还没上墨的翻页数（只在待机任务读写）
static bool s_gpio_wake_unclaimed = false;  // 这次共享 INT 唤醒没有找到按键（可能是加速度计方向中断）
static int64_t s_last_wake_us = 0;          // 最近一次从浅睡醒来的时刻（换方向耗时记录用）
static bool s_last_wake_int = false;        // 那次是共享 INT 唤醒（否则是定时片）

static constexpr uint32_t PageKeyBit(BindingKey key) {
    return 1u << static_cast<unsigned>(key);
}

static uint32_t StandbyPageKeysFor() {
    if (StandbyPresentation::MuseReadyPages() < 2) {
        return 0;
    }
    uint32_t mask = 0;
    for (BindingKey key : {BindingKey::VolumeUp, BindingKey::VolumeDown}) {
        if (!KeyBindingsNeedsWake(key) && KeyBindingsStandbyAction(key, false) == BindingAction::None &&
            KeyBindingsStandbyAction(key, true) == BindingAction::None) {
            mask |= PageKeyBit(key);
        }
    }
    return mask;
}

// 入睡前只把松开着的翻页键设成唤醒输入：被压住的键（比如在包里）不能让每一片浅睡都因按键未松而取消
static void ArmPageKeyWake() {
    uint32_t mask = 0;
    for (BindingKey key : {BindingKey::VolumeUp, BindingKey::VolumeDown}) {
        if ((s_page_keys & PageKeyBit(key)) && !InputKeyIsDown(static_cast<InputKey>(key))) {
            mask |= PageKeyBit(key);
        }
    }
    s_page_keys_armed = mask;
    KeyBindingsSetStandbyExtraWake(mask);
}

// 记下翻页键的按下（唤醒锁存或当前按着）；松开前不重复计数
static void PollStandbyPageKeys(uint32_t latch) {
    for (BindingKey key : {BindingKey::VolumeUp, BindingKey::VolumeDown}) {
        const uint32_t bit = PageKeyBit(key);
        if (!(s_page_keys & bit)) {
            continue;
        }
        const bool down = InputKeyIsDown(static_cast<InputKey>(key));
        if (s_standby_consumed & bit) {
            if (!down) s_standby_consumed &= ~bit;
            continue;
        }
        if (!(latch & s_page_keys_armed & bit) && !down) {
            continue;
        }
        s_standby_consumed |= bit;
        s_page_delta += key == BindingKey::VolumeUp ? -1 : 1;
        s_gpio_wake_unclaimed = false;
    }
}

static bool DispatchStandbyBinding(BindingKey key, bool long_press) {
    const BindingAction action = KeyBindingsStandbyAction(key, long_press);
    if (action == BindingAction::None) {
        return false;
    }
    xSemaphoreTake(power_policy_mu, portMAX_DELAY);
    if (action == BindingAction::Shutdown) {
        PowerPolicyPrepareStandbyWakeExitLocked();
        PowerPolicyBeginPowerOffLocked();
    } else {
        PowerPolicyWakeTouchLocked();
    }
    xSemaphoreGive(power_policy_mu);
    if (action == BindingAction::Wake) {
        PowerPolicyRequestDismissStandbyOverlay();
    }
    return true;
}

static bool PollStandbyPhysicalKeys() {
    if (StandbyPresentation::HasWakeRequest()) {
        PowerPolicyRequestDismissStandbyOverlay();
        return true;
    }
    const bool power_long = InputTakeShutdownRequest();
    const bool power_short = InputTakePowerClick();
    const uint32_t power_bit = 1u << static_cast<unsigned>(BindingKey::Power);
    if ((power_long || power_short) && !(s_standby_consumed & power_bit)) {
        s_standby_consumed |= power_bit;
        if (DispatchStandbyBinding(BindingKey::Power, power_long)) return true;
    }
    const uint32_t latch = power_hw_take_key_wake_latch();
    if (latch & ~s_page_keys) {
        s_gpio_wake_unclaimed = false;
    }
    PollStandbyPageKeys(latch);
    for (unsigned key = 0; key < 4; ++key) {
        const auto binding = static_cast<BindingKey>(key);
        if (!KeyBindingsNeedsWake(binding)) continue;
        const auto input = static_cast<InputKey>(key);
        const uint32_t bit = 1u << key;
        const bool down = InputKeyIsDown(input);
        if (s_standby_consumed & bit) {
            if (!down) s_standby_consumed &= ~bit;
            continue;
        }
        if (!(latch & bit) && !down) continue;
        const int threshold = key == static_cast<unsigned>(BindingKey::Power) ? kPowerLongPressMs : kBootLongPressMs;
        const int64_t started = esp_timer_get_time();
        while (InputKeyIsDown(input) && esp_timer_get_time() - started < threshold * 1000LL) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        const bool long_press = esp_timer_get_time() - started >= threshold * 1000LL;
        s_standby_consumed |= bit;
        if (key == static_cast<unsigned>(BindingKey::Power)) {
            InputTakePowerClick();
            InputTakeShutdownRequest();
        }
        if (DispatchStandbyBinding(binding, long_press)) return true;
    }
    return false;
}

static bool HandleGpioWakeFromLightSleep() {
    return PollStandbyPhysicalKeys();
}

static bool DelayMsWithStandbyKeyPoll(uint32_t delay_ms) {
    uint32_t elapsed_ms = 0;
    while (elapsed_ms < delay_ms) {
        if (PollStandbyPhysicalKeys()) {
            return true;
        }
        const uint32_t step_ms = (delay_ms - elapsed_ms > 50) ? 50 : (delay_ms - elapsed_ms);
        vTaskDelay(pdMS_TO_TICKS(step_ms));
        elapsed_ms += step_ms;
    }
    return false;
}

static bool AbortStandbyWait(const char* stage, int64_t deadline) {
    if (PollStandbyPhysicalKeys()) {
        return true;
    }
    if (esp_timer_get_time() < deadline) {
        return false;
    }
    ESP_LOGW(TAG, "operation=standby stage=%s result=timeout; sleep cancelled, power retained", stage);
    PowerPolicyRequestDismissStandbyOverlay();
    return true;
}

// 壁纸解码/经典页 flush 必须完成；超时只诊断，不强制卸卡。
static bool WaitStandbyPaintReady() {
    constexpr uint32_t kMinMs = 80;
    constexpr uint32_t kStepMs = 50;
    uint32_t elapsed_ms = 0;
    const int64_t deadline = esp_timer_get_time() + 30000000;
    ESP_LOGI(TAG, "LP phase wait_paint");
    while (StandbyPresentation::IsActive()) {
        if (AbortStandbyWait("paint", deadline)) {
            ESP_LOGI(TAG, "LP phase wait_paint: cancelled");
            return true;
        }
        if (elapsed_ms >= kMinMs && StandbyPresentation::IsPaintReady()) {
            ESP_LOGI(TAG, "LP phase wait_paint: ready after %u ms", static_cast<unsigned>(elapsed_ms));
            return false;
        }
        if (elapsed_ms != 0 && elapsed_ms % 2000 == 0) {
            ESP_LOGW(TAG, "waiting standby decode/paint; SD remains available to decoder");
        }
        vTaskDelay(pdMS_TO_TICKS(kStepMs));
        elapsed_ms += kStepMs;
    }
    return true;
}

static bool DrainSdAndBootWork() {
    // 全部前置条件归还后才停放SD；超时只取消入睡，不越过在途事务断电。
    const int64_t deadline = esp_timer_get_time() + 30000000;
    while (const char* stage = PowerLifecyclePendingStandbyWork()) {
        if (AbortStandbyWait(stage, deadline)) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    while (power_hw_sd_park() != ESP_OK) {
        if (AbortStandbyWait("sd_park", deadline)) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return PollStandbyPhysicalKeys();
}

static int64_t StandbyUiRemainUsLocked() {
    const int64_t elapsed = power_policy_standby_elapsed_us;
    int64_t total = elapsed;
    if (power_policy_standby_awake_mark_us != 0) {
        total += esp_timer_get_time() - power_policy_standby_awake_mark_us;
    }
    if (total >= PowerPolicyStandbyToShutdownUs()) {
        return 0;
    }
    return PowerPolicyStandbyToShutdownUs() - total;
}

static void CloseStandbyAwakeSegmentLocked() {
    if (power_policy_standby_awake_mark_us == 0) {
        return;
    }
    power_policy_standby_elapsed_us += esp_timer_get_time() - power_policy_standby_awake_mark_us;
    power_policy_standby_awake_mark_us = 0;
}

static void OpenStandbyAwakeSegmentLocked() {
    power_policy_standby_awake_mark_us = esp_timer_get_time();
}

static bool IsKeyWakeCause(esp_sleep_wakeup_cause_t cause) {
    return cause == ESP_SLEEP_WAKEUP_GPIO || cause == ESP_SLEEP_WAKEUP_EXT1;
}

// 浅睡一片的上限：不超过自动关机剩余时间，也不越过下次待机简报换页
static uint64_t CapSliceForCarousel(uint64_t slice) {
    const int64_t due = StandbyPresentation::MuseCarouselDueUs();
    if (due == 0) {
        return slice;
    }
    const int64_t until = due - esp_timer_get_time();
    const uint64_t cap = until > 1000 ? static_cast<uint64_t>(until) : 1000;
    return slice < cap ? slice : cap;
}

// ---- 待机简报：按重力转向 -------------------------------------------------------------
// 时间线（停稳 → 开始上墨）：6D 中断要新方向连续 3 个样本（10Hz，约 0.3 秒）才拉 INT → 浅睡醒来（几毫秒）→
// 醒着按 kOrientSampleMs 连续读、新方向稳定 kOrientStableUs（期间并行恢复面板电源轨，约 80ms 稳定时间）→
// 排到 LVGL 线程解压位图（同族反向再整体旋转 180°）→ 提交一次全刷。合计约 0.3 + 0.4 + 0.05 ≈ 0.75 秒；
// 之后的全刷（GC16）本身还要 1 秒多的物理时间，省不掉。
static constexpr uint32_t kOrientSampleMs = 100;             // 确认期间的采样间隔（传感器 10Hz，再快读到的是同一个样本）
static constexpr int64_t kOrientStableUs = 400000;           // 醒来后新方向连续稳定这么久才转（6D 中断已先过滤 0.3 秒）
static constexpr int64_t kOrientSettleMaxUs = 3000000;       // 醒着等方向稳定的上限：手还在转时不回去睡（否则要等下一次中断）
static constexpr int64_t kOrientAmbiguousMaxUs = 1200000;    // 一直读到「不明确」（平放、斜放）这么久就回去睡
static constexpr uint64_t kOrientPollSliceUs = 10ULL * 1000 * 1000;  // 方向中断不可用时的定时读间隔
static constexpr int kOrientSpuriousMax = 30;                // 一次待机里「共享 INT 唤醒、没按键、方向也没变」的上限
static constexpr int kOrientMaxPerHour = 60;                 // 每小时最多转向次数（防揣在包里反复刷屏耗电）
static int s_orient_spurious = 0;
static int s_orient_count = 0;
static int64_t s_orient_window_us = 0;
static bool s_orient_on = false;  // 本次待机开着方向检测

// 读一次方向；读不到或不明确返回 -1。可选区分倒置竖屏（需板型标定，见 Accelerometer_PortraitUpSignX）
static int ReadStandbyOrient() {
    int x = 0, y = 0, z = 0;
    if (!Accelerometer_ReadNow(&x, &y, &z)) {
        return -1;
    }
    switch (Accelerometer_ClassifyOrientation(x, y, true)) {
        case AccelerometerOrientationPortrait:
            return 0;  // kDisplayUiPortrait
        case AccelerometerOrientationLeft:
            return 1;  // kDisplayUiLandLeft
        case AccelerometerOrientationRight:
            return 2;  // kDisplayUiLandRight
        case AccelerometerOrientationPortraitDown:
            return 3;  // kDisplayUiPortraitDown
        default:
            return -1;
    }
}

static void StartStandbyOrient() {
    s_orient_on = false;
    s_orient_spurious = 0;
    s_orient_count = 0;
    s_orient_window_us = esp_timer_get_time();
    if (!StandbyPresentation::MuseAutoOrient()) {
        return;
    }
    s_orient_on = Accelerometer_SetStandbyOrient(true);
    ESP_LOGI(TAG, "standby orient on=%d wake_int=%d", s_orient_on, Accelerometer_StandbyOrientWakeArmed());
    if (s_orient_on) {
        vTaskDelay(pdMS_TO_TICKS(150));  // 10Hz：等出第一个样本
    }
}

static void StopStandbyOrient() {
    if (s_orient_on) {
        Accelerometer_SetStandbyOrient(false);
        s_orient_on = false;
    }
}

static bool OrientActive() {
    return s_orient_on && Accelerometer_StandbyOrientActive() && StandbyPresentation::MuseAutoOrient();
}

// hw_wake：这一片是真浅睡（方向中断能把它叫醒）；延时片没有硬件唤醒，只能定时读
static uint64_t CapSliceForOrient(uint64_t slice, bool hw_wake) {
    if (!OrientActive() || (hw_wake && Accelerometer_StandbyOrientWakeArmed())) {
        return slice;
    }
    return slice < kOrientPollSliceUs ? slice : kOrientPollSliceUs;
}

// 恢复面板电源轨（翻页、转向、轮播共用）。返回 ESP_OK 才能上墨；期间有按键要唤醒时 *wake = true
// 只恢复面板，不恢复蜂窝：完整的 power_hw_standby_rails_restore() 会把蜂窝标成「已上电」，
// 待机中任何恢复请求都能借此把模组拉起联网（耗电，且与策略的「已暂停」不一致）。蜂窝只在退出待机时恢复。
static esp_err_t RestoreRailsForPaint(bool* wake) {
    *wake = false;
    const int64_t deadline = esp_timer_get_time() + 3000000;
    esp_err_t rails = power_hw_standby_rails_restore_for_paint();
    while (rails != ESP_OK && esp_timer_get_time() < deadline) {
        if (DelayMsWithStandbyKeyPoll(200)) {
            *wake = true;
            return ESP_FAIL;
        }
        rails = power_hw_standby_rails_restore_for_paint();
    }
    return rails;
}

// ---- 待机时保持信号（模组保持驻网） ---------------------------------------------------
// 开关打开时：停放电源轨不停模组（P14 本就不断），浅睡多加一个唤醒源——模组握手线 SRDY（GPIO3，直连主控）。
// 模组要上报 RING/+CLIP、+CMTI 或转发 IP 帧时先拉低 SRDY 等主机就绪（UartEthModem 的 MRDY/SRDY 握手），
// 主机被唤醒后保持清醒，直到链路回到空闲、且来电任务不在运行再睡。
// 来电：来电任务经界面 UiOpenApp(Phone) 请求退出待机（见 application_ui OnIncomingCall），本循环轮询到唤醒请求即退出。
// 短信：+CMTI 只入短信任务队列，待机期间不读不落盘（SD 已停放），退出待机后照常收取。
// 任何异常（唤醒源配置失败、唤醒过频、链路长时间忙）都退回官方行为：本次开机内待机关模组。
static constexpr int64_t kKeepCellBusyAwakeMaxUs = 15LL * 1000000;       // 连续忙这么久仍醒着等，之后改小睡
static constexpr uint64_t kKeepCellBusyNapUs = 2ULL * 1000000;           // 忙太久时只用定时唤醒睡这么久
static constexpr int64_t kKeepCellBusyFallbackUs = 10LL * 60 * 1000000;  // 连续忙超过此时长退回官方行为
static constexpr uint64_t kKeepCellSliceMaxUs = 30ULL * 1000000;         // 保持信号时浅睡一片的上限（握手线唤醒失灵时的兜底轮询）
static constexpr int64_t kKeepCellStormWindowUs = 10LL * 60 * 1000000;   // 唤醒过频统计窗口
static constexpr uint32_t kKeepCellStormMax = 60;                        // 窗口内模组唤醒超过此数退回官方行为
static bool s_keep_cell = false;           // 本次待机保持蜂窝
static int64_t s_weather_check_us = 0;     // 待机里上次检查天气缓存的时刻（见 RunStandbyWeatherIfDue）
static int64_t s_keep_busy_since_us = 0;   // 链路连续忙的起点；0=空闲
static bool s_keep_nap = false;            // 下一片只用定时唤醒小睡
static int64_t s_keep_storm_start_us = 0;
static uint32_t s_keep_storm_count = 0;
static int64_t s_keep_fallback_us = 0;     // 退回官方行为的时刻；等策略暂停蜂窝完成后再停放电源轨（停模组）
static constexpr int64_t kKeepCellFallbackWaitUs = 10LL * 1000000;

static portMUX_TYPE s_stats_mux = portMUX_INITIALIZER_UNLOCKED;
static StandbyPowerStats s_stats;
static int64_t s_stats_start_us = 0;

template <typename F>
static void UpdateStats(F&& f) {
    portENTER_CRITICAL(&s_stats_mux);
    f(s_stats);
    portEXIT_CRITICAL(&s_stats_mux);
}

static int ReadCapacityMah() {
    uint16_t mah = 0;
    return Bq27220Gauge::GetInstance().ReadRemainingCapacityMah(mah) ? static_cast<int>(mah) : -1;
}

// 来电任务在跑（振铃前要等模组占用、再经界面请求退出待机）：这段时间不能睡，否则任务被冻结、错过来电
static bool PhoneCallInProgress() {
    return PhoneCallGetSnapshot().phase != PhoneCallPhase::Idle;
}

static void KeepCellFallback(StandbyKeepCellFallback reason) {
    if (!s_keep_cell) {
        return;
    }
    s_keep_cell = false;
    s_keep_nap = false;
    s_keep_fallback_us = esp_timer_get_time();
    // 下一次停放电源轨照官方行为停模组；策略重算后也会照常暂停蜂窝
    power_hw_standby_network_mode_set(false, false);
    UpdateStats([](StandbyPowerStats& st) { st.keep_cellular = false; });
    PowerPolicy::GetInstance().ReportStandbyKeepCellularFallback(reason);
}

static void StartStandbyKeepCellular() {
    s_keep_cell = PowerPolicy::GetInstance().StandbyKeepsCellular();
    s_keep_busy_since_us = 0;
    s_keep_nap = false;
    s_keep_storm_start_us = esp_timer_get_time();
    s_keep_storm_count = 0;
    s_keep_fallback_us = 0;
    s_weather_check_us = 0;
    power_hw_standby_network_mode_set(s_keep_cell, s_keep_cell);
    s_stats_start_us = esp_timer_get_time();
    const int capacity = ReadCapacityMah();
    UpdateStats([capacity](StandbyPowerStats& st) {
        st = {};
        st.valid = true;
        st.active = true;
        st.keep_cellular = s_keep_cell;
        st.capacity_start_mah = capacity;
        st.capacity_end_mah = capacity;
    });
    ESP_LOGI(TAG, "standby keep_cellular=%d", s_keep_cell ? 1 : 0);
}

// ---- 待机时保持信号：天气照常按小时刷新 -----------------------------------------------
// 平时天气由系统节拍每分钟问一次（缓存一小时内新鲜就不发请求），但节拍在待机里不做这件事（也睡着）。
// 保持信号时网络在线：这里每 5 分钟看一次缓存，过了一小时（或上次失败过了 10 分钟，见 weather_cache）就起
// 后台请求，并醒着等它结束（浅睡会把请求任务一起冻住）。只做网络请求与缓存更新；画面由刊头更新负责。
static constexpr int64_t kStandbyWeatherCheckUs = 5LL * 60 * 1000000;  // 检查间隔
static constexpr int64_t kStandbyWeatherWaitUs = 45LL * 1000000;       // 醒着等一次请求的上限

static bool RunStandbyWeatherIfDue() {
    if (!s_keep_cell) {
        return false;
    }
    const int64_t now = esp_timer_get_time();
    if (s_weather_check_us != 0 && now - s_weather_check_us < kStandbyWeatherCheckUs) {
        return false;
    }
    s_weather_check_us = now;
    if (WeatherCacheIsToday()) {
        return false;  // 一小时内取过（或没有位置、刚失败过）：不联网
    }
    if (!Board::GetInstance().IsNetworkReady()) {
        ESP_LOGI(TAG, "standby weather: network not ready, skip");
        return false;
    }
    if (!WeatherRequestEnsure(nullptr)) {
        return false;
    }
    const int64_t deadline = now + kStandbyWeatherWaitUs;
    vTaskDelay(pdMS_TO_TICKS(20));  // 让请求任务先跑起来
    while (WeatherGetStatus().busy && esp_timer_get_time() < deadline) {
        if (DelayMsWithStandbyKeyPoll(100)) {
            return true;
        }
    }
    const WeatherStatus status = WeatherGetStatus();
    ESP_LOGI(TAG, "standby weather: busy=%d http=%d error=%s ms=%d", status.busy, status.last_http,
             status.last_error[0] ? status.last_error : "-", static_cast<int>((esp_timer_get_time() - now) / 1000));
    return PollStandbyPhysicalKeys();
}

// ---- 待机简报：刊头（日期、天气）更新 ----------------------------------------------------
// 天气（温度或现象）变了、或跨过午夜日期变了，且距上次画刊头满 30 分钟：恢复面板电源轨，在 LVGL 线程只重画刊头
// 动态部分、改写各页位图，屏上这一页做一次差分局部刷新。不读 SD、不排版正文、不记作用户活动。
static bool RunMuseHeaderIfDue() {
    if (!StandbyPresentation::MuseHeaderStale()) {
        return false;
    }
    bool wake = false;
    if (RestoreRailsForPaint(&wake) != ESP_OK) {
        if (wake) {
            return true;
        }
        ESP_LOGW(TAG, "standby header: rail restore failed, retry later");
        return PollStandbyPhysicalKeys();
    }
    if (PollStandbyPhysicalKeys()) {
        return true;
    }
    const int64_t started = esp_timer_get_time();
    const bool ok = StandbyPresentation::MuseHeaderUpdate();
    ESP_LOGI(TAG, "LP phase header ok=%d ms=%d", ok, static_cast<int>((esp_timer_get_time() - started) / 1000));
    return PollStandbyPhysicalKeys();
}

static void StopStandbyKeepCellular() {
    s_keep_cell = false;
    s_keep_nap = false;
    power_hw_standby_network_mode_set(false, false);
    const int capacity = ReadCapacityMah();
    const int64_t duration_ms = (esp_timer_get_time() - s_stats_start_us) / 1000;
    UpdateStats([capacity, duration_ms](StandbyPowerStats& st) {
        st.active = false;
        st.duration_ms = duration_ms;
        if (capacity >= 0) {
            st.capacity_end_mah = capacity;
        }
    });
}

// 入睡前：链路忙或来电任务在跑时保持清醒。返回 true 表示期间有按键要唤醒；*stay_awake 为 true 时本轮不睡
static bool KeepCellBeforeSleep(bool* stay_awake) {
    *stay_awake = false;
    if (s_keep_fallback_us != 0) {
        // 刚退回官方行为：策略节拍（约 1 秒）会暂停蜂窝（CFUN=0），等它做完再停放电源轨，免得两边同时拆模组
        if (PowerPolicy::GetInstance().HasPendingHardwareWork() &&
            esp_timer_get_time() - s_keep_fallback_us < kKeepCellFallbackWaitUs) {
            *stay_awake = true;
            return DelayMsWithStandbyKeyPoll(100);
        }
        s_keep_fallback_us = 0;
    }
    if (!s_keep_cell) {
        return false;
    }
    const bool busy = !PowerLifecycleCellularLinkIdle() || PhoneCallInProgress();
    const int64_t now = esp_timer_get_time();
    if (!busy) {
        s_keep_busy_since_us = 0;
        s_keep_nap = false;
        power_hw_standby_network_mode_set(true, true);
        return false;
    }
    if (s_keep_busy_since_us == 0) {
        s_keep_busy_since_us = now;
    }
    if (now - s_keep_busy_since_us >= kKeepCellBusyFallbackUs) {
        ESP_LOGW(TAG, "standby keep_cellular: link busy %lld s, fall back",
                 static_cast<long long>((now - s_keep_busy_since_us) / 1000000));
        KeepCellFallback(StandbyKeepCellFallback::LinkBusy);
        return false;
    }
    if (now - s_keep_busy_since_us < kKeepCellBusyAwakeMaxUs) {
        *stay_awake = true;
        return DelayMsWithStandbyKeyPoll(50);
    }
    // 忙太久：握手线可能一直为低，用它唤醒会一睡即醒；这一片只用定时唤醒小睡，醒来再看
    s_keep_nap = true;
    power_hw_standby_network_mode_set(true, false);
    return false;
}

static uint64_t CapSliceForKeepCell(uint64_t slice) {
    if (!s_keep_cell) {
        return slice;
    }
    const uint64_t cap = s_keep_nap ? kKeepCellBusyNapUs : kKeepCellSliceMaxUs;
    return slice < cap ? slice : cap;
}

static void NoteModemWake() {
    UpdateStats([](StandbyPowerStats& st) { ++st.modem_wakes; });
    const int64_t now = esp_timer_get_time();
    if (now - s_keep_storm_start_us >= kKeepCellStormWindowUs) {
        s_keep_storm_start_us = now;
        s_keep_storm_count = 0;
    }
    if (++s_keep_storm_count > kKeepCellStormMax) {
        ESP_LOGW(TAG, "standby keep_cellular: %u modem wakes in %lld s, fall back",
                 static_cast<unsigned>(s_keep_storm_count), static_cast<long long>(kKeepCellStormWindowUs / 1000000));
        KeepCellFallback(StandbyKeepCellFallback::WakeStorm);
    }
}

static void SampleStandbyCurrent() {
    int16_t avg = 0;
    if (!Bq27220Gauge::GetInstance().ReadAverageCurrentMa(avg)) {
        return;
    }
    UpdateStats([avg](StandbyPowerStats& st) {
        st.avg_current_sum_ma += avg;
        ++st.avg_current_samples;
    });
}

StandbyPowerStats PowerPolicy::GetStandbyPowerStats() const {
    StandbyPowerStats copy;
    portENTER_CRITICAL(&s_stats_mux);
    copy = s_stats;
    portEXIT_CRITICAL(&s_stats_mux);
    if (copy.active) {
        copy.duration_ms = (esp_timer_get_time() - s_stats_start_us) / 1000;
    }
    return copy;
}

static bool RunLightSleepSlice() {
    const int64_t deadline = esp_timer_get_time() + 5000000;
    while (power_hw_standby_rails_park() != ESP_OK) {
        if (AbortStandbyWait("rail_park", deadline)) {
            return true;
        }
        ESP_LOGW(TAG, "standby rail cut failed; retry before sleep");
        if (DelayMsWithStandbyKeyPoll(500)) {
            return true;
        }
    }
    xSemaphoreTake(power_policy_mu, portMAX_DELAY);
    const int64_t remain_us = StandbyUiRemainUsLocked();
    xSemaphoreGive(power_policy_mu);

    uint64_t slice = static_cast<uint64_t>(remain_us);
    if (slice > kPowerPolicyLightSleepSliceUs) {
        slice = kPowerPolicyLightSleepSliceUs;
    }
    if (slice < 1000) {
        slice = 1000;
    }
    slice = CapSliceForCarousel(slice);
    slice = CapSliceForOrient(slice, true);
    slice = CapSliceForKeepCell(slice);
    ArmPageKeyWake();
    s_gpio_wake_unclaimed = false;

    xSemaphoreTake(power_policy_mu, portMAX_DELAY);
    CloseStandbyAwakeSegmentLocked();
    xSemaphoreGive(power_policy_mu);

    ESP_LOGI(TAG, "LP phase pre_sleep max_us=%llu", static_cast<unsigned long long>(slice));
    const int64_t sleep_started_us = esp_timer_get_time();
    const esp_err_t sleep_result = power_hw_light_sleep_once(slice);
    ESP_LOGI(TAG, "LP phase post_sleep");
    const bool modem_wake = power_hw_take_modem_wake_latch();
    if (s_keep_nap) {
        s_keep_nap = false;
        if (s_keep_cell) {
            power_hw_standby_network_mode_set(true, true);
        }
    }
    if (sleep_result != ESP_OK) {
        UpdateStats([](StandbyPowerStats& st) { ++st.aborted; });
        if (sleep_result == ESP_ERR_NOT_SUPPORTED && s_keep_cell) {
            ESP_LOGW(TAG, "standby keep_cellular: modem wake source unavailable, fall back");
            KeepCellFallback(StandbyKeepCellFallback::WakeConfig);
        }
        xSemaphoreTake(power_policy_mu, portMAX_DELAY);
        OpenStandbyAwakeSegmentLocked();
        xSemaphoreGive(power_policy_mu);
        vTaskDelay(pdMS_TO_TICKS(20));
        return PollStandbyPhysicalKeys();
    }

    const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    s_last_wake_us = esp_timer_get_time();
    UpdateStats([](StandbyPowerStats& st) { ++st.slices; });
    if (modem_wake) {
        // 模组握手线唤醒（GPIO 唤醒且 SRDY 为低）：不是按键也不是方向中断，醒着等链路处理完（见 KeepCellBeforeSleep）
        ESP_LOGI(TAG, "modem wake cause=%d", static_cast<int>(cause));
        s_last_wake_int = false;
        NoteModemWake();
        if (HandleGpioWakeFromLightSleep()) {
            return true;
        }
        xSemaphoreTake(power_policy_mu, portMAX_DELAY);
        power_policy_standby_elapsed_us += s_last_wake_us - sleep_started_us;  // 睡着的时长照样计入自动关机
        OpenStandbyAwakeSegmentLocked();
        xSemaphoreGive(power_policy_mu);
        return false;
    }
    s_last_wake_int = IsKeyWakeCause(cause);
    if (IsKeyWakeCause(cause)) {
        ESP_LOGI(TAG, "key wake cause=%d", static_cast<int>(cause));
        UpdateStats([](StandbyPowerStats& st) { ++st.key_wakes; });
        s_gpio_wake_unclaimed = true;  // 下面认出按键（含翻页键）时清掉
        // GPIO2 为共享中断，不能仅凭 EXT1 原因合成电源键短按。
        if (HandleGpioWakeFromLightSleep()) {
            return true;
        }
        xSemaphoreTake(power_policy_mu, portMAX_DELAY);
        OpenStandbyAwakeSegmentLocked();
        xSemaphoreGive(power_policy_mu);
        return false;
    }
    if (cause == ESP_SLEEP_WAKEUP_TIMER) {
        UpdateStats([](StandbyPowerStats& st) { ++st.timer_wakes; });
        SampleStandbyCurrent();
        xSemaphoreTake(power_policy_mu, portMAX_DELAY);
        power_policy_standby_elapsed_us += static_cast<int64_t>(slice);
        OpenStandbyAwakeSegmentLocked();
        xSemaphoreGive(power_policy_mu);
        return false;
    }
    ESP_LOGW(TAG, "light sleep wake cause=%d, skip slice", static_cast<int>(cause));
    xSemaphoreTake(power_policy_mu, portMAX_DELAY);
    OpenStandbyAwakeSegmentLocked();
    xSemaphoreGive(power_policy_mu);
    vTaskDelay(pdMS_TO_TICKS(50));
    return false;
}

static bool RunDelaySlice() {
    xSemaphoreTake(power_policy_mu, portMAX_DELAY);
    const int64_t remain_us = StandbyUiRemainUsLocked();
    const int64_t elapsed_s =
        (power_policy_standby_elapsed_us +
         (power_policy_standby_awake_mark_us != 0 ? esp_timer_get_time() - power_policy_standby_awake_mark_us : 0)) /
        1000000;
    xSemaphoreGive(power_policy_mu);

    uint64_t slice = static_cast<uint64_t>(remain_us);
    if (slice > kPowerPolicyLightSleepSliceUs) {
        slice = kPowerPolicyLightSleepSliceUs;
    }
    if (slice < 1000) {
        slice = 1000;
    }
    slice = CapSliceForCarousel(slice);
    slice = CapSliceForOrient(slice, false);
    const uint32_t delay_ms = static_cast<uint32_t>(slice / 1000 > 0 ? slice / 1000 : 1);
    ESP_LOGI(TAG, "LP slice delay %lu ms (light sleep off, elapsed %ld s)", static_cast<unsigned long>(delay_ms),
             static_cast<long>(elapsed_s));
    return DelayMsWithStandbyKeyPoll(delay_ms);
}

// 待机简报轮播：到点时恢复面板电源轨，让 LVGL 线程把预渲染好的下一页写进帧缓冲上墨；
// 下一片浅睡开始时 RunLightSleepSlice 会照常再停放电源轨。不退出待机页、不碰 SD 与网络，
// 不记作用户活动（不动 last_user_activity，自动关机计时照常累计）。返回 true 表示期间有按键要唤醒。
static bool RunMuseCarouselIfDue() {
    const int64_t due = StandbyPresentation::MuseCarouselDueUs();
    if (due == 0 || esp_timer_get_time() < due) {
        return false;
    }
    bool wake = false;
    if (RestoreRailsForPaint(&wake) != ESP_OK) {
        if (wake) {
            return true;
        }
        // 面板没电就不刷，只把下次换页顺延一个间隔
        ESP_LOGW(TAG, "standby carousel: rail restore failed, skip this page");
        StandbyPresentation::MuseCarouselPostpone();
        return PollStandbyPhysicalKeys();
    }
    if (PollStandbyPhysicalKeys()) {
        return true;
    }
    const bool ok = StandbyPresentation::MuseCarouselStep();
    ESP_LOGI(TAG, "LP phase carousel ok=%d next_in_s=%ld", ok,
             static_cast<long>((StandbyPresentation::MuseCarouselDueUs() - esp_timer_get_time()) / 1000000));
    return PollStandbyPhysicalKeys();
}

// 音量键翻页：按下即恢复电源轨、换页上墨（不等松手），并从现在起重新计轮播间隔。不记作用户活动。
// 失败（电源轨、位图、刷新）时屏上维持原画面，这次按键作废。
static bool RunMusePageKeyIfPending() {
    if (s_page_delta == 0) {
        return false;
    }
    bool wake = false;
    if (RestoreRailsForPaint(&wake) != ESP_OK) {
        s_page_delta = 0;
        if (wake) {
            return true;
        }
        ESP_LOGW(TAG, "standby page key: rail restore failed, ignore");
        return PollStandbyPhysicalKeys();
    }
    if (PollStandbyPhysicalKeys()) {
        return true;
    }
    const int delta = s_page_delta;
    s_page_delta = 0;
    const int64_t started = esp_timer_get_time();
    const bool ok = StandbyPresentation::MusePresent(delta, -1, true);
    ESP_LOGI(TAG, "LP phase page_key delta=%d ok=%d ms=%d", delta, ok,
             static_cast<int>((esp_timer_get_time() - started) / 1000));
    return PollStandbyPhysicalKeys();
}

// 按重力转向：方向变了且连续稳定 kOrientStableUs 才换（期间照常轮询按键），换的是当前页。
// 醒着连续读完成确认，不靠下一片浅睡：读数还在变（手还在转）就重新计时，最多等 kOrientSettleMaxUs。
// 不明确（平放、斜着接近 45°）或读不到时不换；任何失败都维持原画面。不记作用户活动。
// 防抖：方向判定沿用 Accelerometer_ClassifyOrientation 的死区（主轴 ≥550mg 且比另一轴大 150mg 才算明确，
// 约 51° 才进入新方向、回到 39° 以内才回原方向，中间算「不明确」不换），加上 6D 的 0.3 秒持续与这里的 0.4 秒稳定。
static bool RunMuseOrientIfChanged() {
    const bool gpio_unclaimed = s_gpio_wake_unclaimed;
    s_gpio_wake_unclaimed = false;
    if (!OrientActive()) {
        return false;
    }
    const int shown = StandbyPresentation::MuseShownOrient();
    int candidate = ReadStandbyOrient();
    const bool changed = candidate >= 0 && candidate != shown;
    // 定时片醒来、方向也没变：直接回去睡。被共享 INT 叫醒（多半是方向中断）时读数可能还在过渡（不明确），醒着看一会儿
    if (!changed && !gpio_unclaimed) {
        return false;
    }
    const int64_t now0 = esp_timer_get_time();
    if (now0 - s_orient_window_us >= 3600LL * 1000000) {
        s_orient_window_us = now0;
        s_orient_count = 0;
    }
    if (s_orient_count >= kOrientMaxPerHour) {
        return false;
    }
    int64_t since = now0;  // candidate 第一次被读到的时刻
    bool rails_ready = false;
    int64_t rails_us = 0;
    bool confirmed = false;
    for (;;) {
        const int64_t now = esp_timer_get_time();
        if (candidate >= 0 && candidate != shown && !rails_ready) {
            // 与确认并行恢复面板电源轨：确认失败时下一片浅睡照常停放
            bool wake = false;
            if (RestoreRailsForPaint(&wake) != ESP_OK) {
                if (wake) {
                    return true;
                }
                ESP_LOGW(TAG, "standby orient: rail restore failed, keep current");
                return PollStandbyPhysicalKeys();
            }
            rails_ready = true;
            rails_us = esp_timer_get_time();
        }
        if (candidate >= 0 && esp_timer_get_time() - since >= kOrientStableUs) {
            confirmed = candidate != shown;
            break;  // 稳定在新方向（换），或稳定回原方向（不换）
        }
        if (now - now0 >= kOrientSettleMaxUs || (candidate < 0 && now - since >= kOrientAmbiguousMaxUs)) {
            break;  // 一直不稳定，或一直不明确（平放、斜放）：这次不换
        }
        if (DelayMsWithStandbyKeyPoll(kOrientSampleMs)) {
            return true;
        }
        const int reading = ReadStandbyOrient();
        if (reading != candidate) {
            candidate = reading;
            since = esp_timer_get_time();
        }
    }
    if (!confirmed) {
        // 被共享 INT 叫醒却没有按键、方向也没变：多半是方向中断在边界上抖。次数多了撤下中断，改为定时读
        if (gpio_unclaimed && Accelerometer_StandbyOrientWakeArmed() && ++s_orient_spurious > kOrientSpuriousMax) {
            Accelerometer_DisarmStandbyOrientWake();
            ESP_LOGW(TAG, "standby orient: too many idle wakes, fall back to %llus polling",
                     static_cast<unsigned long long>(kOrientPollSliceUs / 1000000));
        }
        return false;
    }
    const int64_t confirm_us = esp_timer_get_time();
    Accelerometer_OrientTraceBegin(1, shown, candidate, s_last_wake_us, s_last_wake_int, since);
    Accelerometer_OrientTraceMark(AccelOrientStageRails, rails_us);
    Accelerometer_OrientTraceMark(AccelOrientStageConfirm, confirm_us);
    if (PollStandbyPhysicalKeys()) {
        Accelerometer_OrientTraceEnd(false);
        return true;
    }
    ++s_orient_count;
    const int64_t started = esp_timer_get_time();
    const bool ok = StandbyPresentation::MusePresent(0, candidate, false);
    Accelerometer_OrientTraceEnd(ok);
    ESP_LOGI(TAG, "LP phase orient %d->%d ok=%d ms=%d", shown, candidate, ok,
             static_cast<int>((esp_timer_get_time() - started) / 1000));
    return PollStandbyPhysicalKeys();
}

static bool StandbyLpShouldContinue() {
    xSemaphoreTake(power_policy_mu, portMAX_DELAY);
    if (power_policy_shutdown_requested) {
        xSemaphoreGive(power_policy_mu);
        return false;
    }
    const bool ok = power_policy_mode == PowerPolicyMode::StandbyUi && power_policy_board != nullptr &&
                    StandbyPresentation::IsActive() && !power_policy_standby_wake_exit;
    if (!ok) {
        PowerPolicyWakeTouchLocked();
        power_policy_standby_ui_requested = false;
        PowerPolicyClearStandbyElapsedLocked();
    }
    xSemaphoreGive(power_policy_mu);
    return ok;
}

static bool RunStandbyLpMainLoop() {
    for (;;) {
        if (!StandbyLpShouldContinue()) {
            return false;
        }
        xSemaphoreTake(power_policy_mu, portMAX_DELAY);
        if (PowerPolicyStandbyUiLongEnoughLocked()) {
            PowerPolicyRequestShutdownLocked();
            xSemaphoreGive(power_policy_mu);
            return false;
        }
        xSemaphoreGive(power_policy_mu);

        if (PollStandbyPhysicalKeys()) {
            return true;
        }
        if (RunMusePageKeyIfPending()) {
            return true;
        }
        if (RunMuseOrientIfChanged()) {
            return true;
        }
        if (RunMuseCarouselIfDue()) {
            return true;
        }
        if (RunStandbyWeatherIfDue()) {
            return true;
        }
        if (RunMuseHeaderIfDue()) {
            return true;
        }
        bool stay_awake = false;
        if (KeepCellBeforeSleep(&stay_awake)) {
            return true;
        }
        if (stay_awake) {
            continue;
        }

        const bool key_done = kPowerPolicyStandbyLpUseLightSleep ? RunLightSleepSlice() : RunDelaySlice();
        if (key_done) {
            return true;
        }
    }
}

static void StandbyLpTask(void* /*arg*/) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        ESP_LOGI(TAG, "standby LP session start");

        int waited_ms = 0;
        while (!StandbyPresentation::IsActive() && waited_ms < 8000) {
            vTaskDelay(pdMS_TO_TICKS(50));
            waited_ms += 50;
        }
        if (!StandbyPresentation::IsActive()) {
            ESP_LOGW(TAG, "standby UI not active, LP session abort");
            xSemaphoreTake(power_policy_mu, portMAX_DELAY);
            power_policy_standby_ui_requested = false;
            PowerPolicyClearStandbyElapsedLocked();
            power_policy_lp_session_active = false;
            PowerPolicyReevaluateLocked();
            xSemaphoreGive(power_policy_mu);
            PowerPolicyFlushHardwareOutsideLock();
            continue;
        }

        s_standby_consumed = 0;
        for (unsigned key = 0; key < 4; ++key) {
            if (InputKeyIsDown(static_cast<InputKey>(key))) s_standby_consumed |= 1u << key;
        }

        xSemaphoreTake(power_policy_mu, portMAX_DELAY);
        PowerPolicyEnsureTouchSleepLocked();
        xSemaphoreGive(power_policy_mu);

        ESP_LOGI(TAG, "LP phase touch_slp done (asleep=%d)", PowerPolicy::GetInstance().IsTouchAsleep() ? 1 : 0);
        bool key_in_settle = WaitStandbyPaintReady();
        if (!key_in_settle) {
            key_in_settle = DrainSdAndBootWork();
        }
        if (!key_in_settle) {
            ESP_LOGI(TAG, "LP phase epd_park");
            const int64_t park_deadline = esp_timer_get_time() + 10000000;
            while (!StandbyPresentation::EnterEpdSleep()) {
                if (AbortStandbyWait("display_park", park_deadline)) {
                    key_in_settle = true;
                    break;
                }
                if (DelayMsWithStandbyKeyPoll(500)) {
                    key_in_settle = true;
                    break;
                }
            }
            if (!key_in_settle) {
                ESP_LOGI(TAG, "LP phase lp_loop");
                // 简报待机的音量键翻页与重力转向只在浅睡循环里生效，退出循环即撤下
                s_page_keys = StandbyPageKeysFor();
                s_page_delta = 0;
                StartStandbyOrient();
                StartStandbyKeepCellular();
                ESP_LOGI(TAG, "standby muse page_keys=0x%x pages=%d auto_orient=%d", static_cast<unsigned>(s_page_keys),
                         StandbyPresentation::MuseReadyPages(), StandbyPresentation::MuseAutoOrient());
                RunStandbyLpMainLoop();
                s_page_keys = 0;
                s_page_keys_armed = 0;
                s_page_delta = 0;
                KeyBindingsSetStandbyExtraWake(0);
                StopStandbyOrient();
                StopStandbyKeepCellular();
            }
        } else {
            ESP_LOGI(TAG, "LP phase skip park/loop (key in settle)");
        }

        xSemaphoreTake(power_policy_mu, portMAX_DELAY);
        const bool wake_exit = power_policy_standby_wake_exit;
        const bool shutting_down = power_policy_shutdown_requested;
        power_policy_lp_session_active = false;
        xSemaphoreGive(power_policy_mu);
        unsigned restore_attempts = 0;
        while (!shutting_down && power_hw_standby_rails_restore() != ESP_OK) {
            if (restore_attempts++ % 20 == 0) {
                ESP_LOGE(TAG, "standby exit: rail restore failed; power retained, retrying");
            }
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        if (wake_exit && !shutting_down) {
            // Also covers wake during draining, before light_sleep_once was called.
            power_hw_sd_restore();
            PowerLifecycleResumeCellular();
            InputTakePowerClick();
            // Do not depend on MainEventLoop, which may still be waiting for a
            // network request. Retry the LVGL queue with the wake request intact.
            while (StandbyPresentation::IsActive() && !ScreenLvAsyncUrgent([](void*) { StandbyPresentation::FinishWake(); })) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
        }
        ESP_LOGI(TAG, "standby LP session end");
    }
}

void PowerPolicyEnsureTouchSleepLocked() {
    if (power_policy_board == nullptr || power_policy_touch_asleep) {
        return;
    }
    if (power_policy_board->TouchEnterSleep() == ESP_OK) {
        power_policy_touch_asleep = true;
        ESP_LOGI(TAG, "touch sleep for standby LP");
    }
}

void PowerPolicyClearStandbyElapsedLocked() {
    power_policy_standby_elapsed_us = 0;
    power_policy_standby_awake_mark_us = 0;
}

void PowerPolicyResetStandbyElapsedLocked() {
    power_policy_standby_elapsed_us = 0;
    power_policy_standby_awake_mark_us = esp_timer_get_time();
}

bool PowerPolicyStandbyUiLongEnoughLocked() {
    int64_t elapsed = power_policy_standby_elapsed_us;
    if (power_policy_standby_awake_mark_us != 0) {
        elapsed += esp_timer_get_time() - power_policy_standby_awake_mark_us;
    }
    return elapsed >= PowerPolicyStandbyToShutdownUs();
}

void PowerPolicyWakeTouchLocked() {
    if (power_policy_board == nullptr || !power_policy_touch_asleep) {
        return;
    }
    if (power_policy_board->TouchWakeByReset() == ESP_OK) {
        power_policy_touch_asleep = false;
    }
}

void PowerPolicyPrepareStandbyWakeExitLocked() {
    power_policy_standby_ui_requested = false;
    power_policy_standby_wake_exit = true;
    PowerPolicyClearStandbyElapsedLocked();
}

void PowerPolicyRequestDismissStandbyOverlay() {
    xSemaphoreTake(power_policy_mu, portMAX_DELAY);
    PowerPolicyPrepareStandbyWakeExitLocked();
    power_policy_last_user_activity_us = esp_timer_get_time();
    xSemaphoreGive(power_policy_mu);
    if (!StandbyPresentation::HasWakeRequest()) {
        StandbyPresentation::RequestWake();
    }
}

void PowerPolicyRequestStandbyUiAsync() {
    if (power_policy_standby_ui_requested) {
        return;
    }
    power_policy_standby_ui_requested = true;
    power_policy_standby_show_pending = true;
}

void PowerPolicyRequestShutdownLocked() {
    if (power_policy_shutdown_requested) {
        return;
    }
    const int64_t elapsed_s =
        (power_policy_standby_elapsed_us +
         (power_policy_standby_awake_mark_us != 0 ? esp_timer_get_time() - power_policy_standby_awake_mark_us : 0)) /
        1000000;
    ESP_LOGW(TAG, "standby LP idle elapsed=%ld s (limit %d s) -> power off", static_cast<long>(elapsed_s),
             power_policy_standby_to_shutdown_sec);
    PowerPolicyBeginPowerOffLocked();
}

void PowerPolicyArmStandbyLpTaskLocked() {
    if (power_policy_lp_task == nullptr || power_policy_lp_session_active || power_policy_shutdown_requested ||
        power_policy_standby_wake_exit) {
        return;
    }
    power_policy_lp_session_active = true;
    xTaskNotifyGive(power_policy_lp_task);
}

void PowerPolicyStartStandbyLpTask() {
    if (power_policy_lp_task != nullptr) {
        return;
    }
    BaseType_t ok = FirmwareCreateTask(StandbyLpTask, "standby_lp", 4096, nullptr, tskIDLE_PRIORITY + 3,
                                                    &power_policy_lp_task, 0, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        power_policy_lp_task = nullptr;
        ESP_LOGE(TAG, "create standby LP task failed");
    }
}
