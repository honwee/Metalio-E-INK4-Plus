#include "business/weather/lunar_calendar.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

// 每年一项：bit15..bit4 依次是正月..腊月是否为大月（30 天）；bit3..0 是闰几月（0 = 无闰月）；
// bit16 是闰月是否为大月。数据与常见的农历查表实现一致（香港天文台历表推算）。
static constexpr uint32_t kLunarInfo[] = {
    0x04bd8, 0x04ae0, 0x0a570, 0x054d5, 0x0d260, 0x0d950, 0x16554, 0x056a0, 0x09ad0, 0x055d2,  // 1900
    0x04ae0, 0x0a5b6, 0x0a4d0, 0x0d250, 0x1d255, 0x0b540, 0x0d6a0, 0x0ada2, 0x095b0, 0x14977,  // 1910
    0x04970, 0x0a4b0, 0x0b4b5, 0x06a50, 0x06d40, 0x1ab54, 0x02b60, 0x09570, 0x052f2, 0x04970,  // 1920
    0x06566, 0x0d4a0, 0x0ea50, 0x16a95, 0x05ad0, 0x02b60, 0x186e3, 0x092e0, 0x1c8d7, 0x0c950,  // 1930
    0x0d4a0, 0x1d8a6, 0x0b550, 0x056a0, 0x1a5b4, 0x025d0, 0x092d0, 0x0d2b2, 0x0a950, 0x0b557,  // 1940
    0x06ca0, 0x0b550, 0x15355, 0x04da0, 0x0a5b0, 0x14573, 0x052b0, 0x0a9a8, 0x0e950, 0x06aa0,  // 1950
    0x0aea6, 0x0ab50, 0x04b60, 0x0aae4, 0x0a570, 0x05260, 0x0f263, 0x0d950, 0x05b57, 0x056a0,  // 1960
    0x096d0, 0x04dd5, 0x04ad0, 0x0a4d0, 0x0d4d4, 0x0d250, 0x0d558, 0x0b540, 0x0b6a0, 0x195a6,  // 1970
    0x095b0, 0x049b0, 0x0a974, 0x0a4b0, 0x0b27a, 0x06a50, 0x06d40, 0x0af46, 0x0ab60, 0x09570,  // 1980
    0x04af5, 0x04970, 0x064b0, 0x074a3, 0x0ea50, 0x06b58, 0x05ac0, 0x0ab60, 0x096d5, 0x092e0,  // 1990
    0x0c960, 0x0d954, 0x0d4a0, 0x0da50, 0x07552, 0x056a0, 0x0abb7, 0x025d0, 0x092d0, 0x0cab5,  // 2000
    0x0a950, 0x0b4a0, 0x0baa4, 0x0ad50, 0x055d9, 0x04ba0, 0x0a5b0, 0x15176, 0x052b0, 0x0a930,  // 2010
    0x07954, 0x06aa0, 0x0ad50, 0x05b52, 0x04b60, 0x0a6e6, 0x0a4e0, 0x0d260, 0x0ea65, 0x0d530,  // 2020
    0x05aa0, 0x076a3, 0x096d0, 0x04afb, 0x04ad0, 0x0a4d0, 0x1d0b6, 0x0d250, 0x0d520, 0x0dd45,  // 2030
    0x0b5a0, 0x056d0, 0x055b2, 0x049b0, 0x0a577, 0x0a4b0, 0x0aa50, 0x1b255, 0x06d20, 0x0ada0,  // 2040
    0x14b63, 0x09370, 0x049f8, 0x04970, 0x064b0, 0x168a6, 0x0ea50, 0x06aa0, 0x1a6c4, 0x0aae0,  // 2050
    0x092e0, 0x0d2e3, 0x0c960, 0x0d557, 0x0d4a0, 0x0da50, 0x05d55, 0x056a0, 0x0a6d0, 0x055d4,  // 2060
    0x052d0, 0x0a9b8, 0x0a950, 0x0b4a0, 0x0b6a6, 0x0ad50, 0x055a0, 0x0aba4, 0x0a5b0, 0x052b0,  // 2070
    0x0b273, 0x06930, 0x07337, 0x06aa0, 0x0ad50, 0x14b55, 0x04b60, 0x0a570, 0x054e4, 0x0d160,  // 2080
    0x0e968, 0x0d520, 0x0daa0, 0x16aa6, 0x056d0, 0x04ae0, 0x0a9d4, 0x0a2d0, 0x0d150, 0x0f252,  // 2090
};
static constexpr int kFirstYear = 1900;
static constexpr int kYearCount = sizeof(kLunarInfo) / sizeof(kLunarInfo[0]);

