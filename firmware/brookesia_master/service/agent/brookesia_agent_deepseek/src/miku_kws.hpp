/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace esp_brookesia::agent {

/**
 * @brief Local "Hi Miku" keyword spotter.
 *
 * The AFE is configured in direct mode (AEC/NS/VAD/AGC, no WakeNet) and feeds
 * continuous 16 kHz mono PCM.  This class keeps the last second in a ring
 * buffer, runs a tiny log-mel CNN every 200 ms on a dedicated task, and sets a
 * detection flag when two consecutive windows are confident.  The agent polls
 * `take_detection()` from its audio callback, so no work is done on the AFE
 * task beyond a short ring-buffer copy.
 */
class MikuKws {
public:
    MikuKws() = default;
    ~MikuKws();

    MikuKws(const MikuKws &) = delete;
    MikuKws &operator=(const MikuKws &) = delete;

    /** @brief Allocate state and start the inference task. */
    bool start();

    /** @brief Stop the inference task and release state. */
    void stop();

    /** @brief Drop buffered audio and score history (return to standby).
     *
     * Without this the ring still contains the previous wake word after a
     * reply. The first new (silent) samples then make the spotter re-score
     * that stale window and fire again, producing "listening -> standby"
     * loops and extra turns.
     */
    void reset();

    /**
     * @brief Feed PCM from the AFE.
     *
     * @param[in] data 16 kHz mono signed 16-bit little-endian PCM.
     * @param[in] size Byte count; an odd trailing byte is ignored.
     */
    void feed(const uint8_t *data, size_t size);

    /** @brief Returns true once per accepted detection. */
    bool take_detection();

    /** @brief Last classifier score, for diagnostics. */
    float last_score() const
    {
        return last_score_.load(std::memory_order_relaxed);
    }

    /** @brief True when the last detection is confident enough for immediate
     *         local feedback (no silent PC ASR pre-check). */
    bool last_immediate() const
    {
        return last_immediate_.load(std::memory_order_relaxed);
    }

    /** @brief End timestamp (esp_timer microseconds) of the 1 s window that
     *         produced the current detection. The CNN pass takes long enough
     *         that the live pre-roll ring has rotated past the wake word by the
     *         time the agent polls us; the agent uses this timestamp to align
     *         its pre-roll verification slice with the analysed window. */
    uint64_t detection_window_end_us() const
    {
        return detection_window_end_us_.load(std::memory_order_relaxed);
    }

    /** @brief Runtime threshold; raised while TTS is playing to avoid echo
     *         false triggers during barge-in. */
    void set_threshold(float threshold)
    {
        threshold_.store(threshold, std::memory_order_relaxed);
    }

private:
    struct State;

    static void task_entry(void *arg);
    void task_loop();
    bool init_state();
    void release_state();

    State *state_ = nullptr;
    TaskHandle_t task_ = nullptr;
    SemaphoreHandle_t stopped_sem_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> detected_{false};
    std::atomic<float> last_score_{0.0f};
    std::atomic<bool> last_immediate_{false};
    std::atomic<uint64_t> detection_window_end_us_{0};
    std::atomic<float> threshold_{0.70f};
    std::atomic<uint32_t> reset_seq_{0};
    std::mutex mutex_;
};

} // namespace esp_brookesia::agent
