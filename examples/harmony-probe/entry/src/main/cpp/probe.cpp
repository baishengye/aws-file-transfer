#include "storage.h"
#include "verify.h"
#include "minio_play.h"
#include "adapters/aws_crt/file_identity.h"
#include <mutex>
#include <napi/native_api.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <memory>
#include <string>

extern "C" void probe_crt_health(const char* ca, char* out, size_t capacity);

namespace {
static_assert(sizeof(off_t) >= 8, "The probe needs 64-bit file offsets");

enum class ManualOperation { None, Grant, Delete };

struct ProbeWork {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    int32_t fd = -1;  // 借用 ArkTS 的文件描述符，调用方须在 Promise 结束后再关闭。
    std::string result;
    std::string directory;
    std::string caPath;
    std::string run;
    std::string stage;
    bool resume = false;
    bool multipart = false;
    ManualOperation manual = ManualOperation::None;
    bool play = false;
    bool createBucket = false;
    std::unique_ptr<SmallFixture> fixture;
    bool ready = false;
};

std::string CheckOffsets(int fd)
{
    struct stat info {};
    if (fstat(fd, &info) != 0) {
        return "FSTAT errno=" + std::to_string(errno);
    }
    if (info.st_size <= 0) {
        return "EMPTY_OR_UNKNOWN_LENGTH";
    }
    std::array<char, 32> scratch {};
    const off_t length = std::min<off_t>(info.st_size, scratch.size());
    // 通过前后跳读取样验证随机访问能力，采样内容不返回 ArkTS。
    const off_t last = info.st_size - length;
    for (const off_t start : { last, off_t{0}, last / 2 }) {
        off_t read = 0;
        while (read < length) {
            const ssize_t n = pread(fd, scratch.data() + read, length - read, start + read);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0) {
                return "PREAD errno=" + std::to_string(errno);
            }
            if (n == 0) {
                return "SHORT_READ";
            }
            read += n;
        }
    }
    ft::FileIdentity identity;
    switch (ft::identifyFile(fd, identity)) {
        case ft::FileStatus::Ok:
            if (identity.length != static_cast<uint64_t>(info.st_size)) return "FILE_CHANGED";
            return std::to_string(identity.length) + "#" + identity.sha256;
        case ft::FileStatus::Changed: return "FILE_CHANGED";
        case ft::FileStatus::UnknownLength: return "UNKNOWN_LENGTH";
        case ft::FileStatus::RandomAccessRequired: return "RANDOM_ACCESS_REQUIRED";
        case ft::FileStatus::DigestError: return "DIGEST_FAILED";
        default: return "READ_FAILED";
    }
}

void Execute(napi_env, void* data)
{
    auto* job = static_cast<ProbeWork*>(data);
    // 健康检查、签名请求和文件摘要共享 CRT 全局资源，串行执行以免提前清理。
    static std::mutex crt;
    if (job->manual != ManualOperation::None) {
        std::lock_guard<std::mutex> guard(crt);
        if (job->play) {
            try {
                if (job->manual == ManualOperation::Grant) {
                    auto auth = probe::play::authorize(job->caPath, job->run, job->createBucket);
                    auto& result = *job->fixture;
                    result.id = std::move(auth[0]);
                    result.secret = std::move(auth[1]);
                    result.token = std::move(auth[2]);
                    result.expiration = std::move(auth[3]);
                    job->ready = true;
                } else {
                    job->ready = probe::play::cleanup(job->caPath, job->run);
                }
            } catch (...) {
                job->ready = false;
            }
            return;
        }
        job->ready = job->manual == ManualOperation::Grant
            ? requestTestGrant(*job->fixture) : deleteManualObject(job->run);
        return;
    }
    if (!job->run.empty()) {
        std::lock_guard<std::mutex> guard(crt);
        if (job->fixture) {
            job->ready = prepareTransferFixture(job->directory, job->run, *job->fixture, job->multipart);
            return;
        }
        job->result = runS3Verification(job->directory, job->run, job->stage);
        return;
    }
    if (job->fd < 0 && job->directory.empty()) {
        std::lock_guard<std::mutex> guard(crt);
        char message[240] {};
        probe_crt_health(job->caPath.c_str(), message, sizeof(message));
        job->result = message;
        return;
    }
    if (job->fd >= 0) {
        std::lock_guard<std::mutex> guard(crt);
        job->result = CheckOffsets(job->fd);
        return;
    }
    if (mkdir(job->directory.c_str(), 0700) < 0 && errno != EEXIST) {
        job->result = "MKDIR errno=" + std::to_string(errno);
        return;
    }
    job->result = runStorageProbe(job->directory, job->resume);
}

