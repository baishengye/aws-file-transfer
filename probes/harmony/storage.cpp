#include "storage.h"
#include <memory>
#include <mutex>
#include <stdexcept>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sqlite3.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>

namespace {
void check(bool ok, const char* step) {
    if (!ok) {
        throw std::runtime_error(std::string(step) + " errno=" + std::to_string(errno));
    }
}

void eventLoop() {
    const int ep = epoll_create1(EPOLL_CLOEXEC);
    const int notify = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    const int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    check(ep >= 0 && notify >= 0 && timer >= 0, "create epoll/eventfd/timerfd");
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = notify;
    check(epoll_ctl(ep, EPOLL_CTL_ADD, notify, &event) == 0, "register eventfd");
    const uint64_t one = 1;
    check(write(notify, &one, sizeof(one)) == sizeof(one), "wake eventfd");
    check(epoll_wait(ep, &event, 1, 1000) == 1 && event.data.fd == notify, "epoll wake");
    close(notify);
    event.data.fd = timer;
    check(epoll_ctl(ep, EPOLL_CTL_ADD, timer, &event) == 0, "register timer");
    itimerspec timeout{};
    timeout.it_value.tv_nsec = 10000000;
    check(timerfd_settime(timer, 0, &timeout, nullptr) == 0, "start timer");
    check(epoll_wait(ep, &event, 1, 1000) == 1 && event.data.fd == timer, "epoll timer");
    close(timer);
    close(ep);
    puts("PASS epoll eventfd timerfd");
}

constexpr off_t MiB = 1024 * 1024;
constexpr off_t total = 13 * MiB;
constexpr off_t chunk = 64 * 1024;
static_assert(sizeof(off_t) >= 8);
void fill(unsigned char* buf, off_t at) {
    for (off_t i = 0; i < chunk; ++i) {
        buf[i] = static_cast<unsigned char>((at + i) % 251 + 1);
    }
}

void writeRange(int fd, off_t start, off_t end) {
    unsigned char buf[chunk];
    for (off_t at = start; at < end; at += chunk) {
        fill(buf, at);
        check(pwrite(fd, buf, chunk, at) == chunk, "pwrite");
    }
    check(fsync(fd) == 0, "fsync");
}

void sql(sqlite3* db, const char* query) {
    if (sqlite3_exec(db, query, nullptr, nullptr, nullptr) != SQLITE_OK) {
        throw std::runtime_error("sqlite rc=" + std::to_string(sqlite3_extended_errcode(db)));
    }
}

int confirmedMask(sqlite3* db) {
    sqlite3_stmt* statement = nullptr;
    check(sqlite3_prepare_v2(db, "SELECT sum(1 << (part-1)) FROM done", -1, &statement, nullptr)
        == SQLITE_OK, "prepare query");
    check(sqlite3_step(statement) == SQLITE_ROW, "query");
    const int mask = sqlite3_column_int(statement, 0);
    check(sqlite3_finalize(statement) == SQLITE_OK, "finalize");
    return mask;
}

struct ProbeFiles {
    int fd = -1;
    sqlite3* db = nullptr;
    ~ProbeFiles() {
        if (fd >= 0) close(fd);
        if (db) sqlite3_close_v2(db);
    }
};

// 保留数据库句柄和最后一个未提交事务，直至外部强制结束测试进程。
std::unique_ptr<ProbeFiles> pending;

std::string storage(const std::string& directory, bool resume) {
    if (pending) return "请先结束应用进程并重新打开";
    auto files = std::make_unique<ProbeFiles>();
    const auto path = directory + "/probe.part";
    const auto database = directory + "/probe.db";
    if (!resume) {
        eventLoop();
        // 仅清除本用例上次生成的合成文件。
        for (const auto& item : {path, database + "-journal", database}) {
            check(unlink(item.c_str()) == 0 || errno == ENOENT, "clear fixture");
        }
    }
    const int fd = files->fd = open(path.c_str(), O_RDWR | O_NOFOLLOW | (resume ? 0 : O_CREAT | O_EXCL), 0600);
    check(fd >= 0, "open probe.part");
    auto& db = files->db;
    check(sqlite3_open_v2(database.c_str(), &db, SQLITE_OPEN_READWRITE | (resume ? 0 : SQLITE_OPEN_CREATE),
        nullptr) == SQLITE_OK, "open sqlite");
    sql(db, "PRAGMA synchronous=FULL");
    if (!resume) {
        sql(db, "CREATE TABLE done(part INTEGER PRIMARY KEY)");
        writeRange(fd, 0, 5 * MiB);
        sql(db, "BEGIN; INSERT INTO done VALUES(1); COMMIT");
        writeRange(fd, 10 * MiB, total);
        sql(db, "BEGIN; INSERT INTO done VALUES(3); COMMIT");
        // 将脏页刷出但不提交事务，也不主动关闭数据库，让重启后的 SQLite 执行回滚。
        sql(db, "BEGIN; INSERT INTO done VALUES(2)");
        check(sqlite3_db_cacheflush(db) == SQLITE_OK, "flush uncommitted pages");
        std::printf("PREPARED sqlite=%s done=1,3 uncommitted=2\n", sqlite3_libversion());
        pending = std::move(files);
        return "epoll、eventfd、timerfd 通过。第 1、3 段已落盘，第 2 段事务未提交。请结束应用进程，重启后点恢复。";
    }
    struct stat st{};
    check(fstat(fd, &st) == 0 && st.st_size == total, "file length");
    // 写入尾段已使文件达到目标长度。位掩码 0b101 才能证明仅第 1、3 段已确认。
    check(confirmedMask(db) == 5, "restart must preserve only 1,3");
    writeRange(fd, 5 * MiB, 10 * MiB);
    sql(db, "BEGIN; INSERT INTO done VALUES(2); COMMIT");
    check(confirmedMask(db) == 7, "all parts");
    unsigned char expected[chunk], actual[chunk];
    for (off_t at = 0; at < total; at += chunk) {
        fill(expected, at);
        check(pread(fd, actual, chunk, at) == chunk, "pread");
        check(std::memcmp(expected, actual, chunk) == 0, "byte comparison");
    }
    check(sqlite3_close(db) == SQLITE_OK, "close sqlite");
    files->db = nullptr;
    check(unlink(path.c_str()) == 0 && unlink(database.c_str()) == 0, "cleanup");
    puts("PASS restart confirmed=1,3 repaired=2 verified=13631488");
    return "恢复通过。仅补第 2 段，13 MiB 逐字节一致，已清理测试文件。";
}
} // namespace

std::string runStorageProbe(const std::string& directory, bool resume) {
    static std::mutex guard;
    std::lock_guard<std::mutex> lock(guard);
    try {
        return storage(directory, resume);
    } catch (const std::exception& e) {
        return std::string("FAIL ") + e.what();
    }
}
