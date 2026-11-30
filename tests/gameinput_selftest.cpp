// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Pedro Portela
// gameinput_selftest.cpp -- the game-input shim, driven through its own vtables.
//
// The shim is compiled into this binary (not loaded as a DLL) so the test can
// drive a pad without hardware: SCARAB_GAMEINPUT_TEST opens the test seam that
// the shipped DLL does not have. Every call goes through the published vtable
// position, so a wrong slot order fails here rather than in a title.
//
// What this asserts:
//   * GameInputCreate hands out an IGameInput that answers its own IID
//   * a reading exists, has the gamepad kind, 6 axes, 14 buttons
//   * the state the pad reports arrives through GetGamepadState unchanged
//   * next / previous / temporal read the sample history in the right direction
//   * a reading callback fires on a state change and stops when stopped
//   * device status/battery/rumble are callable with no host pad
//   * a non-gamepad kind refuses instead of pretending
#define SCARAB_GAMEINPUT_TEST
#include "../components/game-input/src/gameinput.cpp"

#include <cstdio>

static int fails = 0;
static int checks = 0;

static void check(bool ok, const char* what) {
    checks++;
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}

// --- the vtables, as published -------------------------------------------------
struct Obj { void** vt; };

typedef HRESULT (*PFN_QI)(Obj*, const GUID*, void**);
typedef ULONG (*PFN_ADDREF)(Obj*);
typedef ULONG (*PFN_RELEASE)(Obj*);
typedef uint32_t (*PFN_U32)(Obj*);
typedef uint64_t (*PFN_U64)(Obj*);
typedef uint64_t (*PFN_SEQ)(Obj*, uint32_t);
typedef void* (*PFN_DEV)(Obj*);
typedef HRESULT (*PFN_GETGP)(Obj*, void*);
typedef uint32_t (*PFN_COUNT)(Obj*);
typedef uint32_t (*PFN_AXES)(Obj*, uint32_t, float*);
typedef uint32_t (*PFN_BTNS)(Obj*, uint32_t, bool*);
typedef HRESULT (*PFN_READING)(Obj*, uint32_t, void*, void**);
typedef HRESULT (*PFN_READING2)(Obj*, void*, uint32_t, void*, void**);
typedef HRESULT (*PFN_TEMPORAL)(Obj*, uint64_t, void*, void**);

static PFN_READING cur_reading(Obj* in) { return (PFN_READING)in->vt[4]; }
static PFN_READING2 next_reading(Obj* in) { return (PFN_READING2)in->vt[5]; }
static PFN_READING2 prev_reading(Obj* in) { return (PFN_READING2)in->vt[6]; }
static PFN_TEMPORAL temporal_reading(Obj* in) { return (PFN_TEMPORAL)in->vt[7]; }

struct GamepadState {
    uint32_t buttons;
    float leftTrigger, rightTrigger, leftX, leftY, rightX, rightY;
};

