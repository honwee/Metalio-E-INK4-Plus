#include "business/muse/muse_brief.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <cJSON.h>

// ---- 文本小工具 -------------------------------------------------------------------

static size_t Utf8Step(const std::string& text, size_t at) {
    const unsigned char c = static_cast<unsigned char>(text[at]);
    size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xe ? 3 : (c >> 3) == 0x1e ? 4 : 1;
    if (at + n > text.size()) {
        return 1;
    }
    for (size_t i = 1; i < n; ++i) {
        if ((static_cast<unsigned char>(text[at + i]) & 0xc0) != 0x80) {
            return 1;
        }
    }
    return n;
}

size_t MuseUtf8Prefix(const std::string& text, size_t max_bytes) {
    size_t at = 0;
    while (at < text.size()) {
        const size_t n = Utf8Step(text, at);
        if (at + n > max_bytes) {
            break;
        }
        at += n;
    }
    return at;
}

size_t MuseUtf8Chars(const std::string& text) {
    size_t count = 0;
    for (size_t at = 0; at < text.size(); at += Utf8Step(text, at)) {
        ++count;
    }
    return count;
}

static void Trim(std::string& text) {
    while (!text.empty() && (text.back() == ' ' || text.back() == '\n')) {
        text.pop_back();
    }
    size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\n')) {
        ++start;
    }
    text.erase(0, start);
}

// 统一换行、去掉控制字符与首尾空白；single_line 时换行变空格。max_bytes 为 0 表示不截断。
static std::string Clean(const char* text, bool single_line, size_t max_bytes = 0) {
    std::string out;
    if (!text) {
        return out;
    }
    out.reserve(std::strlen(text));
    for (const char* p = text; *p; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (c == '\r') {
            if (p[1] != '\n') {
                out.push_back(single_line ? ' ' : '\n');
            }
        } else if (c == '\n') {
            out.push_back(single_line ? ' ' : '\n');
        } else if (c == '\t') {
            out.push_back(' ');
        } else if (c >= 0x20 && c != 0x7f) {
            out.push_back(static_cast<char>(c));
        }
    }
    Trim(out);
    if (max_bytes && out.size() > max_bytes) {
        out.resize(MuseUtf8Prefix(out, max_bytes));
        Trim(out);
    }
    return out;
}

static bool StartsWith(const std::string& text, size_t at, const char* prefix) {
    const size_t n = std::strlen(prefix);
    return text.size() >= at + n && text.compare(at, n, prefix) == 0;
}

static bool EndsWith(const std::string& text, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return text.size() >= n && text.compare(text.size() - n, n, suffix) == 0;
}

static void AddSource(std::vector<std::string>& sources, std::string tag) {
    if (tag.size() > kMuseBriefSourceMaxBytes) {
        tag.resize(MuseUtf8Prefix(tag, kMuseBriefSourceMaxBytes));
    }
    Trim(tag);
    if (tag.empty() || sources.size() >= kMuseBriefMaxSources) {
        return;
    }
    for (const auto& existing : sources) {
        if (existing == tag) {
            return;
        }
    }
    sources.push_back(std::move(tag));
}

// ---- ink.brief 的参数 JSON --------------------------------------------------------

namespace {

// 读一个可选或必填的字符串字段；类型不对或缺少必填时写错误并返回 false。
bool ReadString(const cJSON* object, const char* key, bool required, bool single_line, const std::string& where,
                std::string& out, std::string& error) {
    const cJSON* value = cJSON_GetObjectItemCaseSensitive(object, key);
    out.clear();
    if (value == nullptr || cJSON_IsNull(value)) {
        if (required) {
            error = where + key + " is required";
            return false;
        }
        return true;
    }
    if (!cJSON_IsString(value)) {
        error = where + key + " must be a string";
        return false;
    }
    out = Clean(value->valuestring, single_line);
    if (required && out.empty()) {
        error = where + key + " is required";
        return false;
    }
    return true;
}

bool CheckChars(const std::string& text, size_t max_chars, const std::string& where, const char* key, const char* advice,
                std::string& error) {
    if (MuseUtf8Chars(text) <= max_chars) {
        return true;
    }
    char limit[96];
    std::snprintf(limit, sizeof(limit), " is too long (max %u characters%s); shorten and resend",
                  static_cast<unsigned>(max_chars), advice);
    error = where + key + limit;
    return false;
}

std::string Index(const char* name, size_t index) {
    char text[48];
    std::snprintf(text, sizeof(text), "%s[%u]", name, static_cast<unsigned>(index));
    return text;
}

}  // namespace

