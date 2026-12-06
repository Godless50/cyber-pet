#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <vector>

#include "cp_autonomy.hpp"
#include "cp_msgpack.hpp"
#include "cp_profile_store.hpp"

namespace {

using Clock = std::chrono::steady_clock;

void test_frustration_and_autonomy() {
    cp::agent::FrustrationModel fr{};
    fr.reset(0u);
    assert(fr.level() == 0u);

    // Low battery raises base floor to 1.
    fr.update_battery(20, 1000u);
    assert(fr.level() == 1u);

    // Ignored requests increment up to 4.
    fr.on_event(cp::agent::FrustrationEvent::kRequestIgnored, 2000u);
    fr.on_event(cp::agent::FrustrationEvent::kLiftedAfterWarning, 3000u);
    fr.on_event(cp::agent::FrustrationEvent::kStopIgnoredByChild, 4000u);
    assert(fr.level() == 4u);
    fr.on_event(cp::agent::FrustrationEvent::kRequestIgnored, 5000u);
    assert(fr.level() == 4u); // capped at 4

    // Decay -1 every 2 minutes down to battery floor (1).
    fr.tick(5000u + 120000u);
    assert(fr.level() == 3u);
    fr.tick(5000u + 360000u);
    assert(fr.level() == 1u);
    fr.tick(5000u + 600000u);
    assert(fr.level() == 1u); // does not drop below battery floor

    // Autonomy FSM: day/night/whisper & boredom rate cap.
    assert(cp::agent::AutonomyFsm::compute_mode(14, true, 80) == cp::agent::DailyMode::kDay);
    assert(cp::agent::AutonomyFsm::compute_mode(2, false, 80) == cp::agent::DailyMode::kNightQuiet);
    assert(cp::agent::AutonomyFsm::compute_mode(2, true, 80) == cp::agent::DailyMode::kNightAwake);
    assert(cp::agent::AutonomyFsm::compute_mode(14, true, 8) == cp::agent::DailyMode::kLowBattery);

    cp::agent::AutonomyFsm fsm{};
    fsm.reset(0u, 42u);
    const uint32_t first_wait = fsm.next_boredom_ms();
    assert(first_wait >= cp::agent::AutonomyFsm::kMinBoredomMs &&
           first_wait <= cp::agent::AutonomyFsm::kMaxBoredomMs);
    assert(!fsm.poll_initiative(first_wait - 1u, cp::agent::DailyMode::kDay, true));
    assert(!fsm.poll_initiative(first_wait, cp::agent::DailyMode::kNightQuiet, true));
    assert(fsm.poll_initiative(first_wait, cp::agent::DailyMode::kDay, true));
}

void test_msgpack_and_profile_store() {
    cp::agent::PersonProfile p{};
    p.id = 7u;
    p.set_name("Вася");
    p.maturity_pct = 35u;
    p.guest = false;
    p.visits = 47u;
    p.last_seen_epoch = 1792061505ULL;
    assert(p.add_interest("машины"));
    assert(p.add_interest("космос"));
    assert(p.add_fact("боится темноты в коридоре"));
    p.set_memory("Вчера обсуждали, как устроены ракеты.");

    std::array<uint8_t, cp::agent::ProfileStore::kMaxEncodedBytes> buf{};
    const std::size_t n = cp::agent::ProfileStore::encode(p, buf);
    assert(n > 40u && n < 512u);

    cp::agent::PersonProfile dec{};
    assert(cp::agent::ProfileStore::decode({buf.data(), n}, dec));
    assert(dec.id == 7u);
    assert(std::strcmp(dec.name, "Вася") == 0);
    assert(dec.maturity_pct == 35u && !dec.guest && dec.visits == 47u);
    assert(dec.interest_count == 2u && std::strcmp(dec.interests[1], "космос") == 0);
    assert(dec.fact_count == 1u && std::strcmp(dec.facts[0], "боится темноты в коридоре") == 0);
    assert(std::strcmp(dec.memory, "Вчера обсуждали, как устроены ракеты.") == 0);

    // Truncated MessagePack must fail cleanly.
    assert(!cp::agent::ProfileStore::decode({buf.data(), n / 2u}, dec));

    // Apply to cph_context_t.
    cph_context_t ctx = cph_context_default();
    std::array<const char *, cp::agent::PersonProfile::kMaxFacts> ptrs{};
    p.apply_to_context(ctx, ptrs);
    assert(std::strcmp(ctx.speaker_name, "Вася") == 0);
    assert(ctx.memory_fact_count == 1u);

    // Atomic file save/load + CRC corruption detection + 30-day guest TTL purge.
    const char *tb = std::getenv("TMPDIR"); if (!tb || !tb[0]) tb = "/tmp";
    char dir_tmpl[256]{}; std::snprintf(dir_tmpl, sizeof(dir_tmpl), "%s/cp_agent_test_XXXXXX", tb);
    char *dir = mkdtemp(dir_tmpl);
    assert(dir != nullptr);

    assert(cp::agent::ProfileStore::save_file(dir, p));
    cp::agent::PersonProfile loaded{};
    assert(cp::agent::ProfileStore::load_file(dir, 7u, loaded));
    assert(std::strcmp(loaded.name, "Вася") == 0);

    // Expired guest (last seen 40 days ago) vs fresh guest (2 days ago).
    const uint64_t now = 1800000000ULL;
    cp::agent::PersonProfile old_guest{};
    old_guest.id = 99u;
    old_guest.set_name("Гость");
    old_guest.guest = true;
    old_guest.last_seen_epoch = now - (40ULL * 24ULL * 3600ULL);
    assert(cp::agent::ProfileStore::save_file(dir, old_guest));

    const std::size_t purged = cp::agent::ProfileStore::purge_expired_guests(dir, now);
    assert(purged == 1u);
    assert(!cp::agent::ProfileStore::load_file(dir, 99u, loaded));
    assert(cp::agent::ProfileStore::load_file(dir, 7u, loaded)); // family profile untouched
    assert(cp::agent::ProfileStore::delete_file(dir, 7u));
    rmdir(dir);

    // SessionCompactor trigger & JSON application.
    assert(cp::agent::SessionCompactor::should_compact(4100u, 7u, 7u, 1000u, 3u));
    assert(cp::agent::SessionCompactor::should_compact(500u, 7u, 8u, 1000u, 3u));
    assert(cp::agent::SessionCompactor::should_compact(500u, 7u, 7u, 700000u, 3u));
    assert(!cp::agent::SessionCompactor::should_compact(500u, 7u, 7u, 1000u, 3u));

    assert(cp::agent::SessionCompactor::apply_compaction_json(
        R"({"memory":"Любит гонки и динозавров.","add_interest":["динозавры"],"add_fact":["ходит в 4 класс"]})",
        p));
    assert(p.interest_count == 3u && p.fact_count == 2u);
    assert(std::strcmp(p.memory, "Любит гонки и динозавров.") == 0);
}

void bench_cp_agent() {
    cp::agent::PersonProfile p{};
    p.id = 7u;
    p.set_name("Вася");
    p.maturity_pct = 35u;
    p.guest = false;
    p.visits = 47u;
    p.last_seen_epoch = 1792061505ULL;
    (void)p.add_interest("машины");
    (void)p.add_interest("космос");
    (void)p.add_fact("боится темноты в коридоре");
    p.set_memory("Вчера обсуждали ракеты и полный привод.");

    std::array<uint8_t, cp::agent::ProfileStore::kMaxEncodedBytes> buf{};
    const std::size_t encoded_len = cp::agent::ProfileStore::encode(p, buf);

    constexpr int kIters = 10000;
    std::vector<double> us_enc(kIters), us_dec(kIters);
    cp::agent::PersonProfile out{};

    for (int i = 0; i < kIters; ++i) {
        const auto t0 = Clock::now();
        volatile std::size_t n = cp::agent::ProfileStore::encode(p, buf);
        const auto t1 = Clock::now();
        volatile bool ok = cp::agent::ProfileStore::decode({buf.data(), n}, out);
        const auto t2 = Clock::now();
        (void)ok;
        us_enc[static_cast<std::size_t>(i)] = std::chrono::duration<double, std::micro>(t1 - t0).count();
        us_dec[static_cast<std::size_t>(i)] = std::chrono::duration<double, std::micro>(t2 - t1).count();
    }
    std::sort(us_enc.begin(), us_enc.end());
    std::sort(us_dec.begin(), us_dec.end());

    std::printf("\n=== cp_agent Resource & Latency Benchmark (10,000 iters, -O2) ===\n");
    std::printf("  PersonProfile struct:       %zu B (%.2f KB)\n",
                sizeof(cp::agent::PersonProfile), static_cast<double>(sizeof(cp::agent::PersonProfile)) / 1024.0);
    std::printf("  Encoded MessagePack size:   %zu B\n", encoded_len);
    std::printf("  Frustration + Autonomy FSM: %zu B\n",
                sizeof(cp::agent::FrustrationModel) + sizeof(cp::agent::AutonomyFsm));
    std::printf("  MessagePack encode:         p50=%.2f us  p95=%.2f us  max=%.2f us\n",
                us_enc[kIters / 2], us_enc[(kIters * 95) / 100], us_enc.back());
    std::printf("  MessagePack decode:         p50=%.2f us  p95=%.2f us  max=%.2f us\n",
                us_dec[kIters / 2], us_dec[(kIters * 95) / 100], us_dec.back());
}

} // namespace

int main() {
    test_frustration_and_autonomy();
    test_msgpack_and_profile_store();
    std::printf("ALL cp_agent C++20 tests PASSED\n");
    bench_cp_agent();
    return 0;
}
