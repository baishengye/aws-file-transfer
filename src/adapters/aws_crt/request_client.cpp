#include "request_client.h"
#include "file_transfer_multipart.h"
#include "multipart_retry.h"
#include <aws/io/tls_channel_handler.h>

#include <aws/auth/credentials.h>
#include <aws/cal/hash.h>
#include <aws/common/encoding.h>
#include <aws/common/error.h>
#include <aws/common/uri.h>
#include <aws/http/http.h>
#include <aws/http/connection.h>
#include <aws/io/socket.h>
#include <aws/http/proxy.h>
#include <aws/http/request_response.h>
#include <aws/io/channel_bootstrap.h>
#include <aws/io/io.h>
#include <aws/io/stream.h>
#include <aws/s3/s3.h>
#include <aws/s3/s3_client.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>
#include <vector>
#include <string_view>

namespace ft::crt {
namespace {
constexpr size_t maxBytes = FT_S3_RESPONSE_LIMIT;
std::mutex libraryMutex;
unsigned libraryUsers = 0;

aws_byte_cursor bytes(const std::string& value) {
    return aws_byte_cursor_from_array(value.data(), value.size());
}

Response failed(int error = aws_last_error_or_unknown_error()) {
    Response response;
    response.error = error;
    return response;
}

int addHeader(aws_http_message* message, const char* name, aws_byte_cursor value) {
    aws_http_header header{};
    header.name = aws_byte_cursor_from_c_str(name);
    header.value = value;
    return aws_http_message_add_header(message, header);
}

void readHeader(const aws_http_headers* headers, const char* name, std::string& target) {
    const auto key = aws_byte_cursor_from_c_str(name);
    aws_byte_cursor value{};
    if (aws_http_headers_has(headers, key) && !aws_http_headers_get(headers, key, &value) && value.len) {
        target.assign(reinterpret_cast<const char*>(value.ptr), value.len);
    }
}

struct Timing {
    std::mutex mutex;
    std::vector<std::pair<uint64_t, int>> events;
    bool incomplete = false;
};

struct Call {
    Timing& timing;
    bool ranged;
    std::atomic<uint32_t>* transferred;
    std::mutex mutex;
    std::condition_variable changed;
    bool finished = false;
    bool shutdown = false;
    Response response;
};

// DEFAULT 请求通常只在结束时汇报整个响应体。仅累加私有 CRT 流钩子的增量，忽略其原有汇总。
void onProgress(aws_s3_meta_request*, const aws_s3_meta_request_progress* value, void* data) {
    if (value->content_length || !value->bytes_transferred) return;
    auto& call = *static_cast<Call*>(data);
    call.transferred->fetch_add(static_cast<uint32_t>(value->bytes_transferred), std::memory_order_relaxed);
}

void onTelemetry(aws_s3_meta_request*, aws_s3_request_metrics* metrics, void* data) {
    auto& call = *static_cast<Call*>(data);
    auto& timing = call.timing;
    std::lock_guard<std::mutex> lock(timing.mutex);
    // 500/502/503/504 在 CRT 完成回调中可能只剩错误码。遥测保留原始状态与限流时长，
    // 不复制或记录其他头。即使缺少计时指标，重试决策也必须尊重服务端拒绝。
    int status = 0;
    if (!aws_s3_request_metrics_get_response_status_code(metrics, &status)) {
        call.response.observedStatus = status;
        aws_http_headers* headers = nullptr;
        if (status >= 400 && !aws_s3_request_metrics_get_response_headers(metrics, &headers)) {
            const auto key = aws_byte_cursor_from_c_str("Retry-After");
            aws_byte_cursor value{};
            if (aws_http_headers_has(headers, key) && !aws_http_headers_get(headers, key, &value)) {
                call.response.retryAfterMillis = value.len ?
                    retryAfterMillis({reinterpret_cast<const char*>(value.ptr), value.len}) : -1;
            }
        }
    }
    uint64_t start = 0;
    uint64_t end = 0;
    if (aws_s3_request_metrics_get_send_start_timestamp_ns(metrics, &start) ||
        aws_s3_request_metrics_get_receive_end_timestamp_ns(metrics, &end) || start >= end) {
        timing.incomplete = true;
        return;
    }
    try {
        timing.events.emplace_back(start, 1);
        timing.events.emplace_back(end, -1);
    } catch (...) {
        // 统计异常只能使测量失效，不能影响传输结果或逃出 C 回调。
        timing.incomplete = true;
    }
}

int onHeaders(aws_s3_meta_request*, const aws_http_headers* headers, int status, void* data) {
    auto& call = *static_cast<Call*>(data);
    // 忽略 Range 的 200 响应不可用于分段写入，直接拒绝，避免再复制一份整对象正文。
    if (call.ranged && status == 200) return aws_raise_error(AWS_ERROR_INVALID_ARGUMENT);
    auto& response = call.response;
    try {
        readHeader(headers, "ETag", response.etag);
        readHeader(headers, "Content-Range", response.contentRange);
        readHeader(headers, "Content-Length", response.contentLength);
        return AWS_OP_SUCCESS;
    } catch (...) {
        return aws_raise_error(AWS_ERROR_OOM);
    }
}

int onBody(aws_s3_meta_request*, const aws_byte_cursor* buffer, uint64_t, void* data) {
    auto& body = static_cast<Call*>(data)->response.body;
    if (buffer->len > maxBytes - body.size()) return aws_raise_error(AWS_ERROR_OVERFLOW_DETECTED);
    try {
        if (buffer->len) body.append(reinterpret_cast<const char*>(buffer->ptr), buffer->len);
        return AWS_OP_SUCCESS;
    } catch (...) {
        return aws_raise_error(AWS_ERROR_OOM);
    }
}

void onFinish(aws_s3_meta_request*, const aws_s3_meta_request_result* result, void* data) {
    auto& call = *static_cast<Call*>(data);
    std::lock_guard<std::mutex> lock(call.mutex);
    call.response.status = result->response_status;
    call.response.error = result->error_code;
    call.response.socketClosed = result->response_status == 0 && result->error_code == AWS_IO_SOCKET_CLOSED;
    call.response.connectionRefused = result->response_status == 0 &&
                                      result->error_code == AWS_IO_SOCKET_CONNECTION_REFUSED;
    call.response.bufferLimit = result->error_code == AWS_ERROR_SHORT_BUFFER;
    switch (result->error_code) {
        case AWS_IO_SOCKET_CLOSED:
        case AWS_IO_SOCKET_CONNECTION_REFUSED:
        case AWS_IO_SOCKET_TIMEOUT:
        case AWS_IO_SOCKET_CONNECT_ABORTED:
        case AWS_IO_BROKEN_PIPE:
        case AWS_ERROR_HTTP_CONNECTION_CLOSED:
        case AWS_ERROR_HTTP_RESPONSE_FIRST_BYTE_TIMEOUT:
        case AWS_ERROR_S3_REQUEST_TIMEOUT:
            call.response.interrupted = true;
            break;
        case AWS_ERROR_S3_SLOW_DOWN:
        case AWS_ERROR_S3_INTERNAL_ERROR:
            call.response.serverBusy = true;
            break;
        default:
            break;
    }
    const auto* error = result->error_response_body;
    if (error && error->len && error->len <= 64 * 1024) {
        try {
            call.response.body.assign(reinterpret_cast<const char*>(error->buffer), error->len);
        } catch (...) {
            call.response.error = AWS_ERROR_OOM;
        }
    }
    call.finished = true;
    call.changed.notify_one();
}

void onShutdown(void* data) {
    auto& call = *static_cast<Call*>(data);
    std::lock_guard<std::mutex> lock(call.mutex);
    call.shutdown = true;
    call.changed.notify_one();
}
} // namespace

struct RequestClient::Impl {
    aws_allocator* allocator = aws_default_allocator();
    aws_uri endpoint{};
    aws_client_bootstrap* bootstrap = nullptr;
    aws_credentials_provider* provider = nullptr;
    aws_credentials_provider* guest = nullptr;
    aws_s3_client* client = nullptr;
    int error = 0;
    Timing timing;