bool MuseBriefFromJson(const char* json, size_t length, bool strict, MuseBrief& out, std::string& error) {
    out = {};
    error.clear();
    if (strict && length > kMuseBriefMaxBytes) {
        char text[128];
        std::snprintf(text, sizeof(text),
                      "params too large (%u bytes, max %u); shorten body text or drop items and resend",
                      static_cast<unsigned>(length), static_cast<unsigned>(kMuseBriefMaxBytes));
        error = text;
        return false;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(json ? json : "", json ? length : 0),
                                                         cJSON_Delete);
    if (!cJSON_IsObject(root.get())) {
        error = "params must be a JSON object";
        return false;
    }
    if (!ReadString(root.get(), "title", true, true, "", out.title, error) ||
        !ReadString(root.get(), "issue", false, true, "", out.issue, error) ||
        !ReadString(root.get(), "note", false, true, "", out.note, error)) {
        return false;
    }
    if (strict && !CheckChars(out.title, kMuseBriefTitleMaxChars, "", "title", "", error)) {
        return false;
    }
    if (out.issue.size() > kMuseBriefIssueMaxBytes) {
        out.issue.resize(MuseUtf8Prefix(out.issue, kMuseBriefIssueMaxBytes));
    }
    if (out.note.size() > kMuseBriefNoteMaxBytes) {
        out.note.resize(MuseUtf8Prefix(out.note, kMuseBriefNoteMaxBytes));
    }
    const cJSON* urgent = cJSON_GetObjectItemCaseSensitive(root.get(), "urgent");
    if (urgent && !cJSON_IsNull(urgent) && !cJSON_IsBool(urgent)) {
        error = "urgent must be a boolean";
        return false;
    }
    out.urgent = cJSON_IsTrue(urgent);
    // 存盘文件多出的三个字段；Muse 的调用里出现也无害（id 与时间入库时会重写）
    const cJSON* id = cJSON_GetObjectItemCaseSensitive(root.get(), "id");
    const cJSON* time = cJSON_GetObjectItemCaseSensitive(root.get(), "time");
    if (!strict && cJSON_IsNumber(id) && id->valuedouble >= 1 && id->valuedouble <= 4294967295.0) {
        out.id = static_cast<uint32_t>(id->valuedouble);
    }
    if (!strict && cJSON_IsNumber(time) && time->valuedouble > 0) {
        out.received_at = static_cast<int64_t>(time->valuedouble);
    }
    out.from_text = !strict && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root.get(), "from_text"));

    const cJSON* sections = cJSON_GetObjectItemCaseSensitive(root.get(), "sections");
    if (!cJSON_IsArray(sections) || cJSON_GetArraySize(sections) == 0) {
        error = "sections is required (a non-empty array)";
        return false;
    }
    if (static_cast<size_t>(cJSON_GetArraySize(sections)) > kMuseBriefMaxSections) {
        char text[96];
        std::snprintf(text, sizeof(text), "too many sections (%d, max %u); merge sections and resend",
                      cJSON_GetArraySize(sections), static_cast<unsigned>(kMuseBriefMaxSections));
        error = text;
        return false;
    }
    size_t total = 0;
    size_t section_index = 0;
    const cJSON* section_json = nullptr;
    cJSON_ArrayForEach(section_json, sections) {
        const std::string where = Index("sections", section_index++) + ".";
        if (!cJSON_IsObject(section_json)) {
            error = where.substr(0, where.size() - 1) + " must be an object";
            return false;
        }
        MuseBriefSection section;
        if (!ReadString(section_json, "name", true, true, where, section.name, error) ||
            (strict && !CheckChars(section.name, kMuseBriefSectionNameMaxChars, where, "name", "", error))) {
            return false;
        }
        const cJSON* items = cJSON_GetObjectItemCaseSensitive(section_json, "items");
        if (!cJSON_IsArray(items) || cJSON_GetArraySize(items) == 0) {
            error = where + "items is required (a non-empty array)";
            return false;
        }
        if (static_cast<size_t>(cJSON_GetArraySize(items)) > kMuseBriefMaxSectionItems) {
            char text[96];
            std::snprintf(text, sizeof(text), "items has too many entries (%d, max %u per section); drop some and resend",
                          cJSON_GetArraySize(items), static_cast<unsigned>(kMuseBriefMaxSectionItems));
            error = where + text;
            return false;
        }
        size_t item_index = 0;
        const cJSON* item_json = nullptr;
        cJSON_ArrayForEach(item_json, items) {
            const std::string item_where = where + Index("items", item_index++) + ".";
            if (!cJSON_IsObject(item_json)) {
                error = item_where.substr(0, item_where.size() - 1) + " must be an object";
                return false;
            }
            MuseBriefItem item;
            if (!ReadString(item_json, "title", true, true, item_where, item.title, error) ||
                !ReadString(item_json, "summary", false, true, item_where, item.summary, error) ||
                !ReadString(item_json, "body", false, false, item_where, item.body, error) ||
                !ReadString(item_json, "detail", false, true, item_where, item.detail, error)) {
                return false;
            }
            if (strict && (!CheckChars(item.title, kMuseBriefItemTitleMaxChars, item_where, "title",
                                       ", aim for 20 Chinese characters", error) ||
                           !CheckChars(item.summary, kMuseBriefItemSummaryMaxChars, item_where, "summary",
                                       ", aim for 24 Chinese characters; put details in body", error) ||
                           !CheckChars(item.detail, kMuseBriefItemDetailMaxChars, item_where, "detail",
                                       ", aim for 30-50 Chinese characters in one or two sentences", error))) {
                return false;
            }
            const cJSON* sources = cJSON_GetObjectItemCaseSensitive(item_json, "sources");
            if (sources && !cJSON_IsNull(sources)) {
                if (!cJSON_IsArray(sources)) {
                    error = item_where + "sources must be an array of short strings";
                    return false;
                }
                const cJSON* source = nullptr;
                cJSON_ArrayForEach(source, sources) {
                    if (!cJSON_IsString(source)) {
                        error = item_where + "sources must be an array of short strings";
                        return false;
                    }
                    AddSource(item.sources, Clean(source->valuestring, true));
                }
            }
            section.items.push_back(std::move(item));
            ++total;
        }
        out.sections.push_back(std::move(section));
    }
    if (total > kMuseBriefMaxItems) {
        char text[96];
        std::snprintf(text, sizeof(text), "too many items in total (%u, max %u); drop some and resend",
                      static_cast<unsigned>(total), static_cast<unsigned>(kMuseBriefMaxItems));
        error = text;
        return false;
    }
    return true;
}

