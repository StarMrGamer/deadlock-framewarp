// Deadlock Frame Warp for AMD / Vulkan
//
// Enables and fixes OptiScaler's Vulkan late-latched Reprojection output for
// Deadlock's Vulkan renderer (RDNA3 / RADV tested).
//
// OptiScaler's Vulkan "upscaler input" Reprojection path has three issues on
// this game that this ASI plugin works around at runtime:
//
//   1. Reproject::FilloutStruct gets no camera basis and asserts inside
//      XMMatrixRotationAxis. We provide a fixed orthonormal Z-up basis in
//      IFGFeature::FilloutReprojectionData.
//   2. InputCollection::startCollectingForFrame is only wired from the D3D
//      latency-marker hook, so on Vulkan the mouse delta slots are never
//      reset and accumulate forever. We call it from IFGFeature::StartNewFrame.
//   3. With no game-camera feed, OptiScaler's auto-calibration stays at
//      1 pixel-angle per mouse count. Deadlock defaults to sensitivity 0.4
//      and m_yaw / m_pitch 0.022 deg/count, so we write the matching
//      calibration into ReprojectionParams in Reproject_Vk::Dispatch.
//
// Hook targets are fixed RVAs in the installed OptiScaler build
// (v10.0.0-dev a1e0e193, 20261127_133104, loaded as winmm.dll):
//   FilloutReprojectionData  0x083d40
//   IFGFeature::StartNewFrame 0x0836d0
//   Reproject_Vk::Dispatch    0x175c80
// See docs/HOW_IT_WORKS.md for the field layouts and offsets.

#include <windows.h>
#include <tlhelp32.h>
#include "MinHook.h"
#include "optiscaler_plugin.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>

namespace {

constexpr const char* kVersion = "0.3.0";

constexpr uint32_t kRvaFilloutReprojectionData = 0x083d40;
constexpr uint32_t kRvaStartNewFrame = 0x0836d0;
constexpr uint32_t kRvaDispatch = 0x175c80;
constexpr uint32_t kRvaInputCollectionGetInstance = 0x07a990;
constexpr uint32_t kRvaMutexLock = 0x4ab920;
constexpr uint32_t kRvaMutexUnlock = 0x4ab930;
constexpr uint32_t kRvaHkRegisterRawInputDevices = 0x11a270;
constexpr uint32_t kRvaRawInputHookInstance = 0x1b06df0;
constexpr uint32_t kRvaRegisterRawInputDevicesTrampoline = 0x1b0cfc0;

uint8_t* g_winmm = nullptr;
char g_logPath[MAX_PATH] = {};
char g_pluginDir[MAX_PATH] = {};
bool g_configLoaded = false;
bool g_sensitivityOverride = false;
float g_sensitivity = 0.4f;
float g_ySensitivityScale = 1.0f;
float g_mYaw = 0.022f;
float g_mPitch = 0.022f;
float g_strength = 1.0f;

bool readEnvFloatOpt(const char* name, float* out) {
    char buf[64] = {};
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf) || !out) return false;
    char* end = nullptr;
    float v = std::strtof(buf, &end);
    if (end == buf) return false;
    *out = v;
    return true;
}

void initPaths() {
    char path[MAX_PATH] = {};
    HMODULE self = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&initPaths), &self) &&
        self && GetModuleFileNameA(self, path, sizeof(path))) {
        char* slash = std::strrchr(path, '\\');
        if (slash) {
            slash[1] = 0;
            std::strncpy(g_pluginDir, path, sizeof(g_pluginDir) - 1);
        }
    }
    DWORD n = GetEnvironmentVariableA("FRAMEWARP_LOG", path, sizeof(path));
    if (n > 0 && n < sizeof(path)) {
        std::strncpy(g_logPath, path, sizeof(g_logPath) - 1);
    } else if (g_pluginDir[0]) {
        std::snprintf(g_logPath, sizeof(g_logPath), "%sframewarp.log", g_pluginDir);
    } else {
        std::strncpy(g_logPath, "framewarp.log", sizeof(g_logPath) - 1);
    }
}

char* trim(char* s) {
    while (*s && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) ++s;
    char* e = s + std::strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) --e;
    *e = 0;
    return s;
}

bool ieq(const char* a, const char* b) {
    while (*a && *b) {
        if (std::tolower(static_cast<unsigned char>(*a)) != std::tolower(static_cast<unsigned char>(*b))) return false;
        ++a;
        ++b;
    }
    return *a == 0 && *b == 0;
}

