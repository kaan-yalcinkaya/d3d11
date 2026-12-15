<<<<<<< HEAD
﻿#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <vector>
#include <mutex>
#include <atomic>

#include "DxbcPatcher.h"

namespace {

    HMODULE g_realD3D11 = nullptr;
    PVOID g_vehHandle = nullptr;
    std::once_flag g_initOnce;
    std::mutex g_logMtx;
    std::mutex g_hookMtx;
    std::mutex g_recentMtx;
    HANDLE g_logFile = INVALID_HANDLE_VALUE;

    uint32_t g_targetTemps = 52;
    uint32_t g_minExtraTemps = 24;
    uint32_t g_maxTotalTemps = 72;
    uint32_t g_summaryInterval = 100;
    bool g_patchVS = true;
    bool g_patchPS = true;
    bool g_patchCS = true;
    bool g_enableLog = true;
    bool g_logSkips = true;

    std::atomic<bool> g_deviceLost{ false };
    std::atomic<uint32_t> g_seq{ 0 };
    std::atomic<uint32_t> g_vsPatched{ 0 }, g_vsSkipped{ 0 }, g_vsFallback{ 0 };
    std::atomic<uint32_t> g_psPatched{ 0 }, g_psSkipped{ 0 }, g_psFallback{ 0 };
    std::atomic<uint32_t> g_csPatched{ 0 }, g_csSkipped{ 0 }, g_csFallback{ 0 };
    std::atomic<uint32_t> g_gsSeen{ 0 }, g_hsSeen{ 0 }, g_dsSeen{ 0 };

    std::atomic<uint32_t> g_skTemps{ 0 }, g_skRetc{ 0 }, g_skNoOut{ 0 }, g_skNoSeed{ 0 }, g_skOther{ 0 };
    std::atomic<uint32_t> g_maxOldTemps{ 0 };

    char g_dllDir[MAX_PATH] = { 0 };

    struct RecentShaderLog {
        uint32_t id;
        char stage[4];
        char status[8];
        uint32_t oldT;
        uint32_t newT;
        uint32_t origLen;
        uint32_t newLen;
        uint32_t caps;
        uint32_t loops;
        uint32_t hr;
    };
    constexpr uint32_t kRecentCap = 64;
    RecentShaderLog g_recent[kRecentCap] = {};
    uint32_t g_recentWrite = 0;

    void RecordRecent(uint32_t id, const char* stg, const char* stat,
        uint32_t oldT, uint32_t newT, uint32_t oLen, uint32_t nLen,
        uint32_t caps, uint32_t loops, uint32_t hr) {
        std::lock_guard<std::mutex> lock(g_recentMtx);
        RecentShaderLog& r = g_recent[g_recentWrite % kRecentCap];
        r.id = id;
        strcpy_s(r.stage, stg);
        strcpy_s(r.status, stat);
        r.oldT = oldT; r.newT = newT;
        r.origLen = oLen; r.newLen = nLen;
        r.caps = caps; r.loops = loops;
        r.hr = hr;
        ++g_recentWrite;
    }

