#pragma once

// 调试通道的 eSIM 命令（esim_probe、esim_list、esim_enable、esim_nick、esim_guard）。
// 仅 CONFIG_METALIO_DEV_BRIDGE 构建可用；EID 只回显前 6 + 后 4 位，ICCID 只回显后 4 位。
// 写操作（启用、改昵称、切回）必须带 "confirm":true。

struct cJSON;

/**
 * @brief 处理一条调试命令
 * @param reply 输出一行 "@DEV {json}" 的函数（由 dev_bridge.cc 提供，长度上限约 1KB）
 * @return 命令属于本模块时返回 true
 */
bool DevBridgeEsimHandle(const char* name, const cJSON* root, void (*reply)(const char* json));