void loadConfigFile() {
    if (g_configLoaded) return;
    g_configLoaded = true;
    if (!g_pluginDir[0]) return;
    char path[MAX_PATH] = {};
    std::snprintf(path, sizeof(path), "%sframewarp.ini", g_pluginDir);
    FILE* f = std::fopen(path, "rb");
    if (!f) return;
    char line[512];
    while (std::fgets(line, sizeof(line), f)) {
        char* p = trim(line);
        if (!*p || *p == '#' || *p == ';' || *p == '[') continue;
        char* eq = std::strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char* key = trim(p);
        char* val = trim(eq + 1);
        float v = std::strtof(val, nullptr);
        if (ieq(key, "Sensitivity")) { g_sensitivity = v; g_sensitivityOverride = true; }
        else if (ieq(key, "YSensitivityScale")) g_ySensitivityScale = v;
        else if (ieq(key, "MYaw")) g_mYaw = v;
        else if (ieq(key, "MPitch")) g_mPitch = v;
        else if (ieq(key, "Strength")) g_strength = v;
    }
    std::fclose(f);
}

// Code signatures of the supported OptiScaler build (v10.0.0-dev a1e0e193,
// 20261127_133104). Auto-detects the proxy DLL name (winmm.dll, dxgi.dll, ...).
struct Sig {
    uint32_t rva;
    uint8_t bytes[16];
};

constexpr Sig kBuildSigs[] = {
    {kRvaFilloutReprojectionData,
     {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x18, 0x56, 0x57, 0x41, 0x55, 0x41, 0x56}},
    {kRvaStartNewFrame,
     {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x55, 0x57, 0x41, 0x56, 0x48, 0x8d}},
    {kRvaDispatch,
     {0x48, 0x89, 0x5c, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57}},
    {kRvaHkRegisterRawInputDevices,
     {0x40, 0x53, 0x55, 0x41, 0x57, 0x48, 0x83, 0xec, 0x30, 0x8b, 0xea, 0x45, 0x8b, 0xf8, 0x48, 0x8b}},
};

constexpr uint32_t kMaxSigRva = 0x175c80;

bool readable_range(const void* addr, size_t size) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const uintptr_t begin = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t end = begin + mbi.RegionSize;
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    return a >= begin && a + size <= end;
}

bool module_matches(uint8_t* base, size_t moduleSize) {
    if (!base) return false;
    if (moduleSize && moduleSize < kMaxSigRva + 16) return false;
    for (const auto& sig : kBuildSigs) {
        const uint8_t* p = base + sig.rva;
        if (!moduleSize && !readable_range(p, 16)) return false;
        if (std::memcmp(p, sig.bytes, 16) != 0) return false;
    }
    return true;
}

