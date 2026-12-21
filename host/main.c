/*
 * host/main.c - the app's main program: desktop (Linux) and Android.
 *
 *   laa_host <exefs dir> [--romfs DIR] [--headless] [--dump-image FILE]
 *
 * On Android this is libmain.so: SDL's Java activity loads it and calls main() (SDL renames
 * it SDL_main). There is no command line there; everything lives in the app's own folder,
 * /storage/emulated/0/Android/data/<package>/files ("the app folder", adb can push to it):
 *   exefs/, romfs/   the player's own game files
 *   env.txt          KEY=VALUE lines, set as environment variables (LAA_* options)
 *   log.txt          everything the runtime prints (also sent to logcat, tag ZLAA)
 *   save/            the game's saves
 * Reserves the game's memory, loads the game's program files from the player's own game files, opens a window
 * (SDL3 + Vulkan; --headless: none), then starts the game the way the Switch kernel would.
 * The game runs on its own threads; this thread handles the window's events.
 * Set LAA_TRACE_SVC=1 to log every kernel call (SVC), LAA_TRACE_IPC=1 to log every service command.
 *
 * The RomFS is the extracted folder, by default "romfs" next to the ExeFS folder.
 * --dump-image writes the loaded program files' memory to FILE (and doesn't run anything) so
 * tests/check_loader.py can compare it byte for byte with what the recompiler saw.
 */
#include "recomp_runtime.h"
#include "guest_memory.h"
#include "nso_loader.h"
#include "mods.h"
#include "cheats.h"
#ifdef LAA_HAVE_ARCHIVE
#include "mod_archive.h"
#endif
#include "kernel.h"
#include "romfs.h"
#include "hle.h"
#include "nvn/nvn.h"
#include "movie/movie.h"
#include "trace_symbols.h"
#include "game_lib.h"
#include "touch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <unistd.h>
#include <sys/stat.h>
#include "input.h"
#ifndef LAA_VERSION
#define LAA_VERSION "dev"
#endif
#if __has_include("laa_build_info.h")
#include "laa_build_info.h"                          /* (LAA_COMMIT, made at every build) */
#endif
#ifndef LAA_COMMIT
#define LAA_COMMIT "unknown"
#endif
#ifdef LAA_HAVE_SDL
#include <SDL3/SDL.h>
#include "render/render.h"
#ifdef LAA_HAVE_UI
#include "ui/ui.h"
#endif

/* A resource file (cheats.h: ZLAA's cheats), from the APK's assets too: a malloc'd, 0-terminated copy */
char *read_res_file(const char *path) {
    size_t n;
    void *data = SDL_LoadFile(path, &n);
    char *out = data ? malloc(n + 1) : NULL;
    if (out) { memcpy(out, data, n); out[n] = 0; }
    SDL_free(data);
    return out;
}

/* Keyboard: arrows = left stick, I/J/K/L = right stick, X = A, Z = B, S = X, A = Y, Q = L, W = R,
 * 1 = ZL, 2 = ZR, Enter = +, Backspace = -, T/F/G/H = d-pad. Gamepads map one to one. */
/* The four face buttons go by the letter printed on them when the controller says (the Thor in
 * Nintendo layout: its A is on the right but SDL calls it "south", Xbox's A's position), else by
 * position as on a Switch controller (east = A, south = B, north = X, west = Y). */
static uint64_t face_bit[4];                         /* SOUTH, EAST, WEST, NORTH -> BTN_* */
static void map_game_buttons(void);

static void map_face_buttons(SDL_Gamepad *pad) {
    static const SDL_GamepadButton pos[4] = { SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST,
                                              SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH };
    static const uint64_t by_position[4] = { BTN_B, BTN_A, BTN_Y, BTN_X };
    static const char *names[] = { "A", "B", "X", "Y" };
    for (int i = 0; i < 4; i++) {
        SDL_GamepadButtonLabel l = SDL_GetGamepadButtonLabel(pad, pos[i]);
        face_bit[i] = l == SDL_GAMEPAD_BUTTON_LABEL_A ? BTN_A : l == SDL_GAMEPAD_BUTTON_LABEL_B ? BTN_B
                    : l == SDL_GAMEPAD_BUTTON_LABEL_X ? BTN_X : l == SDL_GAMEPAD_BUTTON_LABEL_Y ? BTN_Y : by_position[i];
    }
    if (getenv("LAA_SWAP_FACE"))                     /* (the menu's "Button layout": A <-> B, X <-> Y) */
        for (int i = 0; i < 4; i++)
            face_bit[i] = face_bit[i] == BTN_A ? BTN_B : face_bit[i] == BTN_B ? BTN_A : face_bit[i] == BTN_X ? BTN_Y : BTN_X;
    int letter[4];
    for (int i = 0; i < 4; i++) letter[i] = face_bit[i] == BTN_A ? 0 : face_bit[i] == BTN_B ? 1 : face_bit[i] == BTN_X ? 2 : 3;
    printf("input: %s: south = %s, east = %s, west = %s, north = %s\n", SDL_GetGamepadName(pad), names[letter[0]],
           names[letter[1]], names[letter[2]], names[letter[3]]);
    map_game_buttons();                              /* (the game's: the player's remapping, or these) */
}

static SDL_Gamepad *pad;

/* The Switch button of a gamepad button (0: none) */
static uint64_t pad_bit(SDL_GamepadButton b) {
    static const struct { SDL_GamepadButton b; uint64_t bit; } map[] = {
        { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, BTN_L },
        { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, BTN_R }, { SDL_GAMEPAD_BUTTON_START, BTN_PLUS },
        { SDL_GAMEPAD_BUTTON_BACK, BTN_MINUS }, { SDL_GAMEPAD_BUTTON_DPAD_UP, BTN_UP },
        { SDL_GAMEPAD_BUTTON_DPAD_DOWN, BTN_DOWN }, { SDL_GAMEPAD_BUTTON_DPAD_LEFT, BTN_LEFT },
        { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, BTN_RIGHT }, { SDL_GAMEPAD_BUTTON_LEFT_STICK, BTN_LSTICK },
        { SDL_GAMEPAD_BUTTON_RIGHT_STICK, BTN_RSTICK },
    };
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return face_bit[0];
    case SDL_GAMEPAD_BUTTON_EAST: return face_bit[1];
    case SDL_GAMEPAD_BUTTON_WEST: return face_bit[2];
    case SDL_GAMEPAD_BUTTON_NORTH: return face_bit[3];
    default: break;
    }
    for (size_t i = 0; i < sizeof map / sizeof *map; i++) if (map[i].b == b) return map[i].bit;
    return 0;
}

/* ---- button remapping (Settings > Input > Button Remapping, ui.cpp): which controller input presses each of the
 * game's buttons. A source is an SDL gamepad button, or a trigger (SRC_LT / SRC_RT, pulled past half way).
 * LAA_REMAP: the player's choice, one source per target (in pad_targets' order, comma separated); unset = the
 * default, as pad_bit maps them. The menus always use the default, so a mapping can never lock the player out of
 * the menu that changes it. ---- */
static const struct { const char *name; uint64_t bit; } pad_targets[] = {
    { "A", BTN_A }, { "B", BTN_B }, { "X", BTN_X }, { "Y", BTN_Y }, { "L", BTN_L }, { "R", BTN_R },
    { "ZL", BTN_ZL }, { "ZR", BTN_ZR }, { "+ (Plus)", BTN_PLUS }, { "- (Minus)", BTN_MINUS },
    { "Left Stick Press", BTN_LSTICK }, { "Right Stick Press", BTN_RSTICK }, { "D-Pad Up", BTN_UP },
    { "D-Pad Down", BTN_DOWN }, { "D-Pad Left", BTN_LEFT }, { "D-Pad Right", BTN_RIGHT },
};
#define PAD_TARGETS (int)(sizeof pad_targets / sizeof *pad_targets)
#define SRC_LT 100
#define SRC_RT 101
static uint64_t game_bits[SRC_RT + 1];               /* source -> the game's buttons it presses */

int host_pad_targets(void) { return PAD_TARGETS; }
const char *host_pad_target_name(int t) { return t >= 0 && t < PAD_TARGETS ? pad_targets[t].name : ""; }

int host_pad_default(int t) {                        /* the source that presses target t by default */
    if (t < 0 || t >= PAD_TARGETS) return -1;
    if (pad_targets[t].bit == BTN_ZL) return SRC_LT;
    if (pad_targets[t].bit == BTN_ZR) return SRC_RT;
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; b++)
        if (b != SDL_GAMEPAD_BUTTON_GUIDE && pad_bit((SDL_GamepadButton)b) == pad_targets[t].bit) return b;
    return -1;
}

