// 主机单测：简报的纯文本回退解析、ink.brief 参数校验、禁则断行、看板分页。
// 运行：tools/muse/host_test/run.sh
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include "business/muse/muse_brief.h"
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

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : ".";
    TestRealSample(dir);
    TestTextRejects();
    TestJsonLimits(dir);
    TestTextFlow();
    TestPaginate();
    std::printf(s_failed ? "%d check(s) failed\n" : "all checks passed\n", s_failed);
    return s_failed ? 1 : 0;
}
