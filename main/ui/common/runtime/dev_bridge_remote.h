#pragma once

// 调试通道的「Mac 遥控器」命令。仅 CONFIG_METALIO_DEV_BRIDGE 构建可用。
//   remote_status     连接状态、连接间隔 / 从机延迟、最近 1 秒发出的 HID 报告数、触控板采样率
//   presenter_inject  不连 Mac 注入假的副屏 STATE 与缩略图（测试图案），并切到副屏视图，便于截图看横竖屏排版

struct cJSON;

/**
 * @brief 处理一条调试命令
 * @param reply 输出一行 "@DEV {json}" 的函数（由 dev_bridge.cc 提供）
 * @return 命令属于本模块时返回 true
 */
bool DevBridgeRemoteHandle(const char* name, const cJSON* root, void (*reply)(const char* json));
