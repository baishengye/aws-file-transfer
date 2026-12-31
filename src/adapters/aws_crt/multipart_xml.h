#pragma once

#include "domain/recovery.h"
#include <cstdint>
#include <string>

namespace ft::mp {

/// 以下解析及构造函数遇到无效数据抛出 std::runtime_error，错误消息不含响应正文。
/// 返回原始上传会话标识。仅在拼装查询参数时调用 encodeUploadId()。
std::string parseUploadId(const std::string& body);

/// 校验合并结果的根元素和对象 ETag，防止将 HTTP 200 中的错误正文当成成功。
std::string parseCompletion(const std::string& body);

/// 按请求时的原始会话标识、上一页标记和计划最大片号校验一页 ListParts。
/// 整页成功后才合并回执。末页返回 0，否则返回下一次请求的 part-number-marker。
uint32_t parseListPage(const std::string& body, const std::string& uploadId, uint32_t previous,
                       uint32_t maxPart, ft::Receipts& output);

/// 将完整的、有序的分片回执序列化为 CompleteMultipartUpload 的请求正文。
std::string completionBody(const ft::Receipts& ordered);

/// 对原始上传会话标识按字节执行一次查询参数编码，包括斜杠和加号。
std::string encodeUploadId(const std::string& id);

/// 校验带双引号的强 ETag，包含引号时最多 255 字节。
bool validETag(const std::string& tag);

/// 仅识别明确的签名或令牌过期响应；无权限、签名错误等不会自动触发续签。
bool isExpiredUrl(const std::string& body) noexcept;

/// 仅识别错误根元素下唯一的 ExpiredToken。错误描述、嵌套字段或损坏的 XML 均不能触发续签。
bool isExpiredToken(const std::string& body) noexcept;

} // namespace ft::mp