void host_pad_source_name(int src, char *out, size_t size) {
    static const char *const names[SDL_GAMEPAD_BUTTON_COUNT] = {
        [SDL_GAMEPAD_BUTTON_SOUTH] = "Bottom Button", [SDL_GAMEPAD_BUTTON_EAST] = "Right Button",
        [SDL_GAMEPAD_BUTTON_WEST] = "Left Button", [SDL_GAMEPAD_BUTTON_NORTH] = "Top Button",
        [SDL_GAMEPAD_BUTTON_BACK] = "Select", [SDL_GAMEPAD_BUTTON_START] = "Start",
        [SDL_GAMEPAD_BUTTON_LEFT_STICK] = "Left Stick Press", [SDL_GAMEPAD_BUTTON_RIGHT_STICK] = "Right Stick Press",
        [SDL_GAMEPAD_BUTTON_LEFT_SHOULDER] = "Left Shoulder", [SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER] = "Right Shoulder",
        [SDL_GAMEPAD_BUTTON_DPAD_UP] = "D-Pad Up", [SDL_GAMEPAD_BUTTON_DPAD_DOWN] = "D-Pad Down",
        [SDL_GAMEPAD_BUTTON_DPAD_LEFT] = "D-Pad Left", [SDL_GAMEPAD_BUTTON_DPAD_RIGHT] = "D-Pad Right",
        [SDL_GAMEPAD_BUTTON_MISC1] = "Share", [SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1] = "Right Paddle 1",
        [SDL_GAMEPAD_BUTTON_LEFT_PADDLE1] = "Left Paddle 1", [SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2] = "Right Paddle 2",
        [SDL_GAMEPAD_BUTTON_LEFT_PADDLE2] = "Left Paddle 2", [SDL_GAMEPAD_BUTTON_TOUCHPAD] = "Touchpad",
    };
    if (src == SRC_LT || src == SRC_RT) { snprintf(out, size, src == SRC_LT ? "Left Trigger" : "Right Trigger"); return; }
    if (src < 0 || src >= SDL_GAMEPAD_BUTTON_COUNT) { snprintf(out, size, "None"); return; }
    if (pad && src <= SDL_GAMEPAD_BUTTON_NORTH) {     /* (a face button by the letter printed on it, when known) */
        static const char *const letters[] = { "", "A", "B", "X", "Y", "Cross", "Circle", "Square", "Triangle" };
        SDL_GamepadButtonLabel l = SDL_GetGamepadButtonLabel(pad, (SDL_GamepadButton)src);
        if (l > SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN && l <= SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE) {
            snprintf(out, size, "%s Button", letters[l]);
            return;
        }
    }
    snprintf(out, size, "%s", names[src] ? names[src] : "Other Button");
}

/* The game's table, from LAA_REMAP or the defaults (after map_face_buttons: the defaults follow it) */
static void map_game_buttons(void) {
    memset(game_bits, 0, sizeof game_bits);
    const char *r = getenv("LAA_REMAP");
    for (int t = 0; t < PAD_TARGETS; t++) {
        int src = host_pad_default(t);
        if (r && *r) {
            src = atoi(r);
            r = strchr(r, ',');
            r = r ? r + 1 : "";
        }
        if (src >= 0 && src <= SRC_RT) game_bits[src] |= pad_targets[t].bit;
    }
    if (r) printf("input: buttons remapped (LAA_REMAP=%s)\n", getenv("LAA_REMAP"));
}

static uint64_t game_bit(int src) { return src >= 0 && src <= SRC_RT ? game_bits[src] : 0; }

static const struct { SDL_Scancode key; uint64_t bit; } keys[] = {
    { SDL_SCANCODE_X, BTN_A }, { SDL_SCANCODE_Z, BTN_B }, { SDL_SCANCODE_S, BTN_X }, { SDL_SCANCODE_A, BTN_Y },
    { SDL_SCANCODE_Q, BTN_L }, { SDL_SCANCODE_W, BTN_R }, { SDL_SCANCODE_1, BTN_ZL }, { SDL_SCANCODE_2, BTN_ZR },
    { SDL_SCANCODE_RETURN, BTN_PLUS }, { SDL_SCANCODE_BACKSPACE, BTN_MINUS }, { SDL_SCANCODE_T, BTN_UP },
    { SDL_SCANCODE_G, BTN_DOWN }, { SDL_SCANCODE_F, BTN_LEFT }, { SDL_SCANCODE_H, BTN_RIGHT },
};

/* Android's HOME (or the other screen's app switcher): the game is suspended in the background,
 * as on a Switch, and resumes on the new window it comes back with. An event watch: SDL calls it as
 * the event happens (its event loop then blocks until the app is back). */
static int menu, game_started, pause_on_return;   /* the menus run; the game has started; pause it (main loop) */

static bool SDLCALL lifecycle(void *userdata, SDL_Event *e) {
    (void)userdata;
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
        printf("app: in the background, game suspended\n");
        if (menu && game_started) {                  /* back to the pause menu (main loop), not straight into the game */
            kernel_set_suspended(SUSPEND_MENU, 1);
            pause_on_return = 1;
        }
        kernel_set_suspended(SUSPEND_BACKGROUND, 1);
        if (pad) SDL_RumbleGamepad(pad, 0, 0, 0);
        touch_release();
        render_background(1);
    } else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        printf("app: back in the foreground\n");
        render_background(0);
        kernel_set_suspended(SUSPEND_BACKGROUND, 0);
    }
    return true;
}

static int body_motor(void);
static void motor_rumble(float a, int ms);
static int pad_can_rumble(void);

/* The first gamepad, once there is one: its events only come after it is opened (so the menus,
 * which run before the game reads input, open it too) */
static void open_pad(void) {
    if (pad && !SDL_GamepadConnected(pad)) {         /* (unplugged or out of battery: the next one that connects) */
        printf("input: %s disconnected\n", SDL_GetGamepadName(pad) ? SDL_GetGamepadName(pad) : "the controller");
        SDL_CloseGamepad(pad);
        pad = NULL;
    }
    if (pad) return;
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    if (ids && n > 0) pad = SDL_OpenGamepad(ids[0]);
    SDL_free(ids);
    if (pad) map_face_buttons(pad);
    if (pad && getenv("LAA_RUMBLE_TEST"))            /* (a test: half a second of rumble when the controller opens) */
        printf("input: rumble test on %s: %s\n", SDL_GetGamepadName(pad) ? SDL_GetGamepadName(pad) : "the controller",
               SDL_RumbleGamepad(pad, 0xC000, 0xC000, 500) ? "ok" : SDL_GetError());
    if (pad && getenv("LAA_RUMBLE_TEST") && !pad_can_rumble() && body_motor())
        printf("input: rumble test on the device's motor: %s\n", (motor_rumble(0.75f, 500), "sent"));
}

/* Presses as events, so a quick tap isn't lost between two samples (input_press) */
static void input_event(const SDL_Event *e) {
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && abs(e->gaxis.value) > 16000))
        touch_controller_used();                     /* (Auto: the touch controls go) */
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && pad && e->gbutton.which == SDL_GetGamepadID(pad))
        input_press(game_bit(e->gbutton.button));
    if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat)
        for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) if (e->key.scancode == keys[i].key) input_press(keys[i].bit);
}

/* The screen's fingers, for the touch controls (touch.c): TOUCH_MENU_TAPPED, TOUCH_EDIT_DONE or TOUCH_NOTHING */
static int touch_event(const SDL_Event *e) {
    if (e->type != SDL_EVENT_FINGER_DOWN && e->type != SDL_EVENT_FINGER_MOTION && e->type != SDL_EVENT_FINGER_UP &&
        e->type != SDL_EVENT_FINGER_CANCELED)
        return 0;
    int w = 0, h = 0;
    SDL_Window *win = SDL_GetWindowFromID(e->tfinger.windowID);
    if (!win || !SDL_GetWindowSizeInPixels(win, &w, &h) || w <= 0 || h <= 0) return 0;
    int type = e->type == SDL_EVENT_FINGER_DOWN ? TOUCH_DOWN : e->type == SDL_EVENT_FINGER_MOTION ? TOUCH_MOVE : TOUCH_UP;
    return touch_finger(type, (uint64_t)e->tfinger.fingerID, e->tfinger.x, e->tfinger.y, w, h);
}

