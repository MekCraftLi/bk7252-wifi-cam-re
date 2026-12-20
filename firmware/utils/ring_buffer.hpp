#ifndef BK_UTILS_RING_BUFFER_HPP
#define BK_UTILS_RING_BUFFER_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace bk::utils {

/* Fixed-capacity byte ring with overwrite-oldest semantics.
 * `dropped()` counts every byte that was discarded because the ring was full
 * (or because a single write exceeded the capacity). */
template <size_t N>
class RingBuffer {
   public:
    static_assert(N > 0u, "RingBuffer capacity must be non-zero");

    constexpr RingBuffer() noexcept
        : data_{}, head_(0u), used_(0u), dropped_(0u) {}

    constexpr size_t capacity() const noexcept { return N; }
    constexpr size_t used() const noexcept { return used_; }
    constexpr uint32_t dropped() const noexcept { return dropped_; }

    void clear() noexcept {
        head_ = 0u;
        used_ = 0u;
        dropped_ = 0u;
    }

    void write(const uint8_t* data, size_t len) noexcept {
        if (data == nullptr || len == 0u) {
            return;
        }
        if (len >= N) {
            /* Everything previously retained plus the leading bytes of this
             * write are discarded; the final N bytes win. */
            dropped_ += static_cast<uint32_t>(used_ + (len - N));
            std::memcpy(data_, data + (len - N), N);
            head_ = 0u;
            used_ = N;
            return;
        }

        if (used_ + len > N) {
            dropped_ += static_cast<uint32_t>(used_ + len - N);
            used_ = N;
        } else {
            used_ += len;
        }

        const size_t first = (head_ + len <= N) ? len : (N - head_);
        std::memcpy(data_ + head_, data, first);
        if (first < len) {
            std::memcpy(data_, data + first, len - first);
        }
        head_ = (head_ + len) % N;
    }

    /* Copies up to max_len bytes starting at logical offset from the oldest
     * retained byte. Returns bytes copied and writes total used bytes into
     * *out_total (when provided). */
    size_t read_at(size_t offset, uint8_t* out, size_t max_len,
                   size_t* out_total = nullptr) const noexcept {
        if (out_total != nullptr) {
            *out_total = used_;
        }
        if (out == nullptr || max_len == 0u || offset >= used_) {
            return 0u;
        }
        const size_t avail = used_ - offset;
        const size_t copy_len = (avail < max_len) ? avail : max_len;
        const size_t start = (head_ + N - used_ + offset) % N;
        const size_t first = ((N - start) < copy_len) ? (N - start) : copy_len;
        std::memcpy(out, data_ + start, first);
        if (first < copy_len) {
            std::memcpy(out + first, data_, copy_len - first);
        }
        return copy_len;
    }

   private:
    uint8_t data_[N];
    size_t head_; /* next write position, 0..N-1 */
    size_t used_; /* retained bytes, 0..N */
    uint32_t dropped_;
};

}  // namespace bk::utils

#endif  // BK_UTILS_RING_BUFFER_HPP
