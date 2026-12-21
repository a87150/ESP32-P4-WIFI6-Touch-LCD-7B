/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "miku_kws.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "esp_dsp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "miku_kws_model.hpp"

namespace esp_brookesia::agent {

namespace {

constexpr const char *TAG = "MikuKws";

constexpr int kRingSeconds = 2;
constexpr int kRingSamples = miku_kws_model::kWindowSamples * kRingSeconds;
constexpr int kFftBins = miku_kws_model::kFft / 2 + 1;
constexpr int kTotalFrames = 1 + (miku_kws_model::kWindowSamples - miku_kws_model::kWin) / miku_kws_model::kHop;
constexpr int kFirstFrame = kTotalFrames - miku_kws_model::kFrames;

constexpr int kMelSize = miku_kws_model::kMels * miku_kws_model::kFrames;
constexpr int kConv1Size = miku_kws_model::kConv1Out * miku_kws_model::kMels * miku_kws_model::kFrames;
constexpr int kPool1H = miku_kws_model::kMels / 2;
constexpr int kPool1W = miku_kws_model::kFrames / 2;
constexpr int kPool1Size = miku_kws_model::kConv1Out * kPool1H * kPool1W;
constexpr int kConv2Size = miku_kws_model::kConv2Out * kPool1H * kPool1W;
constexpr int kPool2H = kPool1H / 2;
constexpr int kPool2W = kPool1W / 2;
constexpr int kPool2Size = miku_kws_model::kConv2Out * kPool2H * kPool2W;
constexpr int kConv3Size = miku_kws_model::kConv3Out * kPool2H * kPool2W;
constexpr int kPool3H = kPool2H / 2;
constexpr int kPool3W = kPool2W / 2;
constexpr int kPool3Size = miku_kws_model::kConv3Out * kPool3H * kPool3W;

/* Two hits in the last four overlapping windows. Requiring three (or a
 * narrow three-window span) made a real wake word unreliable on the board:
 * a strong 0.99 window followed by a weaker one never opened a turn.
 * Barge-in is disabled, so the old TTS self-trigger is gone and the extra
 * sensitivity is safe because ASR verifies the wake word before replying. */
constexpr int kDetectHits = 2;
/* A short, clean "Hi Miku" can land in a single 1 s window: the board then
 * logs a 0.98-0.99 score but the second overlapping window already contains
 * mostly silence, so the two-hit rule never fires. Accept one very strong
 * window as a wake; the first ASR turn still verifies the wake word before a
 * reply, so a rare false positive only costs one short upload. */
constexpr float kStrongHitThreshold = 0.85f;
/* The live board can score a normal, clearly audible "Hi Miku" around
 * 0.49-0.80 while the same model scores 0.9+ only for a close/loud speaker.
 * Keep a lower candidate gate so soft real wakes still get a silent ASR check,
 * but do not let a short spike or a low-score window open a turn: every
 * candidate needs at least 240 ms of speech-like energy and reasonable level. */
constexpr float kMediumHitThreshold = 0.48f;
constexpr int kMediumHitMinFrames = 12;
constexpr float kMediumHitMinRms = 70.0f;
/* Mainstream immediate-feedback gate: a candidate with a confident score AND
 * a substantial speech duration can play the local "はい" cue and start
 * listening without waiting for PC ASR.  Short/ambiguous candidates (including
 * the old 0.99 click false positives that had only 14-16 speech frames) stay on
 * the silent ASR-verification path instead of making a sound. */
constexpr float kImmediateHitThreshold = 0.55f;
constexpr int kImmediateHitMinFrames = 18;
constexpr float kImmediateHitMinRms = 75.0f;
constexpr uint32_t kInferencePeriodMs = 250;
constexpr uint32_t kRefractoryMs = 2000;
/* The model can score near 1.0 on a digitally silent/low-level window.  The
 * real "Hi Miku" wake word on this board has a window RMS well above 100,
 * while the false wake windows observed at runtime were mostly below 60.
 * Reject those windows before the expensive mel/CNN pass and record a miss so
 * a stale high score cannot combine with a silent window. */
constexpr float kMinWindowRms = 65.0f;
/* A single loud click can also score near 1.0 while containing almost no
 * speech. Require at least 80 ms of speech-like energy in the 1 s window
 * before running the model. A real "Hi Miku" has several hundred ms. */
constexpr float kMinSpeechFrameRms = 65.0f;
constexpr int kMinSpeechFrames = 6;
/* Two hits in the last four 250 ms windows. A slower or quieter "Hi Miku"
 * may peak in only one window; four windows give it a second chance without
 * accepting a single isolated noise spike. */
constexpr uint8_t kHistoryMask = 0x0F;

static_assert(miku_kws_model::kMels == 40, "mel count changed; update the C runtime");
static_assert(miku_kws_model::kFrames == 80, "frame count changed; update the C runtime");
static_assert(miku_kws_model::kFft == 512, "FFT size changed; update the C runtime");
static_assert(kPool3H == 5 && kPool3W == 10, "unexpected pooled shape");

void conv2d_relu(
    const float *in, int in_c, int in_h, int in_w, const float *weight, const float *bias, int out_c, float *out
)
{
    for (int oc = 0; oc < out_c; oc++) {
        const float *kernel_base = weight + oc * in_c * 9;
        for (int y = 0; y < in_h; y++) {
            for (int x = 0; x < in_w; x++) {
                float sum = bias[oc];
                for (int ic = 0; ic < in_c; ic++) {
                    const float *kernel = kernel_base + ic * 9;
                    const float *plane = in + ic * in_h * in_w;
                    for (int ky = 0; ky < 3; ky++) {
                        const int yy = y + ky - 1;
                        if ((yy < 0) || (yy >= in_h)) {
                            continue;
                        }
                        for (int kx = 0; kx < 3; kx++) {
                            const int xx = x + kx - 1;
                            if ((xx < 0) || (xx >= in_w)) {
                                continue;
                            }
                            sum += plane[yy * in_w + xx] * kernel[ky * 3 + kx];
                        }
                    }
                }
                out[(oc * in_h + y) * in_w + x] = (sum > 0.0f) ? sum : 0.0f;
            }
        }
    }
}

void maxpool2(const float *in, int channels, int in_h, int in_w, float *out)
{
    const int out_h = in_h / 2;
    const int out_w = in_w / 2;
    for (int c = 0; c < channels; c++) {
        const float *plane = in + c * in_h * in_w;
        float *dst = out + c * out_h * out_w;
        for (int y = 0; y < out_h; y++) {
            for (int x = 0; x < out_w; x++) {
                const int iy = y * 2;
                const int ix = x * 2;
                float v = plane[iy * in_w + ix];
                v = std::max(v, plane[iy * in_w + ix + 1]);
                v = std::max(v, plane[(iy + 1) * in_w + ix]);
                v = std::max(v, plane[(iy + 1) * in_w + ix + 1]);
                dst[y * out_w + x] = v;
            }
        }
    }
}

} // namespace

struct MikuKws::State {
    int16_t ring[kRingSamples];
    size_t write_pos;
    size_t total_written;