    void UpdateMaxOldTemps(uint32_t val) {
        uint32_t cur = g_maxOldTemps.load(std::memory_order_relaxed);
        while (val > cur && !g_maxOldTemps.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
    }

    uint32_t PeekDxbcTemps(const void* srcBytes, size_t srcSize) {
        if (!srcBytes || srcSize < 44) return 0;
        const uint8_t* src = (const uint8_t*)srcBytes;
        if (memcmp(src, "DXBC", 4) != 0) return 0;
        uint32_t chunkCount = 0;
        memcpy(&chunkCount, src + 28, 4);
        if (chunkCount == 0 || 32 + chunkCount * 4 > srcSize) return 0;
        for (uint32_t c = 0; c < chunkCount; ++c) {
            uint32_t off = 0;
            memcpy(&off, src + 32 + c * 4, 4);
            if (off + 16 > srcSize) continue;
            if (memcmp(src + off, "SHEX", 4) == 0 || memcmp(src + off, "SHDR", 4) == 0) {
                uint32_t byteSz = 0;
                memcpy(&byteSz, src + off + 4, 4);
                if (off + 8 + byteSz > srcSize || byteSz < 8 || (byteSz % 4) != 0) return 0;
                const uint32_t* toks = (const uint32_t*)(src + off + 8);
                uint32_t nToks = byteSz / 4;
                uint32_t i = 2;
                while (i < nToks) {
                    uint32_t t = toks[i];
                    uint32_t op = t & 0x7FFu;
                    uint32_t len = (op == 53u) ? ((i + 1 < nToks) ? toks[i + 1] : 0u) : ((t >> 24) & 0x7Fu);
                    if (len == 0 || i + len > nToks) break;
                    if (op == 104u && len >= 2) return toks[i + 1];
                    if (!DxbcPatcher::detail::IsDeclOpcode(op, true)) break;
                    i += len;
                }
                break;
            }
        }
        return 0;
    }

    void FormatDxbcDcls(const void* srcBytes, size_t srcSize, char* outBuf, size_t outCap) {
        outBuf[0] = '\0';
        if (!srcBytes || srcSize < 44 || outCap < 16) return;
        const uint8_t* src = (const uint8_t*)srcBytes;
        if (memcmp(src, "DXBC", 4) != 0) return;
        uint32_t chunkCount = 0;
        memcpy(&chunkCount, src + 28, 4);
        if (chunkCount == 0 || 32 + chunkCount * 4 > srcSize) return;
        for (uint32_t c = 0; c < chunkCount; ++c) {
            uint32_t off = 0;
            memcpy(&off, src + 32 + c * 4, 4);
            if (off + 16 > srcSize) continue;
            if (memcmp(src + off, "SHEX", 4) == 0 || memcmp(src + off, "SHDR", 4) == 0) {
                uint32_t byteSz = 0;
                memcpy(&byteSz, src + off + 4, 4);
                if (off + 8 + byteSz > srcSize || byteSz < 8 || (byteSz % 4) != 0) return;
                const uint32_t* toks = (const uint32_t*)(src + off + 8);
                uint32_t nToks = byteSz / 4;
                size_t pos = 0;
                uint32_t i = 2;
                int shown = 0;
                while (i < nToks && shown < 10) {
                    uint32_t t = toks[i];
                    uint32_t op = t & 0x7FFu;
                    uint32_t len = (op == 53u) ? ((i + 1 < nToks) ? toks[i + 1] : 0u) : ((t >> 24) & 0x7Fu);
                    if (len == 0 || i + len > nToks) break;
                    if (!DxbcPatcher::detail::IsDeclOpcode(op, true)) break;
                    int n = 0;
                    if (len >= 3 && op != 53u)
                        n = sprintf_s(outBuf + pos, outCap - pos, "%u(%08X,r%u) ", op, toks[i + 1], toks[i + 2]);
                    else if (len >= 2 && op != 53u)
                        n = sprintf_s(outBuf + pos, outCap - pos, "%u(%08X) ", op, toks[i + 1]);
                    else
                        n = sprintf_s(outBuf + pos, outCap - pos, "%u ", op);
                    if (n <= 0 || pos + (size_t)n >= outCap - 1) break;
                    pos += (size_t)n;
                    ++shown;
                    i += len;
                }
                break;
            }
        }
    }

    void LogMsg(bool flushNow, const char* fmt, ...) {
        if (!g_enableLog) return;
        std::lock_guard<std::mutex> lock(g_logMtx);
        if (g_logFile == INVALID_HANDLE_VALUE) {
            char path[MAX_PATH];
            sprintf_s(path, "%s\\dxbc_proxy_%lu.log", g_dllDir, GetCurrentProcessId());
            g_logFile = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (g_logFile == INVALID_HANDLE_VALUE) return;
        }

        SYSTEMTIME st;
        GetLocalTime(&st);
        char msg[1024];
        va_list args;
        va_start(args, fmt);
        vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, args);
        va_end(args);

        char line[1200];
        int len = sprintf_s(line, "[%02d:%02d:%02d.%03d] %s\r\n",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
        if (len > 0) {
            DWORD w = 0;
            WriteFile(g_logFile, line, (DWORD)len, &w, nullptr);
            if (flushNow) FlushFileBuffers(g_logFile);
        }
    }

    void DumpRecentShaders(const char* prefix) {
        RecentShaderLog snap[kRecentCap];
        uint32_t total = 0;
        {
            std::lock_guard<std::mutex> lock(g_recentMtx);
            total = g_recentWrite;
            uint32_t cnt = (total < kRecentCap) ? total : kRecentCap;
            uint32_t start = total - cnt;
            for (uint32_t k = 0; k < cnt; ++k) {
                snap[k] = g_recent[(start + k) % kRecentCap];
            }
            total = cnt;
        }
        uint32_t from = (total > 48u) ? (total - 48u) : 0u;
        for (uint32_t k = from; k < total; ++k) {
            const auto& r = snap[k];
            LogMsg(true, "[%s] #%u %s %s oldT=%u->%u len=%u->%u cap=%u loop=%u hr=0x%08X",
                prefix, r.id, r.stage, r.status, r.oldT, r.newT, r.origLen, r.newLen, r.caps, r.loops, r.hr);
        }
    }

    __declspec(noinline) HRESULT SafeGetRemovedReason(ID3D11Device* dev, DWORD* outExc) {
        __try { return dev ? dev->GetDeviceRemovedReason() : E_POINTER; }
        __except (EXCEPTION_EXECUTE_HANDLER) { *outExc = GetExceptionCode(); return E_FAIL; }
    }

    void HandleDeviceError(ID3D11Device* dev, uint32_t id, const char* stg, HRESULT hr) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG ||
            hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR) {
            if (!g_deviceLost.exchange(true)) {
                DWORD excR = 0;
                HRESULT reason = SafeGetRemovedReason(dev, &excR);
                LogMsg(true, "=== [GPU DEVICE LOST!] Trigger=#%u %s hr=0x%08X | GetDeviceRemovedReason=0x%08X (exc=0x%08X) ===",
                    id, stg, (unsigned)hr, (unsigned)reason, (unsigned)excR);
                DumpRecentShaders("RECENT");
            }
        }
    }

    LONG CALLBACK CrashLoggerVEH(PEXCEPTION_POINTERS ep) {
        if (!g_enableLog) return EXCEPTION_CONTINUE_SEARCH;
        HANDLE hLog = g_logFile;
        if (hLog != INVALID_HANDLE_VALUE && ep && ep->ExceptionRecord &&
            ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
            SYSTEMTIME st;
            GetLocalTime(&st);
            void* addr = ep->ExceptionRecord->ExceptionAddress;
            HMODULE mod = nullptr;
            char modName[MAX_PATH] = "unknown";
            uintptr_t off = (uintptr_t)addr;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                (LPCSTR)addr, &mod) && mod) {
                GetModuleFileNameA(mod, modName, MAX_PATH);
                off = (uintptr_t)addr - (uintptr_t)mod;
            }
            char buf[700];
            int len = sprintf_s(buf,
                "[%02d:%02d:%02d.%03d] [VEH 0xC0000005] Addr=%p (%s + 0x%llX) | RSP=%p RAX=%llX RCX=%llX\r\n",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                addr, modName, (unsigned long long)off,
                (void*)ep->ContextRecord->Rsp,
                (unsigned long long)ep->ContextRecord->Rax,
                (unsigned long long)ep->ContextRecord->Rcx);
            if (len > 0) {
                DWORD w = 0;
                WriteFile(hLog, buf, (DWORD)len, &w, nullptr);
            }
            if (g_recentMtx.try_lock()) {
                uint32_t total = g_recentWrite;
                uint32_t cnt = (total < kRecentCap) ? total : kRecentCap;
                uint32_t start = total - cnt;
                uint32_t from = (cnt > 24u) ? (cnt - 24u) : 0u;
                for (uint32_t k = from; k < cnt; ++k) {
                    const auto& r = g_recent[(start + k) % kRecentCap];
                    char rb[200];
                    int rl = sprintf_s(rb, "[VEH_RECENT] #%u %s %s oldT=%u->%u len=%u->%u cap=%u loop=%u\r\n",
                        r.id, r.stage, r.status, r.oldT, r.newT, r.origLen, r.newLen, r.caps, r.loops);
                    if (rl > 0) {
                        DWORD w2 = 0;
                        WriteFile(hLog, rb, (DWORD)rl, &w2, nullptr);
                    }
                }
                g_recentMtx.unlock();
            }
            FlushFileBuffers(hLog);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void CountSkipReason(const char* err) {
        if (!err) { ++g_skOther; return; }
        if (strstr(err, "Zaten yeterli")) ++g_skTemps;
        else if (strstr(err, "retc")) ++g_skRetc;
        else if (strstr(err, "uygun output")) ++g_skNoOut;
        else if (strstr(err, "input seed")) ++g_skNoSeed;
        else ++g_skOther;
    }

    void MaybeLogSummary(uint32_t id) {
        if (g_summaryInterval > 0 && (id % g_summaryInterval == 0) && !g_deviceLost.load(std::memory_order_relaxed)) {
            LogMsg(true,
                "[OZET #%u] VS(%u/%u/%u) PS(%u/%u/%u) CS(%u/%u/%u) GS=%u HS=%u DS=%u | maxOldT=%u | Skip: temps=%u retc=%u noOut=%u noSeed=%u other=%u",
                id,
                g_vsPatched.load(), g_vsSkipped.load(), g_vsFallback.load(),
                g_psPatched.load(), g_psSkipped.load(), g_psFallback.load(),
                g_csPatched.load(), g_csSkipped.load(), g_csFallback.load(),
                g_gsSeen.load(), g_hsSeen.load(), g_dsSeen.load(),
                g_maxOldTemps.load(),
                g_skTemps.load(), g_skRetc.load(), g_skNoOut.load(), g_skNoSeed.load(), g_skOther.load());
        }
    }

    void LoadIniConfig() {
        char iniPath[MAX_PATH];
        sprintf_s(iniPath, "%s\\dxbc_cap.ini", g_dllDir);
        g_targetTemps = GetPrivateProfileIntA("Settings", "TargetTemps", 52, iniPath);
        g_minExtraTemps = GetPrivateProfileIntA("Settings", "MinExtraTemps", 24, iniPath);
        g_maxTotalTemps = GetPrivateProfileIntA("Settings", "MaxTotalTemps", 72, iniPath);
        g_summaryInterval = GetPrivateProfileIntA("Settings", "SummaryInterval", 100, iniPath);
        g_patchVS = GetPrivateProfileIntA("Settings", "PatchVS", 1, iniPath) != 0;
        g_patchPS = GetPrivateProfileIntA("Settings", "PatchPS", 1, iniPath) != 0;
        g_patchCS = GetPrivateProfileIntA("Settings", "PatchCS", 1, iniPath) != 0;
        g_enableLog = GetPrivateProfileIntA("Settings", "EnableLog", 1, iniPath) != 0;
        g_logSkips = GetPrivateProfileIntA("Settings", "LogSkips", 1, iniPath) != 0;

        if (g_targetTemps < 8) g_targetTemps = 8;
        if (g_targetTemps > 62) g_targetTemps = 62;
        if (g_minExtraTemps > 64) g_minExtraTemps = 64;
        if (g_maxTotalTemps < g_targetTemps) g_maxTotalTemps = g_targetTemps;
        if (g_maxTotalTemps > 512) g_maxTotalTemps = 512;
        if (g_summaryInterval == 0) g_summaryInterval = 100;
    }

    void InitRealD3D11() {
        std::call_once(g_initOnce, []() {
            LoadIniConfig();
            g_vehHandle = AddVectoredExceptionHandler(1, CrashLoggerVEH);
            char sysPath[MAX_PATH];
            GetSystemDirectoryA(sysPath, MAX_PATH);
            strcat_s(sysPath, "\\d3d11.dll");
            g_realD3D11 = LoadLibraryA(sysPath);
            char exeName[MAX_PATH] = { 0 };
            GetModuleFileNameA(nullptr, exeName, MAX_PATH);
            LogMsg(true, "Proxy yuklendi (%s). Real d3d11=%p | TargetTemps=%u MinExtra=%u MaxTotal=%u | VS=%d PS=%d CS=%d",
                exeName, g_realD3D11, g_targetTemps, g_minExtraTemps, g_maxTotalTemps,
                (int)g_patchVS, (int)g_patchPS, (int)g_patchCS);
            });
    }

    using PFN_CreateVS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
    using PFN_CreateGS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11GeometryShader**);
    using PFN_CreatePS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
    using PFN_CreateHS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11HullShader**);
    using PFN_CreateDS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11DomainShader**);
    using PFN_CreateCS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**);

    struct VtblHookEntry {
        void** vtbl;
        PFN_CreateVS origVS;
        PFN_CreateGS origGS;
        PFN_CreatePS origPS;
        PFN_CreateHS origHS;
        PFN_CreateDS origDS;
        PFN_CreateCS origCS;
    };

    constexpr size_t kMaxVtblHooks = 32;
    VtblHookEntry g_vtblHooks[kMaxVtblHooks] = {};
    std::atomic<size_t> g_vtblHookCount{ 0 };

    const VtblHookEntry* LookupVtbl(ID3D11Device* dev) {
        if (!dev) return nullptr;
        void** vtbl = *(void***)dev;
        size_t n = g_vtblHookCount.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i) {
            if (g_vtblHooks[i].vtbl == vtbl) return &g_vtblHooks[i];
        }
        return (n > 0) ? &g_vtblHooks[0] : nullptr;
    }

    __declspec(noinline) bool SafePatchCall(const void* src, size_t len, std::vector<uint8_t>* out,
        uint32_t temps, uint32_t minExtra, uint32_t maxTotal,
        DxbcPatcher::PatchInfo* info, const char** err, DWORD* outExc) {
        __try {
            return DxbcPatcher::PatchDxbcForOccupancy(src, len, *out, temps, err, false, minExtra, maxTotal, info);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            *outExc = GetExceptionCode();
            return false;
        }
    }

    __declspec(noinline) HRESULT SafeCreateVS(PFN_CreateVS fn, ID3D11Device* dev, const void* bc, SIZE_T sz,
        ID3D11ClassLinkage* lnk, ID3D11VertexShader** out, DWORD* outExc) {
        __try { return fn(dev, bc, sz, lnk, out); }
        __except (EXCEPTION_EXECUTE_HANDLER) { *outExc = GetExceptionCode(); return E_FAIL; }
    }

    __declspec(noinline) HRESULT SafeCreatePS(PFN_CreatePS fn, ID3D11Device* dev, const void* bc, SIZE_T sz,
        ID3D11ClassLinkage* lnk, ID3D11PixelShader** out, DWORD* outExc) {
        __try { return fn(dev, bc, sz, lnk, out); }
        __except (EXCEPTION_EXECUTE_HANDLER) { *outExc = GetExceptionCode(); return E_FAIL; }
    }

    __declspec(noinline) HRESULT SafeCreateCS(PFN_CreateCS fn, ID3D11Device* dev, const void* bc, SIZE_T sz,
        ID3D11ClassLinkage* lnk, ID3D11ComputeShader** out, DWORD* outExc) {
        __try { return fn(dev, bc, sz, lnk, out); }
        __except (EXCEPTION_EXECUTE_HANDLER) { *outExc = GetExceptionCode(); return E_FAIL; }
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateVertexShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11VertexShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreateVS origFn = ent ? ent->origVS : nullptr;
        if (!origFn) return E_FAIL;
        if (g_deviceLost.load(std::memory_order_relaxed)) {
            return origFn(dev, pBytecode, len, pLink, ppShader);
        }

        uint32_t id = ++g_seq;
        if (g_patchVS && pBytecode && len >= 36) {
            std::vector<uint8_t> patched;
            DxbcPatcher::PatchInfo info{};
            const char* err = nullptr;
            DWORD exc = 0;
            if (SafePatchCall(pBytecode, len, &patched, g_targetTemps, g_minExtraTemps, g_maxTotalTemps, &info, &err, &exc)) {
                UpdateMaxOldTemps(info.oldTemps);
                DWORD exc2 = 0;
                HRESULT hr = SafeCreateVS(origFn, dev, patched.data(), patched.size(), pLink, ppShader, &exc2);
                if (SUCCEEDED(hr)) {
                    ++g_vsPatched;
                    RecordRecent(id, "VS", "OK", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                        info.captureCount, info.loopCount, (uint32_t)hr);
                    MaybeLogSummary(id);
                    return hr;
                }
                ++g_vsFallback;
                RecordRecent(id, "VS", "FAIL", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                    info.captureCount, info.loopCount, (uint32_t)hr);
                HandleDeviceError(dev, id, "VS", hr);
                if (!g_deviceLost.load(std::memory_order_relaxed)) {
                    LogMsg(true, "#%u VS Create FAILED (hr=0x%08X, exc=0x%08X, oldT=%u->%u)",
                        id, (unsigned)hr, (unsigned)exc2, info.oldTemps, info.newTemps);
                }
            }
            else {
                UpdateMaxOldTemps(info.oldTemps);
                ++g_vsSkipped;
                CountSkipReason(err);
                RecordRecent(id, "VS", "SKIP", info.oldTemps, 0, (uint32_t)len, 0, 0, 0, exc);
                if (g_logSkips || exc) {
                    LogMsg(true, "[SKIP #%u] VS oldT=%u len=%zu exc=0x%08X: %s",
                        id, info.oldTemps, (size_t)len, (unsigned)exc, err ? err : "?");
                }
            }
        }
        MaybeLogSummary(id);
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreatePixelShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11PixelShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreatePS origFn = ent ? ent->origPS : nullptr;
        if (!origFn) return E_FAIL;
        if (g_deviceLost.load(std::memory_order_relaxed)) {
            return origFn(dev, pBytecode, len, pLink, ppShader);
        }

        uint32_t id = ++g_seq;
        if (g_patchPS && pBytecode && len >= 36) {
            std::vector<uint8_t> patched;
            DxbcPatcher::PatchInfo info{};
            const char* err = nullptr;
            DWORD exc = 0;
            if (SafePatchCall(pBytecode, len, &patched, g_targetTemps, g_minExtraTemps, g_maxTotalTemps, &info, &err, &exc)) {
                UpdateMaxOldTemps(info.oldTemps);
                DWORD exc2 = 0;
                HRESULT hr = SafeCreatePS(origFn, dev, patched.data(), patched.size(), pLink, ppShader, &exc2);
                if (SUCCEEDED(hr)) {
                    ++g_psPatched;
                    RecordRecent(id, "PS", "OK", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                        info.captureCount, info.loopCount, (uint32_t)hr);
                    if (!info.hasOut) {
                        LogMsg(true, "#%u PS Ozel-Out OK (oldT=%u->%u, uav=%d, depth=%d, disc=%d)",
                            id, info.oldTemps, info.newTemps, (int)info.hasUav, (int)info.hasDepthOut, (int)info.hasDiscard);
                    }
                    MaybeLogSummary(id);
                    return hr;
                }
                ++g_psFallback;
                RecordRecent(id, "PS", "FAIL", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                    info.captureCount, info.loopCount, (uint32_t)hr);
                HandleDeviceError(dev, id, "PS", hr);
                if (!g_deviceLost.load(std::memory_order_relaxed)) {
                    LogMsg(true, "#%u PS Create FAILED (hr=0x%08X, exc=0x%08X, oldT=%u->%u, out=%d uav=%d depth=%d disc=%d)",
                        id, (unsigned)hr, (unsigned)exc2, info.oldTemps, info.newTemps,
                        (int)info.hasOut, (int)info.hasUav, (int)info.hasDepthOut, (int)info.hasDiscard);
                }
            }
            else {
                UpdateMaxOldTemps(info.oldTemps);
                ++g_psSkipped;
                CountSkipReason(err);
                RecordRecent(id, "PS", "SKIP", info.oldTemps, 0, (uint32_t)len, 0, 0, 0, exc);
                if (g_logSkips || exc) {
                    char dclInfo[256] = { 0 };
                    if (err && strstr(err, "input seed")) FormatDxbcDcls(pBytecode, (size_t)len, dclInfo, sizeof(dclInfo));
                    LogMsg(true, "[SKIP #%u] PS oldT=%u len=%zu uav=%d depth=%d disc=%d extOut=%d exc=0x%08X: %s %s",
                        id, info.oldTemps, (size_t)len,
                        (int)info.hasUav, (int)info.hasDepthOut, (int)info.hasDiscard, (int)info.hasExtOut,
                        (unsigned)exc, err ? err : "?", dclInfo);
                }
            }
        }
        MaybeLogSummary(id);
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateComputeShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11ComputeShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreateCS origFn = ent ? ent->origCS : nullptr;
        if (!origFn) return E_FAIL;
        if (g_deviceLost.load(std::memory_order_relaxed)) {
            return origFn(dev, pBytecode, len, pLink, ppShader);
        }

        uint32_t id = ++g_seq;
        if (g_patchCS && pBytecode && len >= 36) {
            std::vector<uint8_t> patched;
            DxbcPatcher::PatchInfo info{};
            const char* err = nullptr;
            DWORD exc = 0;
            if (SafePatchCall(pBytecode, len, &patched, g_targetTemps, g_minExtraTemps, g_maxTotalTemps, &info, &err, &exc)) {
                UpdateMaxOldTemps(info.oldTemps);
                DWORD exc2 = 0;
                HRESULT hr = SafeCreateCS(origFn, dev, patched.data(), patched.size(), pLink, ppShader, &exc2);
                if (SUCCEEDED(hr)) {
                    uint32_t c = ++g_csPatched;
                    RecordRecent(id, "CS", "OK", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                        info.captureCount, info.loopCount, (uint32_t)hr);
                    LogMsg(true, "#%u CS OK (toplam=%u, oldT=%u->%u, origLen=%zu, newLen=%zu)",
                        id, c, info.oldTemps, info.newTemps, (size_t)len, patched.size());
                    MaybeLogSummary(id);
                    return hr;
                }
                ++g_csFallback;
                RecordRecent(id, "CS", "FAIL", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                    info.captureCount, info.loopCount, (uint32_t)hr);
                HandleDeviceError(dev, id, "CS", hr);
                if (!g_deviceLost.load(std::memory_order_relaxed)) {
                    LogMsg(true, "#%u CS Create FAILED (hr=0x%08X, exc=0x%08X, oldT=%u->%u)",
                        id, (unsigned)hr, (unsigned)exc2, info.oldTemps, info.newTemps);
                }
            }
            else {
                UpdateMaxOldTemps(info.oldTemps);
                uint32_t sk = ++g_csSkipped;
                CountSkipReason(err);
                RecordRecent(id, "CS", "SKIP", info.oldTemps, 0, (uint32_t)len, 0, 0, 0, exc);
                LogMsg(true, "[SKIP #%u] CS (sk=%u, oldT=%u, len=%zu, exc=0x%08X): %s",
                    id, sk, info.oldTemps, (size_t)len, (unsigned)exc, err ? err : "?");
            }
        }
        MaybeLogSummary(id);
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateGeometryShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11GeometryShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreateGS origFn = ent ? ent->origGS : nullptr;
        if (!origFn) return E_FAIL;
        uint32_t c = ++g_gsSeen;
        uint32_t gsOldT = PeekDxbcTemps(pBytecode, (size_t)len);
        RecordRecent(c, "GS", "PASS", gsOldT, gsOldT, (uint32_t)len, (uint32_t)len, 0, 0, 0);
        if (!g_deviceLost.load(std::memory_order_relaxed) && (c <= 20 || (c % 50 == 0))) {
            LogMsg(true, "[PASS] GS #%u len=%zu oldT=%u", c, (size_t)len, gsOldT);
        }
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateHullShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11HullShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreateHS origFn = ent ? ent->origHS : nullptr;
        if (!origFn) return E_FAIL;
        uint32_t c = ++g_hsSeen;
        if (!g_deviceLost.load(std::memory_order_relaxed) && (c <= 10 || (c % 50 == 0)))
            LogMsg(true, "[PASS] HS #%u len=%zu", c, (size_t)len);
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateDomainShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11DomainShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreateDS origFn = ent ? ent->origDS : nullptr;
        if (!origFn) return E_FAIL;
        uint32_t c = ++g_dsSeen;
        if (!g_deviceLost.load(std::memory_order_relaxed) && (c <= 10 || (c % 50 == 0)))
            LogMsg(true, "[PASS] DS #%u len=%zu", c, (size_t)len);
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    void HookDevice(ID3D11Device* dev) {
        if (!dev) return;
        std::lock_guard<std::mutex> lock(g_hookMtx);
        void** vtbl = *(void***)dev;
        size_t n = g_vtblHookCount.load(std::memory_order_relaxed);
        for (size_t i = 0; i < n; ++i) {
            if (g_vtblHooks[i].vtbl == vtbl) return;
        }
        if (n >= kMaxVtblHooks) {
            LogMsg(true, "UYARI: kMaxVtblHooks asildi, vtbl=%p kancalanamadi", vtbl);
            return;
        }
        if (vtbl[12] == (void*)&Hook_CreateVertexShader) return;

        DWORD oldProt = 0;
        if (VirtualProtect(&vtbl[12], sizeof(void*) * 8, PAGE_READWRITE, &oldProt)) {
            g_vtblHooks[n].vtbl = vtbl;
            g_vtblHooks[n].origVS = (PFN_CreateVS)vtbl[12];
            g_vtblHooks[n].origGS = (PFN_CreateGS)vtbl[13];
            g_vtblHooks[n].origPS = (PFN_CreatePS)vtbl[15];
            g_vtblHooks[n].origHS = (PFN_CreateHS)vtbl[16];
            g_vtblHooks[n].origDS = (PFN_CreateDS)vtbl[17];
            g_vtblHooks[n].origCS = (PFN_CreateCS)vtbl[18];
            g_vtblHookCount.store(n + 1, std::memory_order_release);

            vtbl[12] = (void*)&Hook_CreateVertexShader;
            vtbl[13] = (void*)&Hook_CreateGeometryShader;
            vtbl[15] = (void*)&Hook_CreatePixelShader;
            vtbl[16] = (void*)&Hook_CreateHullShader;
            vtbl[17] = (void*)&Hook_CreateDomainShader;
            vtbl[18] = (void*)&Hook_CreateComputeShader;

            VirtualProtect(&vtbl[12], sizeof(void*) * 8, oldProt, &oldProt);
            LogMsg(true, "ID3D11Device vtable kancalandi! vtbl=%p (slot=%zu)", vtbl, n);
        }
    }

} // namespace

