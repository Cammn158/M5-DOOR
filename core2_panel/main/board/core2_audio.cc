#include "core2_audio.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>

#include "../../../waveshare_4b/main/boards/waveshare_4b/speaker_sound.h"
#include "axp192_pmic.h"
#include "board_config.h"
#include "driver/i2s_pdm.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/gpio_sig_map.h"

namespace {

constexpr const char* TAG = "core2_audio";
constexpr int RATE = AUDIO_SAMPLE_RATE_HZ;
constexpr size_t CHUNK = 240;                 // 15 ms
constexpr size_t RING = RATE * 10;            // 10 s in PSRAM
constexpr size_t PREBUFFER = 4800;            // 300 ms against the jitter of the network
constexpr int64_t SHORT_CLIP_MS = 180;        // something shorter than that starts after this time
constexpr int GRACE_CHUNKS = 10;              // silence for this long before the microphone comes back
constexpr int TX_DESCRIPTORS = 4;             // 60 ms
constexpr int MIC_SETTLE_MS = 40;             // the microphone needs its clock for a while before the sound is usable
constexpr float MIC_GAIN = 6.0f;
constexpr float HUM_HZ = 70.0f;               // everything below is taken out of the microphone's sound, also its offset

struct ChimeReq {
    bool is_tone;
    ChimeType chime;
    uint16_t freq_hz;
    uint32_t duration_ms;
};

i2s_chan_handle_t s_tx = nullptr;
i2s_chan_handle_t s_rx = nullptr;
SemaphoreHandle_t s_ring_mtx = nullptr;
SemaphoreHandle_t s_rx_mtx = nullptr;
QueueHandle_t s_chimes = nullptr;
int16_t* s_ring = nullptr;
size_t s_rd = 0, s_wr = 0, s_count = 0;
bool s_prebuffering = true;
bool s_ready = false;

std::atomic<uint8_t> s_volume{AUDIO_DEFAULT_VOLUME};
std::atomic<uint8_t> s_level{0};
std::atomic<bool> s_playing{false};
std::atomic<bool> s_flush{false};
std::atomic<bool> s_background{false};
std::atomic<bool> s_intercom{false};
std::atomic<bool> s_speaker_on{false};
std::atomic<int64_t> s_mic_from_ms{0};  // what it gives before this moment is noise

// Only for the playback task
SpeakerSound s_sound;
float s_gain = 0;
int16_t s_stereo[CHUNK * 2];

int64_t now_ms() { return esp_timer_get_time() / 1000; }

// Same feel as on the panel: half volume is well audible across a room.
float volume_gain(int percent) {
    static constexpr float CURVE[][2] = {{0, -50}, {30, -24}, {60, -11}, {100, 0}};
    if (percent <= 0) return 0;
    for (size_t i = 1; i < std::size(CURVE); ++i) {
        const float *a = CURVE[i - 1], *b = CURVE[i];
        if (percent <= b[0]) return std::pow(10.0f, (a[1] + (b[1] - a[1]) * (percent - a[0]) / (b[0] - a[0])) / 20);
    }
    return 1;
}

// ---- The one clock wire ----
void clock_to(bool speaker) {
    esp_rom_gpio_connect_out_signal(AUDIO_SHARED_CLK_GPIO, speaker ? I2S1O_WS_OUT_IDX : I2S0I_WS_OUT_IDX, false, false);
}

void write_out(const int16_t* mono, size_t n) {
    for (size_t i = 0; i < n; ++i) s_stereo[2 * i] = s_stereo[2 * i + 1] = static_cast<int16_t>(mono[i] * s_gain);
    size_t written = 0;
    i2s_channel_write(s_tx, s_stereo, n * 2 * sizeof(int16_t), &written, pdMS_TO_TICKS(200));
}

void write_silence(size_t chunks) {
    static const int16_t zeros[CHUNK] = {};
    while (chunks--) write_out(zeros, CHUNK);
}

void speaker_on() {
    if (s_speaker_on.exchange(true)) return;
    s_gain = volume_gain(s_volume.load());
    clock_to(true);
    i2s_channel_enable(s_tx);
    write_silence(1);
    axp192_set_spk_enable(true);
}

void speaker_off() {
    if (!s_speaker_on.load()) return;
    write_silence(TX_DESCRIPTORS + 1);  // returns when the last sound has left the DMA
    axp192_set_spk_enable(false);
    i2s_channel_disable(s_tx);
    clock_to(false);
    s_mic_from_ms.store(now_ms() + MIC_SETTLE_MS);
    s_speaker_on.store(false);
}

// ---- Ring buffer, with s_ring_mtx taken ----
size_t ring_put(const int16_t* src, size_t n) {
    n = std::min(n, RING - s_count);
    const size_t first = std::min(n, RING - s_wr);
    std::memcpy(s_ring + s_wr, src, first * sizeof(int16_t));
    std::memcpy(s_ring, src + first, (n - first) * sizeof(int16_t));
    s_wr = (s_wr + n) % RING;
    s_count += n;
    return n;
}

size_t ring_get(int16_t* dst, size_t n) {
    n = std::min(n, s_count);
    const size_t first = std::min(n, RING - s_rd);
    std::memcpy(dst, s_ring + s_rd, first * sizeof(int16_t));
    std::memcpy(dst + first, s_ring, (n - first) * sizeof(int16_t));
    s_rd = (s_rd + n) % RING;
    s_count -= n;
    return n;
}

void ring_clear() {
    s_rd = s_wr = s_count = 0;
    s_prebuffering = true;
}

float rms(const int16_t* pcm, size_t n) {
    float sum = 0;
    for (size_t i = 0; i < n; ++i) sum += static_cast<float>(pcm[i]) * pcm[i];
    return n ? std::sqrt(sum / n) : 0;
}

void show_level(const int16_t* pcm, size_t n) {  // moves the mouth
    const int now = std::min(100, static_cast<int>(rms(pcm, n) / 9000 * 100));
    s_level.store(static_cast<uint8_t>((s_level.load() * 2 + now * 3) / 5));
}

// ---- Chimes ----
void note(int freq_hz, int ms, float amp) {
    const int total = RATE * ms / 1000;
    const int attack = std::min(total / 4, RATE * 6 / 1000), release = std::min(total / 2, RATE * 16 / 1000);
    const float step = 2 * 3.14159265f * freq_hz / RATE;
    float phase = 0;
    int16_t pcm[CHUNK];
    for (int at = 0; at < total;) {
        const int n = std::min<int>(CHUNK, total - at);
        for (int i = 0; i < n; ++i, ++at) {
            const float env = at < attack ? static_cast<float>(at) / attack
                              : at >= total - release ? static_cast<float>(total - at) / release
                                                      : 1.0f;
            pcm[i] = freq_hz ? static_cast<int16_t>(std::sin(phase) * amp * env * 28000) : 0;
            phase += step;
            if (phase > 6.2831853f) phase -= 6.2831853f;
        }
        write_out(pcm, n);
    }
}

void play_chime(const ChimeReq& req) {
    s_playing.store(true);
    speaker_on();
    s_gain = volume_gain(s_volume.load());
    if (req.is_tone) {
        note(req.freq_hz, req.duration_ms, 0.5f);
    } else {
        switch (req.chime) {
            case ChimeType::WakeWord:  // short: the user goes on speaking, and the microphone is off while it sounds
                note(880, 60, 0.5f);
                break;
            case ChimeType::TouchHold:
                note(660, 45, 0.45f);
                note(880, 70, 0.5f);
                break;
            case ChimeType::Doorbell:
                note(784, 190, 0.65f);
                note(0, 25, 0);
                note(659, 320, 0.6f);
                break;
            case ChimeType::UnlockOk:
                note(523, 75, 0.55f);
                note(659, 75, 0.55f);
                note(784, 155, 0.6f);
                break;
            case ChimeType::AccessDenied:
                note(311, 120, 0.6f);
                note(0, 40, 0);
                note(233, 190, 0.6f);
                break;
        }
    }
    s_level.store(0);
}

void playback_task(void*) {
    int16_t pcm[CHUNK];
    bool streaming = false;
    int silent = 0;
    int64_t waiting_since = 0;
    while (true) {
        if (s_flush.exchange(false)) {
            xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
            ring_clear();
            xSemaphoreGive(s_ring_mtx);
            waiting_since = 0;
            streaming = false;
            speaker_off();
            s_level.store(0);
            s_playing.store(false);
        }

        ChimeReq chime;
        if ((!streaming || s_background.load()) && xQueueReceive(s_chimes, &chime, 0) == pdTRUE) {
            play_chime(chime);
            streaming = false;  // music fades back in
            if (uxQueueMessagesWaiting(s_chimes) == 0 && core2_audio_queued() == 0) speaker_off();
            s_playing.store(false);
            continue;
        }

        xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
        if (s_prebuffering && s_count > 0) {
            if (waiting_since == 0) waiting_since = now_ms();
            if (s_count >= PREBUFFER || now_ms() - waiting_since >= SHORT_CLIP_MS) s_prebuffering = false;
        }
        if (s_count == 0 || !s_prebuffering) waiting_since = 0;
        const size_t got = s_prebuffering ? 0 : ring_get(pcm, CHUNK);
        xSemaphoreGive(s_ring_mtx);

        if (got > 0) {
            s_playing.store(true);
            speaker_on();
            s_gain = volume_gain(s_volume.load());
            if (!streaming) s_sound.reset();
            s_sound.process(pcm, got);
            if (!streaming) {
                for (size_t i = 0; i < got; ++i) pcm[i] = static_cast<int16_t>(pcm[i] * static_cast<int>(i) / static_cast<int>(got));
            }
            if (got < CHUNK) {
                for (size_t i = 0; i < got; ++i) pcm[i] = static_cast<int16_t>(pcm[i] * static_cast<int>(got - i) / static_cast<int>(got));
                std::memset(pcm + got, 0, (CHUNK - got) * sizeof(int16_t));
            }
            streaming = true;
            silent = 0;
            show_level(pcm, got);
            write_out(pcm, CHUNK);
        } else if (streaming) {  // the network may only be late
            write_silence(1);
            s_level.store(0);
            if (++silent >= (s_intercom.load() ? 3 : GRACE_CHUNKS)) {
                streaming = false;
                speaker_off();
                xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
                if (s_count == 0) s_prebuffering = true;
                xSemaphoreGive(s_ring_mtx);
                s_playing.store(false);
            }
        } else {
            if (s_speaker_on.load()) speaker_off();
            if (xQueuePeek(s_chimes, &chime, pdMS_TO_TICKS(15)) != pdTRUE) vTaskDelay(1);
        }
    }
}

// Takes the offset and the lowest hum out and makes it louder.
void clean_mic(int16_t* pcm, size_t n) {
    static const float K = 1 - 2 * 3.14159265f * HUM_HZ / RATE;
    static float in_before = 0, out_before = 0;
    for (size_t i = 0; i < n; ++i) {
        const float in = pcm[i];
        out_before = in - in_before + K * out_before;
        in_before = in;
        pcm[i] = static_cast<int16_t>(std::clamp(out_before * MIC_GAIN, -32767.0f, 32767.0f));
    }
}

}  // namespace

