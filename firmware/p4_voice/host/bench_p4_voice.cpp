#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/pcm_ring_buffer.hpp"
#include "core/robot_bridge.hpp"
#include "core/sfx_synth.hpp"
#include "core/vad_detector.hpp"
#include "core/voice_config.hpp"

namespace {

using Clock = std::chrono::steady_clock;

template <typename Fn>
void run_bench(const char *name, int iters, Fn &&fn) {
    std::vector<double> us(static_cast<std::size_t>(iters));
    for (int i = 0; i < iters; ++i) {
        const auto t0 = Clock::now();
        fn(i);
        const auto t1 = Clock::now();
        us[static_cast<std::size_t>(i)] = std::chrono::duration<double, std::micro>(t1 - t0).count();
    }
    std::sort(us.begin(), us.end());
    std::printf("  %-34s p50=%6.2f us  p95=%6.2f us  max=%7.2f us\n",
                name,
                us[static_cast<std::size_t>(iters / 2)],
                us[static_cast<std::size_t>((iters * 95) / 100)],
                us.back());
}

} // namespace

int main() {
    cp::voice::VoiceSecrets sec{};
    sec.deepseek_api_key.set("sk-bench-dummy-key-000000");
    sec.speechify_api_key.set("sp-bench-dummy-key-000000");
    sec.speechify_voice_id.set("geffen_32");

    std::array<cph_provider_t, 2> provs{};
    const std::size_t nprov = cp::voice::build_llm_providers(sec, provs);

    cph_harness_config_t hc{};
    cph_harness_config_defaults(&hc);
    hc.persona = cp::voice::kCyberPetPersona;
    hc.providers = provs.data();
    hc.provider_count = nprov;

    const std::size_t ws_bytes = cph_harness_workspace_size(&hc);
    const std::size_t json_heap = cph_json_heap_bound(&hc);
    const std::size_t audio_rings = 64u * 1024u + 96u * 1024u; // spk + mic
    const std::size_t keep_bytes = 16000u * 2u * 15u;          // 15 s PCM16
    const std::size_t total_psram =
        sizeof(cph_harness_t) + ws_bytes + sizeof(cph_stt_t) + sizeof(cph_tts_t) +
        sizeof(cph_stt_stream_t) + sizeof(cph_stream_state_t) + sizeof(cph_dialog_result_t) +
        audio_rings + keep_bytes;

    std::printf("=== P4 #2 Voice (Stage 3) Resource Footprint ===\n");
    std::printf("  cph_harness_t:             %7zu B\n", sizeof(cph_harness_t));
    std::printf("  harness workspace:         %7zu B\n", ws_bytes);
    std::printf("  cJSON worst-case heap:     %7zu B\n", json_heap);
    std::printf("  cph_stt_t + cph_tts_t:     %7zu B\n", sizeof(cph_stt_t) + sizeof(cph_tts_t));
    std::printf("  cph_stt_stream_t:          %7zu B\n", sizeof(cph_stt_stream_t));
    std::printf("  cph_stream_state_t:        %7zu B\n", sizeof(cph_stream_state_t));
    std::printf("  cph_dialog_result_t:       %7zu B\n", sizeof(cph_dialog_result_t));
    std::printf("  AudioHal rings (spk+mic):  %7zu B (160 KB)\n", audio_rings);
    std::printf("  Live keep buffer (15 s):   %7zu B (468.8 KB)\n", keep_bytes);
    std::printf("  TOTAL PSRAM footprint:     %7zu B (%.2f MB of 32 MB = %.2f%%)\n",
                total_psram,
                static_cast<double>(total_psram) / (1024.0 * 1024.0),
                (static_cast<double>(total_psram) * 100.0) / (32.0 * 1024.0 * 1024.0));

    std::printf("\n=== P4 #2 Voice (Stage 3) Core Latency (Host -O2, 10,000 iters) ===\n");

    cp::voice::VadDetector vad{};
    std::array<int16_t, 320> vad_frame{};
    vad_frame.fill(900);
    run_bench("VadDetector::process (20ms)", 10000, [&](int) {
        volatile auto ev = vad.process(vad_frame);
        (void)ev;
    });

    std::array<int16_t, 6400> sfx_buf{};
    run_bench("SfxSynth::render (giggle)", 5000, [&](int) {
        const std::size_t n = cp::voice::SfxSynth::render(CPH_SFX_GIGGLE, sfx_buf);
        volatile int16_t sink = sfx_buf[n > 0u ? n / 2u : 0u];
        (void)sink;
    });

    std::array<uint8_t, 4096> ring_mem{};
    cp::voice::PcmRingBuffer rb{ring_mem};
    std::array<uint8_t, 640> chunk{};
    run_bench("PcmRingBuffer write+read 640B", 10000, [&](int) {
        (void)rb.write_exact(chunk);
        volatile std::size_t r = rb.read(chunk);
        (void)r;
    });

    cp::voice::RobotBridge bridge{};
    cp_telemetry_t tel{};
    tel.vbat_drive_mv = 7800u;
    tel.state = CP_STATE_IDLE;
    tel.flags = CP_FLAG_HEARTBEAT_OK | CP_FLAG_ESC_ARMED;
    bridge.on_telemetry(tel, 100u);
    std::array<uint8_t, CP_MAX_FRAME> wire{};
    cp_parser_t parser{};
    cp_parser_init(&parser);
    cp_frame_t frame{};
    run_bench("RobotBridge ctx+encode+parse", 10000, [&](int i) {
        volatile auto ctx = bridge.build_context(150u, 12, 30);
        (void)ctx;
        const std::size_t n = bridge.encode_heartbeat(static_cast<uint32_t>(i), wire);
        std::size_t c = 0u;
        (void)cp_parser_feed(&parser, wire.data(), n, &c, &frame);
    });

    const char *sample_json =
        "{\"speech_ru\":\"Ого! Полный привод готов к старту!\","
        "\"mood\":\"excited\",\"eye_color_hex\":\"#3FD0FF\",\"local_sfx\":\"whee\","
        "\"motion_plan\":[{\"action\":\"pet_wiggle\",\"param\":2,\"duration_ms\":500}],"
        "\"thought\":\"kid asked to race\"}";
    const std::size_t sample_len = std::strlen(sample_json);
    const cph_contract_limits_t limits = cph_contract_limits_default();
    const cph_motion_gate_t gate{false, false};
    cph_reply_t reply{};
    run_bench("cph_contract_parse_gated", 5000, [&](int) {
        (void)cph_contract_parse_gated(sample_json, sample_len, &limits, &gate, &reply);
    });

    return 0;
}