#define FWD_0_TO_4(name) \
    uint64_t WINAPI name(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) { \
        InitRealD3D11(); \
        using Fn = uint64_t(WINAPI*)(uint64_t,uint64_t,uint64_t,uint64_t); \
        static std::atomic<Fn> s_fn{ nullptr }; \
        static std::atomic<bool> logged{ false }; \
        Fn fn = s_fn.load(std::memory_order_acquire); \
        if (!fn && g_realD3D11) { \
            fn = (Fn)GetProcAddress(g_realD3D11, #name); \
            s_fn.store(fn, std::memory_order_release); \
        } \
        if (!logged.exchange(true)) LogMsg(true, "[FWD] %s -> %p", #name, fn); \
        return fn ? fn(a1, a2, a3, a4) : 0; \
    }

extern "C" {

    HRESULT WINAPI D3D11CreateDevice(
        IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
        const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
        ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel, ID3D11DeviceContext** ppImmediateContext) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        auto fn = (decltype(&D3D11CreateDevice))GetProcAddress(g_realD3D11, "D3D11CreateDevice");
        if (!fn) return E_FAIL;
        HRESULT hr = fn(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
            ppDevice, pFeatureLevel, ppImmediateContext);
        if (SUCCEEDED(hr) && ppDevice && *ppDevice) HookDevice(*ppDevice);
        return hr;
    }

    HRESULT WINAPI D3D11CreateDeviceAndSwapChain(
        IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
        const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
        const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc, IDXGISwapChain** ppSwapChain,
        ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel, ID3D11DeviceContext** ppImmediateContext) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        auto fn = (decltype(&D3D11CreateDeviceAndSwapChain))GetProcAddress(g_realD3D11, "D3D11CreateDeviceAndSwapChain");
        if (!fn) return E_FAIL;
        HRESULT hr = fn(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
            pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
        if (SUCCEEDED(hr) && ppDevice && *ppDevice) HookDevice(*ppDevice);
        return hr;
    }

    HRESULT WINAPI D3D11CoreCreateDevice(void* a, void* b, void* c, void* d, void* e, void* f, void* g, void* h, void* i, void* j) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        using Fn = HRESULT(WINAPI*)(void*, void*, void*, void*, void*, void*, void*, void*, void*, void*);
        auto fn = (Fn)GetProcAddress(g_realD3D11, "D3D11CoreCreateDevice");
        return fn ? fn(a, b, c, d, e, f, g, h, i, j) : E_FAIL;
    }

    HRESULT WINAPI D3D11CoreCreateLayeredDevice(void* a, DWORD b, void* c, REFIID d, void** e) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        using Fn = HRESULT(WINAPI*)(void*, DWORD, void*, REFIID, void**);
        auto fn = (Fn)GetProcAddress(g_realD3D11, "D3D11CoreCreateLayeredDevice");
        return fn ? fn(a, b, c, d, e) : E_FAIL;
    }

    HRESULT WINAPI D3D11On12CreateDevice(void* a, UINT b, void* c, UINT d, void* e, UINT f, UINT g, ID3D11Device** h, ID3D11DeviceContext** i, void* j) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        using Fn = HRESULT(WINAPI*)(void*, UINT, void*, UINT, void*, UINT, UINT, ID3D11Device**, ID3D11DeviceContext**, void*);
        auto fn = (Fn)GetProcAddress(g_realD3D11, "D3D11On12CreateDevice");
        return fn ? fn(a, b, c, d, e, f, g, h, i, j) : E_FAIL;
    }

    HRESULT WINAPI D3D11CreateDeviceForD3D12(void* a, UINT b, void* c, UINT d, void* e, UINT f, UINT g, void* h, void* i, void* j, void* k) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        using Fn = HRESULT(WINAPI*)(void*, UINT, void*, UINT, void*, UINT, UINT, void*, void*, void*, void*);
        auto fn = (Fn)GetProcAddress(g_realD3D11, "D3D11CreateDeviceForD3D12");
        return fn ? fn(a, b, c, d, e, f, g, h, i, j, k) : E_FAIL;
    }

    FWD_0_TO_4(CreateDirect3D11DeviceFromDXGIDevice)
        FWD_0_TO_4(CreateDirect3D11SurfaceFromDXGISurface)
        FWD_0_TO_4(D3D11CoreGetLayeredDeviceSize)
        FWD_0_TO_4(D3D11CoreRegisterLayers)
        FWD_0_TO_4(D3DPerformance_BeginEvent)
        FWD_0_TO_4(D3DPerformance_EndEvent)
        FWD_0_TO_4(D3DPerformance_GetStatus)
        FWD_0_TO_4(D3DPerformance_SetMarker)
        FWD_0_TO_4(EnableFeatureLevelUpgrade)
        FWD_0_TO_4(OpenAdapter10)
        FWD_0_TO_4(OpenAdapter10_2)

        FWD_0_TO_4(D3DKMTCloseAdapter)
        FWD_0_TO_4(D3DKMTCreateAllocation)
        FWD_0_TO_4(D3DKMTCreateContext)
        FWD_0_TO_4(D3DKMTCreateDevice)
        FWD_0_TO_4(D3DKMTCreateSynchronizationObject)
        FWD_0_TO_4(D3DKMTDestroyAllocation)
        FWD_0_TO_4(D3DKMTDestroyContext)
        FWD_0_TO_4(D3DKMTDestroyDevice)
        FWD_0_TO_4(D3DKMTDestroySynchronizationObject)
        FWD_0_TO_4(D3DKMTEscape)
        FWD_0_TO_4(D3DKMTGetContextSchedulingPriority)
        FWD_0_TO_4(D3DKMTGetDeviceState)
        FWD_0_TO_4(D3DKMTGetDisplayModeList)
        FWD_0_TO_4(D3DKMTGetMultisampleMethodList)
        FWD_0_TO_4(D3DKMTGetRuntimeData)
        FWD_0_TO_4(D3DKMTGetSharedPrimaryHandle)
        FWD_0_TO_4(D3DKMTLock)
        FWD_0_TO_4(D3DKMTOpenAdapterFromHdc)
        FWD_0_TO_4(D3DKMTOpenResource)
        FWD_0_TO_4(D3DKMTPresent)
        FWD_0_TO_4(D3DKMTQueryAdapterInfo)
        FWD_0_TO_4(D3DKMTQueryAllocationResidency)
        FWD_0_TO_4(D3DKMTQueryResourceInfo)
        FWD_0_TO_4(D3DKMTRender)
        FWD_0_TO_4(D3DKMTSetAllocationPriority)
        FWD_0_TO_4(D3DKMTSetContextSchedulingPriority)
        FWD_0_TO_4(D3DKMTSetDisplayMode)
        FWD_0_TO_4(D3DKMTSetDisplayPrivateDriverFormat)
        FWD_0_TO_4(D3DKMTSetGammaRamp)
        FWD_0_TO_4(D3DKMTSetVidPnSourceOwner)
        FWD_0_TO_4(D3DKMTSignalSynchronizationObject)
        FWD_0_TO_4(D3DKMTUnlock)
        FWD_0_TO_4(D3DKMTWaitForSynchronizationObject)
        FWD_0_TO_4(D3DKMTWaitForVerticalBlankEvent)

} // extern "C"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        GetModuleFileNameA(hModule, g_dllDir, MAX_PATH);
        char* slash = strrchr(g_dllDir, '\\');
        if (slash) *slash = '\0';
    }
    else if (reason == DLL_PROCESS_DETACH) {
        if (g_vehHandle) {
            RemoveVectoredExceptionHandler(g_vehHandle);
            g_vehHandle = nullptr;
        }
        if (lpReserved == nullptr) {
            LogMsg(true, "Kapaniyor. Ozeti -> VS:%u/%u/%u | PS:%u/%u/%u | CS:%u/%u/%u | GS:%u HS:%u DS:%u",
                g_vsPatched.load(), g_vsSkipped.load(), g_vsFallback.load(),
                g_psPatched.load(), g_psSkipped.load(), g_psFallback.load(),
                g_csPatched.load(), g_csSkipped.load(), g_csFallback.load(),
                g_gsSeen.load(), g_hsSeen.load(), g_dsSeen.load());
        }
        else if (g_enableLog && g_logFile != INVALID_HANDLE_VALUE && g_logMtx.try_lock()) {
            char buf[320];
            int len = sprintf_s(buf, "[EXIT] Ozeti -> VS:%u/%u/%u | PS:%u/%u/%u | CS:%u/%u/%u | GS:%u HS:%u DS:%u\r\n",
                g_vsPatched.load(), g_vsSkipped.load(), g_vsFallback.load(),
                g_psPatched.load(), g_psSkipped.load(), g_psFallback.load(),
                g_csPatched.load(), g_csSkipped.load(), g_csFallback.load(),
                g_gsSeen.load(), g_hsSeen.load(), g_dsSeen.load());
            if (len > 0) {
                DWORD w = 0;
                WriteFile(g_logFile, buf, (DWORD)len, &w, nullptr);
                FlushFileBuffers(g_logFile);
            }
            g_logMtx.unlock();
        }
        if (g_logFile != INVALID_HANDLE_VALUE) {
            CloseHandle(g_logFile);
            g_logFile = INVALID_HANDLE_VALUE;
        }
    }
    return TRUE;