esp_err_t core2_audio_init(void) {
    if (s_ready) return ESP_OK;
    s_ring_mtx = xSemaphoreCreateMutex();
    s_rx_mtx = xSemaphoreCreateMutex();
    s_chimes = xQueueCreate(6, sizeof(ChimeReq));
    s_ring = static_cast<int16_t*>(heap_caps_calloc(RING, sizeof(int16_t), MALLOC_CAP_SPIRAM));
    if (!s_ring_mtx || !s_rx_mtx || !s_chimes || !s_ring) return ESP_ERR_NO_MEM;

    // Speaker on I2S1, both channels with the same sound: the amplifier takes one of them.
    i2s_chan_config_t tx_chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    tx_chan.dma_desc_num = TX_DESCRIPTORS;
    tx_chan.dma_frame_num = CHUNK;
    tx_chan.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&tx_chan, &s_tx, nullptr), TAG, "speaker channel");
    i2s_std_config_t tx = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = AUDIO_I2S_BCLK_GPIO, .ws = AUDIO_SHARED_CLK_GPIO,
                     .dout = AUDIO_I2S_DOUT_GPIO, .din = I2S_GPIO_UNUSED, .invert_flags = {}},
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &tx), TAG, "speaker mode");

    // Microphone on I2S0, the only one with a PDM converter
    i2s_chan_config_t rx_chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    rx_chan.dma_desc_num = 6;
    rx_chan.dma_frame_num = 256;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&rx_chan, nullptr, &s_rx), TAG, "microphone channel");
    i2s_pdm_rx_config_t rx = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {.clk = AUDIO_SHARED_CLK_GPIO, .din = AUDIO_PDM_DATA_GPIO, .invert_flags = {}},
    };
    rx.clk_cfg.dn_sample_mode = I2S_PDM_DSR_16S;  // 2 MHz clock: less noise from this microphone than with 1 MHz
    ESP_RETURN_ON_ERROR(i2s_channel_init_pdm_rx_mode(s_rx, &rx), TAG, "microphone mode");
    clock_to(false);
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx), TAG, "microphone");
    s_mic_from_ms.store(now_ms() + MIC_SETTLE_MS);

    s_ready = true;
    if (xTaskCreatePinnedToCoreWithCaps(playback_task, "audio_out", 4096, nullptr, 6, nullptr, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Speaker and microphone ready, 16 kHz, one at a time");
    return ESP_OK;
}

esp_err_t core2_audio_set_volume(uint8_t percent) {
    percent = std::min<uint8_t>(percent, 100);
    if (s_volume.exchange(percent) != percent) ESP_LOGI(TAG, "Volume %u %%", percent);
    return ESP_OK;
}

esp_err_t core2_audio_read(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms) {
    if (!dst || !out_read) return ESP_ERR_INVALID_ARG;
    *out_read = 0;
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    const int64_t until = now_ms() + timeout_ms;
    if (xSemaphoreTake(s_rx_mtx, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t err = ESP_OK;
    while (*out_read < samples) {
        const int64_t left = until - now_ms();
        if (left <= 0) {
            err = ESP_ERR_TIMEOUT;
            break;
        }
        size_t bytes = 0;
        i2s_channel_read(s_rx, dst + *out_read, (samples - *out_read) * sizeof(int16_t), &bytes, pdMS_TO_TICKS(left));
        // The channel also runs without the microphone's clock; that is not sound.
        if (!core2_audio_mic_is_open()) {
            *out_read = 0;
            continue;
        }
        const size_t got = bytes / sizeof(int16_t);
        clean_mic(dst + *out_read, got);
        *out_read += got;
    }
    xSemaphoreGive(s_rx_mtx);
    return *out_read ? ESP_OK : err;
}

esp_err_t core2_audio_write(const int16_t* src, size_t samples, uint32_t timeout_ms) {
    if (!src || !s_ready) return ESP_ERR_INVALID_STATE;
    if (s_intercom.load()) {
        static int64_t s_heard_ms = 0;
        if (rms(src, samples) > 350) s_heard_ms = now_ms();
        if (now_ms() - s_heard_ms > 350) return ESP_OK;
    }
    const int64_t until = now_ms() + timeout_ms;
    size_t written = 0;
    while (written < samples && !s_flush.load()) {
        xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
        written += ring_put(src + written, samples - written);
        xSemaphoreGive(s_ring_mtx);
        if (written < samples) {
            if (now_ms() >= until) break;
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    return ESP_OK;
}

void core2_audio_flush(void) {
    if (!s_ready) return;
    s_flush.store(true);
    xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
    ring_clear();
    xSemaphoreGive(s_ring_mtx);
    s_level.store(0);
}

esp_err_t core2_audio_chime(ChimeType chime) {
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    const ChimeReq req = {false, chime, 0, 0};
    return xQueueSend(s_chimes, &req, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t core2_audio_tone(uint16_t freq_hz, uint32_t duration_ms) {
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    const ChimeReq req = {true, ChimeType::TouchHold, freq_hz, duration_ms};
    return xQueueSend(s_chimes, &req, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

void core2_audio_set_background(bool background) { s_background.store(background); }

size_t core2_audio_queued(void) {
    if (!s_ready) return 0;
    xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
    const size_t n = s_count;
    xSemaphoreGive(s_ring_mtx);
    return n;
}

uint8_t core2_audio_level(void) { return s_level.load(); }
bool core2_audio_is_playing(void) { return s_playing.load(); }
void core2_audio_set_intercom(bool on) { s_intercom.store(on); }
bool core2_audio_mic_is_open(void) { return !s_speaker_on.load() && now_ms() >= s_mic_from_ms.load(); }
