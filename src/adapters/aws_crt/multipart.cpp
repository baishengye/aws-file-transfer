#include "ports/multipart.h"
#include "request_client.h"
#include "multipart_retry.h"
#include "file_identity.h"
#include "multipart_xml.h"

#include <aws/cal/hash.h>
#include <aws/common/allocator.h>
#include <charconv>
#include <ctime>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <thread>

namespace ft::mp {
namespace {

/// 异常响应即使携带正文也不能作为成功的数据片交付。
void checkReply(const crt::Response& reply, int expected) {
    // 不能把普通拒绝授权当作过期，避免宿主反复续签。合并请求也只有收到明确拒绝才可重试。
    if ((reply.status == 400 || reply.status == 403) && isExpiredToken(reply.body)) throw Failure{FT_EXPIRED};
    if (reply.status == 412) throw Failure{FT_CHANGED};
    if (reply.status == 404) throw Failure{FT_NOT_FOUND};
    if (reply.bufferLimit) throw Failure{FT_TOO_LARGE};
    require(reply.error == 0 && reply.status == expected, FT_S3_FAILED);
}

#include "presigned.h"

class CrtTransport final : public Transport {
    crt::RequestClient client_;
    const std::string path_;
    const int64_t expires_;

    void checkGrant() const {
        const auto now = std::time(nullptr);
        require(now != std::time_t(-1) && now < expires_, FT_EXPIRED);
    }

    // 每次重试仍使用同一份不可变的路径、请求体和版本约束。CRT 内部重试保持禁用。
    crt::Response request(const std::string& operation, const std::string& method,
                          const std::string& path, const std::string& body = {},
                          const std::string& range = {}, const std::string& etag = {},
                          std::atomic<uint32_t>* transferred = nullptr) {
        return crt::multipartRequest(operation, method, range, etag, [&] {
            checkGrant();
            return client_.request(operation, method, path, body, range, etag, false, false, transferred);
        }, [transferred](std::chrono::milliseconds delay) {
            // 上次请求已 shutdown。只清除此片的在途计数，保留另一并发片与已提交的断点。
            if (transferred) transferred->store(0, std::memory_order_relaxed);
            std::this_thread::sleep_for(delay);
        });
    }

public:
    CrtTransport(const ft_s3_target& target, const std::string& path)
        : client_(target.endpoint, target.region, target.system_ca_directory, target.access_key_id,
                  target.secret_access_key, target.session_token), path_(path),
          expires_(target.expiration_unix_seconds) {}

    std::string create() override {
        auto reply = request("CreateMultipartUpload", "POST", path_ + "?uploads");
        checkReply(reply, 200);
        return parseUploadId(reply.body);
    }

    Receipts list(const std::string& session, uint32_t count) override {
        Receipts all;
        uint32_t marker = 0;
        const auto suffix = "&uploadId=" + encodeUploadId(session);
        do {
            auto reply = request("ListParts", "GET", path_ + "?max-parts=1000&part-number-marker=" +
                                 std::to_string(marker) + suffix);
            checkReply(reply, 200);
            marker = parseListPage(reply.body, session, marker, count, all);
        } while (marker);
        return all;
    }

    std::string send(const std::string& session, uint32_t number, const std::string& data,
                     std::atomic<uint32_t>* transferred) override {
        const auto part = path_ + "?partNumber=" + std::to_string(number) + "&uploadId=" + encodeUploadId(session);
        auto reply = request("UploadPart", "PUT", part, data, {}, {}, transferred);
        checkReply(reply, 200);
        require(validETag(reply.etag), FT_S3_FAILED);
        return reply.etag;
    }

    std::string complete(const std::string& session, const Receipts& ordered) override {
        auto reply = request("CompleteMultipartUpload", "POST",
                             path_ + "?uploadId=" + encodeUploadId(session), completionBody(ordered));
        checkReply(reply, 200);
        // HTTP 200 也可能承载服务端错误。必须解析合并结果并检查对象的 ETag。
        return parseCompletion(reply.body);
    }

    void abort(const std::string& session) override {
        auto reply = request("AbortMultipartUpload", "DELETE", path_ + "?uploadId=" + encodeUploadId(session));
        if (reply.status != 404) checkReply(reply, 204);
    }

    Receipt head() override {
        auto reply = request("HeadObject", "HEAD", path_);
        checkReply(reply, 200);
        uint64_t length = 0;
        const auto& value = reply.contentLength;
        const auto end = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), end, length);
        require(parsed.ec == std::errc{} && parsed.ptr == end && validETag(reply.etag), FT_S3_FAILED);
        return {length, reply.etag};
    }

