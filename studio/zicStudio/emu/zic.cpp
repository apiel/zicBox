/**
 * zicStudio: an 8 track rack hosting the Kick32v5, Acid32 and Fm4 engines.
 *
 * - one shared transport (play / stop / BPM) drives every track's sequencer
 * - every track has its own engine, panel, sequencer, mixer strip and colour
 * - one master FX bus (delay + reverb)
 * - the selected track is edited through a compact 32-knob panel and its
 *   sequencer; the UI is drawn with the software `draw` library and uploaded
 *   as a single texture, so the render path contains no OpenGL draw calls
 * - one project file remembers everything
 */

#include <alsa/asoundlib.h>
#include <algorithm>
#include <atomic>
#include <dirent.h>
#include <map>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <sstream>
#include <thread>
#include <type_traits>
#include <vector>

#include <SFML/Graphics.hpp>

// Builds against both SFML 2.x and SFML 3.x.
#if SFML_VERSION_MAJOR >= 3
#define ZIC_SFML3 1
#define ZIC_KEY_ENTER sf::Keyboard::Key::Enter
#else
#define ZIC_KEY_ENTER sf::Keyboard::Key::Return
#endif

// Software framebuffer size. The draw library renders into this CPU buffer and
// we upload it as a single texture per frame, so no OpenGL draw calls are made
// for the UI. Width and height are separate so ultrawide/4K windows fit;
// override them on smaller machines (e.g. -DZIC_SCREEN_BUFFER_W=2048).
#ifndef ZIC_SCREEN_BUFFER_W
#define ZIC_SCREEN_BUFFER_W 8192
#endif
#ifndef ZIC_SCREEN_BUFFER_H
#define ZIC_SCREEN_BUFFER_H 4096
#endif
#define SCREEN_BUFFER_ROWS ZIC_SCREEN_BUFFER_H
#define SCREEN_BUFFER_COLS ZIC_SCREEN_BUFFER_W
#include "draw/draw.h"
#include "draw/utils/Icon.h"

#include "Persist.h"

#define ZIC_SEQ_STEPS 64
#include "studio/zicStudioKick/emu/Sequencer.h"
#include "studio/zicStudioKick/core/Kick32v5Panel.h"
#include "studio/zicStudioAcid/emu/AcidSequencer.h"
#include "studio/zicStudioAcid/core/Acid32Panel.h"
#include "studio/zicStudioFm4/emu/Fm4Sequencer.h"
#include "studio/zicStudioFm4/core/Fm4Panel.h"
#include "studio/zicStudioTribeRack/emu/TribeRackSequencer.h"
#include "studio/zicStudioTribeRack/core/TribeRackPanel.h"

#include "audio/engines/Kick32v5.h"
#include "audio/engines/Acid32.h"
#include "audio/engines/Fm4.h"
#include "audio/engines/TribeRack.h"
#include "audio/effects/StudioFx.h"

#include "ui/Capture.h"

static constexpr unsigned int SAMPLE_RATE = 44100;
static constexpr size_t NUM_FRAMES = 512;
static constexpr int TRACK_COUNT = 10;
static constexpr int CLIP_COUNT = 32; // clips per track

// Tape history for the output strip: a rolling min/max envelope of the last
// 30 seconds of every track. One bucket is 256 samples (~5.8 ms), which is
// roughly one pixel column at a full-screen window.
static constexpr int TAPE_SECONDS = 30;
static constexpr int TAPE_BUCKET = 256;
static constexpr int TAPE_BUCKETS = (int)(SAMPLE_RATE * TAPE_SECONDS) / TAPE_BUCKET;

// globals shared with the reused instrument UIs
std::mutex audioMutex;
std::atomic<bool> keep_running(true);
std::atomic<bool> transportPlaying(false);
std::atomic<float> transportBpm(140.0f);
std::atomic<int> selectedTrack(0);
std::atomic<bool> masterView(false);
std::atomic<int> kickTrigger { 0 };
std::atomic<int> auditionNote { 0 };
std::atomic<int> rackAudition { 0 }; // TribeRack: a bit per row to fire on the selected track (keyboard, pads)
std::atomic<bool> kickMuted { false };
std::atomic<bool> acidMuted { false };

// master section (UI <-> audio, all normalised 0..1)
std::atomic<float> masterVolume(0.8f);
std::atomic<float> cpuUsage(0.0f);
std::atomic<float> uiFps(0.0f);
std::atomic<float> masterMeter(0.0f);
std::atomic<float> fxDelayTime(0.28f);
std::atomic<float> fxDelayFeedback(0.35f);
std::atomic<float> fxDelayLevel(0.45f);
std::atomic<float> fxReverbSize(0.55f);
std::atomic<float> fxReverbLevel(0.35f);

enum EngineType { ENGINE_KICK = 0, ENGINE_ACID = 1, ENGINE_FM4 = 2, ENGINE_RACK = 3, ENGINE_COUNT = 4 };

static const char* engineName(int t) { return t == 0 ? "Kick32v5" : (t == 1 ? "Acid32" : (t == 2 ? "Fm4" : "TribeRack")); }
static const char* engineShort(int t) { return t == 0 ? "KIK" : (t == 1 ? "ACD" : (t == 2 ? "FM4" : "RCK")); }

struct ThreadInfo {
    int tid = 0;
    std::string name;
    float cpu = 0.0f;
    int core = 0;
};

// A clip is a snapshot of one track: its engine, that engine's 32 knobs and its
// sequencer pattern. Plain arrays only, so it can be swapped on the audio thread.
struct ClipData {
    bool used = false;
    int type = ENGINE_KICK;
    int follow = 0;  // when the repeats are played: 0 = loop forever, 1 = next clip, 2 = go to `target`
    int target = 0;  // clip to jump to (follow == 2)
    int repeats = 1; // how many times the pattern plays before the follow action
    char name[16] = {};
    float params[32] = {};
    int patternLength = 16;
    int transpose = 0;
    Step kickSteps[Sequencer::STEPS];
    AcidStep acidSteps[AcidSequencer::STEPS];
    Fm4Step fm4Steps[Fm4Sequencer::STEPS];
    RackStep rackSteps[TribeRackSequencer::ROWS][TribeRackSequencer::STEPS];
    uint16_t rackMute = 0;
};

struct Track {
    int index = 0;
    int type = ENGINE_KICK;
    Color color;

    std::unique_ptr<Kick32v5> kick;
    std::unique_ptr<Kick32v5Panel::Panel> kickPanel;
    std::unique_ptr<Sequencer> kickSeq;
    kick_ui::Capture kickCap;
    int kickScopePos = -1;

    // Offline render of the kick with the current knob values, so the HIT card
    // shows the whole 600 ms without the sequencer having to play it.
    std::unique_ptr<Kick32v5> kickPreview;
    float prevLo[kick_ui::Capture::N] = {}, prevHi[kick_ui::Capture::N] = {};
    uint64_t prevSig = 0;
    bool prevValid = false;

    // Same idea for Fm4: a short offline render of the current sound, for the
    // OPERATOR FM card header.
    std::unique_ptr<Fm4> fm4Preview;
    static constexpr int FM_PREV_N = 560;
    float fmPrev[FM_PREV_N] = {};
    uint64_t fmPrevSig = 0;
    bool fmPrevValid = false;

    std::unique_ptr<Acid32> acid;
    std::unique_ptr<Acid32Panel::Panel> acidPanel;
    std::unique_ptr<AcidSequencer> acidSeq;
    acid_ui::AcidCapture acidCap;

    std::unique_ptr<Fm4> fm4;
    std::unique_ptr<Fm4Panel::Panel> fm4Panel;
    std::unique_ptr<Fm4Sequencer> fm4Seq;
    fm4_ui::Fm4Capture fm4Cap;

    // TribeRack: the 808 / 909 drum rack (nine rows, one sequencer for all)
    std::unique_ptr<TribeRack> rack;
    std::unique_ptr<TribeRackPanel::Panel> rackPanel;
    std::unique_ptr<TribeRackSequencer> rackSeq;
    fm4_ui::Fm4Capture rackCap;

    // clips: the track's live state is always the active clip (edits are written
    // back into it when you leave it, or when the project is saved)
    ClipData clips[CLIP_COUNT];
    int activeClip = 0;
    std::atomic<int> pendingClip { -1 }; // launched, waits for the end of the pattern
    int loopsDone = 0; // audio thread: patterns played since the clip started
    int lastCur = -2;  // audio thread: last playhead step seen (edge detection)

    float volume = 0.75f;
    float pan = 0.0f;
    float delaySend = 0.18f;
    float reverbSend = 0.12f;
    bool mute = false;
    bool solo = false;
    std::atomic<float> meter { 0.0f };

    // rolling 30 s tape of the engine output (oldest .. newest is
    // tapeWrite .. tapeWrite + TAPE_BUCKETS - 1 modulo TAPE_BUCKETS)
    float tapeLo[TAPE_BUCKETS] {};
    float tapeHi[TAPE_BUCKETS] {};
    int tapeWrite = 0;
    int tapeFill = 0;
    float tapeCurLo = 0.0f;
    float tapeCurHi = 0.0f;

    std::atomic<bool> tapeRecording { false };
    std::atomic<bool> tapeFading { false };
    std::atomic<float> tapeFade { 1.0f };

    Track(int i, Color c)
        : index(i)
        , color(c)
    {
        kick = std::make_unique<Kick32v5>(SAMPLE_RATE);
        kickPreview = std::make_unique<Kick32v5>(SAMPLE_RATE);
        fm4Preview = std::make_unique<Fm4>(SAMPLE_RATE);
        kickPanel = std::make_unique<Kick32v5Panel::Panel>(*kick);
        kickSeq = std::make_unique<Sequencer>(SAMPLE_RATE);

        acid = std::make_unique<Acid32>(SAMPLE_RATE);
        acidPanel = std::make_unique<Acid32Panel::Panel>(*acid);
        acidSeq = std::make_unique<AcidSequencer>(SAMPLE_RATE);

        fm4 = std::make_unique<Fm4>(SAMPLE_RATE);
        fm4Panel = std::make_unique<Fm4Panel::Panel>(*fm4);
        fm4Seq = std::make_unique<Fm4Sequencer>(SAMPLE_RATE);
        rack = std::make_unique<TribeRack>(SAMPLE_RATE);
        rackPanel = std::make_unique<TribeRackPanel::Panel>(*rack);
        rackSeq = std::make_unique<TribeRackSequencer>(SAMPLE_RATE);
        clips[0].used = true; // the live state is clip 1 until another one is made
    }

    // Re-render the preview if any kick parameter (or the note) changed.
    void refreshKickPreview()
    {
        Param* src = kick->getParams();
        size_t n = kick->getParamCount();
        uint64_t sig = 1469598103934665603ull ^ (uint64_t)kickCap.note;
        for (size_t i = 0; i < n; ++i) {
            uint32_t bits;
            std::memcpy(&bits, &src[i].value, sizeof(bits));
            sig = (sig ^ bits) * 1099511628211ull;
        }
        if (prevValid && sig == prevSig) return;
        Param* dst = kickPreview->getParams();
        for (size_t i = 0; i < n; ++i) dst[i].set(src[i].value);
        kickPreview->noteOn((uint8_t)std::clamp(kickCap.note, 0, 127), 1.0f);
        const int spb = std::max(1, (int)(SAMPLE_RATE * kick_ui::Capture::MS_PER_BUCKET / 1000.0f));
        for (int b = 0; b < kick_ui::Capture::N; ++b) {
            float lo = 0.0f, hi = 0.0f;
            for (int k = 0; k < spb; ++k) {
                float v = kickPreview->sample();
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
            prevLo[b] = lo;
            prevHi[b] = hi;
        }
        prevSig = sig;
        prevValid = true;
    }

    void refreshFm4Preview()
    {
        Param* src = fm4->getParams();
        size_t n = fm4->getParamCount();
        uint64_t sig = 1469598103934665603ull;
        for (size_t i = 0; i < n; ++i) {
            uint32_t bits;
            std::memcpy(&bits, &src[i].value, sizeof(bits));
            sig = (sig ^ bits) * 1099511628211ull;
        }
        if (fmPrevValid && sig == fmPrevSig) return;
        Param* dst = fm4Preview->getParams();
        for (size_t i = 0; i < n; ++i) dst[i].set(src[i].value);
        fm4Preview->noteOn(60, 1.0f, false);
        for (int i = 0; i < 600; ++i) fm4Preview->sample(); // skip the attack click
        float peak = 0.001f;
        for (int i = 0; i < FM_PREV_N; ++i) {
            fmPrev[i] = fm4Preview->sample();
            peak = std::max(peak, std::fabs(fmPrev[i]));
        }
        for (int i = 0; i < FM_PREV_N; ++i) fmPrev[i] /= peak;
        fm4Preview->noteOff();
        fmPrevSig = sig;
        fmPrevValid = true;
    }

    void captureClip(ClipData& c)
    {
        c.used = true;
        c.type = type;
        if (type == ENGINE_KICK) {
            for (int p = 0; p < 32; ++p) c.params[p] = kickPanel->param(p).value;
            c.patternLength = kickSeq->patternLength;
            c.transpose = kickSeq->transpose;
            std::copy(std::begin(kickSeq->steps), std::end(kickSeq->steps), c.kickSteps);
        } else if (type == ENGINE_ACID) {
            for (int p = 0; p < 32; ++p) c.params[p] = acidPanel->param(p).value;
            c.patternLength = acidSeq->patternLength;
            c.transpose = acidSeq->transpose;
            std::copy(std::begin(acidSeq->steps), std::end(acidSeq->steps), c.acidSteps);
        } else if (type == ENGINE_RACK) {
            for (int p = 0; p < 32; ++p) c.params[p] = rackPanel->param(p).value;
            c.patternLength = rackSeq->patternLength;
            c.transpose = 0;
            c.rackMute = rackSeq->mute;
            for (int r = 0; r < TribeRackSequencer::ROWS; ++r)
                std::copy(std::begin(rackSeq->steps[r]), std::end(rackSeq->steps[r]), c.rackSteps[r]);
        } else {
            for (int p = 0; p < 32; ++p) c.params[p] = fm4Panel->param(p).value;
            c.patternLength = fm4Seq->patternLength;
            c.transpose = fm4Seq->transpose;
            std::copy(std::begin(fm4Seq->steps), std::end(fm4Seq->steps), c.fm4Steps);
        }
    }

    // Caller holds audioMutex (or runs on the audio thread, which holds it).
    void applyClip(const ClipData& c)
    {
        setType(c.type);
        if (type == ENGINE_KICK) {
            for (int p = 0; p < 32; ++p) kickPanel->param(p).set(c.params[p]);
            kickSeq->patternLength = c.patternLength;
            kickSeq->transpose = c.transpose;
            std::copy(std::begin(c.kickSteps), std::end(c.kickSteps), kickSeq->steps);
            kickSeq->rewind();
        } else if (type == ENGINE_ACID) {
            for (int p = 0; p < 32; ++p) acidPanel->param(p).set(c.params[p]);
            acidSeq->patternLength = c.patternLength;
            acidSeq->transpose = c.transpose;
            std::copy(std::begin(c.acidSteps), std::end(c.acidSteps), acidSeq->steps);
            acidSeq->rewind();
        } else if (type == ENGINE_RACK) {
            for (int p = 0; p < 32; ++p) rackPanel->param(p).set(c.params[p]);
            rackSeq->patternLength = c.patternLength;
            rackSeq->mute = c.rackMute;
            for (int r = 0; r < TribeRackSequencer::ROWS; ++r)
                std::copy(std::begin(c.rackSteps[r]), std::end(c.rackSteps[r]), rackSeq->steps[r]);
            rackSeq->rewind();
        } else {
            for (int p = 0; p < 32; ++p) fm4Panel->param(p).set(c.params[p]);
            fm4Seq->patternLength = c.patternLength;
            fm4Seq->transpose = c.transpose;
            std::copy(std::begin(c.fm4Steps), std::end(c.fm4Steps), fm4Seq->steps);
            fm4Seq->rewind();
        }
        prevValid = false;
        fmPrevValid = false;
        loopsDone = 0;
        lastCur = -2;
    }

    // Leave the active clip (saving its edits) and enter clip `idx`.
    void switchClip(int idx)
    {
        if (idx < 0 || idx >= CLIP_COUNT || !clips[idx].used) return;
        captureClip(clips[activeClip]);
        activeClip = idx;
        applyClip(clips[idx]);
    }

    // Empty slot: copy the live state into it and make it the active clip.
    void createClip(int idx)
    {
        if (idx < 0 || idx >= CLIP_COUNT || clips[idx].used) return;
        captureClip(clips[activeClip]);
        captureClip(clips[idx]);
        activeClip = idx;
    }

    void setType(int t)
    {
        if (t < 0 || t >= ENGINE_COUNT || t == type) return;
        if (type == ENGINE_ACID) acid->noteOff();
        if (type == ENGINE_FM4) fm4->noteOff();
        type = t;
        kickTrigger = 0;
        auditionNote = 0;
        // All three sequencers of every track run with the shared transport,
        // so switching engine mid-play stays on the same step phase.
    }

    float peak = 0.0f;
    int activeSamples = 0; // engine still in its release tail
};

std::vector<std::unique_ptr<Track>> tracks;

// ---------------------------------------------------------------- audio

snd_pcm_t* audioInit()
{
    snd_pcm_t* pcm;
    int err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        std::cerr << "Audio open error: " << snd_strerror(err) << "\n";
        return nullptr;
    }
    snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, SAMPLE_RATE, 1, 40000);
    return pcm;
}

static void triggerKick(Track& t, int note)
{
    t.kick->noteOn((uint8_t)std::clamp(note, 0, 127), 1.0f);
    t.activeSamples = (int)(SAMPLE_RATE * 3.0f);
    auto& cap = t.kickCap;
    for (int i = 0; i < kick_ui::Capture::N; ++i) cap.lo[i] = cap.hi[i] = 0.0f;
    cap.note = note;
    cap.hitId++;
    cap.count = 0;
    t.kickScopePos = 0;
}

static void triggerAcid(Track& t, int note, float vel, bool slide, bool accent)
{
    t.acid->noteOn((uint8_t)std::clamp(note, 0, 127), vel, slide, accent);
    t.activeSamples = (int)(SAMPLE_RATE * 3.0f);
    t.acidCap.note = note;
    t.acidCap.hitId++;
}

static void triggerFm4(Track& t, int note, float vel, bool slide)
{
    t.fm4->noteOn((uint8_t)std::clamp(note, 0, 127), vel, slide);
    t.activeSamples = (int)(SAMPLE_RATE * 3.0f);
    t.fm4Cap.note = note;
    t.fm4Cap.hitId++;
}

static void captureKick(Track& t, float out)
{
    auto& cap = t.kickCap;
    if (t.kickScopePos >= 0) {
        int b = t.kickScopePos / (int)(SAMPLE_RATE * kick_ui::Capture::MS_PER_BUCKET / 1000.0f);
        if (b < kick_ui::Capture::N) {
            cap.lo[b] = std::min(cap.lo[b], out);
            cap.hi[b] = std::max(cap.hi[b], out);
            if (t.kickScopePos < kick_ui::Capture::SAMPLES) cap.samples[t.kickScopePos] = out;
            t.kickScopePos++;
            cap.count = std::min(t.kickScopePos, kick_ui::Capture::SAMPLES);
        } else {
            t.kickScopePos = -1;
        }
    }
    cap.ring[cap.ringPos] = out;
    cap.ringPos = (cap.ringPos + 1) % kick_ui::Capture::RING;
    if (++cap.trailDiv >= 3) {
        cap.trailDiv = 0;
        cap.trailPre[cap.trailPos] = t.kick->livePre;
        cap.trailPost[cap.trailPos] = t.kick->livePost;
        cap.trailPos = (cap.trailPos + 1) % kick_ui::Capture::TRAIL;
    }
}

static void captureAcid(Track& t, float out)
{
    auto& cap = t.acidCap;
    cap.ring[cap.ringPos] = out;
    cap.ringPos = (cap.ringPos + 1) % acid_ui::AcidCapture::RING;
    cap.livePre = t.acid->livePre;
    cap.livePost = t.acid->livePost;
    cap.liveCutoff = t.acid->liveCutoffHz;
    cap.liveReso = t.acid->liveReso;
    cap.liveEnvAmp = t.acid->liveEnvAmp;
    cap.liveEnvFilter = t.acid->liveEnvFilter;
    cap.liveLfoVal = t.acid->liveLfoVal;
}

static void triggerRack(Track& t, int row, float vel)
{
    t.rack->trigger(row, vel);
    t.activeSamples = (int)(SAMPLE_RATE * 3.0f);
    t.rackCap.hitId++;
}

static void captureRack(Track& t, float out)
{
    auto& cap = t.rackCap;
    cap.ring[cap.ringPos] = out;
    cap.ringPos = (cap.ringPos + 1) % fm4_ui::Fm4Capture::RING;
    cap.peak = std::max(cap.peak, std::fabs(out));
}

static void captureFm4(Track& t, float out)
{
    auto& cap = t.fm4Cap;
    cap.ring[cap.ringPos] = out;
    cap.ringPos = (cap.ringPos + 1) % fm4_ui::Fm4Capture::RING;
    cap.peak = std::max(cap.peak, std::fabs(out));
}

// Fold one sample into the track's tape envelope. Called from the audio
// thread only; the UI reads the buckets while they are being written, which
// is harmless because a torn bucket only shifts one pixel column by a frame.
static void tapeSample(Track& t, float out)
{
    t.tapeCurLo = std::min(t.tapeCurLo, out);
    t.tapeCurHi = std::max(t.tapeCurHi, out);
    if (++t.tapeFill < TAPE_BUCKET) return;
    t.tapeLo[t.tapeWrite] = t.tapeCurLo;
    t.tapeHi[t.tapeWrite] = t.tapeCurHi;
    t.tapeWrite = (t.tapeWrite + 1) % TAPE_BUCKETS;
    t.tapeFill = 0;
    t.tapeCurLo = t.tapeCurHi = 0.0f;
}

// ---------------------------------------------------------------- audio rendering
// Eight tracks of real DSP are too much for one core alongside the UI, so the
// per-track rendering is split over a few workers; the audio thread only mixes
// the finished track buffers and writes them to ALSA.
static constexpr int AUDIO_WORKERS = 3;
static float trackBuf[TRACK_COUNT][NUM_FRAMES];
static std::mutex jobMutex;
static std::condition_variable jobCv, jobDoneCv;
static int jobGen = 0, jobDone = 0;
static float jobBpm = 140.0f;
static int jobSel = 0;

static void renderTrackBlock(Track& t, float bpm, int sel)
{
    const bool playNow = transportPlaying.load();

    // what every track does with a finished sample: meter, mix buffer and tape
    auto finishFrame = [&](size_t f, float out) {
        float peak = std::fabs(out);
        t.peak = std::max(peak, t.peak * 0.9995f);
        t.meter = t.peak;
        trackBuf[t.index][f] = out;
        // the tape runs while the transport does (or while an auditioned note
        // is still ringing) and freezes on stop, so the take stays readable
        if (t.tapeRecording.load() && (playNow || t.activeSamples > 0)) tapeSample(t, out);
        else if (t.tapeFading.load()) tapeSample(t, 0.0f);
    };

    // The rack renders in segments between two hits (the firmware's own way: a
    // hit lands on its exact sample), so its frames are finished after the loop.
    size_t rackSeg = 0;
    auto rackFlush = [&](size_t upto) {
        if (upto > rackSeg) t.rack->render(&trackBuf[t.index][rackSeg], (int)(upto - rackSeg));
        rackSeg = upto;
    };

    for (size_t f = 0; f < NUM_FRAMES; ++f) {
        t.kickSeq->bpm = bpm;
        t.acidSeq->bpm = bpm;
        t.fm4Seq->bpm = bpm;
        t.rackSeq->bpm = bpm;

        // a launched clip starts on the next pattern boundary: once the last
        // step of the current pattern has fired, swap before the wrap tick
        int pend = t.pendingClip.load(std::memory_order_relaxed);
        if (!playNow) t.lastCur = -2;
        if (playNow || pend >= 0) {
            int cur, len;
            if (t.type == ENGINE_KICK) { cur = t.kickSeq->current.load(); len = std::clamp(t.kickSeq->patternLength, 1, Sequencer::STEPS); }
            else if (t.type == ENGINE_ACID) { cur = t.acidSeq->currentStep.load(); len = t.acidSeq->patternLength; }
            else if (t.type == ENGINE_RACK) { cur = t.rackSeq->currentStep.load(); len = std::clamp(t.rackSeq->patternLength, 1, TribeRackSequencer::STEPS); }
            else { cur = t.fm4Seq->currentStep.load(); len = std::clamp(t.fm4Seq->patternLength, 1, Fm4Sequencer::STEPS); }
            bool atEnd = playNow && cur >= len - 1;
            bool edge = atEnd && cur != t.lastCur; // the last step has just fired
            t.lastCur = cur;
            if (edge) t.loopsDone++;
            if (pend < 0 && edge) { // follow action once the repeats are played
                const ClipData& ac = t.clips[t.activeClip];
                if (ac.follow != 0 && t.loopsDone >= std::max(1, ac.repeats)) {
                    if (ac.follow == 1) {
                        for (int k = 1; k < CLIP_COUNT; ++k) {
                            int n = (t.activeClip + k) % CLIP_COUNT;
                            if (t.clips[n].used) { pend = n; break; }
                        }
                    } else if (ac.target != t.activeClip && ac.target >= 0 && ac.target < CLIP_COUNT && t.clips[ac.target].used) {
                        pend = ac.target;
                    }
                }
            }
            if (pend >= 0 && (!playNow || cur < 0 || atEnd)) {
                t.pendingClip.store(-1);
                if (pend < CLIP_COUNT && t.clips[pend].used) {
                    t.captureClip(t.clips[t.activeClip]);
                    t.activeClip = pend;
                    t.applyClip(t.clips[pend]);
                }
            }
        }

        int kickNote = 0;
        bool kickStep = t.kickSeq->tick(kickNote);
        auto acidEv = t.acidSeq->tick();
        auto fm4Ev = t.fm4Seq->tick();
        auto rackEv = t.rackSeq->tick();

        float out = 0.0f;
        if (t.type == ENGINE_KICK) {
            if (kickStep) {
                bool held = (t.index == sel && kickMuted.load());
                if (!held) triggerKick(t, 60 + t.kickSeq->transpose + kickNote);
            }
            if (t.activeSamples > 0) {
                out = t.kick->sample();
                captureKick(t, out);
                --t.activeSamples;
            }
        } else if (t.type == ENGINE_ACID) {
            if (acidEv.noteOff) t.acid->noteOff();
            if (acidEv.noteOn) triggerAcid(t, acidEv.note, acidEv.velocity, acidEv.slide, acidEv.accent);
            if (t.activeSamples > 0) {
                out = t.acid->sample();
                captureAcid(t, out);
                --t.activeSamples;
            }
        } else if (t.type == ENGINE_RACK) {
            if (rackEv.mask) {
                rackFlush(f); // everything before this sample, then the hits
                for (int r = 0; r < TribeRackSequencer::ROWS; ++r)
                    if (rackEv.mask & (1u << r)) triggerRack(t, r, rackEv.velocity[r]);
            }
            if (t.activeSamples > 0) --t.activeSamples;
            continue; // the rack's samples are finished after the loop
        } else {
            if (fm4Ev.noteOff) t.fm4->noteOff();
            if (fm4Ev.noteOn) triggerFm4(t, fm4Ev.note, fm4Ev.velocity, fm4Ev.slide);
            if (t.activeSamples > 0) {
                out = t.fm4->sample();
                captureFm4(t, out);
                --t.activeSamples;
            }
        }

        finishFrame(f, out);
    }

    if (t.type == ENGINE_RACK) {
        rackFlush(NUM_FRAMES);
        for (size_t f = 0; f < NUM_FRAMES; ++f) {
            float out = trackBuf[t.index][f];
            captureRack(t, out);
            finishFrame(f, out);
        }
    }
}

static void audioTrackWorker(int wid)
{
    char nm[16];
    std::snprintf(nm, sizeof(nm), "zic-work%d", wid);
    prctl(PR_SET_NAME, (unsigned long)nm, 0, 0, 0);
    int seen = 0;
    while (keep_running) {
        float bpm;
        int sel;
        {
            std::unique_lock<std::mutex> lk(jobMutex);
            jobCv.wait(lk, [&] { return jobGen != seen || !keep_running; });
            if (!keep_running) break;
            seen = jobGen;
            bpm = jobBpm;
            sel = jobSel;
        }
        for (int ti = wid; ti < TRACK_COUNT; ti += AUDIO_WORKERS)
            renderTrackBlock(*tracks[ti], bpm, sel);
        {
            std::lock_guard<std::mutex> lk(jobMutex);
            if (++jobDone >= AUDIO_WORKERS) jobDoneCv.notify_one();
        }
    }
}

void audioWorker(snd_pcm_t* pcm)
{
    prctl(PR_SET_NAME, (unsigned long)"zic-audio", 0, 0, 0);
    std::vector<int16_t> buffer(NUM_FRAMES * 2);
    StudioFx delayFx, reverbFx;
    delayFx.reverbAmount = 0.0f;
    delayFx.delayLevel = 1.0f;
    reverbFx.delayLevel = 0.0f;
    bool wasPlaying = false;
    float meter = 0.0f;
    // auditioned notes are one-shot: release them after a short gate so a
    // click in the sequencer never leaves a note hanging
    int auditionLeft = 0;
    int auditionTrack = -1;
    int auditionEngine = -1;
    int idleBlocks = 0;

    auto writeBlock = [&]() {
        if (!pcm) {
            std::this_thread::sleep_for(std::chrono::microseconds(11600));
            return;
        }
        size_t off = 0;
        while (off < NUM_FRAMES) {
            snd_pcm_sframes_t w = snd_pcm_writei(pcm, buffer.data() + off * 2, NUM_FRAMES - off);
            if (w < 0) {
                if (snd_pcm_recover(pcm, (int)w, 0) < 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    break;
                }
            } else if (w == 0) {
                break;
            } else {
                off += (size_t)w;
            }
        }
    };

    while (keep_running) {
        // Idle bypass: once stopped with no voices or tape tails left (and after
        // a short hold for FX tails), do not run the DSP just to emit silence.
        bool idle = !transportPlaying.load() && auditionLeft <= 0 &&
                    auditionNote.load() == 0 && kickTrigger.load() == 0 && rackAudition.load() == 0;
        if (idle) {
            for (auto& tp : tracks) {
                if (tp->activeSamples > 0 || tp->tapeFading.load()) { idle = false; break; }
            }
        }
        if (!idle) idleBlocks = 0;
        else if (idleBlocks < 1000) idleBlocks++;
        if (idle && idleBlocks > 120) {
            for (auto& tp : tracks) tp->meter = 0.0f;
            masterMeter = 0.0f;
            for (auto& s : buffer) s = 0;
            writeBlock();
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(audioMutex);
            bool play = transportPlaying.load();
            float bpm = transportBpm.load();

            float delayMs = 40.0f + fxDelayTime.load() * 760.0f;
            delayFx.delaySamples = (int)std::clamp(delayMs * 0.001f * SAMPLE_RATE, 1.0f, (float)StudioFx::MAX_DELAY - 1);
            delayFx.delayFeedback = std::clamp(fxDelayFeedback.load(), 0.0f, 0.9f);
            delayFx.delayLevel = std::clamp(fxDelayLevel.load(), 0.0f, 1.0f);
            reverbFx.reverbAmount = std::clamp(fxReverbSize.load(), 0.0f, 0.95f);
            reverbFx.reverbLevel = std::clamp(fxReverbLevel.load(), 0.0f, 1.0f);
            float masterGain = masterVolume.load();

            if (play != wasPlaying) {
                for (auto& tp : tracks) {
                    Track& t = *tp;
                    if (play) {
                        t.kickSeq->play();
                        t.acidSeq->play();
                        t.fm4Seq->play();
                        t.rackSeq->play();
                        for (int i = 0; i < TAPE_BUCKETS; ++i) { t.tapeLo[i] = 0.0f; t.tapeHi[i] = 0.0f; }
                        t.tapeWrite = 0;
                        t.tapeFill = 0;
                        t.tapeCurLo = t.tapeCurHi = 0.0f;
                        t.tapeRecording.store(true);
                        t.tapeFading.store(false);
                        t.tapeFade.store(1.0f);
                    } else {
                        t.kickSeq->stop();
                        t.acidSeq->stop();
                        t.fm4Seq->stop();
                        t.rackSeq->stop();
                        t.acid->noteOff();
                        t.fm4->noteOff();
                        t.tapeRecording.store(false);
                        t.tapeFading.store(true);
                        t.tapeFade.store(1.0f);
                    }
                }
                wasPlaying = play;
            }

            int sel = selectedTrack.load();
            int trig = auditionNote.exchange(0);
            int kTrig = kickTrigger.exchange(0);
            int rTrig = rackAudition.exchange(0);
            if (rTrig && tracks[sel]->type == ENGINE_RACK) {
                Track& t = *tracks[sel];
                for (int r = 0; r < TribeRackSequencer::ROWS; ++r)
                    if (rTrig & (1 << r)) triggerRack(t, r, TribeRack::stepVelocity(0.9f, false));
            }

            bool anySolo = false;
            for (auto& tp : tracks) anySolo = anySolo || tp->solo;

            if (kTrig) {
                Track& t = *tracks[sel];
                if (t.type == ENGINE_KICK) triggerKick(t, 60);
            }
            if (trig > 0) {
                if (auditionLeft > 0 && auditionTrack >= 0) {
                    if (auditionEngine == ENGINE_ACID) tracks[auditionTrack]->acid->noteOff();
                    else if (auditionEngine == ENGINE_FM4) tracks[auditionTrack]->fm4->noteOff();
                }
                Track& t = *tracks[sel];
                if (t.type == ENGINE_ACID) {
                    triggerAcid(t, trig, 1.0f, false, true);
                    auditionTrack = sel; auditionEngine = ENGINE_ACID;
                    auditionLeft = (int)(SAMPLE_RATE * (play ? 1.2f : 0.45f));
                } else if (t.type == ENGINE_FM4) {
                    triggerFm4(t, trig, 1.0f, false);
                    auditionTrack = sel; auditionEngine = ENGINE_FM4;
                    auditionLeft = (int)(SAMPLE_RATE * (play ? 1.2f : 0.45f));
                }
            }

            // precompute the per-track mix gains once per block
            bool audible[TRACK_COUNT] = {};
            float gl[TRACK_COUNT] = {}, gr[TRACK_COUNT] = {};
            float gdL[TRACK_COUNT] = {}, gdR[TRACK_COUNT] = {};
            float gvL[TRACK_COUNT] = {}, gvR[TRACK_COUNT] = {};
            for (int i = 0; i < TRACK_COUNT; ++i) {
                Track& t = *tracks[i];
                audible[i] = !t.mute && (!anySolo || t.solo);
                float ang = (t.pan + 1.0f) * 0.25f * 3.14159265f;
                float l = std::cos(ang), r = std::sin(ang);
                gl[i] = t.volume * l;
                gr[i] = t.volume * r;
                gdL[i] = gl[i] * t.delaySend;
                gdR[i] = gr[i] * t.delaySend;
                gvL[i] = gl[i] * t.reverbSend;
                gvR[i] = gr[i] * t.reverbSend;
            }

            // render the eight tracks on the worker pool, then mix their buffers
            {
                std::lock_guard<std::mutex> jl(jobMutex);
                jobBpm = bpm;
                jobSel = sel;
                jobDone = 0;
                jobGen++;
            }
            jobCv.notify_all();
            {
                std::unique_lock<std::mutex> jl(jobMutex);
                // A shutdown between notify_all and the workers picking the job
                // would otherwise leave this wait pending forever.
                jobDoneCv.wait(jl, [] { return jobDone >= AUDIO_WORKERS || !keep_running; });
                if (!keep_running) break;
            }

            for (size_t f = 0; f < NUM_FRAMES; ++f) {
                float dryL = 0.0f, dryR = 0.0f;
                float delayL = 0.0f, delayR = 0.0f;
                float reverbL = 0.0f, reverbR = 0.0f;
                for (int i = 0; i < TRACK_COUNT; ++i) {
                    if (!audible[i]) continue;
                    float out = trackBuf[i][f];
                    dryL += out * gl[i];
                    dryR += out * gr[i];
                    delayL += out * gdL[i];
                    delayR += out * gdR[i];
                    reverbL += out * gvL[i];
                    reverbR += out * gvR[i];
                }

                float wetDelayL = delayFx.process(delayL);
                float wetDelayR = delayFx.process(delayR);
                float wetReverbL = reverbFx.process(reverbL);
                float wetReverbR = reverbFx.process(reverbR);

                float outL = (dryL + wetDelayL + wetReverbL) * masterGain;
                float outR = (dryR + wetDelayR + wetReverbR) * masterGain;
                outL = std::clamp(outL, -1.0f, 1.0f);
                outR = std::clamp(outR, -1.0f, 1.0f);
                meter = std::max(meter, std::max(std::fabs(outL), std::fabs(outR)));

                buffer[f * 2] = (int16_t)(outL * 32767.0f);
                buffer[f * 2 + 1] = (int16_t)(outR * 32767.0f);
            }

            // release the auditioned note after the block's render, never while
            // a worker is touching that engine
            if (auditionLeft > 0) {
                auditionLeft -= (int)NUM_FRAMES;
                if (auditionLeft <= 0 && auditionTrack >= 0) {
                    auditionLeft = 0;
                    if (auditionEngine == ENGINE_ACID) tracks[auditionTrack]->acid->noteOff();
                    else if (auditionEngine == ENGINE_FM4) tracks[auditionTrack]->fm4->noteOff();
                }
            }

            masterMeter = meter;
            meter *= 0.90f;
        }
        // smooth fade-out of the tape after stop
        {
            const float dt = (float)NUM_FRAMES / (float)SAMPLE_RATE;
            for (auto& tp : tracks) {
                Track& t = *tp;
                if (!t.tapeFading.load()) continue;
                float f = t.tapeFade.load() - dt * 0.6f;
                if (f <= 0.0f) {
                    f = 0.0f;
                    t.tapeFading.store(false);
                    for (int i = 0; i < TAPE_BUCKETS; ++i) { t.tapeLo[i] = 0.0f; t.tapeHi[i] = 0.0f; }
                    t.tapeWrite = 0;
                    t.tapeFill = 0;
                    t.tapeCurLo = t.tapeCurHi = 0.0f;
                }
                t.tapeFade.store(f);
            }
        }
        writeBlock();
    }
}

