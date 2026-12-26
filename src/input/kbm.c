/* SPDX-License-Identifier: GPL-3.0-only */
/* The system keyboard and mouse libraries are loaded at run time: if either is
 * unavailable the controller keeps working as before. Loading and data layouts
 * follow what RetroArch PS4 (GPL-3.0) and OrbisDesk (LGPL-2.1-or-later) do on
 * consoles; keyboard types come from the OpenOrbis headers. */
#include "kbm.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <orbis/libkernel.h>
#include <orbis/UserService.h>
#include <orbis/_types/keyboard.h>

typedef struct {
    uint64_t timestamp;
    bool connected;
    uint32_t buttons;
    int32_t x, y, wheel, tilt;
    uint8_t reserve[8];
} MouseData;
typedef struct { uint8_t behavior; uint8_t reserve[7]; } MouseOpenParam;

enum { MOUSE_SAMPLES = 64, MOUSE_LEFT = 1, MOUSE_RIGHT = 2, MOUSE_MIDDLE = 4 };
#define MOUSE_INTERCEPTED UINT32_C(0x80000000)

/* Aim tuning. FULL_SPEED: mouse counts per second that push the stick fully at
 * sensitivity 1. ANTI_DEADZONE: games ignore small stick values. */
#define FULL_SPEED 1600.0f
#define ANTI_DEADZONE 0.18f
#define SMOOTH_US 20000.0f
/* USB devices are read on their own thread so a slow read never stalls video. */
#define POLL_US 4000u
#define STACK_BYTES (64u * 1024u)
#define READ_ERRORS_BEFORE_REOPEN 50u
#define DISCONNECTED_BEFORE_REOPEN 500u
#define STILL_SPEED 40.0f
#define WHEEL_PULSE_US UINT64_C(80000)

static int (*mouse_read)(int32_t, MouseData *, int32_t);
static int (*keyboard_read)(int32_t, OrbisKeyboardData *);
static int32_t mouse = -1, keyboard = -1;
static bool started;
static int (*keyboard_open)(int32_t, int32_t, int32_t, void *);
static int (*keyboard_close)(int32_t);
static int (*keyboard_get_handle)(int32_t, int32_t, int32_t);
static int32_t user = -1;

/* State shared between the reader thread and the main loop, under `gate`. */
typedef struct {
    uint8_t down[32], tapped[32]; /* one bit per USB HID usage */
    uint32_t mods, mods_tapped;
    uint32_t mouse_held, mouse_latched;
    int32_t dx, dy, wheel;
} Input;
static atomic_flag gate = ATOMIC_FLAG_INIT;
static Input shared;

/* Main loop only: what was consumed for this frame. */
static Input frame_input;
static uint32_t mouse_held, mouse_latched;
static float speed_x, speed_y, sensitivity = 1.0f;
static uint64_t previous_us, wheel_up_until, wheel_down_until, now;
static bool slower_held, faster_held;

static int load(const char *name)
{
    const char *word = sceKernelGetFsSandboxRandomWord();
    char path[128];
    snprintf(path, sizeof(path), "/%s/common/lib/%s", word ? word : "system", name);
    int module = (int)sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
    if (module < 0) {
        snprintf(path, sizeof(path), "/system/common/lib/%s", name);
        module = (int)sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
    }
    return module;
}

static void *symbol(int module, const char *name)
{
    void *address = NULL;
    if (module < 0 || sceKernelDlsym(module, name, &address) != 0) return NULL;
    return address;
}

static void lock(void)
{
    while (atomic_flag_test_and_set_explicit(&gate, memory_order_acquire)) sceKernelUsleep(50);
}

static void unlock(void) { atomic_flag_clear_explicit(&gate, memory_order_release); }

static void open_keyboard(void)
{
    keyboard = keyboard_open(user, 0, 0, NULL);
    if (keyboard < 0 && keyboard_get_handle) keyboard = keyboard_get_handle(user, 0, 0);
}

static void open_devices(void)
{
    int module = load("libSceMouse.sprx");
    int (*mouse_init)(void) = (int (*)(void))symbol(module, "sceMouseInit");
    int (*mouse_open)(int32_t, int32_t, int32_t, MouseOpenParam *) =
        (int (*)(int32_t, int32_t, int32_t, MouseOpenParam *))symbol(module, "sceMouseOpen");
    mouse_read = (int (*)(int32_t, MouseData *, int32_t))symbol(module, "sceMouseRead");
    if (mouse_init && mouse_open && mouse_read) {
        MouseOpenParam merged = {.behavior = 1}; /* all mice feed one handle */
        mouse_init();
        mouse = mouse_open(user, 0, 0, &merged);
    }

    module = load("libSceKeyboard.sprx");
    int (*keyboard_init)(void) = (int (*)(void))symbol(module, "sceKeyboardInit");
    keyboard_open = (int (*)(int32_t, int32_t, int32_t, void *))symbol(module, "sceKeyboardOpen");
    keyboard_close = (int (*)(int32_t))symbol(module, "sceKeyboardClose");
    int (*privilege)(int) = (int (*)(int))symbol(module, "sceKeyboardSetProcessPrivilege");
    keyboard_get_handle =
        (int (*)(int32_t, int32_t, int32_t))symbol(module, "sceKeyboardGetHandle");
    keyboard_read = (int (*)(int32_t, OrbisKeyboardData *))symbol(module, "sceKeyboardReadState");
    if (keyboard_init && keyboard_open && keyboard_read) {
        keyboard_init();
        if (privilege) privilege(1);
        open_keyboard();
    } else keyboard_read = NULL;
    printf("XCloud4 kbm: mouse=%d keyboard=%d\n", mouse, keyboard);
}

