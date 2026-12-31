#pragma once
#include "file_transfer_s3.h"
#include <string>

namespace ft {
/// 单次对象请求的内部结果。HTTP 状态和传输错误需分别检查，响应正文不得写日志。
struct ObjectReply {
    int status = 0;
    bool failed = false;
    bool overflow = false;
    std::string etag, body, contentLength;
};

/**
 * @brief 发送一次路径式寻址的对象请求。此接口是文件逻辑和 CRT 适配器之间的边界。
 * @param path 已按 UTF-8 字节进行百分号编码的桶与对象路径。
 * @param ifMatch 下载时使用的带引号 ETag。上传时留空。
 */
ObjectReply requestObject(const ft_s3_target& target, bool put, const std::string& path,
                          const std::string& body, const std::string& ifMatch);
} // namespace ft
