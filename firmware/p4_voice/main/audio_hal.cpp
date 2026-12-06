#include "audio_hal.hpp"

#include <array>
#include <cstring>

#include "driver/gpio.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "core/sfx_synth.hpp"

namespace cp::voice {

namespace {
constexpr const char *kTag = "cp_audio";
constexpr uint8_t kEs8311I2cAddr = 0x18u;

uint8_t *alloc_psram_or_ram(std::size_t bytes) noexcept {
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr) {
        p = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    return static_cast<uint8_t *>(p);
}
} // namespace

AudioHal::~AudioHal() noexcept {
    running_.store(false, std::memory_order_release);
    if (spk_storage_ != nullptr) {
        heap_caps_free(spk_storage_);
        spk_storage_ = nullptr;
    }
    if (mic_storage_ != nullptr) {
        heap_caps_free(mic_storage_);
        mic_storage_ = nullptr;
    }
}

esp_err_t AudioHal::init(const AudioPins &pins, int32_t vad_rms_threshold) noexcept {
    pins_ = pins;

    VadConfig vcfg{};
    vcfg.rms_threshold = vad_rms_threshold;
    vcfg.release_threshold = (vad_rms_threshold * 6) / 10;
    vad_ = VadDetector{vcfg};

    spk_storage_ = alloc_psram_or_ram(kSpeakerRingBytes);
    mic_storage_ = alloc_psram_or_ram(kMicRingBytes);
    if (spk_storage_ == nullptr || mic_storage_ == nullptr) {
        ESP_LOGE(kTag, "Failed to allocate PSRAM audio rings");
        return ESP_ERR_NO_MEM;
    }
    spk_ring_.reset({spk_storage_, kSpeakerRingBytes});
    mic_ring_.reset({mic_storage_, kMicRingBytes});

    spk_mutex_ = xSemaphoreCreateMutex();
    spk_space_sem_ = xSemaphoreCreateBinary();
    spk_data_sem_ = xSemaphoreCreateBinary();
    mic_mutex_ = xSemaphoreCreateMutex();
    mic_data_sem_ = xSemaphoreCreateBinary();
    speech_start_sem_ = xSemaphoreCreateBinary();
    if (!spk_mutex_ || !spk_space_sem_ || !spk_data_sem_ || !mic_mutex_ || !mic_data_sem_ || !speech_start_sem_) {
        return ESP_ERR_NO_MEM;
    }

    // Configure NS4150 amplifier enable pin (active high, muted until initialized).
    if (pins_.pa_ctrl >= 0) {
        gpio_config_t io{};
        io.pin_bit_mask = 1ULL << static_cast<uint32_t>(pins_.pa_ctrl);
        io.mode = GPIO_MODE_OUTPUT;
        gpio_config(&io);
        gpio_set_level(static_cast<gpio_num_t>(pins_.pa_ctrl), 0);
    }

    // 1. I2C master bus for ES8311 control.
    i2c_master_bus_config_t i2c_cfg{};
    i2c_cfg.i2c_port = I2C_NUM_0;
    i2c_cfg.sda_io_num = static_cast<gpio_num_t>(pins_.i2c_sda);
    i2c_cfg.scl_io_num = static_cast<gpio_num_t>(pins_.i2c_scl);
    i2c_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    i2c_cfg.glitch_ignore_cnt = 7;
    i2c_cfg.flags.enable_internal_pullup = true;
    esp_err_t err = i2c_new_master_bus(&i2c_cfg, &i2c_bus_);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "I2C bus init failed: %s", esp_err_to_name(err));
        return err;
    }

    // 2. I2S0 full-duplex standard channel (16 kHz, 16-bit mono).
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    err = i2s_new_channel(&chan_cfg, &tx_chan_, &rx_chan_);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "I2S channel init failed: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std_cfg{};
    std_cfg.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(kSampleRateHz);
    std_cfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
    std_cfg.gpio_cfg.mclk = static_cast<gpio_num_t>(pins_.i2s_mclk);
    std_cfg.gpio_cfg.bclk = static_cast<gpio_num_t>(pins_.i2s_bclk);
    std_cfg.gpio_cfg.ws = static_cast<gpio_num_t>(pins_.i2s_lrck);
    std_cfg.gpio_cfg.dout = static_cast<gpio_num_t>(pins_.i2s_dout);
    std_cfg.gpio_cfg.din = static_cast<gpio_num_t>(pins_.i2s_din);

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_chan_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_chan_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(tx_chan_));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_chan_));

    // 3. ES8311 codec via esp_codec_dev.
    audio_codec_i2s_cfg_t i2s_if_cfg{};
    i2s_if_cfg.port = I2S_NUM_0;
    i2s_if_cfg.rx_handle = rx_chan_;
    i2s_if_cfg.tx_handle = tx_chan_;
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_if_cfg);

    audio_codec_i2c_cfg_t ctrl_cfg{};
    ctrl_cfg.port = I2C_NUM_0;
    ctrl_cfg.addr = ES8311_CODEC_DEFAULT_ADDR;
    ctrl_cfg.bus_handle = i2c_bus_;
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&ctrl_cfg);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();

    es8311_codec_cfg_t es_cfg{};
    es_cfg.ctrl_if = ctrl_if;
    es_cfg.gpio_if = gpio_if;
    es_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;
    es_cfg.pa_pin = static_cast<int16_t>(pins_.pa_ctrl);
    es_cfg.use_mclk = true;
    es_cfg.hw_gain.pa_voltage = 5.0f;
    es_cfg.hw_gain.codec_dac_voltage = 3.3f;
    const audio_codec_if_t *codec_if = es8311_codec_new(&es_cfg);

    esp_codec_dev_cfg_t dev_cfg{};
    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN_OUT;
    dev_cfg.codec_if = codec_if;
    dev_cfg.data_if = data_if;
    codec_ = esp_codec_dev_new(&dev_cfg);
    if (codec_ == nullptr) {
        ESP_LOGE(kTag, "ES8311 codec init failed (I2C addr 0x%02X)", kEs8311I2cAddr);
        return ESP_FAIL;
    }

    esp_codec_dev_sample_info_t fs{};
    fs.bits_per_sample = 16;
    fs.channel = 1;
    fs.sample_rate = kSampleRateHz;
    ESP_ERROR_CHECK(esp_codec_dev_open(codec_, &fs));
    ESP_ERROR_CHECK(esp_codec_dev_set_out_vol(codec_, 75));
    ESP_ERROR_CHECK(esp_codec_dev_set_in_gain(codec_, 24.0f));
    set_speaker_enabled(true);

    running_.store(true, std::memory_order_release);
    if (xTaskCreate(&AudioHal::speaker_task, "cp_spk", 4096, this, 6, &spk_task_) != pdPASS ||
        xTaskCreate(&AudioHal::mic_task, "cp_mic", 4096, this, 5, &mic_task_) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(kTag, "ES8311 + NS4150 ready (16 kHz mono PCM16, spk_ring=%u KB, mic_ring=%u KB)",
             static_cast<unsigned>(kSpeakerRingBytes / 1024u),
             static_cast<unsigned>(kMicRingBytes / 1024u));
    return ESP_OK;
}

