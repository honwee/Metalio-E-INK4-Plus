#pragma once
// 短信 PDU 编解码（3GPP TS 23.040 / 23.038），纯 C++，不依赖 ESP-IDF，便于主机单测。
// 本模块只处理数据，不打印日志；调用方不得记录号码与正文。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sms {

enum class Alphabet : uint8_t {
    Gsm7,  // GSM 7 位默认字母表（含扩展表）
    Data8, // 8 位数据，按 Latin-1 显示
    Ucs2,  // UCS2 / UTF-16BE
};

enum class PduType : uint8_t {
    Deliver,      // SMS-DELIVER：收到的短信
    StatusReport, // SMS-STATUS-REPORT：送达报告
    Submit,       // SMS-SUBMIT：存储中待发/已发的短信
    Unknown,
};

// 长短信拼接信息（UDH IE 0x00 为 8 位引用号，IE 0x08 为 16 位引用号）
struct ConcatInfo {
    bool present = false;
    uint16_t ref = 0;
    uint8_t total = 0; // 总段数
    uint8_t seq = 0;   // 本段序号，从 1 起
};

struct Deliver {
    PduType type = PduType::Unknown;
    std::string smsc;           // 短信中心号码，可能为空
    std::string sender;         // 发件方：数字号码（国际格式带 +）或字母数字名称（如 CTExcel）
    uint8_t sender_toa = 0;     // 发件方号码类型字节，0xD0 等为字母数字
    bool sender_alnum = false;  // 发件方是否为字母数字名称
    int64_t timestamp = 0;      // 服务中心时间戳换算的 UTC 秒；无效时为 0
    uint8_t pid = 0;
    uint8_t dcs = 0;
    Alphabet alphabet = Alphabet::Gsm7;
    ConcatInfo concat;
    std::string text; // UTF-8 正文
};

/**
 * @brief 解码模组 PDU 模式下的十六进制 PDU（含 SMSC 前缀）
 * @return 成功返回 true；type 指明 DELIVER / STATUS-REPORT / SUBMIT，SUBMIT 与送达报告不解正文
 */
bool DecodePdu(const std::string& hex, Deliver& out, std::string* error = nullptr);

struct SubmitOptions {
    uint8_t validity = 0xAA;    // 相对有效期，0xAA = 4 天
    bool status_report = false; // 是否请求送达报告
};

struct SubmitPdu {
    std::string hex;     // 含 "00"（使用默认 SMSC）前缀的完整十六进制 PDU
    int tpdu_length = 0; // AT+CMGS=<length> 的长度：不含 SMSC 部分的字节数
};

struct TextPlan {
    Alphabet alphabet = Alphabet::Gsm7;
    size_t chars = 0;        // Unicode 字符数
    size_t units = 0;        // GSM7 为七位组数（扩展字符计 2），UCS2 为 16 位单元数
    size_t parts = 0;        // 需要的分段数；空文本为 0
    size_t part_capacity = 0; // 每段容量（单元）
};

inline constexpr size_t kMaxSubmitParts = 10; // 单次发送的分段上限

/** @brief 估算正文编码方式与分段数（界面显示字数与条数） */
TextPlan PlanText(const std::string& utf8);

/**
 * @brief 规范化目标号码：去掉空格、横线与括号，"00" 开头改为国际格式 "+"
 * @return 合法返回 true；out 为规范化后的号码（国际号码以 + 开头）
 */
bool NormalizeNumber(const std::string& number, std::string& out);

/**
 * @brief 编码 SMS-SUBMIT；超过单条容量时自动分段并加 8 位引用号的拼接 UDH
 * @param ref 长短信引用号（同一条长短信各段相同）
 */
bool EncodeSubmit(const std::string& number, const std::string& utf8, uint8_t ref, std::vector<SubmitPdu>& out,
                  std::string* error = nullptr, const SubmitOptions& options = {});

// ---- AT 应答解析 ----

struct StoredPdu {
    int index = -1; // 存储位置；CMGR 应答里没有，为 -1
    int stat = -1;  // 0 未读 1 已读 2 未发 3 已发
    std::string pdu;
};

/** @brief 解析 AT+CMGL（PDU 模式）的应答，跳过不完整或非十六进制的条目 */
std::vector<StoredPdu> ParseCmgl(const std::string& response);

/** @brief 解析 AT+CMGR（PDU 模式）的应答；该位置为空时返回 false */
bool ParseCmgr(const std::string& response, StoredPdu& out);

/** @brief 解析 +CMTI: "<mem>",<index> */
bool ParseCmti(const std::string& line, std::string& mem, int& index);

/** @brief 解析 +CMT: [<alpha>],<length> 后一行的 PDU；line 为 URC 行加换行加 PDU 行 */
bool ParseCmt(const std::string& urc, std::string& pdu);

/** @brief 从应答取 +CMS ERROR: <n> / +CME ERROR: <n>，没有时返回 -1 */
int ParseCmsError(const std::string& response);

/** @brief 从 +CMGS: <mr> 取消息引用号，没有时返回 -1 */
int ParseCmgsReference(const std::string& response);

// ---- 工具 ----

/** @brief FNV-1a 32 位哈希，用于 PDU 去重（重复读取同一条短信时只存一次） */
uint32_t Fnv1a(const std::string& data);

/** @brief 按 UTF-8 字符截取前 max_chars 个字符 */
std::string Utf8Prefix(const std::string& text, size_t max_chars);

/** @brief 统计 UTF-8 字符数 */
size_t Utf8Length(const std::string& text);

/** @brief 把号码掩码为「前 3 位 + * + 末 2 位」，用于调试输出；字母数字名称原样返回 */
std::string MaskNumber(const std::string& number);

// ---- 本机号码（设置页显示；号码属敏感信息，调用方不得记日志） ----

/**
 * @brief 解析 AT+CNUM 应答，取第一条非空号码；type 为 145 而号码不带 + 时补上 +
 * @return SIM 上没存 MSISDN（应答只有 OK、号码为空）或格式不对时返回 false
 */
bool ParseCnum(const std::string& response, std::string& number);

/**
 * @brief 规范化手动填写的本机号码：去掉空格、横线、括号，"00" 改 "+"；
 *        以单个 0 开头的本国号码在已知国家码时改成国际格式（07700… → +447700…）
 * @param country_code 不带 + 的国家码（见 CountryCodeFromIccid），未知传空
 * @return 只含数字（可带开头 +）且 6–15 位时返回 true
 */
bool NormalizeOwnNumber(const std::string& input, const std::string& country_code, std::string& out);

/** @brief 由 ICCID（89 + 国家码 …）判断国家码，目前识别 44、86、852、1；其他返回空 */
std::string CountryCodeFromIccid(const std::string& iccid);

/** @brief 显示格式：+44 7xxx xxx xxx、+86 1xx xxxx xxxx、+852 xxxx xxxx、+1 xxx xxx xxxx；其他原样 */
std::string FormatPhoneDisplay(const std::string& number);

}  // namespace sms
