// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// gameinput: the GDK input runtime the title loads by ordinal 1.
//
// The title imports GameInputCreate by ordinal (GameInput.dll!#1) and calls
// RegisterDeviceCallback(NULL, kind=0x40000, filter=1, enumeration=2, ...)
// right after, so the only export is GameInputCreate. Everything else is
// internal; a slot this file cannot back is refused with an honest error and a
// log line, never a silent success.
//
// WHAT IS REAL
//   Readings. `GameInput.h` (GDK, byte-identical to the PC copy) lists the
//   IGameInputReading methods in vtable order, so the object below is that
//   object, and it is backed by XInput: pad state, triggers and sticks come
//   from a real host controller when one is connected. With no pad the reading
//   is the documented stand-in (a virtual-family gamepad, all zeros) rather
//   than a refusal, because a title that gets no reading cannot run at all.
//   GetCurrentReading / GetNextReading / GetPreviousReading / GetTemporalReading
//   all read from a sample history, so "next" and "previous" mean what the API
//   says they mean. RegisterReadingCallback runs a poll thread that delivers a
//   reading when the state changes.
//   Device status, battery and rumble are XInput facts: a pad's real battery
//   level, real force-feedback capability, and SetRumbleState really drives the
//   motors.
//
// WHAT IS NOT
//   Raw device reports and IOCTL (no raw HID surface here), haptic motors beyond
//   rumble, force-feedback *effects* (constant/periodic effects need the GDK's
//   effect objects), dispatchers and aggregate devices. Each of those refuses by
//   name with the reason. They are listed in docs/notimpl-census.md.

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <new>

namespace {

// --- documented constants ---------------------------------------------------
constexpr uint32_t KIND_GAMEPAD = 0x40000;
// connected + input enabled + output enabled + synchronized (documented bits)
constexpr uint32_t STATUS_CONNECTED = 0x1 | 0x2 | 0x4 | 0x40;

// GameInputGamepadButtons, ascending — also the index order of the controller
// button-state array (the device publishes no separate button-info table).
constexpr uint32_t GB_MENU = 0x0001, GB_VIEW = 0x0002, GB_A = 0x0004, GB_B = 0x0008,
                   GB_X = 0x0010, GB_Y = 0x0020, GB_DPAD_UP = 0x0040,
                   GB_DPAD_DOWN = 0x0080, GB_DPAD_LEFT = 0x0100, GB_DPAD_RIGHT = 0x0200,
                   GB_LEFT_SHOULDER = 0x0400, GB_RIGHT_SHOULDER = 0x0800,
                   GB_LEFT_THUMB = 0x1000, GB_RIGHT_THUMB = 0x2000;
constexpr uint32_t GB_COUNT = 14;

const GUID IID_IUNKNOWN = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const GUID IID_IGAMEINPUT = {0x11be2a7e, 0x4254, 0x445a, {0x9c, 0x09, 0xff, 0xc4, 0x0f, 0x00, 0x69, 0x18}};
const GUID IID_IGAMEINPUT_DEVICE = {0x31dd86fb, 0x4c1b, 0x408a, {0x86, 0x8f, 0x43, 0x9b, 0x3c, 0xd4, 0x71, 0x25}};
const GUID IID_IGAMEINPUT_READING = {0xfbf7f18e, 0x2b5c, 0x4c9a, {0x9d, 0x2e, 0x0b, 0x4e, 0x3a, 0x5f, 0x1c, 0x2a}};

void log(const char* what, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0) {
    printf("gameinput: %s (a=0x%x b=0x%x c=0x%x)\n", what, a, b, c);
    fflush(stdout);
}

bool guid_eq(const GUID* a, const GUID* b) {
    return a && b && a->Data1 == b->Data1 && a->Data2 == b->Data2 && a->Data3 == b->Data3 &&
           memcmp(a->Data4, b->Data4, 8) == 0;
}

uint64_t now_us() {
    // The counter frequency and the origin are fixed for the process. Holding
    // them in one function-local static struct means the C++11 initialisation
    // guard covers them, so this stays correct when callbacks are delivered from
    // another thread.
    struct Clock {
        uint64_t freq;
        uint64_t origin;
        Clock() {
            LARGE_INTEGER f{}, n{};
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&n);
            freq = static_cast<uint64_t>(f.QuadPart);
            origin = static_cast<uint64_t>(n.QuadPart);
        }
    };
    static const Clock clock;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<uint64_t>((static_cast<uint64_t>(now.QuadPart) - clock.origin) *
                                 1000000ULL / clock.freq);
}

// ---------------------------------------------------------------------------
// XInput, loaded by hand: the shim must not depend on an import library, and a
// host without xinput (nearly none) must still load this DLL.
// ---------------------------------------------------------------------------

struct XPad {
    uint16_t buttons;
    uint8_t leftTrigger;
    uint8_t rightTrigger;
    int16_t leftX, leftY, rightX, rightY;
};
struct XState { uint32_t packet; XPad pad; };
struct XCaps { uint8_t type; uint8_t subType; uint16_t flags; XPad pad; struct { uint16_t l, r; } vibration; };
struct XVibration { uint16_t leftMotor, rightMotor; };
struct XBattery { uint8_t type; uint8_t level; };

constexpr uint16_t X_FFB = 0x0001;  // XINPUT_CAPS_FFB_SUPPORTED

