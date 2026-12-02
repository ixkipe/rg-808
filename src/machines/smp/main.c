/* RG-SMP sampler main: app state, input, UI, persistence, CLI modes. */
#include <SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <unistd.h>
#endif
#include <sys/stat.h>
#include <sys/types.h>

#include "engine.h"
#include "canvas.h"
#include "wav.h"
#include "samplebank.h"
#include "smp_machine.h"
#include "step_ui.h"
#include "pattern.h"
#include "song.h"
#include "fx.h"
#include "midi.h"
#include "usbmidi.h"
#include "perf_fx.h"
#include "pitch.h"
#include "views/views.h"
#include "views/pitch_view.h"
#include "views/slice_view.h"

#define SCR_W 640
#define SCR_H 480

/* pattern browser geometry */
#define PAT_ROWS   12
#define PAT_ROW_H  30
#define PAT_LIST_X 24
#define PAT_LIST_Y 92
#define PAT_LIST_W 592
#define PAT_ACT_N  6
#define MENU_N     12

/* song page geometry */
#define SONG_ROWS   12
#define SONG_ROW_H  30
#define SONG_ACT_N  10

/* grid geometry */
#define GRID_X0  76
#define GRID_Y0  58
#define CELL_W   30
#define CELL_H   30
#define COL_PITCH (CELL_W + 4)          /* 34 */
#define ROW_PITCH (CELL_H + 6)          /* 36 */

enum Mode { MODE_EDIT, MODE_MENU, MODE_TEMPO, MODE_SAMPLE, MODE_RCH, MODE_SWING,
            MODE_LENGTH, MODE_FX, MODE_PATTERN, MODE_PAT_ACT, MODE_RENAME,
            MODE_SONG, MODE_SONG_ACT, MODE_EXPORT_CONFIRM, MODE_EXPORT,
            MODE_PITCH, MODE_SLICE, MODE_VOL };

enum Action {
    ACT_NONE, ACT_UP, ACT_DOWN, ACT_LEFT, ACT_RIGHT,
    ACT_CONFIRM, ACT_BACK, ACT_CLEAR, ACT_HEAR, ACT_PLAY, ACT_MENU,
    ACT_TEMPO_UP, ACT_TEMPO_DOWN, ACT_QUIT, ACT_MUTE
};

/* RG35XX SP shoulder buttons. L1/R1 arrive as controller shoulder buttons;
 * L2/R2 usually arrive as the two trigger axes. */
enum { SH_L1, SH_L2, SH_R1, SH_R2, SH_COUNT };

typedef struct {
    Engine eng;
    PatternLib lib;
    MidiClock midi;                    /* external MIDI clock (v1.1 P4/P5) */
    UsbMidi usb;                       /* its USB-MIDI device reader */
    int midi_saved_bpm;                /* our tempo, kept across a MIDI sync */
    int hold_accel;                    /* 3 while a value key is held > 2 s */
    SampleBank live_bank;
    SampleBank song_bank;
    SampleBank preview_bank;
    PitchCache live_pitch;            /* rendered transposes for the live bank */
    PitchCache song_pitch;            /* ... and for the song bank */
    RgWave wave;                      /* peak envelope for the slice page */
    SliceUi slice;                    /* slice page cursor/handle */
    char assets_root[1400];
    char sample_dir[SAMPLE_PATH_MAX];
    SampleDirEntry sample_list[SAMPLE_LIST_MAX];
    int sample_count;
    int sample_sel;
    int mode;
    int cur_track, cur_step;
    int menu_sel;
    int quit;
    int legacy_override;              /* RG808_CONF pointed at a pattern file */
    char conf_override[1200];         /* that file, for tooling/tests */
    int pat_sel;                      /* pattern browser cursor (1-based slot) */
    int pat_act_sel;
    int pat_pick_target;              /* song bar+1 while picking a pattern */
    int rename_slot;
    int rename_pos;
    char rename_buf[PAT_NAME_LEN + 1];
    Song song;
    SongSet *song_sets[2];            /* double-buffered immutable snapshot sets */
    int song_set_active;              /* buffer index the engine last used */
    FxSettings edit_fx;               /* live-pattern chain while a song plays */
    int edit_fx_valid;
    int song_sel;                     /* song editor cursor (0-based bar) */
    int song_act_sel;
    int song_sample_missing;          /* samples that failed to load for the song */
    int song_bank_error;              /* song bank exceeded its cap */
    int song_dirty;
    Uint32 song_last_save;
    char song_path[1200];
    char export_path[1200];
    int export_return_mode;           /* mode restored after export/cancel */
    char fx_path[1200];
    int fx_sel;                       /* FX page cursor */
    int midiout;                      /* MIDI OUT: 0 = OFF, 1 = MASTER */
    char midiout_path[1200];
    int export_progress;              /* 0..1000 */
    int export_include_muted;         /* export muted tracks too (Y on the confirm page) */
    char export_display[64];
    int sh_held[SH_COUNT];            /* shoulder buttons currently down */
    int sh_last;                      /* most recent shoulder (overlay owner) */
    int sh_suppress;                  /* shortcut used: hide hint until release */
    int punch_held;                   /* punch effect currently held, -1 = none */
    Uint32 shortcut_until;            /* hint overlay deadline */
    char msg[80];
    Uint32 msg_until;
    int dirty;
    Uint32 last_save;
    SDL_Window *win;
    SDL_Renderer *ren;
    SDL_Texture *tex;
    SDL_AudioDeviceID dev;
    Uint32 *pixels;
    Canvas cv;
    StepUi step_ui;
} App;

static ViewCtx view_ctx(App *a);
static void handle_key(App *a, SDL_Keycode k);
static void handle_key_up(App *a, SDL_Keycode k);
static void load_midiout(App *a);

static const char *DEMO[N_TRACKS] = {
    /*01*/ "2000200020002000",   /* kick: four on the floor */
    /*02*/ "0000000000000000",
    /*03*/ "0000000000000000",
    /*04*/ "0000000000000000",
    /*05*/ "0000000000000000",
    /*06*/ "0010001000100010",   /* closed hat: offbeats */
    /*07*/ "0000000000000000",
    /*08*/ "0000000000000000",
    /*09*/ "0000000000000000",
    /*10*/ "0000000000000000",
    /*11*/ "0000000000000000",
};

/* Factory pattern for the first launch: the 909 groove from build/conf. */
static const char DEFAULT_PATTERN[] =
    "RGSMP1\n"
    "BPM 130.00\n"
    "SMP 01 909/TR-909Kick 02.wav\n"
    "SMP 02 909/TR-909Snare 05.wav\n"
    "SMP 03 909/TR-909Hat C 02.wav\n"
    "SMP 04 909/TR-909Hat O 03.wav\n"
    "SMP 05 909/TR-909Clap.wav\n"
    "01 2000200020002000\n"
    "02 0000200000002000\n"
    "03 0010001000100000\n"
    "04 0000000000000010\n"
    "05 0000100000001000\n"
    "06 0000000000000000\n"
    "07 0000000000000000\n"
    "08 0000000000000000\n"
    "09 0000000000000000\n"
    "10 0000000000000000\n"
    "11 0000000000000000\n"
    "RCH 01 0000000000000000\n"
    "RCH 02 0000000000000000\n"
    "RCH 03 0000000000000000\n"
    "RCH 04 0000000000000000\n"
    "RCH 05 0000000000000000\n"
    "RCH 06 0000000000000000\n"
    "RCH 07 0000000000000000\n"
    "RCH 08 0000000000000000\n"
    "RCH 09 0000000000000000\n"
    "RCH 10 0000000000000000\n"
    "RCH 11 0000000000000000\n"
    "SWING 0\n"
    "LEN 16\n"
    "FX ON 0\n"
    "FX DRIVE 1 2 4 12 60 60 40 4 40\n"
    "FX MOD 0 0 180 70 75 50\n"
    "FX DELAY 0 1 250 7 30 20\n"
    "FX REVERB 1 70 40 20\n";

/* ------------------------------------------------------------------ util */

static void set_msg(App *a, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(a->msg, sizeof a->msg, fmt, ap);
    va_end(ap);
    a->msg_until = SDL_GetTicks() + 2500;
}

/* File name after the last / or \ (for compact UI messages). */
static const char *path_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    return slash ? slash + 1 : path;
}

static void stop_playback(App *a);
static void sampler_live_reload(App *a);
static void sampler_repatch(App *a, int track);

/* Point one track at its sample, transposed when the pattern asks for it. The
 * original stays in the bank; the rendered copy lives in the pitch cache, so
 * switching between intervals is free after the first render. */
static void sampler_apply_pitch(App *a, int t, const float *data, int len)
{
    Engine *e = &a->eng;
    e->sample_data[t] = data;
    e->sample_len[t] = len;

    int st = pitch_clamp(e->pitch[t]);
    if (!data || len <= 0 || st == 0) return;

    int plen = 0;
    const float *p = pitch_cache_get(&a->live_pitch, e->sample_path[t],
                                     data, len, st, &plen);
    if (p && plen > 0) {
        e->sample_data[t] = p;
        e->sample_len[t] = plen;
    } else if (a->live_pitch.overflow) {
        set_msg(a, "PITCH CACHE FULL - UNPITCHED");
    }
}

/* Re-resolve one track after its pitch changed: no file access, the bank
 * entry is already loaded. */
static void sampler_repatch(App *a, int t)
{
    Engine *e = &a->eng;
    if (t < 0 || t >= N_TRACKS) return;
    if (!e->sample_path[t][0]) { sampler_apply_pitch(a, t, NULL, 0); return; }

    int idx = samplebank_find(&a->live_bank, e->sample_path[t]);
    if (idx < 0) { sampler_apply_pitch(a, t, NULL, 0); return; }
    int len = 0;
    const float *data = samplebank_data(&a->live_bank, idx, &len);
    sampler_apply_pitch(a, t, data, len);
}

/* Slice page (L1+B): build the waveform and audition the track's slice. */
static void slice_audition(App *a)
{
    Engine *e = &a->eng;
    int t = a->cur_track;
    if (t < 0 || t >= N_TRACKS) return;
    engine_preview_slice(e, t, (const float *)e->sample_data[t], e->sample_len[t],
                         RCH_OFF, LVL_ON, e->trim_s[t], e->trim_e[t]);
}

static void open_slice_page(App *a)
{
    if (a->eng.song_playing) stop_playback(a);
    rg_slice_ui_open(&a->slice);
    rg_wave_build(&a->wave, (const float *)a->eng.sample_data[a->cur_track],
                  a->eng.sample_len[a->cur_track]);
    a->mode = MODE_SLICE;
}

/* ------------------------------------------------------------ persistence */

static int pattern_len(const App *a)
{
    return engine_length_clamp(a->eng.length);
}

static void clamp_cursor(App *a)
{
    int len = pattern_len(a);
    if (a->cur_step < 0) a->cur_step = 0;
    if (a->cur_step >= len) a->cur_step = len - 1;
}

/* Move the step cursor within the pattern length (wraps at the last step). */
static void move_step(App *a, int dir)
{
    int len = pattern_len(a);
    if (a->cur_step < 0 || a->cur_step >= len)
        a->cur_step = dir > 0 ? len - 1 : 0;
    a->cur_step = (a->cur_step + dir + len) % len;
}

/* A in the sequencer is a press/release pair: quick tap cycles the level,
 * holding it opens the ghost/weak/regular/accent modal. */
static void edit_a_down(App *a)
{
    step_ui_a_down(&a->step_ui, &a->eng, a->cur_track, a->cur_step,
                   SDL_GetTicks());
}

static void edit_a_up(App *a)
{
    if (step_ui_a_up(&a->step_ui, &a->eng)) a->dirty = 1;
}

static void demo_pattern(App *a)
{
    for (int t = 0; t < N_TRACKS; t++) {
        for (int s = 0; s < N_STEPS; s++)
            a->eng.lvl[t][s] = (unsigned char)(DEMO[t][s] - '0');
        a->eng.sample_path[t][0] = 0;
        a->eng.sample_data[t] = NULL;
        a->eng.sample_len[t] = 0;
        a->eng.sample_missing[t] = 0;
    }
}

