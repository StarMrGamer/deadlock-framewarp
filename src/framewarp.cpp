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
//      1 pixel-angle per mouse count. Deadlock turns 2 * m_yaw * sensitivity
//      degrees per count (0.0176 at the defaults), so we write the matching
//      calibration into ReprojectionParams in Reproject_Vk::Dispatch.
//
// Hook targets are fixed RVAs in the installed OptiScaler build
// (v10.0.0-dev a1e0e193, 20261127_133104, loaded as winmm.dll):
//   FilloutReprojectionData  0x083d40
//   IFGFeature::StartNewFrame 0x0836d0
//   Reproject_Vk::Dispatch    0x175c80
//   vkAntiLagUpdateAMD hook   0x1082c0 (optional, gives the input-sample baseline)
// See docs/HOW_IT_WORKS.md for the field layouts and offsets.

#include <windows.h>
#include <tlhelp32.h>
#include "MinHook.h"
#include "optiscaler_plugin.h"
#include "orbit_shaders.h"

#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

constexpr const char* kVersion = "0.4.0";

constexpr uint32_t kRvaFilloutReprojectionData = 0x083d40;
constexpr uint32_t kRvaStartNewFrame = 0x0836d0;
constexpr uint32_t kRvaDispatch = 0x175c80;
constexpr uint32_t kRvaInputCollectionGetInstance = 0x07a990;
constexpr uint32_t kRvaStartCollectingForFrame = 0x0f9000;
constexpr uint32_t kRvaMutexLock = 0x4ab920;
constexpr uint32_t kRvaMutexUnlock = 0x4ab930;
constexpr uint32_t kRvaAntiLagUpdate = 0x1082c0;
constexpr uint32_t kRvaHkRegisterRawInputDevices = 0x11a270;
// Embedded SPIR-V of Reproject_Vk: the warp itself and the late latch pass before it
constexpr uint32_t kRvaReprojectSpirv = 0x18667c0;
constexpr uint32_t kRvaLatchSpirv = 0x18619c0;
constexpr uint32_t kRvaRawInputHookInstance = 0x1b06df0;
constexpr uint32_t kRvaRegisterRawInputDevicesTrampoline = 0x1b0cfc0;

const OptiPluginApi* g_api = nullptr;
OptiPlugin* g_plugin = nullptr;
bool g_mhInitialized = false;

uint8_t* g_winmm = nullptr;
char g_modulePath[MAX_PATH] = {};
char g_logPath[MAX_PATH] = {};
char g_pluginDir[MAX_PATH] = {};
char g_sensSource[MAX_PATH] = "default";
bool g_configLoaded = false;
bool g_sensitivityOverride = false;
bool g_yScaleOverride = false;
bool g_antiLagHooked = false;
bool g_hooksInstalled = false;

std::atomic<bool> g_enabled{true};
std::atomic<bool> g_suppressInMenus{true};
std::atomic<bool> g_suppressedNow{false};
std::atomic<float> g_sensitivity{0.4f};
std::atomic<float> g_ySensitivityScale{1.0f};
std::atomic<float> g_mYaw{0.022f};
std::atomic<float> g_mPitch{0.022f};
std::atomic<float> g_strength{1.0f};
std::atomic<float> g_lastPixelAngle{0.0f};
std::atomic<bool> g_earlyBaseline{true};
std::atomic<bool> g_timingLog{false};
std::atomic<bool> g_zoomScaling{true};
std::atomic<bool> g_orbitCamera{true};
std::atomic<float> g_zoomedIn{0.0f};  // 0 = normal camera, 1 = scoped
bool g_orbitShaders = false;
std::atomic<float> g_zoomRatio{1.0f};
std::atomic<float> g_zoomFactor{1.0f};

// Deadlock applies this on top of m_yaw / m_pitch and sensitivity. Measured in game:
// 0.0440 deg per count per unit of sensitivity with m_yaw 0.022, on both axes.
constexpr float kGameLookScale = 2.0f;
constexpr float kPi = 3.14159265358979323846f;

SRWLOCK g_logLock = SRWLOCK_INIT;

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

bool readEnvBoolOpt(const char* name, bool* out) {
    char buf[32] = {};
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf) || !out) return false;
    if (buf[0] == '1' || buf[0] == 't' || buf[0] == 'T' || buf[0] == 'y' || buf[0] == 'Y') {
        *out = true;
        return true;
    }
    if (buf[0] == '0' || buf[0] == 'f' || buf[0] == 'F' || buf[0] == 'n' || buf[0] == 'N') {
        *out = false;
        return true;
    }
    return false;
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

bool parseBoolVal(const char* val, bool fallback) {
    if (!val || !*val) return fallback;
    if (ieq(val, "1") || ieq(val, "true") || ieq(val, "yes") || ieq(val, "on")) return true;
    if (ieq(val, "0") || ieq(val, "false") || ieq(val, "no") || ieq(val, "off")) return false;
    return fallback;
}

void loadOptiScalerSettings() {
    if (!g_api || !g_plugin) return;
    if (OPTI_API_HAS(g_api, GetBool)) {
        g_enabled.store(g_api->GetBool(g_plugin, "Enabled", g_enabled.load(std::memory_order_relaxed)),
                        std::memory_order_relaxed);
        g_suppressInMenus.store(
            g_api->GetBool(g_plugin, "SuppressInMenus", g_suppressInMenus.load(std::memory_order_relaxed)),
            std::memory_order_relaxed);
        g_earlyBaseline.store(g_api->GetBool(g_plugin, "EarlyBaseline", g_earlyBaseline.load(std::memory_order_relaxed)),
                              std::memory_order_relaxed);
        g_timingLog.store(g_api->GetBool(g_plugin, "TimingLog", g_timingLog.load(std::memory_order_relaxed)),
                          std::memory_order_relaxed);
        g_orbitCamera.store(g_api->GetBool(g_plugin, "OrbitCamera", g_orbitCamera.load(std::memory_order_relaxed)),
                            std::memory_order_relaxed);
        g_zoomScaling.store(g_api->GetBool(g_plugin, "ZoomScaling", g_zoomScaling.load(std::memory_order_relaxed)),
                            std::memory_order_relaxed);
    }
    if (OPTI_API_HAS(g_api, GetFloat)) {
        float sens = g_api->GetFloat(g_plugin, "Sensitivity", -1.0f);
        if (sens > 0.0f) {
            g_sensitivity.store(sens, std::memory_order_relaxed);
            g_sensitivityOverride = true;
            std::strncpy(g_sensSource, "OptiScaler.ini", sizeof(g_sensSource) - 1);
        }
        float ys = g_api->GetFloat(g_plugin, "YSensitivityScale", -1.0f);
        if (ys > 0.0f) {
            g_ySensitivityScale.store(ys, std::memory_order_relaxed);
            g_yScaleOverride = true;
        }
        float my = g_api->GetFloat(g_plugin, "MYaw", -1.0f);
        if (my > 0.0f) g_mYaw.store(my, std::memory_order_relaxed);
        float mp = g_api->GetFloat(g_plugin, "MPitch", -1.0f);
        if (mp > 0.0f) g_mPitch.store(mp, std::memory_order_relaxed);
        float st = g_api->GetFloat(g_plugin, "Strength", -1.0f);
        if (st >= 0.0f) g_strength.store(st, std::memory_order_relaxed);
    }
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
        if (ieq(key, "Enabled")) {
            g_enabled.store(parseBoolVal(val, true), std::memory_order_relaxed);
            continue;
        }
        if (ieq(key, "SuppressInMenus")) {
            g_suppressInMenus.store(parseBoolVal(val, true), std::memory_order_relaxed);
            continue;
        }
        if (ieq(key, "EarlyBaseline")) {
            g_earlyBaseline.store(parseBoolVal(val, true), std::memory_order_relaxed);
            continue;
        }
        if (ieq(key, "TimingLog")) {
            g_timingLog.store(parseBoolVal(val, false), std::memory_order_relaxed);
            continue;
        }
        if (ieq(key, "OrbitCamera")) {
            g_orbitCamera.store(parseBoolVal(val, true), std::memory_order_relaxed);
            continue;
        }
        if (ieq(key, "ZoomScaling")) {
            g_zoomScaling.store(parseBoolVal(val, true), std::memory_order_relaxed);
            continue;
        }
        char* end = nullptr;
        float v = std::strtof(val, &end);
        if (end == val) continue;
        if (ieq(key, "Sensitivity")) {
            g_sensitivity.store(v, std::memory_order_relaxed);
            g_sensitivityOverride = true;
            std::strncpy(g_sensSource, "framewarp.ini", sizeof(g_sensSource) - 1);
        } else if (ieq(key, "YSensitivityScale")) {
            g_ySensitivityScale.store(v, std::memory_order_relaxed);
            g_yScaleOverride = true;
        } else if (ieq(key, "MYaw")) {
            g_mYaw.store(v, std::memory_order_relaxed);
        } else if (ieq(key, "MPitch")) {
            g_mPitch.store(v, std::memory_order_relaxed);
        } else if (ieq(key, "Strength")) {
            g_strength.store(v, std::memory_order_relaxed);
        }
    }
    std::fclose(f);
}

