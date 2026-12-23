#include "input_host_win32.h"
#include "input_pulse_source.h"
#include "input_keyboard_win32.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include <SDL3/SDL.h>
#include "host_call.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

enum {
    XBOX_DPAD_UP = 0x0001u,
    XBOX_DPAD_DOWN = 0x0002u,
    XBOX_DPAD_LEFT = 0x0004u,
    XBOX_DPAD_RIGHT = 0x0008u,
    XBOX_START = 0x0010u,
    XBOX_BACK = 0x0020u,
    XBOX_LEFT_THUMB = 0x0040u,
    XBOX_RIGHT_THUMB = 0x0080u,
    /* The game resends motors every frame; a stalled game stops rumbling. */
    RUMBLE_DURATION_MS = 1000u,
};

/* The open gamepads, each in the seat it took (see update_pads_here), and
   each port's gamepad: the seat's own, or as the game's assign chose. */
static SDL_Gamepad *pads[RECOMP_INPUT_PORT_COUNT];
static SDL_Gamepad *port_pads[RECOMP_INPUT_PORT_COUNT];
static RecompInputHostAssign assign;
static bool assign_due = true;
static uint8_t keyboard[RECOMP_INPUT_KEY_COUNT];
static bool layout_set;
static RecompInputHostLayout layout;
static uint8_t scancodes[RECOMP_INPUT_SCANCODE_COUNT];

#ifdef _WIN32
static bool pressed(int key)
{
    return keyboard[key] || (GetAsyncKeyState(key) & 0x8000) != 0;
}

static bool focused(void)
{
    DWORD foreground_process = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground_process);
    return foreground_process == GetCurrentProcessId();
}

static unsigned long long tick_ms(void)
{
    return GetTickCount64();
}
#else
/* Virtual-key codes the keyboard model is indexed by; the SDL_GPU presenter
   forwards SDL key events under these codes. */
enum {
    VK_BACK = 0x08, VK_RETURN = 0x0d, VK_SHIFT = 0x10, VK_CONTROL = 0x11,
    VK_LEFT = 0x25, VK_UP = 0x26, VK_RIGHT = 0x27, VK_DOWN = 0x28, VK_F1 = 0x70, VK_F12 = 0x7b,
    VK_OEM_PERIOD = 0xbe, VK_OEM_3 = 0xc0, VK_OEM_5 = 0xdc,
};

static bool pressed(int key)
{
    return keyboard[key] != 0u;
}

static bool focused(void)
{
    return SDL_GetKeyboardFocus() != NULL;
}

static unsigned long long tick_ms(void)
{
    return SDL_GetTicks();
}
#endif

static bool trace_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("RECOMP_INPUT_TRACE") != NULL;
    return enabled != 0;
}

/* SDL starts lazily on the guest thread that polls it. There is no SDL event
   loop; SDL_UpdateGamepads pumps it. A new gamepad takes the lowest free seat
   and keeps it until it disconnects; the ports are given out again from the
   seats whenever one comes or goes. */
static void update_pads_here(void *unused);
static void update_pads(void)
{
    update_pads_here(NULL);
}

static void update_pads_here(void *unused)
{
    static bool initialized;

    (void)unused;

    if (!initialized) {
        initialized = true;
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_Init(SDL_INIT_GAMEPAD)) {
            fprintf(stderr, "recomp input: SDL gamepad init failed: %s\n", SDL_GetError());
        }
        SDL_SetJoystickEventsEnabled(false);
        SDL_SetGamepadEventsEnabled(false);
    }
#ifndef __ANDROID__
    SDL_UpdateGamepads(); /* (Android: on the pump's thread, host_call.h: it reaches Java) */