    int16_t window[miku_kws_model::kWindowSamples];
    float mel[kMelSize];

    float conv1[kConv1Size];
    float pool1[kPool1Size];
    float conv2[kConv2Size];
    float pool2[kPool2Size];
    float conv3[kConv3Size];
    float pool3[kPool3Size];

    float fft[miku_kws_model::kFft * 2];
    float gap[miku_kws_model::kConv3Out];
    float fc1[miku_kws_model::kFc1Out];

    int consecutive;
    uint8_t history;
    TickType_t last_detect_tick;
};

MikuKws::~MikuKws()
{
    stop();
}

bool MikuKws::init_state()
{
    if (state_ != nullptr) {
        return true;
    }
    state_ = static_cast<State *>(heap_caps_calloc(1, sizeof(State), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (state_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate KWS state (%u bytes)", static_cast<unsigned>(sizeof(State)));
        return false;
    }
    state_->write_pos = 0;
    state_->total_written = 0;
    state_->consecutive = 0;
    state_->history = 0;
    state_->last_detect_tick = xTaskGetTickCount() - pdMS_TO_TICKS(kRefractoryMs);
    return true;
}

void MikuKws::release_state()
{
    if (state_ != nullptr) {
        heap_caps_free(state_);
        state_ = nullptr;
    }
}

bool MikuKws::start()
{
    if (running_.load()) {
        return true;
    }
    if (!init_state()) {
        return false;
    }
    if (stopped_sem_ == nullptr) {
        stopped_sem_ = xSemaphoreCreateBinary();
        if (stopped_sem_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create KWS stop semaphore");
            release_state();
            return false;
        }
    }
    esp_err_t err = dsps_fft2r_init_fc32(nullptr, miku_kws_model::kFft);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init FFT tables: %s", esp_err_to_name(err));
        release_state();
        return false;
    }

    detected_.store(false);
    last_score_.store(0.0f);
    last_immediate_.store(false);
    running_.store(true);
    BaseType_t created = xTaskCreate(task_entry, "miku_kws", 12 * 1024, this, 3, &task_);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create KWS task");
        running_.store(false);
        task_ = nullptr;
        release_state();
        return false;
    }
    ESP_LOGI(TAG, "Started (state %u bytes)", static_cast<unsigned>(sizeof(State)));
    return true;
}

void MikuKws::stop()
{
    if (!running_.exchange(false)) {
        return;
    }
    bool exited = false;
    if ((stopped_sem_ != nullptr) && (task_ != nullptr)) {
        /* The task checks running_ every 200 ms, gives the semaphore, and
         * deletes itself.  Two seconds covers a slow inference plus scheduling.
         * Never call vTaskDelete on the handle after the task has exited: the
         * handle is stale and a task function that merely returns can fault. */
        exited = (xSemaphoreTake(stopped_sem_, pdMS_TO_TICKS(2000)) == pdTRUE);
    }
    if ((task_ != nullptr) && !exited) {
        vTaskDelete(task_);
    }
    task_ = nullptr;
    if (stopped_sem_ != nullptr) {
        vSemaphoreDelete(stopped_sem_);
        stopped_sem_ = nullptr;
    }
    {
        /* The audio callback may still be inside feed(); wait for it before
         * freeing the ring buffer and model workspace. */
        std::lock_guard<std::mutex> lock(mutex_);
        release_state();
    }
    ESP_LOGI(TAG, "Stopped");
}

void MikuKws::feed(const uint8_t *data, size_t size)
{
    if (!running_.load() || (data == nullptr)) {
        return;
    }
    const size_t count = size / sizeof(int16_t);
    if (count == 0) {
        return;
    }
    const int16_t *samples = reinterpret_cast<const int16_t *>(data);

    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_.load() || (state_ == nullptr)) {
        return;
    }
    size_t pos = state_->write_pos;
    const size_t first = std::min(count, static_cast<size_t>(kRingSamples - pos));
    memcpy(&state_->ring[pos], samples, first * sizeof(int16_t));
    if (first < count) {
        memcpy(&state_->ring[0], samples + first, (count - first) * sizeof(int16_t));
    }
    state_->write_pos = (pos + count) % kRingSamples;
    state_->total_written += count;
}

