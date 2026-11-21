// ConvictionPropagation - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe:
// retail 1.04 and the Ubisoft Connect 2015 build; the addresses in comments are retail).
//
// Positioned sounds travel like sound in air: a wall between the listener and the sound quietens and muffles it,
// distance takes away its highs, and it arrives late at 343 m/s.
//
// How (see notes\sound-propagation.md):
//   * Dare pans every positioned sound with X3DAudioCalculate (the exe's import 0xF29B18, one call at 0xB8173E,
//     emitter at panner+0x5C). The hook gets the sound's and the listener's position and scales the output
//     matrix by the wall loss.
//   * Dare then hands the panner to its voice: vtable 0x115B320 slot 0xC (0xBA6420, thiscall(voice, panner)),
//     IXAudio2SourceVoice at voice+0xC. The hook sets that voice's low-pass filter (walls, air). Dare creates
//     its voices without XAUDIO2_VOICE_USEFILTER; the CreateSourceVoice hook adds it.
//   * Source voice Start is held back by distance / 343 m/s (a timer thread starts it); Stop and DestroyVoice
//     drop a held start.
//   * Walls: ULevel::SingleLineCheck (0x7D7553) from the local pawn's head to the sound, on the game thread
//     (UGameEngine::Tick), three rays per sound, the share blocked is the wall amount.
//   * Dare's coordinates are mapped onto the level's from the listener's moves against the pawn's (axes, sign,
//     scale): the effects start once the player has walked a few metres.
//
// Co-op: the mod changes only this PC's audio output. Traces only read the level, nothing reaches the
// simulation, so it is safe in co-op and each player can set it differently.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <mmreg.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define SCC_LOG_LOCK
#include "scc.h"

using scc::CheckBytes;
using scc::g_ini;
using scc::g_log;
using scc::IsGameProcess;
using scc::Log;
using scc::OpenLog;
using scc::PatchSlot;
using scc::ReadFloat;

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR). Comments give retail 1.04
// addresses; ResolveAddresses picks the running build's (0 = unknown build).
// ---------------------------------------------------------------------------------------------
DWORD IAT_X3DCalculate = 0;
DWORD IAT_CoCreateInstance = 0;
DWORD VT_DareVoice = 0;
constexpr DWORD SLOT_ApplyPanner = 0x0C;
DWORD FN_ApplyPanner = 0;                        // void __thiscall(voice, panner)
constexpr DWORD DV_Voice = 0x0C;                 // IXAudio2SourceVoice* (0xBA65FA)
constexpr DWORD PAN_Emitter = 0x5C;              // X3DAUDIO_EMITTER (0xB8172D)
DWORD VT_GameEngine = 0;
constexpr DWORD SLOT_Tick = 0x5C;
DWORD FN_Tick = 0;
DWORD FN_LocalController = 0;                    // APlayerController* __thiscall(engine)
DWORD FN_GetAIManager = 0;
constexpr DWORD AIM_LevelInfo = 0x130;
constexpr DWORD PC_Pawn = 0x388;
constexpr DWORD ACTOR_Flags64 = 0x64;            // 0x100000 player pawn
constexpr DWORD ACTOR_Location = 0x94;
constexpr DWORD ACTOR_XLevel = 0x134;            // ULevel* (0x5712EE)
DWORD FN_SingleLineCheck = 0;                    // thiscall(level, hit, src, end, start, flags, tag, extent), 0 = hit
DWORD FN_CheckResultInit = 0;                    // FCheckResult constructor
DWORD TRACE_Tag = 0;                             // "GameNoInfo", as the game passes it
DWORD TRACE_ZeroExtent = 0;
constexpr DWORD TRACE_Flags = 0x08400004;        // world geometry (weapon / takedown checks: 0x5438AA, 0x75B967)
DWORD SIG_X3DEmitter = 0, SIG_X3DCall = 0, SIG_SetMatrix = 0, SIG_DareVoice = 0, SIG_PawnTrace = 0;

void ResolveAddresses() {  //                retail 1.04   Ubisoft 2015
    IAT_X3DCalculate = scc::VA(0x00F29B18, 0x00F29B1C);  // Ubisoft: 0xF29B18 is X3DAudioInitialize
    IAT_CoCreateInstance = scc::VA(0x00F29C0C, 0x00F29C10);
    VT_DareVoice = scc::VA(0x0115B320, 0x0115B2E8);
    FN_ApplyPanner = scc::VA(0x00BA6420, 0x00BA6890);
    VT_GameEngine = scc::VA(0x010B7FEC, 0x010B8044);
    FN_Tick = scc::VA(0x0079F0D9, 0x0079F601);
    FN_LocalController = scc::VA(0x00796F8A, 0x00797210);
    FN_GetAIManager = scc::VA(0x005817C7, 0x00581D3F);
    FN_SingleLineCheck = scc::VA(0x007D7553, 0x007D794A);
    FN_CheckResultInit = scc::VA(0x00486B6A, 0x0048708F);
    TRACE_Tag = scc::VA(0x01001DC0, 0x01001DF8);
    TRACE_ZeroExtent = scc::VA(0x01408050, 0x01409110);
    SIG_X3DEmitter = scc::VA(0x00B8172B, 0x00B8221B);
    SIG_X3DCall = scc::VA(0x00B8173E, 0x00B8222E);
    SIG_SetMatrix = scc::VA(0x00BA65B8, 0x00BA6A28);
    SIG_DareVoice = scc::VA(0x00BA6387, 0x00BA67F7);
    SIG_PawnTrace = scc::VA(0x005712EE, 0x00571837);
}

