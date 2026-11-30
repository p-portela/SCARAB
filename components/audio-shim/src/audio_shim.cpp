// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// ===========================================================================
//  audio_shim -- chad.dll, xapu.dll and AcpHal.dll, as the title loads them
// ===========================================================================
// These three are the console's audio silicon:
//
//   chad.dll    the XDSP audio DSP (declared in mf_x/xdspaudio.h)
//   xapu.dll    the XAPU audio processing unit (mf_x/xapu.h)
//   AcpHal.dll  the ACP/SHAPE/XMA hardware HAL (acphal.h)
//
// A PC has no SHAPE unit, no XMA decoder and no XDSP coprocessor, so none of
// these can be translated to hardware. They are not unimplementable, though: the
// GDK ships the headers and a sibling GPL-3.0 project implements the same objects
// in software (docs/reference-coverage.md).
//
// WHAT IS REAL (chad / XDSP)
//   The whole session and stream lifecycle, against the header's own contract:
//   connect with a registered memory block, activate a stream inside the
//   documented limits (process type, block size, channel count, impulse
//   response), submit commands with the sequence numbers and status block the
//   caller polls, deactivate, disconnect. Buffer validation is exact and is the
//   part a title notices: input/output must lie inside the memory registered at
//   connect and be 16-byte aligned, and a command that breaks that is refused
//   with E_INVALIDARG instead of being processed. Handles are checked against a
//   registry, so a stale or invented one is refused instead of dereferenced.
//
// WHAT IS RECORDED (chad / XDSP)
//   The transform itself. The console convolves in the frequency domain against
//   a partitioned impulse response, and computes forward/inverse FFTs, in
//   hardware; that DSP is not modelled here. A command therefore completes
//   immediately with the output block written as silence -- the same divergence
//   the prior art documents -- and the log says so once per stream. The status
//   block is still true about *when* everything happened: lastSubmitted and
//   lastProcessed advance together because the "hardware" is this process.
//
// WHAT IS NOT (xapu, AcpHal)
//   The XAPU command/result ring and the ACP/SHAPE/XMA HAL are still refusals:
//   each names itself and returns E_NOTIMPL. See docs/notimpl-census.md.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

static HRESULT refuse(const char* name) {
    printf("audio: %s -> E_NOTIMPL (console audio hardware; no PC equivalent)\n", name);
    fflush(stdout);
    return E_NOTIMPL;
}

static uint32_t refuse_u32(const char* name) {
    refuse(name);
    return 0;
}

// --- chad.dll: XDSP --------------------------------------------------------
// Declarations, struct layouts and error codes transcribed from the GDK's
// mf_x/xdspaudio.h. The header is not shippable with this repository, so the
// shapes live here; the packing matters (the header uses pack(1)).
// XDSP_E_QUEUE_FULL is deliberately not defined here: a queue can only fill when
// the hardware is behind, and this layer completes a command as it is submitted,
// so returning it would be a fabricated error.
static constexpr HRESULT XDSP_E_PENDING_RESULTS = static_cast<HRESULT>(0x8AC810A1u);
static constexpr HRESULT XDSP_E_NO_DEVICE_RESOURCES = static_cast<HRESULT>(0x8AC810A2u);
static constexpr HRESULT XDSP_E_DEVICE_FATAL_ERROR = static_cast<HRESULT>(0x8AC810A3u);
static constexpr HRESULT XDSP_E_NOT_ALL_HANDLES_DEACTIVATED = static_cast<HRESULT>(0x8AC810A4u);
static constexpr HRESULT XDSP_E_MAX_CLIENTS_EXCEEDED = static_cast<HRESULT>(0x8AC810A5u);

enum : uint32_t {
    XDSP_CONVOLUTION = 1,
    XDSP_FORWARD_FFT = 2,
    XDSP_INVERSE_FFT = 3,
};

#pragma pack(push, 1)
struct XDspActivationParameters {
    uint32_t type;                         // XDspProcessType
    uint32_t options;                      // XDspActivationOptions
    uint32_t blockFrameCount;
    uint32_t channelCount;
    uint32_t impulseResponseLengthInFloats;
    float* impulseResponse;
};

struct XDspCommand {
    float beginScale;
    float endScale;
    float* inputBlockBuffer;
    float* outputBlockBuffer;
    float* blockBufferMultiplier;
};

struct XDspStatus {
    uint32_t lastSubmittedCommandSequence;
    uint32_t lastProcessedCommandSequence;
    uint32_t firstFailedCommandSequence;
    HRESULT result;
};
#pragma pack(pop)