/* Detect a directory (RG808_CONF may name a library dir or a legacy file). */
static int path_is_dir(const char *path)
{
#ifdef _WIN32
    struct _stat st;
    return _stat(path, &st) == 0 && (st.st_mode & _S_IFDIR) != 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static void resolve_conf(App *a, const char *base)
{
    const char *env = getenv("RG808_CONF");
    char conf[1024];
    a->legacy_override = 0;
    a->conf_override[0] = 0;

    if (env && *env) {
        size_t elen = strlen(env);
        int as_dir = path_is_dir(env) ||
                     (elen > 0 && (env[elen - 1] == '/' || env[elen - 1] == '\\'));
        if (as_dir) {
            snprintf(conf, sizeof conf, "%s", env);
        } else {
            /* Back-compat for tooling/tests: RG808_CONF=<pattern file> keeps
             * using that exact file as the active pattern. Its parent folder
             * still hosts a normal library for the browser. */
            snprintf(a->conf_override, sizeof a->conf_override, "%s", env);
            a->legacy_override = 1;
            snprintf(conf, sizeof conf, "%s", env);
            char *slash = strrchr(conf, '/');
            char *bslash = strrchr(conf, '\\');
            if (!slash || (bslash && bslash > slash)) slash = bslash;
            if (slash) *slash = 0;
            else snprintf(conf, sizeof conf, ".");
        }
    } else {
        snprintf(conf, sizeof conf, "%sconf", (base && *base) ? base : "");
    }

    /* The sampler does not import the old 808 pattern.txt. An explicit
     * RG808_CONF file override remains available for tooling/tests. */
    pattern_init(&a->lib, conf, 0);

    snprintf(a->song_path, sizeof a->song_path, "%s/song.txt", a->lib.conf_dir);
    snprintf(a->fx_path, sizeof a->fx_path, "%s/fx.txt", a->lib.conf_dir);
    snprintf(a->midiout_path, sizeof a->midiout_path,
             "%s/midiout.txt", a->lib.conf_dir);
    load_midiout(a);
}

/* First launch only: install the factory 909 pattern into slot 001. The
 * index file is the "library has been initialized" marker, so deleting every
 * pattern later does not bring the factory pattern back. */
static int install_default_pattern(App *a)
{
    if (a->legacy_override) return 0;
    if (pattern_file_exists(a->lib.index_path)) return 0;
    for (int s = 0; s < PAT_MAX_SLOTS; s++)
        if (a->lib.exists[s]) return 0;

    char path[1200];
    snprintf(path, sizeof path, "%s/001.txt", a->lib.pat_dir);
    if (pattern_write_atomic(path, DEFAULT_PATTERN, strlen(DEFAULT_PATTERN)) != 0)
        return -1;

    a->lib.exists[0] = 1;
    a->lib.active_slot = 1;
    snprintf(a->lib.name[0], PAT_NAME_LEN + 1, "DEFAULT");
    pattern_set_active(&a->lib, 1);
    return 1;
}

static int load_fx_settings(App *a)
{
    FxSettings f;
    int rc = fx_load_file(&f, a->fx_path);
    fx_set_fallback(&f);
    fx_apply(&a->eng, &f);
    return rc;
}

/* ---- MIDI OUT mode (USB-MIDI OUT spec v1.2 FR4) ----
 * 0 = OFF: v1.1 behavior, the engine slaves to an attached master.
 * 1 = MASTER: the engine stays on the internal clock and the emitter drives
 * the wire; incoming MIDI is still parsed (diagnostics) but never followed.
 * Persisted in conf/midiout.txt; attach/detach never changes the mode. */

static void load_midiout(App *a)
{
    a->midiout = 0;
    FILE *f = fopen(a->midiout_path, "r");
    if (f) {
        char line[16] = "";
        if (fgets(line, sizeof line, f) && !strncmp(line, "MASTER", 6))
            a->midiout = 1;
        fclose(f);
    }
}

static void save_midiout(App *a)
{
    char buf[8];
    int n = snprintf(buf, sizeof buf, "%s\n", a->midiout ? "MASTER" : "OFF");
    pattern_write_atomic(a->midiout_path, buf, (size_t)n);
}

/* Point the P1/P2 emitter at this machine's transport and apply the mode.
 * Idempotent: called after usbmidi_start, after a mode toggle, and once per
 * main-loop frame. */
static void midiout_apply(App *a)
{
    a->usb.out.playing = &a->eng.playing;
    a->usb.out.bpm_x100 = &a->eng.bpm_x100;
    a->usb.out.now = &a->eng.total_pos;
    a->usb.out.rate = 44100;
    a->usb.out.enabled = a->midiout;
}

/* Whether the engine should follow the external clock: only in OFF mode with
 * a device attached. In MASTER mode our emitter is the transport authority.
 * `attached` comes from usbmidi_attached() at the call site, so the gate is
 * testable headless (the Windows stub always reports detached). */
static int midi_ext_clock(App *a, int attached)
{
    return attached && !a->midiout;
}

static int save_current(App *a)
{
    if (a->legacy_override)
        return pattern_save_file(&a->eng, a->conf_override);
    return pattern_save_slot(&a->lib, &a->eng, a->lib.active_slot);
}

static int load_current(App *a)
{
    int rc;
    if (a->legacy_override)
        rc = pattern_load_file(&a->eng, a->conf_override);
    else
        rc = pattern_load_slot(&a->lib, &a->eng, a->lib.active_slot);
    if (rc == 0) {
        sampler_live_reload(a);
        clamp_cursor(a);
    }
    return rc;
}

static int load_slot_into_editor(App *a, int slot)
{
    int existed = pattern_slot_exists(&a->lib, slot);
    /* Never drop the last few seconds of edits before autosave had a chance
     * to run, even when reloading the active slot. */
    if (a->dirty) {
        if (save_current(a) != 0) return -3;
        a->dirty = 0;
    }
    /* Selecting an empty slot creates a clean pattern in place. The current
     * tempo/FX/sample assignments are kept; only notes and ratchets are
     * cleared. */
    if (!existed && pattern_create_clean(&a->lib, &a->eng, slot) != 0)
        return -2;
    if (pattern_load_slot(&a->lib, &a->eng, slot) != 0) return -2;
    a->lib.active_slot = slot;
    pattern_set_active(&a->lib, slot);
    a->dirty = 0;
    sampler_live_reload(a);
    clamp_cursor(a);
    return existed ? 0 : 1;
}

/* ------------------------------------------------------------------- ui */

static const Uint32 C_BG        = 0x080808;
static const Uint32 C_PANEL     = 0x1c1c1c;
static const Uint32 C_TEXT      = 0xf0f0f0;
static const Uint32 C_TEXT_DIM  = 0x888888;
static const Uint32 C_CURSOR    = 0xffffff;
static const Uint32 C_LED       = 0xe02020;
static const Uint32 C_ACCENT    = 0xffffff;
static const Uint32 C_WARN      = 0xe0c020;

static const char RENAME_CHARS[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 -_.";

static const char *PAT_ACT[PAT_ACT_N] = {
    "LOAD SLOT", "SAVE HERE", "COPY ACTIVE HERE", "RENAME", "DELETE", "CANCEL"
};

/* The core view layer mirrors this file's action values; the cast below is
 * only valid while the two stay in sync. */
_Static_assert((int)ACT_NONE == RGV_NONE && (int)ACT_UP == RGV_UP &&
               (int)ACT_DOWN == RGV_DOWN && (int)ACT_LEFT == RGV_LEFT &&
               (int)ACT_RIGHT == RGV_RIGHT && (int)ACT_CONFIRM == RGV_OK &&
               (int)ACT_BACK == RGV_BACK,
               "the shell actions must match the core view vocabulary");

/* Transient hint shown while a shoulder button is down (and for a moment
 * after release). Every shoulder uses the same panel: the D-pad on the left,
 * the face diamond on the right, so a new shoulder + face combination only
 * needs a label row in the core tables. */
static void draw_shortcut_overlay(App *a)
{
    Uint32 now = SDL_GetTicks();
    if (!a->shortcut_until || (int)(now - a->shortcut_until) >= 0) return;
    if (a->pat_pick_target > 0 || a->mode == MODE_EXPORT ||
        a->mode == MODE_EXPORT_CONFIRM) return;
    int sh = a->sh_last;
    if (sh < 0 || sh >= SH_COUNT) return;

    ShoulderHint h;
    memset(&h, 0, sizeof h);
    h.shoulder = sh;
    if (sh == SH_R1) {
        /* Light the effect being held, waiting for the next 16th, or playing. */
        int held = a->punch_held;
        int pend = engine_punch_pending(&a->eng);
        int live = engine_punch_active(&a->eng);
        int on = held >= 0 ? held : (pend >= 0 ? pend : live);
        if (on >= 0) {
            switch (on) {
            case PUNCH_LOOP_4:  h.dir_engaged[RGH_LEFT] = 1; break;
            case PUNCH_LOOP_8:  h.dir_engaged[RGH_RIGHT] = 1; break;
            case PUNCH_LOOP_16: h.dir_engaged[RGH_UP] = 1; break;
            case PUNCH_LOOP_32: h.dir_engaged[RGH_DOWN] = 1; break;
            case PUNCH_REWIND:  h.face_engaged[RGFACE_A] = 1; break;
            case PUNCH_GATE:    h.face_engaged[RGFACE_B] = 1; break;
            case PUNCH_TAPESTOP:h.face_engaged[RGFACE_X] = 1; break;
            case PUNCH_PHONE:   h.face_engaged[RGFACE_Y] = 1; break;
            default: break;
            }
        }
    }
    ViewCtx v = view_ctx(a);
    rg_draw_shoulder_hint(&v, &h);
}

static void draw_sample_browser(App *a)
{
    Canvas *c = &a->cv;
    int px = 16, py = 26, pw = 608, ph = 430;
    cv_rect(c, px, py, pw, ph, C_PANEL);
    cv_border(c, px, py, pw, ph, 2, C_TEXT);
    cv_text(c, px + 12, py + 10, "SAMPLE BROWSER", 1, C_TEXT);

    char buf[512];
    if (a->sample_dir[0])
        snprintf(buf, sizeof buf, "TRACK %s  /%s", TRACKS[a->cur_track].label, a->sample_dir);
    else
        snprintf(buf, sizeof buf, "TRACK %s  /", TRACKS[a->cur_track].label);
    cv_text(c, px + 12, py + 26, buf, 1, C_TEXT_DIM);

    int page = a->sample_sel / PAT_ROWS;
    int first = page * PAT_ROWS;
    int last = first + PAT_ROWS - 1;
    if (last >= a->sample_count) last = a->sample_count - 1;
    if (a->sample_count > 0)
        snprintf(buf, sizeof buf, "%03d-%03d / %03d", first + 1, last + 1,
                 a->sample_count);
    else
        snprintf(buf, sizeof buf, "000 / 000");
    cv_text(c, px + pw - cv_text_w(buf, 1) - 12, py + 10, buf, 1, C_TEXT_DIM);

    for (int i = 0; i < PAT_ROWS; i++) {
        int idx = first + i;
        if (idx >= a->sample_count) break;
        SampleDirEntry *e = &a->sample_list[idx];
        int ry = PAT_LIST_Y + i * PAT_ROW_H;
        int sel = (idx == a->sample_sel);

        if (sel)
            cv_rect(c, PAT_LIST_X - 8, ry - 4, PAT_LIST_W, 26, cv_dim(C_TEXT, 0.18f));

        char name[80];
        snprintf(name, sizeof name, "%.*s", 60, e->name);
        if (!strcmp(name, "..")) {
            cv_text(c, PAT_LIST_X, ry, "[..]", 1, C_TEXT_DIM);
            cv_text(c, PAT_LIST_X + 48, ry, "PARENT DIRECTORY", 1, C_TEXT_DIM);
            continue;
        }

        int is_current = 0;
        if (!e->is_dir) {
            char rel[SAMPLE_PATH_MAX];
            if (sampler_path_join(a->sample_dir, e->name, rel, sizeof rel) == 0)
                is_current = !strcmp(rel, a->eng.sample_path[a->cur_track]);
        }

        if (e->is_dir) {
            snprintf(buf, sizeof buf, "%s/", name);
            cv_text(c, PAT_LIST_X, ry, buf, 1, sel ? C_CURSOR : C_TEXT);
        } else {
            cv_text(c, PAT_LIST_X, ry, name, 1, sel ? C_CURSOR : C_TEXT);
            if (is_current)
                cv_text(c, PAT_LIST_X + PAT_LIST_W - 40, ry, "SET", 1, C_LED);
        }
    }

    if (a->sample_count == 0)
        cv_text(c, px + 12, PAT_LIST_Y, "NO .WAV FILES OR DIRECTORIES", 1, C_TEXT_DIM);
}

static void draw_pattern_list(App *a, int with_actions)
{
    Canvas *c = &a->cv;
    int px = 16, py = 26, pw = 608, ph = 430;
    cv_rect(c, px, py, pw, ph, C_PANEL);
    cv_border(c, px, py, pw, ph, 2, C_TEXT);
    cv_text(c, px + 12, py + 10,
            a->pat_pick_target > 0 ? "PICK PATTERN" : "PATTERN LIBRARY", 1, C_TEXT);
    if (a->pat_pick_target > 0) {
        char sbuf[40];
        snprintf(sbuf, sizeof sbuf, "FOR SONG BAR %03d", a->pat_pick_target);
        cv_text(c, px + 12, py + 26, sbuf, 1, C_TEXT_DIM);
    }

    int page = (a->pat_sel - 1) / PAT_ROWS;
    int first = page * PAT_ROWS + 1;
    int last = first + PAT_ROWS - 1;
    if (last > PAT_MAX_SLOTS) last = PAT_MAX_SLOTS;
    char buf[64];
    snprintf(buf, sizeof buf, "%03d-%03d / %d", first, last, PAT_MAX_SLOTS);
    cv_text(c, px + pw - cv_text_w(buf, 1) - 12, py + 10, buf, 1, C_TEXT_DIM);

    for (int i = 0; i < PAT_ROWS; i++) {
        int slot = first + i;
        if (slot > PAT_MAX_SLOTS) break;
        int ry = PAT_LIST_Y + i * PAT_ROW_H;
        int sel = (slot == a->pat_sel);
        int active = (slot == a->lib.active_slot);
        int has = pattern_slot_exists(&a->lib, slot);
        const char *nm = pattern_name(&a->lib, slot);

        if (sel)
            cv_rect(c, PAT_LIST_X - 8, ry - 4, PAT_LIST_W, 26, cv_dim(C_TEXT, 0.22f));
        if (active)
            cv_rect(c, PAT_LIST_X - 8, ry - 4, 4, 26, C_LED);

        snprintf(buf, sizeof buf, "P%03d", slot);
        cv_text(c, PAT_LIST_X, ry, buf, 1, has ? C_TEXT : C_TEXT_DIM);
        cv_text(c, PAT_LIST_X + 56, ry, nm, 1,
                has ? (sel ? C_CURSOR : C_TEXT) : C_TEXT_DIM);
        if (!has)
            cv_text(c, PAT_LIST_X + 56 + cv_text_w(nm, 1) + 8, ry, "- EMPTY", 1,
                    cv_dim(C_TEXT_DIM, 0.65f));
        if (active)
            cv_text(c, PAT_LIST_X + PAT_LIST_W - 64, ry, "ACTIVE", 1, C_LED);
        if (sel)
            cv_border(c, PAT_LIST_X - 8, ry - 4, PAT_LIST_W, 26, 1, C_CURSOR);
    }

    if (with_actions) {
        int mw = 280, mh = PAT_ACT_N * 18 + 30;
        int mx = (SCR_W - mw) / 2, my = (SCR_H - mh) / 2;
        cv_rect(c, mx, my, mw, mh, C_PANEL);
        cv_border(c, mx, my, mw, mh, 2, C_TEXT);
        snprintf(buf, sizeof buf, "P%03d %s", a->pat_sel,
                 pattern_name(&a->lib, a->pat_sel));
        cv_text(c, mx + 10, my + 8, buf, 1, C_TEXT);
        for (int i = 0; i < PAT_ACT_N; i++) {
            int iy = my + 26 + i * 18;
            if (i == a->pat_act_sel)
                cv_rect(c, mx + 4, iy - 2, mw - 8, 15, cv_dim(C_TEXT, 0.30f));
            cv_text(c, mx + 14, iy, PAT_ACT[i], 1,
                    i == a->pat_act_sel ? C_CURSOR : C_TEXT_DIM);
        }
    }
}

/* -------------------------------------------------------------- effects UI */

enum {
    FXR_MASTER,
    FXR_DRIVE_ON, FXR_DRIVE_TYPE,
    FXR_CRUSH_BITS, FXR_CRUSH_DOWN,
    FXR_OD_AMOUNT, FXR_OD_MIX,
    FXR_COMP_THRESH, FXR_COMP_RATIO, FXR_COMP_MAKEUP,
    FXR_MOD_ON, FXR_MOD_TYPE, FXR_MOD_RATE, FXR_MOD_DEPTH,
    FXR_MOD_FB, FXR_MOD_MIX,
    FXR_DELAY_ON, FXR_DELAY_SYNC, FXR_DELAY_TIME,
    FXR_DELAY_FB, FXR_DELAY_MIX,
    FXR_REVERB_ON, FXR_REVERB_ROOM, FXR_REVERB_DAMP, FXR_REVERB_MIX,
    FXR_COUNT
};

static const char *const DRIVE_NAMES[FX_DRIVE_COUNT] = {
    "BITCRUSH", "OVERDRIVE", "COMPRESS"
};
static const char *const MOD_NAMES[FX_MOD_COUNT] = {
    "FLANGER", "PHASER"
};

static int fx_clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Rows visible for the selected drive algorithm. */
static int fx_visible_rows(const Engine *e, int *rows)
{
    int n = 0;
    int type = fx_clampi(e->fx.drive_type, 0, FX_DRIVE_COUNT - 1);
    rows[n++] = FXR_MASTER;
    rows[n++] = FXR_DRIVE_ON;
    rows[n++] = FXR_DRIVE_TYPE;
    if (type == FX_DRIVE_CRUSH) {
        rows[n++] = FXR_CRUSH_BITS;
        rows[n++] = FXR_CRUSH_DOWN;
    } else if (type == FX_DRIVE_OVERDRIVE) {
        rows[n++] = FXR_OD_AMOUNT;
        rows[n++] = FXR_OD_MIX;
    } else {
        rows[n++] = FXR_COMP_THRESH;
        rows[n++] = FXR_COMP_RATIO;
        rows[n++] = FXR_COMP_MAKEUP;
    }
    rows[n++] = FXR_MOD_ON;
    rows[n++] = FXR_MOD_TYPE;
    rows[n++] = FXR_MOD_RATE;
    rows[n++] = FXR_MOD_DEPTH;
    rows[n++] = FXR_MOD_FB;
    rows[n++] = FXR_MOD_MIX;
    rows[n++] = FXR_DELAY_ON;
    rows[n++] = FXR_DELAY_SYNC;
    rows[n++] = FXR_DELAY_TIME;
    rows[n++] = FXR_DELAY_FB;
    rows[n++] = FXR_DELAY_MIX;
    rows[n++] = FXR_REVERB_ON;
    rows[n++] = FXR_REVERB_ROOM;
    rows[n++] = FXR_REVERB_DAMP;
    rows[n++] = FXR_REVERB_MIX;
    return n;
}

/* Open the FX page with the cursor on one section's first row. */
static void fx_open_section(App *a, int target)
{
    int rows[24];
    int n = fx_visible_rows(&a->eng, rows);
    a->fx_sel = 0;
    for (int i = 0; i < n; i++) {
        if (rows[i] == target) {
            a->fx_sel = i;
            break;
        }
    }
    a->mode = MODE_FX;
}

static int fx_row_is_toggle(int row)
{
    return row == FXR_MASTER || row == FXR_DRIVE_ON || row == FXR_MOD_ON ||
           row == FXR_DELAY_ON || row == FXR_DELAY_SYNC ||
           row == FXR_REVERB_ON;
}

static int fx_row_stage_on(const Engine *e, int row)
{
    if (row == FXR_MASTER) return 1;
    if (row <= FXR_COMP_MAKEUP) return e->fx.drive_on;
    if (row <= FXR_MOD_MIX) return e->fx.mod_on;
    if (row <= FXR_DELAY_MIX) return e->fx.delay_on;
    return e->fx.reverb_on;
}

static const char *fx_row_label(const Engine *e, int row)
{
    switch (row) {
    case FXR_MASTER:        return "FX MASTER";
    case FXR_DRIVE_ON:      return "DRIVE";
    case FXR_DRIVE_TYPE:    return "  TYPE";
    case FXR_CRUSH_BITS:    return "  BITS";
    case FXR_CRUSH_DOWN:    return "  DOWN";
    case FXR_OD_AMOUNT:     return "  DRIVE";
    case FXR_OD_MIX:        return "  MIX";
    case FXR_COMP_THRESH:   return "  THRESH";
    case FXR_COMP_RATIO:    return "  RATIO";
    case FXR_COMP_MAKEUP:   return "  MAKEUP";
    case FXR_MOD_ON:        return "MODULATION";
    case FXR_MOD_TYPE:      return "  TYPE";
    case FXR_MOD_RATE:      return "  RATE";
    case FXR_MOD_DEPTH:     return "  DEPTH";
    case FXR_MOD_FB:        return "  FEEDBACK";
    case FXR_MOD_MIX:       return "  MIX";
    case FXR_DELAY_ON:      return "DELAY";
    case FXR_DELAY_SYNC:    return "  SYNC";
    case FXR_DELAY_TIME:    return e->fx.delay_sync ? "  DIV" : "  TIME";
    case FXR_DELAY_FB:      return "  FEEDBACK";
    case FXR_DELAY_MIX:     return "  MIX";
    case FXR_REVERB_ON:     return "REVERB";
    case FXR_REVERB_ROOM:   return "  ROOM";
    case FXR_REVERB_DAMP:   return "  DAMP";
    case FXR_REVERB_MIX:    return "  MIX";
    default:                return "";
    }
}

static void fx_row_text(const Engine *e, int row, char *buf, size_t cap)
{
    switch (row) {
    case FXR_MASTER:        snprintf(buf, cap, "%s", e->fx.on ? "ON" : "BYPASS"); break;
    case FXR_DRIVE_ON:      snprintf(buf, cap, "%s", e->fx.drive_on ? "ON" : "OFF"); break;
    case FXR_DRIVE_TYPE:    snprintf(buf, cap, "%s",
                                     DRIVE_NAMES[fx_clampi(e->fx.drive_type, 0, FX_DRIVE_COUNT - 1)]); break;
    case FXR_CRUSH_BITS:    snprintf(buf, cap, "%d BIT", e->fx.crush_bits); break;
    case FXR_CRUSH_DOWN:    snprintf(buf, cap, "x%d", e->fx.crush_down); break;
    case FXR_OD_AMOUNT:     snprintf(buf, cap, "%d%%", e->fx.drive_amount); break;
    case FXR_OD_MIX:        snprintf(buf, cap, "%d%%", e->fx.drive_mix); break;
    case FXR_COMP_THRESH:   snprintf(buf, cap, "%d%%", e->fx.comp_threshold); break;
    case FXR_COMP_RATIO:    snprintf(buf, cap, "%d:1", e->fx.comp_ratio); break;
    case FXR_COMP_MAKEUP:   snprintf(buf, cap, "%d%%", e->fx.comp_makeup); break;
    case FXR_MOD_ON:        snprintf(buf, cap, "%s", e->fx.mod_on ? "ON" : "OFF"); break;
    case FXR_MOD_TYPE:      snprintf(buf, cap, "%s",
                                     MOD_NAMES[fx_clampi(e->fx.mod_type, 0, FX_MOD_COUNT - 1)]); break;
    case FXR_MOD_RATE:      snprintf(buf, cap, "%.2f HZ", e->fx.mod_rate_x100 / 100.0); break;
    case FXR_MOD_DEPTH:     snprintf(buf, cap, "%d%%", e->fx.mod_depth); break;
    case FXR_MOD_FB:        snprintf(buf, cap, "%d%%", e->fx.mod_fb); break;
    case FXR_MOD_MIX:       snprintf(buf, cap, "%d%%", e->fx.mod_mix); break;
    case FXR_DELAY_ON:      snprintf(buf, cap, "%s", e->fx.delay_on ? "ON" : "OFF"); break;
    case FXR_DELAY_SYNC:    snprintf(buf, cap, "%s", e->fx.delay_sync ? "ON" : "OFF"); break;
    case FXR_DELAY_TIME:
        if (e->fx.delay_sync)
            snprintf(buf, cap, "%s", FX_DIV_NAMES[fx_clampi(e->fx.delay_div, 0, FX_DIV_COUNT - 1)]);
        else
            snprintf(buf, cap, "%d MS", e->fx.delay_ms);
        break;
    case FXR_DELAY_FB:      snprintf(buf, cap, "%d%%", e->fx.delay_fb); break;
    case FXR_DELAY_MIX:     snprintf(buf, cap, "%d%%", e->fx.delay_mix); break;
    case FXR_REVERB_ON:     snprintf(buf, cap, "%s", e->fx.reverb_on ? "ON" : "OFF"); break;
    case FXR_REVERB_ROOM:   snprintf(buf, cap, "%d%%", e->fx.reverb_room); break;
    case FXR_REVERB_DAMP:   snprintf(buf, cap, "%d%%", e->fx.reverb_damp); break;
    case FXR_REVERB_MIX:    snprintf(buf, cap, "%d%%", e->fx.reverb_mix); break;
    default:                buf[0] = 0; break;
    }
}

/* Left/right adjust one row. Percentages move in 5s, delay time in 50 ms. */
static void fx_row_adjust(App *a, int row, int dir)
{
    Engine *e = &a->eng;
    switch (row) {
    case FXR_MASTER:        e->fx.on = dir > 0; break;
    case FXR_DRIVE_ON:      e->fx.drive_on = dir > 0; break;
    case FXR_DRIVE_TYPE:
        e->fx.drive_type = (e->fx.drive_type + dir + FX_DRIVE_COUNT) % FX_DRIVE_COUNT;
        break;
    case FXR_CRUSH_BITS:
        e->fx.crush_bits = fx_clampi(e->fx.crush_bits + dir, 4, 16); break;
    case FXR_CRUSH_DOWN:
        e->fx.crush_down = fx_clampi(e->fx.crush_down + dir, 1, 32); break;
    case FXR_OD_AMOUNT:
        e->fx.drive_amount = fx_clampi(e->fx.drive_amount + dir * 5, 0, 100); break;
    case FXR_OD_MIX:
        e->fx.drive_mix = fx_clampi(e->fx.drive_mix + dir * 5, 0, 100); break;
    case FXR_COMP_THRESH:
        e->fx.comp_threshold = fx_clampi(e->fx.comp_threshold + dir * 5, 0, 100); break;
    case FXR_COMP_RATIO:
        e->fx.comp_ratio = fx_clampi(e->fx.comp_ratio + dir, 1, 20); break;
    case FXR_COMP_MAKEUP:
        e->fx.comp_makeup = fx_clampi(e->fx.comp_makeup + dir * 5, 0, 100); break;
    case FXR_MOD_ON:        e->fx.mod_on = dir > 0; break;
    case FXR_MOD_TYPE:
        e->fx.mod_type = (e->fx.mod_type + dir + FX_MOD_COUNT) % FX_MOD_COUNT;
        break;
    case FXR_MOD_RATE:
        e->fx.mod_rate_x100 = fx_clampi(e->fx.mod_rate_x100 + dir * 5, 5, 500); break;
    case FXR_MOD_DEPTH:
        e->fx.mod_depth = fx_clampi(e->fx.mod_depth + dir * 5, 0, 100); break;
    case FXR_MOD_FB:
        e->fx.mod_fb = fx_clampi(e->fx.mod_fb + dir * 5, 0, 90); break;
    case FXR_MOD_MIX:
        e->fx.mod_mix = fx_clampi(e->fx.mod_mix + dir * 5, 0, 100); break;
    case FXR_DELAY_ON:      e->fx.delay_on = dir > 0; break;
    case FXR_DELAY_SYNC:    e->fx.delay_sync = dir > 0; break;
    case FXR_DELAY_TIME:
        if (e->fx.delay_sync)
            e->fx.delay_div = (e->fx.delay_div + dir + FX_DIV_COUNT) % FX_DIV_COUNT;
        else
            e->fx.delay_ms = fx_clampi(e->fx.delay_ms + dir * 50, 20, 4000);
        break;
    case FXR_DELAY_FB:
        e->fx.delay_fb = fx_clampi(e->fx.delay_fb + dir * 5, 0, 90); break;
    case FXR_DELAY_MIX:
        e->fx.delay_mix = fx_clampi(e->fx.delay_mix + dir * 5, 0, 100); break;
    case FXR_REVERB_ON:     e->fx.reverb_on = dir > 0; break;
    case FXR_REVERB_ROOM:
        e->fx.reverb_room = fx_clampi(e->fx.reverb_room + dir * 5, 0, 100); break;
    case FXR_REVERB_DAMP:
        e->fx.reverb_damp = fx_clampi(e->fx.reverb_damp + dir * 5, 0, 100); break;
    case FXR_REVERB_MIX:
        e->fx.reverb_mix = fx_clampi(e->fx.reverb_mix + dir * 5, 0, 100); break;
    default: return;
    }
    a->dirty = 1;
}

static void fx_row_toggle(App *a, int row)
{
    Engine *e = &a->eng;
    switch (row) {
    case FXR_MASTER:    e->fx.on ^= 1; break;
    case FXR_DRIVE_ON:  e->fx.drive_on ^= 1; break;
    case FXR_MOD_ON:    e->fx.mod_on ^= 1; break;
    case FXR_DELAY_ON:  e->fx.delay_on ^= 1; break;
    case FXR_DELAY_SYNC:e->fx.delay_sync ^= 1; break;
    case FXR_REVERB_ON: e->fx.reverb_on ^= 1; break;
    default: return;
    }
    a->dirty = 1;
}

static void draw_fx_page(App *a)
{
    Canvas *c = &a->cv;
    Engine *e = &a->eng;
    int px = 44, py = 14, pw = 552, ph = 448;
    cv_rect(c, px, py, pw, ph, C_PANEL);
    cv_border(c, px, py, pw, ph, 2, C_TEXT);
    cv_text(c, px + 14, py + 10, "PATTERN EFFECTS", 1, C_TEXT);
    char head[80];
    snprintf(head, sizeof head, "P%03d  DRIVE > MOD > DELAY > REVERB", a->lib.active_slot);
    cv_text(c, px + 14, py + 26, head, 1, C_TEXT_DIM);

    int rows[24];
    int n = fx_visible_rows(e, rows);
    if (a->fx_sel >= n) a->fx_sel = n - 1;
    if (a->fx_sel < 0) a->fx_sel = 0;

    int y0 = py + 44, rh = 18;
    char buf[40];
    for (int i = 0; i < n; i++) {
        int row = rows[i];
        int y = y0 + i * rh;
        int sel = (i == a->fx_sel);
        int stage_on = fx_row_stage_on(e, row);
        int toggle = fx_row_is_toggle(row);
        if (sel)
            cv_rect(c, px + 8, y - 3, pw - 16, rh - 2, cv_dim(C_TEXT, 0.26f));

        Uint32 lc = sel ? C_CURSOR
                   : toggle ? C_TEXT
                   : (stage_on ? C_TEXT_DIM : cv_dim(C_TEXT_DIM, 0.55f));
        cv_text(c, px + 22, y, fx_row_label(e, row), 1, lc);

        fx_row_text(e, row, buf, sizeof buf);
        Uint32 vc = sel ? C_CURSOR
                   : toggle ? (e->fx.on || row == FXR_MASTER ? C_TEXT : C_TEXT_DIM)
                   : (stage_on ? C_TEXT : C_TEXT_DIM);
        cv_text(c, px + pw - 22 - cv_text_w(buf, 1), y, buf, 1, vc);
        if (sel)
            cv_border(c, px + 8, y - 3, pw - 16, rh - 2, 1, C_CURSOR);
    }

    cv_text(c, px + 14, py + ph - 18,
            "FX ARE SAVED WITH THIS PATTERN", 1, C_TEXT_DIM);
}

static void draw_rename(App *a)
{    Canvas *c = &a->cv;
    int mw = 480, mh = 126;
    int mx = (SCR_W - mw) / 2, my = (SCR_H - mh) / 2;
    cv_rect(c, mx, my, mw, mh, C_PANEL);
    cv_border(c, mx, my, mw, mh, 2, C_TEXT);

    char buf[64];
    snprintf(buf, sizeof buf, "RENAME SLOT P%03d", a->rename_slot);
    cv_text(c, mx + 14, my + 10, buf, 1, C_TEXT);

    int cx = mx + 40, cy = my + 34, cw = 24;
    for (int i = 0; i < PAT_NAME_LEN; i++) {
        int x = cx + i * cw;
        cv_rect(c, x, cy, cw - 2, 28, i == a->rename_pos ? cv_dim(C_TEXT, 0.30f) : 0x1c1c24);
        char ch[2] = { a->rename_buf[i] ? a->rename_buf[i] : ' ', 0 };
        cv_text(c, x + 7, cy + 10, ch, 1, i == a->rename_pos ? C_CURSOR : C_TEXT);
    }
    cv_border(c, cx + a->rename_pos * cw, cy, cw - 2, 28, 1, C_CURSOR);
    cv_text(c, mx + 14, my + 88,
            "UD:CHAR  LR:MOVE  A:NEXT  X:DEL  SELECT:SAVE  B:CANCEL", 1, C_TEXT_DIM);
}

static const char *SONG_ACT[SONG_ACT_N] = {
    "INSERT BAR", "DELETE BAR", "MOVE BAR UP", "MOVE BAR DOWN",
    "PLAY FROM HERE", "TOGGLE LOOP", "EXPORT WAV", "SAVE SONG",
    "CLEAR SONG", "CANCEL"
};

static void draw_song_list(App *a, int with_actions)
{
    Canvas *c = &a->cv;
    int px = 16, py = 26, pw = 608, ph = 430;
    cv_rect(c, px, py, pw, ph, C_PANEL);
    cv_border(c, px, py, pw, ph, 2, C_TEXT);
    cv_text(c, px + 12, py + 10, "SONG", 1, C_TEXT);

    char buf[80];
    int count = a->song.count;
    int page = count > 0 ? a->song_sel / SONG_ROWS : 0;
    int first = page * SONG_ROWS;
    int last = first + SONG_ROWS - 1;
    if (last >= count) last = count - 1;
    if (count > 0)
        snprintf(buf, sizeof buf, "%03d-%03d / %03d", first + 1, last + 1, count);
    else
        snprintf(buf, sizeof buf, "000-000 / 000");
    cv_text(c, px + pw - cv_text_w(buf, 1) - 12, py + 10, buf, 1, C_TEXT_DIM);

    if (count == 0) {
        cv_text(c, px + 24, py + 60, "EMPTY SONG", 2, C_TEXT_DIM);
        cv_text(c, px + 24, py + 90, "SELECT:ACTIONS -> INSERT BAR", 1, C_TEXT_DIM);
    } else {
        for (int i = 0; i < SONG_ROWS; i++) {
            int bar = first + i;
            if (bar >= count) break;
            int ry = PAT_LIST_Y + i * SONG_ROW_H;
            int sel = (bar == a->song_sel);
            int playing = (a->eng.song_playing && bar == a->eng.song_bar);
            int slot = a->song.slot[bar];
            int has = (slot >= 1 && pattern_slot_exists(&a->lib, slot));
            const char *nm = has ? pattern_name(&a->lib, slot) : "MISSING";

            if (sel)
                cv_rect(c, PAT_LIST_X - 8, ry - 4, PAT_LIST_W, 26, cv_dim(C_TEXT, 0.22f));
            if (playing)
                cv_rect(c, PAT_LIST_X - 8, ry - 4, 4, 26, C_LED);
            snprintf(buf, sizeof buf, "BAR %03d", bar + 1);
            cv_text(c, PAT_LIST_X, ry, buf, 1, C_TEXT);
            snprintf(buf, sizeof buf, "P%03d", slot);
            cv_text(c, PAT_LIST_X + 78, ry, buf, 1, has ? C_TEXT : C_TEXT_DIM);
            cv_text(c, PAT_LIST_X + 126, ry, nm, 1,
                    has ? (sel ? C_CURSOR : C_TEXT) : C_TEXT_DIM);
            if (playing)
                cv_text(c, PAT_LIST_X + PAT_LIST_W - 44, ry, "PLAY", 1, C_LED);
            if (sel)
                cv_border(c, PAT_LIST_X - 8, ry - 4, PAT_LIST_W, 26, 1, C_CURSOR);
        }
    }

    if (count > 0) {
        snprintf(buf, sizeof buf, "%d BARS   LOOP %s", count, a->song.loop ? "ON" : "OFF");
        cv_text(c, px + 12, py + 28, buf, 1, C_TEXT_DIM);
    }

    if (with_actions) {
        int mw = 300, mh = SONG_ACT_N * 18 + 30;
        int mx = (SCR_W - mw) / 2, my = (SCR_H - mh) / 2;
        cv_rect(c, mx, my, mw, mh, C_PANEL);
        cv_border(c, mx, my, mw, mh, 2, C_TEXT);
        if (count > 0)
            snprintf(buf, sizeof buf, "BAR %03d  P%03d", a->song_sel + 1, a->song.slot[a->song_sel]);
        else
            snprintf(buf, sizeof buf, "EMPTY SONG");
        cv_text(c, mx + 10, my + 8, buf, 1, C_TEXT);
        for (int i = 0; i < SONG_ACT_N; i++) {
            int iy = my + 26 + i * 18;
            if (i == a->song_act_sel)
                cv_rect(c, mx + 4, iy - 2, mw - 8, 15, cv_dim(C_TEXT, 0.30f));
            const char *label = SONG_ACT[i];
            char lbuf[32];
            if (i == 5) {
                snprintf(lbuf, sizeof lbuf, "LOOP: %s", a->song.loop ? "ON" : "OFF");
                label = lbuf;
            }
            cv_text(c, mx + 14, iy, label, 1,
                    i == a->song_act_sel ? C_CURSOR : C_TEXT_DIM);
        }
    }
}

static void draw_export_progress(App *a)
{
    Canvas *c = &a->cv;
    int mw = 460, mh = 140;
    int mx = (SCR_W - mw) / 2, my = (SCR_H - mh) / 2;
    cv_rect(c, mx, my, mw, mh, C_PANEL);
    cv_border(c, mx, my, mw, mh, 2, C_TEXT);
    cv_text(c, mx + 16, my + 12, "EXPORTING SONG", 1, C_TEXT);
    cv_text(c, mx + 16, my + 32, a->export_display, 1, C_TEXT_DIM);

    int bx = mx + 20, by = my + 64, bw = mw - 40, bh = 20;
    cv_rect(c, bx, by, bw, bh, 0x1c1c24);
    int fill = bw * a->export_progress / 1000;
    if (fill > 0) cv_rect(c, bx, by, fill, bh, C_LED);
    cv_border(c, bx, by, bw, bh, 2, C_TEXT_DIM);

    char buf[32];
    snprintf(buf, sizeof buf, "%d%%", a->export_progress / 10);
    cv_text(c, mx + (mw - cv_text_w(buf, 1)) / 2, my + 92, buf, 1, C_TEXT);
    cv_text(c, mx + 16, my + 116, "PLEASE WAIT", 1, C_TEXT_DIM);
}

/* Shared view context: the canvas, the engine and this machine's palette. */
static ViewCtx view_ctx(App *a)
{
    ViewCtx v;
    v.cv = &a->cv;
    v.eng = &a->eng;
    v.text = C_TEXT;
    v.dim = C_TEXT_DIM;
    v.cursor = C_CURSOR;
    v.led = C_LED;
    v.panel = C_PANEL;
    v.warn = C_WARN;
    v.track = a->cur_track;
    return v;
}

static void draw_export_confirm(App *a)
{
    ViewCtx v = view_ctx(a);
    ExportView ex;
    ex.filename = a->export_display;
    ex.bars = a->song.count;
    ex.muted = engine_muted_count(&a->eng);
    ex.include_muted = a->export_include_muted;
    rg_draw_export_confirm(&v, &ex);
}

static void draw_ui(App *a)
{
    Canvas *c = &a->cv;
    Engine *e = &a->eng;
    cv_fill(c, C_BG);

    /* header */
    cv_text(c, 10, 8, machine_name(), 2, C_TEXT);
    char tbuf[40];
    const char *st = e->playing ? "PLAYING" : "STOPPED";
    cv_text(c, SCR_W - cv_text_w(st, 1) - 10, 10, st, 1, e->playing ? C_LED : C_TEXT_DIM);

    int header_bpm = e->bpm_x100;
    int header_swing = e->swing_pct;
    int header_len = engine_length_clamp(e->length);
    const PatternSnapshot *hsp = NULL;
    const SongSet *hset = (const SongSet *)e->song_set;
    if (e->song_playing && hset &&
        e->song_bar >= 0 && e->song_bar < hset->count)
        hsp = &hset->pat[e->song_bar];
    if (hsp) {
        header_bpm = hsp->bpm_x100;
        header_swing = hsp->swing_pct;
        header_len = engine_length_clamp(hsp->length);
    }

    if (e->ext_clock) {
        /* MIDI mode: the master drives the tempo, so ours stays hidden */
        cv_text(c, SCR_W - 230, 10, "MIDI", 1, C_LED);
    } else {
        cv_text(c, SCR_W - 230, 10, "TEMPO", 1, C_TEXT_DIM);
        snprintf(tbuf, sizeof tbuf, "%6.2f", header_bpm / 100.0);
        cv_text(c, SCR_W - 170, 10, tbuf, 1, C_TEXT);
        if (a->midiout && a->usb.out.armed)
            cv_text(c, SCR_W - 112, 10, "MST", 1, C_LED);
    }
    if (header_swing > 0)
        snprintf(tbuf, sizeof tbuf, "LEN %02d  SW %d%%", header_len, header_swing);
    else
        snprintf(tbuf, sizeof tbuf, "LEN %02d", header_len);
    cv_text(c, 288, 10, tbuf, 1, C_TEXT_DIM);

    /* active pattern slot + name, or the song bar in song mode */
    if (a->mode == MODE_SONG || a->mode == MODE_SONG_ACT ||
        a->mode == MODE_EXPORT_CONFIRM || a->mode == MODE_EXPORT) {
        if (a->song.count > 0) {
            int bar = (e->song_playing && e->playing && e->song_bar >= 0 &&
                       e->song_bar < a->song.count)
                          ? e->song_bar : a->song_sel;
            snprintf(tbuf, sizeof tbuf, "SONG %03d/%03d", bar + 1, a->song.count);
        } else {
            snprintf(tbuf, sizeof tbuf, "SONG 000/000");
        }
        cv_text(c, 112, 10, tbuf, 1,
                (e->song_playing && e->playing) ? C_LED : C_TEXT);
    } else {
        snprintf(tbuf, sizeof tbuf, "P%03d", a->lib.active_slot);
        cv_text(c, 112, 10, tbuf, 1, C_TEXT);
        cv_text(c, 148, 10, pattern_name(&a->lib, a->lib.active_slot), 1, C_TEXT_DIM);
    }

    /* step LED + beat numbers */
    int led = e->play_step;
    int pat_len = engine_length_clamp(e->length);
    for (int s = 0; s < N_STEPS; s++) {
        int x = GRID_X0 + s * COL_PITCH;
        int in = (s < pat_len);
        if (in && s % 4 == 0) {
            char d[2] = { (char)('1' + s / 4), 0 };
            cv_text(c, x + CELL_W - 8, 40, d, 1, C_TEXT_DIM);
        }
        Uint32 col = !in ? 0x222228
                    : (s == led) ? C_LED
                    : ((s % 4 == 0) ? cv_dim(C_LED, 0.35f) : 0x33333b);
        cv_rect(c, x, 50, CELL_W, 4, col);
    }

    /* grid background bands */
    for (int t = 0; t < N_TRACKS; t++) {
        int y = GRID_Y0 + t * ROW_PITCH;
        int sel = (a->mode == MODE_EDIT && a->cur_track == t);
        Uint32 bg = e->mute[t] ? (sel ? 0x3a2226 : 0x281518)
                               : (sel ? C_PANEL : 0x1c1c24);
        cv_rect(c, 0, y - 3, GRID_X0 - 6, CELL_H + 6, bg);
    }

    /* track labels */
    for (int t = 0; t < N_TRACKS; t++) {
        int y = GRID_Y0 + t * ROW_PITCH + (CELL_H - 8) / 2;
        int on_row = (a->mode == MODE_EDIT || a->mode == MODE_SAMPLE ||
                      a->mode == MODE_RCH) && a->cur_track == t;
        int muted = e->mute[t];
        cv_rect(c, 8, GRID_Y0 + t * ROW_PITCH, 4, CELL_H,
                muted ? cv_dim(TRACKS[t].color, 0.30f) : TRACKS[t].color);
        cv_text(c, 22, y, TRACKS[t].label, 1,
                muted ? cv_dim(TRACKS[t].color, 0.40f)
                      : (on_row ? TRACKS[t].color : C_TEXT_DIM));
        if (e->pitch[t] != 0) {
            char pt[8];
            snprintf(pt, sizeof pt, "%+d", pitch_clamp(e->pitch[t]));
            cv_text(c, 40, y, pt, 1, muted ? cv_dim(C_LED, 0.45f) : C_LED);
        }
        if (e->sample_missing[t])
            cv_text(c, 66, y, "!", 1, C_WARN);
        else if (muted)
            cv_text(c, 66, y, "M", 1, C_LED);
    }

    /* cells (edit) / ratchet editor (rch) */
    static const char RCH_CH[RCH_COUNT] = { ' ', '2', '3', '4', 'F' };
    if (a->mode == MODE_RCH) {
        for (int t = 0; t < N_TRACKS; t++) {
            Uint32 col = TRACKS[t].color;
            for (int s = 0; s < N_STEPS; s++) {
                int x = GRID_X0 + s * COL_PITCH;
                int y = GRID_Y0 + t * ROW_PITCH;
                int in = (s < pat_len);
                unsigned char lv = e->lvl[t][s];
                unsigned char r = e->rch[t][s];
                Uint32 fill = !in ? 0x111111
                            : !lv ? 0x242424
                                  : (r ? cv_dim(col, 0.45f) : cv_dim(col, 0.75f));
                cv_rect(c, x, y, CELL_W, CELL_H, fill);
                if (r) {
                    char dch[2] = { RCH_CH[r], 0 };
                    cv_text(c, x + (CELL_W - 8) / 2, y + (CELL_H - 8) / 2, dch, 1,
                            !in ? cv_dim(C_TEXT_DIM, 0.55f) : (lv ? C_TEXT : C_TEXT_DIM));
                }
                if (in && s == led && e->playing)
                    cv_border(c, x, y, CELL_W, CELL_H, 2, C_LED);
            }
        }
    } else {
        for (int t = 0; t < N_TRACKS; t++) {
            Uint32 col = TRACKS[t].color;
            for (int s = 0; s < N_STEPS; s++) {
                int x = GRID_X0 + s * COL_PITCH;
                int y = GRID_Y0 + t * ROW_PITCH;
                int in = (s < pat_len);
                unsigned char lv = e->lvl[t][s];
                unsigned char r = e->rch[t][s];
                Uint32 fill = !in ? 0x111111
                            : lv == LVL_OFF ? 0x242424
                            : lv == LVL_GHOST ? cv_dim(col, 0.10f)
                            : lv == LVL_WEAK ? cv_dim(col, 0.32f)
                            : lv == LVL_ON  ? cv_dim(col, 0.80f)
                                            : C_LED;
                cv_rect(c, x, y, CELL_W, CELL_H, fill);
                if (in && lv == LVL_ACC)
                    cv_border(c, x + 5, y + 5, CELL_W - 10, CELL_H - 10, 2, C_ACCENT);
                if (in && lv > LVL_OFF && r > RCH_OFF) {
                    char dch[2] = { RCH_CH[r], 0 };
                    cv_text(c, x + (CELL_W - 8) / 2, y + CELL_H - 10, dch, 1,
                            lv == LVL_ACC ? 0x000000u : C_TEXT);
                }
                if (in && s == led && e->playing)
                    cv_border(c, x, y, CELL_W, CELL_H, 2, C_LED);
            }
        }
    }

    /* end-of-pattern marker: steps past the pattern length stay visible but
     * dimmed, so shortening a pattern never destroys hidden notes */
    if (pat_len < N_STEPS) {
        int gx = GRID_X0 + pat_len * COL_PITCH - 3;
        int gy = GRID_Y0 + (N_TRACKS - 1) * ROW_PITCH + CELL_H;
        cv_rect(c, gx, 50, 2, gy - 50, C_TEXT_DIM);
    }

    /* cursor */
    if ((a->mode == MODE_EDIT || a->mode == MODE_RCH) && a->cur_step < pat_len) {
        int x = GRID_X0 + a->cur_step * COL_PITCH;
        int y = GRID_Y0 + a->cur_track * ROW_PITCH;
        cv_border(c, x - 2, y - 2, CELL_W + 4, CELL_H + 4, 2, C_CURSOR);
    }

    /* pattern browser overlays (M7) */
    if (a->mode == MODE_PATTERN) {
        draw_pattern_list(a, 0);
    } else if (a->mode == MODE_PAT_ACT) {
        draw_pattern_list(a, 1);
    } else if (a->mode == MODE_RENAME) {
        draw_pattern_list(a, 0);
        draw_rename(a);
    } else if (a->mode == MODE_SONG) {
        draw_song_list(a, 0);
    } else if (a->mode == MODE_SONG_ACT) {
        draw_song_list(a, 1);
    } else if (a->mode == MODE_FX) {
        draw_fx_page(a);
    } else if (a->mode == MODE_SAMPLE) {
        draw_sample_browser(a);
    } else if (a->mode == MODE_VOL) {
        step_ui_draw(&a->step_ui, &a->eng, &a->cv,
                     C_PANEL, C_TEXT, C_TEXT_DIM, C_CURSOR);
    } else if (a->mode == MODE_EXPORT) {
        draw_export_progress(a);
    } else if (a->mode == MODE_EXPORT_CONFIRM) {
        draw_export_confirm(a);
    }

    /* status / menu / hints */
    Uint32 now = SDL_GetTicks();
    if (a->msg[0] && (int)(now - a->msg_until) < 0)
        cv_text(c, 10, SCR_H - 14, a->msg, 1, C_TEXT);
    else if (a->mode == MODE_SAMPLE)
        cv_text(c, 10, SCR_H - 14, "A:SELECT/ENTER  X:HEAR  DPAD:SCROLL  LR:PAGE  B:BACK", 1, C_TEXT_DIM);
    else if (a->mode == MODE_RCH)
        cv_text(c, 10, SCR_H - 14, "A:ROLL 2/3/4/F  X:HEAR  B:CLEAR ROLL  SELECT:BACK", 1, C_TEXT_DIM);
    else if (a->mode == MODE_PATTERN) {
        if (a->pat_pick_target > 0)
            cv_text(c, 10, SCR_H - 14, "A:PICK  B:CANCEL  DPAD-LR:PAGE", 1, C_TEXT_DIM);
        else
            cv_text(c, 10, SCR_H - 14, "A:LOAD  SELECT:ACTIONS  DPAD-LR:PAGE  B:BACK  START:PLAY", 1, C_TEXT_DIM);
    }
    else if (a->mode == MODE_PAT_ACT)
        cv_text(c, 10, SCR_H - 14, "UD:ACTION  LR:SLOT  A:SELECT  B:CANCEL", 1, C_TEXT_DIM);
    else if (a->mode == MODE_RENAME)
        cv_text(c, 10, SCR_H - 14, "UD:CHAR  LR:MOVE  A:NEXT  X:DEL  SELECT:SAVE  B:CANCEL", 1, C_TEXT_DIM);
    else if (a->mode == MODE_SONG) {
        if (a->song.count == 0)
            cv_text(c, 10, SCR_H - 14, "A:ADD BAR  SELECT:ACTIONS  B:BACK  START:PLAY", 1, C_TEXT_DIM);
        else
            cv_text(c, 10, SCR_H - 14, "A:PICK  SELECT:ACTIONS  DPAD-LR:PAGE  X:JUMP  B:BACK  START:PLAY", 1, C_TEXT_DIM);
    }
    else if (a->mode == MODE_SONG_ACT)
        cv_text(c, 10, SCR_H - 14, "UD:ACTION  LR:BAR  A:SELECT  B:CANCEL", 1, C_TEXT_DIM);
    else if (a->mode == MODE_FX)
        cv_text(c, 10, SCR_H - 14, "UD:SELECT  LR:ADJUST  A:TOGGLE  B:BACK", 1, C_TEXT_DIM);
    else if (a->mode == MODE_EXPORT)
        cv_text(c, 10, SCR_H - 14, "EXPORTING WAV - PLEASE WAIT", 1, C_TEXT_DIM);
    else if (a->mode == MODE_EXPORT_CONFIRM)
        cv_text(c, 10, SCR_H - 14, "A:EXPORT  B:CANCEL  Y:MUTES", 1, C_TEXT_DIM);
    else
        cv_text(c, 10, SCR_H - 14, "A:STEP  B:CLEAR  X:HEAR  Y:MUTE  START:PLAY  SELECT:MENU  HOLD A SHOULDER", 1, C_TEXT_DIM);

    if (a->mode == MODE_MENU) {
        const char *items[MENU_N] = {
            "EDIT TEMPO", "EDIT SWING", "PATTERN LENGTH", "RATCHET NOTES",
            "SAMPLE BROWSER", "SAVE PATTERN", "PATTERN LIBRARY", "SONG MODE",
            "EFFECTS", "CLEAR ALL", "MIDI OUT: OFF", "QUIT"
        };
        char miout[24];
        snprintf(miout, sizeof miout, "MIDI OUT: %s",
                 a->midiout ? "MASTER" : "OFF");
        items[MENU_N - 2] = miout;
        int n = MENU_N;
        int mw = 240, mh = 16 * n + 34;
        int mx = (SCR_W - mw) / 2, my = (SCR_H - mh) / 2;
        cv_rect(c, mx, my, mw, mh, C_PANEL);
        cv_border(c, mx, my, mw, mh, 2, C_TEXT);
        cv_text(c, mx + 8, my + 8, "MENU", 1, C_TEXT);
        for (int i = 0; i < n; i++) {
            int iy = my + 30 + i * 16;
            if (i == a->menu_sel)
                cv_rect(c, mx + 4, iy - 2, mw - 8, 14, cv_dim(C_TEXT, 0.30f));
            cv_text(c, mx + 12, iy, items[i], 1, i == a->menu_sel ? C_CURSOR : C_TEXT_DIM);
        }
    } else if (a->mode == MODE_TEMPO) {
        int mw = 300, mh = 80;
        int mx = (SCR_W - mw) / 2, my = (SCR_H - mh) / 2;
        cv_rect(c, mx, my, mw, mh, C_PANEL);
        cv_border(c, mx, my, mw, mh, 2, C_TEXT);
        cv_text(c, mx + 12, my + 10, "TEMPO", 1, C_TEXT);
        snprintf(tbuf, sizeof tbuf, "%.2f BPM", e->bpm_x100 / 100.0);
        cv_text(c, mx + 12, my + 34, tbuf, 2, C_TEXT);
        cv_text(c, mx + 12, my + 62, "UD:+-0.5  LR:+-0.01  XY:+-5  A/B:OK", 1, C_TEXT_DIM);
    } else if (a->mode == MODE_SWING) {
        int mw = 300, mh = 80;
        int mx = (SCR_W - mw) / 2, my = (SCR_H - mh) / 2;
        cv_rect(c, mx, my, mw, mh, C_PANEL);
        cv_border(c, mx, my, mw, mh, 2, C_TEXT);
        cv_text(c, mx + 12, my + 10, "SWING / SHUFFLE", 1, C_TEXT);
        snprintf(tbuf, sizeof tbuf, "%d%%", e->swing_pct);
        cv_text(c, mx + 12, my + 34, tbuf, 2, C_TEXT);
        cv_text(c, mx + 12, my + 62, "UD:+-1  LR:+-5  A/B:OK", 1, C_TEXT_DIM);
    } else if (a->mode == MODE_LENGTH) {
        int mw = 300, mh = 80;
        int mx = (SCR_W - mw) / 2, my = (SCR_H - mh) / 2;
        cv_rect(c, mx, my, mw, mh, C_PANEL);
        cv_border(c, mx, my, mw, mh, 2, C_TEXT);
        cv_text(c, mx + 12, my + 10, "PATTERN LENGTH", 1, C_TEXT);
        snprintf(tbuf, sizeof tbuf, "%d STEPS", engine_length_clamp(e->length));
        cv_text(c, mx + 12, my + 34, tbuf, 2, C_TEXT);
        cv_text(c, mx + 12, my + 62, "UD:+-1  LR:+-4  A/B:OK", 1, C_TEXT_DIM);
    } else if (a->mode == MODE_PITCH) {
        ViewCtx v = view_ctx(a);
        rg_draw_pitch_page(&v);
    } else if (a->mode == MODE_SLICE) {
        ViewCtx v = view_ctx(a);
        rg_draw_slice_page(&v, &a->slice, &a->wave);
    }

    draw_shortcut_overlay(a);
}

/* ---------------------------------------------------------------- render */

static int render_init(App *a)
{
    Uint32 flags = SDL_WINDOW_SHOWN;
    if (getenv("RG808_FULLSCREEN")) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    a->win = SDL_CreateWindow(machine_window_title(), 0, 0, SCR_W, SCR_H, flags);
    if (!a->win) { SDL_Log("window: %s", SDL_GetError()); return -1; }
    a->ren = SDL_CreateRenderer(a->win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!a->ren) a->ren = SDL_CreateRenderer(a->win, -1, SDL_RENDERER_SOFTWARE);
    if (!a->ren) { SDL_Log("renderer: %s", SDL_GetError()); return -1; }
    a->pixels = SDL_malloc((size_t)SCR_W * SCR_H * 4);
    a->tex = SDL_CreateTexture(a->ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, SCR_W, SCR_H);
    if (!a->tex) { SDL_Log("texture: %s", SDL_GetError()); return -1; }
    a->cv.px = a->pixels; a->cv.w = SCR_W; a->cv.h = SCR_H; a->cv.pitch = SCR_W;
    return 0;
}

static void present(App *a)
{
    SDL_UpdateTexture(a->tex, NULL, a->pixels, SCR_W * 4);
    SDL_RenderClear(a->ren);
    SDL_RenderCopy(a->ren, a->tex, NULL, NULL);
    SDL_RenderPresent(a->ren);
}

/* -------------------------------------------------------------- song mode */

static void stop_playback(App *a)
{
    if (a->eng.song_playing) engine_song_stop(&a->eng);
    a->eng.playing = 0;
    if (a->edit_fx_valid) {
        fx_apply(&a->eng, &a->edit_fx);
        a->edit_fx_valid = 0;
    }
}

/* Wait for one audio callback after killing voices so a sample bank can be
 * freed without the audio thread still pointing into it. */
static void sampler_wait_callback(App *a)
{
    if (!a->dev) return;
    unsigned int before = a->eng.mix_count;
    Uint32 deadline = SDL_GetTicks() + 100;
    while (a->eng.mix_count == before && (int)(SDL_GetTicks() - deadline) < 0)
        SDL_Delay(1);
}

static void sampler_live_reload(App *a)
{
    stop_playback(a);
    engine_kill_all_voices(&a->eng);
    sampler_wait_callback(a);

    samplebank_clear(&a->live_bank);
    pitch_cache_clear(&a->live_pitch);
    for (int t = 0; t < N_TRACKS; t++) {
        Engine *e = &a->eng;
        e->sample_data[t] = NULL;
        e->sample_len[t] = 0;
        e->sample_missing[t] = 0;
        if (!e->sample_path[t][0]) continue;

        int idx = samplebank_load(&a->live_bank, a->assets_root, e->sample_path[t]);
        if (idx < 0) {
            e->sample_missing[t] = 1;
            continue;
        }
        int len = 0;
        const float *data = samplebank_data(&a->live_bank, idx, &len);
        sampler_apply_pitch(a, t, data, len);
    }
    if (a->live_pitch.overflow) set_msg(a, "PITCH CACHE FULL - UNPITCHED");
}

static void sampler_preview_path(App *a, const char *rel)
{
    int idx = samplebank_load(&a->preview_bank, a->assets_root, rel);
    if (idx < 0) { set_msg(a, "SAMPLE LOAD FAILED"); return; }
    int len = 0;
    const float *data = samplebank_data(&a->preview_bank, idx, &len);
    engine_preview_data(&a->eng, a->cur_track, data, len, RCH_OFF, LVL_ACC);
}

static void sample_browser_refresh(App *a)
{
    a->sample_count = sampler_list_dir(a->assets_root, a->sample_dir,
                                       a->sample_list, SAMPLE_LIST_MAX);
    if (a->sample_count < 0) a->sample_count = 0;
    if (a->sample_sel >= a->sample_count) a->sample_sel = a->sample_count - 1;
    if (a->sample_sel < 0) a->sample_sel = 0;
}

static void sample_browser_open(App *a)
{
    sample_browser_refresh(a);
    a->sample_sel = 0;

    /* Select the current track's sample if it is visible in this directory. */
    const char *path = a->eng.sample_path[a->cur_track];
    size_t dlen = strlen(a->sample_dir);
    const char *name = path;
    if (dlen && !strncmp(path, a->sample_dir, dlen) && path[dlen] == '/')
        name = path + dlen + 1;
    if (strchr(name, '/') == NULL) {
        for (int i = 0; i < a->sample_count; i++)
            if (!a->sample_list[i].is_dir && !strcmp(a->sample_list[i].name, name)) {
                a->sample_sel = i;
                break;
            }
    }
    a->mode = MODE_SAMPLE;
}

static void sample_browser_preview(App *a)
{
    if (a->sample_count <= 0) return;
    SampleDirEntry *e = &a->sample_list[a->sample_sel];
    if (e->is_dir) return;
    char rel[SAMPLE_PATH_MAX];
    if (sampler_path_join(a->sample_dir, e->name, rel, sizeof rel) == 0)
        sampler_preview_path(a, rel);
}

static void sampler_lower(char *dst, size_t cap, const char *src)
{
    size_t n = 0;
    for (; src && *src && n + 1 < cap; src++) {
        char c = *src;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        dst[n++] = c;
    }
    dst[n] = 0;
}

/* First-run convenience: try to map the TR-909 folder to the 11 slots by
 * instrument name. Anything not matched is left empty or filled in sorted
 * order, and the user can always browse manually. */
static void sampler_default_assign(App *a)
{
    static char paths[SAMPLE_BANK_MAX][SAMPLE_PATH_MAX];
    int count = 0;
    sampler_collect_wavs(a->assets_root, "909", paths, SAMPLE_BANK_MAX, &count);
    if (count <= 0)
        sampler_collect_wavs(a->assets_root, "TR-909", paths, SAMPLE_BANK_MAX, &count);
    if (count <= 0) return;

    static const char *keys[N_TRACKS][5] = {
        { "kick", "bassdrum", "bass drum", "bd", NULL },
        { "snare", "sd", NULL, NULL, NULL },
        { "tom low", "lowtom", "low tom", "lt", NULL },
        { "tom mid", "midtom", "mid tom", "mt", NULL },
        { "tom hi", "hightom", "high tom", "ht", NULL },
        { "hat c", "closed", "ch", NULL, NULL },
        { "hat o", "open", "oh", NULL, NULL },
        { "crash", "cr", NULL, NULL, NULL },
        { "ride", "rd", NULL, NULL, NULL },
        { "clap", "cp", NULL, NULL, NULL },
        { "rim", "rs", NULL, NULL, NULL },
    };

    char lower[SAMPLE_BANK_MAX][SAMPLE_PATH_MAX];
    int used[SAMPLE_BANK_MAX] = { 0 };
    for (int i = 0; i < count; i++) sampler_lower(lower[i], sizeof lower[i], paths[i]);

    for (int t = 0; t < N_TRACKS; t++) {
        for (int k = 0; k < 5 && keys[t][k]; k++) {
            for (int i = 0; i < count; i++) {
                if (used[i] || !strstr(lower[i], keys[t][k])) continue;
                snprintf(a->eng.sample_path[t], sizeof a->eng.sample_path[t],
                         "%s", paths[i]);
                used[i] = 1;
                k = 5;
                break;
            }
        }
    }

    int next = 0;
    for (int t = 0; t < N_TRACKS; t++) {
        if (a->eng.sample_path[t][0]) continue;
        while (next < count && used[next]) next++;
        if (next >= count) break;
        snprintf(a->eng.sample_path[t], sizeof a->eng.sample_path[t],
                 "%s", paths[next]);
        used[next] = 1;
    }
}

static void sample_browser_enter(App *a)
{
    if (a->sample_count <= 0) return;
    SampleDirEntry *e = &a->sample_list[a->sample_sel];

    if (!strcmp(e->name, "..")) {
        char parent[SAMPLE_PATH_MAX];
        sampler_parent_dir(a->sample_dir, parent, sizeof parent);
        snprintf(a->sample_dir, sizeof a->sample_dir, "%s", parent);
        sample_browser_refresh(a);
        a->sample_sel = 0;
        return;
    }

    char rel[SAMPLE_PATH_MAX];
    if (sampler_path_join(a->sample_dir, e->name, rel, sizeof rel) != 0) return;

    if (e->is_dir) {
        snprintf(a->sample_dir, sizeof a->sample_dir, "%s", rel);
        sample_browser_refresh(a);
        a->sample_sel = 0;
        return;
    }

    snprintf(a->eng.sample_path[a->cur_track],
             sizeof a->eng.sample_path[a->cur_track], "%s", rel);
    a->dirty = 1;
    sampler_live_reload(a);
    if (a->eng.sample_missing[a->cur_track]) set_msg(a, "SAMPLE MISSING");
    else {
        set_msg(a, "SAMPLE %s", e->name);
        engine_preview(&a->eng, a->cur_track, 0, RCH_OFF, LVL_ACC);
    }
}

static void toggle_edit_play(App *a)
{
    if (a->eng.song_playing) stop_playback(a);
    a->eng.playing ^= 1;
    if (a->eng.playing) a->eng.restart = 1;
}

/* Build a fresh immutable snapshot set in the inactive buffer. Stops playback
 * first; the old set stays valid for any callback still using it. */
static SongSet *song_prepare(App *a, int *missing_out)
{
    if (missing_out) *missing_out = 0;
    a->song_sample_missing = 0;
    a->song_bank_error = 0;
    if (!a->song_sets[0] || !a->song_sets[1]) return NULL;
    stop_playback(a);
    engine_kill_all_voices(&a->eng);
    sampler_wait_callback(a);
    samplebank_clear(&a->song_bank);
    pitch_cache_clear(&a->song_pitch);

    int idx = 1 - a->song_set_active;
    SongSet *set = a->song_sets[idx];
    int missing = song_build_set(&a->song, &a->lib, set);
    if (missing < 0) return NULL;

    int smissed = song_load_samples(set, &a->song_bank, a->assets_root,
                                   &a->song_pitch);
    if (smissed == -2) {
        a->song_bank_error = 1;
        set_msg(a, "SONG SAMPLE SET TOO LARGE");
        return NULL;
    }
    a->song_sample_missing = smissed > 0 ? smissed : 0;

    a->song_set_active = idx;
    a->eng.song_set = set;
    if (missing_out) *missing_out = missing;
    return set;
}

static void song_play(App *a, int from_bar)
{
    if (a->song.count <= 0) { set_msg(a, "SONG EMPTY"); return; }
    int missing = 0;
    SongSet *set = song_prepare(a, &missing);
    if (!set || set->count <= 0) {
        if (a->song_bank_error) set_msg(a, "SONG SAMPLE SET TOO LARGE");
        else set_msg(a, "SONG BUILD FAILED");
        return;
    }
    if (from_bar < 0) from_bar = 0;
    if (from_bar >= set->count) from_bar = set->count - 1;
    a->song_sel = from_bar;
    fx_capture(&a->edit_fx, &a->eng);   /* restore after the song stops */
    a->edit_fx_valid = 1;
    engine_song_start(&a->eng, set, a->song.loop, from_bar);
    if (missing > 0 || a->song_sample_missing > 0)
        set_msg(a, "PLAYING (SOME DATA MISSING)");
    else set_msg(a, "PLAYING SONG");
}

static void song_toggle_play(App *a)
{
    if (a->eng.song_playing) {
        stop_playback(a);
        set_msg(a, "SONG STOPPED");
    } else {
        song_play(a, 0);
    }
}

static void song_insert(App *a)
{
    if (a->song.count >= SONG_MAX_BARS) { set_msg(a, "SONG FULL"); return; }
    int at, slot;
    if (a->song.count == 0) {
        at = 0;
        slot = a->lib.active_slot;
        if (slot < 1 || !pattern_slot_exists(&a->lib, slot)) {
            set_msg(a, "SAVE A PATTERN FIRST");
            return;
        }
    } else {
        at = a->song_sel + 1;
        slot = a->song.slot[a->song_sel];
    }
    memmove(&a->song.slot[at + 1], &a->song.slot[at],
            (size_t)(a->song.count - at) * sizeof(int));
    a->song.slot[at] = slot;
    a->song.count++;
    a->song_sel = at;
    a->song_dirty = 1;
    set_msg(a, "BAR %03d ADDED", at + 1);
}

static void song_delete(App *a)
{
    if (a->song.count <= 0) { set_msg(a, "SONG EMPTY"); return; }
    int at = a->song_sel;
    memmove(&a->song.slot[at], &a->song.slot[at + 1],
            (size_t)(a->song.count - at - 1) * sizeof(int));
    a->song.count--;
    if (a->song.count == 0) a->song_sel = 0;
    else if (a->song_sel >= a->song.count) a->song_sel = a->song.count - 1;
    a->song_dirty = 1;
    set_msg(a, "BAR %03d DELETED", at + 1);
}

static void song_move(App *a, int dir)
{
    if (a->song.count < 2) return;
    int at = a->song_sel;
    int to = at + dir;
    if (to < 0 || to >= a->song.count) return;
    int tmp = a->song.slot[at];
    a->song.slot[at] = a->song.slot[to];
    a->song.slot[to] = tmp;
    a->song_sel = to;
    a->song_dirty = 1;
}

static void song_begin_pick(App *a)
{
    if (a->song.count == 0) {
        song_insert(a);
        return;
    }
    stop_playback(a);
    a->pat_pick_target = a->song_sel + 1;
    a->pat_sel = a->song.slot[a->song_sel];
    if (a->pat_sel < 1 || a->pat_sel > PAT_MAX_SLOTS)
        a->pat_sel = a->lib.active_slot;
    if (a->pat_sel < 1 || a->pat_sel > PAT_MAX_SLOTS)
        a->pat_sel = 1;
    a->mode = MODE_PATTERN;
}

static void song_assign_pick(App *a)
{
    int bar = a->pat_pick_target - 1;
    if (bar < 0 || bar >= a->song.count) {
        a->pat_pick_target = 0;
        a->mode = MODE_SONG;
        return;
    }
    if (!pattern_slot_exists(&a->lib, a->pat_sel)) {
        set_msg(a, "P%03d EMPTY", a->pat_sel);
        return;
    }
    a->song.slot[bar] = a->pat_sel;
    a->song_sel = bar;
    a->pat_pick_target = 0;
    a->mode = MODE_SONG;
    a->song_dirty = 1;
    if (song_save(&a->song, a->song_path) == 0) {
        a->song_dirty = 0;
        a->song_last_save = SDL_GetTicks();
    }
    set_msg(a, "BAR %03d = P%03d", bar + 1, a->pat_sel);
}

static int song_save_now(App *a)
{
    int rc = song_save(&a->song, a->song_path);
    if (rc == 0) {
        a->song_dirty = 0;
        a->song_last_save = SDL_GetTicks();
    }
    return rc;
}

static void open_song_mode(App *a)
{
    stop_playback(a);
    a->mode = MODE_SONG;
    a->song_sel = 0;
    if (a->song.count == 0) set_msg(a, "SONG EMPTY - SELECT:ACTIONS");
}

/* Stream the song to a PCM16 WAV, writing chunks straight to disk. */
static int render_song_wav(App *a, SongSet *set, const char *path, int show_progress)
{
    const int rate = 44100;
    const int tail = rate * 2;                 /* let the last hits ring */
    long long total = song_total_frames(set, rate, tail);
    if (total <= 0) return -1;
    if (total > (long long)(0xFFFFFFFFu / 4u)) return -1;

    WavWriter w;
    if (wav_writer_open(&w, path, rate) != 0) return -1;

    Engine ex;
    engine_init(&ex, rate);
    FxSettings fx;
    fx_capture(&fx, &a->eng);
    fx_apply(&ex, &fx);
    /* A muted track stays muted in the export, unless the user asked for the
     * muted tracks to be included on the confirmation page. */
    if (!a->export_include_muted)
        engine_copy_mute(&ex, &a->eng);
    ex.song_set = set;
    ex.song_loop = 0;
    ex.song_start_bar = 0;
    ex.song_playing = 1;
    ex.playing = 1;
    engine_restart(&ex);

    float buf[1024 * 2];
    long long done = 0;
    Uint32 last = 0;
    if (show_progress) {
        a->export_progress = 0;
        draw_ui(a);
        present(a);
        last = SDL_GetTicks();
    }

    while (done < total) {
        int n = (int)((total - done) > 1024 ? 1024 : (total - done));
        engine_mix(&ex, buf, n);
        if (wav_writer_write(&w, buf, n) != 0) {
            engine_free(&ex);
            wav_writer_close(&w);
            return -1;
        }
        done += n;
        if (show_progress) {
            Uint32 now = SDL_GetTicks();
            if (now - last > 100 || done >= total) {
                a->export_progress = (int)(done * 1000 / total);
                draw_ui(a);
                present(a);
                last = now;
            }
        }
    }

    if (show_progress) {
        a->export_progress = 1000;
        draw_ui(a);
        present(a);
    }
    int rc = wav_writer_close(&w);
    engine_free(&ex);
    return rc;
}

/* Build the timestamped name and show the confirmation page. The export itself
 * starts only when the user confirms, so cancelling has no side effects. */
static void song_export_begin(App *a)
{
    int return_mode = (a->mode == MODE_SONG_ACT) ? MODE_SONG : a->mode;
    if (a->song.count <= 0) {
        set_msg(a, "SONG EMPTY");
        a->mode = return_mode;
        return;
    }

    /* The name carries the song's starting tempo (bar 1). A missing first bar
     * becomes a silent default snapshot, so use the same fallback here. */
    PatternSnapshot first;
    if (pattern_load_snapshot(&a->lib, a->song.slot[0], &first) != 0)
        pattern_default_snapshot(&first);

    if (song_export_path(a->export_path, sizeof a->export_path, a->lib.conf_dir,
                         first.bpm_x100, time(NULL)) != 0) {
        set_msg(a, "EXPORT FAILED");
        a->mode = return_mode;
        return;
    }

    a->export_return_mode = return_mode;
    a->export_progress = 0;
    a->export_include_muted = 0;       /* muted tracks stay out unless asked */
    snprintf(a->export_display, sizeof a->export_display, "%s",
             path_basename(a->export_path));
    a->mode = MODE_EXPORT_CONFIRM;
}

static void song_export_run(App *a)
{
    if (a->song.count <= 0) {
        set_msg(a, "SONG EMPTY");
        a->mode = a->export_return_mode;
        return;
    }

    int missing = 0;
    SongSet *set = song_prepare(a, &missing);
    if (!set) {
        if (a->song_bank_error) set_msg(a, "EXPORT FAILED - SAMPLES TOO LARGE");
        else set_msg(a, "EXPORT FAILED");
        a->mode = a->export_return_mode;
        return;
    }

    a->mode = MODE_EXPORT;
    a->export_progress = 0;
    int rc = render_song_wav(a, set, a->export_path, 1);
    a->mode = a->export_return_mode;

    const char *name = path_basename(a->export_path);
    if (rc != 0) set_msg(a, "EXPORT FAILED");
    else if (missing > 0 || a->song_sample_missing > 0)
        set_msg(a, "EXPORTED %s (DATA MISSING)", name);
    else set_msg(a, "EXPORTED %s", name);
}

static void song_do_action(App *a, int item)
{
    switch (item) {
    case 0: song_insert(a); a->mode = MODE_SONG; break;
    case 1: song_delete(a); a->mode = MODE_SONG; break;
    case 2: song_move(a, -1); a->mode = MODE_SONG; break;
    case 3: song_move(a, 1); a->mode = MODE_SONG; break;
    case 4:
        a->mode = MODE_SONG;
        song_play(a, a->song_sel);
        break;
    case 5:
        a->song.loop ^= 1;
        a->song_dirty = 1;
        engine_song_set_loop(&a->eng, a->song.loop);
        set_msg(a, "LOOP %s", a->song.loop ? "ON" : "OFF");
        break;
    case 6:
        song_export_begin(a);
        break;
    case 7:
        if (song_save_now(a) == 0) set_msg(a, "SONG SAVED");
        else set_msg(a, "SONG SAVE FAILED");
        a->mode = MODE_SONG;
        break;
    case 8:
        a->song.count = 0;
        a->song_sel = 0;
        a->song_dirty = 1;
        set_msg(a, "SONG CLEARED");
        a->mode = MODE_SONG;
        break;
    default:
        a->mode = MODE_SONG;
        break;
    }
}

/* Headless song persistence/snapshot checks (`--test-song`). */
static void act(App *a, int act);

static int test_song_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);
#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    Song s;
    song_init(&s);
    int rc = song_load(&s, a->song_path);
    CHECK(rc == 0, "song file loads");
    CHECK(s.count == 4, "song has 4 bars");
    CHECK(s.loop == 0, "loop flag loaded");
    CHECK(s.slot[0] == 1 && s.slot[1] == 2 && s.slot[2] == 3 && s.slot[3] == 1,
          "bar slots loaded");

    SongSet *set = calloc(1, sizeof(SongSet));
    if (!set) return 1;
    int missing = song_build_set(&s, &a->lib, set);
    CHECK(missing == 0, "all song bars load");
    CHECK(set->count == 4, "snapshot set has 4 bars");
    CHECK(set->pat[0].bpm_x100 == 12000, "bar 1 uses 120 BPM");
    CHECK(set->pat[1].bpm_x100 == 25000, "bar 2 uses 250 BPM");
    CHECK(set->pat[2].bpm_x100 == 9050, "bar 3 uses 90.5 BPM");
    long long frames = song_total_frames(set, 44100, 44100 * 2);
    CHECK(frames == 423886, "song length math");

    /* Engine clock: bar advance, non-loop end, loop wrap. */
    long long song_frames = song_total_frames(set, 44100, 0);
    int bar1_steps = engine_length_clamp(set->pat[0].length);
    long long one_bar = (long long)(44100.0 * 60.0 / (120.0 * 4.0) * bar1_steps);
    float buf[2048];
    Engine ex;
    engine_init(&ex, 44100);
    engine_song_start(&ex, set, 0, 0);
    engine_restart(&ex);
    long long done = 0;
    while (done < one_bar + 1024) {
        int n = (int)((one_bar + 1024 - done) > 1024 ? 1024 : (one_bar + 1024 - done));
        engine_mix(&ex, buf, n);
        done += n;
    }
    CHECK(ex.song_bar == 1, "song advances to the next bar");
    CHECK(ex.song_playing == 1, "song keeps playing after a bar");

    while (done < song_frames + 2048) {
        int n = (int)((song_frames + 2048 - done) > 1024 ? 1024 : (song_frames + 2048 - done));
        engine_mix(&ex, buf, n);
        done += n;
    }
    CHECK(ex.song_playing == 0 && ex.song_done == 1, "non-loop song ends");
    CHECK(ex.song_bar == 3, "song ends on the last bar");

    engine_free(&ex);
    engine_init(&ex, 44100);
    engine_song_start(&ex, set, 1, 0);
    engine_restart(&ex);
    done = 0;
    while (done < song_frames + 1024) {
        int n = (int)((song_frames + 1024 - done) > 1024 ? 1024 : (song_frames + 1024 - done));
        engine_mix(&ex, buf, n);
        done += n;
    }
    CHECK(ex.song_playing == 1 && ex.song_done == 0, "looping song wraps");
    CHECK(ex.song_bar == 0, "looping song returns to bar 1");
    engine_free(&ex);

    /* Live callback chunking (512) vs export chunking (1024) must be identical. */
    long long nframes = song_frames;
    float *la = malloc(sizeof(float) * 2 * (size_t)nframes);
    float *lb = malloc(sizeof(float) * 2 * (size_t)nframes);
    if (la && lb) {
        Engine ea, eb;
        engine_init(&ea, 44100);
        engine_song_start(&ea, set, 0, 0);
        engine_restart(&ea);
        done = 0;
        while (done < nframes) {
            int n = (int)((nframes - done) > 512 ? 512 : (nframes - done));
            engine_mix(&ea, la + done * 2, n);
            done += n;
        }
        engine_init(&eb, 44100);
        engine_song_start(&eb, set, 0, 0);
        engine_restart(&eb);
        done = 0;
        while (done < nframes) {
            int n = (int)((nframes - done) > 1024 ? 1024 : (nframes - done));
            engine_mix(&eb, lb + done * 2, n);
            done += n;
        }
        /* The two renders are mathematically identical, but the voice pool
         * frees its slots at chunk ends, so the voices can be summed in a
         * different order and the last bits may differ. Compare with a
         * tolerance instead of demanding bit equality. */
        float worst = 0.0f;
        for (long i = 0; i < (long)nframes * 2; i++) {
            float d = la[i] - lb[i];
            if (d < 0.0f) d = -d;
            if (d > worst) worst = d;
        }
        CHECK(worst < 1e-5f, "live/export chunk sizes render identically");
        engine_free(&ea);
        engine_free(&eb);
    } else {
        CHECK(0, "chunk-test buffers");
    }
    free(la);
    free(lb);

    free(set);

    Song t = s;
    t.loop = 1;
    t.slot[1] = 3;
    char tmp[1210];
    snprintf(tmp, sizeof tmp, "%s.test", a->song_path);
    CHECK(song_save(&t, tmp) == 0, "song saves");
    Song r;
    song_init(&r);
    CHECK(song_load(&r, tmp) == 0, "song reloads");
    CHECK(r.count == 4 && r.loop == 1 && r.slot[1] == 3,
          "song save/load round-trip");
    remove(tmp);

    /* Timestamped export names: tempo tag, fractional form, never overwrite. */
    char ep1[1200], ep2[1200], ep3[1200];
    time_t fixed = (time_t)1700000000;
    CHECK(song_export_path(ep1, sizeof ep1, a->lib.conf_dir, 12000, fixed) == 0,
          "export name builds");
    CHECK(strstr(ep1, "/song_120_") != NULL && strstr(ep1, ".wav") != NULL,
          "export name has the whole tempo and extension");
    FILE *ef = fopen(ep1, "wb");
    if (ef) fclose(ef);
    CHECK(song_export_path(ep2, sizeof ep2, a->lib.conf_dir, 12000, fixed) == 0 &&
          strcmp(ep1, ep2) != 0 && strstr(ep2, "_2.wav") != NULL,
          "an existing export gets a _2 suffix");
    remove(ep1);
    remove(ep2);
    CHECK(song_export_path(ep3, sizeof ep3, a->lib.conf_dir, 9050, fixed) == 0 &&
          strstr(ep3, "/song_90_5_") != NULL,
          "fractional tempo uses an underscore separator");

    /* UI/action logic. */
    a->song = s;
    a->mode = MODE_SONG;
    a->song_sel = 0;
    act(a, ACT_DOWN);
    CHECK(a->song_sel == 1, "song cursor moves");

    a->mode = MODE_SONG_ACT;
    a->song_sel = 0;
    a->song_act_sel = 0;
    act(a, ACT_DOWN);
    CHECK(a->song_act_sel == 1, "song action cursor moves");
    act(a, ACT_RIGHT);
    CHECK(a->song_sel == 1, "song action menu moves the target bar");

    a->song = s;
    a->song_sel = 0;
    a->song_dirty = 0;
    song_do_action(a, 0);
    CHECK(a->song.count == 5 && a->song.slot[1] == 1,
          "insert bar duplicates the selection");
    song_do_action(a, 1);
    CHECK(a->song.count == 4, "delete bar");
    a->song_sel = 1;
    song_do_action(a, 2);
    CHECK(a->song.slot[0] == 2 && a->song_sel == 0, "move bar up");
    song_do_action(a, 3);
    CHECK(a->song.slot[0] == 1 && a->song_sel == 1, "move bar down");
    song_do_action(a, 5);
    CHECK(a->song.loop == 1, "loop toggle");
    song_do_action(a, 8);
    CHECK(a->song.count == 0, "clear song");

    a->song = s;
    a->song_sets[0] = calloc(1, sizeof(SongSet));
    a->song_sets[1] = calloc(1, sizeof(SongSet));
    if (a->song_sets[0] && a->song_sets[1]) {
        a->mode = MODE_SONG;
        a->song_sel = 0;
        a->eng.playing = 0;
        a->eng.song_playing = 0;
        act(a, ACT_PLAY);
        CHECK(a->eng.song_playing == 1, "song START begins playback");
        act(a, ACT_PLAY);
        CHECK(a->eng.song_playing == 0, "song START stops playback");
    } else {
        CHECK(0, "song test buffers");
    }
    free(a->song_sets[0]);
    free(a->song_sets[1]);
    a->song_sets[0] = a->song_sets[1] = NULL;

    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}

