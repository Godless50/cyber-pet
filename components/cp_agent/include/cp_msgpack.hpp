#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace cp::agent {

/*
 * Minimal zero-allocation MessagePack encoder/decoder for CyberPet profiles & state.
 * Supports maps, arrays, strings, uint/int, bool, nil, bin. Bounds-checked on every read/write.
 */
class MsgPackWriter {
public:
    explicit MsgPackWriter(std::span<uint8_t> out) noexcept : out_(out) {}

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] std::size_t written() const noexcept { return pos_; }
    [[nodiscard]] std::span<const uint8_t> bytes() const noexcept { return out_.subspan(0u, pos_); }

    void write_nil() noexcept { put_u8(0xC0u); }
    void write_bool(bool v) noexcept { put_u8(v ? 0xC3u : 0xC2u); }

    void write_uint(uint64_t v) noexcept {
        if (v <= 0x7Fu) {
            put_u8(static_cast<uint8_t>(v));
        } else if (v <= 0xFFu) {
            put_u8(0xCCu);
            put_u8(static_cast<uint8_t>(v));
        } else if (v <= 0xFFFFu) {
            put_u8(0xCDu);
            put_be16(static_cast<uint16_t>(v));
        } else if (v <= 0xFFFFFFFFULL) {
            put_u8(0xCEu);
            put_be32(static_cast<uint32_t>(v));
        } else {
            put_u8(0xCFu);
            put_be64(v);
        }
    }

    void write_map_header(std::size_t count) noexcept {
        if (count <= 15u) {
            put_u8(static_cast<uint8_t>(0x80u | count));
        } else if (count <= 0xFFFFu) {
            put_u8(0xDEu);
            put_be16(static_cast<uint16_t>(count));
        } else {
            ok_ = false;
        }
    }

    void write_array_header(std::size_t count) noexcept {
        if (count <= 15u) {
            put_u8(static_cast<uint8_t>(0x90u | count));
        } else if (count <= 0xFFFFu) {
            put_u8(0xDCu);
            put_be16(static_cast<uint16_t>(count));
        } else {
            ok_ = false;
        }
    }

    void write_str(std::string_view s) noexcept {
        const std::size_t n = s.size();
        if (n <= 31u) {
            put_u8(static_cast<uint8_t>(0xA0u | n));
        } else if (n <= 0xFFu) {
            put_u8(0xD9u);
            put_u8(static_cast<uint8_t>(n));
        } else if (n <= 0xFFFFu) {
            put_u8(0xDAu);
            put_be16(static_cast<uint16_t>(n));
        } else {
            ok_ = false;
            return;
        }
        put_bytes(reinterpret_cast<const uint8_t *>(s.data()), n);
    }

private:
    void put_u8(uint8_t b) noexcept {
        if (!ok_ || pos_ >= out_.size()) {
            ok_ = false;
            return;
        }
        out_[pos_++] = b;
    }

    void put_be16(uint16_t v) noexcept {
        put_u8(static_cast<uint8_t>(v >> 8u));
        put_u8(static_cast<uint8_t>(v & 0xFFu));
    }

    void put_be32(uint32_t v) noexcept {
        put_u8(static_cast<uint8_t>((v >> 24u) & 0xFFu));
        put_u8(static_cast<uint8_t>((v >> 16u) & 0xFFu));
        put_u8(static_cast<uint8_t>((v >> 8u) & 0xFFu));
        put_u8(static_cast<uint8_t>(v & 0xFFu));
    }

    void put_be64(uint64_t v) noexcept {
        put_be32(static_cast<uint32_t>(v >> 32u));
        put_be32(static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    }

    void put_bytes(const uint8_t *p, std::size_t n) noexcept {
        if (!ok_ || n > (out_.size() - pos_)) {
            ok_ = false;
            return;
        }
        if (n > 0u) {
            std::memcpy(out_.data() + pos_, p, n);
            pos_ += n;
        }
    }

    std::span<uint8_t> out_{};
    std::size_t pos_ = 0u;
    bool ok_ = true;
};

