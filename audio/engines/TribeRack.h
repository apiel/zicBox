#pragma once

/**
 * TribeRack — a drum rack of nine drums taken from the FM-1 "TRIBE" firmware:
 * the TR-808 engine (8W8, Charles Vestal and contributors, GPL-3.0; rim shot by
 * Yoshinosuke Horiuchi's sc808, MIT) and the TR-909 engine (9W9, Charles Vestal,
 * itself grown out of ER-99 by Matthew Cieplak, GPL-3.0).
 *
 * The DSP is the firmware's own C code, vendored unchanged in audio/engines/tribe/
 * (built as C, see the makefile of zicStudio): same circuit models, pot tables and
 * velocity law. The two kicks are the rack's own 808 / 909 bass drums.
 *
 *   row  drum              engine   pots
 *   0    SN8  snare        808      Tone, Snappy, Tune, Decay
 *   1    SN9  snare        909      Tune, Tone, Snappy, Decay
 *   2    CP   clap         909      Tune, Tail, Drive, Level
 *   3    CH   closed hat   909      shared HAT: Tune, Level;  CH Decay
 *   4    OH   open hat     909      shared HAT: Tune, Level;  OH Decay   (CH chokes OH)
 *   5    K8   808 kick      808      Tune, Decay, Level, Drive
 *   6    RIM  rim / clave  808      Tune, Decay, Sound, Level
 *   7    CB   cowbell      808      Tune, Decay, Level, Drive
 *   8    K9   909 kick      909      Tune, Decay, Level, Drive
 *
 * The 32 pots are 8 groups of four (a knob row each). A pot is an integer 0..127
 * (0..1 for the Sound switches), exactly like the firmware's panel, so a saved
 * sound stays valid as long as a pot keeps its meaning.
 *
 * Triggering is sample accurate: the sequencer calls trigger() between two
 * render() calls, which is how the firmware drives these engines too. The engine
 * is mono; the rack's sends / pan belong to the studio's channel strip.
 */

#include <cmath>
#include <cstdint>
#include <cstring>

extern "C" {
#include "audio/engines/tribe/drum808.h"
#include "audio/engines/tribe/drum909.h"
}

#include "audio/engines/EngineBase.h"

class TribeRack : public EngineBase<TribeRack> {
public:
    static constexpr int PARAM_COUNT = 32;
    static constexpr int ROWS = 9;
    static constexpr int MAX_BLOCK = 256;

    /* the nine rows, in sequencer order */
    enum Row { SN8, SN9, CP, CH, OH, K8, RIM, CB, K9 };
    static const char* rowName(int r)
    {
        static const char* n[ROWS] = { "SN8", "SN9", "CP", "CH", "OH", "K8", "RIM", "CB", "K9" };
        return n[r];
    }
    /* pad captions: the engine the drum comes from, and what it is */
    static const char* rowEngine(int r)
    {
        static const char* n[ROWS] = { "808", "909", "909", "909", "909", "808", "808", "808", "909" };
        return n[r];
    }
    static const char* rowWord(int r)
    {
        static const char* n[ROWS] = { "SNARE", "SNARE", "CLAP", "CLOSED HAT", "OPEN HAT", "808 KICK", "RIM / CLAVE", "COWBELL", "909 KICK" };
        return n[r];
    }
    static const char* rowLong(int r)
    {
        static const char* n[ROWS] = { "808 SNARE", "909 SNARE", "909 CLAP", "909 CLOSED HAT", "909 OPEN HAT",
            "808 KICK", "808 RIM / CLAVE", "808 COWBELL", "909 KICK" };
        return n[r];
    }

    Param params[PARAM_COUNT];

    /* where a pot lands in the firmware: engine 8 or 9, voice, param index; hats drive two voices */
    struct Pot {
        const char* key;
        const char* label;
        int engine;   // 8 or 9
        int voice;    // D8_* or DR_*
        int index;    // index in that voice's param list
        int voice2;   // a second 909 voice driven by the same pot (the shared hat pots), or -1
    };

