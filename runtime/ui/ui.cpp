/*
 * ui.cpp - the menus: the start screen, the settings window and the pause menu.
 *
 * They are RmlUi documents (res/ui: .rml files are HTML-like markup, .rcss files CSS-like style sheets) in our
 * own "Koholint at night" look. RmlUi lays them out, animates them and tells ui_render.cpp what to draw;
 * this file loads them, feeds them input and reacts to clicks. The controller moves the focus
 * between buttons (RmlUi's spatial navigation: the arrow keys) and A "clicks" the focused one
 * (RmlUi clicks the focused element on Enter); touch works as a mouse.
 *
 * Settings are a table (kSettings): each one is an environment variable the runtime already reads
 * (LAA_DOCKED, LAA_SHOW_FPS, ...) and its choices. They are saved in the config file as
 * {"NAME": "value", ...} and set as environment variables when the game starts; a variable that was
 * already set (env.txt, the shell) stays as it is, and the settings window shows it as fixed.
 */
#include "ui.h"
#include "ui_internal.h"
extern "C" {
#include "game_lib.h"
#include "mods.h"
#include "cheats.h"
}
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <string>
#include <thread>
#include <vector>

#ifndef LAA_VERSION
#define LAA_VERSION "dev"
#endif
#if __has_include("laa_build_info.h")
#include "laa_build_info.h"                              /* (LAA_COMMIT, made at every build) */
#endif
#ifndef LAA_COMMIT
#define LAA_COMMIT "unknown"
#endif

#define LAA_PROJECT_URL "https://github.com/timbo722/ZLAA"
#define LAA_PROJECT_URL_SHORT "github.com/timbo722/ZLAA"

namespace {

/* ---- settings ---- */

struct Choice { const char *label, *value; };          /* value NULL: the variable is left unset */
struct Setting {
    const char *tab, *name, *var;
    std::vector<Choice> choices;
    int fallback;                                       /* the choice when the config doesn't say */
    const char *help;
    bool slider = false;                                /* shown as a bar (steps of one scale), not just the label */
};

const char *const kTabs[] = { "Video", "Input", "Audio", "Interface", "Mods", "Cheats", "About" };

#define NEXT_START " Applies the next time the game starts."

/* (each setting: a title, one short sentence) */
const std::vector<Setting> kSettings = {
    { "Video", "Console Mode", "LAA_DOCKED", { { "Handheld (720p)", NULL }, { "Docked (1080p)", "1" } }, 0,
      "Docked renders at up to 1080p: sharper, but uses more power." },
    { "Video", "Fill Screen", "LAA_FILL_SCREEN", { { "On", NULL }, { "Off", "0" } }, 0,
      "On screens wider than 16:9, shows more of the world instead of black bars at the sides." },
    { "Video", "Frame Rate", "LAA_FRAME_RATE", { { "60 FPS", NULL }, { "30 FPS", "30" } }, 0,
      "30 FPS draws half as many frames: cooler and longer battery life, but less smooth." },
    { "Video", "Screen Filter", "LAA_SCREEN_FILTER", { { "Off", NULL }, { "Game Boy", "1" }, { "Grey", "2" } }, 0,
      "Shows the game in four shades, like the original Game Boy's green screen or a grey one." },
    { "Video", "Tilt-Shift Blur", "LAA_TILT_SHIFT", { { "On", NULL }, { "Off", "0" } }, 0,
      "The game's soft blur at the top and bottom of the screen. Off shows everything sharp." NEXT_START },
    { "Video", "Show FPS Counter", "LAA_SHOW_FPS", { { "Off", NULL }, { "On", "1" } }, 0,
      "Show the frame rate in a corner of the screen." },
    { "Video", "FPS Counter Position", "LAA_FPS_CORNER",
      { { "Bottom Left", NULL }, { "Bottom Right", "1" }, { "Top Left", "2" }, { "Top Right", "3" } }, 0,
      "The corner the FPS counter sits in." },
    { "Input", "Button Layout", "LAA_SWAP_FACE", { { "Nintendo Style", NULL }, { "Xbox Style", "1" } }, 0,
      "Xbox Style swaps A with B and X with Y, for controllers labelled that way." },
    { "Input", "Touch Controls", "LAA_TOUCH", { { "Auto", NULL }, { "Always", "1" }, { "Off", "0" } }, 0,
      "Auto shows the buttons when you touch the screen and hides them when a controller is used." },
    { "Input", "Touch Movement", "LAA_TOUCH_STICK", { { "D-Pad", NULL }, { "Joystick", "1" } }, 0,
      "Shows either a d-pad or a joystick on the touchscreen." },
    { "Input", "Touch Button Layout", "LAA_TOUCH_SWAP", { { "Nintendo Style", NULL }, { "Xbox Style", "1" } }, 0,
      "Changes the touchscreen layout of ABXY. Does not change anything if using a controller." },
    { "Input", "Touch Stick Position", "LAA_TOUCH_FIXED", { { "Follows Your Thumb", NULL }, { "Stays in Place", "1" } },
      0, "Choose if the joystick follows where your thumb is placed." },
    { "Input", "Touch Controls Opacity", "LAA_TOUCH_OPACITY",
      { { "20%", "20" }, { "30%", "30" }, { "40%", "40" }, { "50%", "50" }, { "60%", "60" }, { "70%", "70" },
        { "80%", "80" }, { "90%", "90" }, { "100%", NULL } }, 8,
      "How see-through the touch controls are.", true },
    { "Input", "Touch Layout", "LAA_TOUCH_LAYOUT", { { "Default", NULL }, { "Custom", NULL } }, 0,
      "Move and resize the touch controls from the pause menu." },
    { "Input", "Stick Dead Zone", "LAA_DEADZONE",
      { { "Small", "2000" }, { "Normal", NULL }, { "Large", "8000" } }, 1,
      "How far a stick must move before it counts. Larger stops drift." },
    { "Input", "360 Movement", "LAA_MOVE_360", { { "Off", NULL }, { "On", "1" } }, 0,
      "Link walks in the stick's exact direction, not only in 8 directions." },
    { "Input", "Walk Speed", "LAA_WALK_SPEED", { { "Normal", NULL }, { "Faster", "1.25" }, { "Fastest", "1.5" } }, 0,
      "How fast Link walks. The Pegasus Boots, swimming and jumps are unchanged." },
    { "Input", "Rumble", "LAA_RUMBLE", { { "On", NULL }, { "Off", "0" } }, 0,
      "Shake the controller when the game does." },
    { "Audio", "Master Volume", "LAA_VOLUME",
      { { "Off", "0" }, { "25%", "0.75" }, { "50%", "1.5" }, { "75%", "2.25" }, { "100%", "3" }, { "125%", "3.75" },
        { "150%", "4.5" }, { "200%", "6" } }, 4,
      "The volume of the whole game." },
    { "Interface", "Game Language", "LAA_LANGUAGE",
      { { "English (US)", NULL }, { "English (UK)", "en-GB" }, { "French", "fr" }, { "French (Canada)", "fr-CA" },
        { "German", "de" }, { "Italian", "it" }, { "Spanish (Spain)", "es" }, { "Spanish (Latin America)", "es-419" },
        { "Dutch", "nl" }, { "Russian", "ru" }, { "Japanese", "ja" }, { "Korean", "ko" },
        { "Chinese (Simplified)", "zh-Hans" }, { "Chinese (Traditional)", "zh-Hant" } }, 0,
      "The language of the game's text." NEXT_START },
    { "Interface", "Text Speed", "LAA_TEXT_SPEED", { { "Normal", NULL }, { "Fast", "1" }, { "Instant", "2" } }, 0,
      "How fast message text appears. Questions and timed lines are unchanged." },
    { "Interface", "Check for Updates", "LAA_UPDATE_CHECK", { { "On", NULL }, { "Off", "0" } }, 0,
      "Check for updates on GitHub once the app starts." },
    { "Interface", "Skip Main Menu", "LAA_SKIP_MENU", { { "Off", NULL }, { "On", "1" } }, 0,
      "Start the game right away when opening ZLAA. Settings stay in the pause menu." },
    { "Interface", "Show Shader Compilation", "LAA_SHADER_OSD", { { "Off", NULL }, { "On", "1" } }, 0,
      "Show an overlay while shaders are being compiled for your device." },
};

std::map<std::string, std::string> config;              /* NAME -> value, as saved */
std::map<std::string, bool> fixed;                      /* set outside the menu (env.txt): not ours to change */
UiPaths paths;                                          /* (pointing into path_copies: the caller's may go away) */
std::string path_copies[6];

/* (Touch Layout: the controls' places as text, made by the editor in the game: Custom when there is any) */
bool is_layout(const Setting &s) { return strcmp(s.var, "LAA_TOUCH_LAYOUT") == 0; }

int choice_of(const Setting &s) {
    if (is_layout(s) && !fixed[s.var]) return config.count(s.var) && !config[s.var].empty() ? 1 : 0;
    if (fixed[s.var]) {
        const char *v = getenv(s.var);
        for (size_t i = 0; i < s.choices.size(); i++)
            if (s.choices[i].value && v && strcmp(s.choices[i].value, v) == 0) return (int)i;
        return v ? -1 : 0;
    }
    auto it = config.find(s.var);
    if (it == config.end()) return s.fallback;
    for (size_t i = 0; i < s.choices.size(); i++)
        if ((s.choices[i].value ? s.choices[i].value : "") == it->second) return (int)i;
    return s.fallback;
}

/* The config file: one flat JSON object of strings */
void load_config() {
    FILE *f = fopen(paths.config, "rb");
    if (!f) return;
    std::string text;
    char buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    fclose(f);
    std::vector<std::string> strings;                   /* every "..." in order: name, value, name, value */
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] != '"') continue;
        std::string s;
        for (i++; i < text.size() && text[i] != '"'; i++) {
            if (text[i] == '\\' && i + 1 < text.size()) i++;
            s += text[i];
        }
        strings.push_back(s);
    }
    for (size_t i = 0; i + 1 < strings.size(); i += 2) config[strings[i]] = strings[i + 1];
}

void save_config() {
    std::string tmp = std::string(paths.config) + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f) { perror(tmp.c_str()); return; }
    fprintf(f, "{\n");
    size_t k = 0;
    for (auto &kv : config) {
        std::string v;
        for (char c : kv.second) { if (c == '"' || c == '\\') v += '\\'; v += c; }
        fprintf(f, "  \"%s\": \"%s\"%s\n", kv.first.c_str(), v.c_str(), ++k < config.size() ? "," : "");
    }
    fprintf(f, "}\n");
    if (fclose(f) == 0) rename(tmp.c_str(), paths.config);
}

/* ---- RmlUi's view of the system: time, logging, files ---- */

class System : public Rml::SystemInterface {
public:
    double GetElapsedTime() override { return SDL_GetTicksNS() / 1e9; }
    bool LogMessage(Rml::Log::Type type, const Rml::String &message) override {
        if (type <= Rml::Log::LT_WARNING) fprintf(stderr, "ui: %s\n", message.c_str());
        return true;
    }
};

/* Files through SDL: on Android a relative path is read from the APK's assets */
class Files : public Rml::FileInterface {
public:
    Rml::FileHandle Open(const Rml::String &path) override {
        std::string full = path[0] == '/' ? path : std::string(paths.res) + "/" + path;
        SDL_IOStream *io = SDL_IOFromFile(full.c_str(), "rb");
        if (!io) fprintf(stderr, "ui: can't open %s: %s\n", full.c_str(), SDL_GetError());
        return (Rml::FileHandle)io;
    }
    void Close(Rml::FileHandle file) override { SDL_CloseIO((SDL_IOStream *)file); }
    size_t Read(void *buffer, size_t size, Rml::FileHandle file) override { return SDL_ReadIO((SDL_IOStream *)file, buffer, size); }
    bool Seek(Rml::FileHandle file, long offset, int origin) override {
        SDL_IOWhence w = origin == SEEK_SET ? SDL_IO_SEEK_SET : origin == SEEK_CUR ? SDL_IO_SEEK_CUR : SDL_IO_SEEK_END;
        return SDL_SeekIO((SDL_IOStream *)file, offset, w) >= 0;
    }
    size_t Tell(Rml::FileHandle file) override { return (size_t)SDL_TellIO((SDL_IOStream *)file); }
    size_t Length(Rml::FileHandle file) override { return (size_t)SDL_GetIOSize((SDL_IOStream *)file); }
};

System sys;
Files files;
SDL_Window *window;
Rml::Context *context;
Rml::ElementDocument *start_doc, *settings_doc, *pause_doc, *build_doc, *update_doc, *news_doc;
int showing;                                             /* 0: no menu, 1: start screen, 2: pause menu */
int update_asked;                                        /* the update check: 1 asked, 2 answered */
std::string update_tag;                                  /* the newer release's tag ("v0.1.2") */
int result;                                              /* what ui_frame returns next */
int game_ready;                                          /* the start screen's Play works */
int needs_build;                                         /* the game files are there, their code isn't: Build Game */
int needs_files;                                         /* no game files found: Play is Choose Game Files */
int settings_changed;                                    /* (ui_settings_changed) */
std::string tab = "Video";
uint64_t held_since[UI_ACTIONS], repeat_at[UI_ACTIONS];  /* (ns) direction presses repeat while held */

/* LAA_UI_SCRIPT="frame:WHAT,...": presses at menu frames (UP DOWN LEFT RIGHT A B L R MENU), or SHOT (the frame
 * as a PNG in LAA_UI_SHOTS, default "."): menu tests without hands. Frames count from the first menu frame. */
struct ScriptStep { unsigned frame; std::string what; };
std::vector<ScriptStep> script;
unsigned menu_frames, shots;

