// 主机单测：简报的纯文本回退解析、ink.brief 参数校验（含 detail）、桌面简报编排、禁则断行、看板分页、
// 农历、Open-Meteo 响应解析与地理编码（城市搜索）解析。
// 运行：tools/muse/host_test/run.sh
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "business/muse/muse_brief.h"
#include "business/weather/lunar_calendar.h"
#include "business/weather/open_meteo.h"
#include "ui/common/widgets/muse_board_layout.h"
#include "ui/common/widgets/text_flow_core.h"

static int s_failed = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);      \
            ++s_failed;                                                      \
        }                                                                    \
    } while (0)
#define CHECK_EQ(a, b)                                                                              \
    do {                                                                                            \
        const std::string va = (a), vb = (b);                                                       \
        if (va != vb) {                                                                             \
            std::printf("FAIL %s:%d  [%s] != [%s]\n", __FILE__, __LINE__, va.c_str(), vb.c_str());  \
            ++s_failed;                                                                             \
        }                                                                                           \
    } while (0)

static std::string ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

static void TestRealSample(const std::string& dir) {
    const std::string text = ReadFile(dir + "/sample_push.txt");
    CHECK(!text.empty());
    MuseBrief brief;
    CHECK(MuseBriefFromText("聚合简报 12-12 23:58", text.c_str(), brief));
    CHECK_EQ(brief.title, "聚合简报");
    CHECK_EQ(brief.issue, "12-12 23:58");
    CHECK(brief.from_text);
    CHECK(brief.sections.size() == 2);
    CHECK_EQ(brief.sections[0].name, "主线");
    CHECK_EQ(brief.sections[1].name, "社区");
    CHECK(brief.sections[0].items.size() == 5);
    CHECK(brief.sections[1].items.size() == 5);
    CHECK(brief.ItemCount() == 10);
    const auto& first = brief.sections[0].items[0];
    CHECK_EQ(first.title, "OpenAI 营收吃紧");
    CHECK_EQ(first.summary, "GPT-6.3 Astra 被推出来救场");
    CHECK(first.body.rfind("转述《华尔街日报》称", 0) == 0);
    CHECK(first.body.find("[X]") == std::string::npos);
    CHECK(first.sources.size() == 1);  // [X] [X] 去重
    CHECK_EQ(first.sources[0], "X");
    const auto& second = brief.sections[0].items[1];
    CHECK_EQ(second.title, "6.3 Astra 性价比");
    CHECK(second.summary.empty());
    CHECK(second.sources.size() == 2);
    CHECK_EQ(second.sources[0], "X");
    CHECK_EQ(second.sources[1], "NS");
    const auto& third = brief.sections[0].items[2];
    CHECK_EQ(third.title, "Muse 账号到处在送");
    CHECK(third.sources.size() == 2);  // [X] [LD] [LD] [LD]
    CHECK_EQ(third.sources[1], "LD");
    CHECK_EQ(brief.sections[0].items[3].title, "卡兹克开源 khazix-skills");
    CHECK_EQ(brief.sections[0].items[3].body, "共 7 个 Skill，Claude Code 和 Codex 能装。");
    // 没有冒号结构：整句是标题，句末句号去掉
    const auto& plain = brief.sections[1].items[0];
    CHECK_EQ(plain.title, "联发科 Wi-Fi 路由器曝出严重认证绕过漏洞，有这类设备的值得查一下");
    CHECK(plain.summary.empty());
    CHECK(plain.body.empty());
    CHECK_EQ(plain.sources[0], "LD");
    const auto& tool = brief.sections[1].items[4];
    CHECK_EQ(tool.title, "本地部署工具 all-uncensored-ai");
    CHECK_EQ(tool.body, "按显存自动挑模型、量化和上下文，并装好 Ollama。");
    // 存盘再读回，内容不变
    brief.id = 7;
    brief.received_at = 1765555555;
    const std::string json = MuseBriefToJson(brief);
    MuseBrief again;
    std::string error;
    CHECK(MuseBriefFromJson(json.c_str(), json.size(), false, again, error));
    CHECK(again.id == 7 && again.received_at == 1765555555 && again.from_text);
    CHECK(again.sections.size() == 2 && again.sections[1].items.size() == 5);
    CHECK_EQ(again.sections[0].items[0].body, first.body);
    CHECK_EQ(again.sections[0].items[2].sources[1], "LD");
}

