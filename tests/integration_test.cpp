// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// integration_test.cpp -- end-to-end proof of the bridge + wrapper layer.
//
//   this exe (title side)
//     -> d3d12_xs.dll          the bridge, 116 verified exports, forwards to PC
//          -> PC d3d12.dll      real runtime (here: Wine's)
//     -> d3d12_xs_wrap.dll     loaded by the bridge, wraps the device
//
// The test exercises the console-specific path that the wrapper exists for:
// create a device, then ask for a command list of the console-only type
// D3D12CONS_COMMAND_LIST_TYPE_DMA with the console-only IID
// IID_ID3D12ConsDmaCommandList, and confirm the object that comes back really
// serves that IID.
//
// Compiled against the real d3d12.h so the vtable calls are the genuine ones.
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <cstdio>

// include paths are supplied by the build: components/extension-wrapper and
// components/extension-wrapper/src
#include "console_extensions.h"
#include "iid_console.inc"                  // the console IIDs (proven set)

#include <cstring>

typedef HRESULT (WINAPI *PFN_CreateDevice)(void*, D3D_FEATURE_LEVEL, const IID*, void**);

// One 4-byte word of the destination, as the fill calls left it.
static unsigned expected_word(unsigned i) {
    if (i >= 2 && i < 5) return 0xCAFEBABEu;              // FillMemoryWithPattern, 12 bytes @8
    if (i >= (65540u / 4) && i < (65548u / 4)) return 0x11223344u;  // FillRawBuffer, 8 bytes
    return 0xDEADBEEFu;                                   // FillRawBuffer, whole buffer
}

