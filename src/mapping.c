/* decks4all -- Copyright (C) 2026 Kim Schultz (@kimschultz.jpg, kimschultz.com.br)
 * SPDX-License-Identifier: GPL-3.0-or-later -- see LICENSE */
/* Button & MIDI mapping for the deck screen.
 *
 * Every deck-screen function is an action; pad buttons point at actions on
 * four layers (plain, SELECT held, START held, FN held), and any action can
 * also take one MIDI note or CC. The default table is the original fixed
 * layout plus the stems on the START layer; the FN layer starts empty.
 * Things stay fixed so the app can never lock you out: SELECT and START are
 * the layer keys, SELECT + START quits, and BROWSE always keeps a pad button
 * off the FN layer (not every device has an FN key). START's own action
 * (BROWSE by default) happens when START is let go without another button.
 * FN has no action of its own; while it is held START is a plain button.
 *
 * MIDI bytes come from the platform backend in plat.c (ALSA raw MIDI on
 * Linux, WinMM on Windows, CoreMIDI on macOS) and are parsed here, once per
 * frame, without blocking. Plugging a controller in or out is noticed within
 * two seconds.
 */
#define _GNU_SOURCE
#include "od2.h"
#include "plat.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int      g_pad_map[NLAYERS][B_COUNT];
const char *LAYER_PREFIX[NLAYERS] = { "", "SELECT + ", "START + ", "FN + " };
MidiBind g_midi_map[NACT];
float    g_midi_fx[2];
/* The deck FILTER dial (g_midi_fx, via CC26) is the deck's HPF and is left to its
 * own slot (0).  The FX section below is a SEPARATE individual FX on slot 1: it
 * keeps its own wet/dry amount so the filter dial and the FX section never fight
 * over the same variable/slot (they overlap otherwise). */
float    g_fx_sec[2] = { 0.f, 0.f };   /* FX-section wet/dry 0..1, drives slot 1 (LPF) */
int      g_midi_shift = 0;             /* Mixtour SHIFT latch: SHIFT+pad deletes the hot cue */
static uint8_t g_midi_held[NACT];
static int  g_fx_eng[2] = { 0, 0 };    /* per deck: +1 slot0 (FX1) / -1 slot1 (FX2) / 0 off */
static float g_fx_dry = 1.f;           /* shared dry/wet amount 0..1, applied while FX engaged */
static int  g_fx_active = 0;           /* most-recent paddle deck, for the shared param buttons */
int map_single;
static char g_path[1100];

/* ---- MIDI Clock receive ------------------------------------------------- */
#define CLOCK_HISTORY 48
static struct {
    uint32_t times[CLOCK_HISTORY];
    int idx, count;
    double bpm;
    int running;
    uint32_t last;
    int pulses;
} g_mclock;

double midi_clock_bpm(void) {
    return (g_mclock.running && SDL_GetTicks() - g_mclock.last < 500) ? g_mclock.bpm : 0;
}
int midi_clock_running(void) {
    return g_mclock.running && SDL_GetTicks() - g_mclock.last < 500;
}
void midi_clock_reset(void) { memset(&g_mclock, 0, sizeof g_mclock); }

static void mclock_pulse(void) {
    uint32_t now = SDL_GetTicks();
    g_mclock.times[g_mclock.idx % CLOCK_HISTORY] = now;
    g_mclock.idx++;
    g_mclock.count++;
    g_mclock.pulses++;
    g_mclock.last = now;
    if (g_mclock.count >= 24) {
        uint32_t prev = g_mclock.times[(g_mclock.idx - 24) % CLOCK_HISTORY];
        uint32_t interval = now - prev;
        if (interval > 10 && interval < 5000) {
            double new_bpm = 60000.0 / (double)interval;
            if (new_bpm >= 20 && new_bpm <= 400)
                g_mclock.bpm = g_mclock.bpm > 0 ?
                    0.7 * g_mclock.bpm + 0.3 * new_bpm : new_bpm;
        }
    }
}

/* ---- MIDI Clock send ---------------------------------------------------- */
static struct { double next_pulse; int playing, open; char name[160]; } g_mclk_out;

void midi_clock_send_open(void) {
    if (g_mclk_out.open) return;
    g_mclk_out.open = plat_midi_out_open(g_mclk_out.name, sizeof g_mclk_out.name);
    if (g_mclk_out.open) od2_log("midi clock: opened %s", g_mclk_out.name);
}
void midi_clock_send_close(void) {
    if (!g_mclk_out.open) return;
    plat_midi_out_close();
    g_mclk_out.open = g_mclk_out.playing = 0;
}
void midi_clock_send_tick(double now) {
    if (!g_mclk_out.open) return;
    Deck *d = &g_eng.deck[0];
    double bpm = deck_bpm(d);
    if (bpm <= 0) return;
    int playing = d->playing && !d->cue_preview;
    if (playing && !g_mclk_out.playing) {
        uint8_t b = 0xFA;
        plat_midi_out_write(&b, 1);
        g_mclk_out.next_pulse = now;
    } else if (!playing && g_mclk_out.playing) {
        uint8_t b = 0xFC;
        plat_midi_out_write(&b, 1);
    }
    g_mclk_out.playing = playing;
    if (!playing) return;
    double pulse_interval = 60.0 / (bpm * 24.0);
    int sent = 0;
    while (g_mclk_out.next_pulse <= now && sent < 48) {
        uint8_t b = 0xF8;
        plat_midi_out_write(&b, 1);
        g_mclk_out.next_pulse += pulse_interval;
        sent++;
    }
    if (g_mclk_out.next_pulse < now - 0.1) g_mclk_out.next_pulse = now;
}

/* ---- Mixtour LED feedback ----------------------------------------------------
 * The Mixtour PRO lights a button by receiving the SAME note it sends, back on
 * its channel, with the note-on velocity byte carrying the lamp command:
 *   - TRANSPORT buttons (PLAY/CUE/SYNC/LOOP/PFL, DECK active, LOAD, SHIFT) are
 *     BiLEDs: velocity 0 = off, 0x7F = full ON (manufacturer spec "OFF=00,
 *     ON=7F").  There is no per-state RGB on these, so pushing an RGB colour
 *     byte at them latches them wrong (that is why they were stuck red before).
 *   - The 8 PAD buttons are RGB: the velocity byte is a 2-bit-per-channel RGB
 *     code, but bit 6 (0x40) is the MASTER BRIGHTNESS bit -- without it a colour
 *     is shown dimmed to 25%.  Full-bright = colour | 0x40.  A hot cue set shows
 *     its own colour, an empty pad shows a dim blue so you can see it exists.
 * We push only what changed, so the USB pipe isn't flooded. */
/* Hot-cue pad colours in slot order (bright = ambient hue + 64).  Values are the
 * hardware-verified RGB hues from the live capture: blue=3, green=4, cyan=5,
 * red=32, white=25, yellow=24, magenta=17, violet=35. */
static const uint8_t HOT_LED[8] = {
    3+64, 5+64, 32+64, 16+64, 17+64, 37+64, 35+64, 19+64
};
#define HOT_EMPTY_LED 3                                  /* visible dim blue (ambient) */
static uint32_t g_led_last[NACT];                        /* per-ACT cache (transport) */
static uint32_t g_pad_led[2][128];                       /* per-(ch,note) cache: both pad layers */
static int      g_vu_last[2] = {-1, -1};                 /* VU meter CC cache (per deck, 5+1 segs) */
static int g_led_seeded = 0;
void mapping_led_sync(double now) {
    if (!mapping_midi_device()) return;               /* only when a controller is attached */
    if (!g_mclk_out.open) midi_clock_send_open();     /* lazily open the shared out port */
    if (!g_mclk_out.open) return;
    if (!g_led_seeded) {                              /* force a full initial sync so off-by-default */
        g_led_seeded = 1;                              /* states (keylock, play, etc.) are WRITTEN to the */
        memset(g_led_last, 0xFF, sizeof g_led_last);   /* controller once, not skipped by the 0==0 cache */
        memset(g_pad_led, 0xFF, sizeof g_pad_led);
    }
    Deck *da = &g_eng.deck[0], *db = &g_eng.deck[1];
    /* (action, deck, note, channel) -- same notes/chans as the button map */
    static const struct { int act; int deck; int num; int ch; } src[] = {
        {ACT_A_PLAY,0,0,0},{ACT_B_PLAY,1,0,1},
        {ACT_A_CUE, 0,1,0},{ACT_B_CUE, 1,1,1},
        {ACT_A_SYNC,0,2,0},{ACT_B_SYNC,1,2,1},
        {ACT_A_KEYLOCK,0,0x29,0},{ACT_B_KEYLOCK,1,0x29,1},
        {ACT_A_LOOP,0,3,0},{ACT_B_LOOP,1,3,1},
        {ACT_A_PFL, 0,27,0},{ACT_B_PFL,1,27,1},
        {ACT_A_FX1,0,5,8},{ACT_B_FX1,1,5,9},              /* FX1 paddles (note 0x05) */
        {ACT_A_FX2,0,0,8},{ACT_B_FX2,1,0,9},              /* FX2 paddles (note 0x00) */
        {ACT_HOT1,0,20,4},{ACT_HOT2,0,21,4},{ACT_HOT3,0,22,4},{ACT_HOT4,0,23,4},
        {ACT_HOT5,0,24,4},{ACT_HOT6,0,25,4},{ACT_HOT7,0,26,4},{ACT_HOT8,0,27,4},
        {ACT_B_HOT1,1,20,5},{ACT_B_HOT2,1,21,5},{ACT_B_HOT3,1,22,5},{ACT_B_HOT4,1,23,5},
        {ACT_B_HOT5,1,24,5},{ACT_B_HOT6,1,25,5},{ACT_B_HOT7,1,26,5},{ACT_B_HOT8,1,27,5},
    };
    for (unsigned i = 0; i < sizeof src / sizeof src[0]; i++) {
        Deck *d = src[i].deck ? db : da;
        int slot = src[i].num - 20;                    /* hot-cue index, valid for pads */
        int on;
        uint8_t col;
        if (src[i].act == ACT_A_PLAY || src[i].act == ACT_B_PLAY)
            on = d->playing && !d->cue_preview;                 /* BiLED: full on = 0x7F */
        else if (src[i].act == ACT_A_LOOP || src[i].act == ACT_B_LOOP)
            on = d->loop_on;
        else if (src[i].act == ACT_A_SYNC || src[i].act == ACT_B_SYNC)
            on = d->sync;
        else if (src[i].act == ACT_A_KEYLOCK || src[i].act == ACT_B_KEYLOCK)
            on = d->keylock;                                 /* SHIFT+SYNC slot: bright = key lock on */
        else if (src[i].act == ACT_A_PFL  || src[i].act == ACT_B_PFL)
            on = g_eng.pfl[d->id];
        else if (src[i].act == ACT_A_CUE  || src[i].act == ACT_B_CUE)
            on = d->track ? 1 : 0;                              /* deck loaded */
        else if (src[i].act == ACT_A_FX1  || src[i].act == ACT_B_FX1 ||
                 src[i].act == ACT_A_FX2  || src[i].act == ACT_B_FX2) {
            int fk = src[i].deck;
            on = g_fx_eng[fk] != 0;                            /* FX section engaged? */
            col = on ? 5 : 1;                                   /* blue: bright engaged, dim rest */
            if (col == (uint8_t)g_led_last[src[i].act]) continue;
            g_led_last[src[i].act] = (uint32_t)col;
            uint8_t b[3] = { (uint8_t)(0x90 | src[i].ch), (uint8_t)src[i].num, col };
            plat_midi_out_write(b, 3);
            continue;
        }
        else {                                                  /* pads: colour per slot */
            on = (d->cues.mask >> slot) & 1;                    /* stored in the CueBank the pads write */
            col = on ? HOT_LED[slot] : HOT_EMPTY_LED;           /* its colour, or visible empty */
            /* Render both pad layers: the normal note (0x14+slot) AND the SHIFT
             * layer (0x1C+slot, i.e. num+8), because the Mixtour swaps its LED
             * output to the shift layer while SHIFT is held.  Cache per note so
             * the two layers never fight over one ACT slot. */
            for (int layer = 0; layer < 2; layer++) {
                int n = src[i].num + 8 * layer;
                if (col == (uint8_t)g_pad_led[src[i].ch][n]) continue;
                g_pad_led[src[i].ch][n] = (uint32_t)col;
                uint8_t b[3] = { (uint8_t)(0x90 | src[i].ch), (uint8_t)n, col };
                plat_midi_out_write(b, 3);
            }
            continue;
        }
        /* transport buttons are bi-colour (red/blue) LEDs; value = hue + brightness.
         * Decks A/B (index 0/1) are BLUE: dim/border=2, bright/full=6 (captured
         * on the hardware).  Values 8-63 are the controller's own pulse/animation
         * states -- earlier attempts used 15 and 0x7F which are pulses, not
         * steady lamps, which is why they looked dim (15) or flashed (0x7F). */
        col = on ? 6 : 0;
        if (col == (uint8_t)g_led_last[src[i].act]) continue;    /* unchanged colour */
        g_led_last[src[i].act] = (uint32_t)col;
        uint8_t b[3] = { (uint8_t)(0x90 | src[i].ch), (uint8_t)src[i].num, col };
        plat_midi_out_write(b, 3);
    }
    /* VU meters: CC 0x1F on the deck's channel (0xB0 deck A, 0xB1 deck B),
     * value 0-5 = green segments lit, 6 = red top (clip).  Fed by g_ui.vu_pre[k]
     * (continuous() updates it before we run).  DJ meters are dB-scaled, not
     * linear: convert the linear
     * amplitude to dBFS and light one 8 dB green segment per 40 dB below
     * full-scale, so a quiet/mid track drives the meter the way a hardware
     * VU does instead of sitting at the bottom from a linear 0..1 readout.
     * Red (6) = red clip segment, lit at 0 dBFS.  Uses the PRE-FADER level
     * (g_ui.vu_pre: after gain/EQ/FX, before the channel fader + crossfader),
     * so the deck reads full strength regardless of channel/crossfader position.
     * Differential per deck so a steady level doesn't flood the USB pipe. */
    for (int k = 0; k < 2; k++) {
        float v = g_ui.vu_pre[k];
        int seg = 0;
        if (v > 0.00001f) {
            float db = 20.f * log10f(v);              /* linear amp -> dBFS */
            if (db >= -1.f)        seg = 6;           /* red clip at ~0 dB */
            else if (db >= -9.f)   seg = 5;
            else if (db >= -17.f)  seg = 4;
            else if (db >= -25.f)  seg = 3;
            else if (db >= -33.f)  seg = 2;
            else if (db >= -41.f)  seg = 1;
            else                   seg = 0;
        }
        if (seg == g_vu_last[k]) continue;
        g_vu_last[k] = seg;
        uint8_t b[3] = { (uint8_t)(0xB0 + k), 0x1F, (uint8_t)seg };
        plat_midi_out_write(b, 3);
    }
    (void)now;
}