#ifdef LAA_HAVE_UI
/* Buttons, keys and the stick for the menus: d-pad / arrows move, A / X / Enter accept, B / Z / Esc /
 * Android's Back go back, L / R (Q / W) switch tabs; Home (the controller's Guide or Mode button), Esc
 * or Back open the pause menu during the game */
static int menu_action(const SDL_Event *e, int *down) {
    *down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e->type == SDL_EVENT_KEY_DOWN;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e->type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        SDL_GamepadButton b = (SDL_GamepadButton)e->gbutton.button;
        if (b == SDL_GAMEPAD_BUTTON_GUIDE) return UI_MENU;
        switch (pad_bit(b)) {
        case BTN_UP: return UI_UP;
        case BTN_DOWN: return UI_DOWN;
        case BTN_LEFT: return UI_LEFT;
        case BTN_RIGHT: return UI_RIGHT;
        case BTN_A: return UI_ACCEPT;
        case BTN_B: return UI_BACK;
        case BTN_L: return UI_TAB_PREV;
        case BTN_R: return UI_TAB_NEXT;
        default: return -1;
        }
    }
    if ((e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP) && !e->key.repeat) {
        switch (e->key.scancode) {
        case SDL_SCANCODE_UP: return UI_UP;
        case SDL_SCANCODE_DOWN: return UI_DOWN;
        case SDL_SCANCODE_LEFT: return UI_LEFT;
        case SDL_SCANCODE_RIGHT: return UI_RIGHT;
        case SDL_SCANCODE_X: case SDL_SCANCODE_RETURN: return UI_ACCEPT;
        case SDL_SCANCODE_Z: case SDL_SCANCODE_BACKSPACE: return UI_BACK;
        case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_AC_BACK: return ui_open() ? UI_BACK : UI_MENU;
        case SDL_SCANCODE_Q: return UI_TAB_PREV;
        case SDL_SCANCODE_W: return UI_TAB_NEXT;
        default: return -1;
        }
    }
    if (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e->gaxis.axis <= SDL_GAMEPAD_AXIS_LEFTY) {
        static int held[2];                          /* the left stick as a d-pad: -1, 0, 1 per axis */
        int a = e->gaxis.axis, v = e->gaxis.value > 20000 ? 1 : e->gaxis.value < -20000 ? -1 : 0;
        if (v == held[a] || (v && held[a])) return -1;
        int dir = v ? v : held[a];
        held[a] = v;
        *down = v != 0;
        return a == SDL_GAMEPAD_AXIS_LEFTX ? (dir < 0 ? UI_LEFT : UI_RIGHT) : (dir < 0 ? UI_UP : UI_DOWN);
    }
    return -1;
}

static void menu_event(const SDL_Event *e) {
    open_pad();
    if (ui_waiting_for_button()) {                   /* (Button Remapping: the next button or trigger is the answer) */
        static int trigger_held[2];
        if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button != SDL_GAMEPAD_BUTTON_GUIDE) {
            ui_button_pressed(e->gbutton.button);
            return;
        }
        if (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && (e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ||
                                                        e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
            int k = e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, on = e->gaxis.value > 16000;
            if (on && !trigger_held[k]) ui_button_pressed(k ? SRC_RT : SRC_LT);
            trigger_held[k] = on;
            return;
        }
        if (e->type == SDL_EVENT_GAMEPAD_BUTTON_UP || e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) return;
    }
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)    /* (which button is which on this controller) */
        printf("menu: button %s\n", SDL_GetGamepadStringForButton((SDL_GamepadButton)e->gbutton.button));
    int down, a = menu_action(e, &down);
    if (a >= 0) ui_input(a, down);
    if (e->type >= SDL_EVENT_MOUSE_MOTION && e->type <= SDL_EVENT_MOUSE_WHEEL) ui_pointer(e);
}

/* The player changed a setting: as environment variables now, read again where they can change live
 * (the controller's button layout here, the FPS counter, the volume, the stick dead zone) */
/* Game options read by the game library's sites (recomp.py OPTION_SITES): Text Speed (LAA_TEXT_SPEED: 1 Fast,
 * 2 Instant), 360 Movement (LAA_MOVE_360=1), Walk Speed (LAA_WALK_SPEED=factor) */
static void apply_game_options(void) {
    const char *t = getenv("LAA_TEXT_SPEED"), *m = getenv("LAA_MOVE_360");
    int v = t ? atoi(t) : 0;
    recomp_text_speed = v == 1 || v == 2 ? v : 0;
    recomp_move_360 = m && atoi(m) == 1;
    const char *w = getenv("LAA_WALK_SPEED");       /* (LAA_WALK_SPEED=1.25 / 1.5: Walk Speed) */
    double k = w ? atof(w) : 0;
    recomp_walk_speed = k > 0.5 && k <= 3 && k != 1 ? (float)k : 0;
}

static void settings_changed(void) {
    ui_apply_settings();
    apply_game_options();
    touch_release();                                 /* (and LAA_TOUCH read again) */
    if (pad) map_face_buttons(pad);
    kernel_settings_gen++;
}

static void pause_game(void) {                       /* the pause menu: the game stops */
    printf("menu: paused\n");
    kernel_set_suspended(SUSPEND_MENU, 1);
    render_ui_set(1);
    ui_pause();
    touch_release();
    input_set(&(InputState){ 0 });
}

/* The menus run unless a test drives the game (LAA_INPUT_SCRIPT) or LAA_NO_MENU is set; on the desktop
 * only with LAA_MENU=1 (there it is a tool) */
static int menu_wanted(void) {
    if (getenv("LAA_NO_MENU") || getenv("LAA_INPUT_SCRIPT")) return 0;
#ifdef __ANDROID__
    return 1;
#else
    return getenv("LAA_MENU") != NULL;
#endif
}
#endif

/* Rumble: the game's vibration (input_get_rumble) on the gamepad's motors, left side = the low-frequency
 * (heavy) motor, right = the high-frequency one. A value holds until the game sends another, so it is
 * renewed while it lasts; on = 0 (menu open, Rumble Off) stops them. */
/* The device's own vibration motor (Android: ZLAAActivity.vibrate, as a game's vibration; e.g. in the AYN Thor's
 * body), used when the controller has no motors of its own (the Thor's built-in controls) or there is none (touch).
 * motor_rumble(a, ms): a = 0..1, 0 stops. */
#ifdef __ANDROID__
#include <jni.h>
static int body_motor(void) {
    static int has = -1;
    if (has >= 0) return has;
    has = 0;
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = (jobject)SDL_GetAndroidActivity();
    if (!env || !activity) return 0;
    jclass c = (*env)->GetObjectClass(env, activity);
    jmethodID m = (*env)->GetStaticMethodID(env, c, "hasVibrator", "()Z");
    if (m) has = (*env)->CallStaticBooleanMethod(env, c, m) == JNI_TRUE;
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); has = 0; }
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, activity);
    printf("input: %s\n", has ? "rumble on the device's own motor when the controller has none" : "no vibration motor in the device");
    return has;
}

static void motor_rumble(float a, int ms) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = (jobject)SDL_GetAndroidActivity();
    if (!env || !activity) return;
    jclass c = (*env)->GetObjectClass(env, activity);
    jmethodID m = (*env)->GetStaticMethodID(env, c, "vibrate", "(FI)V");
    if (m) (*env)->CallStaticVoidMethod(env, c, m, (jfloat)a, (jint)ms);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, activity);
}
#else
static int body_motor(void) { return 0; }
static void motor_rumble(float a, int ms) { (void)a; (void)ms; }
#endif

