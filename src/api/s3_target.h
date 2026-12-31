#pragma once
#include "file_transfer_s3.h"
#include <string>

namespace ft {
/// 整文件与分片共用端点、临时凭证、对象键校验和路径编码。
ft_status validateS3Target(const ft_s3_target& target, std::string& path);
/// 复用同一套协议、域名、端口及 CA 策略；预签名路径不经过对象键重编码。
bool validStorageOrigin(const char* endpoint, const char* ca);
} // namespace ft
