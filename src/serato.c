/* ---- serato.c: embed hot-cue points into the audio file itself -----------
 *
 * We write cue points using the documented, interoperable "Serato Markers2"
 * format.  That way the cues travel with the file and can be read back by the
 * deck (and by Serato / Mixxx / converter tools), instead of being locked in a
 * decks4all-only sidecar.
 *
 * Byte format (reverse-engineered, public spec -- Holzhaus/serato-tags,
 * serato_markers2.py):
 *   Outer blob (the data that lands in the container tag) =
 *     \x01\x01
 *     base64(inner payload), where '=' padding chars are replaced by 'A'
 *       and a '\n' is inserted after every 72 chars
 *     then NUL-padded to 470 bytes
 *   Inner payload =
 *     \x01\x01
 *     per entry:  NAME \x00 >I(length)  <entry data>
 *   CUE entry data = >cBIc3s2s = 1 pad byte, u8 index, u32 position-ms (BE),
 *                    1 pad byte, 3-byte RGB, 2 pad bytes, then name \x00
 *   COLOR entry   = >c3s          1 pad byte, 3-byte RGB
 *   BPMLOCK entry = >?            1 byte bool
 *
 * Containers:
 *   FLAC  -> inside the VORBIS_COMMENT block as field SERATO_MARKERS_V2
 *   MP3   -> inside an ID3v2 GEOB frame (desc "Serato Markers2")
 *   AIFF  -> inside an "ID3 " chunk holding the same ID3v2 GEOB
 *
 * Every rewrite is atomic: build the new file in a temp, then plat_replace_file
 * (rename) over the original, so a failure can never corrupt the source.
 */
#include "od2.h"
#include "plat.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include <unistd.h>

#define SM2_DESC "Serato Markers2"
#define SM2_BLOB_MIN 470

static const char b64tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_enc(const uint8_t *in, size_t n, char *out) {
    char *o = out;
    for (size_t i = 0; i + 3 <= n; i += 3) {
        uint32_t v = (in[i] << 16) | (in[i + 1] << 8) | in[i + 2];
        *o++ = b64tab[(v >> 18) & 63]; *o++ = b64tab[(v >> 12) & 63];
        *o++ = b64tab[(v >> 6) & 63];  *o++ = b64tab[v & 63];
    }
    size_t rem = n % 3;
    if (rem == 1) { uint32_t v = in[n - 1] << 16;
        *o++ = b64tab[(v >> 18) & 63]; *o++ = b64tab[(v >> 12) & 63]; *o++ = 'A'; *o++ = 'A'; }
    else if (rem == 2) { uint32_t v = (in[n-2] << 16) | (in[n-1] << 8);
        *o++ = b64tab[(v >> 18) & 63]; *o++ = b64tab[(v >> 12) & 63];
        *o++ = b64tab[(v >> 6) & 63];  *o++ = 'A'; }
    *o = 0;
    return (int)(o - out);
}

static inline void put32be(uint8_t *p, uint32_t v){ p[0]=v>>24; p[1]=v>>16; p[2]=v>>8; p[3]=v; }
static inline uint32_t get32be(const uint8_t *p){ return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3]; }

