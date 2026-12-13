#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <lvgl.h>
#include "ui/common/widgets/text_flow_core.h"

// 听记详情与逐字稿共用的「分页文档」：一串块（分节标题、正文、列表项、行动项……）先按字体实际宽度做禁则断行
// （text_flow），再按可用高度整页切分；翻页只重建当前页的标签，不重新断行。
// 块可以归入「卡片」（柔和纸感：2px 圆角线框）：同一卡片的连续块画在一个框里，卡片跨页时每页各画一段框。
// 须在 UI 任务使用。

enum class MinutesBlockKind : uint8_t {
    Section,   // 卡片标题（左侧线条小图标 + 粗体）
    Heading,   // 小标题 / 逐字稿的「发言人 · 时间戳」（粗体）
    Text,      // 正文段落
    Bullet,    // 列表项（左侧圆点）
    Todo,      // 行动项（左侧方框，完成的打勾；sub 为「负责人 · 截止」）
    Meta,      // 小字说明
    Notice,    // 居中的提示（加载中、出错）
};

// 分节标题的线条图标（字体里没有对应图形，用矩形与线段画）
enum class MinutesIcon : uint8_t { None, Summary, Points, Todo, Keywords };

struct MinutesBlock {
    MinutesBlockKind kind = MinutesBlockKind::Text;
    std::string text;
    std::string sub;      // 仅 Todo
    bool done = false;    // 仅 Todo
    MinutesIcon icon = MinutesIcon::None;  // 仅 Section
    int anchor = -1;      // 目录锚点；-1 = 无
    int card = -1;        // 所属卡片；-1 = 不在卡片里
};

class MinutesDoc {
public:
    void Clear();
    /** @brief 之后加入的块归入第 card 张卡片（-1 = 不在卡片里）。 */
    void SetCard(int card) { card_ = card; }
    void Add(MinutesBlockKind kind, std::string text, int anchor = -1);
    void AddSection(std::string text, MinutesIcon icon, int anchor = -1);
    void AddTodo(std::string text, std::string sub, bool done);
    bool Empty() const { return blocks_.empty(); }

    /** @brief 按宽高断行并分页；宽高未变且内容未变时直接返回。 */
    void Layout(lv_coord_t width, lv_coord_t height);

    int PageCount() const { return page_starts_.empty() ? 1 : static_cast<int>(page_starts_.size()); }

    /** @brief 锚点所在页；没有该锚点返回 -1。 */
    int AnchorPage(int anchor) const;

    /** @brief 在 parent 的 (x, y) 处画第 page 页（从 0 开始）。 */
    void Render(lv_obj_t* parent, int page, lv_coord_t x, lv_coord_t y) const;

    /** @brief 画分节图标（列表刊头等处也可用）：size 见方，线宽 2px。 */
    static void DrawIcon(lv_obj_t* parent, MinutesIcon icon, lv_coord_t x, lv_coord_t y, lv_coord_t size);

private:
    struct Line {
        uint32_t block = 0;
        uint32_t start = 0;
        uint32_t length = 0;
        lv_coord_t height = 0;  // 行高（含行距）
        bool sub = false;       // 来自 sub 文本
        bool first = false;     // 块的第一行
    };

    // 排版游标：分页与绘制共用同一套间距规则，保证两边一致
    struct Cursor {
        lv_coord_t y = 0;
        int open_card = -1;
    };
    lv_coord_t Advance(const Cursor& cursor, size_t index, lv_coord_t* card_top) const;

    const lv_font_t* FontOf(const MinutesBlock& block, bool sub) const;
    lv_coord_t IndentOf(const MinutesBlock& block) const;
    lv_coord_t GapOf(const MinutesBlock& block) const;

    std::vector<MinutesBlock> blocks_;
    std::vector<Line> lines_;
    std::vector<uint32_t> page_starts_;  // 每页第一行在 lines_ 里的下标
    lv_coord_t width_ = 0;
    lv_coord_t height_ = 0;
    int card_ = -1;
    bool dirty_ = true;
};
