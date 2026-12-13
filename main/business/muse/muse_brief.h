#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

/**
 * 结构化简报的数据模型与编解码。纯计算，不碰存储、不依赖 ESP-IDF（只用 cJSON），可在主机上单测。
 *
 * ink.brief 的参数、SD 上每期一个的文件、纯文本推送的回退解析，最终都落到 MuseBrief。
 */

inline constexpr size_t kMuseBriefMaxBytes = 24 * 1024;       // ink.brief 参数 JSON 的字节上限
inline constexpr size_t kMuseBriefMaxSections = 8;            // 分栏数上限
inline constexpr size_t kMuseBriefMaxSectionItems = 12;       // 每栏条目数上限
inline constexpr size_t kMuseBriefMaxItems = 40;              // 条目总数上限
inline constexpr size_t kMuseBriefMaxSources = 4;             // 每条保留的来源标签数（多出的丢弃）
inline constexpr size_t kMuseBriefTitleMaxChars = 24;         // 简报标题（字符数，超过则拒绝）
inline constexpr size_t kMuseBriefSectionNameMaxChars = 12;   // 分栏名
inline constexpr size_t kMuseBriefItemTitleMaxChars = 40;     // 条目标题（建议 ≤20 个汉字）
inline constexpr size_t kMuseBriefItemSummaryMaxChars = 60;   // 条目一句话（建议 ≤24 个汉字）
inline constexpr size_t kMuseBriefItemDetailMaxChars = 60;    // 桌面简报次要条目的说明（建议 30～50 个汉字）
inline constexpr size_t kMuseBriefIssueMaxBytes = 48;         // 期号，超过则截断
inline constexpr size_t kMuseBriefNoteMaxBytes = 240;         // 底部一句话，超过则截断
inline constexpr size_t kMuseBriefSourceMaxBytes = 16;        // 单个来源标签，超过则截断

struct MuseBriefItem {
    std::string title;                 // 短标题，单行
    std::string summary;               // 一句话，单行，可为空
    std::string body;                  // 完整正文，可含换行，可为空
    std::string detail;                // 桌面简报里次要条目的说明（一到两句），单行，可为空
    std::vector<std::string> sources;  // 来源短标签，已去重
};

struct MuseBriefSection {
    std::string name;
    std::vector<MuseBriefItem> items;
};

struct MuseBrief {
    uint32_t id = 0;          // 本机唯一；0 = 尚未入库
    int64_t received_at = 0;  // 到达时的本地时钟（Unix 秒）；未对时为 0
    bool urgent = false;
    bool from_text = false;   // 由纯文本推送解析而来
    std::string title;
    std::string issue;        // 期号或时间标签，可为空
    std::string note;         // 底部一句话，可为空
    std::vector<MuseBriefSection> sections;

    size_t ItemCount() const {
        size_t count = 0;
        for (const auto& section : sections) {
            count += section.items.size();
        }
        return count;
    }
};

using MuseBriefPtr = std::shared_ptr<const MuseBrief>;

/**
 * @brief 解析并校验 ink.brief 的参数 JSON（也用于读回 SD 上的文件）。
 * @param strict true = 按 ink.brief 的上限校验字数（Muse 的调用）；false = 只校验结构与数量（读回文件）
 * @param error 失败时写入给 Muse 看的英文原因，说明哪里超限、该怎么改
 * @note 可能抛 std::bad_alloc
 */
bool MuseBriefFromJson(const char* json, size_t length, bool strict, MuseBrief& out, std::string& error);

/**
 * @brief 纯文本回退：正文形如「【分栏】+ 以 "- " 开头的条目」时解析成同样的结构。
 *        条目里第一个「：」之前是标题（标题里再有「，」则逗号后是一句话），之后是正文；
 *        没有冒号的整句就是标题；句尾的 [X] [LD] 是来源标签（去重）。
 * @param title 推送的标题；形如「聚合简报 12-12 23:58」时拆成标题与期号
 * @return 不符合这个形态返回 false（调用方按普通纯文本处理）
 * @note 可能抛 std::bad_alloc
 */
bool MuseBriefFromText(const char* title, const char* text, MuseBrief& out);

/** @brief 序列化成存盘用的 JSON（ink.brief 的字段外加 id、time、from_text）。 */
std::string MuseBriefToJson(const MuseBrief& brief);

/** @brief 还原成「【分栏】- 标题：一句话」形式的纯文本，供收件箱记录在简报被清理后仍可阅读。 */
std::string MuseBriefToText(const MuseBrief& brief, size_t max_bytes);

/** @brief 不截断 UTF-8 字符且不超过字节预算的前缀长度。 */
size_t MuseUtf8Prefix(const std::string& text, size_t max_bytes);

/** @brief UTF-8 字符数（不合法的字节各算一个）。 */
size_t MuseUtf8Chars(const std::string& text);

// ---- 桌面简报（待机页与 Muse 概览共用）的编排：与版面无关，可在主机上单测 ----------------

struct MuseDeskEntry {
    uint8_t section = 0;
    uint8_t item = 0;
};

/** @brief 条目顺序：先各分栏的第一条，再其余条目按原顺序。 */
std::vector<MuseDeskEntry> MuseDeskOrder(const MuseBrief& brief);

struct MuseDeskPaging {
    int pages = 1;     // 页数 = ceil(总数 / 5)
    int per_page = 0;  // 每页条数 = ceil(总数 / 页数)；每页第一条做头条
};

MuseDeskPaging MuseDeskPaginate(size_t total);

/** @brief 头条大标题：标题 +「，」+ 一句话（没有一句话时只有标题）。 */
std::string MuseDeskHeroTitle(const MuseBriefItem& item);

/**
 * @brief 头条正文：正文合成一段，超过 limit_chars 时优先在句末（。！？；及半角句末）截断，
 *        找不到合适的句末时在词边界截断并补「…」（不切断英文单词、数字串）。没有正文时用 detail。
 */
std::string MuseDeskHeroBody(const MuseBriefItem& item, size_t limit_chars);

/** @brief 每个句末（。！？；，半角 .!?; 后跟空白/结尾/中文；连同紧跟的右引号、右括号）之后的字节偏移，升序。 */
std::vector<size_t> MuseSentenceEnds(const std::string& text);

/**
 * @brief 在不超过 limit_bytes 的位置截断并补「…」：断点落在英文单词或数字串中间时退到词首，
 *        去掉末尾的逗号、顿号、空格等；一个词就超预算时按字符截。没超预算时原样返回。
 */
std::string MuseClipAtWord(const std::string& text, size_t limit_bytes);

/**
 * @brief 次要条目的说明：有 detail 用 detail；否则一句话太短（<16 字）或正文以标题开头时用正文，
 *        一句话不在正文里时用「一句话。正文」，再否则正文或一句话。
 */
std::string MuseDeskDetail(const MuseBriefItem& item);