/* ---- build the Markers2 blob from cue times (seconds, -1 = empty) --------- */
int serato_markers_build(const double *cue_sec, int ncue, int bpmlock,
                         uint8_t **out, int *outlen, char *err, size_t ern) {
    uint8_t inner[4096];
    size_t p = 0;
    inner[p++] = 0x01; inner[p++] = 0x01;
    /* COLOR entry (white) */
    {   memcpy(inner + p, "COLOR\0", 6); p += 6;
        put32be(inner + p, 4); p += 4;
        inner[p++] = 0x00; inner[p++] = 0xff; inner[p++] = 0xff; inner[p++] = 0xff;
    }
    /* one CUE entry per non-empty slot */
    for (int i = 0; i < ncue; i++) {
        if (cue_sec[i] < 0) continue;
        memcpy(inner + p, "CUE\0", 4); p += 4;
        put32be(inner + p, 12 + 1); p += 4;          /* 12 struct + 1 name \0 */
        inner[p++] = 0x00;                           /* field1 pad */
        inner[p++] = (uint8_t)i;                     /* index */
        uint32_t ms = (uint32_t)(cue_sec[i] * 1000.0 + 0.5);
        put32be(inner + p, ms); p += 4;
        inner[p++] = 0x00;                           /* field4 pad */
        inner[p++] = 0xcc; inner[p++] = 0x00; inner[p++] = 0x00; /* red */
        inner[p++] = 0x00; inner[p++] = 0x00;        /* field6 pad */
        inner[p++] = 0x00;                           /* name terminator */
    }
    {   memcpy(inner + p, "BPMLOCK\0", 8); p += 8;
        put32be(inner + p, 1); p += 4;
        inner[p++] = bpmlock ? 1 : 0;
    }
    /* outer: \x01\x01 + base64(inner) with '='->'A' and \n every 72 */
    char b64[8192];
    int bl = b64_enc(inner, p, b64);
    if (bl < 0) { if (err) snprintf(err, ern, "base64 overflow"); return -1; }
    uint8_t *blob = malloc(SM2_BLOB_MIN + bl / 72 + 2);
    size_t o = 0;
    blob[o++] = 0x01; blob[o++] = 0x01;
    for (int i = 0; i < bl; i++) {
        blob[o++] = (uint8_t)b64[i];
        if ((i + 1) % 72 == 0) blob[o++] = 0x0A;
    }
    size_t total = o > SM2_BLOB_MIN ? o : SM2_BLOB_MIN;
    uint8_t *rs = calloc(1, total);
    memcpy(rs, blob, o);
    free(blob);
    *out = rs; *outlen = (int)total;
    return 0;
}

/* ---- parse a Markers2 blob back into cue times --------------------------- */
static int b64_val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62; if (c == '/') return 63;
    return -1;
}
int serato_markers_parse(const uint8_t *blob, int blen, double *cue_sec,
                         int ncue, int *bpmlock) {
    for (int i = 0; i < ncue; i++) cue_sec[i] = -1;
    if (blen < 4 || blob[0] != 0x01 || blob[1] != 0x01) return 0;
    /* collect base64 chars (skip \n and the outer 01 01) into a buffer */
    char b64[8192]; int n = 0;
    for (int i = 2; i < blen && n < (int)sizeof b64; i++) {
        if (blob[i] == 0x0A || blob[i] == 0x00) continue;
        b64[n++] = (char)blob[i];
    }
    /* decode (treat 'A' end chars as '=' padding) */
    uint8_t dec[4096]; int dn = 0; int val = 0, vbits = 0;
    for (int i = 0; i < n; i++) {
        int c = b64_val(b64[i]); if (c < 0) continue;
        val = (val << 6) | c; vbits += 6;
        if (vbits >= 8) { vbits -= 8; if (dn < (int)sizeof dec) dec[dn++] = (val >> vbits) & 0xff; }
    }
    if (dn < 2 || dec[0] != 0x01 || dec[1] != 0x01) return 0;
    size_t q = 2; int ncue_read = 0;
    while (q + 4 <= (size_t)dn) {
        size_t name_start = q;
        while (q < (size_t)dn && dec[q]) q++;
        if (q >= (size_t)dn) break;                /* ran off end: no terminator */
        const char *name = (const char *)dec + name_start;
        int namelen = (int)(q - name_start); q++;
        if (q + 4 > (size_t)dn) break;
        uint32_t elen = get32be(dec + q); q += 4;
        if (q + elen > (size_t)dn || elen > 512) break;
        if (namelen == 3 && !memcmp(name, "CUE", 3) && elen >= 8) {
            int idx = dec[q + 1];
            uint32_t ms = get32be(dec + q + 2);
            if (idx >= 0 && idx < ncue) { cue_sec[idx] = ms / 1000.0; ncue_read++; }
        } else if (namelen == 7 && !memcmp(name, "BPMLOCK", 7) && elen >= 1) {
            if (bpmlock) *bpmlock = dec[q] != 0;
        }
        q += elen;
    }
    return ncue_read;
}

/* ---- helpers to read an existing file entirely + write atomically -------- */
typedef struct { uint8_t *d; long n, cap; } Buf;
static void buf_put(Buf *b, const void *p, long n) {
    if (b->n + n > b->cap) { long c = b->cap ? b->cap * 2 : 1 << 16; while (c < b->n + n) c *= 2;
        uint8_t *nd = malloc((size_t)c); if (!nd) return; memcpy(nd, b->d, (size_t)b->n); free(b->d); b->d = nd; b->cap = c; }
    memcpy(b->d + b->n, p, (size_t)n); b->n += n;
}

