#pragma once

#include "adapters/aws_crt/request_client.h"
#include <cstddef>
#include <memory>
#include <string>

namespace probe {

using Response = ft::crt::Response;

// 仅连接经 USB 转发的回环测试服务。请在工作线程发起请求，销毁前等待所有线程退出。
// 独立的匿名健康检查与此客户端不得同时运行。
class __attribute__((visibility("default"))) Transport {
public:
    Transport();
    // 只接受本机测试服务签发的完整临时凭证，缺少字段时不回退到其他账号。
    Transport(const std::string& id, const std::string& secret, const std::string& token);
    ~Transport();
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;

    // 根据本实例已完成请求的 CRT HTTP 时间区间计算并发峰值。
    // 等待工作线程退出后再查询，返回零表示缺少完整测量数据。
    std::size_t peakInFlight() const;

    // path 包含已编码的桶名、对象键和可选查询参数。错误响应可能包含 XML。
    // 必须同时检查 error 和 status，禁止记录响应正文。
    Response request(const std::string& operation, const std::string& method,
                     const std::string& path, const std::string& body = {},
                     const std::string& range = {}, const std::string& ifMatch = {},
                     bool anonymous = false) const;

private:
    std::unique_ptr<ft::crt::RequestClient> client_;
};

} // namespace probe