static const struct { const char *key, *name; int deck, cont; } ACT[NACT] = {
    [ACT_JUMP_SMALL] = {"JUMP_SMALL","Beat jump size /2",0,0},
    [ACT_JUMP_BIG] = {"JUMP_BIG","Beat jump size x2",0,0},
    [ACT_SLIP] = {"SLIP","Slip mode",0,0},
    [ACT_VINYL] = {"VINYL","Vinyl jog",0,0},
    [ACT_ROLL] = {"ROLL","Beat roll (hold)",0,0},
    [ACT_SHIFT_DOWN] = {"KEY_DOWN","Key shift -1 semitone",0,0},
    [ACT_SHIFT_UP] = {"KEY_UP","Key shift +1 semitone",0,0},
    [ACT_SHIFT_RESET] = {"KEY_RESET","Reset key shift",0,0},
    [ACT_REV_TOGGLE] = {"REV_TOGGLE","Reverse on / off",0,0},
    [ACT_SLIP_REV] = {"SLIP_REV","Slip reverse (hold)",0,0},
    [ACT_REVERSE] = {"REVERSE","Reverse (hold)",0,0},
    [ACT_LOOP_IN] = {"LOOP_IN","Loop in",0,0},
    [ACT_LOOP_OUT] = {"LOOP_OUT","Loop out",0,0},
    [ACT_MEM_SAVE] = {"MEM_SAVE","Memory cue / loop",0,0},
    [ACT_MEM_PREV] = {"MEM_PREV","Previous memory",0,0},
    [ACT_MEM_NEXT] = {"MEM_NEXT","Next memory",0,0},
    [ACT_MEM_DELETE] = {"MEM_DELETE","Delete memory",0,0},
    [ACT_HOT_CLEAR] = {"HOT_CLEAR","Delete last hot cue",0,0},
    [ACT_SYNC_MASTER] = {"SYNC_MASTER","Switch beat master",-1,0},
    [ACT_RELOOP] = {"RELOOP","Reloop / exit",0,0},
    [ACT_MIXER] = {"MIXER","Show mixer", -1,0},
    [ACT_MIX_MODE] = {"MIX_MODE","Mixer mode: sticks set EQ / VOL", -1,0},
    [ACT_BANK] = {"BANK","Hot cue bank",0,0},
    [ACT_HOT1] = {"HOT1","Hot cue A / E",0,0},
    [ACT_HOT2] = {"HOT2","Hot cue B / F",0,0},
    [ACT_HOT3] = {"HOT3","Hot cue C / G",0,0},
    [ACT_HOT4] = {"HOT4","Hot cue D / H",0,0},
    [ACT_HOT5] = {"HOT5","Hot cue 5 / E",0,0},
    [ACT_HOT6] = {"HOT6","Hot cue 6 / F",0,0},
    [ACT_HOT7] = {"HOT7","Hot cue 7 / G",0,0},
    [ACT_HOT8] = {"HOT8","Hot cue 8 / H",0,0},
    [ACT_B_HOT1] = {"B_HOT1","Deck B  hot cue 1 / A",1,0},
    [ACT_B_HOT2] = {"B_HOT2","Deck B  hot cue 2 / B",1,0},
    [ACT_B_HOT3] = {"B_HOT3","Deck B  hot cue 3 / C",1,0},
    [ACT_B_HOT4] = {"B_HOT4","Deck B  hot cue 4 / D",1,0},
    [ACT_B_HOT5] = {"B_HOT5","Deck B  hot cue 5 / E",1,0},
    [ACT_B_HOT6] = {"B_HOT6","Deck B  hot cue 6 / F",1,0},
    [ACT_B_HOT7] = {"B_HOT7","Deck B  hot cue 7 / G",1,0},
    [ACT_B_HOT8] = {"B_HOT8","Deck B  hot cue 8 / H",1,0},
    [ACT_PITCH_DOWN] = {"PITCH_DOWN","Tempo -",0,0},
    [ACT_PITCH_UP] = {"PITCH_UP","Tempo +",0,0},
    [ACT_A_PITCH_DOWN] = {"A_PITCH_DOWN","Deck A  tempo -",0,0},
    [ACT_A_PITCH_UP] = {"A_PITCH_UP","Deck A  tempo +",0,0},
    [ACT_B_PITCH_DOWN] = {"B_PITCH_DOWN","Deck B  tempo -",1,0},
    [ACT_B_PITCH_UP] = {"B_PITCH_UP","Deck B  tempo +",1,0},
    [ACT_BROWSE_SCROLL] = { "BROWSE_SCROLL", "Browse encoder scroll", -1, 1 },
    [ACT_MASTER_TEMPO]  = { "MASTER_TEMPO", "SHIFT+browse encoder: master tempo", -1, 1 },
    [ACT_BROWSE_ANALYSE]= { "BROWSE_ANALYSE", "SHIFT+browse encoder CLICK: reanalyse selected track BPM", -1, 0 },
    [ACT_A_FX_BANK_DN] = { "A_FX_BANK_DN", "Deck A  FX param -", 0, 0 },
    [ACT_A_FX_BANK_UP] = { "A_FX_BANK_UP", "Deck A  FX param +", 0, 0 },
    [ACT_B_FX_BANK_DN] = { "B_FX_BANK_DN", "Deck B  FX param -", 1, 0 },
    [ACT_B_FX_BANK_UP] = { "B_FX_BANK_UP", "Deck B  FX param +", 1, 0 },
    [ACT_A_FX1] = { "A_FX1", "Deck A  FX1 paddle (engage)", 0, 0 },
    [ACT_B_FX1] = { "B_FX1", "Deck B  FX1 paddle (engage)", 1, 0 },
    [ACT_A_FX2] = { "A_FX2", "Deck A  FX2 paddle (engage)", 0, 0 },
    [ACT_B_FX2] = { "B_FX2", "Deck B  FX2 paddle (engage)", 1, 0 },
    [ACT_FX_DRY] = { "FX_DRY", "FX dry / wet (both decks)", -1, 1 },
    [ACT_FX_PARAM_DN] = { "FX_PARAM_DN", "FX param ◀", -1, 0 },
    [ACT_FX_PARAM_UP] = { "FX_PARAM_UP", "FX param ▶", -1, 0 },
    [ACT_A_FX_DRY] = { "A_FX_DRY", "Deck A  FX dry / wet", 0, 1 },
    [ACT_B_FX_DRY] = { "B_FX_DRY", "Deck B  FX dry / wet", 1, 1 },
    [ACT_A_GRID_EDIT] = { "A_GRID_EDIT", "Deck A  GRID EDIT (SHIFT+LOOP): open grid editor", 0, 0 },
    [ACT_B_GRID_EDIT] = { "B_GRID_EDIT", "Deck B  GRID EDIT (SHIFT+LOOP): open grid editor", 1, 0 },
    [ACT_A_GRID_DOWN] = { "A_GRID_DOWN", "Deck A  set grid downbeat at playhead (SHIFT+NEURAL)", 0, 0 },
    [ACT_B_GRID_DOWN] = { "B_GRID_DOWN", "Deck B  set grid downbeat at playhead (SHIFT+NEURAL)", 1, 0 },
    [ACT_A_LOAD] = { "A_LOAD", "Load selected track - Deck A", 0, 0 },
    [ACT_B_LOAD] = { "B_LOAD", "Load selected track - Deck B", 1, 0 },
    [ACT_MIDI_SHIFT] = { "MIDI_SHIFT", "Mixtour SHIFT latch (SHIFT+pad deletes cue)", -1, 0 },
    [ACT_NONE]         = { "NONE", "--", -1, 0 },
    [ACT_A_CUE]        = { "A_CUE", "Deck A  CUE", 0, 0 },
    [ACT_A_PLAY]       = { "A_PLAY", "Deck A  PLAY / PAUSE", 0, 0 },
    [ACT_A_SYNC]       = { "A_SYNC", "Deck A  SYNC", 0, 0 },
    [ACT_A_LOOP]       = { "A_LOOP", "Deck A  Auto beat loop", 0, 0 },
    [ACT_A_LOOP_X2]    = { "A_LOOP_X2", "Deck A  loop x2", 0, 0 },
    [ACT_A_LOOP_HALF]  = { "A_LOOP_HALF", "Deck A  loop \xC3\xB7" "2", 0, 0 },
    [ACT_A_KEYLOCK]    = { "A_KEYLOCK", "Deck A  KEY LOCK", 0, 0 },
    [ACT_A_HPF]        = { "A_HPF", "Deck A  HPF LOCK", 0, 0 },
    [ACT_A_TEMPO0]     = { "A_TEMPO0", "Deck A  tempo to 0", 0, 0 },
    [ACT_A_JUMP_FWD]   = { "A_JUMP_FWD", "Deck A  beat jump forward", 0, 0 },
    [ACT_A_JUMP_BACK]  = { "A_JUMP_BACK", "Deck A  beat jump back", 0, 0 },
    [ACT_A_PFL]        = { "A_PFL", "Deck A  headphone cue", 0, 0 },
    [ACT_A_KILL_HI]    = { "A_KILL_HI", "Deck A  EQ HI kill", 0, 0 },
    [ACT_A_KILL_MID]   = { "A_KILL_MID", "Deck A  EQ MID kill", 0, 0 },
    [ACT_A_KILL_LOW]   = { "A_KILL_LOW", "Deck A  EQ LOW kill", 0, 0 },
    [ACT_A_EQ_RESET]   = { "A_EQ_RESET", "Deck A  EQ reset (flat)", 0, 0 },
    [ACT_A_GAIN_UP]    = { "A_GAIN_UP", "Deck A  GAIN +1 dB", 0, 0 },
    [ACT_A_GAIN_DOWN]  = { "A_GAIN_DOWN", "Deck A  GAIN -1 dB", 0, 0 },
    [ACT_A_GAIN_RESET] = { "A_GAIN_RESET", "Deck A  GAIN back to auto (0 dB)", 0, 0 },
    [ACT_B_CUE]        = { "B_CUE", "Deck B  CUE", 1, 0 },
    [ACT_B_PLAY]       = { "B_PLAY", "Deck B  PLAY / PAUSE", 1, 0 },
    [ACT_B_SYNC]       = { "B_SYNC", "Deck B  SYNC", 1, 0 },
    [ACT_B_LOOP]       = { "B_LOOP", "Deck B  LOOP on / off", 1, 0 },
    [ACT_B_LOOP_X2]    = { "B_LOOP_X2", "Deck B  loop x2", 1, 0 },
    [ACT_B_LOOP_HALF]  = { "B_LOOP_HALF", "Deck B  loop \xC3\xB7" "2", 1, 0 },
    [ACT_B_KEYLOCK]    = { "B_KEYLOCK", "Deck B  KEY LOCK", 1, 0 },
    [ACT_B_HPF]        = { "B_HPF", "Deck B  HPF LOCK", 1, 0 },
    [ACT_B_TEMPO0]     = { "B_TEMPO0", "Deck B  tempo to 0", 1, 0 },
    [ACT_B_JUMP_FWD]   = { "B_JUMP_FWD", "Deck B  beat jump +16", 1, 0 },
    [ACT_B_JUMP_BACK]  = { "B_JUMP_BACK", "Deck B  beat jump -16", 1, 0 },
    [ACT_B_PFL]        = { "B_PFL", "Deck B  headphone cue", 1, 0 },
    [ACT_B_KILL_HI]    = { "B_KILL_HI", "Deck B  EQ HI kill", 1, 0 },
    [ACT_B_KILL_MID]   = { "B_KILL_MID", "Deck B  EQ MID kill", 1, 0 },
    [ACT_B_KILL_LOW]   = { "B_KILL_LOW", "Deck B  EQ LOW kill", 1, 0 },
    [ACT_B_EQ_RESET]   = { "B_EQ_RESET", "Deck B  EQ reset (flat)", 1, 0 },
    [ACT_B_GAIN_UP]    = { "B_GAIN_UP", "Deck B  GAIN +1 dB", 1, 0 },
    [ACT_B_GAIN_DOWN]  = { "B_GAIN_DOWN", "Deck B  GAIN -1 dB", 1, 0 },
    [ACT_B_GAIN_RESET] = { "B_GAIN_RESET", "Deck B  GAIN back to auto (0 dB)", 1, 0 },
    [ACT_XF_LEFT]      = { "XF_LEFT", "Crossfader towards A (hold slides)", -1, 0 },
    [ACT_XF_RIGHT]     = { "XF_RIGHT", "Crossfader towards B (hold slides)", -1, 0 },
    [ACT_XF_A]         = { "XF_A", "Crossfader hard A", -1, 0 },
    [ACT_XF_B]         = { "XF_B", "Crossfader hard B", -1, 0 },
    [ACT_XF_CENTRE]    = { "XF_CENTRE", "Crossfader centre", -1, 0 },
    [ACT_ZOOM_IN]      = { "ZOOM_IN", "Waveform zoom in", -1, 0 },
    [ACT_ZOOM_OUT]     = { "ZOOM_OUT", "Waveform zoom out", -1, 0 },
    [ACT_QUANTIZE]     = { "QUANTIZE", "Quantize on / off", -1, 0 },
    [ACT_BROWSER]      = { "BROWSER", "Open BROWSE", -1, 0 },
    [ACT_MASTER_UP]    = { "MASTER_UP", "Master gain +1 dB", -1, 0 },
    [ACT_MASTER_DOWN]  = { "MASTER_DOWN", "Master gain -1 dB", -1, 0 },
    [ACT_MASTER_RESET] = { "MASTER_RESET", "Master gain back to 0 dB", -1, 0 },
    [ACT_A_JOG] = { "A_JOG", "Deck A  jog wheel CC (+1 / 127)", 0, 1 },
    [ACT_B_JOG] = { "B_JOG", "Deck B  jog wheel CC (+1 / 127)", 1, 1 },
    [ACT_A_JOG64] = { "A_JOG64", "Deck A  jog wheel CC (65 / 63)", 0, 1 },
    [ACT_B_JOG64] = { "B_JOG64", "Deck B  jog wheel CC (65 / 63)", 1, 1 },
    [ACT_XFADER]       = { "XFADER", "Crossfader (MIDI fader)", -1, 1 },
    [ACT_A_VOL]        = { "A_VOL", "Deck A  volume (MIDI fader)", 0, 1 },
    [ACT_B_VOL]        = { "B_VOL", "Deck B  volume (MIDI fader)", 1, 1 },
    [ACT_A_FX]         = { "A_FX", "Deck A  stick FX amount (MIDI knob)", 0, 1 },
    [ACT_B_FX]         = { "B_FX", "Deck B  stick FX amount (MIDI knob)", 1, 1 },
    [ACT_A_TEMPO]      = { "A_TEMPO", "Deck A  tempo (MIDI fader)", 0, 1 },
    [ACT_B_TEMPO]      = { "B_TEMPO", "Deck B  tempo (MIDI fader)", 1, 1 },
    [ACT_CUE_MIX]      = { "CUE_MIX", "Headphone cue / master mix (MIDI knob)", -1, 1 },
    [ACT_CUE_VOL]      = { "CUE_VOL", "Headphone level (MIDI knob)", -1, 1 },
    [ACT_A_EQ_HI]      = { "A_EQ_HI", "Deck A  EQ HI (MIDI knob)", 0, 1 },
    [ACT_A_EQ_MID]     = { "A_EQ_MID", "Deck A  EQ MID (MIDI knob)", 0, 1 },
    [ACT_A_EQ_LOW]     = { "A_EQ_LOW", "Deck A  EQ LOW (MIDI knob)", 0, 1 },
    [ACT_B_EQ_HI]      = { "B_EQ_HI", "Deck B  EQ HI (MIDI knob)", 1, 1 },
    [ACT_B_EQ_MID]     = { "B_EQ_MID", "Deck B  EQ MID (MIDI knob)", 1, 1 },
    [ACT_B_EQ_LOW]     = { "B_EQ_LOW", "Deck B  EQ LOW (MIDI knob)", 1, 1 },
    [ACT_A_GAIN]       = { "A_GAIN", "Deck A  GAIN +-12 dB (MIDI knob)", 0, 1 },
    [ACT_B_GAIN]       = { "B_GAIN", "Deck B  GAIN +-12 dB (MIDI knob)", 1, 1 },
    [ACT_MASTER_GAIN]  = { "MASTER_GAIN", "Master gain -12..+6 dB (MIDI knob)", -1, 1 },
    [ACT_A_STEM_VOC]   = { "A_STEM_VOC", "Deck A  stem VOCALS mute", 0, 0 },
    [ACT_A_STEM_DRM]   = { "A_STEM_DRM", "Deck A  stem DRUMS mute", 0, 0 },
    [ACT_A_STEM_BAS]   = { "A_STEM_BAS", "Deck A  stem BASS mute", 0, 0 },
    [ACT_A_STEM_INS]   = { "A_STEM_INS", "Deck A  stem OTHER (INS) mute", 0, 0 },
    [ACT_A_STEMS_ALL]  = { "A_STEMS_ALL", "Deck A  all stems back on", 0, 0 },
    [ACT_B_STEM_VOC]   = { "B_STEM_VOC", "Deck B  stem VOCALS mute", 1, 0 },
    [ACT_B_STEM_DRM]   = { "B_STEM_DRM", "Deck B  stem DRUMS mute", 1, 0 },
    [ACT_B_STEM_BAS]   = { "B_STEM_BAS", "Deck B  stem BASS mute", 1, 0 },
    [ACT_B_STEM_INS]   = { "B_STEM_INS", "Deck B  stem OTHER (INS) mute", 1, 0 },
    [ACT_B_STEMS_ALL]  = { "B_STEMS_ALL", "Deck B  all stems back on", 1, 0 },
    [ACT_A_STEM_VOC_VOL] = { "A_STEM_VOC_VOL", "Deck A  stem VOCALS level (MIDI fader)", 0, 1 },
    [ACT_A_STEM_DRM_VOL] = { "A_STEM_DRM_VOL", "Deck A  stem DRUMS level (MIDI fader)", 0, 1 },
    [ACT_A_STEM_BAS_VOL] = { "A_STEM_BAS_VOL", "Deck A  stem BASS level (MIDI fader)", 0, 1 },
    [ACT_A_STEM_INS_VOL] = { "A_STEM_INS_VOL", "Deck A  stem OTHER level (MIDI fader)", 0, 1 },
    [ACT_B_STEM_VOC_VOL] = { "B_STEM_VOC_VOL", "Deck B  stem VOCALS level (MIDI fader)", 1, 1 },
    [ACT_B_STEM_DRM_VOL] = { "B_STEM_DRM_VOL", "Deck B  stem DRUMS level (MIDI fader)", 1, 1 },
    [ACT_B_STEM_BAS_VOL] = { "B_STEM_BAS_VOL", "Deck B  stem BASS level (MIDI fader)", 1, 1 },
    [ACT_B_STEM_INS_VOL] = { "B_STEM_INS_VOL", "Deck B  stem OTHER level (MIDI fader)", 1, 1 },
};