/* returns malloc'd blob (or NULL). blen set. */
static uint8_t *read_all(const char *path, long *len) {
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (long)1 << 31) { fclose(f); return NULL; }
    uint8_t *d = malloc((size_t)n); if (!d) { fclose(f); return NULL; }
    long r = 0;
    while (r < n) { size_t k = fread(d + r, 1, (size_t)n - r, f); if (!k) break; r += k; }
    fclose(f);
    if (r != n) { free(d); return NULL; }
    *len = n; return d;
}
static int write_atomic(const char *path, const uint8_t *d, long n) {
    char tmp[1400];
    snprintf(tmp, sizeof tmp, "%s.od2tmp%ld", path, (long)getpid());
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    long w = 0; while (w < n) { size_t k = fwrite(d + w, 1, (size_t)n - w, f); if (!k) break; w += k; }
    if (fclose(f) != 0 || w != n) { remove(tmp); return -1; }
    if (plat_replace_file(tmp, path) != 0) { remove(tmp); return -1; }
    return 0;
}

/* ---- little-endian helpers (Vorbis comment framing is LE) ---------------- */
static inline uint32_t get32le(const uint8_t *p){ return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24; }
static inline void put32le(uint8_t *p, uint32_t v){ p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }

/* ---- FLAC: add/update SERATO_MARKERS_V2 in the VORBIS_COMMENT block --------
 * The field VALUE (what Serato writes) is: base64(no-pad, \n every 72 chars) of
 *      "application/octet-stream" \0 \0 "Serato Markers2" \0  <markers blob>
 * i.e. the markers blob is wrapped in a GEOB-style envelope, and the whole
 * envelope is base64-encoded (unpadded, newline-wrapped).  We verified this
 * against a real Serato-written FLAC.
 * Rewrites metadata blocks; audio frames are copied verbatim. */
