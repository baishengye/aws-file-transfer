#pragma once
#include "domain/recovery.h"
#include "file_transfer_multipart.h"
#include <atomic>
#include <memory>

namespace ft::mp {
/// 请求失败只带稳定状态码，不跨边界传递响应正文、签名或底层异常消息。
struct Failure { ft_status status; };
inline void require(bool ok, ft_status status) { if (!ok) throw Failure{status}; }

/// 传输端口绑定一次执行的目标和临时凭证。只有 send、read 会被并发调用。
/// transferred 由调度器持有，只允许在本次 send/read 期间更新。单片不超过 8 MiB。
/// 响应校验由适配器负责，任务时序、分片预算和数据库提交由调用线程管理。
struct Transport {
    virtual ~Transport() = default;
    virtual std::string create() = 0;
    virtual Receipts list(const std::string& session, uint32_t count) = 0;
    virtual std::string send(const std::string& session, uint32_t number, const std::string& data,
                             std::atomic<uint32_t>* transferred) = 0;
    /// 仅当请求未发出或服务端明确因令牌过期拒绝时，才可抛出 Failure{FT_EXPIRED}。
    /// 其他无法核实结果的错误必须保留 FINALIZING，禁止再次发送合并请求。
    virtual std::string complete(const std::string& session, const Receipts& ordered) = 0;
    virtual void abort(const std::string& session) = 0;
    virtual Receipt head() = 0;
    // 服务端无法安全复用区间时，只在当前连接内顺序读取，重启从头开始。
    virtual bool sequential() const { return false; }
    virtual std::string read(const PartPlan& plan, uint32_t number, const std::string& etag,
                             std::atomic<uint32_t>* transferred = nullptr) = 0;
    virtual uint32_t peak() const = 0;
};

/// 生产实现通过 CRT 提供。离线测试在链接时替换这三个入口，不访问网络。
std::unique_ptr<Transport> connect(const ft_s3_target& target, const std::string& path);
std::unique_ptr<Transport> connectUrl(const std::string& origin, const std::string& path, const char* ca);
/// 单次 PUT 独立于分片协议，复用 HTTP 连接能力和进度结构。
void putUrl(const std::string& origin, const std::string& path, const char* ca, int fd,
            const char* const* headers, uint32_t count, const std::atomic<bool>& canceled,
            ft_transfer_progress& progress, ft_progress_callback callback, void* context);
std::string digest(const std::string& bytes);
std::string sourceIdentity(int fd);
} // namespace ft::mp