const char *action_name(int a) { return a > 0 && a < NACT ? ACT[a].name : "--"; }
int action_deck(int a) { return a > 0 && a < NACT ? ACT[a].deck : -1; }
int action_continuous(int a) { return a > 0 && a < NACT ? ACT[a].cont : 0; }

/* the original fixed layout, plus the stems while START is held */
static void hotcue_layer_defaults(int *t) {
    t[B_LEFT] = ACT_HOT1; t[B_UP] = ACT_HOT2; t[B_DOWN] = ACT_HOT3; t[B_RIGHT] = ACT_HOT4;
    t[B_Y] = ACT_HOT5; t[B_X] = ACT_HOT6; t[B_B] = ACT_HOT7; t[B_A] = ACT_HOT8;
}
static void start_layer_defaults(void) {
    int *t = g_pad_map[LAYER_START];
    t[B_X] = ACT_B_STEM_VOC; t[B_Y] = ACT_B_STEM_DRM; t[B_A] = ACT_B_STEM_BAS; t[B_B] = ACT_B_STEM_INS;
    t[B_L1] = ACT_A_STEM_VOC; t[B_R1] = ACT_A_STEM_INS; t[B_L2] = ACT_A_STEM_DRM; t[B_R2] = ACT_A_STEM_BAS;
    t[B_L3] = ACT_A_KEYLOCK; t[B_R3] = ACT_B_KEYLOCK;
}
/* Reloop Mixtour Pro -- built-in MIDI map.
 * Translated 1:1 from Algoriddim's official "Mixtour PRO SJ" djay map (plist).
 * The Mixtour is a fixed 4-deck controller sent on stable MIDI channels:
 *   ch 0/1  = deck 1/2 transport+EQ+gain+fader  (left/right halves)
 *   ch 15   = mixer (crossfader, monitor mix)
 *   ch 4/5  = the 8 pads (deck 1 / deck 2)
 * Deck 1 -> deck A, deck 2 -> deck B.  messageType 1 = note, 3 = CC.
 * A middle-detent is a bipolar knob: deck4all's centre-zero handling maps it. */
