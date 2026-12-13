#ifndef SC7A20H_H
#define SC7A20H_H

#include <cstddef>
#include <cstdint>
#include "boards/common/bus/i2c/power_i2c.h"

/**
 * @brief SC7A20H 三轴加速度计（寄存器兼容 LIS2DH12）
 * @note 默认地址 0x19（SDO 悬空/高）；SDO 接地为 0x18。板级可先试 0x19 再试 0x18。
 */
class Sc7a20h {
public:
    static constexpr uint8_t kDefaultAddr = 0x19;
    static constexpr uint8_t kAltAddr = 0x18;

    /** @brief 获取板级加速度计的常驻实例 */
    static Sc7a20h& GetInstance() {
        static Sc7a20h instance;
        return instance;
    }

    /**
     * @brief 挂到旧版 I2C；probe 失败返回 false
     */
    bool Begin(const power_i2c_t* bus, uint8_t addr = kDefaultAddr);

    /** @brief 查询加速度计是否已探测到并允许后续访问 */
    bool IsReady() const {
        return ready_;
    }

    /** @brief 加速度，单位 mg */
    bool ReadAccelMg(int& ax, int& ay, int& az);

    /**
     * @brief 读并清除 AOI1 锁存（INT1 运动中断源）
     * @return true 表示本次中断由 AOI1 产生（IA 置位）
     */
    bool ReadAndClearAoi1(void);

    /**
     * @brief 关 INT1（推挽拉高松开线与）；不清总线对象
     */
    void Deinit(void);

    /**
     * @brief 未 Begin 时：探测并关 INT1/AOI（不跑 Configure）
     * @return true 探测并写寄存器成功
     */
    bool SilenceSharedInt(const power_i2c_t* bus, uint8_t addr);

    /**
     * @brief 待机方向模式：低功耗 10Hz 连续采样（XYZ 开、不用高通、±2g）；wake_int 为 true 时再打开
     *        INT1 的 6D 方向变化中断（不锁存，开漏低有效，与 TCA INT 线与，方向区间变化时拉低约一个采样周期）。
     *        未就绪时先探测。成功后 ready，可 ReadAccelMg。
     * @return 寄存器全部写成功返回 true；失败时已尽力静默 INT1
     */
    bool ConfigureStandbyOrient(const power_i2c_t* bus, bool wake_int);

    /** @brief 撤下 6D 中断、松开 INT1（同 WriteSilenceRegs 的 INT 部分），保留采样 */
    bool DisarmOrientInt(void);

    /** @brief 当前是否处于待机方向模式（ConfigureStandbyOrient 之后、Deinit 之前） */
    bool InStandbyOrient() const {
        return standby_orient_;
    }

private:
    Sc7a20h() = default;
    Sc7a20h(const Sc7a20h&) = delete;
    Sc7a20h& operator=(const Sc7a20h&) = delete;

    bool WriteReg(uint8_t reg, uint8_t value);
    bool ReadRegs(uint8_t reg, uint8_t* data, size_t len);
    bool Configure();
    void WriteSilenceRegs(void);  // AOI/INT1 关，INT1 推挽高

    power_i2c_t bus_{};
    bool bus_valid_ = false;
    bool ready_ = false;
    bool standby_orient_ = false;  // 处于待机方向模式（采样开着；Begin 时要重配为常规模式）
    uint8_t addr_ = kDefaultAddr;
};

#endif  // SC7A20H_H
