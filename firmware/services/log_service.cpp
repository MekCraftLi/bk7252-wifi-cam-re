#include "log_service.hpp"

#include <cstdarg>
#include <cstdio>

namespace bk::services {

void LogService::init(core::LogLevel level, bool uart_mirror) noexcept {
    ring_.clear();
    level_ = (static_cast<uint8_t>(level) <= core::kLogLevelMax)
                 ? level
                 : core::LogLevel::Info;
    uart_mirror_ = uart_mirror;
    filtered_dropped_ = 0u;
}

void LogService::reset() noexcept {
    ring_.clear();
    filtered_dropped_ = 0u;
}

void LogService::set_level(core::LogLevel level) noexcept {
    if (static_cast<uint8_t>(level) <= core::kLogLevelMax) {
        level_ = level;
    }
}

void LogService::log_raw(core::LogLevel level, const uint8_t* data,
                         size_t len) noexcept {
    if (data == nullptr || len == 0u) {
        return;
    }
    if (level_ == core::LogLevel::Off ||
        static_cast<uint8_t>(level) > static_cast<uint8_t>(level_)) {
        filtered_dropped_ += static_cast<uint32_t>(len);
        return;
    }
    ring_.write(data, len);
}

void LogService::printf(core::LogLevel level, const char* fmt, ...) noexcept {
    if (fmt == nullptr) {
        return;
    }
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    const size_t len = (static_cast<size_t>(n) >= sizeof(buf))
                           ? (sizeof(buf) - 1u)
                           : static_cast<size_t>(n);
    log_raw(level, reinterpret_cast<const uint8_t*>(buf), len);
}

size_t LogService::read_slice(size_t offset, uint8_t* out, size_t max_len,
                              size_t* out_total) const noexcept {
    return ring_.read_at(offset, out, max_len, out_total);
}

}  // namespace bk::services