static void mixtour_midi_defaults(void) {
    g_midi_map[ACT_A_PLAY] = (MidiBind){1,0,0};      g_midi_map[ACT_B_PLAY] = (MidiBind){1,1,0};
    g_midi_map[ACT_A_CUE]  = (MidiBind){1,0,1};      g_midi_map[ACT_B_CUE]  = (MidiBind){1,1,1};
    g_midi_map[ACT_A_SYNC] = (MidiBind){1,0,2};      g_midi_map[ACT_B_SYNC] = (MidiBind){1,1,2};
    /* SHIFT+SYNC = note 0x29 on the deck channel (captured on-device): a clean
     * per-deck KEY LOCK toggle, no shift-latch needed.  The 0x29 note is what
     * the Mixtour sends when SYNC is pressed while SHIFT is held. */
    g_midi_map[ACT_A_KEYLOCK] = (MidiBind){1,0,0x29}; g_midi_map[ACT_B_KEYLOCK] = (MidiBind){1,1,0x29};
    g_midi_map[ACT_A_LOOP] = (MidiBind){1,0,3};      g_midi_map[ACT_B_LOOP] = (MidiBind){1,1,3};
    g_midi_map[ACT_A_JUMP_BACK] = (MidiBind){1,0,12}; g_midi_map[ACT_B_JUMP_BACK] = (MidiBind){1,1,12};
    g_midi_map[ACT_A_PITCH_DOWN] = (MidiBind){1,0,39}; g_midi_map[ACT_B_PITCH_DOWN] = (MidiBind){1,1,39};
    g_midi_map[ACT_A_PITCH_UP]   = (MidiBind){1,0,40}; g_midi_map[ACT_B_PITCH_UP]   = (MidiBind){1,1,40};
    g_midi_map[ACT_A_GAIN] = (MidiBind){2,0,22};     g_midi_map[ACT_B_GAIN] = (MidiBind){2,1,22};
    g_midi_map[ACT_A_EQ_HI] = (MidiBind){2,0,23};    g_midi_map[ACT_B_EQ_HI] = (MidiBind){2,1,23};
    g_midi_map[ACT_A_EQ_MID]= (MidiBind){2,0,24};    g_midi_map[ACT_B_EQ_MID]=(MidiBind){2,1,24};
    g_midi_map[ACT_A_EQ_LOW]=(MidiBind){2,0,25};     g_midi_map[ACT_B_EQ_LOW]=(MidiBind){2,1,25};
    /* The FILTER knob is the deck's HPF (bipolar).  deck4all maps a bilateral
     * knob to ACT_*_FX (stick FX amount); a clean filter kill lives on EQ. */
    g_midi_map[ACT_A_FX] = (MidiBind){2,0,26};       g_midi_map[ACT_B_FX] = (MidiBind){2,1,26};
    g_midi_map[ACT_A_VOL] = (MidiBind){2,0,28};      g_midi_map[ACT_B_VOL] = (MidiBind){2,1,28};
    g_midi_map[ACT_XFADER] = (MidiBind){2,15,8};
    g_midi_map[ACT_CUE_MIX] = (MidiBind){2,15,13};
    g_midi_map[ACT_A_PFL] = (MidiBind){1,0,27};      g_midi_map[ACT_B_PFL] = (MidiBind){1,1,27};
    /* SHIFT = global note 0x00 on ch15 (0x9F), per the hardware capture */
    g_midi_map[ACT_MIDI_SHIFT] = (MidiBind){1,15,0};
    /* browse button + encoder (mixer side, ch15), load (pad row) and the two FX
     * bank buttons + dry/wet knob per deck (FX section).  Straight from the map:
     *   browse back=note7, browse=note6, library rotary=CC0 (ch15)
     *   load deck A=note10 ch4, deck B=note10 ch5,  FX param=CC2 (shared),
     *   FX1 bank prev/next=note11/12, FX2 prev/next=note13/14 (ch8 deck A, ch9 B) */
    g_midi_map[ACT_BROWSER] = (MidiBind){1,15,6};
    g_midi_map[ACT_BROWSE_SCROLL] = (MidiBind){2,15,0};   /* browse rotary, no SHIFT (0 = scroll) */
    g_midi_map[ACT_MASTER_TEMPO]  = (MidiBind){2,15,1};   /* SHIFT+encoder: the Mixtour bakes SHIFT into the CC note (n0 plain -> n1 shifted), so this note IS the SHIFT+browse rotary = MASTER TEMPO */
    /* SHIFT+browse encoder CLICK.  Unlike the rotary (which bakes SHIFT into a
     * different CC note), the encoder's push sends the SAME note 0x07 whether or
     * not SHIFT is held (captured on-device), and the SHIFT button arrives as a
     * separate ch15 n00 event BEFORE the click.  So bind the click note here and
     * gate the action on the g_midi_shift latch inside run_act. */
    g_midi_map[ACT_BROWSE_ANALYSE] = (MidiBind){1,15,0x07};
    g_midi_map[ACT_A_LOAD] = (MidiBind){1,4,10};      g_midi_map[ACT_B_LOAD] = (MidiBind){1,5,10};
    g_midi_map[ACT_A_FX_BANK_UP] = (MidiBind){1,8,12}; g_midi_map[ACT_A_FX_BANK_DN] = (MidiBind){1,8,11};
    g_midi_map[ACT_B_FX_BANK_UP] = (MidiBind){1,9,12}; g_midi_map[ACT_B_FX_BANK_DN] = (MidiBind){1,9,11};
    /* physical FX section (djay factory map): per deck — FX1 paddle note 0x05,
     * FX2 (SHIFT+paddle) note 0x00 on the deck's FX channel (8=A, 9=B); shared
     * dry/wet = CC 0x02 and param ◀/▶ = notes 0x03/0x04, both on ch15. */
    g_midi_map[ACT_A_FX1] = (MidiBind){1,8,5};    g_midi_map[ACT_B_FX1] = (MidiBind){1,9,5};
    g_midi_map[ACT_A_FX2] = (MidiBind){1,8,0};    g_midi_map[ACT_B_FX2] = (MidiBind){1,9,0};
    g_midi_map[ACT_FX_DRY] = (MidiBind){2,15,2};
    g_midi_map[ACT_FX_PARAM_DN] = (MidiBind){1,15,3};
    g_midi_map[ACT_FX_PARAM_UP] = (MidiBind){1,15,4};
    /* Grid editing (official Mixtour Pro map): SHIFT+LOOP = note 0x40 on the
     * deck channel -> open the grid editor; SHIFT+NEURAL (STEMS EQ button) =
     * note 0x25 on the deck's pad channel -> set the grid downbeat at the
     * playhead.  Both are baked SHIFT notes, exactly like SHIFT+SYNC=0x29. */
    g_midi_map[ACT_A_GRID_EDIT] = (MidiBind){1,0,0x40}; g_midi_map[ACT_B_GRID_EDIT] = (MidiBind){1,1,0x40};
    g_midi_map[ACT_A_GRID_DOWN] = (MidiBind){1,4,0x25}; g_midi_map[ACT_B_GRID_DOWN] = (MidiBind){1,5,0x25};
    g_midi_map[ACT_HOT1] = (MidiBind){1,4,20};  g_midi_map[ACT_HOT2] = (MidiBind){1,4,21};
    g_midi_map[ACT_HOT3] = (MidiBind){1,4,22};  g_midi_map[ACT_HOT4] = (MidiBind){1,4,23};
    g_midi_map[ACT_HOT5] = (MidiBind){1,4,24};  g_midi_map[ACT_HOT6] = (MidiBind){1,4,25};
    g_midi_map[ACT_HOT7] = (MidiBind){1,4,26};  g_midi_map[ACT_HOT8] = (MidiBind){1,4,27};
    g_midi_map[ACT_B_HOT1] = (MidiBind){1,5,20}; g_midi_map[ACT_B_HOT2] = (MidiBind){1,5,21};
    g_midi_map[ACT_B_HOT3] = (MidiBind){1,5,22}; g_midi_map[ACT_B_HOT4] = (MidiBind){1,5,23};
    g_midi_map[ACT_B_HOT5] = (MidiBind){1,5,24}; g_midi_map[ACT_B_HOT6] = (MidiBind){1,5,25};
    g_midi_map[ACT_B_HOT7] = (MidiBind){1,5,26}; g_midi_map[ACT_B_HOT8] = (MidiBind){1,5,27};
}

void mapping_defaults(void) {
    memset(g_pad_map, 0, sizeof g_pad_map);
    int *p = g_pad_map[0], *s = g_pad_map[1];
    p[B_LEFT] = ACT_XF_LEFT; p[B_RIGHT] = ACT_XF_RIGHT; p[B_UP] = ACT_ZOOM_IN; p[B_DOWN] = ACT_ZOOM_OUT;
    s[B_LEFT] = ACT_XF_A; s[B_RIGHT] = ACT_XF_B; s[B_DOWN] = ACT_XF_CENTRE; s[B_UP] = ACT_QUANTIZE;
    if (map_single) {
        int *h = g_pad_map[LAYER_START];
        p[B_A] = ACT_A_PLAY; p[B_B] = ACT_A_CUE; p[B_X] = ACT_A_KEYLOCK; p[B_Y] = ACT_MIXER;
        p[B_L1] = ACT_A_JUMP_BACK; p[B_R1] = ACT_A_JUMP_FWD;
        p[B_L2] = ACT_A_LOOP_HALF; p[B_R2] = ACT_A_LOOP_X2;
        p[B_START] = ACT_BROWSER;
        p[B_R3] = ACT_A_SYNC; p[B_L3] = ACT_A_PFL;
        s[B_R3] = ACT_A_TEMPO0;
        s[B_L1] = ACT_JUMP_SMALL; s[B_R1] = ACT_JUMP_BIG;
        s[B_X] = ACT_A_HPF; s[B_Y] = ACT_A_LOOP;
        s[B_A] = ACT_A_PFL; s[B_B] = ACT_MIXER;
        hotcue_layer_defaults(h);
        h[B_L1] = ACT_BANK; h[B_R1] = ACT_SYNC_MASTER;
        h[B_L2] = ACT_LOOP_IN; h[B_R2] = ACT_LOOP_OUT;
        h[B_L3] = ACT_SLIP; h[B_R3] = ACT_VINYL;
        memset(g_midi_map, 0, sizeof g_midi_map);
        return;
    }
    start_layer_defaults();
    p[B_Y] = ACT_A_CUE;  p[B_X] = ACT_A_PLAY;  p[B_B] = ACT_B_CUE;  p[B_A] = ACT_B_PLAY;
    p[B_L1] = ACT_A_SYNC; p[B_R1] = ACT_B_SYNC; p[B_L2] = ACT_A_LOOP; p[B_R2] = ACT_B_LOOP;
    p[B_START] = ACT_BROWSER; p[B_L3] = ACT_A_PFL; p[B_R3] = ACT_B_PFL;
    s[B_X] = ACT_A_HPF; s[B_Y] = ACT_A_TEMPO0; s[B_A] = ACT_B_HPF; s[B_B] = ACT_B_TEMPO0;
    s[B_L1] = ACT_A_LOOP_X2; s[B_L2] = ACT_A_LOOP_HALF; s[B_R1] = ACT_B_LOOP_X2; s[B_R2] = ACT_B_LOOP_HALF;
    s[B_L3] = ACT_A_JUMP_FWD; s[B_R3] = ACT_B_JUMP_FWD;
    int *fn = g_pad_map[LAYER_FN];
    hotcue_layer_defaults(fn);
    fn[B_L1] = ACT_BANK; fn[B_R1] = ACT_SYNC_MASTER;
    fn[B_L2] = ACT_LOOP_IN; fn[B_R2] = ACT_LOOP_OUT;
    fn[B_L3] = ACT_SLIP; fn[B_R3] = ACT_VINYL;
    memset(g_midi_map, 0, sizeof g_midi_map);
    mixtour_midi_defaults();           /* deck A/B -- give the Mixtour its map out of the box */
}

