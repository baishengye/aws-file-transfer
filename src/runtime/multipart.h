#pragma once
#include "ports/multipart.h"

namespace ft::mp {
enum class Operation { Upload, Download, VerifyUpload, Cleanup };

/// 由一个工作线程串行持有任务库和执行代次，只有网络与按偏移读文件允许并发。
void run(Transport& remote, const std::string& storage, int source, const char* destination,
         const ft_transfer_options& options, ft_transfer_progress& progress, Operation operation,
         ft_progress_callback callback, void* context);
} // namespace ft::mp
