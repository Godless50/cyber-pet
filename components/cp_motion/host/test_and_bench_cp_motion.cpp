#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

#include "cp_gestures.hpp"
#include "cp_reflexes.hpp"
#include "cp_stage2_controller.hpp"

namespace {

using Clock = std::chrono::steady_clock;

void test_all_7_gestures() {
    cp::motion::GesturePlayer gp{};
    gp.reset();
    assert(!gp.is_active());

    // Invalid gesture id rejected.
    cp_gesture_t bad{99u, 0, 400u};
    assert(!gp.start(bad, 0u));

    for (uint8_t id = CP_GESTURE_STEER_LOOK; id <= CP_GESTURE_GRUMPY_SHIMMY; ++id) {
        cp_gesture_t g{id, 50, 600u};
        assert(gp.start(g, 1000u));
        assert(gp.is_active());
        bool saw_nonzero = false;
        for (uint32_t t = 1005u; t < 1600u; t += 20u) {
            const auto sp = gp.step(t);
            assert(sp.active);
            assert(sp.throttle_permille >= -1000 && sp.throttle_permille <= 1000);
            assert(sp.steer_permille >= -1000 && sp.steer_permille <= 1000);
            if (sp.throttle_permille != 0 || sp.steer_permille != 0) {
                saw_nonzero = true;
            }
        }
        assert(saw_nonzero);
        const auto end_sp = gp.step(1600u);
        assert(!end_sp.active && !gp.is_active());
    }
}

void test_reflexes_and_stage2_controller() {
    cp::motion::ReflexEngine rx{};
    cp::motion::SensorSnapshot s{};
    cp::motion::ReflexReason reason = cp::motion::ReflexReason::kNone;

    // 1. Cliff stops everything immediately.
    s.cliff_mask = 0x01u;
    int16_t thr = 300, str = 200;
    rx.filter_command(s, thr, str, reason);
    assert(thr == 0 && reason == cp::motion::ReflexReason::kCliff);

    // 2. Front obstacle blocks forward, allows reverse.
    s.cliff_mask = 0u;
    s.front_min_mm = 100u;
    thr = 300;
    rx.filter_command(s, thr, str, reason);
    assert(thr == 0 && reason == cp::motion::ReflexReason::kFrontObstacle);

    thr = -250;
    rx.filter_command(s, thr, str, reason);
    assert(thr < 0 && reason == cp::motion::ReflexReason::kNone);

    // 3. Lifted blocks wheel throttle, preserves steering.
    s.front_min_mm = 2000u;
    s.imu_lifted = true;
    thr = 250;
    str = 500;
    rx.filter_command(s, thr, str, reason);
    assert(thr == 0 && str == 500 && reason == cp::motion::ReflexReason::kLifted);

    // 4. Continuous K_dyn curve.
    assert(std::fabs(cp::motion::ReflexEngine::compute_k_dyn(150u) - 0.20f) < 1e-4f);
    assert(std::fabs(cp::motion::ReflexEngine::compute_k_dyn(1000u) - 1.00f) < 1e-4f);
    assert(std::fabs(cp::motion::ReflexEngine::compute_k_dyn(575u) - 0.60f) < 1e-3f);

    // 5. Full Stage2Controller integration with cp_sup_t: arm -> calibrate -> heartbeat -> GESTURE ACK -> tick.
    cp_sup_config_t cfg{};
    cp_sup_config_default(&cfg);
    cp::motion::Stage2Controller ctl{};
    ctl.init(cfg, 0u, 0u);

    cp_sup_inputs_t in{};
    in.steer_adc_raw = 2000u;
    in.drive_pin_mv = 1900u; // ~7.65 V (2S nominal)
    in.logic_pin_mv = 1900u;
    cp_sup_outputs_t out{};

    // Load synthetic calibration & advance past 3s ESC arming + feed heartbeat.
    cp_steer_cal_t cal{800u, 3200u, 1};
    assert(cp_sup_load_calibration(&ctl.supervisor_mut(), &cal));
    for (uint32_t t = 5u; t <= 3600u; t += 5u) {
        if ((t % 100u) == 0u) {
            cp_heartbeat_t hb{t};
            cp_frame_t f{};
            f.type = CP_MSG_HEARTBEAT;
            f.len = static_cast<uint8_t>(cp_heartbeat_encode(&hb, f.payload));
            (void)ctl.handle_frame(f, t, t);
        }
        ctl.tick(t, in, out);
    }
    assert(ctl.supervisor().state == CP_STATE_IDLE);

    // Send CP_MSG_GESTURE (sly_creep) -> ACK, then obstacle appears -> reflex stops throttle!
    cp_gesture_t creep{CP_GESTURE_SLY_CREEP, 20, 500u};
    cp_frame_t gf{};
    gf.type = CP_MSG_GESTURE;
    gf.seq = 1u;
    gf.len = static_cast<uint8_t>(cp_gesture_encode(&creep, gf.payload));
    const cp_reply_t rep = ctl.handle_frame(gf, 3605u, 3605u);
    assert(rep.kind == CP_REPLY_ACK && ctl.gesture_active());

    cp::motion::SensorSnapshot obs{};
    obs.front_min_mm = 110u; // < 150 mm -> reflex must block forward throttle
    ctl.update_sensors(obs);
    ctl.tick(3620u, in, out);
    assert(ctl.last_reflex() == cp::motion::ReflexReason::kFrontObstacle);
    assert(out.esc_pulse_us == 1500u);
}

void bench_stage2_tick() {
    cp_sup_config_t cfg{};
    cp_sup_config_default(&cfg);
    cp::motion::Stage2Controller ctl{};
    ctl.init(cfg, 0u, 0u);
    cp_steer_cal_t cal{800u, 3200u, 1};
    (void)cp_sup_load_calibration(&ctl.supervisor_mut(), &cal);

    cp_sup_inputs_t in{2000u, 1900u, 1900u};
    cp_sup_outputs_t out{};

    constexpr int kIters = 10000;
    std::vector<double> us(kIters);
    for (int i = 0; i < kIters; ++i) {
        const uint32_t t = static_cast<uint32_t>((i + 1) * 5);
        const auto t0 = Clock::now();
        ctl.tick(t, in, out);
        const auto t1 = Clock::now();
        us[static_cast<std::size_t>(i)] = std::chrono::duration<double, std::micro>(t1 - t0).count();
    }
    std::sort(us.begin(), us.end());

    std::printf("\n=== S3 Spine Stage 2 Resource & Latency Benchmark (10,000 ticks, -O2) ===\n");
    std::printf("  Stage2Controller size: %zu B\n", sizeof(cp::motion::Stage2Controller));
    std::printf("  200 Hz control tick:   p50=%.2f us  p95=%.2f us  max=%.2f us (budget 5000 us)\n",
                us[kIters / 2], us[(kIters * 95) / 100], us.back());
}

} // namespace

int main() {
    test_all_7_gestures();
    test_reflexes_and_stage2_controller();
    std::printf("ALL cp_motion Stage 2 C++20 tests PASSED\n");
    bench_stage2_tick();
    return 0;
}
