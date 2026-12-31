#pragma once
#include <stdint.h>

namespace ft {
enum class FileStatus { Ok, Io, RandomAccessRequired, UnknownLength, Changed, DigestError };
struct FileIdentity {
    uint64_t length = 0;
    char sha256[65]{};
};

/**
 * @brief 分块读取文件并计算完整 SHA-256，保留宿主的读写位置。
 * @param fd 有效至本次调用结束的借用描述符。
 * @param result 仅成功时可使用的长度与摘要，保留在本地。
 * @note 调用方需串行管理独立 CAL 实例与其他 CRT 使用者的生命周期。
 */
__attribute__((visibility("default"))) FileStatus identifyFile(int fd, FileIdentity& result) noexcept;
} // namespace ft
