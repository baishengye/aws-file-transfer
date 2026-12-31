#pragma once

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ft {

/// 片号从 1 开始，文件偏移从 0 开始。
struct Part {
    uint32_t number;
    uint64_t offset;
    uint64_t length;
    /// 返回 HTTP Range 的闭区间，尾字节偏移为起点加长度再减一。
    std::string bounds() const {
        return std::to_string(offset) + "-" + std::to_string(offset + length - 1);
    }
};

/**
 * @brief 根据逻辑文件长度和固定片长计算分片边界。
 * 零字节对象走整文件 PUT 或 GET。服务端片数和分片大小限制由调用方检查。
 */
class PartPlan {
public:
    PartPlan(uint64_t bytes, uint64_t partSize) : bytes_(bytes), partSize_(partSize) {
        if (bytes == 0 || partSize == 0 || (bytes - 1) / partSize >= UINT32_MAX)
            throw std::invalid_argument("Invalid part plan");
    }

    /// 先减一再整除，避免大文件向上取整时加法溢出。
    uint32_t count() const { return static_cast<uint32_t>(1 + (bytes_ - 1) / partSize_); }
    uint64_t size() const { return bytes_; }
    Part at(uint32_t n) const {
        if (n == 0 || n > count()) throw std::out_of_range("Invalid part number");
        uint64_t start = (n - 1) * partSize_;
        return {n, start, std::min(partSize_, bytes_ - start)};
    }

    /// 偏移写入前须同时核对 206、范围、总长、收到的字节数和对象版本。
    /// 返回 false 时丢弃完整响应，不写文件也不提交回执。
    bool accepts(uint32_t n, int status, std::string_view contentRange, uint64_t received,
                 std::string_view savedETag, std::string_view responseETag) const {
        auto part = at(n);
        return status == 206 && !savedETag.empty() && savedETag == responseETag &&
               received == part.length &&
               contentRange == "bytes " + part.bounds() + "/" + std::to_string(bytes_);
    }

private:
    uint64_t bytes_, partSize_;
};
} // namespace ft
