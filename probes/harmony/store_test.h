#pragma once

#include "file_transfer.h"
#include <memory>
#include <string>

namespace probe {
using Store = std::unique_ptr<ft_store, decltype(&ft_store_close)>;
Store openStore(const std::string& base, const char* scope);
// 快照中的字符串借用任务库内存，仅在同一句柄下次调用或关闭前有效。
ft_task_view snapshot(ft_store* store, const char* task);
std::string checkStore(const std::string& base, const std::string& run, const std::string& stage);
void cleanStore(const std::string& base);
void rejectUploadFinish(const std::string& base, bool enable);
} // namespace probe
