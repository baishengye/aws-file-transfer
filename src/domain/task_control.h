#pragma once

#include <cstdint>
#include <stdexcept>

namespace ft {

/**
 * @brief 每个任务的用户意图与执行代次。由串行控制队列更新。
 * 先将新状态持久化，再按新意图调度。已经发出的操作仍携带旧代次。
 */
enum class Intent { Run, Pause, Cancel };

class TaskControl {
public:
    explicit TaskControl(Intent intent = Intent::Run, uint64_t epoch = 1)
        : intent_(intent), epoch_(epoch) {
        if (!epoch_) throw std::invalid_argument("Invalid epoch");
    }

    Intent intent() const { return intent_; }
    uint64_t epoch() const { return epoch_; }
    bool canDispatch() const { return intent_ == Intent::Run; }
    /// 仅运行中的当前代次可提交回执。此检查不能撤回已发生的文件写入。
    bool accepts(uint64_t epoch) const { return canDispatch() && epoch_ == epoch; }

    /// 同一意图重复提交不改变代次。取消后不再派发数据请求，清理由上层负责。
    TaskControl change(Intent desired) const {
        if (intent_ == desired || intent_ == Intent::Cancel) return *this;
        return TaskControl(desired, epoch_ + 1);
    }

    /// 进程重开只使运行任务的旧回调失效，暂停与取消状态保持原样。
    TaskControl reopen() const {
        return canDispatch() ? TaskControl(intent_, epoch_ + 1) : *this;
    }

private:
    Intent intent_;
    uint64_t epoch_;
};
} // namespace ft
