#pragma once
#include <cstdint>

enum class UiAppId : uint8_t {
    None, // 非内置应用入口
    // 1 原为已移除的百问 AI，数值保持不变
    Book = 2, // 阅读
    Wallpaper, // 壁纸
    Cloud, // 传输
    Settings, // 设置
    Phone = 7, // 电话；6 原为已移除的应用商店，数值保持不变
    Muse = 8, // Muse 推送收件箱
    Minutes = 9, // 听记（千问听记会议录音）
    Esim = 10, // eSIM 配置（与设置→蜂窝网络→eSIM 配置同一页面）；9 留给 muse-lite 的听记
    Remote = 11, // Mac 遥控器与演讲者副屏（BLE HID）
};

struct UiAppInfo {
    const char* icon_path = nullptr; // 内置应用图标资源
    const char* name = nullptr; // 当前语言下的应用名称
};

/** @brief 获取内置应用展示信息，无有效入口时返回空信息。 */
UiAppInfo UiGetAppInfo(UiAppId id);

/**
 * @brief 在界面上下文请求打开内置应用，待机中先完成硬件唤醒。
 * @return 请求已接受（含等待唤醒）返回true；未知应用或独占界面阻止导航时返回false。
 */
bool UiOpenApp(UiAppId id);

/** @brief 在首次建屏前绑定各应用与公共导航的协作入口。 */
void UiInitializeApplications();

/** @brief SD 配置导入后、首次建屏前恢复应用偏好及输入配置。 */
void UiLoadApplicationPreferences();

/** @brief 由系统节拍在设备就绪后尝试启动本次开机的首次联网阅读同步。 */
void UiTryStartBootReadingSync();
