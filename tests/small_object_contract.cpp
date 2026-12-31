// 用进程内实现替换网络适配器，离线核对请求路径、凭证校验与文件处理。
#include "ports/object_request.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
    std::exit(EXIT_FAILURE); \
} } while (0)
#define EXPECT(expr, expected) do { \
    const ft_status got = (expr); \
    if (got != (expected)) { \
        std::fprintf(stderr, "%s:%d: %s returned %d, expected %d\n", \
                     __FILE__, __LINE__, #expr, int(got), int(expected)); \
        std::exit(EXIT_FAILURE); \
    } \
} while (0)

namespace {
constexpr char ETAG[] = "\"etag-1\"";
constexpr char PATH[] = "/fixture-bucket/docs/%E7%A9%BA%20%E6%A0%BC/a%2Bb%252F%3Fx%23~";
const std::string DATA("a\0b\xff", 4);
static_assert(FT_SMALL_OBJECT_MAX == 8u * 1024u * 1024u);

ft::ObjectReply success(std::string body = {}) {
    ft::ObjectReply reply;
    reply.status = 200;
    reply.etag = ETAG;
    reply.contentLength = std::to_string(body.size());
    reply.body = std::move(body);
    return reply;
}

struct {
    unsigned calls = 0;
    bool put = false;
    int changedFile = -1;
    std::string path, body, ifMatch;
    ft::ObjectReply reply = success();
} mock;
} // namespace

ft::ObjectReply ft::requestObject(const ft_s3_target&, bool put, const std::string& path,
                                  const std::string& body, const std::string& ifMatch) {
    ++mock.calls;
    mock.put = put;
    mock.path = path;
    mock.body = body;
    mock.ifMatch = ifMatch;
    if (mock.changedFile >= 0) CHECK(pwrite(mock.changedFile, "!", 1, 0) == 1);
    return std::move(mock.reply);
}

namespace {
ft_s3_target target() {
    return {sizeof(ft_s3_target), FT_ABI_VERSION, "https://objects.example.test", "us-east-1",
            "fixture-bucket", u8"docs/空 格/a+b%2F?x#~", "test-id", "test-secret", "test-token",
            std::time(nullptr) + 3600, "/system/etc/security/certificates"};
}

ft_s3_result result() {
    return {sizeof(ft_s3_result), FT_ABI_VERSION, 0, 0, {}};
}

struct File {
    char path[32] = "object-XXXXXX";
    int fd = mkstemp(path);
    File() { CHECK(fd >= 0); }
    ~File() { CHECK(close(fd) == 0 && unlink(path) == 0); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    off_t size() const {
        struct stat st{};
        CHECK(fstat(fd, &st) == 0);
        return st.st_size;
    }
    void seed() const { CHECK(pwrite(fd, DATA.data(), DATA.size(), 0) == ssize_t(DATA.size())); }
    void verify() const {
        char buffer[16];
        CHECK(pread(fd, buffer, sizeof(buffer), 0) == ssize_t(DATA.size()));
        CHECK(!std::memcmp(buffer, DATA.data(), DATA.size()));
    }
};

void endpoints() {
    File file;
    file.seed();
    auto dest = target();
    auto out = result();
    for (auto url : {"http://", "http://:9000", "http://a:abc", "http://a:", "http://[invalid]",
                     "http://[::1]bad", "http://999.1.2.3", "http://user@objects.example.test",
                     "http://objects.example.test?x=1", "http://objects.example.test#fragment",
                     "http://a\\b", "http://a\r\nX-Test:1", "ftp://localhost", "objects.example.test",
                     "http://127.0.0.1:0", "http://127.0.0.1:65536",
                     "http://127.0.0.1:19640/path", "https://user@objects.example.test",
                     "https://objects.example.test?x=1", "https://objects.example.test/path",
                     "https://objects.example.test#fragment"}) {
        dest.endpoint = url;
        EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_INVALID);
    }
    dest = target();
    for (auto ca : {"", "relative/certs"}) {
        dest.system_ca_directory = ca;
        EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_INVALID);
    }
    dest.system_ca_directory = nullptr;
    EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_INVALID);
    CHECK(mock.calls == 0);
    // HTTP 不需要 CA。正式版本与诊断版本共用同一条校验路径。
    for (auto url : {"http://objects.example.test", "http://objects.example.test:80",
                     "http://localhost:19640", "http://127.0.0.1", "http://192.168.1.12:9000",
                     "http://[::1]:9000", "http://[2001:db8::1]"}) {
        dest.endpoint = url;
        const auto before = mock.calls;
        mock.reply = success();
        EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_OK);
        CHECK(mock.put && mock.body == DATA && mock.path == PATH);
        File copy;
        mock.reply = success(DATA);
        EXPECT(ft_s3_get_fd(&dest, copy.fd, ETAG, &out), FT_OK);
        CHECK(!mock.put && mock.ifMatch == ETAG && mock.calls == before + 2);
        copy.verify();
    }
}

