// Superclip 2026 (vmknolle.superclip-2026): real super clipping for the stock 2026 F1 cars. HYPOTHESIS until tested in game.
//
// Real 2026: at full throttle the MGU-K works as a generator (up to 250 kW) - the ICE keeps its full power, the MGU-K takes
// part of it off the crank and charges the battery, so the car slows at the end of straights. The game has a "derate" path
// for this, but it books no energy for negative MGU-K power, only engages above 270 km/h with a small per-track factor and
// ramps at 100 kW/s (reports/car_re/SUPERCLIP_RE.md).
//
// Hook: Car_Powertrain_Step 0x1446e2290 (sim), once per physics substep per car. For a 2026 car (stock MaxDeratePower < 0)
// at full throttle, no brake, above `start_kmh`, ERS mode != Overtake, while its battery is in the clip window (below soc_start
// until soc_stop, like a real 2026 energy strategy - 0.1.0 clipped at every speed above 290 km/h and the cars stuck at 290): before the original call the car's own ERS values are
// set so that the game's derate path targets exactly -power (DerateStartSpeed 0, derate factor 1, MaxDeratePower -P,
// ramp = ramp_kw_s); the game builds the negative MGU-K torque on the crank itself. After the call they are restored and the
// harvested energy -T * w * dt is added to the solver's MGU-K harvest accumulator (sim+0x51c, working SoC sim+0x534), which
// the game's end-of-frame code commits to the battery, the lap harvest counter (limit 8.5 MJ / track value) and the HUD.
// The game's own gates stay: no clipping with a full battery or the lap harvest limit reached.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

#include <windows.h>

#include <swofty/mem.hpp>
#include <swofty/mixin.hpp>

#include "real_tracks.hpp"
// 1.0.3 (user 2026-11-21, Swofty Addon Browser rule "launcher bindings only"): Car_Powertrain_Step is a launcher binding
// now (swofty_core L2, verify V11804) -> SWOFTY_WRAP; no own byte pattern, no own hook (superclip_sigs.hpp is gone).
namespace swofty::game {
using Car_Powertrain_Step_t = void(void *sim);
inline constexpr fn<"Car_Powertrain_Step", Car_Powertrain_Step_t> Car_Powertrain_Step{};
} // namespace swofty::game

#include <swofty/events.hpp>
#include <swofty/systems/tracks.hpp>

SWOFTY_SETTING(bool, enabled, true);
SWOFTY_SETTING(int, power_kw, 350);  // MGU-K generator power while clipping (FIA C5.2.7: |ERS-K power| <= 350 kW)
SWOFTY_SETTING(int, start_kmh, 150); // no clipping below this speed
SWOFTY_SETTING(int, ramp_kw_s, 100); // FIA C5.12.6: power demand down at most 100 kW per s (50 at long power-limited events)
SWOFTY_SETTING(int, step_kw, 150);   // FIA C5.12.4: first reduction at most 150 kW, then held >= 1 s
SWOFTY_SETTING(bool, real_ers, true);  // 1.0: real 2026 energy management (deploy curve, battery planner, limits per track)
SWOFTY_SETTING(int, soc_floor, 10);    // Medium mode: deploy fades out below this battery % (+15 % band)
SWOFTY_SETTING(bool, real_data, true); // clip zones of the real 2026 races (OpenF1 data) for the tracks we have
SWOFTY_SETTING(int, clip_m, 150);     // tracks without real data: clip over the last metres of a long straight (real median)
SWOFTY_SETTING(int, lead_ms, 1500);   // the MGU-K starts reducing this long before the measured clip zone (FIA step/hold/ramp)
SWOFTY_SETTING(int, straight_m, 700); // a full-throttle run counts as a long straight from this length
SWOFTY_SETTING(int, soc_max, 100);    // and only while the battery is below this % (100 = until full)
SWOFTY_SETTING(bool, ai, true);      // AI cars clip too
SWOFTY_SETTING(bool, player, true);  // player car clips
SWOFTY_SETTING(bool, verbose, true);

