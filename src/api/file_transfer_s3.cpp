#include "file_transfer_s3.h"
#include "ports/object_request.h"
#include "api/s3_target.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <new>
#include <string_view>

namespace {
using View = std::string_view;
constexpr size_t maxObject = FT_SMALL_OBJECT_MAX;
constexpr size_t tagCapacity = sizeof(ft_s3_result::etag);

View bounded(const char* value, size_t limit) {
    if (!value) return {};
    const auto n = strnlen(value, limit + 1);
    return n <= limit ? View(value, n) : View{};
}

bool digit(char c) { return c >= '0' && c <= '9'; }
bool lower(char c) { return c >= 'a' && c <= 'z'; }
bool upper(char c) { return c >= 'A' && c <= 'Z'; }

bool visible(View value) {
    if (value.empty()) return false;
    for (unsigned char c : value) if (c < 0x21 || c > 0x7e) return false;
    return true;
}

bool validTag(View value) {
    return value.size() > 2 && value.size() < tagCapacity && value.front() == '"' && value.back() == '"' &&
           value.find('"', 1) == value.size() - 1 && visible(value);
}

bool label(View name, bool allowUpper = false) {
    if (name.empty() || name.size() > 63 || name.front() == '-' || name.back() == '-') return false;
    for (char c : name)
        if (!digit(c) && !lower(c) && c != '-' && !(allowUpper && upper(c))) return false;
    return true;
}

bool dnsName(View name, bool bucket) {
    if (name.empty() || name.size() > 253) return false;
    for (;;) {
        const auto dot = name.find('.');
        if (!label(name.substr(0, dot), !bucket)) return false;
        if (dot == View::npos) return true;
        name.remove_prefix(dot + 1);
    }
}

bool validBucket(View bucket) {
    if (bucket.size() < 3 || bucket.size() > 63 || !dnsName(bucket, true)) return false;
    if (bucket.find_first_not_of("0123456789.") == View::npos &&
        std::count(bucket.begin(), bucket.end(), '.') == 3) return false;
    for (View prefix : {"xn--", "sthree-", "amzn-s3-demo-"})
        if (bucket.substr(0, prefix.size()) == prefix) return false;
    for (View suffix : {"-s3alias", "--ol-s3", ".mrap", "--x-s3", "--table-s3"})
        if (bucket.size() >= suffix.size() && bucket.substr(bucket.size() - suffix.size()) == suffix) return false;
    return true;
}

bool validPort(View port) {
    if (port.empty() || port.size() > 5) return false;
    unsigned n = 0;
    for (char c : port) {
        if (!digit(c)) return false;
        n = n * 10 + (c - '0');
    }
    return n != 0 && n <= 65535;
}

// 端点只允许协议、主机和可选端口。签名路径单独构造，避免把查询参数带入凭证请求。
bool validEndpoint(const ft_s3_target& target) {
    auto endpoint = bounded(target.endpoint, 270);
    constexpr View https = "https://", http = "http://";
    if (endpoint.substr(0, https.size()) == https) {
        const auto ca = bounded(target.system_ca_directory, 4096);
        if (ca.empty() || ca.front() != '/') return false;
        for (unsigned char c : ca) if (c < 0x20 || c == 0x7f) return false;
        endpoint.remove_prefix(https.size());
    } else if (endpoint.substr(0, http.size()) == http) {
        // 仅在调用方显式指定 HTTP 时使用明文。两种协议共用以下主机和端口校验。
        endpoint.remove_prefix(http.size());
    } else {
        return false;
    }
    if (endpoint.empty()) return false;
    if (endpoint.front() == '[') {
        const auto end = endpoint.find(']');
        if (end == View::npos) return false;
        in6_addr ip{};
        if (inet_pton(AF_INET6, std::string(endpoint.substr(1, end - 1)).c_str(), &ip) != 1) return false;
        endpoint.remove_prefix(end + 1);
        return endpoint.empty() || (endpoint.front() == ':' && validPort(endpoint.substr(1)));
    }
    const auto colon = endpoint.find(':');
    if (colon != View::npos && !validPort(endpoint.substr(colon + 1))) return false;
    const auto host = endpoint.substr(0, colon);
    if (host.find_first_not_of("0123456789.") == View::npos) {
        in_addr ip{};
        return inet_pton(AF_INET, std::string(host).c_str(), &ip) == 1;
    }
    return dnsName(host, false);
}

bool validKey(View key) {
    if (key.empty()) return false;
    size_t start = 0;
    for (size_t i = 0; i <= key.size(); ++i) {
        if (i == key.size() || key[i] == '/') {
            const auto segment = key.substr(start, i - start);
            if (segment == "." || segment == "..") return false;
            start = i + 1;
            continue;
        }
        const auto c = static_cast<unsigned char>(key[i]);
        if (c < 0x20 || c == 0x7f) return false;
        if (c < 0x80) continue;
        // 拒绝无效 UTF-8、过长编码和代理码点，防止同一个键在各层解析成不同字节。
        if (c < 0xc2 || c > 0xf4) return false;
        const size_t extra = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (i + extra >= key.size()) return false;
        const auto next = static_cast<unsigned char>(key[i + 1]);
        if ((c == 0xc2 && next < 0xa0) || (c == 0xe0 && next < 0xa0) ||
            (c == 0xed && next >= 0xa0) || (c == 0xf0 && next < 0x90) || (c == 0xf4 && next >= 0x90))
            return false;
        for (size_t j = 0; j < extra; ++j) if ((key[++i] & 0xc0) != 0x80) return false;
    }
    return true;
}

// 接受未转义的对象键，保留路径分隔符和 URI 非保留字符，其余字节只编码一次。
std::string objectPath(View bucket, View key) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string path = "/" + std::string(bucket) + "/";
    for (unsigned char c : key) {
        if (lower(c) || upper(c) || digit(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
            path += c;
        } else {
            path += '%';
            path += hex[c >> 4];
            path += hex[c & 15];
        }
    }
    return path;
}

bool expired(const ft_s3_target& target) {
    const auto now = std::time(nullptr);
    return now == std::time_t(-1) || target.expiration_unix_seconds <= now;
}

template<class Op>
auto retryInterrupted(Op op) {
    auto rc = op();
    while (rc < 0 && errno == EINTR) rc = op();
    return rc;
}

using FileInfo = struct stat;
bool inspect(int fd, FileInfo& info) {
    return retryInterrupted([&] { return fstat(fd, &info); }) == 0 &&
           S_ISREG(info.st_mode) && info.st_size >= 0;
}

bool unchanged(int fd, const FileInfo& original) {
    FileInfo current{};
    if (!inspect(fd, current) || current.st_dev != original.st_dev || current.st_ino != original.st_ino ||
        current.st_size != original.st_size) return false;
    auto same = [](timespec a, timespec b) { return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec; };
#ifdef __APPLE__
    return same(current.st_mtimespec, original.st_mtimespec) && same(current.st_ctimespec, original.st_ctimespec);
#else
    return same(current.st_mtim, original.st_mtim) && same(current.st_ctim, original.st_ctim);
#endif
}

// 只写宿主专用的空临时文件，避免覆盖已有内容或经多重硬链接影响其他文件。
bool writableStage(int fd, const FileInfo& info) {
    const int flags = retryInterrupted([&] { return fcntl(fd, F_GETFL); });
    return flags >= 0 && (flags & O_ACCMODE) != O_RDONLY && !(flags & O_APPEND) &&
           info.st_size == 0 && info.st_nlink <= 1 && !(info.st_mode & 0077);
}

// 借用的 fd 可能与宿主共享当前偏移。用 pread 从逻辑起点读取，完成后复核文件身份。
ft_status readPayload(int fd, const FileInfo& info, std::string& body) {
    const int flags = retryInterrupted([&] { return fcntl(fd, F_GETFL); });
    if (flags < 0 || (flags & O_ACCMODE) == O_WRONLY) return FT_FILE_ERROR;
    if (static_cast<uint64_t>(info.st_size) > maxObject) return FT_TOO_LARGE;
    body.resize(static_cast<size_t>(info.st_size));
    for (size_t pos = 0; pos < body.size();) {
        const auto n = retryInterrupted([&] { return pread(fd, body.data() + pos, body.size() - pos, pos); });
        if (n < 0) return FT_FILE_ERROR;
        if (n == 0) return FT_CHANGED;
        pos += static_cast<size_t>(n);
    }
    return unchanged(fd, info) ? FT_OK : FT_CHANGED;
}

// 请求期间宿主可能替换或修改目标。写入前再次核对，落盘成功后才允许宿主发布。
ft_status writePayload(int fd, const FileInfo& info, const std::string& body) {
    if (!unchanged(fd, info)) return FT_CHANGED;
    if (!writableStage(fd, info)) return FT_FILE_ERROR;
    for (size_t pos = 0; pos < body.size();) {
        const auto n = retryInterrupted([&] { return pwrite(fd, body.data() + pos, body.size() - pos, pos); });
        if (n <= 0) return FT_FILE_ERROR;
        pos += static_cast<size_t>(n);
    }
    if (retryInterrupted([&] { return fsync(fd); }) != 0) return FT_FILE_ERROR;
    FileInfo end{};
    if (!inspect(fd, end)) return FT_FILE_ERROR;
    return end.st_dev == info.st_dev && end.st_ino == info.st_ino &&
           static_cast<uint64_t>(end.st_size) == body.size() ? FT_OK : FT_CHANGED;
}

ft_status checkSize(const ft::ObjectReply& reply) {
    if (reply.contentLength.empty()) return FT_S3_FAILED;
    size_t length = 0;
    for (char c : reply.contentLength) {
        if (!digit(c)) return FT_S3_FAILED;
        length = length * 10 + (c - '0');
        if (length > maxObject) return FT_TOO_LARGE;
    }
    return length == reply.body.size() ? FT_OK : FT_S3_FAILED;
}

ft_status transfer(const ft_s3_target& target, int fd, bool put, View expected, ft_s3_result& result) {
    std::string path;
    if (!put && !validTag(expected)) return FT_INVALID;
    const auto targetStatus = ft::validateS3Target(target, path);
    if (targetStatus != FT_OK) return targetStatus;

    FileInfo info{};
    if (!inspect(fd, info)) return FT_FILE_ERROR;
    std::string payload;
    if (put) {
        const auto status = readPayload(fd, info, payload);
        if (status != FT_OK) return status;
    } else if (!writableStage(fd, info)) {
        return FT_FILE_ERROR;
    }
    if (expired(target)) return FT_EXPIRED;
    // 每次调用只发送一次请求。传输失败时由宿主决定是否重新授权或重试。
    const auto response = ft::requestObject(target, put, path, payload, std::string(expected));
    result.http_status = response.status;
    if (response.status == 412) return FT_CHANGED;
    if (!put && response.status == 404) return FT_NOT_FOUND;
    if (response.overflow || response.body.size() > maxObject) return FT_TOO_LARGE;
    if (response.failed || response.status != 200 || !validTag(response.etag)) return FT_S3_FAILED;
    if (!put) {
        // 即使服务器忽略 If-Match，版本和长度检查也必须在首次写入前全部完成。
        if (response.etag != expected) return FT_CHANGED;
        auto status = checkSize(response);
        if (status != FT_OK) return status;
        status = writePayload(fd, info, response.body);
        if (status != FT_OK) return status;
    }
    result.bytes = put ? payload.size() : response.body.size();
    std::memcpy(result.etag, response.etag.c_str(), response.etag.size() + 1);
    return FT_OK;
}

ft_status invoke(const ft_s3_target* target, int fd, bool put, const char* expected, ft_s3_result* out) noexcept {
    if (!out || out->struct_size < sizeof(*out) || out->abi_version != FT_ABI_VERSION) return FT_INVALID;
    // 调用方可以复用上一次 PUT 的结果结构。先读完其中的 ETag，最后统一写回输出。
    ft_s3_result result{};
    result.struct_size = sizeof(result);
    result.abi_version = FT_ABI_VERSION;
    ft_status status = FT_INVALID;
    try {
        if (target && target->struct_size >= sizeof(*target) && target->abi_version == FT_ABI_VERSION)
            status = transfer(*target, fd, put, bounded(expected, tagCapacity - 1), result);
    } catch (const std::bad_alloc&) {
        status = FT_OUT_OF_MEMORY;
    } catch (...) {
        status = FT_S3_FAILED;
    }
    *out = result;
    return status;
}
} // namespace

