// 只链接诊断头文件和内存中的请求队列。任意多发、漏发、越界路径或权限混用均使测试失败。
#include "probes/minio_play.h"

#include <cassert>
#include <deque>
#include <utility>

namespace {
using namespace probe::play;
const std::string run = "0123456789abcdef0123456789abcdef";
const std::string ca = "/system/etc/security/certificates";
const std::string bucket = "/ft-" + run;
const std::string object = bucket + "/" + run + "/data";
const std::string upload = "id%2B%2F%3D";
const std::string abortPath = object + "?uploadId=" + upload;
const std::string token = "<SessionToken>test+/=</SessionToken>";
const std::string xml = "<Credentials><AccessKeyId>test-id</AccessKeyId>"
    "<SecretAccessKey>test-secret</SecretAccessKey>" + token +
    "<Expiration>2030-01-01T00:00:00Z</Expiration></Credentials>";
const Grant grant{"test-id", "test-secret", "test+/=", "2030-01-01T00:00:00Z"};

struct Expected {
    std::string operation, method, path;
    int status;
    int error = 0;
    std::string body = {};
};
std::deque<Expected> requests;
void issue(const std::string& body = xml, int status = 200, int error = 0) {
    requests.push_back({"AssumeRole", "POST", "/", status, error, body});
}

// 错误不能携带临时密钥、令牌或服务端原始 XML。
template<typename F>
void rejected(F call, const std::string& message) {
    try {
        call();
        assert(false);
    } catch (const std::runtime_error& ex) {
        assert(ex.what() == message);
        assert(requests.empty());
    }
}

void targets() {
    for (const auto& id : {std::string(), run.substr(1), run + "0", "/" + run.substr(1),
                           "A" + run.substr(1), run.substr(1) + "?", std::string(32, '\0')}) {
        rejected([&] { authorize(ca, id, true); }, "invalid target");
        rejected([&] { cleanup(ca, id); }, "invalid target");
    }
    rejected([] { authorize("relative", run, true); }, "invalid target");
}

void grants() {
    issue(xml, 403);
    rejected([] { authorize(ca, run, true); }, "grant failed");
    issue(xml, 200, 1);
    rejected([] { cleanup(ca, run); }, "grant failed");
    issue(xml + std::string(128 * 1024, ' '));
    rejected([] { authorize(ca, run, true); }, "grant failed");
    for (const std::string& field : {std::string(), token + token, std::string("<SessionToken></SessionToken>"),
                                   std::string("<SessionToken>a\nb</SessionToken>"),
                                   std::string("<SessionToken><nested/></SessionToken>")}) {
        issue(std::string(xml).replace(xml.find(token), token.size(), field));
        rejected([] { authorize(ca, run, true); }, "invalid grant");
    }
    issue(xml + xml);
    rejected([] { cleanup(ca, run); }, "invalid grant");
}

void create() {
    // 发生桶名冲突或收到不确定的响应时，严禁自动删除可能由别人创建的桶。
    for (int status : {409, 200}) {
        issue();
        requests.push_back({"CreateBucket", "PUT", bucket, status, status == 200 ? 1 : 0});
        rejected([] { authorize(ca, run, true); }, "create bucket failed");
    }
    issue();
    requests.push_back({"CreateBucket", "PUT", bucket, 200});
    assert(authorize(ca, run, true) == grant);
    issue();
    assert(authorize(ca, run, false) == grant);
}

void removeObject() {
    issue();
    requests.push_back({"DeleteObject", "DELETE", object, 204});
    requests.push_back({"DeleteBucket", "DELETE", bucket, 204});
    requests.push_back({"HeadBucket", "HEAD", bucket, 404});
    assert(cleanup(ca, run));
}

void retryCleanup() {
    // 首次失败即停，下次从头重试。404 对已经清理的资源是可接受的响应。
    const Expected sequence[] = {
        {"AbortMultipartUpload", "DELETE", abortPath, 204},
        {"DeleteObject", "DELETE", object, 204},
        {"DeleteBucket", "DELETE", bucket, 204},
        {"HeadBucket", "HEAD", bucket, 404}
    };
    for (int i = 0; i < 4; ++i) {
        issue();
        requests.insert(requests.end(), sequence, sequence + i + 1);
        if (i == 1) requests.back().error = 1;
        else requests.back().status = i == 3 ? 200 : 409;
        assert(!cleanup(ca, run, upload));
        assert(requests.empty());
    }
    issue();
    for (auto step : sequence) {
        step.status = 404;
        requests.push_back(step);
    }
    assert(cleanup(ca, run, upload));
}
} // namespace

namespace ft::crt {
struct RequestClient::Impl { bool issuer; };
RequestClient::RequestClient(const char* url, const char* area, const char* trust,
                             const char* id, const char* secret, const char* session)
    : impl_(new Impl{!*session}) {
    assert(std::string(url) == "https://play.min.io" && std::string(area) == "us-east-1");
    assert(ca == trust && *id && *secret);
    if (!impl_->issuer) assert(grant[0] == id && grant[1] == secret && grant[2] == session);
}
RequestClient::~RequestClient() = default;
Response RequestClient::request(const std::string& operation, const std::string& method,
                                const std::string& path, const std::string& body,
                                const std::string& range, const std::string& ifMatch,
                                bool anonymous, bool assume, std::atomic<uint32_t>* transferred) const {
    assert(!transferred);
    assert(!requests.empty());
    auto step = std::move(requests.front());
    requests.pop_front();
    assert(operation == step.operation && method == step.method && path == step.path);
    assert(!anonymous && assume == impl_->issuer && assume == (operation == "AssumeRole"));
    assert(body == (assume ? "Action=AssumeRole&Version=2011-06-15&DurationSeconds=900" : ""));
    assert(range.empty() && ifMatch.empty());
    Response response;
    response.status = step.status;
    response.error = step.error;
    response.body = std::move(step.body);
    return response;
}
} // namespace ft::crt

int main(int argc, char** argv) {
    assert(argc == 2);
    const std::string scenario = argv[1];
    if (scenario == "targets") targets();
    else if (scenario == "grants") grants();
    else if (scenario == "create") create();
    else if (scenario == "remove") removeObject();
    else if (scenario == "retry") retryCleanup();
    else assert(false);
    assert(requests.empty());
}