=======
﻿#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <vector>
#include <mutex>
#include <atomic>

#include "DxbcPatcher.h"

namespace {

    HMODULE g_realD3D11 = nullptr;
    PVOID g_vehHandle = nullptr;
    std::once_flag g_initOnce;
    std::mutex g_logMtx;
    std::mutex g_hookMtx;
    std::mutex g_recentMtx;
    HANDLE g_logFile = INVALID_HANDLE_VALUE;

    uint32_t g_targetTemps = 52;
    uint32_t g_minExtraTemps = 24;
    uint32_t g_maxTotalTemps = 72;
    uint32_t g_summaryInterval = 100;
    bool g_patchVS = true;
    bool g_patchPS = true;
    bool g_patchCS = true;
    bool g_enableLog = true;
    bool g_logSkips = true;

    std::atomic<bool> g_deviceLost{ false };
    std::atomic<uint32_t> g_seq{ 0 };
    std::atomic<uint32_t> g_vsPatched{ 0 }, g_vsSkipped{ 0 }, g_vsFallback{ 0 };
    std::atomic<uint32_t> g_psPatched{ 0 }, g_psSkipped{ 0 }, g_psFallback{ 0 };
    std::atomic<uint32_t> g_csPatched{ 0 }, g_csSkipped{ 0 }, g_csFallback{ 0 };
    std::atomic<uint32_t> g_gsSeen{ 0 }, g_hsSeen{ 0 }, g_dsSeen{ 0 };

