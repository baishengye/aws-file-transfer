#include "host_test.h"
#include <cstdio>
#include <string>

// 宿主动态库仅返回固定诊断码，避免跨 C++ 运行时传递 STL 对象和数据库指针。
extern "C" __attribute__((visibility("default")))
void ft_probe_host(const char* directory, const char* run, const char* phase, char* dest, size_t capacity) noexcept {
    try {
        const auto result = probe::hostTest(directory, run, phase);
        std::snprintf(dest, capacity, "%s", result.c_str());
    } catch (...) {
        std::snprintf(dest, capacity, "FAIL step=host_exception");
    }
}