struct Sig {
    const DWORD* va;
    const char* hex;     // retail 1.04
    const char* hexUbi;  // Ubisoft 2015 (rel32 / absolute operands differ), null = same as retail
    const char* what;
};
const Sig kSigs[] = {
    {&SIG_X3DEmitter, "6A 01 8D 4E 5C 51", nullptr, "X3DAudioCalculate: emitter = panner+0x5C"},
    {&SIG_X3DCall, "FF 15 18 9B F2 00", "FF 15 1C 9B F2 00", "X3DAudioCalculate call"},
    {&FN_ApplyPanner, "83 EC 30 53 56 8B 74 24 3C 57 8B F9 8B 87 C4 00 00 00 83 F8 02", nullptr, "Dare voice: apply panner"},
    {&SIG_SetMatrix, "8D 4F D0 E8 70 FD FF FF", nullptr, "Dare voice: set output matrix"},
    {&SIG_DareVoice, "8B 46 3C 8B 10 8B 52 40", nullptr, "Dare voice: IXAudio2 voice at +0x3C"},
    {&FN_Tick, "55 8D 6C 24 8C 81 EC 0C 01 00 00 53 56 57 33 FF", nullptr, "UGameEngine::Tick"},
    {&FN_LocalController, "8B 81 9C 01 00 00 56 33 F6 3B C6 75", nullptr, "GetLocalController"},
    {&FN_GetAIManager, "E8 69 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3", "E8 65 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3",
     "AIManager accessor"},
    {&SIG_PawnTrace, "8B 8E 34 01 00 00 BB 50 80 40 01", "8B 8E 34 01 00 00 BB 10 91 40 01", "pawn XLevel, zero extent"},
    {&FN_SingleLineCheck, "55 8B EC 83 EC 0C 53 56 57 8B F1 E8", nullptr, "ULevel::SingleLineCheck"},
    {&FN_CheckResultInit, "0F 57 C0 8B C1 33 C9 89 08", nullptr, "FCheckResult()"},
};

// ---------------------------------------------------------------------------------------------
// XAudio2 2.4 (2.4-2.7 layout; own declarations, the SDK's xaudio2.h is 2.8+)
// ---------------------------------------------------------------------------------------------
const GUID CLSID_XAudio2_4 = {0x03219e78, 0x5bc3, 0x44d1, {0xb9, 0x2e, 0xf6, 0x3d, 0x89, 0xcc, 0x65, 0x26}};
const GUID IID_IXAudio2_ = {0x8bcf1f58, 0x9fe7, 0x4583, {0x8a, 0xc6, 0xe2, 0xad, 0xc4, 0x65, 0xc8, 0xbb}};

struct FilterParams {
    int type;  // 0 low pass
    float frequency;
    float oneOverQ;
};
struct VoiceDetails {
    UINT32 flags, channels, rate;
};

constexpr int E_CreateSource = 8;
constexpr int V_GetDetails = 0, V_SetFilter = 8, V_Destroy = 18;
constexpr int S_Start = 19, S_Stop = 20;
constexpr UINT32 VOICE_USEFILTER = 0x8;

inline void** Vt(void* obj) { return *reinterpret_cast<void***>(obj); }
template <class F> F Fn(void* obj, int slot) { return reinterpret_cast<F>(Vt(obj)[slot]); }

