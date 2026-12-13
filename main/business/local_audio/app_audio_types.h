#pragma once
#include <stdint.h>
#include <stddef.h>

// 本地音频播放（来电铃声与铃声试听）沿用的结果码与结构定义；数值与原应用接口保持一致。
typedef enum {
    XZ_APP_OK = 0,              // 成功
    XZ_APP_ERR_INVALID = -1,    // 参数无效
    XZ_APP_ERR_NOT_READY = -2,  // 环境未就绪
    XZ_APP_ERR_NOT_FOUND = -3,  // 对象不存在
    XZ_APP_ERR_LIMIT = -4,      // 资源上限
    XZ_APP_ERR_IO = -5,         // 输入输出失败
    XZ_APP_ERR_MEMORY = -6,      // 分配失败
    XZ_APP_ERR_UNSUPPORTED = -7, // 格式或功能未支持
    XZ_APP_ERR_BUSY = -8,        // 资源被其他业务占用
    XZ_APP_ERR_TIMEOUT = -9,     // 操作超时
    XZ_APP_ERR_CANCELLED = -10,  // 操作已取消
    XZ_APP_ERR_EXISTS = -11      // 目标已存在且不允许覆盖
} xz_app_result_t;

typedef enum {
    XZ_APP_AUDIO_SD = 2      // 产品 SD 根目录下的相对文件路径
} xz_app_audio_source_t;

typedef enum {
    XZ_APP_AUDIO_OGG_OPUS = 1, // 已停用（Opus 解码器已移除），数值保留；请求时返回不支持
    XZ_APP_AUDIO_WAV_PCM = 2, // RIFF/WAVE，16kHz 单声道 16 位 PCM
    XZ_APP_AUDIO_MP3 = 4 // MPEG Layer III，8—48kHz 单声道或立体声，输出转换为 16kHz 单声道
} xz_app_audio_format_t;

typedef enum {
    XZ_APP_AUDIO_STOPPED = 0,  // 未播放或已请求停止
    XZ_APP_AUDIO_LOADING,      // 后台准备文件与音频硬件
    XZ_APP_AUDIO_PLAYING,      // 正在输出音频
    XZ_APP_AUDIO_PAUSED,       // 主动暂停或页面暂不在前台
    XZ_APP_AUDIO_ENDED,        // 非循环播放已结束
    XZ_APP_AUDIO_ERROR         // 播放失败，原因见 result
} xz_app_audio_state_t;

typedef enum {
    XZ_APP_AUDIO_SKIP_IDLE_CHECK = 1u << 0 // 跳过系统 Idle 检查，仍校验实际占用与音频硬件就绪
} xz_app_audio_flag_t;

typedef struct {
    uint32_t struct_size;  // 设置为本结构大小
    uint32_t source;       // xz_app_audio_source_t
    uint32_t format;       // xz_app_audio_format_t
    uint32_t loop;         // 非零循环播放
    const char* path;      // SD 相对路径，提交时复制
    uint32_t offset;       // 必须为零
    uint32_t length;       // 必须为零
    uint32_t flags;        // xz_app_audio_flag_t；默认零
} xz_app_audio_config_t;

typedef struct {
    uint32_t struct_size;  // 调用前设置容量，返回宿主结构大小
    uint32_t formats;      // 支持的 xz_app_audio_format_t 位掩码
    uint32_t sources;      // 支持的 xz_app_audio_source_t 位掩码
    uint32_t sample_rate;  // 当前输出采样率 Hz
    uint32_t channels;     // 当前输出声道数
} xz_app_audio_caps_t;

typedef struct {
    uint32_t struct_size;   // 调用前设置容量，返回宿主结构大小
    uint32_t state;         // xz_app_audio_state_t
    int32_t result;         // 最近的播放结果码
    uint32_t volume;        // 当前系统音量，0—100
    uint64_t position_ms;   // 当前循环内已提交至硬件的播放位置
    uint64_t duration_ms;   // 总时长，尚未解析时为零
    uint32_t loops;         // 已完成的循环次数
} xz_app_audio_status_t;
