#include "file_transfer.h"
#include <jni.h>

#include <cstdint>
#include <cstring>
#include <memory>

namespace {
constexpr jint acknowledge = 3;

// 保留 JVM 已抛出的异常，原生失败只报告固定错误码，不传递路径和 SQLite 错误文本。
bool check(JNIEnv* env, ft_status status) noexcept {
    if (status == FT_OK) return true;
    if (env->ExceptionCheck()) return false;
    const char* message;
    switch (status) {
        case FT_INVALID: message = "FT_INVALID"; break;
        case FT_BUSY: message = "FT_BUSY"; break;
        case FT_NOT_FOUND: message = "FT_NOT_FOUND"; break;
        case FT_CONFLICT: message = "FT_CONFLICT"; break;
        case FT_STORAGE_ERROR: message = "FT_STORAGE_ERROR"; break;
        case FT_OUT_OF_MEMORY: message = "FT_OUT_OF_MEMORY"; break;
        default: message = "FT_INTERNAL"; break;
    }
    jclass type = env->FindClass("java/lang/IllegalStateException");
    if (type) env->ThrowNew(type, message);
    return false;
}

// Java 已严格转成标准 UTF-8。入库之前再次检查长度和内嵌 NUL，不持有 JVM 数组执行 I/O。
template<size_t N>
bool readBytes(JNIEnv* env, jbyteArray input, char (&output)[N]) noexcept {
    if (!input) return check(env, FT_INVALID);
    const jsize length = env->GetArrayLength(input);
    if (length <= 0 || static_cast<size_t>(length) >= N) return check(env, FT_INVALID);
    env->GetByteArrayRegion(input, 0, length, reinterpret_cast<jbyte*>(output));
    if (env->ExceptionCheck()) return false;
    output[length] = '\0';
    return !std::memchr(output, '\0', length) || check(env, FT_INVALID);
}

jbyteArray copyBytes(JNIEnv* env, const char* value) noexcept {
    if (!value) {
        check(env, FT_INTERNAL);
        return nullptr;
    }
    const auto size = std::strlen(value);
    if (size > INT32_MAX) {
        check(env, FT_STORAGE_ERROR);
        return nullptr;
    }
    const auto length = static_cast<jsize>(size);
    jbyteArray bytes = env->NewByteArray(length);
    if (bytes && length) env->SetByteArrayRegion(bytes, 0, length, reinterpret_cast<const jbyte*>(value));
    return env->ExceptionCheck() ? nullptr : bytes;
}

// 每次 JNI 调用独占一个句柄。固定长度的输入缓冲区不分配堆内存，C ABI 将内部异常转成状态码。
struct Access {
    std::unique_ptr<ft_store, decltype(&ft_store_close)> store{nullptr, ft_store_close};
    char task[256];

    bool open(JNIEnv* env, jbyteArray directory, jbyteArray scope) noexcept {
        char path[4096], account[101];
        if (!readBytes(env, directory, path) || !readBytes(env, scope, account)) return false;
        ft_store* raw = nullptr;
        const auto status = ft_store_open(path, account, &raw);
        store.reset(raw);
        return check(env, status);
    }

    bool get(JNIEnv* env, ft_task_view& view) const noexcept {
        view.struct_size = sizeof(view);
        view.abi_version = FT_ABI_VERSION;
        return check(env, ft_store_get(store.get(), task, &view));
    }
};
} // namespace

extern "C" JNIEXPORT jbyteArray JNICALL
Java_io_awsft_transfer_TransferStore_nativeGet(JNIEnv* env, jclass, jbyteArray directory, jbyteArray scope,
                                             jbyteArray task, jlongArray fields) noexcept {
    if (!fields || env->GetArrayLength(fields) != 6) {
        check(env, FT_INVALID);
        return nullptr;
    }
    Access db;
    ft_task_view view{};
    if (!readBytes(env, task, db.task) || !db.open(env, directory, scope) || !db.get(env, view)) return nullptr;
    if (view.size_bytes > INT64_MAX || view.confirmed_bytes > view.size_bytes) {
        check(env, FT_STORAGE_ERROR);
        return nullptr;
    }
    // 和 Snapshot 构造函数的字段顺序保持一致。result_id 借用句柄内存，关闭前必须复制。
    const jlong values[] = {static_cast<jlong>(view.size_bytes), static_cast<jlong>(view.confirmed_bytes),
                            view.intent, view.phase, view.direction, view.pending_ack};
    env->SetLongArrayRegion(fields, 0, 6, values);
    return env->ExceptionCheck() ? nullptr : copyBytes(env, view.result_id);
}

