#include "transport.h"
#include <aws/common/error.h>

namespace probe {
namespace {
constexpr char endpointUrl[] = "http://127.0.0.1:19640";
constexpr char bucketPath[] = "/ft-harmony-test/";
} // namespace

// 固定测试账号仅供本机临时服务使用，与业务凭证隔离。
Transport::Transport() : client_(std::make_unique<ft::crt::RequestClient>(
    endpointUrl, "us-east-1", "", "ft-local-test", "ft-local-test-only-2026", "")) {}

Transport::Transport(const std::string& id, const std::string& secret, const std::string& token) {
    if (!id.empty() && !secret.empty() && !token.empty()) {
        client_ = std::make_unique<ft::crt::RequestClient>(endpointUrl, "us-east-1", "", id.c_str(),
                                                          secret.c_str(), token.c_str());
    }
}

Transport::~Transport() = default;
std::size_t Transport::peakInFlight() const { return client_ ? client_->peakInFlight() : 0; }

Response Transport::request(const std::string& operation, const std::string& method,
                            const std::string& path, const std::string& body,
                            const std::string& range, const std::string& ifMatch, bool anonymous) const {
    const bool assume = operation == "AssumeRole" && path == "/" && method == "POST" && !anonymous;
    if (!client_ || (!assume && path.find(bucketPath) != 0)) {
        Response result;
        result.error = AWS_ERROR_INVALID_ARGUMENT;
        return result;
    }
    return client_->request(operation, method, path, body, range, ifMatch, anonymous, assume);
}
} // namespace probe
