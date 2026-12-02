#pragma once

/**
 * Front panel model of the TribeRack: 32 pots in 4 cards of two knob rows, one
 * drum (or two) per row of four knobs.
 *
 * Shared by the desktop emulator and (future) firmware, so it stays free of any
 * UI / OS / audio-driver dependency. Same shape as Fm4Panel / Kick32v5Panel:
 *
 *   hardware : read the ADC channels, call panel.update(i, raw01) from the main loop
 *   emulator : call panel.set(i, norm) from mouse / wheel events
 *
 * Pot i drives engine.params[i] over its full min..max range.
 *
 *   card 0  SNARES        0..3  808 snare       4..7   909 snare
 *   card 1  CLAP & HATS   8..11 909 clap        12..15 909 hats (shared tune + level)
 *   card 2  TOM & RIM     16..19 808 tom/conga  20..23 808 rim/clave
 *   card 3  COW & CYMBAL  24..27 808 cowbell    28..31 808 cymbal
 */

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "audio/engines/TribeRack.h"

namespace TribeRackPanel {

constexpr int POTS = 32;
static_assert(POTS == TribeRack::PARAM_COUNT, "one pot per parameter");

struct Group { int firstPot, count; const char* name; };
constexpr int GROUPS = 8;
inline const Group& group(int g)
{
    static const Group groups[GROUPS] = {
        { 0, 4, "808 SNARE" },     { 4, 4, "909 SNARE" },
        { 8, 4, "909 CLAP" },      { 12, 4, "909 HATS" },
        { 16, 4, "808 HI TOM" },      { 20, 4, "808 RIM" },
        { 24, 4, "808 COWBELL" },  { 28, 4, "808 CYMBAL" },
    };
    return groups[g];
}

/* which sequencer row a pot belongs to (the hats' shared pots: the closed hat) */
inline int rowOf(int pot)
{
    static const int rows[8] = { TribeRack::SN8, TribeRack::SN9, TribeRack::CP, TribeRack::CH,
        TribeRack::TOM, TribeRack::RIM, TribeRack::CB, TribeRack::CY };
    return rows[pot / 4];
}

// One line per pot: what it does
inline const char* help(int pot)
{
    static const char* h[POTS] = {
        "808 snare: tone of the two body oscillators", "808 snare: the snappy noise level",
        "808 snare: pitch of the body", "808 snare: decay of the body",
        "909 snare: pitch of the body", "909 snare: tone (cutoff) of the noise",
        "909 snare: the snappy noise level", "909 snare: decay",
        "909 clap: pitch of the filter", "909 clap: tail length", "909 clap: drive into the saturator", "909 clap: level",
        "both 909 hats: pitch of the sample", "909 closed hat: decay", "909 open hat: decay", "both 909 hats: level",
        "808 high tom / conga: pitch", "808 high tom / conga: decay", "tom or conga voice", "808 high tom / conga: level",
        "808 rim shot / claves: pitch", "808 rim shot / claves: decay", "rim shot or claves", "808 rim / claves: level",
        "808 cowbell: pitch", "808 cowbell: decay", "808 cowbell: level", "808 cowbell: drive",
        "808 cymbal: pitch", "808 cymbal: decay", "808 cymbal: level", "808 cymbal: drive",
    };
    return h[pot];
}

class Panel {
public:
    TribeRack& engine;
    float defaults[POTS];
    float smooth[POTS];

    explicit Panel(TribeRack& e)
        : engine(e)
    {
        for (int i = 0; i < POTS; ++i) {
            defaults[i] = norm(i);
            smooth[i] = defaults[i];
        }
    }

    Param& param(int pot) { return engine.params[pot]; }

    float norm(int pot)
    {
        Param& p = param(pot);
        return (p.value - p.min) / (p.max - p.min);
    }

    float defaultNorm(int pot) const { return defaults[pot]; }

    bool isCentered(int pot) const
    {
        (void)pot;
        return false;
    }

    /* the Sound switches (tom/conga, rim/clave) behave like encoders with detents */
    bool isDetent(int pot) const
    {
        const Param& p = engine.params[pot];
        return (p.max - p.min) <= 16.0f;
    }

    void set(int pot, float n)
    {
        n = std::clamp(n, 0.0f, 1.0f);
        Param& p = param(pot);
        p.set(p.min + n * (p.max - p.min));
    }

    void setValue(int pot, float v) { param(pot).set(v); }

    void reset(int pot) { set(pot, defaults[pot]); }

    void tweak(int pot, float delta) { set(pot, norm(pot) + delta); }

    void update(int pot, float raw)
    {
        smooth[pot] += 0.2f * (raw - smooth[pot]);
        float d = smooth[pot] - norm(pot);
        if (d > 0.004f || d < -0.004f) set(pot, smooth[pot]);
    }

    void formatValue(int pot, char* buf, size_t size)
    {
        Param& p = param(pot);
        const char* k = p.key;
        int v = (int)std::lround(p.value);
        if (!strcmp(k, "tomSound")) {
            snprintf(buf, size, "%s", v ? "Conga" : "Tom");
        } else if (!strcmp(k, "rimSound")) {
            snprintf(buf, size, "%s", v ? "Clave" : "Rim");
        } else {
            snprintf(buf, size, "%.0f%%", norm(pot) * 100.0f);
        }
    }
};

} // namespace TribeRackPanel