/* ----------------------------------------------------------------- audio */

static void SDLCALL audio_cb(void *ud, Uint8 *stream, int len)
{
    App *a = (App *)ud;
    static float buf[4096 * 2];
    Sint16 *out = (Sint16 *)stream;
    int remaining = len / 4;                        /* S16 stereo frames */
    while (remaining > 0) {
        int frames = remaining > 4096 ? 4096 : remaining;
        if (a->eng.restart) { a->eng.restart = 0; engine_restart(&a->eng); }
        engine_mix(&a->eng, buf, frames);
        for (int i = 0; i < 2 * frames; i++) {
            float x = buf[i];
            *out++ = (Sint16)(x * 32767.0f);
        }
        remaining -= frames;
    }
}

/* ----------------------------------------------------------------- input */

static void do_menu(App *a, int item)
{
    switch (item) {
    case 0: a->mode = MODE_TEMPO; break;
    case 1: a->mode = MODE_SWING; break;
    case 2: a->mode = MODE_LENGTH; clamp_cursor(a); break;
    case 3: a->mode = MODE_RCH; break;
    case 4:
        sample_browser_open(a);
        break;
    case 5:
        if (save_current(a) == 0) set_msg(a, "SAVED P%03d", a->lib.active_slot);
        else set_msg(a, "SAVE FAILED");
        a->mode = MODE_EDIT;
        break;
    case 6:
        a->mode = MODE_PATTERN;
        a->pat_sel = a->lib.active_slot;
        break;
    case 7:
        open_song_mode(a);
        break;
    case 8:
        a->mode = MODE_FX;
        a->fx_sel = 0;
        break;
    case 9:
        for (int t = 0; t < N_TRACKS; t++)
            for (int s = 0; s < N_STEPS; s++) {
                a->eng.lvl[t][s] = 0;
                a->eng.rch[t][s] = 0;
            }
        a->dirty = 1;
        set_msg(a, "PATTERN CLEARED");
        a->mode = MODE_EDIT;
        break;
    case 10:
        a->midiout = !a->midiout;
        midiout_apply(a);
        save_midiout(a);
        set_msg(a, a->midiout ? "MIDI OUT: MASTER" : "MIDI OUT: OFF");
        break;
    case 11: a->quit = 1; break;
    }
}

