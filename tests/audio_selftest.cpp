// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// audio_selftest.cpp -- the chad.dll (XDSP) surface, driven through its real entry
// points. The shim is compiled into this binary, so the test drives the same code
// the DLL ships.
//
// What this asserts:
//   * connect refuses a null/empty base and a channel count that is not 1 or 2
//   * activate refuses each documented invalid parameter set, and succeeds on a
//     valid one with a zeroed status block
//   * submit refuses a buffer outside the memory registered at connect, and a
//     misaligned one
//   * a valid submit advances the sequence numbers, reports S_OK in the status
//     block, and writes silence to the output block (the stated divergence)
//   * the stream limit is enforced, disconnect refuses while streams are active,
//     and both stale handles are refused instead of dereferenced
#define WIN32_LEAN_AND_MEAN
#include "../components/audio-shim/src/audio_shim.cpp"

#include <cstdio>

static int fails = 0;
static int checks = 0;

static void check(bool ok, const char* what) {
    checks++;
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (!ok) fails++;
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("== audio selftest (chad / XDSP) ==\n");

    constexpr uint32_t kBlock = 512;
    constexpr size_t kBytes = 4096;
    auto* base = static_cast<float*>(VirtualAlloc(nullptr, kBytes, MEM_COMMIT | MEM_RESERVE,
                                                  PAGE_READWRITE));
    check(base != nullptr, "the registered memory block");

    XDspClientHandle client = nullptr;
    check(XDspConnect(nullptr, 0, 0, &client) == E_INVALIDARG && client == nullptr,
          "XDspConnect refuses a null base");
    check(XDspConnect(base, 0, 0, &client) == E_INVALIDARG,
          "XDspConnect refuses a zero-length base");
    check(XDspConnectWithMaximumStreamLimit(base, kBytes, 0, 4, 3, &client) == E_INVALIDARG,
          "XDspConnectWithMaximumStreamLimit refuses channel count 3");
    check(XDspConnect(base, kBytes, 0, &client) == S_OK && client != nullptr,
          "XDspConnect -> a client handle");

    // --- activate: each documented refusal, then the real path ---------------
    XDspActivationParameters p{};
    XDspStatus* status = nullptr;
    XDspStreamHandle stream = nullptr;

    p.type = 0;  // XDspProcessType::None
    p.blockFrameCount = kBlock;
    p.channelCount = 1;
    check(XDspActivate(client, &p, &status, &stream) == E_INVALIDARG && !status && !stream,
          "XDspActivate refuses process type None");
    p.type = XDSP_CONVOLUTION;
    p.blockFrameCount = 777;
    check(XDspActivate(client, &p, &status, &stream) == E_INVALIDARG,
          "XDspActivate refuses a block size that is not 512/1024/2048");
    p.blockFrameCount = kBlock;
    check(XDspActivate(client, &p, &status, &stream) == E_INVALIDARG,
          "XDspActivate refuses convolution without an impulse response");
    p.type = XDSP_FORWARD_FFT;
    p.channelCount = 2;
    check(XDspActivate(client, &p, &status, &stream) == E_INVALIDARG,
          "XDspActivate refuses a stereo FFT stream");
    p.channelCount = 1;
    check(XDspActivate(client, &p, &status, &stream) == S_OK && status && stream,
          "XDspActivate(forward FFT, 512 frames, mono) -> a status block and a stream");
    if (status) {
        check(status->lastSubmittedCommandSequence == 0 &&
                  status->lastProcessedCommandSequence == 0 &&
                  status->firstFailedCommandSequence == 0 && status->result == S_OK,
              "the status block starts zeroed with S_OK");
    }

    // --- submit: the buffer rules are real -----------------------------------
    XDspCommand cmd{};
    uint32_t sequence = 0;
    cmd.beginScale = 1.0f;
    cmd.endScale = 1.0f;
    auto* inside = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(base) + 64);
    cmd.inputBlockBuffer = base;   // registered
    cmd.outputBlockBuffer = inside;
    check(XDspSubmitCommand(stream, &cmd, nullptr) == E_POINTER,
          "XDspSubmitCommand refuses a null sequence pointer");

    auto* outside = static_cast<float*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE,
                                                     PAGE_READWRITE));
    cmd.inputBlockBuffer = outside;
    check(XDspSubmitCommand(stream, &cmd, &sequence) == E_INVALIDARG,
          "XDspSubmitCommand refuses a buffer outside the memory registered at connect");
    cmd.inputBlockBuffer = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(base) + 4);
    check(XDspSubmitCommand(stream, &cmd, &sequence) == E_INVALIDARG,
          "XDspSubmitCommand refuses a misaligned buffer");

    // --- the real path: sequence, status, silence ---------------------------
    cmd.inputBlockBuffer = base;
    for (size_t i = 0; i < kBytes / sizeof(float); i++) base[i] = 1.0f;
    check(XDspSubmitCommand(stream, &cmd, &sequence) == S_OK && sequence == 1,
          "XDspSubmitCommand -> sequence 1");
    bool silent = true;
    for (size_t i = 0; i < (kBlock * sizeof(float)) / sizeof(float); i++)
        if (cmd.outputBlockBuffer[i] != 0.0f) silent = false;
    check(silent, "the output block is silence (the recorded divergence)");
    check(base[0] == 1.0f, "the input block is left untouched");
    check(status && status->lastSubmittedCommandSequence == 1 &&
              status->lastProcessedCommandSequence == 1 && status->result == S_OK &&
              status->firstFailedCommandSequence == 0,
          "the status block reports the command as processed");

    check(XDspSubmitCommandWithEnvelope(stream, &cmd, nullptr, &sequence) == S_OK &&
              sequence == 2,
          "XDspSubmitCommandWithEnvelope -> sequence 2");
    check(XDspSubmitCommandWithEnvelope(stream, &cmd, outside, &sequence) == E_INVALIDARG,
          "the envelope buffer must be inside the registered memory too");

    // --- the stream limit, and disconnect refusing while streams are active --
    XDspClientHandle one = nullptr;
    check(XDspConnectWithMaximumStreamLimit(base, kBytes, 0, 1, 2, &one) == S_OK && one,
          "a client limited to one stream");
    XDspStatus* s1 = nullptr;
    XDspStreamHandle st1 = nullptr;
    XDspActivationParameters q{};
    q.type = XDSP_CONVOLUTION;
    q.blockFrameCount = kBlock;
    q.channelCount = 1;
    static float ir[512];
    q.impulseResponse = ir;
    q.impulseResponseLengthInFloats = 512;
    check(XDspActivate(one, &q, &s1, &st1) == S_OK, "its one stream activates");
    XDspStatus* s2 = nullptr;
    XDspStreamHandle st2 = nullptr;
    check(XDspActivate(one, &q, &s2, &st2) == XDSP_E_NO_DEVICE_RESOURCES && !st2,
          "the second activation is refused with XDSP_E_NO_DEVICE_RESOURCES");
    check(XDspDisconnect(one) == XDSP_E_NOT_ALL_HANDLES_DEACTIVATED,
          "disconnect refuses while a stream is still active");
    check(XDspDeactivate(st1) == S_OK, "deactivate the stream");
    check(XDspDisconnect(one) == S_OK, "disconnect then succeeds");

    // --- stale handles are refused, not dereferenced -------------------------
    check(XDspSubmitCommand(st1, &cmd, &sequence) == E_INVALIDARG,
          "a deactivated stream handle is refused");
    check(XDspActivate(one, &q, &s2, &st2) == E_INVALIDARG,
          "a disconnected client handle is refused");
    check(XDspDeactivate(nullptr) == E_INVALIDARG, "a null stream handle is refused");

    check(XDspDeactivate(stream) == S_OK, "deactivate the first stream");
    check(XDspDisconnect(client) == S_OK, "disconnect the first client");

    // ======================= xapu (XAPU): session and rings ==================
    printf("-- xapu --\n");
    XApuConnectInputParameters in{};
    XApuConnectOutputParameters outp{};
    XApuHandle apu = nullptr;

    in.processType = 0;  // None
    in.maxStreamCount = 2;
    in.maxQueuedCommandsPerStream = 2;
    in.baseDataLength = 4096;
    check(XApuConnect(&in, &outp, &apu) == E_INVALIDARG && !apu,
          "XApuConnect refuses process type None");
    in.processType = XAPU_DECODE_OPUS;
    in.maxStreamCount = 501;
    check(XApuConnect(&in, &outp, &apu) == E_INVALIDARG,
          "XApuConnect refuses maxStreamCount 501");
    in.maxStreamCount = 2;
    in.maxQueuedCommandsPerStream = 17;
    check(XApuConnect(&in, &outp, &apu) == E_INVALIDARG,
          "XApuConnect refuses 17 queued commands per stream");
    in.maxQueuedCommandsPerStream = 2;
    in.baseDataLength = 0;
    check(XApuConnect(&in, &outp, &apu) == E_INVALIDARG,
          "XApuConnect refuses a zero-length base data block");
    in.baseDataLength = 4096;
    in.maxFrameCountPerOutput = 512;
    check(XApuConnect(&in, &outp, &apu) == E_INVALIDARG,
          "XApuConnect refuses a frame count on a DecodeOpus client");
    in.processType = XAPU_CONVERT_PCM;
    in.maxFrameCountPerOutput = 500;
    check(XApuConnect(&in, &outp, &apu) == E_INVALIDARG,
          "XApuConnect refuses maxFrameCountPerOutput 500 for ConvertPCM");

    in.processType = XAPU_DECODE_OPUS;
    in.maxFrameCountPerOutput = 0;
    in.options = XAPU_CONNECT_ENABLE_RESULT_EVENT;
    check(XApuConnect(&in, &outp, &apu) == S_OK && apu && outp.baseData && outp.resultReadyEvent,
          "XApuConnect(DecodeOpus) -> handle, base data and the result event");
    check(outp.baseData && (reinterpret_cast<uintptr_t>(outp.baseData) & 0xF) == 0,
          "the base data block is 16-byte aligned as documented");

    XApuResult res{};
    check(XApuDequeueResult(apu, &res) == XAPU_E_PENDING_RESULTS,
          "XApuDequeueResult with no result -> XAPU_E_PENDING_RESULTS");

    XApuCommandId acmd{};
    acmd.type = XAPU_CMD_PROCESS;
    acmd.streamIndex = 0;
    check(XApuEnqueueCommand(apu, &acmd, nullptr) == XAPU_E_INVALID_STREAM_INDEX,
          "a process command on an inactive stream is refused");
    acmd.type = 99;
    check(XApuEnqueueCommand(apu, &acmd, nullptr) == XAPU_E_INVALID_COMMAND,
          "an undocumented command type is refused");
    acmd.type = XAPU_CMD_ACTIVATE;
    acmd.streamIndex = 7;
    check(XApuEnqueueCommand(apu, &acmd, nullptr) == XAPU_E_INVALID_STREAM_INDEX,
          "a stream index past maxStreamCount is refused");
    acmd.streamIndex = 0;
    uint32_t total_cmds = 0;
    check(XApuEnqueueCommand(apu, &acmd, &total_cmds) == S_OK && total_cmds == 1,
          "activate stream 0 -> total command count 1");
    check(XApuEnqueueCommand(apu, &acmd, &total_cmds) == XAPU_E_ALREADY_ACTIVE,
          "activating the same stream twice -> XAPU_E_ALREADY_ACTIVE");

    // Every command produces one result, the activate included.
    check(XApuGetResultCount(apu, &total_cmds) == 1 && total_cmds == 0,
          "the activate command has one result waiting");
    check(XApuDequeueResult(apu, &res) == S_OK && res.id.type == XAPU_CMD_ACTIVATE &&
              res.errorCode == S_OK,
          "its result carries the command id it was submitted with");
    check(XApuGetResultCount(apu, &total_cmds) == 0 && total_cmds == 1,
          "the result count drains and the session counter advances");

    acmd.type = XAPU_CMD_PROCESS;
    acmd.options = XAPU_OPT_SIGNAL_ON_COMPLETION;
    check(XApuEnqueueCommand(apu, &acmd, &total_cmds) == S_OK && total_cmds == 2,
          "process on the active stream is accepted");
    check(WaitForSingleObject(outp.resultReadyEvent, 500) == WAIT_OBJECT_0,
          "SignalOnCompletion sets the result event");
    check(XApuGetResultCount(apu, &total_cmds) == 1 && total_cmds == 1,
          "the process result is ready, none dequeued yet");
    check(XApuDequeueResult(apu, &res) == S_OK && res.id.streamIndex == 0 &&
              res.id.type == XAPU_CMD_PROCESS && res.errorCode == S_OK &&
              res.state == XAPU_STATE_NEED_MORE_INPUT && res.outputFrameCount == 0 &&
              res.outputDataLength == 0,
          "the process result carries no frames (the recorded divergence)");

    // per-stream queue depth is the documented limit
    acmd.options = 0;
    check(XApuEnqueueCommand(apu, &acmd, nullptr) == S_OK, "process 1 of 2 queued");
    check(XApuEnqueueCommand(apu, &acmd, nullptr) == S_OK, "process 2 of 2 queued");
    check(XApuEnqueueCommand(apu, &acmd, nullptr) == XAPU_E_QUEUE_FULL,
          "a third raises XAPU_E_QUEUE_FULL for that stream");

    XApuUtilization util{};
    check(XApuGetUtilization(XAPU_DECODE_OPUS, 1, &util) == S_OK &&
              util.maximumStreamCount == XAPU_MAX_STREAMS &&
              util.availableStreamCount == XAPU_MAX_STREAMS - 1,
          "XApuGetUtilization reports this layer's pool with one stream active");
    check(XApuGetUtilization(0, 1, &util) == E_INVALIDARG,
          "XApuGetUtilization refuses an undocumented process type");
    check(XApuGetUtilization(XAPU_DECODE_OPUS, 3, &util) == E_INVALIDARG,
          "XApuGetUtilization refuses a channel count that is not 1 or 2");

    check(XApuDisconnect(apu) == XAPU_E_PENDING_RESULTS,
          "disconnect with results still queued reports XAPU_E_PENDING_RESULTS");
    check(XApuGetResultCount(apu, nullptr) == 0,
          "the handle is gone after disconnect (stale handles are not dereferenced)");
    check(XApuDequeueResult(apu, &res) == E_INVALIDARG, "a stale XAPU handle is refused");

    // ===================== AcpHal: the APU heap (real) ======================
    printf("-- acphal / apu heap --\n");
    // apu.h: any APU call before ApuCreateHeap allocates the defaults, and a later
    // ApuCreateHeap must then fail.
    ApuHeapState st{};
    check(ApuHeapGetState(&st, APU_ALLOC_CACHED) == S_OK && st.bytesAllocated == 0 &&
              st.allocationCount == 0 && st.bytesFree == APU_DEFAULT_CACHED,
          "the first APU call allocates the documented default heaps");
    check(ApuCreateHeap(1024 * 1024, 0) == APU_E_HEAP_ALREADY_ALLOCATED,
          "ApuCreateHeap after that -> APU_E_HEAP_ALREADY_ALLOCATED");
    check(ApuCreateHeap(0, 0) == E_INVALIDARG, "ApuCreateHeap refuses a zero cached size");

    void* va1 = nullptr;
    uint32_t pa1 = 0;
    check(ApuAlloc(&va1, &pa1, 1024, 16, APU_ALLOC_CACHED) == S_OK && va1 && pa1,
          "ApuAlloc(1024, align 16) -> a virtual and an APU address");
    check(va1 && (reinterpret_cast<uintptr_t>(va1) & 0xF) == 0 && (pa1 & 0xF) == 0,
          "both views honour the 16-byte alignment");
    check(ApuMapVirtualAddress(va1) == pa1, "ApuMapVirtualAddress returns the same APU address");
    check(ApuMapApuAddress(pa1) == va1, "ApuMapApuAddress returns the same virtual address");
    check(ApuIsVirtualAddressValid(va1, 16), "ApuIsVirtualAddressValid(va, 16) is true");
    check(ApuIsVirtualAddressValid(va1, 32) == ((pa1 % 32) == 0),
          "ApuIsVirtualAddressValid honours the alignment it is asked about");

    void* va2 = nullptr;
    uint32_t pa2 = 0;
    check(ApuAlloc(&va2, &pa2, 2048, 64, APU_ALLOC_CACHED) == S_OK && va2 && pa2 != pa1,
          "a second allocation gets its own block");
    check(ApuMapApuAddress(pa2) == va2 && ApuMapVirtualAddress(va1) == pa1,
          "the two blocks map independently");
    check(ApuHeapGetState(&st, APU_ALLOC_CACHED) == S_OK && st.bytesAllocated == 3072 &&
              st.allocationCount == 2,
          "the heap state counts both blocks");

    void* va3 = nullptr;
    uint32_t pa3 = 0;
    check(ApuAlloc(&va3, &pa3, 64, 3, APU_ALLOC_CACHED) == E_INVALIDARG,
          "ApuAlloc refuses alignment 3 (not a power of two, below 4)");
    check(ApuAlloc(&va3, &pa3, 64, 4, 4) == E_INVALIDARG,
          "ApuAlloc refuses a flag that is neither cached nor non-cached");
    check(ApuAlloc(&va3, &pa3, 0, 4, APU_ALLOC_CACHED) == E_INVALIDARG,
          "ApuAlloc refuses a zero size");

    void* vanc = nullptr;
    uint32_t panc = 0;
    check(ApuAlloc(&vanc, &panc, 256, 4, APU_ALLOC_NONCACHED) == S_OK && vanc && panc,
          "the non-cached heap serves its own allocations");
    check(panc >= APU_NONCACHED_BASE && panc < APU_NONCACHED_BASE + APU_DEFAULT_NONCACHED,
          "its APU address comes from the non-cached address range");
    ApuHeapState stn{};
    check(ApuHeapGetState(&stn, APU_ALLOC_NONCACHED) == S_OK && stn.bytesAllocated == 256 &&
              stn.allocationCount == 1,
          "the non-cached heap's state is separate from the cached one");

    ApuFree(va1);
    check(ApuMapVirtualAddress(va1) == 0 && ApuMapApuAddress(pa1) == nullptr,
          "freeing a block invalidates both views");
    check(!ApuIsVirtualAddressValid(va1, 16), "a freed address is no longer valid");
    ApuFree(va1);   // double free must not unbalance the heap
    check(ApuHeapGetState(&st, APU_ALLOC_CACHED) == S_OK && st.bytesAllocated == 2048 &&
              st.allocationCount == 1,
          "a double free changes nothing");

    void* huge = nullptr;
    uint32_t pahuge = 0;
    const HRESULT hrhuge = ApuAlloc(&huge, &pahuge, APU_DEFAULT_CACHED, 4, APU_ALLOC_CACHED);
    if (hrhuge != E_OUTOFMEMORY || huge || pahuge)
        printf("     huge alloc: hr=0x%08lx va=%p pa=0x%x\n", static_cast<unsigned long>(hrhuge),
               huge, pahuge);
    check(hrhuge == E_OUTOFMEMORY && huge == nullptr && pahuge == 0,
          "an allocation larger than the heap -> E_OUTOFMEMORY, outputs cleared");

    ApuFree(va2);
    ApuFree(vanc);
    check(ApuHeapGetState(&st, APU_ALLOC_CACHED) == S_OK && st.bytesAllocated == 0 &&
              st.allocationCount == 0 && st.maximumBlockSizeAvailable == st.bytesFree,
          "freeing everything coalesces the heap back to one free block");
    check(ApuMapVirtualAddress(va2) == 0, "and no address maps any more");

    VirtualFree(base, 0, MEM_RELEASE);
    VirtualFree(outside, 0, MEM_RELEASE);
    printf("== audio selftest: %d checks, %d failures ==\n", checks, fails);
    return fails ? 1 : 0;
}