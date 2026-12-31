// 仅链接进诊断 APK 的 debug 变体。默认 SDK 严禁带入测试账号和本机 HTTP 入口。
#ifndef FT_PROBE_LOOPBACK
#error Android fixture is only available to the loopback test build
#endif
#include <jni.h>
#include "adapters/aws_crt/request_client.h"
#include "adapters/aws_crt/multipart_xml.h"
#include "file_transfer.h"
#include "minio_play.h"
#include "system_ca.h"
#include <array>
#include <cerrno>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using ft::crt::RequestClient;
using std::string;
constexpr char endpoint[] = "http://127.0.0.1:19640";
constexpr char region[] = "us-east-1";

// 只接受本机临时 RustFS 返回的简单 STS 字段。绝不把响应正文或凭据拼入异常。
string element(const string& xml, const string& name) {
    const auto open = "<" + name + ">";
    const auto first = xml.find(open);
    if (first == string::npos || xml.find(open, first + open.size()) != string::npos)
        throw std::runtime_error("field");
    const auto start = first + open.size();
    const auto end = xml.find("</" + name + ">", start);
    if (end == string::npos || end <= start) throw std::runtime_error("value");
    return xml.substr(start, end - start);
}

using Grant = std::array<string, 4>;
Grant assumeRole() {
    // 测试账号仅用于签发。每次重启重新申请，Java SDK 收到的始终是临时授权。
    RequestClient issuer(endpoint, region, "", "ft-local-test", "ft-local-test-only-2026", "");
    const auto reply = issuer.request("AssumeRole", "POST", "/",
        "Action=AssumeRole&Version=2011-06-15&DurationSeconds=900", {}, {}, false, true);
    if (reply.error || reply.status != 200 || reply.body.size() > 128 * 1024)
        throw std::runtime_error("assume");
    const auto fields = element(reply.body, "Credentials");
    Grant grant{element(fields, "AccessKeyId"), element(fields, "SecretAccessKey"),
                element(fields, "SessionToken"), element(fields, "Expiration")};
    // NewStringUTF 的输入限制为非空可见 ASCII，禁止嵌入 NUL 或无效编码。
    for (const auto& field : grant)
        for (unsigned char c : field)
            if (c < 33 || c > 126) throw std::runtime_error("encoding");
    return grant;
}

// 仅在未完成上传被中断时需要终止会话。同轮上传成功后的清理只删除对象。
string unfinishedUpload(const char* directory, const string& run) {
    if (!*directory) return {};
    ft_store* handle = nullptr;
    if (ft_store_open(directory, "a", &handle) != FT_OK) throw std::runtime_error("store");
    std::unique_ptr<ft_store, decltype(&ft_store_close)> store(handle, ft_store_close);
    ft_task_view task{};
    task.struct_size = sizeof(task);
    task.abi_version = FT_ABI_VERSION;
    const auto status = ft_store_get(handle, (run + "-up").c_str(), &task);
    if (status == FT_NOT_FOUND) return {};
    if (status != FT_OK || task.direction != FT_UPLOAD) throw std::runtime_error("snapshot");
    if (task.phase == FT_SUCCEEDED || !task.upload_id || !*task.upload_id) return {};
    return ft::mp::encodeUploadId(task.upload_id);
}

// RAII 约束 JNI 借用的字符串，异常退出同样归还。
struct Utf {
    JNIEnv* env;
    jstring value;
    const char* bytes;
    Utf(JNIEnv* e, jstring s) : env(e), value(s), bytes(s ? e->GetStringUTFChars(s, nullptr) : nullptr) {
        if (!bytes) throw std::runtime_error("input");
    }
    ~Utf() { env->ReleaseStringUTFChars(value, bytes); }
    Utf(const Utf&) = delete;
    Utf& operator=(const Utf&) = delete;
};
jobjectArray toJava(JNIEnv* env, const Grant& grant) {
    jclass type = env->FindClass("java/lang/String");
    if (!type) return nullptr;
    auto result = env->NewObjectArray(static_cast<jsize>(grant.size()), type, nullptr);
    if (!result) return nullptr;
    for (size_t i = 0; i < grant.size(); ++i) {
        auto text = env->NewStringUTF(grant[i].c_str());
        if (!text) return nullptr;
        env->SetObjectArrayElement(result, static_cast<jsize>(i), text);
        env->DeleteLocalRef(text);
        if (env->ExceptionCheck()) return nullptr;
    }
    return result;
}
} // namespace