static void TestTextRejects() {
    MuseBrief brief;
    CHECK(!MuseBriefFromText("提醒", "下午三点开会，别忘了带电脑。", brief));
    CHECK(!MuseBriefFromText("提醒", "【注意】下午三点开会。", brief));
    CHECK(!MuseBriefFromText("", "- 一\n- 二", brief));                       // 没有分栏
    CHECK(!MuseBriefFromText("", "【甲】\n- 只有一条", brief));               // 条目太少
    CHECK(!MuseBriefFromText("", "【甲】\n这一行不是条目\n- 一\n- 二", brief));
    CHECK(!MuseBriefFromText("", "【甲】\n【乙】\n- 一\n- 二", brief));       // 空分栏
    CHECK(MuseBriefFromText("晨报", "今日要点\n\n【甲】\n- 一：正文\n  续行\n- 二 [A][B]\n", brief));
    CHECK_EQ(brief.note, "今日要点");
    CHECK_EQ(brief.title, "晨报");
    CHECK(brief.issue.empty());
    CHECK_EQ(brief.sections[0].items[0].body, "正文\n续行");
    CHECK(brief.sections[0].items[1].sources.size() == 2);
    CHECK_EQ(brief.sections[0].items[1].title, "二");
    // 时间里的冒号不是标题分隔
    CHECK(MuseBriefFromText("", "【甲】\n- 会议改到 15:30 开始\n- 另一条", brief));
    CHECK_EQ(brief.sections[0].items[0].title, "会议改到 15:30 开始");
}

static void TestJsonLimits(const std::string& dir) {
    MuseBrief brief;
    std::string error;
    const std::string sample = ReadFile(dir + "/../sample_brief.json");
    CHECK(MuseBriefFromJson(sample.c_str(), sample.size(), true, brief, error));
    CHECK(brief.sections.size() == 3 && brief.ItemCount() == 12);
    CHECK_EQ(brief.issue, "12-12 23:58");
    CHECK_EQ(brief.sections[2].name, "福利");
    CHECK(brief.id == 0);

    const auto fails = [&](const std::string& json, const char* needle) {
        const bool ok = MuseBriefFromJson(json.c_str(), json.size(), true, brief, error);
        if (ok || error.find(needle) == std::string::npos) {
            std::printf("FAIL expected error containing [%s], got ok=%d [%s]\n", needle, ok, error.c_str());
            ++s_failed;
        }
    };
    fails("[]", "JSON object");
    fails("{\"sections\":[]}", "title is required");
    fails("{\"title\":\"t\"}", "sections is required");
    fails("{\"title\":\"t\",\"sections\":[{\"name\":\"a\",\"items\":[]}]}", "sections[0].items is required");
    fails("{\"title\":\"t\",\"sections\":[{\"name\":\"a\",\"items\":[{\"summary\":\"x\"}]}]}",
          "sections[0].items[0].title is required");
    fails("{\"title\":\"t\",\"sections\":[{\"name\":\"a\",\"items\":[{\"title\":3}]}]}", "title must be a string");
    fails("{\"title\":\"t\",\"sections\":[{\"name\":\"a\",\"items\":[{\"title\":\"x\",\"sources\":\"X\"}]}]}",
          "sources must be an array");
    std::string long_title(41, 'a');
    fails("{\"title\":\"t\",\"sections\":[{\"name\":\"a\",\"items\":[{\"title\":\"" + long_title + "\"}]}]}",
          "sections[0].items[0].title is too long (max 40");
    // 分栏、每栏条目、总条目、整包
    const auto make = [](int sections, int items, size_t body_bytes) {
        std::string json = "{\"title\":\"t\",\"sections\":[";
        for (int s = 0; s < sections; ++s) {
            json += s ? ",{\"name\":\"s\",\"items\":[" : "{\"name\":\"s\",\"items\":[";
            for (int i = 0; i < items; ++i) {
                json += i ? ",{\"title\":\"x\",\"body\":\"" : "{\"title\":\"x\",\"body\":\"";
                json += std::string(body_bytes, 'b') + "\"}";
            }
            json += "]}";
        }
        return json + "]}";
    };
    fails(make(9, 1, 0), "too many sections (9, max 8)");
    fails(make(1, 13, 0), "sections[0].items has too many entries (13, max 12");
    fails(make(4, 11, 0), "too many items in total (44, max 40)");
    fails(make(2, 2, 7000), "params too large");
    const std::string fits = make(8, 5, 100);
    CHECK(MuseBriefFromJson(fits.c_str(), fits.size(), true, brief, error));
    CHECK(brief.ItemCount() == 40);
    // 纯文本形式可还原
    const std::string text = MuseBriefToText(brief, 8192);
    CHECK(text.rfind("【s】\n- x", 0) == 0);
}

// 每个 ASCII 字符宽 1，其余宽 2 的等宽模型
static int Width(uint32_t cp) {
    return cp < 0x80 ? 1 : 2;
}

static std::vector<std::string> Break(const std::string& text, int max_width) {
    std::vector<std::string> out;
    for (const auto& line : TextFlowBreakLines(text.c_str(), text.size(), max_width, Width)) {
        out.push_back(text.substr(line.start, line.length));
    }
    return out;
}

