/* ======================================================================
 *  stitch.c  --  translation-only image stitcher for pans/tilts
 *
 *  Built for stitching video screenshots (anime backgrounds etc.) where
 *  the camera only moves sideways/up/down.  Portable C99; needs only the
 *  C standard library and libm.  No third-party libraries.
 *
 *  Build:   cc -O2 -std=c99 -o stitch stitch.c -lm
 *  Usage:   ./stitch -o out.png shot1.jpg shot2.jpg ...
 *
 *  Pipeline: decode -> pairwise alignment (FFT normalised
 *  cross-correlation, coarse-to-fine) -> global least-squares placement
 *  -> compositing with minimum-error graph-cut seams.
 *  Images that cannot be matched to the others are reported and skipped.
 * ====================================================================== */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#include <math.h>
#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#include <wchar.h>
#endif

/* ---------------------------------------------------------------- util */
static void die(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "stitch: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    exit(1);
}
static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) die("out of memory (%lu bytes)", (unsigned long)n);
    return p;
}
static void *xcalloc(size_t n, size_t m)
{
    void *p = calloc(n ? n : 1, m ? m : 1);
    if (!p) die("out of memory (%lu bytes)", (unsigned long)(n * m));
    return p;
}
static void *xrealloc(void *q, size_t n)
{
    void *p = realloc(q, n ? n : 1);
    if (!p) die("out of memory (%lu bytes)", (unsigned long)n);
    return p;
}
/* ---- UTF-8 <-> UTF-16 ------------------------------------------------
 * Everywhere in this program a file name is an opaque UTF-8 byte string.
 * Windows, however, hands us (and needs) UTF-16, so on Windows we convert at
 * the edges: argv is rebuilt from the UTF-16 command line and files are
 * opened with _wfopen.  The converters are plain C and are checked by
 * --selftest on every platform, even though only Windows uses them.      */
static int utf8_to_utf16(const char *s, unsigned short *out, int cap)
{
    int n = 0;
    while (*s) {
        unsigned long c;
        unsigned char b = (unsigned char)*s++;
        if (b < 0x80) c = b;
        else if ((b & 0xE0) == 0xC0 && ((unsigned char)s[0] & 0xC0) == 0x80) {
            c = ((unsigned long)(b & 0x1F) << 6) | ((unsigned char)s[0] & 0x3F);
            s += 1;
        } else if ((b & 0xF0) == 0xE0 && ((unsigned char)s[0] & 0xC0) == 0x80 && ((unsigned char)s[1] & 0xC0) == 0x80) {
            c = ((unsigned long)(b & 0x0F) << 12) | ((unsigned long)((unsigned char)s[0] & 0x3F) << 6) | ((unsigned char)s[1] & 0x3F);
            s += 2;
        } else if ((b & 0xF8) == 0xF0 && ((unsigned char)s[0] & 0xC0) == 0x80 && ((unsigned char)s[1] & 0xC0) == 0x80 &&
                   ((unsigned char)s[2] & 0xC0) == 0x80) {
            c = ((unsigned long)(b & 0x07) << 18) | ((unsigned long)((unsigned char)s[0] & 0x3F) << 12) |
                ((unsigned long)((unsigned char)s[1] & 0x3F) << 6) | ((unsigned char)s[2] & 0x3F);
            s += 3;
        } else c = 0xFFFD;                               /* invalid byte */
        if (c > 0x10FFFF) c = 0xFFFD;
        if (c >= 0x10000) {
            if (n + 2 >= cap) return -1;
            c -= 0x10000;
            out[n++] = (unsigned short)(0xD800 + (c >> 10));
            out[n++] = (unsigned short)(0xDC00 + (c & 0x3FF));
        } else {
            if (n + 1 >= cap) return -1;
            out[n++] = (unsigned short)c;
        }
    }
    if (n >= cap) return -1;
    out[n] = 0;
    return n;
}
static int utf16_to_utf8(const unsigned short *w, char *out, int cap)
{
    int n = 0;
    while (*w) {
        unsigned long c = *w++;
        int len;
        if (c >= 0xD800 && c <= 0xDBFF && *w >= 0xDC00 && *w <= 0xDFFF) { c = 0x10000 + ((c - 0xD800) << 10) + (unsigned long)(*w - 0xDC00); w++; }
        else if (c >= 0xD800 && c <= 0xDFFF) c = 0xFFFD;  /* lone surrogate */
        len = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (n + len >= cap) return -1;
        if (len == 1) out[n++] = (char)c;
        else if (len == 2) { out[n++] = (char)(0xC0 | (c >> 6)); out[n++] = (char)(0x80 | (c & 0x3F)); }
        else if (len == 3) { out[n++] = (char)(0xE0 | (c >> 12)); out[n++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[n++] = (char)(0x80 | (c & 0x3F)); }
        else { out[n++] = (char)(0xF0 | (c >> 18)); out[n++] = (char)(0x80 | ((c >> 12) & 0x3F)); out[n++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[n++] = (char)(0x80 | (c & 0x3F)); }
    }
    out[n] = 0;
    return n;
}

#ifdef _WIN32
/* The few Win32 calls we need are declared by hand instead of including
 * <windows.h>, which defines hundreds of macros/types that could clash with
 * names in this file.  (Link with shell32: -lshell32 / shell32.lib.) */
#ifdef _MSC_VER
#pragma comment(lib, "shell32.lib")
#endif
__declspec(dllimport) wchar_t *__stdcall GetCommandLineW(void);
__declspec(dllimport) wchar_t **__stdcall CommandLineToArgvW(const wchar_t *cmd, int *argc);
__declspec(dllimport) void *__stdcall LocalFree(void *mem);
__declspec(dllimport) unsigned int __stdcall GetConsoleOutputCP(void);
__declspec(dllimport) int __stdcall SetConsoleOutputCP(unsigned int cp);

static FILE *fopen_u8(const char *path, const char *mode)
{
    size_t lp = strlen(path), lm = strlen(mode), i;
    unsigned short *wp = (unsigned short *)xmalloc((lp + 1) * sizeof(unsigned short)), wm[16];
    FILE *f = NULL;
    if (lm < 15 && utf8_to_utf16(path, wp, (int)(lp + 1)) >= 0) {
        for (i = 0; i <= lm; i++) wm[i] = (unsigned char)mode[i];
        f = _wfopen((const wchar_t *)wp, (const wchar_t *)wm);
    }
    free(wp);
    return f;
}
/* argv as UTF-8, rebuilt from the real (UTF-16) command line */
static char **utf8_args(int *argc_out)
{
    int wargc = 0, i;
    char **v;
    wchar_t **wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv) return NULL;
    v = (char **)xmalloc(sizeof(char *) * (size_t)(wargc + 1));
    for (i = 0; i < wargc; i++) {
        size_t len = wcslen(wargv[i]), cap = len * 3 + 1;
        v[i] = (char *)xmalloc(cap);
        if (utf16_to_utf8((const unsigned short *)wargv[i], v[i], (int)cap) < 0) v[i][0] = 0;
    }
    v[wargc] = NULL;
    *argc_out = wargc;
    LocalFree(wargv);
    return v;
}
static unsigned int saved_codepage;
static void restore_codepage(void) { if (saved_codepage) SetConsoleOutputCP(saved_codepage); }
#else
#define fopen_u8 fopen
#endif

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen_u8(path, "rb");
    long n;
    uint8_t *buf;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    buf = (uint8_t *)xmalloc((size_t)n);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(buf); return NULL; }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

typedef struct { int w, h; uint8_t *rgb; } Image;   /* packed 8-bit RGB */

/* ================================================================ JPEG
 * Baseline / extended-sequential Huffman JPEG, 8-bit, 1 or 3 components,
 * any sampling factors, restart markers.  (Progressive JPEG is rejected.)
 */
typedef struct {
    int id, h, v, tq, td, ta;
    int bw, bh;               /* blocks per row / column, MCU padded */
    uint8_t *plane;           /* (bw*8) x (bh*8) samples */
    int pred;
} JComp;

typedef struct {
    uint8_t bits[17], val[256];
    int mincode[18], maxcode[18], valptr[18];
} JHuff;

typedef struct { const uint8_t *p, *end; uint32_t buf; int cnt; } JBits;

static const uint8_t jzig[64] = {
     0, 1, 8,16, 9, 2, 3,10,17,24,32,25,18,11, 4, 5,
    12,19,26,33,40,48,41,34,27,20,13, 6, 7,14,21,28,
    35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,
    58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63 };

static int jgetbits(JBits *b, int n)
{
    if (n == 0) return 0;
    while (b->cnt < n) {
        int c = 0;
        if (b->p < b->end) {
            c = *b->p;
            if (c == 0xFF) {
                int c2 = (b->p + 1 < b->end) ? b->p[1] : 0xD9;
                if (c2 == 0) b->p += 2;      /* stuffed zero byte */
                else c = 0;                  /* marker: feed zeros, stay put */
            } else b->p++;
        }
        b->buf = (b->buf << 8) | (uint32_t)c;
        b->cnt += 8;
    }
    b->cnt -= n;
    return (int)((b->buf >> b->cnt) & ((1u << n) - 1u));
}
static int jdecode(JBits *b, const JHuff *h)
{
    int code = 0, l;
    for (l = 1; l <= 16; l++) {
        code = (code << 1) | jgetbits(b, 1);
        if (h->maxcode[l] >= 0 && code <= h->maxcode[l])
            return h->val[h->valptr[l] + code - h->mincode[l]];
    }
    return -1;
}
static void jbuild(JHuff *h)
{
    int code = 0, k = 0, l;
    for (l = 1; l <= 16; l++) {
        h->valptr[l] = k;
        h->mincode[l] = code;
        code += h->bits[l];
        k += h->bits[l];
        h->maxcode[l] = h->bits[l] ? code - 1 : -1;
        code <<= 1;
    }
}

static float jcos[8][8];
static void jinit_idct(void)
{
    int x, u;
    for (x = 0; x < 8; x++)
        for (u = 0; u < 8; u++)
            jcos[x][u] = (float)((u == 0 ? sqrt(0.5) : 1.0) * cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0) / 2.0);
}
static void jidct(const int *coef, uint8_t *out, int stride)
{
    float tmp[8][8];
    int u, v, x, y;
    for (v = 0; v < 8; v++)
        for (x = 0; x < 8; x++) {
            float s = 0;
            for (u = 0; u < 8; u++) s += jcos[x][u] * (float)coef[v * 8 + u];
            tmp[v][x] = s;
        }
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) {
            float s = 0;
            int r;
            for (v = 0; v < 8; v++) s += jcos[y][v] * tmp[v][x];
            r = (int)floorf(s + 128.5f);
            out[y * stride + x] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
        }
}