/* ---- doing things -------------------------------------------------------- */
static const float ZOOMS[] = { 2, 3, 4, 6, 8, 12, 16 };

static void zoom_step(int dir) {
    int z = 3;
    for (int i = 0; i < 7; i++) if (fabsf(ZOOMS[i] - g_ui.zoom) < 0.01f) z = i;
    z += dir; if (z < 0) z = 0; if (z > 6) z = 6;
    g_ui.zoom = ZOOMS[z];
    ui_toast("ZOOM %g s", g_ui.zoom);
}

static void pfl_toggle(int k) {
    g_eng.pfl[k] = !g_eng.pfl[k];
    ui_toast("DECK %c HEADPHONE CUE %s", 'A' + k, g_eng.pfl[k] ? "ON" : "OFF");
}

static const char *BAND[3] = { "HI", "MID", "LOW" };
static void eq_kill(int k, int band) {
    Deck *d = &g_eng.deck[k];
    d->eq_kill[band] = !d->eq_kill[band];
    ui_toast("DECK %c  %s %s", 'A' + k, BAND[band], d->eq_kill[band] ? "KILLED" : "BACK");
}
static void eq_reset(int k) {
    Deck *d = &g_eng.deck[k];
    for (int b = 0; b < 3; b++) { d->eq[b] = 0.5f; d->eq_kill[b] = 0; }
    ui_toast("DECK %c  EQ FLAT", 'A' + k);
}

static void stem_toggle(int k, int st) {
    Deck *d = &g_eng.deck[k];
    if (!deck_stem_mode(k)) { ui_toast("DECK %c: no stems on this track", 'A' + k); return; }
    d->stem_mute[st] = !d->stem_mute[st];
    ui_toast("DECK %c  %s %s", 'A' + k, STEM_SHORT[st], d->stem_mute[st] ? "MUTED" : "ON");
}
static void stems_all(int k) {
    Deck *d = &g_eng.deck[k];
    for (int s = 0; s < NSTEMS; s++) { d->stem_mute[s] = 0; d->stem_vol[s] = 1.f; }
    if (deck_stem_mode(k)) ui_toast("DECK %c  ALL STEMS ON", 'A' + k);
}

static void gain_step(int k, float step) {
    Deck *d = &g_eng.deck[k];
    deck_trim(d, step == 0 ? 0 : roundf(d->trim_db + step));
    float au = autogain_db(d->track);
    if (g_eng.ag_on) ui_toast("DECK %c  GAIN %+.0f dB  (auto %+.1f dB)", 'A' + k, d->trim_db, au);
    else ui_toast("DECK %c  GAIN %+.0f dB", 'A' + k, d->trim_db);
}

/* The FX section is its OWN individual FX on slot1 (LPF): the paddle just turns
 * it on/off and the shared dry/wet knob scales the wet amount (0..1).  It lives
 * in g_fx_sec[k] so it never touches g_midi_fx, which the deck FILTER dial owns
 * (slot0, HPF) -- that separation is what stops the two overlapping. */
