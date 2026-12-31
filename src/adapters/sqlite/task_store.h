#pragma once

#include "domain/task_control.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ft {

enum class Phase { Active, Finalizing, Succeeded };
enum class Direction { Upload, Download };

/// 持久化任务快照。只保存资源与会话标识，临时授权材料不进入任务表。
struct StoredTask {
    std::string id, resource, session, result;
    uint64_t bytes = 0, partBytes = 0, confirmed = 0;
    TaskControl control;
    Phase phase = Phase::Active;
    bool pendingAck = false;
    Direction direction = Direction::Upload;
    std::string version, temporary;
};

/// 托管待办与分片任务独立，初次联网前也可以登记、暂停和恢复。
struct QueueEntry {
    std::string id;
    Direction direction;
    bool paused;
};

/// 上传时 etag 表示服务端分片回执，下载时记录该区间对应的对象版本。
struct StoredPart {
    uint32_t number;
    uint64_t length;
    std::string etag;
};

/**
 * @brief 位于应用私有目录的独立任务库，按 scope 分开存储。单个句柄串行使用。
 * @details 写操作返回 false 表示任务缺失或状态冲突。参数错误抛出 invalid_argument，
 * 存储异常抛出不含用户数据的 runtime_error，均由 C 接口统一映射。
 */
class TaskStore {
public:
    TaskStore(const std::string& directory, const std::string& scope);
    ~TaskStore();
    TaskStore(const TaskStore&) = delete;
    TaskStore& operator=(const TaskStore&) = delete;
    bool create(const std::string& id, const std::string& resource, uint64_t bytes, uint64_t partBytes);
    bool createDownload(const std::string& id, const std::string& resource, uint64_t bytes, uint64_t partBytes,
                        const std::string& version, const std::string& temporary);
    std::optional<StoredTask> get(const std::string& id);
    std::optional<StoredPart> part(const std::string& id, uint32_t number);
    std::vector<StoredPart> parts(const std::string& id);
    bool change(const std::string& id, uint64_t epoch, Intent intent);
    bool reopen(const std::string& id, uint64_t epoch);
    /// 绑定新的上传会话时，原会话的回执与已确认字节数一起失效。
    bool bindSession(const std::string& id, uint64_t epoch, const std::string& session);
    bool commitPart(const std::string& id, uint64_t epoch, const std::string& session, const StoredPart& part);
    bool discardPart(const std::string& id, uint64_t epoch, const std::string& session, uint32_t number);
    /// 分片覆盖全部字节后持久化合并意图，以便重启时区分尚未合并与应答丢失。
    bool finalizing(const std::string& id, uint64_t epoch, const std::string& session);
    /// 仅在调用方确定未发出合并请求或未发布文件时回退，结果未知时须保留原阶段。
    bool rollbackFinalizing(const std::string& id, uint64_t epoch, const std::string& binding);
    bool finish(const std::string& id, uint64_t epoch, const std::string& session, const std::string& result);
    bool resetDownload(const std::string& id, uint64_t epoch, const std::string& temporary);
    /// 调用方先校验 Range 与对象版本，按偏移写入并同步，再持久化区间回执。
    bool commitRange(const std::string& id, uint64_t epoch, const std::string& version,
                     const std::string& temporary, uint32_t number, uint64_t length);
    /// 在发布前阻止其他控制者继续暂停、取消或更新回执。
    bool publishing(const std::string& id, uint64_t epoch, const std::string& version,
                    const std::string& temporary);
    bool finishDownload(const std::string& id, uint64_t epoch, const std::string& version,
                        const std::string& temporary, const std::string& result);
    /// 包含暂停、合并或发布中的任务。取消后仅保留仍需外部清理的任务。
    std::vector<std::string> unfinished();
    /// 外部清理完成后清空绑定，保留任务历史、已确认字节数和全部回执。
    bool markCleaned(const std::string& id, uint64_t epoch);
    std::vector<std::string> pending();
    bool acknowledge(const std::string& id);
    std::vector<QueueEntry> queue();
    bool enqueue(const QueueEntry& entry);
    bool pauseQueued(const std::string& id, bool paused);
    void removeQueued(const std::string& id);
private:
    bool recordPart(const StoredTask& task, const StoredPart& part);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace ft
