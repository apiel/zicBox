#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>

#include "audio/engines/TribeRack.h"

/**
 * One cell of the drum rack's grid: a hit or not, how hard, and an accent.
 * (accent = the firmware's full-velocity hit, 8W8's / 9W9's accented trigger)
 */
struct RackStep {
    bool on = false;
    float velocity = 0.8f;
    bool accent = false;
};

/**
 * TribeRackSequencer: nine rows (one drum each) on a shared 16th-note clock.
 *
 * Every row has the same length (the pattern length, 16 / 32 / 64): no polymeter,
 * on purpose. A row can be muted. tick() runs once per audio sample and reports
 * the rows that fire on this sample.
 */
class TribeRackSequencer {
public:
#ifndef ZIC_SEQ_STEPS
#define ZIC_SEQ_STEPS 32
#endif
    static constexpr int ROWS = TribeRack::ROWS;
    static constexpr int STEPS = ZIC_SEQ_STEPS;

    RackStep steps[ROWS][STEPS];
    uint16_t mute = 0;                      // bit per row
    int patternLength = 16;
    float bpm = 120.0f;
    int transpose = 0;                      // unused by a rack; kept so every sequencer has the same shape
    bool playing = false;
    std::atomic<int> currentStep { -1 };

    explicit TribeRackSequencer(float sampleRate)
        : sampleRate(sampleRate)
    {
        loadDefault();
    }

    /* a plain breakbeat to hear the rack at once: backbeat snares, hats, a clap, a cowbell, both kicks */
    void loadDefault()
    {
        clear();
        mute = 0;
        auto hit = [&](int row, int step, float vel = 0.8f, bool accent = false) {
            steps[row][step].on = true;
            steps[row][step].velocity = vel;
            steps[row][step].accent = accent;
        };
        for (int i = 0; i < 16; i += 2) hit(TribeRack::CH, i, (i % 4 == 0) ? 0.9f : 0.65f);
        hit(TribeRack::OH, 14, 0.8f);
        hit(TribeRack::SN9, 4, 0.9f, true);
        hit(TribeRack::SN9, 12, 0.9f, true);
        hit(TribeRack::CP, 12, 0.8f);
        hit(TribeRack::SN8, 7, 0.45f);
        hit(TribeRack::SN8, 15, 0.45f);
        hit(TribeRack::K8, 10, 0.8f);
        hit(TribeRack::K9, 0, 0.8f);
        hit(TribeRack::RIM, 3, 0.7f);
        hit(TribeRack::CB, 9, 0.7f);
        patternLength = 16;
    }

    void clear()
    {
        for (auto& r : steps)
            for (auto& s : r) s = RackStep();
    }

    void play()
    {
        stepIndex = -1;
        stepSamplesCounter = 0.0f;
        playing = true;
    }

    void stop()
    {
        playing = false;
        currentStep = -1;
    }

    void toggle() { playing ? stop() : play(); }

    // Next tick fires step 0 on the normal step grid (used to swap clips on the pattern boundary).
    void rewind() { stepIndex = -1; currentStep = -1; }

    struct TriggerEvent {
        uint16_t mask = 0;                  // rows that fire now
        float velocity[ROWS] = {};          // the firmware's 0..1 velocity of each
    };

    TriggerEvent tick()
    {
        TriggerEvent ev;
        if (!playing) return ev;

        if (stepSamplesCounter <= 0.0f) {
            float samplesPerStep = sampleRate * 60.0f / bpm * 0.25f; // 1/16th
            stepSamplesCounter += samplesPerStep;

            stepIndex = (stepIndex + 1) % std::clamp(patternLength, 1, STEPS);
            currentStep = stepIndex;

            for (int r = 0; r < ROWS; ++r) {
                const RackStep& s = steps[r][stepIndex];
                if (!s.on || (mute & (1u << r))) continue;
                ev.mask |= (uint16_t)(1u << r);
                ev.velocity[r] = TribeRack::stepVelocity(s.velocity, s.accent);
            }
        }

        stepSamplesCounter -= 1.0f;
        return ev;
    }

private:
    float sampleRate = 44100.0f;
    int stepIndex = -1;
    float stepSamplesCounter = 0.0f;
};