namespace {

// ERS runtime object ers = [car+0x5a8] (SUPERCLIP_RE.md 1.2 / 1.3)
constexpr size_t kCarErs = 0x5a8, kCarIsAi = 0x124, kCarThrottle = 0x1bc, kCarBrake = 0x1c4, kCarHandlingVer = 0x9f40;
constexpr size_t kMaxDerate = 0x2c, kRampRate = 0x38, kFullThrottleTime = 0x40, kCapacity = 0x60;
constexpr size_t kModeBase = 0x1880, kModeStride = 0x40, kModeDss = 0x3c, kTsMatched = 0x19a0, kTsA = 0x1980, kTsB = 0x19a8;
constexpr size_t kTsMediumDerate = 0xc, kTsHotLapDerate = 0x10, kSoc = 0x19f0, kMguTorque = 0x1a10;
// ERS fields from 0x1a60 on moved +4 in game build 46009bd31f49 (2026-11-16): override flags 0x1a61 -> 0x1a65, mode 0x1a68
// -> 0x1a6c. Read at load from Car_Powertrain_Step + 0x5ce: movsxd rax, dword ptr [r14 + mode] (49 63 86 disp32), same place
// in d873a1c8 and 46009bd31f49.
constexpr size_t kModeInsn = 0x5ce, kModeOld = 0x1a68, kOverrideOld = 0x1a61;
size_t kMode = kModeOld, kOverride = kOverrideOld;
std::atomic<bool> g_layout_ok{false}; // ERS layout of this build read at load; unknown -> the hook only passes through
// sim (param): car [sim+0x18], dt +0x40, engine speed +0x4c0 (rad/s, overwritten by the step), velocity +0x8c0 . forward +0x8e0
constexpr size_t kSimCar = 0x18, kSimDt = 0x40, kSimW = 0x4c0, kSimVel = 0x8c0, kSimFwd = 0x8e0;
constexpr size_t kSimHarvest = 0x51c, kSimSoc = 0x534, kSimDeployOk = 0x53d, kSimHarvestOk = 0x53e;

std::atomic<bool> g_real{true}, g_real_ers{true};
std::atomic<float> g_floor{0.10f};
std::atomic<int> g_kind{2};          // session kind of session.fuel.load: 0 practice, 1 qualifying, 2 race, 3 other
std::atomic<float> g_quali_mj{7.f};  // qualifying recharge limit of this track (MJ)
std::atomic<int> g_track{-2}; // index in real::kTracks, -1 = known track without data, -2 = unknown
std::atomic<bool> g_on{true}, g_ai{true}, g_player{true}, g_verbose{true};
std::atomic<float> g_power{350e3f}, g_start{150.f / 3.6f}, g_ramp{100e3f}, g_step{150e3f}, g_clip_m{150.f}, g_lead{1.5f}, g_straight_m{700.f}, g_soc_max{1.f};

// per-car state, keyed by the ERS object; a slot is only ever touched by its own car's physics job.
// Each car learns where its long straights end: odometer from the lap start (lap = the game's ERS lap reset), full-throttle runs
// >= straight_m are stored with their end (the braking point); next lap the car clips over the last clip_m before that end.
struct Seg {
    float s0, s1;
};
constexpr int kSegs = 16;
struct Slot {
    std::atomic<uintptr_t> ers{0};
    bool active = false;  // clip running
    float held = 0;       // s since the clip started (C5.12.4 hold)
    float odo = 0;        // m since the lap start
    float seg_start = 0;  // odo where the current full-throttle run began (negative: began before the lap line)
    bool in_seg = false;
    float lap_len = 0;    // m of the last full lap
    int prev_mode = -1;   // ERS mode of the last step (Boost activation)
    float boost_p = 0;    // MGU-K power when Boost was activated (W)
    float h_prev = 0, dc_prev = 0;
    int nk = 0, nn = 0;   // known straights (last lap) / straights of this lap
    Seg known[kSegs]{}, next[kSegs]{};
};
Slot g_slots[256];
Slot *slot_of(uintptr_t ers)
{
    for (Slot &s : g_slots) {
        uintptr_t cur = s.ers.load(std::memory_order_acquire);
        if (cur == ers)
            return &s;
        if (!cur) {
            uintptr_t z = 0;
            if (s.ers.compare_exchange_strong(z, ers, std::memory_order_acq_rel) || z == ers)
                return &s;
        }
    }
    // table full (many sessions: new ERS objects each load): forget all; losing the clip state only restarts the hysteresis
    for (Slot &s : g_slots) {
        s.ers.store(0, std::memory_order_release);
        s.active = false;
        s.nk = s.nn = 0;
        s.odo = 0;
        s.in_seg = false;
        s.lap_len = 0;
    }
    return nullptr;
}
std::atomic<float> g_soc_min{2.f}; // lowest battery fraction of a 2026 car since the last log
std::atomic<int> g_player_straights{-1}; // long straights the player car knows

std::atomic<uint64_t> g_steps{0}, g_clip_steps{0}, g_cars26{0};
std::atomic<double> g_energy{0}; // J credited since the last log
std::atomic<int64_t> g_last_log{0};
std::atomic<bool> g_logged_first{false};

template <class T> inline T &at(uintptr_t p, size_t off) { return *reinterpret_cast<T *>(p + off); }

void read_settings()
{
    g_on = enabled;
    g_power = float(int(power_kw)) * 1000.f;
    g_start = float(int(start_kmh)) / 3.6f;
    g_ramp = float(int(ramp_kw_s)) * 1000.f;
    g_step = float(int(step_kw)) * 1000.f;
    g_clip_m = float(int(clip_m));
    g_real = real_data;
    g_real_ers = real_ers;
    g_floor = float(int(soc_floor)) / 100.f;
    g_lead = float(int(lead_ms)) / 1000.f;
    g_straight_m = float(int(straight_m));
    g_soc_max = float(int(soc_max)) / 100.f;
    g_ai = ai;
    g_player = player;
    g_verbose = verbose;
}

void maybe_log()
{
    if (!g_verbose)
        return;
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    int64_t last = g_last_log.load();
    if (last && double(c.QuadPart - last) / double(f.QuadPart) < 10.0)
        return;
    if (!g_last_log.compare_exchange_strong(last, c.QuadPart))
        return;
    uint64_t steps = g_steps.exchange(0), clip = g_clip_steps.exchange(0), c26 = g_cars26.exchange(0);
    double e = g_energy.exchange(0);
    float smin = g_soc_min.exchange(2.f);
    if (steps)
        swofty::log("[superclip] 10 s: %llu steps, %llu of 2026 cars, %llu clipping, %.2f MJ to the batteries, lowest battery %.0f %%, player knows %d long straights",
                    (unsigned long long)steps, (unsigned long long)c26, (unsigned long long)clip, e / 1e6, smin > 1.5f ? -1.0 : double(smin * 100.f),
                    g_player_straights.load());
}

struct QualiLimit {
    const char *code;
    float mj;
};
// qualifying recharge limit per lap (The Race, 2026-05-02, FIA per-event values from Miami on); other tracks 7 MJ (FIA baseline 20.04.26)
const QualiLimit kQuali[] = {{"miami", 8.f},     {"montreal", 6.f},  {"monaco", 9.f},   {"catalunya", 7.f}, {"austria", 6.f},    {"silverstone", 7.5f},
                             {"spa", 8.f},       {"hungaroring", 9.f}, {"zandvoort", 7.5f}, {"monza", 5.f},    {"madrid", 8.f},     {"baku", 8.5f},
                             {"singapore", 9.f}, {"texas", 8.f},     {"mexico", 8.5f},  {"brazil", 6.5f},   {"las_vegas", 6.f},  {"losail", 8.f},
                             {"abu_dhabi", 7.f}};

} // namespace

