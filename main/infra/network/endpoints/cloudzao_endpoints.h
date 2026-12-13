#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// 官方云地址；自编固件里全部为空，相关功能（推送资源、天气、词表、阅读同步）请求前即判空返回。
extern const char cloudzao_host[];                                 // 业务 API 基址
extern const char cloudzao_dictionaries_url[];                     // 词表清单接口
extern const char cloudzao_book_tools_url[];                       // 书籍/字体转换工具页
extern const char cloudzao_path_weather_latest[];                  // 实时天气
extern const char cloudzao_push_resources_host[];                  // 推送资源 API 基址
extern const char cloudzao_path_push_resources_next[];             // 下一条推送
extern const char cloudzao_path_push_resources[];                  // 推送队列删除
extern const char cloudzao_reading_sync_url[];                     // 阅读进度同步地址

#ifdef __cplusplus
}
#endif
