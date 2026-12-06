#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace cp::voice {

/*
 * Fixed-capacity byte ring buffer aligned to PCM16 sample frames (2 bytes for 16 kHz mono).
 * Caller supplies backing storage (typically allocated in PSRAM on ESP32-P4) and external
 * synchronisation when shared across FreeRTOS tasks. Zero dynamic allocations.
 */
class PcmRingBuffer {
public:
    static constexpr std::size_t kFrameBytes = 2u;

    PcmRingBuffer() = default;

    explicit PcmRingBuffer(std::span<uint8_t> storage) noexcept { reset(storage); }

    void reset(std::span<uint8_t> storage) noexcept {
        // Keep usable capacity aligned to PCM16 frame size.
        const std::size_t aligned = (storage.size() / kFrameBytes) * kFrameBytes;
        buf_ = storage.data();
        cap_ = aligned;
        head_ = 0u;
        tail_ = 0u;
        size_ = 0u;
    }

    void clear() noexcept {
        head_ = 0u;
        tail_ = 0u;
        size_ = 0u;
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return cap_; }
    [[nodiscard]] std::size_t available() const noexcept { return size_; }
    [[nodiscard]] std::size_t space() const noexcept { return cap_ - size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0u; }
    [[nodiscard]] bool full() const noexcept { return size_ == cap_; }

    /*
     * Writes an all-or-nothing whole-frame PCM slice.
     * Returns false without modifying the buffer if `data` is unaligned or exceeds `space()`.
     */
    [[nodiscard]] bool write_exact(std::span<const uint8_t> data) noexcept {
        if (data.empty()) {
            return true;
        }
        if (buf_ == nullptr || (data.size() % kFrameBytes) != 0u || data.size() > space()) {
            return false;
        }
        const std::size_t first = std::min(data.size(), cap_ - tail_);
        std::memcpy(buf_ + tail_, data.data(), first);
        const std::size_t second = data.size() - first;
        if (second > 0u) {
            std::memcpy(buf_, data.data() + first, second);
        }
        tail_ = (tail_ + data.size()) % cap_;
        size_ += data.size();
        return true;
    }

    /*
     * Writes as many whole PCM16 frames as fit, dropping oldest frames if `overwrite` is true
     * (useful for microphone pre-roll before speech onset). Returns bytes written.
     */
    std::size_t write_some(std::span<const uint8_t> data, bool overwrite = false) noexcept {
        if (buf_ == nullptr || cap_ == 0u || data.empty()) {
            return 0u;
        }
        std::size_t n = (data.size() / kFrameBytes) * kFrameBytes;
        if (n == 0u) {
            return 0u;
        }
        if (overwrite && n > cap_) {
            data = data.subspan(n - cap_, cap_);
            n = cap_;
        }
        if (overwrite && n > space()) {
            const std::size_t drop = n - space();
            head_ = (head_ + drop) % cap_;
            size_ -= drop;
        } else if (n > space()) {
            n = (space() / kFrameBytes) * kFrameBytes;
        }
        if (n == 0u) {
            return 0u;
        }
        const std::size_t first = std::min(n, cap_ - tail_);
        std::memcpy(buf_ + tail_, data.data(), first);
        const std::size_t second = n - first;
        if (second > 0u) {
            std::memcpy(buf_, data.data() + first, second);
        }
        tail_ = (tail_ + n) % cap_;
        size_ += n;
        return n;
    }

    /* Reads up to `out.size()` bytes (rounded down to whole PCM16 frames). Returns bytes read. */
    std::size_t read(std::span<uint8_t> out) noexcept {
        if (buf_ == nullptr || size_ == 0u || out.empty()) {
            return 0u;
        }
        const std::size_t want = (std::min(out.size(), size_) / kFrameBytes) * kFrameBytes;
        if (want == 0u) {
            return 0u;
        }
        const std::size_t first = std::min(want, cap_ - head_);
        std::memcpy(out.data(), buf_ + head_, first);
        const std::size_t second = want - first;
        if (second > 0u) {
            std::memcpy(out.data() + first, buf_, second);
        }
        head_ = (head_ + want) % cap_;
        size_ -= want;
        return want;
    }

private:
    uint8_t *buf_ = nullptr;
    std::size_t cap_ = 0u;
    std::size_t head_ = 0u;
    std::size_t tail_ = 0u;
    std::size_t size_ = 0u;
};

} // namespace cp::voice