using CoCreateFn = HRESULT(__stdcall*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
using CreateSourceFn = HRESULT(__stdcall*)(void*, void**, const WAVEFORMATEX*, UINT32, float, void*, const void*, const void*);
using GetDetailsFn = void(__stdcall*)(void*, VoiceDetails*);
using SetFilterFn = HRESULT(__stdcall*)(void*, const FilterParams*, UINT32);
using StartFn = HRESULT(__stdcall*)(void*, UINT32, UINT32);
using StopFn = HRESULT(__stdcall*)(void*, UINT32, UINT32);
using DestroyFn = void(__stdcall*)(void*);
using X3DCalcFn = void(__cdecl*)(const BYTE*, const BYTE*, BYTE*, UINT32, BYTE*);
using ApplyFn = void(__fastcall*)(BYTE* self, void*, BYTE* panner);
using TickFn = void(__fastcall*)(BYTE* eng, void*, float dt);
using PtrFn = BYTE*(__fastcall*)(BYTE* self, void*);
using CdeclPtrFn = BYTE*(__cdecl*)();
using LineCheckFn = int(__fastcall*)(BYTE* level, void*, BYTE* hit, BYTE* src, const float* end, const float* start,
                                     DWORD flags, const void* tag, const void* extent);
using InitFn = BYTE*(__fastcall*)(BYTE* self, void*);

// X3DAUDIO structs are packed: listener Position +24, emitter Position +28, DSP matrix +0, counts +8 / +12.
constexpr DWORD LIS_Position = 24, EM_Position = 28, DSP_Matrix = 0, DSP_Src = 8, DSP_Dst = 12;
constexpr UINT32 X3D_MATRIX = 1;

// ---------------------------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------------------------
struct Config {
    float walls = 12.0f;   // dB at full occlusion
    float muffle = 100.0f; // %
    float air = 100.0f;    // % of real air absorption
    bool delay = true;
    bool log = true;
};
Config g_cfg;
char g_dir[MAX_PATH];

float Clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

void LoadConfig() {
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionPropagation.ini", g_dir);
    g_cfg.walls = Clamp(ReadFloat("MAIN", "Walls", 12.0f), 0.0f, 60.0f);
    g_cfg.muffle = Clamp(ReadFloat("MAIN", "Muffle", 100.0f), 0.0f, 100.0f);
    g_cfg.air = Clamp(ReadFloat("MAIN", "Air", 100.0f), 0.0f, 1000.0f);
    g_cfg.delay = GetPrivateProfileIntA("MAIN", "Delay", 1, g_ini) != 0;
    g_cfg.log = GetPrivateProfileIntA("MAIN", "Log", 1, g_ini) != 0;
}

void LogSettings(const char* what) {
    Log("%s: Walls=%.1f Muffle=%.0f Air=%.0f Delay=%d", what, g_cfg.walls, g_cfg.muffle, g_cfg.air, g_cfg.delay);
}

// ---------------------------------------------------------------------------------------------
// Model
// ---------------------------------------------------------------------------------------------
constexpr float kSpeedOfSound = 343.0f;    // m/s
constexpr float kMinDelay = 0.015f;        // s: nearer sounds start at once
constexpr float kMaxDelay = 0.6f;          // s
constexpr float kWallCutoff = 450.0f;      // Hz behind a wall at Muffle 100
constexpr float kAirMetres = 60.0f;        // air: cutoff 20 kHz x exp(-d / 60 m) at Air 100
constexpr float kAirFloor = 2500.0f;       // Hz
constexpr float kOpen = 19000.0f;          // Hz: at or above this the filter is left open
constexpr float kNear = 1.5f;              // m: nearer sounds are never behind a wall
constexpr float kFar = 150.0f;             // m: further sounds are not traced (kept as they were)
constexpr float kSmooth = 0.12f;           // s: wall amount glide
constexpr DWORD kRetraceMs = 150;
constexpr int kTracesPerTick = 24;
constexpr float kRayOffset = 35.0f;        // UE units: the two side rays
constexpr float kEarHeight = 50.0f;        // UE units above the pawn's location

// ---------------------------------------------------------------------------------------------
// Coordinate mapping: X3D space (listener / emitters) -> level (UE units). UE_j = sign * X3D_axis[j] / scale.
// ---------------------------------------------------------------------------------------------
struct Mapping {
    volatile bool ready = false;
    bool relative = false;  // listener stays put while the pawn moves: positions are relative
    int axis[3] = {0, 1, 2};
    float sign[3] = {1, 1, 1};
    float scale = 1.0f;     // X3D units per UE unit
    float off[3] = {0, 0, 0};
};
Mapping g_map;

struct Sample {
    float p[3];  // pawn ear (UE)
    float l[3];  // listener (X3D)
};
Sample g_samples[96];
int g_sampleCount = 0;

void ToWorld(const float* x, float* w) {
    for (int j = 0; j < 3; ++j) w[j] = g_map.sign[j] * x[g_map.axis[j]] / g_map.scale + g_map.off[j];
}
float Metres(float x3dDist) { return x3dDist / g_map.scale / 100.0f; }

void Calibrate() {
    if (g_sampleCount < 12) return;
    double dLdP[3][3] = {}, dL2[3] = {}, dP2[3] = {};
    double path = 0, lpath = 0;
    for (int k = 1; k < g_sampleCount; ++k) {
        float dp[3], dl[3];
        for (int a = 0; a < 3; ++a) {
            dp[a] = g_samples[k].p[a] - g_samples[k - 1].p[a];
            dl[a] = g_samples[k].l[a] - g_samples[k - 1].l[a];
            dP2[a] += dp[a] * dp[a];
            dL2[a] += dl[a] * dl[a];
        }
        path += sqrt(double(dp[0]) * dp[0] + double(dp[1]) * dp[1] + double(dp[2]) * dp[2]);
        lpath += sqrt(double(dl[0]) * dl[0] + double(dl[1]) * dl[1] + double(dl[2]) * dl[2]);
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) dLdP[i][j] += double(dl[i]) * dp[j];
    }
    if (path < 800.0) return;  // 8 m walked
    if (lpath < path * 1e-4) {
        g_map.relative = true;
        MemoryBarrier();
        g_map.ready = true;
        Log("Listener does not move with the pawn (%.0f units walked): positions are listener-relative; walls off, "
            "air and delay off", path);
        return;
    }
    // The two horizontal UE axes (X, Y) carry the movement: find the X3D axis each one follows.
    int used[3] = {0, 0, 0};
    double scaleSum = 0;
    int scaleN = 0;
    for (int j = 0; j < 2; ++j) {
        int best = -1;
        double bestC = 0;
        for (int i = 0; i < 3; ++i) {
            if (used[i] || dL2[i] <= 0 || dP2[j] <= 0) continue;
            double c = dLdP[i][j] / sqrt(dL2[i] * dP2[j]);
            if (fabs(c) > fabs(bestC)) bestC = c, best = i;
        }
        if (best < 0 || fabs(bestC) < 0.85) return;  // more samples (a sliding window)
        used[best] = 1;
        g_map.axis[j] = best;
        g_map.sign[j] = bestC > 0 ? 1.0f : -1.0f;
        scaleSum += fabs(dLdP[best][j] / dP2[j]);
        ++scaleN;
    }
    int zi = !used[0] ? 0 : !used[1] ? 1 : 2;
    g_map.axis[2] = zi;
    g_map.scale = static_cast<float>(scaleSum / scaleN);
    // Z: measured when the pawn climbed enough, else the sign that flips the axes' handedness: Dare negates z
    // for X3DAudio (listener 0xB81AD6, emitter 0xB81708), a mirror.
    if (dP2[2] > 200.0 * 200.0 && dL2[zi] > 0 && fabs(dLdP[zi][2] / sqrt(dL2[zi] * dP2[2])) > 0.7) {
        g_map.sign[2] = dLdP[zi][2] > 0 ? 1.0f : -1.0f;
    } else {
        float m[3][3] = {};
        for (int j = 0; j < 2; ++j) m[j][g_map.axis[j]] = g_map.sign[j];
        m[2][zi] = 1.0f;
        float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                    m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        g_map.sign[2] = det > 0 ? -1.0f : 1.0f;
    }
    // Origin: the mean of pawn - mapped listener. The listener is the camera, a metre or two off the pawn;
    // within 4 m the origins are taken as the same.
    float mean[3] = {0, 0, 0};
    for (int k = 0; k < g_sampleCount; ++k) {
        for (int j = 0; j < 3; ++j) {
            float w = g_map.sign[j] * g_samples[k].l[g_map.axis[j]] / g_map.scale;
            mean[j] += (g_samples[k].p[j] - w) / g_sampleCount;
        }
    }
    float off = sqrtf(mean[0] * mean[0] + mean[1] * mean[1] + mean[2] * mean[2]);
    for (int j = 0; j < 3; ++j) g_map.off[j] = off < 400.0f ? 0.0f : mean[j];
    MemoryBarrier();  // audio threads read the mapping once ready is set
    g_map.ready = true;
    static const char kAx[] = "xyz";
    Log("Coordinates: UE X = %cX3D.%c, UE Y = %cX3D.%c, UE Z = %cX3D.%c, %.5f X3D units per UE unit, origin offset "
        "(%.0f %.0f %.0f)%s, from %d samples over %.0f units",
        g_map.sign[0] > 0 ? '+' : '-', kAx[g_map.axis[0]], g_map.sign[1] > 0 ? '+' : '-', kAx[g_map.axis[1]],
        g_map.sign[2] > 0 ? '+' : '-', kAx[g_map.axis[2]], g_map.scale, mean[0], mean[1], mean[2],
        off < 400.0f ? " (taken as 0)" : "", g_sampleCount, path);
}

