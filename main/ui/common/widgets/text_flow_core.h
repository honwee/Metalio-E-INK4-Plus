#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

/**
 * 中英文混排的断行核心（不依赖 LVGL，可在主机上单测）。
 *
 * LVGL 自带的换行只认 LV_TXT_BREAK_CHARS 里的 ASCII 断点，中文逐字断行时不看标点，
 * 于是「，。」会落到行首。这里先按禁则把文本切成行，界面再把各行用 '\n' 拼给标签，
 * 标签宽度取内容宽度（不再二次换行）。规则：
 *   - 行首禁则：，。、；：？！）」』》】等收尾标点不出现在行首（跟在前一个字后面一起换行）；
 *   - 行尾禁则：（「『《【等起始标点不留在行尾（和后一个字一起换到下一行）；
 *   - 英文单词、数字串不拆开（单个单词比一行还宽时才按字符硬拆）；
 *   - 换行处的空格不占位；原文的 '\n' 强制换行，空行保留。
 */

struct TextFlowLine {
    uint32_t start = 0;   // 行首的字节偏移
    uint32_t length = 0;  // 字节数，不含行尾空格与换行
};

namespace text_flow_detail {

inline size_t Decode(const char* text, size_t length, size_t at, uint32_t* cp) {
    const auto byte = [&](size_t i) { return static_cast<unsigned char>(text[i]); };
    const unsigned char c = byte(at);
    size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xe ? 3 : (c >> 3) == 0x1e ? 4 : 1;
    if (at + n > length) {
        n = 1;
    }
    for (size_t i = 1; i < n; ++i) {
        if ((byte(at + i) & 0xc0) != 0x80) {
            n = 1;
            break;
        }
    }
    switch (n) {
        case 2:
            *cp = ((c & 0x1fu) << 6) | (byte(at + 1) & 0x3fu);
            break;
        case 3:
            *cp = ((c & 0x0fu) << 12) | ((byte(at + 1) & 0x3fu) << 6) | (byte(at + 2) & 0x3fu);
            break;
        case 4:
            *cp = ((c & 0x07u) << 18) | ((byte(at + 1) & 0x3fu) << 12) | ((byte(at + 2) & 0x3fu) << 6) |
                  (byte(at + 3) & 0x3fu);
            break;
        default:
            *cp = c;
            break;
    }
    return n;
}

// 不能出现在行首的字符
inline bool NoLineStart(uint32_t cp) {
    switch (cp) {
        case ',': case '.': case ';': case ':': case '?': case '!': case ')': case ']': case '}': case '%':
        case 0x00B7:  // ·
        case 0x2014:  // —
        case 0x2019:  // ’
        case 0x201D:  // ”
        case 0x2026:  // …
        case 0x3001:  // 、
        case 0x3002:  // 。
        case 0x3009:  // 〉
        case 0x300B:  // 》
        case 0x300D:  // 」
        case 0x300F:  // 』
        case 0x3011:  // 】
        case 0x3015:  // 〕
        case 0x3017:  // 〗
        case 0xFF01:  // ！
        case 0xFF05:  // ％
        case 0xFF09:  // ）
        case 0xFF0C:  // ，
        case 0xFF0E:  // ．
        case 0xFF1A:  // ：
        case 0xFF1B:  // ；
        case 0xFF1F:  // ？
        case 0xFF3D:  // ］
        case 0xFF5D:  // ｝
        case 0xFF5E:  // ～
            return true;
        default:
            return false;
    }
}

// 不能留在行尾的字符
inline bool NoLineEnd(uint32_t cp) {
    switch (cp) {
        case '(': case '[': case '{':
        case 0x2018:  // ‘
        case 0x201C:  // “
        case 0x3008:  // 〈
        case 0x300A:  // 《
        case 0x300C:  // 「
        case 0x300E:  // 『
        case 0x3010:  // 【
        case 0x3014:  // 〔
        case 0x3016:  // 〖
        case 0xFF08:  // （
        case 0xFF3B:  // ［
        case 0xFF5B:  // ｛
            return true;
        default:
            return false;
    }
}

// 逐字可断的字符（中日韩文字与全角符号）；其余非空格字符连成单词
inline bool BreaksPerChar(uint32_t cp) {
    return cp >= 0x2E80;
}

}  // namespace text_flow_detail

