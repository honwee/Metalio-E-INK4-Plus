#pragma once
#include <cstddef>
#include <vector>

/**
 * 简报看板的分页（不依赖 LVGL，可在主机上单测）：把若干分栏的条目按列、按页排开。
 *
 * 规则：
 *   - 条目是最小单位，不拆；
 *   - 整张卡片能放进一列、但放不进当前列剩余空间时，先换列（卡片不被腰斩）；
 *   - 比一列还高的卡片在条目之间断开，下一列（或下一页）接着排；
 *   - 每个条目恰好出现一次，页与页之间没有重复内容。
 */

struct MuseBoardFragment {
    int section = 0;  // 分栏下标（传入的 heights 的下标）
    int first = 0;    // 这一段的第一条；大于 0 表示是上一段的续排
    int count = 0;
    int column = 0;
    int y = 0;        // 在列里的纵向位置
    int height = 0;
};

using MuseBoardPage = std::vector<MuseBoardFragment>;

/**
 * @param heights 各分栏里每个条目的高度
 * @param overhead 一段卡片除条目外的固定高度（标题栏、边框、内边距）
 * @param item_gap 条目之间的间距
 * @param card_gap 卡片之间的间距
 * @return 至少一页
 */
inline std::vector<MuseBoardPage> MuseBoardPaginate(const std::vector<std::vector<int>>& heights, int overhead,
                                                    int item_gap, int card_gap, int column_height, int columns) {
    std::vector<MuseBoardPage> pages(1);
    int column = 0;
    int y = 0;
    const auto next_column = [&] {
        y = 0;
        if (++column >= columns) {
            column = 0;
            pages.emplace_back();
        }
    };
    for (size_t section = 0; section < heights.size(); ++section) {
        const auto& items = heights[section];
        int full = overhead;
        for (size_t i = 0; i < items.size(); ++i) {
            full += items[i] + (i ? item_gap : 0);
        }
        if (y > 0 && y + card_gap + full > column_height && full <= column_height) {
            next_column();
        }
        size_t next = 0;
        while (next < items.size()) {
            const int top = y > 0 ? y + card_gap : 0;
            if (y > 0 && top + overhead + items[next] > column_height) {
                next_column();
                continue;
            }
            MuseBoardFragment fragment;
            fragment.section = static_cast<int>(section);
            fragment.first = static_cast<int>(next);
            fragment.column = column;
            fragment.y = top;
            fragment.height = overhead;
            // 列首的第一条无论多高都放（极端情况下由列裁掉尾部），保证总能前进
            while (next < items.size() &&
                   (fragment.count == 0 || top + fragment.height + item_gap + items[next] <= column_height)) {
                fragment.height += items[next] + (fragment.count ? item_gap : 0);
                ++fragment.count;
                ++next;
            }
            pages.back().push_back(fragment);
            y = top + fragment.height;
            if (next < items.size()) {
                next_column();
            }
        }
    }
    if (pages.size() > 1 && pages.back().empty()) {
        pages.pop_back();
    }
    return pages;
}
