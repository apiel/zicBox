#include "audio/engines/TribeRack.h"
#include "core/TribeRackPanel.h"
#include "emu/TribeRackSequencer.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>

static float renderPeak(TribeRack& r, int samples, float* energyTail = nullptr)
{
    std::vector<float> buf(samples);
    r.render(buf.data(), samples);
    float peak = 0.0f, tail = 0.0f;
    for (int i = 0; i < samples; ++i) {
        assert(std::isfinite(buf[i]));
        peak = std::max(peak, std::fabs(buf[i]));
        if (i >= samples - 4410) tail = std::max(tail, std::fabs(buf[i]));
    }
    if (energyTail) *energyTail = tail;
    return peak;
}

int main()
{
    TribeRack rack(44100.0f);
    std::cout << "Testing TribeRack ...\n";

    // silence before any hit
    assert(renderPeak(rack, 4410) == 0.0f);

    // every row makes sound at defaults, stays finite, and rings out
    for (int row = 0; row < TribeRack::ROWS; ++row) {
        rack.trigger(row, 1.0f);
        float tail;
        float peak = renderPeak(rack, 44100 * 3, &tail);
        std::cout << "  " << TribeRack::rowName(row) << ": peak " << peak << ", tail " << tail << "\n";
        assert(peak > 0.02f);
        assert(peak < 1.5f);
        assert(tail < 0.01f);
    }

    // accent is louder than a normal hit
    for (int row = 0; row < TribeRack::ROWS; ++row) {
        rack.trigger(row, TribeRack::stepVelocity(0.8f, false));
        float a = renderPeak(rack, 44100 * 2);
        rack.trigger(row, TribeRack::stepVelocity(0.8f, true));
        float b = renderPeak(rack, 44100 * 2);
        assert(b > a);
    }

    // every pot moves the sound or at least keeps it finite, at both ends of its range
    TribeRackPanel::Panel panel(rack);
    for (int pot = 0; pot < TribeRackPanel::POTS; ++pot) {
        for (float n : { 0.0f, 1.0f }) {
            panel.set(pot, n);
            rack.trigger(TribeRackPanel::rowOf(pot), 1.0f);
            renderPeak(rack, 44100);
        }
        panel.reset(pot);
    }

    // a pot changes its row: Decay on the 909 kick makes it ring longer
    auto energy = [&](int row, int from = 13000) {
        std::vector<float> b(44100), flush(44100);
        for (int k = 0; k < 8; ++k) rack.render(flush.data(), 44100); // let everything ring out first
        rack.trigger(row, 1.0f);
        rack.render(b.data(), 44100);
        double e = 0;
        for (int i = from; i < 44100; ++i) e += (double)b[i] * b[i]; // the tail, after the attack
        return e;
    };
    panel.set(29, 0.1f);
    double shortK9 = energy(TribeRack::K9, 0);
    panel.set(29, 0.9f);
    double longK9 = energy(TribeRack::K9, 0);
    std::cout << "  K9 decay: short " << shortK9 << " long " << longK9 << std::endl;
    assert(longK9 > shortK9 * 1.5);
    panel.reset(29);

    // the shared hat pots move both hats
    panel.set(15, 0.0f);
    double chLow = energy(TribeRack::CH, 0), ohLow = energy(TribeRack::OH, 0);
    panel.set(15, 1.0f);
    double chHi = energy(TribeRack::CH, 0), ohHi = energy(TribeRack::OH, 0);
    std::cout << "  hat level: CH " << chLow << " -> " << chHi << ", OH " << ohLow << " -> " << ohHi << std::endl;
    assert(chHi > chLow * 2 + 1e-6 && ohHi > ohLow * 2 + 1e-6);
    panel.reset(15);

    // the closed hat chokes the open one
    {
        panel.set(14, 1.0f); // a long open hat, so there is something to choke
        std::vector<float> b(44100), flush(44100);
        for (int k = 0; k < 8; ++k) rack.render(flush.data(), 44100);
        rack.trigger(TribeRack::OH, 1.0f);
        rack.render(b.data(), 2205);
        rack.trigger(TribeRack::CH, 1.0f);
        rack.render(b.data(), 44100);
        double withChoke = 0;
        for (int i = 3000; i < 44100; ++i) withChoke += (double)b[i] * b[i];
        for (int k = 0; k < 8; ++k) rack.render(flush.data(), 44100);
        rack.trigger(TribeRack::OH, 1.0f);
        rack.render(b.data(), 2205);
        rack.render(b.data(), 44100);
        double noChoke = 0;
        for (int i = 3000; i < 44100; ++i) noChoke += (double)b[i] * b[i];
        std::cout << "  hat choke: with CH " << withChoke << ", open alone " << noChoke << std::endl;
        assert(noChoke > 0.05 && withChoke < noChoke * 0.01);
        panel.reset(14);
    }

    // sample-accurate triggering: the hit lands on the sample it was asked for
    {
        TribeRack r2(44100.0f);
        std::vector<float> b(2000, 0.0f);
        r2.render(b.data(), 700);
        r2.trigger(TribeRack::SN9, 1.0f);
        r2.render(b.data() + 700, 1300);
        int first = -1;
        for (int i = 0; i < 2000; ++i) if (std::fabs(b[i]) > 1e-5f) { first = i; break; }
        std::cout << "  first sample after a trigger at 700: " << first << "\n";
        assert(first >= 700 && first < 760);
    }
    std::cout << "TribeRack DSP test passed!\n";

    // Sequencer: the default pattern fires every row's hits, 2 bars at 120 BPM
    TribeRack seqRack(44100.0f);
    TribeRackSequencer seq(44100.0f);
    seq.bpm = 120.0f;
    seq.play();
    int hits[TribeRack::ROWS] = {};
    int visited[16] = {};
    float seqPeak = 0.0f;
    std::vector<float> blk(1);
    for (int i = 0; i < 44100 * 4; ++i) {
        auto ev = seq.tick();
        for (int r = 0; r < TribeRack::ROWS; ++r)
            if (ev.mask & (1u << r)) { ++hits[r]; seqRack.trigger(r, ev.velocity[r]); }
        int cs = seq.currentStep.load();
        if (cs >= 0 && cs < 16) visited[cs] = 1;
        seqRack.render(blk.data(), 1);
        seqPeak = std::max(seqPeak, std::fabs(blk[0]));
    }
    int vis = 0;
    for (int v : visited) vis += v;
    // 4 s at 120 BPM = 2 bars of 16 sixteenths = 2 passes of the 16 steps
    std::cout << "Sequencer: steps " << vis << "/16, CH " << hits[TribeRack::CH] << ", SN9 " << hits[TribeRack::SN9]
              << ", peak " << seqPeak << "\n";
    assert(vis == 16);
    assert(hits[TribeRack::CH] == 16 && hits[TribeRack::SN9] == 4);
    assert(seqPeak > 0.05f);

    // mute silences a row
    seq.mute = 1u << TribeRack::CH;
    seq.play();
    int chMuted = 0;
    for (int i = 0; i < 44100 * 2; ++i)
        if (seq.tick().mask & (1u << TribeRack::CH)) ++chMuted;
    assert(chMuted == 0);
    std::cout << "TribeRack sequencer test passed!\n";
    return 0;
}