static void TestTextFlow() {
    // 行首禁则：逗号跟着前一个字换行
    auto lines = Break("一二三四，五六七", 8);
    CHECK(lines.size() == 3);
    CHECK_EQ(lines[0], "一二三");
    CHECK_EQ(lines[1], "四，五六");
    CHECK_EQ(lines[2], "七");
    // 行尾禁则：起始括号和后一个字一起下去
    lines = Break("一二三（四五）六", 8);
    CHECK_EQ(lines[0], "一二三");
    CHECK_EQ(lines[1], "（四五）");
    // 连续收尾标点都跟着走
    lines = Break("一二三四。」五", 8);
    CHECK_EQ(lines[0], "一二三");
    CHECK_EQ(lines[1], "四。」五");
    // 英文单词不拆，换行处的空格不占位
    lines = Break("hello world foo", 11);
    CHECK(lines.size() == 2);
    CHECK_EQ(lines[0], "hello world");
    CHECK_EQ(lines[1], "foo");
    lines = Break("中文 GPT-6.3 中文", 9);
    CHECK_EQ(lines[0], "中文");
    CHECK_EQ(lines[1], "GPT-6.3");
    CHECK_EQ(lines[2], "中文");
    // 超长单词硬拆
    lines = Break("abcdefghij", 4);
    CHECK(lines.size() == 3);
    CHECK_EQ(lines[2], "ij");
    // 原文换行与空行保留
    lines = Break("一\n\n二", 8);
    CHECK(lines.size() == 3);
    CHECK(lines[1].empty());
    // 任何一行都不以禁则标点开头、都不超宽（除非单个单元本身超宽）
    const std::string body =
        "转述《华尔街日报》称，OpenAI 11 月企业营收比 Q4 目标低 42%，GitHub、Jane Street 等大客户在 6.2 Astra "
        "高级版上的花费比上一代少了约 95%。数字只是转述，没核实。有人借此盯 Hyperliquid 上 OAI 价格，等周日到周二的后续消息。";
    for (int width = 12; width <= 60; ++width) {
        std::string joined;
        for (const auto& line : TextFlowBreakLines(body.c_str(), body.size(), width, Width)) {
            const std::string text = body.substr(line.start, line.length);
            uint32_t cp = 0;
            text_flow_detail::Decode(text.c_str(), text.size(), 0, &cp);
            CHECK(!text.empty() && !text_flow_detail::NoLineStart(cp));
            int used = 0;
            uint32_t last = 0;
            for (size_t at = 0; at < text.size();) {
                at += text_flow_detail::Decode(text.c_str(), text.size(), at, &last);
                used += Width(last);
            }
            CHECK(used <= width);
            CHECK(!text_flow_detail::NoLineEnd(last));
            joined += text;
        }
        std::string expected;
        for (const char c : body) {
            if (c != ' ') {
                expected.push_back(c);
            }
        }
        std::string got;
        for (const char c : joined) {
            if (c != ' ') {
                got.push_back(c);
            }
        }
        CHECK(got == expected);  // 除空格外不丢字、不重复
    }
}

// 分页：每个条目恰好出现一次；同一列里的卡片不重叠、不超出列高（单条比列还高的除外）
static void CheckPages(const std::vector<std::vector<int>>& heights, int overhead, int item_gap, int card_gap,
                       int column_height, int columns, size_t expected_pages) {
    const auto pages = MuseBoardPaginate(heights, overhead, item_gap, card_gap, column_height, columns);
    if (expected_pages != 0) {
        CHECK(pages.size() == expected_pages);
    }
    std::vector<size_t> next(heights.size(), 0);
    for (const auto& page : pages) {
        std::vector<int> bottom(columns, 0);
        for (const auto& fragment : page) {
            CHECK(fragment.count > 0);
            CHECK(fragment.column >= 0 && fragment.column < columns);
            CHECK(static_cast<size_t>(fragment.first) == next[fragment.section]);  // 按顺序、不重复、不遗漏
            next[fragment.section] += fragment.count;
            CHECK(fragment.y >= bottom[fragment.column]);                          // 同列不重叠
            int height = overhead;
            for (int i = 0; i < fragment.count; ++i) {
                height += heights[fragment.section][fragment.first + i] + (i ? item_gap : 0);
            }
            CHECK(height == fragment.height);
            const bool oversized = fragment.count == 1 && fragment.y == 0;
            CHECK(oversized || fragment.y + fragment.height <= column_height);
            bottom[fragment.column] = fragment.y + fragment.height;
        }
    }
    for (size_t s = 0; s < heights.size(); ++s) {
        CHECK(next[s] == heights[s].size());
    }
}

