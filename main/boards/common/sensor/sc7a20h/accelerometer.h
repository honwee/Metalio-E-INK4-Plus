/**
 * @brief SC7A20H 采样与阅读姿态缓存
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "boards/common/bus/i2c/power_i2c.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 探测并初始化 SC7A20H
 * @param bus 板级总线配置，初始化时复制
 * @param subscribe_irq 可选共享中断订阅函数，在采样任务上下文调用
 */
void Accelerometer_Init(const power_i2c_t* bus, void (*subscribe_irq)());

/**
 * @brief 入睡前松开共享 INT1（未 Init 时也会探测并关）
 * @note 任务随休眠挂起，不删。待机方向检测开着时改为保持方向模式（采样开、INT1 只在方向变化时拉低）。
 */
void Accelerometer_ReleaseIntLine(void);

/** @brief 加速度计是否就绪 */
bool Accelerometer_Ok(void);

/** @brief 启停阅读姿态采样；快速模式用于晃动翻页，停止时清除缓存 */
void Accelerometer_SetReadingTracking(bool enabled, bool rapid);

/**
 * @brief 获取最近的阅读重力样本
 * @param x X 轴加速度输出，单位 mg
 * @param y Y 轴加速度输出，单位 mg
 * @param z 可选 Z 轴加速度输出，单位 mg
 * @return 采样已启用且样本未过期时返回 true，否则输出不可用于姿态判定
 */
bool Accelerometer_GetReadingGravity(int* x, int* y, int* z);

/** @brief 启停 ELF 应用采样订阅，与阅读订阅独立 */
void Accelerometer_SetAppTracking(bool enabled);

/** @brief 获取未过期的应用三轴加速度样本，单位 mg */
bool Accelerometer_GetAppGravity(int* x, int* y, int* z);

typedef enum {
    AccelerometerOrientationUnknown = -2,  // 无有效稳定轴向
    AccelerometerOrientationPortrait = 0,  // 竖屏
    AccelerometerOrientationLeft = 1,      // 左横屏
    AccelerometerOrientationRight = 2,     // 右横屏
    AccelerometerOrientationPortraitDown = 3,  // 倒置竖屏（仅 Accelerometer_ClassifyOrientation 在已标定时返回）
} AccelerometerOrientation;

/** @brief 按当前板型既有安装轴向将重力样本转换为屏幕方向（不区分倒置竖屏，与阅读页一致） */
AccelerometerOrientation Accelerometer_GetReadingOrientation(void);

/**
 * @brief 把一组重力样本（mg）换算成屏幕方向，阈值与阅读页相同。
 * @param portrait_down 为 true 且板型已标定竖屏正向的 X 符号时，区分竖屏与倒置竖屏；否则 X 轴两个方向都算竖屏
 */
AccelerometerOrientation Accelerometer_ClassifyOrientation(int x, int y, bool portrait_down);

/** @brief 竖屏正向时 X 轴读数的符号（+1 / -1）；0 = 未标定，不区分倒置竖屏 */
int Accelerometer_PortraitUpSignX(void);

/**
 * @brief 直接读一次三轴加速度（mg），不依赖阅读/应用订阅。传感器已静默时先探测并按常规模式配置，
 *        再等一个采样周期。不用于 ISR；与采样任务共用总线锁。
 */
bool Accelerometer_ReadNow(int* x, int* y, int* z);

/**
 * @brief 待机方向检测（只在待机任务调用）。开启：传感器改为低功耗 10Hz 连续采样，入睡前不再关掉；
 *        板型的 INT1 接在可唤醒浅睡的共享中断线上时，同时布置 6D 方向变化中断。关闭：按入睡前的方式静默。
 * @return 开启时：采样已开返回 true（中断是否布置见 Accelerometer_StandbyOrientWakeArmed）；关闭时恒为 true
 */
bool Accelerometer_SetStandbyOrient(bool enabled);

/** @brief 待机方向检测是否开着（采样可读） */
bool Accelerometer_StandbyOrientActive(void);

/** @brief 方向变化中断当前是否布置着（没布置时待机任务改为定时读方向） */
bool Accelerometer_StandbyOrientWakeArmed(void);

/**
 * @brief 撤下方向变化中断、保留采样（共享 INT 被占住或误唤醒过多时用）。本次待机不再布置。
 * @return 之前布置着且已撤下返回 true
 */
bool Accelerometer_DisarmStandbyOrientWake(void);

// ---- 换方向耗时记录（应用内自动旋转与待机转向共用；待机时串口断开，唤醒后用调试命令 accel 读出） ----

typedef enum {
    AccelOrientStageDetect = 0,  // 判定出新方向（新方向第一次被读到）
    AccelOrientStageConfirm,     // 去抖确认完成
    AccelOrientStageRails,       // 待机：面板电源轨恢复完成（与确认并行；应用内没有这一步）
    AccelOrientStageRender,      // 开始重建页面（应用内）/ 取位图（待机）
    AccelOrientStagePaint,       // 上墨开始（提交刷新）
    AccelOrientStageDone,        // 上墨完成
    AccelOrientStageCount
} AccelOrientStage;

typedef struct {
    uint32_t seq;      // 第几次换方向（本次开机）；0 = 还没有
    int path;          // 0 = 应用内，1 = 待机
    int from;          // 原方向（display_orient 取值）
    int to;            // 新方向
    bool active;       // 还在进行（没走到 End）
    bool ok;           // 结束时是否成功
    int64_t wake_us;   // 待机：这次唤醒的时刻（esp_timer）；0 = 不是从浅睡唤醒 / 应用内
    bool wake_int;     // 待机：这次唤醒来自共享中断（方向中断或按键）；false = 定时片
    int64_t at_us[AccelOrientStageCount];  // 各阶段时刻（esp_timer），0 = 没到这一步
} AccelerometerOrientTrace;

/** @brief 开始一条记录（覆盖上一条）。detect_us 为判定出新方向的时刻。任意任务可调。 */
void Accelerometer_OrientTraceBegin(int path, int from, int to, int64_t wake_us, bool wake_int, int64_t detect_us);

/** @brief 记下某阶段时刻（at_us = 0 表示现在）；没有进行中的记录时忽略。任意任务可调。 */
void Accelerometer_OrientTraceMark(AccelOrientStage stage, int64_t at_us);

/** @brief 结束记录并打一行各阶段耗时日志。 */
void Accelerometer_OrientTraceEnd(bool ok);

/** @brief 取最近一条记录（可能仍在进行）。 */
void Accelerometer_OrientTraceGet(AccelerometerOrientTrace* out);

#ifdef __cplusplus
}
#endif