// ================================================================ UI
//
// The UI renders into the draw library's CPU framebuffer and is uploaded as a
// single SFML texture per frame. Layout and colours follow the original
// zicStudio design: a fixed sidebar, a live engine visual on top, four cards of
// eight knobs (with grouped sub-sections and preview curves), and the
// sequencer pinned to the bottom.

namespace Theme {
const Color bg { 10, 12, 16, 255 };
const Color panelBg { 14, 16, 20, 255 };
const Color card { 20, 23, 30, 255 };
const Color cardLine { 44, 48, 60, 255 };
const Color cell { 28, 32, 40, 255 };
const Color track { 36, 40, 50, 255 };
const Color cap { 24, 27, 35, 255 };
const Color text { 234, 236, 242, 255 };
const Color muted { 126, 131, 148, 255 };
const Color faint { 68, 72, 88, 255 };
const Color amber { 255, 176, 64, 255 };
const Color red { 255, 86, 98, 255 };
const Color cyan { 56, 212, 255, 255 };
const Color violet { 172, 128, 255, 255 };
const Color green { 160, 235, 90, 255 };
const Color pink { 255, 110, 200, 255 };
const Color neon { 230, 255, 40, 255 };
}

static inline Color alphaC(Color c, int a)
{
    c.a = (uint8_t)std::clamp(a, 0, 255);
    return c;
}

static inline Color mixC(Color a, Color b, float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    return Color {
        (uint8_t)(a.r + (b.r - a.r) * t),
        (uint8_t)(a.g + (b.g - a.g) * t),
        (uint8_t)(a.b + (b.b - a.b) * t),
        (uint8_t)(a.a + (b.a - a.a) * t),
    };
}

struct Box {
    int x = 0, y = 0, w = 0, h = 0;
    bool contains(int px, int py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    bool contains(Point p) const { return contains(p.x, p.y); }
};

// Rectangular slice of the framebuffer kept in RAM. Restoring it is a memcpy,
// which is how the moving overlays erase their previous frame.
struct RegionCache {
    int x = 0, y = 0, w = 0, h = 0;
    std::vector<Color> px;
    bool valid = false;

    void capture(Draw& d, int rx, int ry, int rw, int rh)
    {
        Size s = d.getScreenSize();
        if (rx < 0) { rw += rx; rx = 0; }
        if (ry < 0) { rh += ry; ry = 0; }
        if (rx + rw > s.w) rw = s.w - rx;
        if (ry + rh > s.h) rh = s.h - ry;
        if (rw <= 0 || rh <= 0) { valid = false; return; }
        x = rx; y = ry; w = rw; h = rh;
        px.resize((size_t)rw * rh);
        for (int j = 0; j < rh; ++j)
            std::memcpy(&px[(size_t)j * rw], &d.screenBuffer[ry + j][rx], sizeof(Color) * rw);
        valid = true;
    }

    void restore(Draw& d) const
    {
        if (!valid) return;
        for (int j = 0; j < h; ++j)
            std::memcpy(&d.screenBuffer[y + j][x], &px[(size_t)j * w], sizeof(Color) * w);
    }
};

// ---------------------------------------------------------------- panel model
struct PageDef {
    const char* name;
    const char* subtitle;
    int pots[8];
    int accent;
};

struct EngineDef {
    const PageDef* pages;
    const Color* accents;
    int groupCount;
    int (*gFirst)(int);
    int (*gCount)(int);
    const char* (*gName)(int);
};

static int kGF(int g) { return Kick32v5Panel::group(g).firstPot; }
static int kGC(int g) { return Kick32v5Panel::group(g).count; }
static const char* kGN(int g) { return Kick32v5Panel::group(g).name; }
static int aGF(int g) { return Acid32Panel::group(g).firstPot; }
static int aGC(int g) { return Acid32Panel::group(g).count; }
static const char* aGN(int g) { return Acid32Panel::group(g).name; }
static int fGF(int g) { return Fm4Panel::group(g).firstPot; }
static int fGC(int g) { return Fm4Panel::group(g).count; }
static const char* fGN(int g) { return Fm4Panel::group(g).name; }

static const PageDef KICK_PAGES[4] = {
    { "BODY", "amp, pitch drop, wave", { 0, 1, 2, 3, 4, 5, 6, 7 }, 0 },
    { "BODY & FILTER", "body: phase, timbre  /  filter: 24 dB", { 8, 9, 10, 11, 12, 13, 14, 15 }, 2 },
    { "DRIVE", "saturate, wrap, punch, comb", { 16, 17, 18, 19, 20, 21, 22, 23 }, 1 },
    { "DRIVE", "bite, fuzz, vowel, click, phaser", { 24, 25, 26, 27, 28, 29, 30, 31 }, 1 },
};
static const PageDef ACID_PAGES[4] = {
    { "OSCILLATOR", "morphing wave, unison, sub-oscillator & slide", { 0, 1, 2, 3, 4, 5, 6, 7 }, 0 },
    { "ENVELOPES", "filter decay, punch envelope & amp ADSR", { 16, 17, 18, 19, 20, 21, 22, 23 }, 2 },
    { "LADDER FILTER", "4-pole 24dB ladder, accent, HPF & modulation", { 8, 9, 10, 11, 12, 13, 14, 15 }, 1 },
    { "SPATIAL FX", "overdrive, distortion, ping-pong delay & reverb", { 24, 25, 26, 27, 28, 29, 30, 31 }, 3 },
};
static int rGF(int g) { return TribeRackPanel::group(g).firstPot; }
static int rGC(int g) { return TribeRackPanel::group(g).count; }
static const char* rGN(int g) { return TribeRackPanel::group(g).name; }

static const PageDef RACK_PAGES[4] = {
    { "SNARES", "808 snare  /  909 snare", { 0, 1, 2, 3, 4, 5, 6, 7 }, 0 },
    { "CLAP & HATS", "909 clap  /  909 closed + open hat (CH chokes OH)", { 8, 9, 10, 11, 12, 13, 14, 15 }, 1 },
    { "808 KICK & RIM", "808 kick  /  808 rim / claves", { 16, 17, 18, 19, 20, 21, 22, 23 }, 2 },
    { "COWBELL & 909 KICK", "808 cowbell  /  909 kick", { 24, 25, 26, 27, 28, 29, 30, 31 }, 3 },
};
static const PageDef FM4_PAGES[4] = {
    { "OPERATOR FM", "algorithm, ratios, harmonics, detune", { 0, 1, 2, 3, 4, 5, 6, 7 }, 0 },
    { "AMP & LFO", "amp envelope, LFO rate, depth, shape", { 16, 17, 18, 19, 24, 25, 26, 27 }, 2 },
    { "OPERATOR ENVS", "the A and B operator envelopes", { 8, 9, 10, 11, 12, 13, 14, 15 }, 1 },
    { "FILTER & FX", "low-pass, drive, delay and reverb", { 20, 21, 22, 23, 28, 29, 30, 31 }, 3 },
};

static const Color KICK_ACCENTS[4] = { Theme::amber, Theme::red, Theme::cyan, Theme::violet };
static const Color ACID_ACCENTS[4] = { Theme::amber, Theme::cyan, Theme::violet, Theme::red };
static const Color FM4_ACCENTS[4] = { Theme::violet, Theme::amber, Theme::green, Theme::cyan };
static const Color RACK_ACCENTS[4] = { Theme::amber, Theme::cyan, Theme::green, Theme::red };

static const EngineDef ENGINES[4] = {
    { KICK_PAGES, KICK_ACCENTS, Kick32v5Panel::GROUPS, kGF, kGC, kGN },
    { ACID_PAGES, ACID_ACCENTS, Acid32Panel::GROUPS, aGF, aGC, aGN },
    { FM4_PAGES, FM4_ACCENTS, Fm4Panel::GROUPS, fGF, fGC, fGN },
    { RACK_PAGES, RACK_ACCENTS, TribeRackPanel::GROUPS, rGF, rGC, rGN },
};

static const EngineDef& engineDef(int type)
{
    return ENGINES[std::clamp(type, 0, ENGINE_COUNT - 1)];
}

static int pageOfPot(const EngineDef& e, int pot)
{
    for (int p = 0; p < 4; ++p)
        for (int s = 0; s < 8; ++s)
            if (e.pages[p].pots[s] == pot) return p;
    return 0;
}

static int slotOfPot(const EngineDef& e, int pot)
{
    for (int p = 0; p < 4; ++p)
        for (int s = 0; s < 8; ++s)
            if (e.pages[p].pots[s] == pot) return s;
    return 0;
}

struct Layout {
    int W = 1920, H = 1080;
    bool wide = true;
    Box sidebar, content;
    Box visual, cards, seq, clips;
};

static Layout makeLayout(int w, int h)
{
    Layout l;
    l.W = w;
    l.H = h;
    l.wide = w / (float)h >= 1.4f;
    int sb = std::clamp((int)std::lround(w * 0.105f), 190, 230);
    l.sidebar = { 0, 0, sb, h };
    l.content = { sb, 0, w - sb, h };
    Box c = l.content;
    int pad = 8;
    // the clip bar owns the bottom of the content area
    const int clipBarH = 64;
    l.clips = { c.x + pad, c.y + c.h - clipBarH, c.w - pad * 2, clipBarH - pad };
    c.h -= clipBarH;
    int visualH = std::clamp((int)(c.h * 0.18f), 120, 200);
    int seqH = std::clamp((int)(c.h * 0.48f), 300, 530);
    int cardsH = c.h - visualH - seqH;
    if (cardsH < 220) { // too short: give the cards room, shrink the visual
        int need = 220 - cardsH;
        int take = std::min(need, visualH - 90);
        visualH -= take;
        cardsH += take;
    }
    l.visual = { c.x + pad, c.y + pad, c.w - pad * 2, visualH - pad };
    l.cards = { c.x + pad, l.visual.y + l.visual.h + pad, c.w - pad * 2, cardsH - pad };
    l.seq = { c.x + pad, l.cards.y + l.cards.h + pad, c.w - pad * 2, c.h - (l.cards.y + l.cards.h + pad) - pad };
    return l;
}

class StudioUi {
public:
    StudioUi() { }

    void relayout(int w, int h)
    {
        layout = makeLayout(w, h);
        sidebarLayout();
        clipLayout();
        seqToolbar();
        seqComputeGeometry();
        fullRedraw = true;
        chromeDirty = panelDirty = seqDirty = masterDirty = true;
    }

    void setPatternLength(Track& tr, int len) { seqSetPatternLength(tr, len); }

    void invalidateAll()
    {
        fullRedraw = true;
        chromeDirty = panelDirty = seqDirty = masterDirty = true;
    }

    void openClipMenu(int clip) { clipMenuIdx = clip; fullRedraw = true; }
    void openEngineMenu(int track) { engineMenuTrack = track; fullRedraw = true; }
    bool monitorOpen() const { return systemModalOpen; }
    void openMonitor() { systemModalOpen = true; modalDirty = true; }
    void closeMonitor() { systemModalOpen = false; fullRedraw = true; }

    void tick()
    {
        // clips are swapped on the audio thread at the pattern boundary
        for (int i = 0; i < TRACK_COUNT; ++i) {
            int ac = tracks[i]->activeClip;
            if (ac != seenClip[i]) {
                seenClip[i] = ac;
                chromeDirty = true;
                if (i == selectedTrack.load()) panelDirty = seqDirty = true;
            }
        }
        // the kick's decay lane follows the knobs and the tempo live
        {
            Track& st = *tracks[selectedTrack.load()];
            if (st.type == ENGINE_KICK && !masterView.load()) {
                Param* pr = st.kick->getParams();
                uint32_t h = 2166136261u;
                for (size_t i = 0, n = st.kick->getParamCount(); i < n; ++i) {
                    uint32_t b;
                    std::memcpy(&b, &pr[i].value, sizeof(b));
                    h = (h ^ b) * 16777619u;
                }
                float bpm = transportBpm.load();
                uint32_t b;
                std::memcpy(&b, &bpm, sizeof(b));
                h = (h ^ b) * 16777619u;
                if (h != kickLaneHash) { kickLaneHash = h; seqDirty = true; }
            }
        }
        auto now = std::chrono::steady_clock::now();
        if (now - chromeTextAt >= std::chrono::milliseconds(500)) {
            chromeTextAt = now;
            chromeDirty = true;
        }
        if (sampleSystem()) {
            chromeDirty = true;
            if (systemModalOpen) modalDirty = true;
        }
    }

    bool needsFrame() const
    {
        if (fullRedraw || chromeDirty || panelDirty || seqDirty || masterDirty) return true;
        if (modalDirty) return true;
        if (transportPlaying.load()) return true;
        if (masterMeter.load() > 0.02f) return true;
        for (auto& tp : tracks)
            if (tp->meter.load() > 0.02f || tp->tapeRecording.load() || tp->tapeFading.load()) return true;
        return false;
    }

    void draw(Draw& d, Point mouse, bool inside)
    {
        ensureIcons(d);
        mousePos = mouse;
        mouseInside = inside;
        bool mv = masterView.load();
        bool visualStale = panelDirty || fullRedraw;

        if (fullRedraw) {
            d.clear();
            drawSidebar(d);
            if (mv) drawMaster(d);
            else {
                drawVisual(d);
                drawCards(d);
                drawSeq(d);
            }
            sidebarCache.capture(d, layout.sidebar.x, layout.sidebar.y, layout.sidebar.w, layout.sidebar.h);
            if (mv) masterCache.capture(d, layout.content.x, layout.content.y, layout.content.w, layout.content.h);
            else seqCache.capture(d, layout.seq.x, layout.seq.y, layout.seq.w, layout.seq.h);
            fullRedraw = false;
            chromeDirty = panelDirty = seqDirty = masterDirty = false;
        } else {
            if (chromeDirty) {
                drawSidebar(d);
                sidebarCache.capture(d, layout.sidebar.x, layout.sidebar.y, layout.sidebar.w, layout.sidebar.h);
                chromeDirty = false;
            }
            if (mv) {
                if (masterDirty) {
                    drawMaster(d);
                    masterCache.capture(d, layout.content.x, layout.content.y, layout.content.w, layout.content.h);
                    masterDirty = false;
                }
            } else {
                if (panelDirty) { drawCards(d); panelDirty = false; }
                if (seqDirty) {
                    drawSeq(d);
                    seqCache.capture(d, layout.seq.x, layout.seq.y, layout.seq.w, layout.seq.h);
                    seqDirty = false;
                }
            }
        }

        // dynamic layers: the spectrum/waveform is updated at half rate, the
        // playhead and meters stay at the full frame rate
        if (!mv && (((visualPhase++ & 1) == 0) || visualStale)) drawVisual(d);
        if (sidebarCache.valid) {
            sidebarCache.restore(d);
            drawSidebarOverlay(d);
        }
        if (mv) {
            if (masterCache.valid) {
                masterCache.restore(d);
                drawMasterOverlay(d);
            }
        } else if (seqCache.valid) {
            seqCache.restore(d);
            drawSeqOverlay(d);
        }
        if (!mv) { drawClipBar(d); drawClipMenu(d); }
        if (engineMenuTrack >= 0) drawEngineMenu(d);
        if (systemModalOpen) drawModal(d);
    }

    void mousePressed(Point p, sf::Mouse::Button button, bool shift)
    {
        if (systemModalOpen) {
            if (!modalRect.contains(p)) closeMonitor();
            return;
        }
        if (engineMenuTrack >= 0) {
            for (int i = 0; i < ENGINE_COUNT; ++i) {
                if (engineMenuOpt[i].contains(p)) {
                    std::lock_guard<std::mutex> lock(audioMutex);
                    tracks[engineMenuTrack]->setType(i);
                    engineMenuTrack = -1;
                    panelDirty = seqDirty = chromeDirty = true;
                    return;
                }
            }
            if (!engineMenuRect.contains(p)) engineMenuTrack = -1;
            fullRedraw = true;
            return;
        }
        if (clipMenuPressed(p, button)) return;
        if (layout.sidebar.contains(p)) { sidebarPressed(p, button, shift); return; }
        if (masterView.load()) { masterPressed(p, button, shift); return; }
        if (layout.clips.contains(p)) { clipPressed(p, button); return; }
        if (layout.cards.contains(p)) { cardsPressed(p, button, shift); return; }
        if (layout.seq.contains(p)) { seqPressed(p, button, shift); return; }
        if (layout.visual.contains(p)) {
            // the live visual doubles as a trigger: click fires the selected track
            Track& tr = *tracks[selectedTrack.load()];
            if (tr.type == ENGINE_KICK) triggerAudition(tr, 60);
            if (tr.type == ENGINE_RACK) {
                for (int r = 0; r < TribeRack::ROWS; ++r)
                    if (rackVisPad[r].contains(p)) rackAudition.fetch_or(1 << r);
            }
        }
    }

    void mouseReleased()
    {
        if (seqMouseDown) {
            Track& tr = *tracks[selectedTrack.load()];
            if (seqMarquee) {
                seqState[tr.index].edit = seqFirstSelected(tr);
                seqDirty = true;
            } else if (seqDragStep >= 0) {
                if (!seqDragModeChosen) {
                    // Plain click: select just this step and collapse a group.
                    if (seqPressShift) {
                        seqSnapshot(tr);
                        withStep(tr, seqDragStep, [&](auto& s) { s.slide = !s.slide; });
                    }
                    seqClearSelection(tr);
                    seqSel[tr.index][seqDragStep] = true;
                    seqState[tr.index].edit = seqDragStep;
                    SeqStepData d = seqGetStep(tr, seqDragStep);
                    if (d.on) auditionNote.store(d.note);
                    seqDirty = true;
                }
            } else {
                // Add a step only if no step already occupies this column.
                int idx = seqPressCol;
                int L = seqPatternLen(tr);
                if (idx >= 0 && idx < L && !seqColumnOccupied(tr, idx)) {
                    seqSnapshot(tr);
                    SeqStepData d { true, (uint8_t)seqPressNote, 0.85f, 0.8f, false, false };
                    seqPutStep(tr, idx, d);
                    seqClearSelection(tr);
                    seqSel[tr.index][idx] = true;
                    seqState[tr.index].edit = idx;
                    auditionNote.store(seqPressNote);
                    seqDirty = true;
                }
            }
            seqMouseDown = false;
            seqMarquee = false;
            seqDragStep = -1;
            seqDragMulti = false;
            seqDragModeChosen = false;
            seqDragResizing = false;
            seqDragSel.clear();
        }
        dragKind = DragNone;
        dragTrack = -1;
        dragPot = -1;
        dragFx = FxNone;
        seqPainting = false;
        synthDragStep = -1;
        synthDragLen = false;
        synthDragScroll = false;
        seqHScrollDrag = false;
        kickPitchDrag = false;
        synthDragTrack = -1;
    }

    void mouseMoved(Point p, bool shift)
    {
        mousePos = p;
        mouseInside = true;
        if (seqMouseDown) {
            int dx = p.x - seqPressPos.x, dy = p.y - seqPressPos.y;
            if (seqDragStep >= 0) {
                if (!seqDragModeChosen) {
                    if (dx * dx + dy * dy <= 9) return;
                    seqDragModeChosen = true;
                    // single step: horizontal drag resizes its length, vertical
                    // drag changes pitch. A multi-selection always moves.
                    seqDragResizing = !seqDragMulti &&
                        (seqPressNearRight || std::abs(dx) >= std::abs(dy));
                }
                Track& tr = *tracks[selectedTrack.load()];
                if (seqDragResizing) {
                    seqDragResize(tr, seqDragStep, (float)dx);
                } else {
                    int dCol = seqDragMulti ? (int)std::lround(dx / seqCellW) : 0;
                    int dNote = (int)std::lround(-(float)dy / seqCellH);
                    seqDragMove(tr, dCol, dNote);
                }
                return;
            }
            if (!seqMarquee) {
                if (dx * dx + dy * dy > 64) {
                    seqMarquee = true;
                    seqMarqueeStart = seqPressPos;
                    seqMarqueeCur = p;
                }
            } else {
                seqMarqueeCur = p;
            }
            if (seqMarquee) {
                Track& tr = *tracks[selectedTrack.load()];
                seqUpdateMarquee(tr);
                seqDirty = true;
            }
            return;
        }
        if (!masterView.load() && engineMenuTrack < 0 && layout.cards.contains(p)) {
            int hp = knobAt(p);
            if (hp != hoverPot) { hoverPot = hp; panelDirty = true; }
        }
        if (layout.sidebar.contains(p) && engineMenuTrack < 0) chromeDirty = true;
        if (clipMenuIdx >= 0) chromeDirty = true;
        if (seqPainting) { seqPaint(p); return; }
        if (synthDragStep >= 0 || synthDragScroll || seqHScrollDrag || kickPitchDrag) { seqMoved(p, shift); return; }
        if (dragKind == DragVolume && dragTrack >= 0 && dragTrack < TRACK_COUNT) {
            Box r = trackVolRect[dragTrack];
            tracks[dragTrack]->volume = std::clamp((p.x - r.x) / (float)std::max(1, r.w), 0.0f, 1.0f);
            chromeDirty = true;
        } else if (dragKind == DragMasterVol) {
            Box r = masterVolRect;
            masterVolume = std::clamp((p.x - r.x) / (float)std::max(1, r.w), 0.0f, 1.0f);
            chromeDirty = true;
        } else if (dragKind == DragKnob && dragPot >= 0) {
            Track& tr = *tracks[selectedTrack.load()];
            if (potIsDetent(tr, dragPot)) {
                // encoder feel: each 16 px of travel is one detent
                Param& prm = potParam(tr, dragPot);
                int steps = (int)std::lround((dragStartY - p.y) / 16.0f);
                setPanelValue(tr, dragPot, std::clamp(dragStartValue + steps * prm.step, prm.min, prm.max));
            } else {
                float n = std::clamp(dragStartNorm + (dragStartY - p.y) / 190.0f, 0.0f, 1.0f);
                setPanelNorm(tr, dragPot, n);
            }
            panelDirty = true;
        } else if (dragKind == DragMasterKnob && dragFx != FxNone) {
            float n = std::clamp(dragStartNorm + (dragStartY - p.y) / 190.0f, 0.0f, 1.0f);
            fxParam(dragFx) = n;
            masterDirty = true;
        }
    }

    void wheel(Point p, float delta, bool shift)
    {
        if (systemModalOpen || engineMenuTrack >= 0) return;
        float dir = delta > 0 ? 1.0f : -1.0f;
        if (clipMenuWheel(p, dir)) return;
        if (layout.sidebar.contains(p)) { sidebarWheel(p, dir, shift); return; }
        if (masterView.load()) { masterWheel(p, dir, shift); return; }
        if (layout.cards.contains(p)) { cardsWheel(p, dir, shift); return; }
        if (layout.seq.contains(p)) { seqWheel(p, dir, shift); return; }
    }

    void key(sf::Keyboard::Key k)
    {
        if (systemModalOpen) {
            if (k == sf::Keyboard::Key::Escape) closeMonitor();
            return;
        }
        if (k == sf::Keyboard::Key::Space || k == sf::Keyboard::Key::P || k == ZIC_KEY_ENTER) {
            transportPlaying = !transportPlaying.load();
            chromeDirty = true;
            return;
        }
        if (k >= sf::Keyboard::Key::Num1 && k <= sf::Keyboard::Key::Num8) {
            selectedTrack = (int)k - (int)sf::Keyboard::Key::Num1;
            if (masterView.exchange(false)) fullRedraw = true;
            chromeDirty = panelDirty = seqDirty = true;
            return;
        }
        if (k == sf::Keyboard::Key::M) {
            masterView = !masterView.load();
            fullRedraw = true;
            return;
        }
        if (!masterView.load()) seqKey(k);
    }

    bool sampleSystem();

private:
    enum DragKind { DragNone, DragVolume, DragMasterVol, DragKnob, DragMasterKnob };
    enum FxKnob { FxNone = -1, FxDelayTime = 0, FxDelayFeedback, FxDelayLevel, FxReverbSize, FxReverbLevel };

    Layout layout;
    RegionCache sidebarCache, seqCache, masterCache;

    bool fullRedraw = true;
    bool chromeDirty = true;
    bool panelDirty = true;
    bool seqDirty = true;
    bool masterDirty = true;
    bool modalDirty = false;
    bool systemModalOpen = false;
    uint32_t visualPhase = 0;
    float masterAnim = 0.0f;
    std::unique_ptr<Icon> icons;
    std::function<void(Point, Size, Color)> icoCog, icoPlay, icoStop, icoAudio, icoTape, icoNote, icoTrash;

    void ensureIcons(Draw& d)
    {
        if (icons) return;
        icons = std::make_unique<Icon>(d);
        icoCog = icons->get("&icon::menu");
        icoPlay = icons->get("&icon::play::filled");
        icoStop = icons->get("&icon::stop::filled");
        icoAudio = icons->get("&icon::audio");
        icoTape = icons->get("&icon::tape");
        icoNote = icons->get("&icon::musicNote");
        icoTrash = icons->get("&icon::trash");
    }

    Point mousePos { -10000, -10000 };
    bool mouseInside = false;
    std::chrono::steady_clock::time_point chromeTextAt = std::chrono::steady_clock::now();

    DragKind dragKind = DragNone;
    int dragTrack = -1;
    int dragPot = -1;
    float dragStartY = 0.0f;
    float dragStartNorm = 0.0f;
    float dragStartValue = 0.0f;
    int dragFx = FxNone;

    // sidebar geometry
    Box cpuRect, masterRowRect, masterVolRect;
    Box trackRowRect[TRACK_COUNT], trackVolRect[TRACK_COUNT];
    Box trackMuteRect[TRACK_COUNT], trackSoloRect[TRACK_COUNT], trackCogRect[TRACK_COUNT];
    Box playBtnRect, bpmMinusRect, bpmBoxRect, bpmPlusRect;
    Box modalRect;

    // engine menu
    int engineMenuTrack = -1;
    Box engineMenuRect, engineMenuOpt[ENGINE_COUNT];

    // panel geometry
    Box cardRect[4];
    int hoverPot = -1;

    // sequencer state (page / selected step / lowest visible note)
    struct SeqState { int scroll = 0; int edit = -1; int base = 30; }; // scroll: first visible step
    SeqState seqState[TRACK_COUNT];
    Box seqGridRect, seqGridRectDraw, seqScrollRect;
    Box seqBtn16, seqBtn32, seqBtn64, seqPageBtn[2], seqHScrollRect, seqKickPadRect, seqKickLaneRect, seqKickWaveRect, seqClear, seqTrMinus, seqTrBox, seqTrPlus;
    Box stripRect[5];
    Box rackLabelRect[TribeRack::ROWS], rackVisPad[TribeRack::ROWS]; // TribeRack: row labels (grid) and live pads (visual)
    int rackPaintRow = -1;
    int seqRows = 4;
    float seqCellW = 10.0f;
    float seqCellH = 10.0f;
    uint32_t kickLaneHash = 0;
    bool seqPainting = false, seqPaintOn = false;
    int synthDragStep = -1, synthDragTrack = -1;
    bool synthDragLen = false, synthDragScroll = false, seqHScrollDrag = false, kickPitchDrag = false;

    // synth sequencer selection / clipboard / undo-redo
    struct SeqStepData { bool on; uint8_t note; float length; float velocity; bool accent; bool slide; };
    struct SeqSnapshot { SeqStepData steps[ZIC_SEQ_STEPS]; };
    bool seqSel[TRACK_COUNT][ZIC_SEQ_STEPS] = {};
    std::vector<SeqSnapshot> seqUndoHist[TRACK_COUNT], seqRedoHist[TRACK_COUNT];
    std::vector<std::pair<int, SeqStepData>> seqClipboard; // relative step -> note data
    bool seqMouseDown = false, seqMarquee = false;
    Point seqPressPos { 0, 0 }, seqMarqueeStart { 0, 0 }, seqMarqueeCur { 0, 0 };
    int seqPressStep = -1, seqPressNote = 0, seqPressCol = 0;
    bool seqPressShift = false;

    // press-and-drag on a selected step: single selection resizes length,
    // a multi-selection is moved as a block.
    int seqDragStep = -1;
    bool seqDragMulti = false, seqDragModeChosen = false, seqDragResizing = false;
    bool seqDragUndoPushed = false, seqPressNearRight = false;
    int seqDragDCol = 0, seqDragDNote = 0;
    SeqSnapshot seqDragBase;
    std::vector<int> seqDragSel;

    // master view
    Box masterPanelVolRect, masterPanelMeterRect;
    Box masterFxRect[5];

    // system monitor
    std::vector<float> coreCpuPct;
    std::vector<unsigned long long> prevCoreActive, prevCoreTotal;
    float sysCpuAvg = 0.0f;
    float procRamMb = 0.0f;
    std::chrono::steady_clock::time_point sysSampleAt = std::chrono::steady_clock::now();
    struct ThreadInfo { int tid = 0; std::string name; float cpu = 0.0f; int core = 0; };
    std::vector<ThreadInfo> threads;
    std::map<int, unsigned long long> prevThreadTicks;

    // ------------------------------------------------------------ primitives
    void fill(Draw& d, Box b, Color c) { if (b.w > 0 && b.h > 0) d.filledRect({ b.x, b.y }, { b.w, b.h }, { c }); }
    // Anti-aliased rounded rectangle covering [x, x+w) x [y, y+h). The library
    // primitives are aliased and their fill and outline disagree by a pixel, so
    // small boxes (buttons, chips) looked ragged. Coverage comes from the signed
    // distance to the rounded box; only the corner squares are done per pixel.
    static float rrSdf(const Box& b, int r, int px, int py)
    {
        float cx = b.w * 0.5f, cy = b.h * 0.5f;
        float qx = std::fabs(px + 0.5f - cx) - (cx - r);
        float qy = std::fabs(py + 0.5f - cy) - (cy - r);
        float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
        return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
    }
    void rrPixel(Draw& d, int x, int y, Color c, float cov)
    {
        if (cov <= 0.0f) return;
        c.a = (uint8_t)std::clamp((int)(c.a * std::min(cov, 1.0f) + 0.5f), 0, 255);
        d.pixel({ x, y }, c);
    }
    void rrSpan(Draw& d, int x0, int x1, int y, Color c) { if (x1 > x0) d.line({ x0, y }, { x1 - 1, y }, { c }); }