void load_script() {
    const char *s = getenv("LAA_UI_SCRIPT");
    for (const char *p = s; p && *p;) {
        char *end;
        unsigned f = (unsigned)strtoul(p, &end, 10);
        if (*end != ':') break;
        const char *w = end + 1, *comma = strchr(w, ',');
        script.push_back({ f, std::string(w, comma ? (size_t)(comma - w) : strlen(w)) });
        p = comma ? comma + 1 : NULL;
    }
}

std::string esc(const std::string &s) {                  /* text -> RML */
    std::string o;
    for (char c : s) o += c == '<' ? "&lt;" : c == '>' ? "&gt;" : c == '&' ? "&amp;" : std::string(1, c);
    return o;
}

/* ---- the start screen ---- */

/* "v0.1.2" newer than "0.1.1"? (major.minor.patch, a leading v ignored) */
bool newer_version(const char *tag, const char *mine) {
    int a[3] = { 0, 0, 0 }, b[3] = { 0, 0, 0 };
    if (sscanf(tag + (*tag == 'v'), "%d.%d.%d", &a[0], &a[1], &a[2]) < 2) return false;
    sscanf(mine, "%d.%d.%d", &b[0], &b[1], &b[2]);
    for (int i = 0; i < 3; i++)
        if (a[i] != b[i]) return a[i] > b[i];
    return false;
}

/* The update check (Settings > Interface > Check for Updates): asked once, when the start screen first opens; a
 * newer release shows the badge beside the version. LAA_UPDATE_TEST=v9.9.9 pretends GitHub answered that. */
void start_update_check() {
    if (update_asked) return;
    update_asked = 1;
    for (const Setting &s : kSettings)
        if (strcmp(s.var, "LAA_UPDATE_CHECK") == 0 && choice_of(s) != 0) { update_asked = 2; return; }
    host_update_check();                                 /* (also when faked: the APK's size comes with it) */
}

void poll_update_check() {
    char tag[64];
    if (update_asked != 1) return;
    if (!host_update_result(tag, sizeof tag)) return;
    if (getenv("LAA_UPDATE_TEST")) snprintf(tag, sizeof tag, "%s", getenv("LAA_UPDATE_TEST"));
    update_asked = 2;
    bool newer = newer_version(tag, LAA_VERSION);
    printf("update check: latest release %s, this is %s%s\n", tag[0] ? tag : "unknown", LAA_VERSION,
           newer ? ": update available" : "");
    if (!newer) return;
    update_tag = tag;
    start_doc->GetElementById("version-area")->SetClass("update", true);
}

void focus_first(Rml::ElementDocument *doc, const char *selector);

/* ---- What's New (res/ui/whatsnew.rml): once, the first time the start screen opens after an update ----
 * config "seen_version" = the last version the player saw it in. A new install (no config yet) only records the
 * version. LAA_WHATS_NEW=1 shows it anyway (tests; with LAA_CONFIG=a test file). */
void open_whats_new() {
    bool force = getenv("LAA_WHATS_NEW") && atoi(getenv("LAA_WHATS_NEW"));
    auto it = config.find("seen_version");
    bool updated = it != config.end() ? it->second != LAA_VERSION : !config.empty();
    if (!force && (it == config.end() || it->second != LAA_VERSION)) {
        config["seen_version"] = LAA_VERSION;
        save_config();
    }
    if (!force && !updated) return;
    news_doc->GetElementById("news-version")->SetInnerRML(esc(std::string("ZLAA ") + LAA_VERSION));
    news_doc->Show(Rml::ModalFlag::Modal, Rml::FocusFlag::None);
    news_doc->GetElementById("window")->SetAttribute("open", "");
    focus_first(news_doc, "#news-ok");
}

void close_whats_new() {
    news_doc->GetElementById("window")->RemoveAttribute("open");
    news_doc->Hide();
    focus_first(start_doc, "#play");
}

/* ---- the update window (the badge, on Android): download, check, and Android's installer ---- */


int update_shown_state = -1;

void refresh_update() {
    double done, total;
    char message[512];
    int state = host_update_status(&done, &total, message, sizeof message);
    bool busy = state == UI_UPDATE_DOWNLOADING || state == UI_UPDATE_VERIFYING || state == UI_UPDATE_INSTALLING;
    char b[160];
    const char *v = update_tag.c_str() + (update_tag[0] == 'v');
    if (total > 0) snprintf(b, sizeof b, "ZLAA %s is out. Download it (%.0f MB) and update now?", v, total);
    else snprintf(b, sizeof b, "ZLAA %s is out. Download it and update now?", v);
    update_doc->GetElementById("update-intro")->SetInnerRML(esc(b));
    bool bar = state == UI_UPDATE_DOWNLOADING || state == UI_UPDATE_VERIFYING;
    update_doc->GetElementById("update-track")->SetProperty("display", bar ? "block" : "none");
    update_doc->GetElementById("update-line")->SetProperty("display", bar ? "flex" : "none");
    double f = total > 0 ? done / total : 0;
    update_doc->GetElementById("update-fill")->SetProperty("width", std::to_string((f > 1 ? 1 : f) * 100) + "%");
    snprintf(b, sizeof b, "%d%%", (int)(f * 100));
    update_doc->GetElementById("update-percent")->SetInnerRML(bar ? b : "");
    snprintf(b, sizeof b, total > 0 ? "%.0f of %.0f MB" : "%.0f MB", done, total);
    update_doc->GetElementById("update-size")->SetInnerRML(bar ? b : "");
    const char *detail = state == UI_UPDATE_PERMISSION
                             ? "Allow ZLAA to install apps on the page that opened, then come back and choose Update."
                       : state == UI_UPDATE_VERIFYING ? "Checking the download\xE2\x80\xA6"
                       : state == UI_UPDATE_FAILED ? message : "";
    update_doc->GetElementById("update-detail")->SetInnerRML(esc(detail));
    update_doc->GetElementById("update-detail")->SetProperty("display", *detail ? "block" : "none");
    if (state != update_shown_state) {                   /* the buttons for this state */
        update_shown_state = state;
        update_doc->GetElementById("update-go")->SetInnerRML(busy ? "Cancel" : state == UI_UPDATE_FAILED ? "Try Again" : "Update");
        update_doc->GetElementById("update-go")->SetProperty("display", state == UI_UPDATE_INSTALLING ? "none" : "block");
        update_doc->GetElementById("update-back")->SetInnerRML(busy ? "Hide" : "Not Now");
        if (state == UI_UPDATE_INSTALLING) update_doc->GetElementById("update-back")->Focus(true);
    }
}

void open_update() {
    if (!host_update_possible()) { SDL_OpenURL(LAA_PROJECT_URL "/releases/latest"); return; }
    update_shown_state = -1;
    update_doc->Show(Rml::ModalFlag::Modal, Rml::FocusFlag::None);
    update_doc->GetElementById("window")->SetAttribute("open", "");
    refresh_update();
    focus_first(update_doc, "#update-go");
}

void close_update() {
    update_doc->GetElementById("window")->RemoveAttribute("open");
    update_doc->Hide();
    start_doc->Focus();
    focus_first(start_doc, "#update");
}

void update_go() {
    double d, t;
    char m[8];
    int state = host_update_status(&d, &t, m, sizeof m);
    if (state == UI_UPDATE_DOWNLOADING || state == UI_UPDATE_VERIFYING) host_update_cancel();
    else if (state != UI_UPDATE_INSTALLING) host_update_start();
    refresh_update();
}

void focus_first(Rml::ElementDocument *doc, const char *selector) {
    if (Rml::Element *e = doc->QuerySelector(selector)) e->Focus(true);
}

void show_files_help(const std::string &extra, bool bad);
std::string files_label();
std::string space_label();
void show_space_help();

/* The line above the status chip ("" hides it); with the settings window open, its help pane says it */
void note(const std::string &text, bool bad) {
    if (settings_doc && settings_doc->IsVisible()) { show_files_help(text, bad); return; }
    Rml::Element *e = start_doc->GetElementById("start-note");
    e->SetInnerRML(esc(text));
    e->SetClass("shown", !text.empty());
    e->SetClass("bad", bad);
}

void mods_load();

/* The start screen when the code mods / code cheats that are on aren't in the game code yet (after game_lib_find) */
const char *code_changes_label() {
    int mods = 0, cheats = 0;
    mods_code_counts(&mods, &cheats);
    return mods && cheats ? "Code mods and cheats aren't built in yet"
         : cheats ? "Code cheats aren't built in yet" : "Code mods aren't built in yet";
}

void update_start_status() {
    char id[17] = "";
    std::string status, label, version;
    struct stat st;
    mods_load();                                         /* (the code mods that are on choose the game code) */
    int lib = game_lib_find(paths.exefs, paths.game_dir, paths.game_import, id);
    game_ready = needs_build = needs_files = 0;
    if (lib < 0) {
        status = "bad", label = "No game files", needs_files = 1;
        version = "Choose the folder with your dump's exefs and romfs";
    } else if (stat(paths.romfs, &st) != 0) {
        status = "bad", label = "The game's romfs folder is missing", needs_files = 1;
        version = std::string("Expected at ") + paths.romfs;
    } else {
        const char *v = strncmp(id, "AE16F71E002AF8CB", 16) == 0 ? "1.0.0"
                      : strncmp(id, "909E904AF78AC1B8", 16) == 0 ? "1.0.1 / 1.1.0" : "unknown version";
        version = std::string("Link's Awakening ") + v;
        if (lib == 0) status = "good", label = "Ready", game_ready = 1;
        else status = "pending", label = lib == 2 ? "Game code is from an older version"
                                        : lib == 3 ? code_changes_label() : "Game code not built yet";
        needs_build = lib != 0;
    }
    Rml::Element *e = start_doc->GetElementById("game-status");
    e->SetAttribute("status", status);
    start_doc->GetElementById("game-status-label")->SetInnerRML(esc(label));
    start_doc->GetElementById("game-version")->SetInnerRML(esc(version));
    if (const char *crash = getenv("LAA_LAST_CRASH")) {   /* (main.c: the last session crashed) */
        const char *name = strrchr(crash, '/');
        note(std::string("The game closed unexpectedly last time. Its report is in crashes/") + (name ? name + 1 : crash) +
#ifdef __ANDROID__
             ". To report it: Settings \xE2\x80\xBA About \xE2\x80\xBA Share Log.",
#else
             ".",
#endif
             true);
        unsetenv("LAA_LAST_CRASH");                      /* (said once) */
    }
    std::vector<uint8_t> px;                         /* the game's logo as the title: with game files that have it */
    int lw, lh;
    bool logo = !needs_files && game_logo_rgba(paths.romfs, px, lw, lh);
    start_doc->QuerySelector("hero")->SetClass("logo", logo);
    Rml::Element *play = start_doc->GetElementById("play");
    play->SetInnerRML(needs_files ? "<icon class=\"folder\" />Choose Game Files"
                      : needs_build ? "<icon class=\"build\" />Build Game" : "<icon class=\"play\" />Play");
}

/* Fill Screen is on, the screen is wider than 16:9, and the game code is from before Fill Screen (it shows black
 * bars): Settings says so, with a Build Game row under it (no note on the start screen) */
bool fill_needs_build() {
    bool fill = true;                                    /* (the setting as chosen now, or env.txt's) */
    for (const Setting &st : kSettings)
        if (strcmp(st.var, "LAA_FILL_SCREEN") == 0) {
            const char *f = getenv(st.var);
            fill = fixed[st.var] ? !(f && *f && atoi(f) == 0) : choice_of(st) != 1;
        }
    int w = 0, h = 0;
    char id[17];
    return fill && window && SDL_GetWindowSizeInPixels(window, &w, &h) && h > 0 && (double)w / h > 16.0 / 9 * 1.01 &&
           game_lib_find(paths.exefs, paths.game_dir, paths.game_import, id) == 0 && !game_lib_found_wide();
}

/* A game option (Text Speed, 360 Movement: built into the game code) is on and the game code is from before it (no
 * site for it): Build Game. var: its setting; other values than the first count as on. */
bool option_needs_build(const char *var) {
    int kind = strcmp(var, "LAA_TEXT_SPEED") == 0 ? 1 : strcmp(var, "LAA_MOVE_360") == 0 ? 2 : strcmp(var, "LAA_WALK_SPEED") == 0 ? 3 : 0;
    if (!kind) return false;
    const char *t = getenv(var);
    bool on = false;
    for (const Setting &st : kSettings)
        if (strcmp(st.var, var) == 0) on = fixed[st.var] ? (t && (kind == 3 ? atof(t) > 0 && atof(t) != 1 : atoi(t) > 0)) : choice_of(st) > 0;
    char id[17];
    return on && game_lib_find(paths.exefs, paths.game_dir, paths.game_import, id) == 0 &&
           !(kind == 1 ? game_lib_found_text() : kind == 2 ? game_lib_found_move() : game_lib_found_walk());
}

void build_settings();
int mod_page = -1;                                       /* Mods: the mod whose page is open, or -1: the list */
std::string mods_rows();
void mods_sync();
int mod_row_of(Rml::Element *e);
void toggle_mod(int i);
void show_mod_help(int i);
void show_mods_help(const std::string &id);
void start_add_mod();
void poll_mods();
int cheat_page = -1;                                     /* Cheats: the imported cheat whose page is open, or -1 */
std::string cheats_rows();
void cheats_sync();
int cheat_row_of(Rml::Element *e);
void toggle_cheat(int i);
void show_cheat_help(int i);
void show_cheats_help(const std::string &id);
void start_add_cheats();
void poll_cheats();

/* ---- Game Files: the player picks the folder holding their dump (exefs/ and romfs/, or the exefs folder itself
 * with romfs/ beside it). Android asks for "All files access" first, so the files are read where they are ---- */