/**
 * @brief 按最大行宽把文本切成行。
 * @param width 可调用对象 int(uint32_t codepoint)，返回该字符的前进宽度（像素）
 */
template <typename WidthFn>
std::vector<TextFlowLine> TextFlowBreakLines(const char* text, size_t length, int max_width, WidthFn width) {
    using namespace text_flow_detail;
    std::vector<TextFlowLine> lines;
    if (text == nullptr) {
        return lines;
    }
    if (max_width < 1) {
        max_width = 1;
    }
    size_t line_start = 0;  // 当前行的起点
    size_t line_end = 0;    // 当前行已放入内容的末尾（不含行尾空格）
    int line_width = 0;     // 到 line_end 为止的宽度
    int pending_space = 0;  // line_end 之后尚未计入的空格宽度
    bool line_has_content = false;
    const auto emit = [&](size_t next_start) {
        lines.push_back({static_cast<uint32_t>(line_start),
                         static_cast<uint32_t>(line_has_content ? line_end - line_start : 0)});
        line_start = next_start;
        line_end = next_start;
        line_width = 0;
        pending_space = 0;
        line_has_content = false;
    };
    size_t at = 0;
    while (at < length) {
        uint32_t cp = 0;
        const size_t n = Decode(text, length, at, &cp);
        if (cp == '\n') {
            emit(at + n);
            at += n;
            continue;
        }
        if (cp == ' ') {
            if (line_has_content) {
                pending_space += width(cp);
            } else {
                line_start = at + n;  // 行首空格不显示
                line_end = line_start;
            }
            at += n;
            continue;
        }
        // 取一个不可拆的单元：[起始标点…][一个汉字 或 一个单词][收尾标点…]
        size_t unit_end = at;
        int unit_width = 0;
        bool core_done = false;
        while (unit_end < length) {
            uint32_t next = 0;
            const size_t step = Decode(text, length, unit_end, &next);
            if (next == '\n' || next == ' ') {
                break;
            }
            if (!core_done) {
                unit_width += width(next);
                unit_end += step;
                if (NoLineEnd(next)) {
                    continue;  // 起始标点：继续把后面的字并进来
                }
                if (BreaksPerChar(next) || NoLineStart(next)) {
                    core_done = true;
                    continue;
                }
                // 单词：连到下一个空格、汉字或标点之前
                while (unit_end < length) {
                    uint32_t more = 0;
                    const size_t more_step = Decode(text, length, unit_end, &more);
                    if (more == '\n' || more == ' ' || BreaksPerChar(more) || NoLineEnd(more) || NoLineStart(more)) {
                        break;
                    }
                    unit_width += width(more);
                    unit_end += more_step;
                }
                core_done = true;
                continue;
            }
            if (!NoLineStart(next)) {
                break;
            }
            unit_width += width(next);  // 收尾标点跟着前一个字
            unit_end += step;
        }
        if (line_has_content && line_width + pending_space + unit_width > max_width) {
            emit(at);
        }
        if (!line_has_content && unit_width > max_width) {
            // 单元比一行还宽：按字符硬拆
            size_t piece = at;
            while (piece < unit_end) {
                uint32_t part = 0;
                const size_t step = Decode(text, length, piece, &part);
                const int part_width = width(part);
                if (line_has_content && line_width + part_width > max_width) {
                    emit(piece);
                }
                line_width += part_width;
                piece += step;
                line_end = piece;
                line_has_content = true;
            }
            at = unit_end;
            continue;
        }
        line_width += pending_space + unit_width;
        pending_space = 0;
        line_end = unit_end;
        line_has_content = true;
        at = unit_end;
    }
    if (line_has_content || lines.empty() || line_start < length) {
        emit(length);
    }
    return lines;
}
