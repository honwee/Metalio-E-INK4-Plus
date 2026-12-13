#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <lvgl.h>
#include "ui/common/widgets/text_flow_core.h"

// 听记详情与逐字稿共用的「分页文档」：一串块（标题、正文、列表项、行动项……）先按字体实际宽度做禁则断行
// （text_flow），再按可用高度整页切分；翻页只重建当前页的标签，不重新断行。须在 UI 任务使用。

enum class MinutesBlockKind : uint8_t {
    Title,     // 大标题
    Meta,      // 小字说明（时间、发言人、发言人 · 时间戳）
    Section,   // 分节标题（上方一条细线）
    Heading,   // 摘要里的小标题
    Text,      // 正文段落
    Bullet,    // 列表项（左侧圆点）
    Todo,      // 行动项（左侧方框，完成的打勾；sub 为「负责人 · 截止」）
    Notice,    // 居中的提示（加载中、出错）
};

struct MinutesBlock {
    MinutesBlockKind kind = MinutesBlockKind::Text;
    std::string text;
    std::string sub;      // 仅 Todo
    bool done = false;    // 仅 Todo
    int anchor = -1;      // 目录锚点；-1 = 无
};

class MinutesDoc {
public:
    void Clear();
    void Add(MinutesBlockKind kind, std::string text, int anchor = -1);
    void AddTodo(std::string text, std::string sub, bool done, int anchor = -1);
    bool Empty() const { return blocks_.empty(); }

    /** @brief 按宽高断行并分页；宽高未变且内容未变时直接返回。 */
    void Layout(lv_coord_t width, lv_coord_t height);

    int PageCount() const { return page_starts_.empty() ? 1 : static_cast<int>(page_starts_.size()); }

    /** @brief 锚点所在页；没有该锚点返回 -1。 */
    int AnchorPage(int anchor) const;

    /** @brief 在 parent 的 (x, y) 处画第 page 页（从 0 开始）。 */
    void Render(lv_obj_t* parent, int page, lv_coord_t x, lv_coord_t y) const;

private:
    struct Line {
        uint32_t block = 0;
        uint32_t start = 0;
        uint32_t length = 0;
        lv_coord_t height = 0;  // 行高（含行距）
        bool sub = false;       // 来自 sub 文本
        bool first = false;     // 块的第一行
    };

    const lv_font_t* FontOf(const MinutesBlock& block, bool sub) const;
    lv_coord_t IndentOf(const MinutesBlock& block) const;
    lv_coord_t GapOf(const MinutesBlock& block) const;

    std::vector<MinutesBlock> blocks_;
    std::vector<Line> lines_;
    std::vector<uint32_t> page_starts_;  // 每页第一行在 lines_ 里的下标
    lv_coord_t width_ = 0;
    lv_coord_t height_ = 0;
    bool dirty_ = true;
};