// ---- 纯文本回退 -------------------------------------------------------------------

static constexpr const char kColonWide[] = "\xEF\xBC\x9A";   // ：
static constexpr const char kCommaWide[] = "\xEF\xBC\x8C";   // ，
static constexpr const char kPeriodWide[] = "\xE3\x80\x82";  // 。
static constexpr const char kBracketOpen[] = "\xE3\x80\x90";   // 【
static constexpr const char kBracketClose[] = "\xE3\x80\x91";  // 】

// 剥掉句尾的 [X] [LD]… 来源标签，按出现顺序去重后写入 sources。
static void StripSources(std::string& text, std::vector<std::string>& sources) {
    std::vector<std::string> reversed;
    for (;;) {
        while (!text.empty() && text.back() == ' ') {
            text.pop_back();
        }
        if (text.empty() || text.back() != ']') {
            break;
        }
        const size_t open = text.rfind('[', text.size() - 1);
        if (open == std::string::npos) {
            break;
        }
        const std::string inner = text.substr(open + 1, text.size() - open - 2);
        if (inner.empty() || inner.size() > kMuseBriefSourceMaxBytes || inner.find(']') != std::string::npos ||
            inner.find('\n') != std::string::npos) {
            break;
        }
        reversed.push_back(inner);
        text.resize(open);
    }
    for (auto tag = reversed.rbegin(); tag != reversed.rend(); ++tag) {
        AddSource(sources, *tag);
    }
}

