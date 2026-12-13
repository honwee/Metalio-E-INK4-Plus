#pragma once

// 调试通道的听记命令（minutes_list、minutes_open、minutes_refresh）。仅 CONFIG_METALIO_DEV_BRIDGE 构建可用。
// 回显不含令牌与会议正文：列表只给条数、授权状态与前 3 条的 id、标题字节数。

struct cJSON;

/**
 * @brief 处理一条调试命令
 * @param reply 输出一行 "@DEV {json}" 的函数（由 dev_bridge.cc 提供）
 * @return 命令属于本模块时返回 true
 */
bool DevBridgeMinutesHandle(const char* name, const cJSON* root, void (*reply)(const char* json));
