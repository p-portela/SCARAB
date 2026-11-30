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
// WHAT IS NOT (the DSPs themselves)
//   No DSP is modelled, and that is the whole of it: chad records the transform
//   as silence, and the ACP command channel completes each command it is handed
//   without executing a flowgraph, so no PCM is produced and audio stays silent.
//   Everything around the DSPs is real -- sessions, streams, the command/result
//   ring, the APU heap, the SHAPE/XMA context arrays, the ACP command and
//   message queues, and the notification writes. See docs/notimpl-census.md.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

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
// Declarations, struct layouts and error codes from the GDK's mf_x/xapu.h
// (pack(1)). What is real: the session (memory and result event), the per-stream
// command/result rings with their documented limits, the stream state machine
// (activate/deactivate/reset), the counters, and every documented refusal.
// What is recorded: the Opus decode / sample-rate convert itself. This layer has
// no decoder, so a Process command completes with a result that carries no frames
// (NeedMoreInput) and the log says so once -- inventing PCM would be worse than
// silence, and a fake PROCESSING_ERROR would blame the title's packet.
static constexpr HRESULT XAPU_E_QUEUE_FULL = static_cast<HRESULT>(0x8AC81000u);
static constexpr HRESULT XAPU_E_PENDING_RESULTS = static_cast<HRESULT>(0x8AC81001u);
static constexpr HRESULT XAPU_E_INVALID_COMMAND = static_cast<HRESULT>(0x8AC81002u);
static constexpr HRESULT XAPU_E_INVALID_STREAM_INDEX = static_cast<HRESULT>(0x8AC81003u);
static constexpr HRESULT XAPU_E_NO_DEVICE_RESOURCES = static_cast<HRESULT>(0x8AC81004u);
static constexpr HRESULT XAPU_E_ALREADY_ACTIVE = static_cast<HRESULT>(0x8AC81005u);

enum : uint32_t {
    XAPU_DECODE_OPUS = 1,
    XAPU_DECODE_CONVERT_OPUS = 2,
    XAPU_CONVERT_PCM = 3,
};
enum : uint32_t {
    XAPU_CMD_NONE = 0,
    XAPU_CMD_ACTIVATE = 1,
    XAPU_CMD_DEACTIVATE = 2,
    XAPU_CMD_PROCESS = 3,
    XAPU_CMD_NOTIFY = 4,
    XAPU_CMD_RESET = 5,
};
enum : uint32_t { XAPU_OPT_SIGNAL_ON_COMPLETION = 1, XAPU_OPT_FLUSH = 2, XAPU_OPT_DECODER = 4 };
enum : uint32_t { XAPU_STATE_OUTPUT_READY = 1, XAPU_STATE_NEED_MORE_INPUT = 2 };
enum : uint32_t { XAPU_CONNECT_ENABLE_RESULT_EVENT = 8 };

constexpr uint32_t XAPU_MAX_STREAMS = 500;      // documented per client
constexpr uint32_t XAPU_MAX_QUEUED = 16;        // documented per stream

#pragma pack(push, 1)
struct XApuConnectInputParameters {
    uint32_t processType;
    uint32_t maxStreamCount;
    uint32_t maxQueuedCommandsPerStream;
    uint32_t baseDataLength;
    uint32_t maxFrameCountPerOutput;
    uint32_t options;
};

struct XApuConnectOutputParameters {
    void* baseData;
    HANDLE resultReadyEvent;
};

struct XApuCommandId {
    uint32_t type;
    uint32_t streamIndex;
    uint32_t sequence;
    uint32_t options;
    void* context;
};

struct XApuResult {
    XApuCommandId id;
    uint32_t state;
    uint64_t stateData;
    uint64_t totalExecutionTime;
    HRESULT errorCode;
    uint32_t outputFrameCount;
    uint32_t outputDataLength;
    void* outputData;
    float currentPitch;
    uint32_t inputDataLength;
    void* inputData;
};

struct XApuUtilization {
    uint32_t availableStreamCount;
    uint32_t maximumStreamCount;
};
#pragma pack(pop)

typedef struct XAPU* XApuHandle;

struct XAPU {
    uint32_t process_type;
    uint32_t max_streams;
    uint32_t max_queued;
    uint32_t max_frames_per_output;
    void* base;
    uint32_t base_len;
    HANDLE event;
    uint32_t total_commands;
    uint32_t total_results;          // dequeued, per the header's counter
    uint32_t *stream_queued;         // one counter per stream
    bool *stream_active;             // one flag per stream
    XApuResult* ring;                // results, in command order
    uint32_t ring_cap;
    uint32_t ring_head;
    uint32_t ring_count;
    bool said_no_decode;
};

static constexpr unsigned kMaxXapu = 8;
static XAPU* g_xapu[kMaxXapu];

static bool xapu_live(XAPU* h) {
    if (!h) return false;
    lock();
    bool found = false;
    for (XAPU* x : g_xapu) if (x == h) { found = true; break; }
    unlock();
    return found;
}

static uint32_t xapu_active_total() {
    uint32_t n = 0;
    for (XAPU* x : g_xapu) {
        if (!x || !x->stream_active) continue;
        for (uint32_t i = 0; i < x->max_streams; i++)
            if (x->stream_active[i]) n++;
    }
    return n;
}

