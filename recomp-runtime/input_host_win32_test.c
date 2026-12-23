#include "input_host_win32.h"
#include "input_pulse_source.h"
#include "input_keyboard_win32.h"

#include <SDL3/SDL.h>

#include <stdio.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #condition); return 1; } } while (0)

static uint32_t rumbled[2];

static bool SDLCALL record_rumble(void *userdata, Uint16 low, Uint16 high)
{
    rumbled[(uintptr_t)userdata] = (uint32_t)low << 16 | high;
    return true;
}

static SDL_Joystick *attach(uintptr_t index, SDL_JoystickID *id)
{
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.userdata = (void *)index;
    desc.Rumble = record_rumble;
    *id = SDL_AttachVirtualJoystick(&desc);
    return *id != 0 ? SDL_OpenJoystick(*id) : NULL;
}

static void second_plays_first(SDL_Gamepad *const *seats, uint32_t count, SDL_Gamepad **ports)
{
    (void)count;
    ports[0] = seats[1];
}

int main(void)
{
    uint8_t keys[RECOMP_INPUT_KEY_COUNT];
    recomp_input_keyboard_reset();
    recomp_input_keyboard_event('Z', true);
    recomp_input_keyboard_event('Z', false);
    recomp_input_keyboard_sample(keys);
    CHECK(keys['Z'] == 1u); /* A tap completed between guest polls. */
    recomp_input_keyboard_sample(keys);
    CHECK(keys['Z'] == 0u);
    recomp_input_keyboard_event('A', true);
    recomp_input_keyboard_event('S', true);
    recomp_input_keyboard_sample(keys);
    CHECK(keys['A'] && keys['S']);
    recomp_input_keyboard_sample(keys);
    CHECK(keys['A'] && keys['S']);
    recomp_input_keyboard_event('A', true); /* Typematic is not another press. */
    recomp_input_keyboard_event('A', false);
    recomp_input_keyboard_sample(keys);
    CHECK(!keys['A'] && keys['S']);
    recomp_input_keyboard_event('Z', true);
    recomp_input_keyboard_event('Z', false);
    recomp_input_keyboard_reset(); /* Focus loss cancels held and pending keys. */
    recomp_input_keyboard_event(RECOMP_INPUT_KEY_COUNT, true);
    recomp_input_keyboard_sample(keys);
    for (uint32_t i = 0; i < RECOMP_INPUT_KEY_COUNT; ++i) CHECK(!keys[i]);

    /* Only the virtual gamepads below may be visible. */
    const char *drivers[] = {SDL_HINT_JOYSTICK_HIDAPI, SDL_HINT_JOYSTICK_RAWINPUT,
        SDL_HINT_XINPUT_ENABLED, SDL_HINT_JOYSTICK_WGI, SDL_HINT_JOYSTICK_DIRECTINPUT,
        SDL_HINT_JOYSTICK_GAMEINPUT};
    for (size_t i = 0; i < sizeof drivers / sizeof drivers[0]; ++i) SDL_SetHint(drivers[i], "0");
    CHECK(SDL_Init(SDL_INIT_GAMEPAD));

    SDL_JoystickID first_id, second_id;
    SDL_Joystick *first = attach(0u, &first_id);
    CHECK(first != NULL);

    RecompInputGamepad pad;
    /* SDL discards the first jump of an axis that starts at an extreme (triggers). */
    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(!recomp_input_host_sample(1u, &pad));
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_SOUTH, true);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_NORTH, true);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, true);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_START, true);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_DPAD_LEFT, true);
    SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MAX);
    SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_LEFTY, SDL_JOYSTICK_AXIS_MIN);
    SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_RIGHTX, 1000);

    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(pad.buttons == 0x0014u); /* START | DPAD_LEFT */
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_Y] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_BLACK] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_WHITE] == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_RTRIG] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_LTRIG] == 0u);
    CHECK(pad.thumb_ly == 32767); /* stick up is positive, as in XInput */
    CHECK(pad.thumb_rx == 1000);
    CHECK(pad.thumb_ry == 0);

    /* A second pad takes port 1 and gets its own input and rumble. It covers
       the mappings the first pad leaves unpressed. */
    SDL_Joystick *second = attach(1u, &second_id);
    CHECK(second != NULL);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_BACK, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_LEFT_STICK, true);
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_LEFTX, -1000);
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_RIGHTY, 2000);
    CHECK(recomp_input_host_sample(1u, &pad));
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MAX);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.buttons == 0x0060u); /* BACK | LEFT_THUMB */
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_WHITE] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_BLACK] == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_LTRIG] == 0xffu);
    CHECK(pad.thumb_lx == -1000 && pad.thumb_ry == -2000);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, false);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_EAST, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_LEFT_STICK, false);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_RIGHT_STICK, true);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.buttons == 0x00a0u); /* BACK | RIGHT_THUMB */
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0u);
    recomp_input_host_set_vibration(1u, 0x1234u, 0x5678u);
    CHECK(rumbled[1] == 0x12345678u && rumbled[0] == 0u);
    recomp_input_host_stop_vibration();
    CHECK(rumbled[1] == 0u);

    /* A chosen assignment: the second pad plays port 0, the first nobody;
       the vibration follows. Without one each seat plays its own port again. */
    recomp_input_host_set_assign(second_plays_first);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.buttons == 0x00a0u);
    CHECK(!recomp_input_host_sample(1u, &pad));
    recomp_input_host_set_vibration(0u, 0x0102u, 0x0304u);
    CHECK(rumbled[1] == 0x01020304u && rumbled[0] == 0u);
    recomp_input_host_stop_vibration();
    recomp_input_host_set_assign(NULL);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.buttons == 0x00a0u);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.buttons == 0x0014u);

    /* Removing port 0's pad leaves port 1 in place. */
    SDL_CloseJoystick(first);
    CHECK(SDL_DetachVirtualJoystick(first_id));
    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(pad.buttons == 0u && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.buttons == 0x00a0u);

    /* A layout's controls on a stick's ways: the right stick up is Up and right
       is the B button; the left stick left is Down, and moves nothing itself,
       while its other ways do. */
    RecompInputHostLayout chosen;
    for (uint32_t port = 0; port < RECOMP_INPUT_PORT_COUNT; ++port)
        for (uint32_t control = 0; control < RECOMP_INPUT_CONTROL_COUNT; ++control)
            chosen.controls[port][control] = (RecompInputHostBinding){-1, -1, -1};
    chosen.controls[1][RECOMP_INPUT_CONTROL_UP].pad_axis = RECOMP_INPUT_STICK_WAY(SDL_GAMEPAD_AXIS_RIGHTY, 0);
    chosen.controls[1][RECOMP_INPUT_CONTROL_B].pad_axis = RECOMP_INPUT_STICK_WAY(SDL_GAMEPAD_AXIS_RIGHTX, 1);
    chosen.controls[1][RECOMP_INPUT_CONTROL_DOWN].pad_axis = RECOMP_INPUT_STICK_WAY(SDL_GAMEPAD_AXIS_LEFTX, 0);
    recomp_input_host_set_layout(&chosen);
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_RIGHTY, SDL_JOYSTICK_AXIS_MIN);
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_RIGHTX, SDL_JOYSTICK_AXIS_MAX);
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_LEFTX, SDL_JOYSTICK_AXIS_MIN);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.buttons == 0x0003u); /* DPAD_UP | DPAD_DOWN */
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu);
    CHECK(pad.thumb_lx == 0 && pad.thumb_rx == 0 && pad.thumb_ry == 0);
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_RIGHTY, 2000);
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_RIGHTX, 9000);
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_LEFTX, SDL_JOYSTICK_AXIS_MAX);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.buttons == 0u && pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u);
    CHECK(pad.thumb_lx == 32767 && pad.thumb_ry == -2000);
    recomp_input_host_set_layout(NULL);

    SDL_CloseJoystick(second);
    CHECK(SDL_DetachVirtualJoystick(second_id));
    CHECK(!recomp_input_host_sample(1u, &pad));
    puts("input host SDL mapping: ok");
    return 0;
}