int picking;                                             /* 1: waiting for the permission, 2: for the picker */


bool is_dir(const std::string &p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode); }
bool is_file(const std::string &p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode); }

void use_game_folder(const std::string &dir) {
    std::string exefs, romfs, parent = dir.substr(0, dir.find_last_of('/'));
    if (is_file(dir + "/exefs/main")) exefs = dir + "/exefs", romfs = dir + "/romfs";
    else if (is_file(dir + "/main")) exefs = dir, romfs = parent + "/romfs";
    if (exefs.empty()) {
        note("No game files there: the folder needs your dump's exefs folder (with a file named main) and its romfs "
             "folder.", true);
        return;
    }
    if (!is_dir(romfs)) { note("Found exefs, but no romfs folder beside it (" + romfs + ").", true); return; }
    config["LAA_EXEFS"] = exefs;
    config["LAA_ROMFS"] = romfs;
    save_config();
    path_copies[0] = exefs;
    path_copies[1] = romfs;
    paths.exefs = path_copies[0].c_str();
    paths.romfs = path_copies[1].c_str();
    Rml::ReleaseTextures();                          /* (images made from the game files: from the new ones) */
    note("", false);
    update_start_status();
    if (settings_doc->IsVisible()) {                     /* (chosen from Settings: back on its row) */
        build_settings();
        focus_first(settings_doc, "#files-row");
        show_files_help(game_ready ? "" : needs_build ? "Choose Build Game on the start screen next." : "", false);
    } else {
        focus_first(start_doc, "#play");
    }
}

void choose_game_files() {
    if (!host_files_access()) {
        picking = 1;
        note("Allow \u201cAll files access\u201d for ZLAA in the page that opens, then come back: it reads your game "
             "files where they are.", false);
        host_request_files_access();
        return;
    }
    picking = 2;
    note("Choose the folder with your dump's exefs and romfs folders.", false);
    host_pick_folder();
}

void poll_picking() {
    if (picking == 1 && host_files_access()) { picking = 2; host_pick_folder(); }
    char dir[4096];
    if (picking == 2 && host_picked_folder(dir, sizeof dir)) {
        picking = 0;
        if (dir[0]) use_game_folder(dir);
        else note("", false);
    }
}

/* ---- Build Game: the game's code built on the device (the host's builder), with its progress ---- */
int build_shown_step = -1;

/* How warm the device may get while it builds (config LAA_BUILD_SPEED: 0 cool, 1 balanced, 2 fast) */
const char *const kSpeedNames[] = { "Cool", "Balanced", "Fast" };
const char *const kSpeedHelp[] = { "Stays barely warm, is the slowest.", "Gets warm, and is about twice as fast as Cool.",
                                   "Gets warm, but the fastest." };

int build_speed() {
    auto it = config.find("LAA_BUILD_SPEED");
    int v = it == config.end() || it->second.empty() ? 1 : atoi(it->second.c_str());
    return v < 0 || v > 2 ? 1 : v;
}

void show_build_speed(bool running) {
    int v = build_speed();
    Rml::Element *b = build_doc->GetElementById("build-speed");
    b->SetInnerRML(std::string("Speed: ") + kSpeedNames[v]);
    if (running) b->SetAttribute("disabled", ""); else b->RemoveAttribute("disabled");
    build_doc->GetElementById("build-speed-help")->SetInnerRML(running ? "" : kSpeedHelp[v]);
}

std::string minutes(double s) {
    char b[32];
    snprintf(b, sizeof b, "%d:%02d", (int)s / 60, (int)s % 60);
    return b;
}

void update_build() {
    double fraction, elapsed;
    int cooling;
    char detail[256];
    int step = host_build_progress(&fraction, detail, sizeof detail, &elapsed, &cooling);
    bool running = step > UI_BUILD_IDLE && step < UI_BUILD_DONE;
    if (build_doc->IsVisible()) {
        char pct[16];
        snprintf(pct, sizeof pct, "%d%%", (int)(fraction * 100));
        build_doc->GetElementById("build-fill")->SetProperty("width", std::to_string(fraction * 100) + "%");
        build_doc->GetElementById("build-percent")->SetInnerRML(running || step == UI_BUILD_DONE ? pct : "");
        std::string t;
        if (running && elapsed > 0) {                    /* (the builder's fraction is of the time: done / total) */
            t = minutes(elapsed) + " \xC2\xB7 ";
            double left = fraction > 0 ? elapsed * (1 - fraction) / fraction : -1;
            int m = (int)(left / 60 + 0.5);
            char b[48];
            if (elapsed < 60 || left < 0) snprintf(b, sizeof b, "estimating\xE2\x80\xA6");
            else if (m < 2) snprintf(b, sizeof b, "about a minute left");
            else if (m < 60) snprintf(b, sizeof b, "about %d min left", m < 15 ? m : (m + 2) / 5 * 5);
            else snprintf(b, sizeof b, "about %d h %02d min left", (m + 2) / 5 * 5 / 60, (m + 2) / 5 * 5 % 60);
            t += b;
        }
        build_doc->GetElementById("build-time")->SetInnerRML(esc(t));
        build_doc->GetElementById("build-detail")->SetInnerRML(esc(detail));
        if (step != build_shown_step) {                  /* the buttons for this step */
            build_shown_step = step;
            Rml::Element *go = build_doc->GetElementById("build-go"), *back = build_doc->GetElementById("build-back");
            go->SetInnerRML(running ? "Cancel" : step == UI_BUILD_DONE ? "Play" : step == UI_BUILD_FAILED ? "Try Again" : "Start");
            back->SetInnerRML(running ? "Hide" : "Back");
            show_build_speed(running || step == UI_BUILD_DONE);
            if (step == UI_BUILD_DONE) update_start_status();
        }
    }
    if (running && !build_doc->IsVisible()) {             /* (hidden: the status chip shows how far it is) */
        char b[64];
        snprintf(b, sizeof b, "Building the game: %d%%", (int)(fraction * 100));
        start_doc->GetElementById("game-status-label")->SetInnerRML(b);
    }
    static int last_step = -1;                           /* (finished while hidden: the start screen once) */
    if (step != last_step && step == UI_BUILD_DONE) update_start_status();
    last_step = step;
}

void open_build() {
    build_shown_step = -1;
    build_doc->Show(Rml::ModalFlag::Modal, Rml::FocusFlag::None);
    build_doc->GetElementById("window")->SetAttribute("open", "");
    update_build();
    focus_first(build_doc, "#build-go");
}

void close_build() {
    build_doc->GetElementById("window")->RemoveAttribute("open");
    build_doc->Hide();
    start_doc->Focus();
    update_start_status();
    focus_first(start_doc, "#play");
}

void build_go() {
    double f, e;
    int c;
    char d[256];
    int step = host_build_progress(&f, d, sizeof d, &e, &c);
    if (step > UI_BUILD_IDLE && step < UI_BUILD_DONE) host_build_cancel();
    else if (step == UI_BUILD_DONE && game_ready) { close_build(); result = UI_PLAY; }
    else if (host_build_start(paths.exefs, build_speed()) != 0) build_doc->GetElementById("build-detail")->SetInnerRML("Can't build here.");
    update_build();
}

/* ---- the settings window ---- */

/* Button Remapping (a page of the Input tab): which controller button presses each of the game's buttons. The list
 * (one source per target, host_pad_*) is kept as LAA_REMAP, "" = the defaults. A row waits for the next button
 * pressed (main.c hands it over: ui_button_pressed); a button another target had moves there (they swap). */
bool remap_page;
int remap_waiting = -1;                                  /* the target waiting for a button, or -1 */
Uint64 remap_since;
#define REMAP_WAIT_MS 5000

std::vector<int> remap_list() {
    std::vector<int> l;
    int n = host_pad_targets();
    const char *r = config.count("LAA_REMAP") ? config["LAA_REMAP"].c_str() : "";
    if (fixed["LAA_REMAP"]) r = getenv("LAA_REMAP") ? getenv("LAA_REMAP") : "";
    for (int t = 0; t < n; t++) {
        int src = host_pad_default(t);
        if (*r) {
            src = atoi(r);
            r = strchr(r, ',');
            r = r ? r + 1 : "";
        }
        l.push_back(src);
    }
    return l;
}

bool remap_custom() {
    std::vector<int> l = remap_list();
    for (int t = 0; t < (int)l.size(); t++) if (l[(size_t)t] != host_pad_default(t)) return true;
    return false;
}

void remap_save(const std::vector<int> &l) {
    std::string text;
    bool custom = false;
    for (int t = 0; t < (int)l.size(); t++) {
        text += (t ? "," : "") + std::to_string(l[(size_t)t]);
        custom |= l[(size_t)t] != host_pad_default(t);
    }
    if (!custom) text.clear();
    config["LAA_REMAP"] = text;
    save_config();
    if (custom) setenv("LAA_REMAP", text.c_str(), 1);
    else unsetenv("LAA_REMAP");
    settings_changed = 1;
    printf("menu: LAA_REMAP=%s\n", custom ? text.c_str() : "(default)");
}

std::string source_name(int src) {
    char b[64];
    host_pad_source_name(src, b, sizeof b);
    return b;
}

void show_remap_help() {
    settings_doc->GetElementById("help")->SetInnerRML(
        "<heading>Button Remapping</heading><p>Choose a button of the game, then press the controller button you want "
        "for it. Waiting " + std::to_string(REMAP_WAIT_MS / 1000) + " seconds cancels. The menus keep the usual "
        "buttons.</p>");
}

/* A slider setting's bar: filled up to its choice (a percentage: that much of the bar) */
std::string slider_bar(const Setting &s, int c) {
    if (!s.slider || c < 0 || s.choices.size() < 2) return "";
    const char *label = s.choices[(size_t)c].label;
    int fill = strchr(label, '%') ? atoi(label) : 100 * c / (int)(s.choices.size() - 1);
    return "<slider-track><slider-fill style=\"width: " + std::to_string(fill) + "%;\"/></slider-track>";
}

void build_settings() {
    std::string tabs, rows;
    for (const char *t : kTabs)
        tabs += std::string("<tab id=\"tab-") + t + "\"" + (tab == t ? " selected" : "") + ">" + t + "</tab>";
    if (remap_page) {                                    /* (the Button Remapping page, in place of the Input rows) */
        std::vector<int> l = remap_list();
        for (int t = 0; t < (int)l.size(); t++)
            rows += "<row id=\"remap-" + std::to_string(t) + "\"" + (fixed["LAA_REMAP"] ? " class=\"fixed\"" : "") + ">"
                    "<key>" + esc(host_pad_target_name(t)) + "</key><value><span>" +
                    esc(t == remap_waiting ? "Press a button..." : source_name(l[(size_t)t])) + "</span></value></row>";
        rows += "<row id=\"remap-reset\"><key>Reset to Default</key><value></value></row>";
        settings_doc->GetElementById("tab-bar")->SetInnerRML(tabs);
        settings_doc->GetElementById("rows")->SetInnerRML(rows);
        show_remap_help();
        settings_doc->GetElementById("window")->SetClass("about", false);
        settings_doc->GetElementById("hint-a")->SetInnerRML("Change");
        return;
    }
    for (size_t i = 0; i < kSettings.size(); i++) {
        const Setting &s = kSettings[i];
        if (tab != s.tab) continue;
        int c = choice_of(s);
        std::string value = c >= 0 ? s.choices[(size_t)c].label : getenv(s.var) ? getenv(s.var) : "";
        rows += "<row id=\"row-" + std::to_string(i) + "\"" + (fixed[s.var] ? " class=\"fixed\"" : "") + ">"
                "<key>" + esc(s.name) + "</key><value>" +
                (fixed[s.var] ? "<icon class=\"lock\"/><span>" + esc(value) + "</span>"
                               : "<icon class=\"left\"/>" + slider_bar(s, c) +
                                 (s.slider ? "<span class=\"slider-value\">" : "<span>") + esc(value) +
                                 "</span><icon class=\"right\"/>") +
                "</value></row>";
        if (strcmp(s.var, "LAA_FILL_SCREEN") == 0 && showing == 1 && fill_needs_build())   /* (not over the running game) */
            rows += "<row id=\"fill-build-row\" class=\"sub\"><branch/><key>Build Game</key><value><icon class=\"build\"/></value></row>";
        if (showing == 1 && option_needs_build(s.var))
            rows += std::string("<row id=\"opt-build-") + s.var + "\" class=\"sub\"><branch/><key>Build Game</key><value><icon class=\"build\"/></value></row>";
        if (strcmp(s.var, "LAA_SWAP_FACE") == 0)         /* (Button Remapping: after Button Layout) */
            rows += std::string("<row id=\"remap-row\"><key>Button Remapping</key><value><span>") +
                    (remap_custom() ? "Custom" : "Default") + "</span><icon class=\"right\"/></value></row>";
    }
    if (tab == "Interface" && showing == 1)              /* (not over the running game) */
        rows = "<row id=\"files-row\"><key>Game Files</key><value><span>" + esc(files_label()) +
               "</span><icon class=\"folder\"/></value></row>" + rows;
#ifdef __ANDROID__
    if (tab == "Interface" && showing == 1 && game_ready)   /* (the game code built before: build it again by choice) */
        rows += "<row id=\"rebuild-row\"><key>Build Game Again</key><value><icon class=\"build\"/></value></row>";
    if (tab == "Interface" && showing == 1)
        rows += "<row id=\"export-row\"><key>Export Saves</key><value><icon class=\"right\"/></value></row>"
                "<row id=\"import-row\"><key>Import Saves</key><value><icon class=\"folder\"/></value></row>";
    if (tab == "Interface" && showing == 1)
        rows += "<row id=\"space-row\"><key>Free Up Space</key><value><span>" + esc(space_label()) + "</span></value></row>";
#endif
    if (tab == "Mods") rows = mods_rows();
    if (tab == "Cheats") rows = cheats_rows();
    if (tab == "About")
        rows = "<about>"
               "<about-head><about-title>ZLAA</about-title><about-version>Version " LAA_VERSION
               " \xC2\xB7 build " LAA_COMMIT "</about-version></about-head>"
               "<p>A static recompilation of The Legend of Zelda: Link's Awakening (Nintendo Switch, 2019) for "
               "Android. The game's code is translated into native code for this device, and the Switch's system and "
               "graphics are rebuilt around it. It is not an emulator. Nothing of the game comes with this app: it "
               "runs only from the files of your own copy.</p>"
               "<row id=\"link-row\"><key>Updates and Bug Reports</key><value><span>" LAA_PROJECT_URL_SHORT
               "</span><icon class=\"right\"/></value></row>"
#ifdef __ANDROID__
               "<row id=\"log-row\"><key>Share Log</key><value><icon class=\"right\"/></value></row>"
#endif
               "<p class=\"hint legal\">Open source under the MIT License. Made almost entirely with AI (Claude), "
               "directed and tested by a human. A fan project, not affiliated with or endorsed by Nintendo.</p>"
               "</about>";
    settings_doc->GetElementById("tab-bar")->SetInnerRML(tabs);
    settings_doc->GetElementById("rows")->SetInnerRML(rows);
    settings_doc->GetElementById("help")->SetInnerRML(tab == "About" ? ""
        : tab == "Mods" && !mods_count() ? "<p>No mods yet</p>"
        : tab == "Cheats" && !*cheats_build_id() ? "<p>Choose your game files first.</p>"
        : "<p class=\"hint\">Choose a setting to see what it does.</p>");
    settings_doc->GetElementById("window")->SetClass("about", tab == "About");   /* (the About page has no help pane) */
    settings_doc->GetElementById("hint-a")->SetInnerRML(tab == "About" ? "Open" : "Change");
}