// Declared by hand rather than via <xinput.h>: the shim loads the DLL at runtime
// and must not depend on an import library. These signatures are XInput's
// published ABI.
typedef DWORD (WINAPI* PFN_XInputGetState)(DWORD, XState*);
typedef DWORD (WINAPI* PFN_XInputSetState)(DWORD, XVibration*);
typedef DWORD (WINAPI* PFN_XInputGetCapabilities)(DWORD, DWORD, XCaps*);
typedef DWORD (WINAPI* PFN_XInputGetBatteryInformation)(DWORD, BYTE, XBattery*);

struct XInputApi {
    HMODULE mod = nullptr;
    PFN_XInputGetState get = nullptr;
    PFN_XInputSetState set = nullptr;
    PFN_XInputGetCapabilities caps = nullptr;
    PFN_XInputGetBatteryInformation battery = nullptr;
    XInputApi() {
        const char* dlls[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
        for (const char* d : dlls) {
            mod = LoadLibraryA(d);
            if (mod) break;
        }
        if (!mod) {
            log("XInput unavailable; the stand-in gamepad is the only device");
            return;
        }
        get = (PFN_XInputGetState)GetProcAddress(mod, "XInputGetState");
        set = (PFN_XInputSetState)GetProcAddress(mod, "XInputSetState");
        caps = (PFN_XInputGetCapabilities)GetProcAddress(mod, "XInputGetCapabilities");
        battery = (PFN_XInputGetBatteryInformation)GetProcAddress(mod,
                                                                 "XInputGetBatteryInformation");
    }
};

XInputApi& xinput() {
    static XInputApi api;
    return api;
}

// --- pad state, in GameInput terms ------------------------------------------
struct PadState {
    uint32_t buttons;  // GameInputGamepadButtons bits
    float leftTrigger, rightTrigger;
    float leftX, leftY, rightX, rightY;
};

bool pad_equal(const PadState& a, const PadState& b) {
    return a.buttons == b.buttons && a.leftTrigger == b.leftTrigger &&
           a.rightTrigger == b.rightTrigger && a.leftX == b.leftX && a.leftY == b.leftY &&
           a.rightX == b.rightX && a.rightY == b.rightY;
}

uint32_t map_buttons(uint16_t x) {
    uint32_t b = 0;
    if (x & 0x0010) b |= GB_MENU;          // START
    if (x & 0x0020) b |= GB_VIEW;          // BACK
    if (x & 0x1000) b |= GB_A;
    if (x & 0x2000) b |= GB_B;
    if (x & 0x4000) b |= GB_X;
    if (x & 0x8000) b |= GB_Y;
    if (x & 0x0001) b |= GB_DPAD_UP;
    if (x & 0x0002) b |= GB_DPAD_DOWN;
    if (x & 0x0004) b |= GB_DPAD_LEFT;
    if (x & 0x0008) b |= GB_DPAD_RIGHT;
    if (x & 0x0100) b |= GB_LEFT_SHOULDER;
    if (x & 0x0200) b |= GB_RIGHT_SHOULDER;
    if (x & 0x0040) b |= GB_LEFT_THUMB;
    if (x & 0x0080) b |= GB_RIGHT_THUMB;
    return b;
}

// XInput reports -32768..32767 with Y up; GameInput wants -1..1 with Y up too,
// so the thumbstick is a plain scale (no inversion, no deadzone: the API hands
// the title raw positions and lets it decide).
float axis(int16_t v) {
    return v < 0 ? static_cast<float>(v) / 32768.0f : static_cast<float>(v) / 32767.0f;
}

// The host pad, if one is connected. Slot 0 first, then the rest.
int g_pad_slot = -1;

bool sample_host_pad(PadState* out) {
    XInputApi& api = xinput();
    if (!api.get) return false;
    for (DWORD slot = 0; slot < 4; slot++) {
        XState st{};
        if (api.get(slot, &st) != ERROR_SUCCESS) continue;
        g_pad_slot = static_cast<int>(slot);
        out->buttons = map_buttons(st.pad.buttons);
        out->leftTrigger = st.pad.leftTrigger / 255.0f;
        out->rightTrigger = st.pad.rightTrigger / 255.0f;
        out->leftX = axis(st.pad.leftX);
        out->leftY = axis(st.pad.leftY);
        out->rightX = axis(st.pad.rightX);
        out->rightY = axis(st.pad.rightY);
        return true;
    }
    g_pad_slot = -1;
    return false;
}

// The documented stand-in: a virtual-family pad reporting nothing pressed.
PadState virtual_pad() { return PadState{0, 0, 0, 0, 0, 0, 0}; }

#ifdef SCARAB_GAMEINPUT_TEST
// Test seam: the gate script needs a pad that changes without hardware. Only
// compiled into the self-test binary, never into the DLL.
PadState g_test_pad{};
bool g_test_pad_on = false;
void test_set_pad(uint32_t buttons, float lx, float ly, float rx, float ry, float lt, float rt) {
    g_test_pad_on = true;
    g_test_pad = PadState{buttons, lt, rt, lx, ly, rx, ry};
}
#endif

// ---------------------------------------------------------------------------
// the device: one gamepad, backed by the host pad when there is one.
// ---------------------------------------------------------------------------

struct Device { void** vtable; };

// GameInputDeviceInfo, as far as the title is concerned: it must read the same
// fields xcl/VIctory verified at the same offsets (size, vendorId, productId,
// ..., family at 0x60, capabilities at 0x64, supportedInput at 0x68,
// supportedRumbleMotors at 0x6c, then opaque detail). No field past 0x6c is
// claimed -- that is not a layout this shim knows.
struct DeviceInfo {
    uint32_t infoSize;
    uint16_t vendorId;
    uint16_t productId;
    uint16_t revisionNumber;
    uint8_t interfaceNumber;
    uint8_t collectionNumber;
    uint16_t usagePage;
    uint16_t usageId;
    uint16_t hardwareVersion[4];
    uint16_t firmwareVersion[4];
    uint8_t deviceId[32];
    uint8_t deviceRootId[32];
    int32_t deviceFamily;
    uint32_t capabilities;
    uint32_t supportedInput;
    uint32_t supportedRumbleMotors;
    uint8_t rest[896];
};

const DeviceInfo& device_info() {
    static DeviceInfo info = [] {
        DeviceInfo i{};
        i.infoSize = sizeof(DeviceInfo);
        // The honest identity: virtual family, no vendor, a scarab marker.
        memcpy(i.deviceId, "scarab-gamepad", 14);
        memcpy(i.deviceRootId, "scarab-gamepad", 14);
        i.deviceFamily = -1;  // GameInputFamilyVirtual
        i.supportedInput = KIND_GAMEPAD;
        i.supportedRumbleMotors = 0x3;  // low frequency (left) and high (right)
        return i;
    }();
    return info;
}

HRESULT device_qi(Device* This, const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid && (guid_eq(iid, &IID_IUNKNOWN) || guid_eq(iid, &IID_IGAMEINPUT_DEVICE))) {
        *out = This;
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG device_add_ref(Device*) { return 1; }   // the device lives for the process
ULONG device_release(Device*) { return 1; }

const DeviceInfo* device_get_info(Device*) { return &device_info(); }

uint32_t device_get_status(Device*) {
    // The device object exists for the life of the process, so a title always
    // has one gamepad -- the same stand-in the prior art uses when no host pad
    // is plugged in. The log says which it is, once.
    PadState pad{};
    static volatile LONG said = 0;
    if (InterlockedCompareExchange(&said, 1, 0) == 0) {
        printf("gameinput: device status -> connected (%s)\n",
               sample_host_pad(&pad) ? "host pad present" : "stand-in, no host pad");
        fflush(stdout);
    }
    return STATUS_CONNECTED;
}

// documented: void(state). Unknown hardware battery is type 0 (disconnected).
void device_get_battery_state(Device*, uint8_t* state) {
    if (!state) return;
    memset(state, 0, 20);
    XInputApi& api = xinput();
    PadState pad{};
    sample_host_pad(&pad);   // refresh the slot this device is bound to
    if (!api.battery || g_pad_slot < 0) return;   // 0/0 = unknown, the honest answer
    XBattery b{};
    if (api.battery(static_cast<DWORD>(g_pad_slot), 0 /*BATTERY_DEVTYPE_GAMEPAD*/, &b) != ERROR_SUCCESS)
        return;
    // GameInputBatteryState: charge (float), capacity (float), kind (enum),
    // then a status word. XInput gives kind/level; charge is not exposed.
    float* charge = reinterpret_cast<float*>(state);
    float* capacity = charge + 1;
    uint32_t* kind = reinterpret_cast<uint32_t*>(state + 8);
    *charge = 0.0f;
    // level: 0 empty .. 4 full
    *capacity = b.level / 4.0f;
    *kind = (b.type == 1) ? 2u /*wired*/ : 1u /*alkaline/dischargeable*/;
}

HRESULT device_create_force_feedback_effect(Device*, uint32_t motor, const void*, void**) {
    log("IGameInputDevice::CreateForceFeedbackEffect (constant/periodic effects are not "
        "implemented; SetRumbleState is)", motor);
    return E_NOTIMPL;
}

bool device_is_force_feedback_motor_powered_on(Device*, uint32_t motor) {
    XInputApi& api = xinput();
    PadState pad{};
    sample_host_pad(&pad);
    if (!api.caps || g_pad_slot < 0) return false;
    XCaps c{};
    if (api.caps(static_cast<DWORD>(g_pad_slot), 0, &c) != ERROR_SUCCESS) return false;
    return (c.flags & X_FFB) != 0;
}

void device_set_force_feedback_motor_gain(Device*, uint32_t motor, float gain) {
    // XInput has no per-motor gain; a gain applied here would be a lie the
    // caller could never observe. Recorded with the value so the log shows it.
    printf("gameinput: IGameInputDevice::SetForceFeedbackMotorGain(motor=%u, gain=%.3f) -> "
           "recorded (XInput has no motor gain)\n", motor, gain);
    fflush(stdout);
}

HRESULT device_set_haptic_motor_state(Device*, uint32_t motor, const void*) {
    log("IGameInputDevice::SetHapticMotorState (haptic motors are not XInput rumble)", motor);
    return E_NOTIMPL;
}

// GameInputRumbleParams: four floats -- low frequency, high frequency, left
// trigger, right trigger. XInput takes two 16-bit motor speeds.
void device_set_rumble_state(Device*, const void* params) {
    if (!params) return;
    const float* p = static_cast<const float*>(params);
    XInputApi& api = xinput();
    if (!api.set || g_pad_slot < 0) {
        // No host pad: there is nothing to drive. The API's own contract for a
        // device without motors is a no-op, so this is not an error -- but the
        // log says the rumble went nowhere.
        printf("gameinput: SetRumbleState(low=%.3f high=%.3f lt=%.3f rt=%.3f) -> no host pad, "
               "nothing to drive\n", p[0], p[1], p[2], p[3]);
        fflush(stdout);
        return;
    }
    auto to_motor = [](float v) {
        if (v <= 0.0f) return (uint16_t)0;
        if (v >= 1.0f) return (uint16_t)65535;
        return static_cast<uint16_t>(v * 65535.0f);
    };
    XVibration vib{to_motor(p[0]), to_motor(p[1])};
    if (api.set(static_cast<DWORD>(g_pad_slot), &vib) == ERROR_SUCCESS) {
        printf("gameinput: SetRumbleState(low=%.3f high=%.3f lt=%.3f rt=%.3f) -> real "
               "(motors %u/%u; trigger motors have no XInput equivalent)\n",
               p[0], p[1], p[2], p[3], vib.leftMotor, vib.rightMotor);
    } else {
        printf("gameinput: SetRumbleState -> XInputSetState failed, rumble not applied\n");
    }
    fflush(stdout);
}

void device_set_input_synchronization_state(Device*, bool enabled) {
    log("IGameInputDevice::SetInputSynchronizationState (recorded)", enabled ? 1 : 0);
}

void device_send_input_synchronization_hint(Device*) {
    log("IGameInputDevice::SendInputSynchronizationHint (recorded)");
}

void device_power_off(Device*) {
    log("IGameInputDevice::PowerOff (the host pad cannot be powered off from here)");
}

HRESULT device_create_raw_device_report(Device*, uint32_t id, uint32_t kind, void**) {
    log("IGameInputDevice::CreateRawDeviceReport (no raw HID surface)", id, kind);
    return E_NOTIMPL;
}

HRESULT device_get_raw_device_feature(Device*, uint32_t id, void**) {
    log("IGameInputDevice::GetRawDeviceFeature (no raw HID surface)", id);
    return E_NOTIMPL;
}

HRESULT device_set_raw_device_feature(Device*, void*) {
    log("IGameInputDevice::SetRawDeviceFeature (no raw HID surface)");
    return E_NOTIMPL;
}

HRESULT device_send_raw_device_output(Device*, void*) {
    log("IGameInputDevice::SendRawDeviceOutput (no raw HID surface)");
    return E_NOTIMPL;
}

HRESULT device_send_raw_device_output_with_response(Device*, void*, void**) {
    log("IGameInputDevice::SendRawDeviceOutputWithResponse (no raw HID surface)");
    return E_NOTIMPL;
}

HRESULT device_execute_raw_device_io_control(Device*, uint32_t code, size_t in_size, const void*,
                                             size_t out_size, void*, size_t* size) {
    log("IGameInputDevice::ExecuteRawDeviceIoControl (no raw HID surface)", code,
        (uint32_t)in_size, (uint32_t)out_size);
    if (size) *size = 0;
    return E_NOTIMPL;
}

bool device_acquire_exclusive_raw_device_access(Device*, uint64_t timeout) {
    log("IGameInputDevice::AcquireExclusiveRawDeviceAccess (no raw HID surface)",
        (uint32_t)timeout);
    return false;
}

void device_release_exclusive_raw_device_access(Device*) {
    log("IGameInputDevice::ReleaseExclusiveRawDeviceAccess (nothing was acquired)");
}

static const void* DEVICE_VTBL[] = {
    (const void*)&device_qi,        // 0  QueryInterface
    (const void*)&device_add_ref,    // 1  AddRef
    (const void*)&device_release,   // 2  Release
    (const void*)&device_get_info,   // 3  GetDeviceInfo
    (const void*)&device_get_status,  // 4  GetDeviceStatus
    (const void*)&device_get_battery_state,
    (const void*)&device_create_force_feedback_effect,
    (const void*)&device_is_force_feedback_motor_powered_on,
    (const void*)&device_set_force_feedback_motor_gain,
    (const void*)&device_set_haptic_motor_state,
    (const void*)&device_set_rumble_state,
    (const void*)&device_set_input_synchronization_state,
    (const void*)&device_send_input_synchronization_hint,
    (const void*)&device_power_off,
    (const void*)&device_create_raw_device_report,
    (const void*)&device_get_raw_device_feature,
    (const void*)&device_set_raw_device_feature,
    (const void*)&device_send_raw_device_output,
    (const void*)&device_send_raw_device_output_with_response,
    (const void*)&device_execute_raw_device_io_control,
    (const void*)&device_acquire_exclusive_raw_device_access,
    (const void*)&device_release_exclusive_raw_device_access,
};

Device& phantom_device() {
    static Device d{ const_cast<void**>(DEVICE_VTBL) };
    return d;
}

// ---------------------------------------------------------------------------
// the reading object. Vtable order is GameInput.h's IGameInputReading macro
// order, verbatim.
// ---------------------------------------------------------------------------

struct Reading {
    void** vtable;
    volatile LONG refs;
    uint32_t kind;
    uint64_t sequence;
    uint64_t timestamp;
    PadState pad;
};

// Defined with the table below; readings take a pointer to it.
extern const void* READING_VTBL[25];

Reading* make_reading(uint32_t kind, uint64_t sequence, uint64_t timestamp, const PadState& pad) {
    Reading* r = new (std::nothrow) Reading;
    if (!r) return nullptr;
    r->vtable = const_cast<void**>(READING_VTBL);
    r->refs = 1;
    r->kind = kind;
    r->sequence = sequence;
    r->timestamp = timestamp;
    r->pad = pad;
    return r;
}

HRESULT read_qi(Reading* This, const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid && (guid_eq(iid, &IID_IUNKNOWN) || guid_eq(iid, &IID_IGAMEINPUT_READING))) {
        *out = This;
        return S_OK;
    }
    return E_NOINTERFACE;
}
ULONG read_add_ref(Reading* This) {
    return static_cast<ULONG>(InterlockedIncrement(&This->refs));
}
ULONG read_release(Reading* This) {
    LONG r = InterlockedDecrement(&This->refs);
    if (r == 0) delete This;
    return static_cast<ULONG>(r);
}

uint32_t read_kind(Reading* This) { return This->kind; }
uint64_t read_sequence(Reading* This, uint32_t /*kind*/) { return This->sequence; }
uint64_t read_timestamp(Reading* This) { return This->timestamp; }
void* read_device(Reading*) { return &phantom_device(); }

// no raw report backs this reading
HRESULT read_raw_report(Reading*, void**) { return E_NOTIMPL; }

// axes: left X, left Y, right X, right Y, left trigger, right trigger
constexpr uint32_t AXIS_COUNT = 6;
uint32_t read_axis_count(Reading*) { return AXIS_COUNT; }
uint32_t read_axis_state(Reading* This, uint32_t count, float* out) {
    if (!out) return 0;
    const float axes[AXIS_COUNT] = {This->pad.leftX, This->pad.leftY, This->pad.rightX,
                                    This->pad.rightY, This->pad.leftTrigger,
                                    This->pad.rightTrigger};
    const uint32_t n = count < AXIS_COUNT ? count : AXIS_COUNT;
    for (uint32_t i = 0; i < n; i++) out[i] = axes[i];
    return n;
}

uint32_t read_button_count(Reading*) { return GB_COUNT; }
uint32_t read_button_state(Reading* This, uint32_t count, bool* out) {
    if (!out) return 0;
    const uint32_t n = count < GB_COUNT ? count : GB_COUNT;
    for (uint32_t i = 0; i < n; i++) out[i] = (This->pad.buttons & (1u << i)) != 0;
    return n;
}

// A gamepad reading has no switches, keys, touches, motion or wheel state. The
// counts are the documented answer (zero) rather than a refusal; the state
// getters zero the caller's struct and say so in the log, once.
uint32_t read_zero_count(Reading*) { return 0; }
uint32_t read_zero_state(Reading*, uint32_t, void*) { return 0; }

void log_once(const char* what) {
    static const char* seen[8] = {};
    static unsigned n = 0;
    for (unsigned i = 0; i < n; i++)
        if (seen[i] == what) return;
    if (n < 8) seen[n++] = what;
    log(what);
}

HRESULT read_key_state(Reading*, uint32_t count, void* out) {
    if (count && out) memset(out, 0, static_cast<size_t>(count) * 12);  // GameInputKeyState
    log_once("IGameInputReading::GetKeyState -> empty (this reading is a gamepad)");
    return S_OK;
}
HRESULT read_mouse_state(Reading*, void* out) {
    if (out) memset(out, 0, 56);  // GameInputMouseState
    log_once("IGameInputReading::GetMouseState -> zeros (this reading is a gamepad)");
    return S_OK;
}
HRESULT read_touch_state(Reading*, uint32_t count, void* out) {
    if (count && out) memset(out, 0, static_cast<size_t>(count) * 32);
    log_once("IGameInputReading::GetTouchState -> empty (this reading is a gamepad)");
    return S_OK;
}
HRESULT read_motion_state(Reading*, void* out) {
    if (out) memset(out, 0, 40);  // GameInputMotionState
    log_once("IGameInputReading::GetMotionState -> zeros (this reading is a gamepad)");
    return S_OK;
}

HRESULT read_gamepad_state(Reading* This, void* out) {
    if (!out) return E_POINTER;
    // GameInputGamepadState: buttons (u32), then six floats in this order.
    struct GamepadState {
        uint32_t buttons;
        float leftTrigger, rightTrigger, leftThumbstickX, leftThumbstickY,
            rightThumbstickX, rightThumbstickY;
    } st{};
    st.buttons = This->pad.buttons;
    st.leftTrigger = This->pad.leftTrigger;
    st.rightTrigger = This->pad.rightTrigger;
    st.leftThumbstickX = This->pad.leftX;
    st.leftThumbstickY = This->pad.leftY;
    st.rightThumbstickX = This->pad.rightX;
    st.rightThumbstickY = This->pad.rightY;
    memcpy(out, &st, sizeof(st));
    return S_OK;
}

HRESULT read_not_this_kind(Reading*, void* out, const char* what) {
    if (out) memset(out, 0, 16);
    log_once(what);
    return S_OK;
}
HRESULT read_arcade_state(Reading* This, void* out) { return read_not_this_kind(This, out, "GetArcadeStickState -> zeros"); }
HRESULT read_flight_state(Reading* This, void* out) { return read_not_this_kind(This, out, "GetFlightStickState -> zeros"); }
HRESULT read_wheel_state(Reading* This, void* out) { return read_not_this_kind(This, out, "GetRacingWheelState -> zeros"); }
HRESULT read_nav_state(Reading* This, void* out) { return read_not_this_kind(This, out, "GetUiNavigationState -> zeros"); }

const void* READING_VTBL[25] = {
    (const void*)&read_qi,               // 0
    (const void*)&read_add_ref,          // 1
    (const void*)&read_release,          // 2
    (const void*)&read_kind,             // 3  GetInputKind
    (const void*)&read_sequence,         // 4  GetSequenceNumber
    (const void*)&read_timestamp,        // 5  GetTimestamp
    (const void*)&read_device,           // 6  GetDevice
    (const void*)&read_raw_report,       // 7  GetRawReport
    (const void*)&read_axis_count,       // 8
    (const void*)&read_axis_state,       // 9
    (const void*)&read_button_count,     // 10
    (const void*)&read_button_state,     // 11
    (const void*)&read_zero_count,       // 12 GetControllerSwitchCount
    (const void*)&read_zero_state,       // 13 GetControllerSwitchState
    (const void*)&read_zero_count,       // 14 GetKeyCount
    (const void*)&read_key_state,        // 15 GetKeyState
    (const void*)&read_mouse_state,      // 16
    (const void*)&read_zero_count,       // 17 GetTouchCount
    (const void*)&read_touch_state,      // 18
    (const void*)&read_motion_state,     // 19
    (const void*)&read_arcade_state,     // 20
    (const void*)&read_flight_state,     // 21
    (const void*)&read_gamepad_state,    // 22
    (const void*)&read_wheel_state,      // 23
    (const void*)&read_nav_state,        // 24  GetUiNavigationState
};

// ---------------------------------------------------------------------------
// sample history: what next/previous/temporal read from.
// ---------------------------------------------------------------------------
constexpr unsigned HISTORY = 64;
struct Sample { PadState pad; uint64_t sequence; uint64_t timestamp; };
Sample g_history[HISTORY];
unsigned g_history_count = 0;
unsigned g_history_next = 0;
uint64_t g_sequence = 0;
CRITICAL_SECTION g_lock;
INIT_ONCE g_lock_once = INIT_ONCE_STATIC_INIT;
BOOL CALLBACK init_lock(PINIT_ONCE, PVOID, PVOID*) {
    InitializeCriticalSection(&g_lock);
    return TRUE;
}
void lock() { InitOnceExecuteOnce(&g_lock_once, init_lock, nullptr, nullptr); EnterCriticalSection(&g_lock); }
void unlock() { LeaveCriticalSection(&g_lock); }

Sample sample_now() {
    PadState pad;
#ifdef SCARAB_GAMEINPUT_TEST
    if (g_test_pad_on) pad = g_test_pad;
    else if (!sample_host_pad(&pad)) pad = virtual_pad();
#else
    if (!sample_host_pad(&pad)) pad = virtual_pad();
#endif
    Sample s{pad, ++g_sequence, now_us()};
    lock();
    g_history[g_history_next] = s;
    g_history_next = (g_history_next + 1) % HISTORY;
    if (g_history_count < HISTORY) g_history_count++;
    unlock();
    return s;
}

// sample by sequence number, newest first
bool find_newer(uint64_t sequence, Sample* out) {
    lock();
    bool found = false;
    for (unsigned i = 0; i < g_history_count; i++) {
        const unsigned idx = (g_history_next + HISTORY - 1 - i) % HISTORY;
        if (g_history[idx].sequence > sequence) { *out = g_history[idx]; found = true; }
    }
    unlock();
    return found;   // newest that is still newer
}

bool find_older(uint64_t sequence, Sample* out) {
    lock();
    bool found = false;
    for (unsigned i = 0; i < g_history_count; i++) {
        const unsigned idx = (g_history_next + HISTORY - 1 - i) % HISTORY;
        if (g_history[idx].sequence < sequence) { *out = g_history[idx]; found = true; break; }
    }
    unlock();
    return found;
}

bool find_at_time(uint64_t timestamp, Sample* out) {
    lock();
    bool found = false;
    for (unsigned i = 0; i < g_history_count; i++) {
        const unsigned idx = (g_history_next + HISTORY - 1 - i) % HISTORY;
        if (g_history[idx].timestamp <= timestamp) { *out = g_history[idx]; found = true; break; }
    }
    unlock();
    return found;
}

// ---------------------------------------------------------------------------
// the input object: one static instance, alive for the process.
// ---------------------------------------------------------------------------

struct Input { void** vtable; };

typedef void (*ReadingCallback)(uint64_t token, void* context, void* reading,
                               bool overrun);
typedef void (*DeviceCallback)(uint64_t token, void* context, void* device,
                              uint64_t timestamp, uint32_t current_status, uint32_t previous_status);

struct CallbackEntry {
    volatile LONG live;
    uint64_t token;
    uint32_t kind;
    float threshold;
    void* context;
    ReadingCallback cb;
    volatile LONG refs;
};
constexpr unsigned MAX_CALLBACKS = 16;
CallbackEntry g_callbacks[MAX_CALLBACKS];
volatile LONG g_callback_thread_started = 0;

DWORD WINAPI reading_thread(LPVOID) {
    for (;;) {
        // The thread lives for the process, like the objects: the API gives no
        // shutdown hook and a title exit takes the process with it.
        bool any = false;
        for (unsigned i = 0; i < MAX_CALLBACKS; i++)
            if (g_callbacks[i].live) { any = true; break; }
        if (!any) { Sleep(10); continue; }

        const Sample s = sample_now();
        for (unsigned i = 0; i < MAX_CALLBACKS; i++) {
            CallbackEntry& e = g_callbacks[i];
            if (!e.live || !e.cb) continue;
            Sample prev{};
            const bool have_prev = find_older(s.sequence, &prev);
            bool deliver = !have_prev || !pad_equal(prev.pad, s.pad);
            if (!deliver && e.threshold > 0.0f) {
                // analog threshold: any axis moved by more than the threshold
                deliver = std::fabs(s.pad.leftX - prev.pad.leftX) > e.threshold ||
                          std::fabs(s.pad.leftY - prev.pad.leftY) > e.threshold ||
                          std::fabs(s.pad.rightX - prev.pad.rightX) > e.threshold ||
                          std::fabs(s.pad.rightY - prev.pad.rightY) > e.threshold ||
                          std::fabs(s.pad.leftTrigger - prev.pad.leftTrigger) > e.threshold ||
                          std::fabs(s.pad.rightTrigger - prev.pad.rightTrigger) > e.threshold;
            }
            if (!deliver) continue;
            Reading* r = make_reading(e.kind, s.sequence, s.timestamp, s.pad);
            if (!r) continue;
            if (e.live && e.cb) e.cb(e.token, e.context, r, false);
            read_release(r);   // the callback took its own reference if it kept it
        }
        Sleep(8);
    }
    return 0;
}

uint64_t next_token() {
    static uint64_t tokens = 0;
    return ++tokens;
}

HRESULT input_qi(Input* This, const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid && (guid_eq(iid, &IID_IUNKNOWN) || guid_eq(iid, &IID_IGAMEINPUT))) {
        *out = This;
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG input_add_ref(Input*) { return 1; }
ULONG input_release(Input*) { return 1; }

uint64_t input_get_current_timestamp(Input*) { return now_us(); }

// kind checks: only a gamepad is backed
HRESULT reading_for(uint32_t kind, void* device, uint64_t sequence, uint64_t timestamp,
                    const PadState& pad, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (kind != KIND_GAMEPAD) {
        log("GetReading -> E_NOTIMPL (only GameInputKindGamepad is backed)", kind);
        return E_NOTIMPL;
    }
    if (device && device != &phantom_device()) {
        log("GetReading -> DEVICE_NOT_FOUND (not this shim's device)");
        return static_cast<HRESULT>(0x838A0002);  // GAMEINPUT_E_DEVICE_NOT_FOUND
    }
    Reading* r = make_reading(kind, sequence, timestamp, pad);
    if (!r) return E_OUTOFMEMORY;
    *out = r;
    return S_OK;
}

HRESULT input_get_current_reading(Input*, uint32_t kind, void* device, void** out) {
    const Sample s = sample_now();
    return reading_for(kind, device, s.sequence, s.timestamp, s.pad, out);
}

HRESULT input_get_next_reading(Input*, void* reference, uint32_t kind, void* device, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!reference) return E_INVALIDARG;
    const uint64_t ref_seq = static_cast<Reading*>(reference)->sequence;
    Sample s{};
    if (!find_newer(ref_seq, &s)) {
        log("GetNextReading -> READING_NOT_FOUND (no reading newer than the reference)");
        return static_cast<HRESULT>(0x838A0003);
    }
    return reading_for(kind, device, s.sequence, s.timestamp, s.pad, out);
}

HRESULT input_get_previous_reading(Input*, void* reference, uint32_t kind, void* device,
                                   void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!reference) return E_INVALIDARG;
    const uint64_t ref_seq = static_cast<Reading*>(reference)->sequence;
    Sample s{};
    if (!find_older(ref_seq, &s)) {
        log("GetPreviousReading -> REFERENCE_TOO_OLD (no reading older than the reference)");
        return static_cast<HRESULT>(0x838A0004);
    }
    return reading_for(kind, device, s.sequence, s.timestamp, s.pad, out);
}