#endif
    for (uint32_t port = 0u; port < RECOMP_INPUT_PORT_COUNT; ++port) {
        if (pads[port] != NULL && !SDL_GamepadConnected(pads[port])) {
            SDL_CloseGamepad(pads[port]);
            pads[port] = NULL;
            assign_due = true;
        }
    }
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; ids != NULL && i < count; ++i) {
        uint32_t free_port = RECOMP_INPUT_PORT_COUNT;
        bool open = false;
        for (uint32_t port = 0u; port < RECOMP_INPUT_PORT_COUNT; ++port) {
            if (pads[port] == NULL) {
                if (free_port == RECOMP_INPUT_PORT_COUNT) free_port = port;
            } else if (SDL_GetGamepadID(pads[port]) == ids[i]) {
                open = true;
            }
        }
        if (!open && free_port < RECOMP_INPUT_PORT_COUNT) {
            pads[free_port] = SDL_OpenGamepad(ids[i]);
            if (pads[free_port] != NULL) {
                fprintf(stderr, "recomp input: gamepad '%s' in seat=%u\n",
                    SDL_GetGamepadName(pads[free_port]), (unsigned)free_port);
                assign_due = true;
            }
        }
    }
    SDL_free(ids);
    if (assign_due) {
        assign_due = false;
        memset(port_pads, 0, sizeof port_pads);
        if (assign != NULL) {
            assign(pads, RECOMP_INPUT_PORT_COUNT, port_pads);
        } else {
            memcpy(port_pads, pads, sizeof port_pads);
        }
        for (uint32_t port = 0u; port < RECOMP_INPUT_PORT_COUNT; ++port) {
            if (port_pads[port] != NULL) {
                fprintf(stderr, "recomp input: gamepad '%s' plays port=%u\n",
                    SDL_GetGamepadName(port_pads[port]), (unsigned)port);
            }
        }
    }
}

void recomp_input_host_set_assign(RecompInputHostAssign chosen)
{
    assign = chosen;
    assign_due = true;
}

/* (the same fields as recomp_input_host_set_vibration's call) */
static void rumble_here(void *data)
{
    struct { SDL_Gamepad *pad; uint16_t left, right; bool sent; } *call = data;
    call->sent = SDL_RumbleGamepad(call->pad, call->left, call->right, RUMBLE_DURATION_MS);
}

void recomp_input_host_set_vibration(
    uint32_t port,
    uint16_t left_motor,
    uint16_t right_motor)
{
    static uint32_t traced[RECOMP_INPUT_PORT_COUNT];
    uint32_t motors = (uint32_t)left_motor << 16 | right_motor;

    if (port >= RECOMP_INPUT_PORT_COUNT || port_pads[port] == NULL) {
        return;
    }
    /* SDL sends only changed values and keeps a held value alive. */
    struct { SDL_Gamepad *pad; uint16_t left, right; bool sent; } rumble = {port_pads[port], left_motor, right_motor, false};
    recomp_host_call(rumble_here, &rumble);
    bool sent = rumble.sent;
    if (trace_enabled() && traced[port] != motors) {
        traced[port] = motors;
        fprintf(stderr, "recomp input: vibration port=%u left=%u right=%u sent=%u\n",
            (unsigned)port, (unsigned)left_motor, (unsigned)right_motor, (unsigned)sent);
    }
}

void recomp_input_host_stop_vibration(void)
{
    for (uint32_t port = 0u; port < RECOMP_INPUT_PORT_COUNT; ++port) {
        recomp_input_host_set_vibration(port, 0u, 0u);
    }
}

static void trace_sample(
    const RecompInputGamepad *pad, SDL_Gamepad *host, bool is_focused)
{
    static bool seen;
    static unsigned lines;
    static RecompInputGamepad previous;
    static SDL_JoystickID previous_id;
    static bool previous_focused;
    if (!trace_enabled() || lines >= 4096u) return;
    SDL_JoystickID id = host != NULL ? SDL_GetGamepadID(host) : 0;
    if (seen && memcmp(&previous, pad, sizeof previous) == 0 &&
        previous_id == id && previous_focused == is_focused) return;
    const char *host_name = host != NULL ? SDL_GetGamepadName(host) : NULL;
    fprintf(stderr,
        "[DEBUG-r501-input] tick_ms=%llu pad='%s' focused=%u"
        " digital=%04x analog=%02x,%02x,%02x,%02x,%02x,%02x,%02x,%02x"
        " axes=%d,%d,%d,%d\n",
        tick_ms(), host_name != NULL ? host_name : "none",
        is_focused ? 1u : 0u,
        (unsigned)pad->buttons, pad->analog_buttons[0], pad->analog_buttons[1],
        pad->analog_buttons[2], pad->analog_buttons[3], pad->analog_buttons[4],
        pad->analog_buttons[5], pad->analog_buttons[6], pad->analog_buttons[7],
        pad->thumb_lx, pad->thumb_ly, pad->thumb_rx, pad->thumb_ry);
    previous = *pad;
    previous_id = id;
    previous_focused = is_focused;
    seen = true;
    ++lines;
}