extern "C" JNIEXPORT void JNICALL
Java_io_awsft_transfer_TransferStore_nativeChange(JNIEnv* env, jclass, jbyteArray directory, jbyteArray scope,
                                                jbyteArray task, jint operation) noexcept {
    if (operation != FT_RUN && operation != FT_PAUSE && operation != FT_CANCEL && operation != acknowledge) {
        check(env, FT_INVALID);
        return;
    }
    Access db;
    if (!readBytes(env, task, db.task) || !db.open(env, directory, scope)) return;
    if (operation == acknowledge) {
        check(env, ft_store_acknowledge(db.store.get(), db.task));
        return;
    }
    ft_task_view view{};
    if (!db.get(env, view)) return;
    // 读取当前代次后由事务再次核对，禁止覆盖其他执行者已经提交的意图。
    if (view.phase != FT_ACTIVE) {
        check(env, FT_CONFLICT);
        return;
    }
    check(env, ft_store_change(db.store.get(), db.task, view.epoch, static_cast<uint32_t>(operation)));
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_io_awsft_transfer_TransferStore_nativeList(JNIEnv* env, jclass, jbyteArray directory, jbyteArray scope,
                                              jboolean pending) noexcept {
    Access db;
    if (!db.open(env, directory, scope)) return nullptr;
    const char* const* ids = nullptr;
    uint32_t count = 0;
    const auto list = pending ? ft_store_pending : ft_store_unfinished;
    if (!check(env, list(db.store.get(), &ids, &count))) return nullptr;
    if (count > INT32_MAX || (count && !ids)) {
        check(env, FT_STORAGE_ERROR);
        return nullptr;
    }
    jclass byteArray = env->FindClass("[B");
    if (!byteArray) return nullptr;
    const auto length = static_cast<jsize>(count);
    jobjectArray result = env->NewObjectArray(length, byteArray, nullptr);
    if (!result) return nullptr;
    for (jsize i = 0; i < length; ++i) {
        jbyteArray id = copyBytes(env, ids[i]);
        if (!id) return nullptr;
        env->SetObjectArrayElement(result, i, id);
        // 长列表每次释放临时引用，防止累计超过 JNI 局部引用容量。
        env->DeleteLocalRef(id);
        if (env->ExceptionCheck()) return nullptr;
    }
    return result;
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_io_awsft_transfer_TransferStore_nativeQueueList(JNIEnv* env, jclass, jbyteArray directory,
                                                   jbyteArray scope) noexcept {
    Access db;
    if (!db.open(env, directory, scope)) return nullptr;
    const ft_queue_record* rows = nullptr;
    uint32_t count = 0;
    if (!check(env, ft_store_queue_list(db.store.get(), &rows, &count))) return nullptr;
    if (count > INT32_MAX || (count && !rows)) {
        check(env, FT_STORAGE_ERROR);
        return nullptr;
    }
    auto type = env->FindClass("io/awsft/transfer/TransferStore$QueueRecord");
    if (!type) return nullptr;
    auto ctor = env->GetMethodID(type, "<init>", "([BIZ)V");
    if (!ctor) return nullptr;
    const auto length = static_cast<jsize>(count);
    auto result = env->NewObjectArray(length, type, nullptr);
    if (!result) return nullptr;
    for (jsize i = 0; i < length; ++i) {
        auto id = copyBytes(env, rows[i].task_id);
        if (!id) return nullptr;
        auto row = env->NewObject(type, ctor, id, static_cast<jint>(rows[i].direction),
                                  rows[i].paused ? JNI_TRUE : JNI_FALSE);
        env->DeleteLocalRef(id);
        if (!row) return nullptr;
        env->SetObjectArrayElement(result, i, row);
        env->DeleteLocalRef(row);
        if (env->ExceptionCheck()) return nullptr;
    }
    return result;
}

extern "C" JNIEXPORT void JNICALL
Java_io_awsft_transfer_TransferStore_nativeQueueChange(JNIEnv* env, jclass, jbyteArray directory, jbyteArray scope,
                                                     jbyteArray task, jint action, jint direction,
                                                     jboolean paused) noexcept {
    Access db;
    if (!readBytes(env, task, db.task) || !db.open(env, directory, scope)) return;
    auto* store = db.store.get();
    switch (action) {
        case 0: check(env, ft_store_queue_add(store, db.task, direction, paused)); break;
        case 1: check(env, ft_store_queue_pause(store, db.task, paused)); break;
        case 2: check(env, ft_store_queue_remove(store, db.task)); break;
        default: check(env, FT_INVALID); break;
    }
}