HRESULT input_get_temporal_reading(Input*, uint64_t timestamp, void* device, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    Sample s{};
    if (!find_at_time(timestamp, &s)) {
        log("GetTemporalReading -> reading not retained for that timestamp",
            (uint32_t)timestamp);
        return static_cast<HRESULT>(0x838A0004);  // REFERENCE_TOO_OLD
    }
    return reading_for(KIND_GAMEPAD, device, s.sequence, s.timestamp, s.pad, out);
}

HRESULT input_register_reading_callback(Input*, void* device, uint32_t kind, float threshold,
                                        void* context, ReadingCallback callback, uint64_t* token) {
    if (!callback) return E_INVALIDARG;
    if (kind != KIND_GAMEPAD) {
        log("RegisterReadingCallback -> E_NOTIMPL (only gamepad readings are backed)", kind);
        return E_NOTIMPL;
    }
    if (device && device != &phantom_device()) return static_cast<HRESULT>(0x838A0002);
    for (unsigned i = 0; i < MAX_CALLBACKS; i++) {
        if (g_callbacks[i].live) continue;
        g_callbacks[i].token = next_token();
        g_callbacks[i].kind = kind;
        g_callbacks[i].threshold = threshold;
        g_callbacks[i].context = context;
        g_callbacks[i].cb = callback;
        InterlockedExchange(&g_callbacks[i].live, 1);
        if (token) *token = g_callbacks[i].token;
        if (InterlockedCompareExchange(&g_callback_thread_started, 1, 0) == 0)
            CreateThread(nullptr, 0, reading_thread, nullptr, 0, nullptr);
        printf("gameinput: RegisterReadingCallback(kind=0x%x, threshold=%.3f) -> real "
               "(poll thread, delivers on state change)\n", kind, threshold);
        fflush(stdout);
        return S_OK;
    }
    log("RegisterReadingCallback -> E_OUTOFMEMORY (no callback slots left)");
    return E_OUTOFMEMORY;
}