    std::atomic<uint32_t> g_skTemps{ 0 }, g_skRetc{ 0 }, g_skNoOut{ 0 }, g_skNoSeed{ 0 }, g_skOther{ 0 };
    std::atomic<uint32_t> g_maxOldTemps{ 0 };

    char g_dllDir[MAX_PATH] = { 0 };

    struct RecentShaderLog {
        uint32_t id;
        char stage[4];
        char status[8];
        uint32_t oldT;
        uint32_t newT;
        uint32_t origLen;
        uint32_t newLen;
        uint32_t caps;
        uint32_t loops;
        uint32_t hr;
    };
    constexpr uint32_t kRecentCap = 64;
    RecentShaderLog g_recent[kRecentCap] = {};
    uint32_t g_recentWrite = 0;

    void RecordRecent(uint32_t id, const char* stg, const char* stat,
        uint32_t oldT, uint32_t newT, uint32_t oLen, uint32_t nLen,
        uint32_t caps, uint32_t loops, uint32_t hr) {
        std::lock_guard<std::mutex> lock(g_recentMtx);
        RecentShaderLog& r = g_recent[g_recentWrite % kRecentCap];
        r.id = id;
        strcpy_s(r.stage, stg);
        strcpy_s(r.status, stat);
        r.oldT = oldT; r.newT = newT;
        r.origLen = oLen; r.newLen = nLen;
        r.caps = caps; r.loops = loops;
        r.hr = hr;
        ++g_recentWrite;
    }