// The header's own handle types: `struct XDSPClient*` and `struct XDSPStream*`.
struct XDSPClient;
struct XDSPStream;
typedef XDSPClient* XDspClientHandle;
typedef XDSPStream* XDspStreamHandle;

struct XDSPClient {
    uint32_t max_streams;
    uint32_t max_channels;
    uint32_t ir_seconds;
    uint32_t active_streams;
    float* base;
    uint32_t base_len;
};

struct XDSPStream {
    XDSPClient* client;
    XDspStatus status;
    uint32_t type;
    uint32_t block;
    uint32_t channels;
    uint32_t ir_len;
    uint32_t pending;
    bool failed;
    bool said_silence;
};

// A handle means something only if this process handed it out, so both kinds are
// kept in registries and looked up before anything is dereferenced.
static constexpr unsigned kMaxClients = 8;
static constexpr unsigned kMaxStreams = 64;
static XDSPClient* g_clients[kMaxClients];
static XDSPStream* g_streams[kMaxStreams];
static CRITICAL_SECTION g_lock;
static INIT_ONCE g_lock_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK init_lock(PINIT_ONCE, PVOID, PVOID*) {
    InitializeCriticalSection(&g_lock);
    return TRUE;
}
static void lock() { InitOnceExecuteOnce(&g_lock_once, init_lock, nullptr, nullptr); EnterCriticalSection(&g_lock); }
static void unlock() { LeaveCriticalSection(&g_lock); }

static bool client_live(XDSPClient* c) {
    if (!c) return false;
    lock();
    bool found = false;
    for (XDSPClient* x : g_clients) if (x == c) { found = true; break; }
    unlock();
    return found;
}

static bool stream_live(XDSPStream* s) {
    if (!s) return false;
    lock();
    bool found = false;
    for (XDSPStream* x : g_streams) if (x == s) { found = true; break; }
    unlock();
    return found;
}

static XDSPClient* client_new() {
    auto* c = static_cast<XDSPClient*>(calloc(1, sizeof(XDSPClient)));
    if (!c) return nullptr;
    lock();
    for (XDSPClient*& slot : g_clients)
        if (!slot) { slot = c; unlock(); return c; }
    unlock();
    free(c);
    return nullptr;
}

static void client_free(XDSPClient* c) {
    lock();
    for (XDSPClient*& slot : g_clients) if (slot == c) { slot = nullptr; break; }
    unlock();
    free(c);
}

static XDSPStream* stream_new(XDSPClient* c) {
    auto* s = static_cast<XDSPStream*>(calloc(1, sizeof(XDSPStream)));
    if (!s) return nullptr;
    s->client = c;
    lock();
    for (XDSPStream*& slot : g_streams)
        if (!slot) { slot = s; unlock(); return s; }
    unlock();
    free(s);
    return nullptr;
}

static void stream_free(XDSPStream* s) {
    lock();
    for (XDSPStream*& slot : g_streams) if (slot == s) { slot = nullptr; break; }
    unlock();
    free(s);
}

// "part of the memory registered by XDspConnect", and 16-byte aligned.
static bool inside_base(const XDSPClient* c, const void* p, size_t bytes) {
    if (!c || !c->base || !p) return false;
    const auto* lo = reinterpret_cast<const unsigned char*>(c->base);
    const auto* hi = lo + c->base_len;
    const auto* b = static_cast<const unsigned char*>(p);
    return b >= lo && b + bytes <= hi;
}

static bool aligned16(const void* p) {
    return (reinterpret_cast<uintptr_t>(p) & 0xF) == 0;
}

static bool block_size_ok(uint32_t type, uint32_t frames) {
    if (frames != 512 && frames != 1024 && frames != 2048) return false;
    // Convolution supports 512 and 1024 only; the FFTs also 2048.
    return type == XDSP_CONVOLUTION ? frames <= 1024 : true;
}

static void log_once_stream(XDSPStream* s) {
    if (s->said_silence) return;
    s->said_silence = true;
    const char* what = s->type == XDSP_CONVOLUTION ? "convolution"
                       : s->type == XDSP_FORWARD_FFT ? "forward FFT"
                                                     : "inverse FFT";
    printf("audio: XDSP stream type=%s block=%u channels=%u -> commands complete, output "
           "blocks are silence [recorded: the DSP transform is not modelled]\n",
           what, s->block, s->channels);
    fflush(stdout);
}