static void fx_recompute(int k) {
    g_fx_sec[k] = g_fx_eng[k] ? g_fx_dry : 0.f;
}
static void action_down(int a) {
    if (a == ACT_MIDI_SHIFT) { g_midi_shift = 1; return; }
    if (a == ACT_A_FX1 || a == ACT_A_FX2 || a == ACT_B_FX1 || a == ACT_B_FX2) {
        /* FX section is one individual FX on slot1: either paddle engages it. */
        int k = (a == ACT_B_FX1 || a == ACT_B_FX2);
        g_fx_eng[k] = 1;
        g_fx_active = k;
        fx_recompute(k);
        return;
    }
    if (a == ACT_FX_PARAM_DN || a == ACT_FX_PARAM_UP) {
        int k = g_fx_active, dir = (a == ACT_FX_PARAM_UP) ? 1 : -1;
        int *v = &g_set.fx[k][1];                    /* always the FX section's slot (LPF) */
        *v = fx_cycle_step(*v, dir);                 /* skip FX the user hides in Settings > Advanced */
        g_eng.fx_type[k][1] = *v;
        ui_toast("DECK %c FX%c: %s", 'A' + k, '2', FX_NAMES[*v]);
        return;
    }
    Deck *A = &g_eng.deck[0], *B = &g_eng.deck[1];
    if (remote_library_client()) {
        /* In double-deck multiplayer (mode 4), ACT_B_* commands target deck B
         * on the host via the 0x100 flag; in single-deck modes both A and B
         * actions target the one assigned deck (no flag). */
        int dm = layout_double_multiplayer();
        int b_flag = 0x100;
        /* The copy for the headphones follows the host. Without a host these
         * buttons work on the copy itself. */
        int alone = g_set.single==2 && !link_connected();
        if (a == ACT_A_PLAY) { if (alone && B->track) deck_play(B); link_remote_command(LINK_CMD_PLAY,0); return; }
        if (a == ACT_B_PLAY) { if (alone && B->track) deck_play(B); link_remote_command(dm?LINK_CMD_PLAY|b_flag:LINK_CMD_PLAY,0); return; }
        if (a == ACT_A_CUE) { if (alone && B->track) deck_cue_down(B); link_remote_command(LINK_CMD_CUE_DOWN,0); return; }
        if (a == ACT_B_CUE) { if (alone && B->track) deck_cue_down(B); link_remote_command(dm?LINK_CMD_CUE_DOWN|b_flag:LINK_CMD_CUE_DOWN,0); return; }
        if (a>=ACT_HOT1 && a<=ACT_HOT8) {
            link_remote_command(LINK_CMD_HOT,a-ACT_HOT1); return;
        }
        switch(a) {
        case ACT_A_JUMP_FWD: link_remote_command(LINK_CMD_JUMP,g_set.jump_beats); return;
        case ACT_A_JUMP_BACK: link_remote_command(LINK_CMD_JUMP,-g_set.jump_beats); return;
        case ACT_B_JUMP_FWD: link_remote_command(dm?LINK_CMD_JUMP|b_flag:LINK_CMD_JUMP,g_set.jump_beats); return;
        case ACT_B_JUMP_BACK: link_remote_command(dm?LINK_CMD_JUMP|b_flag:LINK_CMD_JUMP,-g_set.jump_beats); return;
        case ACT_A_TEMPO0: link_remote_command(LINK_CMD_RESET,0); return;
        case ACT_B_TEMPO0: link_remote_command(dm?LINK_CMD_RESET|b_flag:LINK_CMD_RESET,0); return;
        case ACT_A_SYNC: link_remote_command(LINK_CMD_SYNC,0); return;
        case ACT_B_SYNC: link_remote_command(dm?LINK_CMD_SYNC|b_flag:LINK_CMD_SYNC,0); return;
        case ACT_A_PFL: if (alone) g_eng.pfl[1]=!g_eng.pfl[1]; link_remote_command(LINK_CMD_PFL,0); return;
        case ACT_B_PFL: if (alone) g_eng.pfl[1]=!g_eng.pfl[1]; link_remote_command(dm?LINK_CMD_PFL|b_flag:LINK_CMD_PFL,0); return;
        case ACT_A_KEYLOCK: link_remote_command(LINK_CMD_MT,0); return;
        case ACT_B_KEYLOCK: link_remote_command(dm?LINK_CMD_MT|b_flag:LINK_CMD_MT,0); return;
        case ACT_A_HPF: link_remote_command(LINK_CMD_HPF,0); return;
        case ACT_B_HPF: link_remote_command(dm?LINK_CMD_HPF|b_flag:LINK_CMD_HPF,0); return;
        case ACT_A_LOOP: link_remote_command(LINK_CMD_LOOP,0); return;
        case ACT_B_LOOP: link_remote_command(dm?LINK_CMD_LOOP|b_flag:LINK_CMD_LOOP,0); return;
        case ACT_A_LOOP_HALF: link_remote_command(LINK_CMD_SCALE,.5f); return;
        case ACT_B_LOOP_HALF: link_remote_command(dm?LINK_CMD_SCALE|b_flag:LINK_CMD_SCALE,.5f); return;
        case ACT_A_LOOP_X2: link_remote_command(LINK_CMD_SCALE,2); return;
        case ACT_B_LOOP_X2: link_remote_command(dm?LINK_CMD_SCALE|b_flag:LINK_CMD_SCALE,2); return;
        case ACT_PITCH_UP: case ACT_PITCH_DOWN: link_remote_command(LINK_CMD_TEMPO,a==ACT_PITCH_UP?.0005f:-.0005f); return;
        case ACT_A_PITCH_UP: case ACT_A_PITCH_DOWN: link_remote_command(LINK_CMD_TEMPO,a==ACT_A_PITCH_UP?.0005f:-.0005f); return;
        case ACT_B_PITCH_UP: case ACT_B_PITCH_DOWN: link_remote_command(dm?LINK_CMD_TEMPO|b_flag:LINK_CMD_TEMPO,a==ACT_B_PITCH_UP?.0005f:-.0005f); return;
        case ACT_QUANTIZE: link_remote_command(LINK_CMD_QUANTIZE,0); return;
        }
    }
    if (layout_single_deck() && action_deck(a) == 1) return;
    if (a>=ACT_SLIP && a<=ACT_SLIP_REV) { deck_perform(A,a,1); return; }
    switch (a) {
    case ACT_JUMP_SMALL: case ACT_JUMP_BIG:
        g_set.jump_beats = fminf(128, fmaxf(.5f,g_set.jump_beats*(a == ACT_JUMP_BIG ? 2.f : .5f)));
        ui_toast("Jump %g beats",g_set.jump_beats); break;
    case ACT_SYNC_MASTER: link_toggle_master(); break;
    case ACT_RELOOP: deck_reloop(A); break;
    case ACT_PITCH_DOWN: case ACT_PITCH_UP: deck_tempo_nudge(A,a == ACT_PITCH_UP ? .0005 : -.0005); break;
    case ACT_A_PITCH_DOWN: case ACT_A_PITCH_UP: deck_tempo_nudge(A,a == ACT_A_PITCH_UP ? .0005 : -.0005); break;
    case ACT_B_PITCH_DOWN: case ACT_B_PITCH_UP: deck_tempo_nudge(B,a == ACT_B_PITCH_UP ? .0005 : -.0005); break;
    case ACT_BANK: g_ui.bank ^= 1; ui_toast("Hot cues %s",g_ui.bank ? "E-H" : "A-D"); break;
    case ACT_HOT1: case ACT_HOT2: case ACT_HOT3: case ACT_HOT4:
    case ACT_HOT5: case ACT_HOT6: case ACT_HOT7: case ACT_HOT8:
        if (g_midi_shift && (A->cues.mask >> (4*g_ui.bank+a-ACT_HOT1) & 1)) deck_hot_delete(A,4*g_ui.bank+a-ACT_HOT1);
        else deck_hot(A,4*g_ui.bank+a-ACT_HOT1);
        break;
    case ACT_B_HOT1: case ACT_B_HOT2: case ACT_B_HOT3: case ACT_B_HOT4:
    case ACT_B_HOT5: case ACT_B_HOT6: case ACT_B_HOT7: case ACT_B_HOT8:
        if (g_midi_shift && (B->cues.mask >> (4*g_ui.bank+a-ACT_B_HOT1) & 1)) deck_hot_delete(B,4*g_ui.bank+a-ACT_B_HOT1);
        else deck_hot(B,4*g_ui.bank+a-ACT_B_HOT1);
        break;
    case ACT_MIXER:
        if (layout_single_deck()) { g_ui.hot_open = 0; g_ui.mixer_open ^= 1; }
        else g_set.hide_mixer ^= 1;
        break;
    case ACT_MIX_MODE:                                 /* single deck: its MIXER panel does this */
        if (layout_single_deck()) { g_ui.hot_open = 0; g_ui.mixer_open ^= 1; break; }
        g_ui.mixmode ^= 1;
        for (int k = 0; k < 2; k++) g_ui.mixmode_sel[k] = mixmode_count(k) - 1;   /* start on VOL */
        ui_toast(g_ui.mixmode ? "MIXER MODE  \xC2\xB7  shoulders pick, sticks set" : "MIXER MODE OFF");
        break;
    case ACT_A_CUE: deck_cue_down(A); break;          case ACT_B_CUE: deck_cue_down(B); break;
    case ACT_A_PLAY: deck_play(A); break;             case ACT_B_PLAY: deck_play(B); break;
    case ACT_A_SYNC: deck_sync_toggle(A); break;      case ACT_B_SYNC: deck_sync_toggle(B); break;
    case ACT_A_LOOP: deck_loop_toggle(A); break;      case ACT_B_LOOP: deck_loop_toggle(B); break;
    case ACT_A_LOOP_X2: deck_loop_scale(A, 2.f); break;   case ACT_B_LOOP_X2: deck_loop_scale(B, 2.f); break;
    case ACT_A_LOOP_HALF: deck_loop_scale(A, .5f); break; case ACT_B_LOOP_HALF: deck_loop_scale(B, .5f); break;
    case ACT_A_KEYLOCK: deck_keylock_toggle(A); break; case ACT_B_KEYLOCK: deck_keylock_toggle(B); break;
    case ACT_A_HPF: deck_hpf_toggle(A); break;        case ACT_B_HPF: deck_hpf_toggle(B); break;
    case ACT_A_TEMPO0: deck_tempo_reset(A); break;    case ACT_B_TEMPO0: deck_tempo_reset(B); break;
    case ACT_A_JUMP_FWD: deck_beat_jump(A, layout_single_deck() ? g_set.jump_beats : 16); break; case ACT_B_JUMP_FWD: deck_beat_jump(B, 16); break;
    case ACT_A_JUMP_BACK: deck_beat_jump(A, layout_single_deck() ? -g_set.jump_beats : -16); break; case ACT_B_JUMP_BACK: deck_beat_jump(B, -16); break;
    case ACT_A_PFL: pfl_toggle(0); break;             case ACT_B_PFL: pfl_toggle(1); break;
    case ACT_A_KILL_HI: eq_kill(0, 0); break;         case ACT_B_KILL_HI: eq_kill(1, 0); break;
    case ACT_A_KILL_MID: eq_kill(0, 1); break;        case ACT_B_KILL_MID: eq_kill(1, 1); break;
    case ACT_A_KILL_LOW: eq_kill(0, 2); break;        case ACT_B_KILL_LOW: eq_kill(1, 2); break;
    case ACT_A_EQ_RESET: eq_reset(0); break;          case ACT_B_EQ_RESET: eq_reset(1); break;
    case ACT_A_GAIN_UP: gain_step(0, 1); break;       case ACT_B_GAIN_UP: gain_step(1, 1); break;
    case ACT_A_GAIN_DOWN: gain_step(0, -1); break;    case ACT_B_GAIN_DOWN: gain_step(1, -1); break;
    case ACT_A_GAIN_RESET: gain_step(0, 0); break;    case ACT_B_GAIN_RESET: gain_step(1, 0); break;
    case ACT_XF_LEFT:  g_eng.xfade -= 0.05f; if (g_eng.xfade < 0) g_eng.xfade = 0; break;
    case ACT_XF_RIGHT: g_eng.xfade += 0.05f; if (g_eng.xfade > 1) g_eng.xfade = 1; break;
    case ACT_XF_A: g_eng.xfade = 0.f; ui_toast("CROSSFADER: A"); break;
    case ACT_XF_B: g_eng.xfade = 1.f; ui_toast("CROSSFADER: B"); break;
    case ACT_XF_CENTRE: g_eng.xfade = .5f; ui_toast("CROSSFADER: centre"); break;
    case ACT_A_FX_BANK_UP: case ACT_A_FX_BANK_DN:
    case ACT_B_FX_BANK_UP: case ACT_B_FX_BANK_DN: {
        int k = (a == ACT_B_FX_BANK_UP || a == ACT_B_FX_BANK_DN);
        int dir = (a == ACT_A_FX_BANK_UP || a == ACT_B_FX_BANK_UP) ? 1 : -1;
        int *v = &g_set.fx[k][0];                     /* FX1 (stick-up slot) */
        *v = fx_cycle_step(*v, dir); g_eng.fx_type[k][0] = *v;   /* skip hidden FX */
        ui_toast("DECK %c FX1: %s", k ? 'B' : 'A', FX_NAMES[*v]); break;
    }
    case ACT_A_LOAD: browser_load_deck(0); break;
    case ACT_B_LOAD: browser_load_deck(1); break;
    case ACT_A_GRID_EDIT: if (A->track) editor_open(A->track->path, g_lib.cache); break;
    case ACT_B_GRID_EDIT: if (B->track) editor_open(B->track->path, g_lib.cache); break;
    case ACT_A_GRID_DOWN: grid_set_downbeat(A); break;
    case ACT_B_GRID_DOWN: grid_set_downbeat(B); break;
    case ACT_A_STEM_VOC: case ACT_A_STEM_DRM: case ACT_A_STEM_BAS: case ACT_A_STEM_INS: stem_toggle(0, a - ACT_A_STEM_VOC); break;
    case ACT_B_STEM_VOC: case ACT_B_STEM_DRM: case ACT_B_STEM_BAS: case ACT_B_STEM_INS: stem_toggle(1, a - ACT_B_STEM_VOC); break;
    case ACT_A_STEMS_ALL: stems_all(0); break;
    case ACT_B_STEMS_ALL: stems_all(1); break;
    case ACT_ZOOM_IN: zoom_step(-1); break;
    case ACT_ZOOM_OUT: zoom_step(+1); break;
    case ACT_QUANTIZE: g_eng.quantize = !g_eng.quantize; g_set.quantize = g_eng.quantize; ui_toast("QUANTIZE %s", g_eng.quantize ? "ON" : "OFF"); break;
    case ACT_BROWSER: if (g_ui.settings) browse_or_settings_key(B_A); else browser_enter(); break;   /* activate the Settings row, else open/select in browse */
    case ACT_BROWSE_ANALYSE:      /* browse encoder CLICK: pick the row; SHIFT+click = re-analyse selected track */
        if (g_ui.settings) browse_or_settings_key(B_A);  /* the Settings panel is up: click activates its row */
        else if (g_bd.open) browser_press(B_A);           /* a menu is up: the click selects that row */
        else if (g_midi_shift && g_ui.browser && !g_ui.settings && !g_ed.open) open_reanalyse();
        break;
    case ACT_MASTER_UP: case ACT_MASTER_DOWN: case ACT_MASTER_RESET:
        master_manual(a == ACT_MASTER_RESET ? 0 : roundf(g_eng.master_db) + (a == ACT_MASTER_UP ? 1 : -1));
        g_set.headroom_db = (int)lroundf(g_eng.master_db);
        if (g_eng.mg_on) ui_toast("MASTER %+.0f dB  (auto %+.1f dB)", g_eng.master_db, g_eng.mg_auto);
        else ui_toast("MASTER %+.0f dB", g_eng.master_db);
        break;
    }
}

static void action_up(int a) {
    if (a == ACT_MIDI_SHIFT) { g_midi_shift = 0; return; }
    if (a == ACT_A_FX1 || a == ACT_A_FX2 || a == ACT_B_FX1 || a == ACT_B_FX2) {
        int k = (a == ACT_B_FX1 || a == ACT_B_FX2);
        g_fx_eng[k] = 0; fx_recompute(k); return;
    }
    if (remote_library_client() && (a == ACT_A_CUE || a == ACT_B_CUE)) {
        if (g_set.single==2 && !link_connected() && g_eng.deck[1].track) deck_cue_up(&g_eng.deck[1]);
        int cmd = LINK_CMD_CUE_UP;
        if (layout_double_multiplayer() && a == ACT_B_CUE) cmd |= 0x100;
        link_remote_command(cmd, 0);
        return;
    }
    if ((a>=ACT_HOT1 && a<=ACT_HOT8) || (a>=ACT_SLIP && a<=ACT_SLIP_REV))
        deck_perform(&g_eng.deck[0],a,0);
    if (a>=ACT_B_HOT1 && a<=ACT_B_HOT8)
        deck_perform(&g_eng.deck[1],a,0);
    if (a == ACT_A_CUE) deck_cue_up(&g_eng.deck[0]);
    else if (a == ACT_B_CUE) deck_cue_up(&g_eng.deck[1]);
}

/* faders and knobs: v 0..127 */
void mapping_action(int a, int down) {
    if (down) action_down(a); else action_up(a);
}

