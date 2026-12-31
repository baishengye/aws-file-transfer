#include "file_identity.h"
#include <aws/cal/cal.h>
#include <aws/cal/hash.h>
#include <aws/common/allocator.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <memory>

namespace ft {
#ifndef FT_S3_OWNS_CAL
namespace {
struct Cal {
    Cal() { aws_cal_library_init(aws_default_allocator()); }
    ~Cal() {
        aws_cal_thread_clean_up();
        aws_cal_library_clean_up();
    }
};
} // namespace
#endif

FileStatus identifyFile(int fd, FileIdentity& result) noexcept {
    static_assert(sizeof(off_t) >= 8);
    result = {};
    struct stat start{}, end{};
    if (fstat(fd, &start) != 0) return FileStatus::Io;
    if (S_ISFIFO(start.st_mode) || S_ISSOCK(start.st_mode)) return FileStatus::RandomAccessRequired;
    if (start.st_size < 0 || (start.st_size == 0 && !S_ISREG(start.st_mode)))
        return FileStatus::UnknownLength;
#ifndef FT_S3_OWNS_CAL
    // 独立诊断进程没有常驻的 S3 客户端，需要自行管理 CAL 的生命周期。
    Cal cal;
#endif
    std::unique_ptr<aws_hash, decltype(&aws_hash_destroy)> hash(aws_sha256_new(aws_default_allocator()),
                                                               aws_hash_destroy);
    if (!hash) return FileStatus::DigestError;
    std::array<uint8_t, 64 * 1024> block{};
    off_t offset = 0;
    while (offset < start.st_size) {
        auto amount = std::min<off_t>(start.st_size - offset, block.size());
        auto n = pread(fd, block.data(), amount, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return errno == ESPIPE ? FileStatus::RandomAccessRequired : FileStatus::Io;
        if (n == 0) return FileStatus::Changed;
        auto input = aws_byte_cursor_from_array(block.data(), static_cast<size_t>(n));
        if (aws_hash_update(hash.get(), &input)) return FileStatus::DigestError;
        offset += n;
    }
    // 读取跨越多次系统调用。首尾状态不一致时，不能把摘要用作恢复依据。
    if (fstat(fd, &end) != 0) return FileStatus::Io;
    // Darwin 和 Linux 的纳秒时间戳成员名不同，均保留完整精度。
#if defined(__APPLE__)
    const auto before = start.st_mtimespec, after = end.st_mtimespec;
#else
    const auto before = start.st_mtim, after = end.st_mtim;
#endif
    if (end.st_size != start.st_size || after.tv_sec != before.tv_sec ||
        after.tv_nsec != before.tv_nsec || end.st_ino != start.st_ino ||
        end.st_dev != start.st_dev) return FileStatus::Changed;
    uint8_t digest[AWS_SHA256_LEN]{};
    auto bytes = aws_byte_buf_from_empty_array(digest, sizeof digest);
    if (aws_hash_finalize(hash.get(), &bytes, 0) || bytes.len != sizeof digest) return FileStatus::DigestError;
    constexpr char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof digest; ++i) {
        result.sha256[i * 2] = hex[digest[i] >> 4];
        result.sha256[i * 2 + 1] = hex[digest[i] & 15];
    }
    result.length = static_cast<uint64_t>(offset);
    return FileStatus::Ok;
}
} // namespace ft