    static const Pot& pot(int i)
    {
        static const Pot p[PARAM_COUNT] = {
            // SN8: 808 snare (Level, Tone, Snappy, Tune, Decay, ...)
            { "sn8Tone", "Tone", 8, D8_SD, 1, -1 },
            { "sn8Snap", "Snappy", 8, D8_SD, 2, -1 },
            { "sn8Tune", "Tune", 8, D8_SD, 3, -1 },
            { "sn8Dec", "Decay", 8, D8_SD, 4, -1 },
            // SN9: 909 snare (Tune, Tone, Snappy, Decay, Level, ...)
            { "sn9Tune", "Tune", 9, DR_SD, 0, -1 },
            { "sn9Tone", "Tone", 9, DR_SD, 1, -1 },
            { "sn9Snap", "Snappy", 9, DR_SD, 2, -1 },
            { "sn9Dec", "Decay", 9, DR_SD, 3, -1 },
            // CP: 909 clap (Level, Tune, Tail, Drive, ...)
            { "cpTune", "Tune", 9, DR_CP, 1, -1 },
            { "cpTail", "Tail", 9, DR_CP, 2, -1 },
            { "cpDrive", "Drive", 9, DR_CP, 3, -1 },
            { "cpLevel", "Level", 9, DR_CP, 0, -1 },
            // HATS: 909 closed + open (Decay, Level, Tune, ...)
            { "hatTune", "Hat Tune", 9, DR_CH, 2, DR_OH },
            { "chDec", "CH Decay", 9, DR_CH, 0, -1 },
            { "ohDec", "OH Decay", 9, DR_OH, 0, -1 },
            { "hatLevel", "Hat Level", 9, DR_CH, 1, DR_OH },
            // K8: 808 kick (Level, Tone, Decay, Tune, Attack, ...)
            { "k8Tune", "Tune", 8, D8_BD, 3, -1 },
            { "k8Dec", "Decay", 8, D8_BD, 2, -1 },
            { "k8Level", "Level", 8, D8_BD, 0, -1 },
            { "k8Drive", "Drive", 8, D8_BD, 5, -1 },
            // RIM: 808 rim shot / claves (Level, Tune, Decay, Sound, ...)
            { "rimTune", "Tune", 8, D8_RS, 1, -1 },
            { "rimDec", "Decay", 8, D8_RS, 2, -1 },
            { "rimSound", "Sound", 8, D8_RS, 3, -1 },
            { "rimLevel", "Level", 8, D8_RS, 0, -1 },
            // CB: 808 cowbell (Level, Tune, Decay, Drive, ...)
            { "cbTune", "Tune", 8, D8_CB, 1, -1 },
            { "cbDec", "Decay", 8, D8_CB, 2, -1 },
            { "cbLevel", "Level", 8, D8_CB, 0, -1 },
            { "cbDrive", "Drive", 8, D8_CB, 3, -1 },
            // K9: 909 kick (Tune, Attack, Decay, Level, ...)
            { "k9Tune", "Tune", 9, DR_BD, 0, -1 },
            { "k9Dec", "Decay", 9, DR_BD, 2, -1 },
            { "k9Level", "Level", 9, DR_BD, 3, -1 },
            { "k9Drive", "Drive", 9, DR_BD, 6, -1 },
        };
        return p[i];
    }

    /* the unaccented hit: 8W8's velocity line puts it at 0.502 (see D8_VEL_NORMAL) */
    static constexpr float VEL_NORMAL = 0.502f;
    /* a step's velocity 0..1 (0.8 = default) -> the firmware's 0..1, accent = full */
    static float stepVelocity(float velocity, bool accent)
    {
        if (accent) return 1.0f;
        float v = velocity * (VEL_NORMAL / 0.8f);
        return v < 0.02f ? 0.02f : (v > 0.95f ? 0.95f : v);
    }

    /* The kit's default levels. The firmware's drums were each tuned in their own kit, so
     * side by side the 909 snare hits at 1.6 and the 808 tom at 0.2; these Level pots are
     * chosen (the response is linear in the pot) so every row's accented hit peaks at
     * 0.5 .. 0.7 at the defaults. 0 = keep the firmware's default. */
    static int levelDefault(int i)
    {
        switch (i) {
        case 11: return 61;   // CP
        case 15: return 112;  // HAT (the open hat follows at hatOpenRatio of it)
        case 18: return 100;  // K8 (808 kick)
        case 23: return 77;   // RIM
        case 26: return 60;   // CB
        case 30: return 100;  // K9 (909 kick)
        default: return 0;
        }
    }
    /* the open hat is a louder sample than the closed one: on the shared Level it sits lower */
    static constexpr float HAT_OPEN_RATIO = 0.56f;

    /* The kicks sit at 58 Hz / 68 Hz, i.e. below what small speakers reproduce, so at the
     * firmware's Drive = 0 they read as a silent thump. A little drive on the panel's Drive
     * pot adds the harmonics that make them audible, and is also the knob the tekno kick
     * wants. 0 = keep the firmware's default. */
    static int driveDefault(int i)
    {
        switch (i) {
        case 19: return 52;   // K8 (808 kick) Drive
        case 31: return 44;   // K9 (909 kick) Drive
        default: return 0;
        }
    }

    /* UI: a row's last hit (in samples of the rack's own clock) and how hard */
    uint64_t clock = 0;
    uint64_t hitAt[ROWS] = {};
    float hitVel[ROWS] = {};
    uint32_t hitId[ROWS] = {};