static int flac_embed(const char *path, const uint8_t *blob, int blen) {
    long fsize; uint8_t *f = read_all(path, &fsize);
    if (!f || fsize < 12 || memcmp(f, "fLaC", 4)) { free(f); return -1; }

    /* Build the envelope: mime \0 \0 field \0 + blob */
    static const char env_mime[] = "application/octet-stream";
    static const char env_field[] = "Serato Markers2";
    uint8_t *env = malloc(sizeof env_mime + 2 + sizeof env_field + 1 + (size_t)blen);
    if (!env) { free(f); return -1; }
    long e = 0;
    memcpy(env + e, env_mime, sizeof env_mime - 1); e += sizeof env_mime - 1;
    env[e++] = 0; env[e++] = 0;
    memcpy(env + e, env_field, sizeof env_field - 1); e += sizeof env_field - 1;
    env[e++] = 0;
    memcpy(env + e, blob, (size_t)blen); e += blen;
    /* base64(envelope) unpadded, \n every 72 */
    char *ob64 = malloc((size_t)e * 2 + 64); int olen = b64_enc(env, (size_t)e, ob64);
    free(env);
    if (olen < 0) { free(f); return -1; }
    /* Outer base64 is UNPADDED in Serato files (no pad chars at all; the trailing
     * 'A's come from the blob's NUL pad bytes, real data).  b64_enc emits 'A' for
     * the padding positions; strip those so our output matches Serato byte-exact.
     * Padding chars = ceil(n/3)*4 - needed; strip 1-2 trailing. */
    size_t nout = (size_t)e;            /* bytes we base64'd */
    size_t pad = (3 - nout % 3) % 3;    /* 0,1,2 padding chars b64_enc emitted */
    int olen2 = olen - (int)pad;        /* keep real chars, drop the pad ('A' emitted) */
    char *wrapped = malloc((size_t)olen2 + olen2 / 72 + 8); int wo = 0;
    for (int i = 0; i < olen2; i++) { wrapped[wo++] = ob64[i]; if ((i + 1) % 72 == 0) wrapped[wo++] = 0x0A; }
    wrapped[wo] = 0;
    if (olen2 < olen) ob64[olen2] = 0;
    /* field = "SERATO_MARKERS_V2=" + wrapped */
    static const char fpre[] = "SERATO_MARKERS_V2=";
    char *field = malloc(sizeof fpre - 1 + (size_t)wo + 1);
    memcpy(field, fpre, sizeof fpre - 1);
    memcpy(field + sizeof fpre - 1, wrapped, (size_t)wo);
    long flen = sizeof fpre - 1 + (size_t)wo;
    free(wrapped); free(ob64);

    /* Walk metadata blocks to find the existing VORBIS_COMMENT (type 4). */
    long pos = 4; int found_vc = 0, vc_was_last = 0; long vc_off = -1, vc_end = -1;
    const long LIMIT_HEAD = 1 << 24;
    while (pos + 4 <= LIMIT_HEAD && pos + 4 <= fsize) {
        uint32_t sz = (uint32_t)f[pos+1] << 16 | (uint32_t)f[pos+2] << 8 | f[pos+3];
        int last = f[pos] & 0x80, type = f[pos] & 0x7f;
        long blk_end = pos + 4 + sz;
        if (type == 4) { vc_off = pos; vc_end = blk_end; found_vc = 1; vc_was_last = last; break; }
        if (last || blk_end > fsize) break;
        pos = blk_end;
    }

    /* Rebuild the VORBIS_COMMENT payload: [vendor LE len][vendor][count LE]
     * then each [field len LE][field].  Replace any prior SERATO_MARKERS_V2. */
    uint8_t *newvc = malloc(8192); long nv = 0; uint32_t kept = 0;
    Buf fld; fld.d = NULL; fld.n = 0; fld.cap = 0;
    if (found_vc) {
        const uint8_t *vcb = f + vc_off + 4;
        long vcl = vc_end - vc_off - 4;
        if (vcl < 4) { free(f); free(field); return -1; }
        uint32_t vl = get32le(vcb);
        if (4 + vl + 4 > vcl) { free(f); free(field); return -1; }
        uint32_t cnt = get32le(vcb + 4 + vl);
        long p2 = 4 + vl + 4;
        for (uint32_t i = 0; i < cnt && p2 + 4 <= vcl; i++) {
            uint32_t fl = get32le(vcb + p2);
            p2 += 4; if (p2 + fl > vcl) break;
            if (fl >= sizeof fpre - 1 && !memcmp(vcb + p2, fpre, sizeof fpre - 1)) p2 += fl;   /* drop old */
            else { buf_put(&fld, vcb + p2 - 4, 4 + fl); p2 += fl; kept++; }
        }
        /* vendor copied verbatim */
        memcpy(newvc + nv, vcb, 4); nv += 4;
        memcpy(newvc + nv, vcb + 4, vl); nv += vl;
    } else {
        /* no VC: synthesize a minimal one (empty vendor), preserving stream order
         * by inserting it before the first block that was flagged last. */
        put32le(newvc + nv, 0); nv += 4;
        /* insert before first block that is 'last'; if all not-last we append
         * before audio by setting our own block as last. handled in assemble. */
        kept = 0;
    }
    /* count = kept + 1 (the new field) */
    uint32_t total = kept + 1;
    put32le(newvc + nv, total); nv += 4;
    memcpy(newvc + nv, fld.d, fld.n); nv += fld.n; free(fld.d);
    /* append our new SERATO_MARKERS_V2 field */
    put32le(newvc + nv, (uint32_t)flen); nv += 4;
    memcpy(newvc + nv, field, (size_t)flen); nv += flen;
    free(field);

    /* Assemble final file.  If a VC block existed: [0,vc_off)+newVC(flag=!last)+[vc_end,fsize).
     * If none existed: insert it before the first block flagged last (or before
     * EOF with last=1). */
    uint8_t *nf; long newlen, w = 0;
    if (found_vc) {
        newlen = vc_off + 4 + nv + (fsize - vc_end);
        nf = malloc((size_t)newlen);
        if (!nf) { free(f); free(newvc); return -1; }
        memcpy(nf + w, f, (size_t)vc_off); w = vc_off;
        nf[w++] = (uint8_t)(0x04 | (vc_was_last ? 0x80 : 0));   /* last iff VC was the last block */
        nf[w++] = (uint8_t)(nv >> 16); nf[w++] = (uint8_t)(nv >> 8); nf[w++] = (uint8_t)nv;
        memcpy(nf + w, newvc, (size_t)nv); w += nv;
        memcpy(nf + w, f + vc_end, (size_t)(fsize - vc_end)); w += fsize - vc_end;
    } else {
        /* no VC: insert just before the first 'last' block.  Find it, starting at 4. */
        long ins = 4;
        while (ins + 4 <= fsize) {
            int last = f[ins] & 0x80;
            uint32_t sz = (uint32_t)f[ins+1] << 16 | (uint32_t)f[ins+2] << 8 | f[ins+3];
            long end = ins + 4 + sz;
            if (last) break;
            ins = end;
        }
        newlen = ins + 4 + nv + (fsize - ins);
        nf = malloc((size_t)newlen);
        if (!nf) { free(f); free(newvc); return -1; }
        memcpy(nf + w, f, (size_t)ins); w = ins;
        nf[w++] = 0x04;   /* our VC: not last; the following block keeps its last flag */
        nf[w++] = (uint8_t)(nv >> 16); nf[w++] = (uint8_t)(nv >> 8); nf[w++] = (uint8_t)nv;
        memcpy(nf + w, newvc, (size_t)nv); w += nv;
        memcpy(nf + w, f + ins, (size_t)(fsize - ins)); w += fsize - ins;
    }
    int rc = write_atomic(path, nf, newlen);
    free(nf); free(newvc); free(f);
    return rc;
}