static void TestPaginate() {
    // 一页放得下
    CheckPages({{30, 30, 30}, {30, 30}}, 50, 8, 10, 400, 1, 1);
    auto pages = MuseBoardPaginate({{30, 30, 30}, {30, 30}}, 50, 8, 10, 400, 1);
    CHECK(pages[0].size() == 2 && pages[0][1].y == pages[0][0].height + 10);
    // 第二张卡片放不进剩余空间但放得进一整页：整张挪到下一页，不腰斩
    pages = MuseBoardPaginate({{30, 30, 30}, {30, 30, 30}}, 50, 8, 10, 300, 1);
    CHECK(pages.size() == 2 && pages[0].size() == 1 && pages[1].size() == 1);
    CHECK(pages[1][0].first == 0 && pages[1][0].count == 3 && pages[1][0].y == 0);
    // 比一页还高的卡片：在条目之间断开，下一页续排
    pages = MuseBoardPaginate({{60, 60, 60, 60, 60, 60}}, 40, 10, 10, 250, 1);
    CHECK(pages.size() == 2 && pages[0][0].count == 3 && pages[1][0].first == 3 && pages[1][0].count == 3);
    CheckPages({{60, 60, 60, 60, 60, 60}}, 40, 10, 10, 250, 1, 2);
    // 横屏两栏：先填左栏再填右栏，再换页
    pages = MuseBoardPaginate({{30, 30, 30}, {30, 30, 30}, {30, 30, 30}}, 50, 8, 10, 300, 2);
    CHECK(pages.size() == 2 && pages[0].size() == 2 && pages[0][0].column == 0 && pages[0][1].column == 1);
    CHECK(pages[1][0].column == 0 && pages[1][0].section == 2);
    // 单条比一页还高也要前进
    CheckPages({{900, 30}, {30}}, 50, 8, 10, 300, 1, 0);
    // 分栏视图的用法：没有卡片开销，一个分栏
    CheckPages({{120, 90, 150, 80, 200, 60, 110}}, 0, 0, 0, 400, 2, 0);
    // 随机压力：各种尺寸组合都满足不变式
    unsigned seed = 12345;
    const auto random = [&seed](int low, int high) {
        seed = seed * 1103515245u + 12345u;
        return low + static_cast<int>((seed >> 16) % static_cast<unsigned>(high - low + 1));
    };
    for (int round = 0; round < 2000; ++round) {
        std::vector<std::vector<int>> heights(random(1, 8));
        for (auto& section : heights) {
            section.resize(random(1, 12));
            for (auto& height : section) {
                height = random(20, 140);
            }
        }
        CheckPages(heights, random(0, 80), random(0, 12), random(0, 20), random(150, 1100), random(1, 2), 0);
    }
    CHECK(MuseBoardPaginate({}, 50, 8, 10, 300, 1).size() == 1);  // 没有内容也有一页
}


// detail 字段：解析、上限、存盘往返；旧文件没有 detail 也能读
static void TestDetail(const std::string& dir) {
    MuseBrief brief;
    std::string error;
    const std::string sample = ReadFile(dir + "/../sample_brief.json");
    CHECK(MuseBriefFromJson(sample.c_str(), sample.size(), true, brief, error));
    for (const auto& section : brief.sections) {
        for (const auto& item : section.items) {
            CHECK(!item.detail.empty());
            CHECK(MuseUtf8Chars(item.detail) <= kMuseBriefItemDetailMaxChars);
        }
    }
    // 存盘再读回，detail 不变
    brief.id = 3;
    const std::string json = MuseBriefToJson(brief);
    CHECK(json.find("\"detail\":") != std::string::npos);
    MuseBrief again;
    CHECK(MuseBriefFromJson(json.c_str(), json.size(), false, again, error));
    CHECK_EQ(again.sections[1].items[0].detail, brief.sections[1].items[0].detail);
    // 旧文件：没有 detail 字段
    const std::string legacy =
        "{\"version\":1,\"id\":5,\"time\":1765555555,\"title\":\"t\",\"sections\":[{\"name\":\"a\",\"items\":"
        "[{\"title\":\"x\",\"summary\":\"y\",\"body\":\"z\"}]}]}";
    CHECK(MuseBriefFromJson(legacy.c_str(), legacy.size(), false, again, error));
    CHECK(again.sections[0].items[0].detail.empty());
    CHECK(MuseBriefToJson(again).find("detail") == std::string::npos);  // 空的不写
    // 上限：detail 60 个字符为硬上限；summary 放宽到 60
    const auto item_json = [](const std::string& fields) {
        return "{\"title\":\"t\",\"sections\":[{\"name\":\"a\",\"items\":[{\"title\":\"x\"," + fields + "}]}]}";
    };
    std::string text60, text61;
    for (int i = 0; i < 60; ++i) {
        text60 += "\xE5\xAD\x97";  // 字
    }
    text61 = text60 + "a";
    std::string ok = item_json("\"detail\":\"" + text60 + "\",\"summary\":\"" + text60 + "\"");
    CHECK(MuseBriefFromJson(ok.c_str(), ok.size(), true, brief, error));
    CHECK(MuseUtf8Chars(brief.sections[0].items[0].detail) == 60);
    std::string bad = item_json("\"detail\":\"" + text61 + "\"");
    CHECK(!MuseBriefFromJson(bad.c_str(), bad.size(), true, brief, error));
    CHECK(error.find("sections[0].items[0].detail is too long (max 60") != std::string::npos);
    bad = item_json("\"summary\":\"" + text61 + "\"");
    CHECK(!MuseBriefFromJson(bad.c_str(), bad.size(), true, brief, error));
    CHECK(error.find("summary is too long (max 60") != std::string::npos);
    bad = item_json("\"detail\":3");
    CHECK(!MuseBriefFromJson(bad.c_str(), bad.size(), true, brief, error));
    CHECK(error.find("detail must be a string") != std::string::npos);
    // detail 是单行：换行变空格
    ok = item_json("\"detail\":\"\\u7b2c\\u4e00\\u53e5\\n\\u7b2c\\u4e8c\\u53e5\"");
    CHECK(MuseBriefFromJson(ok.c_str(), ok.size(), true, brief, error));
    CHECK_EQ(brief.sections[0].items[0].detail, "第一句 第二句");
    // 读回文件不按字数拒绝（strict=false）
    bad = item_json("\"detail\":\"" + text61 + "\"");
    CHECK(MuseBriefFromJson(bad.c_str(), bad.size(), false, brief, error));
}