HRESULT input_register_device_callback(Input*, void* device, uint32_t kind,
                                      uint32_t filter, uint32_t enumeration,
                                      void* context, DeviceCallback callback,
                                      uint64_t* token) {
    log("IGameInput::RegisterDeviceCallback", kind, filter, enumeration);
    if (!callback) return E_INVALIDARG;
    if (kind != KIND_GAMEPAD) return E_NOTIMPL;
    // The token is only handed out once the registration is going to succeed, so
    // a caller that checks the HRESULT never holds a token for a registration
    // that did not happen.
    const uint64_t t = next_token();
    if (enumeration == 1) {  // async enumeration: no thread to deliver from
        printf("gameinput: async enumeration is not supported (blocking only)\n");
        fflush(stdout);
        return E_NOTIMPL;
    }
    if (enumeration == 2) {  // blocking: deliver the device now
        if (device != nullptr && device != &phantom_device()) {
            log("IGameInput::RegisterDeviceCallback (unknown device)");
            return E_NOTIMPL;
        }
        callback(t, context, &phantom_device(), now_us(),
                 device_get_status(&phantom_device()), 0);
        if (token) *token = t;
        return S_OK;
    }
    return E_NOTIMPL;
}

HRESULT input_register_system_button_callback(Input*, void*, uint32_t, void*, DeviceCallback,
                                             uint64_t* token) {
    log("IGameInput::RegisterSystemButtonCallback (no guide button source)");
    if (token) *token = next_token();
    return E_NOTIMPL;
}