SWOFTY_WRAP(Car_Powertrain_Step, void, void *sim)
{
    if (!g_on || !sim || !g_layout_ok.load(std::memory_order_relaxed)) {
        orig(sim);
        return;
    }
    uintptr_t S = reinterpret_cast<uintptr_t>(sim), car = 0, ers = 0;
    swofty::mem::Trust trust(64);
    if (!swofty::mem::read(S + kSimCar, car) || !car || !swofty::mem::read(car + kCarErs, ers) || !ers ||
        !swofty::mem::readable(ers + kMode, 4)) {
        orig(sim);
        return;
    }
    g_steps.fetch_add(1, std::memory_order_relaxed);
    float max_derate = at<float>(ers, kMaxDerate);
    if (!(max_derate < 0.f) || at<int32_t>(car, kCarHandlingVer) == 100) { // not a 2026 car (no derate in its VTF)
        orig(sim);
        maybe_log();
        return;
    }
    g_cars26.fetch_add(1, std::memory_order_relaxed);

    int32_t mode = at<int32_t>(ers, kMode);
    bool is_ai = at<uint8_t>(car, kCarIsAi) != 0;
    float thr = at<float>(car, kCarThrottle), brk = at<float>(car, kCarBrake), dt = at<float>(S, kSimDt), w0 = at<float>(S, kSimW);
    const float *vel = &at<float>(S, kSimVel), *fwd = &at<float>(S, kSimFwd);
    float v = vel[0] * fwd[0] + vel[1] * fwd[1] + vel[2] * fwd[2];
    float cap = at<float>(ers, kCapacity), soc = at<float>(ers, kSoc);

    Slot *sl = slot_of(ers);
    float frac = cap > 0.f ? soc / cap : 1.f;
    if (std::isfinite(frac)) {
        float m = g_soc_min.load(std::memory_order_relaxed);
        while (frac < m && !g_soc_min.compare_exchange_weak(m, frac, std::memory_order_relaxed))
            ;
    }
    bool full = thr >= 0.95f && brk <= 0.025f;
    bool want = false;
    if (sl && std::isfinite(v) && std::isfinite(dt) && dt > 0.f && dt < 0.1f) {
        // lap start = the game's ERS lap reset (harvest counter 0x19c8 zeroed, last-lap copy 0x19dc rewritten)
        float h = at<float>(ers, 0x19c8), dc = at<float>(ers, 0x19dc);
        if (h < sl->h_prev - 1000.f || dc != sl->dc_prev) {
            std::memcpy(sl->known, sl->next, sizeof(sl->next));
            sl->nk = sl->nn;
            sl->nn = 0;
            if (sl->odo > 1000.f)
                sl->lap_len = sl->odo;
            if (sl->in_seg)
                sl->seg_start -= sl->odo; // a straight across the lap line keeps its length
            sl->odo = 0.f;
            if (!is_ai)
                g_player_straights = sl->nk;
        }
        sl->h_prev = h;
        sl->dc_prev = dc;
        sl->odo += std::max(v, 0.f) * dt;
        // learn this lap's long full-throttle runs (a run ends on the brake or below half throttle)
        if (full && !sl->in_seg) {
            sl->in_seg = true;
            sl->seg_start = sl->odo;
        } else if (!full && sl->in_seg && (thr < 0.5f || brk > 0.1f)) {
            if (sl->odo - sl->seg_start >= g_straight_m.load() && sl->nn < kSegs)
                sl->next[sl->nn++] = {sl->seg_start, sl->odo};
            sl->in_seg = false;
        }
        // clip zone of the straight we are on: real 2026 data of this track (zone matched by the braking point as a fraction of
        // the lap, +-3 %; a straight without a real zone does not clip), else the clip_m fallback; the MGU-K starts lead_ms earlier
        int ti = g_real.load() ? g_track.load() : -2;
        for (int i = 0; i < sl->nk; i++) {
            const Seg &g = sl->known[i];
            if (!(sl->odo >= g.s0 && sl->odo <= g.s1 + 50.f))
                continue;
            float cm = g_clip_m.load();
            if (ti == -1)
                continue; // real: no clipping on this track
            if (ti >= 0) {
                const real::TrackData &td = real::kTracks[ti];
                cm = -1.f;
                if (sl->lap_len > 1000.f) {
                    float f = g.s1 / sl->lap_len;
                    f -= std::floor(f);
                    for (int z = 0; z < td.n; z++) {
                        float zf = td.z[z].brake_frac - std::floor(td.z[z].brake_frac);
                        float dfr = std::fabs(f - zf);
                        if (std::min(dfr, 1.f - dfr) < 0.03f) {
                            cm = std::min(td.z[z].clip_m * sl->lap_len / td.lap_m, 600.f);
                            break;
                        }
                    }
                }
                if (cm < 0.f)
                    continue;
            }
            if (sl->odo >= g.s1 - cm - std::max(v, 0.f) * g_lead.load()) {
                want = true;
                break;
            }
        }
        want = want && frac < g_soc_max.load();
    }
    bool clip = want && (is_ai ? g_ai.load() : g_player.load()) && mode >= 0 && mode <= 3 && mode != 2 && thr >= 0.95f && brk <= 0.025f &&
                v >= g_start.load() && std::isfinite(v) && std::isfinite(dt) && dt > 0.f && dt < 0.1f && w0 > 0.f && cap > 0.f;
    if (!clip && sl)
        sl->active = false;

    // the car's own ERS values, set for this substep only (per-car object, only this car's step reads them)
    uintptr_t ts = ers + (at<uint8_t>(ers, kTsMatched) ? kTsA : kTsB);

    // ---- 1.0 real 2026 energy management (EA: fixed mode steps Medium 57 % / Hotlap 86 % of 350 kW; real: the FIA curve C5.2.8
    // always, the team rations the energy over the lap). Medium / Hotlap: gear modifiers 1, deploy factor = battery planner;
    // race: 250 kW outside full-throttle acceleration (FIA 20.04.26), Boost (mode 2) +150 kW over its activation power;
    // recharge limit per lap: race 8.5 MJ (C5.2.10), qualifying per track, +0.5 MJ override bonus.
    bool rers = g_real_ers.load() && mode >= 0 && mode <= 3;
    float *gm = &at<float>(ers, kModeBase + size_t(mode < 0 || mode > 3 ? 0 : mode) * kModeStride + 0x10);
    float s_gm[8];
    std::memcpy(s_gm, gm, sizeof(s_gm));
    float &dfac = at<float>(ts, mode == 3 ? 0x4 : 0x0);
    float &mdep = at<float>(ers, 0x28);
    const float s_dfac = dfac, s_mdep = mdep;
    if (rers) {
        int kind = g_kind.load();
        bool race = kind != 1;
        if (mode == 1 || mode == 3) {
            float floor = mode == 3 ? 0.f : g_floor.load();
            float d = std::isfinite(frac) ? std::clamp((frac - floor) / 0.15f, 0.f, 1.f) : 1.f;
            for (int k = 0; k < 8; k++)
                gm[k] = 1.f;
            dfac = d;
        }
        if (race && mode == 2 && sl) {
            if (sl->prev_mode != 2)
                sl->boost_p = std::max(at<float>(ers, 0x1a08), 0.f);
            mdep = std::min(s_mdep, std::max(sl->boost_p + 150e3f, sl->boost_p));
        } else if (race && thr < 0.95f)
            mdep = std::min(s_mdep, 250e3f);
        float lim = (kind == 1 ? g_quali_mj.load() : 8.5f) * 1e6f + (at<uint8_t>(ers, kOverride) ? 0.5e6f : 0.f);
        at<float>(ers, 0x19f4) = lim; // lap recharge limit (the game sets it at the lap start; ours every step)
    }
    if (sl)
        sl->prev_mode = mode;
    if (!clip) {
        orig(sim);
        std::memcpy(gm, s_gm, sizeof(s_gm));
        dfac = s_dfac;
        mdep = s_mdep;
        maybe_log();
        return;
    }

    float &dss = at<float>(ers, kModeBase + size_t(mode) * kModeStride + kModeDss);
    float &fac = at<float>(ts, mode == 3 ? kTsHotLapDerate : kTsMediumDerate);
    float &ramp = at<float>(ers, kRampRate), &ftt = at<float>(ers, kFullThrottleTime), &mdp = at<float>(ers, kMaxDerate);
    const float s_dss = dss, s_fac = fac, s_ramp = ramp, s_ftt = ftt, s_mdp = mdp;
    dss = 0.f;
    fac = 1.f;
    // FIA C5.12.4/6: at the start the power demand drops by at most step_kw and stays there >= 1 s, then at most ramp_kw_s.
    // (Below 210 km/h the game's own PowerReductionSpeedMin 58.33 m/s already jumps to the target = C5.12.7 exception.)
    if (!sl->active) {
        sl->active = true;
        sl->held = 0.f;
        float &cur = at<float>(ers, 0x1a08); // MGU-K power state (W), input of the game's rate limiter
        if (std::isfinite(cur))
            cur = std::max(cur - g_step.load(), -g_power.load());
    }
    ramp = sl->held < 1.f ? 0.f : g_ramp.load();
    if (sl->held >= 1.f && at<float>(ers, 0x1a08) < 100e3f) // C5.12.7: no rate limit once the MGU-K power is below 100 kW
        ramp = 1e9f;
    sl->held += dt;
    ftt = 0.f;
    mdp = -g_power.load();
    uint8_t &dok = at<uint8_t>(S, kSimDeployOk); // per-frame flag: restored after the call, so later substeps keep the game's lap deploy limit
    const uint8_t s_dok = dok;
    dok = 1; // MGU-K torque path on (else the torque is zeroed after the lap deploy limit)

    orig(sim);

    dss = s_dss;
    fac = s_fac;
    ramp = s_ramp;
    ftt = s_ftt;
    mdp = s_mdp;
    dok = s_dok;
    std::memcpy(gm, s_gm, sizeof(s_gm));
    dfac = s_dfac;
    mdep = s_mdep;

    float T = at<float>(ers, kMguTorque); // torque the game put on the crank (N m, negative while harvesting)
    if (at<uint8_t>(S, kSimHarvestOk) && T < 0.f && std::isfinite(T)) {
        float e = -T * w0 * dt;
        at<float>(S, kSimHarvest) += e;
        at<float>(S, kSimSoc) += e;
        double cur = g_energy.load(std::memory_order_relaxed);
        while (!g_energy.compare_exchange_weak(cur, cur + e, std::memory_order_relaxed))
            ;
        g_clip_steps.fetch_add(1, std::memory_order_relaxed);
        if (g_verbose && !g_logged_first.exchange(true))
            swofty::log("[superclip] first clip: %s car, %.0f km/h, mode %d, torque %.0f N m at %.0f rpm = %.0f kW, SoC %.2f MJ", is_ai ? "AI" : "player",
                        double(v * 3.6f), mode, double(T), double(w0 * 60.f / 6.2831853f), double(-T * w0 / 1000.f), double(soc / 1e6f));
    }
    maybe_log();
}

