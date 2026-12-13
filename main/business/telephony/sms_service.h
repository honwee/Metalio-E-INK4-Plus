#pragma once
// 短信业务：PDU 模式收发。收件：CNMI 上报 +CMTI → CMGR 读取 → 落盘 → CMGD 删除模组/SIM 副本；
// 开机及模组重建后 CMGL=4 收积压。发送只能由界面（用户确认后）或调试通道（--confirm）触发。
// 所有 AT 操作遵守 at_mutex_ 与 NetworkModemSession；日志只记计数、长度与错误码，不记号码和正文。

#include <cstdint>
#include <string>

enum class SmsSendRequest : uint8_t {
    Queued,        // 已交给短信任务
    Busy,          // 上一条仍在发送
    InvalidNumber, // 号码格式不对
    Empty,         // 正文为空
    TooLong,       // 超过分段上限
    Unavailable,   // 没有蜂窝模组或短信任务未运行
};

enum class SmsSendEnd : uint8_t {
    None,         // 尚未结束
    Sent,         // 所有分段均被短信中心接收
    Failed,       // 模组报错（见 cms_error）
    Timeout,      // 未见「>」提示或未等到结果
    ModemBusy,    // 通话、切卡等占用模组
    NotReady,     // 模组未就绪 / 未初始化短信
};

struct SmsSendSnapshot {
    uint32_t sequence = 0;   // 每次发送开始与结束时递增
    bool running = false;
    uint8_t parts = 0;
    uint8_t parts_sent = 0;
    SmsSendEnd end = SmsSendEnd::None;
    int cms_error = -1;      // +CMS ERROR 码，无则 -1
    std::string thread_key;  // 所在会话，界面据此跳转
};

struct SmsServiceStatus {
    bool running = false;          // 短信任务是否已启动
    bool configured = false;       // 当前模组已设置 PDU 模式与上报
    int cnmi_mode = -1;            // 采用的 CNMI 组合下标；-1 表示改用定时 CMGL 轮询
    int csms_service = -1;         // AT+CSMS 的 <service>，未知为 -1
    char mem[8] = {};              // 当前读取存储（如 SM / ME）
    int mem_used = -1;
    int mem_total = -1;
    uint32_t urc_cmti = 0;         // 收到的 +CMTI 数
    uint32_t urc_cmt = 0;          // 收到的 +CMT 数
    uint32_t urc_cds = 0;          // 收到的送达报告数
    uint32_t stored = 0;           // 已落盘的分段数
    uint32_t duplicates = 0;       // 重复读取被忽略的分段数
    uint32_t deleted = 0;          // 已删除的模组副本数
    uint32_t undecodable = 0;      // 无法解码（原样保存）的条数
    uint32_t store_failures = 0;   // 落盘失败次数（副本保留，稍后重试）
    uint32_t polls = 0;            // CMGL 轮询次数
    uint32_t sent_parts = 0;
    uint32_t send_failures = 0;
    int last_cms_error = -1;
    int last_at_error = 0;         // 最近一次 AT 失败的 esp_err_t
};

/** @brief 注册短信通知并启动短信任务；须在模组启动前调用（与来电注册同处） */
void SmsServiceInit();

/** @brief 提交发送请求：异步执行，结果见 SmsGetSendSnapshot */
SmsSendRequest SmsSend(const std::string& number, const std::string& text);

SmsSendSnapshot SmsGetSendSnapshot();

SmsServiceStatus SmsGetStatus();

/** @brief 立即用 CMGL 再收一次模组上的短信 */
void SmsRequestPoll();

/** @brief 打开会话：后台载入内容并标为已读，结果见 sms_store.h 的打开会话快照 */
void SmsRequestOpenThread(const std::string& key);

/** @brief 关闭当前会话快照 */
void SmsRequestCloseThread();

/** @brief 删除会话（只删本地记录） */
void SmsRequestDeleteThread(const std::string& key);

/** @brief 新短信落盘后的通知（在短信任务里调用，回调只能投递，不得阻塞）；count 为本轮新增条数 */
void SmsSetNewMessageListener(void (*listener)(uint32_t count));