HMODULE find_optiscaler_module(char* pathOut, size_t pathOutSize) {
    pathOut[0] = 0;

    // Optional override: FRAMEWARP_MODULE=dxgi.dll / full path (already loaded).
    char envName[MAX_PATH] = {};
    if (GetEnvironmentVariableA("FRAMEWARP_MODULE", envName, sizeof(envName)) > 0) {
        HMODULE h = GetModuleHandleA(envName);
        if (h && module_matches(reinterpret_cast<uint8_t*>(h), 0)) return h;
    }

    // Common OptiScaler proxy names.
    static const wchar_t* const kNames[] = {L"winmm.dll", L"dxgi.dll", L"d3d12.dll", L"d3d11.dll",
                                            L"d3d9.dll", L"version.dll", L"wininet.dll", L"dinput8.dll"};
    for (auto* name : kNames) {
        HMODULE h = GetModuleHandleW(name);
        if (h && module_matches(reinterpret_cast<uint8_t*>(h), 0)) {
            GetModuleFileNameA(h, pathOut, static_cast<DWORD>(pathOutSize));
            return h;
        }
    }

    // Enumerate all loaded modules (covers renamed proxy DLLs).
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                if (me.modBaseSize >= kMaxSigRva + 16 &&
                    module_matches(reinterpret_cast<uint8_t*>(me.modBaseAddr), me.modBaseSize)) {
                    HMODULE h = reinterpret_cast<HMODULE>(me.modBaseAddr);
                    GetModuleFileNameA(h, pathOut, static_cast<DWORD>(pathOutSize));
                    CloseHandle(snap);
                    return h;
                }
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Auto-detect the current Deadlock sensitivity from Steam userdata settings
// ---------------------------------------------------------------------------
bool to_win_path(const char* in, char* out, size_t outSize) {
    if (!in || !*in || !out || outSize < 4) return false;
    size_t j = 0;
    auto put = [&](char c) { if (j + 1 < outSize) out[j++] = c; };
    if (in[0] == '/') {
        put('Z'); put(':');
        for (const char* p = in; *p && j + 1 < outSize; ++p) put(*p == '/' ? '\\' : *p);
    } else {
        for (const char* p = in; *p && j + 1 < outSize; ++p) put(*p == '/' ? '\\' : *p);
    }
    out[j] = 0;
    return j > 0;
}

void add_userdata_candidate(const char* root, char* dirs[], int* count, int maxCount) {
    if (!root || !*root || !dirs || !count || *count >= maxCount) return;
    char winRoot[MAX_PATH] = {};
    if (!to_win_path(root, winRoot, sizeof(winRoot))) return;
    size_t len = std::strlen(winRoot);
    while (len > 0 && (winRoot[len - 1] == '\\' || winRoot[len - 1] == '/')) winRoot[--len] = 0;
    char path[MAX_PATH] = {};
    std::snprintf(path, sizeof(path), "%s\\userdata", winRoot);
    for (int i = 0; i < *count; ++i)
        if (ieq(dirs[i], path)) return;
    dirs[*count] = _strdup(path);
    ++*count;
}

void parse_sensitivity_file(const char* path, float* sens, float* yScale) {
    FILE* f = std::fopen(path, "rb");
    if (!f) return;
    char line[512];
    while (std::fgets(line, sizeof(line), f)) {
        char* p = trim(line);
        if (!*p || *p == '#' || *p == ';') continue;
        char* eq = std::strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char* key = trim(p);
        char* val = trim(eq + 1);
        if (*val == '"') ++val;
        if (ieq(key, "mouse_sensitivity")) {
            char* end = nullptr;
            float v = std::strtof(val, &end);
            if (end != val && v >= 0.0f && v < 100.0f) *sens = v;
        } else if (ieq(key, "mouse_sensitivity_y_scale")) {
            char* end = nullptr;
            float v = std::strtof(val, &end);
            if (end != val && v > 0.0f && v < 100.0f) *yScale = v;
        }
    }
    std::fclose(f);
}

bool find_deadlock_sensitivity(float* outSens, float* outYScale, char* outPath, size_t outPathSize) {
    if (!outSens || !outYScale) return false;
    char* dirs[10] = {};
    int dirCount = 0;

    char env[MAX_PATH] = {};
    if (GetEnvironmentVariableA("STEAM_COMPAT_CLIENT_INSTALL_PATH", env, sizeof(env)) > 0)
        add_userdata_candidate(env, dirs, &dirCount, 10);
    if (GetEnvironmentVariableA("SteamPath", env, sizeof(env)) > 0)
        add_userdata_candidate(env, dirs, &dirCount, 10);
    if (GetEnvironmentVariableA("STEAM_PATH", env, sizeof(env)) > 0)
        add_userdata_candidate(env, dirs, &dirCount, 10);
    if (GetEnvironmentVariableA("HOME", env, sizeof(env)) > 0) {
        char p[MAX_PATH] = {};
        std::snprintf(p, sizeof(p), "%s/.local/share/Steam", env);
        add_userdata_candidate(p, dirs, &dirCount, 10);
    }
    if (GetEnvironmentVariableA("ProgramFiles(x86)", env, sizeof(env)) > 0) {
        char p[MAX_PATH] = {};
        std::snprintf(p, sizeof(p), "%s\\Steam", env);
        add_userdata_candidate(p, dirs, &dirCount, 10);
    }
    if (GetEnvironmentVariableA("ProgramFiles", env, sizeof(env)) > 0) {
        char p[MAX_PATH] = {};
        std::snprintf(p, sizeof(p), "%s\\Steam", env);
        add_userdata_candidate(p, dirs, &dirCount, 10);
    }
    HKEY key = nullptr;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        char steamPath[MAX_PATH] = {};
        DWORD size = sizeof(steamPath) - 1;
        if (RegQueryValueExA(key, "SteamPath", nullptr, nullptr, reinterpret_cast<BYTE*>(steamPath), &size) == ERROR_SUCCESS)
            add_userdata_candidate(steamPath, dirs, &dirCount, 10);
        RegCloseKey(key);
    }

    ULARGE_INTEGER bestTime{};
    bool found = false;
    float bestSens = 0.4f, bestY = 1.0f;
    char bestPath[MAX_PATH] = {};

    for (int i = 0; i < dirCount; ++i) {
        char pattern[MAX_PATH] = {};
        std::snprintf(pattern, sizeof(pattern), "%s\\*", dirs[i]);
        WIN32_FIND_DATAA fd{};
        HANDLE h = FindFirstFileA(pattern, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || std::strcmp(fd.cFileName, ".") == 0 ||
                std::strcmp(fd.cFileName, "..") == 0)
                continue;
            char file[MAX_PATH] = {};
            std::snprintf(file, sizeof(file), "%s\\%s\\1422450\\remote\\cfg\\citadel_hero_settings.lst", dirs[i],
                          fd.cFileName);
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (!GetFileAttributesExA(file, GetFileExInfoStandard, &fad)) continue;
            float sens = 0.4f, yscale = 1.0f;
            parse_sensitivity_file(file, &sens, &yscale);
            ULARGE_INTEGER t{};
            t.LowPart = fad.ftLastWriteTime.dwLowDateTime;
            t.HighPart = fad.ftLastWriteTime.dwHighDateTime;
            if (!found || t.QuadPart > bestTime.QuadPart) {
                found = true;
                bestTime = t;
                bestSens = sens;
                bestY = yscale;
                std::strncpy(bestPath, file, sizeof(bestPath) - 1);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    for (int i = 0; i < dirCount; ++i) std::free(dirs[i]);
    if (!found) return false;
    *outSens = bestSens;
    *outYScale = bestY;
    if (outPath && outPathSize) {
        std::strncpy(outPath, bestPath, outPathSize - 1);
        outPath[outPathSize - 1] = 0;
    }
    return true;
}

void logv(const char* fmt, ...) {
    if (!g_logPath[0]) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > static_cast<int>(sizeof(buf) - 2)) n = sizeof(buf) - 2;
    buf[n++] = '\n';
    buf[n] = 0;

    HANDLE h = CreateFileA(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    SetFilePointer(h, 0, nullptr, FILE_END);
    DWORD written = 0;
    WriteFile(h, buf, static_cast<DWORD>(n), &written, nullptr);
    CloseHandle(h);
}

// ---------------------------------------------------------------------------
// 1. Camera basis for Reproject::FilloutStruct
// ---------------------------------------------------------------------------
using PFN_fillout = void(__fastcall*)(void*, void*, int);
PFN_fillout g_orig_fillout = nullptr;
volatile long g_fillout_count = 0;

void __fastcall hk_fillout_reproj(void* self, void* data, int fIndex) {
    if (g_orig_fillout) g_orig_fillout(self, data, fIndex);
    uint8_t* d = reinterpret_cast<uint8_t*>(data);
    if (!d) return;

    // FilloutData (OptiScaler v10 Vulkan build):
    //   0x04 width, 0x08 height, 0x18 cameraVFov, 0x1c cameraAspectRatio
    //   0x20 up[3], 0x2c right[3], 0x38 forward[3], 0x44 prevForward[3]
    //   0x50 position[3], 0x60 prevUp[3], 0x6c prevRight[3], 0x78 prevPosition[3]
    //   0x84 cameraNear, 0x88 cameraFar
    auto put3 = [&](size_t off, float x, float y, float z) {
        float* p = reinterpret_cast<float*>(d + off);
        p[0] = x;
        p[1] = y;
        p[2] = z;
    };

    // Orthonormal Z-up frame: forward +X, up +Z, right +Y. For rotation-only
    // mouse reprojection only the handedness/orthonormality matters.
    put3(0x20, 0.0f, 0.0f, 1.0f);  // up
    put3(0x2c, 0.0f, 1.0f, 0.0f);  // right
    put3(0x38, 1.0f, 0.0f, 0.0f);  // forward
    put3(0x44, 1.0f, 0.0f, 0.0f);  // prev forward
    put3(0x50, 0.0f, 0.0f, 0.0f);  // position
    put3(0x60, 0.0f, 0.0f, 1.0f);  // prev up
    put3(0x6c, 0.0f, 1.0f, 0.0f);  // prev right
    put3(0x78, 0.0f, 0.0f, 0.0f);  // prev position

    float* vfov = reinterpret_cast<float*>(d + 0x18);
    float* aspect = reinterpret_cast<float*>(d + 0x1c);
    uint32_t sw = *reinterpret_cast<uint32_t*>(d + 0x04);
    uint32_t sh = *reinterpret_cast<uint32_t*>(d + 0x08);
    if (sw && sh) *aspect = static_cast<float>(sw) / static_cast<float>(sh);
    if (!(*vfov > 0.01f && *vfov < 3.0f)) *vfov = 60.0f * 0.017453292519943295f;
    *reinterpret_cast<float*>(d + 0x84) = 0.1f;
    *reinterpret_cast<float*>(d + 0x88) = 100000.0f;

    long n = InterlockedIncrement(&g_fillout_count);
    if (n <= 2) logv("FilloutReprojectionData #%ld fIndex=%d %ux%u vfov=%.4f", n, fIndex, sw, sh, *vfov);
}

// ---------------------------------------------------------------------------
// 2. Reset the mouse delta collection at each new frame
// ---------------------------------------------------------------------------
// InputCollection layout in this OptiScaler build:
//   +0x000 mutex A (8 bytes)         +0x008 mutex B (8 bytes)
//   +0x010 simToPresentDeltas[8]     (InputDelta = {int32 x, int32 y, uint64 ts} = 16 bytes)
//   +0x090 inProgressSimToSimDelta   (16 bytes)
//   +0x0a0 simToSimDeltas[8]         (16 bytes each)
//   +0x120 cumulativeX / cumulativeY (uint32 each)
//   +0x128 simStartCumulative[8]     (XMINT2 = 8 bytes each)
//   +0x168 lastSimFrameId            (uint64)
//   +0x170 liveSinks vector          (volatile uint64_t** begin/end)
void start_collecting_for_frame(uint64_t frameId) {
    if (!g_winmm) return;
    auto getInst = reinterpret_cast<void*(*)()>(g_winmm + kRvaInputCollectionGetInstance);
    auto lock = reinterpret_cast<void(*)(void*)>(g_winmm + kRvaMutexLock);
    auto unlock = reinterpret_cast<void(*)(void*)>(g_winmm + kRvaMutexUnlock);
    uint8_t* inst = reinterpret_cast<uint8_t*>(getInst());
    if (!inst) return;

    lock(inst);
    uint64_t* last = reinterpret_cast<uint64_t*>(inst + 0x168);
    if (*last == frameId) {
        unlock(inst);
        return;
    }
    *last = frameId;
    uint32_t idx = static_cast<uint32_t>(frameId & 7);
    std::memset(inst + 0x10 + idx * 0x10, 0, 0x10);
    int32_t cx = *reinterpret_cast<int32_t*>(inst + 0x120);
    int32_t cy = *reinterpret_cast<int32_t*>(inst + 0x124);
    int32_t* pp = reinterpret_cast<int32_t*>(inst + 0x128 + idx * 8);
    pp[0] = cx;
    pp[1] = cy;
    unlock(inst);

    lock(inst + 8);
    std::memcpy(inst + 0xa0 + idx * 0x10, inst + 0x90, 0x10);
    std::memset(inst + 0x90, 0, 0x10);
    unlock(inst + 8);
}

using PFN_start_new_frame = uint64_t(__fastcall*)(void*);
PFN_start_new_frame g_orig_start_new_frame = nullptr;
volatile long g_snf_count = 0;

uint64_t __fastcall hk_start_new_frame(void* self) {
    uint64_t ret = g_orig_start_new_frame ? g_orig_start_new_frame(self) : 0;
    // StartNewFrame runs at the upscaler pass near the end of the frame, after the
    // game's simulation tick / camera update. Reset this frame's slot here. Input
    // arriving during the GPU render (until the warp shader executes) is picked up
    // by the GPU-visible live sink; input already used by this frame's camera is not
    // double-counted (which made the mouse feel too fast / overshoot).
    start_collecting_for_frame(ret);
    long n = InterlockedIncrement(&g_snf_count);
    if (n <= 2) logv("StartNewFrame -> frame %llu (prepared %llu)", static_cast<unsigned long long>(ret),
                     static_cast<unsigned long long>(ret));
    return ret;
}

// ---------------------------------------------------------------------------
// 3. Mouse sensitivity calibration
// ---------------------------------------------------------------------------
void ensure_raw_input_fix();

using PFN_dispatch = bool(__fastcall*)(void*, void*, void*, void*, void*, void*, void*, void*);
PFN_dispatch g_orig_dispatch = nullptr;
volatile long g_dispatch_count = 0;

bool __fastcall hk_dispatch(void* self, void* cmd, void* params, void* present, void* extent, void* hudless,
                            void* depth, void* velocity) {
    ensure_raw_input_fix();
    uint8_t* p = reinterpret_cast<uint8_t*>(params);
    if (p) {
        // ReprojectionParams (OptiScaler v10):
        //   0x80 Calibration { yawFromX, yawFromY, pitchFromX, pitchFromY }
        //   0x90 PixelAngle (radians per screen pixel)
        //   0x9c LateLatch, 0xa0 MouseDelta, 0xa8 SimStartMouse
        float pa = *reinterpret_cast<float*>(p + 0x90);
        if (pa > 1e-6f) {
            const float degToRad = 3.14159265358979323846f / 180.0f;
            const float kYaw = (g_mYaw * g_sensitivity * degToRad) / pa;
            const float kPitch = (g_mPitch * g_sensitivity * g_ySensitivityScale * degToRad) / pa;
            float* cal = reinterpret_cast<float*>(p + 0x80);
            cal[0] = kYaw * g_strength;
            cal[1] = 0.0f;
            cal[2] = 0.0f;
            // Windows raw mouse lLastY is positive downward, while the synthetic
            // basis' pitch direction is inverted, so pitch uses the negated scale.
            cal[3] = -kPitch * g_strength;

            long n = InterlockedIncrement(&g_dispatch_count);
            if (n <= 2)
                logv("Dispatch calibration: pixelAngle=%.6f yawPerPixel=%.6f pitchPerPixel=%.6f (sens %.4f, yScale %.3f, strength %.3f)",
                     pa, kYaw, kPitch, g_sensitivity, g_ySensitivityScale, g_strength);
        }
    }
    if (!g_orig_dispatch) return false;
    return g_orig_dispatch(self, cmd, params, present, extent, hudless, depth, velocity);
}

// ---------------------------------------------------------------------------
// 4. Keep the game's raw input working (SDL3 uses GetRawInputBuffer)
// ---------------------------------------------------------------------------
// OptiScaler's RawInputHook steals the game's mouse registration and forwards
// events by posting fake WM_INPUT messages for GetRawInputData. Deadlock uses
// SDL3, whose raw input thread drains events with GetRawInputBuffer( ), which
// RawInputHook never hooks/writes to -> the game's mouse movement stops.
//
// We restore the game's raw input registration and make future registrations
// pass straight through, then feed OptiScaler's InputCollection from
// GetRawInputBuffer so the reprojection keeps working.

using PFN_register_raw_input = BOOL(WINAPI*)(PCRAWINPUTDEVICE, UINT, UINT);
using PFN_get_raw_input_buffer = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);

PFN_get_raw_input_buffer g_orig_get_raw_input_buffer = nullptr;
volatile long g_raw_buffer_calls = 0;
bool g_raw_input_fix_done = false;

void input_collection_add_delta(int dx, int dy) {
    if ((!dx && !dy) || !g_winmm) return;
    auto getInst = reinterpret_cast<void*(*)()>(g_winmm + kRvaInputCollectionGetInstance);
    auto lock = reinterpret_cast<void(*)(void*)>(g_winmm + kRvaMutexLock);
    auto unlock = reinterpret_cast<void(*)(void*)>(g_winmm + kRvaMutexUnlock);
    uint8_t* inst = reinterpret_cast<uint8_t*>(getInst());
    if (!inst) return;

    lock(inst);
    for (int i = 0; i < 8; ++i) {
        int32_t* de = reinterpret_cast<int32_t*>(inst + 0x10 + 0x10 * i);
        de[0] += dx;
        de[1] += dy;
    }
    uint32_t* cx = reinterpret_cast<uint32_t*>(inst + 0x120);
    uint32_t* cy = reinterpret_cast<uint32_t*>(inst + 0x124);
    *cx += static_cast<uint32_t>(dx);
    *cy += static_cast<uint32_t>(dy);
    const uint64_t packed = static_cast<uint64_t>(*cx) | (static_cast<uint64_t>(*cy) << 32);
    auto it = *reinterpret_cast<uintptr_t**>(inst + 0x170);
    auto end = *reinterpret_cast<uintptr_t**>(inst + 0x178);
    for (; it < end; ++it) {
        volatile uint64_t* sink = reinterpret_cast<volatile uint64_t*>(*it);
        if (sink) *sink = packed;
    }
    __asm__ __volatile__("sfence" ::: "memory");
    unlock(inst);

    lock(inst + 8);
    int32_t* ip = reinterpret_cast<int32_t*>(inst + 0x90);
    ip[0] += dx;
    ip[1] += dy;
    unlock(inst + 8);
}

UINT WINAPI hk_get_raw_input_buffer(PRAWINPUT pData, PUINT pcbSize, UINT cbSizeHeader) {
    UINT ret = g_orig_get_raw_input_buffer ? g_orig_get_raw_input_buffer(pData, pcbSize, cbSizeHeader) : 0;
    long n = InterlockedIncrement(&g_raw_buffer_calls);
    if (n <= 2) logv("GetRawInputBuffer #%ld pData=%p pcbSize=%u ret=%u", n, pData, pcbSize ? *pcbSize : 0, ret);

    if (pData && ret > 0 && ret < 0x10000) {
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(pData);
        long long sumX = 0, sumY = 0;
        for (UINT i = 0; i < ret; ++i) {
            const RAWINPUT* raw = reinterpret_cast<const RAWINPUT*>(ptr);
            const uint32_t size = raw->header.dwSize;
            if (size < sizeof(RAWINPUTHEADER)) break;
            if (raw->header.dwType == RIM_TYPEMOUSE) {
                const RAWMOUSE& m = raw->data.mouse;
                if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                    sumX += m.lLastX;
                    sumY += m.lLastY;
                }
            }
            const size_t advance = (static_cast<size_t>(size) + 7) & ~static_cast<size_t>(7);
            ptr += advance;
        }
        if (sumX || sumY) input_collection_add_delta(static_cast<int>(sumX), static_cast<int>(sumY));
    }
    return ret;
}