void Complete(napi_env env, napi_status status, void* data)
{
    std::unique_ptr<ProbeWork> job(static_cast<ProbeWork*>(data));
    if (job->manual != ManualOperation::None) {
        // 仅返回固定状态，不透传可能含凭证或路径的网络异常。
        if (status != napi_ok || !job->ready) {
            napi_value message, error;
            napi_create_string_utf8(env, "FT_TEST_SERVICE", NAPI_AUTO_LENGTH, &message);
            napi_create_error(env, nullptr, message, &error);
            napi_reject_deferred(env, job->deferred, error);
            napi_delete_async_work(env, job->work);
            return;
        }
        if (job->manual == ManualOperation::Delete) job->result = "OK";
    }
    if (job->fixture) {
        auto& f = *job->fixture;
        napi_value obj, field;
        auto number = [&](const char* name, int n) {
            return napi_create_int32(env, n, &field) == napi_ok &&
                   napi_set_named_property(env, obj, name, field) == napi_ok;
        };
        auto str = [&](const char* name, const std::string& s) {
            return napi_create_string_utf8(env, s.data(), s.size(), &field) == napi_ok &&
                   napi_set_named_property(env, obj, name, field) == napi_ok;
        };
        if (status == napi_ok && job->ready && napi_create_object(env, &obj) == napi_ok &&
            (job->manual == ManualOperation::Grant ||
                (number("source", f.source) && number("destination", f.destination))) &&
            str("accessKeyId", f.id) && str("secretAccessKey", f.secret) && str("sessionToken", f.token) &&
            str("expiration", f.expiration) && napi_resolve_deferred(env, job->deferred, obj) == napi_ok) {
            f.source = f.destination = -1; // 成功交付后改由 ArkTS 关闭两个描述符。
        } else {
            napi_get_undefined(env, &obj);
            napi_reject_deferred(env, job->deferred, obj);
        }
        napi_delete_async_work(env, job->work);
        return;
    }
    const char* result = status == napi_ok ? job->result.c_str() : "WORK_FAILED";
    napi_value value;
    napi_create_string_utf8(env, result, NAPI_AUTO_LENGTH, &value);
    napi_resolve_deferred(env, job->deferred, value);
    napi_delete_async_work(env, job->work);
}

napi_value Queue(napi_env env, std::unique_ptr<ProbeWork> job)
{
    napi_value promise;
    napi_value name;
    if (napi_create_string_utf8(env, "s3Probe", NAPI_AUTO_LENGTH, &name) != napi_ok ||
        napi_create_promise(env, &job->deferred, &promise) != napi_ok ||
        napi_create_async_work(env, nullptr, name, Execute, Complete, job.get(), &job->work) != napi_ok ||
        napi_queue_async_work(env, job->work) != napi_ok) {
        if (job->work != nullptr) {
            napi_delete_async_work(env, job->work);
        }
        napi_throw_error(env, nullptr, "Failed to queue native probe");
        return nullptr;
    }
    job.release(); // 入队成功后由 Complete 接管工作项，失败路径由局部智能指针清理。
    return promise;
}

napi_value Probe(napi_env env, napi_callback_info info)
{
    auto job = std::make_unique<ProbeWork>();
    size_t count = 1;
    napi_value arg;
    if (napi_get_cb_info(env, info, &count, &arg, nullptr, nullptr) != napi_ok ||
        count != 1 || napi_get_value_int32(env, arg, &job->fd) != napi_ok || job->fd < 0) {
        napi_throw_type_error(env, nullptr, "Invalid file descriptor");
        return nullptr;
    }
    return Queue(env, std::move(job));
}

napi_value Storage(napi_env env, napi_callback_info info)
{
    auto job = std::make_unique<ProbeWork>();
    size_t count = 2;
    napi_value args[2];
    char path[1024];
    size_t size = 0;
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok ||
        count != 2 || napi_get_value_string_utf8(env, args[0], path, sizeof(path), &size) != napi_ok ||
        size == 0 || size >= sizeof(path) - 1 || path[0] != '/' ||
        napi_get_value_bool(env, args[1], &job->resume) != napi_ok) {
        napi_throw_type_error(env, nullptr, "Expected sandbox path and resume flag");
        return nullptr;
    }
    job->directory = std::string(path, size) + "/s3-probe-fixture";
    return Queue(env, std::move(job));
}

napi_value Health(napi_env env, napi_callback_info info)
{
    auto job = std::make_unique<ProbeWork>();
    size_t count = 1;
    napi_value arg;
    char path[1024];
    size_t size = 0;
    if (napi_get_cb_info(env, info, &count, &arg, nullptr, nullptr) != napi_ok || count != 1 ||
        napi_get_value_string_utf8(env, arg, path, sizeof(path), &size) != napi_ok ||
        size >= sizeof(path) - 1) {
        napi_throw_type_error(env, nullptr, "Invalid system CA path");
        return nullptr;
    }
    job->caPath.assign(path, size);
    return Queue(env, std::move(job));
}