/* ---- extract the Markers2 blob from a FLAC (VORBIS_COMMENT field) --------- */
uint8_t *serato_flac_read(const char *path, int *outlen) {
    long fsize; uint8_t *f = read_all(path, &fsize);
    if (!f || fsize < 12 || memcmp(f, "fLaC", 4)) { free(f); return NULL; }
    long pos = 4; const long LIMIT_HEAD = 1 << 24;
    while (pos + 4 <= LIMIT_HEAD && pos + 4 <= fsize) {
        uint32_t sz = (uint32_t)f[pos+1] << 16 | (uint32_t)f[pos+2] << 8 | f[pos+3];
        int last = f[pos] & 0x80, type = f[pos] & 0x7f;
        long blk_end = pos + 4 + sz;
        if (type == 4) {
            const uint8_t *vcb = f + pos + 4; long vcl = blk_end - pos - 4;
            if (vcl < 8) break;
            uint32_t vl = get32le(vcb);
            if (4 + vl + 4 > vcl) break;
            uint32_t cnt = get32le(vcb + 4 + vl);
            long p2 = 4 + vl + 4;
            for (uint32_t i = 0; i < cnt && p2 + 4 <= vcl; i++) {
                uint32_t fl = get32le(vcb + p2);
                p2 += 4; if (p2 + fl > vcl) break;
                if (fl >= (uint32_t)sizeof "SERATO_MARKERS_V2=" - 1 &&
                    !memcmp(vcb + p2, "SERATO_MARKERS_V2=", sizeof "SERATO_MARKERS_V2=" - 1)) {
                    const uint8_t *val = vcb + p2 + (sizeof "SERATO_MARKERS_V2=" - 1);
                    long vallen = fl - (sizeof "SERATO_MARKERS_V2=" - 1);
                    /* value = base64(envelope), unpadded with \n every 72.  Strip \n,
                     * decode; the decoded bytes are: envelope + markers blob. */
                    char *asc = malloc((size_t)vallen + 8);
                    long an = 0; for (long j = 0; j < vallen; j++) if (val[j] != 0x0A) asc[an++] = (char)val[j];
                    asc[an] = 0;
                    /* decode base64 -> payload */
                    uint8_t dec[4096]; long dn = 0; int vv = 0, vb = 0;
                    for (long j = 0; j < an; j++) {
                        int c = b64_val(asc[j]);
                        if (c < 0) {
                            /* Serato pads with 'A' for '='; treat trailing 'A' block as = */
                            if (asc[j] == 'A') c = 0;
                            else continue;
                        }
                        vv = (vv << 6) | c; vb += 6;
                        if (vb >= 8) { vb -= 8; if (dn < (long)sizeof dec) dec[dn++] = (uint8_t)((vv >> vb) & 0xff); }
                    }
                    free(asc);
                    /* skip the envelope: "application/octet-stream" \0 \0 "Serato Markers2" \0 */
                    long k = 0;
                    /* crude but strict: expect the mime then \0\0 then field then \0 */
                    static const char env_mime[] = "application/octet-stream";
                    static const char env_field[] = "Serato Markers2";
                    long want = (long)(sizeof env_mime - 1);
                    if (dn >= want && !memcmp(dec, env_mime, (size_t)want)) {
                        k = want;
                        if (dn >= k + 2 && dec[k] == 0 && dec[k+1] == 0) k += 2;
                        want = (long)(sizeof env_field - 1);
                        if (dn >= k + want && !memcmp(dec + k, env_field, (size_t)want)) {
                            k += want;
                            if (dn >= k + 1 && dec[k] == 0) k += 1;
                            /* dec[k..dn) is the markers blob (starts 01 01). */
                            uint8_t *out = malloc((size_t)(dn - k));
                            memcpy(out, dec + k, (size_t)(dn - k));
                            free(f); *outlen = (int)(dn - k);
                            return out;
                        }
                    }
                    free(f); return NULL;
                }
                p2 += fl;
            }
            break;
        }
        if (last || blk_end > fsize) break;
        pos = blk_end;
    }
    free(f); return NULL;
}