BOOL WINAPI my_register_raw_input_passthrough(PCRAWINPUTDEVICE devices, UINT count, UINT size) {
    if (!g_winmm) return FALSE;
    auto real = *reinterpret_cast<PFN_register_raw_input*>(g_winmm + kRvaRegisterRawInputDevicesTrampoline);
    if (!real) return FALSE;
    static volatile long n = 0;
    if (InterlockedIncrement(&n) <= 2) {
        logv("RegisterRawInputDevices passthrough count=%u flags=0x%x hwnd=%p", count,
             count ? devices[0].dwFlags : 0, count ? reinterpret_cast<void*>(devices[0].hwndTarget) : nullptr);
    }
    return real(devices, count, size);
}

void patch_jmp_abs(void* target, void* dest) {
    uint8_t patch[14] = {0xFF, 0x25, 0, 0, 0, 0};
    uint64_t d = reinterpret_cast<uint64_t>(dest);
    std::memcpy(patch + 6, &d, 8);
    DWORD oldProt = 0;
    if (VirtualProtect(target, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProt)) {
        std::memcpy(target, patch, sizeof(patch));
        FlushInstructionCache(GetCurrentProcess(), target, sizeof(patch));
        VirtualProtect(target, sizeof(patch), oldProt, &oldProt);
    }
}