extern "C" HRESULT WINAPI XApuConnect(XApuConnectInputParameters* params,
                                      XApuConnectOutputParameters* out, XApuHandle* handle) {
    if (handle) *handle = nullptr;
    if (out) {
        out->baseData = nullptr;
        out->resultReadyEvent = nullptr;
    }
    if (!params || !out || !handle) return E_POINTER;
    const uint32_t type = params->processType;
    if (type != XAPU_DECODE_OPUS && type != XAPU_DECODE_CONVERT_OPUS &&
        type != XAPU_CONVERT_PCM) {
        printf("audio: XApuConnect: process type %u is not one of the three documented "
               "types -> E_INVALIDARG\n", type);
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (params->maxStreamCount < 1 || params->maxStreamCount > XAPU_MAX_STREAMS) {
        printf("audio: XApuConnect: maxStreamCount %u outside 1..%u -> E_INVALIDARG\n",
               params->maxStreamCount, XAPU_MAX_STREAMS);
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (params->maxQueuedCommandsPerStream < 1 ||
        params->maxQueuedCommandsPerStream > XAPU_MAX_QUEUED) {
        printf("audio: XApuConnect: maxQueuedCommandsPerStream %u outside 1..%u -> "
               "E_INVALIDARG\n", params->maxQueuedCommandsPerStream, XAPU_MAX_QUEUED);
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (params->baseDataLength == 0) {
        printf("audio: XApuConnect: baseDataLength 0 -> E_INVALIDARG\n");
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (type == XAPU_DECODE_OPUS) {
        if (params->maxFrameCountPerOutput != 0) {
            printf("audio: XApuConnect: DecodeOpus takes maxFrameCountPerOutput 0, not %u -> "
                   "E_INVALIDARG\n", params->maxFrameCountPerOutput);
            fflush(stdout);
            return E_INVALIDARG;
        }
    } else {
        const uint32_t f = params->maxFrameCountPerOutput;
        if (f != 512 && f != 1024 && f != 256 && f != 480 && f != 960) {
            printf("audio: XApuConnect: maxFrameCountPerOutput %u is not one of "
                   "256/480/512/960/1024 -> E_INVALIDARG\n", f);
            fflush(stdout);
            return E_INVALIDARG;
        }
    }

    XAPU* h = static_cast<XAPU*>(calloc(1, sizeof(XAPU)));
    if (!h) return E_OUTOFMEMORY;
    h->process_type = type;
    h->max_streams = params->maxStreamCount;
    h->max_queued = params->maxQueuedCommandsPerStream;
    h->max_frames_per_output = params->maxFrameCountPerOutput;
    h->base_len = params->baseDataLength;
    h->base = VirtualAlloc(nullptr, params->baseDataLength, MEM_COMMIT | MEM_RESERVE,
                           PAGE_READWRITE);
    if (!h->base) {
        const DWORD e = GetLastError();
        free(h);
        printf("audio: XApuConnect: baseData allocation of %u bytes failed: %lu -> the OS "
               "error, not a size we did not reserve\n", params->baseDataLength,
               static_cast<unsigned long>(e));
        fflush(stdout);
        return HRESULT_FROM_WIN32(e);
    }
    h->ring_cap = h->max_streams * h->max_queued;
    h->stream_queued = static_cast<uint32_t*>(calloc(h->max_streams, sizeof(uint32_t)));
    h->stream_active = static_cast<bool*>(calloc(h->max_streams, sizeof(bool)));
    h->ring = static_cast<XApuResult*>(calloc(h->ring_cap, sizeof(XApuResult)));
    if (!h->stream_queued || !h->stream_active || !h->ring) {
        VirtualFree(h->base, 0, MEM_RELEASE);
        free(h->stream_queued);
        free(h->stream_active);
        free(h->ring);
        free(h);
        return E_OUTOFMEMORY;
    }
    if (params->options & XAPU_CONNECT_ENABLE_RESULT_EVENT) {
        h->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!h->event) {
            const DWORD e = GetLastError();
            printf("audio: XApuConnect: CreateEvent failed: %lu\n",
                   static_cast<unsigned long>(e));
            fflush(stdout);
        }
    }
    uint32_t slot = kMaxXapu;
    lock();
    for (unsigned i = 0; i < kMaxXapu; i++)
        if (!g_xapu[i]) { g_xapu[i] = h; slot = i; break; }
    unlock();
    if (slot == kMaxXapu) {
        if (h->event) CloseHandle(h->event);
        VirtualFree(h->base, 0, MEM_RELEASE);
        free(h->stream_queued);
        free(h->stream_active);
        free(h->ring);
        free(h);
        printf("audio: XApuConnect -> XAPU_E_NO_DEVICE_RESOURCES (no client slots left)\n");
        fflush(stdout);
        return XAPU_E_NO_DEVICE_RESOURCES;
    }
    out->baseData = h->base;   // page-aligned, so 16-byte aligned as documented
    out->resultReadyEvent = h->event;
    *handle = h;
    printf("audio: XApuConnect(type=%u, streams=%u, queued=%u, base=%u bytes) -> %p "
           "[real: memory, rings, event; the decode itself is not modelled]\n",
           type, h->max_streams, h->max_queued, h->base_len, static_cast<void*>(h));
    fflush(stdout);
    return S_OK;
}

extern "C" HRESULT WINAPI XApuDisconnect(XApuHandle h) {
    if (!xapu_live(h)) return E_INVALIDARG;
    // Every result still in the ring is a command the caller has not collected.
    const uint32_t pending = h->ring_count;
    lock();
    for (XAPU*& slot : g_xapu) if (slot == h) { slot = nullptr; break; }
    unlock();
    if (h->event) CloseHandle(h->event);
    if (h->base) VirtualFree(h->base, 0, MEM_RELEASE);
    free(h->stream_queued);
    free(h->stream_active);
    free(h->ring);
    const HRESULT hr = pending ? XAPU_E_PENDING_RESULTS : S_OK;
    printf("audio: XApuDisconnect(%p) -> 0x%08lx%s\n", static_cast<void*>(h),
           static_cast<unsigned long>(hr),
           pending ? " (results were still queued; resources released as documented)" : "");
    fflush(stdout);
    free(h);
    return hr;
}

static HRESULT xapu_push_result(XAPU* h, const XApuResult& r) {
    if (h->ring_count >= h->ring_cap) return XAPU_E_QUEUE_FULL;
    const uint32_t idx = (h->ring_head + h->ring_count) % h->ring_cap;
    h->ring[idx] = r;
    h->ring_count++;
    return S_OK;
}

extern "C" HRESULT WINAPI XApuEnqueueCommand(XApuHandle h, XApuCommandId* command,
                                             uint32_t* total_command_count) {
    if (total_command_count) *total_command_count = 0;
    if (!xapu_live(h)) return E_INVALIDARG;
    if (!command) return E_POINTER;
    if (command->type < XAPU_CMD_ACTIVATE || command->type > XAPU_CMD_RESET) {
        printf("audio: XApuEnqueueCommand: command type %u is not documented -> "
               "XAPU_E_INVALID_COMMAND\n", command->type);
        fflush(stdout);
        return XAPU_E_INVALID_COMMAND;
    }
    if (command->streamIndex >= h->max_streams) {
        printf("audio: XApuEnqueueCommand: stream index %u outside 0..%u -> "
               "XAPU_E_INVALID_STREAM_INDEX\n", command->streamIndex, h->max_streams - 1);
        fflush(stdout);
        return XAPU_E_INVALID_STREAM_INDEX;
    }
    const uint32_t s = command->streamIndex;
    if (h->stream_queued[s] >= h->max_queued) {
        printf("audio: XApuEnqueueCommand: stream %u already has %u command(s) queued -> "
               "XAPU_E_QUEUE_FULL\n", s, h->stream_queued[s]);
        fflush(stdout);
        return XAPU_E_QUEUE_FULL;
    }

    // The state machine the header describes: an activate on a live stream is an
    // error, and process/reset on a stream that is not active is one too.
    if (command->type == XAPU_CMD_ACTIVATE) {
        if (h->stream_active[s]) return XAPU_E_ALREADY_ACTIVE;
        h->stream_active[s] = true;
    } else if (command->type == XAPU_CMD_DEACTIVATE) {
        if (!h->stream_active[s]) return XAPU_E_INVALID_STREAM_INDEX;
        h->stream_active[s] = false;
    } else if (command->type == XAPU_CMD_PROCESS || command->type == XAPU_CMD_RESET) {
        if (!h->stream_active[s]) {
            printf("audio: XApuEnqueueCommand: stream %u is not active -> "
                   "XAPU_E_INVALID_STREAM_INDEX\n", s);
            fflush(stdout);
            return XAPU_E_INVALID_STREAM_INDEX;
        }
    }

    XApuResult r{};
    r.id = *command;
    r.errorCode = S_OK;
    r.totalExecutionTime = 0;
    if (command->type == XAPU_CMD_PROCESS) {
        // No decoder here: no frames are produced. NeedMoreInput is a real state
        // a decoder reports, and carries no false claim about the packet.
        r.state = XAPU_STATE_NEED_MORE_INPUT;
        r.stateData = 0;
        r.outputFrameCount = 0;
        r.outputDataLength = 0;
        if (!h->said_no_decode) {
            h->said_no_decode = true;
            printf("audio: XAPU Process -> results carry no frames [recorded: the Opus "
                   "decode / sample-rate convert is not modelled; the command and its "
                   "bookkeeping are]\n");
            fflush(stdout);
        }
    } else {
        r.state = XAPU_STATE_OUTPUT_READY;
    }
    const HRESULT hr = xapu_push_result(h, r);
    if (FAILED(hr)) return hr;
    h->stream_queued[s]++;
    h->total_commands++;
    if (h->event && (command->options & XAPU_OPT_SIGNAL_ON_COMPLETION)) SetEvent(h->event);
    if (total_command_count) *total_command_count = h->total_commands;
    return S_OK;
}

extern "C" HRESULT WINAPI XApuDequeueResult(XApuHandle h, XApuResult* out) {
    if (!xapu_live(h)) return E_INVALIDARG;
    if (!out) return E_POINTER;
    if (h->ring_count == 0) return XAPU_E_PENDING_RESULTS;
    // The result struct is pack(1): copy it, do not assign through a typed
    // pointer that assumes the caller's alignment.
    const XApuResult& r = h->ring[h->ring_head];
    memcpy(out, &r, sizeof(XApuResult));
    h->ring_head = (h->ring_head + 1) % h->ring_cap;
    h->ring_count--;
    if (r.id.streamIndex < h->max_streams && h->stream_queued[r.id.streamIndex] > 0)
        h->stream_queued[r.id.streamIndex]--;
    h->total_results++;
    return S_OK;
}

extern "C" uint32_t WINAPI XApuGetResultCount(XApuHandle h, uint32_t* total_result_count) {
    if (total_result_count) *total_result_count = 0;
    if (!xapu_live(h)) return 0;
    if (total_result_count) *total_result_count = h->total_results;
    return h->ring_count;
}

extern "C" HRESULT WINAPI XApuGetUtilization(uint32_t process_type, uint32_t channel_count,
                                             XApuUtilization* out) {
    if (!out) return E_POINTER;
    if (process_type != XAPU_DECODE_OPUS && process_type != XAPU_DECODE_CONVERT_OPUS &&
        process_type != XAPU_CONVERT_PCM) {
        return E_INVALIDARG;
    }
    if (channel_count != 1 && channel_count != 2) return E_INVALIDARG;
    // These numbers describe this layer's capacity, not console silicon: the
    // documented per-client maximum is the pool we honour.
    const uint32_t active = xapu_active_total();
    out->maximumStreamCount = XAPU_MAX_STREAMS;
    out->availableStreamCount = active >= XAPU_MAX_STREAMS ? 0 : XAPU_MAX_STREAMS - active;
    return S_OK;
}

// --- AcpHal.dll: the APU heap ----------------------------------------------
// From the GDK's apu.h. This is implementable for real: the console keeps two
// physical heaps (cached for waves/queues, non-cached for SHAPE contexts and
// notifications) and hands out a virtual address and an APU address for the same
// block. Here they are two host allocations with a first-fit allocator, and the
// APU address is an offset in this layer's own address space -- distinct from the
// host pointer, so the two views really are two views.
static constexpr HRESULT APU_E_HEAP_ALREADY_ALLOCATED = static_cast<HRESULT>(0x8ACA0001u);
// APU_E_HEAP_NOT_ALLOCATED is not defined: every APU entry point here creates the
// default heaps on first use, which is what apu.h documents, so the error cannot
// arise.
constexpr uint32_t APU_ALLOC_CACHED = 1;
constexpr uint32_t APU_ALLOC_NONCACHED = 2;
constexpr uint32_t APU_DEFAULT_CACHED = 64u * 1024u * 1024u;
constexpr uint32_t APU_DEFAULT_NONCACHED = 1024u * 1024u;
// This layer's APU address space. Real hardware has its own; these bases only
// need to be stable and disjoint while the process runs.
constexpr uint32_t APU_CACHED_BASE = 0x10000000u;
constexpr uint32_t APU_NONCACHED_BASE = 0x20000000u;

struct ApuHeapState {
    uint32_t bytesFree;
    uint32_t bytesAllocated;
    uint32_t bytesLost;
    uint32_t maximumBlockSizeAvailable;
    uint32_t allocationCount;
};

struct ApuBlock {
    uint32_t offset;
    uint32_t size;
    bool free;
};

struct ApuHeap {
    unsigned char* base;
    uint32_t size;
    uint32_t phys_base;
    ApuBlock* blocks;
    uint32_t block_count;
    uint32_t block_cap;
    uint32_t bytes_allocated;
    uint32_t bytes_lost;
    uint32_t allocation_count;
    bool allocated;
};

static ApuHeap g_apu_cached{};
static ApuHeap g_apu_noncached{};

static bool apu_heap_init(ApuHeap& h, uint32_t size, uint32_t phys_base) {
    h.base = static_cast<unsigned char*>(VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE,
                                                      PAGE_READWRITE));
    if (!h.base) return false;
    h.size = size;
    h.phys_base = phys_base;
    h.block_cap = 256;
    h.blocks = static_cast<ApuBlock*>(calloc(h.block_cap, sizeof(ApuBlock)));
    if (!h.blocks) {
        VirtualFree(h.base, 0, MEM_RELEASE);
        h.base = nullptr;
        return false;
    }
    h.blocks[0] = {0, size, true};
    h.block_count = 1;
    h.bytes_allocated = h.bytes_lost = h.allocation_count = 0;
    h.allocated = true;
    return true;
}

// apu.h: calling any APU/ACP entry point before ApuCreateHeap allocates the
// defaults, and a later ApuCreateHeap then fails with ALREADY_ALLOCATED.
static void apu_ensure_defaults() {
    if (!g_apu_cached.allocated) apu_heap_init(g_apu_cached, APU_DEFAULT_CACHED, APU_CACHED_BASE);
    if (!g_apu_noncached.allocated)
        apu_heap_init(g_apu_noncached, APU_DEFAULT_NONCACHED, APU_NONCACHED_BASE);
}

static ApuHeap* apu_heap_for(uint32_t flags) {
    if (flags == APU_ALLOC_CACHED) return &g_apu_cached;
    if (flags == APU_ALLOC_NONCACHED) return &g_apu_noncached;
    return nullptr;
}

static void apu_coalesce(ApuHeap& h) {
    uint32_t i = 0;
    while (i + 1 < h.block_count) {
        if (h.blocks[i].free && h.blocks[i + 1].free) {
            h.blocks[i].size += h.blocks[i + 1].size;
            for (uint32_t j = i + 1; j + 1 < h.block_count; j++) h.blocks[j] = h.blocks[j + 1];
            h.block_count--;
        } else {
            i++;
        }
    }
}

static bool apu_is_pow2(uint32_t v) { return v && (v & (v - 1)) == 0; }

extern "C" HRESULT WINAPI ApuCreateHeap(uint32_t cached_size, uint32_t noncached_size) {
    if (cached_size == 0) {
        printf("audio: ApuCreateHeap: cached size 0 -> E_INVALIDARG\n");
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (g_apu_cached.allocated || g_apu_noncached.allocated) {
        printf("audio: ApuCreateHeap -> APU_E_HEAP_ALREADY_ALLOCATED (one heap per process)\n");
        fflush(stdout);
        return APU_E_HEAP_ALREADY_ALLOCATED;
    }
    if (!apu_heap_init(g_apu_cached, cached_size, APU_CACHED_BASE) ||
        !apu_heap_init(g_apu_noncached, noncached_size ? noncached_size : APU_DEFAULT_NONCACHED,
                       APU_NONCACHED_BASE)) {
        printf("audio: ApuCreateHeap: allocation failed -> E_OUTOFMEMORY\n");
        fflush(stdout);
        return E_OUTOFMEMORY;
    }
    printf("audio: ApuCreateHeap(cached=%u, non-cached=%u) -> S_OK [real: two host heaps]\n",
           cached_size, noncached_size ? noncached_size : APU_DEFAULT_NONCACHED);
    fflush(stdout);
    return S_OK;
}

extern "C" HRESULT WINAPI ApuAlloc(void** virtual_address, uint32_t* physical_address,
                                   uint32_t size, uint32_t alignment, uint32_t flags) {
    if (virtual_address) *virtual_address = nullptr;
    if (physical_address) *physical_address = 0;
    if (!virtual_address) return E_POINTER;
    if (size == 0 || alignment == 0 || !apu_is_pow2(alignment) || (alignment & 0x3) != 0) {
        printf("audio: ApuAlloc: size %u, alignment %u -> E_INVALIDARG (alignment must be a "
               "power of two and at least 4)\n", size, alignment);
        fflush(stdout);
        return E_INVALIDARG;
    }
    apu_ensure_defaults();
    ApuHeap* h = apu_heap_for(flags);
    if (!h || !h->allocated) {
        printf("audio: ApuAlloc: flags 0x%x are not APU_ALLOC_CACHED or APU_ALLOC_NONCACHED -> "
               "E_INVALIDARG\n", flags);
        fflush(stdout);
        return E_INVALIDARG;
    }
    for (uint32_t i = 0; i < h->block_count; i++) {
        ApuBlock& b = h->blocks[i];
        if (!b.free) continue;
        const uint32_t pad = (alignment - (b.offset % alignment)) % alignment;
        if (b.size < pad + size) continue;
        if (h->block_count + 1 > h->block_cap) break;   // need room for the remainder
        // The block becomes the allocation; the entry after it becomes the
        // remainder (or goes away when the allocation uses the tail exactly). The
        // padding in front is lost to the caller, which is what bytesLost means.
        const uint32_t used_off = b.offset + pad;
        const uint32_t rest = b.size - pad - size;
        b = {used_off, size, false};
        if (rest) {
            for (uint32_t j = h->block_count; j > i + 1; j--) h->blocks[j] = h->blocks[j - 1];
            h->block_count++;
            h->blocks[i + 1] = {used_off + size, rest, true};
        }
        // The alignment padding is lost to the caller, exactly as the state
        // struct's bytesLost describes.
        h->bytes_lost += pad;
        h->bytes_allocated += size;
        h->allocation_count++;
        *virtual_address = h->base + used_off;
        if (physical_address) *physical_address = h->phys_base + used_off;
        return S_OK;
    }
    printf("audio: ApuAlloc(%u bytes, align %u) -> E_OUTOFMEMORY%s\n", size, alignment,
           (flags == APU_ALLOC_NONCACHED) ? " (non-cached heap)" : " (cached heap)");
    fflush(stdout);
    return E_OUTOFMEMORY;
}

extern "C" void WINAPI ApuFree(void* virtual_address) {
    if (!virtual_address) return;
    for (ApuHeap* h : {&g_apu_cached, &g_apu_noncached}) {
        if (!h->allocated || !h->base) continue;
        auto* p = static_cast<unsigned char*>(virtual_address);
        if (p < h->base || p >= h->base + h->size) continue;
        const uint32_t off = static_cast<uint32_t>(p - h->base);
        for (uint32_t i = 0; i < h->block_count; i++) {
            ApuBlock& b = h->blocks[i];
            if (b.offset == off && !b.free) {
                b.free = true;
                h->bytes_allocated -= b.size;
                h->allocation_count--;
                apu_coalesce(*h);
                return;
            }
        }
        printf("audio: ApuFree(%p): not the start of an allocation -> ignored (free takes the "
               "address ApuAlloc returned)\n", virtual_address);
        fflush(stdout);
        return;
    }
}

extern "C" uint32_t WINAPI ApuMapVirtualAddress(const void* virtual_address) {
    if (!virtual_address) return 0;
    for (ApuHeap* h : {&g_apu_cached, &g_apu_noncached}) {
        if (!h->allocated || !h->base) continue;
        const auto* p = static_cast<const unsigned char*>(virtual_address);
        if (p < h->base || p >= h->base + h->size) continue;
        const uint32_t off = static_cast<uint32_t>(p - h->base);
        for (uint32_t i = 0; i < h->block_count; i++) {
            const ApuBlock& b = h->blocks[i];
            if (!b.free && off >= b.offset && off < b.offset + b.size)
                return h->phys_base + off;
        }
        return 0;
    }
    return 0;
}

extern "C" void* WINAPI ApuMapApuAddress(uint32_t apu_address) {
    for (ApuHeap* h : {&g_apu_cached, &g_apu_noncached}) {
        if (!h->allocated || !h->base) continue;
        if (apu_address < h->phys_base || apu_address >= h->phys_base + h->size) continue;
        const uint32_t off = apu_address - h->phys_base;
        for (uint32_t i = 0; i < h->block_count; i++) {
            const ApuBlock& b = h->blocks[i];
            if (!b.free && off >= b.offset && off < b.offset + b.size) return h->base + off;
        }
        return nullptr;
    }
    return nullptr;
}

extern "C" bool WINAPI ApuIsVirtualAddressValid(const void* virtual_address,
                                               uint32_t physical_alignment) {
    if (!virtual_address || !apu_is_pow2(physical_alignment)) return false;
    const uint32_t phys = ApuMapVirtualAddress(virtual_address);
    if (!phys) return false;
    return (phys % physical_alignment) == 0;
}

extern "C" HRESULT WINAPI ApuHeapGetState(ApuHeapState* state, uint32_t flags) {
    if (!state) return E_POINTER;
    apu_ensure_defaults();
    ApuHeap* h = apu_heap_for(flags);
    if (!h || !h->allocated) {
        printf("audio: ApuHeapGetState: flags 0x%x are not a heap selector -> E_INVALIDARG\n",
               flags);
        fflush(stdout);
        return E_INVALIDARG;
    }
    uint32_t free_bytes = 0, largest = 0;
    for (uint32_t i = 0; i < h->block_count; i++) {
        if (!h->blocks[i].free) continue;
        free_bytes += h->blocks[i].size;
        if (h->blocks[i].size > largest) largest = h->blocks[i].size;
    }
    state->bytesFree = free_bytes;
    state->bytesAllocated = h->bytes_allocated;
    state->bytesLost = h->bytes_lost;
    state->maximumBlockSizeAvailable = largest;
    state->allocationCount = h->allocation_count;
    return S_OK;
}

// --- AcpHal.dll: the ACP (SHAPE/XMA) command channel -------------------------
// IAcpHal is the only way a title talks to the ACP, SHAPE and XMA. The control
// plane around that DSP is implementable for real and is implemented here:
//
//   * the interface itself, with the six methods acphal.h declares (in that
//     order, and with no IUnknown methods: the header's own Release is a plain
//     method, so the vtable is exactly Connect, Disconnect, SubmitCommand,
//     PopMessage, GetNumMessages, Release);
//   * Connect's command queue and message queue, at the sizes the caller asks
//     for, with ACP_E_QUEUE_FULL when the queue really is full;
//   * SubmitCommand's ordering, its command-type validation, and -- the part a
//     title can actually observe -- the notification: the APU_ADDRESS a command
//     names is written through the APU heap's real APU<->virtual mapping, so the
//     caller's volatile UINT32 flips exactly as documented;
//   * completion messages (ACP_MESSAGE_COMMAND_COMPLETED, 28 bytes, the layout
//     acphal.h declares) delivered through a real queue, after the caller has
//     registered for them;
//   * AcpHalAllocateShapeContexts carving the context arrays out of the real
//     non-cached APU heap, at the element sizes the header's structures really
//     have, and AcpHalReleaseShapeContexts giving them back.
//
// What is not modelled is the DSP itself: no flowgraph is executed and no PCM is
// produced, so audio stays silent. That divergence is chad's (the XDSP transform)
// and is stated once below. A title that polls its notification or its message
// queue sees the completion it was promised; it hears nothing, and the log says
// why rather than pretending a decoder ran.

namespace {

// SHAPE_CONTEXTS exactly as acphal.h declares it (pack(1)): six counts, six
// pointers, six APU addresses, 96 bytes with no padding. Element sizes are
// measured from the same header (src 32, eq/comp 160, filt/vol 32, dma 16,
// xma 64, pcm 32): allocating a context array too small would let the title
// write past the block it was handed.
#pragma pack(push, 1)
struct ShapeContexts {
    uint32_t numSrcContexts;
    uint32_t numEqCompContexts;
    uint32_t numFiltVolContexts;
    uint32_t numDmaContexts;
    uint32_t numXmaContexts;
    uint32_t numPcmContexts;
    void* srcContextArray;
    void* eqCompContextArray;
    void* filtVolContextArray;
    void* dmaContextArray;
    void* xmaContextArray;
    void* pcmContextArray;
    uint32_t apuSrcContextArray;
    uint32_t apuEqCompContextArray;
    uint32_t apuFiltVolContextArray;
    uint32_t apuDmaContextArray;
    uint32_t apuXmaContextArray;
    uint32_t apuPcmContextArray;
};
#pragma pack(pop)
static_assert(sizeof(ShapeContexts) == 96, "SHAPE_CONTEXTS layout drifted");

// ACP_MESSAGE (acphal.h, pack(1)): type, droppedMessageCount, usec, then a union
// whose widest member is ACP_MESSAGE_COMMAND_COMPLETED (u32 commandType, u64
// commandId, u32 audioFrame) -- 28 bytes. Only that message and DISCONNECTED are
// ever produced here, and both fit this layout exactly.
#pragma pack(push, 1)
struct AcpMessage {
    uint32_t type;
    uint32_t droppedMessageCount;
    uint32_t usec;
    uint32_t commandType;
    uint64_t commandId;
    uint32_t audioFrame;
};
#pragma pack(pop)
static_assert(sizeof(AcpMessage) == 28, "ACP_MESSAGE layout drifted");

constexpr uint32_t kAcpMsgCommandCompleted = 0x10;
constexpr uint32_t kAcpMsgDisconnected = 0x80;
constexpr uint32_t kAcpCommandCount = 27;   // ACP_COMMAND_TYPE_COUNT
constexpr uint32_t kAcpCmdRegisterMessage = 2;
constexpr uint32_t kAcpCmdUnregisterMessage = 3;

constexpr uint32_t kMaxXmaContexts = 512;
constexpr uint32_t kMaxPcmContexts = 3584;
constexpr uint32_t kMaxOtherContexts = 4096;
constexpr uint32_t kContextBytes[6] = {32, 160, 32, 16, 64, 32};   // src,eq,fv,dma,xma,pcm

// ACPERROR(n) = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ACP=0xAC8, n)
constexpr HRESULT kAcpAlreadyAllocated = static_cast<HRESULT>(0x8AC80001u);
constexpr HRESULT kAcpNotAllocated = static_cast<HRESULT>(0x8AC80002u);
constexpr HRESULT kAcpQueueFull = static_cast<HRESULT>(0x8AC80003u);
constexpr HRESULT kAcpNotConnected = static_cast<HRESULT>(0x8AC8000Au);
constexpr HRESULT kAcpStillConnected = static_cast<HRESULT>(0x8AC80010u);
constexpr HRESULT kAcpInvalidCommandType = static_cast<HRESULT>(0x8AC80011u);

struct AcpHal {
    const void** vtable;
    uint32_t queued_commands;      // enqueued but not yet completed
    uint32_t capacity_commands;    // Connect's numCommands
    uint32_t message_capacity;     // Connect's numMessages
    uint32_t registered_mask;      // ACP_MESSAGE_TYPE_* bits the caller asked for
    uint32_t dropped_messages;
    AcpMessage* messages;
    uint32_t msg_head;
    uint32_t msg_count;
    bool connected;
};

const void* ACP_VTBL[6];

uint32_t g_acp_connections = 0;
bool g_said_no_dsp = false;

void say_no_dsp_once() {
    if (g_said_no_dsp) return;
    g_said_no_dsp = true;
    printf("audio: ACP command channel: commands complete as they are submitted and the "
           "notification address is written through the APU mapping -- but no flowgraph is "
           "executed and no PCM is rendered, so audio stays silent [recorded] (the SHAPE/XMA "
           "DSP is not modelled here; the log says so instead of faking a decoder)\n");
    fflush(stdout);
}

void acp_push_message(AcpHal* self, uint32_t type, uint32_t command_type, uint64_t command_id,
                      uint32_t audio_frame) {
    if (!self->messages || !self->message_capacity) return;
    if (self->msg_count == self->message_capacity) {
        // The queue is full: the oldest message goes, and the count of what was
        // dropped travels with the next one (that is what the field is for).
        self->msg_head = (self->msg_head + 1) % self->message_capacity;
        self->msg_count--;
        self->dropped_messages++;
    }
    const uint32_t at = (self->msg_head + self->msg_count) % self->message_capacity;
    AcpMessage& m = self->messages[at];
    m = AcpMessage{};
    m.type = type;
    m.droppedMessageCount = self->dropped_messages;
    m.usec = GetTickCount() * 1000u;
    m.commandType = command_type;
    m.commandId = command_id;
    m.audioFrame = audio_frame;
    self->dropped_messages = 0;
    self->msg_count++;
}

HRESULT acp_connect(AcpHal* self, uint32_t num_commands, uint32_t num_messages) {
    if (!num_commands) {
        printf("audio: IAcpHal::Connect: numCommands 0 -> E_INVALIDARG (the header requires > 0)\n");
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (self->connected) {
        printf("audio: IAcpHal::Connect -> ACP_E_ALREADY_CONNECTED (this instance is connected)\n");
        fflush(stdout);
        return static_cast<HRESULT>(0x8AC80009u);
    }
    if (num_messages) {
        self->messages = static_cast<AcpMessage*>(calloc(num_messages, sizeof(AcpMessage)));
        if (!self->messages) return E_OUTOFMEMORY;
        self->message_capacity = num_messages;
    }
    self->capacity_commands = num_commands;
    self->queued_commands = 0;
    self->msg_head = 0;
    self->msg_count = 0;
    self->connected = true;
    g_acp_connections++;
    printf("audio: IAcpHal::Connect(commands=%u messages=%u) -> S_OK [real: queues "
           "allocated, ordering honoured]\n",
           num_commands, num_messages);
    fflush(stdout);
    return S_OK;
}

HRESULT acp_disconnect(AcpHal* self) {
    if (!self->connected) {
        printf("audio: IAcpHal::Disconnect -> ACP_E_NOT_CONNECTED\n");
        fflush(stdout);
        return kAcpNotConnected;
    }
    self->connected = false;
    if (g_acp_connections) g_acp_connections--;
    // The header's promise: if a message queue exists and DISCONNECTED was
    // registered for, it is the last message the ACP sends.
    if (self->registered_mask & kAcpMsgDisconnected)
        acp_push_message(self, kAcpMsgDisconnected, 0, 0, 0);
    printf("audio: IAcpHal::Disconnect -> S_OK (queued commands were already completed at "
           "submit)\n");
    fflush(stdout);
    return S_OK;
}

HRESULT acp_submit_command(AcpHal* self, uint32_t command, uint64_t command_id,
                           uint32_t audio_frame, const void* data, uint32_t notification) {
    if (!self->connected) {
        printf("audio: IAcpHal::SubmitCommand -> ACP_E_NOT_CONNECTED (Connect first)\n");
        fflush(stdout);
        return kAcpNotConnected;
    }
    if (command < 1 || command > kAcpCommandCount) {
        printf("audio: IAcpHal::SubmitCommand: command type %u is not one of the %u the header "
               "declares -> ACP_E_INVALID_COMMAND_TYPE\n",
               command, kAcpCommandCount);
        fflush(stdout);
        return kAcpInvalidCommandType;
    }
    if (self->queued_commands >= self->capacity_commands) {
        printf("audio: IAcpHal::SubmitCommand -> ACP_E_QUEUE_FULL (%u of %u in flight)\n",
               self->queued_commands, self->capacity_commands);
        fflush(stdout);
        return kAcpQueueFull;
    }
    say_no_dsp_once();
    self->queued_commands++;

    if (command == kAcpCmdRegisterMessage || command == kAcpCmdUnregisterMessage) {
        // ACP_COMMAND_MESSAGE is a single UINT32 mask of ACP_MESSAGE_TYPE_* bits.
        const uint32_t mask = data ? *static_cast<const uint32_t*>(data) : 0;
        if (command == kAcpCmdRegisterMessage)
            self->registered_mask |= mask;
        else
            self->registered_mask &= ~mask;
    }

    // The notification is the observable half: an APU_ADDRESS the caller holds as
    // a volatile UINT32, set non-zero when the command completes. Map it through
    // the real APU heap rather than touching the address as a host pointer.
    if (notification) {
        void* virt = ApuMapApuAddress(notification);
        if (virt)
            *static_cast<volatile uint32_t*>(virt) = 1;
        else
            printf("audio: IAcpHal::SubmitCommand: notification %08x is not an address this "
                   "layer's APU heap owns -> not written (nothing is invented)\n",
                   notification);
    }

    if (command_id && (self->registered_mask & kAcpMsgCommandCompleted))
        acp_push_message(self, kAcpMsgCommandCompleted, command, command_id, audio_frame);

    // Completed here and now, so the queue drains as fast as it fills.
    self->queued_commands--;
    return S_OK;
}

bool acp_pop_message(AcpHal* self, AcpMessage* out) {
    if (!self->messages || !self->msg_count || !out) return false;
    *out = self->messages[self->msg_head];
    self->msg_head = (self->msg_head + 1) % self->message_capacity;
    self->msg_count--;
    return true;
}

uint32_t acp_get_num_messages(AcpHal* self) { return self->msg_count; }

void acp_release(AcpHal* self) {
    if (!self) return;
    if (self->connected && g_acp_connections) g_acp_connections--;
    free(self->messages);
    delete self;
}

// The one allocation of SHAPE/XMA context arrays the header allows per process.
struct ShapeAllocation {
    bool allocated;
    ShapeContexts desc;
    void* blocks[6];      // what ApuAlloc returned, so ApuFree can take it back
};
ShapeAllocation g_shape_allocation{false, {}, {}};

}  // namespace

// HRESULT AcpHalCreate(IAcpHal** acp) -- acphal.h.
extern "C" HRESULT WINAPI AcpHalCreate(void** acp) {
    if (!acp) return E_POINTER;
    *acp = nullptr;
    auto* self = new AcpHal{};
    if (!self) return E_OUTOFMEMORY;
    self->vtable = ACP_VTBL;
    *acp = self;
    printf("audio: AcpHalCreate -> IAcpHal %p [real: the interface acphal.h declares, six "
           "methods]\n",
           static_cast<void*>(self));
    fflush(stdout);
    return S_OK;
}

// HRESULT AcpHalAllocateShapeContexts(SHAPE_CONTEXTS*) -- acphal.h. The arrays
// come from the non-cached APU heap, which is where the header says they live.
extern "C" HRESULT WINAPI AcpHalAllocateShapeContexts(void* context_arrays) {
    auto* c = static_cast<ShapeContexts*>(context_arrays);
    if (!c) {
        printf("audio: AcpHalAllocateShapeContexts(NULL) -> E_INVALIDARG\n");
        fflush(stdout);
        return E_INVALIDARG;
    }
    if (g_shape_allocation.allocated) {
        printf("audio: AcpHalAllocateShapeContexts -> ACP_E_ALREADY_ALLOCATED (one allocation "
               "per process until AcpHalReleaseShapeContexts)\n");
        fflush(stdout);
        return kAcpAlreadyAllocated;
    }
    const uint32_t counts[6] = {c->numSrcContexts, c->numEqCompContexts, c->numFiltVolContexts,
                                c->numDmaContexts, c->numXmaContexts, c->numPcmContexts};
    const uint32_t maxes[6] = {kMaxOtherContexts, kMaxOtherContexts, kMaxOtherContexts,
                               kMaxOtherContexts, kMaxXmaContexts, kMaxPcmContexts};
    for (int i = 0; i < 6; i++) {
        if (counts[i] > maxes[i]) {
            printf("audio: AcpHalAllocateShapeContexts: context %d count %u exceeds the "
                   "header's maximum %u -> E_INVALIDARG\n",
                   i, counts[i], maxes[i]);
            fflush(stdout);
            return E_INVALIDARG;
        }
    }
    // "If numSrcContexts is non-zero, or numPcmContexts is non-zero, then
    // numSrcContexts must equal numXmaContexts + numPcmContexts."
    if ((c->numSrcContexts || c->numPcmContexts) &&
        c->numSrcContexts != c->numXmaContexts + c->numPcmContexts) {
        printf("audio: AcpHalAllocateShapeContexts: numSrcContexts %u != numXmaContexts %u + "
               "numPcmContexts %u -> E_INVALIDARG\n",
               c->numSrcContexts, c->numXmaContexts, c->numPcmContexts);
        fflush(stdout);
        return E_INVALIDARG;
    }

    void** fields[6] = {&c->srcContextArray, &c->eqCompContextArray, &c->filtVolContextArray,
                        &c->dmaContextArray, &c->xmaContextArray, &c->pcmContextArray};
    uint32_t* apu_fields[6] = {&c->apuSrcContextArray, &c->apuEqCompContextArray,
                               &c->apuFiltVolContextArray, &c->apuDmaContextArray,
                               &c->apuXmaContextArray, &c->apuPcmContextArray};
    uint64_t total = 0;
    for (int i = 0; i < 6; i++) {
        if (!counts[i]) continue;
        void* va = nullptr;
        uint32_t pa = 0;
        const HRESULT hr = ApuAlloc(&va, &pa, counts[i] * kContextBytes[i], 256,
                                    APU_ALLOC_NONCACHED);
        if (FAILED(hr)) {
            printf("audio: AcpHalAllocateShapeContexts: %u x %u bytes from the non-cached heap "
                   "failed -> E_OUTOFMEMORY (rolling back)\n",
                   counts[i], kContextBytes[i]);
            fflush(stdout);
            for (int j = 0; j < i; j++) {
                if (g_shape_allocation.blocks[j]) ApuFree(g_shape_allocation.blocks[j]);
                g_shape_allocation.blocks[j] = nullptr;
            }
            return E_OUTOFMEMORY;
        }
        memset(va, 0, counts[i] * kContextBytes[i]);   // contexts start zeroed
        *fields[i] = va;
        *apu_fields[i] = pa;
        g_shape_allocation.blocks[i] = va;
        total += counts[i] * kContextBytes[i];
    }
    g_shape_allocation.desc = *c;
    g_shape_allocation.allocated = true;
    printf("audio: AcpHalAllocateShapeContexts -> S_OK [real: %llu bytes of context arrays on "
           "the non-cached APU heap; src=%u eq=%u fv=%u dma=%u xma=%u pcm=%u]\n",
           static_cast<unsigned long long>(total), counts[0], counts[1], counts[2], counts[3],
           counts[4], counts[5]);
    fflush(stdout);
    return S_OK;
}

// HRESULT AcpHalReleaseShapeContexts(void) -- acphal.h. Cannot run while a
// connection to the ACP exists; the arrays go back to the APU heap.
extern "C" HRESULT WINAPI AcpHalReleaseShapeContexts(void) {
    if (!g_shape_allocation.allocated) {
        printf("audio: AcpHalReleaseShapeContexts -> ACP_E_NOT_ALLOCATED\n");
        fflush(stdout);
        return kAcpNotAllocated;
    }
    if (g_acp_connections) {
        printf("audio: AcpHalReleaseShapeContexts -> ACP_E_STILL_CONNECTED (%u live connection(s))\n",
               g_acp_connections);
        fflush(stdout);
        return kAcpStillConnected;
    }
    for (void* b : g_shape_allocation.blocks)
        if (b) ApuFree(b);
    g_shape_allocation = ShapeAllocation{false, {}, {}};
    printf("audio: AcpHalReleaseShapeContexts -> S_OK [real: context arrays freed back to the "
           "APU heap]\n");
    fflush(stdout);
    return S_OK;
}

// The IAcpHal vtable, in acphal.h's declaration order. There are no IUnknown
// methods in this interface -- its own Release is method 5 -- so the order is
// exactly: Connect, Disconnect, SubmitCommand, PopMessage, GetNumMessages,
// Release. Filled at load time, so any export call finds it ready.
struct AcpVtableInit {
    AcpVtableInit() {
        ACP_VTBL[0] = reinterpret_cast<const void*>(&acp_connect);
        ACP_VTBL[1] = reinterpret_cast<const void*>(&acp_disconnect);
        ACP_VTBL[2] = reinterpret_cast<const void*>(&acp_submit_command);
        ACP_VTBL[3] = reinterpret_cast<const void*>(&acp_pop_message);
        ACP_VTBL[4] = reinterpret_cast<const void*>(&acp_get_num_messages);
        ACP_VTBL[5] = reinterpret_cast<const void*>(&acp_release);
    }
};
AcpVtableInit g_acp_vtable_init;

// The host must be able to load these DLLs for a single unrelated export (each
// .def ships its own subset), so there is nothing else to initialise here.
BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }