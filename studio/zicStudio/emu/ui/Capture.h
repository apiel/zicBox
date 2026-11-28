#pragma once

/**
 * Display-only captures recorded by the audio thread for the UI.
 *
 * These used to live next to the old SFML panels. They are kept separate so
 * the audio code does not need to pull in any graphics header.
 */

#include <atomic>

namespace kick_ui {

// What the audio thread records for the UI (no lock: display only)
struct Capture {
    static constexpr int N = 1200; // min / max buckets of the last hit
    static constexpr float MS_PER_BUCKET = 0.5f; // 600 ms
    static constexpr int SAMPLES = 26460; // the same 600 ms, raw, for the spectrogram
    float lo[N] = {}, hi[N] = {};
    float samples[SAMPLES] = {};
    std::atomic<int> count { 0 }; // samples captured so far (-1 = idle, nothing yet)
    int note = 60;
    int hitId = 0;

    // live output ring (analyzer) and the drive in / out trail
    static constexpr int RING = 4096;
    float ring[RING] = {};
    int ringPos = 0;
    static constexpr int TRAIL = 96;
    float trailPre[TRAIL] = {}, trailPost[TRAIL] = {};
    int trailPos = 0, trailDiv = 0;
};

} // namespace kick_ui

namespace acid_ui {

struct AcidCapture {
    static constexpr int RING = 4096;
    float ring[RING] = {};
    int ringPos = 0;

    static constexpr int N = 1200;
    float lo[N] = {}, hi[N] = {};
    int count = 0;
    int note = 36;
    int hitId = 0;

    static constexpr int TRAIL = 96;
    float trailPre[TRAIL] = {}, trailPost[TRAIL] = {};
    int trailPos = 0, trailDiv = 0;

    float livePre = 0.0f;
    float livePost = 0.0f;
    float liveCutoff = 440.0f;
    float liveReso = 0.0f;
    float liveEnvAmp = 0.0f;
    float liveEnvFilter = 0.0f;
    float liveLfoVal = 0.0f;
};

} // namespace acid_ui

namespace fm4_ui {

struct Fm4Capture {
    static constexpr int RING = 4096;
    float ring[RING] = {};
    int ringPos = 0;
    float peak = 0.0f; // peak since the last render
    int note = 0;
    int hitId = 0;
    float livePeak = 0.0f; // smoothed output peak
};

} // namespace fm4_ui