static uint8_t button_pressure(SDL_Gamepad *gamepad, SDL_GamepadButton button)
{
    return SDL_GetGamepadButton(gamepad, button) ? 0xffu : 0u;
}

/* SDL Y axes point down; XInput Y axes point up. */
static int16_t up_axis(SDL_Gamepad *gamepad, SDL_GamepadAxis axis)
{
    int16_t down = SDL_GetGamepadAxis(gamepad, axis);
    return down == INT16_MIN ? INT16_MAX : (int16_t)-down;
}

static void read_pad(SDL_Gamepad *host, RecompInputGamepad *gamepad)
{
    static const struct { SDL_GamepadButton button; uint16_t mask; } digital[] = {
        {SDL_GAMEPAD_BUTTON_DPAD_UP, XBOX_DPAD_UP},
        {SDL_GAMEPAD_BUTTON_DPAD_DOWN, XBOX_DPAD_DOWN},
        {SDL_GAMEPAD_BUTTON_DPAD_LEFT, XBOX_DPAD_LEFT},
        {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, XBOX_DPAD_RIGHT},
        {SDL_GAMEPAD_BUTTON_START, XBOX_START},
        {SDL_GAMEPAD_BUTTON_BACK, XBOX_BACK},
        {SDL_GAMEPAD_BUTTON_LEFT_STICK, XBOX_LEFT_THUMB},
        {SDL_GAMEPAD_BUTTON_RIGHT_STICK, XBOX_RIGHT_THUMB},
    };
    for (size_t i = 0; i < sizeof digital / sizeof digital[0]; ++i) {
        if (SDL_GetGamepadButton(host, digital[i].button)) {
            gamepad->buttons |= digital[i].mask;
        }
    }
    /* SDL names face buttons by position, so Cross/Circle/Square/Triangle
       land on the Xbox A/B/X/Y slots. */
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_A] = button_pressure(host, SDL_GAMEPAD_BUTTON_SOUTH);
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_B] = button_pressure(host, SDL_GAMEPAD_BUTTON_EAST);
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_X] = button_pressure(host, SDL_GAMEPAD_BUTTON_WEST);
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_Y] = button_pressure(host, SDL_GAMEPAD_BUTTON_NORTH);
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_BLACK] =
        button_pressure(host, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_WHITE] =
        button_pressure(host, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    /* SDL triggers are 0..32767; the guest expects 0..255. */
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_LTRIG] =
        (uint8_t)(SDL_GetGamepadAxis(host, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7);
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_RTRIG] =
        (uint8_t)(SDL_GetGamepadAxis(host, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7);
    gamepad->thumb_lx = SDL_GetGamepadAxis(host, SDL_GAMEPAD_AXIS_LEFTX);
    gamepad->thumb_ly = up_axis(host, SDL_GAMEPAD_AXIS_LEFTY);
    gamepad->thumb_rx = SDL_GetGamepadAxis(host, SDL_GAMEPAD_AXIS_RIGHTX);
    gamepad->thumb_ry = up_axis(host, SDL_GAMEPAD_AXIS_RIGHTY);
}

static RecompInputCaptureHook capture_hook;

void recomp_input_host_set_capture_hook(RecompInputCaptureHook hook)
{
    capture_hook = hook;
}

static bool sample(uint32_t port, RecompInputGamepad *gamepad);

bool recomp_input_host_sample(uint32_t port, RecompInputGamepad *gamepad)
{
    const bool present = sample(port, gamepad);
    if (present && capture_hook != NULL) {
        const uint16_t stick_clicks = gamepad->buttons & (XBOX_LEFT_THUMB | XBOX_RIGHT_THUMB);
        /* The right stick's click is the free camera's own. */
        gamepad->buttons &= (uint16_t)~XBOX_RIGHT_THUMB;
        capture_hook(port, gamepad, stick_clicks);
    }
    return present;
}