// ---------------------------------------------------------------------------------------------
// Sounds (g_cs guards the table; XAudio2 is never called with it held)
// ---------------------------------------------------------------------------------------------
struct Src {
    BYTE* panner;     // key
    void* voice;      // IXAudio2SourceVoice playing it
    DWORD seenMs;     // last X3DAudioCalculate
    DWORD voiceMs;    // last panner -> voice
    DWORD traceMs;    // last trace (0 = never)
    DWORD smoothMs;
    float em[3], lis[3];  // X3D space
    float dist;           // m, < 0 = unknown
    float occTarget, occ; // 0..1; occ < 0 = not traced yet
    BYTE rayBits, rayValid, rayNext;
    UINT32 rate;
    float setFreq;        // filter written (0 = never)
};
constexpr int kSlots = 512;
Src g_src[kSlots];
CRITICAL_SECTION g_cs;
volatile float g_lis[3];
volatile DWORD g_lisMs = 0;
volatile DWORD g_gameTid = 0;
BYTE* g_levelInfo = nullptr;
int g_logLines = 0;
constexpr int kMaxLogLines = 400;

bool LogMore() {
    if (g_logLines >= kMaxLogLines) return false;
    ++g_logLines;
    return true;
}

DWORD Hash(const void* p) { return (static_cast<DWORD>(reinterpret_cast<UINT_PTR>(p)) >> 3) * 2654435761u >> 23; }

// The entry for panner (created when make), or null. g_cs held.
Src* Find(BYTE* panner, bool make, DWORD now) {
    DWORD h = Hash(panner) & (kSlots - 1);
    Src* spare = nullptr;
    for (int k = 0; k < 32; ++k) {
        Src& s = g_src[(h + k) & (kSlots - 1)];
        if (s.panner == panner) return &s;
        bool free = !s.panner || now - s.seenMs > 3000;
        if (free && !spare) spare = &s;
        if (!s.panner) break;
    }
    if (!make || !spare) return nullptr;
    memset(spare, 0, sizeof(*spare));
    spare->panner = panner;
    spare->dist = -1.0f;
    spare->occ = -1.0f;
    return spare;
}

Src* FindVoice(void* voice) {
    for (Src& s : g_src)
        if (s.panner && s.voice == voice) return &s;
    return nullptr;
}

float WallGain(float occ) { return occ > 0.0f && g_cfg.walls > 0.0f ? powf(10.0f, -g_cfg.walls * occ / 20.0f) : 1.0f; }

float Cutoff(const Src& s) {
    float cut = 20000.0f;
    float occ = s.occ > 0.0f ? s.occ : 0.0f;
    if (g_cfg.muffle > 0.0f && occ > 0.0f) cut = 20000.0f * powf(kWallCutoff / 20000.0f, g_cfg.muffle / 100.0f * occ);
    if (g_cfg.air > 0.0f && s.dist > 0.0f) {
        float a = 20000.0f * expf(-s.dist * g_cfg.air / 100.0f / kAirMetres);
        cut = fminf(cut, fmaxf(a, kAirFloor));
    }
    return cut;
}

// ---------------------------------------------------------------------------------------------
// Hooks: X3DAudioCalculate (any thread)
// ---------------------------------------------------------------------------------------------
X3DCalcFn g_x3dNext = nullptr;

void Glide(Src& s, DWORD now) {
    if (s.occ < 0.0f) return;
    float dt = s.smoothMs ? (now - s.smoothMs) / 1000.0f : 1.0f;
    s.smoothMs = now;
    float k = 1.0f - expf(-Clamp(dt, 0.0f, 1.0f) / kSmooth);
    s.occ += (s.occTarget - s.occ) * k;
}

