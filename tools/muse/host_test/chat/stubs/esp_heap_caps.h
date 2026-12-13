// 主机测试桩：PSRAM 分配直接用 malloc。
#pragma once
#include <cstdlib>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
inline void* heap_caps_malloc(size_t n, unsigned) { return std::malloc(n); }
inline void heap_caps_free(void* p) { std::free(p); }