// 桌面简报的编排：条目顺序、分页均衡、头条与次要条目的取值
static void TestDesk(const std::string& dir) {
    MuseBrief brief;
    std::string error;
    const std::string sample = ReadFile(dir + "/../sample_brief.json");
    CHECK(MuseBriefFromJson(sample.c_str(), sample.size(), true, brief, error));
    const auto order = MuseDeskOrder(brief);
    CHECK(order.size() == 12);
    // 先各分栏第一条：主线、社区、福利
    CHECK(order[0].section == 0 && order[0].item == 0);
    CHECK(order[1].section == 1 && order[1].item == 0);
    CHECK(order[2].section == 2 && order[2].item == 0);
    // 再其余按原序：主线 1..4、社区 1..4、福利 1
    CHECK(order[3].section == 0 && order[3].item == 1);
    CHECK(order[7].section == 1 && order[7].item == 1);
    CHECK(order[11].section == 2 && order[11].item == 1);
    // 与原型一致：12 条 → 3 页 × 4 条，第 2 页头条是「Muse 账号到处在送」，第 3 页头条是「Google Flow…」
    MuseDeskPaging paging = MuseDeskPaginate(order.size());
    CHECK(paging.pages == 3 && paging.per_page == 4);
    const auto& hero2 = brief.sections[order[4].section].items[order[4].item];
    CHECK_EQ(hero2.title, "Muse 账号到处在送");
    const auto& hero3 = brief.sections[order[8].section].items[order[8].item];
    CHECK_EQ(hero3.title, "Google Flow 生图不扣积分");
    // 分页均衡与边界
    const auto pages = [](size_t total, int p, int per) {
        const MuseDeskPaging got = MuseDeskPaginate(total);
        if (got.pages != p || got.per_page != per) {
            std::printf("FAIL paginate(%u) = %d x %d, want %d x %d\n", static_cast<unsigned>(total), got.pages,
                        got.per_page, p, per);
            ++s_failed;
        }
    };
    pages(0, 1, 0);
    pages(1, 1, 1);
    pages(5, 1, 5);
    pages(6, 2, 3);
    pages(7, 2, 4);
    pages(11, 3, 4);
    pages(16, 4, 4);
    pages(40, 8, 5);
    for (size_t total = 1; total <= 40; ++total) {
        const MuseDeskPaging got = MuseDeskPaginate(total);
        CHECK(got.per_page >= 1 && got.per_page <= 5);
        CHECK(static_cast<size_t>(got.pages * got.per_page) >= total);
        CHECK(static_cast<size_t>((got.pages - 1) * got.per_page) < total);  // 末页不空
    }
    // 头条大标题
    CHECK_EQ(MuseDeskHeroTitle(brief.sections[0].items[0]), "OpenAI 营收吃紧，GPT-6.3 Astra 被推出来救场");
    MuseBriefItem bare;
    bare.title = "只有标题";
    CHECK_EQ(MuseDeskHeroTitle(bare), "只有标题");
    // 头条正文：优先在句末截断（与原型 body_of 一致）
    const std::string body = MuseDeskHeroBody(brief.sections[0].items[0], 72);
    // 72 字内没有句末：在词边界截断，不切断「Astra」，也不把「6.2」拆开
    CHECK_EQ(body, "转述《华尔街日报》称，OpenAI 11 月企业营收比 Q4 目标低 42%，GitHub、Jane Street 等大客户在 6.2…");
    CHECK_EQ(MuseDeskHeroBody(brief.sections[0].items[0], 96),
             "转述《华尔街日报》称，OpenAI 11 月企业营收比 Q4 目标低 42%，GitHub、Jane Street 等大客户在 6.2 Astra 高级版上的花费比上一代少了约 95%。");
    MuseBriefItem sentences;
    sentences.body = "第一句话说完了。第二句话也很长很长很长很长很长很长很长很长。";
    CHECK_EQ(MuseDeskHeroBody(sentences, 12), "第一句话说完了。");
    sentences.body = "短。后面是一句很长很长很长很长很长很长很长很长的话，";
    CHECK_EQ(MuseDeskHeroBody(sentences, 12), "短。后面是一句很长很长很…");  // 句末太靠前：硬截
    sentences.body = "第一句结束！第二句问号？第三句还要继续写很长很长很长很长很长";
    CHECK_EQ(MuseDeskHeroBody(sentences, 14), "第一句结束！第二句问号？");  // 感叹号、问号也算句末
    sentences.body = "The quick brown fox jumps over the lazy dog again and again";
    CHECK_EQ(MuseDeskHeroBody(sentences, 22), "The quick brown fox…");  // 不切断 jumps
    sentences.body = "Version 6.2 is out. Then more text follows here for a while";
    CHECK_EQ(MuseDeskHeroBody(sentences, 30), "Version 6.2 is out.");  // 半角句点后跟空格才算句末，6.2 不算
    sentences.body = "Supercalifragilisticexpialidocious";
    CHECK_EQ(MuseDeskHeroBody(sentences, 10), "Supercalif…");  // 一个词就超预算：只好按字符截
    CHECK(MuseSentenceEnds("甲。乙」丙") == (std::vector<size_t>{6}));  // 「乙」后的」不跟在句末后，不算
    CHECK(MuseSentenceEnds("他说「好。」然后") == (std::vector<size_t>{std::string("他说「好。」").size()}));
    CHECK_EQ(MuseClipAtWord("在 6.2 Astra 上", std::string("在 6.2 Ast").size()), "在 6.2…");
    sentences.body.clear();
    sentences.detail = "没有正文时用说明。";
    CHECK_EQ(MuseDeskHeroBody(sentences, 40), "没有正文时用说明。");
    // 次要条目的说明：detail 优先；否则按原型 detail_of 的规则
    CHECK_EQ(MuseDeskDetail(brief.sections[1].items[1]), brief.sections[1].items[1].detail);
    MuseBriefItem item;
    item.title = "联发科路由器认证绕过漏洞";
    item.summary = "有这类设备的值得查一下";
    item.body = "联发科 Wi-Fi 路由器曝出严重认证绕过漏洞，有这类设备的值得查一下。";
    CHECK_EQ(MuseDeskDetail(item), item.body);  // 一句话不足 16 字：用正文
    item.title = "6.3 Astra 性价比";
    item.summary = "智能指数只低 1 分，成本低 4 倍再多几个字";
    item.body = "Artificial Analysis 称其智能指数比 Fable 5.2 只低约 1 分。";
    CHECK_EQ(MuseDeskDetail(item), item.summary + "。" + item.body);
    item.body.clear();
    CHECK_EQ(MuseDeskDetail(item), item.summary);
}

