#pragma once
// 仅由分片 C 接口的实现单元编译，保证同一个 SDK 映像内所有平台入口共享预算。
#include "file_transfer_multipart.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <list>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>

namespace ft::schedule {
namespace {
bool valid(const char* value, size_t limit) {
    return value && *value && strnlen(value, limit + 1) <= limit;
}

bool validDestination(const char* name) {
    if (!valid(name, 255) || !strcmp(name, ".") || !strcmp(name, "..") || !strncmp(name, ".ft-", 4))
        return false;
    for (auto p = reinterpret_cast<const unsigned char*>(name); *p; ++p)
        if (*p < 32 || *p == 127 || *p == '/' || *p == '\\') return false;
    return true;
}

// 只对比较键做归一化，不改写实际签名端点、对象键或文件名。
std::string origin(std::string endpoint) {
    for (char& c : endpoint) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    auto colon = endpoint.find_last_of(':');
    if (colon != std::string::npos && colon + 1 < endpoint.size() &&
        endpoint.find_first_not_of("0123456789", colon + 1) == std::string::npos) {
        auto first = endpoint.find_first_not_of('0', colon + 1);
        if (first != std::string::npos) endpoint.erase(colon + 1, first - colon - 1);
        // 两个协议的默认端口不同。保留协议本身，避免把 HTTP 和 HTTPS 混为同一端点。
        const auto port = std::string_view(endpoint).substr(colon + 1);
        if ((port == "443" && endpoint.compare(0, 8, "https://") == 0) ||
            (port == "80" && endpoint.compare(0, 7, "http://") == 0)) endpoint.resize(colon);
    }
    return endpoint;
}

struct Identity { std::string task, resource; uint32_t direction; bool directPut = false; };

bool identify(Identity& id, const ft_transfer_options& o, uint32_t direction, const char* endpoint,
              const char* bucket, const char* key, const char* destination) {
    if (!valid(o.directory, 4095) || o.directory[0] != '/' || !valid(o.scope, 100) ||
        !valid(o.task_id, 255) || !o.concurrency || o.concurrency > FT_MAX_CONCURRENT_PARTS) return false;
    std::string dir(o.directory);
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    if (dir == "/" || dir.find("//") != std::string::npos ||
        (dir + "/").find("/./") != std::string::npos || (dir + "/").find("/../") != std::string::npos)
        return false;
    // C 字符串不含内嵌零，使用零作字段分隔，避免 scope 或 key 内的分隔字符造成串号。
    id.direction = direction;
    id.task = dir + '\0' + o.scope + '\0' + o.task_id;
    if (direction == FT_UPLOAD) {
        if (!valid(endpoint, 270) || !valid(bucket, 63) || !valid(key, 1024)) return false;
        id.resource = "U" + origin(endpoint) + '\0' + bucket + '\0' + key;
    } else {
        if (direction != FT_DOWNLOAD || !validDestination(destination)) return false;
        // 下载发布在目录本身，两个 scope 共用目录时也必须互斥。
        id.resource = "D" + dir + '\0' + destination;
    }
    return true;
}

struct Notification {
    ft_scheduler_callback fn = nullptr;
    void* data = nullptr;
    void send(ft_status result) const noexcept { if (fn) fn(result, data); }
};

enum class State { Held, Waiting, Ready };
struct Instance {
    Identity id;
    uint32_t slots;
    uint64_t order = 0;
    State state = State::Held;
    bool registered = false, executing = false;
    // 取消意图只在本次调度期间有效，不触碰任何持久化的同名任务。
    std::atomic<bool> canceled{false};
    Notification listener{};
    std::list<uint64_t>::iterator position{};
    Instance(Identity&& value, uint32_t weight) : id(std::move(value)), slots(weight) {}
};

class Scheduler {
    std::mutex mutex;
    uint32_t files = 2, parts = 2, requests = 2, running = 0, reserved = 0;
    uint32_t limits[2] = {2, 2}, activeByDirection[2] = {};
    uint64_t serial = 0, nextOrder = 0;
    std::unordered_map<uint64_t, Instance> jobs;
    std::unordered_map<std::string, uint64_t> tasks, resources;
    // 只比较两个方向的队首。某一方向已满时无需扫描同方向的全部等待任务。
    std::list<uint64_t> fifo[2];