static void pattern_begin_rename(App *a, int slot)
{
    a->rename_slot = slot;
    a->rename_pos = 0;
    snprintf(a->rename_buf, sizeof a->rename_buf, "%-*s", PAT_NAME_LEN,
             pattern_name(&a->lib, slot));
}

static void pattern_rename_cycle(App *a, int dir)
{
    int n = (int)strlen(RENAME_CHARS);
    char ch = a->rename_buf[a->rename_pos];
    const char *p = ch ? strchr(RENAME_CHARS, ch) : NULL;
    int idx = p ? (int)(p - RENAME_CHARS) : 0;
    idx = (idx + dir + n) % n;
    a->rename_buf[a->rename_pos] = RENAME_CHARS[idx];
}

static void pattern_commit_rename(App *a)
{
    if (pattern_rename_slot(&a->lib, a->rename_slot, a->rename_buf) == 0)
        set_msg(a, "RENAMED P%03d", a->rename_slot);
    else
        set_msg(a, "RENAME FAILED");
    a->mode = MODE_PATTERN;
    a->pat_sel = a->rename_slot;
}

static void pattern_do_action(App *a, int item)
{
    int slot = a->pat_sel;
    switch (item) {
    case 0: {                                    /* load selected slot */
        int rc = load_slot_into_editor(a, slot);
        if (rc == 1) {
            set_msg(a, "NEW P%03d %s", slot, pattern_name(&a->lib, slot));
            a->mode = MODE_EDIT;
        } else if (rc == 0) {
            set_msg(a, "LOADED P%03d %s", slot, pattern_name(&a->lib, slot));
            a->mode = MODE_PATTERN;
        } else if (rc == -3) {
            set_msg(a, "SAVE FAILED");
            a->mode = MODE_PATTERN;
        } else {
            set_msg(a, "LOAD FAILED");
            a->mode = MODE_PATTERN;
        }
        break;
    }
    case 1:                                      /* overwrite slot with editor */
        if (pattern_save_slot(&a->lib, &a->eng, slot) == 0) {
            a->lib.active_slot = slot;
            pattern_set_active(&a->lib, slot);
            a->dirty = 0;
            set_msg(a, "SAVED P%03d %s", slot, pattern_name(&a->lib, slot));
        } else {
            set_msg(a, "SAVE FAILED");
        }
        a->mode = MODE_PATTERN;
        break;
    case 2:                                      /* copy active slot here */
        if (a->dirty && save_current(a) != 0) {
            set_msg(a, "SAVE FAILED");
        } else if (pattern_copy_slot(&a->lib, a->lib.active_slot, slot) == 0) {
            a->dirty = 0;
            set_msg(a, "COPIED P%03d -> P%03d", a->lib.active_slot, slot);
        } else {
            set_msg(a, "COPY FAILED");
        }
        a->mode = MODE_PATTERN;
        break;
    case 3:                                      /* rename */
        pattern_begin_rename(a, slot);
        a->mode = MODE_RENAME;
        break;
    case 4:                                      /* delete */
        if (pattern_delete_slot(&a->lib, slot) == 0) {
            if (slot == a->lib.active_slot) a->dirty = 0;
            set_msg(a, "DELETED P%03d", slot);
        } else {
            set_msg(a, "P%03d EMPTY", slot);
        }
        a->mode = MODE_PATTERN;
        break;
    default:
        a->mode = MODE_PATTERN;
        break;
    }
}

/* Headless pattern action checks (`--test-pattern`). */
static int test_pattern_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    char root[1200];
    snprintf(root, sizeof root, "%s/pattern-test", a->lib.conf_dir);
    PatternLib saved_lib = a->lib;
    pattern_init(&a->lib, root, 0);
    for (int s = 1; s <= 4; s++) pattern_delete_slot(&a->lib, s);

    engine_free(&a->eng);
    engine_init(&a->eng, 44100);
    a->eng.bpm_x100 = 11100;
    a->eng.lvl[0][0] = LVL_ON;
    CHECK(pattern_save_slot(&a->lib, &a->eng, 1) == 0, "save slot 1");
    a->eng.bpm_x100 = 22200;
    a->eng.lvl[0][0] = LVL_ACC;
    CHECK(pattern_save_slot(&a->lib, &a->eng, 2) == 0, "save slot 2");

    /* Main menu SAVE PATTERN: only the active slot. */
    a->lib.active_slot = 1;
    pattern_set_active(&a->lib, 1);
    a->eng.bpm_x100 = 12300;
    a->dirty = 1;
    CHECK(save_current(a) == 0, "main-menu save succeeds");
    PatternSnapshot s1, s2, s3;
    CHECK(pattern_load_snapshot(&a->lib, 1, &s1) == 0 && s1.bpm_x100 == 12300,
          "main-menu save writes the active slot");
    CHECK(pattern_load_snapshot(&a->lib, 2, &s2) == 0 && s2.bpm_x100 == 22200,
          "main-menu save leaves the other slot");

    /* SAVE HERE: cursor slot, then switch active (save-as). */
    a->lib.active_slot = 1;
    pattern_set_active(&a->lib, 1);
    a->eng.bpm_x100 = 13300;
    a->dirty = 1;
    a->pat_sel = 2;
    pattern_do_action(a, 1);
    CHECK(a->lib.active_slot == 2, "SAVE HERE switches the active slot");
    CHECK(a->dirty == 0, "SAVE HERE clears dirty");
    CHECK(pattern_load_snapshot(&a->lib, 2, &s2) == 0 && s2.bpm_x100 == 13300,
          "SAVE HERE writes the cursor slot");
    CHECK(pattern_load_snapshot(&a->lib, 1, &s1) == 0 && s1.bpm_x100 == 12300,
          "SAVE HERE leaves the other slot");

    /* Selecting an empty slot creates a clean pattern and switches to it. */
    a->lib.active_slot = 2;
    pattern_set_active(&a->lib, 2);
    a->eng.bpm_x100 = 14400;
    a->eng.swing_pct = 33;
    a->eng.lvl[0][0] = LVL_ACC;
    a->eng.lvl[0][1] = LVL_ON;
    a->dirty = 1;
    a->pat_sel = 3;
    int rc = load_slot_into_editor(a, 3);
    CHECK(rc == 1, "empty slot is created");
    CHECK(a->lib.active_slot == 3, "new clean slot becomes active");
    CHECK(pattern_load_snapshot(&a->lib, 3, &s3) == 0, "clean slot exists");
    CHECK(s3.bpm_x100 == 14400 && s3.swing_pct == 33,
          "clean slot keeps tempo and swing");
    CHECK(s3.lvl[0][0] == 0 && s3.lvl[0][1] == 0,
          "clean slot has no notes");
    CHECK(a->eng.lvl[0][0] == 0 && a->eng.lvl[0][1] == 0,
          "editor is clean after creation");
    CHECK(pattern_load_snapshot(&a->lib, 2, &s2) == 0 && s2.bpm_x100 == 14400,
          "previous dirty slot was saved before creation");

    for (int s = 1; s <= 3; s++) pattern_delete_slot(&a->lib, s);
    a->lib = saved_lib;
    engine_free(&a->eng);
    engine_init(&a->eng, 44100);

    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}

/* Headless checks for the four step levels and the hold-A modal. */
static int test_levels_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    if (engine_selftest_levels(48000) == 0)
        printf("PASS: ghost/weak gain ordering\n");
    else
        fails++;

    char path[1200];
    snprintf(path, sizeof path, "%s/levels-test.txt", a->lib.conf_dir);
    if (pattern_selftest_levels(path) == 0)
        printf("PASS: ghost/weak persistence\n");
    else
        fails++;

    for (int t = 0; t < N_TRACKS; t++)
        for (int s = 0; s < N_STEPS; s++)
            a->eng.lvl[t][s] = a->eng.rch[t][s] = 0;
    a->eng.lvl[0][0] = LVL_ON;

    StepUi ui;
    step_ui_init(&ui);
    step_ui_a_down(&ui, &a->eng, 0, 0, 1000);
    CHECK(step_ui_tick(&ui, &a->eng, 0, 0, 1499) == 0,
          "hold waits 500 ms");
    CHECK(step_ui_tick(&ui, &a->eng, 0, 0, 1500) == 1,
          "hold opens the level modal");
    CHECK(ui.active == 1 && ui.sel == 2, "regular level is selected");
    step_ui_move(&ui, &a->eng, 1);
    CHECK(ui.sel == 3, "D-pad moves to accented");
    CHECK(step_ui_confirm(&ui, &a->eng) == 1 && ui.active == 0,
          "A confirms and closes the modal");
    CHECK(a->eng.lvl[0][0] == LVL_ACC, "accented level is stored");

    a->eng.lvl[0][0] = LVL_OFF;
    step_ui_init(&ui);
    step_ui_a_down(&ui, &a->eng, 0, 0, 2000);
    CHECK(step_ui_a_up(&ui, &a->eng) == 1 &&
          a->eng.lvl[0][0] == LVL_ON,
          "quick tap cycles off to regular");
    step_ui_a_down(&ui, &a->eng, 0, 0, 2100);
    step_ui_a_up(&ui, &a->eng);
    CHECK(a->eng.lvl[0][0] == LVL_ACC,
          "quick tap cycles regular to accented");
    step_ui_a_down(&ui, &a->eng, 0, 0, 2200);
    step_ui_a_up(&ui, &a->eng);
    CHECK(a->eng.lvl[0][0] == LVL_OFF,
          "quick tap cycles accented to off");

    a->eng.lvl[0][0] = LVL_GHOST;
    step_ui_a_down(&ui, &a->eng, 0, 0, 2300);
    step_ui_a_up(&ui, &a->eng);
    CHECK(a->eng.lvl[0][0] == LVL_OFF,
          "quick tap on ghost clears the step");

    a->eng.lvl[0][0] = LVL_WEAK;
    step_ui_init(&ui);
    step_ui_a_down(&ui, &a->eng, 0, 0, 3000);
    CHECK(step_ui_tick(&ui, &a->eng, 0, 0, 3500) == 1,
          "second hold opens the modal");
    CHECK(step_ui_a_up(&ui, &a->eng) == 0 &&
          a->eng.lvl[0][0] == LVL_WEAK,
          "release after hold does not cycle");
    step_ui_cancel(&ui);

    /* Keyboard A tap must cycle, not wait for the hold timer. */
    a->mode = MODE_EDIT;
    a->cur_track = 0;
    a->cur_step = 0;
    a->punch_held = -1;
    a->sh_held[SH_R1] = 0;
    a->eng.lvl[0][0] = LVL_OFF;
    step_ui_init(&a->step_ui);
    handle_key(a, SDLK_z);
    CHECK(a->step_ui.a_held == 1, "A press starts the hold timer");
    handle_key_up(a, SDLK_z);
    CHECK(a->step_ui.a_held == 0, "A release clears the hold timer");
    CHECK(a->eng.lvl[0][0] == LVL_ON, "A tap cycles the step level");

    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}

static void act(App *a, int act)
{
    Engine *e = &a->eng;
    switch (a->mode) {
    case MODE_EDIT:
        if (act != ACT_CONFIRM) {
            a->step_ui.a_held = 0;
            a->step_ui.long_fired = 0;
        }
        switch (act) {
        case ACT_UP:    a->cur_track = (a->cur_track + N_TRACKS - 1) % N_TRACKS; break;
        case ACT_DOWN:  a->cur_track = (a->cur_track + 1) % N_TRACKS; break;
        case ACT_LEFT:  move_step(a, -1); break;
        case ACT_RIGHT: move_step(a, 1); break;
        case ACT_CONFIRM: {
            unsigned char lv = (unsigned char)((e->lvl[a->cur_track][a->cur_step] + 1) % 3);
            e->lvl[a->cur_track][a->cur_step] = lv;
            a->dirty = 1;
            if (lv) engine_preview_track(e, a->cur_track, 0,
                                         e->rch[a->cur_track][a->cur_step], lv);
            break;
        }
        case ACT_CLEAR: e->lvl[a->cur_track][a->cur_step] = LVL_OFF; a->dirty = 1; break;
        case ACT_HEAR:
            engine_preview_track(e, a->cur_track, 0,
                                 e->rch[a->cur_track][a->cur_step], LVL_ON);
            break;
        case ACT_MUTE: {
            int t = a->cur_track;
            int on = !e->mute[t];
            e->mute[t] = (unsigned char)on;
            if (on) e->mute_kill_mask |= 1u << t;
            else    e->mute_kill_mask &= ~(1u << t);
            set_msg(a, on ? "MUTE %s" : "UNMUTE %s", TRACKS[t].label);
            break;
        }
        case ACT_PLAY:
            toggle_edit_play(a);   /* consumed in audio cb */
            break;
        case ACT_MENU: a->mode = MODE_MENU; a->menu_sel = 0; break;
        case ACT_TEMPO_UP:   e->bpm_x100 += 500; if (e->bpm_x100 > 25000) e->bpm_x100 = 25000; a->dirty = 1; break;
        case ACT_TEMPO_DOWN: e->bpm_x100 -= 500; if (e->bpm_x100 < 400)  e->bpm_x100 = 400;  a->dirty = 1; break;
        default: break;
        }
        break;
    case MODE_VOL:
        switch (act) {
        case ACT_UP:   step_ui_move(&a->step_ui, e, -1); break;
        case ACT_DOWN: step_ui_move(&a->step_ui, e, 1); break;
        case ACT_CONFIRM:
            if (step_ui_confirm(&a->step_ui, e)) a->dirty = 1;
            a->mode = MODE_EDIT;
            break;
        case ACT_BACK:
        case ACT_MENU:
            step_ui_cancel(&a->step_ui);
            a->mode = MODE_EDIT;
            break;
        default: break;
        }
        break;
    case MODE_MENU:
        switch (act) {
        case ACT_UP:    a->menu_sel = (a->menu_sel + MENU_N - 1) % MENU_N; break;
        case ACT_DOWN:  a->menu_sel = (a->menu_sel + 1) % MENU_N; break;
        case ACT_CONFIRM: do_menu(a, a->menu_sel); break;
        case ACT_BACK:
        case ACT_MENU:  a->mode = MODE_EDIT; break;
        default: break;
        }
        break;
    case MODE_PITCH: {
        ViewCtx v = view_ctx(a);
        int changed = 0;
        switch (act) {
        case ACT_UP:
        case ACT_DOWN:
        case ACT_LEFT:
        case ACT_RIGHT:
            changed = rg_pitch_page_action(&v, act);
            break;
        case ACT_CONFIRM:                      /* A auditions the new interval */
        case ACT_HEAR:
            engine_preview_track(e, a->cur_track, 0, RCH_OFF, LVL_ON);
            break;
        case ACT_BACK:
        case ACT_MENU:
            a->mode = MODE_EDIT;
            break;
        default:
            break;
        }
        if (changed) {
            a->dirty = 1;
            sampler_repatch(a, a->cur_track);
            engine_preview_track(e, a->cur_track, 0, RCH_OFF, LVL_ON);
        }
        break;
    }
    case MODE_SLICE: {
        ViewCtx v = view_ctx(a);
        switch (act) {
        case ACT_UP:
        case ACT_DOWN:
        case ACT_LEFT:
        case ACT_RIGHT:
        case ACT_CONFIRM:                  /* A swaps START/END */
            if (rg_slice_page_action(&v, &a->slice, act)) {
                a->dirty = 1;
                slice_audition(a);
            }
            break;
        case ACT_HEAR:
            slice_audition(a);
            break;
        case ACT_PLAY:
            toggle_edit_play(a);
            break;
        case ACT_BACK:
        case ACT_MENU:
            a->mode = MODE_EDIT;
            break;
        default:
            break;
        }
        break;
    }
    case MODE_SAMPLE:
        switch (act) {
        case ACT_UP:
            if (a->sample_count > 0)
                a->sample_sel = (a->sample_sel + a->sample_count - 1) % a->sample_count;
            break;
        case ACT_DOWN:
            if (a->sample_count > 0)
                a->sample_sel = (a->sample_sel + 1) % a->sample_count;
            break;
        case ACT_LEFT:
            a->sample_sel -= PAT_ROWS;
            if (a->sample_sel < 0) a->sample_sel = 0;
            break;
        case ACT_RIGHT:
            a->sample_sel += PAT_ROWS;
            if (a->sample_sel >= a->sample_count)
                a->sample_sel = a->sample_count > 0 ? a->sample_count - 1 : 0;
            break;
        case ACT_CONFIRM:
            sample_browser_enter(a);
            break;
        case ACT_HEAR:
        case ACT_MUTE:
            sample_browser_preview(a);
            break;
        case ACT_PLAY:
            toggle_edit_play(a);
            break;
        case ACT_BACK:
        case ACT_MENU:
            a->mode = MODE_EDIT;
            clamp_cursor(a);
            break;
        default: break;
        }
        break;
    case MODE_TEMPO: {
        Engine *en = &a->eng;
        int acc = a->hold_accel == 3 ? 3 : 1;   /* 3x after 2 s of holding */
        switch (act) {
        case ACT_TEMPO_UP:   en->bpm_x100 += 500 * acc; break;
        case ACT_TEMPO_DOWN: en->bpm_x100 -= 500 * acc; break;
        case ACT_UP:         en->bpm_x100 += 50 * acc;  break;
        case ACT_DOWN:       en->bpm_x100 -= 50 * acc;  break;
        case ACT_RIGHT:      en->bpm_x100 += acc;   break;   /* 0.01 BPM: both
                                           decimals stay editable (a MIDI sync
                                           can leave odd centesimal values) */
        case ACT_LEFT:       en->bpm_x100 -= acc;   break;
        case ACT_HEAR:       en->bpm_x100 += 500 * acc; break; /* X: +5 BPM */
        case ACT_MUTE:       en->bpm_x100 -= 500 * acc; break; /* Y: -5 BPM */
        default: break;
        }
        if (act != ACT_CONFIRM && act != ACT_BACK && act != ACT_MENU) a->dirty = 1;
        if (en->bpm_x100 < 400) en->bpm_x100 = 400;
        if (en->bpm_x100 > 25000) en->bpm_x100 = 25000;
        if (act == ACT_CONFIRM || act == ACT_BACK || act == ACT_MENU) a->mode = MODE_EDIT;
        break;
    }
    case MODE_SWING: {
        Engine *en = &a->eng;
        switch (act) {
        case ACT_TEMPO_UP:   en->swing_pct += 10; break;
        case ACT_TEMPO_DOWN: en->swing_pct -= 10; break;
        case ACT_RIGHT:      en->swing_pct += 5;  break;
        case ACT_LEFT:       en->swing_pct -= 5;  break;
        case ACT_UP:         en->swing_pct += 1;  break;
        case ACT_DOWN:       en->swing_pct -= 1;  break;
        default: break;
        }
        if (act != ACT_CONFIRM && act != ACT_BACK && act != ACT_MENU &&
            act != ACT_HEAR && act != ACT_MUTE) {
            if (en->swing_pct < 0) en->swing_pct = 0;
            if (en->swing_pct > 100) en->swing_pct = 100;
            a->dirty = 1;
        }
        if (act == ACT_CONFIRM || act == ACT_BACK || act == ACT_MENU) a->mode = MODE_EDIT;
        break;
    }
    case MODE_LENGTH: {
        Engine *en = &a->eng;
        switch (act) {
        case ACT_TEMPO_UP:   en->length += 4; break;
        case ACT_TEMPO_DOWN: en->length -= 4; break;
        case ACT_RIGHT:      en->length += 4; break;
        case ACT_LEFT:       en->length -= 4; break;
        case ACT_UP:         en->length += 1; break;
        case ACT_DOWN:       en->length -= 1; break;
        default: break;
        }
        if (act != ACT_CONFIRM && act != ACT_BACK && act != ACT_MENU &&
            act != ACT_HEAR && act != ACT_MUTE) {
            en->length = engine_length_clamp(en->length);
            if (a->cur_step >= en->length) a->cur_step = en->length - 1;
            a->dirty = 1;
        }
        if (act == ACT_CONFIRM || act == ACT_BACK || act == ACT_MENU) {
            clamp_cursor(a);
            a->mode = MODE_EDIT;
        }
        break;
    }
    case MODE_FX: {
        int rows[24];
        int n = fx_visible_rows(e, rows);
        if (n < 1) break;
        if (a->fx_sel >= n) a->fx_sel = n - 1;
        if (a->fx_sel < 0) a->fx_sel = 0;
        switch (act) {
        case ACT_UP:
            a->fx_sel = (a->fx_sel + n - 1) % n;
            break;
        case ACT_DOWN:
            a->fx_sel = (a->fx_sel + 1) % n;
            break;
        case ACT_LEFT:
            fx_row_adjust(a, rows[a->fx_sel], -1);
            break;
        case ACT_RIGHT:
            fx_row_adjust(a, rows[a->fx_sel], 1);
            break;
        case ACT_CONFIRM:
            fx_row_toggle(a, rows[a->fx_sel]);
            break;
        case ACT_PLAY:
            toggle_edit_play(a);
            break;
        case ACT_BACK:
        case ACT_MENU:
            a->mode = MODE_EDIT;
            break;
        default: break;
        }
        break;
    }
    case MODE_RCH: {
        int t = a->cur_track;
        switch (act) {
        case ACT_UP:    a->cur_track = (t + N_TRACKS - 1) % N_TRACKS; break;
        case ACT_DOWN:  a->cur_track = (t + 1) % N_TRACKS; break;
        case ACT_LEFT:  move_step(a, -1); break;
        case ACT_RIGHT: move_step(a, 1); break;
        case ACT_CONFIRM: {
            unsigned char r = (unsigned char)((e->rch[t][a->cur_step] + 1) % RCH_COUNT);
            e->rch[t][a->cur_step] = r;
            a->dirty = 1;
            engine_preview_track(e, t, 0, r,
                                 e->lvl[t][a->cur_step] ? e->lvl[t][a->cur_step] : LVL_ON);
            break;
        }
        case ACT_CLEAR:
            if (e->rch[t][a->cur_step]) { e->rch[t][a->cur_step] = RCH_OFF; a->dirty = 1; }
            break;
        case ACT_HEAR:
        case ACT_MUTE:
            engine_preview_track(e, t, 0, e->rch[t][a->cur_step],
                                 e->lvl[t][a->cur_step] ? e->lvl[t][a->cur_step] : LVL_ON);
            break;
        case ACT_PLAY:
            toggle_edit_play(a);
            break;
        case ACT_MENU: a->mode = MODE_EDIT; break;   /* SELECT backs out of the grid modes */
        case ACT_BACK: a->mode = MODE_EDIT; break;
        default: break;
        }
        break;
    }
    case MODE_PATTERN:
        switch (act) {
        case ACT_UP:
            a->pat_sel = (a->pat_sel <= 1) ? PAT_MAX_SLOTS : a->pat_sel - 1;
            break;
        case ACT_DOWN:
            a->pat_sel = (a->pat_sel >= PAT_MAX_SLOTS) ? 1 : a->pat_sel + 1;
            break;
        case ACT_LEFT:
        case ACT_TEMPO_DOWN:
            a->pat_sel -= PAT_ROWS;
            if (a->pat_sel < 1) a->pat_sel = 1;
            break;
        case ACT_RIGHT:
        case ACT_TEMPO_UP:
            a->pat_sel += PAT_ROWS;
            if (a->pat_sel > PAT_MAX_SLOTS) a->pat_sel = PAT_MAX_SLOTS;
            break;
        case ACT_CONFIRM:
            if (a->pat_pick_target > 0) song_assign_pick(a);
            else pattern_do_action(a, 0);
            break;
        case ACT_MENU:
            if (a->pat_pick_target == 0) {
                a->mode = MODE_PAT_ACT;
                a->pat_act_sel = 0;
            }
            break;
        case ACT_BACK:
            if (a->pat_pick_target > 0) {
                a->pat_pick_target = 0;
                a->mode = MODE_SONG;
            } else {
                a->mode = MODE_EDIT;
            }
            break;
        case ACT_PLAY:
            if (a->pat_pick_target == 0) toggle_edit_play(a);
            break;
        default: break;
        }
        break;
    case MODE_PAT_ACT:
        switch (act) {
        case ACT_UP:
            a->pat_act_sel = (a->pat_act_sel + PAT_ACT_N - 1) % PAT_ACT_N;
            break;
        case ACT_DOWN:
            a->pat_act_sel = (a->pat_act_sel + 1) % PAT_ACT_N;
            break;
        case ACT_LEFT:
            a->pat_sel = (a->pat_sel <= 1) ? PAT_MAX_SLOTS : a->pat_sel - 1;
            break;
        case ACT_RIGHT:
            a->pat_sel = (a->pat_sel >= PAT_MAX_SLOTS) ? 1 : a->pat_sel + 1;
            break;
        case ACT_CONFIRM: pattern_do_action(a, a->pat_act_sel); break;
        case ACT_BACK:
        case ACT_MENU: a->mode = MODE_PATTERN; break;
        default: break;
        }
        break;
    case MODE_RENAME:
        switch (act) {
        case ACT_LEFT:
            a->rename_pos = (a->rename_pos + PAT_NAME_LEN - 1) % PAT_NAME_LEN;
            break;
        case ACT_RIGHT:
            a->rename_pos = (a->rename_pos + 1) % PAT_NAME_LEN;
            break;
        case ACT_UP:   pattern_rename_cycle(a, 1); break;
        case ACT_DOWN: pattern_rename_cycle(a, -1); break;
        case ACT_CONFIRM:
            a->rename_pos = (a->rename_pos + 1) % PAT_NAME_LEN;
            break;
        case ACT_HEAR:
        case ACT_MUTE:
        case ACT_CLEAR:
            if (a->rename_pos > 0) a->rename_pos--;
            a->rename_buf[a->rename_pos] = ' ';
            break;
        case ACT_MENU: pattern_commit_rename(a); break;
        case ACT_BACK: a->mode = MODE_PATTERN; a->pat_sel = a->rename_slot; break;
        case ACT_PLAY:
            toggle_edit_play(a);
            break;
        default: break;
        }
        break;
    case MODE_SONG:
        switch (act) {
        case ACT_UP:
            if (a->song.count > 0)
                a->song_sel = (a->song_sel + a->song.count - 1) % a->song.count;
            break;
        case ACT_DOWN:
            if (a->song.count > 0)
                a->song_sel = (a->song_sel + 1) % a->song.count;
            break;
        case ACT_LEFT:
            a->song_sel -= SONG_ROWS;
            if (a->song_sel < 0) a->song_sel = 0;
            break;
        case ACT_RIGHT:
            if (a->song.count > 0) {
                a->song_sel += SONG_ROWS;
                if (a->song_sel >= a->song.count) a->song_sel = a->song.count - 1;
            }
            break;
        case ACT_CONFIRM: song_begin_pick(a); break;
        case ACT_HEAR:
        case ACT_MUTE:
            if (a->eng.song_playing && a->song.count > 0) {
                a->song_sel = a->eng.song_bar;
                if (a->song_sel < 0) a->song_sel = 0;
                if (a->song_sel >= a->song.count) a->song_sel = a->song.count - 1;
                set_msg(a, "BAR %03d", a->song_sel + 1);
            }
            break;
        case ACT_PLAY: song_toggle_play(a); break;
        case ACT_MENU:
            stop_playback(a);
            a->mode = MODE_SONG_ACT;
            a->song_act_sel = 0;
            break;
        case ACT_BACK:
            stop_playback(a);
            a->mode = MODE_EDIT;
            break;
        default: break;
        }
        break;
    case MODE_SONG_ACT:
        switch (act) {
        case ACT_UP:
            a->song_act_sel = (a->song_act_sel + SONG_ACT_N - 1) % SONG_ACT_N;
            break;
        case ACT_DOWN:
            a->song_act_sel = (a->song_act_sel + 1) % SONG_ACT_N;
            break;
        case ACT_LEFT:
            if (a->song.count > 0)
                a->song_sel = (a->song_sel + a->song.count - 1) % a->song.count;
            break;
        case ACT_RIGHT:
            if (a->song.count > 0)
                a->song_sel = (a->song_sel + 1) % a->song.count;
            break;
        case ACT_CONFIRM: song_do_action(a, a->song_act_sel); break;
        case ACT_BACK:
        case ACT_MENU: a->mode = MODE_SONG; break;
        default: break;
        }
        break;
    case MODE_EXPORT_CONFIRM:
        switch (act) {
        case ACT_CONFIRM: song_export_run(a); break;
        case ACT_MUTE:
            a->export_include_muted = !a->export_include_muted;
            set_msg(a, a->export_include_muted
                    ? "MUTED TRACKS INCLUDED" : "MUTED TRACKS EXCLUDED");
            break;
        case ACT_BACK:
        case ACT_MENU: a->mode = a->export_return_mode; break;
        default: break;
        }
        break;
    default: break;
    }
}

