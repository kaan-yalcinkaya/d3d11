#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <iostream>
#include <vector>
#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <cstdio>
#include <cstdint>
#include <cstdarg>
#include "DxbcPatcher.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")

extern "C" {
    __declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
}

using Microsoft::WRL::ComPtr;

class BlackboxLogger {
public:
    bool Init(const char* prefix, const SYSTEMTIME& st, bool printToConsole) {
        printToConsole_ = printToConsole;
        char fname[128];
        sprintf_s(fname, "%s_%04d%02d%02d_%02d%02d%02d.log",
            prefix, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        filename_ = fname;

        hFile_ = CreateFileA(fname, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        return hFile_ != INVALID_HANDLE_VALUE;
    }

    ~BlackboxLogger() {
        if (hFile_ != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(hFile_);
            CloseHandle(hFile_);
        }
    }

    void Log(const char* fmt, ...) {
        std::lock_guard<std::mutex> lock(mtx_);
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

        if (printToConsole_) printf("%s", line);

        if (hFile_ != INVALID_HANDLE_VALUE && len > 0) {
            DWORD written = 0;
            WriteFile(hFile_, line, (DWORD)len, &written, nullptr);
            FlushFileBuffers(hFile_);
        }
    }

    const std::string& GetFilename() const { return filename_; }

private:
    HANDLE hFile_ = INVALID_HANDLE_VALUE;
    std::mutex mtx_;
    std::string filename_;
    bool printToConsole_ = true;
};

static BlackboxLogger g_log;
static BlackboxLogger g_telLog;
static std::atomic<bool> g_telemetryRunning{ false };

static std::string TrimStr(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

void TelemetryWorker() {
    while (g_telemetryRunning.load()) {
        FILE* pipe = _popen(
            "nvidia-smi --query-gpu=clocks.gr,clocks.mem,power.draw,temperature.gpu,utilization.gpu,pstate "
            "--format=csv,noheader,nounits 2>nul", "r");
        if (pipe) {
            char buf[256] = { 0 };
            if (fgets(buf, sizeof(buf), pipe)) {
                std::string raw = TrimStr(buf);
                if (!raw.empty()) {
                    g_telLog.Log("GrMHz,MemMHz,Watt,TempC,GPU%%,PState = %s", raw.c_str());

                    std::vector<std::string> cols;
                    size_t start = 0;
                    while (true) {
                        size_t comma = raw.find(',', start);
                        if (comma == std::string::npos) {
                            cols.push_back(TrimStr(raw.substr(start)));
                            break;
                        }
                        cols.push_back(TrimStr(raw.substr(start, comma - start)));
                        start = comma + 1;
                    }
                    if (cols.size() >= 6) {
                        char title[256];
                        sprintf_s(title,
                            "GPU Probe | Core: %s MHz | Mem: %s MHz | %s W | %s C | Load: %s%% | %s",
                            cols[0].c_str(), cols[1].c_str(), cols[2].c_str(),
                            cols[3].c_str(), cols[4].c_str(), cols[5].c_str());
                        SetConsoleTitleA(title);
                    }
                }
            }
            _pclose(pipe);
        }
        for (int i = 0; i < 12 && g_telemetryRunning.load(); ++i) Sleep(100);
    }
}

double GetTimeMs() {
    static LARGE_INTEGER freq = []() {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f;
        }();
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    return (double)now.QuadPart * 1000.0 / (double)freq.QuadPart;
}

bool CompileShader(const char* src, const char* entry, const char* target,
    ComPtr<ID3DBlob>& blobOut, const D3D_SHADER_MACRO* defines = nullptr) {
    ComPtr<ID3DBlob> err;
    HRESULT hr = D3DCompile(src, strlen(src), nullptr, defines, nullptr,
        entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blobOut, &err);
    if (FAILED(hr)) {
        if (err) g_log.Log("SHADER HATA: %s", (const char*)err->GetBufferPointer());
        else g_log.Log("SHADER HATA: HRESULT=0x%08X", (unsigned)hr);
        return false;
    }
    return true;
}

bool CreateConstantBuffer(ID3D11Device* dev, UINT byteSize, ComPtr<ID3D11Buffer>& bufOut) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = (byteSize + 15) & ~15;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &bufOut));
}