int main(int argc, char** argv) {
    const char* dll = (argc > 1) ? argv[1] : "d3d12_xs.dll";
    setvbuf(stdout, nullptr, _IONBF, 0);   // unbuffered: output survives a crash
    int failures = 0;
    printf("== integration test ==\n");
    HMODULE h = LoadLibraryA(dll);
    if (!h) { printf("FAIL LoadLibrary(%s) err=%lu\n", dll, GetLastError()); return 2; }
    printf("ok   LoadLibrary(%s)\n", dll);

    auto create = (PFN_CreateDevice)GetProcAddress(h, "D3D12CreateDevice");
    if (!create) { printf("FAIL no D3D12CreateDevice\n"); return 3; }

    void* cdev = nullptr;
    HRESULT hr = create(nullptr, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, &cdev);
    ID3D12Device* dev = (ID3D12Device*)cdev;
    printf("%s D3D12CreateDevice -> 0x%08lx dev=%p\n", SUCCEEDED(hr) ? "ok  " : "FAIL",
           (unsigned long)hr, (void*)dev);
    if (FAILED(hr) || !dev) {
        printf("NOTE: this host has no usable PC D3D12 device (no GPU/WARP), so the\n"
               "      device-level part cannot run here. The bridge log records that the\n"
               "      wrapper layer was found; wrapper_selftest.exe covers the wrapper.\n");
        return 0;
    }

    // 1. the device must hand itself back as the *wrapper*, not the PC object
    ID3D12Device* again = nullptr;
    hr = dev->QueryInterface(IID_ID3D12Device, (void**)&again);
    if (SUCCEEDED(hr) && again == dev)
        printf("ok   device identity preserved across QI (wrapper served it)\n");
    else
        printf("WARN QI returned a different object (%p) - device is unwrapped\n", (void*)again);
    if (again) again->Release();

    // 2. a command allocator, via the generated forwarding
    ID3D12CommandAllocator* alloc = nullptr;
    hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_ID3D12CommandAllocator,
                               (void**)&alloc);
    printf("%s CreateCommandAllocator(COPY) -> 0x%08lx\n", SUCCEEDED(hr) ? "ok  " : "FAIL",
           (unsigned long)hr);

    // 3. THE CONSOLE PATH: console list type + console IID
    void* list = nullptr;
    hr = dev->CreateCommandList(0, (D3D12_COMMAND_LIST_TYPE)D3D12CONS_COMMAND_LIST_TYPE_DMA,
                                alloc, nullptr, IID_ID3D12ConsDmaCommandList, &list);
    printf("%s CreateCommandList(type=CONSOLE_DMA(%d), riid=IID_ID3D12ConsDmaCommandList) -> 0x%08lx\n",
           SUCCEEDED(hr) ? "ok  " : "FAIL", (int)D3D12CONS_COMMAND_LIST_TYPE_DMA,
           (unsigned long)hr);

    if (SUCCEEDED(hr) && list) {
        ID3D12ConsDmaCommandList* dma = nullptr;
        hr = ((IUnknown*)list)->QueryInterface(IID_ID3D12ConsDmaCommandList, (void**)&dma);
        printf("%s returned object serves IID_ID3D12ConsDmaCommandList -> %p\n",
               SUCCEEDED(hr) ? "ok  " : "FAIL", (void*)dma);
        if (dma) {
            // a real console method, with the UMD's alignment rule
            dma->FillRawBuffer(nullptr, 0, 6, 0);    // misaligned -> rejected
            dma->FillRawBuffer(nullptr, 0, 8, 0);    // aligned   -> recorded
            dma->OMSetFrontAndBackStencilRef(1, 2);
            dma->Release();
        }
        // the standard PC view must still work on the same object
        ID3D12GraphicsCommandList* gcl = nullptr;
        hr = ((IUnknown*)list)->QueryInterface(IID_ID3D12GraphicsCommandList, (void**)&gcl);
        printf("%s same object also serves IID_ID3D12GraphicsCommandList -> %p\n",
               SUCCEEDED(hr) ? "ok  " : "FAIL", (void*)gcl);
        if (gcl) {
            ID3D12Device* owner = nullptr;
            if (SUCCEEDED(gcl->GetDevice(IID_ID3D12Device, (void**)&owner)) && owner == dev)
                printf("ok   command list GetDevice returned the wrapper device\n");
            else
                printf("WARN command list GetDevice did not return the wrapper device\n");
            gcl->Release();
        }
        // 4. E2E: FillRawBuffer / FillMemoryWithPattern must actually write.
        //    The value is uploaded and copied by the real PC copy engine, then
        //    read back through a READBACK buffer -- this checks bytes the GPU
        //    produced, not that a function returned.
        {
            ID3D12ConsDmaCommandList* fdma = nullptr;
            ID3D12GraphicsCommandList* fgcl = nullptr;
            ID3D12Resource *dst = nullptr, *rd = nullptr;
            ID3D12CommandQueue* queue = nullptr;
            ID3D12Fence* fence = nullptr;
            HANDLE ev = nullptr;
            const UINT64 kSize = 3ull * 65536ull;

            D3D12_HEAP_PROPERTIES hp = {};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            hp.CreationNodeMask = 1;
            hp.VisibleNodeMask = 1;
            D3D12_HEAP_PROPERTIES hpr = hp;
            hpr.Type = D3D12_HEAP_TYPE_READBACK;

            D3D12_RESOURCE_DESC bd = {};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = kSize;
            bd.Height = 1;
            bd.DepthOrArraySize = 1;
            bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                              D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_ID3D12Resource, (void**)&dst);
            if (SUCCEEDED(hr))
                hr = dev->CreateCommittedResource(&hpr, D3D12_HEAP_FLAG_NONE, &bd,
                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  IID_ID3D12Resource, (void**)&rd);
            if (SUCCEEDED(hr) && dst && rd)
                hr = ((IUnknown*)list)->QueryInterface(IID_ID3D12ConsDmaCommandList, (void**)&fdma);
            if (SUCCEEDED(hr) && fdma)
                hr = ((IUnknown*)list)->QueryInterface(IID_ID3D12GraphicsCommandList, (void**)&fgcl);
            if (SUCCEEDED(hr) && fgcl) {
                D3D12_COMMAND_QUEUE_DESC qd = {};
                qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
                hr = dev->CreateCommandQueue(&qd, IID_ID3D12CommandQueue, (void**)&queue);
            }
            if (SUCCEEDED(hr) && queue)
                hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void**)&fence);
            if (FAILED(hr) || !queue || !fence) {
                printf("FAIL fill test setup (0x%08lx)\n", (unsigned long)hr);
                failures++;
            } else {
                // whole buffer, a partial range at a 4-byte (not 512-byte)
                // offset, and a pattern -- the last is what a misaligned size
                // must refuse, so the call after it changes nothing.
                fdma->FillRawBuffer(dst, 0, kSize, 0xDEADBEEF);
                fdma->FillRawBuffer(dst, 65540, 8, 0x11223344);
                fdma->FillMemoryWithPattern(dst, 8, 12, 0xCAFEBABE);
                fdma->FillMemoryWithPattern(dst, 16, 6, 0x55555555);   // 6 not a multiple of 4

                D3D12_RESOURCE_BARRIER b = {};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = dst;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                fgcl->ResourceBarrier(1, &b);
                fgcl->CopyBufferRegion(rd, 0, dst, 0, kSize);
                fgcl->Close();

                ID3D12CommandList* exec = (ID3D12CommandList*)list;
                queue->ExecuteCommandLists(1, &exec);
                ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                // The queue object is the console's: its table is in the console's
                // order, so a PC-header call to Signal (PC slot 14) lands where the
                // console keeps InsertGpuMarker, and the fence would never advance.
                // Signal through the PC queue behind the wrapper instead -- the same
                // door the layer's own PC-side work uses.
                HMODULE wrap = GetModuleHandleW(L"d3d12_xs_wrap.dll");
                typedef void* (*UnwrapFn)(void*);
                UnwrapFn unwrap =
                    wrap ? (UnwrapFn)(void*)GetProcAddress(wrap, "scarab_wrap_pc_object") : nullptr;
                ID3D12CommandQueue* pcq = unwrap ? (ID3D12CommandQueue*)unwrap(queue) : nullptr;
                bool done = false;
                if (!pcq) {
                    printf("FAIL fill test: no PC queue behind the wrapper\n");
                    failures++;
                } else {
                    pcq->Signal(fence, 1);
                    if (ev && fence->SetEventOnCompletion(1, ev) == S_OK)
                        done = WaitForSingleObject(ev, 30000) == WAIT_OBJECT_0;
                    else
                        done = fence->GetCompletedValue() >= 1;
                }

                void* p = nullptr;
                D3D12_RANGE rr = {0, (SIZE_T)kSize};
                if (!done) {
                    printf("FAIL fill test: the GPU never finished (fence)\n");
                    failures++;
                } else if (FAILED(rd->Map(0, &rr, &p)) || !p) {
                    printf("FAIL fill test: readback Map failed\n");
                    failures++;
                } else {
                    const unsigned* got = (const unsigned*)p;
                    unsigned bad = 0, first = 0;
                    for (unsigned i = 0; i < (unsigned)(kSize / 4); i++)
                        if (got[i] != expected_word(i)) {
                            if (!bad) first = i;
                            bad++;
                        }
                    printf("%s fill: %u words read back from the copy engine, %u wrong\n",
                           bad ? "FAIL" : "ok  ", (unsigned)(kSize / 4), bad);
                    if (bad) {
                        printf("     first wrong word %u: got 0x%08x, want 0x%08x\n",
                               first, got[first], expected_word(first));
                        failures++;
                    }
                    D3D12_RANGE none = {0, 0};
                    rd->Unmap(0, &none);
                }
            }
            if (ev) CloseHandle(ev);
            if (fence) fence->Release();
            if (queue) queue->Release();
            if (fgcl) fgcl->Release();
            if (fdma) fdma->Release();
            if (rd) rd->Release();
            if (dst) dst->Release();
        }
        ((IUnknown*)list)->Release();
    }
    if (alloc) alloc->Release();
    dev->Release();
    printf("== done ==\n");
    return failures ? 1 : 0;
}