    std::string region;
    aws_tls_ctx_options tlsOptions{};
    aws_tls_connection_options connection{};
    aws_tls_ctx* tls = nullptr;

    Impl(const char* url, const char* area, const char* ca, const char* id, const char* secret,
         const char* token) : region(area) {
        std::lock_guard<std::mutex> lock(libraryMutex);
        // 本动态库内多个请求可共享运行时，首个实例初始化，最后一个实例负责清理。
        if (libraryUsers++ == 0) aws_s3_library_init(allocator);
        // 仅清理预签名任务时，摘要仍需库初始化，但无需解析地址或打开网络。
        if (!url || !*url) { error = AWS_ERROR_INVALID_ARGUMENT; return; }
        aws_credentials_provider_static_options local{};
        if (!id) {
            if (!initialize(local, url, ca, true)) error = aws_last_error_or_unknown_error();
            return;
        }
        local.access_key_id = aws_byte_cursor_from_c_str(id);
        local.secret_access_key = aws_byte_cursor_from_c_str(secret);
        local.session_token = aws_byte_cursor_from_c_str(token);
        if (!initialize(local, url, ca)) error = aws_last_error_or_unknown_error();
    }

    bool initialize(const aws_credentials_provider_static_options& local, const char* endpointUrl, const char* ca, bool urlOnly = false) {
        const auto url = aws_byte_cursor_from_c_str(endpointUrl);
        if (aws_uri_init_parse(&endpoint, allocator, &url)) return false;
        aws_s3_client_bootstrap_options network{};
        network.event_loop_count = 2;
        bootstrap = aws_s3_client_bootstrap_default(allocator, &network);
        if (!bootstrap) return false;

        if (!urlOnly) {
            provider = aws_credentials_provider_new_static(allocator, &local);
            if (!provider) return false;
            guest = aws_credentials_provider_new_anonymous(allocator, nullptr);
            if (!guest) return false;
        }
        aws_s3_client_config config{};
        config.region = bytes(region);
        config.client_bootstrap = bootstrap;
        if (std::string_view(endpointUrl).find("https://") == 0) {
            if (!ca || !*ca) return false;
            aws_tls_ctx_options_init_default_client(&tlsOptions, allocator);
#if defined(FT_IOS_SYSTEM_TRUST)
            // iOS 由 Network.framework 按系统信任策略验证证书链和主机名。
            // 只接受约定的占位值，避免调用方误以为自定义目录会被加载。
            if (std::string_view(ca) != "/") return false;
#else
            if (aws_tls_ctx_options_override_default_trust_store_from_path(&tlsOptions, ca, nullptr))
                return false;
#endif
            tls = aws_tls_client_ctx_new(allocator, &tlsOptions);
            if (!tls) return false;
            aws_tls_connection_options_init_from_ctx(&connection, tls);
            config.tls_mode = AWS_MR_TLS_ENABLED;
            config.tls_connection_options = &connection;
        } else if (std::string_view(endpointUrl).find("http://") == 0) {
            // 协议只由本次传入的端点决定。HTTPS 初始化失败不会走到此分支。
            config.tls_mode = AWS_MR_TLS_DISABLED;
        } else {
            return false;
        }
        if (urlOnly) {
            // 直接连接 HTTPS 时必须显式设置主机名，供 SNI 和系统证书验证使用。
            return !tls || !aws_tls_connection_options_set_server_name(&connection, allocator,
                                                                         aws_uri_host_name(&endpoint));
        }
        // 禁止从进程环境隐式继承代理，保持请求路径可控。
        proxy_env_var_settings proxy{};
        proxy.env_var_type = AWS_HPEV_DISABLE;
        config.proxy_ev_settings = &proxy;
        aws_signing_config_aws signing{};
        aws_s3_init_default_signing_config(&signing, config.region, provider);
        config.signing_config = &signing;
        config.memory_limit_in_bytes = 256ULL * 1024 * 1024;
        config.throughput_target_gbps = 0.5;
        // 每个传输使用自己的 CRT 客户端，实际并行数由共享调度器分配。
        config.max_active_connections_override = FT_MAX_CONCURRENT_PARTS;
        config.retry_config.retry_mode = AWS_S3_RETRY_MODE_NONE;
        config.connect_timeout_ms = 5000;
        client = aws_s3_client_new(allocator, &config);
        return client != nullptr;
    }