template<typename T>
void UpdateConstantBuffer(ID3D11DeviceContext* ctx, ID3D11Buffer* buf, const T& data) {
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (SUCCEEDED(ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        memcpy(mapped.pData, &data, sizeof(T));
        ctx->Unmap(buf, 0);
    }
}

bool WaitForGPU(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Query* q, const char* tag) {
    ctx->End(q);
    ctx->Flush();
    double t0 = GetTimeMs();
    while (true) {
        HRESULT hr = ctx->GetData(q, nullptr, 0, 0);
        if (hr == S_OK) return true;
        if (FAILED(hr)) {
            HRESULT reason = dev->GetDeviceRemovedReason();
            g_log.Log("!!! GPU HATA [%s] GetData=0x%08X DeviceRemovedReason=0x%08X !!!",
                tag, (unsigned)hr, (unsigned)reason);
            return false;
        }
        if (GetTimeMs() - t0 > 4000.0) {
            HRESULT reason = dev->GetDeviceRemovedReason();
            g_log.Log("!!! GPU ZAMAN ASIMI (>4s) [%s] DeviceRemovedReason=0x%08X !!!",
                tag, (unsigned)reason);
            return false;
        }
        Sleep(0);
    }
}

static const char* kComputeAluHLSL = R"(
RWStructuredBuffer<uint> outBuf : register(u0);
cbuffer Params : register(b0) { uint iterations; uint seed; uint pad0; uint pad1; };
[numthreads(256, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    float x = (float)(tid.x + seed) * 0.000123f + 1.1f;
    float y = 1.73205f;
    for (uint i = 0; i < iterations; ++i) {
        x = mad(x, 1.0000013f, sin(y));
        y = mad(x, 0.9999987f, cos(x));
    }
    outBuf[tid.x] = asuint(x + y);
}
)";

static const char* kComputeVramHLSL = R"(
RWStructuredBuffer<uint4> buf : register(u0);
RWStructuredBuffer<uint> errBuf : register(u1);
cbuffer Params : register(b0) {
    uint count;
    uint seed;
    uint mode;
    uint stride;
    uint groupOffset;
    uint dummyZero;
    uint pad0;
    uint pad1;
};

#ifdef USE_SRV_CAP
StructuredBuffer<uint4> roBuf : register(t0);
#define DECL_Z(k) uint4 r##k = uint4(0u, 0u, 0u, 0u);
#define LOAD_SRV(k) r##k = roBuf[(tid_x + (k) * 13u) & 255u];
#endif

#ifdef USE_TGSM_CAP
groupshared uint g_pad[8192]; // 32 KB (D3D11 maks)
#endif

#define DECL_R(k) uint4 r##k = uint4(tid_x + (k)*17u, (tid_x ^ seed) + (k)*31u, (tid_x * 3u) + (k)*53u, ~(tid_x + (k)*71u));
#define MIX_R(k, v) r##k = (r##k ^ (v)) * 1664525u + 1013904223u;

#ifdef USE_REG_LIGHT
#define DECL_Z(k) uint4 r##k = uint4(0u, 0u, 0u, 0u);
#define LOAD_R(k) r##k = buf[(tid_x + (k) * 13u) & 32767u];
#endif

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint tid_x = gtid.x + (gid.x + groupOffset) * 256u;

#ifdef USE_TGSM_CAP
    if (dummyZero != 0u) {
        for (uint k = gtid.x; k < 8192u; k += 256u) {
            g_pad[k] = tid_x ^ k;
        }
        GroupMemoryBarrierWithGroupSync();
        if (tid_x == dummyZero) {
            InterlockedXor(errBuf[3], g_pad[(gtid.x + dummyZero) & 8191u]);
        }
    }
#endif

#ifdef USE_REG_CAP
    DECL_R(0)  DECL_R(1)  DECL_R(2)  DECL_R(3)  DECL_R(4)  DECL_R(5)  DECL_R(6)  DECL_R(7)
    DECL_R(8)  DECL_R(9)  DECL_R(10) DECL_R(11) DECL_R(12) DECL_R(13) DECL_R(14) DECL_R(15)
    DECL_R(16) DECL_R(17) DECL_R(18) DECL_R(19) DECL_R(20) DECL_R(21) DECL_R(22) DECL_R(23)
    DECL_R(24) DECL_R(25) DECL_R(26) DECL_R(27) DECL_R(28) DECL_R(29) DECL_R(30) DECL_R(31)
    DECL_R(32) DECL_R(33) DECL_R(34) DECL_R(35) DECL_R(36) DECL_R(37) DECL_R(38) DECL_R(39)
    DECL_R(40) DECL_R(41) DECL_R(42) DECL_R(43) DECL_R(44) DECL_R(45) DECL_R(46) DECL_R(47)
#endif

    #ifdef USE_REG_LIGHT
    DECL_Z(0)  DECL_Z(1)  DECL_Z(2)  DECL_Z(3)  DECL_Z(4)  DECL_Z(5)  DECL_Z(6)  DECL_Z(7)
    DECL_Z(8)  DECL_Z(9)  DECL_Z(10) DECL_Z(11) DECL_Z(12) DECL_Z(13) DECL_Z(14) DECL_Z(15)
    DECL_Z(16) DECL_Z(17) DECL_Z(18) DECL_Z(19) DECL_Z(20) DECL_Z(21) DECL_Z(22) DECL_Z(23)
    DECL_Z(24) DECL_Z(25) DECL_Z(26) DECL_Z(27) DECL_Z(28) DECL_Z(29) DECL_Z(30) DECL_Z(31)
    DECL_Z(32) DECL_Z(33) DECL_Z(34) DECL_Z(35) DECL_Z(36) DECL_Z(37) DECL_Z(38) DECL_Z(39)
    DECL_Z(40) DECL_Z(41) DECL_Z(42) DECL_Z(43) DECL_Z(44) DECL_Z(45) DECL_Z(46) DECL_Z(47)
    if (dummyZero != 0u) {
        LOAD_R(0)  LOAD_R(1)  LOAD_R(2)  LOAD_R(3)  LOAD_R(4)  LOAD_R(5)  LOAD_R(6)  LOAD_R(7)
        LOAD_R(8)  LOAD_R(9)  LOAD_R(10) LOAD_R(11) LOAD_R(12) LOAD_R(13) LOAD_R(14) LOAD_R(15)
        LOAD_R(16) LOAD_R(17) LOAD_R(18) LOAD_R(19) LOAD_R(20) LOAD_R(21) LOAD_R(22) LOAD_R(23)
        LOAD_R(24) LOAD_R(25) LOAD_R(26) LOAD_R(27) LOAD_R(28) LOAD_R(29) LOAD_R(30) LOAD_R(31)
        LOAD_R(32) LOAD_R(33) LOAD_R(34) LOAD_R(35) LOAD_R(36) LOAD_R(37) LOAD_R(38) LOAD_R(39)
        LOAD_R(40) LOAD_R(41) LOAD_R(42) LOAD_R(43) LOAD_R(44) LOAD_R(45) LOAD_R(46) LOAD_R(47)
    }
#endif    

#ifdef USE_SRV_CAP
    DECL_Z(0)  DECL_Z(1)  DECL_Z(2)  DECL_Z(3)  DECL_Z(4)  DECL_Z(5)  DECL_Z(6)  DECL_Z(7)
    DECL_Z(8)  DECL_Z(9)  DECL_Z(10) DECL_Z(11) DECL_Z(12) DECL_Z(13) DECL_Z(14) DECL_Z(15)
    DECL_Z(16) DECL_Z(17) DECL_Z(18) DECL_Z(19) DECL_Z(20) DECL_Z(21) DECL_Z(22) DECL_Z(23)
    DECL_Z(24) DECL_Z(25) DECL_Z(26) DECL_Z(27) DECL_Z(28) DECL_Z(29) DECL_Z(30) DECL_Z(31)
    DECL_Z(32) DECL_Z(33) DECL_Z(34) DECL_Z(35) DECL_Z(36) DECL_Z(37) DECL_Z(38) DECL_Z(39)
    DECL_Z(40) DECL_Z(41) DECL_Z(42) DECL_Z(43) DECL_Z(44) DECL_Z(45) DECL_Z(46) DECL_Z(47)
    uint srvCond = (roBuf[0].x == 0x7F79ABCDu && roBuf[0].y == 0x13572468u) ? 1u : 0u;
    if (srvCond != 0u) {
        LOAD_SRV(0)  LOAD_SRV(1)  LOAD_SRV(2)  LOAD_SRV(3)  LOAD_SRV(4)  LOAD_SRV(5)  LOAD_SRV(6)  LOAD_SRV(7)
        LOAD_SRV(8)  LOAD_SRV(9)  LOAD_SRV(10) LOAD_SRV(11) LOAD_SRV(12) LOAD_SRV(13) LOAD_SRV(14) LOAD_SRV(15)
        LOAD_SRV(16) LOAD_SRV(17) LOAD_SRV(18) LOAD_SRV(19) LOAD_SRV(20) LOAD_SRV(21) LOAD_SRV(22) LOAD_SRV(23)
        LOAD_SRV(24) LOAD_SRV(25) LOAD_SRV(26) LOAD_SRV(27) LOAD_SRV(28) LOAD_SRV(29) LOAD_SRV(30) LOAD_SRV(31)
        LOAD_SRV(32) LOAD_SRV(33) LOAD_SRV(34) LOAD_SRV(35) LOAD_SRV(36) LOAD_SRV(37) LOAD_SRV(38) LOAD_SRV(39)
        LOAD_SRV(40) LOAD_SRV(41) LOAD_SRV(42) LOAD_SRV(43) LOAD_SRV(44) LOAD_SRV(45) LOAD_SRV(46) LOAD_SRV(47)
    }
#endif

    for (uint i = tid_x; i < count; i += stride) {
        uint4 expected = uint4(i ^ seed, (i * 3u + 17u) ^ seed, ~(i ^ seed), (i * 7u) + seed);
#ifdef USE_REG_CAP
        MIX_R(0, expected)  MIX_R(1, expected)  MIX_R(2, expected)  MIX_R(3, expected)
        MIX_R(4, expected)  MIX_R(5, expected)  MIX_R(6, expected)  MIX_R(7, expected)
        MIX_R(8, expected)  MIX_R(9, expected)  MIX_R(10, expected) MIX_R(11, expected)
        MIX_R(12, expected) MIX_R(13, expected) MIX_R(14, expected) MIX_R(15, expected)
        MIX_R(16, expected) MIX_R(17, expected) MIX_R(18, expected) MIX_R(19, expected)
        MIX_R(20, expected) MIX_R(21, expected) MIX_R(22, expected) MIX_R(23, expected)
        MIX_R(24, expected) MIX_R(25, expected) MIX_R(26, expected) MIX_R(27, expected)
        MIX_R(28, expected) MIX_R(29, expected) MIX_R(30, expected) MIX_R(31, expected)
        MIX_R(32, expected) MIX_R(33, expected) MIX_R(34, expected) MIX_R(35, expected)
        MIX_R(36, expected) MIX_R(37, expected) MIX_R(38, expected) MIX_R(39, expected)
        MIX_R(40, expected) MIX_R(41, expected) MIX_R(42, expected) MIX_R(43, expected)
        MIX_R(44, expected) MIX_R(45, expected) MIX_R(46, expected) MIX_R(47, expected)
#endif
        if (mode == 0u) {
            buf[i] = expected;
        } else if (mode == 1u) {
            uint4 val = buf[i];
            if (any(val != expected)) { errBuf[0] = 1u; errBuf[1] = val.x; errBuf[2] = expected.x; }
            uint s2 = seed + 1u;
            buf[i] = uint4(i ^ s2, (i * 3u + 17u) ^ s2, ~(i ^ s2), (i * 7u) + s2);
        } else {
            uint4 val = buf[i];
            if (any(val != expected)) { errBuf[0] = 1u; errBuf[1] = val.x; errBuf[2] = expected.x; }
        }
    }

#if defined(USE_REG_CAP) || defined(USE_REG_LIGHT) || defined(USE_SRV_CAP)
    uint4 acc =
        r0 ^ r1 ^ r2 ^ r3 ^ r4 ^ r5 ^ r6 ^ r7 ^
        r8 ^ r9 ^ r10 ^ r11 ^ r12 ^ r13 ^ r14 ^ r15 ^
        r16 ^ r17 ^ r18 ^ r19 ^ r20 ^ r21 ^ r22 ^ r23 ^
        r24 ^ r25 ^ r26 ^ r27 ^ r28 ^ r29 ^ r30 ^ r31 ^
        r32 ^ r33 ^ r34 ^ r35 ^ r36 ^ r37 ^ r38 ^ r39 ^
        r40 ^ r41 ^ r42 ^ r43 ^ r44 ^ r45 ^ r46 ^ r47;
    if (dummyZero != 0u && tid_x == dummyZero) {
        InterlockedXor(errBuf[3], acc.x ^ acc.y ^ acc.z ^ acc.w);
    }
#ifdef USE_SRV_CAP
    if (srvCond != 0u && tid_x == 0u) {
        InterlockedXor(errBuf[3], acc.x ^ acc.y ^ acc.z ^ acc.w);
    }
#endif
#endif
}
)";