static const char *jpeg_decode(const uint8_t *d, size_t n, Image *out)
{
    size_t p = 2;
    int W = 0, H = 0, nc = 0, i, ri = 0, got_sof = 0;
    JComp comp[4];
    int qt[4][64];
    JHuff hdc[4], hac[4];
    int hmax = 1, vmax = 1, mcux, mcuy;
    int have_q[4] = {0, 0, 0, 0};

    memset(comp, 0, sizeof comp);
    memset(hdc, 0, sizeof hdc);
    memset(hac, 0, sizeof hac);
    jinit_idct();
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return "not a JPEG";

    for (;;) {
        int m, len;
        const uint8_t *seg;
        while (p < n && d[p] != 0xFF) p++;
        while (p < n && d[p] == 0xFF) p++;
        if (p >= n) return "truncated JPEG";
        m = d[p++];
        if (m == 0xD9) return "JPEG has no image data";
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD8)) continue;
        if (p + 2 > n) return "truncated JPEG";
        len = (d[p] << 8) | d[p + 1];
        if (len < 2 || p + (size_t)len > n) return "bad JPEG segment";
        seg = d + p + 2;
        len -= 2;
        if (m == 0xC0 || m == 0xC1) {
            if (len < 6 || seg[0] != 8) return "unsupported JPEG precision";
            H = (seg[1] << 8) | seg[2];
            W = (seg[3] << 8) | seg[4];
            nc = seg[5];
            if (nc != 1 && nc != 3) return "unsupported JPEG component count";
            if (len < 6 + 3 * nc || W <= 0 || H <= 0) return "bad JPEG header";
            for (i = 0; i < nc; i++) {
                comp[i].id = seg[6 + 3 * i];
                comp[i].h = seg[7 + 3 * i] >> 4;
                comp[i].v = seg[7 + 3 * i] & 15;
                comp[i].tq = seg[8 + 3 * i] & 3;
                if (comp[i].h < 1 || comp[i].h > 4 || comp[i].v < 1 || comp[i].v > 4) return "bad sampling factors";
                if (comp[i].h > hmax) hmax = comp[i].h;
                if (comp[i].v > vmax) vmax = comp[i].v;
            }
            got_sof = 1;
        } else if (m == 0xC2 || (m >= 0xC3 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC)) {
            return "progressive/lossless/arithmetic JPEG not supported (re-save as baseline or PNG)";
        } else if (m == 0xC4) {
            int q = 0;
            while (q + 17 <= len) {
                int tc = seg[q] >> 4, th = seg[q] & 15, cnt = 0, k;
                JHuff *h;
                if (th > 3 || tc > 1) return "bad DHT";
                h = tc ? &hac[th] : &hdc[th];
                memset(h, 0, sizeof *h);
                for (k = 1; k <= 16; k++) { h->bits[k] = seg[q + k]; cnt += h->bits[k]; }
                if (cnt > 256 || q + 17 + cnt > len) return "bad DHT";
                memcpy(h->val, seg + q + 17, (size_t)cnt);
                jbuild(h);
                q += 17 + cnt;
            }
        } else if (m == 0xDB) {
            int q = 0;
            while (q < len) {
                int pq = seg[q] >> 4, tq = seg[q] & 15, k;
                if (tq > 3) return "bad DQT";
                q++;
                for (k = 0; k < 64; k++) {
                    if (pq) { if (q + 2 > len) return "bad DQT"; qt[tq][k] = (seg[q] << 8) | seg[q + 1]; q += 2; }
                    else { if (q + 1 > len) return "bad DQT"; qt[tq][k] = seg[q++]; }
                }
                have_q[tq] = 1;
            }
        } else if (m == 0xDD) {
            if (len >= 2) ri = (seg[0] << 8) | seg[1];
        } else if (m == 0xDA) {
            int ns, td[4], ta[4], mcu, nmcu, c, bx, by, hh, vv;
            JBits bits;
            const uint8_t *ent;
            if (!got_sof) return "JPEG scan before frame header";
            ns = seg[0];
            if (ns != nc) return "multi-scan JPEG not supported";
            for (i = 0; i < ns; i++) {
                int cid = seg[1 + 2 * i], k, found = -1;
                for (k = 0; k < nc; k++) if (comp[k].id == cid) found = k;
                if (found != i) return "unsupported JPEG component order";
                comp[i].td = seg[2 + 2 * i] >> 4;
                comp[i].ta = seg[2 + 2 * i] & 15;
                td[i] = comp[i].td; ta[i] = comp[i].ta;
                if (td[i] > 3 || ta[i] > 3) return "bad scan header";
                if (!have_q[comp[i].tq]) return "missing quant table";
            }
            ent = seg + len;
            mcux = (W + 8 * hmax - 1) / (8 * hmax);
            mcuy = (H + 8 * vmax - 1) / (8 * vmax);
            for (i = 0; i < nc; i++) {
                comp[i].bw = mcux * comp[i].h;
                comp[i].bh = mcuy * comp[i].v;
                comp[i].plane = (uint8_t *)xcalloc((size_t)comp[i].bw * 8 * comp[i].bh * 8, 1);
                comp[i].pred = 0;
            }
            bits.p = ent; bits.end = d + n; bits.buf = 0; bits.cnt = 0;
            nmcu = mcux * mcuy;
            for (mcu = 0; mcu < nmcu; mcu++) {
                int mx = mcu % mcux, my = mcu / mcux;
                if (ri && mcu > 0 && mcu % ri == 0) {
                    while (bits.p + 1 < bits.end && !(bits.p[0] == 0xFF && bits.p[1] >= 0xD0 && bits.p[1] <= 0xD7)) bits.p++;
                    if (bits.p + 1 < bits.end) bits.p += 2;
                    bits.buf = 0; bits.cnt = 0;
                    for (c = 0; c < nc; c++) comp[c].pred = 0;
                }
                for (c = 0; c < nc; c++) {
                    JComp *cp = &comp[c];
                    for (vv = 0; vv < cp->v; vv++)
                        for (hh = 0; hh < cp->h; hh++) {
                            int coef[64], t, k, s;
                            memset(coef, 0, sizeof coef);
                            t = jdecode(&bits, &hdc[td[c]]);
                            if (t < 0 || t > 15) goto corrupt;
                            if (t) {
                                s = jgetbits(&bits, t);
                                if (s < (1 << (t - 1))) s -= (1 << t) - 1;
                                cp->pred += s;
                            }
                            coef[0] = cp->pred * qt[cp->tq][0];
                            for (k = 1; k < 64;) {
                                int rs = jdecode(&bits, &hac[ta[c]]), r, sz;
                                if (rs < 0) goto corrupt;
                                r = rs >> 4; sz = rs & 15;
                                if (sz == 0) { if (r == 15) { k += 16; continue; } break; }
                                k += r;
                                if (k > 63) break;
                                s = jgetbits(&bits, sz);
                                if (s < (1 << (sz - 1))) s -= (1 << sz) - 1;
                                coef[jzig[k]] = s * qt[cp->tq][k];
                                k++;
                            }
                            bx = mx * cp->h + hh;
                            by = my * cp->v + vv;
                            jidct(coef, cp->plane + (size_t)by * 8 * cp->bw * 8 + (size_t)bx * 8, cp->bw * 8);
                        }
                }
            }
            goto done;
corrupt:
            for (i = 0; i < nc; i++) free(comp[i].plane);
            return "corrupt JPEG data";
        }
        p += (size_t)len + 2;
    }
done:
    {
        uint8_t *rgb = (uint8_t *)xmalloc((size_t)W * H * 3);
        int x, y, c;
        if (nc == 1) {
            for (y = 0; y < H; y++)
                for (x = 0; x < W; x++) {
                    uint8_t g = comp[0].plane[(size_t)y * comp[0].bw * 8 + x];
                    uint8_t *o = rgb + ((size_t)y * W + x) * 3;
                    o[0] = o[1] = o[2] = g;
                }
        } else {
            int *x0[3], *x1[3];
            float *fx[3];
            int cw[3], ch[3];
            for (c = 0; c < 3; c++) {
                x0[c] = (int *)xmalloc(sizeof(int) * W);
                x1[c] = (int *)xmalloc(sizeof(int) * W);
                fx[c] = (float *)xmalloc(sizeof(float) * W);
                cw[c] = (W * comp[c].h + hmax - 1) / hmax;
                ch[c] = (H * comp[c].v + vmax - 1) / vmax;
                for (x = 0; x < W; x++) {
                    float sx = ((float)x + 0.5f) * comp[c].h / hmax - 0.5f;
                    int ix = (int)floorf(sx);
                    float f = sx - (float)ix;
                    int a = ix < 0 ? 0 : ix > cw[c] - 1 ? cw[c] - 1 : ix;
                    int b = ix + 1 < 0 ? 0 : ix + 1 > cw[c] - 1 ? cw[c] - 1 : ix + 1;
                    x0[c][x] = a; x1[c][x] = b; fx[c][x] = f;
                }
            }
            for (y = 0; y < H; y++) {
                const uint8_t *r0[3], *r1[3];
                float fy[3];
                for (c = 0; c < 3; c++) {
                    float sy = ((float)y + 0.5f) * comp[c].v / vmax - 0.5f;
                    int iy = (int)floorf(sy);
                    int a = iy < 0 ? 0 : iy > ch[c] - 1 ? ch[c] - 1 : iy;
                    int b = iy + 1 < 0 ? 0 : iy + 1 > ch[c] - 1 ? ch[c] - 1 : iy + 1;
                    fy[c] = sy - (float)iy;
                    r0[c] = comp[c].plane + (size_t)a * comp[c].bw * 8;
                    r1[c] = comp[c].plane + (size_t)b * comp[c].bw * 8;
                }
                for (x = 0; x < W; x++) {
                    float v[3], R, G, B;
                    uint8_t *o = rgb + ((size_t)y * W + x) * 3;
                    int ri2, gi, bi;
                    for (c = 0; c < 3; c++) {
                        float t0 = r0[c][x0[c][x]] * (1 - fx[c][x]) + r0[c][x1[c][x]] * fx[c][x];
                        float t1 = r1[c][x0[c][x]] * (1 - fx[c][x]) + r1[c][x1[c][x]] * fx[c][x];
                        v[c] = t0 * (1 - fy[c]) + t1 * fy[c];
                    }
                    R = v[0] + 1.402f * (v[2] - 128.f);
                    G = v[0] - 0.344136f * (v[1] - 128.f) - 0.714136f * (v[2] - 128.f);
                    B = v[0] + 1.772f * (v[1] - 128.f);
                    ri2 = (int)floorf(R + 0.5f); gi = (int)floorf(G + 0.5f); bi = (int)floorf(B + 0.5f);
                    o[0] = (uint8_t)(ri2 < 0 ? 0 : ri2 > 255 ? 255 : ri2);
                    o[1] = (uint8_t)(gi < 0 ? 0 : gi > 255 ? 255 : gi);
                    o[2] = (uint8_t)(bi < 0 ? 0 : bi > 255 ? 255 : bi);
                }
            }
            for (c = 0; c < 3; c++) { free(x0[c]); free(x1[c]); free(fx[c]); }
        }
        for (i = 0; i < nc; i++) free(comp[i].plane);
        out->w = W; out->h = H; out->rgb = rgb;
    }
    return NULL;
}

