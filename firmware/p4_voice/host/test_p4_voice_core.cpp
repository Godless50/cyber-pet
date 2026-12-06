#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/pcm_ring_buffer.hpp"
#include "core/robot_bridge.hpp"
#include "core/sfx_synth.hpp"
#include "core/vad_detector.hpp"
#include "core/voice_config.hpp"

namespace {

void test_pcm_ring_buffer() {
    std::array<uint8_t, 17> raw{}; // odd size -> aligned down to 16 bytes (8 frames)
    cp::voice::PcmRingBuffer rb{raw};
    assert(rb.capacity() == 16u);
    assert(rb.space() == 16u);
    assert(rb.empty());

    // Unaligned write must be rejected without modifying state.
    const std::array<uint8_t, 3> odd{1, 2, 3};
    assert(!rb.write_exact(odd));
    assert(rb.empty());

    // Wrap-around write/read integrity.
    const std::array<uint8_t, 12> a{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    assert(rb.write_exact(a));
    assert(rb.available() == 12u);
    assert(rb.space() == 4u);

    std::array<uint8_t, 8> out{};
    assert(rb.read(out) == 8u);
    assert(std::memcmp(out.data(), a.data(), 8u) == 0);
    assert(rb.available() == 4u);

    const std::array<uint8_t, 10> b{21, 22, 23, 24, 25, 26, 27, 28, 29, 30};
    assert(rb.write_exact(b));
    assert(rb.available() == 14u);

    std::array<uint8_t, 16> drained{};
    assert(rb.read(drained) == 14u);
    assert(drained[0] == 9 && drained[3] == 12);
    assert(drained[4] == 21 && drained[13] == 30);
    assert(rb.empty());

    // Overwrite mode keeps newest bytes.
    const std::array<uint8_t, 20> big{
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19
    };
    assert(rb.write_some(big, true) == 16u);
    assert(rb.available() == 16u);
    assert(rb.read(drained) == 16u);
    assert(drained[0] == 4 && drained[15] == 19);
}

void test_vad_detector() {
    cp::voice::VadConfig cfg{};
    cfg.rms_threshold = 700;
    cfg.release_threshold = 400;
    cfg.onset_frames = 3u;
    cfg.hangover_frames = 4u;
    cfg.max_utterance_ms = 500u;

    cp::voice::VadDetector vad{cfg};
    std::array<int16_t, 320> quiet{};
    std::array<int16_t, 320> loud{};
    loud.fill(1500);

    // Quiet frames stay idle.
    for (int i = 0; i < 5; ++i) {
        assert(vad.process(quiet) == cp::voice::VadEvent::kNone);
    }

    // 2 loud frames then quiet -> no false trigger.
    assert(vad.process(loud) == cp::voice::VadEvent::kNone);
    assert(vad.process(loud) == cp::voice::VadEvent::kNone);
    assert(vad.process(quiet) == cp::voice::VadEvent::kNone);

    // 3 consecutive loud frames -> speech start.
    assert(vad.process(loud) == cp::voice::VadEvent::kNone);
    assert(vad.process(loud) == cp::voice::VadEvent::kNone);
    assert(vad.process(loud) == cp::voice::VadEvent::kSpeechStart);
    assert(vad.in_speech());

    // 3 quiet frames stay active, 4th quiet frame ends utterance.
    assert(vad.process(quiet) == cp::voice::VadEvent::kSpeechActive);
    assert(vad.process(quiet) == cp::voice::VadEvent::kSpeechActive);
    assert(vad.process(quiet) == cp::voice::VadEvent::kSpeechActive);
    assert(vad.process(quiet) == cp::voice::VadEvent::kSpeechEnd);
    assert(!vad.in_speech());
}

void test_robot_bridge() {
    cp::voice::RobotBridge bridge{};
    bridge.reset();

    // Missing telemetry => motion_inhibited = true (fail-safe invariant).
    cph_context_t ctx = bridge.build_context(1000u, 14, 30);
    assert(ctx.motion_inhibited);
    assert(ctx.battery_pct == -1);
    assert(ctx.hour == 14 && ctx.minute == 30);

    // Fresh healthy telemetry => motion allowed, 2S battery % computed.
    cp_telemetry_t tel{};
    tel.vbat_drive_mv = 7500u; // midpoint between 6600 and 8400 -> 50%
    tel.state = CP_STATE_IDLE;
    tel.flags = CP_FLAG_HEARTBEAT_OK | CP_FLAG_ESC_ARMED;
    tel.fault_flags = 0u;
    bridge.on_telemetry(tel, 1000u);

    ctx = bridge.build_context(1500u, 14, 31);
    assert(!ctx.motion_inhibited);
    assert(ctx.battery_pct == 50);
    assert(!ctx.moving);

    // Stale telemetry (> 1000 ms) => motion inhibited again.
    ctx = bridge.build_context(2500u, 14, 32);
    assert(ctx.motion_inhibited);

    // Battery cutoff flag => motion inhibited even when fresh.
    tel.flags |= CP_FLAG_DRIVE_BATT_CUTOFF;
    bridge.on_telemetry(tel, 3000u);
    ctx = bridge.build_context(3100u, 14, 33);
    assert(ctx.motion_inhibited);

    // Frame encode + cp_proto round-trip for HEARTBEAT, GESTURE, MOOD.
    std::array<uint8_t, CP_MAX_FRAME> wire{};
    cp_parser_t parser{};
    cp_parser_init(&parser);
    cp_frame_t frame{};
    std::size_t consumed = 0u;

    const std::size_t hb_len = bridge.encode_heartbeat(4242u, wire);
    assert(hb_len > 0u);
    assert(cp_parser_feed(&parser, wire.data(), hb_len, &consumed, &frame));
    assert(frame.type == CP_MSG_HEARTBEAT);
    cp_heartbeat_t hb{};
    assert(cp_heartbeat_decode(frame.payload, frame.len, &hb));
    assert(hb.sender_uptime_ms == 4242u);

    cph_motion_step_t step{};
    step.action = CPH_ACT_PET_WIGGLE;
    step.gesture_id = CP_GESTURE_PET_WIGGLE;
    step.param = 2;
    step.duration_ms = 600u;
    const std::size_t g_len = bridge.encode_gesture(step, wire);
    assert(g_len > 0u);
    assert(cp_parser_feed(&parser, wire.data(), g_len, &consumed, &frame));
    assert(frame.type == CP_MSG_GESTURE);
    cp_gesture_t g{};
    assert(cp_gesture_decode(frame.payload, frame.len, &g));
    assert(g.gesture_id == CP_GESTURE_PET_WIGGLE && g.param == 2 && g.duration_ms == 600u);

    const std::size_t m_len = bridge.encode_mood(CPH_MOOD_CURIOUS, 0x3Fu, 0xD0u, 0xFFu, wire);
    assert(m_len > 0u);
    assert(cp_parser_feed(&parser, wire.data(), m_len, &consumed, &frame));
    assert(frame.type == CP_MSG_MOOD && frame.len == 4u);
    assert(frame.payload[0] == static_cast<uint8_t>(CPH_MOOD_CURIOUS));
    assert(frame.payload[1] == 0x3Fu && frame.payload[2] == 0xD0u && frame.payload[3] == 0xFFu);

    // Vision CP_MSG_FACE payload (child nearby, maturity 80%, azimuth -15 deg).
    const std::array<uint8_t, 6> face_pl{2u, cp::voice::kFaceFlagChildNearby, static_cast<uint8_t>(-15), 80u, 7u, 0u};
    assert(bridge.on_face_payload(face_pl, 3200u));
    ctx = bridge.build_context(3300u, 15, 0);
    assert(ctx.child_present_nearby);
    assert(ctx.speaker_maturity > 0.79f && ctx.speaker_maturity < 0.81f);
    // Stale vision (> 2000 ms) falls back to safe default (maturity 0).
    ctx = bridge.build_context(6000u, 15, 1);
    assert(!ctx.child_present_nearby && ctx.speaker_maturity == 0.0f);
}

void test_sfx_synth() {
    std::array<int16_t, 6400> pcm{};
    assert(cp::voice::SfxSynth::render(CPH_SFX_NONE, pcm) == 0u);

    for (int s = CPH_SFX_GASP; s < CPH_SFX_COUNT; ++s) {
        const std::size_t n = cp::voice::SfxSynth::render(static_cast<cph_sfx_t>(s), pcm, 0.3f);
        assert(n > 1000u && n <= pcm.size());
        // Verify non-silent output.
        int32_t peak = 0;
        for (std::size_t i = 0u; i < n; ++i) {
            const int32_t v = pcm[i] < 0 ? -static_cast<int32_t>(pcm[i]) : static_cast<int32_t>(pcm[i]);
            if (v > peak) {
                peak = v;
            }
        }
        assert(peak > 1000);
    }
}

void test_voice_config_deepseek() {
    cp::voice::VoiceSecrets sec{};
    sec.deepseek_api_key.set("sk-test-dummy-key-123456");
    sec.deepseek_base_url.set("https://api.deepseek.com");
    sec.deepseek_model.set("deepseek-flash");
    sec.stream_llm = true;

    std::array<cph_provider_t, 2> provs{};
    const std::size_t n = cp::voice::build_llm_providers(sec, provs);
    assert(n == 1u);
    assert(provs[0].adapter == &cph_adapter_openai_compat);
    assert(std::strcmp(provs[0].cfg.name, "deepseek") == 0);
    assert(std::strcmp(provs[0].cfg.model, "deepseek-flash") == 0);
    assert(provs[0].cfg.openai.response_format == CPH_RF_JSON_OBJECT);
    assert(provs[0].cfg.stream == true);

    // Verify cp_harness_init accepts our C++20-built DeepSeek configuration cleanly.
    cph_harness_config_t hc{};
    cph_harness_config_defaults(&hc);
    hc.persona = cp::voice::kCyberPetPersona;
    hc.providers = provs.data();
    hc.provider_count = n;
    hc.total_deadline_ms = sec.total_deadline_ms;

    // Minimal dummy transport/clock for init validation.
    cph_transport_t tr{};
    tr.post = [](void *, const cph_http_request_t *, cph_http_response_t *) -> cph_transport_err_t {
        return CPH_TR_IO;
    };
    cph_clock_t clk{};
    clk.now_ms = [](void *) -> uint32_t { return 0u; };
    hc.transport = tr;
    hc.clock = clk;

    const std::size_t ws_size = cph_harness_workspace_size(&hc);
    assert(ws_size > 0u);
    std::vector<uint8_t> ws(ws_size);
    hc.workspace = ws.data();
    hc.workspace_bytes = ws.size();

    cph_harness_t harness{};
    const cph_status_t st = cph_harness_init(&harness, &hc);
    assert(st == CPH_OK);
}


void test_speechify_tts_adapter() {
    assert(cph_tts_adapter_find("speechify") == &cph_tts_speechify);
    assert(cph_tts_adapter_find("elevenlabs") == &cph_tts_elevenlabs);

    cp::voice::VoiceSecrets sec{};
    sec.speechify_api_key.set("sp-test-secret-key-987654");
    sec.speechify_voice_id.set("geffen_32");
    sec.speechify_model.set("simba-3.5");
    sec.speechify_language.set("ru-RU");

    cph_tts_cfg_t tcfg{};
    cp::voice::build_speechify_tts_cfg(sec, tcfg);
    assert(std::strcmp(tcfg.base_url, "https://api.speechify.ai") == 0);
    assert(std::strcmp(tcfg.models[0], "simba-3.5") == 0);
    assert(std::strcmp(tcfg.output_format, "pcm_16000") == 0);
    assert(std::strcmp(tcfg.language_code, "ru-RU") == 0);

    // Mock transport that inspects the outgoing Speechify request and streams 5 bytes (2.5 frames -> 4 delivered + 1 tail).
    struct MockState {
        bool saw_auth = false;
        bool saw_url = false;
        bool saw_body = false;
    } mock{};

    cph_transport_t tr{};
    tr.ctx = &mock;
    tr.post = [](void *ctx, const cph_http_request_t *req, cph_http_response_t *resp) -> cph_transport_err_t {
        auto *m = static_cast<MockState *>(ctx);
        m->saw_url = (std::strcmp(req->url, "https://api.speechify.ai/v1/audio/stream") == 0);
        for (std::size_t i = 0u; i < req->header_count; ++i) {
            if (std::strcmp(req->headers[i].name, "Authorization") == 0 &&
                std::strcmp(req->headers[i].value, "Bearer sp-test-secret-key-987654") == 0) {
                m->saw_auth = true;
            }
        }
        const std::string_view body{req->body, req->body_len};
        m->saw_body =
            (body.find("\"input\":\"Привет!\"") != std::string_view::npos) &&
            (body.find("\"voice_id\":\"geffen_32\"") != std::string_view::npos) &&
            (body.find("\"model\":\"simba-3.5\"") != std::string_view::npos) &&
            (body.find("\"output_format\":\"pcm_16000\"") != std::string_view::npos) &&
            (body.find("\"language\":\"ru-RU\"") != std::string_view::npos) &&
            (body.find("voice_settings") == std::string_view::npos) &&
            (body.find("model_id") == std::string_view::npos);

        resp->http_status = 200;
        const std::array<uint8_t, 3> c1{0x11, 0x22, 0x33};
        const std::array<uint8_t, 2> c2{0x44, 0x55};
        (void)resp->on_chunk(resp->chunk_user, reinterpret_cast<const char *>(c1.data()), c1.size());
        (void)resp->on_chunk(resp->chunk_user, reinterpret_cast<const char *>(c2.data()), c2.size());
        return CPH_TR_OK;
    };

    cph_clock_t clk{};
    clk.now_ms = [](void *) -> uint32_t { return 100u; };

    static cph_tts_t tts{};
    assert(cph_tts_init(&tts, &cph_tts_speechify, &tcfg, tr, clk, 15000u) == CPH_OK);

    std::array<uint8_t, 64> ring_mem{};
    cp::voice::PcmRingBuffer spk_ring{ring_mem};
    cph_audio_sink_t sink{};
    cph_audio_sink_init(&sink, [](void *u, const uint8_t *pcm, std::size_t len) -> bool {
        return static_cast<cp::voice::PcmRingBuffer *>(u)->write_exact({pcm, len});
    }, &spk_ring);

    cph_tts_result_t res{};
    const char phrase[] = "Привет!";
    assert(cph_tts_speak(&tts, phrase, std::strlen(phrase), &sink, &res) == CPH_OK);
    assert(res.outcome == CPH_OUT_OK);
    assert(mock.saw_url && mock.saw_auth && mock.saw_body);
    assert(res.audio_bytes == 4u && res.dropped_tail);
    assert(spk_ring.available() == 4u);

    // Local LAN STT URL parsing (http://192.168.1.100:8080 -> ws, port 8080, allow_insecure=true).
    sec.stt_base_url.set("http://192.168.1.100:8080");
    cph_stt_stream_cfg_t lcfg{};
    std::array<char, 128> hbuf{};
    cp::voice::configure_stt_live(sec, lcfg, hbuf);
    assert(std::strcmp(lcfg.host, "192.168.1.100") == 0);
    assert(lcfg.port == 8080u && !lcfg.tls && lcfg.allow_insecure);
    assert(cph_stt_stream_cfg_validate(&lcfg) == CPH_OK);
}

} // namespace

int main() {
    test_pcm_ring_buffer();
    test_vad_detector();
    test_robot_bridge();
    test_sfx_synth();
    test_voice_config_deepseek();
    test_speechify_tts_adapter();
    std::printf("ALL p4_voice C++20 core tests PASSED (6/6)\n");
    return 0;
}