void open_settings() {
    mod_page = -1;
    cheat_page = -1;
    if (tab == "Mods") mods_sync();
    if (tab == "Cheats") cheats_sync();
    build_settings();
    settings_doc->SetClass("over-game", showing == 2);   /* (the paused game is dimmed already) */
    settings_doc->Show(Rml::ModalFlag::Modal, Rml::FocusFlag::None);
    settings_doc->GetElementById("window")->SetAttribute("open", "");
    if (!settings_doc->QuerySelector("row")) settings_doc->Focus();
    else focus_first(settings_doc, "row");
}

void close_settings() {
    remap_page = false;
    remap_waiting = -1;
    settings_doc->GetElementById("window")->RemoveAttribute("open");
    settings_doc->Hide();
    if (showing == 1) { update_start_status(); start_doc->Focus(); focus_first(start_doc, "#settings"); }
    else { pause_doc->Focus(); focus_first(pause_doc, "#settings"); }
}

void remap_leave() {                                     /* back to the Input rows, on Button Remapping */
    remap_page = false;
    remap_waiting = -1;
    build_settings();
    focus_first(settings_doc, "#remap-row");
}

void remap_focus(const std::string &id) {             /* (after the rows were made again: laid out first, so the */
    settings_doc->UpdateDocument();                      /*  row can be scrolled into sight) */
    if (Rml::Element *e = settings_doc->GetElementById(id)) e->Focus(true);
}

void focus_id(const std::string &id) { remap_focus(id); }

void switch_tab(int step) {
    remap_page = false;
    mod_page = -1;
    cheat_page = -1;
    remap_waiting = -1;
    size_t n = sizeof kTabs / sizeof *kTabs, k = 0;
    while (k < n && tab != kTabs[k]) k++;
    tab = kTabs[(k + n + (size_t)step) % n];
    if (tab == "Mods") mods_sync();
    if (tab == "Cheats") cheats_sync();
    build_settings();
    if (Rml::Element *e = settings_doc->QuerySelector("row")) e->Focus(true);
}

int row_of(Rml::Element *e) {
    for (; e; e = e->GetParentNode())
        if (e->GetId().rfind("row-", 0) == 0) return atoi(e->GetId().c_str() + 4);
    return -1;
}

int focused_row() { return row_of(context->GetFocusElement()); }

void change_setting(int row, int step) {
    const Setting &s = kSettings[(size_t)row];
    if (fixed[s.var]) return;
    int n = (int)s.choices.size(), c = (choice_of(s) + step + n) % n;
    if (s.slider) c = std::min(std::max(choice_of(s) + step, 0), n - 1);   /* (a slider stops at its ends) */
    const char *v = s.choices[(size_t)c].value;
    if (is_layout(s) && c == 1) return;              /* (Custom comes from the editor; from here only Default) */
    config[s.var] = v ? v : "";
    save_config();
    settings_changed = 1;
    Rml::Element *list = settings_doc->GetElementById("rows");
    float top = list ? list->GetScrollTop() : 0;     /* (the rows are made again: the page stays where it was) */
    build_settings();
    if (list) { settings_doc->UpdateDocument(); list->SetScrollTop(top); }
    if (Rml::Element *e = settings_doc->GetElementById("row-" + std::to_string(row))) e->Focus(true);
}

/* ---- Free Up Space (Android): what the app keeps in its private storage and no longer needs - a build's work
 * folder, the unpacked build tools (unpacked again when needed), game code built against an older app's headers,
 * and game code folders not in use (files/game-*: test builds). Saves and working game code stay. ---- */
long long tree_bytes(const std::string &p) {
    struct stat st;
    if (lstat(p.c_str(), &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return st.st_size;
    long long n = 0;
    if (DIR *d = opendir(p.c_str())) {
        while (struct dirent *e = readdir(d))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n += tree_bytes(p + "/" + e->d_name);
        closedir(d);
    }
    return n;
}

void remove_tree(const std::string &p) {
    struct stat st;
    if (lstat(p.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        if (DIR *d = opendir(p.c_str())) {
            while (struct dirent *e = readdir(d))
                if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) remove_tree(p + "/" + e->d_name);
            closedir(d);
        }
        rmdir(p.c_str());
    } else {
        unlink(p.c_str());
    }
}

/* ---- Saves (Settings > Interface, the start screen only: the game isn't running), through Android's own dialogs
 * (ZLAAActivity), as emulators do: Export writes the save files into a .zip where the player chooses; Import takes a
 * .zip (an export, or any zip of a save folder) or the save files themselves (savedataN.bin from a Switch save backup
 * or an emulator) into a work folder, checks them, keeps the saves there were in the app's save-backups/ (the newest
 * 5), and copies the new ones in. The save folder: program id / our user id (applet.c) _type1 (fs.c). Tests:
 * LAA_TEST_PICK=folder imports from that folder without the picker. ---- */
const char kSaveUser[] = "/01006bb00c6f0000/4c41415245434f4d0000000000000001_type1";
std::string saves_note;                                  /* what the last Export or Import did (the help pane) */
bool saves_bad;
int saves_waiting;                                       /* 1: for the export dialog, 2: for the import picker */

std::string save_folder() {
    const char *d = getenv("LAA_SAVE_DIR");
    return d ? std::string(d) + kSaveUser : "";
}

std::string app_folder() {                               /* (where save/ is: the app's own folder) */
    const char *d = getenv("LAA_SAVE_DIR");
    std::string s = d ? d : ".";
    size_t slash = s.find_last_of('/');
    return slash == std::string::npos ? "." : s.substr(0, slash);
}

bool numbered(const char *name, const char *prefix) {    /* prefix + digits + ".bin" */
    size_t n = strlen(prefix);
    if (strncmp(name, prefix, n) != 0 || !isdigit((unsigned char)name[n])) return false;
    while (isdigit((unsigned char)name[n])) n++;
    return strcmp(name + n, ".bin") == 0;
}

std::vector<std::string> save_files(const std::string &dir, bool *has_data) {   /* (savedataN.bin, screenshotN.bin) */
    std::vector<std::string> out;
    if (has_data) *has_data = false;
    if (DIR *d = opendir(dir.c_str())) {
        while (struct dirent *e = readdir(d)) {
            bool data = numbered(e->d_name, "savedata");
            if ((data || numbered(e->d_name, "screenshot")) && is_file(dir + "/" + e->d_name)) {
                out.push_back(e->d_name);
                if (data && has_data) *has_data = true;
            }
        }
        closedir(d);
    }
    return out;
}

void make_dirs(const std::string &p) {
    for (size_t i = 1; i <= p.size(); i++)
        if (i == p.size() || p[i] == '/') mkdir(p.substr(0, i).c_str(), 0775);
}

bool copy_file(const std::string &from, const std::string &to) {
    FILE *in = fopen(from.c_str(), "rb"), *out = in ? fopen(to.c_str(), "wb") : NULL;
    bool ok = in && out;
    char buf[65536];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof buf, in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    if (in) { ok = ok && !ferror(in); fclose(in); }
    if (out) { ok = fflush(out) == 0 && ok; fsync(fileno(out)); ok = fclose(out) == 0 && ok; }
    return ok;
}

bool copy_saves(const std::string &from, const std::string &to, const std::vector<std::string> &files) {
    make_dirs(to);
    for (const std::string &f : files)
        if (!copy_file(from + "/" + f, to + "/" + f)) return false;
    return true;
}

std::string time_stamp() {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char b[32];
    strftime(b, sizeof b, "%Y%m%d-%H%M%S", &tm);
    return b;
}

void show_saves_help(bool import) {
    std::string h = import
        ? "<heading>Import Saves</heading><p>Replaces your saves with others: choose a .zip made by Export Saves, or "
          "the save files themselves (savedata0.bin and the others) from a Switch save backup or an emulator. Your "
          "saves from before are kept in the app's folder, in save-backups.</p>"
        : "<heading>Export Saves</heading><p>Saves your saves as a .zip file where you choose: a backup, or to take "
          "them to another device.</p>";
    if (!saves_note.empty()) h += std::string("<p") + (saves_bad ? " class=\"bad\"" : "") + ">" + esc(saves_note) + "</p>";
    settings_doc->GetElementById("help")->SetInnerRML(h);
}

void saves_said(const std::string &text, bool bad, bool import) {
    saves_note = text;
    saves_bad = bad;
    printf("menu: %s\n", text.c_str());
    show_saves_help(import);
}

void import_saves(const std::string &from);

void start_export() {
    bool data;
    save_files(save_folder(), &data);
    if (!data) { saves_said("No saves yet: save in the game first.", true, false); return; }
    saves_waiting = 1;
    saves_said("Choose where to save the .zip.", false, false);
    host_export_saves(save_folder().c_str());
}

std::string import_folder() { return app_folder() + "/save-import"; }

void start_import() {
    if (const char *test = getenv("LAA_TEST_PICK")) { import_saves(test); return; }
    saves_waiting = 2;
    saves_said("Choose a .zip from Export Saves, or the save files (savedata0.bin...).", false, true);
    host_import_saves(import_folder().c_str());
}

void poll_saves() {
    char r[600];
    if (!saves_waiting || !host_saves_result(r, sizeof r)) return;
    bool import = saves_waiting == 2;
    saves_waiting = 0;
    std::string a = r, what = a.substr(0, a.find('\t')), rest = a.find('\t') == std::string::npos ? "" : a.substr(a.find('\t') + 1);
    if (a.empty()) saves_said("", false, import);                    /* (cancelled) */
    else if (what == "error") saves_said(rest, true, import);
    else if (!import) saves_said("Exported to " + rest + ".", false, false);
    else import_saves(import_folder());
    if (import) remove_tree(import_folder());                        /* (the work folder, whatever happened) */
}

/* Link's Awakening's save files: savedataN.bin of 16-256 KB that start with a small version number (14) */
bool looks_like_save(const std::string &path) {
    struct stat st;
    uint32_t version = 0;
    FILE *f = fopen(path.c_str(), "rb");
    bool ok = f && fread(&version, 4, 1, f) == 1 && stat(path.c_str(), &st) == 0 && st.st_size >= 16384 &&
              st.st_size <= 262144 && version > 0 && version < 256;
    if (f) fclose(f);
    return ok;
}

void keep_newest_backups(const std::string &dir, size_t keep) {
    std::vector<std::string> names;
    if (DIR *d = opendir(dir.c_str())) {
        while (struct dirent *e = readdir(d)) if (e->d_name[0] != '.') names.push_back(e->d_name);
        closedir(d);
    }
    std::sort(names.begin(), names.end());               /* (named by time) */
    for (size_t i = 0; i + keep < names.size(); i++) remove_tree(dir + "/" + names[i]);
}

void import_saves(const std::string &from) {
    bool data;
    std::vector<std::string> files = save_files(from, &data);
    std::string to = save_folder();
    if (!data) { saves_said("No save files there (savedata0.bin...).", true, true); return; }
    for (const std::string &f : files)
        if (numbered(f.c_str(), "savedata") && !looks_like_save(from + "/" + f)) {
            saves_said(f + " isn't a Link's Awakening save. Nothing was changed.", true, true);
            return;
        }
    if (to.empty() || from == to) { saves_said("Those are the saves in use already.", true, true); return; }
    std::vector<std::string> old = save_files(to, NULL);
    std::string backup;
    if (!old.empty()) {                                  /* (the saves there were, first: in the app's folder) */
        backup = app_folder() + "/save-backups/" + time_stamp();
        if (!copy_saves(to, backup, old)) { saves_said("Couldn't keep a copy of your saves first. Nothing was changed.", true, true); return; }
        keep_newest_backups(app_folder() + "/save-backups", 5);
    }
    for (const std::string &f : old) unlink((to + "/" + f).c_str());
    if (!copy_saves(from, to, files)) {
        for (const std::string &f : save_files(to, NULL)) unlink((to + "/" + f).c_str());
        bool back = backup.empty() || copy_saves(backup, to, old);
        saves_said(back ? "Couldn't copy the saves in. Your saves are as they were."
                        : "Couldn't copy the saves in. Your saves from before are in save-backups.", true, true);
        return;
    }
    /* fs.c's copy of the last committed state (put back after a crash while saving) would be the old saves: it is
     * made again from these when the game starts */
    for (const char *suffix : { ".committed", ".committing", ".committed-old" }) remove_tree(to + suffix);
    unlink((to + ".dirty").c_str());
    saves_said(std::string("Imported.") + (backup.empty() ? "" : " Your saves from before are kept in the app's folder, in save-backups."), false, true);
}

/* ---- Mods (runtime/mods.h): one row per mod in the mods folder, On/Off with left/right; A opens its page (on/off,
 * remove). Two mods that change the same file can't be on together. The switches are LAA_MODS in the config. Add Mod (Android): a .zip through Android's file picker, unpacked into the mods folder. Adding and removing
 * only on the start screen (the running game reads the mods' files); changes apply when the game starts. ---- */
std::string mods_note;                                   /* what the last Add Mod did (the help pane) */
bool mods_bad;
int mods_waiting;                                        /* waiting for the picker / the unpacking */

void mods_load() {                                       /* the config's order into LAA_MODS, then the folder read */
    if (!fixed["LAA_MODS"]) {
        std::string v = config.count("LAA_MODS") ? config["LAA_MODS"] : "";
        if (v.empty()) unsetenv("LAA_MODS"); else setenv("LAA_MODS", v.c_str(), 1);
    }
    mods_scan();
}

void mods_sync() {
    mods_load();
    mods_check(ui_game_exefs());                         /* (what each mod's patches would do with these game files) */
    mods_analyse(ui_game_romfs());                       /* (what each changes: read once, then cached) */
}

bool mod_loses(int i) {                                  /* all of it replaced by mods turned on later: no effect */
    Mod *m = mods_get(i);
    int total, n = m && m->on && !m->data_patches && !m->code_files ? mods_overridden(i, &total) : 0;
    return n > 0 && n == total;
}

void mods_save() {
    if (fixed["LAA_MODS"]) return;
    config["LAA_MODS"] = mods_order();
    save_config();
    setenv("LAA_MODS", config["LAA_MODS"].c_str(), 1);
    settings_changed = 1;
    printf("menu: LAA_MODS=%s\n", config["LAA_MODS"].c_str());
}

void show_mod_help(int i) {
    Mod *m = mods_get(i);
    if (!m) return;
    std::string h = "<heading>" + esc(m->name) + "</heading>";
    char what[1024];
    mods_describe(i, what, sizeof what);
    if (*what) h += "<p>Changes " + esc(what) + ".</p>";
    if (m->not_needed) h += "<p>Error: incompatible mod</p>";   /* (the 60 fps patch: not needed, ZLAA keeps 60 fps) */
    if (m->code_files) {                                 /* (built into a game code of its own: game_lib.c) */
        char id[17];
        if (m->on && game_lib_find(paths.exefs, paths.game_dir, paths.game_import, id) == 0)
            h += "<p>Changes the game's code (built in).</p>";
        else
            h += std::string("<p class=\"hint\">") + (m->on ? "Choose" : "After turning it on, choose") +
                 " Build Game on the start screen.</p>";
    }
    if (m->sets_width)                                   /* (an Ultrawide mod: fixed width, slow culling patch) */
        h += "<p class=\"hint\">Fill Screen already fits the game to your screen. This mod forces 32:9, which looks "
             "squeezed on most phones and runs slower.</p>";
    if (m->patch_files && !m->data_patches && !m->code_files && !m->not_needed)
        h += "<p class=\"bad\">Patch is meant for another version of the game.</p>";
    if (!m->files && !m->patch_files) h += "<p class=\"bad\">Invalid/Nonexistent romfs/exefs.</p>";
    for (int j = 0; m->on && j < mods_count(); j++) {
        Mod *o = mods_get(j);
        if (j == i || !o->on || !mods_overlap(i, j, what, sizeof what)) continue;
        if (mods_later(i, j)) h += "<p class=\"hint\">Overrides " + esc(o->name) + " (" + esc(what) + ").</p>";
        else h += std::string("<p class=\"") + (mod_loses(i) ? "bad" : "hint") + "\">Overridden by " + esc(o->name) +
                  " (" + esc(what) + ").</p>";
    }
    if (fixed["LAA_MODS"]) h += "<p class=\"hint\">Set in env.txt (LAA_MODS): remove the line there to choose here.</p>";
    settings_doc->GetElementById("help")->SetInnerRML(h);
}

void show_mods_help(const std::string &id) {
    std::string h;
    if (id == "mod-add")
        h = "<heading>Add Mod</heading><p>Choose a mod's .zip, .rar or .7z file. Mod must be for Link's Awakening on Switch.</p>";
    else if (id == "mod-folder")
        h = "<heading>Open Mods Folder</heading>";
    else if (id == "mod-remove")
        h = "<heading>Remove Mod</heading><p>Deletes this mod's folder from ZLAA's mods folder.</p>";
    else if (id == "mod-on" && mod_page >= 0) { show_mod_help(mod_page); return; }
    if (id == "mod-add" && !mods_note.empty()) h += std::string("<p") + (mods_bad ? " class=\"bad\"" : "") + ">" + esc(mods_note) + "</p>";
    settings_doc->GetElementById("help")->SetInnerRML(h);
}

void mods_said(const std::string &text, bool bad) {
    mods_note = text;
    mods_bad = bad;
    printf("menu: %s\n", text.c_str());
    show_mods_help("mod-add");
}

std::string mods_work_folder() { return std::string(mods_folder()) + "/.adding"; }

extern int cheats_waiting;
void start_add_mod() {
    if (mods_waiting || cheats_waiting) return;                            /* (one at a time: a second start would empty the folder the
                                                            first is unpacking into) */
    make_dirs(mods_folder());
    remove_tree(mods_work_folder());
    mods_waiting = 1;
    mods_said("", false);
    build_settings();                                    /* ("Adding..." on the row) */
    focus_id("mod-add");
    host_add_mod(mods_work_folder().c_str());
}

void focus_id(const std::string &id);

/* The unpacked .zip in .adding: a folder of its own in the mods folder, named after the zip (or its one folder) */
void finish_add_mod(const std::string &zip_name) {
    std::string work = mods_work_folder(), from = work;
    std::vector<std::string> names;
    if (DIR *d = opendir(work.c_str())) {
        while (struct dirent *e = readdir(d)) if (e->d_name[0] != '.' && strcmp(e->d_name, "__MACOSX")) names.push_back(e->d_name);
        closedir(d);
    }
    std::string name = zip_name;
    for (const char *ext : { ".zip", ".rar", ".7z" })   /* (the archive's name without its ending) */
        if (name.size() > strlen(ext) && strcasecmp(name.c_str() + name.size() - strlen(ext), ext) == 0) name.resize(name.size() - strlen(ext));
    auto layout_folder = [](const std::string &n) {     /* (a folder of the layout, not a name: romfs, exefs,
                                                            atmosphere, titles, contents, or the game's title id) */
        if (n.size() == 16 && std::all_of(n.begin(), n.end(), [](char c) { return isxdigit((unsigned char)c); })) return true;
        for (const char *l : { "romfs", "exefs", "atmosphere", "titles", "contents", "exefs_patches" })
            if (strcasecmp(n.c_str(), l) == 0) return true;
        return false;
    };
    if (names.size() == 1 && is_dir(work + "/" + names[0]) && !layout_folder(names[0]))
        { from = work + "/" + names[0]; name = names[0]; }         /* (the archive holds one folder: the mod's name) */
    mods_sync();
    if (mods_same(from.c_str())) {
        remove_tree(work);
        mods_said("This mod is already added.", true);
        build_settings();
        focus_id("mod-add");
        return;
    }
    for (char &c : name) if (c == '/' || c == '|' || c == ':') c = '_';
    if (name.empty() || name[0] == '.') name = "Mod" + name;
    std::string to = std::string(mods_folder()) + "/" + name;
    for (int k = 2; is_dir(to) || is_file(to); k++) to = std::string(mods_folder()) + "/" + name + " (" + std::to_string(k) + ")";
    if (rename(from.c_str(), to.c_str()) != 0) { mods_said("Couldn't add it to the mods folder.", true); remove_tree(work); return; }
    remove_tree(work);
    mods_sync();
    std::string added = to.substr(to.find_last_of('/') + 1);
    int i = 0;
    while (i < mods_count() && mods_get(i)->name != added) i++;
    Mod *m = mods_get(i);
    if (m && !m->romfs && !m->exefs) {
        remove_tree(to);
        mods_sync();
        mods_said("That isn't a Link's Awakening mod, no romfs or exefs folder in it.", true);
    } else {
        mods_save();
        mods_said("Added " + added + ".", false);
    }
    build_settings();
    focus_id("mod-add");
}

/* The picked archive is unpacked on a thread of its own (big mods take seconds): 1 while it runs, 2 when done */
std::atomic<int> mods_unpacking{0};
std::string mods_unpack_name, mods_unpack_error;
int mods_unpack_files;

void poll_mods() {
    if (mods_unpacking == 2) {
        mods_unpacking = 0;
        mods_waiting = 0;
        if (mods_unpack_files > 0) { finish_add_mod(mods_unpack_name); return; }
        remove_tree(mods_work_folder());
        if (settings_doc && settings_doc->IsVisible() && tab == "Mods") { build_settings(); focus_id("mod-add"); }
        mods_said(mods_unpack_files == 0 ? "The archive is empty." : "Couldn't unpack it: " + mods_unpack_error, true);
        return;
    }
    char r[600];
    if (!mods_waiting || mods_unpacking || !host_mod_result(r, sizeof r)) return;
    std::string a = r, what = a.substr(0, a.find('\t')), rest = a.find('\t') == std::string::npos ? "" : a.substr(a.find('\t') + 1);
    if (what == "fd") {                                  /* ("fd\t<open file>\t<its name>") */
        int fd = atoi(rest.c_str());
        mods_unpack_name = rest.find('\t') == std::string::npos ? "" : rest.substr(rest.find('\t') + 1);
        mods_unpacking = 1;
        std::string dir = mods_work_folder();
        std::thread([fd, dir] {
            char err[512] = "";
            int n = host_unpack_mod(fd, dir.c_str(), err, sizeof err);
            mods_unpack_error = err;
            mods_unpack_files = n;
            mods_unpacking = 2;
        }).detach();
        return;
    }
    mods_waiting = 0;
    if (a.empty() || what == "error") {
        if (what == "error") remove_tree(mods_work_folder());
        if (settings_doc && settings_doc->IsVisible() && tab == "Mods") { build_settings(); focus_id("mod-add"); }
        mods_said(a.empty() ? "" : rest, !a.empty());   /* (empty: cancelled) */
    } else finish_add_mod(rest);
}

std::string mods_rows() {
    std::string rows;
    const char *lock = fixed["LAA_MODS"] ? " class=\"fixed\"" : "";
    if (mod_page >= 0 && mods_get(mod_page)) {
        Mod *m = mods_get(mod_page);
        rows += std::string("<row id=\"mod-on\"") + lock + "><key>" + esc(m->name) + "</key><value><icon class=\"left\"/><span>" +
                (m->on ? "On" : "Off") + "</span><icon class=\"right\"/></value></row>";
        if (showing == 1) rows += "<row id=\"mod-remove\"><key>Remove Mod</key><value></value></row>";
        return rows;
    }
    for (int i = 0; i < mods_count(); i++) {
        Mod *m = mods_get(i);
        bool loses = mod_loses(i) || (!m->files && !m->data_patches && !m->not_needed && !m->code_files);
        rows += "<row id=\"mod-" + std::to_string(i) + "\"" + lock + "><key>" + esc(m->name) + (loses ? " <icon class=\"warn\"/>" : "") +
                "</key><value><icon class=\"left\"/><span>" + (m->on ? "On" : "Off") + "</span><icon class=\"right\"/></value></row>";
    }
#ifdef __ANDROID__
    if (showing == 1)
        rows += std::string("<row id=\"mod-add\"><key>Add Mod</key><value>") +
                (mods_waiting ? "<span>Adding...</span>" : "<icon class=\"folder\"/>") + "</value></row>";
#else
    rows += "<row id=\"mod-folder\"><key>Open Mods Folder</key><value><icon class=\"folder\"/></value></row>";
#endif
    return rows;
}

int mod_row_of(Rml::Element *e) {
    for (; e; e = e->GetParentNode()) {
        const std::string &id = e->GetId();
        if (id.rfind("mod-", 0) == 0 && isdigit((unsigned char)id[4])) return atoi(id.c_str() + 4);
    }
    return -1;
}

void toggle_mod(int i) {
    Mod *m = mods_get(i);
    if (!m || fixed["LAA_MODS"]) return;
    mods_set_on(i, !m->on);
    mods_save();
}

/* ---- Cheats (runtime/cheats.h): one row per cheat for this game version, On/Off with left/right. ZLAA's own come
 * first; A on an imported one opens its page (on/off, remove its file). They can be switched during play too (they
 * run at each frame). The switches are LAA_CHEATS in the config. Add Cheats (Android, start screen): a cheat file
 * (.txt) or an archive holding one, copied into <cheats folder>/<build id>/. ---- */
std::string cheats_note;                                 /* what the last Add Cheats did (the help pane) */
bool cheats_bad;
int cheats_waiting;                                      /* waiting for the picker / the unpacking */

void cheats_sync() {
    if (!fixed["LAA_CHEATS"]) {
        std::string v = config.count("LAA_CHEATS") ? config["LAA_CHEATS"] : "";
        if (v.empty()) unsetenv("LAA_CHEATS"); else setenv("LAA_CHEATS", v.c_str(), 1);
    }
    if (showing == 1) cheats_reload(ui_game_exefs());   /* (during play: the list the game runs, as it is) */
}

void cheats_save() {
    if (fixed["LAA_CHEATS"]) return;
    config["LAA_CHEATS"] = cheats_on_list();
    save_config();
    setenv("LAA_CHEATS", config["LAA_CHEATS"].c_str(), 1);
    printf("menu: LAA_CHEATS=%s\n", config["LAA_CHEATS"].c_str());
}

std::string cheat_file_name(const Cheat *c) {            /* "Infinite Items.txt" -> "Infinite Items" */
    std::string f = c->source;
    if (f.size() > 4 && strcasecmp(f.c_str() + f.size() - 4, ".txt") == 0) f.resize(f.size() - 4);
    return f;
}

std::string cheats_rows() {
    std::string rows;
    const char *lock = fixed["LAA_CHEATS"] ? " class=\"fixed\"" : "";
    if (cheat_page >= 0 && cheats_get(cheat_page)) {
        Cheat *c = cheats_get(cheat_page);
        rows += std::string("<row id=\"cheat-on\"") + lock + "><key>" + esc(c->name) + "</key><value><icon class=\"left\"/><span>" +
                (c->on ? "On" : "Off") + "</span><icon class=\"right\"/></value></row>";
        if (showing == 1) rows += "<row id=\"cheat-remove\"><key>Remove " + esc(cheat_file_name(c)) + "</key><value></value></row>";
        return rows;
    }
    for (int i = 0; i < cheats_count(); i++) {
        Cheat *c = cheats_get(i);
        if (c->master) continue;                         /* (run for the others, not chosen) */
        bool warn = c->bad || (c->writes_code && !c->code_cheat);
        rows += "<row id=\"cheat-" + std::to_string(i) + "\"" + lock + "><key>" + esc(c->name) + (warn ? " <icon class=\"warn\"/>" : "") +
                "</key><value><icon class=\"left\"/><span>" + (c->on ? "On" : "Off") + "</span><icon class=\"right\"/></value></row>";
    }
    if (!*cheats_build_id()) return rows;
#ifdef __ANDROID__
    if (showing == 1)
        rows += std::string("<row id=\"cheat-add\"><key>Add Cheats</key><value>") +
                (cheats_waiting ? "<span>Adding...</span>" : "<icon class=\"folder\"/>") + "</value></row>";
#else
    rows += "<row id=\"cheat-folder\"><key>Open Cheats Folder</key><value><icon class=\"folder\"/></value></row>";
#endif
    return rows;
}

int cheat_row_of(Rml::Element *e) {
    for (; e; e = e->GetParentNode()) {
        const std::string &id = e->GetId();
        if (id.rfind("cheat-", 0) == 0 && isdigit((unsigned char)id[6])) return atoi(id.c_str() + 6);
    }
    return -1;
}

void toggle_cheat(int i) {
    Cheat *c = cheats_get(i);
    if (!c || c->bad || fixed["LAA_CHEATS"]) return;
    cheats_set_on(i, !c->on);
    cheats_save();
}

void show_cheat_help(int i) {
    Cheat *c = cheats_get(i);
    if (!c) return;
    std::string h = "<heading>" + esc(c->name) + "</heading>";
    if (*c->desc) h += "<p>" + esc(c->desc) + "</p>";
    if (!c->builtin) h += "<p class=\"hint\">From " + esc(c->source) + ".</p>";
    if (c->bad) h += "<p class=\"bad\">This cheat has invalid codes.</p>";
    else if (c->code_cheat)
        h += std::string("<p class=\"hint\">This cheat changes the game's code: Build Game builds it in while it is on. "
                         "Turning it off takes effect when the game is restarted.</p>");
    else if (c->writes_code) h += "<p class=\"bad\">This cheat changes the game's code in a way that can't be built in.</p>";
    if (fixed["LAA_CHEATS"]) h += "<p class=\"hint\">Set in env.txt (LAA_CHEATS): remove the line there to choose here.</p>";
    settings_doc->GetElementById("help")->SetInnerRML(h);
}

void show_cheats_help(const std::string &id) {
    std::string h;
    if (id == "cheat-add")
        h = "<heading>Add Cheats</heading><p>Choose a cheat file (.txt) for Link's Awakening on Switch, or a .zip, .rar "
            "or .7z holding one.</p>";
    else if (id == "cheat-folder")
        h = "<heading>Open Cheats Folder</heading><p>Cheat files (.txt) for this game version go here.</p>";
    else if (id == "cheat-remove")
        h = "<heading>Remove</heading><p>Deletes this cheat file.</p>";
    else if (id == "cheat-on" && cheat_page >= 0) { show_cheat_help(cheat_page); return; }
    if (id == "cheat-add" && !cheats_note.empty()) h += std::string("<p") + (cheats_bad ? " class=\"bad\"" : "") + ">" + esc(cheats_note) + "</p>";
    settings_doc->GetElementById("help")->SetInnerRML(h);
}

void cheats_said(const std::string &text, bool bad) {
    cheats_note = text;
    cheats_bad = bad;
    printf("menu: %s\n", text.c_str());
    if (settings_doc && settings_doc->IsVisible() && tab == "Cheats") { build_settings(); focus_id("cheat-add"); }
    show_cheats_help("cheat-add");
}

std::string cheats_work_folder() { return std::string(cheats_folder()) + "/.adding"; }

void start_add_cheats() {
    if (cheats_waiting || mods_waiting) return;          /* (one picker at a time: they share its answer) */
    make_dirs(cheats_folder());
    remove_tree(cheats_work_folder());
    cheats_waiting = 1;
    cheats_said("", false);
    host_add_cheats(cheats_work_folder().c_str());
}

bool is_build_id(const std::string &base) {               /* "AE16F71E002AF8CB" (Atmosphère's cheat file names) */
    if (base.size() != 16) return false;
    for (char ch : base) if (!isxdigit((unsigned char)ch)) return false;
    return true;
}

std::string read_whole(const std::string &path) {
    std::string out;
    if (FILE *f = fopen(path.c_str(), "rb")) {
        char b[65536];
        size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0 && out.size() < (8u << 20)) out.append(b, n);
        fclose(f);
    }
    return out;
}

void find_txt(const std::string &dir, std::vector<std::string> &out) {
    if (DIR *d = opendir(dir.c_str())) {
        while (struct dirent *e = readdir(d)) {
            if (e->d_name[0] == '.' || strcmp(e->d_name, "__MACOSX") == 0) continue;
            std::string p = dir + "/" + e->d_name;
            size_t l = strlen(e->d_name);
            if (is_dir(p)) find_txt(p, out);
            else if (l > 4 && strcasecmp(e->d_name + l - 4, ".txt") == 0) out.push_back(p);
        }
        closedir(d);
    }
}

int count_cheats(const std::string &text) {              /* ("[name]" / "{name}" followed by codes) */
    int n = 0;
    bool in_name = false, codes = false;
    for (char ch : text) {
        if (ch == '[' || ch == '{') { if (codes) n++; in_name = true; codes = false; }
        else if (ch == ']' || ch == '}') in_name = false;
        else if (!in_name && isxdigit((unsigned char)ch)) codes = true;
    }
    return n + (codes ? 1 : 0);
}

/* The picked file's cheats (texts: the .txt files found; name: the file or archive picked) into the cheats folder */
void finish_add_cheats(const std::vector<std::string> &files, std::string name) {
    std::string id = cheats_build_id(), dir = std::string(cheats_folder()) + "/" + id;
    for (const char *ext : { ".txt", ".zip", ".rar", ".7z" })
        if (name.size() > strlen(ext) && strcasecmp(name.c_str() + name.size() - strlen(ext), ext) == 0) name.resize(name.size() - strlen(ext));
    if (name.empty() || is_build_id(name) || name.find('/') != std::string::npos) name = "Cheats";
    std::vector<std::string> mine, other;                 /* (files named after a version: this one's only) */
    for (const std::string &f : files) {
        std::string base = f.substr(f.find_last_of('/') + 1);
        base.resize(base.size() - 4);
        if (is_build_id(base)) (strcasecmp(base.c_str(), id.c_str()) == 0 ? mine : other).push_back(f);
    }
    if (mine.empty() && other.empty()) mine = files;
    std::vector<std::string> texts;
    for (const std::string &f : mine) {
        std::string t = read_whole(f);
        if (count_cheats(t) > 0) texts.push_back(t);
    }
    remove_tree(cheats_work_folder());
    if (texts.empty()) {
        cheats_said(!other.empty() ? "These cheats are for another version of the game." : "No cheats found.", true);
        return;
    }
    make_dirs(dir);
    int added = 0, same = 0;
    for (const std::string &t : texts) {
        bool known = false;                               /* (the same file added before) */
        if (DIR *d = opendir(dir.c_str())) {
            while (struct dirent *e = readdir(d)) if (e->d_name[0] != '.' && read_whole(dir + "/" + e->d_name) == t) known = true;
            closedir(d);
        }
        if (known) { same++; continue; }
        std::string to = dir + "/" + name + ".txt";
        for (int k = 2; is_file(to); k++) to = dir + "/" + name + " " + std::to_string(k) + ".txt";
        if (FILE *f = fopen(to.c_str(), "wb")) {
            fwrite(t.data(), 1, t.size(), f);
            fclose(f);
            added += count_cheats(t);
        }
    }
    cheats_sync();
    if (!added) { cheats_said(same ? "These cheats are already added." : "Couldn't add them to the cheats folder.", true); return; }
    cheats_said("Added " + std::to_string(added) + (added == 1 ? " cheat." : " cheats."), false);
}

std::atomic<int> cheats_unpacking{0};                    /* (as mods_unpacking) */
std::string cheats_unpack_name, cheats_unpack_error;
int cheats_unpack_files;

void poll_cheats() {
    if (cheats_unpacking == 2) {
        cheats_unpacking = 0;
        cheats_waiting = 0;
        if (cheats_unpack_files > 0) {
            std::vector<std::string> files;
            find_txt(cheats_work_folder(), files);
            finish_add_cheats(files, cheats_unpack_name);
            return;
        }
        remove_tree(cheats_work_folder());
        cheats_said(cheats_unpack_files == 0 ? "The archive is empty." : "Couldn't unpack it: " + cheats_unpack_error, true);
        return;
    }
    char r[600];
    if (!cheats_waiting || cheats_unpacking || !host_mod_result(r, sizeof r)) return;
    std::string a = r, what = a.substr(0, a.find('\t')), rest = a.find('\t') == std::string::npos ? "" : a.substr(a.find('\t') + 1);
    if (what == "fd") {                                  /* ("fd\t<open file>\t<its name>") */
        int fd = atoi(rest.c_str());
        std::string name = rest.find('\t') == std::string::npos ? "" : rest.substr(rest.find('\t') + 1);
        if (name.size() > 4 && strcasecmp(name.c_str() + name.size() - 4, ".txt") == 0) {   /* (a cheat file itself) */
            cheats_waiting = 0;
            make_dirs(cheats_work_folder());
            std::string tmp = cheats_work_folder() + "/" + name, text;
            char b[65536];
            ssize_t n;
            while ((n = read(fd, b, sizeof b)) > 0 && text.size() < (8u << 20)) text.append(b, (size_t)n);
            close(fd);
            if (FILE *f = fopen(tmp.c_str(), "wb")) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
            finish_add_cheats({ tmp }, name);
            return;
        }
        cheats_unpack_name = name;
        cheats_unpacking = 1;
        std::string dir = cheats_work_folder();
        std::thread([fd, dir] {
            char err[512] = "";
            int k = host_unpack_mod(fd, dir.c_str(), err, sizeof err);
            cheats_unpack_error = err;
            cheats_unpack_files = k;
            cheats_unpacking = 2;
        }).detach();
        return;
    }
    cheats_waiting = 0;
    remove_tree(cheats_work_folder());
    cheats_said(a.empty() ? "" : rest, !a.empty());     /* (empty: cancelled) */
}

std::vector<std::string> unneeded_files() {
    std::vector<std::string> out;
#ifdef __ANDROID__
    const char *internal = SDL_GetAndroidInternalStoragePath();
    if (!internal) return out;
    std::string files = internal, game = paths.game_dir ? paths.game_dir : "";
    double f, e;
    int c;
    char d[8];
    int step = host_build_progress(&f, d, sizeof d, &e, &c);
    if (!(step > UI_BUILD_IDLE && step < UI_BUILD_DONE)) {   /* (never under a running build) */
        out.push_back(files + "/build");
        out.push_back(files + "/toolchain");
    }
    if (DIR *dir = opendir(game.c_str())) {
        while (struct dirent *ent = readdir(dir)) {
            std::string p = game + "/" + ent->d_name;
            if (strncmp(ent->d_name, "libgame-", 8) == 0 && game_lib_outdated(p.c_str())) out.push_back(p);
        }
        closedir(dir);
    }
    if (DIR *dir = opendir(files.c_str())) {
        while (struct dirent *ent = readdir(dir)) {
            std::string p = files + "/" + ent->d_name;
            if (strncmp(ent->d_name, "game-", 5) == 0 && p != game) out.push_back(p);
        }
        closedir(dir);
    }
#endif
    return out;
}

[[maybe_unused]] std::string space_label() {        /* (the row is Android's only) */
    long long n = 0;
    for (const std::string &p : unneeded_files()) n += tree_bytes(p);
    char b[32];
    if (n < 1000000) return "Nothing to clear";
    snprintf(b, sizeof b, "%.0f MB", n / 1e6);
    return b;
}

void free_up_space() {
    long long n = 0;
    for (const std::string &p : unneeded_files()) { n += tree_bytes(p); remove_tree(p); }
    printf("menu: freed %.0f MB\n", n / 1e6);
    build_settings();
    focus_first(settings_doc, "#space-row");
}

void show_space_help() {
    settings_doc->GetElementById("help")->SetInnerRML(
        "<heading>Free Up Space</heading><p>Removes what ZLAA no longer needs: what is left of a finished or "
        "stopped build, the unpacked build tools (unpacked again when needed), and game code from older versions of "
        "the app. Your saves and game code are not erased.</p>");
}

/* The game files' folder, short: "LADump/1.0.1" in the device's storage, "App folder" for the app's own */
std::string files_label() {
    if (needs_files) return "Not chosen";
    std::string d = paths.exefs ? paths.exefs : "";
    if (d.size() > 6 && d.compare(d.size() - 6, 6, "/exefs") == 0) d.erase(d.size() - 6);
    if (d.find("/Android/data/") != std::string::npos) return "App folder";
    const std::string storage = "/storage/emulated/0/";
    if (d.rfind(storage, 0) == 0) d = d.substr(storage.size());
    size_t a = d.find_last_of('/'), b = a == std::string::npos || a == 0 ? std::string::npos : d.find_last_of('/', a - 1);
    return d.size() > 28 && b != std::string::npos ? "\xE2\x80\xA6" + d.substr(b) : d;   /* (long: its last two folders) */
}

void show_files_help(const std::string &extra, bool bad) {
    std::string h = "<heading>Game Files</heading><p>The folder with your dump's exefs and romfs folders. Choose another "
                    "to play another version; its code may need preparing first.</p>";
    if (paths.exefs && !needs_files) h += "<p class=\"hint path\">" + esc(paths.exefs) + "</p>";
    if (!extra.empty()) h += std::string("<p") + (bad ? " class=\"bad\"" : "") + ">" + esc(extra) + "</p>";
    settings_doc->GetElementById("help")->SetInnerRML(h);
}

/* Settings the game reads only when it starts (Console Mode, Fill Screen): their values then (taken when the pause
 * menu first opens: nothing has been changed yet), so a change during play says when it applies */
std::map<std::string, std::string> started_with;
const char *const kAtStart[] = { "LAA_DOCKED", "LAA_FILL_SCREEN" };

bool changed_since_start(const Setting &s) {
    if (showing != 2 || !started_with.count(s.var)) return false;
    int c = choice_of(s);
    const char *v = c >= 0 ? s.choices[(size_t)c].value : NULL;
    return started_with[s.var] != (v ? v : "");
}

void show_help(int row) {
    if (row < 0) return;
    const Setting &s = kSettings[(size_t)row];
    std::string h = "<heading>" + esc(s.name) + "</heading><p>" + esc(s.help) + "</p>";
    if (fixed[s.var]) h += "<p class=\"hint\">Set in env.txt (" + std::string(s.var) + "): remove the line there to choose it here.</p>";
    if (changed_since_start(s)) h += "<p class=\"hint\">Change will take effect when the game is restarted.</p>";
    if (strcmp(s.var, "LAA_FILL_SCREEN") == 0 && fill_needs_build())
        h += std::string("<p class=\"hint\">Fill Screen needs Build Game") +
             (showing == 1 ? "." : " (in Settings on the start screen).") + "</p>";
    if (option_needs_build(s.var))
        h += std::string("<p class=\"hint\">") + s.name + " needs Build Game" +
             (showing == 1 ? "." : " (in Settings on the start screen).") + "</p>";
    settings_doc->GetElementById("help")->SetInnerRML(h);
}

/* ---- clicks ---- */

/* The last control that had focus (by id: the settings rows are made again on every change). A touch on the
 * background focuses whatever is there (any element can take focus in RmlUi), where the d-pad and A do nothing:
 * the next button press puts the focus back here (restore_focus), so touch and the controller can take turns. */
Rml::ElementDocument *last_focus_doc;
std::string last_focus_id;

bool is_control(Rml::Element *e) {                      /* buttons and rows (theme.rcss: tab-index: auto) */
    return e && e != e->GetOwnerDocument() && e->GetComputedValues().tab_index() == Rml::Style::TabIndex::Auto;
}

Rml::ElementDocument *top_doc() {                        /* the document the controller works in now */
    if (build_doc && build_doc->IsVisible()) return build_doc;
    if (update_doc && update_doc->IsVisible()) return update_doc;
    if (news_doc && news_doc->IsVisible()) return news_doc;
    if (settings_doc && settings_doc->IsVisible()) return settings_doc;
    return showing == 2 ? pause_doc : start_doc;
}

/* After a touch left no control focused: focus the last one (or the screen's first) and say so: that press only
 * shows where the focus is, as on a console */
bool restore_focus() {
    Rml::Element *f = context->GetFocusElement();
    Rml::ElementDocument *doc = top_doc();
    if (is_control(f) && f->GetOwnerDocument() == doc) return false;
    Rml::Element *to = last_focus_doc == doc && !last_focus_id.empty() ? doc->GetElementById(last_focus_id) : NULL;
    if (!to || !to->IsVisible(true))
        to = doc->QuerySelector(doc == build_doc ? "#build-go" : doc == update_doc ? "#update-go" : doc == news_doc ? "#news-ok" : doc == settings_doc ? "row" : doc == pause_doc ? "#resume" : "#play");
    return to && to->Focus(true);
}

class Listener : public Rml::EventListener {
public:
    void ProcessEvent(Rml::Event &event) override {
        Rml::Element *e = event.GetTargetElement();
        if (event.GetId() == Rml::EventId::Focus) {
            if (is_control(e) && !e->GetId().empty()) {   /* (where the controller carries on) */
                last_focus_doc = e->GetOwnerDocument();
                last_focus_id = e->GetId();
            }
            if (e && e->GetTagName() == "row")              /* (a long page: the focused row scrolled into sight) */
                e->ScrollIntoView(Rml::ScrollIntoViewOptions(Rml::ScrollAlignment::Nearest));
            if (e && e->GetId().rfind("remap-", 0) == 0) { show_remap_help(); return; }
            if (e && mod_row_of(e) >= 0) { show_mod_help(mod_row_of(e)); return; }
            if (e && e->GetId().rfind("mod-", 0) == 0) { show_mods_help(e->GetId()); return; }
            if (e && cheat_row_of(e) >= 0) { show_cheat_help(cheat_row_of(e)); return; }
            if (e && e->GetId().rfind("cheat-", 0) == 0) { show_cheats_help(e->GetId()); return; }
            if (e && (e->GetId() == "fill-build-row" || e->GetId().rfind("opt-build-", 0) == 0)) {  /* (its setting's help) */
                std::string var = e->GetId() == "fill-build-row" ? "LAA_FILL_SCREEN" : e->GetId().substr(10);
                for (size_t i = 0; i < kSettings.size(); i++)
                    if (var == kSettings[i].var) show_help((int)i);
                return;
            }
            if (e && e->GetId() == "rebuild-row") {
                settings_doc->GetElementById("help")->SetInnerRML(
                    "<heading>Build Game Again</heading><p>Builds the game's code again from your game files, to get the "
                    "speed and performance updates when a new patch is released. Your game keeps working as it is until the build is done.</p>");
                return;
            }
            if (e && e->GetId() == "files-row") show_files_help("", false);
            else if (e && e->GetId() == "space-row") show_space_help();
            else if (e && (e->GetId() == "export-row" || e->GetId() == "import-row")) show_saves_help(e->GetId() == "import-row");
            else show_help(row_of(e));
            return;
        }
        for (; e; e = e->GetParentNode()) {
            const std::string &id = e->GetId();
            if (id.empty()) continue;
            if (id == "play" && game_ready) { result = UI_PLAY; return; }
            if (id == "play" && needs_build) { open_build(); return; }
            if (id == "play" && needs_files) { choose_game_files(); return; }
            if (id == "remap-row") { remap_page = true; build_settings(); remap_focus("remap-0"); return; }
            if (id == "remap-reset") {
                if (fixed["LAA_REMAP"]) return;
                remap_waiting = -1;
                std::vector<int> l;
                for (int t = 0; t < host_pad_targets(); t++) l.push_back(host_pad_default(t));
                remap_save(l);
                build_settings();
                remap_focus("remap-reset");
                return;
            }
            if (id.rfind("remap-", 0) == 0 && !fixed["LAA_REMAP"]) {   /* (a target: wait for its button) */
                remap_waiting = atoi(id.c_str() + 6);
                remap_since = SDL_GetTicks();
                build_settings();
                remap_focus(id);
                return;
            }
            if (mod_row_of(e) >= 0 && mod_page < 0) {      /* (a mod: its page) */
                mod_page = mod_row_of(e);
                build_settings();
                focus_id("mod-on");
                return;
            }
            if (id == "mod-on") { toggle_mod(mod_page); build_settings(); focus_id("mod-on"); return; }
            if (id == "mod-remove") {
                Mod *m = mods_get(mod_page);
                std::string name = m ? m->name : "";
                if (m) remove_tree(std::string(mods_folder()) + "/" + name);
                mod_page = -1;
                mods_sync();
                mods_save();
                mods_note.clear();
                build_settings();
                if (Rml::Element *r = settings_doc->QuerySelector("row")) r->Focus(true);
                printf("menu: removed mod %s\n", name.c_str());
                return;
            }
            if (id == "mod-add") { start_add_mod(); return; }
            if (cheat_row_of(e) >= 0 && cheat_page < 0) {  /* (an imported cheat: its page; ZLAA's: on/off) */
                int i = cheat_row_of(e);
                Cheat *c = cheats_get(i);
                if (c && !c->builtin) { cheat_page = i; build_settings(); focus_id("cheat-on"); }
                else { toggle_cheat(i); build_settings(); focus_id(id); }
                return;
            }
            if (id == "cheat-on") { toggle_cheat(cheat_page); build_settings(); focus_id("cheat-on"); return; }
            if (id == "cheat-remove") {
                Cheat *c = cheats_get(cheat_page);
                std::string file = c ? c->source : "";
                if (c) unlink((std::string(cheats_folder()) + "/" + cheats_build_id() + "/" + file).c_str());
                cheat_page = -1;
                cheats_sync();
                cheats_save();
                build_settings();
                if (Rml::Element *r = settings_doc->QuerySelector("row")) r->Focus(true);
                printf("menu: removed cheats %s\n", file.c_str());
                return;
            }
            if (id == "cheat-add") { start_add_cheats(); return; }
            if (id == "cheat-folder") {
                std::string d = std::string(cheats_folder()) + "/" + cheats_build_id();
                make_dirs(d);
                SDL_OpenURL(("file://" + d).c_str());
                return;
            }
            if (id == "mod-folder") {
                make_dirs(mods_folder());
                SDL_OpenURL((std::string("file://") + mods_folder()).c_str());
                return;
            }
            if (id == "files-row") { choose_game_files(); return; }
            if (id == "fill-build-row" || id.rfind("opt-build-", 0) == 0) { close_settings(); open_build(); return; }
            if (id == "rebuild-row") { close_settings(); open_build(); return; }
            if (id == "space-row") { free_up_space(); return; }
            if (id == "export-row") { start_export(); return; }
            if (id == "import-row") { start_import(); return; }
            if (id == "link-row") { SDL_OpenURL(LAA_PROJECT_URL); return; }
            if (id == "log-row") { host_share_log(); return; }
            if (id == "update") { open_update(); return; }
            if (id == "update-go") { update_go(); return; }
            if (id == "update-notes") { SDL_OpenURL(LAA_PROJECT_URL "/releases/latest"); return; }
            if (id == "update-back") { close_update(); return; }
            if (id == "news-ok") { close_whats_new(); return; }
            if (id == "news-notes") { SDL_OpenURL(LAA_PROJECT_URL "/releases/tag/v" LAA_VERSION); return; }
            if (id == "build-go") { build_go(); return; }
            if (id == "build-speed") {                    /* Cool -> Balanced -> Fast -> Cool */
                config["LAA_BUILD_SPEED"] = std::to_string((build_speed() + 1) % 3);
                save_config();
                show_build_speed(false);
                return;
            }
            if (id == "build-back") { close_build(); return; }
            if (id == "resume") { result = UI_RESUME; return; }
            if (id == "touch-edit") { result = UI_EDIT_TOUCH; return; }
            if (id == "settings") { open_settings(); return; }
            if (id == "quit") { result = showing == 2 ? UI_RESTART : UI_QUIT; return; }
            if (id == "close") { close_settings(); return; }
            if (id.rfind("tab-", 0) == 0 && id != "tab-bar") {
                tab = id.substr(4);
                remap_page = false;                    /* (as switch_tab) */
                remap_waiting = -1;
                mod_page = -1;
                cheat_page = -1;
                if (tab == "Mods") mods_sync();
                if (tab == "Cheats") cheats_sync();
                build_settings();
                return;
            }
            if (id.rfind("row-", 0) == 0) { change_setting(atoi(id.c_str() + 4), 1); return; }
        }
    }
} listener;

Rml::ElementDocument *load(const char *name) {
    Rml::ElementDocument *d = context->LoadDocument(std::string("ui/") + name);
    if (!d) { fprintf(stderr, "ui: can't load %s\n", name); return NULL; }
    d->AddEventListener(Rml::EventId::Click, &listener);
    d->AddEventListener(Rml::EventId::Focus, &listener, true);
    return d;
}

void key(Rml::Input::KeyIdentifier k) {
    context->ProcessKeyDown(k, 0);
    context->ProcessKeyUp(k, 0);
}

/* One press of an action (or a repeat of a held direction) */
void act(int action) {
    bool in_settings = settings_doc && settings_doc->IsVisible();
    context->ProcessMouseLeave();                        /* (buttons: only the focus is highlighted, not where a touch was) */
    if (action <= UI_ACCEPT && restore_focus()) return;  /* (after a touch: this press finds the focus again) */
    switch (action) {
    case UI_UP: key(Rml::Input::KI_UP); break;
    case UI_DOWN: key(Rml::Input::KI_DOWN); break;
    case UI_LEFT: case UI_RIGHT:
        if (in_settings && focused_row() >= 0) change_setting(focused_row(), action == UI_LEFT ? -1 : 1);
        else if (in_settings && mod_row_of(context->GetFocusElement()) >= 0) {
            int i = mod_row_of(context->GetFocusElement());
            toggle_mod(i);
            build_settings();
            focus_id("mod-" + std::to_string(i));
        } else if (in_settings && context->GetFocusElement() && context->GetFocusElement()->GetId() == "mod-on") {
            toggle_mod(mod_page);
            build_settings();
            focus_id("mod-on");
        } else if (in_settings && cheat_row_of(context->GetFocusElement()) >= 0) {
            int i = cheat_row_of(context->GetFocusElement());
            toggle_cheat(i);
            build_settings();
            focus_id("cheat-" + std::to_string(i));
        } else if (in_settings && context->GetFocusElement() && context->GetFocusElement()->GetId() == "cheat-on") {
            toggle_cheat(cheat_page);
            build_settings();
            focus_id("cheat-on");
        }
        else key(action == UI_LEFT ? Rml::Input::KI_LEFT : Rml::Input::KI_RIGHT);
        break;
    case UI_ACCEPT: key(Rml::Input::KI_RETURN); break;
    case UI_BACK:
        if (build_doc && build_doc->IsVisible()) close_build();
        else if (update_doc && update_doc->IsVisible()) close_update();
        else if (news_doc && news_doc->IsVisible()) close_whats_new();
        else if (in_settings && remap_page) remap_leave();
        else if (in_settings && mod_page >= 0) {
            int i = mod_page;
            mod_page = -1;
            build_settings();
            focus_id("mod-" + std::to_string(i));
        }
        else if (in_settings && cheat_page >= 0) {
            int i = cheat_page;
            cheat_page = -1;
            build_settings();
            focus_id("cheat-" + std::to_string(i));
        }
        else if (in_settings) close_settings();
        else if (showing == 2) result = UI_RESUME;
        break;
    case UI_TAB_PREV: case UI_TAB_NEXT: if (in_settings) switch_tab(action == UI_TAB_PREV ? -1 : 1); break;
    case UI_MENU: if (showing == 2 && !in_settings) result = UI_RESUME; break;
    }
}

/* ---- the C side ---- */

extern "C" int ui_init(void *sdl_window, const UiPaths *p) {
    window = (SDL_Window *)sdl_window;
    const char *const in[6] = { p->exefs, p->romfs, p->game_dir, p->game_import, p->config, p->res };
    const char **out[6] = { &paths.exefs, &paths.romfs, &paths.game_dir, &paths.game_import, &paths.config, &paths.res };
    for (int k = 0; k < 6; k++) {
        path_copies[k] = in[k] ? in[k] : "";
        *out[k] = in[k] ? path_copies[k].c_str() : NULL;
    }
    for (const Setting &s : kSettings) fixed[s.var] = getenv(s.var) != NULL;
    fixed["LAA_REMAP"] = getenv("LAA_REMAP") != NULL;
    fixed["LAA_MODS"] = getenv("LAA_MODS") != NULL;
    fixed["LAA_CHEATS"] = getenv("LAA_CHEATS") != NULL;
    load_config();
    for (int k = 0; k < 2; k++) {                        /* the game files the player chose (env.txt lines win) */
        const char *var = k ? "LAA_ROMFS" : "LAA_EXEFS";
        auto it = config.find(var);
        if (!getenv(var) && it != config.end() && !it->second.empty()) {
            path_copies[k] = it->second;
            *out[k] = path_copies[k].c_str();
        }
    }
    load_script();
    if (ui_render_init() != 0) return -1;
    Rml::SetRenderInterface(ui_render_interface());
    Rml::SetSystemInterface(&sys);
    Rml::SetFileInterface(&files);
    if (!Rml::Initialise()) return -1;
    static const char *const fonts[] = { "Nunito-Regular.ttf", "Nunito-Bold.ttf", "Nunito-ExtraBold.ttf",
                                         "MaterialSymbolsRounded.ttf" };
    for (const char *f : fonts)
        if (!Rml::LoadFontFace(std::string("ui/fonts/") + f)) fprintf(stderr, "ui: can't load the font %s\n", f);
    int w = 1280, h = 720;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    context = Rml::CreateContext("main", Rml::Vector2i(w, h));
    if (!context) return -1;
    context->SetDensityIndependentPixelRatio(h / 720.0f);   /* (the layout is 720 dp tall on any screen) */
    start_doc = load("start.rml");
    settings_doc = load("settings.rml");
    pause_doc = load("pause.rml");
    build_doc = load("build.rml");
    update_doc = load("update.rml");
    news_doc = load("whatsnew.rml");
    if (!start_doc || !settings_doc || !pause_doc || !build_doc || !update_doc || !news_doc) return -1;
    start_doc->GetElementById("version")->SetInnerRML(LAA_VERSION);
    return 0;
}

extern "C" void ui_start_menu(void) {
    showing = 1;
    result = UI_NONE;
    update_start_status();
    start_update_check();
    start_doc->Show();
    start_doc->SetClass("animate-in", true);
    focus_first(start_doc, "#play");
    static bool news_checked;
    if (!news_checked) { news_checked = true; open_whats_new(); }
}

extern "C" int ui_skip_start(void) {
    ui_apply_settings();
    const char *v = getenv("LAA_SKIP_MENU");
    if (!v || !atoi(v)) return 0;
    update_start_status();
    return game_ready;
}

extern "C" void ui_pause(void) {
    if (started_with.empty())                            /* (the values the game started with) */
        for (const char *var : kAtStart) started_with[var] = getenv(var) ? getenv(var) : "";
    showing = 2;
    result = UI_NONE;
    pause_doc->Show();
    pause_doc->GetElementById("window")->SetAttribute("open", "");
    focus_first(pause_doc, "#resume");
}

extern "C" int ui_open(void) { return showing != 0; }
extern "C" const char *ui_game_exefs(void) { return paths.exefs; }
extern "C" const char *ui_game_romfs(void) { return paths.romfs; }

extern "C" void ui_input(int action, int down) {
    if (!showing || action < 0 || action >= UI_ACTIONS) return;
    uint64_t now = SDL_GetTicksNS();
    if (!down) { held_since[action] = 0; return; }
    if (action <= UI_RIGHT) { held_since[action] = now; repeat_at[action] = now + 400000000ull; }
    act(action);
}

extern "C" void ui_pointer(const void *event) {
    const SDL_Event *e = (const SDL_Event *)event;
    if (!showing) return;
    float density = SDL_GetWindowPixelDensity(window);
    switch (e->type) {
    case SDL_EVENT_MOUSE_MOTION:
        context->ProcessMouseMove((int)(e->motion.x * density), (int)(e->motion.y * density), 0);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        context->ProcessMouseMove((int)(e->button.x * density), (int)(e->button.y * density), 0);
        if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) context->ProcessMouseButtonDown(e->button.button - 1, 0);
        else context->ProcessMouseButtonUp(e->button.button - 1, 0);
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        context->ProcessMouseWheel(Rml::Vector2f(-e->wheel.x, -e->wheel.y), 0);
        break;
    }
}