static void read_mouse(void)
{
    static MouseData samples[MOUSE_SAMPLES];
    static uint32_t held;
    if (mouse < 0) return;
    int got = mouse_read(mouse, samples, MOUSE_SAMPLES);
    if (got <= 0) return;
    int32_t dx = 0, dy = 0, wheel = 0;
    uint32_t latched = 0;
    for (int i = 0; i < got && i < MOUSE_SAMPLES; ++i) {
        if (!samples[i].connected || (samples[i].buttons & MOUSE_INTERCEPTED)) {
            held = 0;
            continue;
        }
        dx += samples[i].x;
        dy += samples[i].y;
        wheel += samples[i].wheel;
        held = samples[i].buttons;
        latched |= held; /* keeps very short clicks */
    }
    lock();
    shared.dx += dx;
    shared.dy += dy;
    shared.wheel += wheel;
    shared.mouse_held = held;
    shared.mouse_latched |= latched;
    unlock();
}

static void release_keys(void)
{
    lock();
    memset(shared.down, 0, sizeof(shared.down));
    shared.mods = 0;
    unlock();
}

static void read_keyboard(void)
{
    static unsigned errors, disconnected, waiting;
    if (!keyboard_read) return;
    if (keyboard < 0) {
        if (++waiting >= 250) { waiting = 0; open_keyboard(); } /* about once a second */
        return;
    }
    OrbisKeyboardData data;
    memset(&data, 0, sizeof(data));
    bool reopen = false;
    if (keyboard_read(keyboard, &data) != 0) {
        /* A single failed read keeps the keys as they were. */
        reopen = ++errors >= READ_ERRORS_BEFORE_REOPEN;
    } else if (!data.unk1) { /* "connected" */
        errors = 0;
        release_keys();
        reopen = ++disconnected >= DISCONNECTED_BEFORE_REOPEN;
    } else {
        errors = disconnected = 0;
        uint8_t down[32] = {0};
        int32_t count = data.nkeys > 32 ? 32 : data.nkeys;
        for (int32_t i = 0; i < count; ++i) {
            uint16_t usage = data.keycodes[i];
            /* 1..3 is the USB "too many keys" report: keep the previous state. */
            if (usage >= 1 && usage <= 3) return;
            if (usage > 3 && usage < 256) down[usage >> 3] |= (uint8_t)(1u << (usage & 7));
        }
        lock();
        for (unsigned i = 0; i < 32; ++i) {
            shared.down[i] = down[i];
            shared.tapped[i] |= down[i];
        }
        shared.mods = data.mods;
        shared.mods_tapped |= data.mods;
        unlock();
    }
    if (reopen) {
        errors = disconnected = 0;
        release_keys();
        if (keyboard_close) keyboard_close(keyboard);
        open_keyboard();
    }
}

static void *reader(void *unused)
{
    (void)unused;
    open_devices();
    for (;;) { /* lives as long as the application */
        read_mouse();
        read_keyboard();
        sceKernelUsleep(POLL_US);
    }
    return NULL;
}

static void start_reader(void)
{
    if (sceUserServiceGetInitialUser(&user) < 0) return;
    started = true; /* once per process */
    OrbisPthread thread;
    OrbisPthreadAttr attr;
    if (scePthreadAttrInit(&attr)) return;
    if (!scePthreadAttrSetstacksize(&attr, STACK_BYTES) &&
        !scePthreadCreate(&thread, &attr, reader, NULL, "x4-kbm"))
        (void)scePthreadDetach(thread);
    (void)scePthreadAttrDestroy(&attr);
}

static bool key(uint16_t usage)
{
    return usage < 256 &&
        ((frame_input.down[usage >> 3] | frame_input.tapped[usage >> 3]) & (1u << (usage & 7)));
}

#define KEY_LETTER(c) ((uint16_t)(0x04 + ((c) - 'A')))