static int pad_can_rumble(void) {
    return pad && SDL_GetBooleanProperty(SDL_GetGamepadProperties(pad), SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
}

static void rumble_update(int on) {
    static uint32_t seen;
    static uint64_t sent_ms;
    static int running;
    static int enabled = 1, gen = -1;
    if (gen != kernel_settings_gen) {
        gen = kernel_settings_gen;
        const char *r = getenv("LAA_RUMBLE");
        enabled = !(r && strcmp(r, "0") == 0);
    }
    float l = 0, r = 0;
    uint32_t g = input_get_rumble(&l, &r);
    int body = !pad_can_rumble() && body_motor();   /* (else the controller's motors, if any) */
    if (!on || !enabled || (!pad && !body)) l = r = 0;
    uint64_t now = SDL_GetTicks();
    int active = l > 0 || r > 0;
    if (!active && !running) { seen = g; return; }
    if (g == seen && active == running && (!active || now - sent_ms < 150)) return;
    if (body) {                                      /* (one motor: the stronger side) */
        motor_rumble(active ? (l > r ? l : r) : 0, active ? 400 : 0);
        if (active && getenv("LAA_TRACE_RUMBLE")) printf("input: rumble (device motor) %.2f\n", l > r ? l : r);
    } else if (pad && !SDL_RumbleGamepad(pad, (Uint16)(l * 65535), (Uint16)(r * 65535), active ? 400 : 0)) {
        static int said;
        if (!said++) printf("input: %s can't rumble (%s)\n", SDL_GetGamepadName(pad) ? SDL_GetGamepadName(pad) : "the controller", SDL_GetError());
    } else if (pad && active && getenv("LAA_TRACE_RUMBLE"))
        printf("input: rumble %.2f %.2f\n", l, r);
    seen = g;
    sent_ms = now;
    running = active;
}

static void read_input(void) {
    open_pad();
    rumble_update(1);
    const bool *k = SDL_GetKeyboardState(NULL);
    InputState s = { 0 };
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) if (k[keys[i].key]) s.buttons |= keys[i].bit;
    if (k[SDL_SCANCODE_LEFT]) s.lx -= 32767;
    if (k[SDL_SCANCODE_RIGHT]) s.lx += 32767;
    if (k[SDL_SCANCODE_UP]) s.ly += 32767;
    if (k[SDL_SCANCODE_DOWN]) s.ly -= 32767;
    if (k[SDL_SCANCODE_J]) s.rx -= 32767;
    if (k[SDL_SCANCODE_L]) s.rx += 32767;
    if (k[SDL_SCANCODE_I]) s.ry += 32767;
    if (k[SDL_SCANCODE_K]) s.ry -= 32767;
    if (pad) {
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; b++)
            if (SDL_GetGamepadButton(pad, (SDL_GamepadButton)b)) s.buttons |= game_bit(b);
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) s.buttons |= game_bit(SRC_LT);
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) s.buttons |= game_bit(SRC_RT);
        int lx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), ly = -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
        int rx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX), ry = -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY);
        static int dead, gen = -1;                   /* stick dead zone (LAA_DEADZONE, of 32767; the menu's) */
        if (gen != kernel_settings_gen) gen = kernel_settings_gen, dead = getenv("LAA_DEADZONE") ? atoi(getenv("LAA_DEADZONE")) : 4000;
        if (abs(lx) > dead || abs(ly) > dead) { s.lx = lx; s.ly = ly; }
        if (abs(rx) > dead || abs(ry) > dead) { s.rx = rx; s.ry = ry; }
    }
    touch_controller_present(pad != NULL);
    touch_input(&s);                                 /* (the touch controls, if they are shown) */
    if (s.lx > 32767) s.lx = 32767;
    if (s.ly > 32767) s.ly = 32767;
    if (s.lx < -32767) s.lx = -32767;
    if (s.ly < -32767) s.ly = -32767;
    input_set(&s);
}
#endif

#ifdef __ANDROID__
#include <SDL3/SDL_main.h>
#include <android/log.h>
#include <sys/system_properties.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static FILE *log_file;
static int log_pipe = -1;                            /* (the pump's end) */

/* Native stdout/stderr go nowhere on Android: they are pointed at a pipe, and this thread
 * copies each line to logcat and to the app folder's log.txt. */
static void log_line(const char *line) {
    __android_log_write(ANDROID_LOG_INFO, "ZLAA", line);
    if (log_file) { fprintf(log_file, "%s\n", line); fflush(log_file); }
}

static void *log_pump(void *arg) {
    int fd = (int)(intptr_t)arg;
    char buf[4096];
    size_t used = 0;
    for (;;) {
        ssize_t n = read(fd, buf + used, sizeof buf - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
        char *start = buf, *nl;
        while ((nl = memchr(start, '\n', used - (size_t)(start - buf)))) {
            *nl = 0;
            log_line(start);
            start = nl + 1;
        }
        used -= (size_t)(start - buf);
        memmove(buf, start, used);
        if (used == sizeof buf - 1) { buf[used] = 0; log_line(buf); used = 0; }   /* a very long line */
    }
    return NULL;
}

/* A crash: the report is in the pipe; let the pump write it to log.txt before the process dies */
static void crash_flush(void) {
    for (int i = 0; i < 50; i++) {                   /* (at most half a second) */
        int left = 0;
        if (log_pipe < 0 || ioctl(log_pipe, FIONREAD, &left) != 0 || left == 0) break;
        struct timespec ts = { 0, 10000000 };
        nanosleep(&ts, NULL);
    }
    struct timespec ts = { 0, 20000000 };            /* (the pump's last line) */
    nanosleep(&ts, NULL);
    if (log_file) { fflush(log_file); fsync(fileno(log_file)); }
}

/* The last session's log becomes log.prev.txt; if it ended in a crash report, a copy is kept in crashes/ (the
 * newest 5) and LAA_LAST_CRASH names it (the start screen says so) */
static void keep_last_log(const char *base) {
    char path[1024], prev[1024], line[512];
    snprintf(path, sizeof path, "%s/log.txt", base);
    snprintf(prev, sizeof prev, "%s/log.prev.txt", base);
    FILE *f = fopen(path, "r");
    if (!f) return;
    int crashed = 0;
    while (!crashed && fgets(line, sizeof line, f))
        crashed = strstr(line, "host backtrace") || strstr(line, "memory fault at") || strncmp(line, "signal ", 7) == 0;
    fclose(f);
    rename(path, prev);
    if (!crashed) return;
    char dir[1024], copy[1100];
    snprintf(dir, sizeof dir, "%s/crashes", base);
    mkdir(dir, 0755);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    snprintf(copy, sizeof copy, "%s/crash-%04d%02d%02d-%02d%02d%02d.txt", dir, tm.tm_year + 1900, tm.tm_mon + 1,
             tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    FILE *in = fopen(prev, "rb"), *out = fopen(copy, "wb");
    char buf[65536];
    size_t n;
    while (in && out && (n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
    if (in) fclose(in);
    if (out) fclose(out);
    setenv("LAA_LAST_CRASH", copy, 1);
    DIR *d = opendir(dir);                           /* the newest 5 (names sort by time) */
    char *names[64];
    int count = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) && count < 64)
        if (strncmp(e->d_name, "crash-", 6) == 0) names[count++] = strdup(e->d_name);
    if (d) closedir(d);
    for (int i = 0; i < count; i++)
        for (int j = i + 1; j < count; j++)
            if (strcmp(names[i], names[j]) > 0) { char *t = names[i]; names[i] = names[j]; names[j] = t; }
    for (int i = 0; i < count; i++) {
        if (i < count - 5) { snprintf(copy, sizeof copy, "%s/%s", dir, names[i]); unlink(copy); }
        free(names[i]);
    }
}

/* The app folder's paths; logging; env.txt */
static void android_setup(const char **exefs, const char **romfs) {
    static char exefs_path[1024], romfs_path[1024];
    const char *base = SDL_GetAndroidExternalStoragePath();
    if (!base) base = SDL_GetAndroidInternalStoragePath();
    char path[1024];
    keep_last_log(base);
    snprintf(path, sizeof path, "%s/log.txt", base);
    log_file = fopen(path, "w");
    kernel_crash_hook = crash_flush;
    int p[2];
    if (pipe(p) == 0) {
        log_pipe = p[0];
        dup2(p[1], 1);
        dup2(p[1], 2);
        setvbuf(stdout, NULL, _IOLBF, 0);
        setvbuf(stderr, NULL, _IONBF, 0);
        pthread_t t;
        pthread_create(&t, NULL, log_pump, (void *)(intptr_t)p[0]);
    }
    /* the log's first lines: which ZLAA, on what (a bug report from another device starts here) */
    char maker[PROP_VALUE_MAX] = "", model[PROP_VALUE_MAX] = "", release[PROP_VALUE_MAX] = "", sdk[PROP_VALUE_MAX] = "",
         soc_maker[PROP_VALUE_MAX] = "", soc[PROP_VALUE_MAX] = "", board[PROP_VALUE_MAX] = "";
    __system_property_get("ro.product.manufacturer", maker);
    __system_property_get("ro.product.model", model);
    __system_property_get("ro.build.version.release", release);
    __system_property_get("ro.build.version.sdk", sdk);
    __system_property_get("ro.soc.manufacturer", soc_maker);
    __system_property_get("ro.soc.model", soc);
    __system_property_get("ro.board.platform", board);
    printf("ZLAA %s (build %s)\n", LAA_VERSION, LAA_COMMIT);
    printf("device: %s %s, Android %s (API %s), chip %s %s (%s), %ld cores, %ld MB of memory\n", maker, model, release, sdk,
           soc_maker, soc, board, sysconf(_SC_NPROCESSORS_CONF),
           (long)((long long)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE) >> 20));
    snprintf(path, sizeof path, "%s/env.txt", base);
    FILE *env = fopen(path, "r");
    char line[8192];
    while (env && fgets(line, sizeof line, env)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        printf("env: %s=%s\n", line, eq + 1);
    }
    if (env) fclose(env);
    snprintf(path, sizeof path, "%s/save", base);
    setenv("LAA_SAVE_DIR", path, 0);
    snprintf(path, sizeof path, "%s/fonts", base);
    setenv("LAA_FONT_DIR", path, 0);
    snprintf(path, sizeof path, "%s/mods", base);
    setenv("LAA_MODS_DIR", path, 0);
    snprintf(path, sizeof path, "%s/cheats", base);
    setenv("LAA_CHEATS_DIR", path, 0);
    /* the pipeline cache: in internal storage (a real file system: the shared folder above is
     * FUSE, slow for megabyte writes) */
    const char *internal = SDL_GetAndroidInternalStoragePath();
    snprintf(path, sizeof path, "%s/cache", internal ? internal : base);
    setenv("LAA_CACHE_DIR", path, 0);
    snprintf(path, sizeof path, "%s/cache/pipelines.bin", base);   /* (where it was before: read once) */
    setenv("LAA_CACHE_FALLBACK", path, 0);
    /* the game library: opened from internal storage (the shared folder can't hold code that runs);
     * one built on a PC is copied there first from <app folder>/game or the folder holding the game files
     * (game_lib.c; not from Download since 2026-11-30: the player didn't want ZLAA's files there) */
    snprintf(path, sizeof path, "%s/game", internal ? internal : base);
    setenv("LAA_GAME_DIR", path, 0);
    snprintf(path, sizeof path, "%s/game", base);
    setenv("LAA_GAME_IMPORT", path, 0);
    /* the dump: files/exefs + files/romfs, or LAA_EXEFS / LAA_ROMFS (another version next to it) */
    const char *e = getenv("LAA_EXEFS"), *r = getenv("LAA_ROMFS");
    if (e) snprintf(exefs_path, sizeof exefs_path, "%s", e);
    else snprintf(exefs_path, sizeof exefs_path, "%s/exefs", base);
    if (r) snprintf(romfs_path, sizeof romfs_path, "%s", r);
    else snprintf(romfs_path, sizeof romfs_path, "%s/romfs", base);
    *exefs = exefs_path;
    *romfs = romfs_path;
    snprintf(path, sizeof path, "%s/config.json", base);
    setenv("LAA_CONFIG", path, 0);
    printf("app folder: %s\n", base);
}
#endif

/* ---- finding the player's game files (ui.h): a folder picker, and on Android "All files access" so the files are
 * read where they are. Android: ZLAAActivity's static methods (tools/android/java) through JNI; the desktop:
 * SDL's folder dialog. ---- */
#ifdef LAA_HAVE_UI
#ifdef __ANDROID__
#include <jni.h>
#include "builder.h"

static void call_activity(const char *name, const char *sig, jboolean *z, jstring *str) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = (jobject)SDL_GetAndroidActivity();
    if (!env || !activity) return;
    jclass c = (*env)->GetObjectClass(env, activity);
    jmethodID m = (*env)->GetStaticMethodID(env, c, name, sig);
    if (m && z) *z = (*env)->CallStaticBooleanMethod(env, c, m);
    else if (m && str) *str = (jstring)(*env)->CallStaticObjectMethod(env, c, m);
    else if (m) (*env)->CallStaticVoidMethod(env, c, m);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, activity);
}