// 在首行里找「标题：正文」的冒号：全角冒号，或后面跟空格的半角冒号；只在前 40 个字符内找。
static size_t FindTitleColon(const std::string& line, size_t* width) {
    size_t chars = 0;
    for (size_t at = 0; at < line.size() && chars < kMuseBriefItemTitleMaxChars; at += Utf8Step(line, at), ++chars) {
        if (StartsWith(line, at, kColonWide)) {
            *width = sizeof(kColonWide) - 1;
            return at;
        }
        if (line[at] == ':' && at + 1 < line.size() && line[at + 1] == ' ') {
            *width = 1;
            return at;
        }
    }
    return std::string::npos;
}

static MuseBriefItem ParseItem(std::string raw) {
    MuseBriefItem item;
    StripSources(raw, item.sources);
    const size_t newline = raw.find('\n');
    std::string line = raw.substr(0, newline);
    std::string rest = newline == std::string::npos ? std::string() : raw.substr(newline + 1);
    Trim(line);
    Trim(rest);
    size_t colon_width = 0;
    const size_t colon = FindTitleColon(line, &colon_width);
    std::string head = colon == std::string::npos ? std::string() : line.substr(0, colon);
    std::string tail = colon == std::string::npos ? std::string() : line.substr(colon + colon_width);
    Trim(head);
    Trim(tail);
    if (head.empty() || tail.empty()) {
        // 没有冒号结构：整句就是标题（去掉句末句号）
        if (EndsWith(line, kPeriodWide)) {
            line.resize(line.size() - (sizeof(kPeriodWide) - 1));
        }
        item.title = std::move(line);
        item.body = std::move(rest);
        return item;
    }
    // 标题里再有逗号：逗号前是短标题，逗号后是一句话
    const size_t comma = head.find(kCommaWide);
    if (comma != std::string::npos && comma > 0 && comma + sizeof(kCommaWide) - 1 < head.size()) {
        item.title = head.substr(0, comma);
        item.summary = head.substr(comma + sizeof(kCommaWide) - 1);
        Trim(item.title);
        Trim(item.summary);
    } else {
        item.title = std::move(head);
    }
    item.body = std::move(tail);
    if (!rest.empty()) {
        item.body.append("\n").append(rest);
    }
    return item;
}

// 行首的条目标记：「- 」「• 」「· 」「* 」；返回标记的字节数，不是条目返回 0。
static size_t BulletWidth(const std::string& line) {
    static const char* const kBullets[] = {"- ", "\xE2\x80\xA2 ", "\xC2\xB7 ", "* ", "\xE2\x80\xA2", "\xC2\xB7"};
    for (const char* bullet : kBullets) {
        if (StartsWith(line, 0, bullet)) {
            return std::strlen(bullet);
        }
    }
    return 0;
}

