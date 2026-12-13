#pragma once
#include <cstddef>
#include <cstdint>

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

struct WeatherLocation {
    bool valid = false;
    char city[80] = {};  // 最多 24 个字符
    double latitude = 0;
    double longitude = 0;
};

/** @brief 当前天气位置（内存值；开机后由后台任务从 NVS 读出）。任意任务可调。 */
WeatherLocation WeatherGetLocation();

/**
 * @brief 设置天气位置（Muse 的 ink.set_location、调试通道）：内存里立即生效并清掉旧位置的天气，
 *        落盘与刷新在后台任务里做。不做 IP 定位。任意任务可调，不阻塞。
 * @return 参数不合法返回 false
 */
bool WeatherSetLocation(const char* city, double latitude, double longitude);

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
