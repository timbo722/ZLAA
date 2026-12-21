/*
 * input.h - the controller state the game sees (written by main.c from the real controller, read by hid.c).
 */
#ifndef INPUT_H
#define INPUT_H

#include <stdint.h>

/* One bit per button, numbered as the Switch numbers them */
enum {
    BTN_A = 1 << 0, BTN_B = 1 << 1, BTN_X = 1 << 2, BTN_Y = 1 << 3, BTN_LSTICK = 1 << 4, BTN_RSTICK = 1 << 5,
    BTN_L = 1 << 6, BTN_R = 1 << 7, BTN_ZL = 1 << 8, BTN_ZR = 1 << 9, BTN_PLUS = 1 << 10, BTN_MINUS = 1 << 11,
    BTN_LEFT = 1 << 12, BTN_UP = 1 << 13, BTN_RIGHT = 1 << 14, BTN_DOWN = 1 << 15,
};

typedef struct {
    uint64_t buttons;
    int32_t lx, ly, rx, ry;          /* sticks: -32767..32767 on each axis, positive y is up */
} InputState;

/* main.c sets what the keyboard or gamepad say; LAA_INPUT_SCRIPT adds scripted presses. */
void input_set(const InputState *s);
/* A button went down (an event): the game sees it pressed for at least PRESS_FRAMES of its frames,
 * even if it is let go sooner (a quick tap during a slow frame was missed) */
void input_press(uint64_t buttons);
InputState input_get(void);          /* what the game should see now */

/* Rumble: how strongly the game wants the controller's left (0) and right (1) side to shake, 0..1 (from hid.c);
 * main.c reads them back (gen changes with every new value) and drives the real motors. */
void input_set_rumble(int side, float amplitude);
uint32_t input_get_rumble(float *left, float *right);

#endif
