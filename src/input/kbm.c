/* SPDX-License-Identifier: GPL-3.0-only */
/* The system keyboard and mouse libraries are loaded at run time: if either is
 * unavailable the controller keeps working as before. Loading and data layouts
 * follow what RetroArch PS4 (GPL-3.0) and OrbisDesk (LGPL-2.1-or-later) do on
 * consoles; keyboard types come from the OpenOrbis headers. */
#include "kbm.h"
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
#define SMOOTH_US 12000.0f
#define STILL_SPEED 40.0f
#define WHEEL_PULSE_US UINT64_C(80000)

static int (*mouse_read)(int32_t, MouseData *, int32_t);
static int (*keyboard_read)(int32_t, OrbisKeyboardData *);
static int32_t mouse = -1, keyboard = -1;
static bool opened;

static OrbisKeyboardData keys;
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

static void open_devices(void)
{
    int32_t user = -1;
    if (sceUserServiceGetInitialUser(&user) < 0) return;
    opened = true; /* once per process */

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
    int (*keyboard_open)(int32_t, int32_t, int32_t, void *) =
        (int (*)(int32_t, int32_t, int32_t, void *))symbol(module, "sceKeyboardOpen");
    int (*privilege)(int) = (int (*)(int))symbol(module, "sceKeyboardSetProcessPrivilege");
    int (*get_handle)(int32_t, int32_t, int32_t) =
        (int (*)(int32_t, int32_t, int32_t))symbol(module, "sceKeyboardGetHandle");
    keyboard_read = (int (*)(int32_t, OrbisKeyboardData *))symbol(module, "sceKeyboardReadState");
    if (keyboard_init && keyboard_open && keyboard_read) {
        keyboard_init();
        if (privilege) privilege(1);
        keyboard = keyboard_open(user, 0, 0, NULL);
        if (keyboard < 0 && get_handle) keyboard = get_handle(user, 0, 0);
    }
    printf("XCloud4 kbm: mouse=%d keyboard=%d\n", mouse, keyboard);
}

static bool key(uint16_t usage)
{
    for (unsigned i = 0; i < 32; ++i)
        if ((int32_t)i < keys.nkeys && keys.keycodes[i] == usage) return true;
    return false;
}

#define KEY_LETTER(c) ((uint16_t)(0x04 + ((c) - 'A')))

void x4_kbm_poll(uint64_t now_us)
{
    if (!opened) open_devices();
    now = now_us;
    float dt = previous_us && now_us > previous_us ? (float)(now_us - previous_us) : 1000.0f;
    previous_us = now_us;
    if (dt < 1000.0f) dt = 1000.0f;
    if (dt > 100000.0f) dt = 100000.0f;

    int32_t dx = 0, dy = 0, wheel = 0;
    mouse_latched = 0;
    if (mouse >= 0) {
        static MouseData samples[MOUSE_SAMPLES];
        int got = mouse_read(mouse, samples, MOUSE_SAMPLES);
        for (int i = 0; i < got && i < MOUSE_SAMPLES; ++i) {
            if (!samples[i].connected || (samples[i].buttons & MOUSE_INTERCEPTED)) {
                mouse_held = 0;
                continue;
            }
            dx += samples[i].x;
            dy += samples[i].y;
            wheel += samples[i].wheel;
            mouse_held = samples[i].buttons;
            mouse_latched |= samples[i].buttons; /* keeps very short clicks */
        }
    }
    if (wheel > 0) wheel_up_until = now_us + WHEEL_PULSE_US;
    if (wheel < 0) wheel_down_until = now_us + WHEEL_PULSE_US;

    float alpha = dt / (SMOOTH_US + dt);
    speed_x += alpha * ((float)dx * 1000000.0f / dt - speed_x);
    speed_y += alpha * ((float)dy * 1000000.0f / dt - speed_y);

    memset(&keys, 0, sizeof(keys));
    if (keyboard >= 0 && keyboard_read(keyboard, &keys) != 0)
        memset(&keys, 0, sizeof(keys));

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
    if (keys.mods & ORBIS_KEYBOARD_MOD_LEFT_SHIFT) frame->buttons |= X4_GAMEPAD_L3;
    if (keys.mods & ORBIS_KEYBOARD_MOD_LEFT_CTRL) frame->buttons |= X4_GAMEPAD_B;
}
