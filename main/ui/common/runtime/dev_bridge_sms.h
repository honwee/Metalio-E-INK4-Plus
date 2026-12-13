#pragma once

// 调试通道的蜂窝/短信命令（at、urc_tap、sms_send、sms_status、sms_poll）与待机耗电对比用的 power_current。
// 仅 CONFIG_METALIO_DEV_BRIDGE 构建可用；回显在设备侧脱敏，号码与正文不原样输出。

struct cJSON;

/**
 * @brief 处理一条调试命令
 * @param reply 输出一行 "@DEV {json}" 的函数（由 dev_bridge.cc 提供，长度上限约 1KB）
 * @return 命令属于本模块时返回 true
 */
bool DevBridgeSmsHandle(const char* name, const cJSON* root, void (*reply)(const char* json));