void invalid() {
    File file;
    auto dest = target();
    auto out = result();
    EXPECT(ft_s3_put_fd(nullptr, file.fd, &out), FT_INVALID);
    EXPECT(ft_s3_put_fd(&dest, file.fd, nullptr), FT_INVALID);
    --dest.struct_size;
    EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_INVALID);
    dest = target();
    ++dest.abi_version;
    EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_INVALID);
    dest = target();
    --out.struct_size;
    EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), FT_INVALID);
    out = result();
    ++out.abi_version;
    EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), FT_INVALID);
    out = result();
    for (auto field : {&ft_s3_target::endpoint, &ft_s3_target::region, &ft_s3_target::bucket,
                       &ft_s3_target::object_key, &ft_s3_target::access_key_id,
                       &ft_s3_target::secret_access_key, &ft_s3_target::session_token}) {
        dest = target();
        dest.*field = nullptr;
        EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_INVALID);
        dest.*field = "";
        EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), FT_INVALID);
    }
    dest = target();
    dest.session_token = "test\r\ntoken";
    EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_INVALID);
    dest = target();
    dest.bucket = "invalid/bucket";
    EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_INVALID);
    dest = target();
    const std::string longKey(1025, 'p');
    for (auto key : {"docs/../file", "docs/./file", "bad\xFF", "key\r\n", longKey.c_str()}) {
        dest.object_key = key;
        EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_INVALID);
    }
    dest = target();
    dest.expiration_unix_seconds = std::time(nullptr) - 1;
    EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_EXPIRED);
    EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), FT_EXPIRED);
    dest = target();
    EXPECT(ft_s3_get_fd(&dest, file.fd, nullptr, &out), FT_INVALID);
    for (auto tag : {"", "*", "unquoted", "\"bad\nvalue\""}) {
        EXPECT(ft_s3_get_fd(&dest, file.fd, tag, &out), FT_INVALID);
    }
    CHECK(mock.calls == 0 && file.size() == 0);
}

void transfer(bool put) {
    File file;
    auto dest = target();
    auto out = result();
    if (put) file.seed();
    else mock.reply = success(DATA);
    CHECK(lseek(file.fd, 2, SEEK_SET) == 2);
    if (put) EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_OK);
    else EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), FT_OK);
    CHECK(mock.calls == 1 && mock.put == put && mock.path == PATH);
    CHECK(put ? mock.body == DATA && mock.ifMatch.empty() : mock.body.empty() && mock.ifMatch == ETAG);
    CHECK(out.http_status == 200 && out.bytes == DATA.size() && !std::strcmp(out.etag, ETAG));
    CHECK(lseek(file.fd, 0, SEEK_CUR) == 2);
    file.verify();
}

void emptyAndFailures() {
    File source, destination;
    auto dest = target();
    auto out = result();
    EXPECT(ft_s3_put_fd(&dest, source.fd, &out), FT_OK);
    CHECK(mock.calls == 1 && mock.body.empty() && out.bytes == 0 && !std::strcmp(out.etag, ETAG));
    mock.reply = success();
    EXPECT(ft_s3_get_fd(&dest, destination.fd, out.etag, &out), FT_OK);
    CHECK(mock.calls == 2 && mock.ifMatch == ETAG && out.bytes == 0 && destination.size() == 0);
    source.seed();
    mock.reply = success();
    mock.reply.status = 503;
    EXPECT(ft_s3_put_fd(&dest, source.fd, &out), FT_S3_FAILED);
    CHECK(mock.calls == 3 && out.http_status == 503 && out.bytes == 0 && !*out.etag);
    mock.reply = success();
    mock.reply.etag = "\"" + std::string(254, 'x') + "\"";
    EXPECT(ft_s3_put_fd(&dest, source.fd, &out), FT_S3_FAILED);
    CHECK(mock.calls == 4 && !*out.etag);
    source.verify();
}