    void UpdateMaxOldTemps(uint32_t val) {
        uint32_t cur = g_maxOldTemps.load(std::memory_order_relaxed);
        while (val > cur && !g_maxOldTemps.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
    }

    uint32_t PeekDxbcTemps(const void* srcBytes, size_t srcSize) {
        if (!srcBytes || srcSize < 44) return 0;
        const uint8_t* src = (const uint8_t*)srcBytes;
        if (memcmp(src, "DXBC", 4) != 0) return 0;
        uint32_t chunkCount = 0;
        memcpy(&chunkCount, src + 28, 4);
        if (chunkCount == 0 || 32 + chunkCount * 4 > srcSize) return 0;
        for (uint32_t c = 0; c < chunkCount; ++c) {
            uint32_t off = 0;
            memcpy(&off, src + 32 + c * 4, 4);
            if (off + 16 > srcSize) continue;
            if (memcmp(src + off, "SHEX", 4) == 0 || memcmp(src + off, "SHDR", 4) == 0) {
                uint32_t byteSz = 0;
                memcpy(&byteSz, src + off + 4, 4);
                if (off + 8 + byteSz > srcSize || byteSz < 8 || (byteSz % 4) != 0) return 0;
                const uint32_t* toks = (const uint32_t*)(src + off + 8);
                uint32_t nToks = byteSz / 4;
                uint32_t i = 2;
                while (i < nToks) {
                    uint32_t t = toks[i];
                    uint32_t op = t & 0x7FFu;
                    uint32_t len = (op == 53u) ? ((i + 1 < nToks) ? toks[i + 1] : 0u) : ((t >> 24) & 0x7Fu);
                    if (len == 0 || i + len > nToks) break;
                    if (op == 104u && len >= 2) return toks[i + 1];
                    if (!DxbcPatcher::detail::IsDeclOpcode(op, true)) break;
                    i += len;
                }
                break;
            }
        }
        return 0;
    }

    void FormatDxbcDcls(const void* srcBytes, size_t srcSize, char* outBuf, size_t outCap) {
        outBuf[0] = '\0';
        if (!srcBytes || srcSize < 44 || outCap < 16) return;
        const uint8_t* src = (const uint8_t*)srcBytes;
        if (memcmp(src, "DXBC", 4) != 0) return;
        uint32_t chunkCount = 0;
        memcpy(&chunkCount, src + 28, 4);
        if (chunkCount == 0 || 32 + chunkCount * 4 > srcSize) return;
        for (uint32_t c = 0; c < chunkCount; ++c) {
            uint32_t off = 0;
            memcpy(&off, src + 32 + c * 4, 4);
            if (off + 16 > srcSize) continue;
            if (memcmp(src + off, "SHEX", 4) == 0 || memcmp(src + off, "SHDR", 4) == 0) {
                uint32_t byteSz = 0;
                memcpy(&byteSz, src + off + 4, 4);
                if (off + 8 + byteSz > srcSize || byteSz < 8 || (byteSz % 4) != 0) return;
                const uint32_t* toks = (const uint32_t*)(src + off + 8);
                uint32_t nToks = byteSz / 4;
                size_t pos = 0;
                uint32_t i = 2;
                int shown = 0;
                while (i < nToks && shown < 10) {
                    uint32_t t = toks[i];
                    uint32_t op = t & 0x7FFu;
                    uint32_t len = (op == 53u) ? ((i + 1 < nToks) ? toks[i + 1] : 0u) : ((t >> 24) & 0x7Fu);
                    if (len == 0 || i + len > nToks) break;
                    if (!DxbcPatcher::detail::IsDeclOpcode(op, true)) break;
                    int n = 0;
                    if (len >= 3 && op != 53u)
                        n = sprintf_s(outBuf + pos, outCap - pos, "%u(%08X,r%u) ", op, toks[i + 1], toks[i + 2]);
                    else if (len >= 2 && op != 53u)
                        n = sprintf_s(outBuf + pos, outCap - pos, "%u(%08X) ", op, toks[i + 1]);
                    else
                        n = sprintf_s(outBuf + pos, outCap - pos, "%u ", op);
                    if (n <= 0 || pos + (size_t)n >= outCap - 1) break;
                    pos += (size_t)n;
                    ++shown;
                    i += len;
                }
                break;
            }
        }
    }

    void LogMsg(bool flushNow, const char* fmt, ...) {
        if (!g_enableLog) return;
        std::lock_guard<std::mutex> lock(g_logMtx);
        if (g_logFile == INVALID_HANDLE_VALUE) {
            char path[MAX_PATH];
            sprintf_s(path, "%s\\dxbc_proxy_%lu.log", g_dllDir, GetCurrentProcessId());
            g_logFile = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (g_logFile == INVALID_HANDLE_VALUE) return;
        }

        SYSTEMTIME st;
        GetLocalTime(&st);
        char msg[1024];
        va_list args;
        va_start(args, fmt);
        vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, args);
        va_end(args);

        char line[1200];
        int len = sprintf_s(line, "[%02d:%02d:%02d.%03d] %s\r\n",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
        if (len > 0) {
            DWORD w = 0;
            WriteFile(g_logFile, line, (DWORD)len, &w, nullptr);
            if (flushNow) FlushFileBuffers(g_logFile);
        }
    }

    void DumpRecentShaders(const char* prefix) {
        RecentShaderLog snap[kRecentCap];
        uint32_t total = 0;
        {
            std::lock_guard<std::mutex> lock(g_recentMtx);
            total = g_recentWrite;
            uint32_t cnt = (total < kRecentCap) ? total : kRecentCap;
            uint32_t start = total - cnt;
            for (uint32_t k = 0; k < cnt; ++k) {
                snap[k] = g_recent[(start + k) % kRecentCap];
            }
            total = cnt;
        }
        uint32_t from = (total > 48u) ? (total - 48u) : 0u;
        for (uint32_t k = from; k < total; ++k) {
            const auto& r = snap[k];
            LogMsg(true, "[%s] #%u %s %s oldT=%u->%u len=%u->%u cap=%u loop=%u hr=0x%08X",
                prefix, r.id, r.stage, r.status, r.oldT, r.newT, r.origLen, r.newLen, r.caps, r.loops, r.hr);
        }
    }

    __declspec(noinline) HRESULT SafeGetRemovedReason(ID3D11Device* dev, DWORD* outExc) {
        __try { return dev ? dev->GetDeviceRemovedReason() : E_POINTER; }
        __except (EXCEPTION_EXECUTE_HANDLER) { *outExc = GetExceptionCode(); return E_FAIL; }
    }

    void HandleDeviceError(ID3D11Device* dev, uint32_t id, const char* stg, HRESULT hr) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG ||
            hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR) {
            if (!g_deviceLost.exchange(true)) {
                DWORD excR = 0;
                HRESULT reason = SafeGetRemovedReason(dev, &excR);
                LogMsg(true, "=== [GPU DEVICE LOST!] Trigger=#%u %s hr=0x%08X | GetDeviceRemovedReason=0x%08X (exc=0x%08X) ===",
                    id, stg, (unsigned)hr, (unsigned)reason, (unsigned)excR);
                DumpRecentShaders("RECENT");
            }
        }
    }

    LONG CALLBACK CrashLoggerVEH(PEXCEPTION_POINTERS ep) {
        if (!g_enableLog) return EXCEPTION_CONTINUE_SEARCH;
        HANDLE hLog = g_logFile;
        if (hLog != INVALID_HANDLE_VALUE && ep && ep->ExceptionRecord &&
            ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
            SYSTEMTIME st;
            GetLocalTime(&st);
            void* addr = ep->ExceptionRecord->ExceptionAddress;
            HMODULE mod = nullptr;
            char modName[MAX_PATH] = "unknown";
            uintptr_t off = (uintptr_t)addr;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                (LPCSTR)addr, &mod) && mod) {
                GetModuleFileNameA(mod, modName, MAX_PATH);
                off = (uintptr_t)addr - (uintptr_t)mod;
            }
            char buf[700];
            int len = sprintf_s(buf,
                "[%02d:%02d:%02d.%03d] [VEH 0xC0000005] Addr=%p (%s + 0x%llX) | RSP=%p RAX=%llX RCX=%llX\r\n",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                addr, modName, (unsigned long long)off,
                (void*)ep->ContextRecord->Rsp,
                (unsigned long long)ep->ContextRecord->Rax,
                (unsigned long long)ep->ContextRecord->Rcx);
            if (len > 0) {
                DWORD w = 0;
                WriteFile(hLog, buf, (DWORD)len, &w, nullptr);
            }
            if (g_recentMtx.try_lock()) {
                uint32_t total = g_recentWrite;
                uint32_t cnt = (total < kRecentCap) ? total : kRecentCap;
                uint32_t start = total - cnt;
                uint32_t from = (cnt > 24u) ? (cnt - 24u) : 0u;
                for (uint32_t k = from; k < cnt; ++k) {
                    const auto& r = g_recent[(start + k) % kRecentCap];
                    char rb[200];
                    int rl = sprintf_s(rb, "[VEH_RECENT] #%u %s %s oldT=%u->%u len=%u->%u cap=%u loop=%u\r\n",
                        r.id, r.stage, r.status, r.oldT, r.newT, r.origLen, r.newLen, r.caps, r.loops);
                    if (rl > 0) {
                        DWORD w2 = 0;
                        WriteFile(hLog, rb, (DWORD)rl, &w2, nullptr);
                    }
                }
                g_recentMtx.unlock();
            }
            FlushFileBuffers(hLog);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void CountSkipReason(const char* err) {
        if (!err) { ++g_skOther; return; }
        if (strstr(err, "Zaten yeterli")) ++g_skTemps;
        else if (strstr(err, "retc")) ++g_skRetc;
        else if (strstr(err, "uygun output")) ++g_skNoOut;
        else if (strstr(err, "input seed")) ++g_skNoSeed;
        else ++g_skOther;
    }

    void MaybeLogSummary(uint32_t id) {
        if (g_summaryInterval > 0 && (id % g_summaryInterval == 0) && !g_deviceLost.load(std::memory_order_relaxed)) {
            LogMsg(true,
                "[OZET #%u] VS(%u/%u/%u) PS(%u/%u/%u) CS(%u/%u/%u) GS=%u HS=%u DS=%u | maxOldT=%u | Skip: temps=%u retc=%u noOut=%u noSeed=%u other=%u",
                id,
                g_vsPatched.load(), g_vsSkipped.load(), g_vsFallback.load(),
                g_psPatched.load(), g_psSkipped.load(), g_psFallback.load(),
                g_csPatched.load(), g_csSkipped.load(), g_csFallback.load(),
                g_gsSeen.load(), g_hsSeen.load(), g_dsSeen.load(),
                g_maxOldTemps.load(),
                g_skTemps.load(), g_skRetc.load(), g_skNoOut.load(), g_skNoSeed.load(), g_skOther.load());
        }
    }

    void LoadIniConfig() {
        char iniPath[MAX_PATH];
        sprintf_s(iniPath, "%s\\dxbc_cap.ini", g_dllDir);
        g_targetTemps = GetPrivateProfileIntA("Settings", "TargetTemps", 52, iniPath);
        g_minExtraTemps = GetPrivateProfileIntA("Settings", "MinExtraTemps", 24, iniPath);
        g_maxTotalTemps = GetPrivateProfileIntA("Settings", "MaxTotalTemps", 72, iniPath);
        g_summaryInterval = GetPrivateProfileIntA("Settings", "SummaryInterval", 100, iniPath);
        g_patchVS = GetPrivateProfileIntA("Settings", "PatchVS", 1, iniPath) != 0;
        g_patchPS = GetPrivateProfileIntA("Settings", "PatchPS", 1, iniPath) != 0;
        g_patchCS = GetPrivateProfileIntA("Settings", "PatchCS", 1, iniPath) != 0;
        g_enableLog = GetPrivateProfileIntA("Settings", "EnableLog", 1, iniPath) != 0;
        g_logSkips = GetPrivateProfileIntA("Settings", "LogSkips", 1, iniPath) != 0;

        if (g_targetTemps < 8) g_targetTemps = 8;
        if (g_targetTemps > 62) g_targetTemps = 62;
        if (g_minExtraTemps > 64) g_minExtraTemps = 64;
        if (g_maxTotalTemps < g_targetTemps) g_maxTotalTemps = g_targetTemps;
        if (g_maxTotalTemps > 512) g_maxTotalTemps = 512;
        if (g_summaryInterval == 0) g_summaryInterval = 100;
    }

    void InitRealD3D11() {
        std::call_once(g_initOnce, []() {
            LoadIniConfig();
            g_vehHandle = AddVectoredExceptionHandler(1, CrashLoggerVEH);
            char sysPath[MAX_PATH];
            GetSystemDirectoryA(sysPath, MAX_PATH);
            strcat_s(sysPath, "\\d3d11.dll");
            g_realD3D11 = LoadLibraryA(sysPath);
            char exeName[MAX_PATH] = { 0 };
            GetModuleFileNameA(nullptr, exeName, MAX_PATH);
            LogMsg(true, "Proxy yuklendi (%s). Real d3d11=%p | TargetTemps=%u MinExtra=%u MaxTotal=%u | VS=%d PS=%d CS=%d",
                exeName, g_realD3D11, g_targetTemps, g_minExtraTemps, g_maxTotalTemps,
                (int)g_patchVS, (int)g_patchPS, (int)g_patchCS);
            });
    }

    using PFN_CreateVS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
    using PFN_CreateGS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11GeometryShader**);
    using PFN_CreatePS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
    using PFN_CreateHS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11HullShader**);
    using PFN_CreateDS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11DomainShader**);
    using PFN_CreateCS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**);

    struct VtblHookEntry {
        void** vtbl;
        PFN_CreateVS origVS;
        PFN_CreateGS origGS;
        PFN_CreatePS origPS;
        PFN_CreateHS origHS;
        PFN_CreateDS origDS;
        PFN_CreateCS origCS;
    };

    constexpr size_t kMaxVtblHooks = 32;
    VtblHookEntry g_vtblHooks[kMaxVtblHooks] = {};
    std::atomic<size_t> g_vtblHookCount{ 0 };

    const VtblHookEntry* LookupVtbl(ID3D11Device* dev) {
        if (!dev) return nullptr;
        void** vtbl = *(void***)dev;
        size_t n = g_vtblHookCount.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i) {
            if (g_vtblHooks[i].vtbl == vtbl) return &g_vtblHooks[i];
        }
        return (n > 0) ? &g_vtblHooks[0] : nullptr;
    }

    __declspec(noinline) bool SafePatchCall(const void* src, size_t len, std::vector<uint8_t>* out,
        uint32_t temps, uint32_t minExtra, uint32_t maxTotal,
        DxbcPatcher::PatchInfo* info, const char** err, DWORD* outExc) {
        __try {
            return DxbcPatcher::PatchDxbcForOccupancy(src, len, *out, temps, err, false, minExtra, maxTotal, info);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            *outExc = GetExceptionCode();
            return false;
        }
    }

    __declspec(noinline) HRESULT SafeCreateVS(PFN_CreateVS fn, ID3D11Device* dev, const void* bc, SIZE_T sz,
        ID3D11ClassLinkage* lnk, ID3D11VertexShader** out, DWORD* outExc) {
        __try { return fn(dev, bc, sz, lnk, out); }
        __except (EXCEPTION_EXECUTE_HANDLER) { *outExc = GetExceptionCode(); return E_FAIL; }
    }

    __declspec(noinline) HRESULT SafeCreatePS(PFN_CreatePS fn, ID3D11Device* dev, const void* bc, SIZE_T sz,
        ID3D11ClassLinkage* lnk, ID3D11PixelShader** out, DWORD* outExc) {
        __try { return fn(dev, bc, sz, lnk, out); }
        __except (EXCEPTION_EXECUTE_HANDLER) { *outExc = GetExceptionCode(); return E_FAIL; }
    }

    __declspec(noinline) HRESULT SafeCreateCS(PFN_CreateCS fn, ID3D11Device* dev, const void* bc, SIZE_T sz,
        ID3D11ClassLinkage* lnk, ID3D11ComputeShader** out, DWORD* outExc) {
        __try { return fn(dev, bc, sz, lnk, out); }
        __except (EXCEPTION_EXECUTE_HANDLER) { *outExc = GetExceptionCode(); return E_FAIL; }
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateVertexShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11VertexShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreateVS origFn = ent ? ent->origVS : nullptr;
        if (!origFn) return E_FAIL;
        if (g_deviceLost.load(std::memory_order_relaxed)) {
            return origFn(dev, pBytecode, len, pLink, ppShader);
        }

        uint32_t id = ++g_seq;
        if (g_patchVS && pBytecode && len >= 36) {
            std::vector<uint8_t> patched;
            DxbcPatcher::PatchInfo info{};
            const char* err = nullptr;
            DWORD exc = 0;
            if (SafePatchCall(pBytecode, len, &patched, g_targetTemps, g_minExtraTemps, g_maxTotalTemps, &info, &err, &exc)) {
                UpdateMaxOldTemps(info.oldTemps);
                DWORD exc2 = 0;
                HRESULT hr = SafeCreateVS(origFn, dev, patched.data(), patched.size(), pLink, ppShader, &exc2);
                if (SUCCEEDED(hr)) {
                    ++g_vsPatched;
                    RecordRecent(id, "VS", "OK", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                        info.captureCount, info.loopCount, (uint32_t)hr);
                    MaybeLogSummary(id);
                    return hr;
                }
                ++g_vsFallback;
                RecordRecent(id, "VS", "FAIL", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                    info.captureCount, info.loopCount, (uint32_t)hr);
                HandleDeviceError(dev, id, "VS", hr);
                if (!g_deviceLost.load(std::memory_order_relaxed)) {
                    LogMsg(true, "#%u VS Create FAILED (hr=0x%08X, exc=0x%08X, oldT=%u->%u)",
                        id, (unsigned)hr, (unsigned)exc2, info.oldTemps, info.newTemps);
                }
            }
            else {
                UpdateMaxOldTemps(info.oldTemps);
                ++g_vsSkipped;
                CountSkipReason(err);
                RecordRecent(id, "VS", "SKIP", info.oldTemps, 0, (uint32_t)len, 0, 0, 0, exc);
                if (g_logSkips || exc) {
                    LogMsg(true, "[SKIP #%u] VS oldT=%u len=%zu exc=0x%08X: %s",
                        id, info.oldTemps, (size_t)len, (unsigned)exc, err ? err : "?");
                }
            }
        }
        MaybeLogSummary(id);
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreatePixelShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11PixelShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreatePS origFn = ent ? ent->origPS : nullptr;
        if (!origFn) return E_FAIL;
        if (g_deviceLost.load(std::memory_order_relaxed)) {
            return origFn(dev, pBytecode, len, pLink, ppShader);
        }

        uint32_t id = ++g_seq;
        if (g_patchPS && pBytecode && len >= 36) {
            std::vector<uint8_t> patched;
            DxbcPatcher::PatchInfo info{};
            const char* err = nullptr;
            DWORD exc = 0;
            if (SafePatchCall(pBytecode, len, &patched, g_targetTemps, g_minExtraTemps, g_maxTotalTemps, &info, &err, &exc)) {
                UpdateMaxOldTemps(info.oldTemps);
                DWORD exc2 = 0;
                HRESULT hr = SafeCreatePS(origFn, dev, patched.data(), patched.size(), pLink, ppShader, &exc2);
                if (SUCCEEDED(hr)) {
                    ++g_psPatched;
                    RecordRecent(id, "PS", "OK", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                        info.captureCount, info.loopCount, (uint32_t)hr);
                    if (!info.hasOut) {
                        LogMsg(true, "#%u PS Ozel-Out OK (oldT=%u->%u, uav=%d, depth=%d, disc=%d)",
                            id, info.oldTemps, info.newTemps, (int)info.hasUav, (int)info.hasDepthOut, (int)info.hasDiscard);
                    }
                    MaybeLogSummary(id);
                    return hr;
                }
                ++g_psFallback;
                RecordRecent(id, "PS", "FAIL", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                    info.captureCount, info.loopCount, (uint32_t)hr);
                HandleDeviceError(dev, id, "PS", hr);
                if (!g_deviceLost.load(std::memory_order_relaxed)) {
                    LogMsg(true, "#%u PS Create FAILED (hr=0x%08X, exc=0x%08X, oldT=%u->%u, out=%d uav=%d depth=%d disc=%d)",
                        id, (unsigned)hr, (unsigned)exc2, info.oldTemps, info.newTemps,
                        (int)info.hasOut, (int)info.hasUav, (int)info.hasDepthOut, (int)info.hasDiscard);
                }
            }
            else {
                UpdateMaxOldTemps(info.oldTemps);
                ++g_psSkipped;
                CountSkipReason(err);
                RecordRecent(id, "PS", "SKIP", info.oldTemps, 0, (uint32_t)len, 0, 0, 0, exc);
                if (g_logSkips || exc) {
                    char dclInfo[256] = { 0 };
                    if (err && strstr(err, "input seed")) FormatDxbcDcls(pBytecode, (size_t)len, dclInfo, sizeof(dclInfo));
                    LogMsg(true, "[SKIP #%u] PS oldT=%u len=%zu uav=%d depth=%d disc=%d extOut=%d exc=0x%08X: %s %s",
                        id, info.oldTemps, (size_t)len,
                        (int)info.hasUav, (int)info.hasDepthOut, (int)info.hasDiscard, (int)info.hasExtOut,
                        (unsigned)exc, err ? err : "?", dclInfo);
                }
            }
        }
        MaybeLogSummary(id);
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateComputeShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11ComputeShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreateCS origFn = ent ? ent->origCS : nullptr;
        if (!origFn) return E_FAIL;
        if (g_deviceLost.load(std::memory_order_relaxed)) {
            return origFn(dev, pBytecode, len, pLink, ppShader);
        }

        uint32_t id = ++g_seq;
        if (g_patchCS && pBytecode && len >= 36) {
            std::vector<uint8_t> patched;
            DxbcPatcher::PatchInfo info{};
            const char* err = nullptr;
            DWORD exc = 0;
            if (SafePatchCall(pBytecode, len, &patched, g_targetTemps, g_minExtraTemps, g_maxTotalTemps, &info, &err, &exc)) {
                UpdateMaxOldTemps(info.oldTemps);
                DWORD exc2 = 0;
                HRESULT hr = SafeCreateCS(origFn, dev, patched.data(), patched.size(), pLink, ppShader, &exc2);
                if (SUCCEEDED(hr)) {
                    uint32_t c = ++g_csPatched;
                    RecordRecent(id, "CS", "OK", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                        info.captureCount, info.loopCount, (uint32_t)hr);
                    LogMsg(true, "#%u CS OK (toplam=%u, oldT=%u->%u, origLen=%zu, newLen=%zu)",
                        id, c, info.oldTemps, info.newTemps, (size_t)len, patched.size());
                    MaybeLogSummary(id);
                    return hr;
                }
                ++g_csFallback;
                RecordRecent(id, "CS", "FAIL", info.oldTemps, info.newTemps, (uint32_t)len, (uint32_t)patched.size(),
                    info.captureCount, info.loopCount, (uint32_t)hr);
                HandleDeviceError(dev, id, "CS", hr);
                if (!g_deviceLost.load(std::memory_order_relaxed)) {
                    LogMsg(true, "#%u CS Create FAILED (hr=0x%08X, exc=0x%08X, oldT=%u->%u)",
                        id, (unsigned)hr, (unsigned)exc2, info.oldTemps, info.newTemps);
                }
            }
            else {
                UpdateMaxOldTemps(info.oldTemps);
                uint32_t sk = ++g_csSkipped;
                CountSkipReason(err);
                RecordRecent(id, "CS", "SKIP", info.oldTemps, 0, (uint32_t)len, 0, 0, 0, exc);
                LogMsg(true, "[SKIP #%u] CS (sk=%u, oldT=%u, len=%zu, exc=0x%08X): %s",
                    id, sk, info.oldTemps, (size_t)len, (unsigned)exc, err ? err : "?");
            }
        }
        MaybeLogSummary(id);
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateGeometryShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11GeometryShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreateGS origFn = ent ? ent->origGS : nullptr;
        if (!origFn) return E_FAIL;
        uint32_t c = ++g_gsSeen;
        uint32_t gsOldT = PeekDxbcTemps(pBytecode, (size_t)len);
        RecordRecent(c, "GS", "PASS", gsOldT, gsOldT, (uint32_t)len, (uint32_t)len, 0, 0, 0);
        if (!g_deviceLost.load(std::memory_order_relaxed) && (c <= 20 || (c % 50 == 0))) {
            LogMsg(true, "[PASS] GS #%u len=%zu oldT=%u", c, (size_t)len, gsOldT);
        }
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateHullShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11HullShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreateHS origFn = ent ? ent->origHS : nullptr;
        if (!origFn) return E_FAIL;
        uint32_t c = ++g_hsSeen;
        if (!g_deviceLost.load(std::memory_order_relaxed) && (c <= 10 || (c % 50 == 0)))
            LogMsg(true, "[PASS] HS #%u len=%zu", c, (size_t)len);
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateDomainShader(
        ID3D11Device* dev, const void* pBytecode, SIZE_T len,
        ID3D11ClassLinkage* pLink, ID3D11DomainShader** ppShader) {
        const VtblHookEntry* ent = LookupVtbl(dev);
        PFN_CreateDS origFn = ent ? ent->origDS : nullptr;
        if (!origFn) return E_FAIL;
        uint32_t c = ++g_dsSeen;
        if (!g_deviceLost.load(std::memory_order_relaxed) && (c <= 10 || (c % 50 == 0)))
            LogMsg(true, "[PASS] DS #%u len=%zu", c, (size_t)len);
        return origFn(dev, pBytecode, len, pLink, ppShader);
    }

    void HookDevice(ID3D11Device* dev) {
        if (!dev) return;
        std::lock_guard<std::mutex> lock(g_hookMtx);
        void** vtbl = *(void***)dev;
        size_t n = g_vtblHookCount.load(std::memory_order_relaxed);
        for (size_t i = 0; i < n; ++i) {
            if (g_vtblHooks[i].vtbl == vtbl) return;
        }
        if (n >= kMaxVtblHooks) {
            LogMsg(true, "UYARI: kMaxVtblHooks asildi, vtbl=%p kancalanamadi", vtbl);
            return;
        }
        if (vtbl[12] == (void*)&Hook_CreateVertexShader) return;

        DWORD oldProt = 0;
        if (VirtualProtect(&vtbl[12], sizeof(void*) * 8, PAGE_READWRITE, &oldProt)) {
            g_vtblHooks[n].vtbl = vtbl;
            g_vtblHooks[n].origVS = (PFN_CreateVS)vtbl[12];
            g_vtblHooks[n].origGS = (PFN_CreateGS)vtbl[13];
            g_vtblHooks[n].origPS = (PFN_CreatePS)vtbl[15];
            g_vtblHooks[n].origHS = (PFN_CreateHS)vtbl[16];
            g_vtblHooks[n].origDS = (PFN_CreateDS)vtbl[17];
            g_vtblHooks[n].origCS = (PFN_CreateCS)vtbl[18];
            g_vtblHookCount.store(n + 1, std::memory_order_release);

            vtbl[12] = (void*)&Hook_CreateVertexShader;
            vtbl[13] = (void*)&Hook_CreateGeometryShader;
            vtbl[15] = (void*)&Hook_CreatePixelShader;
            vtbl[16] = (void*)&Hook_CreateHullShader;
            vtbl[17] = (void*)&Hook_CreateDomainShader;
            vtbl[18] = (void*)&Hook_CreateComputeShader;

            VirtualProtect(&vtbl[12], sizeof(void*) * 8, oldProt, &oldProt);
            LogMsg(true, "ID3D11Device vtable kancalandi! vtbl=%p (slot=%zu)", vtbl, n);
        }
    }

} // namespace

