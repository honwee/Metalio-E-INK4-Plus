// 主机测试桩：只有 muse_chat.cc 用到的那一点 FreeRTOS（std::thread 实现，见 stubs.cpp）。
#pragma once
#include <cstdint>
typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef uint32_t TickType_t;
typedef void (*TaskFunction_t)(void*);
struct HostTask;
typedef HostTask* TaskHandle_t;
struct HostSemaphore;
typedef HostSemaphore* SemaphoreHandle_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define tskIDLE_PRIORITY 0
#define tskNO_AFFINITY (-1)
