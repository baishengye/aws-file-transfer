// 编译生产重试策略，用可控响应和虚拟等待核对实际调用次数，不连接设备或网络。
#include "adapters/aws_crt/multipart_retry.h"
#include <cassert>
#include <stdexcept>
#include <vector>

using ft::crt::Response;
using ft::crt::multipartRequest;
using ft::crt::retryAfterMillis;
using std::string_view;

namespace {
constexpr auto tag = "\"version-A\"";
constexpr auto range = "bytes=0-5242879";

// 首次失败后立即成功。若不允许重试，应原样交还首次错误。
void check(const Response& failed, int delay, string_view op = "GetObject",
           string_view method = "GET", string_view bytes = range, string_view version = tag) {
    int calls = 0, waited = 0;
    auto result = multipartRequest(op, method, bytes, version, [&] {
        if (++calls == 1) return failed;
        Response ok;
        ok.status = 206;
        ok.body = "new";
        return ok;
    }, [&](auto duration) {
        assert(calls == 1 && !waited);
        waited = static_cast<int>(duration.count());
    });
    assert(waited == delay && calls == (delay ? 2 : 1));
    assert(result.status == (delay ? 206 : failed.status));
    assert(result.body == (delay ? "new" : failed.body));
}

void operations() {
    Response failed;
    failed.status = 503;
    check(failed, 100, "UploadPart", "PUT", "", "");
    check(failed, 100, "ListParts", "GET", "", "");
    check(failed, 100, "HeadObject", "HEAD", "", "");
    check(failed, 100);
    check(failed, 0, "GetObject", "GET", "", tag);
    check(failed, 0, "GetObject", "GET", range, "");
    check(failed, 0, "PutObject", "PUT");
    check(failed, 0, "CreateMultipartUpload", "POST");
    check(failed, 0, "CompleteMultipartUpload", "POST");
    check(failed, 0, "AbortMultipartUpload", "DELETE");
    check(failed, 0, "UploadPart", "POST");
}

void statusCodes() {
    Response failed;
    failed.error = 1;
    for (int code : {408, 429, 500, 502, 503, 504}) {
        failed.status = code;
        check(failed, 100);
        failed.status = 0;
        failed.observedStatus = code;
        check(failed, 100);
    }
    failed.observedStatus = 0;
    check(failed, 0); // 未分类的底层错误（包括证书校验失败）不得猜测成断流。
    failed.serverBusy = true;
    check(failed, 100);
    for (int code : {200, 301, 400, 401, 403, 404, 409, 412, 416, 501}) {
        failed.status = code;
        check(failed, 0);
        failed.status = 0;
        failed.observedStatus = code;
        check(failed, 0);
    }
}

void interrupted() {
    Response failed;
    failed.error = 1;
    failed.interrupted = true;
    check(failed, 100);
    failed.observedStatus = 206;
    failed.body = "partial";
    failed.etag = tag;
    check(failed, 100);
    failed.etag = "\"version-B\"";
    check(failed, 0);
    failed.etag = tag;
    failed.bufferLimit = true;
    check(failed, 0);
    failed.bufferLimit = false;
    failed.status = 200;
    check(failed, 0);
    failed.status = 412;
    check(failed, 0);
}

void throttled() {
    Response failed;
    failed.status = 429;
    for (auto header : {"", "-1", "1.5", "3", "999999999999999999", "1s", "Wed, 21 Oct 2026 07:28:00 GMT"}) {
        failed.retryAfterMillis = retryAfterMillis(header);
        assert(failed.retryAfterMillis == -1);
        check(failed, 0);
    }
    failed.retryAfterMillis = retryAfterMillis("0");
    check(failed, 100);
    failed.retryAfterMillis = retryAfterMillis("1");
    check(failed, 1000);
    failed.retryAfterMillis = retryAfterMillis("2");
    check(failed, 2000);
}

void budget() {
    int calls = 0;
    std::vector<int> waits;
    const auto reply = multipartRequest("GetObject", "GET", range, tag, [&] {
        Response failed;
        failed.status = ++calls == 3 ? 429 : 503;
        return failed;
    }, [&](auto duration) { waits.push_back(static_cast<int>(duration.count())); });
    assert(reply.status == 429 && calls == 3);
    assert((waits == std::vector<int>{100, 200}));

    // 退避期间凭证过期，第二次发出请求之前必须结束，交由宿主续签。
    int checks = 0;
    try {
        multipartRequest("UploadPart", "PUT", "", "", [&] {
            if (++checks > 1) throw std::runtime_error("expired");
            return reply;
        }, [](auto) {});
        assert(false);
    } catch (const std::runtime_error&) {
        assert(checks == 2);
    }
}
} // namespace

int main(int argc, char** argv) {
    assert(argc == 2);
    const string_view mode = argv[1];
    if (mode == "operations") operations();
    else if (mode == "status") statusCodes();
    else if (mode == "interrupted") interrupted();
    else if (mode == "throttled") throttled();
    else if (mode == "budget") budget();
    else return 1;
}