bool MuseBriefFromText(const char* title, const char* text, MuseBrief& out) {
    out = {};
    const std::string body = Clean(text, false);
    if (body.find(kBracketOpen) == std::string::npos) {
        return false;
    }
    std::string pending;         // 正在累积的条目原文（含续行）
    bool has_pending = false;
    size_t preamble_lines = 0;
    size_t total = 0;
    const auto flush = [&] {
        if (!has_pending) {
            return true;
        }
        has_pending = false;
        MuseBriefItem item = ParseItem(std::move(pending));
        pending.clear();
        if (item.title.empty() || out.sections.empty() ||
            out.sections.back().items.size() >= kMuseBriefMaxSectionItems || ++total > kMuseBriefMaxItems) {
            return false;
        }
        out.sections.back().items.push_back(std::move(item));
        return true;
    };
    for (size_t at = 0; at <= body.size();) {
        size_t end = body.find('\n', at);
        if (end == std::string::npos) {
            end = body.size();
        }
        std::string line = body.substr(at, end - at);
        at = end + 1;
        Trim(line);
        if (line.empty()) {
            continue;
        }
        if (StartsWith(line, 0, kBracketOpen) && EndsWith(line, kBracketClose)) {
            if (!flush() || (!out.sections.empty() && out.sections.back().items.empty()) ||
                out.sections.size() >= kMuseBriefMaxSections) {
                return false;
            }
            MuseBriefSection section;
            section.name = line.substr(sizeof(kBracketOpen) - 1, line.size() - (sizeof(kBracketOpen) - 1) -
                                                                      (sizeof(kBracketClose) - 1));
            Trim(section.name);
            if (section.name.empty() || MuseUtf8Chars(section.name) > kMuseBriefSectionNameMaxChars) {
                return false;
            }
            out.sections.push_back(std::move(section));
            continue;
        }
        const size_t bullet = BulletWidth(line);
        if (bullet != 0) {
            if (out.sections.empty() || !flush()) {
                return false;  // 条目出现在任何分栏之前：不是这种形态
            }
            pending = line.substr(bullet);
            has_pending = true;
            continue;
        }
        if (has_pending) {
            pending.append("\n").append(line);  // 条目的续行
            continue;
        }
        // 分栏之前的导语最多两行，记作底部一句话；分栏标题后直接跟非条目行：不是这种形态
        if (!out.sections.empty() || ++preamble_lines > 2) {
            return false;
        }
        if (!out.note.empty()) {
            out.note.push_back(' ');
        }
        out.note.append(line);
    }
    if (!flush() || out.sections.empty() || out.sections.back().items.empty() || total < 2) {
        return false;
    }
    if (out.note.size() > kMuseBriefNoteMaxBytes) {
        out.note.resize(MuseUtf8Prefix(out.note, kMuseBriefNoteMaxBytes));
    }
    // 「聚合简报 12-12 23:58」→ 标题 + 期号：第一个空格后面以数字开头才拆
    out.title = Clean(title, true);
    const size_t space = out.title.find(' ');
    if (space != std::string::npos && space > 0 && space + 1 < out.title.size() && out.title[space + 1] >= '0' &&
        out.title[space + 1] <= '9') {
        out.issue = out.title.substr(space + 1);
        out.title.resize(space);
        Trim(out.issue);
        if (out.issue.size() > kMuseBriefIssueMaxBytes) {
            out.issue.resize(MuseUtf8Prefix(out.issue, kMuseBriefIssueMaxBytes));
        }
    }
    out.from_text = true;
    return true;
}

// ---- 序列化 -----------------------------------------------------------------------

static void AppendJsonString(std::string& out, const std::string& text) {
    out.push_back('"');
    for (const char ch : text) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(ch);
        } else if (c == '\n') {
            out.append("\\n");
        } else if (c < 0x20) {
            char escaped[8];
            std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
            out.append(escaped);
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('"');
}

std::string MuseBriefToJson(const MuseBrief& brief) {
    std::string out;
    size_t estimate = 256 + brief.title.size() + brief.issue.size() + brief.note.size();
    for (const auto& section : brief.sections) {
        estimate += section.name.size() + 32;
        for (const auto& item : section.items) {
            estimate += item.title.size() + item.summary.size() + item.body.size() + item.detail.size() + 112;
        }
    }
    out.reserve(estimate + estimate / 16);
    char head[96];
    std::snprintf(head, sizeof(head), "{\"version\":1,\"id\":%u,\"time\":%lld,\"urgent\":%s,\"from_text\":%s,\"title\":",
                  static_cast<unsigned>(brief.id), static_cast<long long>(brief.received_at),
                  brief.urgent ? "true" : "false", brief.from_text ? "true" : "false");
    out.append(head);
    AppendJsonString(out, brief.title);
    out.append(",\"issue\":");
    AppendJsonString(out, brief.issue);
    out.append(",\"note\":");
    AppendJsonString(out, brief.note);
    out.append(",\"sections\":[");
    bool first_section = true;
    for (const auto& section : brief.sections) {
        out.append(first_section ? "\n{\"name\":" : ",\n{\"name\":");
        first_section = false;
        AppendJsonString(out, section.name);
        out.append(",\"items\":[");
        bool first_item = true;
        for (const auto& item : section.items) {
            out.append(first_item ? "\n {\"title\":" : ",\n {\"title\":");
            first_item = false;
            AppendJsonString(out, item.title);
            if (!item.summary.empty()) {
                out.append(",\"summary\":");
                AppendJsonString(out, item.summary);
            }
            if (!item.body.empty()) {
                out.append(",\"body\":");
                AppendJsonString(out, item.body);
            }
            if (!item.detail.empty()) {
                out.append(",\"detail\":");
                AppendJsonString(out, item.detail);
            }
            if (!item.sources.empty()) {
                out.append(",\"sources\":[");
                for (size_t i = 0; i < item.sources.size(); ++i) {
                    if (i != 0) {
                        out.push_back(',');
                    }
                    AppendJsonString(out, item.sources[i]);
                }
                out.push_back(']');
            }
            out.push_back('}');
        }
        out.append("]}");
    }
    out.append("\n]}\n");
    return out;
}