    void rrender(Draw& d, Box b, int r, Color c, int th, bool ring)
    {
        if (b.w <= 0 || b.h <= 0) return;
        r = std::clamp(r, 0, std::min(b.w, b.h) / 2);
        th = std::max(1, th);
        if (r == 0) {
            if (!ring) { for (int y = 0; y < b.h; ++y) rrSpan(d, b.x, b.x + b.w, b.y + y, c); return; }
            for (int y = 0; y < b.h; ++y) {
                if (y < th || y >= b.h - th) rrSpan(d, b.x, b.x + b.w, b.y + y, c);
                else { rrSpan(d, b.x, b.x + th, b.y + y, c); rrSpan(d, b.x + b.w - th, b.x + b.w, b.y + y, c); }
            }
            return;
        }
        int m = ring ? std::min(std::max(r, th), std::min(b.w, b.h) / 2) : r;
        auto cov = [&](int x, int y) {
            float sd = rrSdf(b, r, x, y);
            float o = std::clamp(0.5f - sd, 0.0f, 1.0f);
            if (!ring) return o;
            return o - std::clamp(0.5f - (sd + th), 0.0f, 1.0f);
        };
        for (int y = 0; y < b.h; ++y) {
            bool band = y < m || y >= b.h - m;
            if (!band) {
                if (!ring) { rrSpan(d, b.x, b.x + b.w, b.y + y, c); continue; }
                rrSpan(d, b.x, b.x + th, b.y + y, c);
                rrSpan(d, b.x + b.w - th, b.x + b.w, b.y + y, c);
                continue;
            }
            for (int x = 0; x < m; ++x) {
                rrPixel(d, b.x + x, b.y + y, c, cov(x, y));
                rrPixel(d, b.x + b.w - 1 - x, b.y + y, c, cov(b.w - 1 - x, y));
            }
            if (!ring || y < th || y >= b.h - th) rrSpan(d, b.x + m, b.x + b.w - m, b.y + y, c);
        }
    }
    void rfill(Draw& d, Box b, int r, Color c) { rrender(d, b, r, c, 1, false); }
    void stroke(Draw& d, Box b, Color c, int th = 1) { if (b.w > 0 && b.h > 0) d.rect({ b.x, b.y }, { b.w, b.h }, { c, th }); }
    void rstroke(Draw& d, Box b, int r, Color c, int th = 1) { rrender(d, b, r, c, th, true); }
    void hline(Draw& d, int x, int y, int w, Color c) { if (w > 0) d.line({ x, y }, { x + w, y }, { c }); }
    void vline(Draw& d, int x, int y, int h, Color c) { if (h > 0) d.line({ x, y }, { x, y + h }, { c }); }
    void vdash(Draw& d, int x, int y, int h, Color c, int on = 4, int off = 4)
    {
        for (int k = 0; k < h; k += on + off)
            vline(d, x, y + k, std::min(on, h - k), c);
    }

    // Bold is faked by one extra pixel of tracking and a 1px double strike.
    void text(Draw& d, std::string_view s, int x, int y, int size, Color c, bool center = false, bool bold = false, int maxW = 0)
    {
        if (s.empty()) return;
        DrawTextOptions o;
        o.color = c;
        o.maxWidth = maxW;
        o.fontSpacing = bold ? 2 : 1;
        std::string str(s);
        for (char& ch : str) if ((unsigned char)ch < 32 || (unsigned char)ch > 126) ch = ' ';
        if (center) {
            d.textCentered({ x, y }, str, (uint32_t)size, o);
            if (bold) d.textCentered({ x + 1, y }, str, (uint32_t)size, o);
        } else {
            d.text({ x, y }, str, (uint32_t)size, o);
            if (bold) d.text({ x + 1, y }, str, (uint32_t)size, o);
        }
    }

    // Shortens s with ".." so it fits maxW pixels instead of being cut mid-word.
    std::string fitText(std::string_view s, int size, int maxW)
    {
        std::string str(s);
        if (textW(str, size, false) <= maxW) return str;
        while (str.size() > 1 && textW(str + "..", size, false) > maxW) str.pop_back();
        return str + "..";
    }

    void textR(Draw& d, std::string_view s, int rightX, int y, int size, Color c, bool bold = false)
    {
        if (s.empty()) return;
        DrawTextOptions o;
        o.color = c;
        o.fontSpacing = bold ? 2 : 1;
        std::string str(s);
        for (char& ch : str) if ((unsigned char)ch < 32 || (unsigned char)ch > 126) ch = ' ';
        d.textRight({ rightX, y }, str, (uint32_t)size, o);
        if (bold) d.textRight({ rightX + 1, y }, str, (uint32_t)size, o);
    }

    int textW(std::string_view s, int size, bool bold = false) const
    {
        return (int)(s.size() * size * 0.62f) + (bold ? (int)s.size() : 0);
    }

    // degrees, 0 = up, clockwise (converted to the draw library's 0 = right)
    void knobArc(Draw& d, int cx, int cy, int r, float a0, float a1, Color c, int th)
    {
        d.arc({ cx, cy }, r, (int)std::lround(a0 - 90.0f), (int)std::lround(a1 - 90.0f), { c, th });
    }

    // one small waveform glyph (0 sine, 1 triangle, 2 square, 3 saw)
    void waveGlyph(Draw& d, int x, int y, int w, int h, int kind, Color c)
    {
        int py = y + h / 2;
        for (int i = 0; i < w; ++i) {
            float t = w > 1 ? i / (float)(w - 1) : 0.0f;
            float v = 0.0f;
            if (kind == 0) v = std::sin(t * 6.2831853f);
            else if (kind == 1) v = 1.0f - 4.0f * std::fabs(t - 0.5f);
            else if (kind == 2) v = t < 0.5f ? 1.0f : -1.0f;
            else v = t * 2.0f - 1.0f;
            int yy = y + h / 2 - (int)(v * (h / 2 - 1));
            if (i) d.line({ x + i - 1, py }, { x + i, yy }, { c });
            py = yy;
        }
    }

    void drawKnob(Draw& d, int cx, int cy, int r, float n, float defNorm, Color accent, bool centered,
        const char* label, const char* value, bool hover, int detents = 0)
    {
        Color ring = hover ? Theme::text : Theme::track;
        d.filledCircle({ cx, cy }, r + 6, { Theme::card });
        knobArc(d, cx, cy, r, -135.0f, 135.0f, ring, 4);

        if (detents > 1) {
            // one dot per detent, the current one highlighted
            int cur = (int)std::lround(std::clamp(n, 0.0f, 1.0f) * (detents - 1));
            for (int s = 0; s < detents; ++s) {
                float a = (-135.0f + 270.0f * (float)s / (float)(detents - 1)) * 3.14159265f / 180.0f;
                int tx = cx + (int)std::lround(std::sin(a) * (r + 7));
                int ty = cy - (int)std::lround(std::cos(a) * (r + 7));
                bool on = s == cur;
                d.filledCircle({ tx, ty }, on ? 2 : 1, { on ? accent : alphaC(Theme::faint, 190) });
            }
        } else if (defNorm >= 0.0f) {
            // default / sweet-spot tick
            float a = (-135.0f + 270.0f * std::clamp(defNorm, 0.0f, 1.0f)) * 3.14159265f / 180.0f;
            int tx = cx + (int)std::lround(std::sin(a) * (r + 7));
            int ty = cy - (int)std::lround(std::cos(a) * (r + 7));
            d.filledCircle({ tx, ty }, 2, { hover ? alphaC(Theme::text, 200) : alphaC(Theme::faint, 190) });
        }

        float from = centered ? 0.0f : -135.0f;
        float to = -135.0f + 270.0f * std::clamp(n, 0.0f, 1.0f);
        if (centered) {
            float a0 = std::min(0.0f, to), a1 = std::max(0.0f, to);
            if (a1 - a0 > 0.5f) {
                knobArc(d, cx, cy, r, a0, a1, alphaC(accent, hover ? 70 : 32), hover ? 12 : 9);
                knobArc(d, cx, cy, r, a0, a1, accent, 5);
            }
        } else if (to - from > 0.5f) {
            knobArc(d, cx, cy, r, from, to, alphaC(accent, hover ? 70 : 32), hover ? 12 : 9);
            knobArc(d, cx, cy, r, from, to, accent, 5);
        }
        d.filledCircle({ cx, cy }, (int)(r * 0.72f), { hover ? Theme::track : Theme::cardLine });
        d.filledCircle({ cx, cy }, (int)(r * 0.66f), { Theme::cap });
        float a = to * 3.14159265f / 180.0f;
        int ix0 = cx + (int)(std::sin(a) * r * 0.28f);
        int iy0 = cy - (int)(std::cos(a) * r * 0.28f);
        int ix1 = cx + (int)(std::sin(a) * r * 0.60f);
        int iy1 = cy - (int)(std::cos(a) * r * 0.60f);
        d.line({ ix0, iy0 }, { ix1, iy1 }, { Theme::text, 2 });
        d.filledCircle({ ix1, iy1 }, hover ? 3 : 2, { hover ? accent : Theme::text });
        int labelSize = r >= 20 ? 12 : 8;
        if (label && label[0]) text(d, label, cx, cy + r + 6, labelSize, hover ? Theme::text : Color { 176, 181, 196, 255 }, true);
        if (value && value[0] && r >= 15) text(d, value, cx, cy + r + (labelSize == 12 ? 22 : 18), 8, hover ? accent : Theme::muted, true);
    }

