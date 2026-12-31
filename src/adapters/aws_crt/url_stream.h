// request_client.cpp 的私有 HTTP 实现。只构造原始 GET，无额外签名或重定向。
// 事件线程只做有限缓冲，不能等待磁盘或宿主，否则多个并发连接会互相阻塞。
namespace {
class UrlStream final : public GetStream {
    static constexpr size_t window = 256 * 1024;
    std::mutex mutex_;
    std::condition_variable changed_;
    aws_http_connection* connection_ = nullptr;
    aws_http_stream* stream_ = nullptr;
    bool setup_ = false, shutdown_ = false, main_ = false, done_ = false;
    int error_ = 0;
    std::string pending_;
    size_t offset_ = 0;

    static void setup(aws_http_connection* c, int, void* ctx) {
        auto& s = *static_cast<UrlStream*>(ctx);
        std::lock_guard<std::mutex> lock(s.mutex_);
        s.connection_ = c;
        s.setup_ = true;
        s.changed_.notify_one();
    }
    static void shutdown(aws_http_connection*, int, void* ctx) {
        auto& s = *static_cast<UrlStream*>(ctx);
        std::lock_guard<std::mutex> lock(s.mutex_);
        s.shutdown_ = true;
        s.changed_.notify_one();
    }
    static int fields(aws_http_stream*, aws_http_header_block block, const aws_http_header* h, size_t n, void* ctx) {
        if (block != AWS_HTTP_HEADER_BLOCK_MAIN) return AWS_OP_SUCCESS;
        auto& s = *static_cast<UrlStream*>(ctx);
        try {
            for (size_t i = 0; i < n; ++i) {
                auto matches = [&](const char* key) { return aws_byte_cursor_eq_c_str_ignore_case(&h[i].name, key); };
                auto* dest = matches("Content-Length") ? &s.headers.contentLength :
                             matches("Content-Range") ? &s.headers.contentRange :
                             matches("ETag") ? &s.headers.etag : nullptr;
                if (dest) {
                    if (!dest->empty() || !h[i].value.len || h[i].value.len > 1024)
                        return aws_raise_error(AWS_ERROR_INVALID_ARGUMENT);
                    dest->assign(reinterpret_cast<const char*>(h[i].value.ptr), h[i].value.len);
                }
            }
            return AWS_OP_SUCCESS;
        } catch (...) { return aws_raise_error(AWS_ERROR_OOM); }
    }
    static int headersDone(aws_http_stream* stream, aws_http_header_block block, void* ctx) {
        if (block != AWS_HTTP_HEADER_BLOCK_MAIN) return AWS_OP_SUCCESS;
        auto& s = *static_cast<UrlStream*>(ctx);
        std::lock_guard<std::mutex> lock(s.mutex_);
        if (aws_http_stream_get_incoming_response_status(stream, &s.headers.status)) return AWS_OP_ERR;
        s.main_ = true;
        s.changed_.notify_one();
        return AWS_OP_SUCCESS;
    }
    static int received(aws_http_stream*, const aws_byte_cursor* data, void* ctx) {
        auto& s = *static_cast<UrlStream*>(ctx);
        std::lock_guard<std::mutex> lock(s.mutex_);
        try {
            if (data->len > window - (s.pending_.size() - s.offset_))
                return aws_raise_error(AWS_ERROR_SHORT_BUFFER);
            if (s.pending_.size() + data->len > window) {
                s.pending_.erase(0, s.offset_);
                s.offset_ = 0;
            }
            if (data->len) s.pending_.append(reinterpret_cast<const char*>(data->ptr), data->len);
            s.changed_.notify_one();
            return AWS_OP_SUCCESS;
        } catch (...) { return aws_raise_error(AWS_ERROR_OOM); }
    }
    static void complete(aws_http_stream*, int error, void* ctx) {
        auto& s = *static_cast<UrlStream*>(ctx);
        std::lock_guard<std::mutex> lock(s.mutex_);
        s.error_ = error;
        s.done_ = true;
        s.changed_.notify_one();
    }
public:
    ~UrlStream() override {
        // 即使只读取了探测响应头，也要终止连接并等全部流回调退出。
        if (connection_) {
            aws_http_connection_close(connection_);
            if (stream_) aws_http_stream_release(stream_);
            aws_http_connection_release(connection_);
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait(lock, [&] { return shutdown_; });
        }
    }