std::string MuseBriefToText(const MuseBrief& brief, size_t max_bytes) {
    std::string out;
    for (const auto& section : brief.sections) {
        if (!out.empty()) {
            out.push_back('\n');
        }
        out.append(kBracketOpen).append(section.name).append(kBracketClose).append("\n");
        for (const auto& item : section.items) {
            out.append("- ").append(item.title);
            if (!item.summary.empty()) {
                out.append(kColonWide).append(item.summary);
            }
            for (const auto& source : item.sources) {
                out.append(" [").append(source).append("]");
            }
            out.push_back('\n');
        }
    }
    if (!brief.note.empty()) {
        out.append("\n").append(brief.note).append("\n");
    }
    Trim(out);
    if (max_bytes && out.size() > max_bytes) {
        out.resize(MuseUtf8Prefix(out, max_bytes));
    }
    return out;
}

// ---- 桌面简报的编排 ---------------------------------------------------------------

std::vector<MuseDeskEntry> MuseDeskOrder(const MuseBrief& brief) {
    std::vector<MuseDeskEntry> order;
    order.reserve(brief.ItemCount());
    for (size_t s = 0; s < brief.sections.size(); ++s) {
        if (!brief.sections[s].items.empty()) {
            order.push_back({static_cast<uint8_t>(s), 0});
        }
    }
    for (size_t s = 0; s < brief.sections.size(); ++s) {
        for (size_t i = 1; i < brief.sections[s].items.size(); ++i) {
            order.push_back({static_cast<uint8_t>(s), static_cast<uint8_t>(i)});
        }
    }
    return order;
}

MuseDeskPaging MuseDeskPaginate(size_t total) {
    MuseDeskPaging paging;
    if (total == 0) {
        return paging;
    }
    paging.pages = static_cast<int>((total + 4) / 5);
    paging.per_page = static_cast<int>((total + paging.pages - 1) / paging.pages);
    // 均分之后末页可能为空（例如 6 条：2 页 × 3 条），按实际需要的页数收拢
    paging.pages = static_cast<int>((total + paging.per_page - 1) / paging.per_page);
    return paging;
}

std::string MuseDeskHeroTitle(const MuseBriefItem& item) {
    if (item.summary.empty()) {
        return item.title;
    }
    return item.title + kCommaWide + item.summary;
}

// 前 n 个字符的字节长度
static size_t CharsToBytes(const std::string& text, size_t chars) {
    size_t at = 0;
    for (size_t n = 0; n < chars && at < text.size(); ++n) {
        at += Utf8Step(text, at);
    }
    return at;
}

// 句末标点：全角 。！？；（含半角句点形式的「．」），后面紧跟的右引号、右括号算在这一句里
static size_t SentenceMarkAt(const std::string& text, size_t at) {
    static const char* const kWide[] = {"\xE3\x80\x82", "\xEF\xBC\x81", "\xEF\xBC\x9F", "\xEF\xBC\x9B", "\xEF\xBC\x8E"};
    for (const char* mark : kWide) {
        if (text.compare(at, 3, mark) == 0) {
            return 3;
        }
    }
    // 半角 . ! ? ; 只在后面是空白、结尾或非 ASCII（中文）时算句末，「6.2」「v1.0」里的点不算
    const char c = text[at];
    if (c == '.' || c == '!' || c == '?' || c == ';') {
        if (at + 1 >= text.size()) {
            return 1;
        }
        const auto next = static_cast<unsigned char>(text[at + 1]);
        if (next == ' ' || next == '\t' || next >= 0x80) {
            return 1;
        }
    }
    return 0;
}