    // 一次派发至多填满所有文件名额。释放路径不再申请内存。所有用户回调都在解锁之后触发。
    struct Batch {
        Notification canceled;
        Notification ready[FT_MAX_CONCURRENT_FILES];
        unsigned count = 0;
        void deliver() const noexcept {
            canceled.send(FT_CONFLICT);
            for (unsigned i = 0; i < count; ++i) ready[i].send(FT_OK);
        }
    };

    void dispatch(Batch& batch) {
        while (running < files) {
            const bool upload = activeByDirection[FT_UPLOAD] < limits[FT_UPLOAD] && !fifo[FT_UPLOAD].empty();
            const bool download = activeByDirection[FT_DOWNLOAD] < limits[FT_DOWNLOAD] && !fifo[FT_DOWNLOAD].empty();
            if (!upload && !download) break;
            // 两个方向都有空位时，以本轮入队顺序为准。暂停恢复的旧实例排到队尾。
            auto direction = !download || (upload && jobs.at(fifo[FT_UPLOAD].front()).order <
                                                      jobs.at(fifo[FT_DOWNLOAD].front()).order)
                             ? FT_UPLOAD : FT_DOWNLOAD;
            auto& job = jobs.at(fifo[direction].front());
            // 只有方向已满才允许绕过。若共享分片名额不足，先等大任务，避免小任务长期抢占。
            if (reserved + job.slots > requests) break;
            fifo[direction].pop_front();
            ++activeByDirection[direction];
            job.state = State::Ready;
            ++running;
            reserved += job.slots;
            if (job.listener.fn) {
                batch.ready[batch.count++] = job.listener;
                job.listener = {};
            }
        }
    }
public:
    ft_status configure(uint32_t f, uint32_t p, uint32_t r, uint32_t up, uint32_t down) {
        if (!f || f > FT_MAX_CONCURRENT_FILES || !p || p > FT_MAX_CONCURRENT_PARTS ||
            !r || r > FT_MAX_CONCURRENT_REQUESTS || !up || up > FT_MAX_CONCURRENT_FILES ||
            !down || down > FT_MAX_CONCURRENT_FILES) return FT_INVALID;
        std::lock_guard<std::mutex> lock(mutex);
        if (!jobs.empty()) return FT_BUSY;
        files = f;
        parts = p;
        requests = r;
        limits[FT_UPLOAD] = up;
        limits[FT_DOWNLOAD] = down;
        return FT_OK;
    }

    void stats(uint32_t* active, uint32_t* waiting, uint32_t* used) {
        std::lock_guard<std::mutex> lock(mutex);
        if (active) *active = running;
        if (waiting) *waiting = static_cast<uint32_t>(fifo[FT_UPLOAD].size() + fifo[FT_DOWNLOAD].size());
        if (used) *used = reserved;
    }

    ft_status claim(Identity&& id, uint32_t concurrency, uint64_t& ticket) {
        std::lock_guard<std::mutex> lock(mutex);
        if (tasks.count(id.task)) return FT_BUSY;
        if (resources.count(id.resource)) return FT_CONFLICT;
        if (serial >= 9007199254740991ULL || jobs.size() >= UINT32_MAX) return FT_BUSY;
        const auto token = ++serial;
        auto entry = jobs.try_emplace(token, std::move(id), std::min({concurrency, parts, requests})).first;
        try {
            tasks.emplace(entry->second.id.task, token);
            resources.emplace(entry->second.id.resource, token);
        } catch (...) {
            tasks.erase(entry->second.id.task);
            jobs.erase(entry);
            throw;
        }
        ticket = token;
        return FT_OK;
    }