bool RunReadProbeStep(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Query* q,
    ID3D11ComputeShader* cs, ID3D11Buffer* cb, ID3D11UnorderedAccessView* errUav,
    ID3D11Buffer* errBuf, ID3D11Buffer* errStage,
    const char* label, UINT sizeBytes, UINT threadGroups, int durationSec, UINT maxGroupsPerDispatch) {
    const UINT elemCount = sizeBytes / 16u;
    const UINT stride = threadGroups * 256u;

    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeBytes; bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; bd.StructureByteStride = 16;
    ComPtr<ID3D11Buffer> buf;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &buf))) return false;

    D3D11_UNORDERED_ACCESS_VIEW_DESC uDesc = {};
    uDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; uDesc.Format = DXGI_FORMAT_UNKNOWN; uDesc.Buffer.NumElements = elemCount;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (FAILED(dev->CreateUnorderedAccessView(buf.Get(), &uDesc, &uav))) return false;

    UINT zero[4] = { 0, 0, 0, 0 };
    ctx->ClearUnorderedAccessViewUint(errUav, zero);
    ctx->CSSetShader(cs, nullptr, 0);
    ID3D11Buffer* cbs[] = { cb }; ctx->CSSetConstantBuffers(0, 1, cbs);
    ID3D11UnorderedAccessView* views[] = { uav.Get(), errUav };
    ctx->CSSetUnorderedAccessViews(0, 2, views, nullptr);

    D3D11_BUFFER_DESC rbd = {};
    rbd.ByteWidth = 256 * 16; rbd.Usage = D3D11_USAGE_DEFAULT;
    rbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    rbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; rbd.StructureByteStride = 16;
    ComPtr<ID3D11Buffer> roBuf;
    dev->CreateBuffer(&rbd, nullptr, &roBuf);

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    srvDesc.Format = DXGI_FORMAT_UNKNOWN;
    srvDesc.Buffer.NumElements = 256;
    ComPtr<ID3D11ShaderResourceView> roSrv;
    dev->CreateShaderResourceView(roBuf.Get(), &srvDesc, &roSrv);
    ID3D11ShaderResourceView* srvs[] = { roSrv.Get() };
    ctx->CSSetShaderResources(0, 1, srvs);

    struct VramParams {
        UINT count; UINT seed; UINT mode; UINT stride;
        UINT groupOffset; UINT dummyZero; UINT pad0; UINT pad1;
    };

    auto DispatchSliced = [&](UINT modeVal, bool waitBetweenSlices) -> bool {
        UINT chunkCap = (maxGroupsPerDispatch == 0u) ? threadGroups : maxGroupsPerDispatch;
        for (UINT off = 0; off < threadGroups; off += chunkCap) {
            UINT chunk = (threadGroups - off < chunkCap) ? (threadGroups - off) : chunkCap;
            VramParams p{ elemCount, 777u, modeVal, stride, off, 0u, 0u, 0u };
            UpdateConstantBuffer(ctx, cb, p);
            ctx->Dispatch(chunk, 1, 1);
            if (waitBetweenSlices) {
                if (!WaitForGPU(dev, ctx, q, label)) return false;
            }
        }
        return true;
        };

    g_log.Log("[%s] Basliyor (boyut=%u KB, gruplar=%u (%u thread), maxSlice=%u, %d sn)...",
        label, sizeBytes / 1024u, threadGroups, stride, maxGroupsPerDispatch, durationSec);

    if (!DispatchSliced(0u, maxGroupsPerDispatch != 0u)) return false;
    if (maxGroupsPerDispatch == 0u && !WaitForGPU(dev, ctx, q, label)) return false;

    double t0 = GetTimeMs();
    UINT pass = 0;
    int batchSize = (maxGroupsPerDispatch != 0u) ? 1 : ((sizeBytes <= 4u * 1024u * 1024u) ? 20 : 1);
    while (GetTimeMs() - t0 < durationSec * 1000.0) {
        for (int b = 0; b < batchSize; ++b) {
            if (!DispatchSliced(2u, maxGroupsPerDispatch != 0u)) return false;
            pass++;
        }
        if (maxGroupsPerDispatch == 0u && !WaitForGPU(dev, ctx, q, label)) return false;
    }

    ctx->CopyResource(errStage, errBuf);
    D3D11_MAPPED_SUBRESOURCE m = {};
    UINT f = 0, g = 0, e = 0;
    if (SUCCEEDED(ctx->Map(errStage, 0, D3D11_MAP_READ, 0, &m))) {
        UINT* ep = (UINT*)m.pData; f = ep[0]; g = ep[1]; e = ep[2];
        ctx->Unmap(errStage, 0);
    }
    g_log.Log("[%s] GECTI! (okuma_turu=%u, BIT_HATA=%u, got=0x%08X, exp=0x%08X)",
        label, pass, f, g, e);
    return true;
}