/* ================================================================ INFLATE
 * Small inflate (RFC 1951) in the style of zlib's "puff".
 */
typedef struct {
    const uint8_t *in; size_t inlen, pos;
    uint32_t bitbuf; int bitcnt;
    uint8_t *out; size_t outlen, outcap;
    int err;
} Inf;
typedef struct { short count[16], symbol[288]; } IHuff;

static int ibits(Inf *s, int need)
{
    uint32_t val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->pos >= s->inlen) { s->err = 1; return 0; }
        val |= (uint32_t)s->in[s->pos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = val >> need;
    s->bitcnt -= need;
    return (int)(val & ((1u << need) - 1u));
}
static int idecode(Inf *s, const IHuff *h)
{
    int len, code = 0, first = 0, index = 0;
    for (len = 1; len <= 15; len++) {
        int count;
        code |= ibits(s, 1);
        if (s->err) return -1;
        count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count; first += count; first <<= 1; code <<= 1;
    }
    return -1;
}
static int iconstruct(IHuff *h, const short *length, int n)
{
    int sym, len, left;
    short offs[16];
    for (len = 0; len <= 15; len++) h->count[len] = 0;
    for (sym = 0; sym < n; sym++) h->count[length[sym]]++;
    if (h->count[0] == n) return 0;
    left = 1;
    for (len = 1; len <= 15; len++) { left <<= 1; left -= h->count[len]; if (left < 0) return left; }
    offs[1] = 0;
    for (len = 1; len < 15; len++) offs[len + 1] = (short)(offs[len] + h->count[len]);
    for (sym = 0; sym < n; sym++) if (length[sym] != 0) h->symbol[offs[length[sym]]++] = (short)sym;
    return left;
}
static void iput(Inf *s, int b)
{
    if (s->outlen >= s->outcap) { s->err = 2; return; }
    s->out[s->outlen++] = (uint8_t)b;
}
static int icodes(Inf *s, const IHuff *lc, const IHuff *dc)
{
    static const short lens[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const short lext[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const short dists[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const short dext[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    int symbol;
    do {
        symbol = idecode(s, lc);
        if (symbol < 0 || s->err) return 1;
        if (symbol < 256) iput(s, symbol);
        else if (symbol > 256) {
            int len, dist;
            symbol -= 257;
            if (symbol >= 29) return 1;
            len = lens[symbol] + ibits(s, lext[symbol]);
            symbol = idecode(s, dc);
            if (symbol < 0 || symbol >= 30) return 1;
            dist = dists[symbol] + ibits(s, dext[symbol]);
            if (s->err || (size_t)dist > s->outlen) return 1;
            while (len--) { iput(s, s->out[s->outlen - dist]); if (s->err) return 1; }
        }
    } while (symbol != 256);
    return 0;
}
static int inflate_buf(const uint8_t *in, size_t inlen, uint8_t *out, size_t outcap, size_t *outlen)
{
    Inf s;
    int last;
    memset(&s, 0, sizeof s);
    s.in = in; s.inlen = inlen; s.out = out; s.outcap = outcap;
    do {
        int type;
        last = ibits(&s, 1);
        type = ibits(&s, 2);
        if (s.err) return 1;
        if (type == 0) {
            unsigned len, nlen;
            s.bitbuf = 0; s.bitcnt = 0;
            if (s.pos + 4 > s.inlen) return 1;
            len = in[s.pos] | (in[s.pos + 1] << 8);
            nlen = in[s.pos + 2] | (in[s.pos + 3] << 8);
            s.pos += 4;
            if (len != (~nlen & 0xFFFF) || s.pos + len > s.inlen || s.outlen + len > s.outcap) return 1;
            memcpy(s.out + s.outlen, in + s.pos, len);
            s.outlen += len; s.pos += len;
        } else if (type == 1) {
            static IHuff lc, dc;
            static int built = 0;
            if (!built) {
                short l[288];
                int i;
                for (i = 0; i < 144; i++) l[i] = 8;
                for (; i < 256; i++) l[i] = 9;
                for (; i < 280; i++) l[i] = 7;
                for (; i < 288; i++) l[i] = 8;
                iconstruct(&lc, l, 288);
                for (i = 0; i < 30; i++) l[i] = 5;
                iconstruct(&dc, l, 30);
                built = 1;
            }
            if (icodes(&s, &lc, &dc)) return 1;
        } else if (type == 2) {
            static const short order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            short lengths[320];
            IHuff lc, dc;
            int nlen = ibits(&s, 5) + 257, ndist = ibits(&s, 5) + 1, ncode = ibits(&s, 4) + 4, idx;
            if (s.err || nlen > 286 || ndist > 30) return 1;
            for (idx = 0; idx < ncode; idx++) lengths[order[idx]] = (short)ibits(&s, 3);
            for (; idx < 19; idx++) lengths[order[idx]] = 0;
            if (iconstruct(&lc, lengths, 19) != 0) return 1;
            idx = 0;
            while (idx < nlen + ndist) {
                int symbol = idecode(&s, &lc);
                if (symbol < 0 || s.err) return 1;
                if (symbol < 16) lengths[idx++] = (short)symbol;
                else {
                    int len = 0, rep;
                    if (symbol == 16) { if (idx == 0) return 1; len = lengths[idx - 1]; rep = 3 + ibits(&s, 2); }
                    else if (symbol == 17) rep = 3 + ibits(&s, 3);
                    else rep = 11 + ibits(&s, 7);
                    if (idx + rep > nlen + ndist) return 1;
                    while (rep--) lengths[idx++] = (short)len;
                }
            }
            if (lengths[256] == 0) return 1;
            iconstruct(&lc, lengths, nlen);
            iconstruct(&dc, lengths + nlen, ndist);
            if (icodes(&s, &lc, &dc)) return 1;
        } else return 1;
    } while (!last);
    *outlen = s.outlen;
    return 0;
}

/* ================================================================ PNG read */
static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

static const char *png_decode(const uint8_t *d, size_t n, Image *out)
{
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    size_t p = 8, idatlen = 0, outn, rowbytes, bpp;
    uint8_t *idat = NULL, *raw, *rgb, pal[256 * 3];
    uint32_t W = 0, H = 0;
    int depth = 0, ctype = 0, interlace = 0, npal = 0, y, x, ch;

    if (n < 8 || memcmp(d, sig, 8)) return "not a PNG";
    memset(pal, 0, sizeof pal);
    while (p + 12 <= n) {
        uint32_t len = be32(d + p);
        const uint8_t *t = d + p + 4, *body = d + p + 8;
        if (p + 12 + (size_t)len > n) break;
        if (!memcmp(t, "IHDR", 4) && len >= 13) {
            W = be32(body); H = be32(body + 4);
            depth = body[8]; ctype = body[9]; interlace = body[12];
        } else if (!memcmp(t, "PLTE", 4)) {
            npal = (int)(len / 3); if (npal > 256) npal = 256;
            memcpy(pal, body, (size_t)npal * 3);
        } else if (!memcmp(t, "IDAT", 4)) {
            idat = (uint8_t *)xrealloc(idat, idatlen + len);
            memcpy(idat + idatlen, body, len);
            idatlen += len;
        } else if (!memcmp(t, "IEND", 4)) break;
        p += 12 + (size_t)len;
    }
    if (!W || !H || W > 65535 || H > 65535 || !idat) { free(idat); return "bad PNG"; }
    if (interlace) { free(idat); return "interlaced PNG not supported"; }
    if (depth != 8 && depth != 16) { free(idat); return "only 8/16-bit PNG supported"; }
    switch (ctype) { case 0: ch = 1; break; case 2: ch = 3; break; case 3: ch = 1; break;
                     case 4: ch = 2; break; case 6: ch = 4; break; default: free(idat); return "bad PNG colour type"; }
    if (ctype == 3 && depth != 8) { free(idat); return "bad PNG palette depth"; }
    bpp = (size_t)ch * (depth / 8);
    rowbytes = bpp * W;
    raw = (uint8_t *)xmalloc((rowbytes + 1) * H);
    if (idatlen < 6 || inflate_buf(idat + 2, idatlen - 2, raw, (rowbytes + 1) * H, &outn) || outn != (rowbytes + 1) * H) {
        free(idat); free(raw); return "corrupt PNG data";
    }
    free(idat);
    for (y = 0; y < (int)H; y++) {              /* un-filter in place */
        uint8_t *row = raw + (size_t)y * (rowbytes + 1) + 1, *prev = y ? row - (rowbytes + 1) : NULL;
        int f = row[-1];
        size_t i;
        for (i = 0; i < rowbytes; i++) {
            int a = i >= bpp ? row[i - bpp] : 0, b = prev ? prev[i] : 0, c = (prev && i >= bpp) ? prev[i - bpp] : 0, v = row[i];
            switch (f) {
                case 0: break;
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) / 2; break;
                case 4: { int pp = a + b - c, pa = abs(pp - a), pb = abs(pp - b), pc = abs(pp - c);
                          v += (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c); break; }
                default: free(raw); return "bad PNG filter";
            }
            row[i] = (uint8_t)v;
        }
    }
    rgb = (uint8_t *)xmalloc((size_t)W * H * 3);
    for (y = 0; y < (int)H; y++) {
        const uint8_t *row = raw + (size_t)y * (rowbytes + 1) + 1;
        for (x = 0; x < (int)W; x++) {
            const uint8_t *s = row + (size_t)x * bpp;
            uint8_t *o = rgb + ((size_t)y * W + x) * 3;
            int st = depth / 8;     /* sample stride: 16-bit -> take high byte */
            switch (ctype) {
                case 0: case 4: o[0] = o[1] = o[2] = s[0]; break;
                case 2: case 6: o[0] = s[0]; o[1] = s[st]; o[2] = s[2 * st]; break;
                case 3: o[0] = pal[s[0] * 3]; o[1] = pal[s[0] * 3 + 1]; o[2] = pal[s[0] * 3 + 2]; break;
            }
        }
    }
    free(raw);
    out->w = (int)W; out->h = (int)H; out->rgb = rgb;
    return NULL;
}

/* ================================================================ PPM read */
static const char *ppm_decode(const uint8_t *d, size_t n, Image *out)
{
    size_t p = 2;
    int vals[3], k = 0;
    if (n < 10 || d[0] != 'P' || d[1] != '6') return "not a P6 PPM";
    while (k < 3) {
        int v = 0, any = 0;
        while (p < n && (d[p] == ' ' || d[p] == '\n' || d[p] == '\r' || d[p] == '\t' || d[p] == '#')) {
            if (d[p] == '#') while (p < n && d[p] != '\n') p++;
            else p++;
        }
        while (p < n && d[p] >= '0' && d[p] <= '9') { v = v * 10 + (d[p++] - '0'); any = 1; }
        if (!any) return "bad PPM header";
        vals[k++] = v;
    }
    p++;                                    /* single whitespace after maxval */
    if (vals[2] != 255) return "only 8-bit PPM supported";
    if (vals[0] <= 0 || vals[1] <= 0 || p + (size_t)vals[0] * vals[1] * 3 > n) return "truncated PPM";
    out->w = vals[0]; out->h = vals[1];
    out->rgb = (uint8_t *)xmalloc((size_t)vals[0] * vals[1] * 3);
    memcpy(out->rgb, d + p, (size_t)vals[0] * vals[1] * 3);
    return NULL;
}

static int load_image(const char *path, Image *im)
{
    size_t n;
    uint8_t *d = read_file(path, &n);
    const char *err;
    if (!d) { fprintf(stderr, "stitch: cannot read %s\n", path); return 0; }
    if (n > 2 && d[0] == 0xFF && d[1] == 0xD8) err = jpeg_decode(d, n, im);
    else if (n > 8 && d[0] == 137 && d[1] == 'P') err = png_decode(d, n, im);
    else if (n > 2 && d[0] == 'P' && d[1] == '6') err = ppm_decode(d, n, im);
    else err = "unknown image format (supported: JPEG, PNG, PPM)";
    free(d);
    if (err) { fprintf(stderr, "stitch: %s: %s\n", path, err); return 0; }
    return 1;
}

/* ================================================================ PNG write
 * zlib-compatible stream: LZ77 (hash chains) + fixed Huffman codes.
 */
typedef struct { uint8_t *buf; size_t len, cap; uint32_t acc; int nbits; } BitW;
static void bw_byte(BitW *b, int c)
{
    if (b->len >= b->cap) { b->cap = b->cap ? b->cap * 2 : 65536; b->buf = (uint8_t *)xrealloc(b->buf, b->cap); }
    b->buf[b->len++] = (uint8_t)c;
}
static void bw_put(BitW *b, uint32_t v, int n)
{
    b->acc |= v << b->nbits;
    b->nbits += n;
    while (b->nbits >= 8) { bw_byte(b, (int)(b->acc & 0xFF)); b->acc >>= 8; b->nbits -= 8; }
}
static uint32_t brev(uint32_t v, int n)
{
    uint32_t r = 0;
    int i;
    for (i = 0; i < n; i++) { r = (r << 1) | (v & 1); v >>= 1; }
    return r;
}
static void put_litlen(BitW *b, int s)
{
    if (s < 144) bw_put(b, brev(0x30 + (uint32_t)s, 8), 8);
    else if (s < 256) bw_put(b, brev(0x190 + (uint32_t)(s - 144), 9), 9);
    else if (s < 280) bw_put(b, brev((uint32_t)(s - 256), 7), 7);
    else bw_put(b, brev(0xC0 + (uint32_t)(s - 280), 8), 8);
}
static const short zlbase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const short zlext[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const short zdbase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const short zdext[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

static void deflate_fixed(BitW *b, const uint8_t *in, size_t n)
{
    enum { DEFL_HB = 15, DEFL_WIN = 32768, DEFL_CHAIN = 40 };
    int *head = (int *)xmalloc(sizeof(int) * (1 << DEFL_HB)), *prev = (int *)xmalloc(sizeof(int) * DEFL_WIN);
    size_t pos = 0;
    size_t k;
    for (k = 0; k < (1u << DEFL_HB); k++) head[k] = -1;
    bw_put(b, 1, 1);          /* BFINAL */
    bw_put(b, 1, 2);          /* BTYPE = fixed Huffman */
    while (pos < n) {
        int bestlen = 0, bestdist = 0;
        if (pos + 3 <= n) {
            uint32_t h = ((in[pos] << 10) ^ (in[pos + 1] << 5) ^ in[pos + 2]) & ((1u << DEFL_HB) - 1);
            int cand = head[h], chain = DEFL_CHAIN;
            size_t maxlen = n - pos < 258 ? n - pos : 258;
            while (cand >= 0 && pos - (size_t)cand <= DEFL_WIN && chain--) {
                size_t l = 0;
                while (l < maxlen && in[(size_t)cand + l] == in[pos + l]) l++;
                if ((int)l > bestlen) { bestlen = (int)l; bestdist = (int)(pos - (size_t)cand); if (l == maxlen) break; }
                cand = prev[cand & (DEFL_WIN - 1)];
            }
        }
        if (bestlen >= 4 || (bestlen == 3 && bestdist < 4096)) {
            int i, di;
            for (i = 28; i > 0 && bestlen < zlbase[i]; i--) ;
            put_litlen(b, 257 + i);
            if (zlext[i]) bw_put(b, (uint32_t)(bestlen - zlbase[i]), zlext[i]);
            for (di = 29; di > 0 && bestdist < zdbase[di]; di--) ;
            bw_put(b, brev((uint32_t)di, 5), 5);
            if (zdext[di]) bw_put(b, (uint32_t)(bestdist - zdbase[di]), zdext[di]);
            for (i = 0; i < bestlen; i++, pos++)
                if (pos + 3 <= n) {
                    uint32_t h = ((in[pos] << 10) ^ (in[pos + 1] << 5) ^ in[pos + 2]) & ((1u << DEFL_HB) - 1);
                    prev[pos & (DEFL_WIN - 1)] = head[h];
                    head[h] = (int)pos;
                }
        } else {
            put_litlen(b, in[pos]);
            if (pos + 3 <= n) {
                uint32_t h = ((in[pos] << 10) ^ (in[pos + 1] << 5) ^ in[pos + 2]) & ((1u << DEFL_HB) - 1);
                prev[pos & (DEFL_WIN - 1)] = head[h];
                head[h] = (int)pos;
            }
            pos++;
        }
    }
    put_litlen(b, 256);
    if (b->nbits) bw_put(b, 0, 8 - b->nbits);
    free(head); free(prev);
}

static uint32_t crc_table[256];
static uint32_t crc32_upd(uint32_t crc, const uint8_t *p, size_t n)
{
    size_t i;
    if (!crc_table[1]) {
        uint32_t c, k;
        int j;
        for (k = 0; k < 256; k++) { c = k; for (j = 0; j < 8; j++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; crc_table[k] = c; }
    }
    crc = ~crc;
    for (i = 0; i < n; i++) crc = crc_table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
static void put32(FILE *f, uint32_t v) { fputc(v >> 24, f); fputc(v >> 16, f); fputc(v >> 8, f); fputc(v, f); }
static void png_chunk(FILE *f, const char *type, const uint8_t *data, size_t n)
{
    uint32_t crc;
    put32(f, (uint32_t)n);
    fwrite(type, 1, 4, f);
    if (n) fwrite(data, 1, n, f);
    crc = crc32_upd(0, (const uint8_t *)type, 4);
    if (n) crc = crc32_upd(crc, data, n);
    put32(f, crc);
}
static int write_png(const char *path, const uint8_t *rgb, int w, int h)
{
    size_t rb = (size_t)w * 3, y, i;
    uint8_t *flt = (uint8_t *)xmalloc((rb + 1) * (size_t)h), ihdr[13];
    uint8_t *cand[4];
    BitW bw;
    uint32_t a = 1, b2 = 0;
    FILE *f;
    int k;
    for (k = 0; k < 4; k++) cand[k] = (uint8_t *)xmalloc(rb);
    for (y = 0; y < (size_t)h; y++) {
        const uint8_t *row = rgb + y * rb, *up = y ? row - rb : NULL;
        long best = -1;
        int bestf = 0;
        for (k = 0; k < 4; k++) {          /* 0 none, 1 sub, 2 up, 4 paeth -> indices 0..3 */
            long cost = 0;
            int ft = k == 3 ? 4 : k;
            for (i = 0; i < rb; i++) {
                int A = i >= 3 ? row[i - 3] : 0, B = up ? up[i] : 0, C = (up && i >= 3) ? up[i - 3] : 0, pred = 0, v;
                if (ft == 1) pred = A;
                else if (ft == 2) pred = B;
                else if (ft == 4) { int pp = A + B - C, pa = abs(pp - A), pb = abs(pp - B), pc = abs(pp - C);
                                    pred = (pa <= pb && pa <= pc) ? A : (pb <= pc ? B : C); }
                v = (uint8_t)(row[i] - pred);
                cand[k][i] = (uint8_t)v;
                cost += v < 128 ? v : 256 - v;
            }
            if (best < 0 || cost < best) { best = cost; bestf = k; }
        }
        flt[y * (rb + 1)] = (uint8_t)(bestf == 3 ? 4 : bestf);
        memcpy(flt + y * (rb + 1) + 1, cand[bestf], rb);
    }
    for (k = 0; k < 4; k++) free(cand[k]);
    memset(&bw, 0, sizeof bw);
    bw_byte(&bw, 0x78); bw_byte(&bw, 0x01);
    deflate_fixed(&bw, flt, (rb + 1) * (size_t)h);
    for (i = 0; i < (rb + 1) * (size_t)h; i++) { a = (a + flt[i]) % 65521u; b2 = (b2 + a) % 65521u; }
    bw_byte(&bw, (int)(b2 >> 8)); bw_byte(&bw, (int)(b2 & 255)); bw_byte(&bw, (int)(a >> 8)); bw_byte(&bw, (int)(a & 255));
    free(flt);
    f = fopen_u8(path, "wb");
    if (!f) { free(bw.buf); return 0; }
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    ihdr[0] = (uint8_t)(w >> 24); ihdr[1] = (uint8_t)(w >> 16); ihdr[2] = (uint8_t)(w >> 8); ihdr[3] = (uint8_t)w;
    ihdr[4] = (uint8_t)(h >> 24); ihdr[5] = (uint8_t)(h >> 16); ihdr[6] = (uint8_t)(h >> 8); ihdr[7] = (uint8_t)h;
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    png_chunk(f, "IHDR", ihdr, 13);
    png_chunk(f, "IDAT", bw.buf, bw.len);
    png_chunk(f, "IEND", NULL, 0);
    free(bw.buf);
    return fclose(f) == 0;
}

/* ================================================================ ALIGN
 * Estimates the integer translation between two frames.
 *
 *   1. Both frames are box-filtered into a pyramid (coarsest level
 *      <= 256 px).
 *   2. At the coarsest level, the normalised cross-correlation (NCC) for
 *      EVERY possible shift is computed with one FFT correlation plus
 *      integral images (so each shift is normalised by its own overlap).
 *      The best few peaks are kept as hypotheses (repeating textures such
 *      as roof tiles create false peaks; later stages sort them out).
 *   3. Each hypothesis is refined level by level (+-2 px search per level)
 *      down to full resolution; the hypothesis with the best full-
 *      resolution NCC wins.
 */
typedef struct { int w, h; uint8_t *p; } Gray;
typedef struct { Image im; const char *name; int nlev; Gray lev[8]; } Frame;

static void frame_pyramid(Frame *f)
{
    int x, y;
    Gray *g = &f->lev[0];
    g->w = f->im.w; g->h = f->im.h;
    g->p = (uint8_t *)xmalloc((size_t)g->w * g->h);
    for (y = 0; y < g->h; y++)
        for (x = 0; x < g->w; x++) {
            const uint8_t *s = f->im.rgb + ((size_t)y * g->w + x) * 3;
            g->p[(size_t)y * g->w + x] = (uint8_t)((77 * s[0] + 150 * s[1] + 29 * s[2] + 128) >> 8);
        }
    f->nlev = 1;
    while (f->nlev < 8) {
        const Gray *s = &f->lev[f->nlev - 1];
        Gray *d = &f->lev[f->nlev];
        if (!(s->w > 256 || s->h > 256) || s->w < 64 || s->h < 64) break;
        d->w = s->w / 2; d->h = s->h / 2;
        d->p = (uint8_t *)xmalloc((size_t)d->w * d->h);
        for (y = 0; y < d->h; y++)
            for (x = 0; x < d->w; x++) {
                const uint8_t *r = s->p + (size_t)(2 * y) * s->w + 2 * x;
                d->p[(size_t)y * d->w + x] = (uint8_t)((r[0] + r[1] + r[s->w] + r[s->w + 1] + 2) >> 2);
            }
        f->nlev++;
    }
}

/* ---- FFT (radix-2, double) ---- */
typedef struct { double r, i; } Cpx;

static int pow2_ge(int n) { int p = 1; while (p < n) p <<= 1; return p; }

static void fft1(Cpx *a, int n, const Cpx *tw, int inv)
{
    int i, j, len, k;
    for (i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { Cpx t = a[i]; a[i] = a[j]; a[j] = t; }
    }
    for (len = 2; len <= n; len <<= 1) {
        int half = len >> 1, step = n / len;
        for (i = 0; i < n; i += len)
            for (k = 0; k < half; k++) {
                Cpx w = tw[k * step], u = a[i + k], v = a[i + k + half], t;
                if (inv) w.i = -w.i;
                t.r = v.r * w.r - v.i * w.i;
                t.i = v.r * w.i + v.i * w.r;
                a[i + k].r = u.r + t.r;         a[i + k].i = u.i + t.i;
                a[i + k + half].r = u.r - t.r;  a[i + k + half].i = u.i - t.i;
            }
    }
}
static Cpx *make_tw(int n)
{
    int k;
    Cpx *tw = (Cpx *)xmalloc(sizeof(Cpx) * (size_t)(n / 2 + 1));
    for (k = 0; k < n / 2; k++) {
        tw[k].r = cos(2.0 * 3.14159265358979323846 * k / n);
        tw[k].i = -sin(2.0 * 3.14159265358979323846 * k / n);
    }
    return tw;
}
static void fft2(Cpx *a, int W, int H, int inv)
{
    Cpx *twW = make_tw(W), *twH = make_tw(H), *col = (Cpx *)xmalloc(sizeof(Cpx) * (size_t)H);
    int x, y;
    for (y = 0; y < H; y++) fft1(a + (size_t)y * W, W, twW, inv);
    for (x = 0; x < W; x++) {
        for (y = 0; y < H; y++) col[y] = a[(size_t)y * W + x];
        fft1(col, H, twH, inv);
        for (y = 0; y < H; y++) a[(size_t)y * W + x] = col[y];
    }
    free(twW); free(twH); free(col);
}

/* ---- coarse search: NCC of every shift via FFT ---- */
typedef struct { double score; int dx, dy; } Peak;

/* shift (dx,dy): B's origin sits at (dx,dy) in A's coordinates */
static int coarse_peaks(const Gray *A, const Gray *B, double minfrac, Peak *out, int maxpeaks)
{
    int wA = A->w, hA = A->h, wB = B->w, hB = B->h;
    int W = pow2_ge(wA + wB), H = pow2_ge(hA + hB), x, y, dx, dy, np = 0, k;
    int MW = wA + wB - 1, MH = hA + hB - 1;
    Cpx *FA = (Cpx *)xcalloc((size_t)W * H, sizeof(Cpx)), *FB = (Cpx *)xcalloc((size_t)W * H, sizeof(Cpx));
    double *IA = (double *)xcalloc((size_t)(wA + 1) * (hA + 1), sizeof(double)), *IA2 = (double *)xcalloc((size_t)(wA + 1) * (hA + 1), sizeof(double));
    double *IB = (double *)xcalloc((size_t)(wB + 1) * (hB + 1), sizeof(double)), *IB2 = (double *)xcalloc((size_t)(wB + 1) * (hB + 1), sizeof(double));
    float *map = (float *)xmalloc(sizeof(float) * (size_t)MW * MH);
    double mA = 0, mB = 0, minN, scale;

    for (k = 0; k < wA * hA; k++) mA += A->p[k];
    for (k = 0; k < wB * hB; k++) mB += B->p[k];
    mA /= (double)wA * hA; mB /= (double)wB * hB;       /* NCC is offset-invariant; centring helps precision */
    for (y = 0; y < hA; y++) {
        double rs = 0, rs2 = 0;
        for (x = 0; x < wA; x++) {
            double v = A->p[(size_t)y * wA + x] - mA;
            FA[(size_t)y * W + x].r = v;
            rs += v; rs2 += v * v;
            IA[(size_t)(y + 1) * (wA + 1) + x + 1] = IA[(size_t)y * (wA + 1) + x + 1] + rs;
            IA2[(size_t)(y + 1) * (wA + 1) + x + 1] = IA2[(size_t)y * (wA + 1) + x + 1] + rs2;
        }
    }
    for (y = 0; y < hB; y++) {
        double rs = 0, rs2 = 0;
        for (x = 0; x < wB; x++) {
            double v = B->p[(size_t)y * wB + x] - mB;
            FB[(size_t)y * W + x].r = v;
            rs += v; rs2 += v * v;
            IB[(size_t)(y + 1) * (wB + 1) + x + 1] = IB[(size_t)y * (wB + 1) + x + 1] + rs;
            IB2[(size_t)(y + 1) * (wB + 1) + x + 1] = IB2[(size_t)y * (wB + 1) + x + 1] + rs2;
        }
    }
    fft2(FA, W, H, 0);
    fft2(FB, W, H, 0);
    for (k = 0; k < W * H; k++) {                        /* FA * conj(FB) */
        double r = FA[k].r * FB[k].r + FA[k].i * FB[k].i;
        double i = FA[k].i * FB[k].r - FA[k].r * FB[k].i;
        FA[k].r = r; FA[k].i = i;
    }
    fft2(FA, W, H, 1);
    scale = 1.0 / ((double)W * H);
    minN = minfrac * (double)((long)wA * hA < (long)wB * hB ? (long)wA * hA : (long)wB * hB);

    for (dy = -(hB - 1); dy <= hA - 1; dy++) {
        int y0 = dy > 0 ? dy : 0, y1 = hA < hB + dy ? hA : hB + dy, ny = y1 - y0;
        for (dx = -(wB - 1); dx <= wA - 1; dx++) {
            int x0 = dx > 0 ? dx : 0, x1 = wA < wB + dx ? wA : wB + dx, nx = x1 - x0;
            float *m = &map[(size_t)(dy + hB - 1) * MW + (dx + wB - 1)];
            double n = (double)nx * ny, sA, sA2, sB, sB2, c, num, vA, vB;
            int bx0, bx1, by0, by1;
            if (nx <= 0 || ny <= 0 || n < minN) { *m = -2.f; continue; }
            sA  = IA [(size_t)y1 * (wA + 1) + x1] - IA [(size_t)y0 * (wA + 1) + x1] - IA [(size_t)y1 * (wA + 1) + x0] + IA [(size_t)y0 * (wA + 1) + x0];
            sA2 = IA2[(size_t)y1 * (wA + 1) + x1] - IA2[(size_t)y0 * (wA + 1) + x1] - IA2[(size_t)y1 * (wA + 1) + x0] + IA2[(size_t)y0 * (wA + 1) + x0];
            bx0 = x0 - dx; bx1 = x1 - dx; by0 = y0 - dy; by1 = y1 - dy;
            sB  = IB [(size_t)by1 * (wB + 1) + bx1] - IB [(size_t)by0 * (wB + 1) + bx1] - IB [(size_t)by1 * (wB + 1) + bx0] + IB [(size_t)by0 * (wB + 1) + bx0];
            sB2 = IB2[(size_t)by1 * (wB + 1) + bx1] - IB2[(size_t)by0 * (wB + 1) + bx1] - IB2[(size_t)by1 * (wB + 1) + bx0] + IB2[(size_t)by0 * (wB + 1) + bx0];
            c = FA[(size_t)((dy + H) % H) * W + ((dx + W) % W)].r * scale;
            num = c - sA * sB / n;
            vA = sA2 - sA * sA / n; vB = sB2 - sB * sB / n;
            if (vA < 1e-6 * n || vB < 1e-6 * n) { *m = -2.f; continue; }   /* flat: meaningless */
            *m = (float)(num / sqrt(vA * vB));
        }
    }
    for (k = 0; k < maxpeaks; k++) {                      /* top peaks, with exclusion zone */
        size_t best = 0, i;
        float bv = -2.f;
        int px, py, ex, ey;
        for (i = 0; i < (size_t)MW * MH; i++) if (map[i] > bv) { bv = map[i]; best = i; }
        if (bv < -1.f) break;
        px = (int)(best % MW); py = (int)(best / MW);
        out[np].score = bv; out[np].dx = px - (wB - 1); out[np].dy = py - (hB - 1);
        np++;
        for (ey = py - 2; ey <= py + 2; ey++)
            for (ex = px - 2; ex <= px + 2; ex++)
                if (ex >= 0 && ex < MW && ey >= 0 && ey < MH) map[(size_t)ey * MW + ex] = -2.f;
    }
    free(FA); free(FB); free(IA); free(IA2); free(IB); free(IB2); free(map);
    return np;
}

/* ---- direct NCC at a given shift (used for refinement / final score) ---- */
static double ncc_direct(const Gray *A, const Gray *B, int dx, int dy, int step, long *npix)
{
    int x0 = dx > 0 ? dx : 0, x1 = A->w < B->w + dx ? A->w : B->w + dx;
    int y0 = dy > 0 ? dy : 0, y1 = A->h < B->h + dy ? A->h : B->h + dy, x, y;
    long long sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0, n = 0;
    double num, va, vb;
    if (x1 - x0 < 8 || y1 - y0 < 8) { if (npix) *npix = 0; return -2.0; }
    for (y = y0; y < y1; y += step) {
        const uint8_t *a = A->p + (size_t)y * A->w, *b = B->p + (size_t)(y - dy) * B->w - dx;
        for (x = x0; x < x1; x += step) {
            int u = a[x], v = b[x];
            sa += u; sb += v; saa += u * u; sbb += v * v; sab += u * v; n++;
        }
    }
    if (npix) *npix = (long)((long long)(x1 - x0) * (y1 - y0));
    num = (double)sab - (double)sa * (double)sb / (double)n;
    va = (double)saa - (double)sa * (double)sa / (double)n;
    vb = (double)sbb - (double)sb * (double)sb / (double)n;
    if (va < 1e-6 * (double)n || vb < 1e-6 * (double)n) return -2.0;
    return num / sqrt(va * vb);
}

typedef struct { int i, j, dx, dy; double ncc; long n; } Edge;

/* Returns 1 and fills *e if a candidate shift was refined; *best_seen is
 * the best correlation seen at any stage (for diagnostics). */
static int align_pair(const Frame *A, const Frame *B, double coarse_thr, double *best_seen, Edge *e)
{
    int K = (A->nlev < B->nlev ? A->nlev : B->nlev) - 1, p, np, L, ddx, ddy;
    Peak pk[4];
    np = coarse_peaks(&A->lev[K], &B->lev[K], 0.10, pk, 4);
    *best_seen = np ? pk[0].score : -2.0;
    e->ncc = -2.0;
    for (p = 0; p < np; p++) {
        int x, y;
        long n = 0;
        double v;
        if (pk[p].score < coarse_thr || pk[p].score < 0.85 * pk[0].score) continue;
        x = pk[p].dx; y = pk[p].dy;
        for (L = K - 1; L >= 0; L--) {
            double bv = -3.0;
            int bx = 2 * x, by = 2 * y;
            x *= 2; y *= 2;
            for (ddy = -2; ddy <= 2; ddy++)
                for (ddx = -2; ddx <= 2; ddx++) {
                    double s = ncc_direct(&A->lev[L], &B->lev[L], x + ddx, y + ddy, L == 0 ? 2 : 1, NULL);
                    if (s > bv) { bv = s; bx = x + ddx; by = y + ddy; }
                }
            x = bx; y = by;
        }
        v = ncc_direct(&A->lev[0], &B->lev[0], x, y, 1, &n);
        if (v > e->ncc) { e->ncc = v; e->dx = x; e->dy = y; e->n = n; }
    }
    if (e->ncc > *best_seen) *best_seen = e->ncc;
    return e->ncc > -2.0;
}

/* ================================================================ PLACEMENT */
static int cmp_edge_desc(const void *a, const void *b)
{
    double x = ((const Edge *)a)->ncc, y = ((const Edge *)b)->ncc;
    return x < y ? 1 : x > y ? -1 : 0;
}
static int uf_find(int *p, int x) { while (p[x] != x) { p[x] = p[p[x]]; x = p[x]; } return x; }

/* Places the largest connected set of frames.  Fills inmain[], order[]
 * (breadth-first from the first frame, so every frame overlaps an earlier
 * one), px[]/py[] (integer top-left positions, minimum 0).  Returns the
 * number of placed frames. */
static int place_frames(int n, const Edge *edges, int ne, double min_ncc, int *inmain, int *order, int *px, int *py)
{
    Edge *g = (Edge *)xmalloc(sizeof(Edge) * (size_t)(ne ? ne : 1));
    char *tree;
    int *uf = (int *)xmalloc(sizeof(int) * (size_t)n), *csz = (int *)xcalloc((size_t)n, sizeof(int));
    int *vis = (int *)xcalloc((size_t)n, sizeof(int));
    double *fx = (double *)xcalloc((size_t)n, sizeof(double)), *fy = (double *)xcalloc((size_t)n, sizeof(double));
    int ng = 0, k, i, mainroot = -1, best = 0, root = -1, head = 0, tail = 0, iter, cnt = 0, minx = 0, miny = 0;

    for (k = 0; k < ne; k++) if (edges[k].ncc >= min_ncc) g[ng++] = edges[k];
    qsort(g, (size_t)ng, sizeof(Edge), cmp_edge_desc);
    tree = (char *)xcalloc((size_t)(ng ? ng : 1), 1);
    for (i = 0; i < n; i++) uf[i] = i;
    for (k = 0; k < ng; k++) {
        int a = uf_find(uf, g[k].i), b = uf_find(uf, g[k].j);
        if (a != b) { uf[a] = b; tree[k] = 1; }
    }
    for (i = 0; i < n; i++) csz[uf_find(uf, i)]++;
    for (i = 0; i < n; i++) { int r = uf_find(uf, i); if (csz[r] > best) { best = csz[r]; mainroot = r; } }
    for (i = 0; i < n; i++) inmain[i] = (uf_find(uf, i) == mainroot);
    for (i = 0; i < n; i++) if (inmain[i]) { root = i; break; }
    if (root < 0) { free(g); free(tree); free(uf); free(csz); free(vis); free(fx); free(fy); return 0; }

    order[tail++] = root; vis[root] = 1;               /* BFS over the spanning tree */
    while (head < tail) {
        int u = order[head++];
        for (k = 0; k < ng; k++) {
            if (!tree[k]) continue;
            if (g[k].i == u && !vis[g[k].j]) { fx[g[k].j] = fx[u] + g[k].dx; fy[g[k].j] = fy[u] + g[k].dy; vis[g[k].j] = 1; order[tail++] = g[k].j; }
            else if (g[k].j == u && !vis[g[k].i]) { fx[g[k].i] = fx[u] - g[k].dx; fy[g[k].i] = fy[u] - g[k].dy; vis[g[k].i] = 1; order[tail++] = g[k].i; }
        }
    }
    /* Gauss-Seidel least squares over ALL good edges: spreads the sub-pixel
     * disagreements of loops instead of letting them accumulate. */
    for (iter = 0; iter < 3000; iter++) {
        double maxchg = 0;
        for (i = 0; i < n; i++) {
            double sx = 0, sy = 0, sw = 0, nx, ny;
            if (!inmain[i] || i == root) continue;
            for (k = 0; k < ng; k++) {
                double w = (double)g[k].n * pow(g[k].ncc > 0 ? g[k].ncc : 0, 4);
                if (g[k].j == i && inmain[g[k].i]) { sx += w * (fx[g[k].i] + g[k].dx); sy += w * (fy[g[k].i] + g[k].dy); sw += w; }
                else if (g[k].i == i && inmain[g[k].j]) { sx += w * (fx[g[k].j] - g[k].dx); sy += w * (fy[g[k].j] - g[k].dy); sw += w; }
            }
            if (sw <= 0) continue;
            nx = sx / sw; ny = sy / sw;
            if (fabs(nx - fx[i]) > maxchg) maxchg = fabs(nx - fx[i]);
            if (fabs(ny - fy[i]) > maxchg) maxchg = fabs(ny - fy[i]);
            fx[i] = nx; fy[i] = ny;
        }
        if (maxchg < 1e-4) break;
    }
    for (i = 0; i < n; i++) {
        px[i] = (int)floor(fx[i] + 0.5); py[i] = (int)floor(fy[i] + 0.5);
        if (inmain[i]) { if (cnt == 0 || px[i] < minx) minx = px[i]; if (cnt == 0 || py[i] < miny) miny = py[i]; cnt++; }
    }
    for (i = 0; i < n; i++) if (inmain[i]) { px[i] -= minx; py[i] -= miny; }
    free(g); free(tree); free(uf); free(csz); free(vis); free(fx); free(fy);
    return cnt;
}

/* ================================================================ MAX-FLOW (Dinic)
 * Used to find the minimum-error seam between the existing canvas and a
 * new frame (a minimum s-t cut on a grid graph).
 */
typedef struct { int to, next; long long cap; } FlowArc;
typedef struct { int n, m, mcap; int *head, *level, *cur, *stk, *q; FlowArc *arcs; } Flow;

static void fl_init(Flow *g, int n, int mcap)
{
    int i;
    g->n = n; g->m = 0; g->mcap = mcap;
    g->head = (int *)xmalloc(sizeof(int) * (size_t)n);
    for (i = 0; i < n; i++) g->head[i] = -1;
    g->arcs = (FlowArc *)xmalloc(sizeof(FlowArc) * (size_t)mcap);
    g->level = (int *)xmalloc(sizeof(int) * (size_t)n);
    g->cur = (int *)xmalloc(sizeof(int) * (size_t)n);
    g->stk = (int *)xmalloc(sizeof(int) * (size_t)(n + 1));
    g->q = (int *)xmalloc(sizeof(int) * (size_t)n);
}
static void fl_free(Flow *g) { free(g->head); free(g->arcs); free(g->level); free(g->cur); free(g->stk); free(g->q); }
static void fl_edge(Flow *g, int u, int v, long long c1, long long c2)
{
    if (g->m + 2 > g->mcap) { g->mcap *= 2; g->arcs = (FlowArc *)xrealloc(g->arcs, sizeof(FlowArc) * (size_t)g->mcap); }
    g->arcs[g->m].to = v; g->arcs[g->m].cap = c1; g->arcs[g->m].next = g->head[u]; g->head[u] = g->m++;
    g->arcs[g->m].to = u; g->arcs[g->m].cap = c2; g->arcs[g->m].next = g->head[v]; g->head[v] = g->m++;
}
static int fl_bfs(Flow *g, int s, int t)
{
    int qh = 0, qt = 0, i;
    for (i = 0; i < g->n; i++) g->level[i] = -1;
    g->level[s] = 0; g->q[qt++] = s;
    while (qh < qt) {
        int u = g->q[qh++], a;
        for (a = g->head[u]; a != -1; a = g->arcs[a].next)
            if (g->arcs[a].cap > 0 && g->level[g->arcs[a].to] < 0) { g->level[g->arcs[a].to] = g->level[u] + 1; g->q[qt++] = g->arcs[a].to; }
    }
    return g->level[t] >= 0;
}
static long long fl_maxflow(Flow *g, int s, int t)
{
    long long total = 0;
    while (fl_bfs(g, s, t)) {
        int top = 0, u = s, i;
        for (i = 0; i < g->n; i++) g->cur[i] = g->head[i];
        for (;;) {
            if (u == t) {
                long long f = -1;
                for (i = 0; i < top; i++) if (f < 0 || g->arcs[g->stk[i]].cap < f) f = g->arcs[g->stk[i]].cap;
                for (i = 0; i < top; i++) { g->arcs[g->stk[i]].cap -= f; g->arcs[g->stk[i] ^ 1].cap += f; }
                total += f; top = 0; u = s;
                continue;
            }
            {
                int found = 0;
                for (; g->cur[u] != -1; g->cur[u] = g->arcs[g->cur[u]].next) {
                    int a = g->cur[u];
                    if (g->arcs[a].cap > 0 && g->level[g->arcs[a].to] == g->level[u] + 1) {
                        g->stk[top++] = a; u = g->arcs[a].to; found = 1; break;
                    }
                }
                if (!found) {
                    int a;
                    if (u == s) break;
                    g->level[u] = -1;                 /* dead end */
                    a = g->stk[--top];
                    u = g->arcs[a ^ 1].to;
                    g->cur[u] = g->arcs[a].next;
                }
            }
        }
    }
    return total;
}

/* ================================================================ COMPOSITING */
typedef struct { int w, h; uint8_t *rgb, *valid; } Canvas;

#define SEAM_BS 4          /* seam is solved on SEAM_BS x SEAM_BS pixel blocks */
#define SEAM_EPS 16        /* cost of a seam step through identical pixels (prefers short seams) */
#define SEAM_BIG (1LL << 40)

/* Paints frame `im` (top-left at ox,oy) onto the canvas.  Pixels the canvas
 * does not have yet always come from the frame.  In the overlap, a minimum-
 * cost cut decides which source each region uses, so the boundary runs
 * through places where both agree and avoids moving characters/edges. */
static void composite(Canvas *c, const Image *im, int ox, int oy)
{
    int w = im->w, h = im->h, bs = SEAM_BS;
    int bw = (w + bs - 1) / bs, bh = (h + bs - 1) / bs, nb = bw * bh, nm = 0, bx, by, x, y, b;
    uint8_t *cls = (uint8_t *)xcalloc((size_t)nb, 1);
    float *cost = (float *)xcalloc((size_t)nb, sizeof(float));
    int *nid = (int *)xmalloc(sizeof(int) * (size_t)nb);
    uint8_t *lab = NULL;
    Flow g;
    int S, T;

    for (by = 0; by < bh; by++)
        for (bx = 0; bx < bw; bx++) {
            long cnt = 0, sum = 0;
            int ye = (by + 1) * bs < h ? (by + 1) * bs : h, xe = (bx + 1) * bs < w ? (bx + 1) * bs : w;
            for (y = by * bs; y < ye; y++)
                for (x = bx * bs; x < xe; x++) {
                    size_t ci = (size_t)(oy + y) * c->w + (ox + x);
                    if (c->valid[ci]) {
                        const uint8_t *a = c->rgb + ci * 3, *n = im->rgb + ((size_t)y * w + x) * 3;
                        sum += abs(a[0] - n[0]) + abs(a[1] - n[1]) + abs(a[2] - n[2]);
                        cnt++;
                    }
                }
            b = by * bw + bx;
            cls[b] = cnt > 0;
            cost[b] = cnt ? (float)sum / (float)cnt : 0.f;
        }
    for (b = 0; b < nb; b++) nid[b] = cls[b] ? nm++ : -1;

    if (nm > 0) {
        S = nm; T = nm + 1;
        fl_init(&g, nm + 2, 8 * nm + 16);
        for (by = 0; by < bh; by++)
            for (bx = 0; bx < bw; bx++) {
                int u, hasS = 0, hasT = 0, ys, ye, xs, xe;
                b = by * bw + bx;
                if (!cls[b]) continue;
                u = nid[b];
                if (bx + 1 < bw && cls[b + 1]) { long long cp = SEAM_EPS + (long long)(2.f * (cost[b] + cost[b + 1])); fl_edge(&g, u, nid[b + 1], cp, cp); }
                if (by + 1 < bh && cls[b + bw]) { long long cp = SEAM_EPS + (long long)(2.f * (cost[b] + cost[b + bw])); fl_edge(&g, u, nid[b + bw], cp, cp); }
                if (bx > 0 && !cls[b - 1]) hasS = 1;
                if (bx + 1 < bw && !cls[b + 1]) hasS = 1;
                if (by > 0 && !cls[b - bw]) hasS = 1;
                if (by + 1 < bh && !cls[b + bw]) hasS = 1;
                ys = by * bs; ye = (by + 1) * bs < h ? (by + 1) * bs : h;
                xs = bx * bs; xe = (bx + 1) * bs < w ? (bx + 1) * bs : w;
                /* canvas pixels just outside the frame must stay as they are */
                if (bx == 0 && ox - 1 >= 0) for (y = ys; y < ye; y++) if (c->valid[(size_t)(oy + y) * c->w + ox - 1]) hasT = 1;
                if (bx == bw - 1 && ox + w < c->w) for (y = ys; y < ye; y++) if (c->valid[(size_t)(oy + y) * c->w + ox + w]) hasT = 1;
                if (by == 0 && oy - 1 >= 0) for (x = xs; x < xe; x++) if (c->valid[(size_t)(oy - 1) * c->w + ox + x]) hasT = 1;
                if (by == bh - 1 && oy + h < c->h) for (x = xs; x < xe; x++) if (c->valid[(size_t)(oy + h) * c->w + ox + x]) hasT = 1;
                if (hasS) fl_edge(&g, S, u, SEAM_BIG, 0);
                if (hasT) fl_edge(&g, u, T, SEAM_BIG, 0);
            }
        fl_maxflow(&g, S, T);                  /* afterwards level[]>=0 marks the source side */
        lab = (uint8_t *)xcalloc((size_t)nm, 1);
        for (b = 0; b < nm; b++) lab[b] = g.level[b] >= 0;
        fl_free(&g);
    }
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            size_t ci = (size_t)(oy + y) * c->w + (ox + x);
            b = (y / bs) * bw + (x / bs);
            if (!c->valid[ci] || (cls[b] && lab[nid[b]])) {
                memcpy(c->rgb + ci * 3, im->rgb + ((size_t)y * w + x) * 3, 3);
                c->valid[ci] = 1;
            }
        }
    free(cls); free(cost); free(nid); free(lab);
}


/* ================================================================ SELF-TEST
 * ./stitch --selftest   builds a synthetic scene with known geometry (hard
 * edges, a repeating "roof tile" pattern that tempts false matches, a blob
 * that changes between frames like animation, sensor noise), cuts it into
 * overlapping frames in shuffled order, adds an unrelated junk frame, and
 * checks that offsets are recovered exactly and the junk frame is rejected.
 * Run it after any change.  Exit status 0 = pass.
 */
static uint32_t st_rng = 12345u;
static int st_rnd(int n) { st_rng = st_rng * 1664525u + 1013904223u; return (int)((st_rng >> 8) % (uint32_t)n); }

static int selftest(void)
{
    enum { SW = 600, SH = 1000, FW = 480, FH = 270, NF = 6 };
    static const int tx[NF] = {0, 40, 120, 60, 0, 0}, ty[NF] = {0, 150, 310, 470, 640, 0};   /* frame 5 = junk */
    static const int idx[NF] = {2, 0, 5, 4, 1, 3};                                          /* presentation order */
    uint8_t *scene = (uint8_t *)xmalloc((size_t)SW * SH * 3);
    Frame fr[NF];
    Edge edges[NF * NF];
    int ne = 0, i, j, k, x, y, ok = 1, inmain[NF], order[NF], px[NF], py[NF], nplaced, minx = 1 << 30, miny = 1 << 30;
    Canvas cv;
    long good = 0, total = 0, holes = 0;

    for (y = 0; y < SH; y++)
        for (x = 0; x < SW; x++) {
            uint8_t *p = scene + ((size_t)y * SW + x) * 3;
            p[0] = (uint8_t)(40 + y * 90 / SH); p[1] = (uint8_t)(60 + x * 60 / SW); p[2] = 110;
        }
    for (k = 0; k < 500; k++) {                         /* hard-edged shapes */
        int rx = st_rnd(SW), ry = st_rnd(SH), rw = 8 + st_rnd(70), rh = 8 + st_rnd(70), circ = st_rnd(2);
        uint8_t c[3];
        c[0] = (uint8_t)st_rnd(256); c[1] = (uint8_t)st_rnd(256); c[2] = (uint8_t)st_rnd(256);
        for (y = ry; y < ry + rh && y < SH; y++)
            for (x = rx; x < rx + rw && x < SW; x++) {
                int ddx = x - rx - rw / 2, ddy = y - ry - rh / 2;
                if (circ && ddx * ddx * 4 + ddy * ddy * 4 > rw * rh) continue;
                memcpy(scene + ((size_t)y * SW + x) * 3, c, 3);
            }
    }
    for (y = 450; y < 650; y++)                         /* periodic texture */
        for (x = 0; x < SW; x++)
            if ((x / 7) % 2 == (y / 5) % 2) { uint8_t *p = scene + ((size_t)y * SW + x) * 3; p[0] = (uint8_t)(p[0] / 2); p[2] = (uint8_t)(p[2] / 2); }

    memset(fr, 0, sizeof fr);
    for (i = 0; i < NF; i++) {
        int f = idx[i];
        Image *im = &fr[i].im;
        im->w = FW; im->h = FH; im->rgb = (uint8_t *)xmalloc((size_t)FW * FH * 3);
        for (y = 0; y < FH; y++)
            for (x = 0; x < FW; x++) {
                uint8_t *o = im->rgb + ((size_t)y * FW + x) * 3;
                if (f == 5) { o[0] = (uint8_t)st_rnd(256); o[1] = (uint8_t)st_rnd(256); o[2] = (uint8_t)st_rnd(256); continue; }
                memcpy(o, scene + ((size_t)(ty[f] + y) * SW + tx[f] + x) * 3, 3);
                for (k = 0; k < 3; k++) { int v = o[k] + st_rnd(5) - 2; o[k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
                {   /* animated blob at a fixed scene position, different colour every frame */
                    int bx = 300 - tx[f], by = 400 - ty[f];
                    if ((x - bx) * (x - bx) + (y - by) * (y - by) < 30 * 30 && bx >= 0 && by >= 0) { o[0] = (uint8_t)(f * 45); o[1] = (uint8_t)(255 - f * 40); o[2] = 20; }
                }
            }
        fr[i].name = "selftest";
        frame_pyramid(&fr[i]);
    }
    for (i = 0; i < NF; i++)
        for (j = i + 1; j < NF; j++) {
            Edge e; double seen;
            if (align_pair(&fr[i], &fr[j], 0.6, &seen, &e)) { e.i = i; e.j = j; edges[ne++] = e; }
        }
    nplaced = place_frames(NF, edges, ne, 0.80, inmain, order, px, py);
    if (nplaced != 5) { fprintf(stderr, "selftest: FAIL - placed %d frames, expected 5\n", nplaced); ok = 0; }
    for (i = 0; i < NF; i++) {
        if (idx[i] == 5 && inmain[i]) { fprintf(stderr, "selftest: FAIL - junk frame was placed\n"); ok = 0; }
        if (!inmain[i]) continue;
        for (j = 0; j < NF; j++)
            if (inmain[j] && (px[i] - px[j] != tx[idx[i]] - tx[idx[j]] || py[i] - py[j] != ty[idx[i]] - ty[idx[j]])) {
                fprintf(stderr, "selftest: FAIL - offset error between frames %d and %d\n", idx[i], idx[j]); ok = 0; i = NF; break;
            }
    }
    if (ok) {
        int cwid = 0, chei = 0;
        for (i = 0; i < NF; i++) if (inmain[i]) {
            if (px[i] + FW > cwid) cwid = px[i] + FW;
            if (py[i] + FH > chei) chei = py[i] + FH;
        }
        cv.w = cwid; cv.h = chei;
        cv.rgb = (uint8_t *)xcalloc((size_t)cwid * chei, 3);
        cv.valid = (uint8_t *)xcalloc((size_t)cwid * chei, 1);
        for (i = 0; i < nplaced; i++) composite(&cv, &fr[order[i]].im, px[order[i]], py[order[i]]);
        for (i = 0; i < NF; i++) if (inmain[i]) {
            int f = idx[i];
            if (tx[f] - px[i] < minx) minx = tx[f] - px[i];
            if (ty[f] - py[i] < miny) miny = ty[f] - py[i];
        }
        for (y = 0; y < chei; y++)
            for (x = 0; x < cwid; x++) {
                int covered = 0;
                const uint8_t *a = cv.rgb + ((size_t)y * cwid + x) * 3, *b = scene + ((size_t)(y + miny) * SW + x + minx) * 3;
                int d, d1, d2;
                for (i = 0; i < NF; i++)
                    if (inmain[i] && x >= px[i] && x < px[i] + FW && y >= py[i] && y < py[i] + FH) covered = 1;
                if (!covered) { if (cv.valid[(size_t)y * cwid + x]) holes++; continue; }
                total++;
                d = abs(a[0] - b[0]); d1 = abs(a[1] - b[1]); d2 = abs(a[2] - b[2]);
                if (!cv.valid[(size_t)y * cwid + x]) holes++;
                else if (d <= 6 && d1 <= 6 && d2 <= 6) good++;
            }
        if (holes) { fprintf(stderr, "selftest: FAIL - %ld pixels painted/unpainted wrongly\n", holes); ok = 0; }
        fprintf(stderr, "selftest: mosaic %dx%d, %.2f%% of pixels match the original scene\n", cwid, chei, 100.0 * (double)good / (double)total);
        if ((double)good / (double)total < 0.985) { fprintf(stderr, "selftest: FAIL - mosaic differs from ground truth\n"); ok = 0; }
        free(cv.rgb); free(cv.valid);
    }
    for (i = 0; i < NF; i++) { free(fr[i].im.rgb); for (k = 0; k < fr[i].nlev; k++) free(fr[i].lev[k].p); }
    free(scene);
    fprintf(stderr, ok ? "selftest: PASS\n" : "selftest: FAILED\n");
    return ok ? 0 : 1;
}


/* UTF-8 <-> UTF-16 converters (used for Windows file names) */
static int utf_selftest(void)
{
    static const char *t[] = {
        "plain.jpg",
        "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E.png",         /* Japanese: 3-byte sequences */
        "\xF0\x9F\x98\x80 smile.jpg",                         /* U+1F600: needs a surrogate pair */
        "caf\xC3\xA9 \xE2\x80\x93 shot.jpg" };                /* 2- and 3-byte sequences */
    unsigned short w[64];
    char back[256];
    size_t i;
    int ok = 1;
    for (i = 0; i < sizeof t / sizeof t[0]; i++) {
        int n = utf8_to_utf16(t[i], w, 64), m = n < 0 ? -1 : utf16_to_utf8(w, back, 256);
        if (n < 0 || m < 0 || strcmp(back, t[i]) != 0) { fprintf(stderr, "selftest: FAIL - UTF round trip of test string %d\n", (int)i); ok = 0; }
    }
    if (utf8_to_utf16(t[2], w, 64) < 2 || w[0] != 0xD83D || w[1] != 0xDE00) { fprintf(stderr, "selftest: FAIL - surrogate pair\n"); ok = 0; }
    if (utf8_to_utf16("\xFF\xC3", w, 64) != 2 || w[0] != 0xFFFD || w[1] != 0xFFFD) { fprintf(stderr, "selftest: FAIL - invalid UTF-8 handling\n"); ok = 0; }
    if (utf8_to_utf16(t[1], w, 3) != -1) { fprintf(stderr, "selftest: FAIL - buffer limit\n"); ok = 0; }
    fprintf(stderr, ok ? "selftest: UTF-8/UTF-16 converters PASS\n" : "selftest: UTF-8/UTF-16 converters FAILED\n");
    return ok;
}

/* ================================================================ MAIN */
static void usage(void)
{
    fprintf(stderr,
        "stitch - stitch panning/tilting screenshots into one image\n\n"
        "usage: stitch [options] -o out.png image1 image2 ...\n\n"
        "  -o FILE        output PNG (default: stitched.png)\n"
        "  -v             verbose: print every pair that is compared\n"
        "  --min-ncc X    minimum correlation (0..1) for two images to count as\n"
        "                 overlapping (default 0.80; lower it if animated areas\n"
        "                 are large, raise it to be stricter)\n"
        "  --machine      also print tab-separated status lines on stdout for GUIs:\n"
        "                 PROGRESS done total / PLACED path x y / SKIPPED path ncc partner /\n"
        "                 FAILED path / OUTPUT path width height\n"
        "  --selftest     run the built-in regression test\n"
        "  -h             this help\n\n"
        "Input: JPEG (baseline), PNG, PPM.  Images that cannot be matched to the\n"
        "main group are reported and left out.\n");
}

static int stitch_main(int argc, char **argv)
{
    const char *outpath = "stitched.png";
    double min_ncc = 0.80;
    int verbose = 0, machine = 0, done = 0, nfiles = 0, i, j, ne = 0, nplaced, cw = 0, chh = 0;
    const char **files = (const char **)xmalloc(sizeof(char *) * (size_t)(argc > 0 ? argc : 1));
    Frame *fr;
    int n = 0;
    Edge *edges;
    double *bestncc;
    int *bestwith, *inmain, *order, *px, *py;
    Canvas cv;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) outpath = argv[++i];
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--machine")) machine = 1;
        else if (!strcmp(argv[i], "--min-ncc") && i + 1 < argc) min_ncc = atof(argv[++i]);
        else if (!strcmp(argv[i], "--selftest")) { int r1 = utf_selftest() ? 0 : 1; return selftest() | r1; }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
        else if (argv[i][0] == '-' && argv[i][1]) { fprintf(stderr, "stitch: unknown option %s\n", argv[i]); usage(); return 2; }
        else files[nfiles++] = argv[i];
    }
    if (nfiles < 1) { usage(); return 2; }

    fr = (Frame *)xcalloc((size_t)nfiles, sizeof(Frame));
    for (i = 0; i < nfiles; i++) {
        if (!load_image(files[i], &fr[n].im)) {
            if (machine) { printf("FAILED\t%s\n", files[i]); fflush(stdout); }
            continue;
        }
        fr[n].name = files[i];
        frame_pyramid(&fr[n]);
        n++;
    }
    if (n < 1) die("no usable input images");
    fprintf(stderr, "loaded %d image(s)\n", n);

    edges = (Edge *)xmalloc(sizeof(Edge) * (size_t)(n * (n - 1) / 2 + 1));
    bestncc = (double *)xmalloc(sizeof(double) * (size_t)n);
    bestwith = (int *)xmalloc(sizeof(int) * (size_t)n);
    for (i = 0; i < n; i++) { bestncc[i] = -2.0; bestwith[i] = -1; }
    for (i = 0; i < n; i++)
        for (j = i + 1; j < n; j++) {
            Edge e;
            double seen;
            int ok = align_pair(&fr[i], &fr[j], min_ncc - 0.2, &seen, &e);
            if (seen > bestncc[i]) { bestncc[i] = seen; bestwith[i] = j; }
            if (seen > bestncc[j]) { bestncc[j] = seen; bestwith[j] = i; }
            if (ok) { e.i = i; e.j = j; edges[ne++] = e; }
            if (machine) { printf("PROGRESS\t%d\t%d\n", ++done, n * (n - 1) / 2); fflush(stdout); }
            if (verbose) {
                if (ok) fprintf(stderr, "  %s <-> %s: shift (%d,%d) ncc %.4f\n", fr[i].name, fr[j].name, e.dx, e.dy, e.ncc);
                else fprintf(stderr, "  %s <-> %s: no match (best %.2f)\n", fr[i].name, fr[j].name, seen);
            }
        }

    inmain = (int *)xcalloc((size_t)n, sizeof(int));
    order = (int *)xcalloc((size_t)n, sizeof(int));
    px = (int *)xcalloc((size_t)n, sizeof(int));
    py = (int *)xcalloc((size_t)n, sizeof(int));
    nplaced = place_frames(n, edges, ne, min_ncc, inmain, order, px, py);
    if (nplaced < 1) die("could not place any image");

    for (i = 0; i < n; i++) {
        if (inmain[i]) {
            if (px[i] + fr[i].im.w > cw) cw = px[i] + fr[i].im.w;
            if (py[i] + fr[i].im.h > chh) chh = py[i] + fr[i].im.h;
        }
    }
    fprintf(stderr, "\nplacement (top-left of each image in the output):\n");
    for (i = 0; i < n; i++)
        if (inmain[i]) {
            fprintf(stderr, "  %-40s x=%-6d y=%-6d\n", fr[i].name, px[i], py[i]);
            if (machine) printf("PLACED\t%s\t%d\t%d\n", fr[i].name, px[i], py[i]);
        }
    for (i = 0; i < n; i++)
        if (!inmain[i])
            fprintf(stderr, "  SKIPPED %s: no confident overlap with the others (best match %.2f with %s)\n",
                    fr[i].name, bestncc[i], bestwith[i] >= 0 ? fr[bestwith[i]].name : "-");
    if (machine)
        for (i = 0; i < n; i++)
            if (!inmain[i]) printf("SKIPPED\t%s\t%.4f\t%s\n", fr[i].name, bestncc[i], bestwith[i] >= 0 ? fr[bestwith[i]].name : "");
    if (machine) fflush(stdout);
    if (nplaced == 1 && n > 1) fprintf(stderr, "warning: only one image could be placed; try --min-ncc 0.6\n");

    if ((double)cw * chh > 4e8) die("output would be %dx%d pixels - too large", cw, chh);
    cv.w = cw; cv.h = chh;
    cv.rgb = (uint8_t *)xcalloc((size_t)cw * chh, 3);
    cv.valid = (uint8_t *)xcalloc((size_t)cw * chh, 1);
    for (i = 0; i < nplaced; i++) composite(&cv, &fr[order[i]].im, px[order[i]], py[order[i]]);

    if (!write_png(outpath, cv.rgb, cw, chh)) die("cannot write %s", outpath);
    fprintf(stderr, "\nwrote %s (%dx%d) from %d of %d image(s)\n", outpath, cw, chh, nplaced, n);
    if (machine) { printf("OUTPUT\t%s\t%d\t%d\n", outpath, cw, chh); fflush(stdout); }
    return 0;
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    int wc = 0;
    char **wv = utf8_args(&wc);                 /* real UTF-8 file names */
    if (wv) { argc = wc; argv = wv; }
    _setmode(_fileno(stdout), _O_BINARY);       /* no CR/LF rewriting of --machine lines */
    saved_codepage = GetConsoleOutputCP();      /* 0 when output is a pipe (e.g. started by the GUI) */
    if (saved_codepage) { SetConsoleOutputCP(65001); atexit(restore_codepage); }
#endif
    return stitch_main(argc, argv);
}