int host_files_access(void) {
    jboolean z = JNI_FALSE;
    call_activity("hasFilesAccess", "()Z", &z, NULL);
    return z == JNI_TRUE;
}

void host_request_files_access(void) { call_activity("requestFilesAccess", "()V", NULL, NULL); }
void host_pick_folder(void) { if (!getenv("LAA_TEST_PICK")) call_activity("pickFolder", "()V", NULL, NULL); }
void host_share_log(void) { call_activity("shareLogs", "()V", NULL, NULL); }
/* Export / Import Saves: ZLAAActivity's dialogs (a string argument: the folder) */
static void call_activity_str(const char *name, const char *arg) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject activity = (jobject)SDL_GetAndroidActivity();
    if (!env || !activity) return;
    jclass c = (*env)->GetObjectClass(env, activity);
    jmethodID m = (*env)->GetStaticMethodID(env, c, name, "(Ljava/lang/String;)V");
    jstring s = (*env)->NewStringUTF(env, arg);
    if (m && s) (*env)->CallStaticVoidMethod(env, c, m, s);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (s) (*env)->DeleteLocalRef(env, s);
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, activity);
}
void host_export_saves(const char *dir) { call_activity_str("exportSaves", dir); }
void host_import_saves(const char *dir) { call_activity_str("importSaves", dir); }
void host_add_mod(const char *dir) { call_activity_str("addMod", dir); }
void host_add_cheats(const char *dir) { call_activity_str("addCheats", dir); }

/* the game code, built on the device (builder.c) */
_Static_assert(BUILD_FAILED == UI_BUILD_FAILED && BUILD_COMPILING == UI_BUILD_COMPILING, "builder.h and ui.h agree");

int host_build_start(const char *exefs, int speed) {
    const char *dir = getenv("LAA_GAME_DIR");
    return dir ? builder_start(exefs, dir, speed) : -1;
}

int host_build_progress(double *fraction, char *detail, size_t size, double *elapsed, int *cooling) {
    BuildState s;
    builder_state(&s);
    *fraction = s.fraction;
    snprintf(detail, size, "%s", s.detail);
    *elapsed = s.elapsed;
    *cooling = s.cooling;
    return s.step;
}

void host_build_cancel(void) { builder_cancel(); }

/* A static String method's answer into out: 0 = null (no answer yet) */
static int take_string(const char *method, char *out, size_t size) {
    jstring s = NULL;
    call_activity(method, "()Ljava/lang/String;", NULL, &s);
    if (!s) return 0;
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    const char *c = (*env)->GetStringUTFChars(env, s, NULL);
    snprintf(out, size, "%s", c ? c : "");
    if (c) (*env)->ReleaseStringUTFChars(env, s, c);
    (*env)->DeleteLocalRef(env, s);
    return 1;
}

static int take_string(const char *method, char *out, size_t size);
int host_saves_result(char *out, size_t size) { return take_string("takeSavesResult", out, size); }
int host_mod_result(char *out, size_t size) { return take_string("takeModResult", out, size); }
int host_unpack_mod(int fd, const char *dir, char *err, size_t size) {
#ifdef LAA_HAVE_ARCHIVE
    return mod_unpack(fd, dir, err, size);
#else
    close(fd);
    snprintf(err, size, "this build can't unpack archives");
    return -1;
#endif
}

int host_picked_folder(char *out, size_t size) {
    if (getenv("LAA_TEST_PICK")) { snprintf(out, size, "%s", getenv("LAA_TEST_PICK")); return 1; }   /* (tests: no picker) */
    return take_string("takePickedFolder", out, size);
}

/* the update check: ZLAAActivity asks GitHub (Java has HTTPS built in) */
void host_update_check(void) { call_activity("checkForUpdate", "()V", NULL, NULL); }
int host_update_result(char *out, size_t size) { return take_string("takeLatestRelease", out, size); }
int host_update_possible(void) { return 1; }
void host_update_start(void) { call_activity("startUpdate", "()V", NULL, NULL); }
void host_update_cancel(void) { call_activity("cancelUpdate", "()V", NULL, NULL); }