const char *run_script() {                               /* this frame's steps; the PNG path if one is a shot */
    static char shot[4096];
    const char *path = NULL;
    for (const ScriptStep &st : script) {
        if (st.frame != menu_frames) continue;
        static const char *const names[UI_ACTIONS] = { "UP", "DOWN", "LEFT", "RIGHT", "A", "B", "L", "R", "MENU" };
        for (int a = 0; a < UI_ACTIONS; a++)
            if (st.what == names[a]) { act(a); printf("ui: script: %s at %.2f s\n", names[a], SDL_GetTicksNS() / 1e9); }
        if (st.what.rfind("PAD", 0) == 0) {              /* PADn: controller button n (SDL's numbers) pressed */
            printf("ui: script: %s\n", st.what.c_str());
            ui_button_pressed(atoi(st.what.c_str() + 3));
        }
        if (st.what == "SHOT") {
            snprintf(shot, sizeof shot, "%s/ui_%03u.png", getenv("LAA_UI_SHOTS") ? getenv("LAA_UI_SHOTS") : ".", shots++);
            path = shot;
        }
    }
    menu_frames++;
    return path;
}

}

extern "C" int ui_frame(void) {
    if (!showing) return UI_NONE;
    static uint64_t last_frame;                          /* at most 60 frames a second (a menu needs no more; */
    uint64_t now = SDL_GetTicksNS();                     /*  some displays don't make us wait); 30 while the game */
    double bf, be;                                       /*  code builds (less heat beside it) */
    int bc;
    char bd[8];
    int bstep = host_build_progress(&bf, bd, sizeof bd, &be, &bc);
    uint64_t frame_ns = bstep > UI_BUILD_IDLE && bstep < UI_BUILD_DONE ? 33300000ull : 16600000ull;
    if (now - last_frame < frame_ns) SDL_DelayNS(frame_ns - (now - last_frame));
    last_frame = now = SDL_GetTicksNS();
    if (remap_waiting >= 0 && SDL_GetTicks() - remap_since > REMAP_WAIT_MS) {   /* (no button: the wait ends) */
        int t = remap_waiting;
        remap_waiting = -1;
        build_settings();
        remap_focus("remap-" + std::to_string(t));
    }
    const char *shot = run_script();
    if (showing == 1) { poll_picking(); poll_saves(); poll_mods(); poll_cheats(); update_build(); poll_update_check(); }
    if (update_doc->IsVisible()) refresh_update();
    for (int a = UI_UP; a <= UI_RIGHT; a++)              /* held directions repeat */
        if (held_since[a] && now >= repeat_at[a]) { repeat_at[a] = now + 90000000ull; act(a); }
    RenderUiTarget t;
    if (render_ui_begin(&t) != 0) return UI_NONE;
    if (context->GetDimensions() != Rml::Vector2i((int)t.width, (int)t.height)) {
        context->SetDimensions(Rml::Vector2i((int)t.width, (int)t.height));
        context->SetDensityIndependentPixelRatio(t.height / 720.0f);
    }
    context->Update();
    ui_render_begin(&t, showing != 2 || !t.last_view);
    if (showing == 2 && t.last_view) ui_render_image(t.last_view, 0.55f);   /* the paused game, darkened */
    context->Render();
    ui_render_end(shot);
    render_ui_end(&t);
    int r = result;
    if (r != UI_NONE) {                                  /* the menu closes */
        result = UI_NONE;
        if (settings_doc->IsVisible()) close_settings();
        build_doc->Hide();
        update_doc->Hide();
        start_doc->Hide();
        pause_doc->Hide();
        if (r == UI_PLAY) ui_apply_settings();
        showing = 0;
    }
    return r;
}