    void open(aws_allocator* alloc, aws_client_bootstrap* bootstrap, const aws_uri& uri,
              const aws_tls_connection_options* tls, const std::string& path,
              const std::string& range, const std::string& match) {
        aws_socket_options socket{};
        socket.type = AWS_SOCKET_STREAM;
        socket.domain = AWS_SOCKET_IPV4;
        socket.connect_timeout_ms = 5000;
        aws_http_client_connection_options opt{};
        opt.self_size = sizeof(opt);
        opt.allocator = alloc;
        opt.bootstrap = bootstrap;
        opt.host_name = *aws_uri_host_name(&uri);
        opt.port = aws_uri_port(&uri);
        if (!opt.port) opt.port = tls ? 443 : 80;
        opt.socket_options = &socket;
        opt.tls_options = tls;
        opt.manual_window_management = true;
        opt.initial_window_size = window;
        opt.user_data = this;
        opt.on_setup = setup;
        opt.on_shutdown = shutdown;
        opt.response_first_byte_timeout_ms = 30000;
        proxy_env_var_settings proxy{};
        proxy.env_var_type = AWS_HPEV_DISABLE;
        opt.proxy_ev_settings = &proxy;
        if (aws_http_client_connect(&opt)) return;
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [&] { return setup_; });
        if (!connection_) return;
        lock.unlock();
        std::unique_ptr<aws_http_message, decltype(&aws_http_message_release)> msg(
            aws_http_message_new_request(alloc), aws_http_message_release);
        if (!msg || aws_http_message_set_request_method(msg.get(), aws_byte_cursor_from_c_str("GET")) ||
            aws_http_message_set_request_path(msg.get(), bytes(path)) ||
            addHeader(msg.get(), "Host", *aws_uri_authority(&uri)) ||
            (!range.empty() && addHeader(msg.get(), "Range", bytes(range))) ||
            (!match.empty() && addHeader(msg.get(), "If-Match", bytes(match)))) return;
        aws_http_make_request_options options{};
        options.self_size = sizeof(options);
        options.request = msg.get();
        options.user_data = this;
        options.on_response_headers = fields;
        options.on_response_header_block_done = headersDone;
        options.on_response_body = received;
        options.on_complete = complete;
        stream_ = aws_http_connection_make_request(connection_, &options);
        if (!stream_ || aws_http_stream_activate(stream_)) return;
        lock.lock();
        changed_.wait_for(lock, std::chrono::seconds(30), [&] { return main_ || done_; });
        if (!main_) {
            // 先等连接停下，防止迟到的响应头与调用者读取状态并发。
            lock.unlock();
            aws_http_connection_close(connection_);
            lock.lock();
            changed_.wait(lock, [&] { return done_; });
            headers.status = 0;
        } else if (headers.status == 400 || headers.status == 403) {
            // 仅用完整、长度受限的 S3 错误体识别明确过期，不输出服务端正文。
            changed_.wait_for(lock, std::chrono::seconds(10), [&] { return done_ || pending_.size() > 65536; });
            if (done_ && !error_ && pending_.size() <= 65536) headers.body = pending_;
        }
    }

    bool read(std::string& out, size_t size, bool last, std::atomic<uint32_t>* progress) override {
        out.clear();
        out.reserve(size);
        std::unique_lock<std::mutex> lock(mutex_);
        while (out.size() < size) {
            if (!changed_.wait_for(lock, std::chrono::seconds(30), [&] { return done_ || pending_.size() > offset_; }))
                return false;
            const auto n = std::min(size - out.size(), pending_.size() - offset_);
            if (!n) return false;
            out.append(pending_, offset_, n);
            offset_ += n;
            if (progress) progress->store(static_cast<uint32_t>(out.size()), std::memory_order_relaxed);
            lock.unlock();
            aws_http_stream_update_window(stream_, n);
            lock.lock();
        }
        if (!last) return true;
        // 最后一段只有在 HTTP 完整结束且实际长度完全匹配后才可以落盘。
        return changed_.wait_for(lock, std::chrono::seconds(30), [&] { return done_ || pending_.size() > offset_; }) &&
               done_ && !error_ && pending_.size() == offset_;
    }
};
} // namespace
