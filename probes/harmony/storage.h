#pragma once
#include <string>

// 仅在独立诊断目录内使用 probe.db 和 probe.part。重启后传入 resume=true 校验断点。
std::string runStorageProbe(const std::string& directory, bool resume);
