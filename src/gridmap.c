/* decks4all -- Copyright (C) 2026 Kim Schultz (@kimschultz.jpg, kimschultz.com.br)
 * SPDX-License-Identifier: GPL-3.0-or-later -- see LICENSE */
/* gridmap: variable-tempo beat grid (Serato Flexible / Mixxx Beat Map). */
#include "gridmap.h"
#include <math.h>
#include <string.h>

void gm_from_single(GridMap *g, double pos, double bpm) {
    g->n = 1;
    g->s[0].pos = pos; g->s[0].bpm = bpm;
}

/* The number of whole beats a section covers (used to keep phase an integer at
 * each anchor, so a bar line stays on a beat across tempo changes). */
static double section_beats(const GmSection *s, double next_pos) {
    return (next_pos - s->pos) * s->bpm / 60.0;
}

int gm_set_anchor(GridMap *g, double pos, double bpm) {
    int i, n = g->n;
    /* find insertion index */
    for (i = 0; i < n; i++) if (g->s[i].pos >= pos) break;
    if (i < n && g->s[i].pos == pos) {           /* update in place */
        g->s[i].bpm = bpm;
        return 1;
    }
    if (n >= GM_MAX) return 0;
    for (int j = n; j > i; j--) g->s[j] = g->s[j - 1];   /* shift right */
    g->s[i].pos = pos; g->s[i].bpm = bpm;
    g->n = n + 1;
    return 1;
}

/* Rekordbox "re-set from here": drop the section that contains pos and every
 * section after it; keep only sections that end strictly before pos. */
int gm_anchor_from(GridMap *g, double pos, double bpm) {
    int keep = 0;
    if (g->n < 1) { g->n = 0; keep = 0; }
    else {
        while (keep < g->n && g->s[keep].pos < pos) keep++;
    }
    /* keep sections [0,keep); then a new section at pos */
    if (keep + 1 > GM_MAX) return 0;
    g->n = keep + 1;
    g->s[keep].pos = pos; g->s[keep].bpm = bpm;
    return 1;
}

void gm_flatten(GridMap *g) {
    if (g->n < 1) { g->n = 0; return; }
    g->n = 1;
}

static int section_of(const GridMap *g, double sec) {
    int i;
    for (i = 0; i + 1 < g->n; i++) if (sec < g->s[i + 1].pos) break;
    return i < g->n ? i : g->n - 1;
}

double gm_bpm_at(const GridMap *g, double sec) {
    if (g->n < 1) return 0;
    return g->s[section_of(g, sec)].bpm;
}

double gm_phase_at(const GridMap *g, double sec) {
    if (g->n < 1) return 0;
    int i = section_of(g, sec);
    double phase = 0;
    /* sum whole beats of sections before i */
    for (int j = 0; j < i && j + 1 < g->n; j++)
        phase += section_beats(&g->s[j], g->s[j + 1].pos);
    phase += (sec - g->s[i].pos) * g->s[i].bpm / 60.0;
    return phase;
}

double gm_pos_of_phase(const GridMap *g, double phase) {
    if (g->n < 1) return 0;
    double p = phase;
    for (int i = 0; i < g->n; i++) {
        double next = (i + 1 < g->n) ? g->s[i + 1].pos : HUGE_VAL;
        double beats = (next - g->s[i].pos) * g->s[i].bpm / 60.0;
        if (p < beats) return g->s[i].pos + p * 60.0 / g->s[i].bpm;
        p -= beats;
    }
    /* beyond the last section: extend its tempo */
    const GmSection *s = &g->s[g->n - 1];
    double beat = 60.0 / s->bpm;
    double beats0 = section_beats(s, s->pos);         /* 0 */
    return s->pos + (phase - beats0) * beat;          /* x + p already consumed */
}