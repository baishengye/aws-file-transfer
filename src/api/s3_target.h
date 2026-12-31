#pragma once
#include "file_transfer_s3.h"
#include <string>

namespace ft {
/// 整文件与分片共用端点、临时凭证、对象键校验和路径编码。
ft_status validateS3Target(const ft_s3_target& target, std::string& path);
} // namespace ft