uint64_t recomp_input_host_pad_buttons(void)
{
    update_pads();
    uint64_t held = 0u;
    for (uint32_t port = 0u; port < RECOMP_INPUT_PORT_COUNT; ++port) {
        SDL_Gamepad *host = port_pads[port];
        if (host == NULL) continue;
        for (int button = 0; button < SDL_GAMEPAD_BUTTON_COUNT && button < 64; ++button) {
            if (SDL_GetGamepadButton(host, (SDL_GamepadButton)button)) held |= 1ull << button;
        }
        const int16_t x = SDL_GetGamepadAxis(host, SDL_GAMEPAD_AXIS_LEFTX);
        const int16_t y = SDL_GetGamepadAxis(host, SDL_GAMEPAD_AXIS_LEFTY);
        if (x < -16384) held |= 1ull << SDL_GAMEPAD_BUTTON_DPAD_LEFT;
        if (x > 16384) held |= 1ull << SDL_GAMEPAD_BUTTON_DPAD_RIGHT;
        if (y < -16384) held |= 1ull << SDL_GAMEPAD_BUTTON_DPAD_UP;
        if (y > 16384) held |= 1ull << SDL_GAMEPAD_BUTTON_DPAD_DOWN;
    }
    return held;
}

void recomp_input_host_set_layout(const RecompInputHostLayout *chosen)
{
    layout_set = chosen != NULL;
    if (chosen != NULL) layout = *chosen;
}

/* How far a pad_axis is pressed, 0 to 255: a trigger, or a stick's way (nothing
   until half way, so a stick at rest presses no analog control). */
static uint8_t axis_pressed(SDL_Gamepad *host, int pad_axis)
{
    const int first = RECOMP_INPUT_STICK_WAY(SDL_GAMEPAD_AXIS_LEFTX, 0);
    if (pad_axis < first) {
        return (uint8_t)(SDL_GetGamepadAxis(host, (SDL_GamepadAxis)pad_axis) >> 7);
    }
    if (pad_axis > RECOMP_INPUT_STICK_WAY(SDL_GAMEPAD_AXIS_RIGHTY, 1)) return 0u;
    int value = SDL_GetGamepadAxis(host, (SDL_GamepadAxis)((pad_axis - first) / 2));
    if (((pad_axis - first) & 1) == 0) value = -value;
    if (value > 32767) value = 32767;
    return value > 16000 ? (uint8_t)(value >= 16384 ? value >> 7 : 0x80) : 0u;
}

/* A stick's axis (SDL's sense) without the ways of it the port's layout has
   given to a control. */
static int16_t free_stick(uint32_t port, SDL_Gamepad *host, SDL_GamepadAxis axis)
{
    const int16_t value = SDL_GetGamepadAxis(host, axis);
    if (value == 0) return 0;
    const int way = RECOMP_INPUT_STICK_WAY(axis, value > 0);
    for (uint32_t control = 0u; control < RECOMP_INPUT_CONTROL_COUNT; ++control) {
        if (layout.controls[port][control].pad_axis == way) return 0;
    }
    return value;
}

/* A port's layout: each control is pressed by its key, button, trigger or
   stick. */