void __cdecl Hook_X3DCalculate(const BYTE* inst, const BYTE* lis, BYTE* em, UINT32 flags, BYTE* dsp) {
    g_x3dNext(inst, lis, em, flags, dsp);
    if (!(flags & X3D_MATRIX) || !em || !lis || !dsp) return;
    __try {
        const float* lp = reinterpret_cast<const float*>(lis + LIS_Position);
        const float* ep = reinterpret_cast<const float*>(em + EM_Position);
        DWORD now = GetTickCount();
        g_lis[0] = lp[0], g_lis[1] = lp[1], g_lis[2] = lp[2];
        g_lisMs = now | 1;
        float gain = 1.0f;
        EnterCriticalSection(&g_cs);
        Src* s = Find(em - PAN_Emitter, true, now);
        if (s) {
            s->seenMs = now;
            memcpy(s->em, ep, sizeof(s->em));
            memcpy(s->lis, lp, sizeof(s->lis));
            float dx = ep[0] - lp[0], dy = ep[1] - lp[1], dz = ep[2] - lp[2];
            s->dist = g_map.ready && !g_map.relative ? Metres(sqrtf(dx * dx + dy * dy + dz * dz)) : -1.0f;
            Glide(*s, now);
            gain = WallGain(s->occ);
        }
        LeaveCriticalSection(&g_cs);
        if (gain < 0.9999f) {
            float* m = *reinterpret_cast<float**>(dsp + DSP_Matrix);
            UINT32 n = *reinterpret_cast<UINT32*>(dsp + DSP_Src) * *reinterpret_cast<UINT32*>(dsp + DSP_Dst);
            for (UINT32 i = 0; m && i < n && i < 64; ++i) m[i] *= gain;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ---------------------------------------------------------------------------------------------
// Hooks: Dare voice <- panner (any thread): the voice's low-pass
// ---------------------------------------------------------------------------------------------
ApplyFn g_applyNext = nullptr;  // FN_ApplyPanner or another mod's hook (Install)

float FilterFreq(float hz, UINT32 rate) {
    if (hz >= kOpen || !rate) return 1.0f;
    float w = 2.0f * sinf(3.14159265f * Clamp(hz, 20.0f, rate / 2.0f) / rate);
    return Clamp(w, 0.0f, 1.0f);
}

// Voices left with a closed filter (g_cs): Dare reuses voices, so one that next plays a sound with no
// position gets its filter opened again.
void* g_filtered[256];
int g_filteredCount = 0;

bool TakeFiltered(void* voice) {  // removes it; true if it was there
    for (int i = 0; i < g_filteredCount; ++i)
        if (g_filtered[i] == voice) {
            g_filtered[i] = g_filtered[--g_filteredCount];
            return true;
        }
    return false;
}
void MarkFiltered(void* voice, float freq) {
    TakeFiltered(voice);
    if (freq < 1.0f && g_filteredCount < (int)_countof(g_filtered)) g_filtered[g_filteredCount++] = voice;
}
void OpenFilter(void* voice) {
    FilterParams p = {0, 1.0f, 1.0f};
    __try {
        Fn<SetFilterFn>(voice, V_SetFilter)(voice, &p, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hook_ApplyPanner(BYTE* self, void* edx, BYTE* panner) {
    g_applyNext(self, edx, panner);
    __try {
        void* voice = self ? *reinterpret_cast<void**>(self + DV_Voice) : nullptr;
        if (!voice || !panner) return;
        DWORD now = GetTickCount();
        bool needRate = false;
        float freq = -1.0f;
        UINT32 rate = 0;
        EnterCriticalSection(&g_cs);
        Src* s = Find(panner, false, now);
        if (s && now - s->seenMs < 1000) {
            if (s->voice != voice) {
                if (Src* o = FindVoice(voice)) o->voice = nullptr;  // Dare reuses voices
                s->voice = voice;
                s->rate = 0;
                s->setFreq = 0.0f;
            }
            s->voiceMs = now;
            needRate = !s->rate;
            rate = s->rate;
        } else {
            s = nullptr;
        }
        bool reopen = !s && TakeFiltered(voice);
        LeaveCriticalSection(&g_cs);
        if (reopen) OpenFilter(voice);
        if (!s) return;
        if (needRate) {
            VoiceDetails d = {};
            Fn<GetDetailsFn>(voice, V_GetDetails)(voice, &d);
            rate = d.rate ? d.rate : 48000;
        }
        EnterCriticalSection(&g_cs);
        if (s->panner == panner && s->voice == voice) {
            s->rate = rate;
            float f = FilterFreq(Cutoff(*s), rate);
            if (s->setFreq == 0.0f || fabsf(f - s->setFreq) > 0.002f || (f == 1.0f && s->setFreq != 1.0f)) {
                s->setFreq = f;
                freq = f;
                MarkFiltered(voice, f);
            }
        }
        LeaveCriticalSection(&g_cs);
        if (freq > 0.0f) {
            FilterParams p = {0, freq, 1.4142f};
            HRESULT hr = Fn<SetFilterFn>(voice, V_SetFilter)(voice, &p, 0);
            static bool loggedFail = false;
            if (FAILED(hr) && !loggedFail) {
                loggedFail = true;
                Log("SetFilterParameters failed (%08lX): voice made without the filter flag", hr);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ---------------------------------------------------------------------------------------------
// Hooks: source voices (Start held back by distance)
// ---------------------------------------------------------------------------------------------
constexpr int kMaxVts = 8;
struct SourceVt {
    void** vt;
    StartFn start;
    StopFn stop;
    DestroyFn destroy;
};
SourceVt g_svts[kMaxVts] = {};
volatile LONG g_svtCount = 0;
CRITICAL_SECTION g_startCs;  // held while held starts are released; Stop / Destroy wait on it

const SourceVt* SvtOf(void* voice) {
    void** vt = Vt(voice);
    for (LONG i = 0; i < g_svtCount; ++i)
        if (g_svts[i].vt == vt) return &g_svts[i];
    return nullptr;
}

struct Held {
    void* voice;
    UINT32 flags;
    DWORD due;
};
Held g_held[64];
int g_heldCount = 0;  // g_cs
int g_heldTotal = 0, g_startTotal = 0;

void DropHeld(void* voice) {  // g_cs held
    for (int i = 0; i < g_heldCount;)
        if (g_held[i].voice == voice) g_held[i] = g_held[--g_heldCount];
        else ++i;
}

HRESULT __stdcall Hook_Start(void* self, UINT32 flags, UINT32 op) {
    const SourceVt* v = SvtOf(self);
    {
        DWORD now = GetTickCount();
        EnterCriticalSection(&g_cs);
        Src* s = FindVoice(self);
        bool reopen = !(s && now - s->voiceMs < 100) && TakeFiltered(self);
        if (reopen && s) s->voice = nullptr;
        LeaveCriticalSection(&g_cs);
        if (reopen) OpenFilter(self);
    }
    if (g_cfg.delay && op == 0) {
        bool held = false;
        float delay = 0.0f;
        DWORD now = GetTickCount();
        EnterCriticalSection(&g_cs);
        ++g_startTotal;
        Src* s = FindVoice(self);
        if (s && now - s->voiceMs < 100 && s->dist > 0.0f) {
            delay = fminf(s->dist / kSpeedOfSound, kMaxDelay);
            if (delay >= kMinDelay && g_heldCount < (int)_countof(g_held)) {
                DropHeld(self);
                g_held[g_heldCount++] = {self, flags, now + static_cast<DWORD>(delay * 1000.0f)};
                ++g_heldTotal;
                held = true;
            }
        }
        LeaveCriticalSection(&g_cs);
        if (held) {
            if (LogMore()) Log("Start held %.0f ms (%.0f m)", delay * 1000.0f, delay * kSpeedOfSound);
            return S_OK;
        }
    }
    return v->start(self, flags, op);
}

HRESULT __stdcall Hook_Stop(void* self, UINT32 flags, UINT32 op) {
    EnterCriticalSection(&g_startCs);
    EnterCriticalSection(&g_cs);
    DropHeld(self);
    LeaveCriticalSection(&g_cs);
    LeaveCriticalSection(&g_startCs);
    return SvtOf(self)->stop(self, flags, op);
}

void __stdcall Hook_Destroy(void* self) {
    EnterCriticalSection(&g_startCs);
    EnterCriticalSection(&g_cs);
    DropHeld(self);
    TakeFiltered(self);
    if (Src* s = FindVoice(self)) s->voice = nullptr;
    LeaveCriticalSection(&g_cs);
    LeaveCriticalSection(&g_startCs);
    SvtOf(self)->destroy(self);
}

volatile bool g_running = true;

DWORD WINAPI StartThread(LPVOID) {
    while (g_running) {
        Sleep(3);
        EnterCriticalSection(&g_startCs);
        Held due[64];
        int n = 0;
        DWORD now = GetTickCount();
        EnterCriticalSection(&g_cs);
        for (int i = 0; i < g_heldCount;) {
            if (static_cast<LONG>(now - g_held[i].due) >= 0) {
                due[n++] = g_held[i];
                g_held[i] = g_held[--g_heldCount];
            } else {
                ++i;
            }
        }
        LeaveCriticalSection(&g_cs);
        for (int i = 0; i < n; ++i) {
            __try {
                if (const SourceVt* v = SvtOf(due[i].voice)) v->start(due[i].voice, due[i].flags, 0);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        LeaveCriticalSection(&g_startCs);
    }
    return 0;
}

HMODULE ModuleOf(const void* p) {
    HMODULE m = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCSTR>(p), &m);
    return m;
}

// Hooked once per vtable, or again when it holds the DLL's own function (XAudio2 reloaded at the same
// address). A hook stacked on ours later is left alone: it calls ours.
template <class T>
bool NeedsHook(T* table, LONG count, void** vt, int slot, void* hook, T** found) {
    *found = nullptr;
    for (LONG i = 0; i < count; ++i)
        if (table[i].vt == vt) *found = &table[i];
    if (vt[slot] == hook) return false;
    if (!*found) return true;
    HMODULE m = ModuleOf(vt);
    return m && ModuleOf(vt[slot]) == m;
}

CRITICAL_SECTION g_hookCs;

void HookSourceVt(void* voice) {
    void** vt = Vt(voice);
    EnterCriticalSection(&g_hookCs);
    SourceVt* e = nullptr;
    if (NeedsHook(g_svts, g_svtCount, vt, S_Start, reinterpret_cast<void*>(&Hook_Start), &e)) {
        bool fresh = !e;
        if (fresh && g_svtCount < kMaxVts) e = &g_svts[g_svtCount];
        if (e) {
            e->vt = vt;
            e->start = reinterpret_cast<StartFn>(vt[S_Start]);
            e->stop = reinterpret_cast<StopFn>(vt[S_Stop]);
            e->destroy = reinterpret_cast<DestroyFn>(vt[V_Destroy]);
            if (fresh) InterlockedIncrement(&g_svtCount);  // visible before the slots point at the hooks
            DWORD b = reinterpret_cast<DWORD>(vt);
            bool ok = PatchSlot(b, S_Start * 4, reinterpret_cast<void*>(&Hook_Start)) &&
                      PatchSlot(b, S_Stop * 4, reinterpret_cast<void*>(&Hook_Stop)) &&
                      PatchSlot(b, V_Destroy * 4, reinterpret_cast<void*>(&Hook_Destroy));
            Log("Source voice vtable %p: %s", vt, ok ? "hooked" : "PATCH FAILED");
        } else {
            Log("Source voice vtable %p: too many vtables, not hooked", vt);
        }
    }
    LeaveCriticalSection(&g_hookCs);
}

// ---------------------------------------------------------------------------------------------
// Hooks: engine (CreateSourceVoice adds the filter flag)
// ---------------------------------------------------------------------------------------------
struct EngineVt {
    void** vt;
    CreateSourceFn createSource;
};
EngineVt g_evts[kMaxVts] = {};
volatile LONG g_evtCount = 0;
CoCreateFn g_coNext = nullptr;

const EngineVt* EngineOf(void* engine) {
    void** vt = Vt(engine);
    for (LONG i = 0; i < g_evtCount; ++i)
        if (g_evts[i].vt == vt) return &g_evts[i];
    return nullptr;
}

HRESULT __stdcall Hook_CreateSource(void* self, void** pp, const WAVEFORMATEX* fmt, UINT32 flags, float ratio,
                                    void* cb, const void* sends, const void* fx) {
    CreateSourceFn create = EngineOf(self)->createSource;
    HRESULT hr = create(self, pp, fmt, flags | VOICE_USEFILTER, ratio, cb, sends, fx);
    if (FAILED(hr) && !(flags & VOICE_USEFILTER)) hr = create(self, pp, fmt, flags, ratio, cb, sends, fx);
    if (SUCCEEDED(hr) && pp && *pp) {
        __try {
            HookSourceVt(*pp);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return hr;
}

void HookEngine(void* engine) {
    void** vt = Vt(engine);
    EnterCriticalSection(&g_hookCs);
    EngineVt* e = nullptr;
    if (NeedsHook(g_evts, g_evtCount, vt, E_CreateSource, reinterpret_cast<void*>(&Hook_CreateSource), &e)) {
        bool fresh = !e;
        if (fresh && g_evtCount < kMaxVts) e = &g_evts[g_evtCount];
        if (e) {
            e->vt = vt;
            e->createSource = reinterpret_cast<CreateSourceFn>(vt[E_CreateSource]);
            if (fresh) InterlockedIncrement(&g_evtCount);
            bool ok = PatchSlot(reinterpret_cast<DWORD>(vt), E_CreateSource * 4, reinterpret_cast<void*>(&Hook_CreateSource));
            Log("XAudio2 engine %p (vtable %p): %s", engine, vt, ok ? "hooked" : "PATCH FAILED");
        }
    }
    LeaveCriticalSection(&g_hookCs);
}

HRESULT __stdcall Hook_CoCreateInstance(REFCLSID clsid, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID* pv) {
    HRESULT hr = g_coNext(clsid, outer, ctx, iid, pv);
    if (SUCCEEDED(hr) && pv && *pv && IsEqualGUID(iid, IID_IXAudio2_) && IsEqualGUID(clsid, CLSID_XAudio2_4)) {
        __try {
            HookEngine(*pv);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("Fault while hooking XAudio2");
        }
    }
    return hr;
}

// ---------------------------------------------------------------------------------------------
// Game thread: mapping samples and wall traces
// ---------------------------------------------------------------------------------------------
TickFn g_tickNext = nullptr;  // FN_Tick or another mod's hook (Install)
inline DWORD U32(BYTE* p, DWORD off) { return *reinterpret_cast<DWORD*>(p + off); }
inline BYTE* PTR(BYTE* p, DWORD off) { return reinterpret_cast<BYTE*>(U32(p, off)); }

// True when something solid lies between a and b.
bool Blocked(BYTE* level, BYTE* pawn, const float* a, const float* b) {
    alignas(16) BYTE hit[0x80];
    memset(hit, 0, sizeof(hit));
    reinterpret_cast<InitFn>(FN_CheckResultInit)(hit, nullptr);
    int clear = reinterpret_cast<LineCheckFn>(FN_SingleLineCheck)(level, nullptr, hit, pawn, b, a, TRACE_Flags,
                                                                   reinterpret_cast<const void*>(TRACE_Tag),
                                                                   reinterpret_cast<const void*>(TRACE_ZeroExtent));
    BYTE* actor = *reinterpret_cast<BYTE**>(hit + 4);
    return !clear && actor != pawn;
}

struct Job {
    BYTE* panner;
    float world[3];
    int ray;
};

void TraceWalls(BYTE* level, BYTE* pawn, const float* ear) {
    if (!g_map.ready || g_map.relative || (g_cfg.walls <= 0.0f && g_cfg.muffle <= 0.0f)) return;
    Job jobs[kTracesPerTick];
    int n = 0;
    DWORD now = GetTickCount();
    EnterCriticalSection(&g_cs);
    for (Src& s : g_src) {
        if (n >= kTracesPerTick) break;
        if (!s.panner || now - s.seenMs > 300 || s.dist < 0.0f) continue;
        // Near the listener (camera) or the pawn (own gear, footsteps): never behind a wall.
        float w[3];
        ToWorld(s.em, w);
        float px = w[0] - ear[0], py = w[1] - ear[1], pz = w[2] - ear[2];
        if (s.dist < kNear || px * px + py * py + pz * pz < kNear * kNear * 1e4f) {
            s.occTarget = 0.0f;
            if (s.occ < 0.0f) s.occ = 0.0f;
            continue;
        }
        if (s.dist > kFar || (s.traceMs && now - s.traceMs < kRetraceMs)) continue;
        Job& j = jobs[n++];
        j.panner = s.panner;
        memcpy(j.world, w, sizeof(w));
        j.ray = s.traceMs ? s.rayNext : 0;
        s.traceMs = now;
    }
    LeaveCriticalSection(&g_cs);
    for (int i = 0; i < n; ++i) {
        float a[3] = {ear[0], ear[1], ear[2]}, b[3] = {jobs[i].world[0], jobs[i].world[1], jobs[i].world[2]};
        float dz = jobs[i].ray == 1 ? kRayOffset : jobs[i].ray == 2 ? -kRayOffset : 0.0f;
        a[2] += dz, b[2] += dz;
        // Stop short of the source: a sound inside its own actor's collision must not block itself.
        float d[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        float len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (len > 1.0f) {
            float back = fminf(50.0f, len * 0.1f) / len;
            for (int k = 0; k < 3; ++k) b[k] -= d[k] * back;
        }
        bool blocked = false;
        __try {
            blocked = Blocked(level, pawn, a, b);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            blocked = false;
        }
        EnterCriticalSection(&g_cs);
        if (Src* s = Find(jobs[i].panner, false, now)) {
            BYTE bit = static_cast<BYTE>(1 << jobs[i].ray);
            s->rayValid |= bit;
            s->rayBits = static_cast<BYTE>(blocked ? s->rayBits | bit : s->rayBits & ~bit);
            int valid = 0, hits = 0;
            for (int r = 0; r < 3; ++r) {
                if (s->rayValid & (1 << r)) {
                    ++valid;
                    if (s->rayBits & (1 << r)) ++hits;
                }
            }
            s->occTarget = valid ? static_cast<float>(hits) / valid : 0.0f;
            if (s->occ < 0.0f) s->occ = s->occTarget, s->smoothMs = now;  // a new sound starts where it is
            s->rayNext = static_cast<BYTE>((jobs[i].ray + 1) % 3);
        }
        LeaveCriticalSection(&g_cs);
    }
}

void Update(BYTE* eng) {
    g_gameTid = GetCurrentThreadId();
    BYTE* aim = reinterpret_cast<CdeclPtrFn>(FN_GetAIManager)();
    BYTE* li = aim ? PTR(aim, AIM_LevelInfo) : nullptr;
    if (li != g_levelInfo) {  // new map: forget the walls (the mapping is the game's, it stays)
        g_levelInfo = li;
        EnterCriticalSection(&g_cs);
        for (Src& s : g_src) s.occ = -1.0f, s.occTarget = 0.0f, s.traceMs = 0, s.rayValid = 0;
        LeaveCriticalSection(&g_cs);
    }
    BYTE* pc = reinterpret_cast<PtrFn>(FN_LocalController)(eng, nullptr);
    BYTE* pawn = pc ? PTR(pc, PC_Pawn) : nullptr;
    if (!pawn || !(U32(pawn, ACTOR_Flags64) & 0x100000)) return;
    BYTE* level = PTR(pawn, ACTOR_XLevel);
    if (!level) return;
    const float* loc = reinterpret_cast<const float*>(pawn + ACTOR_Location);
    float ear[3] = {loc[0], loc[1], loc[2] + kEarHeight};
    DWORD now = GetTickCount();
    if (!g_map.ready && g_lisMs && now - g_lisMs < 200) {
        float l[3] = {g_lis[0], g_lis[1], g_lis[2]};
        Sample* last = g_sampleCount ? &g_samples[g_sampleCount - 1] : nullptr;
        float dx = last ? ear[0] - last->p[0] : 1e9f, dy = last ? ear[1] - last->p[1] : 0.0f;
        if (!last || dx * dx + dy * dy > 60.0f * 60.0f) {
            if (g_sampleCount >= (int)_countof(g_samples)) {
                memmove(g_samples, g_samples + 1, sizeof(g_samples) - sizeof(Sample));
                --g_sampleCount;
            }
            Sample& s = g_samples[g_sampleCount++];
            memcpy(s.p, ear, sizeof(ear));
            memcpy(s.l, l, sizeof(l));
            Calibrate();
        }
    }
    TraceWalls(level, pawn, ear);
}

void __fastcall Hook_Tick(BYTE* eng, void* edx, float dt) {
    g_tickNext(eng, edx, dt);
    __try {
        Update(eng);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
bool InExe(DWORD p) { return p >= 0x400000 && p < 0x1600000; }

bool Install() {
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Unexpected image base; disabled");
        return false;
    }
    int build = scc::GameBuild();
    Log("Game build: %s", scc::BuildName(build));
    ResolveAddresses();
    if (!FN_Tick) {
        Log("Not available on %s", scc::BuildName(build));
        return false;
    }
    bool ubi = build == scc::BUILD_UBI2015;
    bool ok = true;
    for (const Sig& s : kSigs) {
        if (!CheckBytes(*s.va, ubi && s.hexUbi ? s.hexUbi : s.hex)) {
            Log("Signature mismatch at %08lX (%s)", *s.va, s.what);
            ok = false;
        }
    }
    if (!ok) return false;
    scc::PatchLock lock;
    DWORD apply = *reinterpret_cast<DWORD*>(VT_DareVoice + SLOT_ApplyPanner);
    DWORD tick = *reinterpret_cast<DWORD*>(VT_GameEngine + SLOT_Tick);
    if ((apply != FN_ApplyPanner && InExe(apply)) || (tick != FN_Tick && InExe(tick))) {
        Log("Unexpected vtable entries (apply panner %08lX, tick %08lX); nothing was changed", apply, tick);
        return false;
    }
    g_applyNext = reinterpret_cast<ApplyFn>(apply);
    g_tickNext = reinterpret_cast<TickFn>(tick);
    g_x3dNext = *reinterpret_cast<X3DCalcFn*>(IAT_X3DCalculate);
    g_coNext = *reinterpret_cast<CoCreateFn*>(IAT_CoCreateInstance);
    if (!g_x3dNext || !g_coNext) {
        Log("Imports not bound; nothing was changed");
        return false;
    }
    ok = PatchSlot(IAT_CoCreateInstance, 0, reinterpret_cast<void*>(&Hook_CoCreateInstance)) &&
         PatchSlot(IAT_X3DCalculate, 0, reinterpret_cast<void*>(&Hook_X3DCalculate)) &&
         PatchSlot(VT_DareVoice, SLOT_ApplyPanner, reinterpret_cast<void*>(&Hook_ApplyPanner)) &&
         PatchSlot(VT_GameEngine, SLOT_Tick, reinterpret_cast<void*>(&Hook_Tick));
    Log("Hooks %s%s%s", ok ? "installed" : "FAILED", apply != FN_ApplyPanner ? " (apply panner chained)" : "",
        tick != FN_Tick ? " (tick chained)" : "");
    return ok;
}

}  // namespace

// Re-reads the INI (Conviction.Sync, game thread). Log is start-up only.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;
    bool log = g_cfg.log;
    LoadConfig();
    g_cfg.log = log;
    LogSettings("Settings reloaded (Conviction.Sync)");
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    if (!IsGameProcess()) return TRUE;

    InitializeCriticalSection(&scc::g_logLock);
    InitializeCriticalSection(&g_cs);
    InitializeCriticalSection(&g_startCs);
    InitializeCriticalSection(&g_hookCs);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    LoadConfig();
    if (g_cfg.log) g_log = OpenLog(g_dir, "ConvictionPropagation");
    LogSettings("ConvictionPropagation 1 loaded");
    if (!Install()) {
        Log("Unsupported game build; nothing was changed");
        return TRUE;
    }
    if (HANDLE t = CreateThread(nullptr, 0, StartThread, nullptr, 0, nullptr)) CloseHandle(t);
    return TRUE;
}
