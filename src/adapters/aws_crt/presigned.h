// 由 multipart.cpp 在 ft::mp 内部使用。预签名 GET 是只读能力，不能发起 HEAD 或对象写操作。
class UrlTransport final : public Transport {
    crt::RequestClient client_;
    const std::string path_;
    std::unique_ptr<crt::GetStream> sequential_;
    uint64_t nextOffset_ = 0;
    std::atomic<uint32_t> active_{0}, peak_{0};

    static uint64_t length(std::string_view value) {
        uint64_t n = 0;
        auto end = value.data() + value.size();
        auto parsed = std::from_chars(value.data(), end, n);
        require(parsed.ec == std::errc{} && parsed.ptr == end, FT_S3_FAILED);
        return n;
    }

    static void check(const crt::Response& reply, int expected) {
        if ((reply.status == 400 || reply.status == 403) && isExpiredUrl(reply.body)) throw Failure{FT_EXPIRED};
        if (reply.status == 416) throw Failure{FT_CHANGED};
        checkReply(reply, expected);
    }

    struct InFlight {
        UrlTransport& owner;
        explicit InFlight(UrlTransport& t) : owner(t) {
            const auto count = ++owner.active_;
            auto peak = owner.peak_.load();
            while (count > peak && !owner.peak_.compare_exchange_weak(peak, count)) {}
        }
        ~InFlight() { --owner.active_; }
    };

public:
    UrlTransport(const std::string& origin, const std::string& path, const char* ca)
        : client_(origin, ca), path_(path) {}

    // 保留传输端口的原有 ABI，预签名入口从不允许上传或远端清理。
    std::string create() override { throw Failure{FT_INVALID}; }
    Receipts list(const std::string&, uint32_t) override { throw Failure{FT_INVALID}; }
    std::string send(const std::string&, uint32_t, const std::string&, std::atomic<uint32_t>*) override {
        throw Failure{FT_INVALID};
    }
    std::string complete(const std::string&, const Receipts&) override { throw Failure{FT_INVALID}; }
    void abort(const std::string&) override { throw Failure{FT_INVALID}; }
    uint32_t peak() const override { return peak_.load(); }
    bool sequential() const override { return sequential_ != nullptr; }

    Receipt head() override {
        InFlight busy(*this);
        auto stream = client_.openGet(path_, "bytes=0-0");
        const auto& probe = stream->headers;
        if (probe.status == 206) {
            constexpr std::string_view prefix = "bytes 0-0/";
            require(probe.contentRange.compare(0, prefix.size(), prefix) == 0, FT_CHANGED);
            auto total = length(std::string_view(probe.contentRange).substr(prefix.size()));
            std::string one;
            require(total && (probe.contentLength.empty() || length(probe.contentLength) == 1) &&
                    stream->read(one, 1, true, nullptr), FT_CHANGED);
            if (validETag(probe.etag)) return {total, probe.etag};
            // 跨请求无法验证版本，丢弃探测字节，改用一条完整响应，禁止混合写入。
            stream.reset();
            stream = client_.openGet(path_, {});
            check(stream->headers, 200);
            require(length(stream->headers.contentLength) == total, FT_CHANGED);
        }
        // 忽略 Range 的 200 自身就是整文件流，继续消费同一响应，避免下载两次。
        check(stream->headers, 200);
        require(stream->headers.contentRange.empty(), FT_CHANGED);
        auto total = length(stream->headers.contentLength);
        auto tag = validETag(stream->headers.etag) ? stream->headers.etag : "unversioned-stream";
        sequential_ = std::move(stream);
        return {total, tag};
    }

    std::string read(const PartPlan& plan, uint32_t number, const std::string& etag,
                     std::atomic<uint32_t>* transferred) override {
        InFlight busy(*this);
        const auto part = plan.at(number);
        if (sequential_) {
            std::string data;
            require(part.offset == nextOffset_, FT_CONFLICT);
            require(sequential_->read(data, part.length, number == plan.count(), transferred), FT_S3_FAILED);
            nextOffset_ += data.size();
            return data;
        }
        const auto range = "bytes=" + part.bounds();
        auto reply = crt::multipartRequest("GetObject", "GET", range, etag, [&] {
            auto stream = client_.openGet(path_, range, etag);
            auto result = stream->headers;
            if (result.status == 206) {
                // 校验头后再读，仍须检查实际长度和正常结束，避免错位、截断或超长正文。
                require(plan.accepts(number, result.status, result.contentRange, part.length, etag, result.etag)
                        && (result.contentLength.empty() || length(result.contentLength) == part.length), FT_CHANGED);
                if (!stream->read(result.body, part.length, true, transferred)) {
                    result.error = -1;
                    result.interrupted = true;
                }
            }
            return result;
        }, [transferred](std::chrono::milliseconds delay) {
            if (transferred) transferred->store(0, std::memory_order_relaxed);
            std::this_thread::sleep_for(delay);
        });
        check(reply, 206);
        return std::move(reply.body);
    }
};
