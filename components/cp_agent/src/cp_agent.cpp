#include "cp_profile_store.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <unistd.h>

#include "cJSON.h"
#include "cp_proto.h"
#include "cp_msgpack.hpp"

namespace cp::agent {

namespace {
constexpr std::array<uint8_t, 4> kFileMagic{'C', 'P', 'P', 'F'};

bool build_path(char *buf, std::size_t cap, const char *dir, uint16_t id, const char *ext) noexcept {
    if (dir == nullptr || dir[0] == '\0') {
        return false;
    }
    const int n = std::snprintf(buf, cap, "%s/p_%04u.%s", dir, static_cast<unsigned>(id), ext);
    return n > 0 && static_cast<std::size_t>(n) < cap;
}
} // namespace

std::size_t ProfileStore::encode(const PersonProfile &p, std::span<uint8_t> out) noexcept {
    MsgPackWriter w{out};
    w.write_map_header(10u);

    w.write_str("v");
    w.write_uint(p.version);

    w.write_str("id");
    w.write_uint(p.id);

    w.write_str("name");
    w.write_str(p.name);

    w.write_str("mat");
    w.write_uint(p.maturity_pct);

    w.write_str("guest");
    w.write_bool(p.guest);

    w.write_str("visits");
    w.write_uint(p.visits);

    w.write_str("seen");
    w.write_uint(p.last_seen_epoch);

    w.write_str("interests");
    w.write_array_header(p.interest_count);
    for (uint8_t i = 0u; i < p.interest_count; ++i) {
        w.write_str(p.interests[i]);
    }

    w.write_str("facts");
    w.write_array_header(p.fact_count);
    for (uint8_t i = 0u; i < p.fact_count; ++i) {
        w.write_str(p.facts[i]);
    }

    w.write_str("mem");
    w.write_str(p.memory);

    return w.ok() ? w.written() : 0u;
}

bool ProfileStore::decode(std::span<const uint8_t> in, PersonProfile &out) noexcept {
    out.clear();
    MsgPackReader r{in};
    std::size_t map_count = 0u;
    if (!r.read_map_header(map_count)) {
        return false;
    }

    for (std::size_t i = 0u; i < map_count; ++i) {
        std::string_view key;
        if (!r.read_str(key)) {
            return false;
        }
        if (key == "v") {
            uint64_t v = 0u;
            if (!r.read_uint(v) || v > 255u) {
                return false;
            }
            out.version = static_cast<uint8_t>(v);
        } else if (key == "id") {
            uint64_t v = 0u;
            if (!r.read_uint(v) || v > 65535u) {
                return false;
            }
            out.id = static_cast<uint16_t>(v);
        } else if (key == "name") {
            std::string_view s;
            if (!r.read_str(s)) {
                return false;
            }
            out.set_name(s);
        } else if (key == "mat") {
            uint64_t v = 0u;
            if (!r.read_uint(v)) {
                return false;
            }
            out.maturity_pct = v > 100u ? 100u : static_cast<uint8_t>(v);
        } else if (key == "guest") {
            bool b = true;
            if (!r.read_bool(b)) {
                return false;
            }
            out.guest = b;
        } else if (key == "visits") {
            uint64_t v = 0u;
            if (!r.read_uint(v)) {
                return false;
            }
            out.visits = static_cast<uint32_t>(v);
        } else if (key == "seen") {
            uint64_t v = 0u;
            if (!r.read_uint(v)) {
                return false;
            }
            out.last_seen_epoch = v;
        } else if (key == "interests") {
            std::size_t n = 0u;
            if (!r.read_array_header(n)) {
                return false;
            }
            for (std::size_t j = 0u; j < n; ++j) {
                std::string_view item;
                if (!r.read_str(item)) {
                    return false;
                }
                (void)out.add_interest(item);
            }
        } else if (key == "facts") {
            std::size_t n = 0u;
            if (!r.read_array_header(n)) {
                return false;
            }
            for (std::size_t j = 0u; j < n; ++j) {
                std::string_view item;
                if (!r.read_str(item)) {
                    return false;
                }
                (void)out.add_fact(item);
            }
        } else if (key == "mem") {
            std::string_view s;
            if (!r.read_str(s)) {
                return false;
            }
            out.set_memory(s);
        } else {
            if (!r.skip_value()) {
                return false;
            }
        }
    }
    return r.ok();
}

bool ProfileStore::save_file(const char *dir, const PersonProfile &p) noexcept {
    std::array<uint8_t, kMaxEncodedBytes> payload{};
    const std::size_t plen = encode(p, payload);
    if (plen == 0u) {
        return false;
    }

    char tmp_path[256]{};
    char dst_path[256]{};
    if (!build_path(tmp_path, sizeof(tmp_path), dir, p.id, "tmp") ||
        !build_path(dst_path, sizeof(dst_path), dir, p.id, "mp")) {
        return false;
    }

    std::FILE *fp = std::fopen(tmp_path, "wb");
    if (fp == nullptr) {
        return false;
    }

    const uint16_t len16 = static_cast<uint16_t>(plen);
    const std::array<uint8_t, 6> hdr{
        kFileMagic[0], kFileMagic[1], kFileMagic[2], kFileMagic[3],
        static_cast<uint8_t>(len16 & 0xFFu),
        static_cast<uint8_t>((len16 >> 8u) & 0xFFu)
    };
    const uint16_t crc = cp_crc16(0xFFFFu, payload.data(), plen);
    const std::array<uint8_t, 2> crc_bytes{
        static_cast<uint8_t>(crc & 0xFFu),
        static_cast<uint8_t>((crc >> 8u) & 0xFFu)
    };

    const bool write_ok =
        std::fwrite(hdr.data(), 1u, hdr.size(), fp) == hdr.size() &&
        std::fwrite(payload.data(), 1u, plen, fp) == plen &&
        std::fwrite(crc_bytes.data(), 1u, crc_bytes.size(), fp) == crc_bytes.size() &&
        std::fflush(fp) == 0;

    const int fd = fileno(fp);
    if (write_ok && fd >= 0) {
        (void)fsync(fd);
    }
    std::fclose(fp);

    if (!write_ok) {
        std::remove(tmp_path);
        return false;
    }
    if (std::rename(tmp_path, dst_path) != 0) {
        std::remove(tmp_path);
        return false;
    }
    return true;
}

bool ProfileStore::load_file(const char *dir, uint16_t id, PersonProfile &out) noexcept {
    char path[256]{};
    if (!build_path(path, sizeof(path), dir, id, "mp")) {
        return false;
    }
    std::FILE *fp = std::fopen(path, "rb");
    if (fp == nullptr) {
        return false;
    }

    std::array<uint8_t, 6> hdr{};
    if (std::fread(hdr.data(), 1u, hdr.size(), fp) != hdr.size() ||
        std::memcmp(hdr.data(), kFileMagic.data(), kFileMagic.size()) != 0) {
        std::fclose(fp);
        return false;
    }
    const std::size_t plen = static_cast<std::size_t>(hdr[4]) |
                             (static_cast<std::size_t>(hdr[5]) << 8u);
    if (plen == 0u || plen > kMaxEncodedBytes) {
        std::fclose(fp);
        return false;
    }

    std::array<uint8_t, kMaxEncodedBytes> payload{};
    std::array<uint8_t, 2> crc_bytes{};
    const bool read_ok =
        std::fread(payload.data(), 1u, plen, fp) == plen &&
        std::fread(crc_bytes.data(), 1u, crc_bytes.size(), fp) == crc_bytes.size();
    std::fclose(fp);
    if (!read_ok) {
        return false;
    }

    const uint16_t expected_crc = static_cast<uint16_t>(crc_bytes[0]) |
                                  (static_cast<uint16_t>(crc_bytes[1]) << 8u);
    if (cp_crc16(0xFFFFu, payload.data(), plen) != expected_crc) {
        return false;
    }
    return decode({payload.data(), plen}, out);
}

bool ProfileStore::delete_file(const char *dir, uint16_t id) noexcept {
    char path[256]{};
    if (!build_path(path, sizeof(path), dir, id, "mp")) {
        return false;
    }
    return std::remove(path) == 0;
}

std::size_t ProfileStore::purge_expired_guests(const char *dir, uint64_t now_epoch, uint64_t ttl_seconds) noexcept {
    if (dir == nullptr) {
        return 0u;
    }
    DIR *dp = opendir(dir);
    if (dp == nullptr) {
        return 0u;
    }
    std::size_t deleted = 0u;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dp)) != nullptr) {
        const std::string_view name{ent->d_name};
        if (!name.starts_with("p_") || !name.ends_with(".mp") || name.size() < 7u) {
            continue;
        }
        const auto id = static_cast<uint16_t>(std::strtoul(ent->d_name + 2, nullptr, 10));
        PersonProfile p{};
        if (load_file(dir, id, p) && p.guest && now_epoch > p.last_seen_epoch &&
            (now_epoch - p.last_seen_epoch) >= ttl_seconds) {
            if (delete_file(dir, id)) {
                ++deleted;
            }
        }
    }
    closedir(dp);
    return deleted;
}