SWOFTY_ON_CHANGE(enabled, bool v) { g_on = v; }
SWOFTY_ON_CHANGE(power_kw, int v) { g_power = float(v) * 1000.f; }
SWOFTY_ON_CHANGE(start_kmh, int v) { g_start = float(v) / 3.6f; }
SWOFTY_ON_CHANGE(ramp_kw_s, int v) { g_ramp = float(v) * 1000.f; }
SWOFTY_ON_CHANGE(step_kw, int v) { g_step = float(v) * 1000.f; }
SWOFTY_ON_CHANGE(clip_m, int v) { g_clip_m = float(v); }
SWOFTY_ON_CHANGE(real_data, bool v) { g_real = v; }
SWOFTY_ON_CHANGE(real_ers, bool v) { g_real_ers = v; }
SWOFTY_ON_CHANGE(soc_floor, int v) { g_floor = float(v) / 100.f; }
SWOFTY_ON_CHANGE(lead_ms, int v) { g_lead = float(v) / 1000.f; }
SWOFTY_ON_CHANGE(straight_m, int v) { g_straight_m = float(v); }
SWOFTY_ON_CHANGE(soc_max, int v) { g_soc_max = float(v) / 100.f; }
SWOFTY_ON_CHANGE(ai, bool v) { g_ai = v; }
SWOFTY_ON_CHANGE(player, bool v) { g_player = v; }
SWOFTY_ON_CHANGE(verbose, bool v) { g_verbose = v; }