// modeFlag: 0=Normal, 1=RegCap, 2=TgsmCap, 3=SplitDispatch(16)
// modeFlag: 0=Normal, 1=RegCap, 2=TgsmCap, 3=SplitDispatch(16), 4=RegCapLight, 5=BinaryDxbcPatch
bool RunConcurrencyProbeMode(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Query* q, int modeFlag) {
    const char* modeName = (modeFlag == 1) ? "REG_CAP (~192+ Reg/Thread)"
        : (modeFlag == 2) ? "TGSM_CAP (32 KB SharedMem)"
        : (modeFlag == 3) ? "SPLIT_DISPATCH (Max 16 Grup/Dilim + Wait)"
        : (modeFlag == 4) ? "REG_CAP_LIGHT (Dongusuz ~192 Reg)"
        : (modeFlag == 5) ? "BINARY_DXBC_PATCH (54 Temp)"
        : (modeFlag == 6) ? "USE_SRV_CAP"
        : "NORMAL (STANDART)";
    g_log.Log("=== MODUL 3E [%s] ===", modeName);

    D3D_SHADER_MACRO regDef[] = { { "USE_REG_CAP", "1" },{ nullptr, nullptr } };
    D3D_SHADER_MACRO tgsmDef[] = { { "USE_TGSM_CAP", "1" },{ nullptr, nullptr } };
    D3D_SHADER_MACRO regLightDef[] = { { "USE_REG_LIGHT", "1" },{ nullptr, nullptr } };
    const D3D_SHADER_MACRO* defs = (modeFlag == 1) ? regDef
        : (modeFlag == 2) ? tgsmDef
        : (modeFlag == 4) ? regLightDef
        : nullptr;

    ComPtr<ID3DBlob> csBlob;
    if (!CompileShader(kComputeVramHLSL, "main", "cs_5_0", csBlob, defs)) return false;

    const void* shaderPtr = csBlob->GetBufferPointer();
    size_t shaderSize = csBlob->GetBufferSize();
    std::vector<uint8_t> patchedDxbc;

    if (modeFlag == 5 || modeFlag == 7) {
        bool psStyle = (modeFlag == 7);
        uint32_t tTemps = psStyle ? 48u : 56u;
        const char* pErr = nullptr;
        if (!DxbcPatcher::PatchDxbcForOccupancy(shaderPtr, shaderSize, patchedDxbc, tTemps, &pErr, psStyle)) {
            g_log.Log("DXBC PATCH HATA: %s", pErr ? pErr : "bilinmeyen");
            return false;
        }
        g_log.Log("DXBC BINARY YAMALANDI! (%zu -> %zu byte, %u temp, psStyle=%d)",
            shaderSize, patchedDxbc.size(), tTemps, (int)psStyle);
        shaderPtr = patchedDxbc.data();
        shaderSize = patchedDxbc.size();
    }

    ComPtr<ID3D11ComputeShader> cs;
    HRESULT hrCs = dev->CreateComputeShader(shaderPtr, shaderSize, nullptr, &cs);
    if (FAILED(hrCs)) {
        g_log.Log("CreateComputeShader HATA: 0x%08X", (unsigned)hrCs);
        return false;
    }

    D3D11_BUFFER_DESC ebd = {};
    ebd.ByteWidth = 16; ebd.Usage = D3D11_USAGE_DEFAULT; ebd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    ebd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; ebd.StructureByteStride = 4;
    ComPtr<ID3D11Buffer> errBuf; dev->CreateBuffer(&ebd, nullptr, &errBuf);

    D3D11_UNORDERED_ACCESS_VIEW_DESC euavDesc = {};
    euavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; euavDesc.Format = DXGI_FORMAT_UNKNOWN; euavDesc.Buffer.NumElements = 4;
    ComPtr<ID3D11UnorderedAccessView> errUav; dev->CreateUnorderedAccessView(errBuf.Get(), &euavDesc, &errUav);

    D3D11_BUFFER_DESC sbd = {};
    sbd.ByteWidth = 16; sbd.Usage = D3D11_USAGE_STAGING; sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> errStage; dev->CreateBuffer(&sbd, nullptr, &errStage);

    ComPtr<ID3D11Buffer> cb;
    CreateConstantBuffer(dev, 32, cb);

    UINT maxSlice = (modeFlag == 3) ? 16u : 0u;
    UINT groupSteps[] = { 4, 8, 16, 24, 32, 64, 128 };
    for (UINT g : groupSteps) {
        char lbl[64];
        sprintf_s(lbl, "L2_512KB_%uGrup", g);
        if (!RunReadProbeStep(dev, ctx, q, cs.Get(), cb.Get(), errUav.Get(), errBuf.Get(), errStage.Get(),
            lbl, 512u * 1024u, g, 3, maxSlice)) return false;
    }

    g_log.Log("=== MODUL 3E [%s] BASARIYLA TAMAMLANDI ===", modeName);
    return true;
}