int host_update_status(double *done_mb, double *total_mb, char *message, size_t size) {
    char s[600];
    int state = UI_UPDATE_IDLE;
    long long done = 0, total = 0;
    int at = 0;
    *message = 0;
    if (!take_string("updateStatus", s, sizeof s)) return state;
    if (sscanf(s, "%d\t%lld\t%lld\t%n", &state, &done, &total, &at) >= 3 && at > 0) snprintf(message, size, "%s", s + at);
    *done_mb = done / 1048576.0;
    *total_mb = total / 1048576.0;
    return state;
}
/* the pause menu's Quit to Start Screen (restart_app below): a helper process ends this one and opens the app anew */
static void host_restart(void) { call_activity("restartApp", "()V", NULL, NULL); }
#else
static SDL_Window *dialog_window;
static SDL_Mutex *picked_lock;
static char picked[4096];
static int picked_ready;

static void folder_chosen(void *userdata, const char *const *files, int filter) {
    (void)userdata; (void)filter;
    SDL_LockMutex(picked_lock);
    snprintf(picked, sizeof picked, "%s", files && files[0] ? files[0] : "");
    picked_ready = 1;
    SDL_UnlockMutex(picked_lock);
}

int host_files_access(void) { return 1; }
void host_share_log(void) {}                   /* (the desktop's log is the terminal) */
void host_export_saves(const char *dir) { (void)dir; }   /* (the desktop: the rows aren't there) */
void host_import_saves(const char *dir) { (void)dir; }
int host_saves_result(char *out, size_t size) { (void)out; (void)size; return 0; }
void host_add_mod(const char *dir) { (void)dir; }
void host_add_cheats(const char *dir) { (void)dir; }
int host_mod_result(char *out, size_t size) { (void)out; (void)size; return 0; }
int host_unpack_mod(int fd, const char *dir, char *err, size_t size) { (void)fd; (void)dir; snprintf(err, size, "-"); return -1; }
void host_request_files_access(void) {}
int host_build_start(const char *exefs, int speed) { (void)exefs; (void)speed; return -1; }   /* (the desktop: CMake) */
int host_build_progress(double *fraction, char *detail, size_t size, double *elapsed, int *cooling) {
    *fraction = 0; *elapsed = 0; *cooling = 0;
    snprintf(detail, size, "On a PC the game code is built with CMake (see the README)");
    return UI_BUILD_IDLE;
}
void host_build_cancel(void) {}

void host_pick_folder(void) {
    if (!picked_lock) picked_lock = SDL_CreateMutex();
    SDL_ShowOpenFolderDialog(folder_chosen, NULL, dialog_window, NULL, false);
}

int host_picked_folder(char *out, size_t size) {
    if (!picked_lock) return 0;
    SDL_LockMutex(picked_lock);
    int r = picked_ready;
    if (r) { snprintf(out, size, "%s", picked); picked_ready = 0; }
    SDL_UnlockMutex(picked_lock);
    return r;
}

/* the update check on a PC: curl, on a thread */
static char latest_tag[64];
static SDL_AtomicInt latest_ready;

static int update_thread(void *arg) {
    (void)arg;
    char tag[64] = "", line[4096];
    FILE *p = popen("curl -fsSL --max-time 5 -H 'Accept: application/vnd.github+json' -H 'User-Agent: ZLAA' "
                    "https://api.github.com/repos/timbo722/ZLAA/releases/latest 2>/dev/null", "r");
    while (p && fgets(line, sizeof line, p)) {
        const char *t = strstr(line, "\"tag_name\"");
        if (!t || !(t = strchr(t + 10, '"'))) continue;
        size_t n = strcspn(t + 1, "\"");
        if (n < sizeof tag) { memcpy(tag, t + 1, n); tag[n] = 0; }
    }
    if (p) pclose(p);
    memcpy(latest_tag, tag, sizeof tag);
    SDL_SetAtomicInt(&latest_ready, 1);
    return 0;
}

void host_update_check(void) {
    SDL_SetAtomicInt(&latest_ready, 0);
    SDL_DetachThread(SDL_CreateThread(update_thread, "update check", NULL));
}

int host_update_result(char *out, size_t size) {
    if (!SDL_GetAtomicInt(&latest_ready)) return 0;
    SDL_SetAtomicInt(&latest_ready, 0);
    snprintf(out, size, "%s", latest_tag);
    return 1;
}

int host_update_possible(void) { return 0; }   /* (a PC build updates from the source: the badge opens the page) */
void host_update_start(void) {}
void host_update_cancel(void) {}
int host_update_status(double *done_mb, double *total_mb, char *message, size_t size) {
    *done_mb = *total_mb = 0;
    if (size) *message = 0;
    return UI_UPDATE_IDLE;
}
#endif

/* The pause menu's Quit to Start Screen. The game can't be unloaded (its threads run its code, which never ends, and
 * hold its memory, handles and GPU objects), so the app starts again, at the start screen (with Skip Main Menu on:
 * the game's own title screen): Android: ZLAAActivity.restartApp; the desktop: this program again (execv). */
static char **main_argv;
static void restart_app(void) {
    printf("menu: quit to the start screen: the app starts again\n");
    render_save_cache_now();                         /* (written before the process ends) */
    fflush(NULL);
#ifdef __ANDROID__
    host_restart();
#else
    execv("/proc/self/exe", main_argv);
    perror("restart");
#endif
    fflush(NULL);
    _exit(0);                                        /* (exit() under running threads: see vk_fail) */
}
#endif

#define LOAD_BASE 0x8000000ull   /* must match recomp.py --base */

static int dump_image(const GameImage *img, const char *path) {
    uint64_t start = img->mods[0].base;
    uint64_t end = img->mods[img->count - 1].base + img->mods[img->count - 1].size;
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(guest_mem + start, 1, end - start, f) != end - start) {
        perror(path);
        if (f) fclose(f);
        return -1;
    }
    fclose(f);
    printf("Wrote guest memory 0x%" PRIx64 "..0x%" PRIx64 " to %s\n", start, end, path);
    return 0;
}

#ifndef __ANDROID__
/* The project was called LAARecomp until 2026-11-07: its desktop folders (settings, shader cache, saves and fonts)
 * move to the new name once */
static void move_old_folders(void) {
    const char *home = getenv("HOME");
    static const char *const parents[] = { ".config", ".cache", ".local/share" };
    char from[4096], to[4096];
    for (int i = 0; home && i < 3; i++) {
        snprintf(from, sizeof from, "%s/%s/LAARecomp", home, parents[i]);
        snprintf(to, sizeof to, "%s/%s/ZLAA", home, parents[i]);
        struct stat st;
        if (stat(from, &st) == 0 && stat(to, &st) != 0 && rename(from, to) == 0) printf("moved %s to %s\n", from, to);
    }
}
#endif

#ifdef __ANDROID__
/* Something the app can't go on after: tell the player in a dialog (the log has the details). From any thread. */
static void fatal_message(const char *text) {
    char all[900];
    snprintf(all, sizeof all, "%s\n\nThe details are in log.txt, in the app's folder (Android/data/io.github.zlaa/files). "
             "Please include that file if you report this.", text);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "ZLAA", all, NULL);
}
#endif

/* Tilt-Shift Blur off (LAA_TILT_SHIFT=0): the post-process looks its blur's shader parameters up by the name
 * "PFXTiltShiftParam" in main's read-only data, once at boot; under another name its shader gets none and draws no blur (as
 * the community "blur removal" patches do). Changed before the game starts: the next start after the setting. */
static void tilt_shift(const GameImage *img) {
    const char *v = getenv("LAA_TILT_SHIFT");
    if (!(v && *v && atoi(v) == 0)) return;
    static const char name[] = "PFXTiltShiftParam";              /* (with its 0) */
    uint8_t *at = NULL;
    int found = 0;
    for (int k = 0; k < img->count; k++) {
        const GameModule *m = &img->mods[k];
        if (strcmp(m->name, "main") != 0) continue;
        uint8_t *ro = guest_mem + m->base + m->ro_off;
        for (uint64_t o = 0; o + sizeof name <= m->ro_size; o++)
            if (ro[o] == 'P' && memcmp(ro + o, name, sizeof name) == 0) { at = ro + o; found++; }
    }
    if (found != 1) { printf("game: the tilt-shift blur's name isn't where it was expected (%d found): blur left on\n", found); return; }
    *at = 'X';
    printf("game: tilt-shift blur off\n");
}

/* 30 FPS (exec.c): the engine runs one update per vsync and catches a missed one up with an extra update, but it
 * forgives a missed vsync when the frame's CPU time was under 13.33 ms and its GPU time under 14.17 ms (64-bit ns that
 * guarded initializers store: "mov w, #0x7354; movk w, #0xcb, lsl #16" and "#0x2a8a; #0xd8", then "str x, [x8, #off]"
 * after an adrp). At 30 fps those cheap frames would lose an update (the game at 75% speed): exec.c sets both to 0. */
