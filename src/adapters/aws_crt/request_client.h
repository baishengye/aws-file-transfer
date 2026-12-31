#pragma once
#include <atomic>
#include <functional>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <string>

namespace ft::crt {
struct Response {
    int status = 0;
    int error = 0;
    bool socketClosed = false;
    bool connectionRefused = false;
    bool bufferLimit = false;
    // CRT 的完成回调在部分错误下清空 HTTP 状态。遥测只用于选择重试策略，不能据此判定成功。
    int observedStatus = 0;
    bool interrupted = false;
    bool serverBusy = false;
    int retryAfterMillis = 0;
    std::string body;
    std::string etag;
    std::string contentRange;
    std::string contentLength;
};

/// 受接收窗口约束的响应流。调用线程决定何时继续读，不会把完整大文件缓存在内存中。
class GetStream {
public:
    Response headers;
    virtual ~GetStream() = default;
    virtual bool read(std::string& out, size_t size, bool last, std::atomic<uint32_t>* progress) = 0;
};

/// 基于 AWS CRT 的单请求适配器。调用者持有客户端直到所有请求及回调退出。
class RequestClient {
public:
    RequestClient(const char* endpoint, const char* region, const char* systemCA,
                  const char* id, const char* secret, const char* token);
    ~RequestClient();
    // 只使用 HTTP 连接和平台信任库，无静态凭证、默认凭证链、自动签名或跳转。
    RequestClient(const std::string& origin, const char* ca);
    std::unique_ptr<GetStream> openGet(const std::string& path, const std::string& range,
                                       const std::string& ifMatch = {}) const;
    /// PUT 请求体由工作线程按需填充，tick 在等待可写和响应期间也可中断任务。
    Response putStream(const std::string& path, const char* const* headers, uint32_t count, uint64_t size,
                       const std::function<size_t(char*, size_t, uint64_t)>& read,
                       const std::function<void(uint64_t)>& tick) const;
    RequestClient(const RequestClient&) = delete;
    RequestClient& operator=(const RequestClient&) = delete;

    /// 汇总已完成 HTTP 请求的时间区间得到实际并发峰值。等待工作线程结束后调用。
    /// 返回零表示没有完整的时间数据。
    std::size_t peakInFlight() const;

    /// path 包含已编码的桶、对象键和可选查询。检查传输错误和 HTTP 状态后再处理正文。
    /// 错误 XML 也可能含敏感字段，禁止记录原始正文。
    Response request(const std::string& operation, const std::string& method,
                     const std::string& path, const std::string& body = {},
                     const std::string& range = {}, const std::string& ifMatch = {},
                     bool anonymous = false, bool assume = false,
                     std::atomic<uint32_t>* transferred = nullptr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace ft::crt