extern "C" int ui_settings_changed(void) {
    int c = settings_changed;
    settings_changed = 0;
    return c;
}

/* A value the game side made (the touch layout editor's), kept with the settings */
extern "C" void ui_set_value(const char *name, const char *value) {
    if (fixed[name]) return;
    config[name] = value;
    save_config();
    if (*value) setenv(name, value, 1);
    else unsetenv(name);
}

extern "C" int ui_waiting_for_button(void) {
    return remap_waiting >= 0;
}

extern "C" void ui_button_pressed(int source) {
    if (remap_waiting < 0) return;
    std::vector<int> l = remap_list();
    int t = remap_waiting;
    for (size_t u = 0; u < l.size(); u++)            /* (the button's old target gets this one's: they swap) */
        if (l[u] == source && (int)u != t) l[u] = l[(size_t)t];
    l[(size_t)t] = source;
    remap_waiting = -1;
    remap_save(l);
    build_settings();
    remap_focus("remap-" + std::to_string(t));
}

extern "C" void ui_apply_settings(void) {
    if (!fixed["LAA_MODS"]) {                         /* (Mods: the order and switches, like the settings) */
        std::string m = config.count("LAA_MODS") ? config["LAA_MODS"] : "";
        if (!m.empty()) setenv("LAA_MODS", m.c_str(), 1);
        else unsetenv("LAA_MODS");
    }
    if (!fixed["LAA_CHEATS"]) {                       /* (Cheats: the ones that are on) */
        std::string c = config.count("LAA_CHEATS") ? config["LAA_CHEATS"] : "";
        if (!c.empty()) setenv("LAA_CHEATS", c.c_str(), 1);
        else unsetenv("LAA_CHEATS");
    }
    if (!fixed["LAA_REMAP"]) {                        /* (Button Remapping: kept in the config like the settings) */
        std::string r = config.count("LAA_REMAP") ? config["LAA_REMAP"] : "";
        if (!r.empty()) setenv("LAA_REMAP", r.c_str(), 1);
        else unsetenv("LAA_REMAP");
    }
    for (const Setting &s : kSettings) {
        if (fixed[s.var]) continue;
        int c = choice_of(s);
        const char *v = c >= 0 ? s.choices[(size_t)c].value : NULL;
        if (is_layout(s)) v = c == 1 ? config[s.var].c_str() : NULL;
        if (v) setenv(s.var, v, 1);
        else unsetenv(s.var);
        printf("menu: %s=%s\n", s.var, v ? v : "(unset)");
    }
}