HRESULT input_register_keyboard_layout_callback(Input*, void*, void*, DeviceCallback,
                                               uint64_t* token) {
    log("IGameInput::RegisterKeyboardLayoutCallback (no keyboard device)");
    if (token) *token = next_token();
    return E_NOTIMPL;
}

void input_stop_callback(Input*, uint64_t token) {
    for (unsigned i = 0; i < MAX_CALLBACKS; i++)
        if (g_callbacks[i].live && g_callbacks[i].token == token)
            InterlockedExchange(&g_callbacks[i].live, 0);
}

HRESULT input_unregister_callback(Input*, uint64_t token, uint64_t) {
    input_stop_callback(nullptr, token);
    return S_OK;
}

HRESULT input_create_dispatcher(Input*, void**) {
    log("IGameInput::CreateDispatcher (no dispatcher: callbacks come from the poll thread)");
    return E_NOTIMPL;
}

HRESULT input_create_aggregate_device(Input*, uint32_t kind, void**) {
    log("IGameInput::CreateAggregateDevice (one gamepad, no aggregation)", kind);
    return E_NOTIMPL;
}

HRESULT input_find_device_from_id(Input*, const uint8_t* id, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    // the one documented id this shim publishes
    if (id && memcmp(id, "scarab-gamepad", 14) == 0) {
        *out = &phantom_device();
        return S_OK;
    }
    return static_cast<HRESULT>(0x838A0002);  // DEVICE_NOT_FOUND
}