static bool sample_layout(uint32_t port, RecompInputGamepad *gamepad)
{
    static const uint16_t digital[] = {
        XBOX_DPAD_UP, XBOX_DPAD_DOWN, XBOX_DPAD_LEFT, XBOX_DPAD_RIGHT,
        XBOX_START, XBOX_BACK, XBOX_LEFT_THUMB, XBOX_RIGHT_THUMB,
    };
    SDL_Gamepad *host = port_pads[port];
    const bool is_focused = focused();
    if (port == 0u) {
        /* One sample of the keys a frame, shared by every port. */
        if (is_focused) {
            recomp_input_scancode_sample(scancodes);
            recomp_input_keyboard_sample(keyboard); /* the runtime's own keys */
        } else {
            recomp_input_keyboard_reset();
            memset(scancodes, 0, sizeof scancodes);
        }
    }
    bool any_key = false;
    for (uint32_t control = 0u; control < RECOMP_INPUT_CONTROL_COUNT; ++control) {
        const RecompInputHostBinding *binding = &layout.controls[port][control];
        uint8_t value = 0u;
        if (binding->scancode >= 0 && binding->scancode < (int16_t)RECOMP_INPUT_SCANCODE_COUNT) {
            any_key = true;
            if (scancodes[binding->scancode]) value = 0xffu;
        }
        if (host != NULL && binding->pad_button >= 0 &&
            SDL_GetGamepadButton(host, (SDL_GamepadButton)binding->pad_button)) value = 0xffu;
        if (host != NULL && binding->pad_axis >= 0) {
            const uint8_t trigger = axis_pressed(host, binding->pad_axis);
            /* An analog control keeps the trigger's pressure; a digital one
               is pressed past half way. */
            if (control >= RECOMP_INPUT_CONTROL_A) {
                if (trigger > value) value = trigger;
            } else if (trigger >= 0x80u) {
                value = 0xffu;
            }
        }
        if (control < RECOMP_INPUT_CONTROL_A) {
            if (value != 0u) gamepad->buttons |= digital[control];
        } else {
            gamepad->analog_buttons[control - RECOMP_INPUT_CONTROL_A] = value;
        }
    }
    if (host != NULL) {
        const int16_t left_down = free_stick(port, host, SDL_GAMEPAD_AXIS_LEFTY);
        const int16_t right_down = free_stick(port, host, SDL_GAMEPAD_AXIS_RIGHTY);
        gamepad->thumb_lx = free_stick(port, host, SDL_GAMEPAD_AXIS_LEFTX);
        gamepad->thumb_ly = left_down == INT16_MIN ? INT16_MAX : (int16_t)-left_down;
        gamepad->thumb_rx = free_stick(port, host, SDL_GAMEPAD_AXIS_RIGHTX);
        gamepad->thumb_ry = right_down == INT16_MIN ? INT16_MAX : (int16_t)-right_down;
    }
    trace_sample(gamepad, host, is_focused);
    /* Port 0 is always there (the keyboard); another with keys of its own too. */
    return host != NULL || port == 0u || any_key;
}

static bool sample(uint32_t port, RecompInputGamepad *gamepad)
{
    if (gamepad == NULL || port >= RECOMP_INPUT_PORT_COUNT) {
        return false;
    }
    memset(gamepad, 0, sizeof *gamepad);
    update_pads();
    if (layout_set) return sample_layout(port, gamepad);
    SDL_Gamepad *host = port_pads[port];
    if (host != NULL) {
        read_pad(host, gamepad);
    }
    if (port != 0u) {
        /* The keyboard drives port 0 only. */
        return host != NULL;
    }
    if (!focused()) {
        recomp_input_keyboard_reset();
        trace_sample(gamepad, host, false);
        return true;
    }

    recomp_input_keyboard_sample(keyboard);
    if (pressed(VK_UP)) gamepad->buttons |= XBOX_DPAD_UP;
    if (pressed(VK_DOWN)) gamepad->buttons |= XBOX_DPAD_DOWN;
    if (pressed(VK_LEFT)) gamepad->buttons |= XBOX_DPAD_LEFT;
    if (pressed(VK_RIGHT)) gamepad->buttons |= XBOX_DPAD_RIGHT;
    if (pressed(VK_RETURN)) gamepad->buttons |= XBOX_START;
    if (pressed(VK_BACK)) gamepad->buttons |= XBOX_BACK;

    if (pressed('A')) gamepad->analog_buttons[RECOMP_INPUT_ANALOG_X] = 0xffu;
    if (pressed('S')) gamepad->analog_buttons[RECOMP_INPUT_ANALOG_Y] = 0xffu;
    if (pressed('Z')) gamepad->analog_buttons[RECOMP_INPUT_ANALOG_A] = 0xffu;
    if (pressed('X')) gamepad->analog_buttons[RECOMP_INPUT_ANALOG_B] = 0xffu;
    if (pressed('Q')) gamepad->analog_buttons[RECOMP_INPUT_ANALOG_WHITE] = 0xffu;
    if (pressed('W')) gamepad->analog_buttons[RECOMP_INPUT_ANALOG_BLACK] = 0xffu;
    if (pressed('E')) gamepad->analog_buttons[RECOMP_INPUT_ANALOG_LTRIG] = 0xffu;
    if (pressed('R')) gamepad->analog_buttons[RECOMP_INPUT_ANALOG_RTRIG] = 0xffu;
    trace_sample(gamepad, host, true);
    return true;
}