// 公历日期到 1970-01-01 的天数（Howard Hinnant 的 days_from_civil）
static long DaysFromCivil(int y, int m, int d) {
    y -= m <= 2;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<long>(doe) - 719468;
}

static int LeapMonth(uint32_t info) {
    return static_cast<int>(info & 0xf);
}

static int LeapDays(uint32_t info) {
    return LeapMonth(info) ? ((info & 0x10000) ? 30 : 29) : 0;
}

static int MonthDays(uint32_t info, int month) {
    return (info & (0x10000u >> month)) ? 30 : 29;
}

static int YearDays(uint32_t info) {
    int days = 0;
    for (int m = 1; m <= 12; ++m) {
        days += MonthDays(info, m);
    }
    return days + LeapDays(info);
}

bool LunarFromSolar(int year, int month, int day, LunarDate& out) {
    out = {};
    static constexpr int kMonthDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12 || day < 1) {
        return false;
    }
    const bool leap_year = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (day > kMonthDays[month - 1] + (month == 2 && leap_year ? 1 : 0)) {
        return false;
    }
    long offset = DaysFromCivil(year, month, day) - DaysFromCivil(1900, 1, 31);  // 1900-01-31 是正月初一
    if (offset < 0) {
        return false;
    }
    int index = 0;
    for (; index < kYearCount; ++index) {
        const int days = YearDays(kLunarInfo[index]);
        if (offset < days) {
            break;
        }
        offset -= days;
    }
    if (index >= kYearCount) {
        return false;
    }
    const uint32_t info = kLunarInfo[index];
    const int leap = LeapMonth(info);
    for (int m = 1; m <= 12; ++m) {
        const int days = MonthDays(info, m);
        if (offset < days) {
            out = {kFirstYear + index, m, static_cast<int>(offset) + 1, false};
            return true;
        }
        offset -= days;
        if (m == leap) {
            const int leap_days = LeapDays(info);
            if (offset < leap_days) {
                out = {kFirstYear + index, m, static_cast<int>(offset) + 1, true};
                return true;
            }
            offset -= leap_days;
        }
    }
    return false;
}

bool LunarFormatDate(int year, int month, int day, char* out, size_t capacity) {
    if (out == nullptr || capacity == 0) {
        return false;
    }
    out[0] = '\0';
    LunarDate date;
    if (!LunarFromSolar(year, month, day, date)) {
        return false;
    }
    static const char* const kMonths[] = {"正", "二", "三", "四", "五", "六", "七", "八", "九", "十", "冬", "腊"};
    static const char* const kDigits[] = {"一", "二", "三", "四", "五", "六", "七", "八", "九", "十"};
    char day_text[16];
    if (date.day == 10) {
        std::snprintf(day_text, sizeof(day_text), "初十");
    } else if (date.day == 20) {
        std::snprintf(day_text, sizeof(day_text), "二十");
    } else if (date.day == 30) {
        std::snprintf(day_text, sizeof(day_text), "三十");
    } else {
        static const char* const kTens[] = {"初", "十", "廿"};
        std::snprintf(day_text, sizeof(day_text), "%s%s", kTens[date.day / 10], kDigits[date.day % 10 - 1]);
    }
    const int written = std::snprintf(out, capacity, "%s%s月%s", date.leap ? "闰" : "", kMonths[date.month - 1], day_text);
    if (written < 0 || static_cast<size_t>(written) >= capacity) {
        out[0] = '\0';
        return false;
    }
    return true;
}