/* map SDL events -> action */
static int held_dir = 0;          /* dpad direction currently held (action code) */
static Uint32 held_since = 0;
static Uint32 last_auto = 0;

static int dir_action(int button)
{
    switch (button) {
    case SDL_CONTROLLER_BUTTON_DPAD_UP: return ACT_UP;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return ACT_DOWN;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return ACT_LEFT;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return ACT_RIGHT;
    default: return ACT_NONE;
    }
}

/* ---------------------------------------------------------- punch-in FX */
/* R1 is a held performance layer: R1 + direction / face button selects one of
 * eight effects. The engine quantizes the start to the next 16th, and the UI
 * tracks which effect is held so release always returns to live audio. */
static int punch_enabled(const App *a)
{
    return a->sh_held[SH_R1] &&
           a->mode != MODE_RENAME && a->mode != MODE_EXPORT &&
           a->mode != MODE_EXPORT_CONFIRM &&
           a->pat_pick_target == 0;
}

static int punch_for_dir(int ad)
{
    switch (ad) {
    case ACT_LEFT:  return PUNCH_LOOP_4;
    case ACT_RIGHT: return PUNCH_LOOP_8;
    case ACT_UP:    return PUNCH_LOOP_16;
    case ACT_DOWN:  return PUNCH_LOOP_32;
    default:        return -1;
    }
}

static int punch_for_gc_button(int button)
{
    switch (button) {
    case SDL_CONTROLLER_BUTTON_A: return PUNCH_REWIND;
    case SDL_CONTROLLER_BUTTON_B: return PUNCH_GATE;
    case SDL_CONTROLLER_BUTTON_X: return PUNCH_TAPESTOP;
    case SDL_CONTROLLER_BUTTON_Y: return PUNCH_PHONE;
    default:                      return -1;
    }
}

static int punch_for_raw_button(int button)
{
    switch (button) {
    case 0: return PUNCH_REWIND;     /* A */
    case 1: return PUNCH_GATE;       /* B */
    case 2: return PUNCH_TAPESTOP;   /* X */
    case 3: return PUNCH_PHONE;      /* Y */
    default: return -1;
    }
}

static int punch_for_key(SDL_Keycode k)
{
    switch (k) {
    case SDLK_z: case SDLK_RETURN: return PUNCH_REWIND;
    case SDLK_x:                   return PUNCH_GATE;
    case SDLK_c:                   return PUNCH_TAPESTOP;
    case SDLK_y:                   return PUNCH_PHONE;
    default:                       return -1;
    }
}

static int punch_press(App *a, int effect)
{
    if (!punch_enabled(a) || effect < 0 || effect >= PUNCH_COUNT) return 0;
    if (a->punch_held >= 0) return 0;          /* one at a time */
    if (engine_punch_active(&a->eng) >= 0 ||
        engine_punch_pending(&a->eng) >= 0) return 0;
    a->punch_held = effect;
    engine_punch_trigger(&a->eng, effect);
    return 1;
}

static void punch_release_effect(App *a, int effect)
{
    if (a->punch_held < 0) return;
    if (effect >= 0 && a->punch_held != effect) return;
    a->punch_held = -1;
    engine_punch_release(&a->eng);
}

static void punch_release_all(App *a)
{
    punch_release_effect(a, -1);
}

static int any_shoulder_held(const App *a)
{
    for (int i = 0; i < SH_COUNT; i++)
        if (a->sh_held[i]) return 1;
    return 0;
}

/* The shoulder whose hints/shortcuts are active: the last pressed one, or
 * any still-held shoulder after a release. */
static int active_shoulder(const App *a)
{
    if (a->sh_last >= 0 && a->sh_last < SH_COUNT && a->sh_held[a->sh_last])
        return a->sh_last;
    for (int i = 0; i < SH_COUNT; i++)
        if (a->sh_held[i]) return i;
    return -1;
}

static void handle_shoulder(App *a, int sh, int down)
{
    if (sh < 0 || sh >= SH_COUNT) return;
    Uint32 now = SDL_GetTicks();

    if (down) {
        if (sh == SH_R1 && !a->sh_held[sh]) punch_release_all(a);
        a->sh_held[sh] = 1;
        a->sh_last = sh;
        a->sh_suppress = 0;
        a->shortcut_until = now + 1500;
        held_dir = 0;                 /* stop any cursor auto-repeat */
        return;
    }

    if (sh == SH_R1) punch_release_all(a);
    a->sh_held[sh] = 0;
    if (a->sh_last == sh) {
        a->sh_last = -1;
        for (int i = SH_COUNT - 1; i >= 0; i--)
            if (a->sh_held[i]) { a->sh_last = i; break; }
    }
    /* Released: hide immediately. If another shoulder is still held, the main
     * loop refreshes the hint for that one on the next frame. */
    if (a->sh_last < 0) a->shortcut_until = 0;
    if (!any_shoulder_held(a)) a->sh_suppress = 0;
}

/* Open the menu bound to shoulder + direction. Returns 1 when a shortcut fired. */
static int shortcut_activate(App *a, int sh, int ad)
{
    /* Opening the export confirmation does not stop a running song; the export
     * itself stops playback only when the user confirms. */
    if (a->eng.song_playing && !(sh == SH_L2 && ad == ACT_DOWN))
        stop_playback(a);
    switch (sh) {
    case SH_L1:
        if (ad == ACT_LEFT)  { a->mode = MODE_TEMPO; return 1; }
        if (ad == ACT_RIGHT) { a->mode = MODE_SWING; return 1; }
        if (ad == ACT_UP)    { a->mode = MODE_LENGTH; return 1; }
        if (ad == ACT_DOWN)  { a->mode = MODE_RCH; return 1; }
        break;
    case SH_L2:
        if (ad == ACT_LEFT) {
            a->mode = MODE_PATTERN;
            a->pat_sel = a->lib.active_slot;
            return 1;
        }
        if (ad == ACT_RIGHT) {
            open_song_mode(a);
            return 1;
        }
        if (ad == ACT_UP) {
            sample_browser_open(a);
            return 1;
        }
        if (ad == ACT_DOWN) {
            song_export_begin(a);
            return 1;
        }
        break;
    case SH_R2:
        if (ad == ACT_UP)    { fx_open_section(a, FXR_DRIVE_ON); return 1; }
        if (ad == ACT_LEFT)  { fx_open_section(a, FXR_MOD_ON); return 1; }
        if (ad == ACT_DOWN)  { fx_open_section(a, FXR_DELAY_ON); return 1; }
        if (ad == ACT_RIGHT) { fx_open_section(a, FXR_REVERB_ON); return 1; }
        break;
    default:
        break;
    }
    return 0;
}

/* Shortcuts apply everywhere except the name editor, where the D-pad must
 * keep moving the text cursor. */
static int shortcuts_enabled(const App *a)
{
    if (a->pat_pick_target > 0) return 0;
    return a->mode != MODE_RENAME && a->mode != MODE_EXPORT_CONFIRM;
}

/* Intercept a D-pad direction while a shoulder is held. Returns 1 if the
 * direction was consumed by the shortcut layer. */
static int shortcut_dir(App *a, int ad)
{
    if (a->sh_suppress || !shortcuts_enabled(a)) return 0;
    int sh = active_shoulder(a);
    if (sh < 0) return 0;

    if (sh == SH_R1) {
        if (!punch_enabled(a)) return 0;
        int eff = punch_for_dir(ad);
        if (eff >= 0) punch_press(a, eff);
        return 1;                  /* always consume; never move the cursor */
    }

    if (shortcut_activate(a, sh, ad)) {
        a->sh_suppress = 1;
        a->shortcut_until = 0;
    }
    return 1;
}

static int input_dir(App *a, int ad)
{
    if (shortcut_dir(a, ad)) return 1;
    act(a, ad);
    return 0;
}

/* D-pad press/release shared by every input path (controller buttons, raw
 * joystick buttons and hats): fires the action once and arms the main-loop
 * hold-repeat, so holding a direction repeats - and accelerates - on every
 * device, whichever way the pad reaches us. */
static void dpad_press(App *a, int ad)
{
    a->hold_accel = 1;              /* fresh press: acceleration starts over */
    if (!input_dir(a, ad)) {
        held_dir = ad; held_since = SDL_GetTicks(); last_auto = held_since;
    } else {
        held_dir = 0;               /* shortcut consumed: no cursor repeat */
    }
}

static void dpad_release(App *a, int ad)
{
    if (held_dir == ad) held_dir = 0;
    a->hold_accel = 1;
}

/* Headless check of the shoulder shortcut map (`--test-shortcuts`). */
static void handle_trigger_axis(App *a, int sh, int val);
static void handle_gc_button(App *a, int button, int down);

static int test_shortcuts_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);
    a->lib.active_slot = 1;
    /* Export-name generation needs a sane directory even in this headless test
     * (resolve_conf has not run yet). */
    snprintf(a->lib.conf_dir, sizeof a->lib.conf_dir, "%s", ".");

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_L1, 1);
    CHECK(a->shortcut_until != 0 && a->sh_last == SH_L1,
          "shoulder press shows the hint");
    handle_shoulder(a, SH_L1, 0);
    CHECK(a->shortcut_until == 0 && a->sh_last < 0,
          "shoulder release hides the hint instantly");

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_L1, 1);
    input_dir(a, ACT_LEFT);
    CHECK(a->mode == MODE_TEMPO, "L1+Left opens tempo");
    handle_shoulder(a, SH_L1, 0);
    a->sh_suppress = 0;

    /* Tempo page: holding a direction for >2 s triples the step (the repeat
     * loop sets hold_accel; the handler multiplies the step). */
    a->mode = MODE_TEMPO;
    a->hold_accel = 1;
    int bpm0 = a->eng.bpm_x100;
    input_dir(a, ACT_UP);
    CHECK(a->eng.bpm_x100 == bpm0 + 50, "a tempo tap steps 0.5 BPM");
    a->hold_accel = 3;
    input_dir(a, ACT_UP);
    CHECK(a->eng.bpm_x100 == bpm0 + 200, "3x acceleration after 2 s of holding");

    /* X/Y step by 5 BPM on the tempo page (up/down stay at 0.5, L/R at 0.01). */
    a->hold_accel = 1;
    bpm0 = a->eng.bpm_x100;
    act(a, ACT_HEAR);
    CHECK(a->eng.bpm_x100 == bpm0 + 500, "X steps the tempo up by 5 BPM");
    act(a, ACT_MUTE);
    CHECK(a->eng.bpm_x100 == bpm0, "Y steps the tempo down by 5 BPM");
    a->eng.bpm_x100 = 24999;
    act(a, ACT_HEAR);
    CHECK(a->eng.bpm_x100 == 25000, "X clamps at the tempo ceiling");
    a->eng.bpm_x100 = 401;
    act(a, ACT_MUTE);
    CHECK(a->eng.bpm_x100 == 400, "Y clamps at the tempo floor");
    a->mode = MODE_EDIT;

    /* MIDI OUT mode (FR4): toggle, emitter wiring, ext-clock gate, persist */
    {
        snprintf(a->midiout_path, sizeof a->midiout_path,
                 "%s/test-midiout.txt", a->lib.conf_dir);
        a->mode = MODE_MENU;
        a->menu_sel = MENU_N - 2;
        int before = a->midiout;
        act(a, ACT_CONFIRM);
        CHECK(a->midiout == !before && a->usb.out.enabled == a->midiout,
              "the menu toggles MIDI OUT and applies it to the emitter");
        CHECK(a->usb.out.playing == &a->eng.playing &&
              a->usb.out.bpm_x100 == &a->eng.bpm_x100 &&
              a->usb.out.enabled == 1,
              "the emitter follows this machine's transport in MASTER");
        a->usb.attached = 1;                /* pretend a device showed up */
        CHECK(midi_ext_clock(a, a->usb.attached) == 0,
              "MASTER keeps the engine internal even with a device attached");
        a->midiout = 0;
        CHECK(midi_ext_clock(a, a->usb.attached) == 1,
              "OFF mode slaves to an attached master");
        CHECK(midi_ext_clock(a, 0) == 0, "no clock without a device");

        /* persistence round-trip through the test file */
        a->midiout = 1;
        save_midiout(a);                    /* writes MASTER */
        a->midiout = 0;
        load_midiout(a);
        CHECK(a->midiout == 1, "MASTER survives save/load");
        a->midiout = 0;
        save_midiout(a);                    /* writes OFF */
        a->midiout = 1;
        load_midiout(a);
        CHECK(a->midiout == 0, "OFF survives save/load");
        remove(a->midiout_path);
        a->mode = MODE_EDIT;
    }

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_L1, 1);
    input_dir(a, ACT_RIGHT);
    CHECK(a->mode == MODE_SWING, "L1+Right opens swing");
    handle_shoulder(a, SH_L1, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_L2, 1);
    input_dir(a, ACT_LEFT);
    CHECK(a->mode == MODE_PATTERN, "L2+Left opens the pattern library");
    handle_shoulder(a, SH_L2, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_L2, 1);
    input_dir(a, ACT_RIGHT);
    CHECK(a->mode == MODE_SONG, "L2+Right opens song mode");
    handle_shoulder(a, SH_L2, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_L1, 1);
    input_dir(a, ACT_DOWN);
    CHECK(a->mode == MODE_RCH, "L1+Down opens ratchet notes");
    handle_shoulder(a, SH_L1, 0);
    a->sh_suppress = 0;

    CHECK(rg_shortcut_face_label(RGSH_L1, RGFACE_X) != NULL,
          "L1+X has a face-button hint");
    CHECK(rg_shortcut_face_label(RGSH_L2, RGFACE_X) == NULL,
          "a shoulder without face bindings reports none");
    CHECK(rg_shortcut_label(RGSH_R1, RGV_LEFT) != NULL,
          "the punch-in directions are in the hint table");

    a->mode = MODE_EDIT;
    a->cur_track = 1;
    a->eng.pitch[1] = 0;
    handle_shoulder(a, SH_L1, 1);
    handle_gc_button(a, SDL_CONTROLLER_BUTTON_X, 1);
    CHECK(a->mode == MODE_PITCH, "L1+X opens the pitch page");
    act(a, ACT_UP);
    CHECK(a->eng.pitch[1] == 1, "the pitch page edits the selected track");
    act(a, ACT_BACK);
    handle_gc_button(a, SDL_CONTROLLER_BUTTON_X, 0);
    handle_shoulder(a, SH_L1, 0);
    a->sh_suppress = 0;
    a->eng.pitch[1] = 0;

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_L2, 1);
    input_dir(a, ACT_UP);
    CHECK(a->mode == MODE_SAMPLE, "L2+Up opens the sample browser");
    handle_shoulder(a, SH_L2, 0);
    a->sh_suppress = 0;

    a->song.count = 0;
    a->mode = MODE_EDIT;
    a->msg[0] = 0;
    handle_shoulder(a, SH_L2, 1);
    input_dir(a, ACT_DOWN);
    CHECK(a->mode == MODE_EDIT && !strcmp(a->msg, "SONG EMPTY"),
          "L2+Down export reports an empty song");
    handle_shoulder(a, SH_L2, 0);
    a->sh_suppress = 0;

    a->song.count = 1;
    a->song.slot[0] = 1;
    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_L2, 1);
    input_dir(a, ACT_DOWN);
    CHECK(a->mode == MODE_EXPORT_CONFIRM,
          "L2+Down opens the export confirmation");
    act(a, ACT_BACK);
    CHECK(a->mode == MODE_EDIT,
          "cancelling export returns to the previous mode");
    handle_shoulder(a, SH_L2, 0);
    a->sh_suppress = 0;
    a->song.count = 0;

    a->mode = MODE_EDIT;
    a->punch_held = -1;
    handle_shoulder(a, SH_R1, 1);
    input_dir(a, ACT_LEFT);
    CHECK(a->mode == MODE_EDIT && engine_punch_pending(&a->eng) == PUNCH_LOOP_4,
          "R1+Left triggers the 1/4 punch loop");
    handle_shoulder(a, SH_R1, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_R2, 1);
    input_dir(a, ACT_UP);
    int rows[24];
    int n = fx_visible_rows(&a->eng, rows);
    CHECK(a->mode == MODE_FX && a->fx_sel < n && rows[a->fx_sel] == FXR_DRIVE_ON,
          "R2+Up opens drive FX");
    handle_shoulder(a, SH_R2, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_R2, 1);
    input_dir(a, ACT_LEFT);
    n = fx_visible_rows(&a->eng, rows);
    CHECK(a->mode == MODE_FX && a->fx_sel < n && rows[a->fx_sel] == FXR_MOD_ON,
          "R2+Left opens modulation FX");
    handle_shoulder(a, SH_R2, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_R2, 1);
    input_dir(a, ACT_DOWN);
    n = fx_visible_rows(&a->eng, rows);
    CHECK(a->mode == MODE_FX && a->fx_sel < n && rows[a->fx_sel] == FXR_DELAY_ON,
          "R2+Down opens delay FX");
    handle_shoulder(a, SH_R2, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_R2, 1);
    input_dir(a, ACT_RIGHT);
    n = fx_visible_rows(&a->eng, rows);
    CHECK(a->mode == MODE_FX && a->fx_sel < n && rows[a->fx_sel] == FXR_REVERB_ON,
          "R2+Right opens reverb FX");
    handle_shoulder(a, SH_R2, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    handle_shoulder(a, SH_L1, 1);
    input_dir(a, ACT_UP);
    CHECK(a->mode == MODE_LENGTH, "L1+Up opens pattern length");
    handle_shoulder(a, SH_L1, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    a->sh_held[SH_L2] = 0;
    a->sh_suppress = 0;
    handle_trigger_axis(a, SH_L2, 20000);
    CHECK(a->sh_held[SH_L2], "L2 trigger axis registers as held");
    input_dir(a, ACT_LEFT);
    CHECK(a->mode == MODE_PATTERN, "L2 trigger axis + Left opens pattern library");
    handle_trigger_axis(a, SH_L2, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    a->sh_held[SH_L2] = 0;
    a->sh_suppress = 0;
    handle_trigger_axis(a, SH_L2, 20000);
    input_dir(a, ACT_RIGHT);
    CHECK(a->mode == MODE_SONG, "L2 trigger axis + Right opens song mode");
    handle_trigger_axis(a, SH_L2, 0);
    a->sh_suppress = 0;

    a->mode = MODE_EDIT;
    a->cur_step = 0;
    input_dir(a, ACT_RIGHT);
    CHECK(a->cur_step == 1, "plain D-pad still moves the cursor");

    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}

/* Headless pattern-length checks (`--test-length`). */
static int test_length_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    char path[1200];
    snprintf(path, sizeof path, "%s/test-length.txt", a->lib.conf_dir);

    Engine e;
    engine_init(&e, 44100);
    CHECK(e.length == N_STEPS, "new pattern plays all 16 steps");

    e.length = 5;
    e.bpm_x100 = 12500;
    CHECK(pattern_save_file(&e, path) == 0, "pattern with length saves");

    int file_len = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "LEN ", 4)) file_len = atoi(line + 4);
        fclose(f);
    }
    CHECK(file_len == 5, "LEN line is written");

    Engine r;
    engine_init(&r, 44100);
    CHECK(pattern_load_file(&r, path) == 0 && r.length == 5,
          "length round-trips through the pattern file");

    /* Old pattern files have no LEN line and must keep working as 16 steps. */
    f = fopen(path, "w");
    if (f) { fputs("RG808P1\nBPM 120.00\n", f); fclose(f); }
    engine_free(&r);
    engine_init(&r, 44100);
    CHECK(pattern_load_file(&r, path) == 0 && r.length == N_STEPS,
          "legacy pattern without LEN defaults to 16");

    /* Values outside 1..16 are clamped on the way to disk. */
    e.length = 0;
    pattern_save_file(&e, path);
    engine_free(&r);
    engine_init(&r, 44100);
    pattern_load_file(&r, path);
    CHECK(r.length == 1, "length below 1 clamps to 1");
    e.length = 99;
    pattern_save_file(&e, path);
    engine_free(&r);
    engine_init(&r, 44100);
    pattern_load_file(&r, path);
    CHECK(r.length == N_STEPS, "length above 16 clamps to 16");
    engine_free(&r);
    remove(path);

    /* Live clock: 125 BPM -> exactly 5292 frames per 16th. */
    const int sps = 5292;
    float buf[1024 * 2];
    Engine ex;
    engine_init(&ex, 44100);
    ex.length = 5;
    ex.bpm_x100 = 12500;
    ex.playing = 1;
    engine_restart(&ex);
    int done = 0;
    while (done < sps * 5 - 1) {
        int n = (sps * 5 - 1 - done) > 1024 ? 1024 : (sps * 5 - 1 - done);
        engine_mix(&ex, buf, n);
        done += n;
    }
    CHECK(ex.cur_step == 4, "clock stops the bar at the pattern length");
    engine_mix(&ex, buf, 1);
    CHECK(ex.cur_step == 0, "clock wraps to step 1 after the pattern length");
    engine_free(&ex);

    /* Song snapshots: each bar uses its own length for both timing and end. */
    SongSet *set = calloc(1, sizeof(SongSet));
    if (set) {
        set->count = 2;
        for (int i = 0; i < 2; i++) {
            pattern_default_snapshot(&set->pat[i]);
            set->pat[i].bpm_x100 = 12500;
            set->pat[i].length = 5;
        }
        CHECK(song_total_frames(set, 44100, 0) == (long long)sps * 5 * 2,
              "song length math follows per-pattern lengths");

        Engine sx;
        engine_init(&sx, 44100);
        engine_song_start(&sx, set, 0, 0);
        engine_restart(&sx);
        done = 0;
        while (done < sps * 5 - 1) {
            int n = (sps * 5 - 1 - done) > 1024 ? 1024 : (sps * 5 - 1 - done);
            engine_mix(&sx, buf, n);
            done += n;
        }
        CHECK(sx.song_bar == 0 && sx.cur_step == 4,
              "song stays in a short bar until its last step");
        engine_mix(&sx, buf, 1);
        CHECK(sx.song_bar == 1 && sx.cur_step == 0,
              "song advances on the pattern's length");
        done = 0;
        while (done < sps * 5 - 1) {
            int n = (sps * 5 - 1 - done) > 1024 ? 1024 : (sps * 5 - 1 - done);
            engine_mix(&sx, buf, n);
            done += n;
        }
        engine_mix(&sx, buf, 1);
        CHECK(sx.song_playing == 0 && sx.song_done == 1,
              "song ends after the last short bar");
        engine_free(&sx);
    } else {
        CHECK(0, "length test snapshot allocation");
    }
    free(set);
    engine_free(&e);

    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}
/* Headless effects checks (`--test-fx`). */
static void fx_test_pattern(Engine *e)
{
    static float test_sample[44100];
    static int test_sample_ready = 0;
    if (!test_sample_ready) {
        for (int i = 0; i < 44100; i++)
            test_sample[i] = 0.3f * sinf(6.2831853f * 440.0f * i / 44100.0f);
        test_sample_ready = 1;
    }
    for (int t = 0; t < N_TRACKS; t++) {
        e->sample_data[t] = test_sample;
        e->sample_len[t] = 44100;
    }
    for (int t = 0; t < N_TRACKS; t++)
        for (int s = 0; s < N_STEPS; s++)
            e->lvl[t][s] = 0;
    e->lvl[0][0] = LVL_ACC;
    e->lvl[1][4] = LVL_ON;
    e->bpm_x100 = 12000;
    e->length = N_STEPS;
    e->playing = 1;
    engine_restart(e);
}

static void fx_test_render(Engine *e, float *out, int frames)
{
    int done = 0;
    while (done < frames) {
        int n = (frames - done) > 512 ? 512 : (frames - done);
        engine_mix(e, out + done * 2, n);
        done += n;
    }
}