#define FWD_0_TO_4(name) \
    uint64_t WINAPI name(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) { \
        InitRealD3D11(); \
        using Fn = uint64_t(WINAPI*)(uint64_t,uint64_t,uint64_t,uint64_t); \
        static std::atomic<Fn> s_fn{ nullptr }; \
        static std::atomic<bool> logged{ false }; \
        Fn fn = s_fn.load(std::memory_order_acquire); \
        if (!fn && g_realD3D11) { \
            fn = (Fn)GetProcAddress(g_realD3D11, #name); \
            s_fn.store(fn, std::memory_order_release); \
        } \
        if (!logged.exchange(true)) LogMsg(true, "[FWD] %s -> %p", #name, fn); \
        return fn ? fn(a1, a2, a3, a4) : 0; \
    }

extern "C" {

    HRESULT WINAPI D3D11CreateDevice(
        IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
        const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
        ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel, ID3D11DeviceContext** ppImmediateContext) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        auto fn = (decltype(&D3D11CreateDevice))GetProcAddress(g_realD3D11, "D3D11CreateDevice");
        if (!fn) return E_FAIL;
        HRESULT hr = fn(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
            ppDevice, pFeatureLevel, ppImmediateContext);
        if (SUCCEEDED(hr) && ppDevice && *ppDevice) HookDevice(*ppDevice);
        return hr;
    }

    HRESULT WINAPI D3D11CreateDeviceAndSwapChain(
        IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
        const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
        const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc, IDXGISwapChain** ppSwapChain,
        ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel, ID3D11DeviceContext** ppImmediateContext) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        auto fn = (decltype(&D3D11CreateDeviceAndSwapChain))GetProcAddress(g_realD3D11, "D3D11CreateDeviceAndSwapChain");
        if (!fn) return E_FAIL;
        HRESULT hr = fn(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
            pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
        if (SUCCEEDED(hr) && ppDevice && *ppDevice) HookDevice(*ppDevice);
        return hr;
    }

    HRESULT WINAPI D3D11CoreCreateDevice(void* a, void* b, void* c, void* d, void* e, void* f, void* g, void* h, void* i, void* j) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        using Fn = HRESULT(WINAPI*)(void*, void*, void*, void*, void*, void*, void*, void*, void*, void*);
        auto fn = (Fn)GetProcAddress(g_realD3D11, "D3D11CoreCreateDevice");
        return fn ? fn(a, b, c, d, e, f, g, h, i, j) : E_FAIL;
    }

    HRESULT WINAPI D3D11CoreCreateLayeredDevice(void* a, DWORD b, void* c, REFIID d, void** e) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        using Fn = HRESULT(WINAPI*)(void*, DWORD, void*, REFIID, void**);
        auto fn = (Fn)GetProcAddress(g_realD3D11, "D3D11CoreCreateLayeredDevice");
        return fn ? fn(a, b, c, d, e) : E_FAIL;
    }

    HRESULT WINAPI D3D11On12CreateDevice(void* a, UINT b, void* c, UINT d, void* e, UINT f, UINT g, ID3D11Device** h, ID3D11DeviceContext** i, void* j) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        using Fn = HRESULT(WINAPI*)(void*, UINT, void*, UINT, void*, UINT, UINT, ID3D11Device**, ID3D11DeviceContext**, void*);
        auto fn = (Fn)GetProcAddress(g_realD3D11, "D3D11On12CreateDevice");
        return fn ? fn(a, b, c, d, e, f, g, h, i, j) : E_FAIL;
    }

    HRESULT WINAPI D3D11CreateDeviceForD3D12(void* a, UINT b, void* c, UINT d, void* e, UINT f, UINT g, void* h, void* i, void* j, void* k) {
        InitRealD3D11();
        if (!g_realD3D11) return E_FAIL;
        using Fn = HRESULT(WINAPI*)(void*, UINT, void*, UINT, void*, UINT, UINT, void*, void*, void*, void*);
        auto fn = (Fn)GetProcAddress(g_realD3D11, "D3D11CreateDeviceForD3D12");
        return fn ? fn(a, b, c, d, e, f, g, h, i, j, k) : E_FAIL;
    }

    FWD_0_TO_4(CreateDirect3D11DeviceFromDXGIDevice)
        FWD_0_TO_4(CreateDirect3D11SurfaceFromDXGISurface)
        FWD_0_TO_4(D3D11CoreGetLayeredDeviceSize)
        FWD_0_TO_4(D3D11CoreRegisterLayers)
        FWD_0_TO_4(D3DPerformance_BeginEvent)
        FWD_0_TO_4(D3DPerformance_EndEvent)
        FWD_0_TO_4(D3DPerformance_GetStatus)
        FWD_0_TO_4(D3DPerformance_SetMarker)
        FWD_0_TO_4(EnableFeatureLevelUpgrade)
        FWD_0_TO_4(OpenAdapter10)
        FWD_0_TO_4(OpenAdapter10_2)

        FWD_0_TO_4(D3DKMTCloseAdapter)
        FWD_0_TO_4(D3DKMTCreateAllocation)
        FWD_0_TO_4(D3DKMTCreateContext)
        FWD_0_TO_4(D3DKMTCreateDevice)
        FWD_0_TO_4(D3DKMTCreateSynchronizationObject)
        FWD_0_TO_4(D3DKMTDestroyAllocation)
        FWD_0_TO_4(D3DKMTDestroyContext)
        FWD_0_TO_4(D3DKMTDestroyDevice)
        FWD_0_TO_4(D3DKMTDestroySynchronizationObject)
        FWD_0_TO_4(D3DKMTEscape)
        FWD_0_TO_4(D3DKMTGetContextSchedulingPriority)
        FWD_0_TO_4(D3DKMTGetDeviceState)
        FWD_0_TO_4(D3DKMTGetDisplayModeList)
        FWD_0_TO_4(D3DKMTGetMultisampleMethodList)
        FWD_0_TO_4(D3DKMTGetRuntimeData)
        FWD_0_TO_4(D3DKMTGetSharedPrimaryHandle)
        FWD_0_TO_4(D3DKMTLock)
        FWD_0_TO_4(D3DKMTOpenAdapterFromHdc)
        FWD_0_TO_4(D3DKMTOpenResource)
        FWD_0_TO_4(D3DKMTPresent)
        FWD_0_TO_4(D3DKMTQueryAdapterInfo)
        FWD_0_TO_4(D3DKMTQueryAllocationResidency)
        FWD_0_TO_4(D3DKMTQueryResourceInfo)
        FWD_0_TO_4(D3DKMTRender)
        FWD_0_TO_4(D3DKMTSetAllocationPriority)
        FWD_0_TO_4(D3DKMTSetContextSchedulingPriority)
        FWD_0_TO_4(D3DKMTSetDisplayMode)
        FWD_0_TO_4(D3DKMTSetDisplayPrivateDriverFormat)
        FWD_0_TO_4(D3DKMTSetGammaRamp)
        FWD_0_TO_4(D3DKMTSetVidPnSourceOwner)
        FWD_0_TO_4(D3DKMTSignalSynchronizationObject)
        FWD_0_TO_4(D3DKMTUnlock)
        FWD_0_TO_4(D3DKMTWaitForSynchronizationObject)
        FWD_0_TO_4(D3DKMTWaitForVerticalBlankEvent)

} // extern "C"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        GetModuleFileNameA(hModule, g_dllDir, MAX_PATH);
        char* slash = strrchr(g_dllDir, '\\');
        if (slash) *slash = '\0';
    }
    else if (reason == DLL_PROCESS_DETACH) {
        if (g_vehHandle) {
            RemoveVectoredExceptionHandler(g_vehHandle);
            g_vehHandle = nullptr;
        }
        if (lpReserved == nullptr) {
            LogMsg(true, "Kapaniyor. Ozeti -> VS:%u/%u/%u | PS:%u/%u/%u | CS:%u/%u/%u | GS:%u HS:%u DS:%u",
                g_vsPatched.load(), g_vsSkipped.load(), g_vsFallback.load(),
                g_psPatched.load(), g_psSkipped.load(), g_psFallback.load(),
                g_csPatched.load(), g_csSkipped.load(), g_csFallback.load(),
                g_gsSeen.load(), g_hsSeen.load(), g_dsSeen.load());
        }
        else if (g_enableLog && g_logFile != INVALID_HANDLE_VALUE && g_logMtx.try_lock()) {
            char buf[320];
            int len = sprintf_s(buf, "[EXIT] Ozeti -> VS:%u/%u/%u | PS:%u/%u/%u | CS:%u/%u/%u | GS:%u HS:%u DS:%u\r\n",
                g_vsPatched.load(), g_vsSkipped.load(), g_vsFallback.load(),
                g_psPatched.load(), g_psSkipped.load(), g_psFallback.load(),
                g_csPatched.load(), g_csSkipped.load(), g_csFallback.load(),
                g_gsSeen.load(), g_hsSeen.load(), g_dsSeen.load());
            if (len > 0) {
                DWORD w = 0;
                WriteFile(g_logFile, buf, (DWORD)len, &w, nullptr);
                FlushFileBuffers(g_logFile);
            }
            g_logMtx.unlock();
        }
        if (g_logFile != INVALID_HANDLE_VALUE) {
            CloseHandle(g_logFile);
            g_logFile = INVALID_HANDLE_VALUE;
        }
    }
    return TRUE;
>>>>>>> ff2a906 (test)
}