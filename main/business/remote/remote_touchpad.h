#pragma once

// 「Mac 遥控器」触控板的纯逻辑（不依赖 ESP-IDF / LVGL，主机单测直接编译）：
//   - 抖动过滤：迟滞（死区）滤波，触摸坐标在 ±jitter_px 内来回跳时光标不动，慢速移动仍连续
//   - 加速曲线：慢速 1:1，速度超过阈值后按指数曲线平滑趋近最大倍率；倍率按「速度」算，与采样率无关
//   - 小数余量：位移乘倍率后保留小数部分累计到下一次，慢速移动不会因整数截断丢失
//   - 轻点 = 左键单击；长按不动 = 按住左键拖拽（抬起释放）
//   - 按下首帧不产生位移，抬起时丢弃小数余量
// 坐标单位为界面像素，时间为单调时钟微秒（由调用方传入）。

#include <cstddef>
#include <cstdint>

namespace remote {

struct TouchpadParams {
    float jitter_px = 1.5f;        // 迟滞半径：坐标抖动小于它时不动
    float gain_slow = 1.0f;        // 慢速倍率（精确对准）
    float gain_fast = 2.6f;        // 快速时趋近的最大倍率
    float speed_slow = 0.12f;      // 像素/毫秒：此速度以下保持 gain_slow（约 1.2 px / 10 ms）
    float speed_scale = 0.8f;      // 像素/毫秒：指数曲线的「时间常数」，越小越快达到最大倍率
    float speed_smoothing = 0.5f;  // 速度低通系数（0~1，越大越跟手）；只影响倍率，不拖慢位移
    int tap_max_ms = 200;          // 轻点：按下时长上限
    float tap_max_travel = 8.0f;   // 轻点：离按下点的最大距离上限（像素）
    int drag_hold_ms = 400;        // 长按多久进入拖拽（0 = 不支持长按拖拽）
    float drag_hold_max_travel = 8.0f;  // 长按期间离按下点的最大距离上限
    float max_step_px = 160.0f;    // 单次采样位移上限：更大的跳点按异常处理（丢弃）
};

/** 触控板速度档（遥控器设置里的「慢 / 中 / 快」）。 */
enum class TouchpadSpeed : uint8_t { Slow = 0, Medium = 1, Fast = 2, kCount };

/** @brief 速度档对应的参数：只改倍率曲线，抖动过滤与轻点 / 拖拽判定不变。非法值按「中」。 */
TouchpadParams TouchpadParamsForSpeed(TouchpadSpeed speed);

/** @brief 速度（像素/毫秒）对应的倍率：慢速 gain_slow，之后 1 - e^(-x) 平滑趋近 gain_fast。 */
float TouchpadGain(float speed_px_per_ms, const TouchpadParams& params);

/** @brief 一次采样的处理结果。 */
struct TouchpadStep {
    int dx = 0;               // 本次应发出的整数位移（已加速、已加上小数余量）
    int dy = 0;
    bool tap = false;         // 抬起时判定为轻点：发一次左键单击
    bool drag_start = false;  // 长按到时：开始按住左键
    bool drag_end = false;    // 拖拽中抬起：松开左键
};

class Touchpad {
   public:
    explicit Touchpad(const TouchpadParams& params = TouchpadParams()) : params_(params) {}

    void SetParams(const TouchpadParams& params) { params_ = params; }
    const TouchpadParams& Params() const { return params_; }

    /** @brief 手指按下（首帧）：只记起点，不产生位移。 */
    TouchpadStep Down(float x, float y, int64_t now_us);
    /** @brief 按住期间的每次采样（坐标没变也要调用，长按计时靠它）。 */
    TouchpadStep Move(float x, float y, int64_t now_us);
    /** @brief 抬起：判定轻点 / 结束拖拽；小数余量丢弃。 */
    TouchpadStep Up(int64_t now_us);
    /** @brief 取消（被系统收走触摸等）：不产生单击；拖拽中则返回 drag_end 以松开左键。 */
    TouchpadStep Cancel();

    bool Pressed() const { return pressed_; }
    bool Dragging() const { return dragging_; }
    /** @brief 离按下点的最大距离（像素，原始坐标）。 */
    float MaxTravel() const { return max_travel_; }

   private:
    TouchpadParams params_;
    bool pressed_ = false;
    bool dragging_ = false;
    bool hold_expired_ = false;  // 已超过长按判定（无论是否进入拖拽）
    int64_t down_us_ = 0;
    int64_t last_us_ = 0;
    float start_x_ = 0, start_y_ = 0;  // 按下点（原始）
    float fx_ = 0, fy_ = 0;            // 迟滞滤波后的位置
    float rem_x_ = 0, rem_y_ = 0;      // 小数余量
    float speed_ = 0;                  // 低通后的速度（像素/毫秒）
    float max_travel_ = 0;
};

/**
 * @brief 最近 1 秒的事件计数（10 个 100 ms 桶，结果覆盖 0.9~1.0 秒）。不加锁，由调用方保护。
 */
class RateCounter {
   public:
    void Add(int64_t now_us, uint32_t count = 1);
    uint32_t Count(int64_t now_us);
    void Reset();

   private:
    void Advance(int64_t now_us);
    static constexpr int kBuckets = 10;
    static constexpr int64_t kBucketUs = 100 * 1000;
    uint32_t buckets_[kBuckets] = {};
    int64_t current_ = -1;  // 当前桶编号（now / kBucketUs）
};

}  // namespace remote