static float wheel[2];
static Uint32 wheel_at[2];
float mapping_jog(int k) {
    return SDL_GetTicks()-wheel_at[k]<80 ? wheel[k] : 0;
}
static void action_value(int a, int v) {
    if (a>=ACT_A_JOG && a<=ACT_B_JOG64) {
        int k=action_deck(a);
        if (k && layout_single_deck()) return;
        int delta=a>=ACT_A_JOG64 ? v-64 : v<64 ? v : v-128;
        wheel[k]=fmaxf(-1,fminf(1,delta*.16f));
        wheel_at[k]=SDL_GetTicks();
        return;
    }
    if (g_set.single==2) {
        int i = -1;
        if (a==ACT_A_VOL || a==ACT_B_VOL) i=a==ACT_A_VOL?4:9;
        if (a==ACT_A_GAIN || a==ACT_B_GAIN) i=a==ACT_A_GAIN?0:5;
        if (a>=ACT_A_EQ_HI && a<=ACT_B_EQ_LOW)
            i=a>=ACT_B_EQ_HI ? 6+a-ACT_B_EQ_HI : 1+a-ACT_A_EQ_HI;
        if (i>=0) {
            float f=(i%5==4) ? v/127.f : abs(v-64)<=1 ? .5f : (v-1)/126.f;
            mixer_set(i,f); return;
        }
    }
    if (layout_single_deck() && action_deck(a) == 1) return;
    float x = v / 127.f;
    switch (a) {
    case ACT_XFADER: g_eng.xfade = x; break;
    case ACT_A_VOL: g_eng.deck[0].volume = x; break;
    case ACT_B_VOL: g_eng.deck[1].volume = x; break;
    case ACT_A_FX: case ACT_B_FX: {                  /* deck FILTER dial: signed, into its OWN dedicated
                                                        LPF/HPF filter block (see filt_type / filt slot), so
                                                        it never touches the FX-section's two slots. */
        float f = (v - 64) / 63.f; if (fabsf(f) < 0.03f) f = 0; if (f < -1) f = -1; if (f > 1) f = 1;
        g_midi_fx[a == ACT_B_FX] = f; break;         /* + = HPF, - = LPF */
    }
    case ACT_A_TEMPO: case ACT_B_TEMPO: {
        Deck *d = &g_eng.deck[a == ACT_B_TEMPO];
        float f = (v - 64) / 63.f; if (abs(v - 64) <= 1) f = 0; if (f < -1) f = -1;
        deck_tempo_nudge(d, f * d->range - d->tempo); break;
    }
    case ACT_A_EQ_HI: case ACT_A_EQ_MID: case ACT_A_EQ_LOW:
    case ACT_B_EQ_HI: case ACT_B_EQ_MID: case ACT_B_EQ_LOW: {
        int k = a >= ACT_B_EQ_HI, band = (a - (k ? ACT_B_EQ_HI : ACT_A_EQ_HI));
        g_eng.deck[k].eq[band] = abs(v - 64) <= 1 ? 0.5f : x;      /* centre detent = 0 dB */
        break;
    }
    case ACT_A_GAIN: case ACT_B_GAIN:                   /* centre detent = 0 dB */
        deck_trim(&g_eng.deck[a == ACT_B_GAIN], abs(v - 64) <= 1 ? 0.f : (v - 64) / 63.f * 12.f); break;
    case ACT_MASTER_GAIN:                              /* centre detent = 0 dB; -12 .. +6 */
        master_manual(abs(v - 64) <= 1 ? 0.f : v < 64 ? (v - 64) / 64.f * 12.f : (v - 64) / 63.f * 6.f);
        g_set.headroom_db = (int)lroundf(g_eng.master_db); break;
    case ACT_A_STEM_VOC_VOL: case ACT_A_STEM_DRM_VOL: case ACT_A_STEM_BAS_VOL: case ACT_A_STEM_INS_VOL:
        g_eng.deck[0].stem_vol[a - ACT_A_STEM_VOC_VOL] = x; break;
    case ACT_B_STEM_VOC_VOL: case ACT_B_STEM_DRM_VOL: case ACT_B_STEM_BAS_VOL: case ACT_B_STEM_INS_VOL:
        g_eng.deck[1].stem_vol[a - ACT_B_STEM_VOC_VOL] = x; break;
    case ACT_CUE_MIX: g_eng.cue_mix = x; g_set.cue_mix = (int)lroundf(x * 100); break;
    case ACT_CUE_VOL: g_eng.cue_level = x; g_set.cue_level = (int)lroundf(x * 100); break;
    case ACT_BROWSE_SCROLL: {                     /* library rotary: 64 = centre, + = down, - = up */
        int d = v - 64;
        if (g_bd.open) {                          /* a menu / dialog is up: the ring drives ITS selection */
            if (d > 0) browser_press(B_DOWN); else if (d < 0) browser_press(B_UP);
        } else if (g_ui.settings) {               /* the Settings menu is up: the ring scrolls ITS list */
            settings_cancel_coast();
            if (d > 0) browse_or_settings_key(B_DOWN); else if (d < 0) browse_or_settings_key(B_UP);
        } else if (!g_ui.browser && d) {          /* main decks page: turn the ring either way -> enter browse */
            browser_enter();
        } else {
            if (d) { browse_cancel_coast(); g_ui.sel += d > 0 ? 1 : -1; if (g_ui.sel < 0) g_ui.sel = 0; g_ui.br_hi = 1; }
        }
        break;
    }
    case ACT_MASTER_TEMPO: {                      /* SHIFT+browse encoder = MASTER TEMPO (the Mixtour
                                                        * encodes SHIFT into a separate note, CC ch15 n1).
                                                        * Main decks page: nudge the Tempo Master BPM.
                                                        * In browse: SHIFT+turn the SAME ring exits back to
                                                        * the decks page. */
            int d = v - 64;
            if (g_bd.open) {                          /* a dialog is up: treat as closing it */
                if (d) browser_press(B_B);
            } else if (g_ui.settings) {               /* in Settings: SHIFT+turn left/right -> back to decks */
                if (d) browse_or_settings_key(B_B);
            } else if (g_ui.browser) {                /* in browse: SHIFT+turn left/right -> back to decks */
                if (d) g_ui.browser = 0;
            } else if (d) {
                master_tempo_nudge_bpm(d < 0 ? -0.5 : 0.5);   /* mirrored to match the controller's physical left/right */
            }
            break;
        }
    case ACT_FX_DRY: {                              /* shared dry/wet, absolute 0-127 */
        g_fx_dry = v / 127.f;
        if (g_fx_eng[0]) fx_recompute(0);
        if (g_fx_eng[1]) fx_recompute(1);
        break;
    }
    case ACT_A_FX_DRY: g_midi_fx[0] = (v - 64) / 63.f; break;   /* 64 = no fx, full = most fx */
    case ACT_B_FX_DRY: g_midi_fx[1] = (v - 64) / 63.f; break;
    case ACT_A_LOAD: browser_load_deck(0); break;
    case ACT_B_LOAD: browser_load_deck(1); break;
    }
}

/* ---- pad --------------------------------------------------------------------- */
static int g_held_act[B_COUNT];

void mapping_pad_press(int btn, int layer) {
    int a = g_pad_map[layer >= 0 && layer < NLAYERS ? layer : 0][btn];
    g_held_act[btn] = a;
    if (a) action_down(a);
}
void mapping_pad_release(int btn) {
    int a = g_held_act[btn];
    g_held_act[btn] = 0;
    if (a) action_up(a);
}
int mapping_held_action(int btn) { return g_held_act[btn]; }
int mapping_action_held(int act) {
    if (act <= 0 || act >= NACT) return 0;
    if (g_midi_held[act]) return 1;
    for (int b = 0; b < B_COUNT; b++) if (g_held_act[b] == act) return 1;
    return 0;
}

int mapping_pad_of(int act, int *layer, int *btn) {
    for (int l = 0; l < NLAYERS; l++)
        for (int b = 0; b < B_COUNT; b++)
            if (g_pad_map[l][b] == act) { *layer = l; *btn = b; return 1; }
    return 0;
}
int mapping_layer_used(int layer) {
    for (int b = 0; b < B_COUNT; b++) if (g_pad_map[layer][b]) return 1;
    return 0;
}

int mapping_hotcue_slot(int layer, int btn) {
    if (layer < 0 || layer >= NLAYERS || btn < 0 || btn >= B_COUNT) return -1;
    int a=g_pad_map[layer][btn];
    return a>=ACT_HOT1 && a<=ACT_HOT8 ? a-ACT_HOT1 : -1;
}

static int pad_count(int act) {
    int n = 0;
    for (int l = 0; l < NLAYERS; l++) for (int b = 0; b < B_COUNT; b++) n += g_pad_map[l][b] == act;
    return n;
}

int mapping_assign_pad(int act, int layer, int btn, char *msg, size_t n) {
    msg[0] = 0;
    if (act <= 0 || act >= NACT) return 0;
    if (action_continuous(act)) { snprintf(msg, n, "This one is for a MIDI fader or knob"); return 0; }
    if (btn == B_SELECT) { snprintf(msg, n, "SELECT is the layer key -- pick another button"); return 0; }
    if (layer == LAYER_SELECT && btn == B_START) { snprintf(msg, n, "SELECT + START always quits"); return 0; }
    if (layer == LAYER_START && btn == B_START) { snprintf(msg, n, "START is the START layer key -- pick another button"); return 0; }
    if (layer == LAYER_FN && act == ACT_BROWSER) { snprintf(msg, n, "BROWSE stays off the FN layer -- pick another button"); return 0; }
    int prev = g_pad_map[layer][btn];
    if (prev == ACT_BROWSER && act != ACT_BROWSER && pad_count(ACT_BROWSER) <= 1) {
        snprintf(msg, n, "That button opens BROWSE -- move BROWSE first"); return 0;
    }
    for (int l = 0; l < NLAYERS; l++) for (int b = 0; b < B_COUNT; b++) if (g_pad_map[l][b] == act) g_pad_map[l][b] = ACT_NONE;
    g_pad_map[layer][btn] = act;
    if (prev && prev != act) snprintf(msg, n, "%s%s taken from: %s", LAYER_PREFIX[layer], BNAME[btn], action_name(prev));
    else snprintf(msg, n, "%s%s -> %s", LAYER_PREFIX[layer], BNAME[btn], action_name(act));
    return 1;
}

void mapping_clear(int act, char *msg, size_t n) {
    msg[0] = 0;
    if (act <= 0 || act >= NACT) return;
    if (act == ACT_BROWSER) snprintf(msg, n, "BROWSE keeps its button (MIDI cleared)");
    else for (int l = 0; l < NLAYERS; l++) for (int b = 0; b < B_COUNT; b++) if (g_pad_map[l][b] == act) g_pad_map[l][b] = ACT_NONE;
    memset(&g_midi_map[act], 0, sizeof g_midi_map[act]);
}

void midi_bind_text(const MidiBind *m, char *b, size_t n) {
    if (m->type == 1) snprintf(b, n, "NOTE %d  ch %d", m->num, m->ch + 1);
    else if (m->type == 2) snprintf(b, n, "CC %d  ch %d", m->num, m->ch + 1);
    else snprintf(b, n, "--");
}

/* ---- save / load ------------------------------------------------------------- */
static int act_by_key(const char *k) {
    for (int a = 1; a < NACT; a++) if (!strcmp(ACT[a].key, k)) return a;
    return 0;
}
static int btn_by_name(const char *k) {
    for (int b = 0; b < B_COUNT; b++) if (!strcmp(BNAME[b], k)) return b;
    return -1;
}

void mapping_save(void) {
    if (!g_path[0]) return;
    char tmp[1200]; snprintf(tmp, sizeof tmp, "%s.tmp", g_path);
    FILE *f = fopen(tmp, "w");
    if (!f) { od2_log("mapping: cannot write %s", g_path); return; }
    fprintf(f, "# decks4all button & MIDI mapping. Edit in the app: BROWSE > R2 > Button & MIDI mapping.\n");
    fprintf(f, "# Delete this file to get the default layout back.\n");
    static const char *LN[NLAYERS] = { "plain", "select", "start" };
    for (int l = 0; l < LAYER_FN; l++)
        for (int b = 0; b < B_COUNT; b++)
            if (g_pad_map[l][b]) fprintf(f, "pad %s %s %s\n", LN[l], BNAME[b], ACT[g_pad_map[l][b]].key);
    /* The FN layer has a line of its own: a "pad" line with a layer it does
     * not know would land on the plain layer in an older version. */
    for (int b = 0; b < B_COUNT; b++)
        if (g_pad_map[LAYER_FN][b]) fprintf(f, "fn %s %s\n", BNAME[b], ACT[g_pad_map[LAYER_FN][b]].key);
    fprintf(f, "start_layer_saved 1\n");
    if (!map_single) fprintf(f, "fn_layer_saved 1\n");
    if (map_single) fprintf(f,"performance_layer_saved 1\nsingle_controls 2\n");
    for (int a = 1; a < NACT; a++) {
        MidiBind *m = &g_midi_map[a];
        if (m->type) fprintf(f, "midi %s %d %d %s\n", m->type == 1 ? "note" : "cc", m->ch + 1, m->num, ACT[a].key);
    }
    if (fclose(f) == 0) plat_replace_file(tmp, g_path); else remove(tmp);
    od2_log("mapping: saved");
}