bool recomp_input_host_key(RecompInputHostKey key)
{
    if (!focused()) return false;
    switch (key) {
    case RECOMP_INPUT_HOST_KEY_F1: return pressed(VK_F1);
    case RECOMP_INPUT_HOST_KEY_GRAVE: return pressed(VK_OEM_3);
    case RECOMP_INPUT_HOST_KEY_F12: return pressed(VK_F12);
    case RECOMP_INPUT_HOST_KEY_W: return pressed('W');
    case RECOMP_INPUT_HOST_KEY_A: return pressed('A');
    case RECOMP_INPUT_HOST_KEY_S: return pressed('S');
    case RECOMP_INPUT_HOST_KEY_D: return pressed('D');
    case RECOMP_INPUT_HOST_KEY_Q: return pressed('Q');
    case RECOMP_INPUT_HOST_KEY_E: return pressed('E');
    case RECOMP_INPUT_HOST_KEY_R: return pressed('R');
    case RECOMP_INPUT_HOST_KEY_Z: return pressed('Z');
    case RECOMP_INPUT_HOST_KEY_X: return pressed('X');
    case RECOMP_INPUT_HOST_KEY_C: return pressed('C');
    case RECOMP_INPUT_HOST_KEY_P: return pressed('P');
    case RECOMP_INPUT_HOST_KEY_H: return pressed('H');
    case RECOMP_INPUT_HOST_KEY_PERIOD: return pressed(VK_OEM_PERIOD);
    case RECOMP_INPUT_HOST_KEY_BACKSLASH: return pressed(VK_OEM_5);
    case RECOMP_INPUT_HOST_KEY_UP: return pressed(VK_UP);
    case RECOMP_INPUT_HOST_KEY_DOWN: return pressed(VK_DOWN);
    case RECOMP_INPUT_HOST_KEY_LEFT: return pressed(VK_LEFT);
    case RECOMP_INPUT_HOST_KEY_RIGHT: return pressed(VK_RIGHT);
    case RECOMP_INPUT_HOST_KEY_RETURN: return pressed(VK_RETURN);
    case RECOMP_INPUT_HOST_KEY_BACKSPACE: return pressed(VK_BACK);
    case RECOMP_INPUT_HOST_KEY_SHIFT: return pressed(VK_SHIFT);
    case RECOMP_INPUT_HOST_KEY_CONTROL: return pressed(VK_CONTROL);
    case RECOMP_INPUT_HOST_KEY_COUNT: break;
    }
    return false;
}

bool recomp_input_host_mouse_drag(float *dx, float *dy)
{
    static bool dragging;
    static float last_x, last_y;
    float x = 0.0f, y = 0.0f;
    bool held = false;

    *dx = *dy = 0.0f;
    if (focused()) {
#ifdef _WIN32
        /* GetAsyncKeyState reads physical buttons; swapped buttons put the
           logical right one on the left. */
        const int right = GetSystemMetrics(SM_SWAPBUTTON) ? VK_LBUTTON : VK_RBUTTON;
        POINT point = {0, 0};
        held = (GetAsyncKeyState(right) & 0x8000) != 0 && GetCursorPos(&point);
        if (held && !dragging) {
            /* A drag starts only over the game's client area. */
            HWND window = GetForegroundWindow();
            POINT client = point;
            RECT area;
            held = ScreenToClient(window, &client) && GetClientRect(window, &area) &&
                PtInRect(&area, client);
        }
        x = (float)point.x;
        y = (float)point.y;
#else
        held = (SDL_GetMouseState(&x, &y) & SDL_BUTTON_RMASK) != 0u;
#endif
    }
    if (held && dragging) {
        *dx = x - last_x;
        *dy = y - last_y;
    }
    dragging = held;
    last_x = x;
    last_y = y;
    return held;
}