void x4_kbm_poll(uint64_t now_us)
{
    if (!started) start_reader();
    now = now_us;
    float dt = previous_us && now_us > previous_us ? (float)(now_us - previous_us) : 1000.0f;
    previous_us = now_us;
    if (dt < 1000.0f) dt = 1000.0f;
    if (dt > 100000.0f) dt = 100000.0f;

    lock();
    frame_input = shared;
    shared.dx = shared.dy = shared.wheel = 0;
    shared.mouse_latched = shared.mouse_held;
    memset(shared.tapped, 0, sizeof(shared.tapped));
    shared.mods_tapped = 0;
    unlock();
    int32_t dx = frame_input.dx, dy = frame_input.dy, wheel = frame_input.wheel;
    mouse_held = frame_input.mouse_held;
    mouse_latched = frame_input.mouse_latched;

    if (wheel > 0) wheel_up_until = now_us + WHEEL_PULSE_US;
    if (wheel < 0) wheel_down_until = now_us + WHEEL_PULSE_US;

    float alpha = dt / (SMOOTH_US + dt);
    speed_x += alpha * ((float)dx * 1000000.0f / dt - speed_x);
    speed_y += alpha * ((float)dy * 1000000.0f / dt - speed_y);

    /* F2 / F3: slower / faster aim. */
    bool slower = key(ORBIS_KEYBOARD_KEY_F2), faster = key(ORBIS_KEYBOARD_KEY_F3);
    if (slower && !slower_held && sensitivity > 0.3f) sensitivity /= 1.25f;
    if (faster && !faster_held && sensitivity < 6.0f) sensitivity *= 1.25f;
    slower_held = slower;
    faster_held = faster;
}

void x4_kbm_apply(X4GamepadFrame *frame)
{
    if (!frame || !frame->connected) return;

    int x = (key(KEY_LETTER('D')) ? 1 : 0) - (key(KEY_LETTER('A')) ? 1 : 0);
    int y = (key(KEY_LETTER('W')) ? 1 : 0) - (key(KEY_LETTER('S')) ? 1 : 0);
    if (x || y) {
        int reach = x && y ? 23170 : 32767;
        frame->left_x = (int16_t)(x * reach);
        frame->left_y = (int16_t)(y * reach);
    }

    float speed = __builtin_sqrtf(speed_x * speed_x + speed_y * speed_y);
    if (speed > STILL_SPEED) {
        float push = ANTI_DEADZONE +
            (1.0f - ANTI_DEADZONE) * speed * sensitivity / FULL_SPEED;
        if (push > 1.0f) push = 1.0f;
        frame->right_x = (int16_t)(speed_x / speed * push * 32767.0f);
        frame->right_y = (int16_t)(-speed_y / speed * push * 32767.0f);
    }

    uint32_t buttons = mouse_held | mouse_latched;
    if (buttons & MOUSE_LEFT) frame->right_trigger = 65535;
    if (buttons & MOUSE_RIGHT) frame->left_trigger = 65535;
    if (buttons & MOUSE_MIDDLE) frame->buttons |= X4_GAMEPAD_R3;
    if (now < wheel_up_until) frame->buttons |= X4_GAMEPAD_LB;
    if (now < wheel_down_until) frame->buttons |= X4_GAMEPAD_RB;

    static const struct { uint16_t usage, button; } map[] = {
        {0x2c, X4_GAMEPAD_A},                          /* Space */
        {ORBIS_KEYBOARD_KEY_RETURN, X4_GAMEPAD_A},
        {KEY_LETTER('C'), X4_GAMEPAD_B},
        {ORBIS_KEYBOARD_KEY_BACKSPACE, X4_GAMEPAD_B},
        {KEY_LETTER('R'), X4_GAMEPAD_X},
        {KEY_LETTER('E'), X4_GAMEPAD_X},
        {0x1e, X4_GAMEPAD_Y},                          /* 1 */
        {KEY_LETTER('Q'), X4_GAMEPAD_LB},
        {KEY_LETTER('F'), X4_GAMEPAD_RB},
        {KEY_LETTER('V'), X4_GAMEPAD_R3},
        {ORBIS_KEYBOARD_KEY_ESCAPE, X4_GAMEPAD_MENU},
        {ORBIS_KEYBOARD_KEY_TAB, X4_GAMEPAD_VIEW},
        {ORBIS_KEYBOARD_KEY_F1, X4_GAMEPAD_NEXUS},     /* Xbox button */
        {0x52, X4_GAMEPAD_UP}, {0x51, X4_GAMEPAD_DOWN},
        {0x50, X4_GAMEPAD_LEFT}, {0x4f, X4_GAMEPAD_RIGHT},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); ++i)
        if (key(map[i].usage)) frame->buttons |= map[i].button;
    if ((frame_input.mods | frame_input.mods_tapped) & ORBIS_KEYBOARD_MOD_LEFT_SHIFT) frame->buttons |= X4_GAMEPAD_L3;
    if ((frame_input.mods | frame_input.mods_tapped) & ORBIS_KEYBOARD_MOD_LEFT_CTRL) frame->buttons |= X4_GAMEPAD_B;
}