static int g_callback_hits = 0;
static uint32_t g_callback_buttons = 0;
static void CALLBACK on_reading(uint64_t, void*, void* reading, bool overrun) {
    if (overrun) return;
    Obj* r = (Obj*)reading;
    GamepadState st{};
    if (((PFN_GETGP)r->vt[22])(r, &st) == S_OK) {
        g_callback_hits++;
        g_callback_buttons = st.buttons;
    }
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("== gameinput selftest ==\n");

    void* pv = nullptr;
    HRESULT hr = GameInputCreate(&pv);
    check(hr == S_OK && pv, "GameInputCreate -> the shim");
    Obj* in = (Obj*)pv;

    // QI: the console IID must be served, a foreign one must not
    void* q = nullptr;
    check(((PFN_QI)in->vt[0])(in, &IID_IGAMEINPUT, &q) == S_OK && q == pv,
          "IGameInput answers its own IID");
    check(((PFN_QI)in->vt[0])(in, &IID_IGAMEINPUT_READING, &q) == E_NOINTERFACE,
          "IGameInput does not answer the reading IID");

    // --- a reading out of the box
    Obj* r = nullptr;
    hr = cur_reading(in)(in, KIND_GAMEPAD, nullptr, (void**)&r);
    check(hr == S_OK && r, "GetCurrentReading(gamepad) -> a reading");
    check(((PFN_U32)r->vt[3])(r) == KIND_GAMEPAD, "reading kind is gamepad");
    check(((PFN_COUNT)r->vt[8])(r) == 6, "6 axes (LX, LY, RX, RY, LT, RT)");
    check(((PFN_COUNT)r->vt[10])(r) == 14, "14 buttons");

    // --- the pad's state arrives unchanged
    test_set_pad(GB_A | GB_DPAD_UP, 0.5f, -0.5f, 0.25f, -0.25f, 0.75f, 0.0f);
    Obj* r2 = nullptr;
    check(cur_reading(in)(in, KIND_GAMEPAD, nullptr, (void**)&r2) == S_OK && r2,
          "GetCurrentReading after a state change");
    GamepadState st{};
    check(((PFN_GETGP)r2->vt[22])(r2, &st) == S_OK, "GetGamepadState");
    check(st.buttons == (GB_A | GB_DPAD_UP), "buttons round-trip");
    check(st.leftTrigger == 0.75f && st.leftX == 0.5f && st.leftY == -0.5f,
          "triggers and left stick round-trip");
    float axes[6] = {};
    check(((PFN_AXES)r2->vt[9])(r2, 6, axes) == 6 && axes[0] == 0.5f && axes[4] == 0.75f,
          "GetControllerAxisState matches the gamepad state");
    bool buttons[14] = {};
    check(((PFN_BTNS)r2->vt[11])(r2, 14, buttons) == 14 && buttons[2] && buttons[6],
          "GetControllerButtonState indexes A (2) and DPadUp (6)");

    // --- history: newer and older are the right direction
    check(((PFN_SEQ)r2->vt[4])(r2, KIND_GAMEPAD) > ((PFN_SEQ)r->vt[4])(r, KIND_GAMEPAD),
          "sequence numbers increase");

    Obj* older = nullptr;
    check(prev_reading(in)(in, r2, KIND_GAMEPAD, nullptr, (void**)&older) == S_OK && older,
          "GetPreviousReading returns the older sample");
    check(((PFN_SEQ)older->vt[4])(older, KIND_GAMEPAD) == ((PFN_SEQ)r->vt[4])(r, KIND_GAMEPAD),
          "the previous reading is the one taken before");

    Obj* newer = nullptr;
    check(next_reading(in)(in, r, KIND_GAMEPAD, nullptr, (void**)&newer) == S_OK && newer,
          "GetNextReading returns a newer sample");
    check(((PFN_SEQ)newer->vt[4])(newer, KIND_GAMEPAD) == ((PFN_SEQ)r2->vt[4])(r2, KIND_GAMEPAD),
          "the next reading is the newer one");

    // the newest sample has no successor
    Obj* none = nullptr;
    check(next_reading(in)(in, r2, KIND_GAMEPAD, nullptr, (void**)&none) == (HRESULT)0x838A0003
              && none == nullptr,
          "GetNextReading past the newest -> READING_NOT_FOUND");

    // temporal: at the second reading's timestamp we get something no newer
    Obj* temporal = nullptr;
    const uint64_t ts2 = ((PFN_U64)r2->vt[5])(r2);
    hr = temporal_reading(in)(in, ts2, nullptr, (void**)&temporal);
    check(hr == S_OK && temporal &&
              ((PFN_U64)temporal->vt[5])(temporal) <= ts2,
          "GetTemporalReading respects the timestamp");

    // --- a reading of a kind this shim does not back refuses
    Obj* wrong = nullptr;
    check(cur_reading(in)(in, 0x1 /*raw device report*/, nullptr, (void**)&wrong) == E_NOTIMPL
              && wrong == nullptr,
          "GetCurrentReading(raw report) refuses with E_NOTIMPL");

    // --- callbacks fire on a state change, and stop when stopped
    uint64_t token = 0;
    typedef HRESULT (*PFN_REGREAD)(Obj*, void*, uint32_t, float, void*, void*, uint64_t*);
    hr = ((PFN_REGREAD)in->vt[8])(in, nullptr, KIND_GAMEPAD, 0.0f, nullptr, (void*)&on_reading,
                                  &token);
    check(hr == S_OK && token != 0, "RegisterReadingCallback -> a token");
    g_callback_hits = 0;
    test_set_pad(GB_B, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    Sleep(120);
    check(g_callback_hits > 0 && (g_callback_buttons & GB_B) != 0,
          "a reading callback fired with the new state");

    typedef void (*PFN_STOP)(Obj*, uint64_t);
    ((PFN_STOP)in->vt[12])(in, token);
    const int hits_at_stop = g_callback_hits;
    test_set_pad(GB_X, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    Sleep(120);
    check(g_callback_hits == hits_at_stop, "StopCallback stops delivery");

    // --- the device: status, battery, rumble with no host pad
    Obj* dev = (Obj*)((PFN_DEV)r->vt[6])(r);
    check(dev != nullptr, "reading GetDevice returns the device");
    check(((PFN_U32)dev->vt[4])(dev) == STATUS_CONNECTED, "device status is connected");
    uint8_t battery[20] = {};
    ((void (*)(Obj*, uint8_t*))dev->vt[5])(dev, battery);
    check(battery[0] == 0 && battery[1] == 0, "battery is unknown (zeros) with no host pad");
    const float rumble[4] = {0.5f, 0.25f, 0.0f, 0.0f};
    ((void (*)(Obj*, const void*))dev->vt[10])(dev, rumble);  // must not crash
    check(!((bool (*)(Obj*, uint32_t))dev->vt[7])(dev, 0),
          "no force feedback without a host pad");

    // --- refcounting
    check(((PFN_ADDREF)r->vt[1])(r) == 2, "AddRef");
    check(((PFN_RELEASE)r->vt[2])(r) == 1, "Release back to one");

    // release everything we hold
    Obj* held[6] = {r, r2, older, newer, temporal, dev};
    for (Obj* x : held) {
        if (x) ((PFN_RELEASE)x->vt[2])(x);
    }

    printf("== gameinput selftest: %d checks, %d failures ==\n", checks, fails);
    return fails ? 1 : 0;
}