int main() {
    SYSTEMTIME st; GetLocalTime(&st);
    if (!g_log.Init("gpu_probe", st, true) || !g_telLog.Init("gpu_telemetry", st, false)) return 1;

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), &factory))) return 1;

    ComPtr<IDXGIAdapter1> nvAdapter; DXGI_ADAPTER_DESC1 desc = {};
    for (UINT i = 0; ; ++i) {
        ComPtr<IDXGIAdapter1> ad;
        if (factory->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND) break;
        ad->GetDesc1(&desc);
        if (desc.VendorId == 0x10DE) { nvAdapter = ad; break; }
    }
    if (!nvAdapter) { g_log.Log("HATA: NVIDIA GPU bulunamadi!"); return 1; }

    char gpuName[256] = { 0 };
    WideCharToMultiByte(CP_ACP, 0, desc.Description, -1, gpuName, sizeof(gpuName), nullptr, nullptr);
    UINT vramMB = (UINT)(desc.DedicatedVideoMemory / (1024ULL * 1024ULL));
    g_log.Log("Secilen GPU: %s | Dedicated VRAM: %u MB", gpuName, vramMB);

    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx; D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDevice(nvAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx))) return 1;

    D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
    ComPtr<ID3D11Query> eventQuery;
    if (FAILED(dev->CreateQuery(&qd, &eventQuery))) return 1;

    g_telemetryRunning = true;
    std::thread telThread(TelemetryWorker);

    while (true) {
        printf("\n================ GPU DERIN TESHIS ================\n");
        printf("9) Modul 3E: Standart\n");
        printf("a) Deney A: Register Occupancy Limiti (Tum Shader Tiplerine Uygulanabilir)\n");
        printf("b) Deney B: 32 KB TGSM Occupancy Limiti (Sadece Compute)\n");
        printf("c) Deney C: Bolunmus Dispatch (16 Grup + WaitForGPU)\n");
        printf("d) Deney D: REG_CAP_LIGHT (Dongusuz / Sifir ALU Yuku)\n");
        printf("e) Deney E: Binary DXBC Yamali Standart Shader (Oyun Yontemi Testi)\n");
        printf("f) Deney F: Salt-Okunur SRV (t0) Register Kilidi\n");
        printf("g) Deney G: PS Yontemi (ENDLOOP + 62 Temp, UAV Load Yok)\n");

        printf("q) Cikis\n");
        printf("Seciminiz: ");
        char ch = 0; std::cin >> ch;
        if (ch == 'q' || ch == 'Q') break;
        if (ch == '9') RunConcurrencyProbeMode(dev.Get(), ctx.Get(), eventQuery.Get(), 0);
        if (ch == 'a' || ch == 'A') RunConcurrencyProbeMode(dev.Get(), ctx.Get(), eventQuery.Get(), 1);
        if (ch == 'b' || ch == 'B') RunConcurrencyProbeMode(dev.Get(), ctx.Get(), eventQuery.Get(), 2);
        if (ch == 'c' || ch == 'C') RunConcurrencyProbeMode(dev.Get(), ctx.Get(), eventQuery.Get(), 3);
        if (ch == 'd' || ch == 'D') RunConcurrencyProbeMode(dev.Get(), ctx.Get(), eventQuery.Get(), 4);
        if (ch == 'e' || ch == 'E') RunConcurrencyProbeMode(dev.Get(), ctx.Get(), eventQuery.Get(), 5);
        if (ch == 'f' || ch == 'F') RunConcurrencyProbeMode(dev.Get(), ctx.Get(), eventQuery.Get(), 6);
        if (ch == 'g' || ch == 'G') RunConcurrencyProbeMode(dev.Get(), ctx.Get(), eventQuery.Get(), 7);
    }

    g_telemetryRunning = false;
    if (telThread.joinable()) telThread.join();
    return 0;
}