bool SessionCompactor::apply_compaction_json(std::string_view json_text, PersonProfile &profile) noexcept {
    if (json_text.empty()) {
        return false;
    }
    cJSON *root = cJSON_ParseWithLength(json_text.data(), json_text.size());
    if (root == nullptr || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }

    const cJSON *mem = cJSON_GetObjectItemCaseSensitive(root, "memory");
    if (!cJSON_IsString(mem) || mem->valuestring == nullptr) {
        cJSON_Delete(root);
        return false;
    }
    profile.set_memory(mem->valuestring);

    const cJSON *interests = cJSON_GetObjectItemCaseSensitive(root, "add_interest");
    if (cJSON_IsArray(interests)) {
        const cJSON *el = nullptr;
        cJSON_ArrayForEach(el, interests) {
            if (cJSON_IsString(el) && el->valuestring != nullptr) {
                (void)profile.add_interest(el->valuestring);
            }
        }
    }

    const cJSON *facts = cJSON_GetObjectItemCaseSensitive(root, "add_fact");
    if (cJSON_IsArray(facts)) {
        const cJSON *el = nullptr;
        cJSON_ArrayForEach(el, facts) {
            if (cJSON_IsString(el) && el->valuestring != nullptr) {
                (void)profile.add_fact(el->valuestring);
            }
        }
    }

    cJSON_Delete(root);
    return true;
}

} // namespace cp::agent