void AudioHal::set_speaker_enabled(bool on) noexcept {
    if (pins_.pa_ctrl >= 0) {
        gpio_set_level(static_cast<gpio_num_t>(pins_.pa_ctrl), on ? 1 : 0);
    }
}

cph_audio_sink_t AudioHal::speaker_sink() noexcept {
    cph_audio_sink_t sink{};
    cph_audio_sink_init(&sink, &AudioHal::sink_write_cb, this);
    sink.space = &AudioHal::sink_space_cb;
    sink.wait = &AudioHal::sink_wait_cb;
    return sink;
}

bool AudioHal::sink_write_cb(void *user, const uint8_t *pcm, std::size_t len) noexcept {
    auto *self = static_cast<AudioHal *>(user);
    if (self == nullptr || pcm == nullptr) {
        return false;
    }
    xSemaphoreTake(self->spk_mutex_, portMAX_DELAY);
    const bool ok = self->spk_ring_.write_exact({pcm, len});
    xSemaphoreGive(self->spk_mutex_);
    if (ok && len > 0u) {
        xSemaphoreGive(self->spk_data_sem_);
    }
    return ok;
}

std::size_t AudioHal::sink_space_cb(void *user) noexcept {
    auto *self = static_cast<AudioHal *>(user);
    if (self == nullptr) {
        return 0u;
    }
    xSemaphoreTake(self->spk_mutex_, portMAX_DELAY);
    const std::size_t sp = self->spk_ring_.space();
    xSemaphoreGive(self->spk_mutex_);
    return sp;
}

bool AudioHal::sink_wait_cb(void *user, uint32_t timeout_ms) noexcept {
    auto *self = static_cast<AudioHal *>(user);
    if (self == nullptr) {
        return false;
    }
    if (sink_space_cb(user) >= 640u) {
        return true;
    }
    xSemaphoreTake(self->spk_space_sem_, pdMS_TO_TICKS(timeout_ms));
    return sink_space_cb(user) > 0u;
}

void AudioHal::play_local_sfx(cph_sfx_t sfx) noexcept {
    if (sfx == CPH_SFX_NONE) {
        return;
    }
    std::array<int16_t, 6400> pcm{}; // up to 400 ms @ 16 kHz
    const std::size_t samples = SfxSynth::render(sfx, pcm);
    if (samples == 0u) {
        return;
    }
    const auto *bytes = reinterpret_cast<const uint8_t *>(pcm.data());
    const std::size_t total_bytes = samples * sizeof(int16_t);
    std::size_t off = 0u;
    while (off < total_bytes) {
        const std::size_t sp = sink_space_cb(this);
        if (sp < PcmRingBuffer::kFrameBytes) {
            if (!sink_wait_cb(this, 100u)) {
                break;
            }
            continue;
        }
        const std::size_t chunk = (std::min(sp, total_bytes - off) / PcmRingBuffer::kFrameBytes) * PcmRingBuffer::kFrameBytes;
        if (chunk == 0u || !sink_write_cb(this, bytes + off, chunk)) {
            break;
        }
        off += chunk;
    }
}