static int test_fx_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    FxSettings def;
    fx_defaults(&def);
    fx_set_fallback(&def);
    fx_apply(&a->eng, &def);

    const int frames = 44100;
    float *dry = malloc(sizeof(float) * 2 * (size_t)frames);
    float *wet = malloc(sizeof(float) * 2 * (size_t)frames);
    if (!dry || !wet) {
        CHECK(0, "fx test buffers");
        free(dry);
        free(wet);
        SDL_Quit();
        return 1;
    }

    Engine e;
    engine_init(&e, 44100);
    fx_test_pattern(&e);
    fx_test_render(&e, dry, frames);
    engine_free(&e);

    /* Master bypass is bit-identical to the dry render. */
    engine_init(&e, 44100);
    fx_test_pattern(&e);
    e.fx.on = 0;
    e.fx.drive_on = e.fx.mod_on = e.fx.delay_on = e.fx.reverb_on = 1;
    fx_test_render(&e, wet, frames);
    CHECK(memcmp(dry, wet, sizeof(float) * 2 * (size_t)frames) == 0,
          "master bypass is bit-identical");
    engine_free(&e);

    engine_init(&e, 44100);
    fx_test_pattern(&e);
    fx_test_render(&e, wet, frames);
    CHECK(memcmp(dry, wet, sizeof(float) * 2 * (size_t)frames) == 0,
          "all stages off is bit-identical");
    engine_free(&e);

    /* Every drive algorithm must alter the signal. */
    for (int type = 0; type < FX_DRIVE_COUNT; type++) {
        engine_init(&e, 44100);
        fx_test_pattern(&e);
        e.fx.drive_on = 1;
        e.fx.drive_type = type;
        if (type == FX_DRIVE_CRUSH) {
            e.fx.crush_bits = 4;
            e.fx.crush_down = 4;
        } else if (type == FX_DRIVE_OVERDRIVE) {
            e.fx.drive_amount = 90;
            e.fx.drive_mix = 100;
        } else {
            e.fx.comp_threshold = 10;
            e.fx.comp_ratio = 20;
            e.fx.comp_makeup = 100;
        }
        fx_test_render(&e, wet, frames);
        char msg[64];
        snprintf(msg, sizeof msg, "%s drive changes audio", DRIVE_NAMES[type]);
        CHECK(memcmp(dry, wet, sizeof(float) * 2 * (size_t)frames) != 0, msg);
        engine_free(&e);
    }

    /* Flanger and phaser are both selectable. */
    for (int type = 0; type < FX_MOD_COUNT; type++) {
        engine_init(&e, 44100);
        fx_test_pattern(&e);
        e.fx.mod_on = 1;
        e.fx.mod_type = type;
        e.fx.mod_depth = 50;
        e.fx.mod_mix = 50;
        fx_test_render(&e, wet, frames);
        char msg[64];
        snprintf(msg, sizeof msg, "%s modulation changes audio", MOD_NAMES[type]);
        CHECK(memcmp(dry, wet, sizeof(float) * 2 * (size_t)frames) != 0, msg);
        engine_free(&e);
    }

    /* The phaser at 50 % must be clearly audible, and its max setting must not
     * turn into a level boost / clipped overdrive. */
    double dry_e = 0.0, diff_e = 0.0;
    for (int i = 0; i < 2 * frames; i++) {
        double d = (double)dry[i] - (double)wet[i];
        dry_e += (double)dry[i] * (double)dry[i];
        diff_e += d * d;
    }
    CHECK(diff_e > dry_e * 0.004, "phaser at 50% is clearly audible");

    engine_init(&e, 44100);
    fx_test_pattern(&e);
    e.fx.mod_on = 1;
    e.fx.mod_type = FX_MOD_PHASER;
    e.fx.mod_rate_x100 = 500;
    e.fx.mod_depth = 100;
    e.fx.mod_fb = 90;
    e.fx.mod_mix = 100;
    fx_test_render(&e, wet, frames);
    double wet_e = 0.0;
    for (int i = 0; i < 2 * frames; i++)
        wet_e += (double)wet[i] * (double)wet[i];
    CHECK(wet_e < dry_e * 2.0, "phaser max level stays under control");
    engine_free(&e);

    /* Delay works free-running and tempo-synced. */
    engine_init(&e, 44100);
    fx_test_pattern(&e);
    e.fx.delay_on = 1;
    e.fx.delay_sync = 0;
    e.fx.delay_ms = 120;
    e.fx.delay_mix = 50;
    fx_test_render(&e, wet, frames);
    CHECK(memcmp(dry, wet, sizeof(float) * 2 * (size_t)frames) != 0,
          "free-running delay changes audio");
    engine_free(&e);

    engine_init(&e, 44100);
    fx_test_pattern(&e);
    e.fx.delay_on = 1;
    e.fx.delay_sync = 1;
    e.fx.delay_div = FX_DIV_8;
    e.fx.delay_mix = 50;
    fx_test_render(&e, wet, frames);
    CHECK(memcmp(dry, wet, sizeof(float) * 2 * (size_t)frames) != 0,
          "tempo-synced delay changes audio");
    engine_free(&e);

    engine_init(&e, 44100);
    fx_test_pattern(&e);
    e.fx.reverb_on = 1;
    e.fx.reverb_mix = 50;
    fx_test_render(&e, wet, frames);
    CHECK(memcmp(dry, wet, sizeof(float) * 2 * (size_t)frames) != 0,
          "reverb changes audio");
    engine_free(&e);

    free(dry);
    free(wet);

    /* Settings defaults, clamping and persistence. */
    char path[1200];
    snprintf(path, sizeof path, "%s/test-fx.txt", a->lib.conf_dir);
    FxSettings f, g;
    fx_defaults(&f);
    CHECK(f.on == 1 && f.crush_bits == 8 && f.delay_ms == 250 &&
          f.delay_div == FX_DIV_8 && f.drive_type == FX_DRIVE_CRUSH &&
          f.mod_type == FX_MOD_FLANGER,
          "effects defaults");
    CHECK(fx_delay_ms_for(1, 250, FX_DIV_4, 12000) == 500 &&
          fx_delay_ms_for(1, 250, FX_DIV_8, 12000) == 250 &&
          fx_delay_ms_for(1, 250, FX_DIV_16, 12000) == 125 &&
          fx_delay_ms_for(1, 250, FX_DIV_4T, 12000) == 333 &&
          fx_delay_ms_for(1, 250, FX_DIV_8T, 12000) == 167 &&
          fx_delay_ms_for(1, 250, FX_DIV_16T, 12000) == 83 &&
          fx_delay_ms_for(1, 250, FX_DIV_4D, 12000) == 750 &&
          fx_delay_ms_for(1, 250, FX_DIV_8D, 12000) == 375 &&
          fx_delay_ms_for(1, 250, FX_DIV_16D, 12000) == 188 &&
          fx_delay_ms_for(0, 250, FX_DIV_4, 12000) == 250,
          "delay divisions resolve at 120 BPM");
    f.drive_type = 99;
    f.mod_type = -1;
    f.crush_bits = 2;
    f.crush_down = 99;
    f.comp_ratio = 99;
    f.mod_rate_x100 = 999;
    f.delay_ms = 5;
    f.delay_div = 99;
    f.reverb_mix = 200;
    fx_clamp(&f);
    CHECK(f.drive_type == FX_DRIVE_COMPRESS && f.mod_type == FX_MOD_FLANGER &&
          f.crush_bits == 4 && f.crush_down == 32 && f.comp_ratio == 20 &&
          f.mod_rate_x100 == 500 && f.delay_ms == 20 &&
          f.delay_div == FX_DIV_16D && f.reverb_mix == 100,
          "effects values clamp");
    CHECK(fx_save_file(&f, path) == 0, "effects settings save");
    CHECK(fx_load_file(&g, path) == 0, "effects settings reload");
    CHECK(g.drive_type == f.drive_type && g.crush_bits == f.crush_bits &&
          g.comp_ratio == f.comp_ratio && g.mod_type == f.mod_type &&
          g.mod_rate_x100 == f.mod_rate_x100 && g.delay_ms == f.delay_ms &&
          g.delay_div == f.delay_div && g.reverb_mix == f.reverb_mix,
          "effects settings round-trip");
    remove(path);

    /* Old M9 FX files still load. */
    FILE *old = fopen(path, "w");
    if (old) {
        fputs("RG808FX1\nFX ON 1\nFX CRUSH 1 5 3\n"
              "FX FLANGER 1 60 40 20 70\n"
              "FX DELAY 1 300 25 60\n"
              "FX REVERB 1 40 60 35\n", old);
        fclose(old);
    }
    CHECK(fx_load_file(&g, path) == 0 && g.drive_type == FX_DRIVE_CRUSH &&
          g.crush_bits == 5 && g.crush_down == 3 &&
          g.mod_type == FX_MOD_FLANGER && g.mod_rate_x100 == 60 &&
          g.delay_sync == 0 && g.delay_ms == 300 &&
          g.reverb_room == 40,
          "old M9 effects file still loads");
    remove(path);
    CHECK(fx_load_file(&g, path) == -1 && g.crush_bits == 8,
          "missing effects file keeps defaults");

    /* Per-pattern persistence: save a pattern with an unusual chain. */
    char ppath[1200];
    snprintf(ppath, sizeof ppath, "%s/test-fx-pattern.txt", a->lib.conf_dir);
    Engine pe;
    engine_init(&pe, 44100);
    pe.fx.on = 1;
    pe.fx.drive_on = 1;
    pe.fx.drive_type = FX_DRIVE_OVERDRIVE;
    pe.fx.drive_amount = 77;
    pe.fx.mod_on = 1;
    pe.fx.mod_type = FX_MOD_PHASER;
    pe.fx.mod_depth = 65;
    pe.fx.delay_on = 1;
    pe.fx.delay_sync = 1;
    pe.fx.delay_div = FX_DIV_16D;
    pe.fx.reverb_on = 1;
    pe.fx.reverb_room = 81;
    CHECK(pattern_save_file(&pe, ppath) == 0, "pattern saves its effects");
    Engine pl;
    engine_init(&pl, 44100);
    CHECK(pattern_load_file(&pl, ppath) == 0, "pattern with effects loads");
    FxSettings cap;
    fx_capture(&cap, &pl);
    CHECK(cap.drive_type == FX_DRIVE_OVERDRIVE && cap.drive_amount == 77 &&
          cap.mod_type == FX_MOD_PHASER && cap.mod_depth == 65 &&
          cap.delay_sync == 1 && cap.delay_div == FX_DIV_16D &&
          cap.reverb_room == 81,
          "pattern effects round-trip");
    engine_free(&pl);
    engine_free(&pe);
    remove(ppath);

    /* A legacy pattern without FX lines gets the global fallback. */
    FxSettings fb;
    fx_defaults(&fb);
    fb.drive_on = 1;
    fb.drive_type = FX_DRIVE_COMPRESS;
    fb.comp_ratio = 12;
    fb.mod_on = 1;
    fb.mod_type = FX_MOD_PHASER;
    fb.delay_sync = 1;
    fb.delay_div = FX_DIV_4D;
    fx_set_fallback(&fb);
    FILE *lf = fopen(ppath, "w");
    if (lf) { fputs("RG808P1\nBPM 120.00\n", lf); fclose(lf); }
    engine_init(&pl, 44100);
    CHECK(pattern_load_file(&pl, ppath) == 0, "legacy pattern loads");
    fx_capture(&cap, &pl);
    CHECK(cap.drive_on == 1 && cap.drive_type == FX_DRIVE_COMPRESS &&
          cap.comp_ratio == 12 && cap.mod_type == FX_MOD_PHASER &&
          cap.delay_sync == 1 && cap.delay_div == FX_DIV_4D,
          "legacy pattern uses fallback effects");
    engine_free(&pl);
    remove(ppath);
    fx_set_fallback(&def);

    /* FX page actions: A toggles headers, left/right adjusts and clamps. */
    fx_apply(&a->eng, &def);
    a->mode = MODE_FX;
    int rows[24];
    int n = fx_visible_rows(&a->eng, rows);
    int idx = 0;
    for (int i = 0; i < n; i++) if (rows[i] == FXR_DRIVE_ON) idx = i;
    a->fx_sel = idx;
    act(a, ACT_CONFIRM);
    CHECK(a->eng.fx.drive_on == 1, "A enables the drive stage");
    a->eng.fx.crush_bits = 16;
    n = fx_visible_rows(&a->eng, rows);
    idx = 0;
    for (int i = 0; i < n; i++) if (rows[i] == FXR_CRUSH_BITS) idx = i;
    a->fx_sel = idx;
    act(a, ACT_RIGHT);
    CHECK(a->eng.fx.crush_bits == 16, "bit depth clamps at 16");
    act(a, ACT_LEFT);
    CHECK(a->eng.fx.crush_bits == 15, "left/right adjusts a value");
    a->eng.fx.delay_sync = 0;
    a->eng.fx.delay_ms = 4000;
    n = fx_visible_rows(&a->eng, rows);
    idx = 0;
    for (int i = 0; i < n; i++) if (rows[i] == FXR_DELAY_TIME) idx = i;
    a->fx_sel = idx;
    act(a, ACT_RIGHT);
    CHECK(a->eng.fx.delay_ms == 4000, "delay time clamps at 4000 ms");
    a->eng.fx.delay_sync = 1;
    a->eng.fx.delay_div = FX_DIV_16D;
    n = fx_visible_rows(&a->eng, rows);
    idx = 0;
    for (int i = 0; i < n; i++) if (rows[i] == FXR_DELAY_TIME) idx = i;
    a->fx_sel = idx;
    act(a, ACT_RIGHT);
    CHECK(a->eng.fx.delay_div == FX_DIV_4, "delay divisions wrap");
    a->mode = MODE_EDIT;

    /* Leaving song playback restores the live pattern's chain. */
    FxSettings live_fx, song_fx;
    fx_capture(&live_fx, &a->eng);
    a->edit_fx = live_fx;
    a->edit_fx_valid = 1;
    song_fx = live_fx;
    song_fx.crush_bits = 4;
    fx_apply(&a->eng, &song_fx);
    stop_playback(a);
    fx_capture(&cap, &a->eng);
    CHECK(a->edit_fx_valid == 0 && cap.crush_bits == live_fx.crush_bits,
          "song stop restores the live effects chain");

    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}

static float test_peak(const float *buf, int frames)
{
    float peak = 0.0f;
    for (int i = 0; i < frames * 2; i++) {
        float v = buf[i] < 0.0f ? -buf[i] : buf[i];
        if (v > peak) peak = v;
    }
    return peak;
}

/* Headless performance-mute checks (`--test-mute`). */
static int test_mute_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    static float test_sample[44100];
    for (int i = 0; i < 44100; i++)
        test_sample[i] = (i % 100 < 50) ? 0.5f : -0.5f;

    float buf[2048 * 2];
    Engine e;
    engine_init(&e, 44100);
    for (int t = 0; t < N_TRACKS; t++) {
        for (int s = 0; s < N_STEPS; s++)
            e.lvl[t][s] = e.rch[t][s] = 0;
        e.sample_data[t] = test_sample;
        e.sample_len[t] = 44100;
    }
    e.bpm_x100 = 12000;
    e.lvl[0][0] = LVL_ACC;
    e.playing = 1;
    engine_restart(&e);
    engine_mix(&e, buf, 2048);
    CHECK(test_peak(buf, 2048) > 0.001f, "unmuted track produces audio");

    e.playing = 0;
    e.mute[0] = 1;
    e.mute_kill_mask |= 1u << 0;      /* same as the UI: cut the ringing hit */
    engine_restart(&e);
    e.playing = 1;
    engine_mix(&e, buf, 2048);
    CHECK(test_peak(buf, 2048) < 0.0001f, "muted track is silent");

    /* Auditioning must still work while the track is muted. */
    e.preview_track = 0;
    engine_preview(&e, 0, 0, RCH_OFF, LVL_ON);
    engine_mix(&e, buf, 2048);
    CHECK(test_peak(buf, 2048) > 0.001f, "preview sounds while muted");

    /* Mute-on must cut a voice already ringing, not just skip new hits. */
    e.playing = 0;
    e.mute[0] = 0;
    engine_restart(&e);
    e.playing = 1;
    engine_mix(&e, buf, 512);
    e.mute[0] = 1;
    e.mute_kill_mask |= 1u << 0;
    engine_mix(&e, buf, 256);
    CHECK(test_peak(buf, 256) < 0.0001f, "mute cuts ringing voices");

    e.playing = 0;
    e.mute[0] = 0;
    e.mute_kill_mask = 0;
    engine_restart(&e);
    e.playing = 1;
    engine_mix(&e, buf, 2048);
    CHECK(test_peak(buf, 2048) > 0.001f, "unmute restores audio");

    /* A 4x roll needs four live voices; a lower cap cuts the roll short. */
    e.playing = 0;
    for (int s = 0; s < N_STEPS; s++) e.lvl[0][s] = e.rch[0][s] = 0;
    e.lvl[0][0] = LVL_ON;
    e.rch[0][0] = RCH_4;
    for (int i = 0; i < MAX_VOICES; i++) { e.voices[i].data = NULL; e.voices[i].delay = 0; }
    engine_restart(&e);
    e.playing = 1;
    for (int n = 0; n < 4; n++) engine_mix(&e, buf, 2048);
    int track_voices = 0;
    for (int i = 0; i < MAX_VOICES; i++)
        if (e.voices[i].data && e.voices[i].track == 0) track_voices++;
    CHECK(track_voices == 4, "a 4x roll keeps four voices");
    e.playing = 0;
    engine_free(&e);

    /* The same flag must gate song playback, not only the live pattern. */
    SongSet *set = calloc(1, sizeof *set);
    if (set) {
        Engine s;
        engine_init(&s, 44100);
        pattern_default_snapshot(&set->pat[0]);
        set->count = 1;
        set->pat[0].bpm_x100 = 12000;
        set->pat[0].length = N_STEPS;
        set->pat[0].lvl[0][0] = LVL_ACC;
        set->pat[0].sample[0] = test_sample;
        set->pat[0].sample_len[0] = 44100;
        s.mute[0] = 1;
        engine_song_start(&s, set, 0, 0);
        engine_restart(&s);
        engine_mix(&s, buf, 2048);
        CHECK(test_peak(buf, 2048) < 0.0001f, "muted track is silent in a song");
        s.mute[0] = 0;
        engine_restart(&s);
        engine_mix(&s, buf, 2048);
        CHECK(test_peak(buf, 2048) > 0.001f, "unmute restores song audio");
        engine_song_stop(&s);
        engine_free(&s);
        free(set);
    } else {
        CHECK(0, "song test buffer");
    }

    /* A muted track must stay muted in the exported WAV. */
    {
        SongSet *es = calloc(1, sizeof *es);
        char p_full[1200], p_muted[1200], p_incl[1200];
        if (es) {
            pattern_default_snapshot(&es->pat[0]);
            es->count = 1;
            es->pat[0].bpm_x100 = 12000;
            es->pat[0].length = N_STEPS;
            es->pat[0].lvl[0][0] = LVL_ACC;
            es->pat[0].lvl[1][0] = LVL_ACC;
            for (int t = 0; t < N_TRACKS; t++) {
                es->pat[0].sample[t] = test_sample;
                es->pat[0].sample_len[t] = 44100;
            }
            snprintf(p_full, sizeof p_full, "%s/mute-export-full.wav", a->lib.conf_dir);
            snprintf(p_muted, sizeof p_muted, "%s/mute-export-muted.wav", a->lib.conf_dir);
            snprintf(p_incl, sizeof p_incl, "%s/mute-export-incl.wav", a->lib.conf_dir);

            int fx_was = a->eng.fx.on;
            a->eng.fx.on = 0;                 /* dry export: no FX in the way */
            a->export_include_muted = 0;
            a->eng.mute[0] = a->eng.mute[1] = 0;
            render_song_wav(a, es, p_full, 0);
            a->eng.mute[1] = 1;
            render_song_wav(a, es, p_muted, 0);
            a->export_include_muted = 1;
            render_song_wav(a, es, p_incl, 0);
            a->export_include_muted = 0;
            a->eng.mute[1] = 0;
            a->eng.fx.on = fx_was;

            float pf = wav_peak(p_full);
            float pm = wav_peak(p_muted);
            float pi = wav_peak(p_incl);
            CHECK(pf > 0.01f, "the export contains both tracks");
            CHECK(pm < pf * 0.75f, "a muted track is silent in the export");
            CHECK(pm > pf * 0.25f, "the unmuted track stays in the export");
            CHECK(pi > pf * 0.95f && pi < pf * 1.05f,
                  "the muted tracks can be included on request");
            remove(p_full); remove(p_muted); remove(p_incl);
        } else {
            CHECK(0, "export mute test buffer");
        }
        free(es);
    }

    /* UI/action wiring: Y mutes in the sequencer but still auditions in KIT. */
    Engine *ue = &a->eng;
    a->mode = MODE_EDIT;
    a->cur_track = 5;
    ue->mute[5] = 0;
    ue->mute_kill_mask = 0;
    act(a, ACT_MUTE);
    CHECK(ue->mute[5] == 1, "Y mutes the selected track");
    CHECK((ue->mute_kill_mask & (1u << 5)) != 0, "mute requests a voice cut");
    act(a, ACT_MUTE);
    CHECK(ue->mute[5] == 0, "Y unmutes the selected track");

    a->mode = MODE_RCH;
    a->cur_track = 0;
    a->cur_step = 0;
    ue->mute[0] = 0;
    ue->preview_track = 0;
    ue->sample_data[0] = test_sample;
    ue->sample_len[0] = 44100;
    act(a, ACT_MUTE);
    CHECK(ue->mute[0] == 0, "Y does not mute outside the sequencer");
    CHECK(ue->preview_track == 1, "Y still auditions in RATCHET mode");
    ue->preview_track = 0;

    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}

static int joy_covered_by_controller(SDL_JoystickID which)
{
    return SDL_GameControllerFromInstanceID(which) != NULL;
}

static int saw_dpad_buttons = 0;   /* controller exposes dpad buttons -> ignore dpad-as-axis */

/* If the controller mapping binds dpad buttons, axis-based dpad echoes
 * (some sunxi mappings carry leftx/lefty AND dpup from one hat) must be
 * ignored up front, not just after the first press. */
static void gc_note_mapping(SDL_GameController *gc)
{
    if (!gc) return;
    char *map = SDL_GameControllerMapping(gc);
    if (map) {
        if (strstr(map, "dpup:") || strstr(map, "dpleft:")) saw_dpad_buttons = 1;
        SDL_free(map);
    }
}

/* L1 + X opens the pitch page, L1 + B the slice page. */
static void open_slice_page(App *a);

static int shortcut_face_button(App *a, int face)
{
    if (a->sh_suppress || !shortcuts_enabled(a)) return 0;
    if (active_shoulder(a) != SH_L1) return 0;
    if (face != RGFACE_X && face != RGFACE_B) return 0;
    if (a->eng.song_playing) stop_playback(a);
    if (face == RGFACE_X)
        a->mode = MODE_PITCH;
    else
        open_slice_page(a);
    a->sh_suppress = 1;               /* hint hides until the shoulder is up */
    a->shortcut_until = 0;
    return 1;
}

static void handle_key(App *a, SDL_Keycode k)
{
    a->hold_accel = 1;              /* keyboard taps never accelerate */
    if (shortcut_face_button(a, k == SDLK_c ? RGFACE_X
                             : k == SDLK_x ? RGFACE_B : -1)) return;
    if (punch_enabled(a)) {
        int eff = punch_for_key(k);
        if (eff >= 0) { punch_press(a, eff); return; }
    }
    switch (k) {
    case SDLK_UP: case SDLK_w:     input_dir(a, ACT_UP); break;
    case SDLK_DOWN: case SDLK_s:   input_dir(a, ACT_DOWN); break;
    case SDLK_LEFT: case SDLK_a:   input_dir(a, ACT_LEFT); break;
    case SDLK_RIGHT: case SDLK_d:  input_dir(a, ACT_RIGHT); break;
    case SDLK_z: case SDLK_RETURN:
        if (a->mode == MODE_EDIT) edit_a_down(a);
        else act(a, ACT_CONFIRM);
        break;
    case SDLK_x:                   act(a, (a->mode == MODE_EDIT || a->mode == MODE_RCH) ? ACT_CLEAR : ACT_BACK); break;
    case SDLK_c:                   act(a, ACT_HEAR); break;
    case SDLK_y:                   act(a, ACT_MUTE); break;
    case SDLK_SPACE:               act(a, ACT_PLAY); break;
    case SDLK_m: case SDLK_ESCAPE: act(a, ACT_MENU); break;
    case SDLK_BACKSPACE:           act(a, a->mode == MODE_RENAME ? ACT_HEAR : ACT_BACK); break;
    case SDLK_LEFTBRACKET:         act(a, ACT_TEMPO_DOWN); break;
    case SDLK_RIGHTBRACKET:        act(a, ACT_TEMPO_UP); break;
    case SDLK_1:                   handle_shoulder(a, SH_L1, 1); break;
    case SDLK_2:                   handle_shoulder(a, SH_L2, 1); break;
    case SDLK_3:                   handle_shoulder(a, SH_R1, 1); break;
    case SDLK_4:                   handle_shoulder(a, SH_R2, 1); break;
    case SDLK_q:                   a->quit = 1; break;
    default: break;
    }
}

static void handle_key_up(App *a, SDL_Keycode k)
{
    int eff = punch_for_key(k);
    if (eff >= 0 && (punch_enabled(a) || a->punch_held >= 0))
        punch_release_effect(a, eff);

    switch (k) {
    case SDLK_UP: case SDLK_w:
        punch_release_effect(a, punch_for_dir(ACT_UP)); break;
    case SDLK_DOWN: case SDLK_s:
        punch_release_effect(a, punch_for_dir(ACT_DOWN)); break;
    case SDLK_LEFT: case SDLK_a:
        punch_release_effect(a, punch_for_dir(ACT_LEFT)); break;
    case SDLK_RIGHT: case SDLK_d:
        punch_release_effect(a, punch_for_dir(ACT_RIGHT)); break;
    case SDLK_z: case SDLK_RETURN:
        edit_a_up(a); break;
    case SDLK_1: handle_shoulder(a, SH_L1, 0); break;
    case SDLK_2: handle_shoulder(a, SH_L2, 0); break;
    case SDLK_3: handle_shoulder(a, SH_R1, 0); break;
    case SDLK_4: handle_shoulder(a, SH_R2, 0); break;
    default: break;
    }
}

static void handle_gc_button(App *a, int button, int down)
{
    if (button == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) {
        handle_shoulder(a, SH_L1, down);
        return;
    }
    if (button == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) {
        handle_shoulder(a, SH_R1, down);
        return;
    }

    if (punch_enabled(a)) {
        int eff = punch_for_gc_button(button);
        if (eff >= 0) {
            if (down) punch_press(a, eff);
            else      punch_release_effect(a, eff);
            return;
        }
    }

    if (down && shortcut_face_button(a,
            button == SDL_CONTROLLER_BUTTON_X ? RGFACE_X :
            button == SDL_CONTROLLER_BUTTON_B ? RGFACE_B : -1)) return;

    if (down) {
        switch (button) {
        case SDL_CONTROLLER_BUTTON_A:
            if (a->mode == MODE_EDIT) edit_a_down(a);
            else act(a, ACT_CONFIRM);
            break;
        case SDL_CONTROLLER_BUTTON_B: act(a, (a->mode == MODE_EDIT || a->mode == MODE_RCH) ? ACT_CLEAR : ACT_BACK); break;
        case SDL_CONTROLLER_BUTTON_X: act(a, ACT_HEAR); break;
        case SDL_CONTROLLER_BUTTON_Y: act(a, ACT_MUTE); break;
        case SDL_CONTROLLER_BUTTON_START: act(a, ACT_PLAY); break;
        case SDL_CONTROLLER_BUTTON_BACK: act(a, ACT_MENU); break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP: case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
            saw_dpad_buttons = 1;
            dpad_press(a, dir_action(button));
            break;
        default: break;
        }
    } else {
        switch (button) {
        case SDL_CONTROLLER_BUTTON_A:
            edit_a_up(a);
            break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP: case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
            dpad_release(a, dir_action(button));
            punch_release_effect(a, punch_for_dir(dir_action(button)));
            break;
        default: break;
        }
    }
}

static void handle_joy_button(App *a, int button, int down)
{
    /* raw fallback: buttons 4/5 are the L1/R1 shoulders on the SP mapping */
    if (button == 4) { handle_shoulder(a, SH_L1, down); return; }
    if (button == 5) { handle_shoulder(a, SH_R1, down); return; }

    if (punch_enabled(a)) {
        int eff = punch_for_raw_button(button);
        if (eff >= 0) {
            if (down) punch_press(a, eff);
            else      punch_release_effect(a, eff);
            return;
        }
    }
    if (down && shortcut_face_button(a, button == 2 ? RGFACE_X :
            button == 1 ? RGFACE_B : -1)) return;   /* L1 + X / L1 + B */

    /* dpad via raw buttons: press/release with hold-repeat */
    if (button >= 11 && button <= 14) {
        int ad = button == 11 ? ACT_UP : button == 12 ? ACT_DOWN
               : button == 13 ? ACT_LEFT : ACT_RIGHT;
        if (down) dpad_press(a, ad); else dpad_release(a, ad);
        return;
    }

    if (!down) {
        if (button == 0) edit_a_up(a);
        return;
    }

    switch (button) {
    case 0:
        if (a->mode == MODE_EDIT) edit_a_down(a);
        else act(a, ACT_CONFIRM);
        break;                               /* A */
    case 1: act(a, (a->mode == MODE_EDIT || a->mode == MODE_RCH) ? ACT_CLEAR : ACT_BACK); break;  /* B */
    case 2: act(a, ACT_HEAR); break;          /* X */
    case 3: act(a, ACT_MUTE); break;          /* Y */
    case 6: act(a, ACT_MENU); break;          /* SELECT */
    case 7: act(a, ACT_PLAY); break;          /* START */
    case 8: case 9: a->quit = 1; break;       /* HOLD etc. -> quit */
    default: break;
    }
}

static void handle_joy_hat(App *a, int hat, int dir)
{
    if (hat != 0) return;
    if (saw_dpad_buttons) return;

    if (punch_enabled(a)) {
        if (dir == SDL_HAT_CENTERED) { punch_release_all(a); return; }
        int eff = (dir & SDL_HAT_UP)    ? PUNCH_LOOP_16
                : (dir & SDL_HAT_DOWN)  ? PUNCH_LOOP_32
                : (dir & SDL_HAT_LEFT)  ? PUNCH_LOOP_4
                : (dir & SDL_HAT_RIGHT) ? PUNCH_LOOP_8 : -1;
        if (eff >= 0) {
            if (a->punch_held >= 0 && a->punch_held != eff) punch_release_all(a);
            punch_press(a, eff);
        }
        return;
    }

    if (dir == SDL_HAT_CENTERED) {
        held_dir = 0;
        a->hold_accel = 1;
        return;
    }
    if (dir & SDL_HAT_UP)         dpad_press(a, ACT_UP);
    else if (dir & SDL_HAT_DOWN)  dpad_press(a, ACT_DOWN);
    else if (dir & SDL_HAT_LEFT)  dpad_press(a, ACT_LEFT);
    else if (dir & SDL_HAT_RIGHT) dpad_press(a, ACT_RIGHT);
}