    static void noteName(int n, char* buf, size_t size)
    {
        static const char* names[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
        snprintf(buf, size, "%s%d", names[((n % 12) + 12) % 12], n / 12 - 1);
    }

    // ------------------------------------------------------------ panel model
    static const char* potLabel(Track& tr, int pot)
    {
        if (tr.type == ENGINE_KICK) return tr.kickPanel->param(pot).label;
        if (tr.type == ENGINE_ACID) return tr.acidPanel->param(pot).label;
        if (tr.type == ENGINE_RACK) return tr.rackPanel->param(pot).label;
        return tr.fm4Panel->param(pot).label;
    }

    static float potDefaultNorm(Track& tr, int pot)
    {
        if (tr.type == ENGINE_KICK) return tr.kickPanel->defaultNorm(pot);
        if (tr.type == ENGINE_ACID) return tr.acidPanel->defaultNorm(pot);
        if (tr.type == ENGINE_RACK) return tr.rackPanel->defaultNorm(pot);
        return tr.fm4Panel->defaultNorm(pot);
    }

    static float potNorm(Track& tr, int pot)
    {
        if (tr.type == ENGINE_KICK) return tr.kickPanel->norm(pot);
        if (tr.type == ENGINE_ACID) return tr.acidPanel->norm(pot);
        if (tr.type == ENGINE_RACK) return tr.rackPanel->norm(pot);
        return tr.fm4Panel->norm(pot);
    }

    static bool potCentered(Track& tr, int pot)
    {
        if (tr.type == ENGINE_KICK) return tr.kickPanel->isCentered(pot);
        if (tr.type == ENGINE_ACID) return tr.acidPanel->isCentered(pot);
        if (tr.type == ENGINE_RACK) return tr.rackPanel->isCentered(pot);
        return tr.fm4Panel->isCentered(pot);
    }

    static Param& potParam(Track& tr, int pot)
    {
        if (tr.type == ENGINE_KICK) return tr.kickPanel->param(pot);
        if (tr.type == ENGINE_ACID) return tr.acidPanel->param(pot);
        if (tr.type == ENGINE_RACK) return tr.rackPanel->param(pot);
        return tr.fm4Panel->param(pot);
    }

    static bool potIsDetent(Track& tr, int pot)
    {
        if (tr.type == ENGINE_KICK) return tr.kickPanel->isDetent(pot);
        if (tr.type == ENGINE_ACID) return tr.acidPanel->isDetent(pot);
        if (tr.type == ENGINE_RACK) return tr.rackPanel->isDetent(pot);
        return tr.fm4Panel->isDetent(pot);
    }

    // number of detents, or 0 for a continuous pot
    static int potDetentCount(Track& tr, int pot)
    {
        if (!potIsDetent(tr, pot)) return 0;
        const Param& p = potParam(tr, pot);
        return (int)std::lround((p.max - p.min) / p.step) + 1;
    }

    static void potValue(Track& tr, int pot, char* buf, size_t n)
    {
        if (tr.type == ENGINE_KICK) tr.kickPanel->formatValue(pot, buf, n);
        else if (tr.type == ENGINE_ACID) tr.acidPanel->formatValue(pot, buf, n);
        else if (tr.type == ENGINE_RACK) tr.rackPanel->formatValue(pot, buf, n);
        else tr.fm4Panel->formatValue(pot, buf, n);
    }

    static float potRaw(Track& tr, int pot)
    {
        if (tr.type == ENGINE_KICK) return tr.kickPanel->param(pot).value;
        if (tr.type == ENGINE_ACID) return tr.acidPanel->param(pot).value;
        if (tr.type == ENGINE_RACK) return tr.rackPanel->param(pot).value;
        return tr.fm4Panel->param(pot).value;
    }

    void setPanelNorm(Track& tr, int pot, float n)
    {
        std::lock_guard<std::mutex> lock(audioMutex);
        if (tr.type == ENGINE_KICK) tr.kickPanel->set(pot, n);
        else if (tr.type == ENGINE_ACID) tr.acidPanel->set(pot, n);
        else if (tr.type == ENGINE_RACK) tr.rackPanel->set(pot, n);
        else tr.fm4Panel->set(pot, n);
    }

    void setPanelValue(Track& tr, int pot, float v)
    {
        std::lock_guard<std::mutex> lock(audioMutex);
        if (tr.type == ENGINE_KICK) tr.kickPanel->setValue(pot, v);
        else if (tr.type == ENGINE_ACID) tr.acidPanel->setValue(pot, v);
        else if (tr.type == ENGINE_RACK) tr.rackPanel->setValue(pot, v);
        else tr.fm4Panel->setValue(pot, v);
    }

    void resetPanelPot(Track& tr, int pot)
    {
        std::lock_guard<std::mutex> lock(audioMutex);
        if (tr.type == ENGINE_KICK) tr.kickPanel->reset(pot);
        else if (tr.type == ENGINE_ACID) tr.acidPanel->reset(pot);
        else if (tr.type == ENGINE_RACK) tr.rackPanel->reset(pot);
        else tr.fm4Panel->reset(pot);
    }

    // ------------------------------------------------------------ card geometry
    Box zoneCard(int p) const
    {
        Box a = layout.cards;
        if (layout.wide) {
            if (a.w < 900) { // fold to 2x2 when the cards get too narrow
                int cw = (a.w - 12) / 2;
                int ch = (a.h - 12) / 2;
                return { a.x + (p % 2) * (cw + 12), a.y + (p / 2) * (ch + 12), cw, ch };
            }
            int gap = 12;
            int cw = (a.w - gap * 3) / 4;
            return { a.x + p * (cw + gap), a.y, cw, a.h };
        }
        int gap = 12;
        int cw = (a.w - gap) / 2;
        int ch = (a.h - gap) / 2;
        return { a.x + (p % 2) * (cw + gap), a.y + (p / 2) * (ch + gap), cw, ch };
    }

    int cardHeaderH(int p) const
    {
        Box r = zoneCard(p);
        return std::clamp((int)(r.h * 0.13f), 40, 58);
    }

    // Kick page 1 is presented as two stacked cards: BODY above, FILTER below.
    // Each card gets its own header and a single row of four knobs.
    struct SplitPage {
        Box body, filter;
        int bodyHead, filterHead;
    };

    SplitPage kickSplitCards(Box slot) const
    {
        int gap = 12;
        int bodyH = (slot.h - gap) / 2;
        Box body { slot.x, slot.y, slot.w, bodyH };
        Box filter { slot.x, slot.y + bodyH + gap, slot.w, slot.h - bodyH - gap };
        int bodyHead = std::clamp((int)(body.h * 0.22f), 30, 42);
        int filterHead = std::clamp((int)(filter.h * 0.24f), 34, 44);
        return { body, filter, bodyHead, filterHead };
    }

    Box potCell(int pot) const
    {
        const Track& tr = *tracks[selectedTrack.load()];
        const EngineDef& e = engineDef(tr.type);
        int p = pageOfPot(e, pot);
        int s = slotOfPot(e, pot);
        Box r = zoneCard(p);
        if (tr.type == ENGINE_KICK && p == 1) {
            SplitPage ks = kickSplitCards(r);
            if (pot < 12) {
                int cw = ks.body.w / 4;
                return { ks.body.x + (pot - 8) * cw, ks.body.y + ks.bodyHead, cw, ks.body.h - ks.bodyHead };
            }
            int cw = ks.filter.w / 4;
            return { ks.filter.x + (pot - 12) * cw, ks.filter.y + ks.filterHead, cw, ks.filter.h - ks.filterHead };
        }
        int head = cardHeaderH(p);
        int cw = r.w / 4;
        int rh = (r.h - head) / 2;
        return { r.x + (s % 4) * cw, r.y + head + (s / 4) * rh, cw, rh };
    }

    int knobR(const Box& cell) const
    {
        return std::clamp((int)(std::min(cell.w * 0.24f, cell.h * 0.30f)), 12, 44);
    }

    int knobCenterY(const Box& c, int rad) const
    {
        int blockH = 2 * rad + (rad >= 20 ? 32 : 26);
        int top = c.y + std::max(2, (c.h - blockH) / 2);
        return top + rad;
    }

    int knobAt(Point p) const
    {
        Track& tr = *tracks[selectedTrack.load()];
        const EngineDef& e = engineDef(tr.type);
        for (int i = 0; i < 32; ++i) {
            Box c = potCell(i);
            int r = knobR(c);
            int cx = c.x + c.w / 2;
            int cy = knobCenterY(c, r);
            int dx = p.x - cx, dy = p.y - cy;
            if (dx * dx + dy * dy <= (r + 12) * (r + 12)) return i;
        }
        (void)e;
        return -1;
    }

    void drawCards(Draw& d)
    {
        Track& tr = *tracks[selectedTrack.load()];
        const EngineDef& e = engineDef(tr.type);
        fill(d, layout.cards, Theme::panelBg);
        hoverPot = mouseInside ? knobAt(mousePos) : -1;

        if (layout.wide && layout.cards.w >= 900) {
            for (int p = 0; p < 3; ++p) {
                Box a = zoneCard(p), b = zoneCard(p + 1);
                int gx = (a.x + a.w + b.x) / 2;
                int gy = a.y + a.h / 2;
                d.filledPolygon(std::vector<Point> { { gx - 4, gy - 6 }, { gx + 5, gy }, { gx - 4, gy + 6 } },
                    { alphaC(Theme::muted, 90) });
            }
        }
        for (int p = 0; p < 4; ++p) {
            Box r = zoneCard(p);
            cardRect[p] = r;
            const PageDef& pg = e.pages[p];
            Color acc = e.accents[pg.accent];
            bool kickSplit = (tr.type == ENGINE_KICK && p == 1);
            SplitPage ks {};
            if (kickSplit) ks = kickSplitCards(r);

            auto splitHeader = [&](Box cr, int head, const char* title, const char* subtitle,
                                   Color cacc, bool preview) {
                rfill(d, cr, 12, Theme::card);
                rstroke(d, cr, 12, mixC(Theme::cardLine, cacc, 0.20f));
                rfill(d, { cr.x + 14, cr.y, cr.w - 28, 3 }, 2, alphaC(cacc, 200));
                int pvw = preview ? std::min(200, (int)(cr.w * 0.40f)) : 0;
                Box pv { cr.x + cr.w - pvw - 12, cr.y + 5, pvw, head - 10 };
                int titleX = cr.x + 14;
                int subX = titleX + textW(title, 12, true) + 10;
                int subMax = (preview ? pv.x - subX - 8 : cr.x + cr.w - subX - 12);
                text(d, title, titleX, cr.y + 12, 12, cacc, false, true);
                if (subMax > 20) text(d, fitText(subtitle, 8, subMax), subX, cr.y + 14, 8, Theme::muted);
                if (preview && pv.w > 60 && pv.h > 12) drawPreview(d, tr, p, pv, cacc);
            };

            int head = cardHeaderH(p);
            if (kickSplit) {
                splitHeader(ks.body, ks.bodyHead, "BODY", "phase, timbre", Theme::amber, false);
                splitHeader(ks.filter, ks.filterHead, "FILTER", "LP < > HP, 24 dB", Theme::cyan, true);
            } else {
                rfill(d, r, 12, Theme::card);
                rstroke(d, r, 12, mixC(Theme::cardLine, acc, 0.20f));
                rfill(d, { r.x + 14, r.y, r.w - 28, 3 }, 2, alphaC(acc, 200));

                int pvw = std::min(260, (int)(r.w * 0.44f));
                Box pv { r.x + r.w - pvw - 12, r.y + 7, pvw, head - 14 };
                int titleMax = std::max(40, pv.x - (r.x + 16) - 8);
                text(d, pg.name, r.x + 16, r.y + 12, 12, acc, false, true, titleMax);
                text(d, fitText(pg.subtitle, 8, titleMax), r.x + 16, r.y + 28, 8, Theme::muted);
                if (pv.w > 60 && pv.h > 16) drawPreview(d, tr, p, pv, acc);
            }

            // Minimal sub-section marks: floating labels and dotted dividers.
            int midY = r.y + r.h / 2 + std::max(6, head / 5);
            if (!kickSplit) {
                for (int sx = r.x + 14; sx < r.x + r.w - 14; sx += 4)
                    fill(d, { sx, midY, 2, 1 }, alphaC(Theme::faint, 170));
            }
            for (int g = 0; g < e.groupCount; ++g) {
                int first = e.gFirst(g);
                if (pageOfPot(e, first) != p) continue;
                int s = slotOfPot(e, first);
                int cnt = std::min(e.gCount(g), 4 - (s % 4));
                Box c0 = potCell(first);
                Color gacc = acc;
                if (kickSplit) gacc = (first < 12) ? Theme::amber : Theme::cyan;
                text(d, e.gName(g), c0.x + 8, c0.y + 6, 8, alphaC(gacc, 220), false, true);
                if ((s % 4) + cnt < 4) {
                    int sx = c0.x + cnt * c0.w;
                    int y0 = c0.y + 4;
                    int y1 = c0.y + c0.h - 4;
                    if (!kickSplit) {
                        if (s < 4) y1 = midY - 2;
                        else y0 = midY + 2;
                    }
                    for (int yy = y0; yy < y1; yy += 4)
                        fill(d, { sx, yy, 1, 2 }, alphaC(Theme::faint, 170));
                }
            }

            for (int s = 0; s < 8; ++s) {
                int pot = pg.pots[s];
                Box c = potCell(pot);
                int rad = knobR(c);
                int cx = c.x + c.w / 2;
                int cy = knobCenterY(c, rad);
                char val[32] = { 0 };
                potValue(tr, pot, val, sizeof(val));
                bool hot = (hoverPot == pot);
                Color kacc = acc;
                if (kickSplit) kacc = (pot < 12) ? Theme::amber : Theme::cyan;
                drawKnob(d, cx, cy, rad, potNorm(tr, pot), potDefaultNorm(tr, pot), kacc, potCentered(tr, pot),
                    potLabel(tr, pot), val, hot, potDetentCount(tr, pot));
                // Fm4 LFO shape: one small waveform symbol per detent, around the knob.
                if (tr.type == ENGINE_FM4 && pot == 26) {
                    const auto& p = tr.fm4Panel->param(pot);
                    int count = std::max(2, (int)std::lround((p.max - p.min) / p.step) + 1);
                    int cur = (int)std::lround((p.value - p.min) / p.step);
                    for (int s = 0; s < count; ++s) {
                        float a = (-135.0f + 270.0f * (float)s / (float)(count - 1)) * 3.14159265f / 180.0f;
                        int off = rad + 14;
                        int ix = cx + (int)std::lround(std::sin(a) * off);
                        int iy = cy - (int)std::lround(std::cos(a) * off);
                        int kind = (s == 0) ? 0 : (s == 1) ? 1 : (s == 2) ? 3 : 2; // sine, tri, saw, square
                        waveGlyph(d, ix - 5, iy - 3, 11, 7, kind,
                            (s == cur) ? acc : alphaC(Theme::muted, 150));
                    }
                }
            }
        }
    }

    // Preview curve in a card header. Driven by the live parameter values so
    // it reacts while a knob is turned.
    void drawPreview(Draw& d, Track& tr, int page, Box r, Color acc)
    {
        fill(d, r, alphaC(Theme::bg, 170));
        hline(d, r.x, r.y + r.h - 3, r.w, alphaC(Theme::text, 14));
        for (int k = 1; k < 3; ++k) {
            int x = r.x + r.w * k / 3;
            vline(d, x, r.y, r.h - 3, alphaC(Theme::text, 9));
        }
        int n = std::clamp(r.w, 8, 260);
        float base = r.y + r.h * 0.78f;
        float amp = r.h * 0.60f;

        // Unipolar curves (envelopes, filters) sit near the bottom with a soft
        // fill; bipolar ones (waveforms) are centred on a zero line.
        auto plot = [&](auto fn, Color c, bool bipolar = false) {
            float b0 = bipolar ? r.y + (r.h - 3) * 0.5f : base;
            float a0 = bipolar ? (r.h - 3) * 0.42f : amp;
            if (bipolar) hline(d, r.x, (int)b0, r.w, alphaC(Theme::text, 26));
            int py = (int)b0;
            for (int i = 0; i < n; ++i) {
                float t = n > 1 ? i / (float)(n - 1) : 0.0f;
                float v = std::clamp(fn(t), -1.0f, 1.0f);
                int y = (int)(b0 - v * a0);
                if (!bipolar && y < (int)b0) d.line({ r.x + i, (int)b0 }, { r.x + i, y }, { alphaC(c, 20) });
                if (i) d.line({ r.x + i - 1, py }, { r.x + i, y }, { c });
                py = y;
            }
        };
        auto P = [&](int pot) { return potNorm(tr, pot); };

        if (tr.type == ENGINE_KICK) {
            if (page == 0) {
                float decay = 0.10f + P(0) * 0.9f;
                float wave = P(5), drop = P(2);
                plot([=](float t) {
                    float env = std::exp(-t / decay * 2.6f);
                    float ph = t * 6.2831853f * (2.0f + wave * 4.0f) * 2.0f;
                    float s = std::sin(ph);
                    if (wave > 0.55f) s = std::tanh(s * 2.0f);
                    return env * s * (0.7f + 0.3f * drop);
                }, acc, true);
            } else if (page == 1) {
                float cut = P(12) * 2 - 1, reso = P(13);
                plot([=](float t) {
                    float x = t * 6.0f - 3.0f;
                    float f = 1.0f / (1.0f + std::exp((x - cut * 2.4f) * 4.0f));
                    float peak = reso * std::exp(-(x - cut * 2.4f) * (x - cut * 2.4f) * 5.0f);
                    return f + peak * 0.8f;
                }, acc);
            } else if (page == 2) {
                // transfer curve in -> out, centred, with the live operating point
                float drive = 1.0f + P(16) * 7.0f;
                float wrap = P(17);
                float cy = r.y + (r.h - 3) * 0.5f, ay = (r.h - 3) * 0.42f;
                hline(d, r.x, (int)cy, r.w, alphaC(Theme::text, 30));
                vline(d, r.x + r.w / 2, r.y, r.h - 3, alphaC(Theme::text, 30));
                auto tf = [&](float x) {
                    float y = std::tanh(x * drive) / std::tanh(drive);
                    if (wrap > 0.001f) { // wrap folds the signal back on itself
                        float f = std::sin(y * (1.0f + wrap * 2.0f) * 1.5707963f);
                        y = y + (f - y) * std::min(1.0f, wrap * 1.5f);
                    }
                    return std::clamp(y, -1.0f, 1.0f);
                };
                int py = 0;
                for (int i = 0; i < n; ++i) {
                    float x = n > 1 ? i / (float)(n - 1) * 2.0f - 1.0f : 0.0f;
                    int y = (int)(cy - tf(x) * ay);
                    if (i) d.line({ r.x + i - 1, py }, { r.x + i, y }, { acc });
                    py = y;
                }
                float lp = std::clamp(tr.kick->livePre, -1.0f, 1.0f);
                d.filledCircle({ r.x + (int)((lp * 0.5f + 0.5f) * (r.w - 1)), (int)(cy - tf(lp) * ay) }, 2, { Theme::text });
            } else {
                float click = P(28);
                plot([=](float t) { return std::exp(-t * (14.0f - click * 8.0f)) + 0.25f * std::sin(t * 50.0f) * click; }, acc);
            }
        } else if (tr.type == ENGINE_ACID) {
            if (page == 0) {
                float wave = P(2);
                plot([=](float t) {
                    float ph = t * 6.2831853f * 2.0f;
                    float s = std::sin(ph);
                    if (wave > 0.33f) s = (2.0f / 3.14159f) * std::asin(std::sin(ph));
                    if (wave > 0.66f) s = std::tanh(s * 3.0f);
                    return s;
                }, acc, true);
            } else if (page == 1) {
                float dcy = 0.15f + P(16) * 0.85f;
                plot([=](float t) { return std::exp(-t / dcy * 2.5f) * (0.6f + 0.4f * P(20)); }, acc);
            } else if (page == 2) {
                float cut = P(8) * 2 - 1, reso = P(9);
                plot([=](float t) {
                    float x = t * 6.0f - 3.0f;
                    float f = 1.0f / (1.0f + std::exp((x - cut * 2.4f) * 4.0f));
                    float peak = reso * std::exp(-(x - cut * 2.4f) * (x - cut * 2.4f) * 5.0f);
                    return f + peak * 0.8f;
                }, acc);
            } else {
                float time = 0.12f + P(26) * 0.4f, fb = P(27), lvl = P(28);
                plot([=](float t) {
                    float v = 0;
                    for (int k = 0; k < 4; ++k) {
                        float d = t - k * time;
                        if (d > 0) v += std::exp(-d * 9.0f) * std::pow(fb, k) * (k % 2 ? -1 : 1);
                    }
                    return v * (0.4f + 0.6f * lvl);
                }, acc, true);
            }
        } else if (tr.type == ENGINE_RACK) {
            // the two decays of the page's two drums, drawn over each other
            static const int dec1[4] = { 3, 13, 17, 25 }, dec2[4] = { 7, 14, 21, 29 };
            float d1 = 0.10f + P(dec1[page]) * 0.9f, d2 = 0.10f + P(dec2[page]) * 0.9f;
            plot([=](float t) { return std::exp(-t / d1 * 2.5f); }, acc);
            plot([=](float t) { return std::exp(-t / d2 * 2.5f) * 0.8f; }, alphaC(acc, 130));
        } else {
            if (page == 0) {
                // the actual timbre at the current settings (a few cycles of note 60)
                tr.refreshFm4Preview();
                float cy = r.y + (r.h - 3) * 0.5f, ay = (r.h - 3) * 0.44f;
                hline(d, r.x, (int)cy, r.w, alphaC(Theme::text, 26));
                int py = (int)cy;
                for (int i = 0; i < n; ++i) {
                    int k = (int)((long long)i * (Track::FM_PREV_N - 1) / std::max(1, n - 1));
                    int y = (int)(cy - std::clamp(tr.fmPrev[k], -1.0f, 1.0f) * ay);
                    if (i) d.line({ r.x + i - 1, py }, { r.x + i, y }, { acc });
                    py = y;
                }
            } else if (page == 1) {
                float dcy = 0.15f + P(17) * 0.85f;
                plot([=](float t) { return std::exp(-t / dcy * 2.5f) * (0.55f + 0.45f * P(18)); }, acc);
            } else if (page == 2) {
                float dec = 0.15f + P(10) * 0.85f;
                plot([=](float t) { return std::exp(-t / dec * 2.5f) * (0.6f + 0.4f * P(14)); }, acc);
            } else {
                float cut = P(20) * 2 - 1;
                plot([=](float t) {
                    float x = t * 6.0f - 3.0f;
                    return 1.0f / (1.0f + std::exp((x - cut * 2.4f) * 4.0f));
                }, acc);
            }
        }
    }

    // ------------------------------------------------------------ live visual
    void drawTapeWave(Draw& d, Track& tr, Box r, Color c)
    {
        if (r.w <= 4 || r.h <= 4) return;
        hline(d, r.x, r.y + r.h / 2, r.w, alphaC(Theme::faint, 60));
        int cols = r.w;
        float mid = r.y + r.h * 0.55f;
        float amp = std::max(4.0f, r.h * 0.38f);
        for (int i = 0; i < cols; ++i) {
            int a = (int)((long long)i * TAPE_BUCKETS / cols);
            int z = (int)((long long)(i + 1) * TAPE_BUCKETS / cols);
            if (z <= a) z = a + 1;
            float lo = 0.0f, hi = 0.0f;
            for (int k = a; k < z; ++k) {
                int q = (tr.tapeWrite + k) % TAPE_BUCKETS;
                lo = std::min(lo, tr.tapeLo[q]);
                hi = std::max(hi, tr.tapeHi[q]);
            }
            int y0 = (int)(mid - std::clamp(hi, -1.5f, 1.5f) * amp);
            int y1 = (int)(mid - std::clamp(lo, -1.5f, 1.5f) * amp);
            if (y0 == y1) y1 = y0 + 1;
            d.line({ r.x + i, y0 }, { r.x + i, y1 }, { alphaC(c, 190) });
        }
    }

    void drawRingWave(Draw& d, Track& tr, Box r, Color c)
    {
        const float* ring = nullptr;
        int len = 0, pos = 0;
        if (tr.type == ENGINE_KICK) { ring = tr.kickCap.ring; len = kick_ui::Capture::RING; pos = tr.kickCap.ringPos; }
        else if (tr.type == ENGINE_ACID) { ring = tr.acidCap.ring; len = acid_ui::AcidCapture::RING; pos = tr.acidCap.ringPos; }
        else if (tr.type == ENGINE_RACK) { ring = tr.rackCap.ring; len = fm4_ui::Fm4Capture::RING; pos = tr.rackCap.ringPos; }
        else { ring = tr.fm4Cap.ring; len = fm4_ui::Fm4Capture::RING; pos = tr.fm4Cap.ringPos; }
        if (!ring || r.w <= 4) return;
        hline(d, r.x, r.y + r.h / 2, r.w, alphaC(Theme::faint, 60));
        int win = std::min(len, 700);
        float mid = r.y + r.h / 2;
        float amp = r.h * 0.42f;
        int py = (int)mid;
        for (int i = 0; i < r.w; ++i) {
            int s = (int)((long long)i * win / r.w);
            int q = (pos - win + s + len * 2) % len;
            int y = (int)(mid - std::clamp(ring[q], -1.2f, 1.2f) * amp);
            if (i) d.line({ r.x + i - 1, py }, { r.x + i, y }, { alphaC(c, 190) });
            py = y;
        }
    }

    // log-spaced spectrum of the most recent samples (table computed once)
    void drawSpectrum(Draw& d, Box r, Track& tr, Color c)
    {
        constexpr int BINS = 26, WIN = 256;
        static float tbl[BINS][WIN][2];
        static bool init = false;
        if (!init) {
            init = true;
            for (int b = 0; b < BINS; ++b) {
                float f = 60.0f * std::pow(12000.0f / 60.0f, b / (float)(BINS - 1));
                for (int i = 0; i < WIN; ++i) {
                    float a = 6.2831853f * f * i / (float)SAMPLE_RATE;
                    tbl[b][i][0] = std::cos(a);
                    tbl[b][i][1] = std::sin(a);
                }
            }
        }
        const float* ring = nullptr;
        int len = 0, pos = 0;
        if (tr.type == ENGINE_KICK) { ring = tr.kickCap.ring; len = kick_ui::Capture::RING; pos = tr.kickCap.ringPos; }
        else if (tr.type == ENGINE_ACID) { ring = tr.acidCap.ring; len = acid_ui::AcidCapture::RING; pos = tr.acidCap.ringPos; }
        else if (tr.type == ENGINE_RACK) { ring = tr.rackCap.ring; len = fm4_ui::Fm4Capture::RING; pos = tr.rackCap.ringPos; }
        else { ring = tr.fm4Cap.ring; len = fm4_ui::Fm4Capture::RING; pos = tr.fm4Cap.ringPos; }
        if (!ring) return;
        float mag[BINS];
        float mx = 0.0001f;
        for (int b = 0; b < BINS; ++b) {
            double re = 0, im = 0;
            for (int i = 0; i < WIN; ++i) {
                int q = (pos - WIN + i + len * 2) % len;
                float w = 0.5f - 0.5f * std::cos(6.2831853f * i / (WIN - 1));
                float v = ring[q] * w;
                re += v * tbl[b][i][0];
                im += v * tbl[b][i][1];
            }
            mag[b] = (float)std::sqrt(re * re + im * im) / WIN;
            mx = std::max(mx, mag[b]);
        }
        int bw = std::max(2, r.w / BINS - 1);
        for (int b = 0; b < BINS; ++b) {
            float lvl = std::clamp(std::sqrt(mag[b] / mx), 0.0f, 1.0f);
            int h = (int)(lvl * (r.h - 4));
            int x = r.x + b * (r.w / BINS);
            fill(d, { x, r.y + r.h - h, bw, h }, alphaC(c, 70 + (int)(150 * lvl)));
        }
    }

    // The selected Fm4 algorithm, read from the engine's own routing table:
    // modulators on the left, flowing right towards the carriers. Operator
    // levels drive the glow, and dots travel along the links while it sounds.
    // `compact` is the small icon used in a card header (no text, no motion).
    void drawFmAlgorithm(Draw& d, Track& tr, Box r, bool compact = false)
    {
        constexpr int OPS = Fm4::OPS;
        static const char* names[OPS] = { "C", "A", "B1", "B2" };
        const Color cols[OPS] = { Theme::cyan, Theme::violet, Theme::amber, Theme::red };

        int alg = std::clamp((int)std::lround(tr.fm4->alg.value), 0, 7);
        const uint8_t* mods = Fm4::ALG_MOD[alg];

        Box a = r;
        if (!compact) {
            char buf[24];
            snprintf(buf, sizeof(buf), "ALGORITHM %d / 8", alg + 1);
            text(d, buf, r.x + 4, r.y + 2, 8, Theme::muted, false, true);
            a = { r.x, r.y + 14, r.w, r.h - 14 };
        }
        if (a.w < 30 || a.h < 20) return;

        int depth[OPS] = {};
        for (int pass = 0; pass < OPS; ++pass)
            for (int j = 0; j < OPS; ++j)
                for (int k = 0; k < OPS; ++k)
                    if (mods[j] & (1 << k)) depth[j] = std::max(depth[j], depth[k] + 1);
        int maxDepth = 0;
        for (int j = 0; j < OPS; ++j) maxDepth = std::max(maxDepth, depth[j]);

        // Layout: one column per modulation depth, at most two operators per
        // column (a third one starts a new column), so circles never overlap.
        int col[OPS], row[OPS], rowsInCol[2 * OPS] = {};
        int nextCol = 0;
        for (int dpt = 0; dpt <= maxDepth; ++dpt) {
            int n = 0;
            for (int j = 0; j < OPS; ++j) {
                if (depth[j] != dpt) continue;
                col[j] = nextCol + n / 2;
                row[j] = n % 2;
                rowsInCol[col[j]]++;
                ++n;
            }
            nextCol += std::max(1, (n + 1) / 2);
        }
        int cols_n = std::max(1, nextCol);

        const int rad = compact ? std::clamp(a.h / 6, 4, 6) : std::clamp(a.h / 5, 9, 13);
        int colW = std::min(a.w / cols_n, compact ? 40 : 76);
        int x0 = a.x + (a.w - colW * cols_n) / 2 + colW / 2;
        Point pos[OPS];
        for (int j = 0; j < OPS; ++j) {
            int n = rowsInCol[col[j]];
            pos[j] = { x0 + col[j] * colW, a.y + a.h * (row[j] + 1) / (n + 1) - (compact ? 0 : 4) };
        }

        bool live = !compact && (tr.activeSamples > 0 || transportPlaying.load());
        double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        auto lvlOf = [&](int op) { return live ? std::clamp(tr.fm4->liveOp[op] * 1.5f, 0.0f, 1.0f) : 0.0f; };

        int edgeIdx = 0;
        for (int j = 0; j < OPS; ++j) {
            for (int k = 0; k < OPS; ++k) {
                if (!(mods[j] & (1 << k))) continue;
                float dx = (float)(pos[j].x - pos[k].x), dy = (float)(pos[j].y - pos[k].y);
                float len = std::max(1.0f, std::sqrt(dx * dx + dy * dy));
                float ux = dx / len, uy = dy / len;
                Point p0 { pos[k].x + (int)(ux * (rad + 1)), pos[k].y + (int)(uy * (rad + 1)) };
                Point p1 { pos[j].x - (int)(ux * (rad + 2)), pos[j].y - (int)(uy * (rad + 2)) };
                d.line(p0, p1, { alphaC(cols[k], 70 + (int)(120 * lvlOf(k))) });
                float ah = compact ? 3.0f : 6.0f, aw = compact ? 2.0f : 3.5f;
                float nx = -uy, ny = ux;
                d.line(p1, { p1.x - (int)(ux * ah + nx * aw), p1.y - (int)(uy * ah + ny * aw) }, { alphaC(cols[k], 200) });
                d.line(p1, { p1.x - (int)(ux * ah - nx * aw), p1.y - (int)(uy * ah - ny * aw) }, { alphaC(cols[k], 200) });
                if (live) {
                    float t = (float)std::fmod(now * 0.9 + edgeIdx * 0.27, 1.0);
                    d.filledCircle({ p0.x + (int)((p1.x - p0.x) * t), p0.y + (int)((p1.y - p0.y) * t) }, 2, { alphaC(Theme::text, 200) });
                }
                ++edgeIdx;
            }
        }

        for (int j = 0; j < OPS; ++j) {
            float lv = lvlOf(j);
            if (lv > 0.04f) d.filledCircle(pos[j], rad + 3, { alphaC(cols[j], 20 + (int)(140 * lv)) });
            d.filledCircle(pos[j], rad, { alphaC(cols[j], 215) });
            if (compact) continue;
            text(d, names[j], pos[j].x, pos[j].y - 4, 8, Theme::bg, true, true);
            std::string tag;
            if (Fm4::ALG_X[alg] & (1 << j)) tag += "X";
            if (Fm4::ALG_Y[alg] & (1 << j)) tag += tag.empty() ? "Y" : "+Y";
            if (!tag.empty()) text(d, ">" + tag, pos[j].x + rad + 5, pos[j].y - 4, 8, Theme::muted);
        }
    }

    // The HIT card from the original Kick panel: min/max waveform over a time
    // grid, the amp and pitch curves, DROP / DECAY markers. No heat map.
    void drawKickHit(Draw& d, Track& tr, Box r)
    {
        auto& cap = tr.kickCap;
        auto& eng = *tr.kick;
        const float totalMs = kick_ui::Capture::N * kick_ui::Capture::MS_PER_BUCKET;

        // This card is redrawn on top of itself several times a second, so it
        // must start from a clean background or every translucent layer piles
        // up into solid white / amber.
        fill(d, r, Theme::panelBg);
        rstroke(d, r, 10, Theme::cardLine);

        int anW = std::clamp(r.w / 5, 140, 320);
        Box L { r.x + 16, r.y + 26, r.w - anW - 44, r.h - 44 };
        Box A { r.x + r.w - anW - 14, r.y + 26, anW, r.h - 44 };
        if (L.w < 60 || L.h < 60) return;

        float waveH = std::max(40.0f, L.h * 0.46f);
        Box S { L.x, L.y, L.w, (int)waveH };
        Box G { L.x, S.y + S.h + 10, L.w, L.h - (int)waveH - 10 };
        auto X = [&](float ms) { return L.x + (int)(L.w * ms / totalMs); };

        // lane backgrounds
        fill(d, S, alphaC(Theme::bg, 110));
        fill(d, G, alphaC(Theme::bg, 150));

        // time grid
        for (int ms = 100; ms < (int)totalMs; ms += 100) {
            vline(d, X((float)ms), S.y, S.h, alphaC(Theme::text, 14));
            vline(d, X((float)ms), G.y, G.h, alphaC(Theme::text, 14));
            char b[16];
            snprintf(b, sizeof(b), "%d ms", ms);
            text(d, b, X((float)ms) - 4, G.y + G.h + 4, 8, Theme::faint);
        }

        // waveform: min/max per half millisecond, only up to what has been
        // rendered so far (the buckets are 0.5 ms, count is in samples)
        float mid = S.y + S.h * 0.5f, amp = S.h * 0.46f;
        hline(d, S.x, (int)mid, S.w, alphaC(Theme::text, 22));
        const int samplesPerBucket = std::max(1, (int)(SAMPLE_RATE * kick_ui::Capture::MS_PER_BUCKET / 1000.0f));
        const int N = kick_ui::Capture::N;
        tr.refreshKickPreview();
        const int have = N; // the preview is always complete
        if (have > 1) {
            for (int i = 0; i < S.w; ++i) {
                int a = (int)((long long)i * N / S.w);
                if (a >= have) break;
                int z = std::min(have, std::max(a + 1, (int)((long long)(i + 1) * N / S.w)));
                float lo = 0, hi = 0;
                for (int k = a; k < z; ++k) { lo = std::min(lo, tr.prevLo[k]); hi = std::max(hi, tr.prevHi[k]); }
                if (hi - lo < 0.004f) { hi += 0.002f; lo -= 0.002f; }
                int y0 = (int)(mid - std::clamp(hi, -1.0f, 1.0f) * amp);
                int y1 = (int)(mid - std::clamp(lo, -1.0f, 1.0f) * amp);
                if (y0 == y1) y1 = y0 + 1;
                d.line({ S.x + i, y0 }, { S.x + i, y1 }, { alphaC(Theme::amber, 70) });
                // brighter core so the shape reads as a solid wave
                int c0 = (int)(mid - std::clamp(hi, -1.0f, 1.0f) * amp * 0.55f);
                int c1 = (int)(mid - std::clamp(lo, -1.0f, 1.0f) * amp * 0.55f);
                d.line({ S.x + i, c0 }, { S.x + i, std::max(c0 + 1, c1) }, { alphaC(Theme::amber, 190) });
            }
            // playhead while a hit is sounding on this track
            if (tr.kickScopePos >= 0) {
                int pos = std::clamp(tr.kickScopePos / samplesPerBucket, 0, N - 1);
                vline(d, S.x + (int)((long long)pos * S.w / N), S.y, S.h + G.h + 10, alphaC(Theme::amber, 150));
            }
        } else {
            hline(d, S.x, (int)mid, S.w, alphaC(Theme::amber, 120));
        }

        // amp shape: faint mirrored outline over the waveform
        {
            int py = (int)mid;
            for (int i = 0; i <= 200; ++i) {
                float ms = totalMs * i / 200.0f;
                float av = std::clamp(eng.ampAt(ms), 0.0f, 1.0f) * amp;
                int x = X(ms);
                int y = (int)(mid - av);
                if (i) {
                    int px = X(totalMs * (i - 1) / 200.0f);
                    d.line({ px, py }, { x, y }, { alphaC(Theme::text, 55) });
                    d.line({ px, (int)(2 * mid) - py }, { x, (int)(2 * mid) - y }, { alphaC(Theme::text, 25) });
                }
                py = y;
            }
        }

        // log-frequency axis for the pitch curve
        const float fLo = 20.0f, fHi = 16000.0f;
        auto FY = [&](float hz) {
            float n = std::log(std::max(hz, fLo) / fLo) / std::log(fHi / fLo);
            return G.y + (int)(G.h * (1.0f - std::clamp(n, 0.0f, 1.0f)));
        };
        for (float hz : { 100.0f, 1000.0f, 10000.0f }) {
            hline(d, G.x, FY(hz), G.w, alphaC(Theme::text, 16));
            text(d, hz >= 1000 ? (hz >= 10000 ? "10k" : "1k") : "100", G.x + G.w - 2, FY(hz) - 8, 8, Theme::faint);
        }
        {
            float base = Kick32v5::ROOT_HZ * std::pow(2.0f, (cap.note - 60) / 12.0f);
            float decay = eng.decayMsUi();
            int py = 0;
            for (int i = 0; i <= 240; ++i) {
                float ms = totalMs * i / 240.0f;
                if (ms > decay) break;
                float hz = base * std::pow(2.0f, eng.pitchOctAt(ms));
                int x = X(ms), y = FY(hz);
                if (i) {
                    int px = X(totalMs * (i - 1) / 240.0f);
                    for (int xx = px; xx < x; ++xx) // soft fill down to the axis
                        d.line({ xx, y }, { xx, G.y + G.h - 1 }, { alphaC(Theme::cyan, 22) });
                    d.line({ px, py }, { x, y }, { alphaC(Theme::cyan, 230) });
                }
                py = y;
            }
        }

        // DROP / DECAY markers
        auto marker = [&](float ms, Color c, const char* name) {
            if (ms > totalMs) return;
            vdash(d, X(ms), S.y, S.h + G.h + 8, c);
            text(d, name, X(ms) + 5, S.y + 4, 8, c, false, true);
        };
        marker(eng.dropMs(), alphaC(Theme::violet, 220), "DROP");
        marker(eng.decayMsUi(), alphaC(Theme::amber, 200), "DECAY");

        // header
        text(d, "HIT", r.x + 16, r.y + 8, 12, Theme::text, false, true);
        text(d, "out", r.x + 56, r.y + 10, 8, Theme::amber, false, true);
        text(d, "amp", r.x + 86, r.y + 10, 8, Theme::muted, false, true);
        text(d, "pitch", r.x + 120, r.y + 10, 8, Theme::cyan, false, true);
        text(d, "pitch axis 20 Hz .. 16 kHz", r.x + 166, r.y + 10, 8, Theme::faint);
        char buf[64];
        float hz = Kick32v5::ROOT_HZ * std::pow(2.0f, (cap.note - 60) / 12.0f);
        snprintf(buf, sizeof(buf), "note %d  /  %.1f Hz  /  600 ms", cap.note, hz);
        textR(d, buf, r.x + r.w - 16, r.y + 10, 8, Theme::muted);

        // live analyzer
        rfill(d, A, 6, alphaC(Theme::bg, 150));
        rstroke(d, A, 6, Theme::cardLine);
        drawSpectrum(d, { A.x + 4, A.y + 16, A.w - 8, A.h - 20 }, tr, Theme::cyan);
        text(d, "LIVE SPECTRUM", A.x + 8, A.y + 5, 8, Theme::faint);
    }

    void drawVisual(Draw& d)
    {
        Track& tr = *tracks[selectedTrack.load()];
        Box r = layout.visual;
        if (tr.type == ENGINE_KICK) {
            drawKickHit(d, tr, r);
            return;
        }

        fill(d, r, Theme::panelBg);
        rstroke(d, r, 10, Theme::cardLine);

        char buf[96];
        snprintf(buf, sizeof(buf), "%s  %s", engineName(tr.type), tr.mute ? "MUTED" : (transportPlaying.load() ? "PLAYING" : "STOPPED"));
        text(d, buf, r.x + 12, r.y + 8, 8, Theme::muted, false, true);
        snprintf(buf, sizeof(buf), "%d FPS  /  %.0f BPM", (int)std::lround(uiFps.load()), transportBpm.load());
        textR(d, buf, r.x + r.w - 12, r.y + 8, 8, Theme::faint);

        int top = r.y + 26;
        int bottom = r.y + r.h - 10;
        int specW = std::clamp(r.w / 4, 120, 300);
        Box wave { r.x + 12, top, r.w - specW - 36, bottom - top };
        Box spec { r.x + r.w - specW - 12, top, specW, bottom - top };

        if (tr.type == ENGINE_ACID) {
            drawTapeWave(d, tr, wave, Theme::amber);
            drawRingWave(d, tr, { wave.x, wave.y + wave.h / 2, wave.w, wave.h / 2 }, Theme::green);
            snprintf(buf, sizeof(buf), "OUTPUT 30 s  /  cutoff %.0f Hz", (double)tr.acidCap.liveCutoff);
            text(d, buf, wave.x, bottom + 2, 8, Theme::faint);
        } else if (tr.type == ENGINE_RACK) {
            int padsW = std::min(wave.w * 3 / 5, 9 * 130);
            Box pads { wave.x, wave.y, padsW, wave.h - 14 };
            drawRackPads(d, tr, pads);
            drawRingWave(d, tr, { pads.x + pads.w + 10, wave.y, wave.w - pads.w - 10, wave.h - 14 }, Theme::amber);
            text(d, "808 / 909 DRUM RACK  -  click a pad or press Q W E R T Y U I O", wave.x + 4, bottom + 2, 8, Theme::faint);
        } else {
            Box algo { wave.x, wave.y, std::min(wave.w / 2, 280), wave.h - 14 };
            drawFmAlgorithm(d, tr, algo);
            drawRingWave(d, tr, { algo.x + algo.w + 10, wave.y, wave.w - algo.w - 10, wave.h - 14 }, Theme::pink);
            text(d, "MONO FM OUTPUT", wave.x + 4, bottom + 2, 8, Theme::faint);
        }

        fill(d, spec, alphaC(Theme::bg, 140));
        rstroke(d, spec, 6, Theme::cardLine);
        drawSpectrum(d, { spec.x + 4, spec.y + 16, spec.w - 8, spec.h - 20 }, tr, Theme::cyan);
        text(d, "LIVE SPECTRUM", spec.x + 6, spec.y + 4, 8, Theme::faint);
    }

    // ------------------------------------------------------------ clips
    Box clipCellRect[CLIP_COUNT];
    int seenClip[TRACK_COUNT] = {};

    void clipLayout()
    {
        const Box& b = layout.clips;
        const int cols = 16, gap = 4, gutter = 18; // gutter: the vertical CLIPS label
        int cw = std::max(8, (b.w - gutter - gap * (cols - 1)) / cols);
        int ch = std::max(10, (b.h - gap) / 2);
        for (int i = 0; i < CLIP_COUNT; ++i) {
            int r = i / cols, c = i % cols;
            clipCellRect[i] = { b.x + gutter + c * (cw + gap), b.y + r * (ch + gap), cw, ch };
        }
    }

    static std::string clipLabel(const ClipData& c) { return c.name[0] ? std::string(c.name) : std::string(engineShort(c.type)); }

    void drawClipBar(Draw& d)
    {
        clipLayout();
        Track& tr = *tracks[selectedTrack.load()];
        fill(d, { layout.clips.x - 2, layout.clips.y - 2, layout.clips.w + 4, layout.clips.h + 6 }, Theme::bg);
        // vertical "CLIPS" label (letters stacked, the font cannot rotate)
        {
            const char* word = "CLIPS";
            int n = 5, step = 11;
            int y0 = layout.clips.y + (layout.clips.h - n * step) / 2;
            for (int k = 0; k < n; ++k)
                text(d, std::string(1, word[k]), layout.clips.x + 4, y0 + k * step, 8, Theme::faint, false, true);
        }
        int pend = tr.pendingClip.load();
        for (int i = 0; i < CLIP_COUNT; ++i) {
            const Box& r = clipCellRect[i];
            const ClipData& c = tr.clips[i];
            bool active = (i == tr.activeClip);
            bool renaming = (renameIdx == i);
            std::string num = std::to_string(i + 1);
            int ty = r.y + r.h / 2 - 6;
            if (active) {
                rfill(d, r, 4, tr.color);
                text(d, num, r.x + 7, c.used && c.follow != 0 ? r.y + 4 : r.y + r.h / 2 - 4, 8, Theme::bg, false, true);
            } else if (c.used) {
                rfill(d, r, 4, mixC(Theme::cell, tr.color, 0.28f));
                rstroke(d, r, 4, alphaC(tr.color, 140));
                text(d, num, r.x + 7, c.used && c.follow != 0 ? r.y + 4 : r.y + r.h / 2 - 4, 8, Theme::text);
            } else {
                rfill(d, r, 4, Theme::cell);
                text(d, num, r.x + 7, c.used && c.follow != 0 ? r.y + 4 : r.y + r.h / 2 - 4, 8, Theme::faint);
            }
            if (c.used) {
                std::string lab = renaming ? std::string(c.name) + "_" : fitText(clipLabel(c), 12, r.w - 40);
                textR(d, lab, r.x + r.w - 7, r.y + r.h / 2 - 6, 12, active ? Theme::bg : Theme::muted, active);
                if (!renaming && c.follow != 0) { // follow info: small, under the number
                    std::string fo;
                    if (c.repeats > 1) fo = "x" + std::to_string(c.repeats) + " ";
                    fo += c.follow == 2 ? ">" + std::to_string(c.target + 1) : ">";
                    text(d, fo, r.x + 7, r.y + r.h - 11, 8, active ? Theme::bg : Theme::cyan);
                }
            }
            if (i == pend) rstroke(d, r, 4, Theme::amber, 2);
            if (renaming) rstroke(d, r, 4, Theme::cyan, 2);
        }
    }

    // right click menu of a clip:
    //   Rename
    //   [ Loop | Next | Go ]
    //   Go to clip   - 5 +      (greyed unless Go)
    //   Repeat       - x4 +     (greyed when Loop)
    //   Delete
    int clipMenuIdx = -1;
    int renameIdx = -1;
    Box clipMenuRect, clipMenuRename, clipMenuDelete, clipMenuSeg[3];
    Box clipMenuTargetRow, clipMenuTargetMinus, clipMenuTargetPlus;
    Box clipMenuRepeatRow, clipMenuRepeatMinus, clipMenuRepeatPlus;

    void drawStepper(Draw& d, Box row, Box& minus, Box& plus, const char* label, const std::string& value, bool enabled)
    {
        rfill(d, row, 5, Theme::card);
        Color tc = enabled ? Theme::text : Theme::faint;
        text(d, label, row.x + 10, row.y + 8, 8, tc, false, true);
        minus = { row.x + row.w - 84, row.y + 3, 22, row.h - 6 };
        plus = { row.x + row.w - 28, row.y + 3, 22, row.h - 6 };
        auto btn = [&](Box b, const char* sym) {
            bool hot = enabled && b.contains(mousePos);
            rfill(d, b, 4, hot ? Theme::track : Theme::cap);
            text(d, sym, b.x + b.w / 2, b.y + b.h / 2 - 4, 8, tc, true, true);
        };
        btn(minus, "-");
        btn(plus, "+");
        text(d, value, (minus.x + minus.w + plus.x) / 2, row.y + 8, 8, tc, true, true);
    }

    void drawClipMenu(Draw& d)
    {
        if (clipMenuIdx < 0) return;
        Track& tr = *tracks[selectedTrack.load()];
        const Box& cell = clipCellRect[clipMenuIdx];
        const ClipData& c = tr.clips[clipMenuIdx];
        const int w = 190, rowH = 26, n = 5, h = 10 + n * rowH;
        int x = std::min(cell.x, layout.W - w - 8);
        int y = std::max(8, cell.y - h - 2);
        clipMenuRect = { x, y, w, h };
        rfill(d, clipMenuRect, 8, Theme::panelBg);
        rstroke(d, clipMenuRect, 8, tr.color);
        auto row = [&](int i) { return Box { x + 5, y + 5 + i * rowH, w - 10, rowH - 2 }; };

        clipMenuRename = row(0);
        rfill(d, clipMenuRename, 5, clipMenuRename.contains(mousePos) ? Theme::track : Theme::card);
        text(d, "Rename", clipMenuRename.x + 10, clipMenuRename.y + 8, 8, Theme::text, false, true);

        // mode segment: Loop | Next | Go
        Box seg = row(1);
        const char* names[3] = { "Loop", "Next", "Go" };
        int sw = seg.w / 3;
        for (int i = 0; i < 3; ++i) {
            Box b { seg.x + i * sw, seg.y, i == 2 ? seg.w - 2 * sw : sw, seg.h };
            clipMenuSeg[i] = b;
            bool on = c.follow == i;
            rfill(d, { b.x + 1, b.y, b.w - 2, b.h }, 5, on ? tr.color : (b.contains(mousePos) ? Theme::track : Theme::card));
            text(d, names[i], b.x + b.w / 2, b.y + 8, 8, on ? Theme::bg : Theme::text, true, true);
        }

        clipMenuTargetRow = row(2);
        drawStepper(d, clipMenuTargetRow, clipMenuTargetMinus, clipMenuTargetPlus, "Go to clip",
            std::to_string(c.target + 1), c.follow == 2);
        clipMenuRepeatRow = row(3);
        drawStepper(d, clipMenuRepeatRow, clipMenuRepeatMinus, clipMenuRepeatPlus, "Repeat",
            "x" + std::to_string(c.repeats), c.follow != 0);

        clipMenuDelete = row(4);
        bool off = clipMenuIdx == tr.activeClip;
        rfill(d, clipMenuDelete, 5, (!off && clipMenuDelete.contains(mousePos)) ? Theme::track : Theme::card);
        text(d, "Delete", clipMenuDelete.x + 10, clipMenuDelete.y + 8, 8, off ? Theme::faint : Theme::red, false, true);
    }

    // previous / next used clip other than `from`, wrapping around
    static int nextUsedClip(const Track& tr, int from, int cur, int dir)
    {
        for (int k = 1; k < CLIP_COUNT; ++k) {
            int n = ((cur + dir * k) % CLIP_COUNT + CLIP_COUNT) % CLIP_COUNT;
            if (n != from && tr.clips[n].used) return n;
        }
        return cur;
    }

    void clipStep(int which, int dir) // 0 = go to target, 1 = repeats
    {
        Track& tr = *tracks[selectedTrack.load()];
        ClipData& c = tr.clips[clipMenuIdx];
        if (which == 0) {
            if (c.follow != 2) return;
            c.target = nextUsedClip(tr, clipMenuIdx, c.target, dir);
        } else {
            if (c.follow == 0) return;
            c.repeats = std::clamp(c.repeats + dir, 1, 16);
        }
        chromeDirty = true;
    }

    bool clipMenuWheel(Point p, float dir)
    {
        if (clipMenuIdx < 0) return false;
        int step = dir > 0 ? 1 : -1;
        if (clipMenuTargetRow.contains(p)) clipStep(0, step);
        else if (clipMenuRepeatRow.contains(p)) clipStep(1, step);
        return true;
    }

    bool clipMenuPressed(Point p, sf::Mouse::Button button)
    {
        if (clipMenuIdx < 0) return false;
        Track& tr = *tracks[selectedTrack.load()];
        int idx = clipMenuIdx;
        ClipData& c = tr.clips[idx];
        if (clipMenuRename.contains(p)) { renameIdx = idx; clipMenuIdx = -1; fullRedraw = true; return true; }
        for (int i = 0; i < 3; ++i) {
            if (!clipMenuSeg[i].contains(p)) continue;
            c.follow = i;
            if (i == 2 && !tr.clips[c.target].used) c.target = nextUsedClip(tr, idx, idx, 1);
            chromeDirty = true;
            return true;
        }
        if (clipMenuTargetMinus.contains(p)) { clipStep(0, -1); return true; }
        if (clipMenuTargetPlus.contains(p)) { clipStep(0, 1); return true; }
        if (clipMenuRepeatMinus.contains(p)) { clipStep(1, -1); return true; }
        if (clipMenuRepeatPlus.contains(p)) { clipStep(1, 1); return true; }
        if (clipMenuDelete.contains(p)) {
            if (idx == tr.activeClip) return true;
            if (tr.pendingClip.load() == idx) tr.pendingClip = -1;
            { std::lock_guard<std::mutex> lock(audioMutex); c = ClipData(); }
            clipMenuIdx = -1;
            fullRedraw = true;
            return true;
        }
        if (!clipMenuRect.contains(p)) { clipMenuIdx = -1; fullRedraw = true; }
        return true;
    }

public:
    // true while the keyboard belongs to the clip UI (renaming)
    bool renaming() const { return renameIdx >= 0; }

    void textInput(uint32_t ch)
    {
        if (renameIdx < 0) return;
        ClipData& c = tracks[selectedTrack.load()]->clips[renameIdx];
        size_t n = std::strlen(c.name);
        if (ch == 8) { if (n) c.name[n - 1] = 0; }
        else if (ch == 13 || ch == 10) renameIdx = -1;
        else if (ch >= 32 && ch < 127 && n < sizeof(c.name) - 1) c.name[n] = (char)ch;
        chromeDirty = true;
    }
private:

    void clipPressed(Point p, sf::Mouse::Button button)
    {
        Track& tr = *tracks[selectedTrack.load()];
        renameIdx = -1;
        for (int i = 0; i < CLIP_COUNT; ++i) {
            if (!clipCellRect[i].contains(p)) continue;
            if (button == sf::Mouse::Button::Right) {
                if (tr.clips[i].used) clipMenuIdx = i;
            } else if (tr.clips[i].used) {
                if (i != tr.activeClip) {
                    if (transportPlaying.load()) {
                        tr.pendingClip = (tr.pendingClip.load() == i) ? -1 : i;
                    } else {
                        std::lock_guard<std::mutex> lock(audioMutex);
                        tr.switchClip(i);
                        panelDirty = seqDirty = true;
                    }
                }
            } else {
                std::lock_guard<std::mutex> lock(audioMutex);
                tr.createClip(i);
            }
            chromeDirty = true;
            return;
        }
    }

    // ------------------------------------------------------------ sidebar
    void sidebarLayout()
    {
        int x = layout.sidebar.x;
        int w = layout.sidebar.w;
        int H = layout.sidebar.h;
        cpuRect = { x + 12, 36, w - 24, 102 };
        masterRowRect = { x + 8, cpuRect.y + cpuRect.h + 12, w - 16, 46 };
        masterVolRect = { masterRowRect.x + 30, masterRowRect.y + 32, masterRowRect.w - 40, 6 }; // same geometry as the track bars

        int listTop = masterRowRect.y + masterRowRect.h + 4;
        int listBottom = H - 96;
        int rowH = std::max(36, (listBottom - listTop) / TRACK_COUNT);
        rowH = std::min(rowH, 52);
        for (int i = 0; i < TRACK_COUNT; ++i)
            trackRowRect[i] = { x + 8, listTop + i * rowH, w - 16, rowH - 4 };

        playBtnRect = { x + 12, H - 92, w - 24, 34 };
        bpmMinusRect = { x + 12, H - 52, 30, 28 };
        bpmBoxRect = { x + 46, H - 52, w - 92, 28 };
        bpmPlusRect = { x + w - 42, H - 52, 30, 28 };
    }

    static Color loadCol(float lvl)
    {
        return lvl > 0.85f ? Theme::red : (lvl > 0.6f ? Theme::amber : Theme::cyan);
    }

    void drawSidebar(Draw& d)
    {
        sidebarLayout();
        int x = layout.sidebar.x;
        int w = layout.sidebar.w;
        int H = layout.sidebar.h;
        fill(d, layout.sidebar, Theme::panelBg);
        vline(d, w - 1, 0, H, Theme::cardLine);

        text(d, "zic", x + 12, 10, 16, Theme::text, false, true);
        text(d, "Studio", x + 40, 10, 16, Theme::cyan, false, true);

        // ---- system / CPU card
        bool cpuHot = cpuRect.contains(mousePos);
        rfill(d, cpuRect, 6, Theme::card);
        rstroke(d, cpuRect, 6, cpuHot ? Theme::cyan : Theme::cardLine);
        int cx = cpuRect.x + 8, cy = cpuRect.y + 5;
        text(d, "SYSTEM", cx, cy, 8, Theme::faint, false, true);
        text(d, "PROC", cx, cy + 16, 8, Theme::muted, false, true);
        char buf[64];
        float proc = cpuUsage.load();
        snprintf(buf, sizeof(buf), "%.0f%%", proc);
        text(d, buf, cx + 38, cy + 10, 16, Theme::text, false, true);
        snprintf(buf, sizeof(buf), "%.0f fps", uiFps.load());
        textR(d, buf, cpuRect.x + cpuRect.w - 8, cy + 13, 8, Theme::muted);
        Box pb { cx, cy + 32, cpuRect.w - 16, 7 };
        fill(d, pb, Theme::cell);
        float pl = std::clamp(proc / 100.0f, 0.0f, 1.0f);
        fill(d, { pb.x, pb.y, (int)(pb.w * pl), pb.h }, loadCol(pl));
        if (cpuHot) textR(d, "details", cpuRect.x + cpuRect.w - 8, cy + 24, 8, Theme::cyan);

        // system average + process RSS
        snprintf(buf, sizeof(buf), "SYS %.0f%%", sysCpuAvg);
        text(d, buf, cx, cy + 44, 8, loadCol(std::clamp(sysCpuAvg / 100.0f, 0.0f, 1.0f)), false, true);
        if (procRamMb >= 1024.0f) snprintf(buf, sizeof(buf), "RAM %.1f GB", procRamMb / 1024.0f);
        else snprintf(buf, sizeof(buf), "RAM %.0f MB", procRamMb);
        textR(d, buf, cpuRect.x + cpuRect.w - 8, cy + 44, 8, Theme::muted);

        // per-core strip: one vertical meter per core, filled from the bottom.
        // Flat bars read cleanly at this size (tiny rounded rects do not), and
        // a core pegged at 100% is visible even when the process total is not.
        int cores = (int)coreCpuPct.size();
        if (cores <= 0) cores = 1;
        snprintf(buf, sizeof(buf), "%d CORES", cores);
        text(d, buf, cx, cy + 58, 8, Theme::faint);
        int perRow = std::min(cores, 16);
        int rows = (cores + perRow - 1) / perRow;
        int gap = perRow <= 8 ? 4 : 3;
        int vgap = 3;
        int cellH = std::max(6, (22 - vgap * (rows - 1)) / rows);
        int availW = cpuRect.w - 16;
        int cellW = std::max(2, (availW - gap * (perRow - 1)) / perRow);
        int usedW = cellW * perRow + gap * (perRow - 1);
        int coreLeft = cx + (availW - usedW) / 2;
        int coreTop = cy + 71;
        for (int i = 0; i < cores; ++i) {
            int row = i / perRow, col = i % perRow;
            Box b { coreLeft + col * (cellW + gap), coreTop + row * (cellH + vgap), cellW, cellH };
            fill(d, b, Theme::cell);
            float lvl = coreCpuPct.empty() ? 0.0f : std::clamp(coreCpuPct[i] / 100.0f, 0.0f, 1.0f);
            int fh = (int)std::lround(b.h * lvl);
            if (lvl > 0.02f) fh = std::max(fh, 2);
            if (fh > 0) fill(d, { b.x, b.y + b.h - fh, b.w, fh }, loadCol(lvl));
            else fill(d, { b.x, b.y + b.h - 1, b.w, 1 }, alphaC(Theme::cyan, 90));
        }
        std::time_t tt = std::time(nullptr);
        std::tm tmv {};
        localtime_r(&tt, &tmv);
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        textR(d, buf, cpuRect.x + cpuRect.w - 8, cy + 58, 8, Theme::faint);

        // ---- master strip, styled like a track row
        {
            bool mv = masterView.load();
            bool hot = masterRowRect.contains(mousePos);
            rfill(d, masterRowRect, 7, mv ? Theme::track : (hot ? Theme::cell : Theme::card));
            rstroke(d, masterRowRect, 7, mv ? Theme::text : Theme::cardLine);
            Color mc = Theme::text;
            rfill(d, { masterRowRect.x + 8, masterRowRect.y + 7, 4, 14 }, 2, Theme::text);
            text(d, "MASTER", masterRowRect.x + 18, masterRowRect.y + 10, 8, Theme::text, false, true);
            snprintf(buf, sizeof(buf), "%d%%", (int)std::lround(masterVolume.load() * 100));
            textR(d, buf, masterRowRect.x + masterRowRect.w - 12, masterRowRect.y + 10, 8, mv ? mc : Theme::muted);
            rfill(d, masterVolRect, 3, Theme::cell);
            int mfw = (int)(masterVolRect.w * masterVolume.load());
            if (mfw > 3) rfill(d, { masterVolRect.x, masterVolRect.y, mfw, masterVolRect.h }, 3, Theme::text);
        }

        // ---- track list
        for (int i = 0; i < TRACK_COUNT; ++i) {
            Track& tr = *tracks[i];
            bool sel = selectedTrack.load() == i && !masterView.load(); // master view owns the highlight
            Box row = trackRowRect[i];
            rfill(d, row, 7, sel ? Theme::track : Theme::card);
            rstroke(d, row, 7, sel ? tr.color : Theme::cardLine);

            bool silent = tr.mute;
            Color tc = silent ? Theme::faint : tr.color;
            // header: colour chip, number, engine name
            rfill(d, { row.x + 8, row.y + 7, 4, 14 }, 2, tc);
            snprintf(buf, sizeof(buf), "%02d", i + 1);
            text(d, buf, row.x + 18, row.y + 10, 8, sel ? tc : Theme::muted, false, true);
            text(d, engineName(tr.type), row.x + 36, row.y + 10, 8, silent ? Theme::faint : Theme::text, false, true);

            // mute / solo: outlined when off, tinted fill + coloured letter when on
            Box mr { row.x + row.w - 50, row.y + 6, 20, 16 };
            Box sr { row.x + row.w - 27, row.y + 6, 20, 16 };
            trackMuteRect[i] = mr;
            trackSoloRect[i] = sr;
            auto toggle = [&](Box b, const char* label, bool on, Color c) {
                rfill(d, b, 4, on ? alphaC(c, 70) : Theme::cell);
                rstroke(d, b, 4, on ? c : Theme::cardLine);
                text(d, label, b.x + 10, b.y + 4, 8, on ? c : Theme::faint, true, true);
            };
            toggle(mr, "M", tr.mute, Theme::red);
            toggle(sr, "S", tr.solo, Theme::amber);

            // footer: engine cog and a full-width volume bar
            Box cg { row.x + 8, row.y + 28, 14, 14 };
            trackCogRect[i] = cg;
            bool chot = cg.contains(mousePos);
            rfill(d, cg, 4, chot ? Theme::track : Theme::cell);
            if (icoCog) icoCog({ cg.x + 2, cg.y + 2 }, { 10, 10 }, Theme::muted);
            else rstroke(d, cg, 4, Theme::muted);

            Box vr { row.x + 30, row.y + 32, row.w - 40, 6 };
            trackVolRect[i] = vr;
            rfill(d, vr, 3, Theme::cell);
            int fw = (int)(vr.w * tr.volume);
            if (fw > 3) rfill(d, { vr.x, vr.y, fw, vr.h }, 3, silent ? Theme::faint : (sel ? tr.color : mixC(tr.color, Theme::text, 0.15f)));
        }

        // ---- transport
        bool playing = transportPlaying.load();
        rfill(d, playBtnRect, 9, playing ? Theme::green : Theme::card);
        rstroke(d, playBtnRect, 9, playing ? Theme::green : Theme::cardLine);
        int licx = playBtnRect.x + 14;
        if (playing) {
            if (icoStop) icoStop({ licx, playBtnRect.y + 10 }, { 14, 14 }, Theme::bg);
            else fill(d, { licx, playBtnRect.y + 11, 12, 12 }, Theme::bg);
        } else {
            if (icoPlay) icoPlay({ licx, playBtnRect.y + 10 }, { 14, 14 }, Theme::text);
        }
        text(d, playing ? "STOP" : "PLAY", playBtnRect.x + 36, playBtnRect.y + 10, 12,
            playing ? Theme::bg : Theme::text, false, true);

        rfill(d, bpmMinusRect, 7, Theme::card);
        rfill(d, bpmBoxRect, 7, Theme::card);
        rfill(d, bpmPlusRect, 7, Theme::card);
        text(d, "-", bpmMinusRect.x + 15, bpmMinusRect.y + 6, 16, Theme::muted, true, true);
        text(d, "+", bpmPlusRect.x + 15, bpmPlusRect.y + 6, 16, Theme::muted, true, true);
        snprintf(buf, sizeof(buf), "%.0f", transportBpm.load());
        text(d, buf, bpmBoxRect.x + bpmBoxRect.w / 2, bpmBoxRect.y + 3, 12, Theme::text, true, true);
        text(d, "BPM", bpmBoxRect.x + bpmBoxRect.w / 2, bpmBoxRect.y + 17, 8, Theme::muted, true);
    }

    void drawSidebarOverlay(Draw& d)
    {
        int sel = selectedTrack.load();
        for (int i = 0; i < TRACK_COUNT; ++i) {
            Track& tr = *tracks[i];
            Box r = trackRowRect[i];
            int h = r.h - 16;
            if (h <= 0) continue;
            // level meter: a slim rounded track just inside the row's right edge
            Box mb { r.x + r.w - 6, r.y + 8, 3, h };
            rfill(d, mb, 1, Theme::cell);
            float m = std::clamp(tr.meter.load(), 0.0f, 1.0f);
            if (tr.mute || m <= 0.02f) continue;
            int lvl = std::clamp((int)(h * m), 2, h);
            rfill(d, { mb.x, mb.y + h - lvl, mb.w, lvl }, 1, sel == i ? tr.color : Theme::cyan);
        }
        Box r = masterRowRect;
        int h = r.h - 16;
        if (h > 0) {
            Box mb { r.x + r.w - 6, r.y + 8, 3, h };
            rfill(d, mb, 1, Theme::cell);
            float ml = std::clamp(masterMeter.load(), 0.0f, 1.0f);
            if (ml > 0.02f) {
                int lvl = std::clamp((int)(h * ml), 2, h);
                rfill(d, { mb.x, mb.y + h - lvl, mb.w, lvl }, 1, Theme::text);
            }
        }
    }

    // ------------------------------------------------------------ engine menu
    void drawEngineMenu(Draw& d)
    {
        if (engineMenuTrack < 0) return;
        Box cog = trackCogRect[engineMenuTrack];
        int w = 148, h = 10 + ENGINE_COUNT * 26;
        int x = std::min(cog.x, layout.sidebar.x + layout.sidebar.w - w - 8);
        int y = std::min(cog.y + cog.h + 2, layout.sidebar.h - h - 8);
        engineMenuRect = { x, y, w, h };
        rfill(d, engineMenuRect, 8, Theme::panelBg);
        rstroke(d, engineMenuRect, 8, Theme::cyan);
        for (int i = 0; i < ENGINE_COUNT; ++i) {
            Box o { x + 5, y + 5 + i * 26, w - 10, 24 };
            engineMenuOpt[i] = o;
            bool hot = o.contains(mousePos);
            bool cur = tracks[engineMenuTrack]->type == i;
            rfill(d, o, 5, hot ? Theme::track : Theme::card);
            d.filledCircle({ o.x + 12, o.y + 12 }, 4, { i == 0 ? Theme::amber : (i == 1 ? Theme::cyan : Theme::violet) });
            text(d, engineName(i), o.x + 22, o.y + 7, 8, cur ? Theme::text : Theme::muted, false, true);
            if (cur) textR(d, "ACTIVE", o.x + o.w - 8, o.y + 7, 8, Theme::cyan);
        }
    }

    // ------------------------------------------------------------ cards input
    void cardsPressed(Point p, sf::Mouse::Button button, bool shift)
    {
        int pot = knobAt(p);
        if (pot < 0) return;
        Track& tr = *tracks[selectedTrack.load()];
        if (button == sf::Mouse::Button::Right) {
            resetPanelPot(tr, pot);
            panelDirty = true;
            return;
        }
        dragKind = DragKnob;
        dragPot = pot;
        dragStartY = (float)p.y;
        dragStartNorm = potNorm(tr, pot);
        dragStartValue = potRaw(tr, pot);
        (void)shift;
    }

    void cardsWheel(Point p, float dir, bool shift)
    {
        int pot = knobAt(p);
        if (pot < 0) return;
        Track& tr = *tracks[selectedTrack.load()];
        if (potIsDetent(tr, pot)) {
            // one wheel notch = one detent
            Param& prm = potParam(tr, pot);
            setPanelValue(tr, pot, std::clamp(prm.value + (dir > 0 ? prm.step : -prm.step), prm.min, prm.max));
        } else {
            float n = std::clamp(potNorm(tr, pot) + dir * (shift ? 0.10f : 0.03f), 0.0f, 1.0f);
            setPanelNorm(tr, pot, n);
        }
        panelDirty = true;
    }

    // ------------------------------------------------------------ TribeRack
    // Nine drum rows share one pattern length. A cell is a hit: its bar height is
    // the velocity, a bright full-height cell is an accent.
    static Color rackRowColor(int r)
    {
        static const Color c[TribeRack::ROWS] = { Theme::amber, Theme::red, Theme::pink, Theme::cyan, Theme::green,
            Theme::violet, { 255, 140, 60, 255 }, { 120, 180, 255, 255 }, Theme::neon };
        return c[std::clamp(r, 0, TribeRack::ROWS - 1)];
    }

    int rackRowY(int r) const { return seqGridRectDraw.y + 16 + (int)(r * seqCellH); }

    // the cell under p: step, and the row through `row`; -1 when outside the pattern
    int rackCellAt(Point p, int& row) const
    {
        Track& tr = *tracks[selectedTrack.load()];
        row = -1;
        if (!seqGridRectDraw.contains(p) || p.y < seqGridRectDraw.y + 16) return -1;
        row = std::clamp((int)((p.y - seqGridRectDraw.y - 16) / seqCellH), 0, TribeRack::ROWS - 1);
        int i = (int)((p.x - seqGridRectDraw.x) / seqCellW);
        return (i >= 0 && i < seqPatternLen(tr)) ? i : -1;
    }

    void drawRackGrid(Draw& d, Track& tr)
    {
        fill(d, seqGridRect, Theme::panelBg);
        Box grid = seqGridRectDraw;
        const int L = seqPatternLen(tr);
        const float cw = seqCellW, ch = seqCellH;
        rfill(d, grid, 8, Theme::panelBg);
        rstroke(d, grid, 8, Theme::cardLine);
        for (int c = 4; c < L; c += 8) { // every second group of four steps is a little darker
            int x = grid.x + (int)(c * cw);
            fill(d, { x, grid.y + 1, std::min((int)(4 * cw), grid.x + grid.w - x), grid.h - 2 }, Theme::bg);
        }
        for (int c = 0; c <= L; ++c) {
            int x = grid.x + (int)(c * cw);
            vline(d, x, grid.y, grid.h, alphaC(Theme::text, (c % 16 == 0) ? 40 : (c % 4 == 0) ? 26 : 10));
        }
        for (int c = 0; c < L; c += 4) {
            char nb[8];
            snprintf(nb, sizeof(nb), "%d", c + 1);
            text(d, nb, grid.x + (int)(c * cw) + 2, grid.y + 5, 8, (c % 16 == 0) ? Theme::muted : Theme::faint);
        }
        for (int r = 0; r < TribeRack::ROWS; ++r) {
            int y = rackRowY(r);
            Color rc = rackRowColor(r);
            bool muted = (tr.rackSeq->mute >> r) & 1;
            if (r > 0) hline(d, grid.x, y, grid.w, alphaC(Theme::text, 14));
            Box lab { seqGridRect.x, y, grid.x - seqGridRect.x, (int)ch };
            rackLabelRect[r] = lab;
            bool hot = lab.contains(mousePos);
            rfill(d, { lab.x, lab.y + 1, lab.w - 4, lab.h - 2 }, 4, hot ? Theme::track : Theme::cell);
            Color lc = muted ? Theme::faint : rc;
            text(d, TribeRack::rowName(r), lab.x + (lab.w - 4) / 2, lab.y + (int)ch / 2 - 4, 8, lc, true, true);
            if (muted) hline(d, lab.x + 6, lab.y + (int)ch / 2, lab.w - 16, alphaC(Theme::red, 200));
            for (int i = 0; i < L; ++i) {
                const RackStep& st = tr.rackSeq->steps[r][i];
                Box cell { grid.x + (int)(i * cw) + 1, y + 1, std::max(2, (int)cw - 2), std::max(4, (int)ch - 2) };
                rfill(d, cell, 2, alphaC(Theme::cell, 150));
                if (!st.on) continue;
                float v = std::clamp(st.velocity, 0.05f, 1.0f);
                int bh = st.accent ? cell.h : std::max(3, (int)(cell.h * (0.30f + 0.70f * v)));
                Box bar { cell.x, cell.y + cell.h - bh, cell.w, bh };
                Color bc = muted ? alphaC(rc, 70) : (st.accent ? mixC(rc, Theme::text, 0.35f) : rc);
                rfill(d, bar, 2, bc);
                if (st.accent && !muted) fill(d, { bar.x + 1, bar.y + 1, bar.w - 2, 2 }, alphaC(Theme::text, 200));
            }
        }
    }

    void rackSetCell(Track& tr, int row, int step, bool on, bool accent = false)
    {
        RackStep& s = tr.rackSeq->steps[row][step];
        if (on && !s.on && s.velocity < 0.1f) s.velocity = 0.8f;
        s.on = on;
        s.accent = on && accent;
    }

    void rackPressed(Point p, sf::Mouse::Button button, bool shift)
    {
        Track& tr = *tracks[selectedTrack.load()];
        if (seqBtn16.contains(p)) { seqSetPatternLength(tr, 16); return; }
        if (seqBtn32.contains(p)) { seqSetPatternLength(tr, 32); return; }
        if (seqBtn64.contains(p)) { seqSetPatternLength(tr, 64); return; }
        if (seqClear.contains(p)) {
            for (auto& row : tr.rackSeq->steps)
                for (auto& s : row) s.on = false;
            seqDirty = true;
            return;
        }
        // the row labels are the pads of the keyboard: click = hit, right click = mute
        for (int r = 0; r < TribeRack::ROWS; ++r) {
            if (!rackLabelRect[r].contains(p)) continue;
            if (button == sf::Mouse::Button::Right) tr.rackSeq->mute ^= (uint16_t)(1u << r);
            else rackAudition.fetch_or(1 << r);
            seqDirty = true;
            return;
        }
        int row = -1;
        int step = rackCellAt(p, row);
        if (step < 0) return;
        RackStep& s = tr.rackSeq->steps[row][step];
        if (button == sf::Mouse::Button::Right || shift) {
            // right click / shift: accent (an empty cell becomes an accented hit)
            rackSetCell(tr, row, step, true, !(s.on && s.accent));
            seqPainting = false;
        } else {
            rackSetCell(tr, row, step, !s.on);
            seqPaintOn = s.on;
            rackPaintRow = row;
            seqPainting = true;
            if (s.on) rackAudition.fetch_or(1 << row); // hear what you place
        }
        seqDirty = true;
    }

    // dragging paints the first cell's new state along its own row
    void rackPaint(Point p)
    {
        Track& tr = *tracks[selectedTrack.load()];
        int row = -1;
        int step = rackCellAt(p, row);
        if (step < 0 || rackPaintRow < 0) return;
        if (tr.rackSeq->steps[rackPaintRow][step].on != seqPaintOn) {
            rackSetCell(tr, rackPaintRow, step, seqPaintOn);
            seqDirty = true;
        }
    }

    void rackWheel(Point p, int dir, bool shift)
    {
        Track& tr = *tracks[selectedTrack.load()];
        int row = -1;
        int step = rackCellAt(p, row);
        if (step < 0) return;
        RackStep& s = tr.rackSeq->steps[row][step];
        if (!s.on) return;
        s.velocity = std::clamp(s.velocity + dir * (shift ? 0.02f : 0.08f), 0.05f, 1.0f);
        if (s.accent) s.accent = false; // turning the velocity means a plain hit
        seqDirty = true;
    }

    // Computer keyboard: nine keys play the nine rows (Q W E R T Y U I O)
    static int rackKeyRow(sf::Keyboard::Key k)
    {
        static const sf::Keyboard::Key keys[TribeRack::ROWS] = { sf::Keyboard::Key::Q, sf::Keyboard::Key::W,
            sf::Keyboard::Key::E, sf::Keyboard::Key::R, sf::Keyboard::Key::T, sf::Keyboard::Key::Y,
            sf::Keyboard::Key::U, sf::Keyboard::Key::I, sf::Keyboard::Key::O };
        for (int r = 0; r < TribeRack::ROWS; ++r)
            if (keys[r] == k) return r;
        return -1;
    }

    void rackKey(sf::Keyboard::Key k)
    {
        int r = rackKeyRow(k);
        if (r >= 0) rackAudition.fetch_or(1 << r);
    }

    // The live visual: nine pads that light up on every hit (click = play it),
    // next to the output waveform.
    void drawRackPads(Draw& d, Track& tr, Box a)
    {
        const int N = TribeRack::ROWS;
        int gap = 6;
        int pw = std::max(18, (a.w - gap * (N - 1)) / N);
        int ph = std::max(24, a.h - 16);
        const float now = (float)(tr.rack->clock / 44100.0);
        for (int r = 0; r < N; ++r) {
            Box b { a.x + r * (pw + gap), a.y, pw, ph };
            rackVisPad[r] = b;
            Color rc = rackRowColor(r);
            bool muted = (tr.rackSeq->mute >> r) & 1;
            float age = now - (float)(tr.rack->hitAt[r] / 44100.0);
            float flash = tr.rack->hitId[r] ? std::exp(-std::max(0.0f, age) * 7.0f) * (0.55f + 0.45f * tr.rack->hitVel[r]) : 0.0f;
            if (muted) flash = 0.0f;
            bool hot = b.contains(mousePos);
            rfill(d, b, 8, mixC(hot ? Theme::track : Theme::cell, rc, 0.08f + 0.80f * flash));
            rstroke(d, b, 8, mixC(Theme::cardLine, rc, muted ? 0.0f : 0.35f + 0.6f * flash));
            Color cap = muted ? Theme::faint : mixC(Theme::muted, Theme::bg, flash);
            int cy = b.y + b.h / 2;
            text(d, TribeRack::rowName(r), b.x + b.w / 2, cy - 22, 12, muted ? Theme::faint : mixC(rc, Theme::bg, flash * 0.8f), true, true);
            text(d, TribeRack::rowEngine(r), b.x + b.w / 2, cy - 2, 8, cap, true, true);
            text(d, TribeRack::rowWord(r), b.x + b.w / 2, cy + 12, 8, cap, true, false, b.w - 6);
            static const char keys[N + 1] = "QWERTYUIO";
            char kb[2] = { keys[r], 0 };
            text(d, kb, b.x + 8, b.y + 6, 8, alphaC(Theme::muted, 200), false, true);
        }
    }

    // ------------------------------------------------------------ sequencer
    // Sequencer view helpers. The pattern is 16, 32 or 64 steps long; up to 32
    // steps are shown at once and a longer pattern scrolls horizontally.
    int seqVisible(Track& tr) const
    {
        if (tr.type == ENGINE_RACK) return std::clamp(seqPatternLen(tr), 1, TribeRackSequencer::STEPS);
        return tr.type == ENGINE_KICK ? Sequencer::STEPS : std::clamp(seqPatternLen(tr), 1, 32);
    }
    int seqMaxScroll(Track& tr) const { return (tr.type == ENGINE_KICK || tr.type == ENGINE_RACK) ? 0 : std::max(0, seqPatternLen(tr) - seqVisible(tr)); }
    int seqStart(Track& tr) const { return std::clamp(seqState[tr.index].scroll, 0, seqMaxScroll(tr)); }
    float seqMaxLen(Track& tr) const { return (float)std::max(1, seqPatternLen(tr)); }

    void seqComputeGeometry()
    {
        Track& tr = *tracks[selectedTrack.load()];
        Box s = layout.seq;
        seqGridRect = { s.x + 12, s.y + 62, s.w - 24, s.h - 70 };
        seqHScrollRect = { 0, 0, 0, 0 };
        if (tr.type == ENGINE_KICK) {
            // no edit strip for the kick: the grid starts higher. All 64 steps
            // are always visible: a row of pads and, below, the pitch lane.
            seqGridRect = { s.x + 12, s.y + 34, s.w - 24, s.h - 42 };
            int keyW = 34, rightPad = 12;
            seqGridRectDraw = { seqGridRect.x + keyW, seqGridRect.y, seqGridRect.w - keyW - rightPad, seqGridRect.h };
            seqScrollRect = { 0, 0, 0, 0 };
            seqRows = 1;
            seqCellW = seqGridRectDraw.w / (float)Sequencer::STEPS;
            int padH = std::clamp((int)(seqCellW * 1.8f), 36, 84);
            seqKickPadRect = { seqGridRectDraw.x, seqGridRectDraw.y + 22, seqGridRectDraw.w, padH };
            int laneTop = seqKickPadRect.y + padH + 26;
            int free = seqGridRectDraw.y + seqGridRectDraw.h - laneTop - 10 - 28; // minus the DECAY label gap
            int laneH = std::clamp(free * 38 / 100, 50, 170);
            seqKickLaneRect = { seqGridRectDraw.x, laneTop, seqGridRectDraw.w, laneH };
            int waveTop = laneTop + laneH + 28;
            seqKickWaveRect = { seqGridRectDraw.x, waveTop, seqGridRectDraw.w,
                std::clamp(seqGridRectDraw.y + seqGridRectDraw.h - waveTop - 8, 30, 120) };
            seqGridRectDraw.h = seqKickWaveRect.y + seqKickWaveRect.h + 8 - seqGridRectDraw.y; // the panel hugs its content
            seqCellH = (float)padH;
            return;
        }
        if (tr.type == ENGINE_RACK) {
            // nine rows of pads, every row as long as the pattern; no pitch, no scrolling
            seqGridRect = { s.x + 12, s.y + 34, s.w - 24, s.h - 42 };
            int keyW = 50, rightPad = 12;
            seqGridRectDraw = { seqGridRect.x + keyW, seqGridRect.y, seqGridRect.w - keyW - rightPad, seqGridRect.h };
            seqScrollRect = { 0, 0, 0, 0 };
            seqRows = TribeRack::ROWS;
            seqCellW = seqGridRectDraw.w / (float)seqVisible(tr);
            seqCellH = std::max(8.0f, (seqGridRectDraw.h - 16) / (float)TribeRack::ROWS);
            return;
        }
        int V = seqVisible(tr);
        int keyW = 34, scrollW = 8;
        bool hs = seqMaxScroll(tr) > 0;
        int gridH = seqGridRect.h - (hs ? 14 : 0);
        seqGridRectDraw = { seqGridRect.x + keyW, seqGridRect.y, seqGridRect.w - keyW - scrollW - 4, gridH };
        if (hs) seqHScrollRect = { seqGridRectDraw.x, seqGridRect.y + gridH + 5, seqGridRectDraw.w, 8 };
        seqCellW = seqGridRectDraw.w / (float)V;
        seqScrollRect = { seqGridRect.x + seqGridRect.w - scrollW, seqGridRect.y, scrollW, gridH };
        seqRows = 25;
        seqCellH = seqGridRectDraw.h / 25.0f;
    }

    void seqSetPatternLength(Track& tr, int len)
    {
        tr.kickSeq->patternLength = len;
        tr.acidSeq->patternLength = len;
        tr.fm4Seq->patternLength = len;
        tr.rackSeq->patternLength = len;
        SeqState& st = seqState[tr.index];
        st.scroll = std::clamp(st.scroll, 0, seqMaxScroll(tr));
        if (st.edit >= len) st.edit = -1;
        seqComputeGeometry();
        seqDirty = true;
    }

    void seqToolbar()
    {
        Box s = layout.seq;
        int top = s.y + 8;
        seqBtn16 = { s.x + 262, top, 30, 18 };
        seqBtn32 = { s.x + 296, top, 30, 18 };
        seqBtn64 = { s.x + 330, top, 30, 18 };
        seqPageBtn[0] = { s.x + 376, top, 44, 18 };
        seqPageBtn[1] = { s.x + 424, top, 44, 18 };
        seqClear = { s.x + s.w - 12 - 68, top, 68, 18 };
        seqTrPlus = { seqClear.x - 12 - 20, top, 20, 18 };
        seqTrBox = { seqTrPlus.x - 4 - 46, top, 46, 18 };
        seqTrMinus = { seqTrBox.x - 4 - 20, top, 20, 18 };
        int stripW = (s.w - 24 - 4 * 6) / 5;
        int sx = s.x + 12;
        for (int i = 0; i < 5; ++i) { stripRect[i] = { sx, s.y + 31, stripW, 18 }; sx += stripW + 6; }
    }

    void drawSeq(Draw& d)
    {
        Track& tr = *tracks[selectedTrack.load()];
        Box s = layout.seq;
        fill(d, s, Theme::panelBg);
        hline(d, s.x, s.y, s.w, Theme::cardLine);
        seqToolbar();
        seqComputeGeometry();

        if (icoNote) icoNote({ s.x + 12, s.y + 4 }, { 12, 12 }, Theme::muted);
        text(d, "SEQUENCER", s.x + 28, s.y + 7, 8, Theme::text, false, true);
        char info[96];
        int plen = seqPatternLen(tr);
        snprintf(info, sizeof(info), "%s  |  %d steps  |  16th notes", engineName(tr.type), plen);
        text(d, info, s.x + 104, s.y + 11, 8, mixC(Theme::muted, Theme::text, 0.55f));

        auto tab = [&](Box b, const char* txt, bool active) {
            bool hot = b.contains(mousePos);
            rfill(d, b, 6, active ? Theme::neon : (hot ? Theme::track : Theme::card));
            rstroke(d, b, 6, Theme::cardLine);
            text(d, txt, b.x + b.w / 2, b.y + 5, 8, active ? Theme::bg : Theme::text, true);
        };
        tab(seqBtn16, "16", plen == 16);
        tab(seqBtn32, "32", plen == 32);
        tab(seqBtn64, "64", plen == 64);
        if (seqMaxScroll(tr) > 0) {
            // quick switch between the two halves (1-32 / 33-64 for a 64 step pattern)
            int V = seqVisible(tr), ms = seqMaxScroll(tr), sc = seqStart(tr);
            char l0[12], l1[12];
            snprintf(l0, sizeof(l0), "1-%d", V);
            snprintf(l1, sizeof(l1), "%d-%d", ms + 1, ms + V);
            tab(seqPageBtn[0], l0, sc == 0);
            tab(seqPageBtn[1], l1, sc == ms);
            int cur = (tr.type == ENGINE_KICK) ? tr.kickSeq->current.load()
                    : (tr.type == ENGINE_ACID ? tr.acidSeq->currentStep.load() : tr.fm4Seq->currentStep.load());
            if (cur >= 0) {
                Box pb = seqPageBtn[cur < ms + 1 && cur < V ? 0 : 1];
                fill(d, { pb.x + 6, pb.y + pb.h + 1, pb.w - 12, 2 }, Theme::cyan);
            }
        }
        rfill(d, seqClear, 6, Theme::card);
        rstroke(d, seqClear, 6, Theme::cardLine);
        if (seqClear.contains(mousePos)) rstroke(d, seqClear, 6, Theme::red);
        if (icoTrash) icoTrash({ seqClear.x + 9, seqClear.y + 4 }, { 10, 10 }, Theme::muted);
        text(d, "CLEAR", seqClear.x + 24, seqClear.y + 5, 8, Theme::text);
        auto sym = [&](Box b, const char* txt) {
            bool hot = b.contains(mousePos);
            rfill(d, b, 6, hot ? Theme::track : Theme::cell);
            rstroke(d, b, 6, Theme::cardLine);
            text(d, txt, b.x + b.w / 2, b.y + 3, 12, Theme::text, true, true);
        };
        if (tr.type != ENGINE_RACK) {
            sym(seqTrMinus, "-");
            sym(seqTrPlus, "+");
            rfill(d, seqTrBox, 6, Theme::cell);
            rstroke(d, seqTrBox, 6, Theme::cardLine);
            int trn = seqTranspose(tr);
            snprintf(info, sizeof(info), "TR %+d", trn);
            text(d, info, seqTrBox.x + seqTrBox.w / 2, seqTrBox.y + 4, 8, Theme::text, true);
        }

        // selected-step edit strip
        static const char* stripNames[5] = { "NOTE", "LEN", "VEL", "SLIDE", "ACC" };
        int edit = seqState[tr.index].edit;
        bool editOk = edit >= 0 && edit < plen;
        for (int i = 0; i < 5 && tr.type != ENGINE_KICK && tr.type != ENGINE_RACK; ++i) {
            Box b = stripRect[i];
            bool hot = b.contains(mousePos);
            rfill(d, b, 6, hot ? Theme::track : Theme::cell);
            rstroke(d, b, 6, Theme::cardLine);
            char v[32];
            bool active = false;
            Color ac = Theme::neon;
            if (!editOk) {
                snprintf(v, sizeof(v), "%s", stripNames[i]);
            } else if (tr.type == ENGINE_KICK) {
                auto& st = tr.kickSeq->steps[edit];
                if (i == 0) { snprintf(v, sizeof(v), "%+d st", st.note); active = st.on; ac = tr.color; }
                else if (i == 1) snprintf(v, sizeof(v), "1 step");
                else if (i == 2) { snprintf(v, sizeof(v), st.on ? "ON" : "OFF"); active = st.on; ac = tr.color; }
                else snprintf(v, sizeof(v), "-");
            } else {
                auto get = [&](auto& s) {
                    if (i == 0) { char nn[8]; noteName(s.note, nn, sizeof(nn)); snprintf(v, sizeof(v), "%s", nn); active = s.on; ac = tr.color; }
                    else if (i == 1) { snprintf(v, sizeof(v), "L %.2f", s.length); }
                    else if (i == 2) { snprintf(v, sizeof(v), "V %d", (int)std::lround(s.velocity * 100)); }
                    else if (i == 3) { snprintf(v, sizeof(v), "SLIDE"); active = s.slide; ac = Theme::cyan; }
                    else { snprintf(v, sizeof(v), "ACC"); active = s.accent; ac = Theme::amber; }
                };
                if (tr.type == ENGINE_ACID) get(tr.acidSeq->steps[edit]);
                else get(tr.fm4Seq->steps[edit]);
            }
            text(d, v, b.x + b.w / 2, b.y + 5, 8, active ? Theme::bg : Theme::text, true, true);
            if (active) { fill(d, { b.x + 2, b.y + b.h - 2, b.w - 4, 2 }, ac); }
        }

        if (tr.type == ENGINE_KICK) drawKickGrid(d, tr);
        else if (tr.type == ENGINE_RACK) drawRackGrid(d, tr);
        else drawSynthGrid(d, tr);
    }

    // call fn(step, note, length) for every note of a synth track
    template <typename Fn>
    static void forEachNote(Track& tr, int count, Fn&& fn)
    {
        auto run = [&](auto& steps) {
            for (int i = 0; i < count; ++i)
                if (steps[i].on) fn(i, (int)steps[i].note, steps[i].length);
        };
        if (tr.type == ENGINE_ACID) run(tr.acidSeq->steps);
        else run(tr.fm4Seq->steps);
    }

    // Horizontal scrollbar under the grid (patterns longer than 32 steps). Like
    // the overview ruler of a code editor: a mark wherever there is a note.
    void drawHScroll(Draw& d, Track& tr)
    {
        Box h = seqHScrollRect;
        if (h.w <= 0) return;
        int L = seqPatternLen(tr), V = seqVisible(tr);
        rfill(d, h, 4, Theme::cell);
        rstroke(d, h, 4, Theme::cardLine);
        int tw = std::max(24, (int)(h.w * (float)V / L));
        int tx = h.x + (int)((h.w - tw) * (L > V ? seqStart(tr) / (float)(L - V) : 0.0f));
        rfill(d, { tx, h.y, tw, h.h }, 4, alphaC(Theme::neon, 70));
        rstroke(d, { tx, h.y, tw, h.h }, 4, alphaC(Theme::neon, 200));
        forEachNote(tr, L, [&](int i, int, float len) {
            int x0 = h.x + (int)((long long)h.w * i / L);
            int x1 = h.x + (int)((long long)h.w * std::min((float)L, i + len) / L);
            fill(d, { x0, h.y + 2, std::max(2, x1 - x0), h.h - 4 }, alphaC(tr.color, 230));
        });
        int cur = (tr.type == ENGINE_ACID) ? tr.acidSeq->currentStep.load() : tr.fm4Seq->currentStep.load();
        if (cur >= 0) fill(d, { h.x + (int)((long long)h.w * cur / L), h.y, 2, h.h }, Theme::text);
    }

    // Kick: a row of 64 pads with a pitch lane below (semitone offset per
    // step), in the same panel / beat-grid style as the piano roll.
    void drawKickGrid(Draw& d, Track& tr)
    {
        fill(d, seqGridRect, Theme::panelBg);
        Box grid = seqGridRectDraw;
        const int V = Sequencer::STEPS;
        int L = seqPatternLen(tr);
        float cellW = seqCellW;
        int edit = seqState[tr.index].edit;
        Box pads = seqKickPadRect, lane = seqKickLaneRect;

        rfill(d, grid, 8, Theme::panelBg);
        rstroke(d, grid, 8, Theme::cardLine);
        for (int c = 4; c < V; c += 8) { // every second group of four steps is a little darker
            int x = grid.x + (int)(c * cellW);
            fill(d, { x, grid.y + 1, std::min((int)(4 * cellW), grid.x + grid.w - x), grid.h - 2 }, Theme::bg);
        }
        for (int c = 0; c <= V; ++c) {
            int x = grid.x + (int)(c * cellW);
            vline(d, x, grid.y, grid.h, alphaC(Theme::text, (c % 16 == 0) ? 40 : (c % 4 == 0) ? 26 : 10));
        }

        textR(d, "KICK", grid.x - 6, pads.y + pads.h / 2 - 4, 8, Theme::muted, true);
        for (int i = 0; i < V; ++i) {
            const Step& st = tr.kickSeq->steps[i];
            bool inLoop = i < L;
            Box r { grid.x + (int)(i * cellW) + 1, pads.y, std::max(3, (int)cellW - 2), pads.h };
            if (st.on) rfill(d, r, 3, inLoop ? tr.color : alphaC(tr.color, 70));
            else rfill(d, r, 3, alphaC(Theme::cell, inLoop ? 170 : 70));
            if (st.on && inLoop) fill(d, { r.x + 1, r.y + 2, r.w - 2, 2 }, alphaC(Theme::text, 90));
            if (st.on && st.note != 0) { // the pitch offset, written on the pad
                char nb[8];
                snprintf(nb, sizeof(nb), "%+d", st.note);
                text(d, nb, r.x + r.w / 2, r.y + r.h / 2 - 4, 8, inLoop ? Theme::bg : Theme::muted, true, true);
            }
            if (edit == i) rstroke(d, r, 3, Theme::text, 2);
            if (i % 4 == 0) {
                char nb[8];
                snprintf(nb, sizeof(nb), "%d", i + 1);
                text(d, nb, r.x + 1, grid.y + 8, 8, (i % 16 == 0) ? Theme::muted : Theme::faint);
            }
        }
        if (L < V) { // end of the loop
            int x = grid.x + (int)(L * cellW);
            vline(d, x, grid.y, grid.h, alphaC(Theme::neon, 160));
        }

        // pitch lane: bars up / down from the zero line; click or drag to set
        text(d, "PITCH", grid.x - 6, lane.y - 12, 8, Theme::faint, true, true);
        int mid = lane.y + lane.h / 2;
        fill(d, lane, alphaC(Theme::bg, 120));
        hline(d, lane.x, mid, lane.w, alphaC(Theme::text, 45));
        for (int semi : { 12, -12 }) {
            int y = mid - (int)(semi / 24.0f * (lane.h / 2 - 2));
            hline(d, lane.x, y, lane.w, alphaC(Theme::text, 14));
            char nb[8];
            snprintf(nb, sizeof(nb), "%+d", semi);
            text(d, nb, grid.x - 6, y - 4, 8, Theme::faint, true);
        }
        text(d, "0", grid.x - 6, mid - 4, 8, Theme::muted, true);
        for (int i = 0; i < V; ++i) {
            const Step& st = tr.kickSeq->steps[i];
            if (!st.on) continue;
            int bw = std::max(3, (int)cellW - 6);
            int bx = grid.x + (int)(i * cellW) + ((int)cellW - bw) / 2;
            int len = (int)(std::abs((int)st.note) / 24.0f * (lane.h / 2 - 2));
            Color c = alphaC(tr.color, i < L ? 215 : 80);
            if (st.note == 0) {
                fill(d, { bx, mid - 1, bw, 3 }, c);
            } else {
                int y0 = st.note > 0 ? mid - len : mid;
                rfill(d, { bx, y0, bw, std::max(2, len) }, 2, c);
            }
            if (st.note != 0 && (cellW >= 22 || edit == i)) {
                char nb[8];
                snprintf(nb, sizeof(nb), "%+d", st.note);
                int y0 = st.note > 0 ? mid - len : mid;
                text(d, nb, bx + bw / 2, st.note > 0 ? y0 - 11 : y0 + len + 3, 8, Theme::muted, true);
            }
        }

        // decay lane: the amp envelope of every hit, cut off by the next hit, so a
        // step that is short compared to the decay (or a long tail) is obvious
        Box wv = seqKickWaveRect;
        text(d, "DECAY", grid.x - 6, wv.y - 12, 8, Theme::faint, true, true);
        fill(d, wv, alphaC(Theme::bg, 120));
        int base = wv.y + wv.h - 2;
        hline(d, wv.x, base, wv.w, alphaC(Theme::text, 30));
        float eh = wv.h - 6.0f;
        Kick32v5& eng = *tr.kick;
        const float stepMs = 15000.0f / std::max(30.0f, transportBpm.load());
        const int used = (int)(L * cellW);
        for (int i = 0; i < L; ++i) {
            if (!tr.kickSeq->steps[i].on) continue;
            int next = i + 1; // the next hit cuts this one off
            while (next < L && !tr.kickSeq->steps[next].on) ++next;
            int x0 = (int)(i * cellW), x1 = std::min(used, (int)(next * cellW));
            int py = base;
            for (int x = x0; x < x1; ++x) {
                float ms = (x - x0) / cellW * stepMs;
                int y = base - (int)(std::clamp(eng.ampAt(ms), 0.0f, 1.0f) * eh);
                d.line({ wv.x + x, base }, { wv.x + x, y }, { alphaC(tr.color, 70) });
                if (x > x0) d.line({ wv.x + x - 1, py }, { wv.x + x, y }, { alphaC(tr.color, 230) });
                py = y;
            }
            if (x1 < used) // a following hit cuts it off
                d.line({ wv.x + x1, py }, { wv.x + x1, base }, { alphaC(tr.color, 230) });
        }
    }

    void drawSynthGrid(Draw& d, Track& tr)
    {
        Box g = seqGridRect;
        fill(d, g, Theme::panelBg);
        Box grid = seqGridRectDraw;
        Box scroll = seqScrollRect;
        int base = seqState[tr.index].base;
        int rows = seqRows;
        float cellH = seqCellH;
        float cellW = seqCellW;

        rfill(d, grid, 8, Theme::panelBg);
        rstroke(d, grid, 8, Theme::cardLine);
        for (int row = 0; row < rows; ++row) {
            int midi = base + (rows - 1 - row);
            int k = ((midi % 12) + 12) % 12;
            bool black = (k == 1 || k == 3 || k == 6 || k == 8 || k == 10);
            int y = grid.y + (int)(row * cellH);
            if (black) fill(d, { grid.x, y, grid.w, (int)std::ceil(cellH) }, Theme::bg);
            bool isC = k == 0;
            hline(d, grid.x, y, grid.w, alphaC(Theme::text, isC ? 26 : 9));
            if (isC || cellH >= 12) {
                char nb[8];
                noteName(midi, nb, sizeof(nb));
                text(d, nb, grid.x - 6, y + (int)(cellH * 0.5f) - 4, 8,
                    isC ? Theme::neon : (black ? Theme::faint : Theme::muted), true, isC);
            }
        }
        const int V = seqVisible(tr);
        for (int c = 0; c <= V; ++c) {
            int x = grid.x + (int)(c * cellW);
            vline(d, x, grid.y, grid.h, alphaC(Theme::text, (c % 16 == 0) ? 40 : (c % 4 == 0) ? 26 : 10));
        }

        int plen = seqPatternLen(tr);
        int startStep = seqStart(tr);
        int edit = seqState[tr.index].edit;
        // One note is drawn as a main segment [i, i+len) and, when it runs past
        // the end of the pattern, a faded tail that restarts at step 0.
        auto drawSteps = [&](auto& steps, int count) {
            auto seg = [&](const auto& s, int i, float c0, float c1, bool tail) {
                float col0 = std::max(0.0f, c0 - startStep), col1 = std::min((float)V, c1 - startStep);
                if (col1 <= col0) return;
                int off = (int)s.note - base;
                if (off < 0 || off >= rows) return;
                int ny = grid.y + (int)((rows - 1 - off) * cellH) + 1;
                int nx = grid.x + (int)(col0 * cellW) + 1;
                int nw = std::max(4, (int)((col1 - col0) * cellW) - 2);
                int nh = std::max(4, (int)cellH - 2);
                if (nx + nw > grid.x + grid.w) nw = grid.x + grid.w - nx;
                Color c = s.accent ? Theme::amber : (s.slide ? Theme::cyan : tr.color);
                int vh = std::clamp((int)(nh * s.velocity), 2, nh);
                if (vh >= nh - 1) { // full velocity: one solid rounded note
                    rfill(d, { nx, ny, nw, nh }, 3, tail ? alphaC(c, 110) : c);
                } else { // dim body, with the velocity as a rounded fill from the bottom
                    rfill(d, { nx, ny, nw, nh }, 3, alphaC(c, tail ? 45 : 80));
                    rfill(d, { nx, ny + nh - vh, nw, vh }, 3, tail ? alphaC(c, 110) : c);
                }
                if (edit == i) rstroke(d, { nx - 1, ny - 1, nw + 2, nh + 2 }, 4, Theme::text);
                if (!tail && i < ZIC_SEQ_STEPS && seqSel[tr.index][i])
                    rstroke(d, { nx - 2, ny - 2, nw + 4, nh + 4 }, 5, Theme::neon, 2);
                if (tail && nw > 10) text(d, "<", nx + 5, ny + nh / 2 - 4, 8, Theme::bg, true, true);
                if (!tail && s.slide && nw > 16) text(d, ">", nx + nw - 8, ny + nh / 2 - 4, 8, Theme::bg, true, true);
                if (!tail && s.accent) rfill(d, { nx + nw - 6, ny + 3, 3, 3 }, 1, Color { 90, 40, 10, 255 });
            };
            for (int i = 0; i < count; ++i) {
                const auto& s = steps[i];
                if (!s.on) continue;
                float end = (float)i + s.length;
                seg(s, i, (float)i, std::min(end, (float)count), false);
                if (end > (float)count) seg(s, i, 0.0f, std::min(end - (float)count, (float)i), true);
            }
        };
        if (tr.type == ENGINE_ACID) drawSteps(tr.acidSeq->steps, plen);
        else drawSteps(tr.fm4Seq->steps, plen);

        drawHScroll(d, tr);
        // vertical scrollbar over the whole note range, with a mark per note
        rfill(d, scroll, 4, Theme::cell);
        rstroke(d, scroll, 4, Theme::cardLine);
        int total = 128, view = rows;
        int scrollable = std::max(1, total - view);
        float th = std::max(18.0f, scroll.h * view / (float)total);
        float tp = std::clamp((127 - view - base) / (float)scrollable, 0.0f, 1.0f);
        int thumbY = scroll.y + (int)(tp * (scroll.h - th));
        rfill(d, { scroll.x, thumbY, scroll.w, (int)th }, 4, alphaC(Theme::neon, 70));
        rstroke(d, { scroll.x, thumbY, scroll.w, (int)th }, 4, alphaC(Theme::neon, 200));
        forEachNote(tr, plen, [&](int, int note, float) {
            float bn = note - view / 2.0f; // the thumb position that centres this note
            float t = std::clamp((127 - view - bn) / (float)scrollable, 0.0f, 1.0f);
            int y = scroll.y + (int)(t * (scroll.h - th) + th * 0.5f);
            fill(d, { scroll.x + 1, y - 1, scroll.w - 2, 2 }, alphaC(tr.color, 240));
        });
    }

    void drawSeqOverlay(Draw& d)
    {
        Track& tr = *tracks[selectedTrack.load()];
        if (seqMarquee) {
            int gx0 = seqGridRectDraw.x, gy0 = seqGridRectDraw.y;
            int gx1 = gx0 + seqGridRectDraw.w, gy1 = gy0 + seqGridRectDraw.h;
            int x0 = std::clamp(std::min(seqMarqueeStart.x, seqMarqueeCur.x), gx0, gx1);
            int y0 = std::clamp(std::min(seqMarqueeStart.y, seqMarqueeCur.y), gy0, gy1);
            int x1 = std::clamp(std::max(seqMarqueeStart.x, seqMarqueeCur.x), gx0, gx1);
            int y1 = std::clamp(std::max(seqMarqueeStart.y, seqMarqueeCur.y), gy0, gy1);
            if (x1 > x0 && y1 > y0) {
                fill(d, { x0, y0, x1 - x0, y1 - y0 }, alphaC(Theme::neon, 18));
                rstroke(d, { x0, y0, x1 - x0, y1 - y0 }, 2, alphaC(Theme::neon, 200));
            }
        }
        if (tr.type == ENGINE_KICK) {
            int cur = tr.kickSeq->current.load();
            if (cur < 0 || cur >= Sequencer::STEPS) return;
            int x = seqGridRectDraw.x + (int)(cur * seqCellW);
            fill(d, { x, seqGridRectDraw.y, std::max(2, (int)seqCellW), seqGridRectDraw.h }, alphaC(Theme::neon, 22));
            vline(d, x, seqGridRectDraw.y, seqGridRectDraw.h, alphaC(Theme::neon, 170));
        } else if (tr.type == ENGINE_RACK) {
            int cur = tr.rackSeq->currentStep.load();
            int V = seqVisible(tr);
            if (cur < 0 || cur >= V) return;
            int x = seqGridRectDraw.x + (int)(cur * seqCellW);
            fill(d, { x, seqGridRectDraw.y, std::max(2, (int)seqCellW), seqGridRectDraw.h }, alphaC(Theme::neon, 22));
            vline(d, x, seqGridRectDraw.y, seqGridRectDraw.h, alphaC(Theme::neon, 170));
        } else {
            int cur = (tr.type == ENGINE_ACID) ? tr.acidSeq->currentStep.load() : tr.fm4Seq->currentStep.load();
            int V = seqVisible(tr);
            int col = cur - seqStart(tr);
            if (cur < 0 || col < 0 || col >= V) return;
            int x = seqGridRectDraw.x + (int)(col * seqCellW);
            int cw = (int)seqCellW;
            fill(d, { x, seqGridRectDraw.y, cw, seqGridRectDraw.h }, alphaC(Theme::neon, 22));
            vline(d, x, seqGridRectDraw.y, seqGridRectDraw.h, alphaC(Theme::neon, 170));
        }
    }

    // ------------------------------------------------------------ master view
    void drawMaster(Draw& d)
    {
        Box a = layout.content;
        fill(d, a, Theme::panelBg);
        masterAnim += 0.02f;

        if (icoAudio) icoAudio({ a.x + 36, a.y + 18 }, { 24, 24 }, Theme::cyan);
        text(d, "MASTER", a.x + 68, a.y + 20, 24, Theme::text, false, true);
        text(d, "master bus  -  volume, delay, reverb", a.x + 70, a.y + 52, 8, Theme::muted);
        hline(d, a.x + 68, a.y + 72, 44, Theme::cyan);

        int gap = 20, margin = 36;
        int cardW = std::clamp((a.w - 2 * margin - 2 * gap) / 3, 220, 400);
        int totalW = cardW * 3 + gap * 2;
        int left = a.x + (a.w - totalW) / 2;
        int contentTop = a.y + 96;
        int contentBottom = a.y + a.h - 40;
        int cardH = std::min(std::clamp((int)(a.h * 0.40f), 320, 400), contentBottom - contentTop);
        int top = contentTop + std::max(0, (contentBottom - contentTop - cardH) / 2);
        Box cards[3];
        for (int i = 0; i < 3; ++i) cards[i] = { left + i * (cardW + gap), top, cardW, cardH };

        auto card = [&](int i, const char* title, const char* sub, Color c) {
            Box& r = cards[i];
            rfill(d, r, 12, Theme::card);
            rstroke(d, r, 12, Theme::cardLine);
            rfill(d, { r.x + 16, r.y, r.w - 32, 3 }, 2, alphaC(c, 150));
            text(d, title, r.x + 20, r.y + 14, 12, c, false, true);
            text(d, sub, r.x + 20, r.y + 32, 8, Theme::muted);
            hline(d, r.x + 20, r.y + 54, r.w - 40, Theme::cardLine);
        };

        // ---- output
        card(0, "OUTPUT", "master level", Theme::cyan);
        {
            Box& c = cards[0];
            char pct[16];
            snprintf(pct, sizeof(pct), "%d%%", (int)std::lround(masterVolume.load() * 100));
            text(d, pct, c.x + 20, c.y + 66, 24, Theme::text, false, true);
            text(d, "MASTER VOLUME", c.x + 20, c.y + 102, 8, Theme::muted, false, true);
            masterPanelVolRect = { c.x + 20, c.y + 122, c.w - 40, 10 };
            fill(d, masterPanelVolRect, Theme::cell);
            fill(d, { masterPanelVolRect.x, masterPanelVolRect.y,
                        (int)(masterPanelVolRect.w * masterVolume.load()), masterPanelVolRect.h }, Theme::cyan);
            text(d, "OUTPUT", c.x + 20, c.y + 156, 8, Theme::muted, false, true);
            masterPanelMeterRect = { c.x + 20, c.y + 176, c.w - 40, 12 };
            fill(d, masterPanelMeterRect, Theme::cell);
        }

        // ---- delay: an echo train (spacing = TIME, tail = FDBK, height = LEVEL)
        card(1, "DELAY", "master send effect", Theme::amber);
        {
            Box& c = cards[1];
            Box v { c.x + 20, c.y + 64, c.w - 40, 86 };
            float baseY = v.y + v.h * 0.82f;
            float time = fxDelayTime.load(), fb = fxDelayFeedback.load(), level = fxDelayLevel.load();
            int taps = 4 + (int)std::lround(time * 6.0f);
            float step = v.w / (taps + 1.0f);
            float maxH = v.h * 0.82f * (0.35f + 0.65f * level);
            int phase = taps > 0 ? (int)(masterAnim * (2.0f + 6.0f * time)) % taps : 0;
            text(d, "ECHO TAPS", v.x, c.y + 58, 8, Theme::faint, false, true);
            hline(d, v.x, (int)baseY, v.w, alphaC(Theme::text, 14));
            for (int i = 0; i < taps; ++i) {
                float decay = std::pow(std::max(0.05f, fb), i * 0.85f);
                float h = maxH * decay;
                int x = v.x + (int)(step * (i + 0.7f));
                bool hi = i == phase;
                Color col = hi ? Color { 255, 220, 150, 255 } : Theme::amber;
                if (hi) rfill(d, { x - 8, (int)(baseY - h - 3), 16, (int)(h + 6) }, 7, alphaC(Theme::amber, 26));
                rfill(d, { x - 2, (int)(baseY - h), 5, (int)h }, 2, alphaC(col, (int)(60 + 175 * decay)));
                d.filledCircle({ x, (int)(baseY - h) }, hi ? 4 : 2, { alphaC(col, (int)(90 + 160 * decay)) });
            }
        }

        // ---- reverb: a diffuse decaying cloud
        card(2, "REVERB", "master send effect", Theme::violet);
        {
            Box& c = cards[2];
            Box v { c.x + 20, c.y + 64, c.w - 40, 86 };
            float baseY = v.y + v.h * 0.82f;
            float size = fxReverbSize.load(), level = fxReverbLevel.load();
            float maxH = v.h * 0.82f * (0.35f + 0.65f * level);
            int bars = std::max(28, v.w / 3);
            text(d, "DIFFUSE TAIL", v.x, c.y + 58, 8, Theme::faint, false, true);
            hline(d, v.x, (int)baseY, v.w, alphaC(Theme::text, 14));
            for (int i = 0; i < bars; ++i) {
                float u = bars > 1 ? i / (float)(bars - 1) : 0.0f;
                float env = std::exp(-u * (1.0f + (1.0f - size) * 5.5f));
                float rnd = std::fabs(std::sin(i * 12.9898f + 4.1414f) * 43758.5453f);
                rnd -= std::floor(rnd);
                float shimmer = 0.78f + 0.22f * std::sin(masterAnim * 1.7f + i * 0.55f);
                float h = maxH * env * (0.30f + 0.70f * rnd) * shimmer;
                int x = v.x + i * (v.w / std::max(1, bars - 1));
                rfill(d, { x - 2, (int)(baseY - h - 2), 4, (int)(h + 4) }, 2, alphaC(Theme::violet, (int)(12 + 38 * env)));
                rfill(d, { x - 1, (int)(baseY - h), 2, (int)h }, 1, alphaC(Theme::violet, (int)(35 + 170 * env)));
            }
        }

        // ---- knobs
        {
            int cy = cards[1].y + cards[1].h - 92;
            int step = cards[1].w / 3;
            drawMasterKnob(d, 0, cards[1].x + step / 2, cy, "TIME", Theme::amber);
            drawMasterKnob(d, 1, cards[1].x + step + step / 2, cy, "FDBK", Theme::amber);
            drawMasterKnob(d, 2, cards[1].x + step * 2 + step / 2, cy, "LEVEL", Theme::amber);
            int ry = cards[2].y + cards[2].h - 92;
            drawMasterKnob(d, 3, cards[2].x + cards[2].w * 30 / 100, ry, "SIZE", Theme::violet);
            drawMasterKnob(d, 4, cards[2].x + cards[2].w * 70 / 100, ry, "LEVEL", Theme::violet);
        }
        text(d, "click / drag / wheel to adjust  /  M or a track row to leave",
            a.x + 38, a.y + a.h - 24, 8, Theme::faint);
    }

    void drawMasterKnob(Draw& d, int idx, int cx, int cy, const char* label, Color c)
    {
        masterFxRect[idx] = { cx - 44, cy - 44, 88, 104 };
        float n = fxParam(idx).load();
        bool hot = masterFxRect[idx].contains(mousePos);
        char buf[16];
        snprintf(buf, sizeof(buf), "%.0f%%", n * 100.0f);
        drawKnob(d, cx, cy, 27, n, -1.0f, c, false, label, buf, hot);
    }

    void drawMasterOverlay(Draw& d)
    {
        float lvl = std::clamp(masterMeter.load() * 0.82f, 0.0f, 1.0f);
        if (lvl > 0.01f) {
            Color mc = lvl > 0.92f ? Theme::red : (lvl > 0.7f ? Theme::amber : Theme::cyan);
            fill(d, { masterPanelMeterRect.x, masterPanelMeterRect.y,
                        (int)(masterPanelMeterRect.w * lvl), masterPanelMeterRect.h }, mc);
        }
    }

    // ------------------------------------------------------------ sidebar input
    void sidebarPressed(Point p, sf::Mouse::Button button, bool shift)
    {
        if (cpuRect.contains(p)) { openMonitor(); return; }
        if (playBtnRect.contains(p)) { transportPlaying = !transportPlaying.load(); chromeDirty = true; return; }
        if (bpmMinusRect.contains(p)) { transportBpm = std::max(60.0f, transportBpm.load() - (shift ? 10.0f : 1.0f)); chromeDirty = true; return; }
        if (bpmPlusRect.contains(p)) { transportBpm = std::min(300.0f, transportBpm.load() + (shift ? 10.0f : 1.0f)); chromeDirty = true; return; }
        if (bpmBoxRect.contains(p)) { transportBpm = std::clamp(transportBpm.load() + (shift ? 10.0f : 1.0f), 60.0f, 300.0f); chromeDirty = true; return; }
        if (masterVolRect.contains(p)) {
            masterVolume = std::clamp((p.x - masterVolRect.x) / (float)std::max(1, masterVolRect.w), 0.0f, 1.0f);
            dragKind = DragMasterVol;
            chromeDirty = true;
            return;
        }
        if (masterRowRect.contains(p)) { masterView = true; fullRedraw = true; return; }
        for (int i = 0; i < TRACK_COUNT; ++i) {
            if (trackCogRect[i].contains(p)) { engineMenuTrack = i; fullRedraw = true; return; }
            if (trackMuteRect[i].contains(p)) { tracks[i]->mute = !tracks[i]->mute; chromeDirty = true; return; }
            if (trackSoloRect[i].contains(p)) { tracks[i]->solo = !tracks[i]->solo; chromeDirty = true; return; }
            if (trackVolRect[i].contains(p)) {
                dragKind = DragVolume;
                dragTrack = i;
                tracks[i]->volume = std::clamp((p.x - trackVolRect[i].x) / (float)std::max(1, trackVolRect[i].w), 0.0f, 1.0f);
                chromeDirty = true;
                return;
            }
            if (trackRowRect[i].contains(p)) {
                selectedTrack = i;
                if (masterView.exchange(false)) fullRedraw = true;
                chromeDirty = panelDirty = seqDirty = true;
                return;
            }
        }
        (void)button;
    }

    void sidebarWheel(Point p, float dir, bool shift)
    {
        for (int i = 0; i < TRACK_COUNT; ++i) {
            if (trackRowRect[i].contains(p) || trackVolRect[i].contains(p)) {
                tracks[i]->volume = std::clamp(tracks[i]->volume + dir * 0.05f * (shift ? 4.0f : 1.0f), 0.0f, 1.0f);
                chromeDirty = true;
                return;
            }
        }
        if (bpmBoxRect.contains(p) || bpmMinusRect.contains(p) || bpmPlusRect.contains(p)) {
            transportBpm = std::clamp(transportBpm.load() + (dir > 0 ? 1.0f : -1.0f) * (shift ? 10.0f : 1.0f), 60.0f, 300.0f);
            chromeDirty = true;
            return;
        }
        if (masterRowRect.contains(p)) {
            masterVolume = std::clamp(masterVolume.load() + dir * 0.03f * (shift ? 5.0f : 1.0f), 0.0f, 1.0f);
            chromeDirty = true;
        }
    }

    // ------------------------------------------------------------ master input
    void masterPressed(Point p, sf::Mouse::Button button, bool shift)
    {
        if (masterPanelVolRect.contains(p)) {
            masterVolume = std::clamp((p.x - masterPanelVolRect.x) / (float)std::max(1, masterPanelVolRect.w), 0.0f, 1.0f);
            dragKind = DragMasterVol;
            masterDirty = true;
            return;
        }
        for (int i = 0; i < 5; ++i) {
            if (masterFxRect[i].contains(p)) {
                dragKind = DragMasterKnob;
                dragFx = i;
                dragStartY = (float)p.y;
                dragStartNorm = fxParam(i).load();
                masterDirty = true;
                return;
            }
        }
        (void)button;
        (void)shift;
    }

    void masterWheel(Point p, float dir, bool shift)
    {
        if (masterPanelVolRect.contains(p)) {
            masterVolume = std::clamp(masterVolume.load() + dir * 0.03f * (shift ? 5.0f : 1.0f), 0.0f, 1.0f);
            masterDirty = true;
            return;
        }
        for (int i = 0; i < 5; ++i) {
            if (masterFxRect[i].contains(p)) {
                fxParam(i) = std::clamp(fxParam(i).load() + dir * (shift ? 0.10f : 0.03f), 0.0f, 1.0f);
                masterDirty = true;
                return;
            }
        }
    }

    // ------------------------------------------------------------ sequencer input
    template <typename Fn>
    static void withStep(Track& tr, int i, Fn&& fn)
    {
        if (tr.type == ENGINE_ACID) fn(tr.acidSeq->steps[i]);
        else fn(tr.fm4Seq->steps[i]);
    }

    int seqPatternLen(Track& tr) const
    {
        int len = tr.type == ENGINE_KICK ? tr.kickSeq->patternLength
            : tr.type == ENGINE_RACK     ? tr.rackSeq->patternLength
                                         : (tr.type == ENGINE_ACID ? tr.acidSeq->patternLength : tr.fm4Seq->patternLength);
        return std::clamp(len, 1, 64);
    }

    int seqStepAt(Point p, int& noteOut) const
    {
        Track& tr = *tracks[selectedTrack.load()];
        int V = seqVisible(tr), L = seqPatternLen(tr);
        if (tr.type == ENGINE_KICK) {
            if (!seqKickPadRect.contains(p)) return -1;
            noteOut = 0;
            int i = std::clamp((int)((p.x - seqGridRectDraw.x) / seqCellW), 0, V - 1);
            return i < L ? i : -1;
        }
        if (!seqGridRectDraw.contains(p)) return -1;
        int col = std::clamp((int)((p.x - seqGridRectDraw.x) / seqCellW), 0, V - 1);
        int fromBottom = (int)((seqGridRectDraw.y + seqGridRectDraw.h - p.y) / seqCellH);
        noteOut = std::clamp(seqState[tr.index].base + fromBottom, 0, 127);
        int i = seqStart(tr) + col;
        return i < L ? i : -1;
    }

    // kick pitch lane: step under x, semitone offset under y
    bool kickLaneAt(Point p, int& step, int& semi, bool anywhere = false) const
    {
        Track& tr = *tracks[selectedTrack.load()];
        if (!anywhere && !seqKickLaneRect.contains(p)) return false;
        step = std::clamp((int)((p.x - seqGridRectDraw.x) / seqCellW), 0, Sequencer::STEPS - 1);
        if (step >= seqPatternLen(tr)) return false;
        float half = seqKickLaneRect.h / 2.0f - 2.0f;
        float mid = seqKickLaneRect.y + seqKickLaneRect.h / 2.0f;
        semi = std::clamp((int)std::lround((mid - p.y) / half * 24.0f), -24, 24);
        return true;
    }

    // find a note rectangle under the cursor (synth piano roll), including the
    // wrapped tail of a note that runs past the end of the pattern
    bool synthNoteUnder(Point p, int& found) const
    {
        if (!seqGridRectDraw.contains(p)) return false;
        Track& tr = *tracks[selectedTrack.load()];
        const SeqState& st = seqState[tr.index];
        int V = seqVisible(tr), L = seqPatternLen(tr);
        int fromBottom = (int)((seqGridRectDraw.y + seqGridRectDraw.h - p.y) / seqCellH);
        int note = std::clamp(st.base + fromBottom, 0, 127);
        float clickStep = seqStart(tr) + (p.x - seqGridRectDraw.x) / seqCellW;
        for (int i = 0; i < L; ++i) {
            bool hit = false;
            auto test = [&](const auto& steps) {
                const auto& s = steps[i];
                if (!s.on || s.note != note) return;
                float end = (float)i + s.length;
                if (clickStep >= (float)i && clickStep < std::min(end, (float)L)) hit = true;
                else if (end > (float)L && clickStep < std::min(end - (float)L, (float)i)) hit = true;
            };
            if (tr.type == ENGINE_ACID) test(tr.acidSeq->steps); else test(tr.fm4Seq->steps);
            if (hit) { found = i; return true; }
        }
        return false;
    }

    // ------------------------------------------- selection / clipboard / undo-redo
    SeqStepData seqGetStep(Track& tr, int i) const
    {
        SeqStepData out { false, 60, 1.0f, 0.8f, false, false };
        withStep(tr, i, [&](const auto& s) {
            out.on = s.on; out.note = (uint8_t)s.note; out.length = s.length;
            out.velocity = s.velocity; out.accent = s.accent; out.slide = s.slide;
        });
        return out;
    }

    void seqPutStep(Track& tr, int i, const SeqStepData& d)
    {
        withStep(tr, i, [&](auto& s) {
            s.on = d.on; s.note = (uint8_t)d.note; s.length = d.length;
            s.velocity = d.velocity; s.accent = d.accent; s.slide = d.slide;
        });
    }

    SeqSnapshot seqCapture(Track& tr) const
    {
        SeqSnapshot snap {};
        for (int i = 0; i < ZIC_SEQ_STEPS; ++i) snap.steps[i] = seqGetStep(tr, i);
        return snap;
    }

    void seqSnapshot(Track& tr)
    {
        if (tr.type != ENGINE_ACID && tr.type != ENGINE_FM4) return;
        auto& u = seqUndoHist[tr.index];
        u.push_back(seqCapture(tr));
        if (u.size() > 100) u.erase(u.begin());
        seqRedoHist[tr.index].clear();
    }

    void seqRestore(Track& tr, const SeqSnapshot& snap)
    {
        for (int i = 0; i < ZIC_SEQ_STEPS; ++i) seqPutStep(tr, i, snap.steps[i]);
        seqClearSelection(tr);
        seqState[tr.index].edit = -1;
        seqDirty = true;
    }

    void seqDoUndo(Track& tr)
    {
        auto& u = seqUndoHist[tr.index];
        if (u.empty()) return;
        auto& r = seqRedoHist[tr.index];
        r.push_back(seqCapture(tr));
        if (r.size() > 100) r.erase(r.begin());
        SeqSnapshot snap = u.back();
        u.pop_back();
        seqRestore(tr, snap);
    }

    void seqDoRedo(Track& tr)
    {
        auto& r = seqRedoHist[tr.index];
        if (r.empty()) return;
        auto& u = seqUndoHist[tr.index];
        u.push_back(seqCapture(tr));
        if (u.size() > 100) u.erase(u.begin());
        SeqSnapshot snap = r.back();
        r.pop_back();
        seqRestore(tr, snap);
    }

    void seqClearSelection(Track& tr)
    {
        for (int i = 0; i < ZIC_SEQ_STEPS; ++i) seqSel[tr.index][i] = false;
    }

    bool seqAnySelected(Track& tr) const
    {
        for (int i = 0; i < ZIC_SEQ_STEPS; ++i) if (seqSel[tr.index][i]) return true;
        return false;
    }

    int seqFirstSelected(Track& tr) const
    {
        for (int i = 0; i < ZIC_SEQ_STEPS; ++i) if (seqSel[tr.index][i]) return i;
        return -1;
    }

    // Is a step already present at this absolute column (its own slot, or the
    // body of a longer note that covers it)?
    bool seqColumnOccupied(Track& tr, int col) const
    {
        int L = seqPatternLen(tr);
        for (int i = 0; i < L; ++i) {
            SeqStepData d = seqGetStep(tr, i);
            if (!d.on) continue;
            int span = std::max(1, (int)std::ceil(d.length));
            if (col >= i && col < i + span) return true;
        }
        return false;
    }

    void seqUpdateMarquee(Track& tr)
    {
        seqClearSelection(tr);
        int rows = seqRows, V = seqVisible(tr), start = seqStart(tr);
        int base = seqState[tr.index].base;
        float x0 = (float)std::min(seqMarqueeStart.x, seqMarqueeCur.x);
        float x1 = (float)std::max(seqMarqueeStart.x, seqMarqueeCur.x);
        float y0 = (float)std::min(seqMarqueeStart.y, seqMarqueeCur.y);
        float y1 = (float)std::max(seqMarqueeStart.y, seqMarqueeCur.y);
        int L = seqPatternLen(tr);
        for (int i = 0; i < L; ++i) {
            SeqStepData d = seqGetStep(tr, i);
            if (!d.on) continue;
            int off = (int)d.note - base;
            if (off < 0 || off >= rows) continue;
            float c0 = std::max(0.0f, (float)i - start);
            float c1 = std::min((float)V, (float)i + d.length - start);
            if (c1 <= c0) continue;
            float nx = seqGridRectDraw.x + c0 * seqCellW;
            float ny = seqGridRectDraw.y + (rows - 1 - off) * seqCellH;
            float nw = (c1 - c0) * seqCellW;
            if (nx < x1 && nx + nw > x0 && ny < y1 && ny + seqCellH > y0) seqSel[tr.index][i] = true;
        }
    }

    void seqCopy(Track& tr)
    {
        seqClipboard.clear();
        bool haveSel = seqAnySelected(tr);
        int edit = seqState[tr.index].edit;
        int L = seqPatternLen(tr);
        if (!haveSel && (edit < 0 || edit >= L)) return;
        int minCol = haveSel ? ZIC_SEQ_STEPS : edit;
        if (haveSel) {
            for (int i = 0; i < L; ++i) if (seqSel[tr.index][i]) minCol = std::min(minCol, i);
        }
        for (int i = 0; i < L; ++i) {
            bool take = haveSel ? seqSel[tr.index][i] : (i == edit);
            SeqStepData d = seqGetStep(tr, i);
            if (!take || !d.on) continue;
            seqClipboard.push_back({ i - minCol, d });
        }
    }

    void seqPaste(Track& tr)
    {
        if (seqClipboard.empty() || (tr.type != ENGINE_ACID && tr.type != ENGINE_FM4)) return;
        int L = seqPatternLen(tr);
        auto fits = [&](int base) {
            for (const auto& c : seqClipboard) {
                int idx = base + c.first;
                if (idx < 0 || idx >= L || seqColumnOccupied(tr, idx)) return false;
            }
            return true;
        };
        // Paste into the first free region, starting just after the selection
        // so copying a group of steps duplicates it in the next free space.
        int origin = seqStart(tr), lastSel = -1;
        for (int i = 0; i < L; ++i) if (seqSel[tr.index][i]) lastSel = i;
        if (lastSel >= 0) origin = (lastSel + 1) % L;
        int base = -1;
        for (int off = 0; off < L; ++off) {
            int b = (origin + off) % L;
            if (fits(b)) { base = b; break; }
        }
        if (base < 0) return;
        seqSnapshot(tr);
        seqClearSelection(tr);
        int first = -1;
        for (const auto& c : seqClipboard) {
            int idx = base + c.first;
            SeqStepData d = c.second;
            d.on = true;
            seqPutStep(tr, idx, d);
            seqSel[tr.index][idx] = true;
            if (first < 0) first = idx;
        }
        if (first >= 0) seqState[tr.index].edit = first;
        seqDirty = true;
    }

    int seqSelectedCount(Track& tr) const
    {
        int n = 0;
        for (int i = 0; i < ZIC_SEQ_STEPS; ++i) if (seqSel[tr.index][i]) ++n;
        return n;
    }

    void seqDragUndoOnce(Track& tr)
    {
        if (seqDragUndoPushed) return;
        seqSnapshot(tr);
        seqDragUndoPushed = true;
    }

    // Move every selected step by dCol columns and dNote semitones. Refuse the
    // whole move if a destination leaves the pattern or lands on an unselected
    // step, so a block never destroys other notes.
    void seqDragMove(Track& tr, int dCol, int dNote)
    {
        if (dCol == seqDragDCol && dNote == seqDragDNote && seqDragUndoPushed) return;
        int L = seqPatternLen(tr);
        bool inSel[ZIC_SEQ_STEPS] = {};
        for (int i : seqDragSel) if (i >= 0 && i < ZIC_SEQ_STEPS) inSel[i] = true;
        for (int i : seqDragSel) {
            const SeqStepData& b = seqDragBase.steps[i];
            if (!b.on) continue;
            int ni = i + dCol;
            int nn = (int)b.note + dNote;
            if (ni < 0 || ni >= L || nn < 0 || nn > 127) return;
            if (!inSel[ni] && seqDragBase.steps[ni].on) return;
        }
        if (!seqDragUndoPushed && dCol == 0 && dNote == 0) return;
        seqDragUndoOnce(tr);
        for (int i = 0; i < ZIC_SEQ_STEPS; ++i) seqPutStep(tr, i, seqDragBase.steps[i]);
        for (int i : seqDragSel) {
            SeqStepData d = seqGetStep(tr, i);
            d.on = false;
            seqPutStep(tr, i, d);
        }
        seqClearSelection(tr);
        for (int i : seqDragSel) {
            SeqStepData d = seqDragBase.steps[i];
            if (!d.on) continue;
            int ni = i + dCol;
            d.note = (uint8_t)std::clamp((int)d.note + dNote, 0, 127);
            seqPutStep(tr, ni, d);
            seqSel[tr.index][ni] = true;
        }
        seqDragDCol = dCol;
        seqDragDNote = dNote;
        if (!seqDragSel.empty())
            seqState[tr.index].edit = std::clamp(seqDragSel.front() + dCol, 0, L - 1);
        seqDirty = true;
    }

    void seqDragResize(Track& tr, int i, float dx)
    {
        if (i < 0 || i >= seqPatternLen(tr)) return;
        SeqStepData base = seqDragBase.steps[i];
        if (!base.on) return;
        float len = std::clamp(base.length + dx / seqCellW, 0.1f, seqMaxLen(tr));
        SeqStepData cur = seqGetStep(tr, i);
        if (std::fabs(cur.length - len) < 0.0005f) return;
        seqDragUndoOnce(tr);
        cur.length = len;
        seqPutStep(tr, i, cur);
        seqDirty = true;
    }

    // Move the current multi-selection by whole columns / semitones (arrow
    // keys). Same rules as a drag-move: refuse moves that would leave the
    // pattern or land on an unselected step.
    void seqMoveSelected(Track& tr, int dCol, int dNote)
    {
        std::vector<int> sel;
        for (int i = 0; i < ZIC_SEQ_STEPS; ++i)
            if (seqSel[tr.index][i]) sel.push_back(i);
        if (sel.size() < 2) return;
        SeqSnapshot base = seqCapture(tr);
        int L = seqPatternLen(tr);
        bool inSel[ZIC_SEQ_STEPS] = {};
        for (int i : sel) inSel[i] = true;
        for (int i : sel) {
            const SeqStepData& b = base.steps[i];
            if (!b.on) continue;
            int ni = i + dCol;
            int nn = (int)b.note + dNote;
            if (ni < 0 || ni >= L || nn < 0 || nn > 127) return;
            if (!inSel[ni] && base.steps[ni].on) return;
        }
        seqSnapshot(tr);
        for (int i = 0; i < ZIC_SEQ_STEPS; ++i) seqPutStep(tr, i, base.steps[i]);
        for (int i : sel) {
            SeqStepData d = seqGetStep(tr, i);
            d.on = false;
            seqPutStep(tr, i, d);
        }
        seqClearSelection(tr);
        int first = -1;
        for (int i : sel) {
            SeqStepData d = base.steps[i];
            if (!d.on) continue;
            int ni = i + dCol;
            d.note = (uint8_t)std::clamp((int)d.note + dNote, 0, 127);
            seqPutStep(tr, ni, d);
            seqSel[tr.index][ni] = true;
            if (first < 0) first = ni;
        }
        if (first >= 0) seqState[tr.index].edit = first;
        seqDirty = true;
    }

    // Delete every selected step (or the last edited step if nothing is
    // selected). One undo entry covers the whole deletion.
    void seqDeleteSelected(Track& tr)
    {
        int L = seqPatternLen(tr);
        std::vector<int> targets;
        for (int i = 0; i < L; ++i)
            if (seqSel[tr.index][i]) targets.push_back(i);
        if (targets.empty()) {
            int e = seqState[tr.index].edit;
            if (e >= 0 && e < L) targets.push_back(e);
        }
        bool any = false;
        for (int i : targets)
            if (seqGetStep(tr, i).on) { any = true; break; }
        if (!any) return;
        seqSnapshot(tr);
        for (int i : targets) {
            SeqStepData d = seqGetStep(tr, i);
            d.on = false;
            seqPutStep(tr, i, d);
        }
        seqClearSelection(tr);
        seqState[tr.index].edit = -1;
        seqDirty = true;
    }

    void seqPressed(Point p, sf::Mouse::Button button, bool shift)
    {
        Track& tr = *tracks[selectedTrack.load()];
        SeqState& st = seqState[tr.index];
        if (tr.type == ENGINE_RACK) { rackPressed(p, button, shift); return; }

        if (seqBtn16.contains(p)) { seqSetPatternLength(tr, 16); return; }
        if (seqBtn32.contains(p)) { seqSetPatternLength(tr, 32); return; }
        if (seqBtn64.contains(p)) { seqSetPatternLength(tr, 64); return; }
        if (seqMaxScroll(tr) > 0) {
            if (seqPageBtn[0].contains(p)) { st.scroll = 0; seqDirty = true; return; }
            if (seqPageBtn[1].contains(p)) { st.scroll = seqMaxScroll(tr); seqDirty = true; return; }
            if (seqHScrollRect.contains(p)) { seqHScrollDrag = true; seqMoved(p, false); return; }
        }
        if (seqClear.contains(p)) {
            seqSnapshot(tr);
            seqClearSelection(tr);
            if (tr.type == ENGINE_KICK) { for (auto& s : tr.kickSeq->steps) s.on = false; }
            else if (tr.type == ENGINE_ACID) { for (auto& s : tr.acidSeq->steps) s.on = false; }
            else { for (auto& s : tr.fm4Seq->steps) s.on = false; }
            st.edit = -1;
            seqDirty = true;
            return;
        }
        if (seqTrMinus.contains(p) || seqTrPlus.contains(p)) {
            int d = seqTrMinus.contains(p) ? -1 : 1;
            int& t = seqTranspose(tr);
            int mx = tr.type == ENGINE_KICK ? 24 : 48;
            t = std::clamp(t + d * (shift ? 12 : 1), -mx, mx);
            seqDirty = true;
            return;
        }

        // ---- edit strip: each click steps the selected value (shift reverses)
        int edit = st.edit;
        bool editOk = edit >= 0 && edit < seqPatternLen(tr) && tr.type != ENGINE_KICK;
        if (editOk) {
            float d = shift ? -1.0f : 1.0f;
            for (int i = 0; i < 5; ++i) {
                if (!stripRect[i].contains(p)) continue;
                seqSnapshot(tr);
                if (tr.type == ENGINE_KICK) {
                    if (i == 0) {
                        auto& s = tr.kickSeq->steps[edit];
                        s.note = (int8_t)std::clamp((int)s.note + (int)d, -24, 24);
                    }
                    seqDirty = true;
                    return;
                }
                auto editStep = [&](auto& s) {
                    if (i == 0) { s.note = (uint8_t)std::clamp((int)s.note + (int)d, 0, 127); auditionNote.store(s.note); }
                    else if (i == 1) s.length = std::clamp(s.length + d * 0.25f, 0.1f, seqMaxLen(tr));
                    else if (i == 2) s.velocity = std::clamp(s.velocity + d * 0.1f, 0.0f, 1.0f);
                    else if (i == 3) s.slide = !s.slide;
                    else s.accent = !s.accent;
                };
                if (tr.type == ENGINE_ACID) editStep(tr.acidSeq->steps[edit]);
                else editStep(tr.fm4Seq->steps[edit]);
                seqDirty = true;
                return;
            }
        }

        if (seqScrollRect.contains(p)) { synthDragScroll = true; synthDragTrack = tr.index; return; }

        if (tr.type == ENGINE_KICK) {
            int ls = 0, lsemi = 0;
            if (kickLaneAt(p, ls, lsemi)) {
                auto& k = tr.kickSeq->steps[ls];
                if (button == sf::Mouse::Button::Right) { k.note = 0; }
                else { k.on = true; k.note = (int8_t)lsemi; kickPitchDrag = true; }
                st.edit = ls;
                seqDirty = true;
                return;
            }
        }

        int noteOut = 0;
        int step = seqStepAt(p, noteOut);
        if (step < 0) return;

        if (tr.type == ENGINE_KICK) {
            st.edit = step;
            auto& s = tr.kickSeq->steps[step];
            if (button == sf::Mouse::Button::Right) { s.on = false; s.note = 0; seqPainting = false; }
            else { s.on = !s.on; seqPaintOn = s.on; seqPainting = true; }
            seqDirty = true;
            return;
        }

        // synth piano roll
        if (button == sf::Mouse::Button::Right) {
            int found = 0;
            if (synthNoteUnder(p, found)) {
                seqSnapshot(tr);
                seqSel[tr.index][found] = false;
                auto del = [&](auto& steps) {
                    auto& s = steps[found];
                    if (shift) s.accent = !s.accent;
                    else { s.on = false; if (st.edit == found) st.edit = -1; }
                };
                if (tr.type == ENGINE_ACID) del(tr.acidSeq->steps);
                else del(tr.fm4Seq->steps);
            }
            seqDirty = true;
            return;
        }
        // left button: defer adding to release, but a press on a step starts a
        // resize (single selection) or a block move (multi selection).
        int found = 0;
        bool onStep = synthNoteUnder(p, found);
        seqPressStep = onStep ? found : -1;
        seqPressPos = p;
        seqPressShift = shift;
        seqPressNote = noteOut;
        seqPressCol = seqStart(tr) + (int)((p.x - seqGridRectDraw.x) / seqCellW);
        seqMouseDown = true;
        seqMarquee = false;
        seqDragStep = -1;
        seqDragMulti = false;
        seqDragModeChosen = false;
        seqDragResizing = false;
        seqDragUndoPushed = false;
        seqDragDCol = seqDragDNote = 0;
        seqDragSel.clear();
        seqPressNearRight = false;
        if (onStep) {
            if (!seqSel[tr.index][found]) {
                seqClearSelection(tr);
                seqSel[tr.index][found] = true;
            }
            seqState[tr.index].edit = found;
            seqDragStep = found;
            seqDragBase = seqCapture(tr);
            for (int i = 0; i < ZIC_SEQ_STEPS; ++i)
                if (seqSel[tr.index][i]) seqDragSel.push_back(i);
            seqDragMulti = seqDragSel.size() > 1;
            SeqStepData b = seqGetStep(tr, found);
            float rightX = seqGridRectDraw.x + (found - seqStart(tr) + b.length) * seqCellW;
            seqPressNearRight = std::fabs(p.x - rightX) < 12.0f;
            seqDirty = true;
        }
        return;
    }

    void seqPaint(Point p)
    {
        Track& tr = *tracks[selectedTrack.load()];
        if (tr.type == ENGINE_RACK) { rackPaint(p); return; }
        int noteOut = 0;
        int step = seqStepAt(p, noteOut);
        if (step < 0) return;
        if (tr.type == ENGINE_KICK) {
            tr.kickSeq->steps[step].on = seqPaintOn;
            seqDirty = true;
            return;
        }
        withStep(tr, step, [&](auto& s) {
            if (seqPaintOn) {
                s.on = true;
                s.note = (uint8_t)noteOut;
                if (s.velocity < 0.1f) s.velocity = 0.8f;
            } else {
                s.on = false;
            }
        });
        seqDirty = true;
    }

    void seqMoved(Point p, bool shift)
    {
        Track& tr = *tracks[selectedTrack.load()];
        SeqState& st = seqState[tr.index];
        if (tr.type == ENGINE_RACK) return;
        if (seqHScrollDrag) {
            int L = seqPatternLen(tr), V = seqVisible(tr);
            int tw = std::max(24, (int)(seqHScrollRect.w * (float)V / L));
            float t = std::clamp((p.x - seqHScrollRect.x - tw / 2) / (float)std::max(1, seqHScrollRect.w - tw), 0.0f, 1.0f);
            st.scroll = (int)std::lround(t * seqMaxScroll(tr));
            seqDirty = true;
            return;
        }
        if (kickPitchDrag) {
            int ls = 0, lsemi = 0;
            if (kickLaneAt(p, ls, lsemi, true)) tr.kickSeq->steps[ls].note = (int8_t)lsemi;
            seqDirty = true;
            return;
        }
        if (synthDragScroll) {
            float t = std::clamp((p.y - seqScrollRect.y) / (float)std::max(1, seqScrollRect.h), 0.0f, 1.0f);
            st.base = std::clamp(127 - 25 - (int)(t * (128 - 25)), 0, 127 - 25);
            seqDirty = true;
            return;
        }
        if (synthDragTrack >= 0 && synthDragStep >= 0 && synthDragStep < seqPatternLen(*tracks[synthDragTrack])) {
            withStep(tr, synthDragStep, [&](auto& s) {
                if (synthDragLen) {
                    float leftX = seqGridRectDraw.x + (synthDragStep - seqStart(tr)) * seqCellW;
                    s.length = std::clamp((p.x - leftX) / seqCellW, 0.2f, seqMaxLen(tr));
                } else {
                    int fromBottom = (int)((seqGridRectDraw.y + seqGridRectDraw.h - p.y) / seqCellH);
                    int note = std::clamp(st.base + fromBottom, 0, 127);
                    if (s.note != note) { s.note = (uint8_t)note; auditionNote.store(note); }
                }
            });
            seqDirty = true;
        }
        (void)shift;
    }

    void seqWheel(Point p, float delta, bool shift)
    {
        Track& tr = *tracks[selectedTrack.load()];
        SeqState& st = seqState[tr.index];
        bool alt = sf::Keyboard::isKeyPressed(sf::Keyboard::Key::LAlt) || sf::Keyboard::isKeyPressed(sf::Keyboard::Key::RAlt);
        int dir = delta > 0 ? 1 : -1;
        if (tr.type == ENGINE_RACK) { rackWheel(p, dir, shift); return; }

        if (seqTrMinus.contains(p) || seqTrBox.contains(p) || seqTrPlus.contains(p)) {
            int& t = seqTranspose(tr);
            int mx = tr.type == ENGINE_KICK ? 24 : 48;
            t = std::clamp(t + dir * (shift ? 12 : 1), -mx, mx);
            seqDirty = true;
            return;
        }

        bool editOk = st.edit >= 0 && st.edit < seqPatternLen(tr) && tr.type != ENGINE_KICK;
        if (editOk) {
            for (int i = 0; i < 5; ++i) {
                if (!stripRect[i].contains(p)) continue;
                seqSnapshot(tr);
                if (tr.type == ENGINE_KICK) {
                    if (i == 0) {
                        auto& s = tr.kickSeq->steps[st.edit];
                        s.note = (int8_t)std::clamp((int)s.note + dir * (shift ? 12 : 1), -24, 24);
                    }
                    seqDirty = true;
                    return;
                }
                auto wheelStep = [&](auto& s) {
                    if (i == 0) { s.note = (uint8_t)std::clamp((int)s.note + dir * (shift ? 12 : 1), 0, 127); auditionNote.store(s.note); }
                    else if (i == 1) s.length = std::clamp(s.length + dir * 0.1f, 0.1f, seqMaxLen(tr));
                    else if (i == 2) s.velocity = std::clamp(s.velocity + dir * 0.05f, 0.05f, 1.0f);
                    else if (i == 3) s.slide = !s.slide;
                    else s.accent = !s.accent;
                };
                if (tr.type == ENGINE_ACID) wheelStep(tr.acidSeq->steps[st.edit]);
                else wheelStep(tr.fm4Seq->steps[st.edit]);
                seqDirty = true;
                return;
            }
        }

        if (tr.type == ENGINE_KICK) {
            int noteOut = 0;
            int step = seqStepAt(p, noteOut);
            if (step < 0) { int semi = 0; if (!kickLaneAt(p, step, semi)) return; }
            auto& s = tr.kickSeq->steps[step];
            s.note = (int8_t)std::clamp((int)s.note + dir * (shift ? 12 : 1), -24, 24);
            seqDirty = true;
            return;
        }

        if (seqHScrollRect.contains(p)) {
            st.scroll = std::clamp(st.scroll - dir * (shift ? 8 : 2), 0, seqMaxScroll(tr));
            seqDirty = true;
            return;
        }
        if (seqScrollRect.contains(p)) {
            st.base = std::clamp(st.base + dir * (shift ? 12 : 1), 0, 127 - 25);
            seqDirty = true;
            return;
        }
        if (!seqGridRectDraw.contains(p)) return;
        int found = 0;
        if (synthNoteUnder(p, found)) {
            seqSnapshot(tr);
            st.edit = found;
            withStep(tr, found, [&](auto& s) {
                if (alt) s.slide = !s.slide;
                else if (shift) s.length = std::clamp(s.length + dir * 0.1f, 0.1f, seqMaxLen(tr));
                else s.velocity = std::clamp(s.velocity + dir * 0.05f, 0.05f, 1.0f);
            });
            seqDirty = true;
            return;
        }
        st.base = std::clamp(st.base + dir * (shift ? 12 : 1), 0, 127 - 25);
        seqDirty = true;
    }

    void seqKey(sf::Keyboard::Key k)
    {
        Track& tr = *tracks[selectedTrack.load()];
        SeqState& st = seqState[tr.index];
        if (tr.type == ENGINE_RACK) { rackKey(k); return; }
        if (tr.type == ENGINE_KICK) return;

        bool ctrl = sf::Keyboard::isKeyPressed(sf::Keyboard::Key::LControl) || sf::Keyboard::isKeyPressed(sf::Keyboard::Key::RControl);
        if (ctrl) {
            bool shiftK = sf::Keyboard::isKeyPressed(sf::Keyboard::Key::LShift) || sf::Keyboard::isKeyPressed(sf::Keyboard::Key::RShift);
            if (k == sf::Keyboard::Key::Z) { if (shiftK) seqDoRedo(tr); else seqDoUndo(tr); return; }
            if (k == sf::Keyboard::Key::C) { seqCopy(tr); return; }
            if (k == sf::Keyboard::Key::V) { seqPaste(tr); return; }
        }

        if (k == sf::Keyboard::Key::Tab) {
            st.scroll = (st.scroll == 0) ? seqMaxScroll(tr) : 0;
            seqDirty = true;
            return;
        }
        // Delete key removes every selected step (or the current edit step).
        if (k == sf::Keyboard::Key::Delete || k == sf::Keyboard::Key::BackSpace) {
            seqDeleteSelected(tr);
            return;
        }
        // With several steps selected, the arrow keys move the whole block.
        if (seqSelectedCount(tr) > 1) {
            if (k == sf::Keyboard::Key::Up) { seqMoveSelected(tr, 0, 1); return; }
            if (k == sf::Keyboard::Key::Down) { seqMoveSelected(tr, 0, -1); return; }
            if (k == sf::Keyboard::Key::Left) { seqMoveSelected(tr, -1, 0); return; }
            if (k == sf::Keyboard::Key::Right) { seqMoveSelected(tr, 1, 0); return; }
        }
        if (st.edit < 0 || st.edit >= seqPatternLen(tr)) return;
        if (k == sf::Keyboard::Key::Up || k == sf::Keyboard::Key::Down ||
            k == sf::Keyboard::Key::Left || k == sf::Keyboard::Key::Right)
            seqSnapshot(tr);
        withStep(tr, st.edit, [&](auto& s) {
            if (k == sf::Keyboard::Key::Up) { s.note = (uint8_t)std::clamp((int)s.note + 1, 0, 127); auditionNote.store(s.note); }
            else if (k == sf::Keyboard::Key::Down) { s.note = (uint8_t)std::clamp((int)s.note - 1, 0, 127); auditionNote.store(s.note); }
            else if (k == sf::Keyboard::Key::Left) s.length = std::clamp(s.length - 0.1f, 0.1f, seqMaxLen(tr));
            else if (k == sf::Keyboard::Key::Right) s.length = std::clamp(s.length + 0.1f, 0.1f, seqMaxLen(tr));
        });
        seqDirty = true;
    }

    int& seqTranspose(Track& tr)
    {
        if (tr.type == ENGINE_KICK) return tr.kickSeq->transpose;
        if (tr.type == ENGINE_ACID) return tr.acidSeq->transpose;
        if (tr.type == ENGINE_RACK) return tr.rackSeq->transpose;
        return tr.fm4Seq->transpose;
    }

    void triggerAudition(Track& tr, int note)
    {
        (void)tr;
        auditionNote.store(note);
    }

    std::atomic<float>& fxParam(int i)
    {
        switch (i) {
        case 0: return fxDelayTime;
        case 1: return fxDelayFeedback;
        case 2: return fxDelayLevel;
        case 3: return fxReverbSize;
        default: return fxReverbLevel;
        }
    }

    // ------------------------------------------------------------ system monitor
    void drawModal(Draw& d)
    {
        Box a = layout.content;
        int w = std::clamp((int)(a.w * 0.62f), 520, 900);
        int h = std::clamp((int)(a.h * 0.66f), 380, 700);
        modalRect = { a.x + (a.w - w) / 2, a.y + (a.h - h) / 2, w, h };
        rfill(d, modalRect, 10, Theme::card);
        rstroke(d, modalRect, 10, Theme::cyan);
        text(d, "SYSTEM MONITOR", modalRect.x + 16, modalRect.y + 12, 16, Theme::text, false, true);
        char buf[64];
        snprintf(buf, sizeof(buf), "CPU %.0f%%   SYS %.0f%%   RAM %.0f MB", cpuUsage.load(), sysCpuAvg, procRamMb);
        text(d, buf, modalRect.x + 16, modalRect.y + 36, 8, Theme::muted);
        text(d, "click outside or Esc to close", modalRect.x + 16, modalRect.y + modalRect.h - 16, 8, Theme::faint);

        // per-core load grid
        int cores = (int)coreCpuPct.size();
        int cy0 = modalRect.y + 58;
        int y = cy0;
        if (cores > 0) {
            int cols = std::min(cores, 12);
            int rows = (cores + cols - 1) / cols;
            float gap = 6.0f;
            float cw = (modalRect.w - 24 - gap * (cols - 1)) / cols;
            for (int i = 0; i < cores; ++i) {
                int rr = i / cols, cc = i % cols;
                Box b { modalRect.x + 12 + (int)(cc * (cw + gap)), cy0 + (int)(rr * 26), (int)cw, 18 };
                fill(d, b, Theme::cell);
                float lvl = std::clamp(coreCpuPct[i] / 100.0f, 0.0f, 1.0f);
                fill(d, { b.x, b.y + b.h - (int)(b.h * lvl), b.w, (int)(b.h * lvl) }, loadCol(lvl));
                snprintf(buf, sizeof(buf), "%d", i);
                text(d, buf, b.x + 2, b.y + 2, 8, Theme::faint);
            }
            y = cy0 + rows * 26 + 8;
            snprintf(buf, sizeof(buf), "%d CORES  -  %.0f%%", cores, sysCpuAvg);
            text(d, buf, modalRect.x + 14, y - 4, 8, Theme::muted, false, true);
            y += 8;
        }

        int rowH = 20;
        int maxRows = (modalRect.y + modalRect.h - 24 - y) / rowH;
        for (int i = 0; i < (int)threads.size() && i < maxRows; ++i) {
            const ThreadInfo& th = threads[i];
            Box r { modalRect.x + 12, y, modalRect.w - 24, rowH - 2 };
            rfill(d, r, 4, Theme::card);
            text(d, th.name + " #" + std::to_string(th.tid), r.x + 8, r.y + 5, 8, Theme::text);
            Box bar { r.x + r.w - 200, r.y + 7, 120, 6 };
            fill(d, bar, Theme::cell);
            float lvl = std::clamp(th.cpu / 100.0f, 0.0f, 1.0f);
            Color c = lvl > 0.85f ? Theme::red : (lvl > 0.6f ? Theme::amber : Theme::cyan);
            fill(d, { bar.x, bar.y, (int)(bar.w * lvl), bar.h }, c);
            snprintf(buf, sizeof(buf), "%.0f%%", th.cpu);
            textR(d, buf, r.x + r.w - 8, r.y + 5, 8, Theme::text);
            y += rowH;
        }
        modalDirty = false;
    }
};

bool StudioUi::sampleSystem()
{
    auto now = std::chrono::steady_clock::now();
    if (now - sysSampleAt < std::chrono::milliseconds(500)) return false;
    double dtSec = std::chrono::duration<double>(now - sysSampleAt).count();
    if (dtSec <= 0.0) dtSec = 0.5;
    sysSampleAt = now;

    std::vector<unsigned long long> active, total;
    FILE* stat = std::fopen("/proc/stat", "r");
    if (stat) {
        char line[256];
        while (std::fgets(line, sizeof(line), stat)) {
            if (std::strncmp(line, "cpu", 3) != 0) break;
            if (line[3] == ' ') continue;
            unsigned long long user = 0, nice = 0, sys = 0, idle = 0;
            unsigned long long iowait = 0, irq = 0, softirq = 0, steal = 0;
            int n = std::sscanf(line, "cpu%*d %llu %llu %llu %llu %llu %llu %llu %llu",
                &user, &nice, &sys, &idle, &iowait, &irq, &softirq, &steal);
            if (n < 4) continue;
            unsigned long long a = user + nice + sys + irq + softirq + steal;
            active.push_back(a);
            total.push_back(a + idle + iowait);
        }
        std::fclose(stat);
    }
    if (!total.empty()) {
        std::vector<float> pct(total.size(), 0.0f);
        if (prevCoreTotal.size() == total.size()) {
            for (size_t i = 0; i < total.size(); ++i) {
                unsigned long long dt = total[i] - prevCoreTotal[i];
                if (dt == 0) continue;
                pct[i] = (float)std::clamp(100.0 * (double)(active[i] - prevCoreActive[i]) / (double)dt, 0.0, 100.0);
            }
        }
        prevCoreActive = active;
        prevCoreTotal = total;
        coreCpuPct = pct;
        float sum = 0.0f;
        for (float p : pct) sum += p;
        sysCpuAvg = pct.empty() ? 0.0f : sum / (float)pct.size();
    }

    FILE* statm = std::fopen("/proc/self/statm", "r");
    if (statm) {
        unsigned long size = 0, rss = 0;
        if (std::fscanf(statm, "%lu %lu", &size, &rss) == 2) {
            long ps = sysconf(_SC_PAGESIZE);
            procRamMb = (float)((double)rss * (double)ps / (1024.0 * 1024.0));
        }
        std::fclose(statm);
    }

    long clk = sysconf(_SC_CLK_TCK);
    if (clk <= 0) clk = 100;
    std::map<int, unsigned long long> ticksNow;
    std::vector<ThreadInfo> sampled;
    if (DIR* td = opendir("/proc/self/task")) {
        while (dirent* de = readdir(td)) {
            if (!std::isdigit((unsigned char)de->d_name[0])) continue;
            int tid = std::atoi(de->d_name);
            char path[64];
            std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
            FILE* f = std::fopen(path, "r");
            if (!f) continue;
            char line[512];
            bool ok = std::fgets(line, sizeof(line), f) != nullptr;
            std::fclose(f);
            if (!ok) continue;
            char* lp = std::strchr(line, '(');
            char* rp = std::strrchr(line, ')');
            if (!lp || !rp || rp <= lp) continue;
            std::string name(lp + 1, rp);
            std::istringstream iss(std::string(rp + 2));
            std::vector<std::string> tok;
            std::string s;
            while (iss >> s) tok.push_back(s);
            if (tok.size() < 37) continue;
            unsigned long long ticks = std::strtoull(tok[11].c_str(), nullptr, 10) +
                                       std::strtoull(tok[12].c_str(), nullptr, 10);
            ticksNow[tid] = ticks;
            ThreadInfo ti;
            ti.tid = tid;
            ti.name = name;
            ti.core = std::atoi(tok[36].c_str());
            auto prev = prevThreadTicks.find(tid);
            if (prev != prevThreadTicks.end())
                ti.cpu = (float)std::clamp(100.0 * (double)(ticks - prev->second) / ((double)clk * dtSec), 0.0, 100.0);
            sampled.push_back(std::move(ti));
        }
        closedir(td);
    }
    if (!sampled.empty()) {
        prevThreadTicks = std::move(ticksNow);
        std::sort(sampled.begin(), sampled.end(), [](const ThreadInfo& a, const ThreadInfo& b) { return a.cpu > b.cpu; });
        threads = std::move(sampled);
    }
    return true;
}


// ---------------------------------------------------------------- persistence

// window geometry, remembered across runs
static int winX = -1, winY = -1, winW = 0, winH = 0;

static std::string serializeProject()
{
    std::lock_guard<std::mutex> lock(audioMutex);
    std::ostringstream o;
    o << std::fixed << std::setprecision(4);
    o << "version 2\n";
    o << "bpm " << transportBpm.load() << "\n";
    o << "selected " << selectedTrack.load() << "\n";
    o << "masterView " << (masterView.load() ? 1 : 0) << "\n";
    o << "masterVolume " << masterVolume.load() << "\n";
    o << "fx " << fxDelayTime.load() << " " << fxDelayFeedback.load() << " " << fxDelayLevel.load()
      << " " << fxReverbSize.load() << " " << fxReverbLevel.load() << "\n";
    o << "window " << winX << " " << winY << " " << winW << " " << winH << "\n";

    for (int i = 0; i < TRACK_COUNT; ++i) {
        Track& t = *tracks[i];
        o << "track " << i << " " << t.type << " " << t.volume << " " << t.pan << " "
          << (t.mute ? 1 : 0) << " " << (t.solo ? 1 : 0) << " " << t.delaySend << " " << t.reverbSend << "\n";
        auto dump = [&](const char* tag, auto& panel) {
            for (int p = 0; p < 32; ++p)
                o << "param " << i << " " << tag << " " << panel.param(p).key << " " << panel.param(p).value << "\n";
        };
        dump("kick", *t.kickPanel);
        dump("acid", *t.acidPanel);
        dump("fm4", *t.fm4Panel);
        dump("rack", *t.rackPanel);

        o << "seqKick " << i << " " << t.kickSeq->transpose;
        for (auto& s : t.kickSeq->steps)
            o << " " << (s.on ? 1 : 0) << ":" << (int)s.note;
        o << "\n";

        o << "seqKickLen " << i << " " << t.kickSeq->patternLength << "\n";

        o << "seqAcid " << i << " " << t.acidSeq->patternLength << " " << t.acidSeq->transpose;
        for (auto& s : t.acidSeq->steps)
            o << " " << (s.on ? 1 : 0) << ":" << (int)s.note << ":" << s.velocity << ":"
              << (s.accent ? 1 : 0) << ":" << (s.slide ? 1 : 0) << ":" << s.length;
        o << "\n";

        o << "seqFm4 " << i << " " << t.fm4Seq->patternLength << " " << t.fm4Seq->transpose;
        for (auto& s : t.fm4Seq->steps)
            o << " " << (s.on ? 1 : 0) << ":" << (int)s.note << ":" << s.velocity << ":"
              << (s.accent ? 1 : 0) << ":" << (s.slide ? 1 : 0) << ":" << s.length;
        o << "\n";

        o << "seqRack " << i << " " << t.rackSeq->patternLength << " " << t.rackSeq->mute << "\n";
        for (int r = 0; r < TribeRackSequencer::ROWS; ++r) {
            o << "seqRackRow " << i << " " << r;
            for (auto& s : t.rackSeq->steps[r])
                o << " " << (s.on ? 1 : 0) << ":" << s.velocity << ":" << (s.accent ? 1 : 0);
            o << "\n";
        }

        // clips: the active one first takes the live state
        t.captureClip(t.clips[t.activeClip]);
        o << "activeClip " << i << " " << t.activeClip << "\n";
        for (int ci = 0; ci < CLIP_COUNT; ++ci) {
            const ClipData& c = t.clips[ci];
            if (!c.used) continue;
            o << "clip " << i << " " << ci << " " << c.type << " " << c.patternLength << " " << c.transpose
              << " " << c.follow << " " << c.target << " " << c.repeats << "\n";
            if (c.name[0]) o << "clipN " << i << " " << ci << " " << c.name << "\n";
            o << "clipP " << i << " " << ci;
            for (int p = 0; p < 32; ++p) o << " " << c.params[p];
            o << "\n";
            if (c.type == ENGINE_RACK) o << "clipM " << i << " " << ci << " " << c.rackMute << "\n";
            o << "clipS " << i << " " << ci;
            if (c.type == ENGINE_RACK) {
                for (auto& row : c.rackSteps)
                    for (auto& s : row) o << " " << (s.on ? 1 : 0) << ":" << s.velocity << ":" << (s.accent ? 1 : 0);
            } else if (c.type == ENGINE_KICK) {
                for (auto& s : c.kickSteps) o << " " << (s.on ? 1 : 0) << ":" << (int)s.note;
            } else if (c.type == ENGINE_ACID) {
                for (auto& s : c.acidSteps)
                    o << " " << (s.on ? 1 : 0) << ":" << (int)s.note << ":" << s.velocity << ":"
                      << (s.accent ? 1 : 0) << ":" << (s.slide ? 1 : 0) << ":" << s.length;
            } else {
                for (auto& s : c.fm4Steps)
                    o << " " << (s.on ? 1 : 0) << ":" << (int)s.note << ":" << s.velocity << ":"
                      << (s.accent ? 1 : 0) << ":" << (s.slide ? 1 : 0) << ":" << s.length;
            }
            o << "\n";
        }
    }
    return o.str();
}

static void loadProject(const std::string& file)
{
    std::ifstream f(file);
    if (!f) return;
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream l(line);
        std::string key;
        l >> key;
        if (key == "bpm") { float v; if (l >> v) transportBpm = std::clamp(v, 40.0f, 300.0f); }
        else if (key == "selected") { int v; if (l >> v) selectedTrack = std::clamp(v, 0, TRACK_COUNT - 1); }
        else if (key == "masterView") { int v; if (l >> v) masterView = (v != 0); }
        else if (key == "masterVolume" || key == "masterVol") { float v; if (l >> v) masterVolume = std::clamp(v, 0.0f, 1.0f); }
        // version 1 mixer lines
        else if (key == "instVol") { int i; float v; if ((l >> i >> v) && i >= 0 && i < TRACK_COUNT) tracks[i]->volume = std::clamp(v, 0.0f, 1.0f); }
        else if (key == "instMute") { int i, m; if ((l >> i >> m) && i >= 0 && i < TRACK_COUNT) tracks[i]->mute = m != 0; }
        else if (key == "fx") {
            float a, b, c, d, e;
            if (l >> a >> b >> c >> d >> e) {
                fxDelayTime = std::clamp(a, 0.0f, 1.0f);
                fxDelayFeedback = std::clamp(b, 0.0f, 1.0f);
                fxDelayLevel = std::clamp(c, 0.0f, 1.0f);
                fxReverbSize = std::clamp(d, 0.0f, 1.0f);
                fxReverbLevel = std::clamp(e, 0.0f, 1.0f);
            }
        } else if (key == "window") {
            l >> winX >> winY >> winW >> winH;
        } else if (key == "track") {
            int i, type, mute, solo;
            float vol, pan, dsend = 0.18f, rsend = 0.12f;
            if (l >> i >> type >> vol >> pan >> mute >> solo && i >= 0 && i < TRACK_COUNT) {
                if (!(l >> dsend >> rsend)) { dsend = 0.18f; rsend = 0.12f; }
                Track& t = *tracks[i];
                t.type = std::clamp(type, 0, ENGINE_COUNT - 1);
                t.volume = std::clamp(vol, 0.0f, 1.0f);
                t.pan = std::clamp(pan, -1.0f, 1.0f);
                t.mute = mute != 0;
                t.solo = solo != 0;
                t.delaySend = std::clamp(dsend, 0.0f, 1.0f);
                t.reverbSend = std::clamp(rsend, 0.0f, 1.0f);
            }
        } else if (key == "activeClip") {
            int i, a;
            if ((l >> i >> a) && i >= 0 && i < TRACK_COUNT) tracks[i]->activeClip = std::clamp(a, 0, CLIP_COUNT - 1);
        } else if (key == "clip") {
            int i, ci, type, len, trans;
            if ((l >> i >> ci >> type >> len >> trans) && i >= 0 && i < TRACK_COUNT && ci >= 0 && ci < CLIP_COUNT) {
                ClipData& c = tracks[i]->clips[ci];
                c.used = true;
                c.type = std::clamp(type, 0, ENGINE_COUNT - 1);
                c.patternLength = len;
                c.transpose = trans;
                int fo = 0, tg = 0, rp = 1;
                if (l >> fo >> tg >> rp) {
                    c.follow = std::clamp(fo, 0, 2);
                    c.target = std::clamp(tg, 0, CLIP_COUNT - 1);
                    c.repeats = std::clamp(rp, 1, 16);
                }
            }
        } else if (key == "clipN") {
            int i, ci;
            if ((l >> i >> ci) && i >= 0 && i < TRACK_COUNT && ci >= 0 && ci < CLIP_COUNT) {
                std::string nm;
                std::getline(l >> std::ws, nm);
                std::strncpy(tracks[i]->clips[ci].name, nm.c_str(), sizeof(tracks[i]->clips[ci].name) - 1);
            }
        } else if (key == "clipP") {
            int i, ci;
            if ((l >> i >> ci) && i >= 0 && i < TRACK_COUNT && ci >= 0 && ci < CLIP_COUNT) {
                ClipData& c = tracks[i]->clips[ci];
                for (int p = 0; p < 32; ++p) { float v; if (!(l >> v)) break; c.params[p] = v; }
            }
        } else if (key == "clipM") {
            int i, ci, m;
            if ((l >> i >> ci >> m) && i >= 0 && i < TRACK_COUNT && ci >= 0 && ci < CLIP_COUNT)
                tracks[i]->clips[ci].rackMute = (uint16_t)(m & 0x1ff);
        } else if (key == "clipS") {
            int i, ci;
            if ((l >> i >> ci) && i >= 0 && i < TRACK_COUNT && ci >= 0 && ci < CLIP_COUNT) {
                ClipData& c = tracks[i]->clips[ci];
                std::string tok;
                int n = 0;
                while (l >> tok) {
                    int on = 0, note = 0, acc = 0, sl = 0;
                    float vel = 0.8f, len = 1.0f;
                    if (c.type == ENGINE_RACK) {
                        if (n >= TribeRackSequencer::ROWS * TribeRackSequencer::STEPS) break;
                        if (std::sscanf(tok.c_str(), "%d:%f:%d", &on, &vel, &acc) != 3) break;
                        RackStep& st = c.rackSteps[n / TribeRackSequencer::STEPS][n % TribeRackSequencer::STEPS];
                        st.on = on != 0; st.velocity = std::clamp(vel, 0.0f, 1.0f); st.accent = acc != 0;
                    } else if (c.type == ENGINE_KICK) {
                        if (std::sscanf(tok.c_str(), "%d:%d", &on, &note) != 2 || n >= Sequencer::STEPS) break;
                        c.kickSteps[n].on = on != 0;
                        c.kickSteps[n].note = (int8_t)std::clamp(note, -24, 24);
                    } else {
                        if (std::sscanf(tok.c_str(), "%d:%d:%f:%d:%d:%f", &on, &note, &vel, &acc, &sl, &len) != 6) break;
                        if (c.type == ENGINE_ACID && n < AcidSequencer::STEPS) {
                            AcidStep& st = c.acidSteps[n];
                            st.on = on != 0; st.note = (uint8_t)std::clamp(note, 0, 127);
                            st.velocity = vel; st.accent = acc != 0; st.slide = sl != 0; st.length = len;
                        } else if (c.type == ENGINE_FM4 && n < Fm4Sequencer::STEPS) {
                            Fm4Step& st = c.fm4Steps[n];
                            st.on = on != 0; st.note = (uint8_t)std::clamp(note, 0, 127);
                            st.velocity = vel; st.accent = acc != 0; st.slide = sl != 0; st.length = len;
                        } else break;
                    }
                    ++n;
                }
            }
        } else if (key == "param") {
            // version 2: param <track> <inst> <name> <value>
            // version 1: param <inst> <name> <value>  (one fixed instrument each)
            std::string first;
            if (!(l >> first)) continue;
            int i = -1;
            std::string inst = first;
            if (!first.empty() && std::isdigit((unsigned char)first[0])) {
                i = atoi(first.c_str());
                if (!(l >> inst) || i < 0 || i >= TRACK_COUNT) continue;
            } else {
                int want = inst == "kick" ? ENGINE_KICK : inst == "acid" ? ENGINE_ACID : ENGINE_FM4;
                for (int k = 0; k < TRACK_COUNT; ++k)
                    if (tracks[k]->type == want) { i = k; break; }
                if (i < 0) continue;
            }
            std::string name;
            float value;
            if (!(l >> name >> value)) continue;
            Track& t = *tracks[i];
            auto apply = [&](auto& panel) {
                for (int p = 0; p < 32; ++p)
                    if (panel.param(p).key && name == panel.param(p).key) panel.param(p).set(value);
            };
            if (inst == "kick") apply(*t.kickPanel);
            else if (inst == "acid") apply(*t.acidPanel);
            else if (inst == "fm4") apply(*t.fm4Panel);
            else if (inst == "rack") apply(*t.rackPanel);
        } else if (key == "stepsKick") {
            // version 1 flat kick notes (-100 = off)
            int i;
            if (!(l >> i) || i < 0 || i >= TRACK_COUNT) continue;
            for (int s = 0; s < Sequencer::STEPS; ++s) {
                int v = -100;
                if (!(l >> v)) break;
                tracks[i]->kickSeq->steps[s].on = v != -100;
                tracks[i]->kickSeq->steps[s].note = (int8_t)std::clamp(v == -100 ? 0 : v, -24, 24);
            }
        } else if (key == "stepsAcid" || key == "stepsFm4") {
            // version 1 flat acid / fm4 notes (-100 = off)
            int i;
            if (!(l >> i) || i < 0 || i >= TRACK_COUNT) continue;
            bool acid = key == "stepsAcid";
            for (int s = 0; s < AcidSequencer::STEPS; ++s) {
                int v = -100;
                if (!(l >> v)) break;
                if (acid) {
                    auto& st = tracks[i]->acidSeq->steps[s];
                    st.on = v != -100;
                    st.note = (uint8_t)std::clamp(v == -100 ? 36 : v, 0, 127);
                    st.velocity = 0.8f;
                    st.accent = false;
                    st.slide = false;
                    st.length = 1.0f;
                } else {
                    auto& st = tracks[i]->fm4Seq->steps[s];
                    st.on = v != -100;
                    st.note = (uint8_t)std::clamp(v == -100 ? 36 : v, 0, 127);
                    st.velocity = 0.8f;
                    st.accent = false;
                    st.slide = false;
                    st.length = 0.85f;
                }
            }
        } else if (key == "seqKick") {
            int i;
            if (!(l >> i) || i < 0 || i >= TRACK_COUNT) continue;
            Track& t = *tracks[i];
            auto parseStep = [&](const std::string& tok, int s) {
                int on = 0, note = 0;
                if (sscanf(tok.c_str(), "%d:%d", &on, &note) >= 1) {
                    t.kickSeq->steps[s].on = on != 0;
                    t.kickSeq->steps[s].note = (int8_t)std::clamp(note, -24, 24);
                }
            };
            std::string tok;
            int s = 0;
            if (l >> tok) {
                // version 1 wrote steps first, version 2 starts with transpose
                if (tok.find(':') != std::string::npos) {
                    parseStep(tok, 0);
                    s = 1;
                } else {
                    t.kickSeq->transpose = std::clamp(atoi(tok.c_str()), -24, 24);
                }
            }
            for (; s < Sequencer::STEPS; ++s) {
                if (!(l >> tok)) break;
                parseStep(tok, s);
            }
        } else if (key == "seqKickLen") {
            int i, len = 64;
            if (!(l >> i >> len) || i < 0 || i >= TRACK_COUNT) continue;
            tracks[i]->kickSeq->patternLength = std::clamp(len, 1, Sequencer::STEPS);
        } else if (key == "seqAcid") {
            int i, len = 16, trans = 0;
            if (!(l >> i >> len >> trans) || i < 0 || i >= TRACK_COUNT) continue;
            Track& t = *tracks[i];
            t.acidSeq->patternLength = std::clamp(len, 1, AcidSequencer::STEPS);
            t.acidSeq->transpose = std::clamp(trans, -48, 48);
            for (int s = 0; s < AcidSequencer::STEPS; ++s) {
                std::string tok;
                if (!(l >> tok)) break;
                int on = 0, note = 36, accent = 0, slide = 0;
                float vel = 0.8f, length = 1.0f;
                if (sscanf(tok.c_str(), "%d:%d:%f:%d:%d:%f", &on, &note, &vel, &accent, &slide, &length) >= 2) {
                    auto& st = t.acidSeq->steps[s];
                    st.on = on != 0;
                    st.note = (uint8_t)std::clamp(note, 0, 127);
                    st.velocity = std::clamp(vel, 0.0f, 1.0f);
                    st.accent = accent != 0;
                    st.slide = slide != 0;
                    st.length = std::clamp(length, 0.1f, 64.0f);
                }
            }
        } else if (key == "seqRack") {
            int i, len = 16, mask = 0;
            if (!(l >> i >> len >> mask) || i < 0 || i >= TRACK_COUNT) continue;
            tracks[i]->rackSeq->patternLength = std::clamp(len, 1, TribeRackSequencer::STEPS);
            tracks[i]->rackSeq->mute = (uint16_t)(mask & 0x1ff);
        } else if (key == "seqRackRow") {
            int i, r;
            if (!(l >> i >> r) || i < 0 || i >= TRACK_COUNT || r < 0 || r >= TribeRackSequencer::ROWS) continue;
            std::string tok;
            for (int st = 0; st < TribeRackSequencer::STEPS && (l >> tok); ++st) {
                int on = 0, acc = 0;
                float vel = 0.8f;
                if (std::sscanf(tok.c_str(), "%d:%f:%d", &on, &vel, &acc) != 3) break;
                RackStep& s = tracks[i]->rackSeq->steps[r][st];
                s.on = on != 0; s.velocity = std::clamp(vel, 0.0f, 1.0f); s.accent = acc != 0;
            }
        } else if (key == "seqFm4") {
            int i, len = 16, trans = 0;
            if (!(l >> i >> len >> trans) || i < 0 || i >= TRACK_COUNT) continue;
            Track& t = *tracks[i];
            t.fm4Seq->patternLength = std::clamp(len, 1, Fm4Sequencer::STEPS);
            t.fm4Seq->transpose = std::clamp(trans, -48, 48);
            for (int s = 0; s < Fm4Sequencer::STEPS; ++s) {
                std::string tok;
                if (!(l >> tok)) break;
                int on = 0, note = 36, accent = 0, slide = 0;
                float vel = 0.8f, length = 0.85f;
                if (sscanf(tok.c_str(), "%d:%d:%f:%d:%d:%f", &on, &note, &vel, &accent, &slide, &length) >= 2) {
                    auto& st = t.fm4Seq->steps[s];
                    st.on = on != 0;
                    st.note = (uint8_t)std::clamp(note, 0, 127);
                    st.velocity = std::clamp(vel, 0.0f, 1.0f);
                    st.accent = accent != 0;
                    st.slide = slide != 0;
                    st.length = std::clamp(length, 0.1f, 64.0f);
                }
            }
        }
    }
}

// ================================================================ main
static StudioUi ui;

int main()
{
    prctl(PR_SET_NAME, (unsigned long)"zic-ui", 0, 0, 0);
    const Color palette[TRACK_COUNT] = {
        { 56, 212, 255, 255 }, { 255, 176, 64, 255 }, { 172, 128, 255, 255 }, { 75, 210, 130, 255 },
        { 255, 86, 98, 255 }, { 255, 200, 60, 255 }, { 120, 180, 255, 255 }, { 240, 130, 220, 255 },
        { 150, 235, 90, 255 }, { 255, 130, 80, 255 }
    };
    for (int i = 0; i < TRACK_COUNT; ++i) {
        tracks.push_back(std::make_unique<Track>(i, palette[i]));
        tracks.back()->type = i % ENGINE_COUNT;
    }

    std::string stateFile = Persist::path();
    const char* shot = std::getenv("ZIC_SCREENSHOT");
    bool screenshot = shot != nullptr;
    bool demo = screenshot && std::getenv("ZIC_DEMO");
    if (!screenshot) loadProject(stateFile);
    if (const char* tr = std::getenv("ZIC_TRACK"))
        selectedTrack = std::clamp(atoi(tr), 0, TRACK_COUNT - 1);

    // ZIC_SILENT renders the full UI and sequencers without an audio device,
    // used by the screenshot verification target and for headless checks.
    bool silent = std::getenv("ZIC_SILENT") != nullptr;
    snd_pcm_t* pcm = silent ? nullptr : audioInit();
    if (!silent && !pcm) {
        std::cerr << "No audio device (set ZIC_SILENT=1 to run without sound)\n";
        return 1;
    }

    std::vector<std::thread> audioWorkers;
    audioWorkers.reserve(AUDIO_WORKERS);
    for (int i = 0; i < AUDIO_WORKERS; ++i) audioWorkers.emplace_back(audioTrackWorker, i);
    std::thread audioThread(audioWorker, pcm);
    sched_param sch {};
    sch.sched_priority = 35;
    pthread_setschedparam(audioThread.native_handle(), SCHED_FIFO, &sch);

    auto desktop = sf::VideoMode::getDesktopMode();
    bool forceNarrow = std::getenv("ZIC_NARROW") != nullptr;
#ifdef ZIC_SFML3
    const unsigned desktopW = desktop.size.x, desktopH = desktop.size.y;
#else
    const unsigned desktopW = desktop.width, desktopH = desktop.height;
#endif
    bool wide = desktopW / (float)desktopH >= 1.4f;
    if (!screenshot && winW > 0 && winH > 0) wide = winW / (float)winH >= 1.4f;
    if (forceNarrow) wide = false;

    unsigned winWidth, winHeight;
    if (screenshot) {
        winWidth = forceNarrow ? 1320 : 1920;
        winHeight = forceNarrow ? 1650 : 1080;
    } else if (winW >= 640 && winH >= 480) {
        winWidth = std::min((unsigned)winW, desktopW);
        winHeight = std::min((unsigned)winH, desktopH);
    } else {
        winWidth = std::min(desktopW, 1920u);
        winHeight = std::min(desktopH - 60u, 1200u);
    }
    winWidth = std::min(winWidth, (unsigned)ZIC_SCREEN_BUFFER_W);
    winHeight = std::min(winHeight, (unsigned)ZIC_SCREEN_BUFFER_H);

    // The whole UI is drawn into this CPU framebuffer. One texture upload per
    // frame replaces the thousands of OpenGL calls the old panels made.
    Styles appStyles = {
        .screen = { (int)winWidth, (int)winHeight },
        .margin = 0,
        .font = { "PoppinsLight", "PoppinsLight", "PoppinsLight" },
        .colors = { { 10, 12, 16, 255 }, { 255, 255, 255, 255 }, { 234, 236, 242, 255 },
            { 56, 212, 255, 255 }, { 18, 21, 27, 255 }, { 34, 38, 48, 255 }, { 27, 30, 38, 255 } }
    };
    auto drawer = std::make_unique<Draw>(appStyles);
    Draw& d = *drawer;
    d.setScreenSize({ (int)winWidth, (int)winHeight });

    sf::ContextSettings ctx;
#ifdef ZIC_SFML3
    ctx.antiAliasingLevel = 0;
#else
    ctx.antialiasingLevel = 0;
#endif
    unsigned long style = screenshot ? sf::Style::None : sf::Style::Default;
#ifdef ZIC_SFML3
    sf::RenderWindow window(sf::VideoMode({ winWidth, winHeight }), "zicStudio", style, sf::State::Windowed, ctx);
#else
    sf::RenderWindow window(sf::VideoMode(winWidth, winHeight), "zicStudio", style, ctx);
#endif
    window.setKeyRepeatEnabled(false);
    if (!screenshot && winX != -1 && winY != -1)
        window.setPosition({ winX, winY });
    else
        window.setPosition({ 60, 40 });

    // The texture is only used to put the CPU framebuffer on screen. Rows of
    // the draw buffer are SCREEN_BUFFER_COLS wide, so copy the visible part
    // into a tight staging buffer and upload it in one call.
    sf::Texture tex;
#ifdef ZIC_SFML3
    sf::Sprite sprite(tex);
#else
    sf::Sprite sprite;
#endif
    std::vector<std::uint8_t> stage;
    auto resizeTarget = [&](unsigned w, unsigned h) {
        w = std::min(w, (unsigned)ZIC_SCREEN_BUFFER_W);
        h = std::min(h, (unsigned)ZIC_SCREEN_BUFFER_H);
        d.setScreenSize({ (int)w, (int)h });
        ui.relayout((int)w, (int)h);
#ifdef ZIC_SFML3
        (void)tex.resize({ w, h });
#else
        tex.create(w, h);
#endif
        sprite.setTexture(tex, true);
        sprite.setPosition({ 0, 0 });
        stage.resize((size_t)w * h * 4);
#ifdef ZIC_SFML3
        sf::View view(sf::FloatRect({ 0.f, 0.f }, { (float)w, (float)h }));
#else
        sf::View view(sf::FloatRect(0, 0, (float)w, (float)h));
#endif
        window.setView(view);
    };
    resizeTarget(winWidth, winHeight);

    if (std::getenv("ZIC_MONITOR")) ui.openMonitor();
    if (const char* cm = std::getenv("ZIC_CLIP_MENU")) { tracks[selectedTrack.load()]->clips[1].used = true; tracks[selectedTrack.load()]->clips[1].follow = 2; tracks[selectedTrack.load()]->clips[1].target = 0; tracks[selectedTrack.load()]->clips[1].repeats = 4; ui.openClipMenu(std::clamp(atoi(cm), 0, CLIP_COUNT - 1)); }
    if (const char* em = std::getenv("ZIC_ENGINE_MENU")) ui.openEngineMenu(std::clamp(atoi(em), 0, TRACK_COUNT - 1));


    if (demo) {
        for (int i = 0; i < TRACK_COUNT; ++i) tracks[i]->type = i % ENGINE_COUNT;
        if (!std::getenv("ZIC_TRACK")) selectedTrack = 0;
        transportPlaying = true;
    }
    if (const char* fa = std::getenv("ZIC_FM_ALG")) // screenshots: pick the Fm4 algorithm (1..8)
        for (auto& tp : tracks) tp->fm4->alg.set((float)(std::clamp(atoi(fa), 1, 8) - 1));
    if (const char* sl = std::getenv("ZIC_SEQ_LEN")) // screenshots: pattern length 16 / 32 / 64
        for (auto& tp : tracks) ui.setPatternLength(*tp, std::clamp(atoi(sl), 1, 64));
    if (std::getenv("ZIC_PLAY")) transportPlaying = true;
    if (std::getenv("ZIC_MASTER")) { masterView = true; ui.invalidateAll(); }

    int frame = 0;
    bool shotDone = false;
    auto lastDraw = std::chrono::steady_clock::now();
    auto lastAutosave = lastDraw;
    auto fpsWall = lastDraw;
    int fpsFrames = 0;

    auto upload = [&](unsigned w, unsigned h) {
        for (unsigned y = 0; y < h; ++y)
            std::memcpy(&stage[(size_t)y * w * 4], &d.screenBuffer[y][0], (size_t)w * 4);
        tex.update(stage.data());
    };

    while (window.isOpen()) {
        window.setFramerateLimit(transportPlaying.load() ? 30 : 10);
        auto shiftDown = [] {
            return sf::Keyboard::isKeyPressed(sf::Keyboard::Key::LShift) || sf::Keyboard::isKeyPressed(sf::Keyboard::Key::RShift);
        };
        auto onClose = [&] { if (!screenshot || shotDone) window.close(); };
        auto onKey = [&](sf::Keyboard::Key code) {
            if (code == sf::Keyboard::Key::Escape && ui.renaming()) {
                ui.textInput(13);
            } else if (ui.renaming()) {
                // typing a clip name: shortcuts stay quiet
            } else if (code == sf::Keyboard::Key::Escape) {
                if (ui.monitorOpen()) ui.closeMonitor();
                else window.close();
            } else if (!screenshot) {
                ui.key(code);
            }
        };
#ifdef ZIC_SFML3
        while (const std::optional<sf::Event> e = window.pollEvent()) {
            bool shift = shiftDown();
            if (e->is<sf::Event::Closed>()) {
                onClose();
            } else if (const auto* r = e->getIf<sf::Event::Resized>()) {
                resizeTarget(r->size.x, r->size.y);
            } else if (const auto* m = e->getIf<sf::Event::MouseButtonPressed>()) {
                if (!screenshot) ui.mousePressed({ m->position.x, m->position.y }, m->button, shift);
            } else if (e->is<sf::Event::MouseButtonReleased>()) {
                if (!screenshot) ui.mouseReleased();
            } else if (const auto* m = e->getIf<sf::Event::MouseMoved>()) {
                if (!screenshot) ui.mouseMoved({ m->position.x, m->position.y }, shift);
            } else if (const auto* w = e->getIf<sf::Event::MouseWheelScrolled>()) {
                if (!screenshot) ui.wheel({ w->position.x, w->position.y }, w->delta, shift);
            } else if (const auto* k = e->getIf<sf::Event::KeyPressed>()) {
                onKey(k->code);
            } else if (const auto* tx = e->getIf<sf::Event::TextEntered>()) {
                if (!screenshot) ui.textInput((uint32_t)tx->unicode);
            }
        }
#else
        sf::Event e;
        while (window.pollEvent(e)) {
            bool shift = shiftDown();
            switch (e.type) {
            case sf::Event::Closed:
                onClose();
                break;
            case sf::Event::Resized:
                resizeTarget(e.size.width, e.size.height);
                break;
            case sf::Event::MouseButtonPressed:
                if (!screenshot) ui.mousePressed({ e.mouseButton.x, e.mouseButton.y }, e.mouseButton.button, shift);
                break;
            case sf::Event::MouseButtonReleased:
                if (!screenshot) ui.mouseReleased();
                break;
            case sf::Event::MouseMoved:
                if (!screenshot) ui.mouseMoved({ e.mouseMove.x, e.mouseMove.y }, shift);
                break;
            case sf::Event::MouseWheelScrolled:
                if (!screenshot) ui.wheel({ e.mouseWheelScroll.x, e.mouseWheelScroll.y }, e.mouseWheelScroll.delta, shift);
                break;
            case sf::Event::KeyPressed:
                onKey(e.key.code);
                break;
            case sf::Event::TextEntered:
                if (!screenshot) ui.textInput((uint32_t)e.text.unicode);
                break;
            default:
                break;
            }
        }
#endif

        auto autosaveNow = std::chrono::steady_clock::now();
        if (!screenshot && std::chrono::duration<double>(autosaveNow - lastAutosave).count() >= 1.0) {
            lastAutosave = autosaveNow;
            auto wp = window.getPosition();
            winX = wp.x;
            winY = wp.y;
            winW = (int)window.getSize().x;
            winH = (int)window.getSize().y;
            static std::string last;
            std::string now = serializeProject();
            if (now != last && Persist::save(stateFile, now)) last = now;
        }

        // cpu usage (process, smoothed)
        {
            static auto lastWall = std::chrono::steady_clock::now();
            static double lastCpu = 0.0;
            static bool init = false;
            rusage ru;
            getrusage(RUSAGE_SELF, &ru);
            double cpu = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
            auto now = std::chrono::steady_clock::now();
            if (init) {
                double dw = std::chrono::duration<double>(now - lastWall).count();
                if (dw > 0.05) {
                    float pct = (float)((cpu - lastCpu) / dw * 100.0);
                    float prev = cpuUsage.load();
                    cpuUsage = prev * 0.7f + pct * 0.3f;
                }
            } else {
                init = true;
            }
            lastWall = now;
            lastCpu = cpu;
        }

        ui.tick();

        // Some window managers resize without delivering a Resized event (and
        // HiDPI moves change the pixel size), so re-sync every frame. This is
        // what makes the whole UI reflow while the window is being dragged.
        {
            auto ws = window.getSize();
            int tw = std::min((int)ws.x, (int)ZIC_SCREEN_BUFFER_W);
            int th = std::min((int)ws.y, (int)ZIC_SCREEN_BUFFER_H);
            if (tw >= 64 && th >= 64 && (tw != d.screenSize.w || th != d.screenSize.h))
                resizeTarget(ws.x, ws.y);
        }

        auto mp = sf::Mouse::getPosition(window);
        Point uiMouse = screenshot ? Point { -10000, -10000 } : Point { mp.x, mp.y };
        bool mouseInside = mp.x >= 0 && mp.y >= 0 && mp.x < d.screenSize.w && mp.y < d.screenSize.h;

        auto drawNow = std::chrono::steady_clock::now();
        bool forced = screenshot || std::chrono::duration<double>(drawNow - lastDraw).count() >= 1.0;
        if (screenshot || forced || ui.needsFrame()) {
            ui.draw(d, uiMouse, mouseInside);
            unsigned w = (unsigned)d.screenSize.w;
            unsigned h = (unsigned)d.screenSize.h;
            upload(w, h);
            window.clear(sf::Color::Black);
            window.draw(sprite);
            window.display();
            lastDraw = drawNow;
            ++fpsFrames;
            double fpsDt = std::chrono::duration<double>(drawNow - fpsWall).count();
            if (fpsDt > 0.5) {
                uiFps = (float)(fpsFrames / fpsDt);
                fpsFrames = 0;
                fpsWall = drawNow;
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        if (screenshot) {
            if (++frame == (demo ? 120 : 6)) {
                sf::Image img;
                unsigned w = (unsigned)d.screenSize.w;
                unsigned h = (unsigned)d.screenSize.h;
                upload(w, h);
#ifdef ZIC_SFML3
                img.resize({ w, h }, stage.data());
#else
                img.create(w, h, stage.data());
#endif
                if (!img.saveToFile(shot)) std::cerr << "could not save " << shot << "\n";
                shotDone = true;
                window.close();
            }
        }
    }

    keep_running = false;
    jobCv.notify_all();
    jobDoneCv.notify_all();
    audioThread.join();
    for (auto& th : audioWorkers) th.join();
    if (pcm) snd_pcm_close(pcm);
    if (!screenshot) {
        auto wp = window.getPosition();
        winX = wp.x;
        winY = wp.y;
        winW = (int)window.getSize().x;
        winH = (int)window.getSize().y;
        Persist::save(stateFile, serializeProject());
    }
    return 0;
}
