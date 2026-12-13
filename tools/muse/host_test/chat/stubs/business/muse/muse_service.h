#pragma once
#include <cstddef>
#include <cstdint>
int MuseServiceRequest(const char* method, const char* path, const char* body, uint32_t timeout_ms, int* status_out,
                       char* resp, size_t resp_cap, size_t* resp_len);