void logv(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > static_cast<int>(sizeof(buf) - 2)) n = sizeof(buf) - 2;
    buf[n] = 0;

    if (OPTI_API_HAS(g_api, Log) && g_plugin) {
        g_api->Log(g_plugin, OptiLog_Info, buf);
    }

    if (!g_logPath[0]) return;
    buf[n++] = '\n';
    buf[n] = 0;

    AcquireSRWLockExclusive(&g_logLock);
    HANDLE h = CreateFileA(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        SetFilePointer(h, 0, nullptr, FILE_END);
        DWORD written = 0;
        WriteFile(h, buf, static_cast<DWORD>(n), &written, nullptr);
        CloseHandle(h);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

// Code signatures of the supported OptiScaler build (v10.0.0-dev a1e0e193,
// 20261127_133104). Auto-detects the proxy DLL name (winmm.dll, dxgi.dll, ...).
struct Sig {
    const char* name;
    uint32_t rva;
    uint8_t bytes[16];
};

constexpr Sig kBuildSigs[] = {
    {"FilloutReprojectionData", kRvaFilloutReprojectionData,
     {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x18, 0x56, 0x57, 0x41, 0x55, 0x41, 0x56}},
    {"StartNewFrame", kRvaStartNewFrame,
     {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x55, 0x57, 0x41, 0x56, 0x48, 0x8d}},
    {"Dispatch", kRvaDispatch,
     {0x48, 0x89, 0x5c, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57}},
    {"HkRegisterRawInputDevices", kRvaHkRegisterRawInputDevices,
     {0x40, 0x53, 0x55, 0x41, 0x57, 0x48, 0x83, 0xec, 0x30, 0x8b, 0xea, 0x45, 0x8b, 0xf8, 0x48, 0x8b}},
    {"InputCollection::getInstance", kRvaInputCollectionGetInstance,
     {0x48, 0x83, 0xec, 0x28, 0x8b, 0x0d, 0x5a, 0xa3, 0xa7, 0x01, 0x65, 0x48, 0x8b, 0x04, 0x25, 0x58}},
    {"InputCollection::startCollectingForFrame", kRvaStartCollectingForFrame,
     {0x48, 0x89, 0x74, 0x24, 0x20, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0x8b, 0x05, 0x2f, 0x20, 0x9e}},
    {"hkVkAntiLagUpdateAMD", kRvaAntiLagUpdate,
     {0x48, 0x85, 0xc9, 0x0f, 0x84, 0x97, 0x01, 0x00, 0x00, 0x4c, 0x8b, 0xdc, 0x55, 0x48, 0x83, 0xec}},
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

// Diagnostic AOB scanner for unsupported OptiScaler builds: scans the .text
// section of a candidate module for the 16-byte prologues and logs any matches
// so maintainers/testers can quickly update RVAs for a new OptiScaler build.
void log_aob_diagnostics(HMODULE mod, const char* modName) {
    if (!mod) return;
    auto* base = reinterpret_cast<const uint8_t*>(mod);
    if (!readable_range(base, sizeof(IMAGE_DOS_HEADER))) return;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    if (!readable_range(base + dos->e_lfanew, sizeof(IMAGE_NT_HEADERS64))) return;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
        const uint8_t* start = base + sec->VirtualAddress;
        const size_t size = sec->Misc.VirtualSize;
        if (size < 16) continue;
        if (!readable_range(start, size)) {
            logv("aob diagnostic [%s]: executable section %u is not fully readable, skipped", modName,
                 static_cast<unsigned>(s));
            continue;
        }

        for (const auto& sig : kBuildSigs) {
            // Short prologues are not unique, so report how many places match.
            unsigned matches = 0;
            unsigned first[3] = {};
            for (size_t off = 0; off + 16 <= size; ++off) {
                if (start[off] == sig.bytes[0] && std::memcmp(start + off, sig.bytes, 16) == 0) {
                    if (matches < 3) first[matches] = static_cast<unsigned>(sec->VirtualAddress + off);
                    ++matches;
                }
            }
            logv("aob diagnostic [%s]: %s expected RVA 0x%x, %u match(es), first: 0x%x 0x%x 0x%x", modName, sig.name,
                 sig.rva, matches, first[0], first[1], first[2]);
        }
    }
}

HMODULE find_optiscaler_module(char* pathOut, size_t pathOutSize) {
    pathOut[0] = 0;

    // Optional override: FRAMEWARP_MODULE=dxgi.dll / full path (already loaded).
    char envName[MAX_PATH] = {};
    if (GetEnvironmentVariableA("FRAMEWARP_MODULE", envName, sizeof(envName)) > 0) {
        HMODULE h = GetModuleHandleA(envName);
        if (h && module_matches(reinterpret_cast<uint8_t*>(h), 0)) {
            GetModuleFileNameA(h, pathOut, static_cast<DWORD>(pathOutSize));
            return h;
        }
        if (h) log_aob_diagnostics(h, envName);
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

    // No supported build. The API functions live in OptiScaler itself, so that module is the one to scan.
    HMODULE host = nullptr;
    if (OPTI_API_HAS(g_api, Log) &&
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(g_api->Log), &host) &&
        host) {
        char hostPath[MAX_PATH] = {};
        GetModuleFileNameA(host, hostPath, sizeof(hostPath));
        log_aob_diagnostics(host, hostPath);
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Auto-detect the current Deadlock sensitivity from Steam userdata settings
// ---------------------------------------------------------------------------
bool to_win_path(const char* in, char* out, size_t outSize) {
    if (!in || !*in || !out || outSize < 4) return false;
    size_t j = 0;
    auto put = [&](char c) {
        if (j + 1 < outSize) out[j++] = c;
    };
    if (in[0] == '/') {
        put('Z');
        put(':');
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

void parse_sensitivity_file(const char* path, float* sens, float* yScale, float* zoomRatio) {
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
        } else if (ieq(key, "mouse_zoom_sensitivity_ratio")) {
            char* end = nullptr;
            float v = std::strtof(val, &end);
            if (end != val && v > 0.0f && v < 100.0f) *zoomRatio = v;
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
        if (RegQueryValueExA(key, "SteamPath", nullptr, nullptr, reinterpret_cast<BYTE*>(steamPath), &size) ==
            ERROR_SUCCESS)
            add_userdata_candidate(steamPath, dirs, &dirCount, 10);
        RegCloseKey(key);
    }

    ULARGE_INTEGER bestTime{};
    bool found = false;
    float bestSens = 0.4f, bestY = 1.0f, bestZoom = 1.0f;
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
            float sens = 0.4f, yscale = 1.0f, zoom = 1.0f;
            parse_sensitivity_file(file, &sens, &yscale, &zoom);
            ULARGE_INTEGER t{};
            t.LowPart = fad.ftLastWriteTime.dwLowDateTime;
            t.HighPart = fad.ftLastWriteTime.dwHighDateTime;
            if (!found || t.QuadPart > bestTime.QuadPart) {
                found = true;
                bestTime = t;
                bestSens = sens;
                bestY = yscale;
                bestZoom = zoom;
                std::strncpy(bestPath, file, sizeof(bestPath) - 1);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    for (int i = 0; i < dirCount; ++i) std::free(dirs[i]);
    if (!found) return false;
    *outSens = bestSens;
    *outYScale = bestY;
    g_zoomRatio.store(bestZoom, std::memory_order_relaxed);
    if (outPath && outPathSize) {
        std::strncpy(outPath, bestPath, outPathSize - 1);
        outPath[outPathSize - 1] = 0;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 0. Input-sample baseline (VK_AMD_anti_lag) and timing stats
// ---------------------------------------------------------------------------
// Deadlock calls vkAntiLagUpdateAMD twice per frame with the same frameIndex:
//   stage INPUT   right before it samples input for that frame
//   stage PRESENT right before vkQueuePresentKHR of that frame, on the present thread
// OptiScaler records the warp inside that present call. So we remember the mouse
// counters at INPUT and use them as the warp baseline when that same frame is
// presented. Everything the player moved since the camera was built is warped,
// not only what arrived after the upscaler pass.

int64_t qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

float qpc_to_ms(int64_t ticks) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return static_cast<float>(static_cast<double>(ticks) * 1000.0 / static_cast<double>(f.QuadPart));
}

void* input_collection() {
    if (!g_winmm) return nullptr;
    return reinterpret_cast<void* (*)()>(g_winmm + kRvaInputCollectionGetInstance)();
}

bool read_mouse_counters(uint32_t* x, uint32_t* y) {
    uint8_t* inst = reinterpret_cast<uint8_t*>(input_collection());
    if (!inst) return false;
    reinterpret_cast<void (*)(void*)>(g_winmm + kRvaMutexLock)(inst);
    *x = *reinterpret_cast<uint32_t*>(inst + 0x120);
    *y = *reinterpret_cast<uint32_t*>(inst + 0x124);
    reinterpret_cast<void (*)(void*)>(g_winmm + kRvaMutexUnlock)(inst);
    return true;
}

struct InputSample {
    bool valid;
    uint64_t frame;
    uint32_t x, y;
    int64_t qpc;
};

constexpr float kMaxInputAgeMs = 250.0f;  // older than this is a hitch or a stale marker

SRWLOCK g_frameLock = SRWLOCK_INIT;  // guards everything down to g_snfQpc
InputSample g_inputSamples[64] = {};
bool g_presentPending = false;
uint64_t g_presentFrame = 0;
DWORD g_presentThread = 0;
int64_t g_snfQpc[8] = {};

void on_input_sampled(uint64_t frame) {
    uint32_t x = 0, y = 0;
    if (!read_mouse_counters(&x, &y)) return;
    const int64_t now = qpc_now();
    AcquireSRWLockExclusive(&g_frameLock);
    g_inputSamples[frame & 63] = {true, frame, x, y, now};
    ReleaseSRWLockExclusive(&g_frameLock);
}

void on_before_present(uint64_t frame) {
    AcquireSRWLockExclusive(&g_frameLock);
    g_presentPending = true;
    g_presentFrame = frame;
    g_presentThread = GetCurrentThreadId();
    ReleaseSRWLockExclusive(&g_frameLock);
}

// Input sample of the frame being presented on this thread. Each PRESENT marker is used once.
bool take_presented_input(InputSample* out) {
    bool ok = false;
    AcquireSRWLockExclusive(&g_frameLock);
    if (g_presentPending && g_presentThread == GetCurrentThreadId()) {
        g_presentPending = false;
        const InputSample& s = g_inputSamples[g_presentFrame & 63];
        if (s.valid && s.frame == g_presentFrame) {
            *out = s;
            ok = true;
        }
    }
    ReleaseSRWLockExclusive(&g_frameLock);
    return ok && qpc_to_ms(qpc_now() - out->qpc) < kMaxInputAgeMs;
}

// VkAntiLagDataAMD: +0x18 pPresentationInfo. VkAntiLagPresentationInfoAMD: +0x10 stage, +0x18 frameIndex.
using PFN_anti_lag_update = void(WINAPI*)(void*, const void*);
PFN_anti_lag_update g_orig_anti_lag_update = nullptr;
volatile long g_anti_lag_count = 0;

void WINAPI hk_anti_lag_update(void* device, const void* data) {
    const uint8_t* info = data ? *reinterpret_cast<uint8_t* const*>(static_cast<const uint8_t*>(data) + 0x18) : nullptr;
    const uint32_t stage = info ? *reinterpret_cast<const uint32_t*>(info + 0x10) : ~0u;
    const uint64_t frame = info ? *reinterpret_cast<const uint64_t*>(info + 0x18) : 0;

    // INPUT may sleep for frame pacing and the game samples input after it returns.
    if (g_orig_anti_lag_update) g_orig_anti_lag_update(device, data);

    if (stage == 0)
        on_input_sampled(frame);
    else if (stage == 1)
        on_before_present(frame);

    long n = InterlockedIncrement(&g_anti_lag_count);
    if (n <= 4)
        logv("vkAntiLagUpdateAMD stage=%u frame=%llu thread=%lu", stage, static_cast<unsigned long long>(frame),
             GetCurrentThreadId());
}

// Windowed averages. A = input sample -> StartNewFrame, B = StartNewFrame -> warp recording.
// With EarlyBaseline off, movement during A is never warped.
struct TimingWindow {
    int frames, matched;
    double aMs, bMs, aCounts, bCounts;
    float aMsMax, bMsMax, vfovMin, vfovMax;
};
constexpr int kTimingFrames = 600;
TimingWindow g_timing = {};  // only touched while recording a present
SRWLOCK g_timingTextLock = SRWLOCK_INIT;
char g_timingText[256] = "Timing: collecting...";

void add_timing(const InputSample* in, int64_t snfQpc, uint32_t snfX, uint32_t snfY, uint32_t nowX, uint32_t nowY,
                float vfov) {
    TimingWindow& t = g_timing;
    if (t.frames == 0) t.vfovMin = t.vfovMax = vfov;
    ++t.frames;
    if (vfov < t.vfovMin) t.vfovMin = vfov;
    if (vfov > t.vfovMax) t.vfovMax = vfov;
    if (in) {
        const float a = qpc_to_ms(snfQpc - in->qpc);
        const float b = qpc_to_ms(qpc_now() - snfQpc);
        ++t.matched;
        t.aMs += a;
        t.bMs += b;
        if (t.matched == 1 || a > t.aMsMax) t.aMsMax = a;
        if (t.matched == 1 || b > t.bMsMax) t.bMsMax = b;
        t.aCounts += std::abs(static_cast<int32_t>(snfX - in->x)) + std::abs(static_cast<int32_t>(snfY - in->y));
        t.bCounts += std::abs(static_cast<int32_t>(nowX - snfX)) + std::abs(static_cast<int32_t>(nowY - snfY));
    }
    if (t.frames < kTimingFrames) return;

    char text[sizeof(g_timingText)];
    const double n = t.matched ? t.matched : 1;
    std::snprintf(text, sizeof(text),
                  "Timing: matched %d/%d | A %.2f ms (max %.2f) %.1f counts | B %.2f ms (max %.2f) %.1f counts | "
                  "vfov %.4f-%.4f",
                  t.matched, t.frames, t.aMs / n, t.aMsMax, t.aCounts / n, t.bMs / n, t.bMsMax, t.bCounts / n,
                  t.vfovMin, t.vfovMax);
    AcquireSRWLockExclusive(&g_timingTextLock);
    std::memcpy(g_timingText, text, sizeof(text));
    ReleaseSRWLockExclusive(&g_timingTextLock);
    if (g_timingLog.load(std::memory_order_relaxed))
        logv("%s | baseline=%s fovScale=%.4f", text,
             g_earlyBaseline.load(std::memory_order_relaxed) ? "input" : "upscaler",
             g_zoomFactor.load(std::memory_order_relaxed));
    t = {};
}

// Deadlock scales mouse sensitivity with the FOV (scoping, sprint and ability FOV changes):
//   r = fov / hero fov,  scale = r * (r + (1 - r) * zoom_sensitivity_ratio)
// fov is the engine's horizontal FOV. We get the vertical one, and
// tan(vfov / 2) = k * tan(fov / 2), where k follows from the normal gameplay view.
constexpr float kScopedFovRatio = 75.0f / 90.0f;
constexpr float kHeroFovDeg = 90.0f;  // citadel_camera_hero_fov default; only the ratio matters

// Normal gameplay vfov = the value seen most often while the player is turning the camera.
struct FovBin {
    float vfov;
    int frames;
};
FovBin g_fovBins[24] = {};  // only touched while recording a present

float normal_vfov(float vfov, bool playing) {
    FovBin* best = &g_fovBins[0];
    FovBin* rarest = &g_fovBins[0];
    FovBin* mine = nullptr;
    for (FovBin& b : g_fovBins) {
        if (b.frames && std::fabs(b.vfov - vfov) < 0.001f) mine = &b;
        if (b.frames < rarest->frames) rarest = &b;
    }
    if (playing) {
        if (!mine) {
            mine = rarest;
            *mine = {vfov, 0};
        }
        // Halve now and then, so a changed FOV setting takes over.
        if (++mine->frames >= 20000)
            for (FovBin& b : g_fovBins) b.frames /= 2;
    }
    for (FovBin& b : g_fovBins)
        if (b.frames > best->frames) best = &b;
    return best->frames >= 120 ? best->vfov : 0.0f;
}

void update_zoom_factor(float vfov, bool playing) {
    const float normal = normal_vfov(vfov, playing);
    float factor = 1.0f;
    float zoomedIn = 0.0f;
    if (normal > 0.0f && std::fabs(vfov - normal) > 0.001f) {
        const float heroHalf = kHeroFovDeg * 0.5f * kPi / 180.0f;
        const float ratio =
            std::atan(std::tan(heroHalf) * std::tan(vfov * 0.5f) / std::tan(normal * 0.5f)) / heroHalf;
        zoomedIn = (1.0f - ratio) / (1.0f - kScopedFovRatio);
        zoomedIn = zoomedIn < 0.0f ? 0.0f : zoomedIn > 1.0f ? 1.0f : zoomedIn;
        if (g_zoomScaling.load(std::memory_order_relaxed))
            factor = ratio * (ratio + (1.0f - ratio) * g_zoomRatio.load(std::memory_order_relaxed));
        if (factor < 0.05f) factor = 0.05f;
        if (factor > 2.0f) factor = 2.0f;
    }
    g_zoomFactor.store(factor, std::memory_order_relaxed);
    g_zoomedIn.store(zoomedIn, std::memory_order_relaxed);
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

    // +0xac simToPresent delta (int32 x, y), +0xc0 counters at sim start (int32 x, y).
    // OptiScaler filled both from the StartNewFrame slot; move them to the input sample.
    uint32_t* delta = reinterpret_cast<uint32_t*>(d + 0xac);
    uint32_t* simStart = reinterpret_cast<uint32_t*>(d + 0xc0);
    uint32_t nowX = 0, nowY = 0;
    static uint32_t lastX = 0, lastY = 0;
    const bool haveCounters = self && read_mouse_counters(&nowX, &nowY);
    // Menus have their own FOV, so only learn from frames where the mouse turns the camera.
    update_zoom_factor(*vfov, haveCounters && (nowX != lastX || nowY != lastY) &&
                                  !g_suppressedNow.load(std::memory_order_relaxed));
    lastX = nowX;
    lastY = nowY;
    if (haveCounters) {
        const uint64_t frame = *reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(self) + 0x1f8);
        AcquireSRWLockShared(&g_frameLock);
        const int64_t snfQpc = g_snfQpc[frame & 7];
        ReleaseSRWLockShared(&g_frameLock);
        InputSample in{};
        const bool matched = take_presented_input(&in);
        add_timing(matched ? &in : nullptr, snfQpc, simStart[0], simStart[1], nowX, nowY, *vfov);
        if (matched && g_earlyBaseline.load(std::memory_order_relaxed)) {
            simStart[0] = in.x;
            simStart[1] = in.y;
            delta[0] = nowX - in.x;
            delta[1] = nowY - in.y;
        }
    }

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
    void* inst = input_collection();
    if (!inst) return;
    reinterpret_cast<void (*)(void*, uint64_t)>(g_winmm + kRvaStartCollectingForFrame)(inst, frameId);
}

using PFN_start_new_frame = uint64_t(__fastcall*)(void*);
PFN_start_new_frame g_orig_start_new_frame = nullptr;
volatile long g_snf_count = 0;

uint64_t __fastcall hk_start_new_frame(void* self) {
    uint64_t ret = g_orig_start_new_frame ? g_orig_start_new_frame(self) : 0;
    // StartNewFrame runs at the upscaler pass, after the camera was built. This slot is
    // the fallback baseline: it misses input that arrived between the camera's input
    // sample and now. hk_fillout_reproj replaces it when anti-lag markers are available.
    AcquireSRWLockExclusive(&g_frameLock);
    g_snfQpc[ret & 7] = qpc_now();
    ReleaseSRWLockExclusive(&g_frameLock);
    start_collecting_for_frame(ret);
    long n = InterlockedIncrement(&g_snf_count);
    if (n <= 2)
        logv("StartNewFrame -> frame %llu (prepared %llu)", static_cast<unsigned long long>(ret),
             static_cast<unsigned long long>(ret));
    return ret;
}

// ---------------------------------------------------------------------------
// 3. Mouse sensitivity calibration + menu/cursor suppression
// ---------------------------------------------------------------------------
void ensure_raw_input_fix();

bool should_suppress_warp() {
    if (!g_enabled.load(std::memory_order_relaxed)) return true;
    if (!g_suppressInMenus.load(std::memory_order_relaxed)) return false;
    if (OPTI_API_HAS(g_api, IsMenuOpen) && g_api->IsMenuOpen()) return true;
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    // SDL hides the cursor during play with SetCursor(NULL), which leaves CURSOR_SHOWING set.
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor) return true;
    return false;
}

// Point the camera turns around, in view space (right, up, forward) and units of 1 / depth. Fitted to how the scene
// moved in real turns with the camera level, pitched up / down and scoped.
constexpr float kPivot[3] = {-6.2f, -0.3f, 16.0f};
constexpr float kPivotScoped[3] = {-6.9f, 0.8f, 6.6f};

uint64_t fnv1a(const uint8_t* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// OptiScaler only creates its shader modules with the first reprojection swapchain, so its embedded SPIR-V can still
// be swapped at load. The rest of the slot is filled with OpNop.
bool replace_spirv(uint32_t rva, size_t slotSize, const uint32_t* code, size_t size) {
    uint8_t* slot = g_winmm + rva;
    DWORD old = 0;
    if (size > slotSize || !VirtualProtect(slot, slotSize, PAGE_READWRITE, &old)) return false;
    std::memcpy(slot, code, size);
    const uint32_t nop = 0x00010000;
    for (size_t i = size; i < slotSize; i += 4) std::memcpy(slot + i, &nop, 4);
    VirtualProtect(slot, slotSize, old, &old);
    return true;
}

bool install_orbit_shaders() {
    constexpr size_t kReprojectSize = 35952, kLatchSize = 5168;
    static_assert(sizeof(kOrbitShader) <= kReprojectSize && sizeof(kOrbitLatchShader) <= kLatchSize);
    // The two only work together, so check both before touching either.
    if (fnv1a(g_winmm + kRvaReprojectSpirv, kReprojectSize) != 0x6d382ce51300358aull ||
        fnv1a(g_winmm + kRvaLatchSpirv, kLatchSize) != 0x605ed56694f8646dull)
        return false;
    return replace_spirv(kRvaLatchSpirv, kLatchSize, kOrbitLatchShader, sizeof(kOrbitLatchShader)) &&
           replace_spirv(kRvaReprojectSpirv, kReprojectSize, kOrbitShader, sizeof(kOrbitShader));
}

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
        const float pa = *reinterpret_cast<float*>(p + 0x90);
        if (pa > 1e-6f) {
            g_lastPixelAngle.store(pa, std::memory_order_relaxed);
            const bool suppress = should_suppress_warp();
            g_suppressedNow.store(suppress, std::memory_order_relaxed);

            const float strength = suppress ? 0.0f : g_strength.load(std::memory_order_relaxed);
            const float sens =
                g_sensitivity.load(std::memory_order_relaxed) * g_zoomFactor.load(std::memory_order_relaxed);
            const float yScale = g_ySensitivityScale.load(std::memory_order_relaxed);
            const float mYaw = g_mYaw.load(std::memory_order_relaxed);
            const float mPitch = g_mPitch.load(std::memory_order_relaxed);

            const float degToRad = kPi / 180.0f * kGameLookScale;
            const float kYaw = (mYaw * sens * degToRad) / pa;
            const float kPitch = (mPitch * sens * yScale * degToRad) / pa;
            float* cal = reinterpret_cast<float*>(p + 0x80);
            cal[0] = kYaw * strength;
            cal[1] = 0.0f;
            cal[2] = 0.0f;
            // Windows raw mouse lLastY is positive downward, while the synthetic
            // basis' pitch direction is inverted, so pitch uses the negated scale.
            cal[3] = -kPitch * strength;

            // 0x18 Mode, 0x134 OrbitPivotRef: padding in OptiScaler's own shaders
            const bool orbit = g_orbitShaders && !suppress && g_orbitCamera.load(std::memory_order_relaxed);
            const float zoomedIn = g_zoomedIn.load(std::memory_order_relaxed);
            float* mode = reinterpret_cast<float*>(p + 0x18);
            float* pivot = reinterpret_cast<float*>(p + 0x134);
            mode[0] = 0.0f;
            mode[1] = 0.0f;
            for (int i = 0; i < 3; ++i) pivot[i] = orbit ? kPivot[i] + (kPivotScoped[i] - kPivot[i]) * zoomedIn : 0.0f;

            long n = InterlockedIncrement(&g_dispatch_count);
            if (n <= 2)
                logv("Dispatch calibration: pixelAngle=%.6f yawPerPixel=%.6f pitchPerPixel=%.6f (sens %.4f, yScale %.3f, strength %.3f)",
                     pa, kYaw, kPitch, sens, yScale, g_strength.load(std::memory_order_relaxed));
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
// pass straight through (via MinHook), then feed OptiScaler's InputCollection
// from GetRawInputBuffer so the reprojection keeps working.

using PFN_register_raw_input = BOOL(WINAPI*)(PCRAWINPUTDEVICE, UINT, UINT);
using PFN_get_raw_input_buffer = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);

PFN_get_raw_input_buffer g_orig_get_raw_input_buffer = nullptr;
PFN_register_raw_input g_orig_hk_register_raw_input = nullptr;
volatile long g_raw_buffer_calls = 0;
std::atomic<bool> g_raw_input_fix_done{false};

void input_collection_add_delta(int dx, int dy) {
    if ((!dx && !dy) || !g_winmm) return;
    auto getInst = reinterpret_cast<void* (*)()>(g_winmm + kRvaInputCollectionGetInstance);
    auto lock = reinterpret_cast<void (*)(void*)>(g_winmm + kRvaMutexLock);
    auto unlock = reinterpret_cast<void (*)(void*)>(g_winmm + kRvaMutexUnlock);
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
    const UINT capacity = pcbSize ? *pcbSize : 0;
    UINT ret = g_orig_get_raw_input_buffer ? g_orig_get_raw_input_buffer(pData, pcbSize, cbSizeHeader) : 0;
    long n = InterlockedIncrement(&g_raw_buffer_calls);
    if (n <= 2) logv("GetRawInputBuffer #%ld pData=%p pcbSize=%u ret=%u", n, pData, pcbSize ? *pcbSize : 0, ret);

    if (pData && ret > 0 && ret != static_cast<UINT>(-1) && ret < 0x10000 && capacity >= sizeof(RAWINPUTHEADER)) {
        const uint8_t* base = reinterpret_cast<const uint8_t*>(pData);
        size_t offset = 0;
        long long sumX = 0, sumY = 0;
        for (UINT i = 0; i < ret; ++i) {
            if (offset + sizeof(RAWINPUTHEADER) > capacity) break;
            const RAWINPUT* raw = reinterpret_cast<const RAWINPUT*>(base + offset);
            const uint32_t size = raw->header.dwSize;
            if (size < sizeof(RAWINPUTHEADER) || offset + size > capacity) break;
            if (raw->header.dwType == RIM_TYPEMOUSE && size >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE)) {
                const RAWMOUSE& m = raw->data.mouse;
                if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                    sumX += m.lLastX;
                    sumY += m.lLastY;
                }
            }
            const size_t advance = (static_cast<size_t>(size) + 7) & ~static_cast<size_t>(7);
            offset += advance;
        }
        if (sumX || sumY) input_collection_add_delta(static_cast<int>(sumX), static_cast<int>(sumY));
    }
    return ret;
}

// Set once the game's own mouse registration went through, which must never be overwritten after that.
SRWLOCK g_rawRegisterLock = SRWLOCK_INIT;
bool g_gameMouseRegistered = false;

BOOL WINAPI my_register_raw_input_passthrough(PCRAWINPUTDEVICE devices, UINT count, UINT size) {
    if (!g_winmm) return FALSE;
    auto real = *reinterpret_cast<PFN_register_raw_input*>(g_winmm + kRvaRegisterRawInputDevicesTrampoline);
    if (!real) return FALSE;
    static volatile long n = 0;
    if (InterlockedIncrement(&n) <= 2) {
        logv("RegisterRawInputDevices passthrough count=%u flags=0x%x hwnd=%p", count,
             count ? devices[0].dwFlags : 0, count ? reinterpret_cast<void*>(devices[0].hwndTarget) : nullptr);
    }
    AcquireSRWLockExclusive(&g_rawRegisterLock);
    const BOOL ok = real(devices, count, size);
    if (ok && devices && size == sizeof(RAWINPUTDEVICE))
        for (UINT i = 0; i < count; ++i)
            if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == 0x02 && !(devices[i].dwFlags & RIDEV_REMOVE))
                g_gameMouseRegistered = true;
    ReleaseSRWLockExclusive(&g_rawRegisterLock);
    return ok;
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
    if (g_raw_input_fix_done.load(std::memory_order_acquire) || !g_winmm) return;
    uint8_t* inst = *reinterpret_cast<uint8_t**>(g_winmm + kRvaRawInputHookInstance);
    if (!inst) return;  // RawInputHook::start() has not run yet
    auto trampoline = *reinterpret_cast<PFN_register_raw_input*>(g_winmm + kRvaRegisterRawInputDevicesTrampoline);
    if (!trampoline) return;

    // Make future game registrations bypass RawInputHook's interception safely via MinHook.
    static MH_STATUS st = MH_UNKNOWN;
    static int frames = 0;  // only called while recording a present
    if (frames++ == 0) {
        void* target = g_winmm + kRvaHkRegisterRawInputDevices;
        st = MH_CreateHook(target, reinterpret_cast<LPVOID>(&my_register_raw_input_passthrough),
                           reinterpret_cast<LPVOID*>(&g_orig_hk_register_raw_input));
        if (st == MH_OK) MH_EnableHook(target);
    }

    // SDL registers from its own thread, possibly right now. Registering for it as well could replace its window with
    // the wrong one and leave the game without a mouse, so only step in for a registration RawInputHook intercepted,
    // or when none came at all.
    AcquireSRWLockExclusive(&g_rawRegisterLock);
    if (g_gameMouseRegistered) {
        ReleaseSRWLockExclusive(&g_rawRegisterLock);
        g_raw_input_fix_done.store(true, std::memory_order_release);
        logv("raw input fix: the game registered its mouse itself, hook=%d", static_cast<int>(st));
        return;
    }
    if (!*reinterpret_cast<volatile uint8_t*>(inst + 0xa0) && frames < 300) {
        ReleaseSRWLockExclusive(&g_rawRegisterLock);
        return;
    }
    g_raw_input_fix_done.store(true, std::memory_order_release);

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
    ReleaseSRWLockExclusive(&g_rawRegisterLock);
    logv("raw input fix: inst=%p trampoline=%p gameWindow=%p flags=0x%x registered=%u restored=%d hook=%d", inst,
         reinterpret_cast<void*>(trampoline), gameWindow, flags, registered, static_cast<int>(restored),
         static_cast<int>(st));
}

// ---------------------------------------------------------------------------
// 5. OptiScaler in-game menu UI tab
// ---------------------------------------------------------------------------
void save_plugin_settings() {
    if (!g_api || !g_plugin) return;
    if (OPTI_API_HAS(g_api, SetBool)) {
        g_api->SetBool(g_plugin, "Enabled", g_enabled.load(std::memory_order_relaxed));
        g_api->SetBool(g_plugin, "SuppressInMenus", g_suppressInMenus.load(std::memory_order_relaxed));
        g_api->SetBool(g_plugin, "EarlyBaseline", g_earlyBaseline.load(std::memory_order_relaxed));
        g_api->SetBool(g_plugin, "TimingLog", g_timingLog.load(std::memory_order_relaxed));
        g_api->SetBool(g_plugin, "ZoomScaling", g_zoomScaling.load(std::memory_order_relaxed));
        g_api->SetBool(g_plugin, "OrbitCamera", g_orbitCamera.load(std::memory_order_relaxed));
    }
    if (OPTI_API_HAS(g_api, SetFloat)) {
        g_api->SetFloat(g_plugin, "Strength", g_strength.load(std::memory_order_relaxed));
        // -1 = keep auto-detecting from the Deadlock settings on the next launch.
        g_api->SetFloat(g_plugin, "Sensitivity",
                        g_sensitivityOverride ? g_sensitivity.load(std::memory_order_relaxed) : -1.0f);
        g_api->SetFloat(g_plugin, "YSensitivityScale",
                        g_yScaleOverride ? g_ySensitivityScale.load(std::memory_order_relaxed) : -1.0f);
        g_api->SetFloat(g_plugin, "MYaw", g_mYaw.load(std::memory_order_relaxed));
        g_api->SetFloat(g_plugin, "MPitch", g_mPitch.load(std::memory_order_relaxed));
    }
    if (OPTI_API_HAS(g_api, SaveSettings)) {
        g_api->SaveSettings(g_plugin);
    }
}

bool detect_sensitivity() {
    float s = 0.4f, ys = 1.0f;
    char path[MAX_PATH] = {};
    const bool found = find_deadlock_sensitivity(&s, &ys, path, sizeof(path));
    g_sensitivity.store(s, std::memory_order_relaxed);
    g_ySensitivityScale.store(ys > 0.0f ? ys : 1.0f, std::memory_order_relaxed);
    g_sensitivityOverride = false;
    g_yScaleOverride = false;
    std::snprintf(g_sensSource, sizeof(g_sensSource), "%s", found ? path : "default");
    if (found)
        logv("re-detected sensitivity: %.4f (yScale %.3f) from %s", s, ys, path);
    else
        logv("re-detect sensitivity: Deadlock settings not found, using %.4f", s);
    return found;
}

void draw_ui_tab(void*) {
    if (!g_api) return;
    char buf[256];

    if (OPTI_API_HAS(g_api, Section)) g_api->Section("Deadlock Frame Warp");
    std::snprintf(buf, sizeof(buf), "Version %s  |  Hooks: %s", kVersion, g_hooksInstalled ? "Active" : "Inactive");
    if (OPTI_API_HAS(g_api, Text)) g_api->Text(buf);

    if (OPTI_API_HAS(g_api, TextColored)) {
        if (!g_hooksInstalled) {
            g_api->TextColored(1.0f, 0.35f, 0.35f, 1.0f, "Status: Hooks not installed (check framewarp.log)");
        } else if (!g_enabled.load(std::memory_order_relaxed)) {
            g_api->TextColored(0.95f, 0.75f, 0.25f, 1.0f, "Status: Disabled");
        } else if (g_suppressedNow.load(std::memory_order_relaxed)) {
            g_api->TextColored(0.55f, 0.80f, 1.0f, 1.0f, "Status: Paused (Menu / Cursor Visible)");
        } else {
            g_api->TextColored(0.35f, 0.95f, 0.45f, 1.0f, "Status: Active");
        }
    }

    if (OPTI_API_HAS(g_api, Section)) g_api->Section("Controls");
    bool enabled = g_enabled.load(std::memory_order_relaxed);
    if (OPTI_API_HAS(g_api, Checkbox) && g_api->Checkbox("Enable Frame Warp", &enabled)) {
        g_enabled.store(enabled, std::memory_order_relaxed);
    }
    bool suppressMenus = g_suppressInMenus.load(std::memory_order_relaxed);
    if (OPTI_API_HAS(g_api, Checkbox) && g_api->Checkbox("Suppress in Menus / Cursor Visible", &suppressMenus)) {
        g_suppressInMenus.store(suppressMenus, std::memory_order_relaxed);
    }
    if (OPTI_API_HAS(g_api, ItemTooltip)) {
        g_api->ItemTooltip("Zeroes warp rotation while the mouse cursor or OptiScaler overlay is visible.");
    }

    float strength = g_strength.load(std::memory_order_relaxed);
    if (OPTI_API_HAS(g_api, SliderFloat) && g_api->SliderFloat("Warp Strength", &strength, 0.0f, 1.5f, "%.2f")) {
        g_strength.store(strength, std::memory_order_relaxed);
    }

    auto toggle = [](const char* label, std::atomic<bool>& value, const char* tip) {
        bool b = value.load(std::memory_order_relaxed);
        if (OPTI_API_HAS(g_api, Checkbox) && g_api->Checkbox(label, &b)) value.store(b, std::memory_order_relaxed);
        if (OPTI_API_HAS(g_api, ItemTooltip)) g_api->ItemTooltip(tip);
    };
    toggle("Early baseline (from input sample)", g_earlyBaseline,
           "Warps all movement since the game sampled input. Off = only movement after the upscaler pass. "
           "Needs Deadlock's low latency mode (r_low_latency 1).");
    toggle("Third person camera", g_orbitCamera,
           "Warps by depth around the point the camera orbits, so your hero and nearby objects stay in place. "
           "Off = plain rotation.");
    toggle("FOV sensitivity scaling", g_zoomScaling,
           "Follows the way Deadlock changes mouse sensitivity while scoped or when sprinting changes the FOV.");
    toggle("Timing log", g_timingLog, "Writes a timing line to framewarp.log every 600 frames.");

    if (OPTI_API_HAS(g_api, Section)) g_api->Section("Mouse Calibration");
    float sens = g_sensitivity.load(std::memory_order_relaxed);
    if (OPTI_API_HAS(g_api, SliderFloat) && g_api->SliderFloat("Sensitivity", &sens, 0.01f, 5.0f, "%.4f")) {
        g_sensitivity.store(sens, std::memory_order_relaxed);
        g_sensitivityOverride = true;
        std::snprintf(g_sensSource, sizeof(g_sensSource), "manual (UI)");
    }
    float yScale = g_ySensitivityScale.load(std::memory_order_relaxed);
    if (OPTI_API_HAS(g_api, SliderFloat) && g_api->SliderFloat("Y Sensitivity Scale", &yScale, 0.1f, 3.0f, "%.3f")) {
        g_ySensitivityScale.store(yScale, std::memory_order_relaxed);
        g_yScaleOverride = true;
    }
    float mYaw = g_mYaw.load(std::memory_order_relaxed);
    if (OPTI_API_HAS(g_api, SliderFloat) && g_api->SliderFloat("m_yaw (deg/count)", &mYaw, 0.001f, 0.1f, "%.4f")) {
        g_mYaw.store(mYaw, std::memory_order_relaxed);
    }
    float mPitch = g_mPitch.load(std::memory_order_relaxed);
    if (OPTI_API_HAS(g_api, SliderFloat) && g_api->SliderFloat("m_pitch (deg/count)", &mPitch, 0.001f, 0.1f, "%.4f")) {
        g_mPitch.store(mPitch, std::memory_order_relaxed);
    }

    if (OPTI_API_HAS(g_api, Button) && g_api->Button("Re-detect from Steam")) {
        detect_sensitivity();
    }
    if (OPTI_API_HAS(g_api, SameLine)) g_api->SameLine();
    if (OPTI_API_HAS(g_api, Button) && g_api->Button("Save to OptiScaler.ini")) {
        save_plugin_settings();
        logv("saved settings to OptiScaler.ini");
    }
    if (OPTI_API_HAS(g_api, SameLine)) g_api->SameLine();
    if (OPTI_API_HAS(g_api, Button) && g_api->Button("Reset Defaults")) {
        g_enabled.store(true, std::memory_order_relaxed);
        g_suppressInMenus.store(true, std::memory_order_relaxed);
        g_strength.store(1.0f, std::memory_order_relaxed);
        g_earlyBaseline.store(true, std::memory_order_relaxed);
        g_timingLog.store(false, std::memory_order_relaxed);
        g_zoomScaling.store(true, std::memory_order_relaxed);
        g_orbitCamera.store(true, std::memory_order_relaxed);
        g_mYaw.store(0.022f, std::memory_order_relaxed);
        g_mPitch.store(0.022f, std::memory_order_relaxed);
        detect_sensitivity();
    }

    if (OPTI_API_HAS(g_api, Section)) g_api->Section("Diagnostics");
    if (OPTI_API_HAS(g_api, TextDisabled)) {
        std::snprintf(buf, sizeof(buf), "Module: %s", g_modulePath[0] ? g_modulePath : "(not found)");
        g_api->TextDisabled(buf);
        std::snprintf(buf, sizeof(buf), "Sens source: %s", g_sensSource);
        g_api->TextDisabled(buf);
        std::snprintf(buf, sizeof(buf), "PixelAngle: %.6f rad/px  |  FOV scale: %.3f  |  Frames: %ld  |  RawBuf: %ld",
                      g_lastPixelAngle.load(std::memory_order_relaxed), g_zoomFactor.load(std::memory_order_relaxed), g_snf_count, g_raw_buffer_calls);
        g_api->TextDisabled(buf);
        std::snprintf(buf, sizeof(buf), "Anti-lag hook: %s  |  Markers: %ld", g_antiLagHooked ? "yes" : "no",
                      g_anti_lag_count);
        g_api->TextDisabled(buf);
        AcquireSRWLockShared(&g_timingTextLock);
        std::memcpy(buf, g_timingText, sizeof(buf));
        ReleaseSRWLockShared(&g_timingTextLock);
        g_api->TextDisabled(buf);
    }
}

// ---------------------------------------------------------------------------
// Plugin init
// ---------------------------------------------------------------------------
bool install() {
    initPaths();
    loadOptiScalerSettings();
    loadConfigFile();

    bool b = false;
    if (readEnvBoolOpt("FRAMEWARP_ENABLED", &b)) g_enabled.store(b, std::memory_order_relaxed);
    if (readEnvBoolOpt("FRAMEWARP_SUPPRESS_MENUS", &b)) g_suppressInMenus.store(b, std::memory_order_relaxed);
    if (readEnvBoolOpt("FRAMEWARP_EARLY_BASELINE", &b)) g_earlyBaseline.store(b, std::memory_order_relaxed);
    if (readEnvBoolOpt("FRAMEWARP_TIMING_LOG", &b)) g_timingLog.store(b, std::memory_order_relaxed);
    if (readEnvBoolOpt("FRAMEWARP_ZOOM_SCALING", &b)) g_zoomScaling.store(b, std::memory_order_relaxed);
    if (readEnvBoolOpt("FRAMEWARP_ORBIT_CAMERA", &b)) g_orbitCamera.store(b, std::memory_order_relaxed);

    float v = 0.0f;
    if (readEnvFloatOpt("FRAMEWARP_SENSITIVITY", &v)) {
        g_sensitivity.store(v, std::memory_order_relaxed);
        g_sensitivityOverride = true;
        std::strncpy(g_sensSource, "env (FRAMEWARP_SENSITIVITY)", sizeof(g_sensSource) - 1);
    }
    if (readEnvFloatOpt("FRAMEWARP_YSENSITIVITYSCALE", &v)) {
        g_ySensitivityScale.store(v, std::memory_order_relaxed);
        g_yScaleOverride = true;
    }
    if (readEnvFloatOpt("FRAMEWARP_MYAW", &v)) g_mYaw.store(v, std::memory_order_relaxed);
    if (readEnvFloatOpt("FRAMEWARP_MPITCH", &v)) g_mPitch.store(v, std::memory_order_relaxed);
    if (readEnvFloatOpt("FRAMEWARP_STRENGTH", &v)) g_strength.store(v, std::memory_order_relaxed);

    if (!g_sensitivityOverride) {
        float s = 1.0f, ys = 1.0f;
        char settingsPath[MAX_PATH] = {};
        if (find_deadlock_sensitivity(&s, &ys, settingsPath, sizeof(settingsPath))) {
            g_sensitivity.store(s, std::memory_order_relaxed);
            if (!g_yScaleOverride) g_ySensitivityScale.store(ys > 0.0f ? ys : 1.0f, std::memory_order_relaxed);
            std::strncpy(g_sensSource, settingsPath, sizeof(g_sensSource) - 1);
            logv("auto sensitivity: %.4f (yScale %.3f) from %s", s, ys > 0.0f ? ys : 1.0f, settingsPath);
        } else {
            logv("auto sensitivity: Deadlock settings not found; using default %.4f (set framewarp.ini / FRAMEWARP_SENSITIVITY)",
                 g_sensitivity.load(std::memory_order_relaxed));
        }
    }

    if (OPTI_API_HAS(g_api, RegisterTab) && g_plugin) {
        g_api->RegisterTab(g_plugin, "Frame Warp", "Deadlock Vulkan late-latched Frame Warp", &draw_ui_tab, nullptr);
    }

    HMODULE mod = find_optiscaler_module(g_modulePath, sizeof(g_modulePath));
    if (!mod) {
        logv("error: no matching OptiScaler build found (need v10.0.0-dev a1e0e193 / 20261127_133104). "
             "Set FRAMEWARP_MODULE if it is loaded under a custom name.");
        return false;
    }
    g_winmm = reinterpret_cast<uint8_t*>(mod);

    MH_STATUS st = MH_Initialize();
    if (st == MH_OK) {
        g_mhInitialized = true;
    } else if (st != MH_ERROR_ALREADY_INITIALIZED) {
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
    g_hooksInstalled = (s1 == MH_OK && s2 == MH_OK && s3 == MH_OK);
    if (g_hooksInstalled)
        for (void* t : targets) g_hooksInstalled = MH_EnableHook(t) == MH_OK && g_hooksInstalled;

    // Optional: without them the warp only rotates.
    g_orbitShaders = g_hooksInstalled && install_orbit_shaders();

    // Optional: without it the warp falls back to the StartNewFrame baseline.
    void* antiLag = g_winmm + kRvaAntiLagUpdate;
    g_antiLagHooked = MH_CreateHook(antiLag, reinterpret_cast<LPVOID>(&hk_anti_lag_update),
                                    reinterpret_cast<LPVOID*>(&g_orig_anti_lag_update)) == MH_OK &&
                      MH_EnableHook(antiLag) == MH_OK;
    logv("anti-lag hook=%d earlyBaseline=%d timingLog=%d zoomScaling=%d orbitShaders=%d orbitCamera=%d", g_antiLagHooked, g_earlyBaseline.load(),
         g_timingLog.load(), g_zoomScaling.load(), g_orbitShaders, g_orbitCamera.load());
    logv("Deadlock Frame Warp %s: module=%s base=%p hooks fillout=%d snf=%d dispatch=%d "
         "getrawinputbuffer=%d origs=%p/%p/%p sens=%.3f myaw=%.3f mpitch=%.3f strength=%.3f",
         kVersion, g_modulePath, g_winmm, static_cast<int>(s1), static_cast<int>(s2), static_cast<int>(s3),
         static_cast<int>(s_buf), reinterpret_cast<void*>(g_orig_fillout),
         reinterpret_cast<void*>(g_orig_start_new_frame), reinterpret_cast<void*>(g_orig_dispatch),
         g_sensitivity.load(std::memory_order_relaxed), g_mYaw.load(std::memory_order_relaxed),
         g_mPitch.load(std::memory_order_relaxed), g_strength.load(std::memory_order_relaxed));
    return g_hooksInstalled;
}

}  // namespace

extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin) {
    static bool done = false;
    if (done) return true;
    done = true;
    g_api = api;
    g_plugin = plugin;
    // Returning false would make OptiScaler drop our tab, and with it the "hooks not installed" status.
    install();
    return true;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
        if (g_mhInitialized) {
            MH_DisableHook(MH_ALL_HOOKS);
            MH_Uninitialize();
            g_mhInitialized = false;
        }
    }
    return TRUE;
}