bool ft::validStorageOrigin(const char* endpoint, const char* ca) {
    ft_s3_target target{};
    target.endpoint = endpoint;
    target.system_ca_directory = ca;
    return validEndpoint(target);
}

ft_status ft::validateS3Target(const ft_s3_target& target, std::string& path) {
    if (target.struct_size < sizeof(target) || target.abi_version != FT_ABI_VERSION) return FT_INVALID;
    const auto region = bounded(target.region, 63);
    const auto bucket = bounded(target.bucket, 63);
    const auto key = bounded(target.object_key, 1024);
    if (!validEndpoint(target) || !label(region) || region.find("--") != View::npos ||
        !validBucket(bucket) || !validKey(key) ||
        !visible(bounded(target.access_key_id, 1024)) || !visible(bounded(target.secret_access_key, 4096)) ||
        !visible(bounded(target.session_token, 65536))) return FT_INVALID;
    if (expired(target)) return FT_EXPIRED;

    path = objectPath(bucket, key);
    return FT_OK;
}

extern "C" ft_status ft_s3_put_fd(const ft_s3_target* target, int fd, ft_s3_result* out) {
    return invoke(target, fd, true, nullptr, out);
}

extern "C" ft_status ft_s3_get_fd(const ft_s3_target* target, int fd, const char* expected, ft_s3_result* out) {
    return invoke(target, fd, false, expected, out);
}