HRESULT input_find_device_from_object(Input*, void*, void**) {
    log("IGameInput::FindDeviceFromObject (no object model to search)");
    return E_NOTIMPL;
}

HRESULT input_find_device_from_platform_handle(Input*, void*, void**) {
    log("IGameInput::FindDeviceFromPlatformHandle (no platform handles)");
    return E_NOTIMPL;
}

HRESULT input_find_device_from_platform_string(Input*, const wchar_t*, void**) {
    log("IGameInput::FindDeviceFromPlatformString (no platform strings)");
    return E_NOTIMPL;
}

HRESULT input_enable_oem_device_support(Input*, uint16_t vid, uint16_t pid, uint8_t iface,
                                        uint8_t collection) {
    // no OEM features exist on this device; documented no-op
    log("IGameInput::EnableOemDeviceSupport", vid, pid, iface);
    (void)collection;
    return S_OK;
}

void input_set_focus_policy(Input*, uint32_t policy) {
    log("IGameInput::SetFocusPolicy (recorded; input is not gated on focus)", policy);
}

static const void* INPUT_VTBL[] = {
    (const void*)&input_qi,
    (const void*)&input_add_ref,
    (const void*)&input_release,
    (const void*)&input_get_current_timestamp,
    (const void*)&input_get_current_reading,
    (const void*)&input_get_next_reading,
    (const void*)&input_get_previous_reading,
    (const void*)&input_get_temporal_reading,
    (const void*)&input_register_reading_callback,
    (const void*)&input_register_device_callback,
    (const void*)&input_register_system_button_callback,
    (const void*)&input_register_keyboard_layout_callback,
    (const void*)&input_stop_callback,
    (const void*)&input_unregister_callback,
    (const void*)&input_create_dispatcher,
    (const void*)&input_create_aggregate_device,
    (const void*)&input_find_device_from_id,
    (const void*)&input_find_device_from_object,
    (const void*)&input_find_device_from_platform_handle,
    (const void*)&input_find_device_from_platform_string,
    (const void*)&input_enable_oem_device_support,
    (const void*)&input_set_focus_policy,
};

}  // namespace

// ---------------------------------------------------------------------------
// the export
// ---------------------------------------------------------------------------
extern "C" HRESULT WINAPI GameInputCreate(void** out) {
    if (!out) return E_POINTER;
    static Input input{ const_cast<void**>(INPUT_VTBL) };
    *out = &input;
    printf("gameinput: GameInputCreate -> the shim (readings from XInput, reading callbacks on a "
           "poll thread)\n");
    fflush(stdout);
    return S_OK;
}

#ifdef SCARAB_GAMEINPUT_TEST
// Test seam, self-test binary only (see the declaration above).
extern "C" void scarab_gameinput_test_set_pad(uint32_t buttons, float lx, float ly, float rx,
                                              float ry, float lt, float rt) {
    test_set_pad(buttons, lx, ly, rx, ry, lt, rt);
}
extern "C" int scarab_gameinput_test_pad_slot(void) { return g_pad_slot; }
#endif