#include "transfer_input.h"
#include <memory>
#include <new>

namespace {
// 就绪通知可能同步发生，也可能由另一任务的工作线程送达。只持有全局引用与 VM，
// 不缓存创建它们的 JNIEnv，也不在线程池中为每个等待任务阻塞一条线程。
struct Admission {
    JavaVM* vm = nullptr;
    jobject listener = nullptr;
    jmethodID notify = nullptr;

    static void dispatch(ft_status status, void* data) noexcept {
        std::unique_ptr<Admission> event(static_cast<Admission*>(data));
        void* raw = nullptr;
        auto* vm = event->vm;
        const jint result = vm->GetEnv(&raw, JNI_VERSION_1_6);
        if (result == JNI_EDETACHED) {
#ifdef __ANDROID__
            JNIEnv* attached = nullptr;
            if (vm->AttachCurrentThread(&attached, nullptr) != JNI_OK) return;
            raw = attached;
#else
            if (vm->AttachCurrentThread(&raw, nullptr) != JNI_OK) return;
#endif
        } else if (result != JNI_OK) return;
        auto* env = static_cast<JNIEnv*>(raw);
        env->CallVoidMethod(event->listener, event->notify, status == FT_OK ? JNI_TRUE : JNI_FALSE);
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteGlobalRef(event->listener);
        if (result == JNI_EDETACHED) vm->DetachCurrentThread();
    }
};
} // namespace

extern "C" JNIEXPORT void JNICALL
Java_io_awsft_transfer_S3Transfer_nativeConfigure(JNIEnv* env, jclass, jint files, jint parts, jint requests) noexcept {
    check(env, ft_scheduler_configure(files, parts, requests));
}

extern "C" JNIEXPORT void JNICALL
Java_io_awsft_transfer_S3Transfer_nativeConfigureEx(JNIEnv* env, jclass, jint files, jint parts, jint requests,
                                                  jint uploads, jint downloads) noexcept {
    check(env, ft_scheduler_configure_ex(files, parts, requests, uploads, downloads));
}

extern "C" JNIEXPORT jintArray JNICALL
Java_io_awsft_transfer_S3Transfer_nativeStats(JNIEnv* env, jclass) noexcept {
    uint32_t running, waiting, reserved;
    ft_scheduler_stats(&running, &waiting, &reserved);
    const jint values[] = {static_cast<jint>(running), static_cast<jint>(waiting), static_cast<jint>(reserved)};
    auto result = env->NewIntArray(3);
    if (result) env->SetIntArrayRegion(result, 0, 3, values);
    return result;
}

extern "C" JNIEXPORT jlong JNICALL
Java_io_awsft_transfer_S3Transfer_nativeClaim(JNIEnv* env, jclass, jobjectArray options, jint concurrency,
                                             jobjectArray upload, jbyteArray destination) noexcept {
    constexpr size_t limits[] = {4095, 100, 255}, object[] = {270, 63, 1024};
    std::string identity[3], remote[3], name;
    if (!fields(env, options, limits, identity)) return 0;
    if (upload) {
        if (!fields(env, upload, object, remote)) return 0;
    } else if (!read(env, destination, 255, name)) return 0;
    ft_transfer_options input{};
    input.struct_size = sizeof(input);
    input.abi_version = FT_ABI_VERSION;
    input.directory = identity[0].c_str();
    input.scope = identity[1].c_str();
    input.task_id = identity[2].c_str();
    input.concurrency = static_cast<uint32_t>(concurrency);
    uint64_t ticket = 0;
    const auto status = upload ?
        ft_scheduler_claim(&input, FT_UPLOAD, remote[0].c_str(), remote[1].c_str(), remote[2].c_str(), nullptr, &ticket) :
        ft_scheduler_claim(&input, FT_DOWNLOAD, nullptr, nullptr, nullptr, name.c_str(), &ticket);
    return check(env, status) ? static_cast<jlong>(ticket) : 0;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_awsft_transfer_S3Transfer_nativeStep(JNIEnv* env, jclass, jlong ticket, jint action) noexcept {
    // 与 S3Transfer.Task 中的常量一一对应。只有撤回失败表示正常的状态竞争。
    switch (action) {
        case 0: {
            // 名额可能在下一次查询之前已归还。读取同一次调度中的真实入队结果。
            uint32_t queued = 0;
            return check(env, ft_scheduler_enqueue_ex(ticket, &queued)) && queued != 0;
        }
        case 1: return ft_scheduler_withdraw(ticket) == FT_OK;
        case 2: return check(env, ft_scheduler_finish(ticket));
        case 3: {
            const auto status = ft_scheduler_release(ticket);
            return status == FT_NOT_FOUND || check(env, status);
        }
        default: return check(env, FT_INVALID);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_io_awsft_transfer_S3Transfer_nativeReady(JNIEnv* env, jclass, jlong ticket, jobject listener) noexcept {
    auto type = env->GetObjectClass(listener);
    if (!type) return;
    auto event = std::unique_ptr<Admission>(new (std::nothrow) Admission);
    if (!event) { check(env, FT_OUT_OF_MEMORY); return; }
    event->notify = env->GetMethodID(type, "resolved", "(Z)V");
    if (!event->notify) return;
    if (env->GetJavaVM(&event->vm) != JNI_OK) { check(env, FT_INTERNAL); return; }
    event->listener = env->NewGlobalRef(listener);
    if (!event->listener) return;
    // 注册成功后回调是唯一所有者，可能在函数返回前就已销毁上下文。
    auto* data = event.release();
    const auto status = ft_scheduler_on_ready(ticket, Admission::dispatch, data);
    if (status != FT_OK) {
        env->DeleteGlobalRef(data->listener);
        delete data;
        check(env, status);
    }
}