static HRESULT connect_common(float* base, uint32_t base_len, uint32_t ir_seconds,
                              uint32_t max_streams, uint32_t max_channels,
                              XDspClientHandle* out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!base || base_len == 0) return E_INVALIDARG;
    if (max_channels != 1 && max_channels != 2) return E_INVALIDARG;
    if (max_streams == 0) return E_INVALIDARG;
    XDSPClient* c = client_new();
    if (!c) return XDSP_E_MAX_CLIENTS_EXCEEDED;
    c->base = base;
    c->base_len = base_len;
    c->ir_seconds = ir_seconds;
    c->max_streams = max_streams;
    c->max_channels = max_channels;
    printf("audio: XDspConnect(base=%p, %u bytes, ir=%us, streams=%u, channels=%u) -> %p "
           "[real: session state and buffer validation]\n",
           static_cast<void*>(base), base_len, ir_seconds, max_streams, max_channels,
           static_cast<void*>(c));
    fflush(stdout);
    *out = c;
    return S_OK;
}

extern "C" HRESULT WINAPI XDspConnect(float* base, uint32_t base_len, uint32_t ir_seconds,
                                      XDspClientHandle* out) {
    // The documented default resource pool.
    return connect_common(base, base_len, ir_seconds, 8, 2, out);
}

extern "C" HRESULT WINAPI XDspConnectWithMaximumStreamLimit(
    float* base, uint32_t base_len, uint32_t ir_seconds, uint32_t max_streams,
    uint32_t max_channels, XDspClientHandle* out) {
    return connect_common(base, base_len, ir_seconds, max_streams, max_channels, out);
}

extern "C" HRESULT WINAPI XDspDisconnect(XDspClientHandle c) {
    if (!client_live(c)) return E_INVALIDARG;
    if (c->active_streams > 0) {
        printf("audio: XDspDisconnect(%p) -> XDSP_E_NOT_ALL_HANDLES_DEACTIVATED "
               "(%u stream(s) still active)\n", static_cast<void*>(c), c->active_streams);
        fflush(stdout);
        return XDSP_E_NOT_ALL_HANDLES_DEACTIVATED;
    }
    printf("audio: XDspDisconnect(%p) -> S_OK\n", static_cast<void*>(c));
    fflush(stdout);
    client_free(c);
    return S_OK;
}

