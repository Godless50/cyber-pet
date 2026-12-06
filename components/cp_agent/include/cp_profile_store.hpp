#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include "cph_prompt.h"

namespace cp::agent {

/*
 * Persistent person profile stored in MessagePack on microSD / SPIFFS (`/profiles/p_<id>.mp`).
 * Fixed-capacity POD-friendly struct (~2.8 KB) with zero heap allocations.
 */
struct PersonProfile {
    static constexpr uint8_t kSchemaVersion = 1u;
    static constexpr std::size_t kMaxInterests = 8u;
    static constexpr std::size_t kMaxInterestBytes = 32u;
    static constexpr std::size_t kMaxFacts = CPH_MEMORY_FACTS_MAX;
    static constexpr std::size_t kMaxFactBytes = CPH_MEMORY_FACT_MAX_BYTES;
    static constexpr std::size_t kMaxMemoryBytes = 800u;
    static constexpr std::size_t kMaxInitiatives = 4u;
    static constexpr std::size_t kMaxInitiativeBytes = 64u;

    uint8_t version = kSchemaVersion;
    uint16_t id = 0u;
    char name[CPH_NAME_MAX_BYTES + 1u]{};
    uint8_t maturity_pct = 0u; // 0..100 (0 = child / unknown)
    bool guest = true;
    uint32_t visits = 0u;
    uint64_t last_seen_epoch = 0u;

    uint8_t interest_count = 0u;
    char interests[kMaxInterests][kMaxInterestBytes + 1u]{};

    uint8_t fact_count = 0u;
    char facts[kMaxFacts][kMaxFactBytes + 1u]{};

    char memory[kMaxMemoryBytes + 1u]{};

    uint8_t initiative_count = 0u;
    char recent_initiatives[kMaxInitiatives][kMaxInitiativeBytes + 1u]{};

    void clear() noexcept { *this = PersonProfile{}; }

    void set_name(std::string_view n) noexcept { copy_str(name, sizeof(name), n); }
    void set_memory(std::string_view m) noexcept { copy_str(memory, sizeof(memory), m); }

    bool add_interest(std::string_view item) noexcept {
        if (item.empty()) {
            return false;
        }
        for (uint8_t i = 0u; i < interest_count; ++i) {
            if (std::string_view{interests[i]} == item) {
                return true;
            }
        }
        if (interest_count < kMaxInterests) {
            copy_str(interests[interest_count++], kMaxInterestBytes + 1u, item);
            return true;
        }
        return false;
    }

    bool add_fact(std::string_view fact) noexcept {
        if (fact.empty()) {
            return false;
        }
        for (uint8_t i = 0u; i < fact_count; ++i) {
            if (std::string_view{facts[i]} == fact) {
                return true;
            }
        }
        if (fact_count >= kMaxFacts) {
            for (std::size_t i = 1u; i < kMaxFacts; ++i) {
                std::memcpy(facts[i - 1u], facts[i], sizeof(facts[0]));
            }
            fact_count = kMaxFacts - 1u;
        }
        copy_str(facts[fact_count++], kMaxFactBytes + 1u, fact);
        return true;
    }

    void push_initiative(std::string_view text) noexcept {
        if (text.empty()) {
            return;
        }
        if (initiative_count >= kMaxInitiatives) {
            for (std::size_t i = 1u; i < kMaxInitiatives; ++i) {
                std::memcpy(recent_initiatives[i - 1u], recent_initiatives[i], sizeof(recent_initiatives[0]));
            }
            initiative_count = kMaxInitiatives - 1u;
        }
        copy_str(recent_initiatives[initiative_count++], kMaxInitiativeBytes + 1u, text);
    }

    /* Populates cph_context_t speaker fields + fact pointer array (lifetime tied to this profile). */
    void apply_to_context(cph_context_t &ctx, std::array<const char *, kMaxFacts> &fact_ptrs) const noexcept {
        ctx.speaker_name = (name[0] != '\0') ? name : nullptr;
        ctx.speaker_maturity = (name[0] != '\0') ? (static_cast<float>(maturity_pct) / 100.0f) : 0.0f;
        for (uint8_t i = 0u; i < fact_count; ++i) {
            fact_ptrs[i] = facts[i];
        }
        ctx.memory_facts = (fact_count > 0u) ? fact_ptrs.data() : nullptr;
        ctx.memory_fact_count = fact_count;
    }

private:
    static void copy_str(char *dst, std::size_t cap, std::string_view src) noexcept {
        if (cap == 0u) {
            return;
        }
        const std::size_t n = src.size() < (cap - 1u) ? src.size() : (cap - 1u);
        if (n > 0u) {
            std::memcpy(dst, src.data(), n);
        }
        dst[n] = '\0';
    }
};

/*
 * Serializes/deserializes PersonProfile to/from MessagePack + atomic POSIX file store
 * (`<dir>/p_<id>.tmp` -> CRC-16 check -> `rename` over `<dir>/p_<id>.mp`).
 */
class ProfileStore {
public:
    static constexpr std::size_t kMaxEncodedBytes = 4096u;
    static constexpr uint64_t kGuestTtlSeconds = 30ULL * 24ULL * 3600ULL;

    /* Encodes `p` as MessagePack into `out`. Returns bytes written, or 0 on overflow. */
    [[nodiscard]] static std::size_t encode(const PersonProfile &p, std::span<uint8_t> out) noexcept;

    /* Decodes MessagePack bytes into `out`. Returns false on malformed/truncated input. */
    [[nodiscard]] static bool decode(std::span<const uint8_t> in, PersonProfile &out) noexcept;

    /* Saves profile atomically to `<dir>/p_<id>.mp` with 4-byte header + CRC-16 trailer. */
    [[nodiscard]] static bool save_file(const char *dir, const PersonProfile &p) noexcept;

    /* Loads profile from `<dir>/p_<id>.mp`, verifying CRC-16. */
    [[nodiscard]] static bool load_file(const char *dir, uint16_t id, PersonProfile &out) noexcept;

    /* Deletes `<dir>/p_<id>.mp` (e.g. "Кибер, забудь Васю" or guest TTL expiry). */
    [[nodiscard]] static bool delete_file(const char *dir, uint16_t id) noexcept;

    /* Scans `<dir>/p_*.mp` and deletes guest profiles unseen for >= ttl_seconds. Returns count deleted. */
    static std::size_t purge_expired_guests(const char *dir, uint64_t now_epoch,
                                            uint64_t ttl_seconds = kGuestTtlSeconds) noexcept;
};

/*
 * Lazy session compaction trigger & LLM summary parser:
 * Fires when token budget exceeded (>4000), speaker swapped, or idle pause >10 min.
 */
class SessionCompactor {
public:
    static constexpr uint32_t kDefaultTokenBudget = 4000u;
    static constexpr uint32_t kIdleCompactMs = 10u * 60u * 1000u;

    [[nodiscard]] static bool should_compact(uint32_t last_input_tokens, uint16_t active_person_id,
                                             uint16_t new_person_id, uint32_t idle_ms,
                                             std::size_t history_pairs,
                                             uint32_t token_budget = kDefaultTokenBudget) noexcept {
        if (history_pairs == 0u) {
            return false;
        }
        if (last_input_tokens >= token_budget) {
            return true;
        }
        if (active_person_id != new_person_id) {
            return true;
        }
        return idle_ms >= kIdleCompactMs;
    }

    /*
     * Applies strict JSON compaction output:
     *   {"memory":"...","add_interest":["..."],"add_fact":["..."]}
     * Returns true if valid JSON with a string `memory` field was parsed and applied.
     */
    [[nodiscard]] static bool apply_compaction_json(std::string_view json_text, PersonProfile &profile) noexcept;
};

} // namespace cp::agent