    std::string read(const PartPlan& plan, uint32_t number, const std::string& etag,
                     std::atomic<uint32_t>* transferred) override {
        const auto range = "bytes=" + plan.at(number).bounds();
        auto reply = request("GetObject", "GET", path_, {}, range, etag, transferred);
        checkReply(reply, 206);
        require(plan.accepts(number, reply.status, reply.contentRange, reply.body.size(), etag, reply.etag),
                FT_CHANGED);
        return std::move(reply.body);
    }

    uint32_t peak() const override { return static_cast<uint32_t>(client_.peakInFlight()); }
};
} // namespace

// 无分片会话、无断点库。读取发生在工作线程，发送层一次只借用一块缓冲。
void putUrl(const std::string& origin, const std::string& path, const char* ca, int fd,
            const char* const* headers, uint32_t count, const std::atomic<bool>& canceled,
            ft_transfer_progress& progress, ft_progress_callback callback, void* context) {
    static_assert(sizeof(off_t) >= 8);
    struct stat initial{};
    const int flags = fcntl(fd, F_GETFL);
    require(flags >= 0 && (flags & O_ACCMODE) != O_WRONLY && fstat(fd, &initial) == 0 &&
            S_ISREG(initial.st_mode) && initial.st_size >= 0, FT_FILE_ERROR);
    progress.total_bytes = static_cast<uint64_t>(initial.st_size);
    auto unchanged = [&] {
        struct stat now{};
        require(fstat(fd, &now) == 0, FT_FILE_ERROR);
#if defined(__APPLE__)
        const auto a = initial.st_mtimespec, b = now.st_mtimespec;
#else
        const auto a = initial.st_mtim, b = now.st_mtim;
#endif
        require(initial.st_dev == now.st_dev && initial.st_ino == now.st_ino && initial.st_size == now.st_size &&
                a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec, FT_CHANGED);
    };
    auto readBlock = [&](char* block, size_t limit, uint64_t offset) -> size_t {
        ssize_t n;
        do { n = pread(fd, block, limit, static_cast<off_t>(offset)); } while (n < 0 && errno == EINTR);
        require(n >= 0, FT_FILE_ERROR);
        require(n > 0, FT_CHANGED);
        if (offset + static_cast<uint64_t>(n) == progress.total_bytes) unchanged();
        return static_cast<size_t>(n);
    };
    using Clock = std::chrono::steady_clock;
    auto last = Clock::now();
    if (callback) callback(&progress, context);
    auto tick = [&](uint64_t sent) {
        require(!canceled.load(), FT_CANCELED);
        const auto now = Clock::now();
        const auto period = std::chrono::milliseconds(progress.transferred_bytes == sent ? 1000 : 200);
        if (callback && now - last >= period) {
            progress.transferred_bytes = sent;
            callback(&progress, context);
            last = now;
            require(!canceled.load(), FT_CANCELED);
        }
    };
    tick(0);
    crt::RequestClient client(origin, ca);
    auto reply = client.putStream(path, headers, count, progress.total_bytes, readBlock, tick);
    if ((reply.status == 400 || reply.status == 403) && isExpiredUrl(reply.body)) throw Failure{FT_EXPIRED};
    checkReply(reply, reply.status == 201 || reply.status == 204 ? reply.status : 200);
    unchanged();
    if (validETag(reply.etag) && reply.etag.size() < sizeof(progress.etag))
        std::memcpy(progress.etag, reply.etag.c_str(), reply.etag.size() + 1);
    progress.peak_in_flight = 1;
    progress.confirmed_bytes = progress.transferred_bytes = progress.total_bytes;
    progress.completed = 1;
    if (callback) callback(&progress, context);
}

std::unique_ptr<Transport> connectUrl(const std::string& origin, const std::string& path, const char* ca) {
    return std::make_unique<UrlTransport>(origin, path, ca);
}

std::unique_ptr<Transport> connect(const ft_s3_target& target, const std::string& path) {
    return std::make_unique<CrtTransport>(target, path);
}

// 以下摘要操作均在 CrtTransport 的生命周期内执行，共用该库的 CAL 初始化与清理。
std::string digest(const std::string& bytes) {
    uint8_t raw[AWS_SHA256_LEN]{};
    auto out = aws_byte_buf_from_empty_array(raw, sizeof raw);
    auto input = aws_byte_cursor_from_array(bytes.data(), bytes.size());
    require(!aws_sha256_compute(aws_default_allocator(), &input, &out, 0) && out.len == sizeof raw, FT_INTERNAL);
    constexpr char hex[] = "0123456789abcdef";
    std::string text;
    text.reserve(2 * sizeof raw);
    for (auto c : raw) {
        text += hex[c >> 4];
        text += hex[c & 15];
    }
    return text;
}

std::string sourceIdentity(int fd) {
    FileIdentity id{};
    const auto status = identifyFile(fd, id);
    require(status == FileStatus::Ok, status == FileStatus::Changed ? FT_CHANGED : FT_FILE_ERROR);
    return id.sha256;
}
} // namespace ft::mp