// 农历：与公开的春节、中秋日期及闰月核对
static void TestLunar() {
    struct Case {
        int y, m, d;
        const char* expect;
    };
    const Case cases[] = {
        {2000, 2, 5, "正月初一"},  {2001, 1, 24, "正月初一"}, {2010, 2, 14, "正月初一"}, {2015, 2, 19, "正月初一"},
        {2020, 1, 25, "正月初一"}, {2021, 2, 12, "正月初一"}, {2022, 2, 1, "正月初一"},  {2023, 1, 22, "正月初一"},
        {2024, 2, 10, "正月初一"}, {2025, 1, 29, "正月初一"}, {2026, 2, 17, "正月初一"}, {2027, 2, 6, "正月初一"},
        {2028, 1, 26, "正月初一"}, {2030, 2, 3, "正月初一"},  {2023, 9, 29, "八月十五"},  {2024, 9, 17, "八月十五"},
        {2025, 10, 6, "八月十五"}, {2020, 5, 23, "闰四月初一"}, {2023, 3, 22, "闰二月初一"}, {2025, 7, 25, "闰六月初一"},
        {2024, 12, 31, "腊月初一"}, {2025, 1, 28, "腊月廿九"},  {2026, 2, 16, "腊月廿九"},  {2026, 12, 13, "冬月初五"},
        {2024, 2, 9, "腊月三十"},  {2026, 3, 3, "正月十五"},
    };
    for (const auto& c : cases) {
        char text[32];
        const bool ok = LunarFormatDate(c.y, c.m, c.d, text, sizeof(text));
        if (!ok || std::strcmp(text, c.expect) != 0) {
            std::printf("FAIL lunar %04d-%02d-%02d = [%s], want [%s]\n", c.y, c.m, c.d, ok ? text : "(fail)", c.expect);
            ++s_failed;
        }
    }
    char text[32];
    CHECK(!LunarFormatDate(1899, 12, 31, text, sizeof(text)));
    CHECK(!LunarFormatDate(2100, 6, 1, text, sizeof(text)));
    CHECK(!LunarFormatDate(2026, 2, 30, text, sizeof(text)));
}