void responses() {
    File file;
    auto dest = target();
    auto out = result();
    CHECK(lseek(file.fd, 7, SEEK_SET) == 7);
    auto reject = [&](ft_status expected) {
        unsigned before = mock.calls;
        EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), expected);
        CHECK(mock.calls == before + 1 && mock.ifMatch == ETAG);
        CHECK(file.size() == 0 && lseek(file.fd, 0, SEEK_CUR) == 7);
        mock.reply = success(DATA);
    };
    mock.reply = success(DATA);
    mock.reply.status = 412;
    reject(FT_CHANGED);
    mock.reply.status = 404;
    reject(FT_NOT_FOUND);
    for (int code : {206, 301, 403, 503}) {
        mock.reply.status = code;
        reject(FT_S3_FAILED);
    }
    mock.reply.failed = true;
    reject(FT_S3_FAILED);
    mock.reply.etag = "\"different\"";
    reject(FT_CHANGED);
    mock.reply.etag.clear();
    reject(FT_S3_FAILED);
    for (auto length : {"", "3", "5", "4x", "-4"}) {
        mock.reply.contentLength = length;
        reject(FT_S3_FAILED);
    }
    mock.reply.overflow = true;
    reject(FT_TOO_LARGE);
    mock.reply.contentLength = "8388609";
    reject(FT_TOO_LARGE);
}

void staging() {
    File file;
    auto dest = target();
    auto out = result();
    file.seed();
    EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), FT_FILE_ERROR);
    file.verify();
    CHECK(ftruncate(file.fd, 0) == 0);
    CHECK(fchmod(file.fd, 0644) == 0);
    EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), FT_FILE_ERROR);
    CHECK(fchmod(file.fd, 0600) == 0);
    for (auto flags : {O_RDONLY, O_RDWR | O_APPEND}) {
        int fd = open(file.path, flags);
        CHECK(fd >= 0);
        EXPECT(ft_s3_get_fd(&dest, fd, ETAG, &out), FT_FILE_ERROR);
        CHECK(close(fd) == 0);
    }
    CHECK(mock.calls == 0 && file.size() == 0);
    // 模拟另一个写入者在请求期间改变原本为空的临时文件。
    mock.changedFile = file.fd;
    mock.reply = success(DATA);
    EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), FT_CHANGED);
    char marker;
    CHECK(mock.calls == 1 && file.size() == 1 && pread(file.fd, &marker, 1, 0) == 1 && marker == '!');
}

void limits() {
    File file;
    auto dest = target();
    auto out = result();
    CHECK(ftruncate(file.fd, FT_SMALL_OBJECT_MAX + 1) == 0);
    EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_TOO_LARGE);
    CHECK(mock.calls == 0);
    CHECK(ftruncate(file.fd, FT_SMALL_OBJECT_MAX) == 0);
    EXPECT(ft_s3_put_fd(&dest, file.fd, &out), FT_OK);
    CHECK(mock.calls == 1 && mock.body.size() == FT_SMALL_OBJECT_MAX && out.bytes == FT_SMALL_OBJECT_MAX);
    CHECK(ftruncate(file.fd, 0) == 0);
    mock.reply = success(std::string(FT_SMALL_OBJECT_MAX + 1, 'x'));
    EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), FT_TOO_LARGE);
    CHECK(mock.calls == 2 && file.size() == 0);
    mock.reply = success(std::string(FT_SMALL_OBJECT_MAX, 'x'));
    EXPECT(ft_s3_get_fd(&dest, file.fd, ETAG, &out), FT_OK);
    CHECK(mock.calls == 3 && file.size() == FT_SMALL_OBJECT_MAX && out.bytes == FT_SMALL_OBJECT_MAX);
}
} // namespace

int main(int argc, char **argv) {
    CHECK(argc == 2);
    const std::string action = argv[1];
    if (action == "endpoints") endpoints();
    else if (action == "invalid") invalid();
    else if (action == "put") transfer(true);
    else if (action == "get") transfer(false);
    else if (action == "empty") emptyAndFailures();
    else if (action == "responses") responses();
    else if (action == "staging") staging();
    else if (action == "limits") limits();
    else CHECK(false);
}
