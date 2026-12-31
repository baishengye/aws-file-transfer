#pragma once
#include "request_client.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <string_view>

namespace ft::crt {

// 只接受可在本次短重试预算内兑现的秒数。过长、日期格式或非法值交由宿主稍后恢复，
// 避免误读服务端限流窗口，或让一次任务长时间占用并发名额。
inline int retryAfterMillis(std::string_view header) {
    if (header.empty()) return -1;
    unsigned seconds = 0;
    const auto end = header.data() + header.size();
    const auto parsed = std::from_chars(header.data(), end, seconds);
    if (parsed.ec != std::errc{} || parsed.ptr != end || seconds > 2) return -1;
    return static_cast<int>(seconds * 1000);
}

// 只重放相同的只读请求或同一上传会话内相同片号、相同内容的 UploadPart。
// 该函数仅供分片适配器使用。创建、合并、中止、整文件读写均没有自动重试。
template<class Send, class Wait>
Response multipartRequest(std::string_view operation, std::string_view method,
                          std::string_view range, std::string_view etag, Send send, Wait wait) {
    const bool partial = operation == "GetObject" && method == "GET" && !range.empty() && !etag.empty();
    const bool replayable = partial || (operation == "UploadPart" && method == "PUT") ||
        (operation == "ListParts" && method == "GET") || (operation == "HeadObject" && method == "HEAD");
    for (unsigned attempt = 0;; ++attempt) {
        auto reply = send();
        if (!replayable || attempt >= 2 || reply.bufferLimit || reply.retryAfterMillis < 0) return reply;

        // 优先尊重 HTTP 的明确答复。403、412、忽略 Range 的 200 和内容校验失败都不应被掩盖。
        const int status = reply.status != 0 ? reply.status : reply.observedStatus;
        const bool busy = status == 408 || status == 429 || status == 500 || status == 502 ||
                          status == 503 || status == 504 || (!status && reply.serverBusy);
        const bool dropped = reply.interrupted && (!status || status == (partial ? 206 : 200));
        if (!busy && !dropped) return reply;
        if (dropped && partial && !reply.etag.empty() && reply.etag != etag) return reply;

        // 反压期间不保留上次失败的响应体。唤醒后由调用方重新检查凭证有效期并签名。
        const auto delay = std::max(attempt ? 200 : 100, reply.retryAfterMillis);
        reply = {};
        wait(std::chrono::milliseconds(delay));
    }
}
} // namespace ft::crt