// Open-Meteo：响应解析、WMO 天气码映射、请求地址
static void TestOpenMeteo() {
    const std::string body =
        "{\"latitude\":31.25,\"longitude\":121.5,\"timezone\":\"Asia/Shanghai\",\"current_units\":{},"
        "\"current\":{\"time\":\"2026-12-13T09:00\",\"interval\":900,\"temperature_2m\":7.6,\"weather_code\":45,"
        "\"relative_humidity_2m\":88},\"daily\":{\"time\":[\"2026-12-13\"],\"temperature_2m_max\":[11.2],"
        "\"temperature_2m_min\":[4.4]}}";
    OpenMeteoNow now;
    CHECK(OpenMeteoParse(body.c_str(), body.size(), now));
    CHECK(now.temp == 8 && now.code == 45 && now.humidity == 88);
    CHECK(now.has_range && now.temp_max == 11 && now.temp_min == 4);
    CHECK_EQ(OpenMeteoPhenomCode(45), "18");   // 雾
    CHECK_EQ(OpenMeteoPhenomCode(0), "00");    // 晴
    CHECK_EQ(OpenMeteoPhenomCode(2), "01");    // 多云
    CHECK_EQ(OpenMeteoPhenomCode(3), "02");    // 阴
    CHECK_EQ(OpenMeteoPhenomCode(61), "07");   // 小雨
    CHECK_EQ(OpenMeteoPhenomCode(63), "08");   // 中雨
    CHECK_EQ(OpenMeteoPhenomCode(65), "09");   // 大雨
    CHECK_EQ(OpenMeteoPhenomCode(95), "04");   // 雷阵雨
    CHECK_EQ(OpenMeteoPhenomCode(73), "15");   // 中雪
    CHECK(OpenMeteoPhenomCode(42) == nullptr);
    CHECK(!OpenMeteoParse("{\"error\":true,\"reason\":\"bad\"}", 31, now));
    CHECK(!OpenMeteoParse("{\"current\":{\"temperature_2m\":\"x\"}}", 37, now));
    CHECK(!OpenMeteoParse("not json", 8, now));
    const std::string neg = "{\"current\":{\"temperature_2m\":-0.6,\"weather_code\":71}}";
    CHECK(OpenMeteoParse(neg.c_str(), neg.size(), now));
    CHECK(now.temp == -1 && !now.has_range && now.humidity < 0);
    char url[256];
    CHECK(OpenMeteoBuildUrl(31.2304, 121.4737, url, sizeof(url)));
    CHECK_EQ(url,
             "https://api.open-meteo.com/v1/forecast?latitude=31.2304&longitude=121.4737"
             "&current=temperature_2m,weather_code,relative_humidity_2m"
             "&daily=temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=1");
    CHECK(!OpenMeteoBuildUrl(91, 0, url, sizeof(url)));
    // 位置文本：「城市,纬度,经度」（也接受全角逗号）
    WeatherLocationText loc;
    CHECK(WeatherParseLocationLine("上海,31.2304,121.4737\n", loc));
    CHECK_EQ(loc.city, "上海");
    CHECK(loc.latitude > 31.23 && loc.latitude < 31.231 && loc.longitude > 121.47 && loc.longitude < 121.48);
    CHECK(WeatherParseLocationLine("\xEF\xBB\xBF" "London\xEF\xBC\x8C" "51.5072\xEF\xBC\x8C" "-0.1276", loc));
    CHECK_EQ(loc.city, "London");
    CHECK(loc.longitude < 0);
    CHECK(!WeatherParseLocationLine("上海,131,121", loc));
    CHECK(!WeatherParseLocationLine("上海,31.2", loc));
    CHECK(!WeatherParseLocationLine(",31,121", loc));
}


