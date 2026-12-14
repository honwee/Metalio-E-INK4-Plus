// 「Mac 遥控器」触控板纯逻辑：抖动过滤、加速曲线、小数余量、轻点 / 长按拖拽判定。说明见 remote_touchpad.h。
// 不依赖 ESP-IDF，主机单测见 tools/tests/remote。
#include "business/remote/remote_touchpad.h"

#include <algorithm>
#include <cmath>

namespace remote {

float TouchpadGain(float speed, const TouchpadParams& p) {
    if (!(speed > p.speed_slow) || p.speed_scale <= 0) {
        return p.gain_slow;
    }
    const float x = (speed - p.speed_slow) / p.speed_scale;
    return p.gain_slow + (p.gain_fast - p.gain_slow) * (1.0f - std::exp(-x));
}

TouchpadParams TouchpadParamsForSpeed(TouchpadSpeed speed) {
    TouchpadParams p;  // 中：慢速 1:1，最快约 2.6 倍
    switch (speed) {
        case TouchpadSpeed::Slow:
            p.gain_slow = 0.8f;
            p.gain_fast = 1.8f;
            p.speed_scale = 1.0f;
            break;
        case TouchpadSpeed::Fast:
            p.gain_slow = 1.3f;
            p.gain_fast = 3.6f;
            p.speed_scale = 0.6f;
            break;
        case TouchpadSpeed::Medium:
        default:
            break;
    }
    return p;
}

TouchpadStep Touchpad::Down(float x, float y, int64_t now_us) {
    pressed_ = true;
    dragging_ = false;
    hold_expired_ = false;
    down_us_ = now_us;
    last_us_ = now_us;
    start_x_ = fx_ = x;
    start_y_ = fy_ = y;
    rem_x_ = rem_y_ = 0;
    speed_ = 0;
    max_travel_ = 0;
    return {};  // 首帧只记起点：不产生位移，避免光标跳变
}

TouchpadStep Touchpad::Move(float x, float y, int64_t now_us) {
    TouchpadStep step;
    if (!pressed_) {
        return step;
    }
    max_travel_ = std::max(max_travel_, std::hypot(x - start_x_, y - start_y_));
    if (!hold_expired_ && params_.drag_hold_ms > 0 &&
        now_us - down_us_ >= static_cast<int64_t>(params_.drag_hold_ms) * 1000) {
        hold_expired_ = true;
        if (max_travel_ < params_.drag_hold_max_travel) {
            dragging_ = true;
            step.drag_start = true;
        }
    }

    const float dt_ms = std::clamp(static_cast<float>(now_us - last_us_) / 1000.0f, 1.0f, 50.0f);
    last_us_ = now_us;

    // 迟滞滤波：滤波位置只在原始坐标离开它 jitter_px 以外时才跟过去，跟到恰好 jitter_px 的距离
    const float ex = x - fx_;
    const float ey = y - fy_;
    const float dist = std::hypot(ex, ey);
    float mx = 0;
    float my = 0;
    if (dist > params_.jitter_px) {
        const float k = (dist - params_.jitter_px) / dist;
        mx = ex * k;
        my = ey * k;
        fx_ += mx;
        fy_ += my;
    }
    const float moved = std::hypot(mx, my);
    if (moved > params_.max_step_px) {
        // 异常跳点（例如触摸芯片报了另一根手指）：滤波位置跟过去，但不发位移
        speed_ = 0;
        rem_x_ = rem_y_ = 0;
        return step;
    }
    const float a = std::clamp(params_.speed_smoothing, 0.0f, 1.0f);
    speed_ = a * (moved / dt_ms) + (1.0f - a) * speed_;
    if (moved <= 0) {
        return step;
    }
    const float gain = TouchpadGain(speed_, params_);
    const float ox = mx * gain + rem_x_;
    const float oy = my * gain + rem_y_;
    step.dx = static_cast<int>(ox);  // 向零截断，小数部分留到下次
    step.dy = static_cast<int>(oy);
    rem_x_ = ox - static_cast<float>(step.dx);
    rem_y_ = oy - static_cast<float>(step.dy);
    return step;
}

TouchpadStep Touchpad::Up(int64_t now_us) {
    TouchpadStep step;
    if (!pressed_) {
        return step;
    }
    if (dragging_) {
        step.drag_end = true;
    } else if (now_us - down_us_ < static_cast<int64_t>(params_.tap_max_ms) * 1000 &&
               max_travel_ < params_.tap_max_travel) {
        step.tap = true;
    }
    pressed_ = false;
    dragging_ = false;
    rem_x_ = rem_y_ = 0;  // 抬起后丢弃残余
    speed_ = 0;
    return step;
}

TouchpadStep Touchpad::Cancel() {
    TouchpadStep step;
    step.drag_end = pressed_ && dragging_;
    pressed_ = false;
    dragging_ = false;
    rem_x_ = rem_y_ = 0;
    speed_ = 0;
    return step;
}

// ---- 速率计数 ----------------------------------------------------------------------

void RateCounter::Advance(int64_t now_us) {
    const int64_t bucket = now_us / kBucketUs;
    if (current_ < 0 || bucket - current_ >= kBuckets) {
        std::fill(buckets_, buckets_ + kBuckets, 0u);
        current_ = bucket;
        return;
    }
    while (current_ < bucket) {
        ++current_;
        buckets_[current_ % kBuckets] = 0;
    }
}

void RateCounter::Add(int64_t now_us, uint32_t count) {
    Advance(now_us);
    buckets_[current_ % kBuckets] += count;
}

uint32_t RateCounter::Count(int64_t now_us) {
    Advance(now_us);
    uint32_t total = 0;
    for (uint32_t value : buckets_) {
        total += value;
    }
    return total;
}

void RateCounter::Reset() {
    std::fill(buckets_, buckets_ + kBuckets, 0u);
    current_ = -1;
}

}  // namespace remote