void AudioHal::wait_for_speech_start() noexcept {
    xSemaphoreTake(speech_start_sem_, portMAX_DELAY);
}

void AudioHal::force_utterance_start() noexcept {
    xSemaphoreTake(mic_mutex_, portMAX_DELAY);
    vad_.force_start();
    utterance_eos_.store(false, std::memory_order_release);
    utterance_active_.store(true, std::memory_order_release);
    xSemaphoreGive(mic_mutex_);
    xSemaphoreGive(speech_start_sem_);
}

std::size_t AudioHal::read_mic_utterance(uint8_t *buf, std::size_t cap, uint32_t timeout_ms, bool *eos) noexcept {
    if (buf == nullptr || cap == 0u || eos == nullptr) {
        return 0u;
    }
    *eos = false;
    xSemaphoreTake(mic_mutex_, portMAX_DELAY);
    std::size_t n = mic_ring_.read({buf, cap});
    bool done = utterance_eos_.load(std::memory_order_acquire) && mic_ring_.empty();
    xSemaphoreGive(mic_mutex_);

    if (n > 0u) {
        *eos = done;
        return n;
    }
    if (done) {
        *eos = true;
        return 0u;
    }

    xSemaphoreTake(mic_data_sem_, pdMS_TO_TICKS(timeout_ms));
    xSemaphoreTake(mic_mutex_, portMAX_DELAY);
    n = mic_ring_.read({buf, cap});
    done = utterance_eos_.load(std::memory_order_acquire) && mic_ring_.empty();
    xSemaphoreGive(mic_mutex_);
    *eos = done;
    return n;
}

void AudioHal::speaker_task(void *arg) noexcept {
    static_cast<AudioHal *>(arg)->run_speaker_loop();
}

void AudioHal::mic_task(void *arg) noexcept {
    static_cast<AudioHal *>(arg)->run_mic_loop();
}

void AudioHal::run_speaker_loop() noexcept {
    std::array<uint8_t, 640> chunk{}; // 20 ms @ 16 kHz mono PCM16
    while (running_.load(std::memory_order_acquire)) {
        xSemaphoreTake(spk_mutex_, portMAX_DELAY);
        const std::size_t n = spk_ring_.read(chunk);
        xSemaphoreGive(spk_mutex_);

        if (n > 0u) {
            xSemaphoreGive(spk_space_sem_);
            std::size_t written = 0u;
            i2s_channel_write(tx_chan_, chunk.data(), n, &written, pdMS_TO_TICKS(50));
        } else {
            xSemaphoreTake(spk_data_sem_, pdMS_TO_TICKS(50));
        }
    }
    vTaskDelete(nullptr);
}

void AudioHal::run_mic_loop() noexcept {
    std::array<int16_t, 320> frame{}; // 20 ms @ 16 kHz mono PCM16
    while (running_.load(std::memory_order_acquire)) {
        std::size_t got = 0u;
        const esp_err_t err =
            i2s_channel_read(rx_chan_, frame.data(), frame.size() * sizeof(int16_t), &got, pdMS_TO_TICKS(50));
        if (err != ESP_OK || got < frame.size() * sizeof(int16_t)) {
            continue;
        }

        const auto *raw = reinterpret_cast<const uint8_t *>(frame.data());
        const VadEvent ev = vad_.process(frame);

        xSemaphoreTake(mic_mutex_, portMAX_DELAY);
        if (ev == VadEvent::kSpeechStart) {
            mic_ring_.clear();
            (void)mic_ring_.write_some({raw, got}, true);
            utterance_eos_.store(false, std::memory_order_release);
            utterance_active_.store(true, std::memory_order_release);
            xSemaphoreGive(mic_mutex_);
            xSemaphoreGive(speech_start_sem_);
            xSemaphoreGive(mic_data_sem_);
        } else if (ev == VadEvent::kSpeechActive) {
            (void)mic_ring_.write_some({raw, got}, false);
            xSemaphoreGive(mic_mutex_);
            xSemaphoreGive(mic_data_sem_);
        } else if (ev == VadEvent::kSpeechEnd) {
            (void)mic_ring_.write_some({raw, got}, false);
            utterance_eos_.store(true, std::memory_order_release);
            utterance_active_.store(false, std::memory_order_release);
            xSemaphoreGive(mic_mutex_);
            xSemaphoreGive(mic_data_sem_);
        } else {
            xSemaphoreGive(mic_mutex_);
        }
    }
    vTaskDelete(nullptr);
}

} // namespace cp::voice