    explicit TribeRack(const float sampleRate = 44100.0f)
        : EngineBase(Drum, "TribeRack", params)
        , sampleRate(sampleRate)
    {
        drum808_init(&d8);
        drum909_init(&d9);
        for (int i = 0; i < PARAM_COUNT; ++i) {
            const Pot& p = pot(i);
            const x0x_param_t* d = p.engine == 8 ? drum808_param(p.voice, p.index) : drum909_param(p.voice, p.index);
            Param q;
            q.key = p.key;
            q.label = p.label;
            q.value = d ? (float)d->def : 64.0f;
            if (int lv = levelDefault(i)) q.value = (float)lv;
            if (int dv = driveDefault(i)) q.value = (float)dv;
            q.min = 0.0f;
            q.max = d ? (float)d->max : 127.0f;
            q.step = 1.0f;
            q.onUpdate = &TribeRack::onPot;
            ctx[i] = { this, i };
            addParam(q, false);
            paramsPtr[i].context = &ctx[i]; // addParam binds the engine; a pot needs to know which one it is
            paramsPtr[i].finalize(); // precision / type; also pushes the default into the engine
        }
        // the two snares have no Level pot on the panel: their level is balanced inside
        drum808_set(&d8, D8_SD, 0, 109);
        drum909_set(&d9, DR_SD, 4, 27);
        // the firmware's pans start centred; make sure the glide starts settled
        drum808_pan_settle(&d8);
        drum909_pan_settle(&d9);
    }

    /* a row's sound goes off; vel is the firmware's 0..1 (1 = accent) */
    void trigger(int row, float vel)
    {
        if (row < 0 || row >= ROWS) return;
        switch (row) {
        case SN8: drum808_trigger(&d8, D8_SD, vel); break;
        case SN9: drum909_trigger(&d9, DR_SD, vel); break;
        case CP: drum909_trigger(&d9, DR_CP, vel); break;
        case CH: drum909_trigger(&d9, DR_CH, vel); break;
        case OH: drum909_trigger(&d9, DR_OH, vel); break;
        case K8: drum808_trigger(&d8, D8_BD, vel); break;
        case RIM: drum808_trigger(&d8, D8_RS, vel); break;
        case CB: drum808_trigger(&d8, D8_CB, vel); break;
        case K9: drum909_trigger(&d9, DR_BD, vel); break;
        }
        hitAt[row] = clock;
        hitVel[row] = vel;
        hitId[row]++;
    }

    /* mono render of n samples into out (any n; done in blocks of up to 256) */
    void render(float* out, int n)
    {
        if (!active()) { // nothing ringing: the DSP has nothing to add
            std::memset(out, 0, sizeof(float) * (size_t)n);
            clock += (uint64_t)n;
            return;
        }
        int off = 0;
        while (off < n) {
            int c = n - off < MAX_BLOCK ? n - off : MAX_BLOCK;
            float* o = out + off;
            std::memset(o, 0, sizeof(float) * (size_t)c);
            std::memset(fxA, 0, sizeof(float) * (size_t)c);
            std::memset(fxB, 0, sizeof(float) * (size_t)c);
            drum808_render(&d8, o, fxA, fxB, c);
            drum909_render(&d9, o, fxA, fxB, c);
            // Drums are short transients: next to a kick or a synth their RMS is 10 to 15 dB
            // lower at the same peak. Gain them up and let a soft clip round the loudest hits.
            for (int i = 0; i < c; ++i) o[i] = std::tanh(o[i] * OUT_GAIN);
            off += c;
        }
        clock += (uint64_t)n;
    }

    /* anything still ringing: the studio skips the DSP when a stopped rack is silent */
    bool active() const { return drum808_active(&d8) || drum909_active(&d9); }

    /* ---- IEngine plumbing: a rack plays rows, not notes ---- */
    using EngineBase::noteOn;
    using EngineBase::noteOff;
    void noteOnImpl(uint8_t note, float velocity)
    {
        // MIDI 36.. maps to the rows, the usual drum-pad layout
        int row = (int)note - 36;
        if (row >= 0 && row < ROWS) trigger(row, stepVelocity(velocity, velocity > 0.95f));
    }
    float sampleImpl()
    {
        float s = 0.0f;
        render(&s, 1);
        return s;
    }
    int getVoiceCountImpl() { return ROWS; }

    const float sampleRate;

private:
    /* makeup gain into the soft clip (the rack had to be mixed against the Kick / Acid / Fm4 engines) */
    static constexpr float OUT_GAIN = 2.5f;

    struct Ctx { TribeRack* self; int pot; };
    Ctx ctx[PARAM_COUNT];
    drum808_t d8;
    drum909_t d9;
    float fxA[MAX_BLOCK], fxB[MAX_BLOCK];

    static void onPot(void* c, float value)
    {
        Ctx* x = (Ctx*)c;
        x->self->apply(x->pot, (int)std::lround(value));
    }

    void apply(int i, int value)
    {
        const Pot& p = pot(i);
        if (p.engine == 8) {
            drum808_set(&d8, p.voice, p.index, value);
        } else {
            drum909_set(&d9, p.voice, p.index, value);
            if (p.voice2 >= 0) {
                bool level = i == 15;
                drum909_set(&d9, p.voice2, p.index, level ? (int)std::lround(value * HAT_OPEN_RATIO) : value);
            }
        }
    }
};