    ft_status enqueue(uint64_t ticket, uint32_t* queued = nullptr) {
        Batch batch;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = jobs.find(ticket);
            if (it == jobs.end()) return FT_NOT_FOUND;
            auto& job = it->second;
            if (job.state != State::Held) return FT_BUSY;
            job.canceled = false;
            auto& queue = fifo[job.id.direction];
            job.position = queue.insert(queue.end(), ticket);
            job.order = ++nextOrder;
            job.state = State::Waiting;
            dispatch(batch);
            // 在调度锁内只读取这一份任务的结果，不能由全局等待数推断单个文件的状态。
            if (queued) *queued = job.state == State::Waiting ? 1u : 0u;
        }
        batch.deliver();
        return FT_OK;
    }

    ft_status listen(uint64_t ticket, Notification callback) {
        if (!callback.fn) return FT_INVALID;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = jobs.find(ticket);
            if (it == jobs.end()) return FT_NOT_FOUND;
            auto& job = it->second;
            if (job.state == State::Held) return FT_CONFLICT;
            if (job.registered) return FT_BUSY;
            job.registered = true;
            if (job.state == State::Waiting) {
                job.listener = callback;
                return FT_OK;
            }
        }
        callback.send(FT_OK);
        return FT_OK;
    }

    enum class End { Withdraw, Finish, Release };
    ft_status end(uint64_t ticket, End action) {
        Batch batch;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = jobs.find(ticket);
            if (it == jobs.end()) return FT_NOT_FOUND;
            auto& job = it->second;
            if (action == End::Withdraw && job.state != State::Waiting) return FT_CONFLICT;
            if (job.executing) return FT_BUSY;
            if (job.state == State::Waiting) {
                fifo[job.id.direction].erase(job.position);
                batch.canceled = job.listener;
            } else if (job.state == State::Ready) {
                --running;
                --activeByDirection[job.id.direction];
                reserved -= job.slots;
            }
            if (action == End::Release) {
                tasks.erase(job.id.task);
                resources.erase(job.id.resource);
                jobs.erase(it);
            } else {
                job.listener = {};
                job.registered = false;
                job.state = State::Held;
            }
            dispatch(batch);
        }
        batch.deliver();
        return FT_OK;
    }

    ft_status cancelPut(uint64_t ticket) {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = jobs.find(ticket);
        if (it == jobs.end()) return FT_NOT_FOUND;
        auto& job = it->second;
        if (!job.id.directPut || job.state != State::Ready) return FT_CONFLICT;
        job.canceled = true;
        return FT_OK;
    }

    ft_status begin(uint64_t ticket, const Identity& id, uint32_t& concurrency,
                    const std::atomic<bool>** cancel) {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = jobs.find(ticket);
        if (it == jobs.end()) return FT_NOT_FOUND;
        auto& job = it->second;
        if (job.state != State::Ready || job.id.task != id.task || job.id.resource != id.resource ||
            job.id.directPut != id.directPut)
            return FT_CONFLICT;
        if (job.executing) return FT_BUSY;
        job.executing = true;
        // executing 置位期间 end 不会删除实例，unordered_map 扩容也不使元素地址失效。
        if (cancel) *cancel = &job.canceled;
        concurrency = std::min(concurrency, job.slots);
        return FT_OK;
    }

    void exited(uint64_t ticket) {
        std::lock_guard<std::mutex> lock(mutex);
        jobs.at(ticket).executing = false;
    }
};

Scheduler& shared() {
    static Scheduler scheduler;
    return scheduler;
}