static uint64_t adrp_page(uint64_t pc, uint32_t w, int n) {
    if ((w & 0x9F00001F) != (0x90000000u | (uint32_t)n)) return 0;
    int64_t imm = (int64_t)(((w >> 29) & 3) | (((w >> 5) & 0x7FFFF) << 2));
    if (imm & (1 << 20)) imm -= 1 << 21;
    return (pc & ~0xFFFull) + (uint64_t)(imm << 12);
}

static uint64_t find_store64(const GameModule *m, uint32_t lo16, uint32_t hi16) {
    uint64_t lo = m->base + m->text_off, hi = lo + m->text_size;
    for (uint64_t a = lo + 4; a + 16 <= hi; a += 4) {
        uint32_t movk = g_ld32(a);
        if ((movk & 0xFFFFFFE0) != (0x72A00000u | (hi16 << 5))) continue;
        int t = (int)(movk & 31);
        if (g_ld32(a - 4) != (0x52800000u | (lo16 << 5) | (uint32_t)t)) continue;
        for (uint64_t q = a + 4; q <= a + 12; q += 4) {
            uint32_t str = g_ld32(q);
            if ((str & 0xFFC0001F) != (0xF9000000u | (uint32_t)t)) continue;
            int n = (int)((str >> 5) & 31);
            uint64_t off = ((str >> 10) & 0xFFF) * 8;
            for (uint64_t p = a - 8; p >= a - 24 && p >= lo; p -= 4) {
                uint64_t page = adrp_page(p, g_ld32(p), n);
                if (page) return page + off;
            }
        }
    }
    return 0;
}

static void find_catchup_limits(const GameImage *img) {
    for (int k = 0; k < img->count; k++) {
        const GameModule *m = &img->mods[k];
        if (strcmp(m->name, "main") != 0) continue;
        uint64_t cpu = find_store64(m, 0x7354, 0xcb), gpu = find_store64(m, 0x2a8a, 0xd8);
        if (cpu && gpu) {
            nvn_set_catchup_limits(cpu, gpu);
            const char *r = getenv("LAA_FRAME_RATE");
            if (r && atoi(r) == 30) printf("game: 30 FPS (frame catch-up limits at %#llx, %#llx)\n", (unsigned long long)cpu, (unsigned long long)gpu);
        }
        else printf("game: the frame catch-up limits weren't found: 30 FPS will run the game slower\n");
    }
}

/* Fill Screen, on a screen wider than 16:9 (most phones: 19.5:9 to 20:9): the game's 3D view drawn as wide as the
 * screen (the game library's aspect sites read recomp_wide_aspect), its HUD laid out in a 16:9 part in the middle (the
 * HUD's horizontal scale, 2/1280 in main's read-only data, made 2/(720 x aspect)), and the picture stretched over the
 * screen. Off, or with game code made before Fill Screen: the 16:9 picture with black bars at the sides. */
static void fill_screen(void *window, const GameImage *img) {
    int w = 0, h = 0;
    if (!window || !SDL_GetWindowSizeInPixels(window, &w, &h) || h <= 0) return;
    double a = (double)w / h;
    const char *fa = getenv("LAA_FILL_ASPECT");      /* (test: as if the screen were this wide, e.g. 2.22 = 20:9) */
    if (fa && atof(fa) > 0) a = atof(fa);
    if (a <= 16.0 / 9 * 1.01) return;               /* (16:9, or not wider: nothing to fill) */
    const char *v = getenv("LAA_FILL_SCREEN");
    if (v && *v && atoi(v) == 0) { printf("screen: %dx%d: Fill Screen off: black bars at the sides\n", w, h); return; }
    if (!game_lib_has_wide()) {
        printf("screen: %dx%d: this game code has no Fill Screen yet (made by an older ZLAA: Build Game): black bars\n", w, h);
        return;
    }
    static const uint8_t row[16] = { 0xcd, 0xcc, 0xcc, 0x3a, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x80 };   /* 2/1280, 0, 0, -0 */
    uint8_t *at = NULL;
    int found = 0;
    for (int k = 0; k < img->count; k++) {
        const GameModule *m = &img->mods[k];
        if (strcmp(m->name, "main") != 0) continue;
        uint8_t *ro = guest_mem + m->base + m->ro_off;
        for (uint64_t o = 0; o + sizeof row <= m->ro_size; o += 4)
            if (memcmp(ro + o, row, sizeof row) == 0) { at = ro + o; found++; }
    }
    if (found != 1) {                                /* (not this game's layout: the HUD would be stretched) */
        printf("screen: %dx%d: the HUD's scale isn't where it was expected (%d found): Fill Screen left off\n", w, h, found);
        return;
    }
    float hud = (float)(2.0 / (720.0 * a));
    memcpy(at, &hud, sizeof hud);
    recomp_wide_aspect = (float)a;
    render_set_fill(1);
    printf("screen: %dx%d: Fill Screen: aspect %.3f, the HUD laid out 16:9 in the middle\n", w, h, a);
}

int main(int argc, char **argv) {
    const char *exefs = NULL, *romfs = NULL, *dump = NULL;
#ifdef LAA_HAVE_UI
    main_argv = argv;
#endif
#ifndef __ANDROID__
    move_old_folders();
    printf("ZLAA %s (build %s)\n", LAA_VERSION, LAA_COMMIT);
#endif
    int headless = 0;
    for (int k = 1; k < argc; k++) {
        if (strcmp(argv[k], "--romfs") == 0 && k + 1 < argc) romfs = argv[++k];
        else if (strcmp(argv[k], "--headless") == 0) headless = 1;
        else if (strcmp(argv[k], "--dump-image") == 0 && k + 1 < argc) dump = argv[++k];
        else if (!exefs && argv[k][0] != '-') exefs = argv[k];
        else exefs = NULL, k = argc;   /* anything else: show usage */
    }
#ifdef __ANDROID__
    android_setup(&exefs, &romfs);
#endif
    if (!exefs) {
        fprintf(stderr, "usage: %s <exefs dir> [--romfs DIR] [--headless] [--dump-image FILE]\n", argv[0]);
        return 2;
    }
    if (gmem_reserve() != 0) return 1;

    /* the window first: the start menu shows in it before anything of the game is loaded */
    void *window = NULL;
#ifdef LAA_HAVE_SDL
    if (!headless) {
        SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");   /* (Back is ours: the menus) */
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
            fprintf(stderr, "No window: %s\n", SDL_GetError());
        } else {
#ifdef __ANDROID__
            /* SDL's activity sets the screen orientation from the window's size, and a 0x0 window
             * isn't wider than tall: without this hint it turns the app to portrait */
            SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
            render_on_fatal(fatal_message);
            window = SDL_CreateWindow("ZLAA", 0, 0, SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN);
#else
            int ww = 1280, wh = 720;                 /* (LAA_WINDOW=WxH: another size, e.g. a phone's shape) */
            if (getenv("LAA_WINDOW")) sscanf(getenv("LAA_WINDOW"), "%dx%d", &ww, &wh);
            window = SDL_CreateWindow("ZLAA", ww, wh, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
#endif
            if (!window) fprintf(stderr, "No window: %s\n", SDL_GetError());
            else if (render_init(window) != 0) { SDL_DestroyWindow(window); window = NULL; }
            else SDL_AddEventWatch(lifecycle, NULL);
        }
#ifdef __ANDROID__
        /* No screen on Android means nothing to see or do: say why and close (a device whose graphics driver
         * lacks what ZLAA needs, mostly), instead of running the game unseen */
        if (!window) {
            char text[600];
            snprintf(text, sizeof text, "ZLAA can't run on this device yet.\n\n%s",
                     render_error()[0] ? render_error() : "It couldn't open its window.");
            fatal_message(text);
            fflush(NULL);
            _exit(1);
        }
#endif
    }
#else
    (void)headless;
#endif
    if (!window) printf("Running without a window\n");

    char game_dir[4096];   /* the game's code: libgame-<build id>.so, in $LAA_GAME_DIR or next to this program */
    const char *dir = getenv("LAA_GAME_DIR");
    ssize_t n = dir ? 0 : readlink("/proc/self/exe", game_dir, sizeof game_dir - 1);
    if (dir) snprintf(game_dir, sizeof game_dir, "%s", dir);
    else if (n > 0) { game_dir[n] = 0; *strrchr(game_dir, '/') = 0; }
    else snprintf(game_dir, sizeof game_dir, ".");
    char romfs_default[4096];
    if (!romfs) {
        snprintf(romfs_default, sizeof romfs_default, "%s/../romfs", exefs);
        romfs = romfs_default;
    }

#ifdef LAA_HAVE_UI
#ifdef __ANDROID__
    setenv("LAA_RES_DIR", "res", 0);                 /* (the APK's assets; pl.c's fonts read it even without menus) */
#elif defined(LAA_RES_DIR)
    setenv("LAA_RES_DIR", LAA_RES_DIR, 0);
#endif
    menu = window && menu_wanted();
    if (menu) {
        char config[4096], res[4096];
        const char *home = getenv("HOME");
        if (getenv("LAA_CONFIG")) snprintf(config, sizeof config, "%s", getenv("LAA_CONFIG"));
        else {
            snprintf(config, sizeof config, "%s/.config/ZLAA", home ? home : ".");
            char parent[4096];
            snprintf(parent, sizeof parent, "%s/.config", home ? home : ".");
            mkdir(parent, 0755);
            mkdir(config, 0755);
            strncat(config, "/config.json", sizeof config - strlen(config) - 1);
        }
#ifdef __ANDROID__
        snprintf(res, sizeof res, "%s", getenv("LAA_RES_DIR") ? getenv("LAA_RES_DIR") : "res");   /* (the APK's assets) */
#else
        snprintf(res, sizeof res, "%s", getenv("LAA_RES_DIR") ? getenv("LAA_RES_DIR") : LAA_RES_DIR);
#endif
        UiPaths p = { exefs, romfs, game_dir, getenv("LAA_GAME_IMPORT"), config, res };
#ifndef __ANDROID__
        dialog_window = window;
#endif
        cheats_set_reader(read_res_file);           /* (the Cheats tab reads ZLAA's cheats from the APK too) */
        menu = ui_init(window, &p) == 0;
        if (!menu) fprintf(stderr, "menu: couldn't start; starting the game\n");
    }
    if (menu && ui_skip_start()) printf("menu: start screen skipped (Skip Main Menu)\n");
    else if (menu) {                                 /* the start screen, until Play or Quit */
        ui_start_menu();
        for (int r = UI_NONE; r != UI_PLAY;) {
            open_pad();
            SDL_Event e;
            while (SDL_PollEvent(&e)) {
                if (e.type == SDL_EVENT_QUIT) { fflush(NULL); _exit(0); }
                if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) render_resized();
                menu_event(&e);
            }
            r = ui_frame();
            if (r == UI_QUIT) { fflush(NULL); _exit(0); }
            if (ui_settings_changed()) settings_changed();
        }
    }
    if (menu) {
        if (pad) map_face_buttons(pad);              /* (the settings as Play applied them) */
        kernel_settings_gen++;
        exefs = ui_game_exefs();                     /* (the player may have chosen other game files) */
        romfs = ui_game_romfs();
    }
#endif

    mods_scan();                                     /* (the code mods that are on pick the game library) */
#ifdef LAA_HAVE_SDL
    cheats_load(exefs, read_res_file, 0);            /* (cheats.h: run at each present) */
#else
    cheats_load(exefs, NULL, 0);
#endif
    if (game_lib_load(exefs, game_dir, getenv("LAA_GAME_IMPORT")) != 0) return 1;
    cheats_set_code_built_in(mods_code_is_built_in() == 1);   /* (the code cheats that are on: in this game code?) */

    GameImage img;
    if (nso_load_exefs(exefs, LOAD_BASE, &img) != 0) return 1;
    for (int k = 0; k < img.count; k++) {
        const GameModule *m = &img.mods[k];
        printf("  %-8s 0x%09" PRIx64 "  size 0x%08" PRIx64 "  build id ", m->name, m->base, m->size);
        for (int b = 0; b < 8; b++) printf("%02X", m->build_id[b]);
        printf("...\n");
    }
    printf("Loaded %d modules; %" PRIu64 " recompiled functions linked\n", img.count, game_func_count);

    if (dump) return dump_image(&img, dump) != 0;

    /* the player's mods (mods.h): data patches into the loaded modules, romfs folders over the game's */
    mods_patch(&img);
    fill_screen(window, &img);
    tilt_shift(&img);
    find_catchup_limits(&img);
    apply_game_options();
    if (recomp_text_speed && !game_lib_has_text()) printf("game: Text Speed needs Build Game (this game code has no text sites)\n");
    if (recomp_move_360 && !game_lib_has_move()) printf("game: 360 Movement needs Build Game (this game code has no site for it)\n");
    if (recomp_walk_speed > 0 && !game_lib_has_walk()) printf("game: Walk Speed needs Build Game (this game code has no sites for it)\n");
    {
        const char *roots[65];
        char merged[4200];
        int which[65], taken[65] = { 0 }, replaced[65] = { 0 }, lost[65] = { 0 };
        mods_analyse(romfs);                          /* (where mods change parts of the same file: merged files first) */
        int first = mods_merge(merged, sizeof merged) > 0;
        if (first) { roots[0] = merged; which[0] = -1; }
        int n = first + mods_romfs_roots(roots + first, which + first, 64);
        if (romfs_open_layers(romfs, roots, n, taken, replaced, lost) != 0) return 1;
        for (int k = first; k < n; k++) {
            Mod *m = mods_get(which[k]);
            m->replaced = replaced[k]; m->added = taken[k] - replaced[k]; m->lost = lost[k];
        }
        for (int i = 0; i < mods_count(); i++)
            printf("mods: %s %s\n", mods_get(i)->on ? "on: " : "off:", mods_get(i)->name);
    }
    if (kernel_init(exefs, &img) != 0) return 1;
    hle_init(&kproc.image);
    nvn_init();
    movie_init(&kproc.image);             /* the game's graphics calls now come to runtime/nvn */
    trace_symbols_init(&kproc.image);     /* LAA_TRACE_SYMBOLS (debugging) */

#ifdef LAA_HAVE_SDL
    game_started = 1;
#endif
    if (kernel_start_main() != 0) return 1;

    for (;;) {
#ifdef LAA_HAVE_SDL
        SDL_Event e;
        while (window && SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) { fflush(NULL); _exit(0); }   /* (exit() under running threads: see vk_fail) */
            if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) render_resized();
#ifdef LAA_HAVE_UI
            if (menu && ui_open()) { menu_event(&e); continue; }
            int down;
            if (menu && menu_action(&e, &down) == UI_MENU && down) { pause_game(); continue; }
            int t = touch_event(&e);
            if (t == TOUCH_MENU_TAPPED && menu) { pause_game(); continue; }
            if (t == TOUCH_EDIT_DONE) {              /* the layout editor's Done: kept with the settings */
                char layout[1024];
                touch_layout_text(layout, sizeof layout);
                ui_set_value("LAA_TOUCH_LAYOUT", layout);
                touch_edit(0);
                printf("touch: layout %s\n", *layout ? layout : "(default)");
                continue;
            }
#else
            touch_event(&e);
#endif
            input_event(&e);
        }
#ifdef LAA_HAVE_UI
        static uint64_t pause_at = 1;                /* LAA_UI_PAUSE_AT=seconds: pause once then (tests) */
        if (pause_at == 1) pause_at = getenv("LAA_UI_PAUSE_AT") ? SDL_GetTicks() + (uint64_t)(atof(getenv("LAA_UI_PAUSE_AT")) * 1000) : 0;
        if (menu && pause_at && SDL_GetTicks() >= pause_at && !ui_open()) { pause_at = 0; pause_game(); }
        if (menu && pause_on_return && !ui_open()) pause_game();
        pause_on_return = 0;
        if (menu && ui_open()) {
            rumble_update(0);
            int r = ui_frame();
            if (r == UI_QUIT) { fflush(NULL); _exit(0); }
            if (r == UI_RESTART) restart_app();
            if (ui_settings_changed()) settings_changed();
            if (r == UI_RESUME || r == UI_EDIT_TOUCH) {
                printf("menu: resumed%s\n", r == UI_EDIT_TOUCH ? ", editing the touch controls" : "");
                if (r == UI_EDIT_TOUCH) touch_edit(1);
                render_ui_set(0);
                kernel_set_suspended(SUSPEND_MENU, 0);
            }
            continue;
        }
#endif
        if (window) read_input();
#endif
        if (kernel_wait_main(window ? 10 : 1000)) break;   /* the game ended */
    }
    printf("kernel: main thread exited\n");
    return 0;
}