void mapping_load(const char *data_dir) {
    snprintf(g_path, sizeof g_path, "%s/%s", data_dir, map_single ? "mapping-single.conf" : "mapping.conf");
    mapping_defaults();
    FILE *f = fopen(g_path, "r");
    if (!f) return;
    int defaults[B_COUNT];
    memcpy(defaults,g_pad_map[LAYER_START],sizeof defaults);
    memset(g_pad_map,0,sizeof g_pad_map);
    char line[256]; int start_saved = 0, perf_saved = 0, updated = 0, fn_saved = 0;
    while (fgets(line, sizeof line, f)) {
        char w1[16], w2[16], w3[16], w4[32]; int ch, num;
        if (!strncmp(line,"single_controls 2",17)) { updated=1; continue; }
        if (!strncmp(line,"performance_layer_saved",23)) { perf_saved=1; continue; }
        if (!strncmp(line, "start_layer_saved", 17)) { start_saved = 1; continue; }
        if (!strncmp(line, "fn_layer_saved", 14)) { fn_saved = 1; continue; }
        if (sscanf(line, "fn %15s %31s", w3, w4) == 2) {
            int b = btn_by_name(w3), a = act_by_key(w4);
            if (b >= 0 && b != B_SELECT && a && a != ACT_BROWSER && !action_continuous(a)) g_pad_map[LAYER_FN][b] = a;
        } else if (sscanf(line, "pad %15s %15s %31s", w2, w3, w4) == 3) {
            int b = btn_by_name(w3), a = act_by_key(w4), l = !strcmp(w2, "select") ? LAYER_SELECT : !strcmp(w2, "start") ? LAYER_START : LAYER_PLAIN;
            if (b >= 0 && b != B_SELECT && a && !action_continuous(a) && !(l != LAYER_PLAIN && b == B_START)) g_pad_map[l][b] = a;
        } else if (sscanf(line, "midi %15s %d %d %31s", w1, &ch, &num, w4) == 4) {
            int a = act_by_key(w4);
            if (a && ch >= 1 && ch <= 16 && num >= 0 && num <= 127) {
                g_midi_map[a].type = !strcmp(w1, "note") ? 1 : 2;
                g_midi_map[a].ch = (uint8_t)(ch - 1); g_midi_map[a].num = (uint8_t)num;
            }
        }
    }
    fclose(f);
    /* Upgrade untouched 1.3 defaults only. Keep custom pads and MIDI learns. */
    if (map_single && !updated) {
        int *p=g_pad_map[LAYER_PLAIN], *s=g_pad_map[LAYER_SELECT];
        if (p[B_X]==ACT_A_LOOP && p[B_Y]==ACT_A_SYNC && p[B_R3]==ACT_MIXER &&
            p[B_L3]==ACT_BANK && !s[B_R3] && s[B_Y]==ACT_A_KEYLOCK) {
            p[B_X]=ACT_A_KEYLOCK; p[B_Y]=ACT_MIXER; p[B_R3]=ACT_A_SYNC;
            p[B_L3]=ACT_A_PFL; s[B_R3]=ACT_A_TEMPO0; s[B_Y]=ACT_A_LOOP;
        }
        if (p[B_LEFT]==ACT_PITCH_DOWN && p[B_RIGHT]==ACT_PITCH_UP &&
            s[B_UP]==ACT_A_GAIN_UP && s[B_DOWN]==ACT_A_GAIN_DOWN &&
            s[B_LEFT]==ACT_A_TEMPO0 && s[B_RIGHT]==ACT_QUANTIZE) {
            p[B_LEFT]=ACT_XF_LEFT; p[B_RIGHT]=ACT_XF_RIGHT;
            s[B_LEFT]=ACT_XF_A; s[B_RIGHT]=ACT_XF_B; s[B_DOWN]=ACT_XF_CENTRE; s[B_UP]=ACT_QUANTIZE;
        }
    }
    if (map_single && !perf_saved) {
        for (int b=0;b<B_COUNT;b++)
            if (!g_pad_map[LAYER_START][b] && defaults[b]>=ACT_SYNC_MASTER && !pad_count(defaults[b]))
                g_pad_map[LAYER_START][b]=defaults[b];
    }
    if (!map_single && !fn_saved) {                                   /* a pre-1.5.6 mapping: add hotcue FN layer defaults */
        int *fn = g_pad_map[LAYER_FN];
        int empty = 1;
        for (int b = 0; b < B_COUNT && empty; b++) empty = !fn[b];
        if (empty) {
            hotcue_layer_defaults(fn);
            fn[B_L1] = ACT_BANK; fn[B_R1] = ACT_SYNC_MASTER;
            fn[B_L2] = ACT_LOOP_IN; fn[B_R2] = ACT_LOOP_OUT;
            fn[B_L3] = ACT_SLIP; fn[B_R3] = ACT_VINYL;
        }
    }
    if (!map_single && !start_saved) {                               /* a 1.1 mapping: add the stems layer, where free */
        int keep[B_COUNT]; memcpy(keep, g_pad_map[LAYER_START], sizeof keep);
        start_layer_defaults();
        for (int b = 0; b < B_COUNT; b++) {
            int a = g_pad_map[LAYER_START][b];
            if (keep[b]) g_pad_map[LAYER_START][b] = keep[b];
            else if (a && pad_count(a) > 1) g_pad_map[LAYER_START][b] = 0;
        }
    }
    if (!pad_count(ACT_BROWSER)) {                    /* never lock the user out */
        int b = g_pad_map[0][B_START] ? -1 : B_START;
        if (b < 0) for (int i = 0; i < B_COUNT && b < 0; i++) if (i != B_SELECT && !g_pad_map[0][i]) b = i;
        g_pad_map[0][b < 0 ? B_START : b] = ACT_BROWSER;
    }
    od2_log("mapping: loaded %s", g_path);
}

/* ---- MIDI input ---------------------------------------------------------------- */
static int    g_mfd = -1;
static char   g_mname[160];
static double g_mscan;
static int    g_learn = -1;
static uint8_t g_st, g_d[2]; static int g_need, g_have, g_sysex;
static uint8_t g_ccbtn[16][128];                      /* last CC value, for CC used as a button */

const char *mapping_midi_device(void) { return g_mfd >= 0 ? g_mname : NULL; }
void mapping_midi_learn(int act) { g_learn = act; }
int  mapping_midi_learning(void) { return g_learn; }

static void midi_open(void) {
    if (plat_midi_open(g_mname, sizeof g_mname)) {
        g_mfd = 1;
        g_st = 0; g_have = 0; g_sysex = 0;
        od2_log("midi: opened %s", g_mname);
        ui_toast("MIDI: %s connected", g_mname);
    }
}

static void midi_message(int type, int ch, int num, int val) {
    /* type 1 note on, 0 note off, 2 CC */
    if (g_learn > 0 && (type == 1 || type == 2)) {
        if (g_learn>=ACT_A_JOG && type!=2) return;
        int t = type == 1 ? 1 : 2;
        for (int a = 1; a < NACT; a++)
            if (g_midi_map[a].type == t && g_midi_map[a].ch == ch && g_midi_map[a].num == num) memset(&g_midi_map[a], 0, sizeof g_midi_map[a]);
        g_midi_map[g_learn].type = (uint8_t)t; g_midi_map[g_learn].ch = (uint8_t)ch; g_midi_map[g_learn].num = (uint8_t)num;
        char b[48]; midi_bind_text(&g_midi_map[g_learn], b, sizeof b);
        ui_toast("%s -> %s", b, action_name(g_learn));
        g_learn = -1;
        return;
    }
    /* Mixtour encodes SHIFT into the pad note: 0x14-0x1B = normal, 0x1C-0x23 =
     * SHIFT+pad (per the hardware capture).  A SHIFT+pad acts as DELETE on an
     * existing hot cue.  ch4 = deck A, ch5 = deck B. */
    if ((ch == 4 || ch == 5) && num >= 0x1C && num <= 0x23) {
        int slot = num - 0x1C;                       /* 0-7 */
        Deck *d = &g_eng.deck[ch == 4 ? 0 : 1];
        if (type == 1) {
            int disp = slot + (g_ui.bank ? 4 : 0);   /* match the normal pad's bank mapping */
            if ((d->cues.mask >> disp) & 1) deck_hot_delete(d, disp);
            else deck_hot(d, disp);
        }
        return;
    }
    int t = type == 2 ? 2 : 1;
    for (int a = 1; a < NACT; a++) {
        MidiBind *m = &g_midi_map[a];
        if (m->type != t || m->ch != ch || m->num != num) continue;
        if (action_continuous(a)) action_value(a, type == 0 ? 0 : val);
        else if (t == 1) { if (type == 1) { g_midi_held[a] = 1; action_down(a); } else { g_midi_held[a] = 0; action_up(a); } }
        else {                                        /* CC as a button: crossing 64 */
            int was = g_ccbtn[ch][num] >= 64, now = val >= 64;
            if (now && !was) { g_midi_held[a] = 1; action_down(a); } else if (!now && was) { g_midi_held[a] = 0; action_up(a); }
        }
    }
    if (type == 2) g_ccbtn[ch][num] = (uint8_t)val;
}

static void midi_bytes(const uint8_t *buf, int r) {
    for (int i = 0; i < r; i++) {
        uint8_t b = buf[i];
        if (b >= 0xF8) {
            if (b == 0xF8) mclock_pulse();
            else if (b == 0xFA) { g_mclock.running = 1; g_mclock.pulses = 0; }
            else if (b == 0xFB) g_mclock.running = 1;
            else if (b == 0xFC) { g_mclock.running = 0; g_mclock.count = 0; }
            continue;
        }
        if (b >= 0xF0) { g_st = 0; g_sysex = b == 0xF0; continue; }
        if (g_sysex) continue;
        if (b & 0x80) { g_st = b; g_have = 0; g_need = (b & 0xE0) == 0xC0 ? 1 : 2; continue; }
        if (!g_st) continue;
        g_d[g_have++] = b;
        if (g_have < g_need) continue;
        g_have = 0;                                   /* running status keeps g_st */
        int hi = g_st & 0xF0, ch = g_st & 0x0F;
        if (hi == 0x90) midi_message(g_d[1] ? 1 : 0, ch, g_d[0], g_d[1]);
        else if (hi == 0x80) midi_message(0, ch, g_d[0], 0);
        else if (hi == 0xB0) midi_message(2, ch, g_d[0], g_d[1]);
    }
}
void mapping_midi_inject(const uint8_t *b, int n) { midi_bytes(b, n); }

/* returns the number of MIDI bytes handled (the main loop treats them as input) */
int mapping_midi_poll(void) {
    double now = now_seconds();
    if (g_mfd < 0) {
        if (now - g_mscan > 2.0) { g_mscan = now; midi_open(); }
        return 0;
    }
    uint8_t buf[512];
    int total = 0;
    for (int guard = 0; guard < 8; guard++) {
        int r = plat_midi_read(buf, sizeof buf);
        if (r < 0) {
            od2_log("midi: %s gone", g_mname);
            ui_toast("MIDI: %s disconnected", g_mname);
            plat_midi_close(); g_mfd = -1; g_mscan = now;
            return total;
        }
        midi_bytes(buf, r); total += r;
        if (r < (int)sizeof buf) break;
    }
    return total;
}
