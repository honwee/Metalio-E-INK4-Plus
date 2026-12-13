#pragma once

// 调试通道的 VoWiFi 远程 SIM 命令（vowifi_status、vowifi_reconnect）。仅 CONFIG_METALIO_DEV_BRIDGE 构建可用。
// 回显只有连接状态、握手结果与最近 5 次请求的类别/状态字/耗时，不含令牌、设备 ID、APDU 或卡数据。

struct cJSON;

/**
 * @brief 处理一条调试命令
 * @param reply 输出一行 "@DEV {json}" 的函数（由 dev_bridge.cc 提供）
 * @return 命令属于本模块时返回 true
 */
bool DevBridgeVowifiHandle(const char* name, const cJSON* root, void (*reply)(const char* json));
