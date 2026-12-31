#pragma once

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace ft {

/**
 * @brief 合并同一任务、同一凭证版本的并发续签请求。
 *
 * 每次执行任务创建一个实例，多个工作线程共享它。只有第一个报告当前凭证
 * 过期的线程调用宿主，其余线程等待结果。已发出的请求继续持有原快照。
 *
 * @tparam T 由宿主授权信息创建的传输客户端或凭证对象，使用共享所有权。
 * @note 等待是阻塞式的。宿主提供者应设置超时，不能回调本实例并等待自己完成。
 * @warning 续签失败或停止后实例不可再用。销毁前需等待所有调用线程退出。
 */
template<class T>
class CredentialRefresh {
public:
    /// 请求签名时保留此快照，收到过期响应时用同一代次调用 onExpired。
    struct Snapshot {
        std::uint64_t generation;
        std::shared_ptr<T> value;
    };
    /// 宿主的新授权必须绑定原目标，防止续签后写入其他桶或对象。
    struct Grant {
        std::string target;
        std::shared_ptr<T> value;
    };

    /**
     * @param target 任务的稳定目标标识，由端点、区域、寻址方式、桶和对象键共同确定。
     * @param initial 首次授权的非空对象，初始代次为 1。
     * @throws std::runtime_error 目标为空或没有可用的初始授权。
     */
    CredentialRefresh(std::string target, std::shared_ptr<T> initial)
        : target_(std::move(target)), active_{1, std::move(initial)} {
        if (target_.empty() || !active_.value) throw std::runtime_error("step=refresh_initial");
    }

    /// 等待正在进行的续签完成，返回可用快照。已停止或续签失败时抛出异常。
    Snapshot current() const {
        std::unique_lock<std::mutex> lock(mutex_);
        wait(lock);
        return active_;
    }

    /**
     * @brief 处理明确的 ExpiredToken 响应。普通 403 应由调用方按授权错误处理。
     * @param used 失败请求实际使用的签名代次。迟到的旧代次响应直接复用新授权。
     * @param retries 同一逻辑请求的已重试次数。仅允许首次续签后重放一次。
     * @param provider 返回 Grant 的宿主回调。在锁外运行，不得依赖当前任务的续签结果。
     * @return 可用于重新签名的快照。调用方负责重放原请求。
     * @throws std::runtime_error 代次无效、重试超限、授权被拒、目标改变、宿主失败或任务已停止。
     */
    template<class Provider>
    Snapshot onExpired(std::uint64_t used, unsigned retries, Provider&& provider) {
        if (retries != 0) throw std::runtime_error("step=refresh_limit");
        std::unique_lock<std::mutex> lock(mutex_);
        wait(lock);
        if (!used || used > active_.generation) throw std::runtime_error("step=refresh_generation");
        if (used < active_.generation) return active_;
        // 在解锁前占用续签资格，确保其他工作线程只等待，不重复请求宿主。
        refreshing_ = true;
        lock.unlock();

        Grant next;
        const char* error = nullptr;
        try {
            next = std::forward<Provider>(provider)();
            if (!next.value) error = "step=refresh_denied";
            else if (next.target != target_) error = "step=refresh_target";
        } catch (...) {
            error = "step=refresh_provider"; // 宿主异常可能带密钥，只保留固定错误码。
        }

        lock.lock();
        // 等待宿主时可能已调用 stop()。保留首次失败原因，禁止迟到的授权复活任务。
        // 把旧客户端移到局部变量，解锁后再析构，避免网络资源回收阻塞其他线程。
        auto retired = std::move(active_.value);
        if (!failure_) failure_ = error;
        if (!failure_) active_ = {used + 1, std::move(next.value)};
        refreshing_ = false;
        error = failure_;
        auto result = active_;
        lock.unlock();
        ready_.notify_all();
        if (error) throw std::runtime_error(error);
        return result;
    }

    /**
     * @brief 禁止继续取凭证并唤醒等待者，可重复调用。
     * @note 不打断已进入宿主的调用，也不撤销其他线程持有的快照。
     */
    void stop() {
        std::shared_ptr<T> retired;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!failure_) failure_ = "step=refresh_stopped";
            retired.swap(active_.value);
        }
        ready_.notify_all();
    }

private:
    void wait(std::unique_lock<std::mutex>& lock) const {
        ready_.wait(lock, [this] { return !refreshing_ || failure_; });
        if (failure_) throw std::runtime_error(failure_);
    }

    const std::string target_;
    Snapshot active_;
    mutable std::mutex mutex_;
    mutable std::condition_variable ready_;
    bool refreshing_ = false;
    const char* failure_ = nullptr;
};
} // namespace ft