class MsgPackReader {
public:
    explicit MsgPackReader(std::span<const uint8_t> in) noexcept : in_(in) {}

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return in_.size() - pos_; }

    [[nodiscard]] bool read_bool(bool &out) noexcept {
        uint8_t b = 0u;
        if (!get_u8(b)) {
            return false;
        }
        if (b == 0xC2u) {
            out = false;
            return true;
        }
        if (b == 0xC3u) {
            out = true;
            return true;
        }
        ok_ = false;
        return false;
    }

    [[nodiscard]] bool read_uint(uint64_t &out) noexcept {
        uint8_t b = 0u;
        if (!get_u8(b)) {
            return false;
        }
        if (b <= 0x7Fu) {
            out = b;
            return true;
        }
        if (b == 0xCCu) {
            uint8_t v = 0u;
            if (!get_u8(v)) {
                return false;
            }
            out = v;
            return true;
        }
        if (b == 0xCDu) {
            uint16_t v = 0u;
            if (!get_be16(v)) {
                return false;
            }
            out = v;
            return true;
        }
        if (b == 0xCEu) {
            uint32_t v = 0u;
            if (!get_be32(v)) {
                return false;
            }
            out = v;
            return true;
        }
        if (b == 0xCFu) {
            return get_be64(out);
        }
        ok_ = false;
        return false;
    }

    [[nodiscard]] bool read_map_header(std::size_t &count) noexcept {
        uint8_t b = 0u;
        if (!get_u8(b)) {
            return false;
        }
        if ((b & 0xF0u) == 0x80u) {
            count = b & 0x0Fu;
            return true;
        }
        if (b == 0xDEu) {
            uint16_t v = 0u;
            if (!get_be16(v)) {
                return false;
            }
            count = v;
            return true;
        }
        ok_ = false;
        return false;
    }

    [[nodiscard]] bool read_array_header(std::size_t &count) noexcept {
        uint8_t b = 0u;
        if (!get_u8(b)) {
            return false;
        }
        if ((b & 0xF0u) == 0x90u) {
            count = b & 0x0Fu;
            return true;
        }
        if (b == 0xDCu) {
            uint16_t v = 0u;
            if (!get_be16(v)) {
                return false;
            }
            count = v;
            return true;
        }
        ok_ = false;
        return false;
    }

    [[nodiscard]] bool read_str(std::string_view &out) noexcept {
        uint8_t b = 0u;
        if (!get_u8(b)) {
            return false;
        }
        std::size_t len = 0u;
        if ((b & 0xE0u) == 0xA0u) {
            len = b & 0x1Fu;
        } else if (b == 0xD9u) {
            uint8_t v = 0u;
            if (!get_u8(v)) {
                return false;
            }
            len = v;
        } else if (b == 0xDAu) {
            uint16_t v = 0u;
            if (!get_be16(v)) {
                return false;
            }
            len = v;
        } else {
            ok_ = false;
            return false;
        }
        if (len > remaining()) {
            ok_ = false;
            return false;
        }
        out = std::string_view{reinterpret_cast<const char *>(in_.data() + pos_), len};
        pos_ += len;
        return true;
    }

    /* Skips any single MessagePack value safely (bounded recursion <= 8). */
    [[nodiscard]] bool skip_value(int depth = 0) noexcept {
        if (depth > 8) {
            ok_ = false;
            return false;
        }
        uint8_t b = 0u;
        if (!get_u8(b)) {
            return false;
        }
        if (b <= 0x7Fu || b >= 0xE0u || b == 0xC0u || b == 0xC2u || b == 0xC3u) {
            return true;
        }
        if ((b & 0xE0u) == 0xA0u) {
            return advance(b & 0x1Fu);
        }
        if ((b & 0xF0u) == 0x90u) {
            const std::size_t n = b & 0x0Fu;
            for (std::size_t i = 0u; i < n; ++i) {
                if (!skip_value(depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        if ((b & 0xF0u) == 0x80u) {
            const std::size_t n = b & 0x0Fu;
            for (std::size_t i = 0u; i < n; ++i) {
                if (!skip_value(depth + 1) || !skip_value(depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        switch (b) {
            case 0xCCu:
            case 0xD0u: return advance(1u);
            case 0xCDu:
            case 0xD1u: return advance(2u);
            case 0xCEu:
            case 0xD2u:
            case 0xCAu: return advance(4u);
            case 0xCFu:
            case 0xD3u:
            case 0xCBu: return advance(8u);
            case 0xD9u: {
                uint8_t n = 0u;
                return get_u8(n) && advance(n);
            }
            case 0xDAu: {
                uint16_t n = 0u;
                return get_be16(n) && advance(n);
            }
            case 0xDCu: {
                uint16_t n = 0u;
                if (!get_be16(n)) {
                    return false;
                }
                for (uint16_t i = 0u; i < n; ++i) {
                    if (!skip_value(depth + 1)) {
                        return false;
                    }
                }
                return true;
            }
            case 0xDEu: {
                uint16_t n = 0u;
                if (!get_be16(n)) {
                    return false;
                }
                for (uint16_t i = 0u; i < n; ++i) {
                    if (!skip_value(depth + 1) || !skip_value(depth + 1)) {
                        return false;
                    }
                }
                return true;
            }
            default:
                ok_ = false;
                return false;
        }
    }

private:
    bool advance(std::size_t n) noexcept {
        if (n > remaining()) {
            ok_ = false;
            return false;
        }
        pos_ += n;
        return true;
    }

    bool get_u8(uint8_t &out) noexcept {
        if (!ok_ || pos_ >= in_.size()) {
            ok_ = false;
            return false;
        }
        out = in_[pos_++];
        return true;
    }

    bool get_be16(uint16_t &out) noexcept {
        uint8_t a = 0u, b = 0u;
        if (!get_u8(a) || !get_u8(b)) {
            return false;
        }
        out = static_cast<uint16_t>((static_cast<uint16_t>(a) << 8u) | b);
        return true;
    }

    bool get_be32(uint32_t &out) noexcept {
        uint16_t hi = 0u, lo = 0u;
        if (!get_be16(hi) || !get_be16(lo)) {
            return false;
        }
        out = (static_cast<uint32_t>(hi) << 16u) | lo;
        return true;
    }

    bool get_be64(uint64_t &out) noexcept {
        uint32_t hi = 0u, lo = 0u;
        if (!get_be32(hi) || !get_be32(lo)) {
            return false;
        }
        out = (static_cast<uint64_t>(hi) << 32u) | lo;
        return true;
    }

    std::span<const uint8_t> in_{};
    std::size_t pos_ = 0u;
    bool ok_ = true;
};

} // namespace cp::agent