// 地理编码：夹具是 2026-12-13 用 curl 取的真实响应（language=zh&count=8）
static void TestGeocode(const std::string& dir) {
    std::vector<OpenMeteoPlace> places;
    const std::string shanghai = ReadFile(dir + "/geo_shanghai.json");
    CHECK(!shanghai.empty());
    CHECK(OpenMeteoParseGeocode(shanghai.c_str(), shanghai.size(), places));
    CHECK(places.size() == 7);
    if (!places.empty()) {
        CHECK_EQ(places[0].name, "上海");
        CHECK_EQ(places[0].admin1, "上海市");
        CHECK_EQ(places[0].country, "中国");
        CHECK(places[0].latitude > 31.22 && places[0].latitude < 31.23);
        CHECK(places[0].longitude > 121.45 && places[0].longitude < 121.46);
        CHECK_EQ(places[1].admin1, "浙江");
        CHECK_EQ(places[1].admin2, "绍兴市");
        CHECK(places[6].admin2.empty());  // 有的候选没有 admin2
    }
    const std::string london = ReadFile(dir + "/geo_london.json");
    CHECK(OpenMeteoParseGeocode(london.c_str(), london.size(), places));
    CHECK(places.size() == 8);
    if (places.size() == 8) {
        CHECK_EQ(places[0].name, "倫敦");  // 服务端给的就是繁体
        CHECK_EQ(places[0].country, "英国");
        CHECK(places[0].longitude < 0);
        CHECK_EQ(places[1].country, "加拿大");
        CHECK_EQ(places[2].name, "London");
    }
    const std::string chengdu = ReadFile(dir + "/geo_chengdu.json");
    CHECK(OpenMeteoParseGeocode(chengdu.c_str(), chengdu.size(), places));
    CHECK(places.size() == 8);
    if (!places.empty()) {
        CHECK_EQ(places[0].name, "成都");
        CHECK_EQ(places[0].admin1, "四川");
        CHECK(places[0].latitude > 30.6 && places[0].latitude < 30.7);
        CHECK_EQ(places[1].name, "Chengdu");
        CHECK_EQ(places[1].admin1, "江西");
    }
    // 没有匹配：服务端不带 results
    const std::string none = ReadFile(dir + "/geo_none.json");
    CHECK(OpenMeteoParseGeocode(none.c_str(), none.size(), places));
    CHECK(places.empty());
    // 服务端报错、格式不对
    const std::string error = "{\"error\":true,\"reason\":\"No value found\"}";
    CHECK(!OpenMeteoParseGeocode(error.c_str(), error.size(), places));
    CHECK(!OpenMeteoParseGeocode("not json", 8, places));
    CHECK(!OpenMeteoParseGeocode("{\"results\":{}}", 14, places));
    // 越界经纬度、没有名字的候选跳过；超过 8 条只取 8 条
    const std::string odd =
        "{\"results\":[{\"name\":\"甲\",\"latitude\":95,\"longitude\":1},{\"latitude\":1,\"longitude\":1},"
        "{\"name\":\"乙\",\"latitude\":\"x\",\"longitude\":1},{\"name\":\"丙\",\"latitude\":1.5,\"longitude\":2.5}]}";
    CHECK(OpenMeteoParseGeocode(odd.c_str(), odd.size(), places));
    CHECK(places.size() == 1 && places[0].name == "丙" && places[0].admin1.empty());
    std::string many = "{\"results\":[";
    for (int i = 0; i < 12; ++i) {
        many += std::string(i ? "," : "") + "{\"name\":\"x\",\"latitude\":1,\"longitude\":1}";
    }
    many += "]}";
    CHECK(OpenMeteoParseGeocode(many.c_str(), many.size(), places));
    CHECK(places.size() == kOpenMeteoGeocodeMax);

    // 请求地址：URL 编码、去首尾空白、语言
    char url[512];
    CHECK(OpenMeteoBuildGeocodeUrl(" 上海 ", "zh", url, sizeof(url)));
    CHECK_EQ(url, "https://geocoding-api.open-meteo.com/v1/search?name=%E4%B8%8A%E6%B5%B7&count=8&language=zh"
                  "&format=json");
    CHECK(OpenMeteoBuildGeocodeUrl("New York", "en", url, sizeof(url)));
    CHECK_EQ(url, "https://geocoding-api.open-meteo.com/v1/search?name=New%20York&count=8&language=en&format=json");
    CHECK(OpenMeteoBuildGeocodeUrl("a&b=c", nullptr, url, sizeof(url)));
    CHECK(std::strstr(url, "name=a%26b%3Dc&") != nullptr && std::strstr(url, "language=en") != nullptr);
    CHECK(!OpenMeteoBuildGeocodeUrl("   ", "zh", url, sizeof(url)));
    CHECK(!OpenMeteoBuildGeocodeUrl(std::string(97, 'a').c_str(), "zh", url, sizeof(url)));
    CHECK(!OpenMeteoBuildGeocodeUrl("上海", "zh", url, 40));

    // 存储用的城市名：去引号与控制字符，超过 24 个字符截断（不截半个汉字）
    CHECK_EQ(WeatherCityName(" 上海 "), "上海");
    CHECK_EQ(WeatherCityName("A\"B\\C\nD"), "ABCD");
    const std::string long_zh = "一二三四五六七八九十一二三四五六七八九十一二三四五六";  // 26 个字
    CHECK_EQ(WeatherCityName(long_zh), "一二三四五六七八九十一二三四五六七八九十一二三四");
    CHECK(WeatherLocationValid(WeatherCityName(long_zh), 1, 1));
    CHECK(WeatherCityName("\"\"").empty());
}

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : ".";
    TestRealSample(dir);
    TestTextRejects();
    TestJsonLimits(dir);
    TestDetail(dir);
    TestDesk(dir);
    TestLunar();
    TestOpenMeteo();
    TestGeocode(dir);
    TestTextFlow();
    TestPaginate();
    std::printf(s_failed ? "%d check(s) failed\n" : "all checks passed\n", s_failed);
    return s_failed ? 1 : 0;
}
