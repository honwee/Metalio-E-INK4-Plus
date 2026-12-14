#pragma once
#include <string>
#include <lvgl.h>
#include "business/muse/muse_brief.h"

/**
 * 待机「桌搭简报」版式：每页 = 1 条头条（黑底白字分栏标签、超大粗体标题、衬线正文）+ 若干次要条目
 * （「02 | 社区」、单行粗体标题、两行衬线说明），上有刊头与日期天气，下有页码圆点与更新时间。
 * 条目顺序与分页见 muse_brief.h 的 MuseDeskOrder / MuseDeskPaginate；尺寸按 design/muse/proto2/gen.py
 * 还原，宽 > 高时按横屏排。字体按角色取自 muse_fonts.h（待机场景），SD 字体不可用时回退内置字体。
 * 构建须在 UI 任务调用。
 */

struct MuseDeskChrome {
    std::string name;          // 刊头名，如「豆米」
    std::string date;          // 「12月13日 周六」
    std::string lunar;         // 「冬月初五」，可空
    std::string weather;       // 「8° 雾」，空 = 不显示天气
    std::string weather_icon;  // 天气现象码（图标 ic_s_weather_XX），可空
    int carousel_minutes = 0;  // >0 且多于一页时底栏显示「每 N 分钟轮播」
    std::string updated;       // 「更新于 00:02」，可空
    int battery = -1;          // 电量 %；<0 不显示
};

struct MuseDeskRequest {
    const MuseBrief* brief = nullptr;      // 构建期间必须有效
    const MuseDeskChrome* chrome = nullptr;
    lv_coord_t width = 0;
    lv_coord_t height = 0;
    int page = 0;                          // 越界时取最后一页
};

struct MuseDeskResult {
    lv_obj_t* root = nullptr;
    int page = 0;
    int page_count = 1;
    bool ttf = false;  // 用上了 SD 字体
};

/** @brief 在 parent 的 (0,0) 处构建一页。可能抛 std::bad_alloc。 */
MuseDeskResult MuseDeskBuild(lv_obj_t* parent, const MuseDeskRequest& request);

/** @brief 页数（与方向无关）。 */
int MuseDeskPageCount(const MuseBrief& brief);

/**
 * 刊头里随时间变化的部分（日期、农历、天气）所在的矩形（逻辑坐标，含端点）。刊名不在其中：
 * 竖屏 = 刊名右侧到右边距的刊头带 + 整条日期行；横屏 = 刊名右侧到右边距的刊头带（含居中日期框与天气）。
 * 须在进待机预渲染时（SD 字体还可用）按当时的 chrome 量：刊名宽度取决于那时的字体。
 */
struct MuseDeskHeaderLayout {
    bool valid = false;
    lv_coord_t w = 0;  // 版面尺寸
    lv_coord_t h = 0;
    lv_area_t areas[2] = {};
    int count = 0;
};

/** @brief 量出 w×h 版面里刊头动态部分的矩形（与 MuseDeskBuild 同样的截断规则）。 */
MuseDeskHeaderLayout MuseDeskMeasureHeader(const MuseDeskChrome& chrome, lv_coord_t width, lv_coord_t height);

/**
 * @brief 在 parent 上构建只含刊头动态部分的条带：容器位于 layout 各矩形的外接矩形、纸色铺底，按 chrome
 *        重新排日期与天气（天气限宽：放不下图标就省掉，文字放不下就截断）。字体照常按角色取，待机里
 *        SD 停放时自动是内置字体。可能抛 std::bad_alloc。须在 UI 任务调用。
 */
lv_obj_t* MuseDeskBuildHeaderStrip(lv_obj_t* parent, const MuseDeskChrome& chrome, const MuseDeskHeaderLayout& layout);

/** @brief 按当前时间、天气缓存、电量与 Muse 名字填刊头与底栏的文字。 */
MuseDeskChrome MuseDeskMakeChrome(const MuseBrief& brief, int carousel_minutes);

/**
 * @brief 后台准备：打开 SD 字体（已打开且没换卡则跳过），再把最新一期在两个方向上要用到的字形预热进缓存，
 *        之后进待机时整页渲染不再读卡。任意任务可调、不阻塞，重复调用会合并。
 *        第一次调用时登记「最新一期变了」的钩子，之后新简报到达会自动再做一次。
 */
void MuseDeskPrepare();

/**
 * @brief 进待机时调用：正在进行的预热尽快让路（每个字形之间检查），不与待机渲染争用字体任务；
 *        进待机不等待它。唤醒后由介质代次监视重新触发，已进缓存的字形不会重做。任意任务可调。
 */
void MuseDeskCancelPrepare();

struct MuseDeskPrepareStatus {
    bool busy = false;
    uint32_t brief = 0;     // 最近一次预热的是哪一期
    unsigned glyphs = 0;    // 最近一次预热的码点数（各字号合计）
    unsigned ms = 0;        // 最近一次准备（打开 + 预热）耗时
    bool ok = false;        // 最近一次预热全部成功
};

MuseDeskPrepareStatus MuseDeskGetPrepareStatus();