static void handle_trigger_axis(App *a, int sh, int val)
{
    if (!a->sh_held[sh] && val > 6000)
        handle_shoulder(a, sh, 1);
    else if (a->sh_held[sh] && val < 3000)
        handle_shoulder(a, sh, 0);
}

static void handle_joy_axis(App *a, int axis, int val)
{
    static int dir[2] = { 0, 0 };

    /* L2/R2 are the trigger axes on SDL's game-controller API and on most
     * raw Linux mappings; handle them before the stick/dpad filter. */
    if (axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT) {
        handle_trigger_axis(a, SH_L2, val);
        return;
    }
    if (axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
        handle_trigger_axis(a, SH_R2, val);
        return;
    }

    if (axis > 1) return;
    if (saw_dpad_buttons) return;
    int nd = 0;
    if (val > 12000) nd = 1;
    else if (val < -12000) nd = -1;

    if (punch_enabled(a)) {
        int e1 = punch_for_dir(axis == 0 ? ACT_LEFT : ACT_UP);
        int e2 = punch_for_dir(axis == 0 ? ACT_RIGHT : ACT_DOWN);
        if (nd == 0) {
            if (a->punch_held == e1 || a->punch_held == e2) punch_release_all(a);
            return;
        }
        int eff = punch_for_dir(axis == 0
                                ? (nd > 0 ? ACT_RIGHT : ACT_LEFT)
                                : (nd > 0 ? ACT_DOWN : ACT_UP));
        if (eff >= 0) {
            if (a->punch_held >= 0 && a->punch_held != eff) punch_release_all(a);
            punch_press(a, eff);
        }
        return;
    }

    if (nd == dir[axis]) return;
    dir[axis] = nd;
    if (!nd) return;
    if (axis == 0) input_dir(a, nd > 0 ? ACT_RIGHT : ACT_LEFT);
    else           input_dir(a, nd > 0 ? ACT_DOWN : ACT_UP);
}

/* Headless sampler checks (`--test-sampler`). */
static int test_sampler_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    char root[1200], sub[1220], wa[1220], wb[1240], pat[1240];
    snprintf(root, sizeof root, "%s/sampler-assets", a->lib.conf_dir);
#ifdef _WIN32
    _mkdir(root);
    snprintf(sub, sizeof sub, "%s/sub", root);
    _mkdir(sub);
#else
    mkdir(root, 0755);
    snprintf(sub, sizeof sub, "%s/sub", root);
    mkdir(sub, 0755);
#endif
    snprintf(wa, sizeof wa, "%s/a.wav", root);
    snprintf(wb, sizeof wb, "%s/b.wav", sub);
    snprintf(pat, sizeof pat, "%s/sampler-test.txt", root);

    static float frames[1000 * 2];
    for (int i = 0; i < 1000 * 2; i++) frames[i] = (i & 1) ? 0.25f : -0.25f;
    CHECK(wav_write_stereo16(wa, frames, 1000, 44100) == 0, "test WAV writes");
    CHECK(wav_write_stereo16(wb, frames, 1000, 44100) == 0, "nested test WAV writes");

    SampleBank bank;
    samplebank_init(&bank, 44100, 16, 4u * 1024u * 1024u);
    int idx = samplebank_load(&bank, root, "a.wav");
    int len = 0;
    const float *data = samplebank_data(&bank, idx, &len);
    CHECK(idx >= 0 && data && len == 1000, "sample bank loads a WAV");
    CHECK(samplebank_find(&bank, "a.wav") == idx, "sample bank caches by path");
    CHECK(samplebank_load(&bank, root, "missing.wav") < 0, "missing sample is rejected");
    CHECK(samplebank_load(&bank, root, "../a.wav") < 0, "path escape is rejected");
    samplebank_clear(&bank);

    SampleDirEntry entries[SAMPLE_LIST_MAX];
    int n = sampler_list_dir(root, "", entries, SAMPLE_LIST_MAX);
    CHECK(n == 2 && entries[0].is_dir && !strcmp(entries[0].name, "sub"),
          "browser lists directories before files");
    n = sampler_list_dir(root, "sub", entries, SAMPLE_LIST_MAX);
    CHECK(n == 2 && entries[0].is_dir && !strcmp(entries[0].name, ".."),
          "subdirectory lists the parent entry first");
    CHECK(n == 2 && !strcmp(entries[1].name, "b.wav"), "nested WAV is listed");

    snprintf(a->assets_root, sizeof a->assets_root, "%s", root);
    snprintf(a->eng.sample_path[0], sizeof a->eng.sample_path[0], "%s", "a.wav");
    sampler_live_reload(a);
    CHECK(a->eng.sample_data[0] != NULL && a->eng.sample_len[0] == 1000,
          "live pattern sample loads into the engine");

    a->cur_track = 0;
    a->sample_dir[0] = 0;
    a->sample_sel = 0;
    sample_browser_open(a);
    for (int i = 0; i < a->sample_count; i++)
        if (!strcmp(a->sample_list[i].name, "sub")) a->sample_sel = i;
    sample_browser_enter(a);
    CHECK(!strcmp(a->sample_dir, "sub"), "sample browser enters a directory");
    a->sample_sel = 1;                       /* ".." then b.wav */
    sample_browser_enter(a);
    CHECK(!strcmp(a->eng.sample_path[0], "sub/b.wav") &&
          a->eng.sample_data[0] != NULL,
          "sample browser assigns a nested WAV to the track");

    Engine r;
    engine_init(&r, 44100);
    snprintf(r.sample_path[2], sizeof r.sample_path[2], "%s", "sub/b.wav");
    CHECK(pattern_save_file(&r, pat) == 0, "sampler pattern saves");
    Engine q;
    engine_init(&q, 44100);
    CHECK(pattern_load_file(&q, pat) == 0 &&
          !strcmp(q.sample_path[2], "sub/b.wav"),
          "sampler path round-trips through the pattern file");
    engine_free(&r);
    engine_free(&q);

    SongSet *set = calloc(1, sizeof *set);
    if (set) {
        samplebank_init(&bank, 44100, 16, 4u * 1024u * 1024u);
        set->count = 1;
        pattern_default_snapshot(&set->pat[0]);
        snprintf(set->pat[0].sample_path[0], SAMPLE_PATH_MAX, "%s", "a.wav");
        CHECK(song_load_samples(set, &bank, root, NULL) == 0 &&
              set->pat[0].sample[0] != NULL,
              "song snapshot resolves its sample bank");
        samplebank_clear(&bank);
        free(set);
    } else {
        CHECK(0, "song sampler test allocation");
    }

    remove(wa);
    remove(wb);
    remove(pat);
#ifdef _WIN32
    _rmdir(sub);
    _rmdir(root);
#else
    rmdir(sub);
    rmdir(root);
#endif

    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}

/* Headless punch-in checks (`--test-punch`). */
static int test_punch_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    CHECK(perf_fx_selftest(44100) == 0, "punch FX DSP self-test");

    float *buf = malloc(sizeof(float) * 2 * 512);
    if (!buf) { CHECK(0, "punch test buffer"); SDL_Quit(); return 1; }

    Engine e;
    engine_init(&e, 44100);
    e.bpm_x100 = 12000;
    for (int t = 0; t < N_TRACKS; t++)
        for (int s = 0; s < N_STEPS; s++)
            e.lvl[t][s] = e.rch[t][s] = 0;
    e.lvl[0][0] = LVL_ON;
    e.playing = 1;
    engine_restart(&e);
    engine_mix(&e, buf, 256);                 /* step 0 fires */
    engine_punch_trigger(&e, PUNCH_LOOP_4);
    engine_mix(&e, buf, 256);
    CHECK(engine_punch_active(&e) == -1 &&
          engine_punch_pending(&e) == PUNCH_LOOP_4,
          "punch waits for the next 16th boundary");
    for (int n = 0; n < 13; n++) engine_mix(&e, buf, 512);
    CHECK(engine_punch_active(&e) == PUNCH_LOOP_4,
          "punch starts on the next 16th");
    engine_punch_release(&e);
    for (int n = 0; n < 8; n++) engine_mix(&e, buf, 512);
    CHECK(engine_punch_active(&e) == -1,
          "punch release returns to live audio");
    engine_free(&e);

    /* Song playback uses the same step-boundary quantization. */
    SongSet *set = calloc(1, sizeof *set);
    if (set) {
        Engine s;
        engine_init(&s, 44100);
        pattern_default_snapshot(&set->pat[0]);
        set->count = 1;
        set->pat[0].bpm_x100 = 12000;
        set->pat[0].lvl[0][0] = LVL_ON;
        engine_song_start(&s, set, 0, 0);
        engine_restart(&s);
        engine_mix(&s, buf, 256);
        engine_punch_trigger(&s, PUNCH_LOOP_8);
        engine_mix(&s, buf, 256);
        CHECK(engine_punch_pending(&s) == PUNCH_LOOP_8,
              "song punch waits for the next 16th");
        for (int n = 0; n < 13; n++) engine_mix(&s, buf, 512);
        CHECK(engine_punch_active(&s) == PUNCH_LOOP_8,
              "song punch starts on the next 16th");
        engine_punch_release(&s);
        engine_song_stop(&s);
        engine_free(&s);
        free(set);
    } else {
        CHECK(0, "song punch test buffer");
    }

    /* Input layer: R1 + face button, one at a time, release, no mute leak. */
    a->mode = MODE_EDIT;
    a->punch_held = -1;
    a->eng.mute[0] = 0;
    handle_shoulder(a, SH_R1, 1);
    handle_gc_button(a, SDL_CONTROLLER_BUTTON_A, 1);
    CHECK(a->punch_held == PUNCH_REWIND &&
          engine_punch_pending(&a->eng) == PUNCH_REWIND,
          "R1+A triggers rewind");
    handle_gc_button(a, SDL_CONTROLLER_BUTTON_B, 1);
    CHECK(a->punch_held == PUNCH_REWIND,
          "second punch press is ignored while one is held");
    handle_gc_button(a, SDL_CONTROLLER_BUTTON_A, 0);
    CHECK(a->punch_held < 0, "releasing the face button releases the punch");
    handle_shoulder(a, SH_R1, 0);

    a->punch_held = -1;
    a->eng.mute[0] = 0;
    handle_shoulder(a, SH_R1, 1);
    handle_gc_button(a, SDL_CONTROLLER_BUTTON_Y, 1);
    CHECK(a->eng.mute[0] == 0 &&
          engine_punch_pending(&a->eng) == PUNCH_PHONE,
          "R1+Y triggers phone without muting");
    handle_gc_button(a, SDL_CONTROLLER_BUTTON_Y, 0);
    handle_shoulder(a, SH_R1, 0);

    a->mode = MODE_EDIT;
    a->punch_held = -1;
    handle_shoulder(a, SH_R1, 1);
    input_dir(a, ACT_LEFT);
    CHECK(engine_punch_pending(&a->eng) == PUNCH_LOOP_4,
          "R1+Left triggers the 1/4 punch loop");
    handle_shoulder(a, SH_R1, 0);
    CHECK(engine_punch_pending(&a->eng) < 0,
          "releasing R1 cancels a pending punch");

    free(buf);
    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}

/* Headless pitch checks (`--test-pitch`). */
static int test_pitch_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    CHECK(pitch_selftest(44100) == 0, "pitch DSP self-test");

    /* Page actions: one semitone per tap, an octave on left/right, clamped. */
    a->cur_track = 3;
    ViewCtx v = view_ctx(a);
    v.track = 3;
    a->eng.pitch[3] = 0;
    CHECK(rg_pitch_page_action(&v, RGV_UP) == 1 && a->eng.pitch[3] == 1,
          "up moves one semitone");
    CHECK(rg_pitch_page_action(&v, RGV_RIGHT) == 1 && a->eng.pitch[3] == 13,
          "right moves an octave");
    rg_pitch_page_action(&v, RGV_RIGHT);
    rg_pitch_page_action(&v, RGV_RIGHT);
    CHECK(a->eng.pitch[3] == PITCH_MAX, "the interval stops at +24");
    CHECK(rg_pitch_page_action(&v, RGV_RIGHT) == 0,
          "a clamped action reports no change");
    for (int i = 0; i < 5; i++) rg_pitch_page_action(&v, RGV_LEFT);
    CHECK(a->eng.pitch[3] == PITCH_MIN, "the interval stops at -24");
    a->eng.pitch[3] = 0;

    /* Persistence: per-track PIT lines, legacy files stay untouched. */
    char path[1200];
    snprintf(path, sizeof path, "%s/pitch-test.txt", a->lib.conf_dir);
    for (int t = 0; t < N_TRACKS; t++) a->eng.pitch[t] = 0;
    a->eng.pitch[0] = -7;
    a->eng.pitch[5] = 24;
    CHECK(pattern_save_file(&a->eng, path) == 0, "a pitched pattern saves");
    Engine r;
    engine_init(&r, 44100);
    CHECK(pattern_load_file(&r, path) == 0, "a pitched pattern loads");
    CHECK(r.pitch[0] == -7 && r.pitch[5] == 24 && r.pitch[1] == 0,
          "pitch round-trips per track");

    FILE *f = fopen(path, "r");
    if (f) {
        char line[512];
        int saw = 0;
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "PIT ", 4) && strstr(line, "-7")) saw = 1;
        fclose(f);
        CHECK(saw, "PIT lines are written in the pattern file");
    } else {
        CHECK(0, "pitch pattern reopens");
    }

    f = fopen(path, "w");
    if (f) {                                  /* legacy file + a clamped value */
        fprintf(f, "%s\nBPM 120.00\nPIT 01 -99\nPIT 02 99\n", machine_pattern_magic());
        fprintf(f, "01 1000000000000000\n02 1000000000000000\n");
        fclose(f);
        Engine q;
        engine_init(&q, 44100);
        CHECK(pattern_load_file(&q, path) == 0, "a legacy file with PIT loads");
        CHECK(q.pitch[0] == PITCH_MIN && q.pitch[1] == PITCH_MAX,
              "PIT values are clamped on load");
        CHECK(q.pitch[2] == 0, "tracks without a PIT line stay unpitched");
        engine_free(&q);
    } else {
        CHECK(0, "pitch pattern writes");
    }
    remove(path);
    engine_free(&r);

    /* A song bar carries its own interval into the snapshot. */
    {
        char slot_path[1200];
        snprintf(slot_path, sizeof slot_path, "%s/001.txt", a->lib.pat_dir);
        for (int t = 0; t < N_TRACKS; t++) a->eng.pitch[t] = 0;
        a->eng.pitch[4] = -5;
        if (pattern_save_file(&a->eng, slot_path) == 0) {
            a->lib.exists[0] = 1;
            PatternSnapshot s;
            if (pattern_load_snapshot(&a->lib, 1, &s) == 0)
                CHECK(s.pitch[4] == -5 && s.pitch[0] == 0,
                      "a loaded slot carries its interval into the snapshot");
            else
                CHECK(0, "the pitched slot loads");
        } else {
            CHECK(0, "the pitched slot saves");
        }
        remove(slot_path);
        for (int t = 0; t < N_TRACKS; t++) a->eng.pitch[t] = 0;
    }

    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}

/* Headless slice checks (`--test-trim`). */
static int test_trim_run(App *a)
{
    int fails = 0;
    SDL_Init(SDL_INIT_TIMER);

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    /* Percentage -> frame mapping. */
    int start = -1, count = -1;
    engine_slice(1000, 0, 10000, &start, &count);
    CHECK(start == 0 && count == 1000, "a default step plays the whole sample");
    engine_slice(1000, 564, 9874, &start, &count);
    CHECK(start == 56 && count == 931, "the percentages map to frames");
    engine_slice(1000, 9000, 9000, &start, &count);
    CHECK(start == 900 && count == 1, "an empty range keeps one frame");
    engine_slice(1000, 20000, -5, &start, &count);
    CHECK(start == 999 && count == 1, "out-of-range values are clamped");

    /* Playback: the sample is +0.5 for the first half, -0.5 for the second,
     * so the slice's start is audible as a polarity flip. */
    static float halves[44100];
    for (int i = 0; i < 44100; i++) halves[i] = i < 22050 ? 0.5f : -0.5f;
    float buf[2048 * 2];
    Engine e;
    engine_init(&e, 44100);
    e.bpm_x100 = 12000;
    for (int t = 0; t < N_TRACKS; t++) {
        e.sample_data[t] = halves;
        e.sample_len[t] = 44100;
        e.lvl[t][0] = LVL_OFF;
    }
    e.trim_s[0] = 0; e.trim_e[0] = 10000;
    e.lvl[0][0] = LVL_ON;
    e.playing = 1;
    engine_restart(&e);
    engine_mix(&e, buf, 1024);
    CHECK(buf[2 * 300] > 0.1f, "an untrimmed track starts at the sample head");

    e.playing = 0;
    for (int i = 0; i < MAX_VOICES; i++) { e.voices[i].data = NULL; e.voices[i].delay = 0; }
    e.trim_s[0] = 5000; e.trim_e[0] = 10000;
    engine_restart(&e);
    e.playing = 1;
    engine_mix(&e, buf, 1024);
    CHECK(buf[2 * 300] < -0.1f, "a trimmed start jumps into the sample");

    /* Every step of the track plays the same cut - try a late one. */
    e.playing = 0;
    for (int i = 0; i < MAX_VOICES; i++) { e.voices[i].data = NULL; e.voices[i].delay = 0; }
    e.lvl[0][0] = LVL_OFF;
    e.lvl[0][7] = LVL_ON;
    engine_restart(&e);
    e.playing = 1;
    int sps = 44100 * 60 / (120 * 4);
    int saw_audio = 0, stray_positive = 0;
    while (e.total_pos < (unsigned long long)(8 * sps)) {
        engine_mix(&e, buf, 1024);
        float pos = 0.0f, neg = 0.0f;
        for (int i = 0; i < 2 * 1024; i++) {
            if (buf[i] > 0.0f) pos = 1.0f;
            if (buf[i] < 0.0f) neg = 1.0f;
        }
        if (pos != 0.0f || neg != 0.0f) {
            saw_audio = 1;
            if (pos > 0.0f) stray_positive = 1;
        }
    }
    CHECK(saw_audio && !stray_positive,
          "every step of the track plays the same cut");
    e.playing = 0;

    /* A cut end stops the voice and fades it out instead of clicking. */
    for (int i = 0; i < MAX_VOICES; i++) { e.voices[i].data = NULL; e.voices[i].delay = 0; }
    e.lvl[0][7] = LVL_OFF;
    e.lvl[0][0] = LVL_ON;
    e.trim_s[0] = 0; e.trim_e[0] = 5000;   /* half the sample */
    engine_restart(&e);
    e.playing = 1;
    int last = -1;
    float last_abs = 0.0f;
    for (int n = 0; n < 24; n++) {
        engine_mix(&e, buf, 1024);
        for (int i = 0; i < 2048; i++)
            if (buf[i] != 0.0f) { last = n * 1024 + i / 2; last_abs = buf[i] < 0 ? -buf[i] : buf[i]; }
    }
    CHECK(last > 0 && last < 44100 / 2 + 2048, "a trimmed end stops the voice early");
    CHECK(last_abs < 0.05f, "the trimmed end fades out instead of clicking");
    e.playing = 0;

    /* Persistence: TRM lines round-trip, clamp, and stay absent when default. */
    char path[1200];
    snprintf(path, sizeof path, "%s/trim-test.txt", a->lib.conf_dir);
    Engine *w = &a->eng;
    for (int t = 0; t < N_TRACKS; t++) {
        w->trim_s[t] = 0;
        w->trim_e[t] = 10000;
    }
    w->trim_s[2] = 564;
    w->trim_e[2] = 9874;
    w->trim_s[5] = 2500;
    w->trim_e[5] = 7500;
    CHECK(pattern_save_file(w, path) == 0, "a sliced pattern saves");
    Engine r;
    engine_init(&r, 44100);
    CHECK(pattern_load_file(&r, path) == 0, "a sliced pattern loads");
    CHECK(r.trim_s[2] == 564 && r.trim_e[2] == 9874,
          "the slice round-trips with two-place precision");
    CHECK(r.trim_s[5] == 2500 && r.trim_e[5] == 7500,
          "a second track keeps its own slice");
    CHECK(r.trim_s[0] == 0 && r.trim_e[0] == 10000,
          "untouched tracks stay at the full sample");

    FILE *f = fopen(path, "r");
    if (f) {
        char line[512];
        int trm = 0;
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "TRM ", 4)) trm++;
        }
        fclose(f);
        CHECK(trm > 0 && trm < N_TRACKS, "TRM lines are written for cut tracks only");
    } else {
        CHECK(0, "the sliced pattern reopens");
    }

    /* New format: one start/end pair per track, clamped. */
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "%s\nBPM 120.00\nTRM %s -50 99999\n",
                machine_pattern_magic(), TRACKS[0].label);
        fclose(f);
        Engine q;
        engine_init(&q, 44100);
        if (pattern_load_file(&q, path) == 0) {
            CHECK(q.trim_s[0] == 0 && q.trim_e[0] == 10000,
                  "an out-of-range slice clamps");
        } else {
            CHECK(0, "a clamped TRM line loads");
        }
        engine_free(&q);
    }

    /* A partial line fills what it carries and keeps the rest at default. */
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "%s\nBPM 120.00\nTRM %s 5000\n",
                machine_pattern_magic(), TRACKS[0].label);
        fclose(f);
        Engine q;
        engine_init(&q, 44100);
        if (pattern_load_file(&q, path) == 0) {
            CHECK(q.trim_s[0] == 5000 && q.trim_e[0] == 10000,
                  "a partial TRM line fills what it carries");
        } else {
            CHECK(0, "a partial TRM line loads");
        }
        engine_free(&q);
    }

    /* Legacy format: 16 starts + 16 ends migrate to the first real cut. */
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "%s\nBPM 120.00\nTRM %s", machine_pattern_magic(),
                TRACKS[0].label);
        for (int s = 0; s < N_STEPS; s++) fprintf(f, " %d", s == 1 ? 2000 : 0);
        for (int s = 0; s < N_STEPS; s++) fprintf(f, " %d", s == 1 ? 8000 : 10000);
        fprintf(f, "\n");
        fclose(f);
        Engine q;
        engine_init(&q, 44100);
        if (pattern_load_file(&q, path) == 0) {
            CHECK(q.trim_s[0] == 2000 && q.trim_e[0] == 8000,
                  "a legacy per-step TRM line migrates to the first cut");
        } else {
            CHECK(0, "a legacy TRM line loads");
        }
        engine_free(&q);
    }
    remove(path);
    engine_free(&r);
    engine_free(&e);

    /* Page: left/right and A switch the handle, values stay ordered. */
    a->cur_track = 4;
    a->eng.trim_s[4] = 0;
    a->eng.trim_e[4] = 10000;
    rg_slice_ui_open(&a->slice);
    ViewCtx v = view_ctx(a);
    v.track = 4;
    CHECK(rg_slice_page_action(&v, &a->slice, RGV_RIGHT) == 1 &&
          a->slice.handle == 1, "left/right switches START/END");
    CHECK(rg_slice_page_action(&v, &a->slice, RGV_LEFT) == 1 &&
          a->slice.handle == 0, "and back");
    CHECK(rg_slice_page_action(&v, &a->slice, RGV_OK) == 1 &&
          a->slice.handle == 1, "A swaps START/END");
    for (int i = 0; i < 3; i++) rg_slice_page_action(&v, &a->slice, RGV_UP);
    CHECK(a->eng.trim_e[4] == 10000, "END stops at 100 %");
    CHECK(rg_slice_page_action(&v, &a->slice, RGV_UP) == 0,
          "a clamped value reports no change");

    a->eng.trim_s[4] = 9900;
    for (int i = 0; i < 30; i++) rg_slice_page_action(&v, &a->slice, RGV_DOWN);
    CHECK(a->eng.trim_e[4] == 9901, "END cannot cross START");

    a->slice.handle = 0;
    a->eng.trim_s[4] = 0;
    for (int i = 0; i < 40; i++) rg_slice_page_action(&v, &a->slice, RGV_UP);
    CHECK(a->eng.trim_s[4] == 9900, "START cannot cross END");

    /* Held keys accelerate: the same action repeated moves further. */
    a->eng.trim_s[4] = 0;
    a->eng.trim_e[4] = 10000;
    a->slice.handle = 0;
    a->slice.repeat = 0;
    rg_slice_page_action(&v, &a->slice, RGV_UP);
    int first = a->eng.trim_s[4];
    for (int i = 0; i < 6; i++) rg_slice_page_action(&v, &a->slice, RGV_UP);
    int later = a->eng.trim_s[4] - first;
    CHECK(first == 1 && later > 10, "a held key accelerates");

    SDL_Quit();
    return fails ? 1 : 0;
#undef CHECK
}


/* Headless USB-MIDI input checks (`--test-usbmidi`): descriptor parsing,
 * endpoint selection in both T-8 personalities, packet expansion and the
 * feed-through into the P4 clock. No device, no assets. */
/* --- USB-MIDI OUT P1: the master emitter against a recorded sink --- */

typedef struct EmitRec {
    unsigned char pkts[512][4];
    int n;
} EmitRec;

static int emit_rec(void *ud, const unsigned char pkt[4])
{
    EmitRec *r = ud;
    if (r->n < (int)(sizeof r->pkts / sizeof r->pkts[0]))
        memcpy(r->pkts[r->n], pkt, 4);
    r->n++;
    return 0;
}