struct FindWindowCtx {
    DWORD pid;
    HWND hwnd;
};

BOOL CALLBACK find_game_window_cb(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<FindWindowCtx*>(lParam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx->pid && GetWindow(hwnd, GW_OWNER) == nullptr && IsWindowVisible(hwnd)) {
        ctx->hwnd = hwnd;
        return FALSE;
    }
    return TRUE;
}

HWND find_game_window() {
    const DWORD pid = GetCurrentProcessId();
    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    if (fg && fgPid == pid) return fg;
    FindWindowCtx ctx{pid, nullptr};
    EnumWindows(find_game_window_cb, reinterpret_cast<LPARAM>(&ctx));
    return ctx.hwnd;
}

void ensure_raw_input_fix() {
    if (g_raw_input_fix_done || !g_winmm) return;
    uint8_t* inst = *reinterpret_cast<uint8_t**>(g_winmm + kRvaRawInputHookInstance);
    if (!inst) return;  // RawInputHook::start() has not run yet
    auto trampoline = *reinterpret_cast<PFN_register_raw_input*>(g_winmm + kRvaRegisterRawInputDevicesTrampoline);
    if (!trampoline) return;

    // Make future game registrations bypass RawInputHook's interception.
    patch_jmp_abs(g_winmm + kRvaHkRegisterRawInputDevices, reinterpret_cast<void*>(&my_register_raw_input_passthrough));

    HWND gameWindow = *reinterpret_cast<HWND*>(inst + 0x98);
    const DWORD flags = *reinterpret_cast<DWORD*>(inst + 0xa4);
    const uint8_t registered = *reinterpret_cast<uint8_t*>(inst + 0xa0);
    if (!gameWindow) gameWindow = find_game_window();

    BOOL restored = FALSE;
    if (gameWindow) {
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01;
        rid.usUsage = 0x02;
        rid.dwFlags = flags;
        rid.hwndTarget = gameWindow;
        restored = trampoline(&rid, 1, sizeof(rid));
    }
    logv("raw input fix: inst=%p trampoline=%p gameWindow=%p flags=0x%x registered=%u restored=%d",
         inst, reinterpret_cast<void*>(trampoline), gameWindow, flags, registered, static_cast<int>(restored));
    g_raw_input_fix_done = true;
}

