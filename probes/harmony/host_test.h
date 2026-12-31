#pragma once

#include <string>

namespace probe {
/// 工作线程入口。只允许对当前随机轮次生成的合成文件执行读写与清理。
std::string hostTest(const std::string& directory, const std::string& run, const std::string& phase);
} // namespace probe
