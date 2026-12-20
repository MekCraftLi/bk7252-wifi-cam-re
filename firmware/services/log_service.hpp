#ifndef BK_SERVICES_LOG_SERVICE_HPP
#define BK_SERVICES_LOG_SERVICE_HPP

#include <cstddef>
#include <cstdint>

#include "../config/app_config.hpp"
#include "../core/types.hpp"
#include "../utils/ring_buffer.hpp"

namespace bk::services {

/* Fixed RingBuffer<8192> leveled logger. `dropped()` counts both
 * level-filtered bytes and bytes overwritten in the ring. */
class LogService {
   public:
    constexpr LogService() noexcept
        : ring_{},
          level_(core::LogLevel::Info),
          uart_mirror_(false),
          filtered_dropped_(0u) {}

    void init(core::LogLevel level = core::LogLevel::Info,
              bool uart_mirror = false) noexcept;
    void reset() noexcept;

    void set_level(core::LogLevel level) noexcept;
    core::LogLevel level() const noexcept { return level_; }
    void set_uart_mirror(bool enabled) noexcept { uart_mirror_ = enabled; }
    bool uart_mirror() const noexcept { return uart_mirror_; }

    void log_raw(core::LogLevel level, const uint8_t* data,
                 size_t len) noexcept;
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    void printf(core::LogLevel level, const char* fmt, ...) noexcept;

    size_t read_slice(size_t offset, uint8_t* out, size_t max_len,
                      size_t* out_total = nullptr) const noexcept;
    size_t used() const noexcept { return ring_.used(); }
    uint32_t dropped() const noexcept {
        return ring_.dropped() + filtered_dropped_;
    }
    size_t capacity() const noexcept { return ring_.capacity(); }

   private:
    utils::RingBuffer<config::kLogRingSize> ring_;
    core::LogLevel level_;
    bool uart_mirror_;
    uint32_t filtered_dropped_;
};

}  // namespace bk::services

#endif  // BK_SERVICES_LOG_SERVICE_HPP