// ---------------------------------------------------------------------------
// Plugin init
// ---------------------------------------------------------------------------
bool install() {
    initPaths();
    loadConfigFile();
    float v = 0.0f;
    if (readEnvFloatOpt("FRAMEWARP_SENSITIVITY", &v)) { g_sensitivity = v; g_sensitivityOverride = true; }
    if (readEnvFloatOpt("FRAMEWARP_YSENSITIVITYSCALE", &v)) g_ySensitivityScale = v;
    if (readEnvFloatOpt("FRAMEWARP_MYAW", &v)) g_mYaw = v;
    if (readEnvFloatOpt("FRAMEWARP_MPITCH", &v)) g_mPitch = v;
    if (readEnvFloatOpt("FRAMEWARP_STRENGTH", &v)) g_strength = v;

    if (!g_sensitivityOverride) {
        float s = 1.0f, ys = 1.0f;
        char settingsPath[MAX_PATH] = {};
        if (find_deadlock_sensitivity(&s, &ys, settingsPath, sizeof(settingsPath))) {
            g_sensitivity = s;
            g_ySensitivityScale = (ys > 0.0f ? ys : 1.0f);
            logv("auto sensitivity: %.4f (yScale %.3f) from %s", g_sensitivity, g_ySensitivityScale, settingsPath);
        } else {
            logv("auto sensitivity: Deadlock settings not found; using default %.4f (set framewarp.ini / FRAMEWARP_SENSITIVITY)",
                 g_sensitivity);
        }
    }

    char modulePath[MAX_PATH] = {};
    HMODULE mod = find_optiscaler_module(modulePath, sizeof(modulePath));
    if (!mod) {
        logv("error: no matching OptiScaler build found (need v10.0.0-dev a1e0e193 / 20261127_133104). "
             "Set FRAMEWARP_MODULE if it is loaded under a custom name.");
        return false;
    }
    g_winmm = reinterpret_cast<uint8_t*>(mod);

    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        logv("error: MH_Initialize -> %d", static_cast<int>(st));
        return false;
    }

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    void* get_buffer = user32 ? reinterpret_cast<void*>(GetProcAddress(user32, "GetRawInputBuffer")) : nullptr;
    MH_STATUS s_buf = MH_ERROR_NOT_INITIALIZED;
    if (get_buffer) {
        s_buf = MH_CreateHook(get_buffer, reinterpret_cast<LPVOID>(&hk_get_raw_input_buffer),
                              reinterpret_cast<LPVOID*>(&g_orig_get_raw_input_buffer));
        if (s_buf == MH_OK) MH_EnableHook(get_buffer);
    }

    void* targets[3] = {
        g_winmm + kRvaFilloutReprojectionData,
        g_winmm + kRvaStartNewFrame,
        g_winmm + kRvaDispatch,
    };
    MH_STATUS s1 = MH_CreateHook(targets[0], reinterpret_cast<LPVOID>(&hk_fillout_reproj),
                                 reinterpret_cast<LPVOID*>(&g_orig_fillout));
    MH_STATUS s2 = MH_CreateHook(targets[1], reinterpret_cast<LPVOID>(&hk_start_new_frame),
                                 reinterpret_cast<LPVOID*>(&g_orig_start_new_frame));
    MH_STATUS s3 = MH_CreateHook(targets[2], reinterpret_cast<LPVOID>(&hk_dispatch),
                                 reinterpret_cast<LPVOID*>(&g_orig_dispatch));
    if (s1 == MH_OK) MH_EnableHook(targets[0]);
    if (s2 == MH_OK) MH_EnableHook(targets[1]);
    if (s3 == MH_OK) MH_EnableHook(targets[2]);

    logv("Deadlock Frame Warp %s: module=%s base=%p hooks fillout=%d snf=%d dispatch=%d "
         "getrawinputbuffer=%d origs=%p/%p/%p sens=%.3f myaw=%.3f mpitch=%.3f strength=%.3f",
         kVersion, modulePath, g_winmm, static_cast<int>(s1), static_cast<int>(s2), static_cast<int>(s3),
         static_cast<int>(s_buf), reinterpret_cast<void*>(g_orig_fillout),
         reinterpret_cast<void*>(g_orig_start_new_frame), reinterpret_cast<void*>(g_orig_dispatch),
         g_sensitivity, g_mYaw, g_mPitch, g_strength);
    return s1 == MH_OK && s2 == MH_OK && s3 == MH_OK;
}

}  // namespace

extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin) {
    (void)api;
    (void)plugin;
    static bool done = false;
    if (done) return true;
    done = true;
    return install();
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    (void)reason;
    return TRUE;
}
