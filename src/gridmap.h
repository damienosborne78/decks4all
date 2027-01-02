/* decks4all -- Copyright (C) 2026 Kim Schultz (@kimschultz.jpg, kimschultz.com.br)
 * SPDX-License-Identifier: GPL-3.0-or-later -- see LICENSE */
/* gridmap: a variable-tempo beat grid.
 *
 * The grid is stored as an ordered list of tempo sections.  Each section has a
 * start position (seconds on the track) and a constant BPM that applies from
 * that position until the next section's start (or the end of the track).
 * This is the Serato "Flexible Beatgrid" / Mixxx "Beat Map" model: BPM is
 * piecewise-CONSTANT, jumping at each anchor.  A constant-tempo track has a
 * single section (n==1) whose position is the first beat -- exactly today's
 * (bpm, first_beat) grid, so the single-section case is fully backward
 * compatible and adds zero cost to normal tracks.
 *
 * All positions are SECONDS on the track timeline (kept double internally;
 * downcast to f32 only when serializing to the Serato BeatGrid tag, to avoid
 * cumulative drift). */
#ifndef GRIDMAP_H
#define GRIDMAP_H

#define GM_MAX 16                 /* max tempo sections (more than enough) */

typedef struct {
    double pos;                   /* seconds: this section starts here, on a beat */
    double bpm;                   /* constant BPM from pos until the next section */
} GmSection;

typedef struct {
    int n;                        /* number of sections, 1..GM_MAX; 1 == constant tempo */
    GmSection s[GM_MAX];
} GridMap;

/* Set a constant tempo: one section at pos with the given bpm. */
void   gm_from_single(GridMap *g, double pos, double bpm);
/* Insert (or update) an anchor at pos with bpm, keeping sections sorted by pos.
 * Later sections are left untouched.  Returns 1 on success, 0 if the map would
 * overflow GM_MAX. */
int    gm_set_anchor(GridMap *g, double pos, double bpm);
/* Rekordbox "re-set BPM from here": drop every section at or after `pos` and
 * start a fresh constant section there with the given bpm.  Sections before
 * `pos` are kept, so an edit here only affects the track forward.  Returns 1 on
 * success, 0 if the map would overflow GM_MAX. */
int    gm_anchor_from(GridMap *g, double pos, double bpm);
/* Remove all anchors but the first (revert to constant tempo at its pos/bpm). */
void   gm_flatten(GridMap *g);

/* BPM effective at `sec` (constant within a section; last section is held). */
double gm_bpm_at(const GridMap *g, double sec);
/* Continuous beat index at `sec`, relative to the section in which it lies
 * (a bar line / downbeat is an integer).  Same convention as the engine's
 * (sec - first_beat) * bpm / 60, but piecewise. */
double gm_phase_at(const GridMap *g, double sec);
/* The seconds position of beat `phase` (inverse of gm_phase_at). */
double gm_pos_of_phase(const GridMap *g, double phase);
/* Total span of the map (last section start .. the tempo that follows it). */

#endif