static int test_usbmidi_run(void)
{
    int fails = 0;
#define CHECK(cond, msg) do { \
    if (cond) printf("PASS: %s\n", msg); \
    else { printf("FAIL: %s\n", msg); fails++; } \
} while (0)

    /* T-8 generic mode: control, two audio streaming, MIDI streaming on
     * if 3 with a bulk IN endpoint. */
    const unsigned char t8[] = {
        9, 2, 0, 0, 4, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 0x01, 0x01, 0x00, 0,
        9, 4, 1, 0, 0, 0x01, 0x02, 0x00, 0,
        9, 4, 1, 1, 1, 0x01, 0x02, 0x00, 0,
        7, 5, 0x0d, 0x09, 372 & 0xFF, 372 >> 8, 0,
        9, 4, 2, 0, 0, 0x01, 0x02, 0x00, 0,
        9, 4, 2, 1, 1, 0x01, 0x02, 0x00, 0,
        7, 5, 0x8e, 0x09, 372 & 0xFF, 372 >> 8, 0,
        9, 4, 3, 0, 2, 0x01, 0x03, 0x00, 0,
        7, 5, 0x03, 0x02, 64, 0, 0,
        7, 5, 0x84, 0x02, 64, 0, 0,
    };
    UsbMidiIface ifs[USBMIDI_MAX_IF];
    int n = usbmidi_parse_config(t8, (int)sizeof t8, ifs, USBMIDI_MAX_IF);
    CHECK(n == 6, "generic T-8 config parses all six altsettings");
    int alt = -1, ep = 0, mp = 0;
    int idx = usbmidi_pick(ifs, n, &alt, &ep, &mp);
    CHECK(idx >= 0 && ifs[idx].num == 3 && alt == 0 &&
          ep == 0x84 && mp == 64, "picks if 3 alt 0 bulk IN 0x84");

    /* vendor mode: class ff, same layout, plus an interrupt altsetting */
    const unsigned char t8v[] = {
        9, 2, 0, 0, 4, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 0xff, 0xff, 0x00, 0,
        9, 4, 1, 0, 0, 0xff, 0x02, 0x02, 0,
        9, 4, 3, 0, 2, 0xff, 0x03, 0x00, 0,
        7, 5, 0x03, 0x02, 512 & 0xFF, 512 >> 8, 0,
        7, 5, 0x84, 0x02, 512 & 0xFF, 512 >> 8, 0,
        9, 4, 3, 1, 2, 0xff, 0x03, 0x00, 0,
        7, 5, 0x03, 0x03, 512 & 0xFF, 512 >> 8, 0,
        7, 5, 0x85, 0x03, 512 & 0xFF, 512 >> 8, 0,
    };
    n = usbmidi_parse_config(t8v, (int)sizeof t8v, ifs, USBMIDI_MAX_IF);
    idx = usbmidi_pick(ifs, n, &alt, &ep, &mp);
    CHECK(idx >= 0 && ifs[idx].num == 3 && alt == 0 &&
          ep == 0x84 && mp == 512, "vendor mode picks bulk alt 0 too");

    /* master mode plumbing (spec v1.2 FR3): the chosen interface also has a
     * bulk OUT endpoint - the T-8's if 3 carries OUT 0x03 next to IN 0x84. */
    n = usbmidi_parse_config(t8, (int)sizeof t8, ifs, USBMIDI_MAX_IF);
    idx = usbmidi_pick(ifs, n, &alt, &ep, &mp);
    int oep = 0, omp = 0;
    CHECK(usbmidi_pick_out(ifs, n, idx, &oep, &omp) == 0 &&
          oep == 0x03 && omp == 64, "if 3 also yields the bulk OUT endpoint");
    n = usbmidi_parse_config(t8v, (int)sizeof t8v, ifs, USBMIDI_MAX_IF);
    idx = usbmidi_pick(ifs, n, &alt, &ep, &mp);
    oep = 0; omp = 0;
    CHECK(usbmidi_pick_out(ifs, n, idx, &oep, &omp) == 0 &&
          oep == 0x03 && omp == 512, "vendor mode yields OUT 0x03 too");

    /* an IN-only MIDI interface cannot be driven as a slave */
    const unsigned char inonly[] = {
        9, 2, 0, 0, 1, 1, 0, 0x80, 50,
        9, 4, 1, 0, 1, 0x01, 0x03, 0x00, 0,
        7, 5, 0x84, 0x02, 64, 0, 0,
    };
    n = usbmidi_parse_config(inonly, (int)sizeof inonly, ifs, USBMIDI_MAX_IF);
    idx = usbmidi_pick(ifs, n, &alt, &ep, &mp);
    oep = 0; omp = 0;
    CHECK(idx >= 0 && usbmidi_pick_out(ifs, n, idx, &oep, &omp) < 0,
          "an IN-only interface refuses master mode");

    /* expansion: clocks, transport, notes */
    const unsigned char pkt[] = {
        0x0F, 0xF8, 0x00, 0x00,
        0x0F, 0xFA, 0x00, 0x00,
        0x09, 0x90, 0x3C, 0x40,
    };
    unsigned char out[32];
    int m = usbmidi_expand(pkt, (int)sizeof pkt, out, (int)sizeof out);
    CHECK(m == 5 && out[0] == 0xF8 && out[1] == 0xFA &&
          out[2] == 0x90 && out[3] == 0x3C && out[4] == 0x40,
          "USB-MIDI packets expand to a MIDI byte stream");

    /* feed-through: the expanded stream drives the P4 clock */
    MidiClock mc;
    midi_init(&mc, 44100);
    midi_feed(&mc, out, m, 0);
    CHECK(mc.stat_clock == 1 && mc.stat_start == 1 && mc.stat_note == 1,
          "the expanded stream feeds the P4 parser");

    /* master-mode packet builder (spec v1.2 FR3): cable 0, zero-filled */
    unsigned char wpkt[4], rt[8];
    CHECK(usbmidi_build_event(0xF8, 0, 0, wpkt) == 0 &&
          wpkt[0] == 0x0F && wpkt[1] == 0xF8 &&
          wpkt[2] == 0 && wpkt[3] == 0, "F8 encodes as 0F F8 00 00");
    CHECK(usbmidi_build_event(0xFA, 0, 0, wpkt) == 0 &&
          wpkt[0] == 0x0F && wpkt[1] == 0xFA, "FA encodes as 0F FA 00 00");
    CHECK(usbmidi_build_event(0xFB, 0, 0, wpkt) == 0 &&
          wpkt[0] == 0x0F && wpkt[1] == 0xFB, "FB encodes as 0F FB 00 00");
    CHECK(usbmidi_build_event(0xFC, 0, 0, wpkt) == 0 &&
          wpkt[0] == 0x0F && wpkt[1] == 0xFC, "FC encodes as 0F FC 00 00");
    CHECK(usbmidi_build_event(0xF2, 0x09, 0x3C, wpkt) == 0 &&
          wpkt[0] == 0x03 && wpkt[1] == 0xF2 &&
          wpkt[2] == 0x09 && wpkt[3] == 0x3C,
          "SPP encodes as 03 F2 lo hi");
    CHECK(usbmidi_build_event(0x90, 0x3C, 0x40, wpkt) < 0,
          "note-on out is refused (out of scope for v1)");
    m = usbmidi_expand(wpkt, 4, rt, (int)sizeof rt);
    CHECK(m == 3 && rt[0] == 0xF2 && rt[1] == 0x09 && rt[2] == 0x3C,
          "the built SPP packet round-trips through the expander");
    usbmidi_build_event(0xF8, 0, 0, wpkt);
    m = usbmidi_expand(wpkt, 4, rt, (int)sizeof rt);
    CHECK(m == 1 && rt[0] == 0xF8, "the built clock packet round-trips too");

    /* P1 emitter: transport edges and cadence against a recorded sink.
     * 125 BPM makes the interval exactly 882 frames = 20 ms at 44100. */
    {
        EmitRec rec;
        memset(&rec, 0, sizeof rec);
        UsbMidiOut mo;
        volatile int playing = 0, bpm = 12500;
        unsigned long long eng_now = 44100;
        usbmidi_out_init(&mo, 44100, emit_rec, &rec);
        mo.playing = &playing;
        mo.bpm_x100 = &bpm;
        mo.now = &eng_now;
        mo.enabled = 1;
        long long wall = 0;

        CHECK(usbmidi_out_step(&mo, eng_now, wall) == 0 && rec.n == 0,
              "master emits nothing while the transport is stopped");

        playing = 1;
        CHECK(usbmidi_out_step(&mo, eng_now, wall) == 2 &&
              rec.pkts[0][0] == 0x0F && rec.pkts[0][1] == 0xFA &&
              rec.pkts[1][0] == 0x0F && rec.pkts[1][1] == 0xF8,
              "play emits START then the first clock");
        CHECK(mo.stat_start == 1 && mo.stat_clock == 1,
              "emitter counters saw FA and clock 0");

        long long wall_end = wall + 1999000;    /* just under 2 s */
        int c0 = (int)mo.stat_clock;
        while (wall < wall_end) {
            wall += 1000;
            eng_now += 44;                      /* engine advances with the wall */
            usbmidi_out_step(&mo, eng_now, wall);
        }
        /* 99 clocks due inside 1.999 s at exactly 20 ms (clock 0 was the
         * play-edge clock, already counted) */
        CHECK(mo.stat_clock - c0 == 99,
              "125 BPM emits a clock every 20 ms (exact cadence)");

        /* tempo change applies from the next clock, no catch-up */
        bpm = 10000;                            /* 100 BPM: ~25 ms interval */
        c0 = (int)mo.stat_clock;
        wall_end = wall + 2000;                 /* past the pending clock only */
        while (wall < wall_end) {
            wall += 1000;
            eng_now += 44;
            usbmidi_out_step(&mo, eng_now, wall);
        }
        CHECK(mo.stat_clock - c0 == 1,
              "tempo change yields the pending clock, next one re-spaced");
        CHECK(mo.stat_start == 1, "a tempo change is not a re-START");

        /* a stall re-anchors instead of bursting */
        wall += 500000;                         /* thread suspended 0.5 s */
        eng_now += 22050;
        int emitted = 0;
        for (int i = 0; i < 10; i++) {
            wall += 1000;
            eng_now += 44;
            emitted += usbmidi_out_step(&mo, eng_now, wall);
        }
        CHECK(emitted == 1, "after a stall exactly one clock, then cadence");

        /* stop edge: STOP once, then silence */
        playing = 0;
        wall += 5000;
        eng_now += 220;
        CHECK(usbmidi_out_step(&mo, eng_now, wall) == 1 &&
              rec.pkts[rec.n - 1][1] == 0xFC && mo.stat_stop == 1,
              "stop emits STOP once");
        int n_at_stop = rec.n;
        wall += 100000;
        eng_now += 4410;
        usbmidi_out_step(&mo, eng_now, wall);
        CHECK(rec.n == n_at_stop, "silence while the transport is stopped");

        /* master switch off mid-play: STOP so the slave never hangs */
        playing = 1;
        wall += 1000;
        eng_now += 44;
        usbmidi_out_step(&mo, eng_now, wall);   /* re-arm */
        mo.enabled = 0;
        wall += 1000;
        eng_now += 44;
        CHECK(usbmidi_out_step(&mo, eng_now, wall) == 0 &&
              rec.pkts[rec.n - 1][1] == 0xFC,
              "switching master off mid-play stops the slave");
    }

    return fails ? 1 : 0;
#undef CHECK
}


/* ---------------------------------------------------------------- bounce */


static int run_bounce(App *a, const char *outpath, int loops)
{
    int rate = 44100;
    FxSettings fx;
    fx_capture(&fx, &a->eng);
    /* The engine is rebuilt for the offline render; the performance mutes are
     * live state and have to survive that, so a muted track stays muted in
     * the bounced WAV. */
    unsigned char muted[N_TRACKS];
    for (int t = 0; t < N_TRACKS; t++) muted[t] = a->eng.mute[t];
    engine_free(&a->eng);
    engine_init(&a->eng, rate);
    fx_apply(&a->eng, &fx);
    if (!a->export_include_muted)
        for (int t = 0; t < N_TRACKS; t++) a->eng.mute[t] = muted[t];
    if (load_current(a) != 0) {
        demo_pattern(a);
        sampler_default_assign(a);
        sampler_live_reload(a);
    }
    a->eng.playing = 1;
    engine_restart(&a->eng);
    int len = engine_length_clamp(a->eng.length);
    double sps = 60.0 * rate / (a->eng.bpm_x100 / 100.0 * 4.0);
    long total = (long)(sps * len * loops) + 8192;   /* tail so last hits finish */
    float *buf = malloc(sizeof(float) * 2 * 1024);
    /* render in chunks into one big buffer (loops<=8 stays small) */
    float *all = malloc(sizeof(float) * 2 * ((size_t)total + 64));
    long done = 0;
    while (done < total) {
        int chunk = (int)((total - done) > 1024 ? 1024 : (total - done));
        engine_mix(&a->eng, buf, chunk);
        memcpy(all + done * 2, buf, sizeof(float) * 2 * chunk);
        done += chunk;
    }
    int rc = wav_write_stereo16(outpath, all, (int)total, rate);
    printf("rg808: bounced %ld frames (%.2fs) -> %s\n", total, (double)total / rate, outpath);
    free(all); free(buf);
    return rc;
}

/* ----------------------------------------------------------------- main */

int main(int argc, char **argv)
{
    App a;
    memset(&a, 0, sizeof a);
    step_ui_init(&a.step_ui);
    a.cur_track = 0; a.cur_step = 0; a.mode = MODE_EDIT; a.pat_sel = 1;
    a.sh_last = -1;
    a.punch_held = -1;

    const char *assets_arg = NULL;
    const char *bounce = NULL;
    const char *shot = NULL;
    const char *mode_arg = NULL;
    int bounce_loops = 4;
    int pattern_arg = 0;
    int save_slot_arg = 0;
    int save_slot_set = 0;
    int song_bounce = 0;
    int test_shortcuts = 0;
    int test_song = 0;
    int test_length = 0;
    int test_fx = 0;
    int test_mute = 0;
    int test_punch = 0;
    int test_sampler = 0;
    int test_pattern = 0;
    int test_swing = 0;
    int test_levels = 0;
    int test_pitch = 0;
    int test_trim = 0;
    int test_midi = 0;
    int test_usbmidi = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--assets") && i + 1 < argc) assets_arg = argv[++i];
        else if (!strcmp(argv[i], "--bounce") && i + 1 < argc) bounce = argv[++i];
        else if (!strcmp(argv[i], "--screenshot") && i + 1 < argc) shot = argv[++i];
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) mode_arg = argv[++i];
        else if (!strcmp(argv[i], "--loops") && i + 1 < argc) bounce_loops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pattern") && i + 1 < argc) pattern_arg = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--save-slot") && i + 1 < argc) {
            save_slot_arg = atoi(argv[++i]);
            save_slot_set = 1;
        }
        else if (!strcmp(argv[i], "--song")) song_bounce = 1;
        else if (!strcmp(argv[i], "--test-shortcuts")) test_shortcuts = 1;
        else if (!strcmp(argv[i], "--test-song")) test_song = 1;
        else if (!strcmp(argv[i], "--test-length")) test_length = 1;
        else if (!strcmp(argv[i], "--test-fx")) test_fx = 1;
        else if (!strcmp(argv[i], "--test-mute")) test_mute = 1;
        else if (!strcmp(argv[i], "--test-punch")) test_punch = 1;
        else if (!strcmp(argv[i], "--test-sampler")) test_sampler = 1;
        else if (!strcmp(argv[i], "--test-pattern")) test_pattern = 1;
        else if (!strcmp(argv[i], "--test-swing")) test_swing = 1;
        else if (!strcmp(argv[i], "--test-levels")) test_levels = 1;
        else if (!strcmp(argv[i], "--test-pitch")) test_pitch = 1;
        else if (!strcmp(argv[i], "--test-trim")) test_trim = 1;
        else if (!strcmp(argv[i], "--test-midi")) test_midi = 1;
        else if (!strcmp(argv[i], "--test-usbmidi")) test_usbmidi = 1;
        else if (!strcmp(argv[i], "--help")) {
            printf("usage: rg808 [--assets DIR] [--pattern N] [--save-slot N]"
                   " [--song [--bounce out.wav]] [--bounce out.wav --loops N]"
                   " [--test-shortcuts] [--test-song] [--test-length] [--test-fx] [--test-mute] [--test-punch] [--test-sampler] [--test-pattern] [--test-swing] [--test-levels] [--test-pitch] [--test-trim] [--test-midi] [--test-usbmidi]"
                   " [--screenshot out.bmp [--mode edit|mute|punch|sampler|rch|swing|length|fx|menu|tempo|mst|pattern|song|songact|export|exportconfirm|pitch|slice|vol|l1|l2|r1|r2]]\n");
            return 0;
        }
    }

    char *base = SDL_GetBasePath();
    char assets[1024];
    const char *env = getenv("RG808_ASSETS");
    if (assets_arg) snprintf(assets, sizeof assets, "%s", assets_arg);
    else if (env && *env) snprintf(assets, sizeof assets, "%s", env);
    else if (base && *base) snprintf(assets, sizeof assets, "%sassets/wav", base);
    else snprintf(assets, sizeof assets, "assets/wav");
    snprintf(a.assets_root, sizeof a.assets_root, "%s", assets);

    engine_init(&a.eng, 44100);
    samplebank_init(&a.live_bank, 44100, N_TRACKS, 64u * 1024u * 1024u);
    samplebank_init(&a.song_bank, 44100, SAMPLE_BANK_MAX, 64u * 1024u * 1024u);
    samplebank_init(&a.preview_bank, 44100, 128, 64u * 1024u * 1024u);
    /* Rendered transposes: a track or a song bar can carry its own interval,
     * so the cache is bounded rather than tied to a track. */
    pitch_cache_init(&a.live_pitch, 44100, 32, 24u * 1024u * 1024u);
    pitch_cache_init(&a.song_pitch, 44100, 96, 48u * 1024u * 1024u);

    if (test_shortcuts) {
        SDL_free(base);
        int rc = test_shortcuts_run(&a);
        engine_free(&a.eng);
        return rc;
    }

    if (test_swing) {
        SDL_free(base);
        int fails = engine_selftest_swing(48000);
        if (fails == 0) printf("PASS: swing playhead\n");
        engine_free(&a.eng);
        return fails ? 1 : 0;
    }

    if (test_midi) {
        SDL_free(base);
        int fails = midi_selftest(48000);
        engine_free(&a.eng);
        return fails ? 1 : 0;
    }

    if (test_usbmidi) {
        SDL_free(base);
        int fails = test_usbmidi_run();
        engine_free(&a.eng);
        return fails ? 1 : 0;
    }

    if (bounce || save_slot_set || song_bounce || test_song || test_length || test_fx || test_mute || test_punch || test_sampler || test_pattern || test_levels || test_pitch || test_trim) {
        resolve_conf(&a, base ? base : ".");
        if (!test_song && !test_length && !test_fx && !test_mute &&
            !test_punch && !test_sampler && !test_pitch && !test_trim)
            install_default_pattern(&a);
        load_fx_settings(&a);
        if (pattern_arg >= 1 && pattern_arg <= PAT_MAX_SLOTS)
            pattern_set_active(&a.lib, pattern_arg);
        SDL_free(base);

        if (test_song) return test_song_run(&a);
        if (test_length) return test_length_run(&a);
        if (test_fx) return test_fx_run(&a);
        if (test_mute) return test_mute_run(&a);
        if (test_punch) return test_punch_run(&a);
        if (test_sampler) return test_sampler_run(&a);
        if (test_pattern) return test_pattern_run(&a);
        if (test_levels) return test_levels_run(&a);
        if (test_pitch) return test_pitch_run(&a);
        if (test_trim) return test_trim_run(&a);

        if (save_slot_set) {
            engine_free(&a.eng);
            engine_init(&a.eng, 44100);
            FxSettings fb;
            fx_get_fallback(&fb);
            fx_apply(&a.eng, &fb);
            if (load_current(&a) != 0) {
                demo_pattern(&a);
                sampler_default_assign(&a);
                sampler_live_reload(&a);
            }
            if (save_slot_arg < 1 || save_slot_arg > PAT_MAX_SLOTS) {
                fprintf(stderr, "rg808: --save-slot must be 1..%d\n", PAT_MAX_SLOTS);
                return 1;
            }
            if (pattern_save_slot(&a.lib, &a.eng, save_slot_arg) != 0) {
                fprintf(stderr, "rg808: could not save slot %d\n", save_slot_arg);
                return 1;
            }
            printf("rg808: saved P%03d -> P%03d (%s)\n", a.lib.active_slot,
                   save_slot_arg, pattern_name(&a.lib, save_slot_arg));
            return 0;
        }

        if (song_bounce) {
            song_init(&a.song);
            song_load(&a.song, a.song_path);
            if (a.song.count <= 0) {
                fprintf(stderr, "rg808: song is empty (%s)\n", a.song_path);
                return 1;
            }
            SongSet *set = calloc(1, sizeof(SongSet));
            if (!set) return 1;
            int missing = song_build_set(&a.song, &a.lib, set);
            samplebank_clear(&a.song_bank);
            int smissed = song_load_samples(set, &a.song_bank, a.assets_root,
                                           &a.song_pitch);
            if (smissed == -2) {
                fprintf(stderr, "rg808: song sample set too large\n");
                free(set);
                return 1;
            }
            char export_path[1200];
            const char *out = bounce;
            if (!out) {
                if (song_export_path(export_path, sizeof export_path,
                                     a.lib.conf_dir, set->pat[0].bpm_x100,
                                     time(NULL)) != 0) {
                    fprintf(stderr, "rg808: could not build an export name\n");
                    free(set);
                    return 1;
                }
                out = export_path;
            }
            int rc = render_song_wav(&a, set, out, 0);
            if (rc == 0) {
                long long frames = song_total_frames(set, 44100, 44100 * 2);
                printf("rg808: song exported: %d bars, %lld frames (%.2fs)%s -> %s\n",
                       set->count, frames, (double)frames / 44100.0,
                       missing ? " (some bars empty)" : "", out);
            } else {
                fprintf(stderr, "rg808: song export failed\n");
            }
            free(set);
            return rc;
        }

        int rc = run_bounce(&a, bounce, bounce_loops);
        return rc;
    }

    if (SDL_Init(SDL_INIT_AUDIO | SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        fprintf(stderr, "sdl: %s\n", SDL_GetError());
        return 1;
    }

    if (render_init(&a) != 0) { SDL_Quit(); return 1; }

    SDL_AudioSpec desired;
    memset(&desired, 0, sizeof desired);
    desired.freq = 44100;
    desired.format = AUDIO_S16SYS;
    desired.channels = 2;
    desired.samples = 512;
    desired.callback = audio_cb;
    desired.userdata = &a;
    a.dev = SDL_OpenAudioDevice(NULL, 0, &desired, NULL, 0);
    if (!a.dev) fprintf(stderr, "rg808: no audio device: %s\n", SDL_GetError());
    else SDL_PauseAudioDevice(a.dev, 0);

    resolve_conf(&a, base ? base : ".");
    install_default_pattern(&a);
    load_fx_settings(&a);
    if (pattern_arg >= 1 && pattern_arg <= PAT_MAX_SLOTS)
        pattern_set_active(&a.lib, pattern_arg);
    SDL_free(base);

    a.song_sets[0] = calloc(1, sizeof(SongSet));
    a.song_sets[1] = calloc(1, sizeof(SongSet));
    if (!a.song_sets[0] || !a.song_sets[1]) {
        fprintf(stderr, "rg808: out of memory for song snapshots\n");
        if (a.dev) SDL_CloseAudioDevice(a.dev);
        SDL_Quit();
        return 1;
    }
    song_init(&a.song);
    song_load(&a.song, a.song_path);
    a.song_sel = 0;
    a.song_last_save = SDL_GetTicks();

    if (load_current(&a) != 0) {
        demo_pattern(&a);
        sampler_default_assign(&a);
        sampler_live_reload(&a);
    }

    if (shot) {
        /* one UI frame -> BMP */
        if (mode_arg) {
            if (!strcmp(mode_arg, "mute")) {
                a.mode = MODE_EDIT;
                a.eng.mute[0] = 1;
                a.eng.mute[5] = 1;
                a.cur_track = 0;
            }
            else if (!strcmp(mode_arg, "punch")) {
                a.mode = MODE_EDIT;
                a.sh_held[SH_R1] = 1;
                a.sh_last = SH_R1;
                a.punch_held = PUNCH_GATE;
                a.shortcut_until = SDL_GetTicks() + 60000;
            }
            else if (!strcmp(mode_arg, "sampler")) sample_browser_open(&a);
            else if (!strcmp(mode_arg, "pitch")) {
                a.mode = MODE_PITCH;
                a.cur_track = 2;
                a.eng.pitch[2] = 7;
            }
            else if (!strcmp(mode_arg, "slice")) {
                a.cur_track = 2;
                open_slice_page(&a);
                a.eng.trim_s[2] = 564;
                a.eng.trim_e[2] = 9874;
            }
            else if (!strcmp(mode_arg, "vol")) {
                a.mode = MODE_VOL;
                step_ui_init(&a.step_ui);
                a.step_ui.active = 1;
                a.step_ui.track = a.cur_track;
                a.step_ui.step = a.cur_step;
                a.step_ui.sel = 1;
            }
            else if (!strcmp(mode_arg, "rch"))   a.mode = MODE_RCH;
            else if (!strcmp(mode_arg, "swing")) a.mode = MODE_SWING;
            else if (!strcmp(mode_arg, "length")) a.mode = MODE_LENGTH;
            else if (!strcmp(mode_arg, "fx"))    a.mode = MODE_FX;
            else if (!strcmp(mode_arg, "menu"))  a.mode = MODE_MENU;
            else if (!strcmp(mode_arg, "tempo")) a.mode = MODE_TEMPO;
            else if (!strcmp(mode_arg, "mst")) {
                a.mode = MODE_EDIT;
                a.midiout = 1;              /* emitter on: show the MST chip */
                midiout_apply(&a);
                a.eng.playing = 1;
                a.usb.out.armed = 1;        /* the emitter thread does this
                                               on Linux; Windows has no thread */
            }
            else if (!strcmp(mode_arg, "pattern")) {
                a.mode = MODE_PATTERN;
                a.pat_sel = a.lib.active_slot;
            } else if (!strcmp(mode_arg, "patact")) {
                a.mode = MODE_PAT_ACT;
                a.pat_sel = a.lib.active_slot;
            } else if (!strcmp(mode_arg, "rename")) {
                a.mode = MODE_RENAME;
                a.pat_sel = a.lib.active_slot;
                pattern_begin_rename(&a, a.pat_sel);
            } else if (!strcmp(mode_arg, "song")) {
                a.mode = MODE_SONG;
                a.song_sel = 0;
            } else if (!strcmp(mode_arg, "songact")) {
                a.mode = MODE_SONG_ACT;
                a.song_sel = 0;
                a.song_act_sel = 0;
            } else if (!strcmp(mode_arg, "export") ||
                       !strcmp(mode_arg, "exportconfirm")) {
                char ep[1200];
                int bpm = a.eng.bpm_x100;
                if (a.song.count > 0) {
                    PatternSnapshot ps;
                    if (pattern_load_snapshot(&a.lib, a.song.slot[0], &ps) == 0)
                        bpm = ps.bpm_x100;
                }
                if (song_export_path(ep, sizeof ep, a.lib.conf_dir, bpm,
                                     time(NULL)) == 0)
                    snprintf(a.export_display, sizeof a.export_display, "%s",
                             path_basename(ep));
                else
                    snprintf(a.export_display, sizeof a.export_display,
                             "song.wav");
                if (!strcmp(mode_arg, "exportconfirm")) {
                    a.mode = MODE_EXPORT_CONFIRM;
                    a.export_return_mode = MODE_EDIT;
                } else {
                    a.mode = MODE_EXPORT;
                    a.export_progress = 500;
                }
            } else if (!strcmp(mode_arg, "l1")) {
                a.sh_last = SH_L1; a.shortcut_until = SDL_GetTicks() + 60000;
            } else if (!strcmp(mode_arg, "l2")) {
                a.sh_last = SH_L2; a.shortcut_until = SDL_GetTicks() + 60000;
            } else if (!strcmp(mode_arg, "r1")) {
                a.sh_last = SH_R1; a.shortcut_until = SDL_GetTicks() + 60000;
            } else if (!strcmp(mode_arg, "r2")) {
                a.sh_last = SH_R2; a.shortcut_until = SDL_GetTicks() + 60000;
            }
        }
        draw_ui(&a);
        SDL_Surface *sf = SDL_CreateRGBSurfaceWithFormatFrom(a.pixels, SCR_W, SCR_H, 32, SCR_W * 4, SDL_PIXELFORMAT_ARGB8888);
        SDL_SaveBMP(sf, shot);
        SDL_FreeSurface(sf);
        printf("rg808: screenshot -> %s\n", shot);
        SDL_Quit();
        return 0;
    }

    /* open any gamepads: prefer mapped controllers, else raw joystick */
    int raw_opened = 0;
    a.last_save = SDL_GetTicks();
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_IsGameController(i)) gc_note_mapping(SDL_GameControllerOpen(i));
        else if (!raw_opened && SDL_JoystickOpen(i)) raw_opened = 1;
    }

    /* USB-MIDI input (v1.1 P5): the reader thread claims the device within a
     * fraction of a second of enumeration and feeds the P4 clock; the engine
     * follows the master's tempo and transport while a device is attached
     * and falls back to the internal clock otherwise.  MASTER mode (FR4)
     * flips the roles: our emitter drives the wire and incoming MIDI is
     * parsed but ignored. */
    midi_init(&a.midi, 44100);
    engine_midi_attach(&a.eng, &a.midi);
    a.eng.ext_clock = 0;
    usbmidi_start(&a.usb, &a.midi, &a.eng.total_pos);
    midiout_apply(&a);

    /* main loop */
    while (!a.quit) {
        /* the external clock follows the device in OFF mode; in MASTER mode
         * the engine stays internal no matter what is plugged in. The user's
         * own tempo is kept across a sync and restored on detach, since the
         * engine carries the master's measured tempo while synced. */
        int midi_on = midi_ext_clock(&a, usbmidi_attached(&a.usb));
        if (midi_on != a.eng.ext_clock) {
            if (midi_on) a.midi_saved_bpm = a.eng.bpm_x100;
            else if (a.midi_saved_bpm) a.eng.bpm_x100 = a.midi_saved_bpm;
            a.eng.ext_clock = midi_on;
        }

        /* Song mode + USB-MIDI: keep the song armed so the master's START
         * plays the chain instead of the live pattern. A looping song repeats
         * until STOP; a non-looping one ends in standby and re-arms. */
        int song_page = (a.mode == MODE_SONG || a.mode == MODE_SONG_ACT) &&
                        a.song.count > 0;
        if (midi_on && song_page && !a.eng.song_playing && !a.eng.playing) {
            int missing = 0;
            SongSet *set = song_prepare(&a, &missing);
            if (set) {
                engine_song_arm(&a.eng, set, a.song.loop);
                fx_capture(&a.edit_fx, &a.eng);   /* restore after the song stops */
                a.edit_fx_valid = 1;
            }
        }
        if (a.eng.song_playing && !a.eng.playing && (!midi_on || !song_page))
            engine_song_disarm(&a.eng);

        SDL_Event ev;
        while (SDL_WaitEventTimeout(&ev, 16)) {
            switch (ev.type) {
            case SDL_QUIT: a.quit = 1; break;
            case SDL_KEYDOWN:
                if (!ev.key.repeat || ev.key.keysym.sym == SDLK_UP || ev.key.keysym.sym == SDLK_DOWN ||
                    ev.key.keysym.sym == SDLK_LEFT || ev.key.keysym.sym == SDLK_RIGHT)
                    handle_key(&a, ev.key.keysym.sym);
                break;
            case SDL_KEYUP:
                handle_key_up(&a, ev.key.keysym.sym);
                break;
            case SDL_CONTROLLERBUTTONDOWN: handle_gc_button(&a, ev.cbutton.button, 1); break;
            case SDL_CONTROLLERBUTTONUP:   handle_gc_button(&a, ev.cbutton.button, 0); break;
            case SDL_CONTROLLERAXISMOTION: handle_joy_axis(&a, ev.caxis.axis, ev.caxis.value); break;
            case SDL_CONTROLLERDEVICEADDED:
                gc_note_mapping(SDL_GameControllerOpen(ev.cdevice.which));
                break;
            case SDL_JOYAXISMOTION:
                if (!joy_covered_by_controller(ev.jaxis.which))
                    handle_joy_axis(&a, ev.jaxis.axis, ev.jaxis.value);
                break;
            case SDL_JOYHATMOTION:
                if (!joy_covered_by_controller(ev.jhat.which))
                    handle_joy_hat(&a, ev.jhat.hat, ev.jhat.value);
                break;
            case SDL_JOYBUTTONDOWN:
                if (!joy_covered_by_controller(ev.jbutton.which))
                    handle_joy_button(&a, ev.jbutton.button, 1);
                break;
            case SDL_JOYBUTTONUP:
                if (!joy_covered_by_controller(ev.jbutton.which))
                    handle_joy_button(&a, ev.jbutton.button, 0);
                break;
            case SDL_JOYDEVICEADDED:
                if (!SDL_IsGameController(ev.jdevice.which))
                    SDL_JoystickOpen(ev.jdevice.which);
                break;
            case SDL_AUDIODEVICEADDED: break;
            default: break;
            }
        }
        /* d-pad hold repeat */
        Uint32 now = SDL_GetTicks();
        if (a.mode == MODE_EDIT &&
            step_ui_tick(&a.step_ui, &a.eng, a.cur_track, a.cur_step, now))
            a.mode = MODE_VOL;
        if (held_dir && (int)(now - held_since) > 350 && (int)(now - last_auto) > 120) {
            last_auto = now;
            a.hold_accel = ((int)(now - held_since) > 2000) ? 3 : 1;
            if (input_dir(&a, held_dir)) held_dir = 0;
        }
        /* keep the shoulder-shortcut hint visible while a shoulder is held;
         * after a shortcut fired, stay hidden until all shoulders are up */
        if (any_shoulder_held(&a)) {
            if (!a.sh_suppress) a.shortcut_until = now + 1200;
        } else if (a.sh_suppress) {
            a.sh_suppress = 0;
        }
        if (a.eng.song_done) {
            a.eng.song_done = 0;
            stop_playback(&a);
            set_msg(&a, "SONG ENDED");
        }
        /* periodic autosave: kills/HOME-exit shouldn't lose the groove */
        if (a.dirty && (int)(now - a.last_save) > 5000) {
            if (save_current(&a) == 0) a.dirty = 0;
            else set_msg(&a, "AUTOSAVE FAILED");
            a.last_save = now;
        }
        if (a.song_dirty && (int)(now - a.song_last_save) > 5000) {
            if (song_save(&a.song, a.song_path) == 0) a.song_dirty = 0;
            else set_msg(&a, "SONG SAVE FAILED");
            a.song_last_save = now;
        }
        draw_ui(&a);
        present(&a);
    }

    if (a.dirty) save_current(&a);
    if (a.song_dirty) song_save(&a.song, a.song_path);
    usbmidi_stop(&a.usb);
    if (a.usb.out.stat_start || a.usb.out.stat_clock)
        printf("rg808: usb-midi out: start=%llu stop=%llu clock=%llu\n",
               a.usb.out.stat_start, a.usb.out.stat_stop, a.usb.out.stat_clock);
    if (a.dev) SDL_CloseAudioDevice(a.dev);
    free(a.song_sets[0]);
    free(a.song_sets[1]);
    engine_free(&a.eng);
    SDL_Quit();
    return 0;
}