SWOFTY_ON_LOAD
{
    read_settings();
    // ERS field layout of this game build (see kModeInsn); unknown layout -> do not hook at all
    {
        // address of the launcher binding (the launcher re-signs it per game build), not an own byte pattern
        const SwoftyApi *a = swofty::api;
        uintptr_t f = a && a->resolve ? a->resolve("Car_Powertrain_Step") : 0;
        const uint8_t *p = f && swofty::mem::readable(f + kModeInsn, 7) ? reinterpret_cast<const uint8_t *>(f + kModeInsn) : nullptr;
        uint32_t disp = 0;
        if (p && p[0] == 0x49 && p[1] == 0x63 && p[2] == 0x86)
            std::memcpy(&disp, p + 3, 4);
        if (disp != 0x1a68 && disp != 0x1a6c) {
            swofty::log("[superclip] unknown ERS layout (mode field %#x at %#llx), clipping off", disp, (unsigned long long)f);
            return;
        }
        kMode = disp;
        kOverride = kOverrideOld + (disp - kModeOld);
        g_layout_ok = true;
        swofty::log("[superclip] ERS layout: mode +%#zx, override +%#zx", kMode, kOverride);
    }
    int hooks = g_layout_ok ? 1 : 0; // Car_Powertrain_Step via the launcher
    // the session's track (session.fuel.load fires at every session load) -> row of the real 2026 clip table
    swofty::events::on<swofty::tracks::events::FuelLoad>().after([](const swofty::tracks::events::FuelLoad &e, const swofty::events::Context &) {
        std::string id = e.track_id ? e.track_id : "";
        std::string base = id.substr(id.find_last_of('/') == std::string::npos ? 0 : id.find_last_of('/') + 1);
        int found = -1;
        for (int i = 0; i < int(sizeof(real::kTracks) / sizeof(real::kTracks[0])); i++)
            if (base.rfind(real::kTracks[i].code, 0) == 0) { // code is a prefix of the id after the last '/' (game/spa_francorchamps)
                found = i;
                break;
            }
        // -2: no real data (learned straights + fallback), -1: real 2026 cars do not clip here, >= 0: table row
        g_track = found < 0 ? -2 : (real::kTracks[found].n == 0 ? -1 : found);
        g_kind = int(e.kind);
        float q = 7.f;
        for (const QualiLimit &ql : kQuali)
            if (base.rfind(ql.code, 0) == 0)
                q = ql.mj;
        g_quali_mj = q;
        swofty::log("[superclip] session kind %d (0 practice, 1 qualifying, 2 race), recharge limit %.1f MJ/lap", int(e.kind), e.kind == 1 ? double(q) : 8.5);
        swofty::log("[superclip] session track '%s': %s", id.c_str(),
                    found >= 0 ? (real::kTracks[found].n ? "real 2026 clip zones" : "real 2026: no clipping here") : "no real data, learned straights + fallback");
    });
    swofty::log("[superclip] loaded 1.0.4 (real ERS %s): launcher hooks %d, %d kW over the last %d m of straights >= %d m (learned per car and lap), battery < %d %%, from %d km/h, "
                "step %d kW + 1 s hold, ramp %d kW/s", real_ers ? "on" : "off", hooks, int(power_kw), int(clip_m), int(straight_m), int(soc_max), int(start_kmh), int(step_kw), int(ramp_kw_s));
}

SWOFTY_ADDON()