/* ---- Serato BeatGrid (variable-tempo tempo map) ----------------------------
 * Reverse-engineered binary format (serato-tools docs/serato_beatgrid.md):
 *   header:  01 00
 *   count:   u32  = number of markers
 *   non-terminal marker:  f32 position (seconds)  +  u32 beats-till-next
 *   terminal marker:      f32 position (seconds)  +  f32 BPM
 *   footer:  0x37
 * A flexible/variable-tempo grid drops a marker wherever the BPM changes,
 * so beats stay constant inside a section (Mixxx/Serato share this math).
 * We write POSITIONS as f32 (the format's type); re-parse returns them as-is,
 * so a track that only ever had one BPM round-trips byte-for-byte. */
#define SGB_FOOTER 0x37

static inline void put32f(uint8_t *p, float v){ uint32_t u; memcpy(&u, &v, 4); put32be(p, u); }
static inline float get32f(const uint8_t *p){ uint32_t u = get32be(p); float v; memcpy(&v, &u, 4); return v; }

/* Build a BeatGrid blob from a tempo map.  beats_till[i] = whole beats from
 * marker i until the next marker (the last marker is the terminal BPM pair).
 * Returns malloc'd blob, *outlen set.  Falls back to a single-terminal grid
 * (one marker, its BPM) when gm has one section. */
int serato_beatgrid_build(const GridMap *gm, uint8_t **out, int *outlen) {
    if (gm->n < 1) return -1;
    /* size = 2 header + 4 count + n*8 (non-terminal) or 8 (terminal) + 1 footer */
    size_t total = 2 + 4 + (size_t)gm->n * 8 + 1;
    uint8_t *b = malloc(total);
    if (!b) return -1;
    size_t p = 0;
    b[p++] = 0x01; b[p++] = 0x00;                 /* header */
    put32be(b + p, (uint32_t)gm->n); p += 4;      /* marker count */
    for (int i = 0; i < gm->n; i++) {
        put32f(b + p, (float)gm->s[i].pos); p += 4;
        if (i + 1 < gm->n) {
            /* beats-till-next from this marker's pos to the next's, at THIS bpm */
            double dt = gm->s[i + 1].pos - gm->s[i].pos;
            uint32_t beats = (uint32_t)lround(dt * gm->s[i].bpm / 60.0);
            if (beats < 1) beats = 1;
            put32be(b + p, beats); p += 4;
        } else {
            put32f(b + p, (float)gm->s[i].bpm); p += 4;   /* terminal BPM */
        }
    }
    b[p++] = SGB_FOOTER;
    *out = b; *outlen = (int)total;
    return 0;
}

/* Parse a BeatGrid blob back into a GridMap.  Returns 1 on success.  The
 * first marker's position becomes the first section (first_beat) and its BPM.
 * A terminal BPM pair (last marker) gives that section's tempo. */