// 与 SDK 共用编译参数及普通 pread/pwrite 调用，避免显式使用 *64 接口掩盖配置错误。
// 只向 Java 为本次诊断新建的空文件写入三个字节，描述符仍由调用方关闭。
extern "C" JNIEXPORT jlong JNICALL
Java_io_awsft_probe_ProbeActivity_checkSparse(JNIEnv*, jclass, jint fd) {
    struct stat info{};
    static_assert(sizeof(off_t) == 8 && sizeof(info.st_size) == 8);
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_nlink != 1 || info.st_size != 0) return -1;
    constexpr off_t offsets[] = {96, (1LL << 31) + 96, (1LL << 32) + 96};
    constexpr char marks[] = {'a', 'b', 'c'};
    for (size_t i = 0; i < 3; ++i) {
        if (TEMP_FAILURE_RETRY(pwrite(fd, &marks[i], 1, offsets[i])) != 1) return -1;
    }
    // 先完成全部写入再比对。4 GiB 以上的偏移若回绕，低位标记会被覆盖。
    // st_blocks 以 512 字节计，实际分配应小于 4 MiB。
    if (TEMP_FAILURE_RETRY(fsync(fd)) || fstat(fd, &info) || info.st_size != offsets[2] + 1 ||
        info.st_blocks >= 8192 || lseek(fd, 0, SEEK_CUR) != 0) return -1;
    for (size_t i = 0; i < 3; ++i) {
        char actual;
        if (TEMP_FAILURE_RETRY(pread(fd, &actual, 1, offsets[i])) != 1 || actual != marks[i]) return -1;
    }
    return info.st_size;
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_io_awsft_probe_ProbeActivity_issue(JNIEnv* env, jclass) {
    try {
        return toJava(env, assumeRole());
    } catch (...) {
        return nullptr;
    }
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_io_awsft_probe_ProbeActivity_playIssue(JNIEnv* env, jclass, jstring id, jboolean create) {
    try {
        const Utf run(env, id);
        return toJava(env, probe::play::authorize(systemCA(), run.bytes, create == JNI_TRUE));
    } catch (...) {
        return nullptr;
    }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_awsft_probe_ProbeActivity_playDelete(JNIEnv* env, jclass, jstring id, jstring root) {
    try {
        const Utf runText(env, id), directory(env, root);
        const string run = runText.bytes;
        if (!probe::play::validRun(run)) return JNI_FALSE;
        const auto session = unfinishedUpload(directory.bytes, run);
        return probe::play::cleanup(systemCA(), run, session) ? JNI_TRUE : JNI_FALSE;
    } catch (...) {
        return JNI_FALSE;
    }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_awsft_probe_ProbeActivity_deleteRemote(JNIEnv* env, jclass, jstring id, jstring root) {
    try {
        const Utf runText(env, id), directory(env, root);
        const string run = runText.bytes;
        if (run.size() != 32 || run.find_first_not_of("0123456789abcdef") != string::npos) return JNI_FALSE;
        const auto path = "/ft-harmony-test/" + run + "/data";
        const auto session = unfinishedUpload(directory.bytes, run);
        const auto grant = assumeRole();
        RequestClient client(endpoint, region, "", grant[0].c_str(), grant[1].c_str(), grant[2].c_str());
        if (!session.empty()) {
            const auto aborted = client.request("AbortMultipartUpload", "DELETE", path + "?uploadId=" + session);
            if (aborted.status != 404 && (aborted.error || aborted.status != 204)) return JNI_FALSE;
        }
        const auto removed = client.request("DeleteObject", "DELETE", path);
        if (removed.error || removed.status != 204) return JNI_FALSE;
        return client.request("HeadObject", "HEAD", path).status == 404 ? JNI_TRUE : JNI_FALSE;
    } catch (...) {
        return JNI_FALSE;
    }
}