void MikuKws::reset()
{
    /* Invalidate any inference that is already running on the old window.
     * The task checks this sequence after the model forward pass and drops the
     * score, otherwise a reset during inference still produces a stale wake. */
    reset_seq_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != nullptr) {
        memset(state_->ring, 0, sizeof(state_->ring));
        state_->write_pos = 0;
        state_->total_written = 0;
        state_->consecutive = 0;
        state_->history = 0;
        state_->last_detect_tick = xTaskGetTickCount() - pdMS_TO_TICKS(kRefractoryMs);
    }
    detected_.store(false);
    last_score_.store(0.0f);
    last_immediate_.store(false);
    detection_window_end_us_.store(0);
}

bool MikuKws::take_detection()
{
    return detected_.exchange(false);
}

void MikuKws::task_entry(void *arg)
{
    static_cast<MikuKws *>(arg)->task_loop();
    /* FreeRTOS task functions must not return: returning with a live task
     * context faults on ESP32-P4 (instruction access at 0). */
    vTaskDelete(nullptr);
}

void MikuKws::task_loop()
{
    TickType_t last_wake = xTaskGetTickCount();
    int log_counter = 0;
    int low_energy_counter = 0;
    size_t last_total_written = 0;
    while (running_.load()) {
        /* Only a dedicated barge-in threshold needs the slower cadence. The
         * normal standby threshold is now 0.85 to reject room noise, but it
         * must still be scored every 250 ms so a real "Hi Miku" produces two
         * overlapping hits quickly. */
        const bool barge_in = threshold_.load(std::memory_order_relaxed) >= 0.99f;
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(barge_in ? 400 : kInferencePeriodMs));
        if (!running_.load()) {
            break;
        }
        if (state_ == nullptr) {
            break;
        }

        size_t available = 0;
        size_t total_written = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            total_written = state_->total_written;
            available = std::min(state_->total_written, static_cast<size_t>(miku_kws_model::kWindowSamples));
            memset(state_->window, 0, sizeof(state_->window));
            if (available > 0) {
                const size_t start = (state_->write_pos + kRingSamples - available) % kRingSamples;
                const size_t dst = miku_kws_model::kWindowSamples - available;
                const size_t first = std::min(available, static_cast<size_t>(kRingSamples - start));
                memcpy(&state_->window[dst], &state_->ring[start], first * sizeof(int16_t));
                if (first < available) {
                    memcpy(&state_->window[dst + first], &state_->ring[0], (available - first) * sizeof(int16_t));
                }
            }
        }
        if (available < static_cast<size_t>(miku_kws_model::kWindowSamples)) {
            if ((++log_counter % 25) == 0) {
                ESP_LOGI(TAG, "waiting for audio (%u/%u samples)",
                         static_cast<unsigned>(available),
                         static_cast<unsigned>(miku_kws_model::kWindowSamples));
            }
            continue;
        }
        /* The copy above ended with the newest sample at about this time.
         * Record it for this analysis window; if the CNN accepts a wake word
         * after its slow forward pass, the agent uses this timestamp to grab
         * the matching pre-roll audio instead of whatever is newest then. */
        const uint64_t window_end_us = esp_timer_get_time();
        /* During TTS the capture stream may pause. Re-scoring the same ring
         * buffer produced a "Hi Miku" detection every refractory period and
         * starved the idle task; only infer when new samples arrived. */
        if (total_written == last_total_written) {
            continue;
        }
        last_total_written = total_written;

        double window_sum_sq = 0.0;
        for (int i = 0; i < miku_kws_model::kWindowSamples; i++) {
            const double sample = static_cast<double>(state_->window[i]);
            window_sum_sq += sample * sample;
        }
        const float window_rms = static_cast<float>(
                                     sqrt(window_sum_sq / static_cast<double>(miku_kws_model::kWindowSamples))
                                 );
        if (window_rms < kMinWindowRms) {
            state_->history = static_cast<uint8_t>((state_->history << 1) & kHistoryMask);
            last_score_.store(0.0f, std::memory_order_relaxed);
            if ((++low_energy_counter % 20) == 0) {
                ESP_LOGD(TAG, "low energy rms %.1f, skip inference", window_rms);
            }
            continue;
        }
        low_energy_counter = 0;

        /* Reject a loud transient (door slam, click, single syllable) before
         * the expensive model pass. Without this the CNN scored a 20-40 ms
         * impulse at 0.997 and opened an empty ASR turn. */
        int speech_frames = 0;
        for (int f = 0; f < miku_kws_model::kFrames; f++) {
            const int start = (kFirstFrame + f) * miku_kws_model::kHop;
            double frame_sum_sq = 0.0;
            for (int n = 0; n < miku_kws_model::kWin; n++) {
                const double sample = static_cast<double>(state_->window[start + n]);
                frame_sum_sq += sample * sample;
            }
            const float frame_rms = static_cast<float>(
                                        sqrt(frame_sum_sq / static_cast<double>(miku_kws_model::kWin))
                                    );
            if (frame_rms >= kMinSpeechFrameRms) {
                speech_frames++;
            }
        }
        if (speech_frames < kMinSpeechFrames) {
            state_->history = static_cast<uint8_t>((state_->history << 1) & kHistoryMask);
            last_score_.store(0.0f, std::memory_order_relaxed);
            continue;
        }

        const uint32_t inference_seq = reset_seq_.load(std::memory_order_relaxed);

        /* Log-mel features.  Frame selection matches train_miku_kws.py. */
        float dc = 0.0f;
        for (int i = 0; i < miku_kws_model::kWindowSamples; i++) {
            dc += static_cast<float>(state_->window[i]);
        }
        dc /= static_cast<float>(miku_kws_model::kWindowSamples);
        for (int f = 0; f < miku_kws_model::kFrames; f++) {
            const int start = (kFirstFrame + f) * miku_kws_model::kHop;
            for (int n = 0; n < miku_kws_model::kWin; n++) {
                const float sample = (static_cast<float>(state_->window[start + n]) - dc) / 32768.0f;
                state_->fft[2 * n] = sample * miku_kws_model::kHannWindow[n];
                state_->fft[2 * n + 1] = 0.0f;
            }
            for (int n = miku_kws_model::kWin; n < miku_kws_model::kFft; n++) {
                state_->fft[2 * n] = 0.0f;
                state_->fft[2 * n + 1] = 0.0f;
            }
            dsps_fft2r_fc32(state_->fft, miku_kws_model::kFft);
            dsps_bit_rev_fc32(state_->fft, miku_kws_model::kFft);

            for (int m = 0; m < miku_kws_model::kMels; m++) {
                const float *filter = &miku_kws_model::kMelFilters[m * kFftBins];
                float sum = 0.0f;
                for (int k = 0; k < kFftBins; k++) {
                    const float re = state_->fft[2 * k];
                    const float im = state_->fft[2 * k + 1];
                    sum += (re * re + im * im) * filter[k];
                }
                state_->mel[m * miku_kws_model::kFrames + f] = logf(sum + 1e-6f);
            }
            /* The naive DSP pass is long enough to starve the idle task (and
             * trip the task watchdog) if it runs uninterrupted. Yield a tick
             * every 20 frames so the watchdog and UI keep running. */
            if (((f + 1) % 20) == 0) {
                vTaskDelay(1);
            }
        }

        float sum = 0.0f;
        float sum_sq = 0.0f;
        for (int i = 0; i < kMelSize; i++) {
            const float v = state_->mel[i];
            sum += v;
            sum_sq += v * v;
        }
        const float mean = sum / kMelSize;
        const float variance = std::max(0.0f, sum_sq / kMelSize - mean * mean);
        const float inv_std = 1.0f / (sqrtf(variance) + 1e-5f);
        for (int i = 0; i < kMelSize; i++) {
            state_->mel[i] = (state_->mel[i] - mean) * inv_std;
        }

        conv2d_relu(
            state_->mel, miku_kws_model::kConv1In, miku_kws_model::kMels, miku_kws_model::kFrames,
            miku_kws_model::kConv1W, miku_kws_model::kConv1B, miku_kws_model::kConv1Out, state_->conv1
        );
        maxpool2(state_->conv1, miku_kws_model::kConv1Out, miku_kws_model::kMels, miku_kws_model::kFrames, state_->pool1);
        vTaskDelay(1);

        conv2d_relu(
            state_->pool1, miku_kws_model::kConv1Out, kPool1H, kPool1W, miku_kws_model::kConv2W,
            miku_kws_model::kConv2B, miku_kws_model::kConv2Out, state_->conv2
        );
        maxpool2(state_->conv2, miku_kws_model::kConv2Out, kPool1H, kPool1W, state_->pool2);
        vTaskDelay(1);

        conv2d_relu(
            state_->pool2, miku_kws_model::kConv2Out, kPool2H, kPool2W, miku_kws_model::kConv3W,
            miku_kws_model::kConv3B, miku_kws_model::kConv3Out, state_->conv3
        );
        maxpool2(state_->conv3, miku_kws_model::kConv3Out, kPool2H, kPool2W, state_->pool3);
        vTaskDelay(1);

        constexpr int kGapSize = kPool3H * kPool3W;
        for (int c = 0; c < miku_kws_model::kConv3Out; c++) {
            float acc = 0.0f;
            for (int i = 0; i < kGapSize; i++) {
                acc += state_->pool3[c * kGapSize + i];
            }
            state_->gap[c] = acc / kGapSize;
        }
        for (int o = 0; o < miku_kws_model::kFc1Out; o++) {
            float acc = miku_kws_model::kFc1B[o];
            for (int i = 0; i < miku_kws_model::kFc1In; i++) {
                acc += state_->gap[i] * miku_kws_model::kFc1W[o * miku_kws_model::kFc1In + i];
            }
            state_->fc1[o] = (acc > 0.0f) ? acc : 0.0f;
        }
        float logit = miku_kws_model::kFc2B[0];
        for (int i = 0; i < miku_kws_model::kFc1Out; i++) {
            logit += state_->fc1[i] * miku_kws_model::kFc2W[i];
        }
        const float score = 1.0f / (1.0f + expf(-logit));
        last_score_.store(score, std::memory_order_relaxed);
        if (reset_seq_.load(std::memory_order_relaxed) != inference_seq) {
            /* A turn ended while this window was being evaluated. Its score
             * belongs to the previous wake word and must not open a new turn. */
            continue;
        }

        /* Require two high-score windows in the last four. Isolated noise
         * peaks (common on the real microphone/AGC stream) no longer open a
         * turn, while a slower or quieter "Hi Miku" can still accumulate two
         * overlapping hits. */
        const float threshold = threshold_.load(std::memory_order_relaxed);
        state_->history = static_cast<uint8_t>(
                              ((state_->history << 1) | ((score >= threshold) ? 1 : 0)) & kHistoryMask
                          );
        const int hits = ((state_->history & 1) ? 1 : 0) +
                         ((state_->history & 2) ? 1 : 0) +
                         ((state_->history & 4) ? 1 : 0) +
                         ((state_->history & 8) ? 1 : 0);
        /* A single high score is only trusted when the window also contains a
         * substantial speech-like section. This keeps a clean short wake
         * working while rejecting a loud click/noise that the CNN scores near
         * 1.0. */
        const bool strong_hit = (score >= kStrongHitThreshold) && (speech_frames >= 12);
        const bool medium_hit = (score >= kMediumHitThreshold) &&
                                (speech_frames >= kMediumHitMinFrames) &&
                                (window_rms >= kMediumHitMinRms);
        const bool history_hit = (hits >= kDetectHits) &&
                                 (score >= kMediumHitThreshold) &&
                                 (speech_frames >= kMediumHitMinFrames) &&
                                 (window_rms >= kMediumHitMinRms);
        const bool accepted = history_hit || strong_hit || medium_hit;
        const bool immediate = (score >= kImmediateHitThreshold) &&
                               (speech_frames >= kImmediateHitMinFrames) &&
                               (window_rms >= kImmediateHitMinRms);
        if (accepted) {
            const TickType_t now = xTaskGetTickCount();
            if ((now - state_->last_detect_tick) >= pdMS_TO_TICKS(kRefractoryMs)) {
                state_->last_detect_tick = now;
                state_->history = 0;
                detection_window_end_us_.store(window_end_us, std::memory_order_relaxed);
                last_immediate_.store(immediate, std::memory_order_relaxed);
                detected_.store(true);
                ESP_LOGI(
                    TAG, "Hi Miku detected (score %.3f, hits=%d, frames=%d, rms=%.0f%s%s%s)",
                    score, hits, speech_frames, window_rms,
                    immediate ? ", immediate" : ", verify",
                    strong_hit ? ", strong" : "", medium_hit ? ", medium" : ""
                );
            } else {
                state_->history = 0;
            }
        }
        if ((++log_counter % 5) == 0) {
            ESP_LOGD(TAG, "score %.3f", score);
        }
        vTaskDelay(1);
    }
    if (stopped_sem_ != nullptr) {
        xSemaphoreGive(stopped_sem_);
    }
}

} // namespace esp_brookesia::agent