std::vector<size_t> MuseSentenceEnds(const std::string& text) {
    static const char* const kClosers[] = {"\xE2\x80\x9D", "\xE2\x80\x99", "\xE3\x80\x8D", "\xE3\x80\x8F",
                                           "\xEF\xBC\x89", "\xE3\x80\x8B", ")", "\"", "'"};
    std::vector<size_t> ends;
    for (size_t at = 0; at < text.size();) {
        size_t n = SentenceMarkAt(text, at);
        if (n == 0) {
            at += Utf8Step(text, at);
            continue;
        }
        at += n;
        for (bool more = true; more && at < text.size();) {
            more = false;
            for (const char* closer : kClosers) {
                const size_t len = std::strlen(closer);
                if (text.compare(at, len, closer) == 0) {
                    at += len;
                    more = true;
                    break;
                }
            }
        }
        if (ends.empty() || ends.back() != at) {
            ends.push_back(at);
        }
    }
    return ends;
}

static bool IsWordByte(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

// 单词内部的连接符（6.2、e-ink、don't）：前后都是单词字符时不在这里断
static bool IsWordJoin(const std::string& text, size_t at) {
    const char c = text[at];
    return (c == '.' || c == '-' || c == '\'' || c == ',') && at > 0 && at + 1 < text.size() &&
           IsWordByte(text[at - 1]) && IsWordByte(text[at + 1]);
}

std::string MuseClipAtWord(const std::string& text, size_t limit_bytes) {
    if (limit_bytes >= text.size()) {
        return text;
    }
    const size_t hard = MuseUtf8Prefix(text, limit_bytes);
    size_t cut = hard;
    // 断点落在英文单词 / 数字串中间：退到这个词的开头
    if (cut > 0 && (IsWordByte(text[cut]) || IsWordJoin(text, cut)) &&
        (IsWordByte(text[cut - 1]) || IsWordJoin(text, cut - 1))) {
        while (cut > 0 && (IsWordByte(text[cut - 1]) || IsWordJoin(text, cut - 1))) {
            --cut;
        }
    }
    std::string head = text.substr(0, cut);
    // 去掉末尾的逗号、句号、顿号、分号、冒号与空格再补省略号
    static const char* const kTrailing[] = {"\xEF\xBC\x8C", "\xE3\x80\x82", "\xE3\x80\x81", "\xEF\xBC\x9B",
                                            "\xEF\xBC\x9A", " ", ",", ";", ":", "-", "("};
    for (bool trimmed = true; trimmed && !head.empty();) {
        trimmed = false;
        for (const char* mark : kTrailing) {
            if (EndsWith(head, mark)) {
                head.resize(head.size() - std::strlen(mark));
                trimmed = true;
            }
        }
    }
    if (head.empty()) {
        // 一个词就超过了预算（很长的英文串）：只好按字符截
        head = text.substr(0, hard);
    }
    return head + "\xE2\x80\xA6";
}

std::string MuseDeskHeroBody(const MuseBriefItem& item, size_t limit_chars) {
    std::string body;
    for (const char c : item.body.empty() ? item.detail : item.body) {
        if (c != '\n') {
            body.push_back(c);
        }
    }
    Trim(body);
    if (limit_chars == 0 || MuseUtf8Chars(body) <= limit_chars) {
        return body;
    }
    const size_t limit = CharsToBytes(body, limit_chars);
    // 在限额内找最后一个句末（。！？；及半角句末），它之后截断；太靠前（不到三分之一）就不用
    size_t cut = std::string::npos;
    for (const size_t end : MuseSentenceEnds(body)) {
        if (end <= limit) {
            cut = end;
        }
    }
    if (cut != std::string::npos && MuseUtf8Chars(body.substr(0, cut)) > limit_chars / 3) {
        std::string head = body.substr(0, cut);
        Trim(head);
        return head;
    }
    // 没有合适的句末：在词边界截断补「…」，不切断英文单词
    return MuseClipAtWord(body, limit);
}

std::string MuseDeskDetail(const MuseBriefItem& item) {
    if (!item.detail.empty()) {
        return item.detail;
    }
    std::string body;
    for (const char c : item.body) {
        if (c != '\n') {
            body.push_back(c);
        }
    }
    const std::string& summary = item.summary;
    if (!body.empty() && (MuseUtf8Chars(summary) < 16 || body.compare(0, item.title.size(), item.title) == 0)) {
        return body;
    }
    if (!body.empty() && !summary.empty() && body.find(summary) == std::string::npos) {
        return summary + kPeriodWide + body;
    }
    return body.empty() ? summary : body;
}