template<bool prepare, bool multipart = false>
napi_value Verify(napi_env env, napi_callback_info info)
{
    auto job = std::make_unique<ProbeWork>();
    constexpr size_t required = prepare ? 2 : 3;
    napi_value args[required + 1]{};
    size_t count = required + 1;
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || count != required) {
        napi_throw_type_error(env, nullptr, "Invalid diagnostic arguments");
        return nullptr;
    }
    std::string* values[] = {&job->directory, &job->run, &job->stage};
    for (size_t i = 0; i < required; ++i) {
        char buf[1024];
        size_t length = 0;
        if (napi_get_value_string_utf8(env, args[i], buf, sizeof(buf), &length) != napi_ok ||
            !length || length >= sizeof(buf) - 1) {
            napi_throw_type_error(env, nullptr, "Invalid probe parameter");
            return nullptr;
        }
        values[i]->assign(buf, length);
    }
    if (prepare) {
        job->fixture = std::make_unique<SmallFixture>();
        job->multipart = multipart;
    }
    return Queue(env, std::move(job));
}

napi_value ManualGrant(napi_env env, napi_callback_info)
{
    auto job = std::make_unique<ProbeWork>();
    job->manual = ManualOperation::Grant;
    job->fixture = std::make_unique<SmallFixture>();
    return Queue(env, std::move(job));
}

// Play 始终走 HTTPS，CA 目录由 ArkTS 诊断页读取。绝不回退到不校验证书的连接。
template<bool grant>
napi_value Play(napi_env env, napi_callback_info info)
{
    auto job = std::make_unique<ProbeWork>();
    constexpr size_t expected = grant ? 3 : 2;
    napi_value args[expected + 1]{};
    size_t count = expected + 1, runLength = 0, pathLength = 0;
    char run[34]{}, ca[4097]{};
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || count != expected ||
        napi_get_value_string_utf8(env, args[0], run, sizeof(run), &runLength) != napi_ok || runLength != 32 ||
        (grant && napi_get_value_bool(env, args[1], &job->createBucket) != napi_ok) ||
        napi_get_value_string_utf8(env, args[expected - 1], ca, sizeof(ca), &pathLength) != napi_ok ||
        !pathLength || pathLength >= sizeof(ca) - 1 || ca[0] != '/') {
        napi_throw_type_error(env, nullptr, "Invalid Play arguments");
        return nullptr;
    }
    job->run.assign(run, runLength);
    job->caPath.assign(ca, pathLength);
    if (!probe::play::validRun(job->run) || job->caPath.find('\0') != std::string::npos) {
        napi_throw_type_error(env, nullptr, "Invalid Play target");
        return nullptr;
    }
    job->play = true;
    job->manual = grant ? ManualOperation::Grant : ManualOperation::Delete;
    if (grant) job->fixture = std::make_unique<SmallFixture>();
    return Queue(env, std::move(job));
}

napi_value ManualDelete(napi_env env, napi_callback_info info)
{
    auto job = std::make_unique<ProbeWork>();
    napi_value args[2]{};
    size_t count = 2, length = 0;
    // 多留一个字节用于识别超长输入，避免截断后误删除其他测试对象。
    char run[34]{};
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || count != 1 ||
        napi_get_value_string_utf8(env, args[0], run, sizeof(run), &length) != napi_ok || length != 32) {
        napi_throw_type_error(env, nullptr, "Invalid test identifier");
        return nullptr;
    }
    job->manual = ManualOperation::Delete;
    job->run.assign(run, length);
    return Queue(env, std::move(job));
}

napi_value Init(napi_env env, napi_value exports)
{
    napi_property_descriptor functions[] = {
        {"playGrant", nullptr, Play<true>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"playDelete", nullptr, Play<false>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"manualGrant", nullptr, ManualGrant, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"manualDelete", nullptr, ManualDelete, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"prepareSmall", nullptr, Verify<true>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"prepareMultipart", nullptr, Verify<true, true>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"verify", nullptr, Verify<false>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"health", nullptr, Health, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"probe", nullptr, Probe, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"storage", nullptr, Storage, nullptr, nullptr, nullptr, napi_default, nullptr}
    };
    napi_define_properties(env, exports, sizeof(functions) / sizeof(functions[0]), functions);
    return exports;
}

napi_module module = {1, 0, nullptr, Init, "s3probe", nullptr, {nullptr}};
} // namespace

extern "C" __attribute__((constructor)) void RegisterS3Probe()
{
    napi_module_register(&module);
}
