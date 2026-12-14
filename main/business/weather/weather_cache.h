#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
#include "business/weather/open_meteo.h"

struct WeatherPhenom {
    const char* code;      // 现象码
    const char* zh;        // 中文描述
    const char* en_day;    // 英文日间描述
    const char* en_night;  // 英文夜间描述
};

struct WeatherSnap {
    bool valid = false;      // 天气是否有效（没有设置位置、或数据超过 24 小时时为 false）
    bool has_temp = false;   // 是否包含温度
    int temp = 0;            // 温度，摄氏度
    char text[32] = {};      // 天气描述（中文现象名）
    char icon_code[8] = {};  // 天气图标现象码
    char lunar[24] = {};     // 当日农历（本地计算，与天气是否有效无关；时钟未校准时为空）
    int humidity = -1;       // 相对湿度 %；-1 = 没有
    bool has_range = false;  // 是否有当日最高/最低
    int temp_min = 0;
    int temp_max = 0;
    int64_t fetched_at = 0;  // 取得天气的时间（Unix 秒）；0 = 未知
};

/** @brief 天气缓存是否新鲜（当前位置一小时内取过）；没有设置位置时也返回 true（无事可做）。 */
bool WeatherCacheIsToday();

/** @brief 拷贝天气快照（含本地农历），不暴露共享缓冲 */
WeatherSnap WeatherCacheSnapshot();

/**
 * @brief 读位置（NVS、SD 上的 weather_location.txt），按需从 Open-Meteo 刷新天气并写入缓存与 NVS。
 *        同步执行，须在内部 RAM 栈的后台任务里调用（会读写 NVS、发 HTTPS 请求）；内部串行去重。
 */
void WeatherEnsureCached();

/** @brief 天气现象码是否已知 */
bool WeatherCodeKnown(const char* code);

/** @brief 将天气文本匹配到现象码，无匹配返回空 */
const char* WeatherMapTextToCode(const char* text);

/** @brief 查找现象码的中英文显示信息 */
const WeatherPhenom* WeatherFindPhenom(const char* code);

/** @brief 将数值现象码格式化为约定文本 */
void WeatherFormatCode(char* out, size_t capacity, int value);

/** @brief 按当前系统时区格式化当日日期 */
bool WeatherFormatToday(char* out, size_t capacity);

/** @brief 当日农历「冬月初五」；时钟未校准返回 false 并写空串。任意任务可调。 */
bool WeatherLunarToday(char* out, size_t capacity);

/**
 * @brief 请求后台刷新天气；缓存仍新鲜或已有请求时复用当前结果。
 * @param completed 实际执行刷新后在后台调用的完成通知，不传递UI对象。
 * @return 请求已接收返回true，任务创建失败返回false。
 */
bool WeatherRequestEnsure(void (*completed)());

/** @brief 忽略一小时间隔，立即在后台刷新一次（调试与设置位置后用）。 */
bool WeatherRequestRefresh();

/**
 * @brief 调试：注入一份假天气（只换温度与现象码，不改缓存、不落盘、不需要位置），delay_s 秒后才生效
 *        （便于先进待机、再看待机里的头部更新）；on=false 撤销。任意任务可调。
 */
void WeatherDebugOverride(bool on, int temp, const char* code, int delay_s);

// 位置是谁设的（NVS 键 src）。设置页、Muse、SD 文件写的是同一份位置，以最后一次为准。
enum class WeatherSource : uint8_t {
    kUnknown = 0,  // 旧版本存下的位置，没有记来源
    kManual = 1,   // 设置→天气
    kMuse = 2,     // Muse 的 ink.set_location
    kSdFile = 3,   // SD 上的 settings/weather_location.txt（内容变化时才采用）
    kDebug = 4,    // 调试通道 weather_set
};

struct WeatherLocation {
    bool valid = false;
    char city[80] = {};  // 最多 24 个字符
    double latitude = 0;
    double longitude = 0;
    WeatherSource source = WeatherSource::kUnknown;
};

/** @brief 当前天气位置（内存值；开机后由后台任务从 NVS 读出）。任意任务可调。 */
WeatherLocation WeatherGetLocation();

/**
 * @brief 设置天气位置（Muse 的 ink.set_location、调试通道）：内存里立即生效并清掉旧位置的天气，
 *        落盘与刷新在后台任务里做。不做 IP 定位。任意任务可调，不阻塞。
 * @return 参数不合法返回 false
 */
bool WeatherSetLocation(const char* city, double latitude, double longitude, WeatherSource source);

/**
 * @brief 清除天气位置：内存里立即生效（首页、待机不再显示天气），NVS 里的位置在后台任务里删掉。
 *        SD 上的位置文件不会因此被重新采用，除非文件内容变了。任意任务可调，不阻塞。
 */
void WeatherClearLocation();

struct WeatherStatus {
    WeatherLocation location;
    bool busy = false;          // 后台刷新正在进行
    int64_t last_attempt = 0;   // 最近一次请求的时间（Unix 秒，时钟未校准时为 0）
    int last_http = 0;          // 最近一次 HTTP 状态码；0 = 没发出去
    char last_error[48] = {};   // 最近一次失败原因（英文短语）；成功时为空
    uint32_t attempts = 0;      // 本次开机的请求次数
    uint32_t successes = 0;
};

WeatherStatus WeatherGetStatus();

// ---- 按城市名搜索（Open-Meteo 地理编码） ---------------------------------------------------

enum class WeatherSearchStatus : uint8_t {
    kOk,         // 有候选
    kNoResults,  // 服务端没有匹配
    kNoNetwork,  // 网络没起来，没有发请求
    kFailed,     // 连接失败、HTTP 错误、响应不对
};

struct WeatherSearchResult {
    uint32_t id = 0;  // WeatherSearchCity 返回的请求号
    WeatherSearchStatus status = WeatherSearchStatus::kFailed;
    int http = 0;               // HTTP 状态码；0 = 没发出去
    const char* error = "";     // 失败原因（英文短语，静态字符串）
    std::vector<OpenMeteoPlace> places;
};

/** @brief 搜索完成通知：在搜索任务里调用（不是 UI 任务），result 只在回调期间有效。 */
using WeatherSearchDone = void (*)(const WeatherSearchResult& result, void* context);

/**
 * @brief 在后台任务里按名字查城市（中文、拼音、英文均可）。同一时间只跑一个请求：
 *        正在跑时新请求排在后面（只留最新一个，被顶掉的不再回调）。不读写 NVS。任意任务可调，不阻塞。
 * @param language 结果语言，如 "zh"、"en"
 * @return 请求号（>0）；名字不合法或建任务失败返回 0（不会回调）
 */
uint32_t WeatherSearchCity(const char* name, const char* language, WeatherSearchDone done, void* context);