    ~Impl() {
        std::lock_guard<std::mutex> lock(libraryMutex);
        if (client) aws_s3_client_release(client);
        if (tls) {
            aws_tls_connection_options_clean_up(&connection);
            aws_tls_ctx_release(tls);
        }
        if (tlsOptions.allocator) aws_tls_ctx_options_clean_up(&tlsOptions);
        if (guest) aws_credentials_provider_release(guest);
        if (provider) aws_credentials_provider_release(provider);
        if (bootstrap) aws_client_bootstrap_release(bootstrap);
        aws_uri_clean_up(&endpoint);
        if (--libraryUsers == 0) aws_s3_library_clean_up();
    }
};

RequestClient::RequestClient(const char* endpoint, const char* region, const char* systemCA,
                             const char* id, const char* secret, const char* token)
    : impl_(std::make_unique<Impl>(endpoint, region, systemCA, id, secret, token)) {}

RequestClient::~RequestClient() = default;

RequestClient::RequestClient(const std::string& origin, const char* ca)
    : impl_(std::make_unique<Impl>(origin.c_str(), "", ca, nullptr, nullptr, nullptr)) {}

#include "url_stream.h"

Response RequestClient::putStream(const std::string& path, const char* const* headers, uint32_t count, uint64_t size,
                                  const std::function<size_t(char*, size_t, uint64_t)>& read,
                                  const std::function<void(uint64_t)>& tick) const {
    if (impl_->error) return failed(impl_->error);
    UrlStream stream;
    return stream.put(impl_->allocator, impl_->bootstrap, impl_->endpoint, impl_->tls ? &impl_->connection : nullptr,
                      path, headers, count, size, read, tick);
}

std::unique_ptr<GetStream> RequestClient::openGet(const std::string& path, const std::string& range,
                                                 const std::string& ifMatch) const {
    auto stream = std::make_unique<UrlStream>();
    if (!impl_->error) {
        stream->open(impl_->allocator, impl_->bootstrap, impl_->endpoint, impl_->tls ? &impl_->connection : nullptr,
                     path, range, ifMatch);
    }
    return stream;
}

std::size_t RequestClient::peakInFlight() const {
    if (!impl_) return 0;
    auto& timing = impl_->timing;
    std::lock_guard<std::mutex> lock(timing.mutex);
    if (timing.incomplete) return 0;
    // 在相同时间点先处理结束再处理开始，避免把首尾相接的两个请求误计为并发。
    std::sort(timing.events.begin(), timing.events.end());
    std::size_t active = 0;
    std::size_t peak = 0;
    for (const auto& event : timing.events) {
        if (event.second < 0) --active;
        else peak = std::max(peak, ++active);
    }
    return peak;
}

Response RequestClient::request(const std::string& operation, const std::string& method,
                            const std::string& path, const std::string& body,
                            const std::string& range, const std::string& ifMatch, bool anonymous, bool assume,
                            std::atomic<uint32_t>* transferred) const {
    if (!impl_) return failed(AWS_ERROR_INVALID_ARGUMENT);
    if (impl_->error) return failed(impl_->error);
    if (path.empty() || path.find_first_of("\r\n") != std::string::npos ||
        body.size() > maxBytes || operation.empty()) return failed(AWS_ERROR_INVALID_ARGUMENT);

    auto* alloc = impl_->allocator;
    std::unique_ptr<aws_http_message, decltype(&aws_http_message_release)> message(
        aws_http_message_new_request(alloc), aws_http_message_release);
    if (!message || aws_http_message_set_request_method(message.get(), bytes(method)) ||
        aws_http_message_set_request_path(message.get(), bytes(path)) ||
        addHeader(message.get(), "Host", *aws_uri_authority(&impl_->endpoint)) ||
        (!range.empty() && addHeader(message.get(), "Range", bytes(range))) ||
        (!ifMatch.empty() && addHeader(message.get(), "If-Match", bytes(ifMatch)))) return failed();

    if (method == "PUT" || method == "POST") {
        if (addHeader(message.get(), "Content-Length", bytes(std::to_string(body.size())))) return failed();
    }
    if (operation == "CompleteMultipartUpload" &&
        addHeader(message.get(), "Content-Type", aws_byte_cursor_from_c_str("application/xml"))) return failed();

    aws_signing_config_aws signing{};
    aws_s3_init_default_signing_config(&signing, bytes(impl_->region),
                                       anonymous ? impl_->guest : impl_->provider);
    if (assume) {
        signing.service = aws_byte_cursor_from_c_str("sts");
        if (addHeader(message.get(), "Content-Type",
                      aws_byte_cursor_from_c_str("application/x-www-form-urlencoded"))) return failed();
    }
    // 对实际发送的字节计算摘要，使 SigV4 签名覆盖请求体。
    uint8_t digest[AWS_SHA256_LEN], hex[2 * AWS_SHA256_LEN + 1];
    auto digestBuf = aws_byte_buf_from_empty_array(digest, sizeof(digest));
    auto hexBuf = aws_byte_buf_from_empty_array(hex, sizeof(hex));
    const auto payload = bytes(body);
    if (!anonymous) {
        if (aws_sha256_compute(alloc, &payload, &digestBuf, 0)) return failed();
        const auto raw = aws_byte_cursor_from_buf(&digestBuf);
        if (aws_hex_encode(&raw, &hexBuf)) return failed();
        signing.signed_body_value = aws_byte_cursor_from_buf(&hexBuf);
    }

    Call call{impl_->timing, !range.empty(), transferred};
    aws_s3_meta_request_options options{};
    options.type = AWS_S3_META_REQUEST_TYPE_DEFAULT;
    options.operation_name = bytes(operation);
    options.signing_config = &signing;
    options.endpoint = &impl_->endpoint;
    options.message = message.get();
    if (!body.empty()) options.request_body = payload;
    options.user_data = &call;
    options.telemetry_callback = onTelemetry;
    if (transferred) options.progress_callback = onProgress;
    options.headers_callback = onHeaders;
    options.body_callback = onBody;
    options.finish_callback = onFinish;
    options.shutdown_callback = onShutdown;
    auto* request = aws_s3_client_make_meta_request(impl_->client, &options);
    if (!request) return failed();

    std::unique_lock<std::mutex> lock(call.mutex);
    const bool completed = call.changed.wait_for(lock, std::chrono::seconds(30), [&] { return call.finished; });
    lock.unlock();
    if (!completed) aws_s3_meta_request_cancel(request);
    aws_s3_meta_request_release(request);
    // finish 或取消后 CRT 仍可能持有请求体和回调上下文，必须等 shutdown 后才能释放。
    lock.lock();
    call.changed.wait(lock, [&] { return call.shutdown; });
    if (!completed) {
        auto timeout = failed(AWS_ERROR_COND_VARIABLE_TIMED_OUT);
        timeout.interrupted = true;
        timeout.observedStatus = call.response.observedStatus;
        timeout.retryAfterMillis = call.response.retryAfterMillis;
        return timeout;
    }
    return std::move(call.response);
}

} // namespace ft::crt
