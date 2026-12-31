#include "ports/object_request.h"
#include "request_client.h"
#include <utility>

namespace ft {
ObjectReply requestObject(const ft_s3_target& target, bool put, const std::string& path,
                          const std::string& body, const std::string& ifMatch) {
    // 只使用本次调用显式提供的临时凭证，禁止自动寻找本机账号或配置文件。
    crt::RequestClient client(target.endpoint, target.region, target.system_ca_directory,
                              target.access_key_id, target.secret_access_key, target.session_token);
    auto result = client.request(put ? "PutObject" : "GetObject", put ? "PUT" : "GET",
                                 path, body, {}, ifMatch);
    return {result.status, result.error != 0, result.bufferLimit, std::move(result.etag),
            std::move(result.body), std::move(result.contentLength)};
}
} // namespace ft