extern "C" HRESULT WINAPI XDspActivate(XDspClientHandle c, XDspActivationParameters* params,
                                       XDspStatus** status, XDspStreamHandle* stream) {
    if (status) *status = nullptr;
    if (stream) *stream = nullptr;
    if (!status || !stream) return E_POINTER;
    if (!params) return E_INVALIDARG;
    if (!client_live(c)) return E_INVALIDARG;

    const uint32_t type = params->type;
    if (type != XDSP_CONVOLUTION && type != XDSP_FORWARD_FFT && type != XDSP_INVERSE_FFT) {
        printf("audio: XDspActivate: process type %u is not one of the three documented "
               "types -> E_INVALIDARG\n", type);
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (!block_size_ok(type, params->blockFrameCount)) {
        printf("audio: XDspActivate: blockFrameCount %u is not supported for type %u -> "
               "E_INVALIDARG\n", params->blockFrameCount, type);
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (params->channelCount < 1 || params->channelCount > c->max_channels) {
        printf("audio: XDspActivate: channelCount %u outside 1..%u -> E_INVALIDARG\n",
               params->channelCount, c->max_channels);
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (type != XDSP_CONVOLUTION && params->channelCount != 1) {
        // documented: the FFT types are mono only
        printf("audio: XDspActivate: FFT types take one channel, not %u -> E_INVALIDARG\n",
               params->channelCount);
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (type == XDSP_CONVOLUTION &&
        (!params->impulseResponse || params->impulseResponseLengthInFloats == 0)) {
        printf("audio: XDspActivate: convolution needs an impulse response -> E_INVALIDARG\n");
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (c->active_streams >= c->max_streams) {
        printf("audio: XDspActivate -> XDSP_E_NO_DEVICE_RESOURCES (%u/%u streams)\n",
               c->active_streams, c->max_streams);
        fflush(stdout);
        return XDSP_E_NO_DEVICE_RESOURCES;
    }

    XDSPStream* s = stream_new(c);
    if (!s) return XDSP_E_NO_DEVICE_RESOURCES;
    s->type = type;
    s->block = params->blockFrameCount;
    s->channels = params->channelCount;
    s->ir_len = params->impulseResponseLengthInFloats;
    s->status.result = S_OK;
    c->active_streams++;
    *status = &s->status;
    *stream = s;
    printf("audio: XDspActivate(type=%u, block=%u, ch=%u, ir=%u floats) -> stream %p [real]\n",
           type, s->block, s->channels, s->ir_len, static_cast<void*>(s));
    fflush(stdout);
    return S_OK;
}

static HRESULT submit(XDSPStream* s, XDspCommand* cmd, float* envelope, uint32_t* sequence) {
    if (sequence) *sequence = 0;
    if (!stream_live(s)) return E_INVALIDARG;
    if (!cmd || !sequence) return E_POINTER;
    XDSPClient* c = s->client;
    if (s->failed) return XDSP_E_DEVICE_FATAL_ERROR;

    const size_t frames = static_cast<size_t>(s->block) * s->channels;
    const size_t bytes = frames * sizeof(float);
    if (!cmd->inputBlockBuffer || !cmd->outputBlockBuffer) {
        printf("audio: XDspSubmitCommand: null block buffer -> E_INVALIDARG\n");
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (!inside_base(c, cmd->inputBlockBuffer, bytes) ||
        !inside_base(c, cmd->outputBlockBuffer, bytes)) {
        printf("audio: XDspSubmitCommand: a block buffer is outside the memory registered at "
               "connect -> E_INVALIDARG\n");
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (!aligned16(cmd->inputBlockBuffer) || !aligned16(cmd->outputBlockBuffer)) {
        printf("audio: XDspSubmitCommand: a block buffer is not 16-byte aligned -> "
               "E_INVALIDARG\n");
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (envelope) {
        if (!inside_base(c, envelope, sizeof(float)) || !aligned16(envelope)) {
            printf("audio: XDspSubmitCommandWithEnvelope: envelope buffer is outside the "
                   "registered memory or misaligned -> E_INVALIDARG\n");
            fflush(stdout);
            return E_INVALIDARG;
        }
    }
    log_once_stream(s);

    // The transform is not modelled: the block is delivered as silence, which is
    // the stated divergence. The bookkeeping below is real.
    memset(cmd->outputBlockBuffer, 0, bytes);
    s->pending = 0;
    s->status.lastSubmittedCommandSequence++;
    s->status.lastProcessedCommandSequence = s->status.lastSubmittedCommandSequence;
    s->status.firstFailedCommandSequence = 0;
    s->status.result = S_OK;
    *sequence = s->status.lastSubmittedCommandSequence;
    return S_OK;
}

extern "C" HRESULT WINAPI XDspSubmitCommand(XDspStreamHandle s, XDspCommand* cmd,
                                            uint32_t* sequence) {
    return submit(s, cmd, nullptr, sequence);
}

extern "C" HRESULT WINAPI XDspSubmitCommandWithEnvelope(XDspStreamHandle s, XDspCommand* cmd,
                                                       float* envelope, uint32_t* sequence) {
    return submit(s, cmd, envelope, sequence);
}

extern "C" HRESULT WINAPI XDspDeactivate(XDspStreamHandle s) {
    if (!stream_live(s)) return E_INVALIDARG;
    if (s->pending > 0) {
        // This layer completes commands when they are submitted, so this is not
        // reachable today; it stays because the contract has the error.
        printf("audio: XDspDeactivate -> XDSP_E_PENDING_RESULTS (%u pending)\n", s->pending);
        fflush(stdout);
        return XDSP_E_PENDING_RESULTS;
    }
    XDSPClient* c = s->client;
    if (c && c->active_streams > 0) c->active_streams--;
    printf("audio: XDspDeactivate(stream=%p) -> S_OK\n", static_cast<void*>(s));
    fflush(stdout);
    stream_free(s);
    return S_OK;
}

// --- xapu.dll: XAPU --------------------------------------------------------
#define REFUSE_HR(name) extern "C" HRESULT WINAPI name(...) { return refuse(#name); }

REFUSE_HR(XApuConnect)
REFUSE_HR(XApuDisconnect)
REFUSE_HR(XApuEnqueueCommand)
REFUSE_HR(XApuDequeueResult)
REFUSE_HR(XApuGetUtilization)

extern "C" uint32_t WINAPI XApuGetResultCount(...) { return refuse_u32("XApuGetResultCount"); }

// --- AcpHal.dll: ACP / SHAPE / APU -----------------------------------------
REFUSE_HR(AcpHalCreate)
REFUSE_HR(AcpHalAllocateShapeContexts)
REFUSE_HR(AcpHalReleaseShapeContexts)
REFUSE_HR(ApuAlloc)
REFUSE_HR(ApuCreateHeap)
REFUSE_HR(ApuFree)
REFUSE_HR(ApuHeapGetState)
REFUSE_HR(ApuIsVirtualAddressValid)
REFUSE_HR(ApuMapApuAddress)
REFUSE_HR(ApuMapVirtualAddress)

// The host must be able to load these DLLs for a single unrelated export (each
// .def ships its own subset), so there is nothing else to initialise here.
BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }