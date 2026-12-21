/*
 * ui.h - the menus (runtime/ui, made with the RmlUi library), as host/main.c sees them:
 * the start screen shown before the game loads (Play, Settings, Quit; whether the game files and
 * the game code are there) and the pause menu over the running game. Settings are saved in a
 * config file and become LAA_* environment variables when the game starts (env.txt lines win).
 */
#ifndef UI_H
#define UI_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *exefs, *romfs;               /* the player's game files */
    const char *game_dir, *game_import;      /* where libgame-<id>.so is opened, and imported from (or NULL) */
    const char *config;                      /* the settings file */
    const char *res;                         /* the menu's own files (documents, style sheets, fonts) */
} UiPaths;

/* What the menu is told; main.c turns buttons, keys and the stick into these */
enum { UI_UP, UI_DOWN, UI_LEFT, UI_RIGHT, UI_ACCEPT, UI_BACK, UI_TAB_PREV, UI_TAB_NEXT, UI_MENU, UI_ACTIONS };
enum { UI_NONE, UI_PLAY, UI_QUIT, UI_RESUME, UI_EDIT_TOUCH, UI_RESTART };
/* (EDIT_TOUCH: resume, editing the touch layout; RESTART: the pause menu's quit: the app starts again, at the start
 * screen) */

int ui_init(void *sdl_window, const UiPaths *paths);   /* after render_init; 0 = ok */
void ui_start_menu(void);                /* show the start screen */
int ui_skip_start(void);                 /* 1: Skip Main Menu is on and the game is ready (settings applied) */
void ui_pause(void);                     /* show the pause menu (the game is suspended by the caller) */
int ui_open(void);                       /* a menu is showing */
void ui_input(int action, int down);     /* a press (down = 1) or release */
void ui_pointer(const void *sdl_event);  /* mouse or touch (an SDL event) */
/* Draw a frame of the open menu (waits for the screen's refresh); returns what the player chose (UI_NONE:
 * nothing yet; UI_PLAY, UI_QUIT, UI_RESUME close the menu) */
int ui_frame(void);
void ui_apply_settings(void);            /* settings -> environment variables */
void ui_set_value(const char *name, const char *value);   /* save one ("": back to unset) and set it now */
const char *ui_game_exefs(void);         /* the game files in use (the player can choose others: Game Files) */
const char *ui_game_romfs(void);

/* Provided by main.c: finding the game files. Android: "All files access" lets the app read them in
 * place; the picker's answer comes later (host_picked_folder: 1 = answered, out "" = cancelled) */
int host_files_access(void);
void host_request_files_access(void);
void host_pick_folder(void);
int host_picked_folder(char *out, size_t size);
void host_share_log(void);                /* Android: the share sheet with log.txt and log.prev.txt */
void host_export_saves(const char *dir);  /* Android: the save dialog, then dir's save files into the chosen .zip */
void host_import_saves(const char *dir);  /* Android: the file picker; the chosen .zip / save files into dir */
int host_saves_result(char *out, size_t size);   /* 0 = no answer yet; "" cancelled, "ok\t<name>", "error\t<why>" */
void host_add_mod(const char *dir);       /* Android: the file picker; the chosen .zip unpacked into dir */
void host_add_cheats(const char *dir);    /* as host_add_mod, a .txt cheat file too (its answer: host_mod_result) */
int host_mod_result(char *out, size_t size);     /* as host_saves_result ("fd\t<open file>\t<its name>") */
int host_unpack_mod(int fd, const char *dir, char *err, size_t size);   /* that file unpacked into dir: files, or -1 */

/* Button Remapping (Settings > Input): the menu asks for a controller button; main.c hands it the next one pressed
 * (a source: an SDL gamepad button, or 100 / 101 for the left / right trigger) */
int ui_waiting_for_button(void);
void ui_button_pressed(int source);
/* Provided by main.c: the game's buttons that can be remapped (targets), their default sources, sources' names */
int host_pad_targets(void);
const char *host_pad_target_name(int target);
int host_pad_default(int target);
void host_pad_source_name(int source, char *out, size_t size);

/* Provided by main.c: building the game's code on the phone (Android: host/builder.c; elsewhere -1 / idle) */
enum { UI_BUILD_IDLE, UI_BUILD_PREPARING, UI_BUILD_TRANSLATING, UI_BUILD_COMPILING, UI_BUILD_LINKING, UI_BUILD_DONE,
       UI_BUILD_FAILED };
int host_build_start(const char *exefs, int speed);   /* 0 = started (or running); speed 0 cool, 1 balanced, 2 fast */
int host_build_progress(double *fraction, char *detail, size_t size, double *elapsed, int *cooling);   /* -> UI_BUILD_* */
void host_build_cancel(void);
/* Provided by main.c: is a newer ZLAA out? GitHub's latest release, asked in the background; host_update_result:
 * 1 = answered, out = the release's tag ("v0.1.2"; "" when it couldn't tell, e.g. offline) */
void host_update_check(void);
int host_update_result(char *out, size_t size);
/* Updating in the app (Android: the APK downloaded, checked, and handed to Android's installer; elsewhere not
 * possible: host_update_possible 0, and the badge opens the release page) */
enum { UI_UPDATE_IDLE, UI_UPDATE_DOWNLOADING, UI_UPDATE_VERIFYING, UI_UPDATE_INSTALLING, UI_UPDATE_FAILED,
       UI_UPDATE_PERMISSION };
int host_update_possible(void);
void host_update_start(void);
void host_update_cancel(void);
int host_update_status(double *done_mb, double *total_mb, char *message, size_t size);   /* -> UI_UPDATE_* */
int ui_settings_changed(void);           /* 1 once after the player changed a setting */

#ifdef __cplusplus
}
#endif
#endif
