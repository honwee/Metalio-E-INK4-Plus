#pragma once
// eSIM（SGP.22 ES10）BER-TLV 编解码与请求/响应结构。纯 C++，不依赖 ESP-IDF，主机单测直接编译。
// 结构按 SGP.22 v2.x 的 ASN.1 定义自写；字段取舍参考 euicc-go（MIT）。不含 lpac 代码。
// ICCID、EID 属于标识信息：本模块只做编解码，不记录日志。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace esim {

using Bytes = std::vector<uint8_t>;

// ---------- BER-TLV ----------

struct Tlv {
    uint32_t tag = 0;               // 原始标签字节按大端拼成整数，如 0xBF2D、0x9F70、0x5A
    bool constructed = false;       // 首字节 bit6：结构化（含子 TLV）
    const uint8_t* value = nullptr; // 指向原缓冲，不拷贝
    size_t length = 0;
};

/**
 * @brief 从 data[pos] 读一个 TLV 并前移 pos
 * @return 标签超过 3 字节、不定长（0x80）、长度超过 3 字节或越界时返回 false，pos 不变
 */
bool TlvRead(const uint8_t* data, size_t size, size_t& pos, Tlv& out);

/** @brief 在一段 TLV 序列（同层）里找第一个指定标签；未找到或格式错误返回 false */
bool TlvFind(const uint8_t* data, size_t size, uint32_t tag, Tlv& out);

/** @brief 把一段数据完整解析为同层 TLV 序列，全部合法才返回 true */
bool TlvSplit(const uint8_t* data, size_t size, std::vector<Tlv>& out);

/** @brief 追加标签字节（按 tag 的有效字节数输出） */
void TlvAppendTag(Bytes& out, uint32_t tag);

/** @brief 追加 BER 定长长度（短格式或 0x81/0x82/0x83 长格式） */
void TlvAppendLength(Bytes& out, size_t length);

/** @brief 追加一个完整 TLV */
void TlvAppend(Bytes& out, uint32_t tag, const uint8_t* value, size_t length);
inline void TlvAppend(Bytes& out, uint32_t tag, const Bytes& value) { TlvAppend(out, tag, value.data(), value.size()); }

/** @brief 把 value 包成一个 TLV 返回 */
Bytes TlvWrap(uint32_t tag, const Bytes& value);

// ---------- 小工具 ----------

/** @brief 字节转大写十六进制 */
std::string HexEncode(const uint8_t* data, size_t size);
inline std::string HexEncode(const Bytes& data) { return HexEncode(data.data(), data.size()); }

/** @brief 十六进制转字节，长度为奇数或含非十六进制字符返回 false */
bool HexDecode(const std::string& hex, Bytes& out);

/** @brief ICCID 的 BCD（每字节低半字节在前，F 填充）转数字串 */
std::string IccidFromBcd(const uint8_t* data, size_t size);

/** @brief 数字串（18–20 位）转 10 字节 BCD，奇数位补 F；含非数字返回 false */
bool IccidToBcd(const std::string& digits, Bytes& out);

/** @brief 只保留前 head 与后 tail 个字符，中间用「…」，长度不足时原样返回 */
std::string MaskMiddle(const std::string& text, size_t head, size_t tail);

/** @brief 取末尾 n 个字符（不足则全部） */
std::string LastChars(const std::string& text, size_t n);

/** @brief UTF-8 合法性检查（拒绝过长编码、代理区与超出 U+10FFFF） */
bool Utf8Valid(const std::string& text);

// ---------- ES10 结构 ----------

struct EuiccInfo {
    std::string svn;                // SGP.22 版本，如 "2.2.0"（EUICCInfo1/2 的 svn）
    std::string profile_version;    // EUICCInfo2 profileVersion
    std::string firmware;           // EUICCInfo2 euiccFirmwareVer
    std::string sas_accreditation;  // EUICCInfo2 sasAcreditationNumber
    bool has_resource = false;      // 是否解析到 extCardResource
    uint32_t installed_apps = 0;    // extCardResource 81
    uint32_t free_nvm = 0;          // extCardResource 82：剩余非易失存储（字节）
    uint32_t free_vm = 0;           // extCardResource 83：剩余易失存储（字节）
};

enum class ProfileState : int { Disabled = 0, Enabled = 1, Unknown = -1 };
enum class ProfileClass : int { Test = 0, Provisioning = 1, Operational = 2, Unknown = -1 };

struct ProfileInfo {
    std::string iccid;              // 数字串（不进日志）
    Bytes iccid_bcd;                // 原始 10 字节，用于构造请求
    Bytes isdp_aid;
    ProfileState state = ProfileState::Unknown;
    ProfileClass profile_class = ProfileClass::Unknown;
    std::string nickname;           // 90
    std::string provider;           // 91 serviceProviderName
    std::string name;               // 92 profileName
};

struct NotificationMeta {
    uint32_t seq = 0;               // 80 seqNumber
    uint8_t operation = 0;          // 81 profileManagementOperation 首个置位位序（0 install 1 enable 2 disable 3 delete）
    bool has_iccid = false;
};

// ES10 请求（完整 TLV，作为 STORE DATA 的数据）
Bytes Es10GetEidRequest();            // BF3E { 5C 01 5A }
Bytes Es10GetEuiccInfo1Request();     // BF20 00
Bytes Es10GetEuiccInfo2Request();     // BF22 00
Bytes Es10GetProfilesInfoRequest();   // BF2D { 5C 标签列表 }
Bytes Es10ListNotificationRequest();  // BF28 00

/** @brief EnableProfileRequest：BF31 { A0 { 5A iccid } 81 refreshFlag }，iccid_bcd 必须 10 字节 */
bool Es10EnableProfileRequest(const Bytes& iccid_bcd, bool refresh, Bytes& out);

/** @brief SetNicknameRequest：BF29 { 5A iccid 90 nickname }；昵称须合法 UTF-8 且不超过 64 字节 */
bool Es10SetNicknameRequest(const Bytes& iccid_bcd, const std::string& nickname, Bytes& out);

/** @brief 解析 GetEuiccDataResponse（BF3E { 5A eid }），eid 输出 32 位十六进制 */
bool Es10ParseEid(const Bytes& response, std::string& eid);

/** @brief 解析 EUICCInfo1（BF20），只取 svn */
bool Es10ParseEuiccInfo1(const Bytes& response, EuiccInfo& info);

/** @brief 解析 EUICCInfo2（BF22），取版本、固件、剩余空间等 */
bool Es10ParseEuiccInfo2(const Bytes& response, EuiccInfo& info);

/**
 * @brief 解析 ProfileInfoListResponse（BF2D）
 * @return 0 成功；正数为卡返回的 profileInfoListError；-1 格式错误
 */
int Es10ParseProfilesInfo(const Bytes& response, std::vector<ProfileInfo>& profiles);

/**
 * @brief 解析 ListNotificationResponse（BF28）
 * @return 0 成功；正数为 listNotificationsResultError；-1 格式错误
 */
int Es10ParseListNotification(const Bytes& response, std::vector<NotificationMeta>& list);

/**
 * @brief 解析只含一个结果码的响应（BF31 enableResult / BF29 setNicknameResult 等）
 * @return 结果码（0 成功）；标签不符或格式错误返回 -1
 */
int Es10ParseResultCode(const Bytes& response, uint32_t expected_tag);

/** @brief EnableProfile 结果码名称（SGP.22：0 ok … 5 catBusy、127 undefinedError） */
const char* Es10EnableResultName(int code);

constexpr int kEs10EnableCatBusy = 5;
constexpr size_t kNicknameMaxBytes = 64;

}  // namespace esim