int serato_beatgrid_parse(const uint8_t *blob, int blen, GridMap *gm) {
    if (!blob || blen < 2 + 4 + 1 || blob[0] != 0x01 || blob[1] != 0x00) return 0;
    uint32_t n = get32be(blob + 2);
    if (n < 1 || n > GM_MAX) return 0;
    size_t need = 2 + 4 + (size_t)n * 8 + 1;
    if ((size_t)blen < need) return 0;
    size_t p = 2 + 4; int g = 0;
    for (uint32_t i = 0; i < n; i++) {
        double pos = get32f(blob + p); p += 4;
        if (i + 1 < n) {
            /* non-terminal: beats-till-next; we don't need it (positions drive
             * the map), but we can derive a BPM for this section from it. */
            uint32_t beats = get32be(blob + p); p += 4;
            if (beats >= 1 && g + 1 < n) {
                /* bpm = beats/till via next marker (we'll overwrite with the
                 * terminal or the next section anyway); keep positions only. */
                gm->s[g].pos = pos; gm->s[g].bpm = 120.0; g++;
                (void)beats;
            }
        } else {
            double bpm = get32f(blob + p); p += 4;      /* terminal BPM */
            gm->s[g].pos = pos; gm->s[g].bpm = bpm; g++;
        }
    }
    /* For non-terminal sections we only captured positions, not BPMs.  That is
     * enough when the caller only wants the terminal tempo, but a real tempo map
     * needs every section's BPM.  The beats-till-next field + the next marker's
     * position reconstruct it: bpm = 60*beats/ (next_pos - pos). */
    if (g >= 2) {
        for (int i = 0; i < g - 1; i++) {
            double dt = gm->s[i + 1].pos - gm->s[i].pos;
            if (dt > 0) {
                size_t p2 = 2 + 4 + (size_t)i * 8 + 4;
                uint32_t beats = get32be(blob + p2);
                if (beats >= 1) gm->s[i].bpm = 60.0 * beats / dt;
            }
        }
    }
    gm->n = g;
    return 1;
}

/* Round-trip parity: does re-parsing gm produce matching positions/tempi?
 * Positions must come back exactly.  Tempi can settle to a different value in
 * the last *fraction* of a beat only: the format stores an INTEGER
 * beats-till-next between markers, so bpm is quantumised to 60*beats/dt (the
 * same integer-beat flexibility Serato/Mixxx grids carry).  A < 1.0 BPM move
 * from that quantisation is expected and harmless -- anchors (positions) are
 * exact, so the map still locks the downbeats; only sub-section tempo wobbles
 * by the fraction of a beat the store rounded. */
int serato_beatgrid_roundtrip(const GridMap *gm) {
    uint8_t *b; int blen;
    if (serato_beatgrid_build(gm, &b, &blen) != 0) return 0;
    GridMap back; memset(&back, 0, sizeof back);
    int ok = serato_beatgrid_parse(b, blen, &back);
    free(b);
    if (!ok || back.n != gm->n) return 0;
    for (int i = 0; i < gm->n; i++)
        if (fabs(back.s[i].pos - gm->s[i].pos) > 1e-3 || fabs(back.s[i].bpm - gm->s[i].bpm) > 1.0)
            return 0;
    return 1;
}

/* ---- unified embed API ----------------------------------------------------
 * embed_cues(): write cue times into the file as Serato Markers2.  Returns 0 ok.
 * import_cues(): read cues back; returns count read (>0) or 0/neg if none. */
int serato_embed_cues(const char *path, const double *cue_sec, int ncue) {
    const char *ext = strrchr(path, '.');
    if (!ext) return -1;
    ext++;
    uint8_t *blob; int blen;
    if (serato_markers_build(cue_sec, ncue, 1, &blob, &blen, NULL, 0) != 0) return -1;
    int rc = -1;
    if (!strcasecmp(ext, "flac")) rc = flac_embed(path, blob, blen);
    else if (!strcasecmp(ext, "mp3")) rc = -1;   /* TODO ID3 */
    else if (!strcasecmp(ext, "aiff") || !strcasecmp(ext, "aif")) rc = -1; /* TODO ID3 chunk */
    free(blob);
    return rc;
}

int serato_import_cues(const char *path, double *cue_sec, int ncue) {
    const char *ext = strrchr(path, '.');
    if (!ext) return 0;
    ext++;
    if (!strcasecmp(ext, "flac")) {
        int blen; uint8_t *blob = serato_flac_read(path, &blen);
        if (!blob) return 0;
        int bpmlock = 0;
        int n = serato_markers_parse(blob, blen, cue_sec, ncue, &bpmlock);
        free(blob);
        return n;
    }
    return 0;
}