// 兼容旧同步入口。只有显式调用同步 API 的工作线程才等待，托管任务通过回调异步获准。
// 进度回调中重入同步传输可能等待本线程占用的名额，直接报告忙。
thread_local bool executing = false;
class Permit {
    uint64_t token = 0;
    bool owned = false, active = false;
    struct Gate {
        std::mutex mutex;
        std::condition_variable condition;
        bool ready = false;
        ft_status status = FT_INTERNAL;
        static void signal(ft_status status, void* data) {
            auto& gate = *static_cast<Gate*>(data);
            std::lock_guard<std::mutex> lock(gate.mutex);
            gate.ready = true;
            gate.status = status;
            gate.condition.notify_one();
        }
    };
public:
    Permit() = default;
    Permit(const Permit&) = delete;
    Permit& operator=(const Permit&) = delete;
    ft_status acquire(ft_transfer_options& opts, const ft_s3_target& target, const char* destination) {
        if (executing) return FT_BUSY;
        Identity id;
        if (!identify(id, opts, destination ? FT_DOWNLOAD : FT_UPLOAD,
                      target.endpoint, target.bucket, target.object_key, destination)) return FT_INVALID;
        return acquire(opts, id, nullptr);
    }
    ft_status acquire(ft_transfer_options& opts, const Identity& id, const std::atomic<bool>** cancel) {
        if (executing) return FT_BUSY;
        token = opts.scheduler_ticket;
        if (!token) {
            Gate gate;
            auto status = shared().claim(Identity(id), opts.concurrency, token);
            if (status != FT_OK) return status;
            owned = true;
            if ((status = shared().enqueue(token)) != FT_OK) return status;
            if ((status = shared().listen(token, {Gate::signal, &gate})) != FT_OK) return status;
            std::unique_lock<std::mutex> lock(gate.mutex);
            gate.condition.wait(lock, [&] { return gate.ready; });
            if (gate.status != FT_OK) return gate.status;
        }
        auto status = shared().begin(token, id, opts.concurrency, cancel);
        if (status == FT_OK) active = executing = true;
        return status;
    }
    ~Permit() {
        if (active) {
            executing = false;
            shared().exited(token);
        }
        if (owned) shared().end(token, Scheduler::End::Release);
    }
};

template<class Fn> ft_status guarded(Fn fn) noexcept {
    try { return fn(); }
    catch (const std::bad_alloc&) { return FT_OUT_OF_MEMORY; }
    catch (...) { return FT_INTERNAL; }
}
} // namespace
} // namespace ft::schedule

extern "C" {
ft_status ft_scheduler_configure(uint32_t files, uint32_t parts, uint32_t requests) {
    return ft_scheduler_configure_ex(files, parts, requests, files, files);
}
ft_status ft_scheduler_configure_ex(uint32_t files, uint32_t parts, uint32_t requests,
                                    uint32_t uploads, uint32_t downloads) {
    return ft::schedule::shared().configure(files, parts, requests, uploads, downloads);
}
void ft_scheduler_stats(uint32_t* running, uint32_t* waiting, uint32_t* reserved) {
    ft::schedule::shared().stats(running, waiting, reserved);
}
ft_status ft_scheduler_claim(const ft_transfer_options* options, uint32_t direction,
                             const char* endpoint, const char* bucket, const char* key,
                             const char* destination, uint64_t* ticket) {
    if (!ticket) return FT_INVALID;
    *ticket = 0;
    if (!options || options->struct_size < sizeof(*options) || options->abi_version != FT_ABI_VERSION)
        return FT_INVALID;
    return ft::schedule::guarded([&]() -> ft_status {
        ft::schedule::Identity id;
        if (!ft::schedule::identify(id, *options, direction, endpoint, bucket, key, destination)) return FT_INVALID;
        return ft::schedule::shared().claim(std::move(id), options->concurrency, *ticket);
    });
}
ft_status ft_scheduler_enqueue(uint64_t ticket) {
    return ft::schedule::guarded([&] { return ft::schedule::shared().enqueue(ticket); });
}
ft_status ft_scheduler_enqueue_ex(uint64_t ticket, uint32_t* queued) {
    if (!queued) return FT_INVALID;
    *queued = 0;
    return ft::schedule::guarded([&] { return ft::schedule::shared().enqueue(ticket, queued); });
}
ft_status ft_scheduler_on_ready(uint64_t ticket, ft_scheduler_callback callback, void* data) {
    return ft::schedule::shared().listen(ticket, {callback, data});
}
ft_status ft_scheduler_withdraw(uint64_t ticket) {
    return ft::schedule::shared().end(ticket, ft::schedule::Scheduler::End::Withdraw);
}
ft_status ft_scheduler_finish(uint64_t ticket) {
    return ft::schedule::shared().end(ticket, ft::schedule::Scheduler::End::Finish);
}
ft_status ft_scheduler_release(uint64_t ticket) {
    return ft::schedule::shared().end(ticket, ft::schedule::Scheduler::End::Release);
}
}
