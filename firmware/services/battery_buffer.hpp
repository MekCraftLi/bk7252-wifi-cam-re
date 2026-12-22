#ifndef BK_SERVICES_BATTERY_BUFFER_HPP
#define BK_SERVICES_BATTERY_BUFFER_HPP

#include <cstddef>
#include <cstdint>

namespace bk::services {

struct BatterySample {
    uint32_t uptime_ms;
    uint16_t mv;
    uint8_t charging;
    uint8_t valid;
};

/**
 * Fixed-capacity static circular buffer for 30s battery telemetry samples.
 * Retained in SRAM across low-voltage sleep so 10-minute bursts can upload
 * full 30s resolution without Flash wear or heap allocation.
 */
class BatteryHistoryBuffer {
   public:
    static constexpr size_t kCapacity = 32u;

    constexpr BatteryHistoryBuffer() noexcept
        : entries_{}, head_(0u), count_(0u) {}

    void clear() noexcept {
        head_ = 0u;
        count_ = 0u;
    }

    void push(uint32_t uptime_ms, uint16_t mv, bool charging) noexcept {
        const size_t tail = (head_ + count_) % kCapacity;
        if (count_ == kCapacity) {
            head_ = (head_ + 1u) % kCapacity;
        } else {
            ++count_;
        }
        entries_[tail] = BatterySample{
            uptime_ms,
            mv,
            static_cast<uint8_t>(charging ? 1u : 0u),
            1u,
        };
    }

    size_t count() const noexcept { return count_; }
    bool empty() const noexcept { return count_ == 0u; }

    bool at(size_t index, BatterySample& out) const noexcept {
        if (index >= count_) return false;
        out = entries_[(head_ + index) % kCapacity];
        return out.valid != 0u;
    }

    size_t pop_front(size_t n) noexcept {
        if (n >= count_) {
            const size_t removed = count_;
            clear();
            return removed;
        }
        head_ = (head_ + n) % kCapacity;
        count_ -= n;
        return n;
    }

   private:
    BatterySample entries_[kCapacity];
    size_t head_;
    size_t count_;
};

}  // namespace bk::services

#endif  // BK_SERVICES_BATTERY_BUFFER_HPP
