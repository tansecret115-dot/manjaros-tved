/* tved - a tiny text-driven video editor that renders with ffmpeg.
 *
 * A project is a plain text file: one setting or one clip per line, so every
 * value is visible and a bug is one line to find. See `tved help` for the format.
 *
 *   tved new      project.tved                 write a commented example project
 *   tved check    project.tved                 validate; list every clip with its numbers
 *   tved timeline project.tved [WIDTH]         draw the tracks as text
 *   tved frame    project.tved TIME out.png    render one frame (fast preview)
 *   tved render   project.tved -o out.mp4 [options]
 *   tved exportsh project.tved -o project.sh   write a standalone ffmpeg script
 *   tved edit     project.tved                VEGAS-style terminal timeline editor
 *
 * Video effects use the same maths as VegPlayer's VEGAS-fitted shaders: colour effects are
 * folded into cached 3D LUTs, warps into precomputed remap maps, and the rest become ffmpeg
 * filters.  See `tved help` for the effect names and their parameters.
 *
 * Build:  cc -O2 -o tved tved.c -lm        (Termux: pkg install clang ffmpeg)
 */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <signal.h>
#include <locale.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <fcntl.h>
#include <poll.h>
#include <glob.h>
#include <dirent.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>
#include <stdint.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ------------------------------------------------------------------ utils */

typedef struct { char *s; size_t n, cap; } Str;

static void sa(Str *b, const char *fmt, ...)
{
    for (;;) {
        size_t room = b->cap - b->n;
        va_list ap;
        va_start(ap, fmt);
        int k = vsnprintf(b->s ? b->s + b->n : NULL, b->s ? room : 0, fmt, ap);
        va_end(ap);
        if (k < 0) { fprintf(stderr, "tved: formatting error\n"); exit(2); }
        if (b->s && (size_t)k < room) { b->n += (size_t)k; return; }
        size_t nc = b->cap ? b->cap * 2 : 1024;
        while (nc < b->n + (size_t)k + 1) nc *= 2;
        b->s = realloc(b->s, nc);
        if (!b->s) { fprintf(stderr, "tved: out of memory\n"); exit(2); }
        if (b->cap == 0) b->s[0] = 0;
        b->cap = nc;
    }
}

static void sfree(Str *b) { free(b->s); b->s = NULL; b->n = b->cap = 0; }

static void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n);
    if (!p) { fprintf(stderr, "tved: out of memory\n"); exit(2); }
    return p;
}

/* Quote for /bin/sh: 'it'\''s' */
static void shq(Str *b, const char *s)
{
    sa(b, "'");
    for (; *s; s++) {
        if (*s == '\'') sa(b, "'\\''");
        else sa(b, "%c", *s);
    }
    sa(b, "'");
}

/* Escape a value for use as a filter option inside a filtergraph (two levels). */
static void fesc(Str *b, const char *s)
{
    Str one = {0};
    for (const char *p = s; *p; p++) {
        if (*p == '\\' || *p == '\'' || *p == ':') sa(&one, "\\");
        sa(&one, "%c", *p);
    }
    for (const char *p = one.s ? one.s : ""; *p; p++) {
        if (strchr("\\'[],;", *p)) sa(b, "\\");
        sa(b, "%c", *p);
    }
    sfree(&one);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int ends_with_ci(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    if (b > a) return 0;
    for (size_t i = 0; i < b; i++)
        if (tolower((unsigned char)s[a - b + i]) != tolower((unsigned char)suf[i])) return 0;
    return 1;
}

static int is_vegas_project(const char *p)
{
    return ends_with_ci(p, ".veg") || ends_with_ci(p, ".vf");
}

static int is_image(const char *p)
{
    return ends_with_ci(p, ".png") || ends_with_ci(p, ".jpg") || ends_with_ci(p, ".jpeg") ||
           ends_with_ci(p, ".bmp") || ends_with_ci(p, ".webp");
}

static int is_music_path(const char *p)
{
    return ends_with_ci(p, ".mp3") || ends_with_ci(p, ".wav") || ends_with_ci(p, ".m4a") ||
           ends_with_ci(p, ".aac") || ends_with_ci(p, ".flac") || ends_with_ci(p, ".ogg") ||
           ends_with_ci(p, ".wma") || ends_with_ci(p, ".opus");
}

static void abs_path(const char *in, char *out, size_t n);

/* "12.5", "12.5s", "1:02.5", "1:00:02" -> seconds */
static int parse_time(const char *s, double *out)
{
    double parts[3];
    int n = 0;
    const char *p = s;
    while (*p) {
        char *end;
        errno = 0;
        double v = strtod(p, &end);
        if (end == p || errno || n >= 3) return 0;
        parts[n++] = v;
        p = end;
        if (*p == ':') { p++; continue; }
        if (*p == 's' && p[1] == 0) { p++; break; }
        if (*p) return 0;
    }
    if (n == 0) return 0;
    double t = 0;
    for (int i = 0; i < n; i++) t = t * 60 + parts[i];
    if (n > 1) for (int i = 1; i < n; i++) if (parts[i] < 0) return 0;
    *out = t;
    return 1;
}

static int parse_num(const char *s, double *out)
{
    char *end;
    errno = 0;
    double v = strtod(s, &end);
    if (end == s || *end || errno || !isfinite(v)) return 0;
    *out = v;
    return 1;
}

/* true/false words accepted anywhere a numeric fx argument is read */
static int fx_bool_word(const char *s, int *out)
{
    if (!strcasecmp(s, "true") || !strcasecmp(s, "t") || !strcasecmp(s, "yes") ||
        !strcasecmp(s, "y") || !strcmp(s, "+") || !strcasecmp(s, "on")) { *out = 1; return 1; }
    if (!strcasecmp(s, "false") || !strcasecmp(s, "f") || !strcasecmp(s, "no") ||
        !strcasecmp(s, "n") || !strcmp(s, "-") || !strcasecmp(s, "off")) { *out = 0; return 1; }
    return 0;
}

/* ------------------------------------------------------------- the model */

enum { K_VIDEO, K_AUDIO, K_COLOR, K_NOISE, K_TEXT };
static const char *KNAME[] = { "video", "audio", "color", "noise", "text" };

typedef struct {
    char name[128], path[2048];
    int line, used;
    int probed, has_v, has_a;
    int w, h;              /* video size from ffprobe (0 unknown) */
    int loops, loop_line; double loop_max;   /* clips that run past the end (for one warning) */
    double dur;            /* seconds, <0 unknown */
} Media;

/* One video effect. Effects are kept in the order they are written, like Vegas's effect chain:
 * the importer fills this list with the event's effects (then its track's), and `effects()` runs
 * them in that order. Complex effects use the same parameter layout as VegPlayer's VegVfx, so the
 * .veg reader and the renderer agree on every number. */
enum {
    FXE_INVERT, FXE_GRAY, FXE_HSL, FXE_SEPIA, FXE_BRICON, FXE_MATRIX,
    FXE_LAB, FXE_COLORCORR, FXE_GRADIENT, FXE_LINEARBLUR, FXE_RADIALBLUR,
    FXE_GAUSSBLUR, FXE_THRESHOLD, FXE_SECCC, FXE_DEFORM, FXE_SWIRL,
    FXE_WAVE, FXE_RIPPLE, FXE_COOKIE, FXE_SPHERIZE, FXE_PINCH, FXE_TV, FXE_WAVEV,
    FXE_INVLUM, FXE_PUNCH, FXE_TIMECODE, FXE_FILM, FXE_CURVES,
    FXE_NEWSPRINT, FXE_LIGHTRAYS, FXE_BORDER, FXE_BUMPMAP, FXE_LENSFLARE, FXE_GLOW,
    FXE_ECHO, FXE_SHAKE, FXE_VIGNETTE, FXE_CROP,
    FXE_LEVELS, FXE_CHROMAKEY,
    FXE_GHOST, FXE_LINEDRAW, FXE_GLOWPRO, FXE_WIGGLE, FXE_FISHEYE, FXE_DUOCHROME,
    FXE_SHADOW3D,
    /* legacy tved effects, kept so older projects and the short text options still work */
    FXE_SWIRL_DEG, FXE_BULGE, FXE_WAVE_PIX, FXE_SHARPEN, FXE_UNSHARP, FXE_PIXELATE,
    FXE_RADIALPIXELATE, FXE_ADDNOISE, FXE_MINMAX, FXE_LAYERDIM, FXE_LINESYNC, FXE_GRADBG, FXE_COLORPENCIL, FXE_MIRROR, FXE_FLIP, FXE_EDGES, FXE_CONV
};
#define FX_MAXP 512
enum {
    VKF_AMOUNT, VKF_AMOUNT1, VKF_ANGLE, VKF_HUE, VKF_SAT, VKF_LUM,
    VKF_CX, VKF_CY, VKF_BRIGHT, VKF_CONTRAST,
    VKF_P0, VKF_P1, VKF_P2, VKF_P3, VKF_P4
};

typedef struct { int field, n; double t[16], v[16]; } VFxKey;

typedef struct {
    int type;
    double p[FX_MAXP];
    int ip[4];
    float mtx[12];
    int nstops;
    double stop_pos[8], stop_rgb[8][3], stop_a[8];
    int ncurve[4], curve_hok[4];
    float curve_x[4][16], curve_y[4][16];
    float curve_ix[4][16], curve_iy[4][16], curve_ox[4][16], curve_oy[4][16];
    char name[80];
} Fx;

typedef struct {
    int kind, line, track;
    double start, len;
    int media;                       /* video / audio */
    double in, speed, pitch, vol;
    char multipitch[256];             /* comma-separated semitone voices */
    char vstfx[8][128]; int nvstfx;   /* audio VST effect names from a Vegas project */
    char vstpreset[8][64];            /* saved VST preset/program name */
    char vstset[8][1024];             /* saved VST parameter values: i=v;i=v;... */
    char vstchunk[8][4096];           /* saved VST2 chunk (base64) */
    int audio_media_override;         /* preprocessed audio WAV, or -1 */
    int has_rect; double x, y, w, h; /* placement on the canvas (project pixels) */
    double opacity; int flip, reverse; char blend[24];      /* flip: 1 horizontal, 2 vertical, 3 both */
    double hue, sat, bright, contrast; int invert, gray;  /* colour (kept for check/print; effects[] uses fx[]) */
    Fx *fx; int nfx, capfx;                                /* the effect chain, in order */
    double swirl, swirl_r;                                 /* degrees at the centre, radius 0..1 */
    double wave_amp, wave_freq; int has_wave;               /* Wave effect */
    double pinch, pinch_r;                                 /* -1..1 (negative = fisheye), radius */
    double blur, sharpen; int pixelate, mirror, edges;      /* mirror: 1 left 2 right 3 top 4 bottom */
    int has_shadow; double sh_dx, sh_dy, sh_blur, sh_op;   /* drop shadow */
    /* audio effects */
    double vib_f, vib_d, trem_f, trem_d, echo_ms, echo_decay, reverb, bass, treble, lowpass, highpass,
           crush, fadein, fadeout;
    int nvolk, npitchk; double vol_t[16], vol_v[16], pitch_t[16], pitch_v[16];
    int fadein_curve, fadeout_curve;   /* Vegas fade curves (1 linear, 2 fast, -2 slow, 4 smooth, -4 sharp) */
    int chorus, flanger, phaser;
    int has_win, has_win2; double win[5], win2[5], wint;   /* Pan/Crop window: cx cy w h rot(deg) */
    int srcw, srch;                  /* the pixel frame win is measured in (default: the media's size) */
    char color[64];                  /* color / noise base / text color */
    char text[1024]; char font[256]; int text_align, text_valign; double size; int has_tx, has_ty; double tx, ty;
} Clip;

typedef struct {
    int W, H; double fps; int ar;
    char font[2048]; int rubberband; char bg[64]; double length;
    char dir[2048], file[2048];
    Media *m; int nm;
    Clip *c; int nc;
    Fx *gfx; int ngfx;              /* project-wide video output effects, applied after compositing */
    int errors, warnings;
} Project;

static const char *BLENDS[] = { "normal", "addition", "subtract", "multiply", "screen", "overlay",
    "difference", "lighten", "darken", "softlight", "hardlight", "divide", "dodge", "burn",
    "exclusion", NULL };

static void perr(Project *P, int line, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (line) fprintf(stderr, "%s:%d: error: ", P->file, line);
    else fprintf(stderr, "%s: error: ", P->file);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    P->errors++;
}

static void pwarn(Project *P, int line, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (line) fprintf(stderr, "%s:%d: warning: ", P->file, line);
    else fprintf(stderr, "%s: warning: ", P->file);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    P->warnings++;
}

/* ------------------------------------------------------------- the parser */

#define MAXTOK 64

/* Split a line into tokens. "quoted strings" keep spaces (\" \\ \n escapes).
 * A # at the start of the line, or a # followed by a space after whitespace,
 * starts a comment (so #ff0000 is still a colour). */
static int tokenize(char *line, char **tok, int max, int *bad)
{
    int n = 0;
    char *p = line, *w;
    *bad = 0;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (*p == '#' && (n == 0 || p[1] == 0 || isspace((unsigned char)p[1]))) break;
        if (n >= max) { *bad = 1; return n; }
        tok[n++] = w = p;
        char *out = p;
        int inq = 0;
        while (*p && (inq || !isspace((unsigned char)*p))) {
            if (*p == '"') { inq = !inq; p++; continue; }
            if (inq && *p == '\\' && p[1]) {
                p++;
                *out++ = (*p == 'n') ? '\n' : *p;
                p++;
                continue;
            }
            *out++ = *p++;
        }
        if (inq) { *bad = 2; return n; }
        if (*p) p++;
        *out = 0;
        (void)w;
    }
    return n;
}

static int find_media(Project *P, const char *name)
{
    for (int i = 0; i < P->nm; i++) if (!strcmp(P->m[i].name, name)) return i;
    return -1;
}

static void resolve_path(Project *P, const char *in, char *out, size_t outsz)
{
    int n;
    if (in[0] == '~' && getenv("HOME")) n = snprintf(out, outsz, "%s%s", getenv("HOME"), in + 1);
    else if (in[0] == '/' || !P->dir[0]) n = snprintf(out, outsz, "%s", in);
    else n = snprintf(out, outsz, "%.1000s/%.1000s", P->dir, in);
    if (n < 0 || (size_t)n >= outsz) { fprintf(stderr, "tved: path too long: %s\n", in); exit(1); }
}

static int parse_multipitch_list(const char *s, char *out, size_t n);

static int parse_list(const char *s, double *v, int min, int max)
{
    int n = 0;
    char buf[256];
    snprintf(buf, sizeof buf, "%s", s);
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
        if (n >= max || !parse_num(t, &v[n])) return -1;
        n++;
    }
    return n >= min ? n : -1;
}

/* Vegas fade curves: 1 linear, 2 fast, -2 slow, 4 smooth, -4 sharp. */
static int fade_curve_code(const char *s)
{
    char c[24];
    snprintf(c, sizeof c, "%s", s);
    for (char *p = c; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (!strcmp(c, "linear") || !strcmp(c, "1")) return 1;
    if (!strcmp(c, "fast") || !strcmp(c, "2")) return 2;
    if (!strcmp(c, "slow") || !strcmp(c, "-2")) return -2;
    if (!strcmp(c, "smooth") || !strcmp(c, "4")) return 4;
    if (!strcmp(c, "sharp") || !strcmp(c, "-4")) return -4;
    return 0;
}

static const char *fade_curve_name(int c)
{
    return c == 2 ? "fast" : c == -2 ? "slow" : c == 4 ? "smooth" : c == -4 ? "sharp" : "linear";
}

/* "0.5" or "0.5,smooth": a fade duration and (optionally) its curve. */
static int parse_fade(const char *s, double *t, int *curve)
{
    char buf[128];
    snprintf(buf, sizeof buf, "%s", s);
    char *comma = strchr(buf, ',');
    if (comma) {
        *comma = 0;
        int c = fade_curve_code(comma + 1);
        if (!c) return 0;
        *curve = c;
    }
    return parse_time(buf, t) && *t >= 0;
}

/* An ffmpeg expression for Vegas's curve at clamp(u,0,1). */
static void fade_curve_expr(Str *b, int curve, const char *u)
{
    switch (curve) {
    case 2:  sa(b, "(1-(1-(%s))*(1-(%s)))", u, u); break;
    case -2: sa(b, "((%s)*(%s))", u, u); break;
    case 4:  sa(b, "((%s)*(%s)*(3-2*(%s)))", u, u, u); break;
    case -4: sa(b, "(0.5+4*((%s)-0.5)*((%s)-0.5)*((%s)-0.5))", u, u, u); break;
    default: sa(b, "(%s)", u); break;
    }
}

static void add_clip(Project *P, Clip *c)
{
    P->c = xrealloc(P->c, sizeof(Clip) * (size_t)(P->nc + 1));
    P->c[P->nc++] = *c;
}

/* Add one effect to the end of a clip's chain. */
static Fx *fx_new(Clip *c)
{
    if (c->nfx >= c->capfx) {
        c->capfx = c->capfx ? c->capfx * 2 : 4;
        c->fx = xrealloc(c->fx, sizeof(Fx) * (size_t)c->capfx);
    }
    Fx *f = &c->fx[c->nfx++];
    memset(f, 0, sizeof *f);
    return f;
}

static double fx_clamp(double x, double lo, double hi)
{
    return x < lo ? lo : x > hi ? hi : x;
}

static int fx_parse_nums(const char *s, double *v, int max)
{
    int n = 0;
    char buf[16384];
    snprintf(buf, sizeof buf, "%s", s);
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
        if (n >= max) return -1;
        int b;
        if (parse_num(t, &v[n])) { }
        else if (fx_bool_word(t, &b)) v[n] = b;
        else return -1;
        n++;
    }
    return n;
}

/* Named Deform presets. The numbers are the legacy VEGAS 14-double layout:
 * amount, center-image flag, two unused, shear x/y, squeeze top/bottom/left/right,
 * curve top/bottom/left/right. */
typedef struct { const char *name; double p[14]; } DeformPreset;
static const DeformPreset DEFORM_PRESETS[] = {
    { "shear-horizontally", { 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 } },
    { "shear-vertically",   { 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 } },
    { "squeeze-top",        { 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0 } },
    { "squeeze-bottom",     { 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0 } },
    { "squeeze-left",       { 1, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0 } },
    { "squeeze-right",      { 1, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0 } },
    { "curve-top",          { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0 } },
    { "curve-bottom",       { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0 } },
    { "curve-left",         { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0 } },
    { "curve-right",        { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 } },
    { "bend-vertically",    { 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0 } },
    { "compress-horizontally", { 0.5, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0 } },
    { "compress-vertically",   { 0.5, 1, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0 } },
    { "divided",            { -0.12, 1, 0, 0, 1, -1, 0, -1, 1, 1, -1, 1, 1, 1 } },
    { "multiplied",         { -0.12, 1, 0, 0, -1, 1, 0, -1, 1, 1, -1, 1, -1, -1 } },
};

static const double *deform_preset_lookup(const char *name)
{
    for (size_t i = 0; i < sizeof DEFORM_PRESETS / sizeof DEFORM_PRESETS[0]; i++)
        if (!strcmp(name, DEFORM_PRESETS[i].name)) return DEFORM_PRESETS[i].p;
    return NULL;
}

static const char *deform_preset_name(const double *p)
{
    for (size_t i = 0; i < sizeof DEFORM_PRESETS / sizeof DEFORM_PRESETS[0]; i++) {
        int same = 1;
        for (int k = 0; k < 14; k++)
            if (fabs(p[k] - DEFORM_PRESETS[i].p[k]) > 1e-9) { same = 0; break; }
        if (same) return DEFORM_PRESETS[i].name;
    }
    return NULL;
}

/* Read a true/false token from a comma-separated fx argument list. Numeric values
 * keep the value already parsed by fx_parse_nums(); words are accepted too. */
static int fx_bool_token(const char *params, int idx, int dflt)
{
    if (!params) return dflt;
    const char *p = params;
    for (int i = 0; i < idx; i++) {
        p = strchr(p, ',');
        if (!p) return dflt;
        p++;
    }
    char tok[16];
    size_t n = 0;
    while (*p && *p != ',' && n + 1 < sizeof tok) tok[n++] = *p++;
    tok[n] = 0;
    int b;
    return fx_bool_word(tok, &b) ? b : dflt;
}

/* fx="name[:p1,p2,...]" - one effect, so a project can use every effect in the importer's
 * vocabulary (and repeat them in any order). Names are the ones `tved help` lists. */
static int fx_parse(Project *P, int ln, Clip *c, const char *s)
{
    char buf[16384];
    snprintf(buf, sizeof buf, "%s", s);
    char *colon = strchr(buf, ':');
    char *params = NULL;
    if (colon) { *colon = 0; params = colon + 1; }
    for (char *p = buf; *p; p++) *p = (char)tolower((unsigned char)*p);
    const char *n = buf;
    Fx *f = fx_new(c);
    double *q = f->p;
    const double *dp = (!strcmp(n, "deform") && params) ? deform_preset_lookup(params) : NULL;
    int nv;
    if (dp) {
        memcpy(q, dp, sizeof(double) * 14);
        nv = 14;
    } else {
        nv = params ? fx_parse_nums(params, q, FX_MAXP) : 0;
        if (nv < 0) { perr(P, ln, "fx: bad number list in '%s'", s); c->nfx--; return 0; }
    }
    snprintf(f->name, sizeof f->name, "%.79s", n);
    if (!strcmp(n, "invert")) { f->type = FXE_INVERT; if (nv < 1) q[0] = 1; }
    else if (!strcmp(n, "gray") || !strcmp(n, "bw") || !strcmp(n, "blackandwhite")) {
        f->type = FXE_GRAY; if (nv < 1) q[0] = 1;
    }
    else if (!strcmp(n, "hsl") || !strcmp(n, "hsladjust")) {
        f->type = FXE_HSL; q[0] = nv > 0 ? q[0] : 0; q[1] = nv > 1 ? q[1] : 1; q[2] = nv > 2 ? q[2] : 1;
    }
    else if (!strcmp(n, "sepia")) {
        f->type = FXE_SEPIA;
        if (nv <= 1) { q[0] = nv ? q[0] : 1; f->ip[0] = 0; }
        else { f->ip[0] = 1; q[0] = q[0]; q[1] = nv > 1 ? q[1] : 0; q[2] = nv > 2 ? q[2] : 0.65; q[3] = nv > 3 ? q[3] : 0.65; q[4] = nv > 4 ? q[4] : 0.65;
               if (nv < 2) q[1] = 0; }
    }
    else if (!strcmp(n, "bricon") || !strcmp(n, "brightnesscontrast") || !strcmp(n, "brightnessandcontrast")) {
        f->type = FXE_BRICON; q[0] = nv > 0 ? q[0] : 0; q[1] = nv > 1 ? q[1] : 0;
    }
    else if (!strcmp(n, "matrix") || !strcmp(n, "chmix") || !strcmp(n, "channelblend")) {
        f->type = FXE_MATRIX;
        if (!strcmp(n, "chmix") || !strcmp(n, "channelblend")) {
            if (nv != 9) { perr(P, ln, "fx=%s needs 9 channel weights (rr,rg,rb,gr,gg,gb,br,bg,bb)", n); c->nfx--; return 0; }
            for (int r = 0; r < 3; r++)
                for (int k = 0; k < 3; k++) f->mtx[r * 4 + k] = (float)q[r * 3 + k];
        } else {
            if (nv != 12) { perr(P, ln, "fx=matrix needs 12 values (3 rows of r,g,b,offset)"); c->nfx--; return 0; }
            for (int k = 0; k < 12; k++) f->mtx[k] = (float)q[k];
        }
    }
    else if (!strcmp(n, "lab") || !strcmp(n, "labadjust")) {
        f->type = FXE_LAB; q[0] = nv > 0 ? q[0] : 1; q[1] = nv > 1 ? q[1] : 0; q[2] = nv > 2 ? q[2] : 0;
        f->ip[0] = nv > 3 && q[3] != 0; f->ip[1] = nv > 4 && q[4] != 0;
    }
    else if (!strcmp(n, "colorcorrector") || !strcmp(n, "cc")) {
        f->type = FXE_COLORCORR;
        double sat = nv > 0 ? q[0] : 1, gain = nv > 1 ? q[1] : 1, off = nv > 2 ? q[2] : 0;
        static const double L[3] = { 0.299, 0.587, 0.114 };
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) f->mtx[i * 4 + j] = (float)(gain * ((1 - sat) * L[j] + (i == j ? sat : 0)));
            f->mtx[i * 4 + 3] = (float)off;
        }
    }
    else if (!strcmp(n, "colorbalance") || !strcmp(n, "cbalance")) {
        f->type = FXE_COLORCORR;
        for (int i = 0; i < 12; i++) f->mtx[i] = i % 5 == 0 ? 1.0f : 0.0f;
        f->mtx[3] = (float)((nv > 0 ? q[0] : 0) * 0.5);
        f->mtx[7] = (float)((nv > 1 ? q[1] : 0) * 0.5);
        f->mtx[11] = (float)((nv > 2 ? q[2] : 0) * 0.5);
    }
    else if (!strcmp(n, "gradient") || !strcmp(n, "gradmap") || !strcmp(n, "gradientmap") ||
             !strcmp(n, "gradadd") || !strcmp(n, "gradientadd")) {
        /* gradient: amount, stop count, then pos,r,g,b[,a] per stop.
         * gradadd uses the additive/screen blend of the flag-1 Vegas presets (Warm/Cool). */
        f->type = FXE_GRADIENT;
        f->ip[0] = !strcmp(n, "gradadd") || !strcmp(n, "gradientadd");
        int ns = nv > 1 ? (int)q[1] : 0;
        int stride = (ns > 0 && nv == 2 + ns * 5) ? 5 : 4;
        if (ns < 1 || ns > 8 || nv != 2 + ns * stride) {
            perr(P, ln, "fx=gradient needs amount,count,pos,r,g,b[,a],... (up to 8 stops)");
            c->nfx--; return 0;
        }
        q[0] = fx_clamp(q[0], 0, 1);
        f->nstops = ns;
        for (int k = 0; k < ns; k++) {
            f->stop_pos[k] = fx_clamp(q[2 + k * stride], 0, 1);
            for (int cc = 0; cc < 3; cc++) f->stop_rgb[k][cc] = fx_clamp(q[3 + k * stride + cc], 0, 1);
            f->stop_a[k] = stride == 5 ? fx_clamp(q[6 + k * stride], 0, 1) : 1;
        }
        for (int i = 1; i < ns; i++)
            for (int j = i; j > 0 && f->stop_pos[j] < f->stop_pos[j - 1]; j--) {
                double tp = f->stop_pos[j]; f->stop_pos[j] = f->stop_pos[j - 1]; f->stop_pos[j - 1] = tp;
                for (int cc = 0; cc < 3; cc++) { double t = f->stop_rgb[j][cc]; f->stop_rgb[j][cc] = f->stop_rgb[j - 1][cc]; f->stop_rgb[j - 1][cc] = t; }
                double ta = f->stop_a[j]; f->stop_a[j] = f->stop_a[j - 1]; f->stop_a[j - 1] = ta;
            }
    }
    else if (!strcmp(n, "linearblur")) {
        f->type = FXE_LINEARBLUR; q[0] = nv > 0 ? q[0] : 0; q[1] = nv > 1 ? q[1] : 0.05;
    }
    else if (!strcmp(n, "radialblur")) {
        f->type = FXE_RADIALBLUR; q[0] = nv > 0 ? q[0] : 0.1; q[1] = nv > 1 ? q[1] : 0.5; q[2] = nv > 2 ? q[2] : 0.5;
    }
    else if (!strcmp(n, "gaussianblur") || !strcmp(n, "gblur")) {
        f->type = FXE_GAUSSBLUR; q[0] = nv > 0 ? q[0] : 0; q[1] = nv > 1 ? q[1] : q[0];
        f->ip[2] = 1;   /* VegPlayer stores ranges as fractions of the picture */
    }
    else if (!strcmp(n, "defocus")) {
        f->type = FXE_GAUSSBLUR;
        q[0] = q[1] = nv > 0 ? fx_clamp(q[0], 0, 100) : 5;
    }
    else if (!strcmp(n, "threshold")) {
        f->type = FXE_THRESHOLD; q[0] = nv > 0 ? q[0] : 0.5;
    }
    else if (!strcmp(n, "curves") || !strcmp(n, "colorcurves")) {
        f->type = FXE_CURVES;
        int sum = 0;
        for (int k = 0; k < 4; k++) {
            f->ncurve[k] = nv > k ? (int)fx_clamp(q[k], 0, 16) : 0;
            f->curve_hok[k] = 0;
            sum += f->ncurve[k];
        }
        int oldn = 4 + sum * 2, old6 = 4 + sum * 6, new6 = 5 + sum * 6;
        int stride = nv >= new6 ? 6 : nv >= old6 ? 6 : nv >= oldn ? 2 : 0;
        if (!stride) {
            perr(P, ln, "fx=curves needs 4 point counts and x,y[,inX,inY,outX,outY] points");
            c->nfx--; return 0;
        }
        int at = 4;
        int hokmask = stride == 6 ? 15 : 0;
        if (nv >= new6) hokmask = (int)fx_clamp(q[at++], 0, 15);
        for (int k = 0; k < 4; k++) {
            f->curve_hok[k] = (hokmask >> k) & 1;
            for (int i = 0; i < f->ncurve[k]; i++) {
                f->curve_x[k][i] = (float)fx_clamp(q[at++], 0, 1);
                f->curve_y[k][i] = (float)fx_clamp(q[at++], 0, 1);
                if (stride == 6) {
                    f->curve_ix[k][i] = (float)q[at++];
                    f->curve_iy[k][i] = (float)q[at++];
                    f->curve_ox[k][i] = (float)q[at++];
                    f->curve_oy[k][i] = (float)q[at++];
                }
            }
        }
    }
    else if (!strcmp(n, "newspaper") || !strcmp(n, "newsprint")) {
        f->type = FXE_NEWSPRINT;
        f->ip[0] = nv > 0 ? (int)fx_clamp(q[0], 0, 2) : 1;
        f->p[0] = nv > 1 ? fx_clamp(q[1], 0.01, 1) : 0.12;
    }
    else if (!strcmp(n, "lightrays") || !strcmp(n, "lightray")) {
        f->type = FXE_LIGHTRAYS;
        double d[13] = {0.5,0.5,1,1,1,0.6,0.6,0,0.5,0.5,0.5,0,0};
        for (int k = 0; k < 13; k++) q[k] = nv > k ? q[k] : d[k];
    }
    else if (!strcmp(n, "border") || !strcmp(n, "vegasborder")) {
        f->type = FXE_BORDER;
        double d[6] = {0,0.1,325,1,1,1};
        for (int k = 0; k < 6; k++) q[k] = nv > k ? q[k] : d[k];
        f->ip[0] = (int)fx_clamp(q[0], 0, 2);
        /* keep p[0]=size, p[1]=angle, p[2..5]=rgba */
        f->p[0] = q[1]; f->p[1] = q[2]; f->p[2] = q[3]; f->p[3] = q[4]; f->p[4] = q[5];
        f->p[5] = nv > 6 ? q[6] : 1;
    }
    else if (!strcmp(n, "bumpmap") || !strcmp(n, "bumpmapfilter")) {
        f->type = FXE_BUMPMAP;
        f->ip[0] = nv > 0 ? (int)fx_clamp(q[0], 0, 2) : 0;
        double d[12] = {0.25,0.5,0.1,0.5,0.5,1,1,-1,1,3,0,0};
        for (int k = 0; k < 12; k++) q[k] = nv > k + 1 ? q[k + 1] : d[k];
    }
    else if (!strcmp(n, "lensflare") || !strcmp(n, "flare")) {
        f->type = FXE_LENSFLARE;
        double d[11] = {1,1,1,0.5,-0.5,0,0,0.5,1,1,0};
        for (int k = 0; k < 11; k++) q[k] = nv > k ? q[k] : d[k];
    }
    else if (!strcmp(n, "glow") || !strcmp(n, "softlight") || !strcmp(n, "dreamglow")) {
        f->type = FXE_GLOW;
        double d[10] = {0.04,0.8,0,1,1,1,1,1,0,0};
        for (int k = 0; k < 10; k++) q[k] = nv > k ? q[k] : d[k];
    }
    else if (!strcmp(n, "echo") || !strcmp(n, "ghost") || !strcmp(n, "doublevision")) {
        f->type = FXE_ECHO;
        q[0] = nv > 0 ? fx_clamp(q[0], 2, 8) : 4;
        q[1] = nv > 1 ? fx_clamp(q[1], 0, 1) : 0.55;
    }
    else if (!strcmp(n, "shake") || !strcmp(n, "earthquake")) {
        f->type = FXE_SHAKE;
        q[0] = nv > 0 ? fx_clamp(q[0], 0, 200) : 10;
        q[1] = nv > 1 ? fx_clamp(q[1], 0.1, 30) : 9;
    }
    else if (!strcmp(n, "vignette") || !strcmp(n, "vig")) {
        f->type = FXE_VIGNETTE;
        q[0] = nv > 0 ? fx_clamp(q[0], 0, 1) : 0.6;
        q[1] = nv > 1 ? fx_clamp(q[1], 0, 2) : 0.8;
        q[2] = nv > 2 ? fx_clamp(q[2], 0.01, 2) : 0.5;
        q[3] = nv > 3 ? fx_clamp(q[3], 0, 1) : 0.5;
        q[4] = nv > 4 ? fx_clamp(q[4], 0, 1) : 0.5;
    }
    else if (!strcmp(n, "crop") || !strcmp(n, "vcrop")) {
        f->type = FXE_CROP;
        q[0] = nv > 0 ? fx_clamp(q[0], 0, 8) : 2;
        q[1] = nv > 1 ? fx_clamp(q[1], 0.05, 1) : 1;
        q[2] = nv > 2 ? fx_clamp(q[2], 0.05, 1) : 1;
        q[3] = nv > 3 ? fx_clamp(q[3], 0, 1) : 0.5;
        q[4] = nv > 4 ? fx_clamp(q[4], 0, 1) : 0.5;
        q[5] = nv > 5 ? q[5] : 0;
        q[6] = nv > 6 ? fx_clamp(q[6], 0, 1) : 1;
    }
    else if (!strcmp(n, "levels")) {
        f->type = FXE_LEVELS;
        f->ip[0] = nv > 0 ? (int)fx_clamp(q[0], 0, 3) : 0;
        double d[5] = { 0, 1, 0, 1, 1 };
        for (int k = 0; k < 5; k++) q[k] = nv > k + 1 ? q[k + 1] : d[k];
        if (q[1] - q[0] < 1e-5) q[1] = q[0] + 1e-5;
        if (q[4] < 0.01) q[4] = 0.01;
    }
    else if (!strcmp(n, "chromakey") || !strcmp(n, "chromakeyer")) {
        f->type = FXE_CHROMAKEY;
        double d[6] = { 0.16, 0.956, 0.094, 0, 1, 0 };
        for (int k = 0; k < 6; k++) q[k] = nv > k ? q[k] : d[k];
        f->ip[0] = nv > 6 && q[6] != 0;
    }
    else if (!strcmp(n, "aeghost") || !strcmp(n, "newblueghost")) {
        f->type = FXE_GHOST;
        double d[5] = {0.85,0.035,1,1,1};
        for (int k = 0; k < 5; k++) q[k] = nv > k ? q[k] : d[k];
    }
    else if (!strcmp(n, "linedraw") || !strcmp(n, "linedrawing") || !strcmp(n, "newbluelinedrawing")) {
        f->type = FXE_LINEDRAW;
        f->ip[0] = nv > 0 && q[0] != 0;
        double d[4] = {1,1,1,0.55};
        for (int k = 0; k < 4; k++) q[k] = nv > k + 1 ? q[k + 1] : d[k];
        if (nv > 0 && q[0] < 0) q[0] = 0;
    }
    else if (!strcmp(n, "glowpro") || !strcmp(n, "leglowpro")) {
        f->type = FXE_GLOWPRO;
        double d[10] = {0.08,0.7,0,1,1,1,1,0,0,0};
        for (int k = 0; k < 10; k++) q[k] = nv > k ? q[k] : d[k];
    }
    else if (!strcmp(n, "wiggle") || !strcmp(n, "mewiggle")) {
        f->type = FXE_WIGGLE;
        q[0] = nv > 0 ? fx_clamp(q[0], 0, 100) : 20;
        q[1] = nv > 1 ? fx_clamp(q[1], 0.05, 50) : 1;
        q[2] = nv > 2 ? fx_clamp(q[2], 0, 20) : 0.5;
    }
    else if (!strcmp(n, "fisheye") || !strcmp(n, "v4fisheye")) {
        f->type = FXE_FISHEYE;
        q[0] = nv > 0 ? fx_clamp(q[0], -1, 1) : 0.545;
        q[1] = nv > 1 ? fx_clamp(q[1], 0, 1) : 0.5;
        q[2] = nv > 2 ? fx_clamp(q[2], 0, 1) : 0.5;
    }
    else if (!strcmp(n, "duochrome") || !strcmp(n, "aeduochrome")) {
        f->type = FXE_DUOCHROME;
        double d[6] = {0.31,0,0.31, 0,1,0};
        for (int k = 0; k < 6; k++) q[k] = nv > k ? fx_clamp(q[k], 0, 1) : d[k];
        q[6] = nv > 6 ? fx_clamp(q[6], 0, 1) : 1;
    }
    else if (!strcmp(n, "3dshadow") || !strcmp(n, "shadow3d") || !strcmp(n, "roomshadow")) {
        f->type = FXE_SHADOW3D;
        double d[7] = {0.86, 2, 3, 1, 4, 0.6, 0.55};
        for (int k = 0; k < 7; k++) q[k] = nv > k ? q[k] : d[k];
        q[0] = fx_clamp(q[0], 0.4, 0.98);
        q[1] = fx_clamp(q[1], 0, 20);
        q[2] = fx_clamp(q[2], 0, 20);
        q[3] = fx_clamp(q[3], 0, 20);
        q[4] = fx_clamp(q[4], 1, 6);
        q[5] = fx_clamp(q[5], 0, 5);
        q[6] = fx_clamp(q[6], 0, 1);
    }
    else if (!strcmp(n, "seccc") || !strcmp(n, "colorcorrectorsecondary") || !strcmp(n, "secondary")) {
        f->type = FXE_SECCC;
        for (int k = 0; k < 11; k++) q[k] = k < nv ? q[k] : k == 1 ? 1 : k == 2 ? 1 : k == 3 ? 1 : k == 6 ? 255 : k == 8 ? 180 : k == 9 ? 360 : 0;
        if (q[9] >= 360) q[9] = 1000;
    }
    else if (!strcmp(n, "deform")) {
        f->type = FXE_DEFORM; if (nv < 14) { perr(P, ln, "fx=deform needs 14 values"); c->nfx--; return 0; }
    }
    else if (!strcmp(n, "swirl") || !strcmp(n, "vswirl")) {
        f->type = FXE_SWIRL; q[0] = nv > 0 ? q[0] : 0;
        q[3] = nv > 3 ? q[3] : 1; q[4] = nv > 4 ? q[4] : 1;
        q[5] = nv > 5 ? fx_bool_token(params, 5, q[5] != 0) : 0; /* linear falloff */
    }
    else if (!strcmp(n, "wave") || !strcmp(n, "vwave")) {
        f->type = FXE_WAVE;
        if (nv > 6) {
            /* H_SPEED,H_FREQ,H_AMP,H_PHASE,V_SPEED,V_FREQ,V_AMP,V_PHASE[,SEPARATE[,NO_CLIP]] */
            for (int k = 0; k < 8; k++) q[k] = nv > k ? q[k] : 0;
            q[8] = nv > 8 ? fx_bool_token(params, 8, q[8] != 0) : 0;
            q[9] = nv > 9 ? fx_bool_token(params, 9, q[9] != 0) : 0;
        } else {
            /* VEGAS stores VF,HF,VA,HA,VP,HP; keep that six-number form working. */
            double old[6] = {0, 0, 0, 0, 0, 0};
            for (int k = 0; k < 6; k++) old[k] = nv > k ? q[k] : 0;
            q[0] = 0; q[1] = old[0]; q[2] = old[2]; q[3] = old[4];
            q[4] = 0; q[5] = old[1]; q[6] = old[3]; q[7] = old[5];
            q[8] = 0; q[9] = 0;
        }
    }
    else if (!strcmp(n, "ripple") || !strcmp(n, "stripple") || !strcmp(n, "warpwaves") ||
             !strcmp(n, "s_warpwaves")) {
        f->type = FXE_RIPPLE;
        q[0] = nv > 0 ? q[0] : 20;            /* amplitude, pixels */
        q[1] = nv > 1 ? q[1] : 1;             /* cycles per second */
        q[2] = nv > 2 && q[2] > 1e-6 ? q[2] : 20; /* radial wavelength, pixels */
        q[3] = nv > 3 ? q[3] : 0.5;           /* centre x */
        q[4] = nv > 4 ? q[4] : 0.5;           /* centre y */
        q[5] = nv > 5 ? q[5] : 0;             /* phase */
    }
    else if (!strcmp(n, "cookie") || !strcmp(n, "cookiecutter")) {
        f->type = FXE_COOKIE;
        if (nv < 12) { perr(P, ln, "fx=cookie needs shape,method,size,feather,border,repeatx,repeaty,cx,cy,r,g,b"); c->nfx--; return 0; }
        /* store in VegPlayer's layout: size, feather, border, repeat x/y, centre x/y, colour */
        double tmp[FX_MAXP];
        memcpy(tmp, q, sizeof tmp);
        f->ip[0] = (int)tmp[0]; f->ip[1] = (int)tmp[1];
        q[0] = tmp[2]; q[1] = tmp[3]; q[2] = tmp[4];
        q[3] = tmp[5] < 1 ? 1 : tmp[5]; q[4] = tmp[6] < 1 ? 1 : tmp[6];
        q[5] = tmp[7]; q[6] = tmp[8];
        q[7] = tmp[9]; q[8] = tmp[10]; q[9] = tmp[11];
    }
    else if (!strcmp(n, "spherize")) {
        f->type = FXE_SPHERIZE; q[0] = nv > 0 ? q[0] : 1; q[1] = nv > 1 ? q[1] : 0.5; q[2] = nv > 2 ? q[2] : 0.5;
        q[3] = nv > 3 ? q[3] : 1; q[4] = nv > 4 ? q[4] : 1;
    }
    else if (!strcmp(n, "pinch") || !strcmp(n, "vpinch")) {
        f->type = FXE_PINCH; q[0] = nv > 0 ? q[0] : 0; q[1] = nv > 1 ? q[1] : 0.5; q[2] = nv > 2 ? q[2] : 0.5;
        q[3] = nv > 3 ? q[3] : 1; q[4] = nv > 4 ? q[4] : 1;
    }
    else if (!strcmp(n, "tv") || !strcmp(n, "tvlook") || !strcmp(n, "badsync")) {
        f->type = FXE_TV;
        f->ip[0] = !strcmp(n, "tvlook") ? 1 : !strcmp(n, "badsync") ? 2 : 0;
        for (int k = 0; k < 8; k++) q[k] = nv > k ? q[k] : 0;
    }
    else if (!strcmp(n, "wavev")) { f->type = FXE_WAVEV; q[0] = nv ? q[0] : 1; }
    else if (!strcmp(n, "invlum")) { f->type = FXE_INVLUM; q[0] = nv ? q[0] : 1; }
    else if (!strcmp(n, "punch")) { f->type = FXE_PUNCH; q[0] = nv ? fx_clamp(q[0], 0, 2) : 1; }
    else if (!strcmp(n, "swirl_deg") || !strcmp(n, "swirl2")) { f->type = FXE_SWIRL_DEG; q[0] = nv > 0 ? q[0] : 0; q[1] = nv > 1 ? q[1] : 1; }
    else if (!strcmp(n, "bulge")) { f->type = FXE_BULGE; q[0] = nv > 0 ? q[0] : 0; q[1] = nv > 1 ? q[1] : 1; }
    else if (!strcmp(n, "wave_px") || !strcmp(n, "wavepix")) { f->type = FXE_WAVE_PIX; q[0] = nv > 0 ? q[0] : 10; q[1] = nv > 1 ? q[1] : 0.05; }
    else if (!strcmp(n, "blur")) {
        f->type = FXE_GAUSSBLUR; q[0] = q[1] = nv ? q[0] : 2; f->ip[3] = 1;
    }
    else if (!strcmp(n, "sharpen")) { f->type = FXE_SHARPEN; q[0] = nv ? q[0] : 1; }
    else if (!strcmp(n, "unsharp")) {
        f->type = FXE_UNSHARP; q[0] = nv > 0 ? q[0] : 1; q[1] = nv > 1 ? q[1] : 0.025; q[2] = nv > 2 ? q[2] : 0;
    }
    else if (!strcmp(n, "conv") || !strcmp(n, "convolution")) {
        f->type = FXE_CONV;
        for (int k = 0; k < 9; k++) q[k] = nv > k ? q[k] : (k == 4 ? 1 : 0);
        q[9] = nv > 9 ? q[9] : 1;       /* scale / divisor */
        q[10] = nv > 10 ? q[10] : 0;    /* offset / bias */
        q[11] = nv > 11 ? q[11] : 0;    /* auto normalize */
        q[12] = nv > 12 ? q[12] : 0;    /* rotation (unused) */
    }
    else if (!strcmp(n, "pixelate")) {
        f->type = FXE_PIXELATE; q[0] = nv ? q[0] : 8;
        if (q[0] < 2) q[0] = 2;
        if (q[0] > 200) q[0] = 200;
    }
    else if (!strcmp(n, "vradialpixelate") || !strcmp(n, "radialpixelate") || !strcmp(n, "radial_pixelate")) {
        f->type = FXE_RADIALPIXELATE;
        double d[4] = {0.5, 0.5, 0.5, 0};
        for (int k = 0; k < 4; k++) q[k] = nv > k ? q[k] : d[k];
        f->ip[0] = (int)fx_clamp(q[3], 0, 1);
    }
    else if (!strcmp(n, "addnoise") || !strcmp(n, "noiseadd")) {
        f->type = FXE_ADDNOISE;
        double d[4] = {0.5, 0, 0, 1};
        for (int k = 0; k < 4; k++) q[k] = nv > k ? q[k] : d[k];
        q[0] = fx_clamp(q[0], 0, 1);
        f->ip[0] = q[1] != 0;
        f->ip[1] = q[2] != 0;
        f->ip[2] = q[3] != 0;
    }
    else if (!strcmp(n, "minmax") || !strcmp(n, "minandmax")) {
        f->type = FXE_MINMAX;
        double d[4] = {1, 0.08, 0.08, 0};
        for (int k = 0; k < 4; k++) q[k] = nv > k ? q[k] : d[k];
        f->ip[0] = q[0] != 0;
        q[0] = fx_clamp(q[1], 0.01, 1);
        q[1] = fx_clamp(q[2], 0.01, 1);
        f->ip[1] = q[3] != 0;
    }
    else if (!strcmp(n, "linesync") || !strcmp(n, "line_sync")) {
        f->type = FXE_LINESYNC;
        q[0] = nv > 0 ? fx_clamp(q[0], 0, 1) : 1;
    }
    else if (!strcmp(n, "gradbg")) {
        f->type = FXE_GRADBG;
        q[0] = nv > 0 ? q[0] : 0;
        q[1] = nv > 1 ? fx_clamp(q[1], 2, 8) : 2;
        for (int k = 2; k < 2 + (int)q[1] * 3 && k < nv; k++) q[k] = fx_clamp(q[k], 0, 1);
    }
    else if (!strcmp(n, "colorpencil") || !strcmp(n, "pencil")) {
        f->type = FXE_COLORPENCIL;
        double d[9] = {0, 1, 0, 1.1, 0.6, 0.7, 1, 1, 1};
        for (int k = 0; k < 9; k++) q[k] = nv > k ? q[k] : d[k];
        q[1] = fx_clamp(q[1], 0, 2); q[2] = fx_clamp(q[2], -0.5, 0.5);
        q[3] = fx_clamp(q[3], 0.2, 3); q[4] = fx_clamp(q[4], 0.02, 1);
        q[5] = fx_clamp(q[5], 0, 1);
        for (int k = 6; k < 9; k++) q[k] = fx_clamp(q[k], 0, 2);
    }
    else if (!strcmp(n, "layerdim") || !strcmp(n, "layerdimensionality")) {
        f->type = FXE_LAYERDIM;
        double d[10] = {1, 0.04, 0.5, 0.8, 0, 0.15, 1, 1, 1, 0};
        for (int k = 0; k < 10; k++) q[k] = nv > k ? q[k] : d[k];
        f->ip[0] = (int)fx_clamp(q[0], 0, 2);
        f->ip[1] = q[4] != 0;
        f->ip[2] = (int)fx_clamp(q[9], 0, 3);
        q[0] = fx_clamp(q[1], 0, 1);
        q[1] = fx_clamp(q[2], 0, 2);
        q[2] = fx_clamp(q[3], 0, 1);
        q[6] = fx_clamp(q[6], 0, 1);
        q[7] = fx_clamp(q[7], 0, 1);
        q[8] = fx_clamp(q[8], 0, 1);
    }
    else if (!strcmp(n, "vpixelate")) {
        f->type = FXE_PIXELATE; f->ip[0] = 1;
        q[0] = nv > 0 ? q[0] : 1; q[1] = nv > 1 ? q[1] : q[0];
        if (q[0] < 1) q[0] = 1;
        if (q[1] < 1) q[1] = 1;
    }
    else if (!strcmp(n, "timecode")) {
        f->type = FXE_TIMECODE;
        f->ip[0] = nv > 0 ? (int)q[0] : 10;
        f->ip[1] = nv > 1 ? (int)q[1] : 2;
        f->ip[2] = nv > 2 ? (int)q[2] : 2;
        q[0] = nv > 3 ? q[3] : 1; q[1] = nv > 4 ? q[4] : 1;
    }
    else if (!strcmp(n, "film") || !strcmp(n, "filmeffects")) {
        f->type = FXE_FILM; q[0] = nv > 0 ? (int)q[0] : 0;
        if (q[0] < 0) q[0] = 0;
        if (q[0] > 7) q[0] = 7;
    }
    else if (!strcmp(n, "mirror")) {
        f->type = FXE_MIRROR; q[0] = nv ? q[0] : 1;
        if (q[0] < 1 || q[0] > 4) q[0] = 1;
    }
    else if (!strcmp(n, "flip") || !strcmp(n, "flipfx")) {
        f->type = FXE_FLIP; q[0] = nv ? q[0] : 1;
        if (q[0] < 1 || q[0] > 3) q[0] = 1;
    }
    else if (!strcmp(n, "edges")) { f->type = FXE_EDGES; }
    else { perr(P, ln, "unknown effect '%s' in fx='%s'", n, s); c->nfx--; return 0; }
    return 1;
}

static int parse_key_list(const char *s, double *t, double *v, int *np)
{
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", s);
    int n = 0;
    for (char *p = strtok(buf, ";"); p && n < 16; p = strtok(NULL, ";")) {
        char *c = strchr(p, ',');
        if (!c) return 0;
        *c = 0;
        double a, b;
        if (!parse_num(p, &a) || !parse_num(c + 1, &b) || a < 0) return 0;
        t[n] = a; v[n] = b; n++;
    }
    if (n < 2) return 0;
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++)
        if (t[j] < t[i]) { double z = t[i]; t[i] = t[j]; t[j] = z; z = v[i]; v[i] = v[j]; v[j] = z; }
    *np = n;
    return 1;
}

static void parse_clip(Project *P, int ln, char **t, int n)
{
    const char *kw = t[0];
    int kind, both = 0;
    if (!strcmp(kw, "video")) kind = K_VIDEO;
    else if (!strcmp(kw, "audio")) kind = K_AUDIO;
    else if (!strcmp(kw, "av")) { kind = K_VIDEO; both = 1; }
    else if (!strcmp(kw, "color")) kind = K_COLOR;
    else if (!strcmp(kw, "noise")) kind = K_NOISE;
    else if (!strcmp(kw, "text")) kind = K_TEXT;
    else { perr(P, ln, "unknown keyword '%s' (see `tved help`)", kw); return; }

    int need = (kind == K_NOISE) ? 4 : 5;
    if (n < need) {
        perr(P, ln, "%s needs: %s TRACK START LENGTH%s", kw, kw,
             kind == K_COLOR ? " COLOR" : kind == K_TEXT ? " \"TEXT\"" : kind == K_NOISE ? "" : " MEDIA");
        return;
    }
    Clip c;
    memset(&c, 0, sizeof c);
    c.kind = kind; c.line = ln; c.speed = 1; c.vol = 1; c.opacity = 1; c.size = 48; c.media = -1;
    c.audio_media_override = -1;
    c.sat = 1; c.contrast = 1; c.swirl_r = 1; c.pinch_r = 1;
    c.fadein_curve = c.fadeout_curve = kind == K_AUDIO ? 1 : 4;
    strcpy(c.blend, "normal");
    strcpy(c.color, kind == K_TEXT ? "white" : "black");

    double tr;
    if (!parse_num(t[1], &tr) || tr != floor(tr)) { perr(P, ln, "track '%s' is not a whole number", t[1]); return; }
    c.track = (int)tr;
    if (!parse_time(t[2], &c.start)) { perr(P, ln, "start '%s' is not a time (seconds or m:ss.s)", t[2]); return; }
    if (!parse_time(t[3], &c.len)) { perr(P, ln, "length '%s' is not a time", t[3]); return; }
    if (c.start < 0) perr(P, ln, "start is negative (%g)", c.start);
    if (c.len <= 0) perr(P, ln, "length must be > 0 (got %g)", c.len);

    int first_opt = need;
    if (kind == K_VIDEO || kind == K_AUDIO) {
        c.media = find_media(P, t[4]);
        if (c.media < 0) perr(P, ln, "no media named '%s' (add a line: media %s FILE)", t[4], t[4]);
        else P->m[c.media].used = 1;
    } else if (kind == K_COLOR) {
        snprintf(c.color, sizeof c.color, "%s", t[4]);
    } else if (kind == K_TEXT) {
        snprintf(c.text, sizeof c.text, "%s", t[4]);
        if (!c.text[0]) perr(P, ln, "text is empty");
    }

    for (int i = first_opt; i < n; i++) {
        char *eq = strchr(t[i], '=');
        if (!eq) { perr(P, ln, "'%s' should be key=value", t[i]); continue; }
        *eq = 0;
        const char *k = t[i], *v = eq + 1;
        double d;
        int ok = 1, applies = 1;
        int vis = kind != K_AUDIO, isav = kind == K_VIDEO || kind == K_AUDIO;
        int last_vst = c.nvstfx - 1;
        if (!strcmp(k, "in")) { applies = isav; ok = parse_time(v, &c.in) && c.in >= 0; }
        else if (!strcmp(k, "speed")) { applies = isav; ok = parse_num(v, &c.speed) && c.speed > 0; }
        else if (!strcmp(k, "reverse")) { applies = isav; ok = parse_num(v, &d) && (d == 0 || d == 1); c.reverse = d != 0; }
        else if (!strcmp(k, "pitch")) { applies = kind == K_AUDIO || both; ok = parse_num(v, &c.pitch) && fabs(c.pitch) <= 60; }
        else if (!strcmp(k, "multipitch") || !strcmp(k, "mp")) {
            applies = kind == K_AUDIO || both;
            ok = parse_multipitch_list(v, c.multipitch, sizeof c.multipitch);
        }
        else if (!strcmp(k, "vstfx") || !strcmp(k, "vst")) {
            applies = kind == K_AUDIO || both;
            if (c.nvstfx < 8 && *v) {
                snprintf(c.vstfx[c.nvstfx], sizeof c.vstfx[0], "%s", v);
                c.nvstfx++;
                last_vst = c.nvstfx - 1;
            } else ok = 0;
        }
        else if (!strcmp(k, "vstpreset") || !strcmp(k, "vstprogram")) {
            applies = kind == K_AUDIO || both;
            if (last_vst >= 0) snprintf(c.vstpreset[last_vst], sizeof c.vstpreset[0], "%s", v);
            else ok = 0;
        }
        else if (!strcmp(k, "vstset") || !strcmp(k, "vstparams")) {
            applies = kind == K_AUDIO || both;
            if (last_vst >= 0) snprintf(c.vstset[last_vst], sizeof c.vstset[0], "%s", v);
            else ok = 0;
        }
        else if (!strcmp(k, "vstchunk") || !strcmp(k, "vststate")) {
            applies = kind == K_AUDIO || both;
            if (last_vst >= 0) snprintf(c.vstchunk[last_vst], sizeof c.vstchunk[0], "%s", v);
            else ok = 0;
        }
        else if (!strcmp(k, "vol")) { applies = kind == K_AUDIO || both; ok = parse_num(v, &c.vol) && c.vol >= 0; }
        else if (!strcmp(k, "volkey")) { applies = kind == K_AUDIO || both; ok = parse_key_list(v, c.vol_t, c.vol_v, &c.nvolk); }
        else if (!strcmp(k, "pitchkey")) { applies = kind == K_AUDIO || both; ok = parse_key_list(v, c.pitch_t, c.pitch_v, &c.npitchk); }
        else if (!strcmp(k, "x") || !strcmp(k, "y")) {
            applies = vis; ok = parse_num(v, &d);
            if (ok && kind == K_TEXT) { if (k[0] == 'x') { c.tx = d; c.has_tx = 1; } else { c.ty = d; c.has_ty = 1; } }
            else if (ok) { if (k[0] == 'x') c.x = d; else c.y = d; c.has_rect = 1; }
        }
        else if (!strcmp(k, "w") || !strcmp(k, "h")) {
            applies = vis && kind != K_TEXT; ok = parse_num(v, &d) && d >= 2;
            if (ok) { if (k[0] == 'w') c.w = d; else c.h = d; c.has_rect = 1; }
        }
        else if (!strcmp(k, "opacity")) { applies = vis; ok = parse_num(v, &c.opacity) && c.opacity >= 0 && c.opacity <= 1; }
        else if (!strcmp(k, "flip")) {
            applies = kind == K_VIDEO;
            if (!strcmp(v, "0")) c.flip = 0;
            else if (!strcmp(v, "1") || !strcmp(v, "h")) c.flip = 1;
            else if (!strcmp(v, "v")) c.flip = 2;
            else if (!strcmp(v, "hv") || !strcmp(v, "vh") || !strcmp(v, "both")) c.flip = 3;
            else ok = 0;
        }
        else if (!strcmp(k, "hue")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &c.hue);
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_HSL; f->p[0] = c.hue / 360.0; f->p[1] = 1; f->p[2] = 1; }
        }
        else if (!strcmp(k, "sat")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &c.sat) && c.sat >= 0 && c.sat <= 10;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_HSL; f->p[0] = 0; f->p[1] = c.sat; f->p[2] = 1; }
        }
        else if (!strcmp(k, "bright")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &c.bright) && c.bright >= -1 && c.bright <= 1;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_BRICON; f->p[0] = c.bright; f->p[1] = 0; }
        }
        else if (!strcmp(k, "contrast")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &c.contrast) && c.contrast >= -10 && c.contrast <= 10;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_BRICON; f->p[0] = 0; f->p[1] = c.contrast - 1; }
        }
        else if (!strcmp(k, "invert")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &d) && d >= 0 && d <= 1; c.invert = d != 0;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_INVERT; f->p[0] = d; }
        }
        else if (!strcmp(k, "gray")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &d) && d >= 0 && d <= 1; c.gray = d != 0;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_GRAY; f->p[0] = d; }
        }
        else if (!strcmp(k, "bulge") || !strcmp(k, "pinch") || !strcmp(k, "fisheye")) {
            /* Like Vegas's Pinch/Bulge: bulge=1 is the strongest fisheye, bulge=-1 the strongest
             * pinch. pinch=A means bulge=-A, fisheye=A means bulge=A. */
            applies = kind == K_VIDEO;
            double pv[2] = {0, 1};
            ok = parse_list(v, pv, 1, 2) > 0 && fabs(pv[0]) <= 1 && pv[1] > 0 && pv[1] <= 2;
            c.pinch = k[0] == 'p' ? pv[0] : -pv[0];    /* stored as pinch amount: > 0 squeezes */
            c.pinch_r = pv[1];
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_BULGE; f->p[0] = c.pinch; f->p[1] = c.pinch_r; }
        }
        else if (!strcmp(k, "blur")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &c.blur) && c.blur >= 0 && c.blur <= 100;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_GAUSSBLUR; f->p[0] = c.blur; f->p[1] = c.blur; f->ip[3] = 1; }
        }
        else if (!strcmp(k, "sharpen")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &c.sharpen) && c.sharpen >= 0 && c.sharpen <= 5;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_SHARPEN; f->p[0] = c.sharpen; }
        }
        else if (!strcmp(k, "pixelate")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &d) && d >= 2 && d <= 200; c.pixelate = (int)d;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_PIXELATE; f->p[0] = d; }
        }
        else if (!strcmp(k, "edges")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &d) && (d == 0 || d == 1); c.edges = (int)d;
            if (ok && c.edges) { Fx *f = fx_new(&c); f->type = FXE_EDGES; }
        }
        else if (!strcmp(k, "mirror")) {
            applies = kind == K_VIDEO;
            c.mirror = !strcmp(v, "left") ? 1 : !strcmp(v, "right") ? 2 : !strcmp(v, "top") ? 3 : !strcmp(v, "bottom") ? 4 : 0;
            ok = c.mirror != 0;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_MIRROR; f->p[0] = c.mirror; }
        }
        else if (!strcmp(k, "shadow")) {
            applies = kind == K_VIDEO;
            double sv[4] = {8, 8, 6, 0.6};
            int n2 = parse_list(v, sv, 1, 4);
            if (n2 == 1 && sv[0] == 1) { sv[0] = 8; }   /* shadow=1: the defaults */
            ok = n2 > 0 && sv[2] >= 0 && sv[3] >= 0 && sv[3] <= 1;
            c.has_shadow = ok; c.sh_dx = sv[0]; c.sh_dy = n2 >= 2 ? sv[1] : sv[0]; c.sh_blur = sv[2]; c.sh_op = sv[3];
        }
        else if (!strcmp(k, "vibrato") || !strcmp(k, "tremolo")) {
            applies = kind == K_AUDIO || both;
            double av[2] = {5, 0.5};
            ok = parse_list(v, av, 1, 2) > 0 && av[0] > 0.1 && av[0] <= 20000 && av[1] >= 0 && av[1] <= 1;
            if (k[0] == 'v') { c.vib_f = av[0]; c.vib_d = av[1]; } else { c.trem_f = av[0]; c.trem_d = av[1]; }
        }
        else if (!strcmp(k, "echo")) {
            applies = kind == K_AUDIO || both;
            double ev[2] = {250, 0.4};
            ok = parse_list(v, ev, 1, 2) > 0 && ev[0] > 0 && ev[0] <= 90000 && ev[1] > 0 && ev[1] <= 1;
            c.echo_ms = ev[0]; c.echo_decay = ev[1];
        }
        else if (!strcmp(k, "reverb")) { applies = kind == K_AUDIO || both; ok = parse_num(v, &c.reverb) && c.reverb > 0 && c.reverb <= 1; }
        else if (!strcmp(k, "chorus") || !strcmp(k, "flanger") || !strcmp(k, "phaser")) {
            applies = kind == K_AUDIO || both; ok = parse_num(v, &d) && (d == 0 || d == 1);
            if (k[0] == 'c') c.chorus = (int)d; else if (k[0] == 'f') c.flanger = (int)d; else c.phaser = (int)d;
        }
        else if (!strcmp(k, "bass")) { applies = kind == K_AUDIO || both; ok = parse_num(v, &c.bass) && fabs(c.bass) <= 40; }
        else if (!strcmp(k, "treble")) { applies = kind == K_AUDIO || both; ok = parse_num(v, &c.treble) && fabs(c.treble) <= 40; }
        else if (!strcmp(k, "lowpass")) { applies = kind == K_AUDIO || both; ok = parse_num(v, &c.lowpass) && c.lowpass >= 20; }
        else if (!strcmp(k, "highpass")) { applies = kind == K_AUDIO || both; ok = parse_num(v, &c.highpass) && c.highpass >= 10; }
        else if (!strcmp(k, "crush")) { applies = kind == K_AUDIO || both; ok = parse_num(v, &c.crush) && c.crush >= 1 && c.crush <= 16; }
        else if (!strcmp(k, "fadein")) { applies = 1; ok = parse_fade(v, &c.fadein, &c.fadein_curve) && c.fadein > 0; }
        else if (!strcmp(k, "fadeout")) { applies = 1; ok = parse_fade(v, &c.fadeout, &c.fadeout_curve) && c.fadeout > 0; }
        else if (!strcmp(k, "wave")) {
            applies = kind == K_VIDEO;
            double av[2] = {10, 0.05};
            ok = parse_list(v, av, 1, 2) > 0;
            c.wave_amp = av[0]; c.wave_freq = av[1]; c.has_wave = ok;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_WAVE_PIX; f->p[0] = av[0]; f->p[1] = av[1]; }
        }
        else if (!strcmp(k, "swirl")) {
            applies = kind == K_VIDEO;
            double sv[2] = {0, 1};
            int n2 = parse_list(v, sv, 1, 2);
            ok = n2 > 0 && fabs(sv[0]) <= 3600 && sv[1] > 0 && sv[1] <= 2;
            c.swirl = sv[0]; c.swirl_r = sv[1];
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_SWIRL_DEG; f->p[0] = sv[0]; f->p[1] = sv[1]; }
        }
        else if (!strcmp(k, "tv")) {
            applies = kind == K_VIDEO;
            ok = parse_num(v, &d) && (d == 0 || d == 1);
            if (ok && d != 0) { Fx *f = fx_new(&c); f->type = FXE_TV; f->p[0] = 1; }
        }
        else if (!strcmp(k, "wavev")) {
            applies = kind == K_VIDEO;
            ok = parse_num(v, &d) && (d == 0 || d == 1);
            if (ok && d != 0) { Fx *f = fx_new(&c); f->type = FXE_WAVEV; f->p[0] = 1; }
        }
        else if (!strcmp(k, "invlum")) {
            applies = kind == K_VIDEO;
            ok = parse_num(v, &d) && (d == 0 || d == 1);
            if (ok && d != 0) { Fx *f = fx_new(&c); f->type = FXE_INVLUM; f->p[0] = 1; }
        }
        else if (!strcmp(k, "chmix")) {
            applies = kind == K_VIDEO;
            double cv[9];
            ok = parse_list(v, cv, 9, 9) == 9;
            if (ok) {
                Fx *f = fx_new(&c);
                f->type = FXE_MATRIX;
                for (int r = 0; r < 3; r++)
                    for (int x = 0; x < 3; x++) f->mtx[r * 4 + x] = (float)cv[r * 3 + x];
                f->ip[3] = 1;
            }
        }
        else if (!strcmp(k, "punch")) {
            applies = kind == K_VIDEO;
            double pv = 0;
            ok = parse_num(v, &pv) && pv >= 0 && pv <= 2;
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_PUNCH; f->p[0] = pv; }
        }
        else if (!strcmp(k, "fx")) {
            applies = vis;
            ok = fx_parse(P, ln, &c, v);
        }
        else if (!strcmp(k, "sepia") || !strcmp(k, "lab") || !strcmp(k, "labadjust") ||
                 !strcmp(k, "seccc") || !strcmp(k, "colorcorrectorsecondary") ||
                 !strcmp(k, "cc") || !strcmp(k, "colorcorrector") ||
                 !strcmp(k, "cbalance") || !strcmp(k, "colorbalance") ||
                 !strcmp(k, "threshold") || !strcmp(k, "linearblur") || !strcmp(k, "radialblur") ||
                 !strcmp(k, "gblur") || !strcmp(k, "gaussianblur") ||
                 !strcmp(k, "vswirl") || !strcmp(k, "vwave") || !strcmp(k, "deform") ||
                 !strcmp(k, "spherize") || !strcmp(k, "vpinch") || !strcmp(k, "cookie") ||
                 !strcmp(k, "gradient") || !strcmp(k, "hsl")) {
            applies = vis;
            char b[2048];
            snprintf(b, sizeof b, "%s:%s", k, v);
            ok = fx_parse(P, ln, &c, b);
        }
        else if (!strcmp(k, "blend")) {
            applies = vis; ok = 0;
            for (int b = 0; BLENDS[b]; b++) if (!strcmp(v, BLENDS[b])) ok = 1;
            if (ok) snprintf(c.blend, sizeof c.blend, "%s", v);
            else { perr(P, ln, "blend '%s' is not one of: normal addition subtract multiply screen overlay difference lighten darken softlight hardlight divide dodge burn exclusion", v); continue; }
        }
        else if (!strcmp(k, "win")) { applies = kind == K_VIDEO; ok = parse_list(v, c.win, 4, 5) > 0; c.has_win = ok; }
        else if (!strcmp(k, "win2")) { applies = kind == K_VIDEO; ok = parse_list(v, c.win2, 4, 5) > 0; c.has_win2 = ok; }
        else if (!strcmp(k, "src")) {
            applies = kind == K_VIDEO; char xx;
            ok = sscanf(v, "%d%c%d", &c.srcw, &xx, &c.srch) == 3 && (xx == 'x' || xx == 'X') && c.srcw >= 2 && c.srch >= 2;
        }
        else if (!strcmp(k, "wint")) { applies = kind == K_VIDEO; ok = parse_time(v, &c.wint) && c.wint > 0; }
        else if (!strcmp(k, "size")) { applies = kind == K_TEXT; ok = parse_num(v, &c.size) && c.size >= 4; }
        else if (!strcmp(k, "font")) { applies = kind == K_TEXT; snprintf(c.font, sizeof c.font, "%s", v); }
        else if (!strcmp(k, "align")) {
            applies = kind == K_TEXT;
            if (!strcmp(v, "left")) c.text_align = 1;
            else if (!strcmp(v, "right")) c.text_align = 2;
            else if (!strcmp(v, "center")) c.text_align = 0;
            else ok = 0;
        }
        else if (!strcmp(k, "valign")) {
            applies = kind == K_TEXT;
            if (!strcmp(v, "top")) c.text_valign = 1;
            else if (!strcmp(v, "bottom")) c.text_valign = 2;
            else if (!strcmp(v, "center") || !strcmp(v, "middle")) c.text_valign = 0;
            else ok = 0;
        }
        else if (!strcmp(k, "color")) { applies = kind == K_TEXT || kind == K_NOISE; snprintf(c.color, sizeof c.color, "%s", v); }
        else { perr(P, ln, "unknown option '%s' for %s %s clip", k, kw[0] == 'a' ? "an" : "a", kw); continue; }
        if (!applies) { perr(P, ln, "option '%s' does not apply to %s %s clip", k, kw[0] == 'a' ? "an" : "a", kw); continue; }
        if (!ok) perr(P, ln, "bad value for %s: '%s'", k, v);
    }
    if (c.has_win) {
        if (c.win[2] < 1 || c.win[3] < 1) perr(P, ln, "win width/height must be >= 1");
        if (!c.has_win2) memcpy(c.win2, c.win, sizeof c.win);
        if (c.has_win2 && (c.win2[2] < 1 || c.win2[3] < 1)) perr(P, ln, "win2 width/height must be >= 1");
    } else if (c.has_win2) perr(P, ln, "win2 needs win (the starting window)");
    if (c.fadein > c.len) c.fadein = c.len;
    if (c.fadeout > c.len) c.fadeout = c.len;
    add_clip(P, &c);
    if (both) {
        Clip a = c;
        a.kind = K_AUDIO;
        add_clip(P, &a);
    }
}

static int load_project(Project *P, const char *file, const char *music)
{
    memset(P, 0, sizeof *P);
    P->W = 1280; P->H = 720; P->fps = 25; P->ar = 44100; P->rubberband = 0;
    strcpy(P->bg, "black");
    snprintf(P->file, sizeof P->file, "%s", file);
    const char *sl = strrchr(file, '/');
    if (sl) snprintf(P->dir, sizeof P->dir, "%.*s", (int)(sl - file), file);
    FILE *f = fopen(file, "r");
    if (!f) { fprintf(stderr, "tved: can't open %s: %s\n", file, strerror(errno)); return 0; }
    char line[8192];
    int ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        size_t L = strlen(line);
        if (L == sizeof line - 1 && line[L - 1] != '\n') { perr(P, ln, "line too long"); break; }
        char *t[MAXTOK];
        int bad;
        int n = tokenize(line, t, MAXTOK, &bad);
        if (bad == 1) { perr(P, ln, "too many words on one line"); continue; }
        if (bad == 2) { perr(P, ln, "a \"quote\" is not closed"); continue; }
        if (n == 0) continue;
        const char *k = t[0];
        if (!strcmp(k, "size")) {
            int w, h; char x;
            if (n != 2 || sscanf(t[1], "%d%c%d", &w, &x, &h) != 3 || (x != 'x' && x != 'X') || w < 16 || h < 16)
                perr(P, ln, "size should look like 1280x720");
            else { P->W = w & ~1; P->H = h & ~1; }
        } else if (!strcmp(k, "fps")) {
            if (n != 2 || !parse_num(t[1], &P->fps) || P->fps <= 0 || P->fps > 240) perr(P, ln, "fps should be a number like 25");
        } else if (!strcmp(k, "rate")) {
            double r;
            if (n != 2 || !parse_num(t[1], &r) || r < 8000 || r > 192000) perr(P, ln, "rate should be a sample rate like 44100");
            else P->ar = (int)r;
        } else if (!strcmp(k, "font")) {
            if (n != 2) perr(P, ln, "font needs one file name");
            else resolve_path(P, t[1], P->font, sizeof P->font);
        } else if (!strcmp(k, "pitch")) {
            if (n != 2 || (strcmp(t[1], "rubberband") && strcmp(t[1], "resample")))
                perr(P, ln, "pitch should be 'rubberband' (better) or 'resample' (faster)");
            else P->rubberband = !strcmp(t[1], "rubberband");
        } else if (!strcmp(k, "background")) {
            if (n != 2) perr(P, ln, "background needs one colour");
            else snprintf(P->bg, sizeof P->bg, "%s", t[1]);
        } else if (!strcmp(k, "length")) {
            if (n != 2 || !parse_time(t[1], &P->length) || P->length <= 0) perr(P, ln, "length should be a time");
        } else if (!strcmp(k, "media")) {
            if (n != 3) { perr(P, ln, "media needs: media NAME FILE"); continue; }
            if (find_media(P, t[1]) >= 0) { perr(P, ln, "media '%s' is defined twice", t[1]); continue; }
            P->m = xrealloc(P->m, sizeof(Media) * (size_t)(P->nm + 1));
            Media *m = &P->m[P->nm++];
            memset(m, 0, sizeof *m);
            snprintf(m->name, sizeof m->name, "%s", t[1]);
            resolve_path(P, t[2], m->path, sizeof m->path);
            m->line = ln; m->dur = -1;
        } else if (!strcmp(k, "outputfx") || !strcmp(k, "fxout") ||
                   !strncmp(k, "outputfx=", 9) || !strncmp(k, "fxout=", 6)) {
            const char *spec = NULL;
            if (!strncmp(k, "outputfx=", 9)) spec = k + 9;
            else if (!strncmp(k, "fxout=", 6)) spec = k + 6;
            else if (n == 2) spec = t[1];
            if (!spec || !*spec) { perr(P, ln, "outputfx needs one effect, like outputfx \"tv:1\""); continue; }
            Clip tmp;
            memset(&tmp, 0, sizeof tmp);
            tmp.kind = K_VIDEO;
            if (fx_parse(P, ln, &tmp, spec) && tmp.nfx > 0) {
                P->gfx = xrealloc(P->gfx, sizeof(Fx) * (size_t)(P->ngfx + 1));
                P->gfx[P->ngfx++] = tmp.fx[0];
            }
            free(tmp.fx);
        } else {
            parse_clip(P, ln, t, n);
        }
    }
    fclose(f);
    if (music && *music) {
        char mp[2048];
        abs_path(music, mp, sizeof mp);
        for (int i = 0; i < P->nm; i++)
            if (is_music_path(P->m[i].path)) snprintf(P->m[i].path, sizeof P->m[i].path, "%s", mp);
    }
    if (P->font[0] && access(P->font, R_OK) != 0) perr(P, 0, "font file not found: %s", P->font);
    for (int i = 0; i < P->nm; i++) {
        if (access(P->m[i].path, R_OK) != 0) perr(P, P->m[i].line, "media file not found: %s", P->m[i].path);
        else if (!P->m[i].used) pwarn(P, P->m[i].line, "media '%s' is never used", P->m[i].name);
    }
    if (P->nc == 0 && !P->errors) perr(P, 0, "the project has no clips");
    return P->errors == 0;
}

/* --------------------------------------------------- probing and checking */

static void probe(Project *P, Media *m)
{
    if (m->probed) return;
    m->probed = 1;
    Str cmd = {0};
    sa(&cmd, "ffprobe -v error -show_entries format=duration:stream=codec_type,width,height -of default=nw=1 ");
    shq(&cmd, m->path);
    sa(&cmd, " 2>/dev/null");
    FILE *f = popen(cmd.s, "r");
    sfree(&cmd);
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "codec_type=video", 16)) m->has_v = 1;
        else if (!strncmp(line, "codec_type=audio", 16)) m->has_a = 1;
        else if (!strncmp(line, "width=", 6) && !m->w) m->w = atoi(line + 6);
        else if (!strncmp(line, "height=", 7) && !m->h) m->h = atoi(line + 7);
        else if (!strncmp(line, "duration=", 9)) {
            double d;
            line[strcspn(line, "\r\n")] = 0;
            if (parse_num(line + 9, &d)) m->dur = d;
        }
    }
    if (pclose(f) != 0 && !m->has_v && !m->has_a) {
        m->probed = 2;   /* ffprobe missing or failed: don't judge */
        m->has_v = m->has_a = 1;
    }
    if (is_image(m->path)) { m->has_v = 1; m->dur = -1; }
    (void)P;
}

static double project_end(Project *P)
{
    double e = 0;
    for (int i = 0; i < P->nc; i++) if (P->c[i].start + P->c[i].len > e) e = P->c[i].start + P->c[i].len;
    if (P->length > 0) e = P->length;
    return ceil(e * P->fps - 1e-3) / P->fps;
}

static void loop_summary(Project *P);

/* Pan/Crop windows are stored in the source's pixel frame.  Importers know that
 * size when they write win=..., but a project can also be hand-edited.  Fill it
 * from the probed media so the renderer never divides by a zero source size. */
static void fix_win_src(Project *P)
{
    for (int i = 0; i < P->nc; i++) {
        Clip *c = &P->c[i];
        if (!c->has_win || (c->srcw >= 2 && c->srch >= 2) || c->media < 0) continue;
        Media *m = &P->m[c->media];
        if (m->w > 0 && m->h > 0) { c->srcw = m->w; c->srch = m->h; }
    }
}

/* Checks that need the media files (or that only make sense on a complete project). */
static void deep_check(Project *P, int verbose_overlap)
{
    for (int i = 0; i < P->nm; i++)
        if (P->m[i].used && access(P->m[i].path, R_OK) == 0) probe(P, &P->m[i]);
    fix_win_src(P);
    for (int i = 0; i < P->nc; i++) {
        Clip *c = &P->c[i];
        if ((c->kind == K_VIDEO || c->kind == K_AUDIO) && c->media >= 0 && P->m[c->media].probed) {
            Media *m = &P->m[c->media];
            if (c->kind == K_VIDEO && !m->has_v) perr(P, c->line, "'%s' has no video stream", m->name);
            if (c->kind == K_VIDEO && c->has_win && !c->srcw) {
                if (m->w > 0 && m->h > 0) { c->srcw = m->w; c->srch = m->h; }
                else perr(P, c->line, "win needs the source size: add src=WIDTHxHEIGHT");
            }
            if (c->kind == K_AUDIO && !m->has_a) perr(P, c->line, "'%s' has no audio stream (use 'video' instead of 'av')", m->name);
            double need = c->in + c->len * c->speed;
            if (m->dur > 0 && need > m->dur + 0.02) {   /* reported once per file, below */
                if (!m->loops++) m->loop_line = c->line;
                if (need > m->loop_max) m->loop_max = need;
            }
        }
        if (c->kind != K_AUDIO && c->kind != K_TEXT) {
            double w = c->w ? c->w : P->W, h = c->h ? c->h : P->H;
            if (c->x >= P->W || c->y >= P->H || c->x + w <= 0 || c->y + h <= 0)
                pwarn(P, c->line, "the clip is completely outside the %dx%d frame", P->W, P->H);
            if (strcmp(c->blend, "normal") && c->kind == K_VIDEO)
                perr(P, c->line, "blend=%s only works on color/noise clips", c->blend);
        }
        if (P->length > 0 && c->start >= P->length)
            pwarn(P, c->line, "starts at %.3f s, after the project length %.3f s (never shown)", c->start, P->length);
        /* same-track overlap: the later line simply sits on top, but it's usually a mistake */
        for (int j = 0; j < i && verbose_overlap; j++) {
            Clip *o = &P->c[j];
            if (o->track != c->track || (o->kind == K_AUDIO) != (c->kind == K_AUDIO)) continue;
            if (o->line == c->line) continue;
            double a = fmax(o->start, c->start), b = fmin(o->start + o->len, c->start + c->len);
            if (b - a > 0.0005)
                pwarn(P, c->line, "overlaps line %d on %s track %d for %.3f s", o->line,
                      c->kind == K_AUDIO ? "audio" : "video", c->track, b - a);
        }
    }
    loop_summary(P);
}

static void loop_summary(Project *P)
{
    for (int i = 0; i < P->nm; i++) {
        Media *m = &P->m[i];
        if (m->loops)
            pwarn(P, m->loop_line, "%d clip(s) use %s past its end (up to %.2f s; it is %.2f s long): they loop it",
                  m->loops, m->name, m->loop_max, m->dur);
        m->loops = 0; m->loop_max = 0;
    }
}

static int cmp_vis(const void *a, const void *b)
{
    const Clip *x = *(Clip *const *)a, *y = *(Clip *const *)b;
    if (x->track != y->track) return x->track - y->track;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return x->line - y->line;
}

static void print_table(Project *P)
{
    printf("%dx%d  %g fps  %d Hz  length %.3f s  pitch=%s\n", P->W, P->H, P->fps, P->ar,
           project_end(P), P->rubberband ? "rubberband" : "resample");
    for (int i = 0; i < P->nm; i++) {
        Media *m = &P->m[i];
        printf("media %-14s %s", m->name, m->path);
        if (m->probed == 1) printf("  [%s%s%s, %.3f s]", m->has_v ? "video" : "", m->has_v && m->has_a ? "+" : "",
                                   m->has_a ? "audio" : "", m->dur);
        printf("\n");
    }
    if (P->ngfx) {
        printf("video output FX:");
        for (int i = 0; i < P->ngfx; i++) printf(" %s", P->gfx[i].name[0] ? P->gfx[i].name : "effect");
        printf("\n");
    }
    printf("\n%-5s %-5s %3s %9s %9s  %-14s %s\n", "line", "kind", "trk", "start", "end", "source", "details");
    Clip **v = malloc(sizeof(Clip *) * (size_t)P->nc);
    for (int i = 0; i < P->nc; i++) v[i] = &P->c[i];
    qsort(v, (size_t)P->nc, sizeof *v, cmp_vis);
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < P->nc; i++) {
            Clip *c = v[i];
            if ((c->kind == K_AUDIO) != pass) continue;
            char src[64];
            if (c->kind == K_VIDEO || c->kind == K_AUDIO) snprintf(src, sizeof src, "%.63s", c->media >= 0 ? P->m[c->media].name : "?");
            else if (c->kind == K_TEXT) snprintf(src, sizeof src, "\"%.11s\"", c->text);
            else snprintf(src, sizeof src, "%.63s", c->kind == K_COLOR ? c->color : "noise");
            printf("%-5d %-5s %3d %9.3f %9.3f  %-14s", c->line, KNAME[c->kind], c->track, c->start, c->start + c->len, src);
            if (c->kind == K_VIDEO || c->kind == K_AUDIO)
                printf(" src %.3f-%.3f", c->in, c->in + c->len * c->speed);
            if (c->speed != 1) printf(" speed %g", c->speed);
            if (c->reverse) printf(" reverse");
            if (c->pitch) printf(" pitch %+g", c->pitch);
            if (c->vol != 1) printf(" vol %g", c->vol);
            if (c->has_rect) printf(" at %g,%g %gx%g", c->x, c->y, c->w ? c->w : P->W, c->h ? c->h : P->H);
            if (c->has_win) {
                if (c->srcw) printf(" src %dx%d", c->srcw, c->srch);
                printf(" win %g,%g %gx%g", c->win[0], c->win[1], c->win[2], c->win[3]);
                if (c->has_win2) printf("->%g,%g %gx%g", c->win2[0], c->win2[1], c->win2[2], c->win2[3]);
            }
            if (c->flip) printf(" flip=%s", c->flip == 1 ? "h" : c->flip == 2 ? "v" : "hv");
            if (c->hue) printf(" hue %g", c->hue);
            if (c->sat != 1) printf(" sat %g", c->sat);
            if (c->bright) printf(" bright %g", c->bright);
            if (c->contrast != 1) printf(" contrast %g", c->contrast);
            if (c->gray) printf(" gray");
            if (c->invert) printf(" invert");
            if (c->swirl) printf(" swirl %g,%g", c->swirl, c->swirl_r);
            if (c->pinch) printf(" bulge %g,%g", -c->pinch, c->pinch_r);
            if (c->blur) printf(" blur %g", c->blur);
            if (c->sharpen) printf(" sharpen %g", c->sharpen);
            if (c->pixelate) printf(" pixelate %d", c->pixelate);
            if (c->mirror) printf(" mirror=%s", c->mirror == 1 ? "left" : c->mirror == 2 ? "right" : c->mirror == 3 ? "top" : "bottom");
            if (c->edges) printf(" edges");
            if (c->has_shadow) printf(" shadow %g,%g,%g,%g", c->sh_dx, c->sh_dy, c->sh_blur, c->sh_op);
            if (c->fadein) printf(" fadein %g,%s", c->fadein, fade_curve_name(c->fadein_curve));
            if (c->fadeout) printf(" fadeout %g,%s", c->fadeout, fade_curve_name(c->fadeout_curve));
            if (c->nfx) printf(" fx %d", c->nfx);
            if (c->kind == K_AUDIO) {
                if (c->vib_f) printf(" vibrato %g,%g", c->vib_f, c->vib_d);
                if (c->trem_f) printf(" tremolo %g,%g", c->trem_f, c->trem_d);
                if (c->echo_ms) printf(" echo %g,%g", c->echo_ms, c->echo_decay);
                if (c->reverb) printf(" reverb %g", c->reverb);
                if (c->chorus) printf(" chorus");
                if (c->flanger) printf(" flanger");
                if (c->phaser) printf(" phaser");
                if (c->bass) printf(" bass %+g", c->bass);
                if (c->treble) printf(" treble %+g", c->treble);
                if (c->lowpass) printf(" lowpass %g", c->lowpass);
                if (c->highpass) printf(" highpass %g", c->highpass);
                if (c->crush) printf(" crush %g", c->crush);
                if (c->multipitch[0]) printf(" multipitch %s", c->multipitch);
                if (c->nvstfx) {
                    printf(" vstfx");
                    for (int v = 0; v < c->nvstfx; v++) printf("=%s", c->vstfx[v]);
                }
            }
            if (c->opacity != 1) printf(" opacity %g", c->opacity);
            if (strcmp(c->blend, "normal")) printf(" blend %s", c->blend);
            printf("\n");
        }
    free(v);
}

/* --------------------------------------------------------------- timeline */

static void draw_timeline(Project *P, int width)
{
    double T = project_end(P);
    if (T <= 0) T = 1;
    int cols = width - 12;
    if (cols < 10) cols = 10;
    int tmin = 1 << 30, tmax = -(1 << 30);
    for (int i = 0; i < P->nc; i++) {
        if (P->c[i].track < tmin) tmin = P->c[i].track;
        if (P->c[i].track > tmax) tmax = P->c[i].track;
    }
    char *row = malloc((size_t)cols + 1);
    /* ruler */
    printf("%11s", "");
    for (int x = 0; x < cols; x++) {
        double t = T * x / cols, t2 = T * (x + 1) / cols;
        double step = T > 120 ? 30 : T > 30 ? 10 : T > 8 ? 2 : 1;
        putchar(floor(t2 / step) > floor(t / step) || x == 0 ? '|' : ' ');
    }
    printf("  0..%.2fs\n", T);
    for (int pass = 0; pass < 2; pass++)
        for (int tr = tmax; tr >= tmin; tr--) {
            int any = 0;
            memset(row, '.', (size_t)cols);
            row[cols] = 0;
            for (int i = 0; i < P->nc; i++) {
                Clip *c = &P->c[i];
                if (c->track != tr || (c->kind == K_AUDIO) != pass) continue;
                any = 1;
                int a = (int)floor(c->start / T * cols), b = (int)ceil((c->start + c->len) / T * cols);
                if (b <= a) b = a + 1;
                char ch = c->kind == K_VIDEO ? 'V' : c->kind == K_AUDIO ? 'a' : c->kind == K_COLOR ? 'C' :
                          c->kind == K_NOISE ? 'N' : 'T';
                for (int x = a; x < b && x < cols; x++) if (x >= 0) row[x] = ch;
                if (b - a >= 3 && a >= 0 && a < cols) row[a] = '|';
            }
            /* '!' only where two clips really overlap in time (touching clips are fine) */
            for (int i = 0; i < P->nc; i++)
                for (int j = i + 1; j < P->nc; j++) {
                    Clip *c = &P->c[i], *d = &P->c[j];
                    if (c->track != tr || d->track != tr || (c->kind == K_AUDIO) != pass ||
                        (d->kind == K_AUDIO) != pass || c->line == d->line) continue;
                    double lo = fmax(c->start, d->start), hi = fmin(c->start + c->len, d->start + d->len);
                    if (hi - lo <= 0.0005) continue;
                    int a = (int)floor(lo / T * cols), b = (int)ceil(hi / T * cols);
                    for (int x = a; x < b && x < cols; x++) if (x >= 0) row[x] = '!';
                }
            if (any) printf("%-5s %4d  %s\n", pass ? "audio" : "video", tr, row);
        }
    printf("\nV video  a audio  C color  N noise  T text  | clip start  ! overlap on one track"
           "\nhigher video tracks are drawn on top\n");
    free(row);
}

/* Min/Max structuring element: a solid or circular PGM the size of the VEGAS group. */
static int fx_minmax_struct(const char *dir, int w, int h, const Fx *e, char *path, size_t n)
{
    int hw = (int)lround(fx_clamp(e->p[0], 0.01, 1) * w);
    int hh = (int)lround(fx_clamp(e->p[1], 0.01, 1) * h);
    if (hw < 3) hw = 3;
    if (hh < 3) hh = 3;
    if (!(hw & 1)) hw++;
    if (!(hh & 1)) hh++;
    snprintf(path, n, "%s/minmax_%dx%d_%d.pgm", dir, hw, hh, e->ip[1] ? 1 : 0);
    if (access(path, R_OK) == 0) return 1;
    FILE *fp = fopen(path, "wb");
    if (!fp) return 0;
    fprintf(fp, "P5\n%d %d\n255\n", hw, hh);
    double rx = hw * 0.5, ry = hh * 0.5;
    for (int y = 0; y < hh; y++)
        for (int x = 0; x < hw; x++) {
            int v = 255;
            if (e->ip[1]) {
                double dx = (x + 0.5 - rx) / rx, dy = (y + 0.5 - ry) / ry;
                v = dx * dx + dy * dy <= 1.0 ? 255 : 0;
            }
            fputc(v, fp);
        }
    fclose(fp);
    return 1;
}

/* -------------------------------------------------------------- rendering */

typedef struct {
    const char *out, *vcodec, *preset, *vb, *ab, *music;
    int crf, W, H, jobs, keep, print_only, quiet, no_audio, scale_given, shared;
    double from, to, chunk;
    char mpdir[PATH_MAX];             /* temporary processed multipitch audio */
} Opt;

static const char *font_fallback(const char *name);

static int g_newfc = -1;   /* ffmpeg >= 7: use -/filter_complex FILE */
static int g_multipitch_enabled = 0;
static char g_multipitch_bin[PATH_MAX];

static void detect_ffmpeg(void)
{
    if (g_newfc >= 0) return;
    g_newfc = 0;
    FILE *f = popen("ffmpeg -hide_banner -version 2>/dev/null", "r");
    if (!f) return;
    char line[256];
    if (fgets(line, sizeof line, f)) {
        const char *p = strstr(line, "version ");
        if (p) {
            p += 8;
            if (*p == 'n') p++;
            if (isdigit((unsigned char)*p) && atoi(p) >= 7) g_newfc = 1;
        }
    }
    while (fgets(line, sizeof line, f)) {}
    pclose(f);
}

static int mp_cache_dir(char *out, size_t n)
{
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && *xdg) { snprintf(out, n, "%s/tved", xdg); return 1; }
    const char *home = getenv("HOME");
    if (home && *home) { snprintf(out, n, "%s/.cache/tved", home); return 1; }
    snprintf(out, n, "/tmp/tved-cache-%ld", (long)getuid());
    return 1;
}

static int mp_mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    size_t len = strlen(tmp);
    if (!len) return 0;
    for (size_t i = 1; i <= len; i++) {
        if (tmp[i] == '/' || tmp[i] == 0) {
            char c = tmp[i];
            tmp[i] = 0;
            if (tmp[0] && mkdir(tmp, 0755) != 0 && errno != EEXIST) return 0;
            tmp[i] = c;
        }
    }
    return 1;
}

static int mp_executable(const char *p)
{
    if (!p || !*p) return 0;
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode) && access(p, X_OK) == 0;
}

static int mp_find_cmd(const char *name, char *out, size_t n)
{
    const char *path = getenv("PATH");
    if (!path) return 0;
    for (const char *p = path;;) {
        const char *q = strchr(p, ':');
        size_t len = q ? (size_t)(q - p) : strlen(p);
        char cand[PATH_MAX];
        if (len == 0) snprintf(cand, sizeof cand, "./%s", name);
        else snprintf(cand, sizeof cand, "%.*s/%s", (int)len, p, name);
        if (mp_executable(cand)) {
            snprintf(out, n, "%s", cand);
            return 1;
        }
        if (!q) break;
        p = q + 1;
    }
    return 0;
}

static int find_multipitch(void)
{
    if (g_multipitch_bin[0]) return 1;
    char cand[PATH_MAX];
    const char *env = getenv("TVED_MULTIPITCH");
    if (mp_executable(env)) {
        snprintf(g_multipitch_bin, sizeof g_multipitch_bin, "%s", env);
        return 1;
    }

    const char *path = getenv("PATH");
    if (path) {
        for (const char *p = path;;) {
            const char *q = strchr(p, ':');
            size_t n = q ? (size_t)(q - p) : strlen(p);
            char dir[PATH_MAX];
            if (n == 0) snprintf(dir, sizeof dir, ".");
            else snprintf(dir, sizeof dir, "%.*s", (int)n, p);
            snprintf(cand, sizeof cand, "%s/multipitch", dir);
            if (mp_executable(cand)) {
                snprintf(g_multipitch_bin, sizeof g_multipitch_bin, "%s", cand);
                return 1;
            }
            if (!q) break;
            p = q + 1;
        }
    }

    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = 0;
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = 0;
            snprintf(cand, sizeof cand, "%s/multipitch", exe);
            if (mp_executable(cand)) {
                snprintf(g_multipitch_bin, sizeof g_multipitch_bin, "%s", cand);
                return 1;
            }
        }
    }

    char cache[PATH_MAX];
    if (mp_cache_dir(cache, sizeof cache)) {
        snprintf(cand, sizeof cand, "%s/multipitch", cache);
        if (mp_executable(cand)) {
            snprintf(g_multipitch_bin, sizeof g_multipitch_bin, "%s", cand);
            return 1;
        }
    }

    const char *home = getenv("HOME");
    if (home) {
        static const char *rels[] = {
            "IronVideo/editor/multipitch", "IronVideo/multipitch",
            "tved/multipitch", ".local/bin/multipitch", "multipitch", NULL
        };
        for (int i = 0; rels[i]; i++) {
            snprintf(cand, sizeof cand, "%s/%s", home, rels[i]);
            if (mp_executable(cand)) {
                snprintf(g_multipitch_bin, sizeof g_multipitch_bin, "%s", cand);
                return 1;
            }
        }
    }

    static const char *fixed[] = { "./multipitch", "/usr/local/bin/multipitch", "/usr/bin/multipitch",
                                   "/opt/multipitch", NULL };
    for (int i = 0; fixed[i]; i++)
        if (mp_executable(fixed[i])) {
            snprintf(g_multipitch_bin, sizeof g_multipitch_bin, "%s", fixed[i]);
            return 1;
        }
    return 0;
}

static int parse_multipitch_list(const char *s, char *out, size_t n)
{
    char buf[512];
    snprintf(buf, sizeof buf, "%s", s);
    int count = 0;
    size_t used = 0;
    out[0] = 0;
    for (char *t = strtok(buf, ",; \t"); t; t = strtok(NULL, ",; \t")) {
        double v;
        if (!parse_num(t, &v) || fabs(v) > 60 || count >= 32) return 0;
        int w = snprintf(out + used, n - used, "%s%.9g", count ? "," : "", v);
        if (w < 0 || used + (size_t)w >= n) return 0;
        used += (size_t)w;
        count++;
    }
    return count > 0;
}

static double audio_key_at(const double *t, const double *v, int n, double x)
{
    if (n <= 0) return 0;
    if (x <= t[0]) return v[0];
    if (x >= t[n - 1]) return v[n - 1];
    int i = 0;
    while (i + 1 < n && t[i + 1] < x) i++;
    double d = t[i + 1] - t[i];
    return d < 1e-9 ? v[i + 1] : v[i] + (v[i + 1] - v[i]) * ((x - t[i]) / d);
}

static void audio_vol_expr(Str *b, const Clip *c, double skip)
{
    char tv[96];
    snprintf(tv, sizeof tv, "(t+%.9f)", skip);
    Str x = {0};
    sa(&x, "%.8f", c->vol_v[c->nvolk - 1] * c->vol);
    for (int i = c->nvolk - 2; i >= 0; i--) {
        double a = c->vol_t[i], d = c->vol_t[i + 1] - c->vol_t[i];
        Str y = {0};
        sa(&y, "if(lt(%s,%.8f),%.8f+(%.8f-%.8f)*((%s-%.8f)/%.8f),%s)",
           tv, c->vol_t[i + 1], c->vol_v[i] * c->vol, c->vol_v[i + 1] * c->vol,
           c->vol_v[i] * c->vol, tv, a, d < 1e-9 ? 1e-9 : d, x.s);
        sfree(&x); x = y;
    }
    sa(b, "clip(%s,0,64)", x.s);
    sfree(&x);
}

static void atempo(Str *f, double r)
{
    while (r > 2.0) { sa(f, ",atempo=2.0"); r /= 2.0; }
    while (r < 0.5) { sa(f, ",atempo=0.5"); r /= 0.5; }
    if (fabs(r - 1) > 1e-6) sa(f, ",atempo=%.6f", r);
}

static int audio_media_of(const Clip *c)
{
    return c->audio_media_override >= 0 ? c->audio_media_override : c->media;
}

static int cut(const Clip *c, double t0, double t1, double *rel, double *in, double *ln, double *skip)
{
    double s = c->start, e = c->start + c->len, lo = fmax(s, t0), hi = fmin(e, t1);
    if (hi - lo < 0.0005) return 0;
    *rel = lo - t0; *ln = hi - lo; *skip = lo - s; *in = c->in + (lo - s) * c->speed;
    return 1;
}

/* The piece of clip c inside [t0,t1) in whole output frames: it covers chunk frames R..R+N-1, and
 * its first frame is `skip` seconds into the clip. Everything is counted from the clip's own
 * (snapped) first frame, so a clip split across chunks shows exactly the frames it would whole. */
static int frames(const Clip *c, double t0, double t1, double fps, double *in, double *skip, long *R, long *N)
{
    long T0 = lround(t0 * fps), T1 = lround(t1 * fps);
    long S = lround(c->start * fps), E = lround((c->start + c->len) * fps);
    long a = S > T0 ? S : T0, b = E < T1 ? E : T1;
    if (b <= a) return 0;
    *R = a - T0; *N = b - a;
    *skip = (double)(a - S) / fps;
    *in = c->in + *skip * c->speed;
    return 1;
}

static int even(double v) { int i = (int)lround(v / 2) * 2; return i < 2 ? 2 : i; }

/* lerp between p and q over the clip's own time: p + (q-p)*min(1,(t+skip)/T) */
static void lerp(Str *b, double p, double q, double skip, double T)
{
    sa(b, "(%.5f+(%.5f)*min(1,(t+%.6f)/%.6f))", p, q - p, skip, T);
}

/* Write the remap tables for a swirl (16-bit PGM: for each output pixel, which source pixel
 * to take). The twist is `deg` at the centre and fades smoothly to 0 at `rad` (1 = the circle
 * touching the shorter edge). Made once per size/setting; ffmpeg's remap then runs fast. */
static int swirl_maps(const char *dir, int w, int h, double deg, double rad, double pinch, double prad,
                      char *xp, char *yp, size_t n)
{
    snprintf(xp, n, "%s/warp_%dx%d_%g_%g_%g_%g_x.pgm", dir, w, h, deg, rad, pinch, prad);
    snprintf(yp, n, "%s/warp_%dx%d_%g_%g_%g_%g_y.pgm", dir, w, h, deg, rad, pinch, prad);
    if (access(xp, R_OK) == 0 && access(yp, R_OK) == 0) return 1;
    FILE *fx = fopen(xp, "wb"), *fy = fopen(yp, "wb");
    if (!fx || !fy) {
        fprintf(stderr, "tved: can't write swirl maps in %s\n", dir);
        if (fx) fclose(fx);
        if (fy) fclose(fy);
        return 0;
    }
    fprintf(fx, "P5\n%d %d\n65535\n", w, h);
    fprintf(fy, "P5\n%d %d\n65535\n", w, h);
    double cx = (w - 1) / 2.0, cy = (h - 1) / 2.0, R = rad * (w < h ? w : h) / 2.0, a = deg * M_PI / 180;
    double RP = prad * (w < h ? w : h) / 2.0, pw = pow(2, -1.3 * pinch); /* pinch > 0: pw < 1; +-1 strong but clean */
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double dx = x - cx, dy = y - cy, r = sqrt(dx * dx + dy * dy), sx, sy;
            if (r < R && deg != 0) {      /* swirl: turn by an angle that fades out at R */
                double t = a * (1 - r / R) * (1 - r / R), ux = dx * cos(t) - dy * sin(t), uy = dx * sin(t) + dy * cos(t);
                dx = ux; dy = uy;
            }
            r = sqrt(dx * dx + dy * dy);
            if (r < RP && r > 0 && pinch != 0) {   /* pinch / fisheye: take pixels from further out / in */
                double k = RP * pow(r / RP, pw) / r;
                dx *= k; dy *= k;
            }
            sx = cx + dx; sy = cy + dy;
            long ix = lround(sx), iy = lround(sy);
            if (ix < 0) ix = 0;
            if (ix > w - 1) ix = w - 1;
            if (iy < 0) iy = 0;
            if (iy > h - 1) iy = h - 1;
            fputc((int)(ix >> 8), fx); fputc((int)(ix & 255), fx);
            fputc((int)(iy >> 8), fy); fputc((int)(iy & 255), fy);
        }
    fclose(fx);
    fclose(fy);
    return 1;
}

/* OFX parameter extraction (ported from VegPlayer) */
static uint32_t rd32(const uint8_t *p);
static uint64_t rd64(const uint8_t *p);
static double rdd(const uint8_t *p);
static void u16_to_utf8(const uint8_t *p, size_t nbytes, char *out, size_t outsz);
typedef struct { char name[64]; double v[4]; int nv; int nk; float kt[8], kv[8]; int ki[8];
                 const uint8_t *raw; uint32_t rawlen; } OfxParam;
static int ofx_params(const uint8_t *b, size_t bl, char *id, size_t idsz, char *preset, size_t presetsz, OfxParam *out, int maxp)
{
    if (bl < 0x30) return 0;
    uint32_t idl = rd32(b + 0x28), prl = rd32(b + 0x2c);
    if (idl > 512 || prl > 512 || (size_t)(0x30 + idl + prl + 8) > bl) return 0;
    /* u16 to utf8 for id and preset name */
    u16_to_utf8(b + 0x30, idl, id, idsz);
    if (preset && presetsz) u16_to_utf8(b + 0x30 + idl, prl, preset, presetsz);
    size_t q = 0x30 + idl + prl;
    if (q + 8 > bl) return 0;
    uint32_t count = rd32(b + q + 4);
    q += 8;
    int np = 0;
    for (uint32_t i = 0; i < count && q + 8 <= bl && np < maxp; i++) {
        uint32_t vs = rd32(b + q), nl = rd32(b + q + 4);
        if (nl > 256 || vs > 65536 || q + 8 + nl + vs > bl) break;
        OfxParam *pr = &out[np++];
        memset(pr, 0, sizeof *pr);
        u16_to_utf8(b + q + 8, nl, pr->name, sizeof pr->name);
        const uint8_t *v = b + q + 8 + nl;
        pr->raw = v; pr->rawlen = vs;
        if (vs == 8) { pr->v[0] = (double)(int32_t)rd32(v); pr->nv = 1; }
        else if (vs >= 12 + 52 && (vs - 12) % 52 == 0 && rd32(v + 8) == (vs - 12) / 52) {
            /* animated: the value, u32 key count, then per key: double time (frames),
             * u32 interpolation (stored keyframe type + 1), double value, four handle doubles */
            pr->v[0] = rdd(v); pr->nv = 1;
            uint32_t n = rd32(v + 8);
            for (uint32_t k = 0; k < n && k < 8; k++) {
                const uint8_t *r = v + 12 + k * 52;
                pr->kt[k] = (float)rdd(r); pr->ki[k] = (int)rd32(r + 8); pr->kv[k] = (float)rdd(r + 12);
                pr->nk++;
            }
        }
        else for (uint32_t k = 0; k + 8 <= vs && pr->nv < 4; k += 8) pr->v[pr->nv++] = rdd(v + k);
        q += 8 + nl + vs;
    }
    return np;
}

static int ci_contains(const char *h, const char *n)
{
    size_t nl = strlen(n);
    for (; *h; h++) {
        size_t k = 0;
        while (k < nl && h[k] && tolower((unsigned char)h[k]) == tolower((unsigned char)n[k])) k++;
        if (k == nl) return 1;
    }
    return 0;
}

static const OfxParam *ofx_find(const OfxParam *ps, int n, const char *name)
{
    for (int i = 0; i < n; i++) if (!strcmp(ps[i].name, name) || ci_contains(ps[i].name, name)) return &ps[i];
    return NULL;
}

static double ofx_get(const OfxParam *ps, int n, const char *name, double dflt)
{
    const OfxParam *p = ofx_find(ps, n, name);
    return p && p->nv ? p->v[0] : dflt;
}

static int b64val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t b64_decode(const char *s, uint8_t *out, size_t cap)
{
    unsigned acc = 0;
    int bits = 0;
    size_t n = 0;
    for (; *s; s++) {
        int v = b64val((unsigned char)*s);
        if (v < 0) continue;
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n < cap) out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return n;
}

/* ---- effect chain: point effects (colour) are folded into 3D LUTs, spatial ones become ffmpeg
 * filters or small precomputed remap masks. The formulas are VegPlayer's (fitted to VEGAS). */

static int fx_is_point(const Fx *f)
{
    switch (f->type) {
    case FXE_INVERT: case FXE_GRAY: case FXE_HSL: case FXE_SEPIA: case FXE_BRICON:
    case FXE_MATRIX: return f->ip[3] == 0;
    case FXE_LAB: case FXE_COLORCORR: case FXE_GRADIENT:
    case FXE_THRESHOLD: case FXE_SECCC: case FXE_CURVES: case FXE_LEVELS:
        return 1;
    default: return 0;
    }
}

static void fx_clamp3(double c[3])
{
    for (int i = 0; i < 3; i++) c[i] = fx_clamp(c[i], 0, 1);
}

static void fx_hsl_to_rgb(double h, double s, double l, double c[3])
{
    if (s < 1e-9) { c[0] = c[1] = c[2] = l; return; }
    double q = l < 0.5 ? l * (1 + s) : l + s - l * s;
    double p = 2 * l - q;
    double t[3] = { h + 1.0 / 3.0, h, h - 1.0 / 3.0 };
    for (int i = 0; i < 3; i++) {
        if (t[i] < 0) t[i] += 1;
        if (t[i] > 1) t[i] -= 1;
        if (t[i] < 1.0 / 6.0) c[i] = p + (q - p) * 6 * t[i];
        else if (t[i] < 0.5) c[i] = q;
        else if (t[i] < 2.0 / 3.0) c[i] = p + (q - p) * (2.0 / 3.0 - t[i]) * 6;
        else c[i] = p;
    }
}

static void fx_rgb_to_hsl(const double c[3], double *h, double *s, double *l)
{
    double mx = fmax(c[0], fmax(c[1], c[2])), mn = fmin(c[0], fmin(c[1], c[2]));
    *l = (mx + mn) / 2;
    if (mx - mn < 1e-12) { *h = *s = 0; return; }
    double d = mx - mn;
    *s = *l > 0.5 ? d / (2 - mx - mn) : d / (mx + mn);
    if (mx == c[0]) *h = (c[1] - c[2]) / d + (c[1] < c[2] ? 6 : 0);
    else if (mx == c[1]) *h = (c[2] - c[0]) / d + 2;
    else *h = (c[0] - c[1]) / d + 4;
    *h /= 6;
}

static double fx_smoothstep(double a, double b, double x)
{
    double t = fx_clamp((x - a) / (b - a > 1e-6 ? b - a : 1e-6), 0, 1);
    return t * t * (3 - 2 * t);
}

/* Monotone cubic (PCHIP) through a Color Curves point list. The .veg also
 * stores Bezier handle hints, but the x/y knots are the actual user shape and
 * are enough for a close match without guessing the unused handle fields. */
static double fx_curve_pchip(const Fx *f, int ch, double t)
{
    int n = f->ncurve[ch];
    const float *X = f->curve_x[ch], *Y = f->curve_y[ch];
    if (n <= 0) return t;
    if (n == 1) return Y[0];
    if (t <= X[0]) return Y[0];
    if (t >= X[n - 1]) return Y[n - 1];
    int k = 0;
    while (k + 1 < n && X[k + 1] < t) k++;
    double h = X[k + 1] - X[k];
    if (h < 1e-9) return Y[k];
    double s0 = (Y[k + 1] - Y[k]) / h;
    double m0 = s0, m1 = s0;
    if (n > 2) {
        double d[16];
        for (int i = 0; i + 1 < n; i++) d[i] = (Y[i + 1] - Y[i]) / fmax(X[i + 1] - X[i], 1e-9);
        if (k > 0) {
            double h1 = X[k] - X[k - 1], h2 = h;
            if (d[k - 1] * d[k] > 0)
                m0 = (2 * h1 + h2) / ((2 * h1 + h2) / d[k - 1] + h1 / d[k]);
            else m0 = 0;
        }
        if (k + 2 < n) {
            double h1 = h, h2 = X[k + 2] - X[k + 1];
            if (d[k] * d[k + 1] > 0)
                m1 = (h1 + 2 * h2) / (h1 / d[k] + (h1 + 2 * h2) / d[k + 1]);
            else m1 = 0;
        }
    }
    double u = (t - X[k]) / h;
    double u2 = u * u, u3 = u2 * u;
    return (2 * u3 - 3 * u2 + 1) * Y[k] + (u3 - 2 * u2 + u) * h * m0 +
           (-2 * u3 + 3 * u2) * Y[k + 1] + (u3 - u2) * h * m1;
}

/* VEGAS stores a cubic Bezier handle set per point: (inX,inY) points toward
 * the previous knot and (outX,outY) toward the next one, in 0..255 pixels. */
static double fx_curve_eval(const Fx *f, int ch, double t)
{
    int n = f->ncurve[ch];
    const float *X = f->curve_x[ch], *Y = f->curve_y[ch];
    if (n <= 0) return t;
    if (n == 1) return Y[0];
    if (!f->curve_hok[ch]) return fx_curve_pchip(f, ch, t);
    if (t <= X[0]) return Y[0];
    if (t >= X[n - 1]) return Y[n - 1];
    int k = 0;
    while (k + 1 < n && X[k + 1] < t) k++;
    double x0 = X[k], x1 = X[k + 1], y0 = Y[k], y1 = Y[k + 1];
    double c1x = x0 + f->curve_ox[ch][k], c1y = y0 + f->curve_oy[ch][k];
    double c2x = x1 + f->curve_ix[ch][k + 1], c2y = y1 + f->curve_iy[ch][k + 1];
    if (x1 - x0 < 1e-9 || !(x0 <= t && t <= x1)) return fx_curve_pchip(f, ch, t);
    double prev = -1;
    for (int j = 0; j <= 16; j++) {
        double uu = j / 16.0, vv = 1 - uu;
        double bx = vv * vv * vv * x0 + 3 * vv * vv * uu * c1x + 3 * vv * uu * uu * c2x + uu * uu * uu * x1;
        if (bx + 1e-6 < prev) return fx_curve_pchip(f, ch, t);
        prev = bx;
    }
    double lo = 0, hi = 1, u = 0;
    for (int i = 0; i < 32; i++) {
        u = (lo + hi) / 2;
        double v = 1 - u;
        double bx = v * v * v * x0 + 3 * v * v * u * c1x + 3 * v * u * u * c2x + u * u * u * x1;
        if (bx < t) lo = u; else hi = u;
    }
    double v = 1 - u;
    double by = v * v * v * y0 + 3 * v * v * u * c1y + 3 * v * u * u * c2y + u * u * u * y1;
    return fx_clamp(by, 0, 1);
}

/* one point effect on one RGB triple, exactly the shader's maths (clamped like saturate()) */
static void fx_point(const Fx *f, double c[3])
{
    double *p = (double *)f->p;
    switch (f->type) {
    case FXE_INVERT: {
        double a = p[0];
        for (int i = 0; i < 3; i++) c[i] = a + (1 - 2 * a) * c[i];
        break;
    }
    case FXE_GRAY: {
        double a = p[0], l = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
        for (int i = 0; i < 3; i++) c[i] = a * l + (1 - a) * c[i];
        break;
    }
    case FXE_HSL: {
        double h, s, l;
        fx_rgb_to_hsl(c, &h, &s, &l);
        h += p[0]; s = fx_clamp(s * p[1], 0, 1); l = fx_clamp(l * p[2], 0, 1);
        h -= floor(h);
        fx_hsl_to_rgb(h, s, l, c);
        break;
    }
    case FXE_SEPIA:
        if (f->ip[0]) {
            double sv = p[0], fall = p[1], d = fmin(1, 1.475 * sv), w0 = fmax(0, 1.427 * sv - 0.468);
            double avg = (c[0] + c[1] + c[2]) / 3;
            if (fall > 0) {
                double l = d * avg + (1 - d) * (0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2]);
                double w = w0 * fmax(0, 1 - l * fall / 0.578);
                for (int i = 0; i < 3; i++) c[i] = (1 - w) * l + w * p[2 + i];
            } else {
                for (int i = 0; i < 3; i++) c[i] = (1 - w0) * (d * avg + (1 - d) * c[i]) + w0 * p[2 + i];
            }
        } else {
            double a = p[0], k = 1 - a, S[3][3] = {
                { 0.393, 0.769, 0.189 }, { 0.349, 0.686, 0.168 }, { 0.272, 0.534, 0.131 } };
            double in[3] = { c[0], c[1], c[2] };
            for (int i = 0; i < 3; i++) c[i] = a * (S[i][0] * in[0] + S[i][1] * in[1] + S[i][2] * in[2]) + k * in[i];
        }
        break;
    case FXE_BRICON: {
        double k = 1 + p[1], b = 0.5 - 0.5 * k + p[0];
        for (int i = 0; i < 3; i++) c[i] = c[i] * k + b;
        break;
    }
    case FXE_MATRIX:
    case FXE_COLORCORR: {
        double in[4] = { c[0], c[1], c[2], 1 };
        for (int i = 0; i < 3; i++)
            c[i] = f->mtx[i * 4] * in[0] + f->mtx[i * 4 + 1] * in[1] + f->mtx[i * 4 + 2] * in[2] + f->mtx[i * 4 + 3] * in[3];
        break;
    }
    case FXE_LAB: {
        /* Vegas LAB Adjust, in real CIELAB (D65), not the YCbCr approximation. */
        double lin[3];
        for (int i = 0; i < 3; i++)
            lin[i] = c[i] <= 0.04045 ? c[i] / 12.92 : pow((c[i] + 0.055) / 1.055, 2.4);
        double X = lin[0] * 0.4124564 + lin[1] * 0.3575761 + lin[2] * 0.1804375;
        double Y = lin[0] * 0.2126729 + lin[1] * 0.7151522 + lin[2] * 0.0721750;
        double Z = lin[0] * 0.0193339 + lin[1] * 0.1191920 + lin[2] * 0.9503041;
        double fx = X / 0.95047, fy = Y, fz = Z / 1.08883;
        fx = fx > 0.008856 ? cbrt(fx) : 7.787 * fx + 16.0 / 116.0;
        fy = fy > 0.008856 ? cbrt(fy) : 7.787 * fy + 16.0 / 116.0;
        fz = fz > 0.008856 ? cbrt(fz) : 7.787 * fz + 16.0 / 116.0;
        double L = 116 * fy - 16, A = 500 * (fx - fy), B = 200 * (fy - fz);
        if (f->ip[0]) L = 100 - p[0] * L; else L *= p[0];
        L = fx_clamp(L, 0, 100);
        if (f->ip[1]) A = B = 0;
        A += p[1] * 128;
        B += p[2] * 128;
        fy = (L + 16) / 116;
        fx = A / 500 + fy;
        fz = fy - B / 200;
        double xr = fx * fx * fx, yr = fy * fy * fy, zr = fz * fz * fz;
        X = 0.95047 * (xr > 0.008856 ? xr : (fx - 16.0 / 116.0) / 7.787);
        Y = (yr > 0.008856 ? yr : (fy - 16.0 / 116.0) / 7.787);
        Z = 1.08883 * (zr > 0.008856 ? zr : (fz - 16.0 / 116.0) / 7.787);
        lin[0] = X * 3.2404542 + Y * -1.5371385 + Z * -0.4985314;
        lin[1] = X * -0.9692660 + Y * 1.8760108 + Z * 0.0415560;
        lin[2] = X * 0.0556434 + Y * -0.2040259 + Z * 1.0572252;
        for (int i = 0; i < 3; i++) {
            lin[i] = fx_clamp(lin[i], 0, 1);
            c[i] = lin[i] <= 0.0031308 ? 12.92 * lin[i] : 1.055 * pow(lin[i], 1.0 / 2.4) - 0.055;
        }
        break;
    }
    case FXE_GRADIENT: {
        double in[3] = { c[0], c[1], c[2] };
        double l = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2], g[3], ga = 1;
        int k = 0;
        while (k + 1 < f->nstops && f->stop_pos[k + 1] < l) k++;
        if (f->nstops < 1) { g[0] = g[1] = g[2] = l; ga = 1; }
        else if (l <= f->stop_pos[0] || f->nstops == 1) {
            for (int i = 0; i < 3; i++) g[i] = f->stop_rgb[0][i];
            ga = f->stop_a[0];
        }
        else if (k + 1 >= f->nstops) {
            for (int i = 0; i < 3; i++) g[i] = f->stop_rgb[f->nstops - 1][i];
            ga = f->stop_a[f->nstops - 1];
        }
        else {
            double span = f->stop_pos[k + 1] - f->stop_pos[k], u = span > 1e-6 ? (l - f->stop_pos[k]) / span : 1;
            for (int i = 0; i < 3; i++) g[i] = f->stop_rgb[k][i] + (f->stop_rgb[k + 1][i] - f->stop_rgb[k][i]) * u;
            ga = f->stop_a[k] + (f->stop_a[k + 1] - f->stop_a[k]) * u;
        }
        for (int i = 0; i < 3; i++) g[i] = fx_clamp(g[i], 0, 1);
        /* Flag-1 presets (Warm/Cool) are light overlays; the others replace the picture,
         * with the stop alpha blending them over the source. */
        if (f->ip[0]) for (int i = 0; i < 3; i++) g[i] = fx_clamp(in[i] + g[i], 0, 1);
        double amount = p[0];
        for (int i = 0; i < 3; i++) {
            double o = in[i] + (g[i] - in[i]) * ga;
            c[i] = in[i] + (o - in[i]) * amount;
        }
        break;
    }
    case FXE_LEVELS: {
        double lo = p[0], hi = p[1], out0 = p[2], out1 = p[3], gam = p[4];
        if (hi - lo < 1e-5) hi = lo + 1e-5;
        if (gam < 0.01) gam = 0.01;
        int ch = f->ip[0];
        for (int i = 0; i < 3; i++) {
            if (ch && ch != i + 1) continue;
            double v = fx_clamp((c[i] - lo) / (hi - lo), 0, 1);
            v = pow(v, 1.0 / gam);
            c[i] = out0 + v * (out1 - out0);
        }
        break;
    }
    case FXE_THRESHOLD:
        for (int i = 0; i < 3; i++) c[i] = c[i] >= p[0] ? 1 : 0;
        break;
    case FXE_CURVES:
        for (int i = 0; i < 3; i++) c[i] = fx_curve_eval(f, i, c[i]);
        for (int i = 0; i < 3; i++) c[i] = fx_curve_eval(f, 3, c[i]);
        break;
    case FXE_SECCC: {
        double y = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
        double cb = (c[2] - y) / 1.772, cr = (c[0] - y) / 1.402;
        double Y = y * 255;
        double m = fx_smoothstep(p[5] - p[7], p[5], Y) * (1 - fx_smoothstep(p[6], p[6] + p[7], Y));
        double hue = atan2(cr, cb) * 0.15915494;
        double dd = fabs(fmod(hue - p[8] / 360.0 + 0.5, 1.0) - 0.5);
        if (dd < 0) dd += 1;
        m *= 1 - fx_smoothstep(p[9] * 0.5 / 360.0, (p[9] * 0.5 + p[10]) / 360.0, dd);
        double th = p[0] * M_PI / 180.0, sat = p[1];
        double cb2 = cos(th) * sat * cb - sin(th) * sat * cr;
        double cr2 = sin(th) * sat * cb + cos(th) * sat * cr;
        double r = y + 1.402 * cr2, b = y + 1.772 * cb2;
        double g = (y - 0.299 * r - 0.114 * b) / 0.587;
        double n[3] = { r, g, b };
        for (int i = 0; i < 3; i++) n[i] = pow(fx_clamp(n[i], 0, 1), p[2] > 0.01 ? 1.0 / p[2] : 100) * p[3] + p[4];
        for (int i = 0; i < 3; i++) c[i] = c[i] + (fx_clamp(n[i], 0, 1) - c[i]) * fx_clamp(m, 0, 1);
        break;
    }
    case FXE_INVLUM: {
        double d = 1 - 2 * (0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2]);
        for (int i = 0; i < 3; i++) c[i] += d;
        break;
    }
    case FXE_PUNCH: {
        double a = p[0], k = 1 + 0.25 * a, sat = 1 + 0.35 * a;
        for (int i = 0; i < 3; i++) c[i] = (c[i] - 0.5) * k + 0.5;
        double l = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
        for (int i = 0; i < 3; i++) c[i] = l + (c[i] - l) * sat;
        break;
    }
    }
    fx_clamp3(c);
}

static uint64_t fx_hash(const Fx *fx, int n)
{
    uint64_t h = 1469598103934665603ULL;
    const unsigned char *b = (const unsigned char *)fx;
    size_t len = (size_t)n * sizeof(Fx);
    for (size_t i = 0; i < len; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}

/* Write a 33x33x33 .cube for a run of point effects. Cached by its hash (the render work dir lives
 * for all chunks, so a busy timeline writes each distinct chain once). */
static int fx_write_lut(const char *dir, Fx *run, int n, char *path, size_t pathn)
{
    uint64_t h = fx_hash(run, n);
    snprintf(path, pathn, "%s/lut_%016llx.cube", dir, (unsigned long long)h);
    if (access(path, R_OK) == 0) return 1;
    FILE *fp = fopen(path, "w");
    if (!fp) { fprintf(stderr, "tved: can't write LUT in %s\n", dir); return 0; }
    enum { N = 33 };
    fprintf(fp, "LUT_3D_SIZE %d\n", N);
    int changed = 0;
    for (int b = 0; b < N; b++)
        for (int g = 0; g < N; g++)
            for (int r = 0; r < N; r++) {
                double c[3] = { (double)r / (N - 1), (double)g / (N - 1), (double)b / (N - 1) };
                double in[3] = { c[0], c[1], c[2] };
                for (int k = 0; k < n; k++) fx_point(&run[k], c);
                if (fabs(c[0] - in[0]) + fabs(c[1] - in[1]) + fabs(c[2] - in[2]) > 1e-4) changed = 1;
                fprintf(fp, "%.6f %.6f %.6f\n", c[0], c[1], c[2]);
            }
    fclose(fp);
    if (!changed) { unlink(path); return 0; }
    return 1;
}

static void fx_label(char *b, size_t n, int lbl, int idx, const char *suf)
{
    snprintf(b, n, "fx%d_%d%s", lbl, idx, suf);
}

/* Precompute source-coordinate maps for the table-based warps (Deform and Radial Pixelate).
 * Values are 16-bit PGM pixels, as ffmpeg's remap wants; pixels whose source does not exist
 * (Deform) are marked with 65535 and filled black. Pinch/Punch, Spherize, Swirl, Wave and
 * Ripple use the exact geq forms below instead, so they keep subpixel sampling. */
static int fx_warp_maps(const char *dir, int w, int h, const Fx *f, char *xp, char *yp, char *ap, size_t n)
{
    uint64_t hash = fx_hash(f, 1);
    snprintf(xp, n, "%s/warp2_%dx%d_%016llx_x.pgm", dir, w, h, (unsigned long long)hash);
    snprintf(yp, n, "%s/warp2_%dx%d_%016llx_y.pgm", dir, w, h, (unsigned long long)hash);
    ap[0] = 0;
    if (f->type == FXE_DEFORM) snprintf(ap, n, "%s/warp2_%dx%d_%016llx_a.pgm", dir, w, h, (unsigned long long)hash);
    if (access(xp, R_OK) == 0 && access(yp, R_OK) == 0 && (!ap[0] || access(ap, R_OK) == 0)) return 1;
    FILE *fx = fopen(xp, "wb"), *fy = fopen(yp, "wb"), *fa = ap[0] ? fopen(ap, "wb") : NULL;
    if (!fx || !fy || (ap[0] && !fa)) {
        fprintf(stderr, "tved: can't write warp maps in %s\n", dir);
        if (fx) fclose(fx);
        if (fy) fclose(fy);
        if (fa) fclose(fa);
        return 0;
    }
    fprintf(fx, "P5\n%d %d\n65535\n", w, h);
    fprintf(fy, "P5\n%d %d\n65535\n", w, h);
    if (fa) fprintf(fa, "P5\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double u = (x + 0.5) / w, v = (y + 0.5) / h, su = u, sv = v, valid = 1;
            if (f->type == FXE_RADIALPIXELATE) {
                double lvl = fx_clamp(f->p[0], 0, 1);
                if (lvl > 0.0001) {
                    int circular = f->ip[0] != 0;
                    double keep = 1.0 - lvl;
                    int nr = (int)lround((circular ? 30.0 : 80.0) * keep);
                    int nt = (int)lround((circular ? 320.0 : 100.0) * keep);
                    if (nr < 4) nr = 4;
                    if (nt < (circular ? 16 : 8)) nt = circular ? 16 : 8;
                    double cxp = f->p[1] * w, cyp = f->p[2] * h;
                    double px = x + 0.5 - cxp, py = y + 0.5 - cyp;
                    double rr = hypot(px, py);
                    double maxr = hypot(fmax(cxp, w - cxp), fmax(cyp, h - cyp));
                    if (maxr < 1) maxr = 1;
                    double rn = fx_clamp(rr / maxr, 0, 0.999999);
                    double th = atan2(py, px);
                    int rb = (int)(rn * nr); if (rb >= nr) rb = nr - 1;
                    int tb = (int)((th + M_PI) / (2 * M_PI) * nt);
                    if (tb < 0) tb = 0;
                    if (tb >= nt) tb = nt - 1;
                    double rq = (rb + 0.5) / nr * maxr;
                    double tq = -M_PI + (tb + 0.5) / nt * 2 * M_PI;
                    su = (cxp + rq * cos(tq)) / w;
                    sv = (cyp + rq * sin(tq)) / h;
                }
            } else if (f->type == FXE_DEFORM) {
                /* VegPlayer's Deform shader: a Coons patch, each source found by six Newton steps */
                double A = f->p[0], fl = f->p[1] != 0 ? 1 : 0;
                double kT = 1 - A * f->p[6], kB = 1 - A * f->p[7], kL = 1 - A * f->p[8], kR = 1 - A * f->p[9];
                double exL = -0.5 * A * f->p[12] * fl, exR = -0.5 * A * f->p[13] * fl;
                double eyT = 0.5 * A * f->p[10] * fl, eyB = 0.5 * A * f->p[11] * fl;
                double c0x = 0.5 - 0.5 * kT + exL, c0y = 0.5 - 0.5 * kL + eyT;
                double c1x = 0.5 + 0.5 * kT + exR, c1y = 0.5 - 0.5 * kR + eyT;
                double c2x = 0.5 - 0.5 * kB + exL, c2y = 0.5 + 0.5 * kL + eyB;
                double c3x = 0.5 + 0.5 * kB + exR, c3y = 0.5 + 0.5 * kR + eyB;
                /* The edge bulges are packed into uFx2 as (-A/2 q10, -A/2 q11, A/2 q12, A/2 q13)
                 * by VegPlayer's fx_params(); the Newton solve below is its Deform shader. */
                double u20 = -0.5 * A * f->p[10], u21 = -0.5 * A * f->p[11];
                double u22 = 0.5 * A * f->p[12], u23 = 0.5 * A * f->p[13];
                double shx = A * f->p[4], shy = A * f->p[5];
                double pu = u, pv = v, Px = u, Py = v;
                for (int it = 0; it < 6; it++) {
                    double t0x = c0x + (c1x - c0x) * pu, t0y = c0y + (c1y - c0y) * pu;
                    double b0x = c2x + (c3x - c2x) * pu, b0y = c2y + (c3y - c2y) * pu;
                    double qx = t0x + (b0x - t0x) * pv, qy = t0y + (b0y - t0y) * pv;
                    double dux = (c1x - c0x) + ((c3x - c2x) - (c1x - c0x)) * pv;
                    double duy = (c1y - c0y) + ((c3y - c2y) - (c1y - c0y)) * pv;
                    double dvx = b0x - t0x, dvy = b0y - t0y;
                    double bu = 4 * pu * (1 - pu), bv = 4 * pv * (1 - pv);
                    double kv = u20 + (u21 - u20) * pv;
                    double ku = u22 + (u23 - u22) * pu;
                    qx += ku * bv; qy += kv * bu;
                    dux += (u23 - u22) * bv; duy += kv * (4 - 8 * pu);
                    dvx += ku * (4 - 8 * pv); dvy += (u21 - u20) * bu;
                    Px = qx + shx * (qy - 0.5);
                    Py = qy + shy * (qx - 0.5);
                    double j00 = dux + shx * duy, j01 = dvx + shx * dvy;
                    double j10 = duy + shy * dux, j11 = dvy + shy * dvx;
                    double det = j00 * j11 - j01 * j10;
                    if (fabs(det) < 1e-6) det = det < 0 ? -1e-6 : 1e-6;
                    if (it < 5) {
                        double rx = u - Px, ry = v - Py;
                        double nu = pu + fx_clamp((j11 * rx - j01 * ry) / det, -0.5, 0.5);
                        double nv = pv + fx_clamp((-j10 * rx + j00 * ry) / det, -0.5, 0.5);
                        pu = nu; pv = nv;
                    }
                }
                if (fabs(Px - u) > 0.002 || fabs(Py - v) > 0.002 || pu < 0 || pu > 1 || pv < 0 || pv > 1) valid = 0;
                su = pu; sv = pv;
            }
            long ix, iy;
            if (valid && su >= -1e-9 && su <= 1 + 1e-9 && sv >= -1e-9 && sv <= 1 + 1e-9) {
                ix = lround(fx_clamp(su, 0, 1) * w - 0.5);
                iy = lround(fx_clamp(sv, 0, 1) * h - 0.5);
            } else { ix = iy = 65535; }
            if (ix < 0) ix = 0;
            if (ix > w - 1) ix = w - 1;
            if (iy < 0) iy = 0;
            if (iy > h - 1) iy = h - 1;
            int mark = valid ? 0 : 1;
            fputc(mark ? 255 : (int)(ix >> 8), fx); fputc(mark ? 255 : (int)(ix & 255), fx);
            fputc(mark ? 255 : (int)(iy >> 8), fy); fputc(mark ? 255 : (int)(iy & 255), fy);
            if (fa) fputc(valid ? 255 : 0, fa);
        }
    fclose(fx); fclose(fy);
    if (fa) fclose(fa);
    return 1;
}

/* A 17-tap average along one line (Linear Blur) or towards a centre (Radial Blur), via geq. */
static void fx_tap_expr(Str *e, const char *fn, double dx, double dy, int radial, double cx, double cy, double amount)
{
    sa(e, "(");
    for (int k = -8; k <= 8; k++) {
        if (k > -8) sa(e, "+");
        if (radial)
            sa(e, "%s(X+(%.8f-X)*%.8f*%d,", fn, cx, amount * 0.125, k);
        else
            sa(e, "%s(X%+.8f,Y%+.8f", fn, k * dx, k * dy);
        if (radial) sa(e, "Y+(%.8f-Y)*%.8f*%d)", cy, amount * 0.125, k);
        else sa(e, ")");
    }
    sa(e, ")/17");
}

/* Cookie Cutter masks (8-bit PGM): inside, outside and border-ring coverage. Doing the shape
 * maths here (instead of a huge geq expression) makes the filter fast and exact. */
static int fx_cookie_masks(const char *dir, int w, int h, const Fx *e, char *ip, char *op, char *rp, size_t n)
{
    uint64_t hash = fx_hash(e, 1);
    snprintf(ip, n, "%s/cookie_%dx%d_%016llx_i.pgm", dir, w, h, (unsigned long long)hash);
    snprintf(op, n, "%s/cookie_%dx%d_%016llx_o.pgm", dir, w, h, (unsigned long long)hash);
    snprintf(rp, n, "%s/cookie_%dx%d_%016llx_r.pgm", dir, w, h, (unsigned long long)hash);
    if (access(ip, R_OK) == 0 && access(op, R_OK) == 0 && access(rp, R_OK) == 0) return 1;
    FILE *fi = fopen(ip, "wb"), *fo = fopen(op, "wb"), *fr = fopen(rp, "wb");
    if (!fi || !fo || !fr) {
        fprintf(stderr, "tved: can't write cookie masks in %s\n", dir);
        if (fi) fclose(fi);
        if (fo) fclose(fo);
        if (fr) fclose(fr);
        return 0;
    }
    fprintf(fi, "P5\n%d %d\n255\n", w, h);
    fprintf(fo, "P5\n%d %d\n255\n", w, h);
    fprintf(fr, "P5\n%d %d\n255\n", w, h);
    int shape = e->ip[0];
    double rep = fmax(e->p[3], e->p[4]), half = w * 0.5 / rep;
    double R = shape == 3 ? e->p[0] : e->p[0] * hypot((double)w, (double)h) / rep;
    double border = e->p[2] * half;
    double sigma = 0.1465 * e->p[1] * half;
    if (sigma < 0.4) sigma = 0.4;
    double k = 1.702 / sigma, cx = e->p[5], cy = 1.0 - e->p[6];   /* OFX y points up */
    double rx = e->p[3], ry = e->p[4], csx = w / rx, csy = h / ry;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double lx = ((x + 0.5) / w - (cx - 0.5)) * rx;
            double ly = ((y + 0.5) / h - (cy - 0.5)) * ry;
            double cellx = fx_clamp(floor(lx), 0, rx - 1), celly = fx_clamp(floor(ly), 0, ry - 1);
            double dx = (lx - cellx - 0.5) * csx, dy = (ly - celly - 0.5) * csy;
            double ax = fabs(dx), ay = fabs(dy), dist;
            switch (shape) {
            case 1: dist = (hypot(dx / 1.511, dy / 1.084) - R) * 1.084; break;
            case 2: dist = (hypot(dx / 1.084, dy / 1.511) - R) * 1.084; break;
            case 3: dist = (fmax(ax / csx, ay / csy) - R) * fmin(csx, csy); break;
            case 4: dist = (ax + ay - R * 1.3445) * 0.70710678; break;
            case 5: dist = fmax(ax, ay) - R * 0.8862; break;
            case 6: dist = fmax(dy, fmax(0.8660254 * dx - 0.5 * dy, -0.8660254 * dx - 0.5 * dy)) - R * 1.02715; break;
            default: dist = hypot(dx, dy) - R; break;
            }
            double inner = 1.0 / (1.0 + exp(fx_clamp((dist + border) * k, -60, 60)));
            double outer = 1.0 / (1.0 + exp(fx_clamp(dist * k, -60, 60)));
            double ring = fx_clamp(outer - inner, 0, 1);
            fputc((int)lround(fx_clamp(inner, 0, 1) * 255), fi);
            fputc((int)lround(fx_clamp(outer, 0, 1) * 255), fo);
            fputc((int)lround(ring * 255), fr);
        }
    fclose(fi); fclose(fo); fclose(fr);
    return 1;
}

/* ---- Timecode ----------------------------------------------------------------
 * Vegas's Timecode effect resets at the event start and shows the event's own time.
 * Build the changing string with drawtext's eif() expansion; commas are avoided so
 * the expression survives the filtergraph parser without extra quoting. */
static void tc_eif(Str *o, const char *expr, int width)
{
    sa(o, "%%{eif\\:%s\\:d", expr);
    if (width > 0) sa(o, "\\:%d", width);
    sa(o, "}");
}

static void tc_sep(Str *o, const char *s)
{
    for (; *s; s++) {
        if (*s == ':' || *s == ';' || *s == ',' || *s == '\'') sa(o, "\\%c", *s);
        else if (*s == '\\') sa(o, "\\\\");
        else sa(o, "%c", *s);
    }
}

static void tc_hmsf(Str *o, const char *D, int nom, const char *frame_sep)
{
    Str hh = {0}, mm = {0}, ss = {0}, ff = {0};
    sa(&hh, "floor((%s)/%d)", D, nom * 3600);
    sa(&mm, "floor((%s)/%d)-60*floor((%s)/%d)", D, nom * 60, D, nom * 3600);
    sa(&ss, "floor((%s)/%d)-60*floor((%s)/%d)", D, nom, D, nom * 60);
    sa(&ff, "(%s)-%d*floor((%s)/%d)", D, nom, D, nom);
    tc_eif(o, hh.s, 2); tc_sep(o, ":");
    tc_eif(o, mm.s, 2); tc_sep(o, ":");
    tc_eif(o, ss.s, 2); tc_sep(o, frame_sep);
    tc_eif(o, ff.s, 2);
    sfree(&hh); sfree(&mm); sfree(&ss); sfree(&ff);
}

static void tc_build(Str *o, const Fx *e, double fps, double tofs)
{
    int fmt = e->ip[0];
    long sk = lround(tofs * fps);
    if (sk < 0) sk = 0;
    char nf[96];
    snprintf(nf, sizeof nf, "n+%ld", sk);
    if (fmt == 1) {
        /* seconds with milliseconds, e.g. 0.133 */
        Str ms = {0}, sec = {0}, frac = {0};
        sa(&ms, "floor((%s)*1000/%g)", nf, fps);
        sa(&sec, "floor((%s)/1000)", ms.s);
        sa(&frac, "(%s)-1000*floor((%s)/1000)", ms.s, ms.s);
        tc_eif(o, sec.s, 0); tc_sep(o, "."); tc_eif(o, frac.s, 3);
        sfree(&ms); sfree(&sec); sfree(&frac);
    } else if (fmt == 3) {
        /* absolute frames; Vegas shows the fractional part too */
        tc_eif(o, nf, 0); tc_sep(o, ".000");
    } else if (fmt == 2) {
        /* time and frames, with a dot before the frame number */
        int nom = (int)lround(fps);
        if (nom < 1) nom = 1;
        tc_hmsf(o, nf, nom, ".");
    } else {
        int nom = (fmt == 6 || fmt == 7) ? 24 : 30;
        double rate = fmt == 6 ? 24000.0 / 1001.0 : fmt == 7 ? 24.0 : 30000.0 / 1001.0;
        Str fr = {0}, D = {0};
        sa(&fr, "floor((%s)*%g/%g)", nf, rate, fps);
        if (fmt == 10) {
            /* SMPTE drop-frame: drop two frame numbers each minute except every tenth. */
            sa(&D, "(%s)+18*floor((%s)/17982)+2*floor(((%s)-17982*floor((%s)/17982))/1798)",
               fr.s, fr.s, fr.s, fr.s);
            tc_hmsf(o, D.s, nom, ";");
        } else {
            tc_hmsf(o, fr.s, nom, ":");
        }
        sfree(&fr); sfree(&D);
    }
}

/* Preset-fitted looks for Sony Film Effects. The first three coefficients of each
 * row are the RGB mix, the fourth is the 0..255 offset. */
static const double FILM_M[8][12] = {
    { 0.2542, 0.1333, 0.2729,  73.5642,  0.2529, 0.1354, 0.2724,  72.3763,  0.2550, 0.1334, 0.2758,  46.9035 },
    { 0.6435, 0.0020, 0.0071,  33.1950,  0.0080, 0.6474, 0.0000,  70.4101,  0.0055, 0.0123, 0.6435,  68.7521 },
    { 0.2198, 0.0581, 0.2358,  99.3508,  0.2162, 0.0649, 0.2344, 100.9600,  0.2113, 0.0712, 0.2339,  66.5011 },
    { 0.7935, 0.0009, 0.0058,  19.2663,  0.0060, 0.7958, 0.0012,  40.5023,  0.0012, 0.0144, 0.7939,  39.1137 },
    /* NewBlue Film Camera: warm, slightly bleached train-window look */
    { 0.5200, 0.2400, 0.1200,  18.0000,  0.2400, 0.5400, 0.1400,  14.0000,  0.1200, 0.2000, 0.4800,  10.0000 },
    /* NewBlue Film Pro: Blue */
    { 0.2600, 0.1200, 0.2600,  12.0000,  0.1400, 0.3600, 0.2200,  14.0000,  0.1000, 0.1600, 0.6800,  24.0000 },
    /* NewBlue Film Pro: Ultraviolet */
    { 0.5600, 0.0800, 0.4200,  18.0000,  0.0800, 0.2200, 0.3400,  16.0000,  0.3600, 0.0800, 0.6600,  28.0000 },
    /* NewBlue Film Damage: Bleached */
    { 0.3600, 0.3400, 0.3400,  16.0000,  0.3100, 0.4000, 0.3100,  18.0000,  0.3100, 0.3100, 0.3900,  20.0000 },
};
static const int FILM_GRAIN[8] = { 10, 4, 12, 3, 6, 3, 4, 9 };
static const double FILM_VIG[8] = { 0.08, 0.0, 0.30, 0.0, 0.12, 0.06, 0.18, 0.12 };
static const double FILM_GAMMA[8] = { 1.0, 1.0, 0.9, 1.0, 0.95, 1.0, 0.95, 0.9 };
static const double FILM_CONTRAST[8] = { 1.1, 1.0, 1.1, 1.0, 1.05, 1.1, 1.2, 1.3 };
static const double FILM_BRIGHT[8] = { 0.0, 0.0, 0.04, 0.0, 0.01, -0.02, 0.0, 0.03 };
static const double FILM_FLICKER[8] = { 0.045, 0.0, 0.070, 0.0, 0.02, 0.0, 0.01, 0.02 };

/* One channel of a linear multi-stop gradient. tc is a 0..1 expression. */
static void grad_chan_expr(Str *b, int n, const double *v, const char *tc)
{
    Str x = {0};
    sa(&x, "%.8f", v[n - 1]);
    for (int i = n - 2; i >= 0; i--) {
        double p0 = (double)i / (n - 1), p1 = (double)(i + 1) / (n - 1);
        Str y = {0};
        sa(&y, "if(lt(%s,%.8f),%.8f+(%.8f-%.8f)*((%s-%.8f)/%.8f),%s)",
           tc, p1, v[i], v[i + 1], v[i], tc, p0, p1 - p0, x.s);
        sfree(&x); x = y;
    }
    sa(b, "clip(%s,0,255)", x.s);
    sfree(&x);
}

/* Exact ffmpeg geq forms requested for the Vegas/Sapphire/NewBlue warps.
 * They are slower than the precomputed remap tables but keep the original
 * subpixel sampling and the plug-ins' coordinate conventions. */
static void fx_geq_pinch(Str *f, const Fx *e)
{
    double S = e->p[0], cx = e->p[1], cy = e->p[2];
    /* VEGAS scale 1.0 reaches the frame edge; the geq formula's x-scale is in
     * half-frame units, so 1.0 -> 0.5 and 0.5 -> 0.25. */
    double sx = 0.5 * fmax(fabs(e->p[3]), 1e-6), sy = 0.5 * fmax(fabs(e->p[4]), 1e-6);
    sa(f, ",format=yuva444p16le,geq='p("
          "W*%.9g+(X-W*%.9g)*(1-(%.9g/4*PI)*pow(1-pow(min(hypot((X-W*%.9g)/(W*%.9g),(Y-H*%.9g)/(H*%.9g)),1),2),2)),"
          "H*%.9g+(Y-H*%.9g)*(1-(%.9g/4*PI)*pow(1-pow(min(hypot((X-W*%.9g)/(W*%.9g),(Y-H*%.9g)/(H*%.9g)),1),2),2))"
          ")':a='alpha(X,Y)',format=yuva420p",
       cx, cx, S, cx, sx, cy, sy, cy, cy, S, cx, sx, cy, sy);
}

static void fx_geq_spherize(Str *f, const Fx *e, int w, int h)
{
    double S = e->p[0], cx = e->p[1], cy = e->p[2];
    /* VEGAS Scaling 1.0 = frame edge; the geq scale is in half-frame units. */
    double sx = 0.5 * fmax(fabs(e->p[3]), 1e-6), sy = 0.5 * fmax(fabs(e->p[4]), 1e-6);
    sa(f, ",format=yuva444p16le,scale=%d:%d,geq='if(lte(hypot((X-W*%.9g)/%.9g,(Y-H*%.9g)/%.9g),min(W,H)),p("
          "W*%.9g+(X-W*%.9g)*max(1-%.9g*(1-(hypot((X-W*%.9g)/%.9g,(Y-H*%.9g)/%.9g)/min(W,H))),0),"
          "H*%.9g+(Y-H*%.9g)*max(1-%.9g*(1-(hypot((X-W*%.9g)/%.9g,(Y-H*%.9g)/%.9g)/min(W,H))),0)),p(X,Y))'"
          ":a='alpha(X,Y)',scale=%d:%d,setsar=1:1,format=yuva420p",
       h, h, cx, sx, cy, sy, cx, cx, S, cx, sx, cy, sy,
       cy, cy, S, cx, sx, cy, sy, w, h);
}

static void fx_geq_swirl(Str *f, const Fx *e, int w, int h)
{
    double S = e->p[0], cx = 0.5 + 0.5 * e->p[1], cy = 0.5 - 0.5 * e->p[2];
    /* VEGAS Scaling 1.0 = frame edge; the geq scale is in half-frame units. */
    double sx = 0.5 * fmax(fabs(e->p[3]), 0.001), sy = 0.5 * fmax(fabs(e->p[4]), 0.001);
    int pw = e->p[5] != 0 ? 1 : 2;
    Str r = {0}, ang = {0}, fade = {0};
    sa(&r, "hypot((X-W*%.9g)/%.9g,(Y-H*%.9g)/%.9g)", cx, sx, cy, sy);
    sa(&ang, "atan2((Y-H*%.9g)*%.9g,(X-W*%.9g)*%.9g)", cy, sx, cx, sy);
    sa(&fade, "if(lt(%s,min(W,H)),1-(%s)/min(W,H),0)", r.s, r.s);
    sa(f, ",format=yuva444p16le,scale=%d:%d,geq='p("
          "W*%.9g+(%s)*cos((%s)+(%.9g*PI^2*(-255/180))*pow(%s,%d))*%.9g,"
          "H*%.9g+(%s)*sin((%s)+(%.9g*PI^2*(-255/180))*pow(%s,%d))*%.9g"
          ")':a='alpha(X,Y)',scale=%d:%d,setsar=1:1,format=yuva420p",
       h, h, cx, r.s, ang.s, S, fade.s, pw, sx,
       cy, r.s, ang.s, S, fade.s, pw, sy, w, h);
    sfree(&r); sfree(&ang); sfree(&fade);
}

static void fx_geq_wave(Str *f, const Fx *e, int w, int h, double tofs)
{
    double hs = e->p[0], hf = e->p[1], ha = e->p[2], hp = e->p[3];
    double vs = e->p[4], vf = e->p[5], va = e->p[6], vp = e->p[7];
    int separate = e->p[8] != 0, noclip = e->p[9] != 0;
    Str he = {0}, ve = {0};
    if (noclip) sa(f, ",drawbox=t=1");
    sa(f, ",format=yuva444p16le,scale=640:640");
    sa(&he, "sin(5*%.9g*(T+%.9g)+%.9g+(Y/H)*(PI*%.9g))*(-600*%.9g)", hs, tofs, hp, hf, ha);
    sa(&ve, "sin(5*%.9g*(T+%.9g)+%.9g+(X/W)*(PI*%.9g))*(-600*%.9g)", vs, tofs, vp, vf, va);
    if (separate) {
        sa(f, ",geq='p(X-(%s),Y)':a='alpha(X,Y)'", he.s);
        sa(f, ",geq='p(X,Y-(%s))':a='alpha(X,Y)'", ve.s);
    } else {
        sa(f, ",geq='p(X-(%s),Y-(%s))':a='alpha(X,Y)'", he.s, ve.s);
    }
    sa(f, ",scale=%d:%d,setsar=1:1,format=yuva420p", w, h);
    sfree(&he); sfree(&ve);
}

static void fx_geq_ripple(Str *f, const Fx *e, double tofs)
{
    double A = e->p[0], F = e->p[1], L = e->p[2], cx = e->p[3], cy = e->p[4], P = e->p[5];
    if (fabs(A) < 1e-6) return;
    if (L < 1e-6) L = 20;
    Str r = {0}, a = {0};
    sa(&r, "hypot(X-W*%.9g,Y-H*%.9g)", cx, cy);
    sa(&a, "%s+%.9g*sin(2*PI*%.9g*(T+%.9g)+%.9g-(%s)/%.9g)", r.s, A, F, tofs, P, r.s, L);
    sa(f, ",format=yuva444p,geq='p(W*%.9g+(%s)*cos(atan2(Y-H*%.9g,X-W*%.9g)),"
          "H*%.9g+(%s)*sin(atan2(Y-H*%.9g,X-W*%.9g)))':a='alpha(X,Y)',format=yuva420p",
       cx, a.s, cy, cx, cy, a.s, cy, cx);
    sfree(&r); sfree(&a);
}

static void effects(Str *f, Project *P, Clip *c, int w, int h, const char *workdir, int lbl, double tofs)
{
    int idx = 0;
    for (int i = 0; i < c->nfx; ) {
        if (fx_is_point(&c->fx[i])) {
            int j = i;
            while (j < c->nfx && fx_is_point(&c->fx[j])) j++;
            char path[2400];
            if (fx_write_lut(workdir, &c->fx[i], j - i, path, sizeof path)) {
                sa(f, ",format=rgba,lut3d=file=");
                fesc(f, path);
                sa(f, ":interp=tetrahedral");
            }
            i = j;
            continue;
        }
        Fx *e = &c->fx[i];
        char l1[48], l2[48], l3[48], l4[48], l5[48], l6[48], l7[48];
        fx_label(l1, sizeof l1, lbl, idx, "");
        fx_label(l2, sizeof l2, lbl, idx, "x");
        fx_label(l3, sizeof l3, lbl, idx, "y");
        fx_label(l4, sizeof l4, lbl, idx, "b");
        switch (e->type) {
        case FXE_GAUSSBLUR: {
            double sx, sy;
            if (e->ip[2]) {   /* VegPlayer: Gaussian Blur runs along its longer range */
                double sw = e->p[0] * w, sh = e->p[1] * h;
                if (sw >= sh) { sx = 0.25 * sw; sy = 0; }
                else { sx = 0; sy = 0.25 * sh; }
            } else if (e->ip[3]) { sx = sy = e->p[0] * h / P->H; }
            else { sx = e->p[0]; sy = e->p[1]; }
            if (sx > 1024) sx = 1024;
            if (sy > 1024) sy = 1024;
            if (sx < 0.1 && sy < 0.1) break;
            sa(f, ",gblur=sigma=%.4f:sigmaV=%.4f", sx < 0.1 ? 0.0 : sx, sy < 0.1 ? 0.0 : sy);
            break;
        }
        case FXE_LINEARBLUR: {
            double a = e->p[0] * M_PI / 180.0, amount = e->p[1];
            double span = amount * w;
            if (span < 1) break;
            if (fabs(sin(a)) < 1e-4) {
                int nx = (int)lround(span) | 1;
                if (nx > 1024) nx = 1024;
                sa(f, ",avgblur=sizeX=%d:sizeY=1", nx < 1 ? 1 : nx);
            } else if (fabs(cos(a)) < 1e-4) {
                int ny = (int)lround(span) | 1;
                if (ny > 1024) ny = 1024;
                sa(f, ",avgblur=sizeX=1:sizeY=%d", ny < 1 ? 1 : ny);
            } else {
                double step = span / 16.0, dx = cos(a) * step, dy = -sin(a) * step;
                Str ex = {0};
                sa(f, ",format=rgba,geq=");
                sa(f, "r='"); fx_tap_expr(&ex, "r", dx, dy, 0, 0, 0, 0); sa(f, "%s", ex.s); sfree(&ex); sa(f, "':");
                sa(f, "g='"); ex.s = NULL; ex.n = ex.cap = 0; fx_tap_expr(&ex, "g", dx, dy, 0, 0, 0, 0); sa(f, "%s", ex.s); sfree(&ex); sa(f, "':");
                sa(f, "b='"); ex.s = NULL; ex.n = ex.cap = 0; fx_tap_expr(&ex, "b", dx, dy, 0, 0, 0, 0); sa(f, "%s", ex.s); sfree(&ex);
                sa(f, "':a='alpha(X,Y)'");
            }
            break;
        }
        case FXE_RADIALBLUR: {
            double amount = e->p[0];
            if (amount <= 0) break;
            double cx = e->p[1] * w, cy = e->p[2] * h;
            Str ex = {0};
            sa(f, ",format=rgba,geq=");
            sa(f, "r='"); fx_tap_expr(&ex, "r", 0, 0, 1, cx, cy, amount); sa(f, "%s", ex.s); sfree(&ex); sa(f, "':");
            ex.s = NULL; ex.n = ex.cap = 0; fx_tap_expr(&ex, "g", 0, 0, 1, cx, cy, amount); sa(f, "g='%s':", ex.s); sfree(&ex);
            ex.s = NULL; ex.n = ex.cap = 0; fx_tap_expr(&ex, "b", 0, 0, 1, cx, cy, amount); sa(f, "b='%s':a='alpha(X,Y)'", ex.s); sfree(&ex);
            break;
        }
        case FXE_TV:
        case FXE_WAVEV: {
            if (e->type == FXE_TV) {
                double sync = fx_clamp(e->p[3], 0, 1);
                sa(f, "[%s];nullsrc=s=%dx%d:r=%g,format=gray16le,geq=lum='"
                      "mod(mod(X+(1-%.9f)*2*(sin(Y/50+(N+%.6f)*0.28)*(13-Y/70)+sin(Y/45-(N+%.6f)*0.33)*(12.1-Y/75)+sin(Y/40+(N+%.6f)*0.38)*(11.2-Y/80)+sin(Y/35-(N+%.6f)*0.43)*(10.3-Y/85)+sin(Y/30+(N+%.6f)*0.48)*(9.4-Y/90)+sin(Y/25-(N+%.6f)*0.53)*(8.5-Y/95)+sin(Y/20+(N+%.6f)*0.58)*(7.6-Y/100)+sin(Y/15-(N+%.6f)*0.63)*(6.7-Y/105)+sin(Y/11+(N+%.6f)*0.68)*(5.8-Y/110)+sin(Y/8-(N+%.6f)*0.73)*(4.9-Y/115)+sin(Y/5+(N+%.6f)*0.78)*(4.0-Y/120)+sin(Y/3-(N+%.6f)*0.85)*(3.0-Y/125)),W)+W,W)'[%s];",
                   l1, w, h, P->fps, sync,
                   tofs * P->fps, tofs * P->fps, tofs * P->fps, tofs * P->fps, tofs * P->fps, tofs * P->fps,
                   tofs * P->fps, tofs * P->fps, tofs * P->fps, tofs * P->fps, tofs * P->fps, tofs * P->fps, l2);
                sa(f, "nullsrc=s=%dx%d:r=%g,format=gray16le,geq=lum='Y'[%s];", w, h, P->fps, l3);
            } else {
                sa(f, "[%s];nullsrc=s=%dx%d:r=%g,format=gray16le,geq=lum='X'[%s];", l1, w, h, P->fps, l2);
                sa(f, "nullsrc=s=%dx%d:r=%g,format=gray16le,geq=lum='Y+%.6f*sin(2*PI*1.5*X/%d+(T+%.6f)*8)+"
                      "%.6f*sin(2*PI*3.0*X/%d-(T+%.6f)*5)'[%s];", w, h, P->fps,
                   h * 0.035 / 0.9, w, tofs, h / 60.0, w, tofs, l3);
            }
            sa(f, "[%s][%s][%s]remap=fill=black:format=color", l1, l2, l3);
            if (e->ip[0] == 1) {
                sa(f, ",format=rgb24,lutrgb=r='clip(val*0.860+9,0,255)':g='clip(val*0.696+74,0,255)':b='clip(val*0.685+83,0,255)'");
                sa(f, ",format=rgba,geq=r='clip(r(X,Y)*(1-0.25*sin(2*PI*45*Y/%d+3))*(1-0.05*sin(2*PI*150*X/%d+1.5)),0,255)'"
                      ":g='clip(g(X,Y)*(1-0.25*sin(2*PI*45*Y/%d+3))*(1-0.05*sin(2*PI*150*X/%d+1.5)),0,255)'"
                      ":b='clip(b(X,Y)*(1-0.25*sin(2*PI*45*Y/%d+3))*(1-0.05*sin(2*PI*150*X/%d+1.5)),0,255)'"
                      ":a='alpha(X,Y)'", h, w, h, w, h, w);
            } else if (e->ip[0] == 2) {
                sa(f, ",format=rgb24,lutrgb=r='clip(val*0.185+102,0,255)':g='clip(val*0.173+123,0,255)':b='clip(val*0.039+135,0,255)'");
                sa(f, ",format=rgba,geq=r='clip(r(X,Y)*(1-0.50*sin(2*PI*45*Y/%d+3))*(1-0.05*sin(2*PI*150*X/%d+1.5)),0,255)'"
                      ":g='clip(g(X,Y)*(1-0.50*sin(2*PI*45*Y/%d+3))*(1-0.05*sin(2*PI*150*X/%d+1.5)),0,255)'"
                      ":b='clip(b(X,Y)*(1-0.50*sin(2*PI*45*Y/%d+3))*(1-0.05*sin(2*PI*150*X/%d+1.5)),0,255)'"
                      ":a='alpha(X,Y)'", h, w, h, w, h, w);
            }
            break;
        }
        case FXE_RIPPLE:
            fx_geq_ripple(f, e, tofs);
            break;
        case FXE_PINCH:
            if (fabs(e->p[0]) <= 0.0001) break;
            fx_geq_pinch(f, e);
            break;
        case FXE_SPHERIZE:
            if (fabs(e->p[0]) <= 0.0001) break;
            fx_geq_spherize(f, e, w, h);
            break;
        case FXE_SWIRL:
            if (fabs(e->p[0]) <= 0.0001) break;
            fx_geq_swirl(f, e, w, h);
            break;
        case FXE_WAVE:
            if ((fabs(e->p[1]) < 1e-6 || fabs(e->p[2]) < 1e-9) &&
                (fabs(e->p[5]) < 1e-6 || fabs(e->p[6]) < 1e-9)) break;
            fx_geq_wave(f, e, w, h, tofs);
            break;
        case FXE_DEFORM:
        case FXE_RADIALPIXELATE: {
            if (fabs(e->p[0]) <= 0.0001) break;
            char xp[2400], yp[2400], ap[2400];
            if (!fx_warp_maps(workdir, w, h, e, xp, yp, ap, sizeof xp)) break;
            sa(f, "[%s];movie=", l1); fesc(f, xp);
            sa(f, ",loop=loop=-1:size=1,setpts=N/%g/TB[%s];movie=", P->fps, l2); fesc(f, yp);
            sa(f, ",loop=loop=-1:size=1,setpts=N/%g/TB[%s];[%s][%s][%s]remap=fill=black:format=color",
               P->fps, l3, l1, l2, l3);
            if (ap[0]) {
                /* Deform leaves pixels with no source transparent, like Vegas. */
                char l4[48], l5[48], l6[48], l7[48];
                fx_label(l4, sizeof l4, lbl, idx, "d4");
                fx_label(l5, sizeof l5, lbl, idx, "d5");
                fx_label(l6, sizeof l6, lbl, idx, "d6");
                fx_label(l7, sizeof l7, lbl, idx, "d7");
                sa(f, ",format=rgba,split[%s][%s];[%s]alphaextract[%s];movie=", l4, l5, l5, l6);
                fesc(f, ap);
                sa(f, ",loop=loop=-1:size=1,setpts=N/%g/TB[%s];[%s][%s]blend=all_mode=multiply[%s];"
                      "[%s][%s]alphamerge", P->fps, l7, l6, l7, l6, l4, l6);
            }
            break;
        }
        case FXE_SWIRL_DEG:
        case FXE_BULGE: {
            char xp[2400], yp[2400];
            if (swirl_maps(workdir, w, h, e->type == FXE_SWIRL_DEG ? e->p[0] : 0,
                           e->type == FXE_SWIRL_DEG ? e->p[1] : 1,
                           e->type == FXE_BULGE ? e->p[0] : 0, e->type == FXE_BULGE ? e->p[1] : 1, xp, yp, sizeof xp)) {
                sa(f, "[%s];movie=", l1); fesc(f, xp);
                sa(f, ",loop=loop=-1:size=1,setpts=N/%g/TB[%s];movie=", P->fps, l2); fesc(f, yp);
                sa(f, ",loop=loop=-1:size=1,setpts=N/%g/TB[%s];[%s][%s][%s]remap=fill=black:format=color",
                   P->fps, l3, l1, l2, l3);
            }
            break;
        }
        case FXE_WAVE_PIX:
            sa(f, ",format=yuva420p,geq=lum='lum(X+sin(Y*%.4f)*%.4f,Y)':cb='cb(X+sin(Y*%.4f)*%.4f,Y)':"
                  "cr='cr(X+sin(Y*%.4f)*%.4f,Y)':a='alpha(X,Y)'", e->p[1], e->p[0], e->p[1], e->p[0], e->p[1], e->p[0]);
            break;
        case FXE_SHARPEN:
            if (e->p[0] > 0) sa(f, ",unsharp=5:5:%.3f:5:5:0", e->p[0]);
            break;
        case FXE_UNSHARP: {
            double a = fx_clamp(e->p[0], -2, 5);
            int sz = (int)lround(e->p[1] * 100);   /* radius is a fraction of the picture */
            if (sz < 3) sz = 3;
            if (sz > 23) sz = 23;
            if (!(sz & 1)) sz--;                   /* ffmpeg wants an odd size */
            if (sz < 3) sz = 3;
            sa(f, ",unsharp=%d:%d:%.4f:%d:%d:%.4f", sz, sz, a, sz, sz, a);
            break;
        }
        case FXE_CONV: {
            char m[128];
            snprintf(m, sizeof m, "%g %g %g %g %g %g %g %g %g",
                     e->p[0], e->p[1], e->p[2], e->p[3], e->p[4], e->p[5], e->p[6], e->p[7], e->p[8]);
            double div = e->p[9];
            if (e->p[11] || div <= 0) {
                double sum = 0;
                for (int k = 0; k < 9; k++) sum += e->p[k];
                div = sum != 0 ? sum : 1;
            }
            if (div <= 0) div = 1;
            double bias = e->p[10] * 255;
            sa(f, ",format=rgba,convolution=0m='%s':1m='%s':2m='%s':3m='0 0 0 0 1 0 0 0 0'"
                  ":0rdiv=%.6f:1rdiv=%.6f:2rdiv=%.6f:0bias=%.4f:1bias=%.4f:2bias=%.4f",
               m, m, m, div, div, div, bias < 0 ? 0 : bias, bias < 0 ? 0 : bias, bias < 0 ? 0 : bias);
            break;
        }
        case FXE_EDGES:
            sa(f, ",edgedetect=low=0.08:high=0.25");
            break;
        case FXE_PIXELATE: {
            int bx, by;
            if (e->ip[0]) {
                /* Vegas stores the block size in project pixels; scale it for this layer. */
                double sx = (double)w / P->W, sy = (double)h / P->H;
                bx = (int)lround(e->p[0] * sx);
                by = (int)lround(e->p[1] * sy);
            } else {
                bx = (int)lround(e->p[0]);
                by = bx;
            }
            if (bx < 1) bx = 1;
            if (by < 1) by = 1;
            if (bx == 1 && by == 1) break;
            int pw = w / bx, ph = h / by;
            if (pw < 1) pw = 1;
            if (ph < 1) ph = 1;
            /* Vegas's Pixelate averages a cell and interpolates it back, so the result is
             * soft; the old tved pixelate=N preset is deliberately hard-edged. */
            sa(f, ",scale=%d:%d:flags=area,scale=%d:%d:flags=%s", pw, ph, w, h,
               e->ip[0] ? "bilinear" : "neighbor");
            break;
        }
        case FXE_TIMECODE: {
            Str ex = {0};
            tc_build(&ex, e, P->fps, tofs);
            int fs = (int)lround(h * 0.072);
            if (fs < 8) fs = 8;
            int bw = (int)lround(h * 0.009);
            if (bw < 2) bw = 2;
            if (ex.n) {
                sa(f, ",drawtext=font='DejaVu Sans\\:bold':fontcolor=white:box=1:boxcolor=black:boxborderw=%d:fontsize=%d:text='", bw, fs);
                sa(f, "%s", ex.s);
                sa(f, "':x=w*0.914-text_w-%d:y=h*0.910-text_h-%d", bw, bw);
            }
            sfree(&ex);
            break;
        }
        case FXE_FILM: {
            int id = (int)e->p[0];
            if (id < 0 || id > 7) id = 0;
            const double *m = FILM_M[id];
            char a[48], b[48], c[48], d[48];
            fx_label(a, sizeof a, lbl, idx, "f1");
            fx_label(b, sizeof b, lbl, idx, "f2");
            fx_label(c, sizeof c, lbl, idx, "f3");
            fx_label(d, sizeof d, lbl, idx, "f4");
            sa(f, ",format=rgba,split[%s][%s];[%s]alphaextract[%s];", a, b, b, c);
            sa(f, "[%s]format=rgb24,colorchannelmixer=rr=%.5f:rg=%.5f:rb=%.5f:gr=%.5f:gg=%.5f:gb=%.5f:"
                  "br=%.5f:bg=%.5f:bb=%.5f,lutrgb=r='clip(val+%.4f,0,255)':g='clip(val+%.4f,0,255)'"
                  ":b='clip(val+%.4f,0,255)'", a, m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10],
               m[3], m[7], m[11]);
            long skf = lround(tofs * P->fps);
            if (FILM_GAMMA[id] != 1.0 || FILM_CONTRAST[id] != 1.0 || FILM_BRIGHT[id] != 0.0)
                sa(f, ",eq=gamma=%.4f:contrast=%.4f:brightness=%.4f",
                   FILM_GAMMA[id], FILM_CONTRAST[id], FILM_BRIGHT[id]);
            if (FILM_VIG[id] > 0) sa(f, ",vignette=angle=%.5f", FILM_VIG[id]);
            if (FILM_FLICKER[id] > 0)
                sa(f, ",eq=brightness='%.5f*(random(n+%ld)-0.5)':eval=frame", FILM_FLICKER[id], skf);
            if (FILM_GRAIN[id] > 0) sa(f, ",noise=alls=%d:allf=t+u", FILM_GRAIN[id]);
            if (id < 4) {
                sa(f, ",drawbox=x='mod((t+%.6f)*97+13,w)':y=0:w=1:h=ih:color=0xE0E0E0:t=fill", tofs);
                sa(f, ",drawbox=x='mod((t+%.6f)*211+79,w)':y=0:w=1:h=ih:color=0x303030:t=fill", tofs);
                sa(f, ",drawbox=x='mod((t+%.6f)*43+151,w)':y=0:w=1:h=ih:color=0xC8C8C8:t=fill", tofs);
                sa(f, ",drawbox=x='mod((t+%.6f)*271+51,w)':y='mod((t+%.6f)*173+31,h)':w=2:h=2:color=0xF0F0F0:t=fill",
                   tofs, tofs);
            }
            sa(f, ",format=rgba[%s];[%s][%s]alphamerge", d, d, c);
            break;
        }
        case FXE_NEWSPRINT: {
            double ds = fx_clamp(e->p[0], 0.01, 1.0) * w;
            if (ds < 2) ds = 2;
            if (ds > 4096) ds = 4096;
            double sigma = ds * 0.22;
            if (sigma < 0.3) sigma = 0.3;
            sa(f, ",format=rgba,split[%s][%s];[%s]alphaextract[%s];", l2, l3, l2, l4);
            sa(f, "[%s]format=gray,gblur=sigma=%.4f,geq=lum='if(lt(0.5+0.5*sin(2*PI*X/%.6f)"
                  "*sin(2*PI*Y/%.6f),(1-lum(X,Y)/255)*0.85),0,255)'[%s];",
               l3, sigma, ds, ds, l3);
            sa(f, "[%s]format=rgba[%s];[%s][%s]alphamerge", l3, l3, l3, l4);
            break;
        }
        case FXE_LIGHTRAYS: {
            double sx = fx_clamp(e->p[0], 0, 1) * w;
            double sy = fx_clamp(1.0 - e->p[1], 0, 1) * h;
            double sens = fx_clamp(e->p[5], 0, 1);
            double strength = fx_clamp(e->p[6], 0, 1);
            if (strength <= 0 || sens <= 0) break;
            Str m = {0};
            sa(&m, "(");
            for (int k = 1; k <= 12; k++) {
                if (k > 1) sa(&m, "+");
                sa(&m, "lum(X+(%.6f-X)*%.6f,Y+(%.6f-Y)*%.6f)", sx, k / 12.0, sy, k / 12.0);
            }
            sa(&m, ")/12*%.6f", sens * 2.5);
            if (e->p[7] > 0.5) {
                double rx = fmax(1, e->p[8] * w), ry = fmax(1, e->p[9] * h);
                double fe = fmax(0.01, e->p[10]);
                sa(&m, "*max(0,min(1,(1-sqrt(pow((X-%.4f)/%.4f,2)+pow((Y-%.4f)/%.4f,2)))/%.4f))",
                   sx, rx, sy, ry, fe);
            }
            if (e->p[12] > 0)
                sa(&m, "*(1+%.4f*sin(0.05*X+0.037*Y+T*7)*sin(0.023*X-0.041*Y+T*5))", e->p[12]);
            sa(f, ",format=rgba,split[%s][%s];[%s]format=gray,geq=lum='clip((%s)*255,0,255)'[%s];",
               l2, l3, l3, m.s, l3);
            sa(f, "[%s]format=rgba,lutrgb=r='val*%.5f':g='val*%.5f':b='val*%.5f':a='255'[%s];",
               l3, fx_clamp(e->p[2], 0, 1), fx_clamp(e->p[3], 0, 1), fx_clamp(e->p[4], 0, 1), l4);
            sa(f, "[%s][%s]blend=all_mode=screen:all_opacity=%.4f,format=rgba", l2, l4, strength);
            sfree(&m);
            break;
        }
        case FXE_ADDNOISE: {
            double lvl = fx_clamp(e->p[0], 0, 1);
            if (lvl <= 0.0001) break;
            int mono = e->ip[0] != 0, gauss = e->ip[1] != 0, animate = e->ip[2] != 0;
            double amp = gauss ? 0.50 : 1.27;
            char flags[8] = "";
            if (animate) strcat(flags, "t");
            if (!gauss) strcat(flags, flags[0] ? "+u" : "u");
            fx_label(l1, sizeof l1, lbl, idx, "n0");
            fx_label(l2, sizeof l2, lbl, idx, "n1");
            fx_label(l3, sizeof l3, lbl, idx, "n2");
            fx_label(l4, sizeof l4, lbl, idx, "n3");
            fx_label(l5, sizeof l5, lbl, idx, "n4");
            fx_label(l6, sizeof l6, lbl, idx, "n5");
            fx_label(l7, sizeof l7, lbl, idx, "n6");
            sa(f, ",format=rgba,split[%s][%s];[%s]alphaextract[%s];"
                  "[%s]format=gbrp,lutrgb=r='val*0.25':g='val*0.25':b='val*0.25'[%s];",
               l1, l2, l2, l3, l1, l4);
            sa(f, "color=c=gray:s=%dx%d:r=%g,format=%s,noise=alls=100", w, h, P->fps, mono ? "gray" : "gbrp");
            if (flags[0]) sa(f, ":allf=%s", flags);
            sa(f, ",lutrgb=r='clip((val-128)*%.4f+64,0,128)'"
                  ":g='clip((val-128)*%.4f+64,0,128)'"
                  ":b='clip((val-128)*%.4f+64,0,128)'", amp, amp, amp);
            if (mono) sa(f, ",format=gray");
            sa(f, ",format=gbrp[%s];[%s][%s]blend=all_mode=addition:all_opacity=%.6f:shortest=1[%s];"
                  "[%s]lutrgb=r='clip((val-%.6f)*4,0,255)':g='clip((val-%.6f)*4,0,255)':"
                  "b='clip((val-%.6f)*4,0,255)',format=gbrp[%s];[%s][%s]alphamerge",
               l5, l4, l5, lvl, l6, l6, 64 * lvl, 64 * lvl, 64 * lvl, l7, l7, l3);
            break;
        }
        case FXE_GRADBG: {
            int n = (int)fx_clamp(e->p[1], 2, 8);
            double ang = e->p[0] * M_PI / 180.0;
            double ca = cos(ang), sa_ = sin(ang);
            char tc[512];
            snprintf(tc, sizeof tc,
                     "clip(0.5+(X/%.9f-0.5)*%.9f+(Y/%.9f-0.5)*%.9f,0,1)",
                     (double)(w > 1 ? w - 1 : 1), ca, (double)(h > 1 ? h - 1 : 1), sa_);
            Str cr = {0}, cg = {0}, cb = {0};
            double vr[8], vg[8], vb[8];
            for (int k = 0; k < n; k++) {
                vr[k] = fx_clamp(e->p[2 + k * 3], 0, 1) * 255;
                vg[k] = fx_clamp(e->p[3 + k * 3], 0, 1) * 255;
                vb[k] = fx_clamp(e->p[4 + k * 3], 0, 1) * 255;
            }
            grad_chan_expr(&cr, n, vr, tc);
            grad_chan_expr(&cg, n, vg, tc);
            grad_chan_expr(&cb, n, vb, tc);
            sa(f, ",format=rgba,geq=r='%s':g='%s':b='%s':a='alpha(X,Y)'", cr.s, cg.s, cb.s);
            sfree(&cr); sfree(&cg); sfree(&cb);
            break;
        }
        case FXE_COLORPENCIL: {
            double sat = fx_clamp(e->p[1], 0, 2), bright = fx_clamp(e->p[2], -0.5, 0.5);
            double con = fx_clamp(e->p[3], 0.2, 3), det = fx_clamp(e->p[4], 0.02, 1);
            double fill = fx_clamp(e->p[5], 0, 1);
            double lo = 0.03 + det * 0.12, hi = lo + 0.06 + det * 0.16;
            fx_label(l1, sizeof l1, lbl, idx, "p0");
            fx_label(l2, sizeof l2, lbl, idx, "p1");
            fx_label(l3, sizeof l3, lbl, idx, "p2");
            sa(f, ",format=rgba,split[%s][%s];[%s]format=gray,edgedetect=low=%.4f:high=%.4f,negate,format=gbrp[%s];"
                  "[%s]format=gbrp,eq=saturation=%.4f:brightness=%.4f:contrast=%.4f,"
                  "lutrgb=r='clip(val*%.4f,0,255)':g='clip(val*%.4f,0,255)':b='clip(val*%.4f,0,255)'[%s];"
                  "[%s][%s]blend=all_mode=multiply:all_opacity=%.4f,format=rgba",
               l1, l2, l2, lo, hi, l3,
               l1, sat, bright, con, fx_clamp(e->p[6], 0, 2), fx_clamp(e->p[7], 0, 2),
               fx_clamp(e->p[8], 0, 2), l1, l1, l3, fill);
            break;
        }
        case FXE_LINESYNC: {
            double sync = fx_clamp(e->p[0], 0, 1);
            if (sync >= 0.9999) break;
            /* Provided TV line-sync displacement curve.  Y is the scanline,
             * N is the frame number, and W is the layer width. */
            sa(f, ",format=yuv444p16le,geq='p(mod(mod(X+(1-%.9f)*2*(sin(Y/50+N*0.28)*(13-Y/70)+sin(Y/45-N*0.33)*(12.1-Y/75)+sin(Y/40+N*0.38)*(11.2-Y/80)+sin(Y/35-N*0.43)*(10.3-Y/85)+sin(Y/30+N*0.48)*(9.4-Y/90)+sin(Y/25-N*0.53)*(8.5-Y/95)+sin(Y/20+N*0.58)*(7.6-Y/100)+sin(Y/15-N*0.63)*(6.7-Y/105)+sin(Y/11+N*0.68)*(5.8-Y/110)+sin(Y/8-N*0.73)*(4.9-Y/115)+sin(Y/5+N*0.78)*(4.0-Y/120)+sin(Y/3-N*0.85)*(3.0-Y/125)),W)+W,W),Y)',format=yuv420p", sync);
            break;
        }
        case FXE_LAYERDIM: {
            int st = e->ip[0];
            if (st <= 0) break;   /* glow-only / emboss-only is not rendered yet */
            double hgt = fx_clamp(e->p[0], 0, 1) * fmin(w, h);
            if (hgt < 1) hgt = 1;
            double op = fx_clamp(e->p[2], 0, 1);
            if (op <= 0.001) break;
            int dir = e->ip[2];
            int dx = (int)lround((dir == 1 || dir == 3 ? 1 : dir == 0 || dir == 2 ? -1 : 0) * hgt * 0.7);
            int dy = (int)lround((dir >= 2 ? -1 : 1) * hgt * 0.7);
            double blur = fx_clamp(e->p[1], 0, 2) * hgt * 0.5;
            if (blur < 0.5) blur = 0.5;
            int PADW = w + abs(dx), PADH = h + abs(dy);
            fx_label(l1, sizeof l1, lbl, idx, "d0");
            fx_label(l2, sizeof l2, lbl, idx, "d1");
            fx_label(l3, sizeof l3, lbl, idx, "d2");
            fx_label(l4, sizeof l4, lbl, idx, "d3");
            fx_label(l5, sizeof l5, lbl, idx, "d4");
            fx_label(l6, sizeof l6, lbl, idx, "d5");
            sa(f, ",format=rgba,split[%s][%s];[%s]alphaextract,gblur=sigma=%.4f[%s];"
                  "color=c=black:s=%dx%d:r=%g,format=rgba[%s];[%s][%s]alphamerge,"
                  "colorchannelmixer=aa=%.5f[%s];[%s]pad=%d:%d:%d:%d:color=black@0[%s];"
                  "[%s][%s]overlay=x=%d:y=%d:format=auto,crop=%d:%d:0:0",
               l1, l2, l2, blur, l3, w, h, P->fps, l4, l4, l3, op, l5,
               l5, PADW, PADH, dx > 0 ? dx : 0, dy > 0 ? dy : 0, l6,
               l6, l1, dx < 0 ? -dx : 0, dy < 0 ? -dy : 0, w, h);
            break;
        }
        case FXE_MINMAX: {
            char sp[2400];
            if (!fx_minmax_struct(workdir, w, h, e, sp, sizeof sp)) break;
            fx_label(l1, sizeof l1, lbl, idx, "m0");
            fx_label(l2, sizeof l2, lbl, idx, "m1");
            fx_label(l3, sizeof l3, lbl, idx, "m2");
            fx_label(l4, sizeof l4, lbl, idx, "m3");
            fx_label(l5, sizeof l5, lbl, idx, "m4");
            fx_label(l6, sizeof l6, lbl, idx, "m5");
            sa(f, ",format=rgba,split[%s][%s];[%s]alphaextract[%s];[%s]format=gbrp[%s];",
               l1, l2, l2, l3, l1, l4);
            sa(f, "movie="); fesc(f, sp);
            sa(f, ",loop=loop=-1:size=1,setpts=N/%g/TB,format=gray[%s];", P->fps, l5);
            sa(f, "[%s][%s]morpho=mode=%s:planes=7,format=gbrp[%s];[%s][%s]alphamerge",
               l4, l5, e->ip[0] ? "dilate" : "erode", l6, l6, l3);
            break;
        }
        case FXE_BORDER: {
            double size = fx_clamp(e->p[0], 0, 1);
            if (size <= 1e-5) break;
            double t = size * fmin(w, h) * 0.5;
            double fe = e->ip[0] == 1 ? fmax(1, t * 0.5) : 1e-3;
            double ang = e->p[1] * M_PI / 180.0;
            Str mask = {0}, shade = {0};
            sa(&mask, "max(0,min(1,(%.5f-min(X,min(Y,min(%d-X,%d-Y))))/%.5f))",
               t, w - 1, h - 1, fe);
            if (e->ip[0] == 0)
                sa(&shade, "clip(0.55+0.45*(0.5+0.5*(%.6f*(2*X/%d-1)+%.6f*(2*Y/%d-1))),0,1)",
                   cos(ang), w, sin(ang), h);
            else
                sa(&shade, "1");
            sa(f, ",format=rgba,geq="
                  "r='clip(r(X,Y)*(1-%s)+%.5f*(%s)*%s,0,255)':"
                  "g='clip(g(X,Y)*(1-%s)+%.5f*(%s)*%s,0,255)':"
                  "b='clip(b(X,Y)*(1-%s)+%.5f*(%s)*%s,0,255)':"
                  "a='clip(alpha(X,Y)*(1-%s)+%.5f*%s,0,255)'",
               mask.s, fx_clamp(e->p[2],0,1)*255, shade.s, mask.s,
               mask.s, fx_clamp(e->p[3],0,1)*255, shade.s, mask.s,
               mask.s, fx_clamp(e->p[4],0,1)*255, shade.s, mask.s,
               mask.s, fx_clamp(e->p[5],0,1)*255, mask.s);
            sfree(&mask); sfree(&shade);
            break;
        }
        case FXE_BUMPMAP: {
            double inten = fx_clamp(e->p[0], 0, 2);
            if (inten <= 0) break;
            double amb = fx_clamp(e->p[2], 0, 1);
            double hgt = e->p[4] * 10.0 * (e->p[6] != 0 ? 1 : -1);
            Str sh = {0};
            sa(&sh, "clip(%.6f+%.6f*(0.55+%.6f*(((0.299*r(X-1,Y)+0.587*g(X-1,Y)+0.114*b(X-1,Y))"
                    "-(0.299*r(X+1,Y)+0.587*g(X+1,Y)+0.114*b(X+1,Y)))*0.8"
                    "+((0.299*r(X,Y-1)+0.587*g(X,Y-1)+0.114*b(X,Y-1))"
                    "-(0.299*r(X,Y+1)+0.587*g(X,Y+1)+0.114*b(X,Y+1)))*0.5)),0,1.6)", amb, inten, hgt);
            sa(f, ",format=rgba,geq="
                  "r='clip(r(X,Y)*(%s),0,255)':"
                  "g='clip(g(X,Y)*(%s),0,255)':"
                  "b='clip(b(X,Y)*(%s),0,255)':a='alpha(X,Y)'",
               sh.s, sh.s, sh.s);
            sfree(&sh);
            break;
        }
        case FXE_SHADOW3D: {
            double scale = fx_clamp(e->p[0], 0.4, 0.98);
            int cw = even(w * scale), ch = even(h * scale);
            if (cw > w) cw = w;
            if (ch > h) ch = h;
            if (cw < 4 || ch < 4) break;
            int mx = (w - cw) / 2, my = (h - ch) / 2;
            int layers = (int)lround(fx_clamp(e->p[4], 1, 6));
            double dx0 = fx_clamp(e->p[1], 0, 20) * w / 100.0;
            double dy0 = fx_clamp(e->p[2], 0, 20) * h / 100.0;
            double step = fx_clamp(e->p[3], 0, 20) * fmin(w, h) / 100.0;
            double blur = fx_clamp(e->p[5], 0, 5) * fmin(w, h) / 100.0;
            double op = fx_clamp(e->p[6], 0, 1);
            int maxx = w - cw, maxy = h - ch;
            char raw[8][40], sh[8][40], card[40];
            for (int i = 0; i < layers + 1; i++) {
                char suf[16];
                snprintf(suf, sizeof suf, "3r%d", i);
                fx_label(raw[i], sizeof raw[i], lbl, idx, suf);
            }
            snprintf(card, sizeof card, "fx%d_%d_3card", lbl, idx);
            sa(f, ",scale=%d:%d,format=rgba,split=%d", cw, ch, layers + 1);
            for (int i = 0; i < layers + 1; i++) sa(f, "[%s]", raw[i]);
            sa(f, ";");
            sa(f, "[%s]pad=%d:%d:%d:%d:color=black@0[%s];", raw[0], w, h, mx, my, card);
            for (int i = 0; i < layers; i++) {
                int ox = mx + (int)lround(dx0 + i * step);
                int oy = my + (int)lround(dy0 + i * step);
                if (ox < 0) ox = 0;
                if (oy < 0) oy = 0;
                if (ox > maxx) ox = maxx;
                if (oy > maxy) oy = maxy;
                fx_label(sh[i], sizeof sh[i], lbl, idx, (char[]){'3','s','0' + i, 0});
                sa(f, "[%s]colorchannelmixer=rr=0:rg=0:rb=0:gr=0:gg=0:gb=0:br=0:bg=0:bb=0:aa=%.5f",
                   raw[i + 1], op);
                if (blur > 0.05) sa(f, ",gblur=sigma=%.4f", blur);
                sa(f, ",pad=%d:%d:%d:%d:color=black@0[%s];", w, h, ox, oy, sh[i]);
            }
            char cur[40];
            snprintf(cur, sizeof cur, "%s", sh[layers - 1]);
            for (int i = layers - 2; i >= 0; i--) {
                char nxt[40];
                snprintf(nxt, sizeof nxt, "fx%d_%d_3o%d", lbl, idx, i);
                sa(f, "[%s][%s]overlay=0:0:format=auto[%s];", cur, sh[i], nxt);
                snprintf(cur, sizeof cur, "%s", nxt);
            }
            sa(f, "[%s][%s]overlay=0:0:format=auto", cur, card);
            break;
        }
        case FXE_GHOST: {
            double amount = fx_clamp(e->p[0], 0, 1);
            double radius = fx_clamp(e->p[1], 0, 0.4) * fmin(w, h);
            if (amount <= 0) break;
            if (radius < 0.5) radius = 0.5;
            double tr = fx_clamp(e->p[2], 0, 1), tg = fx_clamp(e->p[3], 0, 1), tb = fx_clamp(e->p[4], 0, 1);
            sa(f, ",format=rgba,split[%s][%s];", l2, l3);
            sa(f, "[%s]gblur=sigma=%.4f,lutrgb=r='val*%.5f':g='val*%.5f':b='val*%.5f':a='val'[%s];",
               l3, radius, tr, tg, tb, l3);
            sa(f, "[%s][%s]blend=all_mode=screen:all_opacity=%.4f,format=rgba", l2, l3, amount);
            sa(f, ",tmix=frames=4:weights='1 %.4f %.4f %.4f',format=rgba",
               amount * 0.45, amount * 0.22, amount * 0.1);
            break;
        }
        case FXE_LINEDRAW: {
            int pen = e->ip[0] != 0;
            double strength = fx_clamp(e->p[3], 0.02, 1);
            double low = 0.02 + strength * 0.10;
            double high = low + 0.08 + strength * 0.12;
            double tr = fx_clamp(e->p[0], 0, 1), tg = fx_clamp(e->p[1], 0, 1), tb = fx_clamp(e->p[2], 0, 1);
            sa(f, ",format=gray,edgedetect=low=%.4f:high=%.4f%s,eq=contrast=1.35,format=rgb24",
               low, high, pen ? ",negate" : "");
            if (!pen)
                sa(f, ",lutrgb=r='clip(val*%.5f,0,255)':g='clip(val*%.5f,0,255)':b='clip(val*%.5f,0,255)'",
                   tr, tg, tb);
            break;
        }
        case FXE_WIGGLE: {
            double amp = fx_clamp(e->p[0], 0, 100) / 100.0;
            if (amp <= 0) break;
            double freq = fx_clamp(e->p[1], 0.05, 50);
            double speed = fx_clamp(e->p[2], 0, 20);
            double ax = amp * w * 0.18, ay = amp * h * 0.08;
            sa(f, ",format=rgba,geq="
                  "r='r(X+%.5f*sin(2*PI*(%.5f*Y/%d+%.5f*T)),Y+%.5f*cos(2*PI*(%.5f*X/%d+%.5f*T)))':"
                  "g='g(X+%.5f*sin(2*PI*(%.5f*Y/%d+%.5f*T)),Y+%.5f*cos(2*PI*(%.5f*X/%d+%.5f*T)))':"
                  "b='b(X+%.5f*sin(2*PI*(%.5f*Y/%d+%.5f*T)),Y+%.5f*cos(2*PI*(%.5f*X/%d+%.5f*T)))':"
                  "a='alpha(X,Y)'",
               ax, freq, h, speed, ay, freq, w, speed,
               ax, freq, h, speed, ay, freq, w, speed,
               ax, freq, h, speed, ay, freq, w, speed);
            break;
        }
        case FXE_FISHEYE: {
            double amt = fx_clamp(e->p[0], -1, 1);
            if (fabs(amt) < 1e-4) break;
            double cx = fx_clamp(e->p[1], 0, 1), cy = fx_clamp(e->p[2], 0, 1);
            sa(f, ",lenscorrection=cx=%.5f:cy=%.5f:k1=%.5f:k2=%.5f:i=bilinear:fc=black@0",
               cx, cy, -amt, -amt * 0.15);
            break;
        }
        case FXE_DUOCHROME: {
            double r0 = fx_clamp(e->p[0], 0, 1) * 255, g0 = fx_clamp(e->p[1], 0, 1) * 255, b0 = fx_clamp(e->p[2], 0, 1) * 255;
            double r1 = fx_clamp(e->p[3], 0, 1) * 255, g1 = fx_clamp(e->p[4], 0, 1) * 255, b1 = fx_clamp(e->p[5], 0, 1) * 255;
            const char *L = "(0.299*r(X,Y)+0.587*g(X,Y)+0.114*b(X,Y))";
            sa(f, ",format=rgba,geq="
                  "r='clip(%.4f+(%.4f)*(%s)/255,0,255)':"
                  "g='clip(%.4f+(%.4f)*(%s)/255,0,255)':"
                  "b='clip(%.4f+(%.4f)*(%s)/255,0,255)':a='alpha(X,Y)'",
               r0, r1 - r0, L, g0, g1 - g0, L, b0, b1 - b0, L);
            break;
        }
        case FXE_GLOW:
        case FXE_GLOWPRO: {
            double radius = fx_clamp(e->p[0], 0, 0.4) * fmin(w, h);
            double intensity = fx_clamp(e->p[1], 0, 1);
            if (intensity <= 0) break;
            if (radius < 0.5) radius = 0.5;
            double sat = e->p[6] > 0.01 ? e->p[6] : 1;
            double hue = e->p[7] * 360.0;
            double vig = fx_clamp(e->p[8], 0, 1);
            if (e->p[9] > 0.5) {
                double tr = fx_clamp(e->p[3], 0, 1), tg = fx_clamp(e->p[4], 0, 1), tb = fx_clamp(e->p[5], 0, 1);
                sa(f, ",format=rgba,colorchannelmixer="
                      "rr=%.5f:rg=%.5f:rb=%.5f:ra=0:gr=%.5f:gg=%.5f:gb=%.5f:ga=0:"
                      "br=%.5f:bg=%.5f:bb=%.5f:ba=0:ar=0:ag=0:ab=0:aa=1",
                   0.299*tr, 0.587*tr, 0.114*tr, 0.299*tg, 0.587*tg, 0.114*tg,
                   0.299*tb, 0.587*tb, 0.114*tb);
            }
            if (fabs(sat - 1) > 1e-4 || fabs(hue) > 1e-4)
                sa(f, ",format=rgba,eq=saturation=%.5f,hue=h=%.5f", sat, hue);
            sa(f, ",format=rgba,split[%s][%s];", l2, l3);
            sa(f, "[%s]gblur=sigma=%.4f,lutrgb=r='val*%.5f':g='val*%.5f':b='val*%.5f':a='val'[%s];",
               l3, radius, fx_clamp(e->p[3],0,1), fx_clamp(e->p[4],0,1), fx_clamp(e->p[5],0,1), l3);
            sa(f, "[%s][%s]blend=all_mode=screen:all_opacity=%.4f,format=rgba", l2, l3, intensity);
            if (vig > 0.001) sa(f, ",vignette=angle=%.5f", vig * M_PI * 0.25);
            break;
        }
        case FXE_ECHO: {
            int nf = (int)fx_clamp(e->p[0], 2, 8);
            double op = fx_clamp(e->p[1], 0, 1);
            char w[128];
            size_t wl = 0;
            for (int i = 0; i < nf; i++) {
                double wt = i == 0 ? 1.0 : op * pow(0.55, i - 1);
                int k = snprintf(w + wl, sizeof w - wl, "%s%.4f", i ? " " : "", wt);
                if (k < 0 || (size_t)k >= sizeof w - wl) break;
                wl += (size_t)k;
            }
            sa(f, ",format=rgba,tmix=frames=%d:weights='%s',format=rgba", nf, w);
            break;
        }
        case FXE_SHAKE: {
            double amp = fx_clamp(e->p[0], 0, 200);
            double frq = fx_clamp(e->p[1], 0.1, 30);
            int a = (int)lround(amp);
            if (a >= w / 2 - 1) a = w / 2 - 2;
            if (a >= h / 2 - 1) a = h / 2 - 2;
            if (a < 1) break;
            sa(f, ",crop=iw-%d:ih-%d:x='%d+%d*sin(2*PI*%.4f*t)':y='%d+%d*cos(2*PI*%.4f*t)',"
                  "pad=iw+%d:ih+%d:x=%d:y=%d:color=black@0", 2*a, 2*a, a, a, frq, a, a, frq*1.31, 2*a, 2*a, a, a);
            break;
        }
        case FXE_VIGNETTE: {
            double str = fx_clamp(e->p[0], 0, 1);
            if (str <= 0) break;
            double rad = fx_clamp(e->p[1], 0, 2);
            double soft = fmax(0.01, e->p[2]);
            double cx = fx_clamp(e->p[3], 0, 1) * w;
            double cy = fx_clamp(e->p[4], 0, 1) * h;
            double norm = 0.5 * fmin(w, h);
            Str fct = {0};
            sa(&fct, "1-%.5f*pow(clip((sqrt(pow((X-%.4f)/%.4f,2)+pow((Y-%.4f)/%.4f,2))-%.5f)/%.5f,0,1),2)"
                     "*(3-2*clip((sqrt(pow((X-%.4f)/%.4f,2)+pow((Y-%.4f)/%.4f,2))-%.5f)/%.5f,0,1))",
               str, cx, norm, cy, norm, rad, soft, cx, norm, cy, norm, rad, soft);
            sa(f, ",format=rgba,geq=r='clip(r(X,Y)*(%s),0,255)':"
                  "g='clip(g(X,Y)*(%s),0,255)':b='clip(b(X,Y)*(%s),0,255)':a='alpha(X,Y)'",
               fct.s, fct.s, fct.s);
            sfree(&fct);
            break;
        }
        case FXE_CROP: {
            double xs = fx_clamp(e->p[1], 0.05, 1);
            double ys = fx_clamp(e->p[2], 0.05, 1);
            int cw = (int)lround(w * xs), ch = (int)lround(h * ys);
            if (cw < 1) cw = 1;
            if (ch < 1) ch = 1;
            if (cw > w) cw = w;
            if (ch > h) ch = h;
            int anchor = (int)e->p[0];
            int xoff = (w - cw) / 2, yoff = (h - ch) / 2;
            if (anchor == 0 || anchor == 6) xoff = 0;
            else if (anchor == 5 || anchor == 7) xoff = w - cw;
            if (anchor == 0 || anchor == 1) yoff = 0;
            else if (anchor == 3 || anchor == 6 || anchor == 7) yoff = h - ch;
            double op = fx_clamp(e->p[6], 0, 1);
            if (cw == w && ch == h && op >= 0.999) break;
            if (cw < w || ch < h)
                sa(f, ",crop=%d:%d:%d:%d,pad=%d:%d:%d:%d:color=black@0", cw, ch, xoff, yoff, w, h, xoff, yoff);
            if (fabs(e->p[5]) > 1e-4)
                sa(f, ",rotate=%.6f*PI/180:fillcolor=black@0:ow=iw:oh=ih", e->p[5]);
            if (op < 0.999) sa(f, ",format=rgba,colorchannelmixer=aa=%.6f", op);
            break;
        }
        case FXE_CHROMAKEY: {
            double kr = fx_clamp(e->p[0], 0, 1), kg = fx_clamp(e->p[1], 0, 1), kb = fx_clamp(e->p[2], 0, 1);
            double low = fx_clamp(e->p[3], 0, 1), high = fx_clamp(e->p[4], 0, 1);
            double blur = fx_clamp(e->p[5], 0, 1);
            if (high <= low + 1e-5) high = low + 1e-5;
            double yk = 0.299 * kr + 0.587 * kg + 0.114 * kb;
            double cbk = (kb - yk) / 1.772, crk = (kr - yk) / 1.402;
            Str ex = {0};
            sa(&ex, "clip((2.0*sqrt(pow((b(X,Y)/255.0-(0.299*(r(X,Y)/255.0)+0.587*(g(X,Y)/255.0)+0.114*(b(X,Y)/255.0)))/1.772-(%.7f),2)"
                     "+pow((r(X,Y)/255.0-(0.299*(r(X,Y)/255.0)+0.587*(g(X,Y)/255.0)+0.114*(b(X,Y)/255.0)))/1.402-(%.7f),2))-%.7f)/%.7f,0,1)",
               cbk, crk, low, high - low);
            if (e->ip[0]) {
                sa(f, ",format=rgba,geq=r='clip(255*(%s),0,255)':g='clip(255*(%s),0,255)':"
                      "b='clip(255*(%s),0,255)':a='255'", ex.s, ex.s, ex.s);
            } else {
                sa(f, ",format=rgba,geq=r='r(X,Y)':g='g(X,Y)':b='b(X,Y)':a='clip(255*(%s),0,255)'", ex.s);
                if (blur > 0.001) {
                    double sigma = blur * fmin(w, h) * 0.05;
                    if (sigma < 0.5) sigma = 0.5;
                    sa(f, ",format=rgba,split[%s][%s];[%s]alphaextract,gblur=sigma=%.4f[%s];[%s][%s]alphamerge",
                       l2, l3, l3, sigma, l4, l2, l4);
                }
            }
            sfree(&ex);
            break;
        }
        case FXE_LENSFLARE: {
            double inten = fx_clamp(e->p[7], 0, 1);
            if (inten <= 0) break;
            double lx = fx_clamp(e->p[3], 0, 1) * w;
            double ly = fx_clamp((e->p[4] + 1.0) * 0.5, 0, 1) * h;
            double sz = fmax(0.05, e->p[9]);
            double sig = fmax(2.0, 0.035 * fmin(w, h) * sz);
            double cx = w * 0.5, cy = h * 0.5;
            Str fl = {0};
            sa(&fl, "exp(-(pow(X-%.4f,2)+pow(Y-%.4f,2))/(2*%.4f*%.4f))", lx, ly, sig, sig);
            sa(&fl, "+0.45*exp(-(pow(X-%.4f,2)+pow(Y-%.4f,2))/(2*%.4f*%.4f))", lx, ly, sig*3, sig*3);
            sa(&fl, "+0.55*pow(max(0,cos(12*atan2(Y-%.4f,X-%.4f))),8)"
                    "*exp(-sqrt(pow(X-%.4f,2)+pow(Y-%.4f,2))/(%.4f))", ly, lx, lx, ly, sig*4);
            for (int g = 0; g < 3; g++) {
                double t = 0.55 + g * 1.15 + e->p[10] * 0.4;
                double gx = lx + (cx - lx) * t, gy = ly + (cy - ly) * t;
                double gr = sig * (0.45 + g * 0.3);
                sa(&fl, "+%.3f*exp(-(pow(X-%.4f,2)+pow(Y-%.4f,2))/(2*%.4f*%.4f))",
                   0.28 / (g + 1), gx, gy, gr, gr);
            }
            double cr = fx_clamp(e->p[0], 0, 1) * inten * 255.0;
            double cg = fx_clamp(e->p[1], 0, 1) * inten * 255.0;
            double cb = fx_clamp(e->p[2], 0, 1) * inten * 255.0;
            sa(f, ",format=rgba,geq="
                  "r='clip(r(X,Y)+(%s)*%.4f,0,255)':"
                  "g='clip(g(X,Y)+(%s)*%.4f,0,255)':"
                  "b='clip(b(X,Y)+(%s)*%.4f,0,255)':a='alpha(X,Y)'",
               fl.s, cr, fl.s, cg, fl.s, cb);
            sfree(&fl);
            break;
        }
        case FXE_FLIP:
            if ((int)e->p[0] & 1) sa(f, ",hflip");
            if ((int)e->p[0] & 2) sa(f, ",vflip");
            break;
        case FXE_MIRROR: {
            int m = (int)e->p[0];
            int horiz = m <= 2, first = m == 1 || m == 3;
            if (horiz) sa(f, ",crop=%d:%d:%d:0", w / 2, h, m == 1 ? 0 : w - w / 2);
            else sa(f, ",crop=%d:%d:0:%d", w, h / 2, m == 3 ? 0 : h - h / 2);
            sa(f, ",split[%s][%s];[%s]%s[%s];", l1, l2, l2, horiz ? "hflip" : "vflip", l3);
            if (first) sa(f, "[%s][%s]", l1, l3); else sa(f, "[%s][%s]", l3, l1);
            sa(f, "%s", horiz ? "hstack" : "vstack");
            break;
        }
        case FXE_MATRIX:
            if (e->ip[3])
                sa(f, ",format=rgba,colorchannelmixer=rr=%.5f:rg=%.5f:rb=%.5f:gr=%.5f:gg=%.5f:gb=%.5f:br=%.5f:bg=%.5f:bb=%.5f",
                   e->mtx[0], e->mtx[1], e->mtx[2], e->mtx[4], e->mtx[5], e->mtx[6], e->mtx[8], e->mtx[9], e->mtx[10]);
            break;
        case FXE_INVLUM:
            sa(f, ",format=yuva420p,lutyuv=y=negval");
            break;
        case FXE_PUNCH:
            sa(f, ",format=yuva420p,eq=contrast=%.4f:saturation=%.4f",
               1 + 0.25 * e->p[0], 1 + 0.35 * e->p[0]);
            break;
        case FXE_COOKIE: {
            char ip[2400], op[2400], rp[2400];
            if (!fx_cookie_masks(workdir, w, h, e, ip, op, rp, sizeof ip)) break;
            char lt[48], la[48], lm[48], lo[48], lc[48], lb[48], lr[48];
            fx_label(lt, sizeof lt, lbl, idx, "t");
            fx_label(la, sizeof la, lbl, idx, "a");
            fx_label(lm, sizeof lm, lbl, idx, "m");
            fx_label(lo, sizeof lo, lbl, idx, "o");
            fx_label(lc, sizeof lc, lbl, idx, "c");
            fx_label(lb, sizeof lb, lbl, idx, "b");
            fx_label(lr, sizeof lr, lbl, idx, "r");
            sa(f, ",format=rgba,split[%s][%s];[%s]alphaextract[%s];", l2, lt, lt, la);
            sa(f, "movie="); fesc(f, ip);
            sa(f, ",loop=loop=-1:size=1,setpts=N/%g/TB[%s];", P->fps, lm);
            if (e->ip[1]) sa(f, "[%s]negate[%s];", lm, lm);
            sa(f, "[%s][%s]blend=all_mode=multiply[%s];", la, lm, la);
            sa(f, "[%s][%s]alphamerge[%s];", l2, la, lo);
            sa(f, "color=c=0x%02x%02x%02x:s=%dx%d:r=%g,format=rgba[%s];",
               (int)lround(fx_clamp(e->p[7], 0, 1) * 255), (int)lround(fx_clamp(e->p[8], 0, 1) * 255),
               (int)lround(fx_clamp(e->p[9], 0, 1) * 255), w, h, P->fps, lc);
            sa(f, "movie="); fesc(f, e->ip[1] ? rp : op);
            sa(f, ",loop=loop=-1:size=1,setpts=N/%g/TB[%s];", P->fps, lb);
            sa(f, "[%s][%s]alphamerge[%s];", lc, lb, lr);
            if (e->ip[1])
                sa(f, "[%s][%s]overlay=x=0:y=0:format=auto:shortest=1", lo, lr);
            else
                sa(f, "[%s][%s]overlay=x=0:y=0:format=auto:shortest=1", lr, lo);
            break;
        }
        default:
            break;
        }
        idx++;
        i++;
    }
    (void)idx;
}

/* Fade in/out: multiply the layer's alpha by the Vegas fade curve. A small nullsrc+geq stream
 * makes the alpha mask, so the picture itself is untouched and transparent bars stay transparent. */
static void fade_mask(Str *f, Project *P, Clip *c, int w, int h, const char *workdir, int lbl, double skip, long N)
{
    if (c->fadein <= 0 && c->fadeout <= 0) return;
    double fps = P->fps, len = c->len, t0 = skip, t1 = skip + (N > 0 ? N : 1) / fps;
    int use_in = c->fadein > 0 && t0 < c->fadein - 1e-9;
    int use_out = c->fadeout > 0 && t1 > len - c->fadeout + 1e-9;
    if (!use_in && !use_out) return;
    Str ex = {0};
    if (use_in) {
        Str u = {0};
        sa(&u, "min(max((T+%.9f)/%.9f,0),1)", t0, c->fadein);
        fade_curve_expr(&ex, c->fadein_curve, u.s);
        sfree(&u);
    }
    if (use_out) {
        if (ex.n) sa(&ex, "*");
        Str u = {0};
        sa(&u, "min(max((T+%.9f-%.9f)/%.9f,0),1)", t0, len - c->fadeout, c->fadeout);
        sa(&ex, "(1-");
        fade_curve_expr(&ex, c->fadeout_curve, u.s);
        sa(&ex, ")");
        sfree(&u);
    }
    char l1[32], l2[32], l3[32], l4[32];
    snprintf(l1, sizeof l1, "fm%d_1", lbl);
    snprintf(l2, sizeof l2, "fm%d_2", lbl);
    snprintf(l3, sizeof l3, "fm%d_3", lbl);
    snprintf(l4, sizeof l4, "fm%d_4", lbl);
    sa(f, ",format=rgba,split[%s][%s];[%s]alphaextract[%s];", l1, l2, l2, l3);
    sa(f, "nullsrc=s=%dx%d:r=%g,format=gray,geq=lum='255*(%s)',trim=end_frame=%ld[%s];",
       w, h, fps, ex.s, N > 0 ? N : 1, l4);
    sa(f, "[%s][%s]blend=all_mode=multiply[%s];[%s][%s]alphamerge", l3, l4, l3, l1, l3);
    sfree(&ex);
    (void)workdir;
}

/* Drop shadow: a blurred, offset, see-through dark copy of the picture behind it (following its
 * shape, so a picture-in-picture or text-shaped clip gets the right outline). The layer grows, so
 * its size and position change. */
static void shadow(Str *f, Project *P, Clip *c, int *w, int *h, int *ox, int *oy, double rx, double ry, int lbl)
{
    if (!c->has_shadow) return;
    int dx = (int)lround(c->sh_dx * rx), dy = (int)lround(c->sh_dy * ry), b = (int)lround(c->sh_blur * ry);
    int m = 2 * b + 2, L = (dx < 0 ? -dx : 0) + m, T = (dy < 0 ? -dy : 0) + m;
    int CW = even(*w + abs(dx) + 2 * m), CH = even(*h + abs(dy) + 2 * m);
    sa(f, ",format=yuva420p,split[shp%d][shs%d];[shs%d]format=rgba,"
          "colorchannelmixer=rr=0:rg=0:rb=0:gr=0:gg=0:gb=0:br=0:bg=0:bb=0:aa=%.4f,"
          "pad=%d:%d:%d:%d:color=black@0,format=yuva420p", lbl, lbl, lbl, c->sh_op, CW, CH, L + dx, T + dy);
    if (b > 0) sa(f, ",gblur=sigma=%d", b);
    sa(f, "[shb%d];[shb%d][shp%d]overlay=x=%d:y=%d:format=auto", lbl, lbl, lbl, L, T);
    *ox -= L; *oy -= T; *w = CW; *h = CH;
    (void)P;
}

/* Video clip chain, Vegas's model: the clip's rect (x y w h, default the whole frame) is where
 * the frame lands. Without a window the media is fitted into it; with win=cx,cy,w,h (in the
 * source's own pixels, src=WxH) that window is fitted into it keeping its shape. Everything
 * else is transparent, so tracks below show through. *outw x *outh is the picture's size,
 * *ox, *oy where it goes on the frame. */
static void video_chain(Str *f, Project *P, const Opt *o, Clip *c, double in, double ln, long R, long N,
                        double skip, int *outw, int *outh, int *ox, int *oy, int lbl, const char *workdir)
{
    double rx = (double)o->W / P->W, ry = (double)o->H / P->H, fps = P->fps;
    int RW = even((c->w ? c->w : P->W) * rx), RH = even((c->h ? c->h : P->H) * ry);
    int Sw, Sh;
    /* Start from this piece's first kept frame, not from the file's absolute timestamp: some
     * files start their video a frame or more after zero, and subtracting the in-point as a
     * decimal made setpts land just below a frame boundary (ffmpeg floors it), which opened
     * a one-frame hole at cuts and made clips flash black. Exactly N frames are kept. */
    sa(f, "trim=start=%.6f:duration=%.6f,setpts=(PTS-STARTPTS)/%.6f,fps=%g:start_time=0,trim=end_frame=%ld",
       in, (ln + 2.0 / fps) * c->speed, c->speed, fps, N);
    if (c->reverse) sa(f, ",reverse");
    if (c->has_win) {
        int SW = c->srcw, SH = c->srch, fh = c->flip & 1, fv = c->flip & 2;
        Media *m = &P->m[c->media];
        if ((SW < 2 || SH < 2) && m->w > 0 && m->h > 0) { SW = m->w; SH = m->h; }
        if (SW < 2 || SH < 2) { SW = P->W; SH = P->H; }
        double *k0 = c->win, *k1 = c->win2;
        double T = c->wint > 0 ? c->wint : (c->has_win2 ? c->len : 1.0);
        double cx0 = fh ? SW - k0[0] : k0[0], cx1 = fh ? SW - k1[0] : k1[0];
        double cy0 = fv ? SH - k0[1] : k0[1], cy1 = fv ? SH - k1[1] : k1[1];
        double fcx0 = cx0, fcx1 = cx1, fcy0 = cy0, fcy1 = cy1;
        int AW = m->w, AH = m->h;
        if (AW < 2 || AH < 2) { AW = SW; AH = SH; }
        int FW = AW > 0 ? AW : SW, FH = AH > 0 ? AH : SH;
        int fsame = AW > 0 && AH > 0;   /* fast-path coordinates match the file */
        double wk0[5], wk1[5];
        if (AW > 0 && AH > 0 && (AW != SW || AH != SH)) {
            /* Vegas scales the Pan/Crop layout separately in x and y when the source has
             * another size: a full-frame window stays a full frame (a square source turns a
             * 4:3 window into a square one). Do not letterbox the source inside the old frame. */
            double ux = (double)AW / SW, uy = (double)AH / SH;
            wk0[0] = cx0 * ux; wk0[1] = cy0 * uy; wk0[2] = k0[2] * ux; wk0[3] = k0[3] * uy; wk0[4] = k0[4];
            wk1[0] = cx1 * ux; wk1[1] = cy1 * uy; wk1[2] = k1[2] * ux; wk1[3] = k1[3] * uy; wk1[4] = k1[4];
            k0 = wk0; k1 = wk1;
            cx0 = fcx0 = wk0[0]; cy0 = fcy0 = wk0[1];
            cx1 = fcx1 = wk1[0]; cy1 = fcy1 = wk1[1];
            SW = AW; SH = AH; FW = AW; FH = AH; fsame = 1;
        }
        int fixed_zoom = fabs(k0[2] - k1[2]) < 1e-6 && fabs(k0[3] - k1[3]) < 1e-6;
        int turned = fabs(k0[4]) > 1e-9 || fabs(k1[4]) > 1e-9;
        int still = fixed_zoom && fabs(cx0 - cx1) < 1e-6 && fabs(cy0 - cy1) < 1e-6;
        int has_fx = c->nfx > 0;
        double fww = k0[2], fwh = k0[3];
        double k = fmin(RW / fww, RH / fwh);
        int inside = fcx0 - fww / 2 >= -0.5 && fcx1 - fww / 2 >= -0.5 && fcx0 + fww / 2 <= FW + 0.5 &&
                     fcx1 + fww / 2 <= FW + 0.5 && fcy0 - fwh / 2 >= -0.5 && fcy1 - fwh / 2 >= -0.5 &&
                     fcy0 + fwh / 2 <= FH + 0.5 && fcy1 + fwh / 2 <= FH + 0.5;
        if (fixed_zoom && !turned && fsame && (inside || (still && !has_fx))) {
            if (fh) sa(f, ",hflip");
            if (fv) sa(f, ",vflip");
            Sw = even(fww * k); Sh = even(fwh * k);
            if (inside) {
                /* the window is all picture: crop it (it may pan over time) and resize once */
                int cw = (int)lround(fww), chh = (int)lround(fwh);
                if (cw > FW) cw = FW;
                if (chh > FH) chh = FH;
                Str xe = {0}, ye = {0};
                lerp(&xe, fcx0 - cw / 2.0, fcx1 - cw / 2.0, skip, T);
                lerp(&ye, fcy0 - chh / 2.0, fcy1 - chh / 2.0, skip, T);
                sa(f, ",crop=w=%d:h=%d:x='%s':y='%s',scale=%d:%d,setsar=1", cw, chh, xe.s, ye.s, Sw, Sh);
                sfree(&xe); sfree(&ye);
                effects(f, P, c, Sw, Sh, workdir, lbl, skip);
                *ox = (int)lround(c->x * rx + RW / 2.0 - Sw / 2.0);
                *oy = (int)lround(c->y * ry + RH / 2.0 - Sh / 2.0);
            } else {
                /* still zoom-out (picture-in-picture): only the visible part of the source is drawn,
                 * at its place on the frame; the rest of the window stays see-through */
                double sx0 = Sw / 2.0 - fcx0 * k, sy0 = Sh / 2.0 - fcy0 * k;      /* source origin in the window */
                double ax = fmax(0, sx0), ay = fmax(0, sy0);
                double bx = fmin(Sw, sx0 + FW * k), by = fmin(Sh, sy0 + FH * k);
                int vw = even(bx - ax), vh = even(by - ay);
                if (bx - ax < 2 || by - ay < 2) { ax = ay = 0; vw = vh = 2; }    /* nothing visible */
                double qx = (ax - sx0) / k, qy = (ay - sy0) / k, qw = vw / k, qh = vh / k;
                int iqx = (int)floor(qx), iqy = (int)floor(qy), iqw = (int)lround(qw), iqh = (int)lround(qh);
                if (iqw < 1) iqw = 1;
                if (iqh < 1) iqh = 1;
                if (iqx + iqw > FW) iqx = FW - iqw;
                if (iqy + iqh > FH) iqy = FH - iqh;
                if (iqx < 0) iqx = 0;
                if (iqy < 0) iqy = 0;
                sa(f, ",crop=%d:%d:%d:%d,scale=%d:%d,setsar=1", iqw > FW ? FW : iqw, iqh > FH ? FH : iqh, iqx, iqy, vw, vh);
                *ox = (int)lround(c->x * rx + RW / 2.0 - Sw / 2.0 + ax);
                *oy = (int)lround(c->y * ry + RH / 2.0 - Sh / 2.0 + ay);
                Sw = vw; Sh = vh;
            }
            if (c->opacity < 1) sa(f, ",format=rgba,colorchannelmixer=aa=%.4f", c->opacity);
            fade_mask(f, P, c, Sw, Sh, workdir, lbl, skip, N);
            shadow(f, P, c, &Sw, &Sh, ox, oy, rx, ry, lbl);
            sa(f, ",setpts=PTS+round(%ld/(%g*TB))", R, fps);
            *outw = Sw; *outh = Sh;
            return;
        }
        Str ww = {0}, wh = {0}, kx = {0}, cxe = {0}, cye = {0};
        lerp(&ww, k0[2], k1[2], skip, T);
        lerp(&wh, k0[3], k1[3], skip, T);
        sa(&kx, "min(%d/%s,%d/%s)", RW, ww.s, RH, wh.s);      /* source pixels -> output pixels */
        lerp(&cxe, cx0, cx1, skip, T);
        lerp(&cye, cy0, cy1, skip, T);
        double kk0 = fmin(RW / k0[2], RH / k0[3]);
        Sw = even(k0[2] * kk0); Sh = even(k0[3] * kk0);
        int rot = fabs(k0[4]) > 1e-9 || fabs(k1[4]) > 1e-9;
        int Dw = rot ? even(sqrt((double)Sw * Sw + (double)Sh * Sh) + 4) : Sw, Dh = rot ? Dw : Sh;
        /* the real file may differ in size from the one the window was made on */
        if (fsame) sa(f, ",format=yuva420p");
        else sa(f, ",format=yuva420p,scale=%d:%d:force_original_aspect_ratio=decrease,pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=black@0,setsar=1",
                SW, SH, SW, SH);
        if (fh) sa(f, ",hflip");
        if (fv) sa(f, ",vflip");
        {   /* Resize only the part of the source the window can ever show (both keyframes, turned
             * at the larger angle), not the whole frame, every frame. */
            double am = fmax(fabs(k0[4]), fabs(k1[4])) * M_PI / 180, ca = fabs(cos(am)), sn = fabs(sin(am));
            double x0 = 1e18, y0 = 1e18, x1 = -1e18, y1 = -1e18;
            double kc[2][4] = {{cx0, cy0, k0[2], k0[3]}, {cx1, cy1, k1[2], k1[3]}};
            for (int q = 0; q < 2; q++) {
                double hx = kc[q][2] / 2 * ca + kc[q][3] / 2 * sn, hy = kc[q][2] / 2 * sn + kc[q][3] / 2 * ca;
                x0 = fmin(x0, kc[q][0] - hx); x1 = fmax(x1, kc[q][0] + hx);
                y0 = fmin(y0, kc[q][1] - hy); y1 = fmax(y1, kc[q][1] + hy);
            }
            int bx = (int)floor(fmax(0, x0 - 2)), by = (int)floor(fmax(0, y0 - 2));
            int bw = ((int)ceil(fmin(SW, x1 + 2)) - bx) & ~1, bh = ((int)ceil(fmin(SH, y1 + 2)) - by) & ~1;
            if (bw >= 4 && bh >= 4 && (double)bw * bh < 0.8 * SW * SH) {
                sa(f, ",crop=%d:%d:%d:%d", bw, bh, bx, by);
                sfree(&cxe); sfree(&cye);
                lerp(&cxe, cx0 - bx, cx1 - bx, skip, T);
                lerp(&cye, cy0 - by, cy1 - by, skip, T);
                SW = bw; SH = bh;
            }
        }
        sa(f, ",scale=w='%d*%s':h='%d*%s':eval=frame", SW, kx.s, SH, kx.s);
        sa(f, "[pc%d];color=c=black@0:s=%dx%d:r=%g:d=%.6f,format=yuva420p[cb%d];[cb%d][pc%d]overlay="
              "x='%d/2-%s*%s':y='%d/2-%s*%s':eval=frame:shortest=1:format=auto",
           lbl, Dw, Dh, fps, N / fps, lbl, lbl, lbl, Dw, cxe.s, kx.s, Dh, cye.s, kx.s);
        if (rot) {   /* the window turns about its centre: turn the fixed-size canvas, cut the window out */
            sa(f, ",rotate=a='");
            lerp(f, k0[4] * M_PI / 180, k1[4] * M_PI / 180, skip, T);
            sa(f, "':ow=iw:oh=ih:c=none,crop=%d:%d", Sw, Sh);
        }
        sa(f, ",setsar=1");
        sfree(&ww); sfree(&wh); sfree(&kx); sfree(&cxe); sfree(&cye);
    } else {
        Sw = RW; Sh = RH;
        Media *m = &P->m[c->media];
        if (m->w > 0 && m->h > 0 && fabs((double)m->w / m->h - (double)RW / RH) < 0.01)
            sa(f, ",scale=%d:%d,setsar=1", RW, RH);     /* fills its slot: no see-through bars needed */
        else
            sa(f, ",scale=%d:%d:force_original_aspect_ratio=decrease,format=yuva420p,pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=black@0,setsar=1",
               RW, RH, RW, RH);
        if (c->flip & 1) sa(f, ",hflip");
        if (c->flip & 2) sa(f, ",vflip");
    }
    effects(f, P, c, Sw, Sh, workdir, lbl, skip);
    if (c->opacity < 1) sa(f, ",format=rgba,colorchannelmixer=aa=%.4f", c->opacity);
    fade_mask(f, P, c, Sw, Sh, workdir, lbl, skip, N);
    *ox = (int)lround(c->x * rx + RW / 2.0 - Sw / 2.0);
    *oy = (int)lround(c->y * ry + RH / 2.0 - Sh / 2.0);
    shadow(f, P, c, &Sw, &Sh, ox, oy, rx, ry, lbl);
    sa(f, ",setpts=PTS+round(%ld/(%g*TB))", R, fps);    /* add R frames, rounding to the nearest tick */
    *outw = Sw; *outh = Sh;
    (void)ln;
}

/* One ffmpeg input. By default each file is decoded once per chunk and split into a branch per
 * clip: cheap when clips reuse the same part of a short source (YTPMV-style). With --seek every
 * clip piece gets its own input that jumps straight to its in-point (-ss) and reads only its
 * own length (-t): better when clips come from all over a long source, worse otherwise (each
 * seek decodes from the previous keyframe). */
typedef struct { int media; double ss, t; int loop; } InSpec;

static int add_input(Project *P, const Opt *o, InSpec *ins, int *nins, int media, double in, double need)
{
    Media *m = &P->m[media];
    InSpec *s = &ins[*nins];
    s->media = media; s->ss = -1; s->t = -1; s->loop = 1;
    if (!o->shared && !is_image(m->path)) {
        if (m->dur > 0 && in >= m->dur) in = fmod(in, m->dur);   /* same as looping the file */
        s->ss = in; s->t = need + 0.1;
        s->loop = !(m->dur > 0) || in + need > m->dur - 1e-3;
    }
    return (*nins)++;
}

/* Build one chunk's filter graph; ins[] gets the inputs to pass as -i (in order). */
static void build_graph(Project *P, const Opt *o, Clip **vis, int nvis, double t0, double t1, int audio,
                        const char *workdir, Str *f, InSpec *ins, int *nins)
{
    double D = t1 - t0;
    int W = o->W, H = o->H;
    double rx = (double)W / P->W, ry = (double)H / P->H;
    int *loc = malloc(sizeof(int) * (size_t)(P->nm ? P->nm : 1));
    int *vcnt = calloc((size_t)(P->nm ? P->nm : 1), sizeof(int));
    int *acnt = calloc((size_t)(P->nm ? P->nm : 1), sizeof(int));
    int *vseen = calloc((size_t)(P->nm ? P->nm : 1), sizeof(int));
    int *aseen = calloc((size_t)(P->nm ? P->nm : 1), sizeof(int));
    for (int i = 0; i < P->nm; i++) loc[i] = -1;
    *nins = 0;
    double rel, in, ln, skip;
    long R, N;
    double fps = P->fps;

    /* shared mode: one input per file, split into a branch per clip */
    if (o->shared) {
        for (int i = 0; i < nvis; i++) {
            Clip *c = vis[i];
            if (c->kind != K_VIDEO || !frames(c, t0, t1, fps, &in, &skip, &R, &N)) continue;
            if (loc[c->media] < 0) loc[c->media] = add_input(P, o, ins, nins, c->media, 0, 0);
            vcnt[c->media]++;
        }
        if (audio)
            for (int i = 0; i < P->nc; i++) {
                Clip *c = &P->c[i];
                if (c->kind != K_AUDIO || !cut(c, t0, t1, &rel, &in, &ln, &skip)) continue;
                int am = audio_media_of(c);
                if (loc[am] < 0) loc[am] = add_input(P, o, ins, nins, am, 0, 0);
                acnt[am]++;
            }
    }
    for (int i = 0; i < P->nm && o->shared; i++) {
        if (vcnt[i]) {
            sa(f, "[%d:v]split=%d", loc[i], vcnt[i]);
            for (int k = 0; k < vcnt[i]; k++) sa(f, "[v%d_%d]", i, k);
            sa(f, ";\n");
        }
        if (acnt[i]) {
            sa(f, "[%d:a]asplit=%d", loc[i], acnt[i]);
            for (int k = 0; k < acnt[i]; k++) sa(f, "[a%d_%d]", i, k);
            sa(f, ";\n");
        }
    }

    /* picture: stack visual clips, lowest track first */
    sa(f, "color=c=%s:s=%dx%d:r=%g:d=%.6f,format=yuv420p[b0];\n", P->bg, W, H, P->fps, D);
    int layer = 0;
    for (int i = 0; i < nvis; i++) {
        Clip *c = vis[i];
        if (!frames(c, t0, t1, fps, &in, &skip, &R, &N)) continue;
        double nd = N / fps;
        ln = nd;
        if (c->reverse) {
            in = c->in + c->len * c->speed - (skip + ln) * c->speed;
            if (in < 0) in = 0;
        }
        int L = layer, bw, bh;
        int px = (int)lround(c->x * rx), py = (int)lround(c->y * ry);
        int blended = strcmp(c->blend, "normal") != 0;
        int cw = W, chh = H;      /* size of a blended colour layer (clipped to the frame) */
        if (c->kind == K_VIDEO) {
            /* An in-point past the end of the file means "looped": wrap it into the file, or the
             * looping input would be decoded over and over just to get there. */
            if (P->m[c->media].dur > 0 && in >= P->m[c->media].dur) in = fmod(in, P->m[c->media].dur);
            if (o->shared) sa(f, "[v%d_%d]", c->media, vseen[c->media]++);
            else {   /* its own input, already at the in-point */
                sa(f, "[%d:v]", add_input(P, o, ins, nins, c->media, in, (N + 2) / fps * c->speed));
                in = 0;
            }
            video_chain(f, P, o, c, in, ln, R, N, skip, &bw, &bh, &px, &py, L, workdir);
            sa(f, "[l%d];\n", L);
        } else if (c->kind == K_COLOR || c->kind == K_NOISE) {
            int w = even((c->w ? c->w : P->W) * rx), h = even((c->h ? c->h : P->H) * ry);
            if (blended) {   /* blend needs equal sizes: work on the part of the frame it covers */
                int x0 = px < 0 ? 0 : px, y0 = py < 0 ? 0 : py;
                int x1 = px + w > W ? W : px + w, y1 = py + h > H ? H : py + h;
                if (x1 - x0 < 2 || y1 - y0 < 2) { sa(f, "[b%d]null[b%d];\n", L, L + 1); layer++; continue; }
                px = x0; py = y0; w = cw = (x1 - x0) & ~1; h = chh = (y1 - y0) & ~1;
            }
            const char *col = c->kind == K_NOISE ? (strcmp(c->color, "black") ? c->color : "0x808080") : c->color;
            sa(f, "color=c=");
            fesc(f, col);
            sa(f, ":s=%dx%d:r=%g:d=%.6f", w, h, P->fps, blended ? D : nd);
            if (c->kind == K_NOISE) sa(f, ",noise=alls=90:allf=t");
            effects(f, P, c, w, h, workdir, L, 0);
            double skip2 = t0 > c->start ? t0 - c->start : 0;
            fade_mask(f, P, c, w, h, workdir, L, skip2, N);
            if (blended) sa(f, ",format=gbrp[l%d];\n", L);   /* blend in RGB: YUV maths tints colours */
            else {
                if (c->opacity < 1) sa(f, ",format=rgba,colorchannelmixer=aa=%.4f", c->opacity);
                sa(f, ",setpts=PTS+round(%ld/(%g*TB))[l%d];\n", R, fps, L);
            }
        } else { /* text */
            char tf[2300];
            snprintf(tf, sizeof tf, "%s/text_%d.txt", workdir, c->line);
            FILE *t = fopen(tf, "w");
            if (t) { fputs(c->text, t); fclose(t); }
            int px_size = (int)lround(c->size * ry);
            sa(f, "color=c=black@0:s=%dx%d:r=%g:d=%.6f,format=rgba,drawtext=", W, H, P->fps, nd);
            const char *fontfile = NULL, *fontname = NULL;
            if (c->font[0]) {
                if (strchr(c->font, '/') || access(c->font, R_OK) == 0) fontfile = c->font;
                else {
                    const char *fb = font_fallback(c->font);
                    if (fb) fontfile = fb;
                    else fontname = c->font;
                }
            } else if (P->font[0]) fontfile = P->font;
            if (fontfile) { sa(f, "fontfile="); fesc(f, fontfile); sa(f, ":"); }
            else if (fontname) { sa(f, "font="); fesc(f, fontname); sa(f, ":"); }
            sa(f, "textfile="); fesc(f, tf);
            sa(f, ":fontsize=%d:fontcolor=", px_size < 4 ? 4 : px_size);
            fesc(f, c->color);
            if (c->has_tx) sa(f, ":x=%d", (int)lround(c->tx * rx));
            else if (c->text_align == 1) sa(f, ":x=0");
            else if (c->text_align == 2) sa(f, ":x=w-text_w");
            else sa(f, ":x=(w-text_w)/2");
            if (c->has_ty) sa(f, ":y=%d", (int)lround(c->ty * ry));
            else if (c->text_valign == 1) sa(f, ":y=0");
            else if (c->text_valign == 2) sa(f, ":y=h-text_h");
            else sa(f, ":y=(h-text_h)/2");
            sa(f, ":borderw=%d:bordercolor=black", px_size / 14 > 1 ? px_size / 14 : 1);
            effects(f, P, c, W, H, workdir, L, 0);
            if (c->opacity < 1) sa(f, ",colorchannelmixer=aa=%.4f", c->opacity);
            double skip2 = t0 > c->start ? t0 - c->start : 0;
            fade_mask(f, P, c, W, H, workdir, L, skip2, N);
            sa(f, ",setpts=PTS+round(%ld/(%g*TB))[l%d];\n", R, fps, L);
            px = py = 0;
        }
        if (blended)   /* cut the covered part, blend it in RGB, put it back for the clip's frames */
            sa(f, "[b%d]split[bs%d][bc%d];[bc%d]crop=%d:%d:%d:%d,format=gbrp[g%d];[g%d][l%d]blend=all_mode=%s:"
                  "all_opacity=%.4f,format=yuv420p[bl%d];[bs%d][bl%d]overlay=x=%d:y=%d:"
                  "enable='between(t,%.6f,%.6f)'[b%d];\n",
               L, L, L, L, cw, chh, px, py, L, L, L, c->blend, c->opacity, L, L, L, px, py,
               (R - 0.5) / fps, (R + N - 0.5) / fps, L + 1);
        else
            sa(f, "[b%d][l%d]overlay=x=%d:y=%d:eof_action=pass:repeatlast=0,format=yuv420p[b%d];\n",
               L, L, px, py, L + 1);
        layer++;
    }
    sa(f, "[b%d]format=yuv420p", layer);
    if (P->ngfx) {
        /* Video Output FX: a project-wide chain after every layer has been composited. */
        Clip gc;
        memset(&gc, 0, sizeof gc);
        gc.kind = K_VIDEO;
        gc.fx = P->gfx;
        gc.nfx = P->ngfx;
        gc.len = D;
        gc.speed = 1;
        gc.opacity = 1;
        effects(f, P, &gc, W, H, workdir, 9000, 0);
    }
    sa(f, "[vout]");

    /* sound */
    if (audio) {
        sa(f, ";\n");
        int na = 0;
        for (int i = 0; i < P->nc; i++) {
            Clip *c = &P->c[i];
            if (c->kind != K_AUDIO || !cut(c, t0, t1, &rel, &in, &ln, &skip)) continue;
            int am = audio_media_of(c);
            if (c->reverse) {
                in = c->in + c->len * c->speed - (skip + ln) * c->speed;
                if (in < 0) in = 0;
            }
            if (P->m[am].dur > 0 && in >= P->m[am].dur) in = fmod(in, P->m[am].dur);
            if (o->shared) sa(f, "[a%d_%d]", am, aseen[am]++);
            else { sa(f, "[%d:a]", add_input(P, o, ins, nins, am, in, ln * c->speed)); in = 0; }
            sa(f, "atrim=start=%.6f:duration=%.6f,asetpts=PTS-STARTPTS,aresample=%d,"
                  "aformat=sample_fmts=fltp:channel_layouts=stereo", in, ln * c->speed, P->ar);
            if (c->reverse) sa(f, ",areverse");
            atempo(f, c->speed);
            double pitch_val = c->pitch;
            if (c->npitchk > 1) pitch_val = audio_key_at(c->pitch_t, c->pitch_v, c->npitchk, skip + ln * 0.5);
            int pitch_commands = c->npitchk > 1;
            char pitch_file[PATH_MAX] = "";
            if (pitch_commands) {
                snprintf(pitch_file, sizeof pitch_file, "%s/pitch_%d_%.6f.cmd", workdir, c->line, t0);
                FILE *pf = fopen(pitch_file, "w");
                if (!pf) pitch_commands = 0;
                else {
                    double r0 = pow(2, audio_key_at(c->pitch_t, c->pitch_v, c->npitchk, skip) / 12);
                    for (double kt = 0; kt <= ln + 1e-9; kt += 0.02) {
                        double pv = audio_key_at(c->pitch_t, c->pitch_v, c->npitchk, skip + kt);
                        fprintf(pf, "%.6f [enter] rubberband@rb%d pitch %.9f;\n", kt, c->line, pow(2, pv / 12));
                    }
                    fclose(pf);
                    sa(f, ",asendcmd=f="); fesc(f, pitch_file);
                    sa(f, ",rubberband@rb%d=pitch=%.9f", c->line, r0);
                }
            }
            if (!pitch_commands && pitch_val) {
                double r = pow(2, pitch_val / 12);
                if (P->rubberband) sa(f, ",rubberband=pitch=%.8f", r);
                else { sa(f, ",asetrate=%.3f,aresample=%d", P->ar * r, P->ar); atempo(f, 1 / r); }
            }
            if (c->nvolk > 1) {
                Str ve = {0};
                audio_vol_expr(&ve, c, skip);
                sa(f, ",volume=eval=frame:volume='%s'", ve.s);
                sfree(&ve);
            } else if (c->vol != 1) sa(f, ",volume=%.4f", c->vol);
            if (c->vib_f > 0) sa(f, ",vibrato=f=%g:d=%g", c->vib_f, c->vib_d);
            if (c->trem_f > 0) sa(f, ",tremolo=f=%g:d=%g", c->trem_f, c->trem_d);
            if (c->chorus) sa(f, ",chorus=0.6:0.9:50|60:0.4|0.32:0.25|0.4:2|1.3");
            if (c->flanger) sa(f, ",flanger");
            if (c->phaser) sa(f, ",aphaser");
            if (c->bass != 0) sa(f, ",bass=g=%g", c->bass);
            if (c->treble != 0) sa(f, ",treble=g=%g", c->treble);
            if (c->lowpass > 0) sa(f, ",lowpass=f=%g", c->lowpass);
            if (c->highpass > 0) sa(f, ",highpass=f=%g", c->highpass);
            if (c->crush > 0) sa(f, ",acrusher=bits=%g:mode=lin:aa=0", c->crush);
            if (c->echo_ms > 0) sa(f, ",aecho=0.8:0.85:%g:%g", c->echo_ms, c->echo_decay);
            if (c->reverb > 0)
                sa(f, ",aecho=0.8:0.9:40|70|110|160:%.3f|%.3f|%.3f|%.3f",
                   0.5 * c->reverb, 0.4 * c->reverb, 0.3 * c->reverb, 0.2 * c->reverb);
            if (c->fadein > 0 || c->fadeout > 0) {
                /* t is this piece's own time; skip says how far into the clip it starts */
                sa(f, ",volume='1");
                if (c->fadein > 0) {
                    Str u = {0};
                    sa(&u, "min(max((t+%.6f)/%.6f,0),1)", skip, c->fadein);
                    sa(f, "*");
                    fade_curve_expr(f, c->fadein_curve, u.s);
                    sfree(&u);
                }
                if (c->fadeout > 0) {
                    Str u = {0};
                    sa(&u, "min(max((t+%.6f-%.6f)/%.6f,0),1)", skip, c->len - c->fadeout, c->fadeout);
                    sa(f, "*(1-");
                    fade_curve_expr(f, c->fadeout_curve, u.s);
                    sa(f, ")");
                    sfree(&u);
                }
                sa(f, "':eval=frame");
            }
            sa(f, ",adelay=%ld:all=1[ae%d];\n", lround(rel * 1000), na++);
        }
        sa(f, "anullsrc=r=%d:cl=stereo:d=%.6f[sil];\n[sil]", P->ar, D);
        for (int i = 0; i < na; i++) sa(f, "[ae%d]", i);
        sa(f, "amix=inputs=%d:duration=longest:normalize=0,alimiter=limit=0.95:level=0,atrim=duration=%.6f[aout]",
           na + 1, D);
    }
    sa(f, "\n");
    free(loc); free(vcnt); free(acnt); free(vseen); free(aseen);
}

static void video_args(Str *c, const Opt *o)
{
    const char *v = o->vcodec;
    if (!strcmp(v, "libx264") || !strcmp(v, "libx265"))
        sa(c, " -c:v %s -preset %s -crf %d -pix_fmt yuv420p", v, o->preset, o->crf);
    else if (!strcmp(v, "libvpx-vp9"))
        sa(c, " -c:v %s -crf %d -b:v 0 -pix_fmt yuv420p", v, o->crf);
    else {
        sa(c, " -c:v %s", v);
        if (o->vb) sa(c, " -b:v %s", o->vb);
        else if (strstr(v, "mediacodec") || strstr(v, "nvenc") || strstr(v, "qsv") || strstr(v, "vaapi") ||
                 strstr(v, "videotoolbox"))
            sa(c, " -b:v 8M");   /* hardware encoders often pick a very low default */
        if (!strstr(v, "prores")) sa(c, " -pix_fmt yuv420p");
    }
}


/* ------------------------------------------------------------- VST bridge */

typedef struct {
    char path[PATH_MAX];                 /* bundle path for VST3, DLL path for VST2 */
    char binpath[PATH_MAX];              /* VST3 module binary inside the bundle */
    char native[16];                     /* standalone Linux program kind, if any */
    char name[256];
    char product[256];
    char vendor[256];
    int is_vst3, bits, modern;
} VstPlugin;

static VstPlugin g_vst[64];
static int g_nvst = 0;

static void path_stem_local(const char *in, char *out, size_t n)
{
    snprintf(out, n, "%s", in);
    char *dot = strrchr(out, '.'), *slash = strrchr(out, '/');
    if (dot && (!slash || dot > slash)) *dot = 0;
}

static void win_path(const char *in, char *out, size_t n)
{
    char ap[PATH_MAX];
    abs_path(in, ap, sizeof ap);
    if (ap[0] == '/') snprintf(out, n, "Z:%s", ap);
    else snprintf(out, n, "%s", ap);
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
}

static int pe_bits(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 32;
    unsigned char b[0x40];
    if (fread(b, 1, sizeof b, f) != sizeof b) { fclose(f); return 32; }
    fclose(f);
    if (b[0] != 'M' || b[1] != 'Z') return 32;
    uint32_t off = (uint32_t)b[0x3c] | ((uint32_t)b[0x3d] << 8) | ((uint32_t)b[0x3e] << 16) | ((uint32_t)b[0x3f] << 24);
    if (off + 6 > 0x1000) return 32;
    f = fopen(path, "rb");
    if (!f) return 32;
    if (fseek(f, (long)off, SEEK_SET) != 0 || fread(b, 1, 6, f) != 6) { fclose(f); return 32; }
    fclose(f);
    if (b[0] != 'P' || b[1] != 'E' || b[2] || b[3]) return 32;
    unsigned m = b[4] | (b[5] << 8);
    return m == 0x8664 ? 64 : 32;
}

static int vst_host_path(int bits, char *out, size_t n)
{
    const char *env = getenv(bits == 64 ? "TVED_VSTHOST64" : "TVED_VSTHOST32");
    if (env && *env) { snprintf(out, n, "%s", env); return 1; }
    char exe[PATH_MAX];
    ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (k > 0) {
        exe[k] = 0;
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = 0;
            snprintf(out, n, "%s/vsthost%d.exe", exe, bits);
            if (access(out, X_OK) == 0) return 1;
        }
    }
    snprintf(out, n, "./vsthost%d.exe", bits);
    if (access(out, X_OK) == 0) return 1;
    snprintf(out, n, "/home/beebo/tved/vsthost%d.exe", bits);
    return access(out, X_OK) == 0;
}

static int vst3_host_path(char *out, size_t n)
{
    const char *env = getenv("TVED_VST3HOST");
    if (env && *env) { snprintf(out, n, "%s", env); return 1; }
    char exe[PATH_MAX];
    ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (k > 0) {
        exe[k] = 0;
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = 0;
            snprintf(out, n, "%s/vst3host64.exe", exe);
            if (access(out, X_OK) == 0) return 1;
        }
    }
    snprintf(out, n, "./vst3host64.exe");
    if (access(out, X_OK) == 0) return 1;
    snprintf(out, n, "/home/beebo/tved/vst3host64.exe");
    return access(out, X_OK) == 0;
}

static int vst3_binary_path(const char *path, char *out, size_t n)
{
    struct stat st;
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        snprintf(out, n, "%s", path);
        return 1;
    }
    static const char *arch[] = { "x86_64-win", "i386-win32" };
    for (int a = 0; a < 2; a++) {
        char dir[PATH_MAX];
        snprintf(dir, sizeof dir, "%s/Contents/%s", path, arch[a]);
        DIR *d = opendir(dir);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!ends_with_ci(de->d_name, ".vst3") && !ends_with_ci(de->d_name, ".dll")) continue;
            snprintf(out, n, "%s/%s", dir, de->d_name);
            closedir(d);
            return 1;
        }
        closedir(d);
    }
    return 0;
}

static int native_program_path(const char *name, char *out, size_t n);

static const char *native_kind_for_path(const char *path)
{
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (!strcmp(base, "ov")) return "ov";
    if (!strcmp(base, "vocodex")) return "vocodex";
    if (!strcmp(base, "4orm") || !strcmp(base, "mp")) return "4orm";
    if (!strcmp(base, "grumble")) return "grumble";
    if (!strcmp(base, "vocoder")) return "vocoder";
    return NULL;
}

static const char *native_canonical(const char *kind)
{
    if (!strcmp(kind, "ov")) return "OrangeVocoder";
    if (!strcmp(kind, "vocodex")) return "IL Vocodex";
    if (!strcmp(kind, "4orm")) return "4ormulator";
    if (!strcmp(kind, "grumble")) return "tb_grumblebum";
    if (!strcmp(kind, "vocoder")) return "Vocoder";
    return kind;
}

static void vst_add(const char *path, int modern)
{
    if (g_nvst >= 64 || !path || !*path) return;
    char ap[PATH_MAX];
    abs_path(path, ap, sizeof ap);
    for (int i = 0; i < g_nvst; i++) if (!strcmp(g_vst[i].path, ap)) return;
    const char *nk = native_kind_for_path(ap);
    if (nk) {
        if (access(ap, X_OK) != 0) {
            char found[PATH_MAX];
            if (native_program_path(nk, found, sizeof found)) snprintf(ap, sizeof ap, "%s", found);
        }
        if (access(ap, X_OK) == 0) {
            VstPlugin *nv = &g_vst[g_nvst];
            memset(nv, 0, sizeof *nv);
            snprintf(nv->path, sizeof nv->path, "%s", ap);
            snprintf(nv->native, sizeof nv->native, "%s", nk);
            snprintf(nv->name, sizeof nv->name, "%s", native_canonical(nk));
            nv->bits = 64;
            g_nvst++;
            fprintf(stderr, "tved: native program: %s (%s)\n", nv->name, nv->path);
            return;
        }
    }
    VstPlugin *v = &g_vst[g_nvst];
    memset(v, 0, sizeof *v);
    snprintf(v->path, sizeof v->path, "%s", ap);
    v->modern = modern;
    v->is_vst3 = modern || ends_with_ci(ap, ".vst3");
    const char *base = strrchr(ap, '/');
    path_stem_local(base ? base + 1 : ap, v->name, sizeof v->name);
    v->bits = v->is_vst3 ? 64 : pe_bits(ap);
    if (v->is_vst3 && !vst3_binary_path(ap, v->binpath, sizeof v->binpath))
        fprintf(stderr, "tved: VST3: no module binary found in %s\n", ap);

    if (v->is_vst3) {
        char mi[PATH_MAX];
        snprintf(mi, sizeof mi, "%s/Contents/Resources/moduleinfo.json", ap);
        FILE *f = fopen(mi, "r");
        if (!f) {
            /* a .vst3 file inside a bundle */
            char tmp[PATH_MAX];
            snprintf(tmp, sizeof tmp, "%s", ap);
            char *slash = strrchr(tmp, '/');
            if (slash) { *slash = 0; }
            snprintf(mi, sizeof mi, "%s/../Resources/moduleinfo.json", tmp);
            f = fopen(mi, "r");
        }
        if (f) {
            char line[1024];
            while (fgets(line, sizeof line, f)) {
                char *q = strstr(line, "\"Name\"");
                if (!q) continue;
                q = strchr(q, ':');
                if (!q) continue;
                q = strchr(q, '"');
                if (!q) continue;
                char *e = strchr(q + 1, '"');
                if (!e) continue;
                *e = 0;
                snprintf(v->name, sizeof v->name, "%s", q + 1);
                break;
            }
            fclose(f);
        }
    } else {
        char host[PATH_MAX];
        if (v->bits && vst_host_path(v->bits, host, sizeof host)) {
            char wp[PATH_MAX];
            win_path(ap, wp, sizeof wp);
            Str cmd = {0};
            sa(&cmd, "timeout 20 env WINEDEBUG=-all wine ");
            shq(&cmd, host);
            sa(&cmd, " "); shq(&cmd, wp);
            sa(&cmd, " --info 2>/dev/null");
            FILE *p = popen(cmd.s, "r");
            sfree(&cmd);
            if (p) {
                char line[512];
                while (fgets(line, sizeof line, p)) {
                    char *eq = strchr(line, '=');
                    if (!eq) continue;
                    *eq = 0;
                    char *val = eq + 1;
                    size_t l = strlen(val);
                    while (l && (val[l - 1] == '\n' || val[l - 1] == '\r')) val[--l] = 0;
                    if (!strcmp(line, "name") && *val) snprintf(v->name, sizeof v->name, "%s", val);
                    else if (!strcmp(line, "product") && *val) snprintf(v->product, sizeof v->product, "%s", val);
                    else if (!strcmp(line, "vendor") && *val) snprintf(v->vendor, sizeof v->vendor, "%s", val);
                }
                pclose(p);
            }
        }
    }
    if (!v->name[0]) {
        const char *base = strrchr(ap, '/');
        path_stem_local(base ? base + 1 : ap, v->name, sizeof v->name);
    }
    g_nvst++;
    fprintf(stderr, "tved: VST %s: %s (%s)\n", v->is_vst3 ? "VST3" : "VST2",
            v->name, v->path);
}

static void vst_scan_path(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        if (ends_with_ci(path, ".vst3")) { vst_add(path, 1); return; }
        DIR *d = opendir(path);
        if (!d) return;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char p[PATH_MAX];
            snprintf(p, sizeof p, "%s/%s", path, de->d_name);
            if (ends_with_ci(de->d_name, ".dll") || ends_with_ci(de->d_name, ".vst3"))
                vst_add(p, ends_with_ci(de->d_name, ".vst3"));
            else if (!strcmp(de->d_name, "ov") || !strcmp(de->d_name, "vocodex") ||
                     !strcmp(de->d_name, "4orm") || !strcmp(de->d_name, "mp") ||
                     !strcmp(de->d_name, "grumble") || !strcmp(de->d_name, "vocoder"))
                vst_add(p, 0);
            else {
                struct stat s2;
                if (stat(p, &s2) == 0 && S_ISDIR(s2.st_mode)) vst_scan_path(p);
            }
        }
        closedir(d);
    } else if (S_ISREG(st.st_mode)) {
        if (ends_with_ci(path, ".dll")) vst_add(path, 0);
        else if (ends_with_ci(path, ".vst3")) vst_add(path, 1);
    }
}

static void vst_add_list(const char *arg)
{
    if (!arg || !*arg) { vst_scan_path("."); return; }
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", arg);
    for (char *p = tmp; p && *p; ) {
        char *comma = strchr(p, ',');
        if (comma) *comma = 0;
        vst_scan_path(*p ? p : ".");
        if (!comma) break;
        p = comma + 1;
    }
}

static char *vst_norm(const char *s, char *out, size_t n)
{
    size_t k = 0;
    for (; *s && k + 1 < n; s++) {
        unsigned char c = (unsigned char)tolower((unsigned char)*s);
        if (isalnum(c)) out[k++] = (char)c;
    }
    out[k] = 0;
    for (;;) {
        char *p = strstr(out, "demo");
        if (!p) break;
        memmove(p, p + 4, strlen(p + 4) + 1);
    }
    for (;;) {
        char *p = strstr(out, "oldversion");
        if (!p) break;
        memmove(p, p + 10, strlen(p + 10) + 1);
    }
    return out;
}

static int vst_match(const char *effect)
{
    if (!effect || !*effect) return -1;
    char e[256];
    vst_norm(effect, e, sizeof e);
    if (!e[0]) return -1;
    if (!strcmp(e, "effect") || !strcmp(e, "orangevocoder")) strcpy(e, "orangevocoder");
    for (int i = 0; i < g_nvst; i++) {
        char p[256];
        vst_norm(g_vst[i].name, p, sizeof p);
        if (!p[0] && g_vst[i].product[0]) vst_norm(g_vst[i].product, p, sizeof p);
        if (!p[0]) continue;
        if (!strcmp(p, e)) return i;
        if (!strcmp(p, "effect") || !strcmp(p, "orangevocoder")) {
            if (!strcmp(e, "orangevocoder") || !strcmp(e, "effect")) return i;
        }
        if ((!strcmp(p, "ilvocodex") || !strcmp(p, "vocodex")) &&
            (!strcmp(e, "ilvocodex") || !strcmp(e, "vocodex"))) return i;
        size_t a = strlen(p), b = strlen(e);
        if (a >= 8 && b >= 8 && (strstr(p, e) || strstr(e, p))) return i;
    }
    return -1;
}

static void input_args(Str *c, Project *P, InSpec *ins, int n)
{
    for (int i = 0; i < n; i++) {
        Media *m = &P->m[ins[i].media];
        if (is_image(m->path)) sa(c, " -loop 1");
        else {
            if (ins[i].loop) sa(c, " -stream_loop -1");
            /* a clip piece is a few frames: one decoder thread, small read-ahead queue */
            if (ins[i].ss >= 0) sa(c, " -threads 1 -thread_queue_size 4 -ss %.6f -t %.6f", ins[i].ss, ins[i].t);
        }
        sa(c, " -i ");
        shq(c, m->path);
    }
}

static int write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "tved: can't write %s: %s\n", path, strerror(errno)); return 0; }
    fputs(text, f);
    fclose(f);
    return 1;
}

static int run(const char *cmd)
{
    int r = system(cmd);
    if (r == -1) return -1;
    return WIFEXITED(r) ? WEXITSTATUS(r) : 128;
}

static Clip **visual_list(Project *P, int *n)
{
    Clip **v = malloc(sizeof(Clip *) * (size_t)(P->nc ? P->nc : 1));
    *n = 0;
    for (int i = 0; i < P->nc; i++) if (P->c[i].kind != K_AUDIO) v[(*n)++] = &P->c[i];
    qsort(v, (size_t)*n, sizeof *v, cmp_vis);
    return v;
}

static int mkdir_p(const char *d)
{
    if (mkdir(d, 0755) == 0 || errno == EEXIST) return 1;
    fprintf(stderr, "tved: can't create %s: %s\n", d, strerror(errno));
    return 0;
}


/* ------------------------------------------------------- audio preprocessing */

typedef struct { int src; char list[256]; int out; } MpCache;
typedef struct { int src; char key[256]; int out; } VstCache;

static int fx_dir(Opt *o, const char *outdir, char *dir, size_t n, int *made)
{
    *made = 0;
    if (outdir) { snprintf(dir, n, "%s", outdir); return 1; }
    if (o->mpdir[0]) { snprintf(dir, n, "%s", o->mpdir); return 1; }
    const char *td = getenv("TMPDIR");
    snprintf(dir, n, "%s/tved-audiofx.XXXXXX", td && td[0] ? td : "/tmp");
    if (!mkdtemp(dir)) {
        fprintf(stderr, "tved: can't create an audio effects directory: %s\n", strerror(errno));
        return 0;
    }
    *made = 1;
    snprintf(o->mpdir, sizeof o->mpdir, "%s", dir);
    return 1;
}

/* ------------------------------------------------------- VST audio bridge */

static int wav_is_silent(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
        fclose(f);
        return 0;
    }
    int tag = 0, bits = 0, ch = 0;
    long data_off = 0, data_size = 0;
    for (;;) {
        unsigned char c[8];
        if (fread(c, 1, 8, f) != 8) break;
        uint32_t sz = (uint32_t)c[4] | ((uint32_t)c[5] << 8) | ((uint32_t)c[6] << 16) | ((uint32_t)c[7] << 24);
        long next = ftell(f) + (long)sz + (sz & 1);
        if (!memcmp(c, "fmt ", 4)) {
            unsigned char b[16];
            if (sz < 16 || fread(b, 1, 16, f) != 16) break;
            tag = b[0] | (b[1] << 8);
            ch = b[2] | (b[3] << 8);
            bits = b[14] | (b[15] << 8);
        } else if (!memcmp(c, "data", 4)) {
            data_off = ftell(f);
            data_size = sz;
            break;
        }
        if (fseek(f, next, SEEK_SET) != 0) break;
    }
    if (!data_off || ch < 1 || (bits != 16 && !(tag == 3 && bits == 32))) {
        fclose(f);
        return 0;
    }
    if (fseek(f, data_off, SEEK_SET) != 0) { fclose(f); return 0; }
    unsigned char buf[8192];
    long left = data_size;
    int silent = 1;
    while (left > 0) {
        size_t want = left < (long)sizeof buf ? (size_t)left : sizeof buf;
        size_t got = fread(buf, 1, want, f);
        if (got == 0) break;
        if (tag == 3 && bits == 32) {
            for (size_t i = 0; i + 3 < got; i += 4) {
                if (buf[i] | buf[i + 1] | buf[i + 2] | buf[i + 3]) { silent = 0; break; }
            }
        } else {
            for (size_t i = 0; i + 1 < got; i += 2) {
                if (buf[i] || buf[i + 1]) { silent = 0; break; }
            }
        }
        if (!silent) break;
        left -= (long)got;
    }
    fclose(f);
    return silent;
}

static int native_program_path(const char *name, char *out, size_t n)
{
    const char *dirs = getenv("TVED_PROGRAMS");
    if (dirs && *dirs) {
        char tmp[PATH_MAX];
        snprintf(tmp, sizeof tmp, "%s", dirs);
        for (char *p = tmp; p && *p; ) {
            char *sep = strpbrk(p, ":,");
            if (sep) *sep = 0;
            snprintf(out, n, "%s/%s", *p ? p : ".", name);
            if (access(out, X_OK) == 0) return 1;
            if (!sep) break;
            p = sep + 1;
        }
    }
    char exe[PATH_MAX];
    ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (k > 0) {
        exe[k] = 0;
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = 0;
            snprintf(out, n, "%s/%s", exe, name);
            if (access(out, X_OK) == 0) return 1;
        }
    }
    snprintf(out, n, "./%s", name);
    if (access(out, X_OK) == 0) return 1;
    snprintf(out, n, "/home/beebo/IronVideo/editor/%s", name);
    if (access(out, X_OK) == 0) return 1;
    const char *home = getenv("HOME");
    if (home) {
        snprintf(out, n, "%s/IronVideo/editor/%s", home, name);
        if (access(out, X_OK) == 0) return 1;
    }
    return 0;
}

static void vst_add_native_defaults(void)
{
    static int done = 0;
    if (done) return;
    done = 1;
    static const char *kinds[] = { "ov", "vocodex", "4orm", "grumble", "vocoder" };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        char path[PATH_MAX];
        if (native_program_path(kinds[i], path, sizeof path)) vst_add(path, 0);
    }
}

static int native_name_for(const char *effect, const char *plugin, char *out, size_t n)
{
    char e[256], p[256];
    vst_norm(effect ? effect : "", e, sizeof e);
    vst_norm(plugin ? plugin : "", p, sizeof p);
    if (strstr(e, "vocodex") || strstr(p, "vocodex")) { snprintf(out, n, "vocodex"); return 1; }
    if (strstr(e, "4orm") || strstr(p, "4orm")) { snprintf(out, n, "4orm"); return 1; }
    if (strstr(e, "grumble") || strstr(p, "grumble")) { snprintf(out, n, "grumble"); return 1; }
    if (strstr(e, "orange") || strstr(p, "orange") || !strcmp(e, "effect")) {
        snprintf(out, n, "ov");
        return 1;
    }
    if (strstr(e, "vocoder") || strstr(p, "vocoder")) { snprintf(out, n, "vocoder"); return 1; }
    return 0;
}

static int native_process(const char *prog, const char *kind, const char *inwav,
                          const char *outwav, const char *preset)
{
    Str cmd = {0};
    sa(&cmd, "timeout 60 "); shq(&cmd, prog);
    if (!strcmp(kind, "ov")) {
        sa(&cmd, " --mod "); shq(&cmd, inwav);
        sa(&cmd, " --out "); shq(&cmd, outwav);
        if (preset && *preset) {
            sa(&cmd, " --preset "); shq(&cmd, preset);
        }
    } else if (!strcmp(kind, "vocodex")) {
        if (preset && *preset) { sa(&cmd, " --preset "); shq(&cmd, preset); }
        sa(&cmd, " --mod "); shq(&cmd, inwav);
        sa(&cmd, " --out "); shq(&cmd, outwav);
    } else if (!strcmp(kind, "4orm")) {
        int e = 1;
        if (preset) {
            const char *q = strstr(preset, "Init");
            if (!q) q = strstr(preset, "init");
            if (q) { int v = atoi(q + 4); if (v >= 1 && v <= 32) e = v; }
        }
        sa(&cmd, " -e %d ", e); shq(&cmd, inwav); sa(&cmd, " "); shq(&cmd, outwav);
    } else if (!strcmp(kind, "grumble")) {
        sa(&cmd, " -i "); shq(&cmd, inwav);
        sa(&cmd, " -o "); shq(&cmd, outwav);
        sa(&cmd, " --preset init");
    } else if (!strcmp(kind, "vocoder")) {
        shq(&cmd, outwav);
        sa(&cmd, " -mod "); shq(&cmd, inwav);
        sa(&cmd, " -carrier "); shq(&cmd, inwav);
    } else {
        sfree(&cmd);
        return 0;
    }
    int rc = run(cmd.s);
    sfree(&cmd);

    struct stat st;
    int ok = rc == 0 && stat(outwav, &st) == 0 && st.st_size > 44 && !wav_is_silent(outwav);
    if (!ok && !strcmp(kind, "vocodex")) {
        unlink(outwav);
        Str retry = {0};
        sa(&retry, "timeout 60 "); shq(&retry, prog);
        if (preset && *preset) { sa(&retry, " --preset "); shq(&retry, preset); }
        sa(&retry, " --mod "); shq(&retry, inwav);
        sa(&retry, " --carrier "); shq(&retry, inwav);
        sa(&retry, " --out "); shq(&retry, outwav);
        int rc2 = run(retry.s);
        sfree(&retry);
        ok = rc2 == 0 && stat(outwav, &st) == 0 && st.st_size > 44 && !wav_is_silent(outwav);
    }
    return ok;
}

static int vst_process_clip(Project *P, Clip *c, int *plug, int *sidx, int np, const char *dir,
                            const char *relprefix, int *idx)
{
    char inwav[PATH_MAX], finalwav[PATH_MAX] = "", fname[64];
    int src = audio_media_of(c);
    if (src < 0 || src >= P->nm || !P->m[src].has_a) return 0;
    int n = ++*idx;
    snprintf(inwav, sizeof inwav, "%s/vst_in_%03d.wav", dir, n);
    Str cmd = {0};
    sa(&cmd, "ffmpeg -y -hide_banner -loglevel error -nostdin -i ");
    shq(&cmd, P->m[src].path);
    sa(&cmd, " -map 0:a:0 -vn -ac 2 -ar %d -c:a pcm_s16le ", P->ar);
    shq(&cmd, inwav);
    int rc = run(cmd.s);
    sfree(&cmd);
    if (rc) {
        fprintf(stderr, "tved: VST: could not extract audio from %s\n", P->m[src].path);
        unlink(inwav);
        return 0;
    }
    char cur[PATH_MAX];
    snprintf(cur, sizeof cur, "%s", inwav);
    int ok = 0;
    for (int k = 0; k < np; k++) {
        VstPlugin *v = &g_vst[plug[k]];
        char host[PATH_MAX], wp[PATH_MAX], wi[PATH_MAX], wo[PATH_MAX], out[PATH_MAX];
        snprintf(out, sizeof out, "%s/vst_%03d_%02d.wav", dir, n, k);
        char nkind[32], nprog[PATH_MAX];
        const char *npreset = sidx[k] >= 0 ? c->vstpreset[sidx[k]] : "";
        if (v->native[0]) {
            fprintf(stderr, "tved: VST: using native %s for %s\n", v->native, v->name);
            if (native_process(v->path, v->native, cur, out, npreset)) {
                if (strcmp(cur, inwav)) unlink(cur);
                snprintf(cur, sizeof cur, "%s", out);
                snprintf(finalwav, sizeof finalwav, "%s", out);
                ok = 1;
                continue;
            }
            fprintf(stderr, "tved: VST: native %s failed; continuing without it\n", v->native);
            unlink(out);
            break;
        }
        if (native_name_for(c->vstfx[sidx[k]], v->name, nkind, sizeof nkind) &&
            native_program_path(nkind, nprog, sizeof nprog)) {
            fprintf(stderr, "tved: VST: using native %s for %s\n", nkind, v->name);
            if (native_process(nprog, nkind, cur, out, npreset)) {
                if (strcmp(cur, inwav)) unlink(cur);
                snprintf(cur, sizeof cur, "%s", out);
                snprintf(finalwav, sizeof finalwav, "%s", out);
                ok = 1;
                continue;
            }
            fprintf(stderr, "tved: VST: native %s failed; falling back to %s\n", nkind, v->name);
            unlink(out);
        }
        win_path(cur, wi, sizeof wi);
        win_path(out, wo, sizeof wo);
        Str vc = {0};
        if (v->is_vst3) {
            if (!vst3_host_path(host, sizeof host)) {
                fprintf(stderr, "tved: VST3: no host for %s\n", v->name);
                break;
            }
            if (!v->binpath[0]) {
                fprintf(stderr, "tved: VST3: no module binary for %s\n", v->name);
                break;
            }
            win_path(v->binpath, wp, sizeof wp);
            sa(&vc, "timeout 60 env WINEDEBUG=-all wine ");
            shq(&vc, host);
            sa(&vc, " "); shq(&vc, wp);
            sa(&vc, " "); shq(&vc, wi);
            sa(&vc, " "); shq(&vc, wo);
            sa(&vc, " %d", P->ar);
        } else {
            if (!vst_host_path(v->bits, host, sizeof host)) {
                fprintf(stderr, "tved: VST: no %d-bit host for %s\n", v->bits, v->name);
                break;
            }
            win_path(v->path, wp, sizeof wp);
            char vn[256];
            vst_norm(v->name, vn, sizeof vn);
            int si = sidx[k];
            char statefile[PATH_MAX] = "", wstate[PATH_MAX] = "", setbuf[1200] = "";
            int have_chunk = 0;
            if (si >= 0 && c->vstchunk[si][0]) {
                uint8_t raw[8192];
                size_t rn = b64_decode(c->vstchunk[si], raw, sizeof raw);
                if (rn > 0) {
                    snprintf(statefile, sizeof statefile, "%s/vst_state_%03d_%02d.bin", dir, n, k);
                    FILE *sf = fopen(statefile, "wb");
                    if (sf) {
                        if (fwrite(raw, 1, rn, sf) == rn) {
                            win_path(statefile, wstate, sizeof wstate);
                            have_chunk = 1;
                        }
                        fclose(sf);
                    }
                }
            }
            if (si >= 0 && c->vstset[si][0])
                snprintf(setbuf, sizeof setbuf, "%s", c->vstset[si]);
            if (strstr(vn, "vocodex")) {
                if (setbuf[0]) strncat(setbuf, ";2=1", sizeof setbuf - strlen(setbuf) - 1);
                else snprintf(setbuf, sizeof setbuf, "2=1");
            }
            sa(&vc, "timeout 30 env WINEDEBUG=-all ");
            if (have_chunk) { sa(&vc, "TVED_VST_CHUNKFILE="); shq(&vc, wstate); sa(&vc, " "); }
            if (setbuf[0]) { sa(&vc, "TVED_VST_SETP="); shq(&vc, setbuf); sa(&vc, " "); }
            if (si >= 0 && c->vstpreset[si][0] && !have_chunk && !c->vstset[si][0] &&
                !strstr(vn, "vocodex")) {
                sa(&vc, "TVED_VST_PROGRAM="); shq(&vc, c->vstpreset[si]); sa(&vc, " ");
            }
            if (getenv("TVED_VST_DEBUG")) {
                struct stat sst; long ssz = 0;
                if (statefile[0] && stat(statefile, &sst) == 0) ssz = (long)sst.st_size;
                fprintf(stderr, "tved: VST state: chunk=%d file=%s size=%ld set=%s preset=%s\n",
                        have_chunk, statefile, ssz, setbuf,
                        (si >= 0 ? c->vstpreset[si] : ""));
            }
            sa(&vc, "wine ");
            shq(&vc, host);
            sa(&vc, " "); shq(&vc, wp);
            sa(&vc, " "); shq(&vc, wi);
            sa(&vc, " "); shq(&vc, wo);
            sa(&vc, " %d", P->ar);
        }
        if (getenv("TVED_VST_DEBUG")) fprintf(stderr, "tved: VST cmd: %s\n", vc.s);
        rc = run(vc.s);
        sfree(&vc);
        if (!v->is_vst3 && sidx[k] >= 0 && !getenv("TVED_VST_KEEP")) {
            char sf[PATH_MAX];
            snprintf(sf, sizeof sf, "%s/vst_state_%03d_%02d.bin", dir, n, k);
            unlink(sf);
        }
        struct stat vstst;
        if (rc || stat(out, &vstst) != 0 || vstst.st_size <= 44) {
            fprintf(stderr, "tved: VST: %s failed on %s (exit %d); continuing\n", v->name, P->m[src].path, rc);
            unlink(out);
            break;
        }
        if (wav_is_silent(out)) {
            fprintf(stderr, "tved: VST: %s produced silence on %s; skipping it\n", v->name, P->m[src].path);
            unlink(out);
            break;
        }
        if (strcmp(cur, inwav)) unlink(cur);
        snprintf(cur, sizeof cur, "%s", out);
        snprintf(finalwav, sizeof finalwav, "%s", out);
        ok = 1;
    }
    if (strcmp(cur, inwav)) { /* keep the final file; remove the extraction input */
        unlink(inwav);
    }
    if (!ok || !finalwav[0]) {
        unlink(inwav);
        return 0;
    }
    snprintf(fname, sizeof fname, "vst_%03d.wav", n);
    char moved[PATH_MAX];
    snprintf(moved, sizeof moved, "%s/%s", dir, fname);
    if (strcmp(finalwav, moved) != 0) rename(finalwav, moved);
    P->m = xrealloc(P->m, sizeof(Media) * (size_t)(P->nm + 1));
    Media *nm = &P->m[P->nm];
    memset(nm, 0, sizeof *nm);
    snprintf(nm->name, sizeof nm->name, "__vst_%d", n);
    if (relprefix) snprintf(nm->path, sizeof nm->path, "%s/%s", relprefix, fname);
    else snprintf(nm->path, sizeof nm->path, "%s/%s", dir, fname);
    nm->dur = P->m[src].dur;
    nm->probed = 1;
    nm->has_a = 1;
    nm->used = 1;
    int out = P->nm++;
    c->audio_media_override = out;
    return 1;
}

static int prepare_vstfx(Project *P, Opt *o, const char *outdir, const char *relprefix)
{
    if (o->no_audio || g_nvst == 0) return 1;
    vst_add_native_defaults();
    int needed = 0;
    for (int i = 0; i < P->nc; i++) {
        Clip *c = &P->c[i];
        if (c->kind != K_AUDIO && c->kind != K_VIDEO) continue;
        for (int k = 0; k < c->nvstfx; k++) if (vst_match(c->vstfx[k]) >= 0) { needed = 1; break; }
        if (needed) break;
    }
    if (!needed) return 1;
    double fx_start = o->from > 0 ? o->from : 0;
    double fx_end = o->to > 0 ? o->to : project_end(P);

    char dir[PATH_MAX];
    int made = 0;
    if (!fx_dir(o, outdir, dir, sizeof dir, &made)) return 1;

    VstCache *cache = calloc((size_t)(P->nc + 1), sizeof *cache);
    int ncache = 0, idx = 0, done = 0;
    for (int i = 0; i < P->nc; i++) {
        Clip *c = &P->c[i];
        if ((c->kind != K_AUDIO && c->kind != K_VIDEO) || c->nvstfx == 0) continue;
        if (c->start + c->len <= fx_start || c->start >= fx_end) continue;
        int plug[8], sidx[8], np = 0;
        char key[256] = "";
        uint32_t statehash = 2166136261u;
        for (int k = 0; k < c->nvstfx && np < 8; k++) {
            int m = vst_match(c->vstfx[k]);
            if (m < 0) continue;
            int dup = 0;
            for (int z = 0; z < np; z++) if (plug[z] == m) dup = 1;
            if (!dup) {
                plug[np] = m;
                sidx[np] = k;
                np++;
            }
            char part[32];
            snprintf(part, sizeof part, "%s%d", np > 1 ? "," : "", m);
            strncat(key, part, sizeof key - strlen(key) - 1);
            const char *st[3] = { c->vstpreset[k], c->vstset[k], c->vstchunk[k] };
            for (int z = 0; z < 3; z++)
                for (const char *q = st[z]; *q; q++) { statehash ^= (unsigned char)*q; statehash *= 16777619u; }
        }
        if (!np) continue;
        int src = c->media;
        char fullkey[300];
        snprintf(fullkey, sizeof fullkey, "%d:%s:%08x", src, key, statehash);
        int found = -2;
        for (int k = 0; k < ncache; k++) if (cache[k].src == src && !strcmp(cache[k].key, fullkey)) { found = cache[k].out; break; }
        if (found >= 0) { c->audio_media_override = found; continue; }
        if (found == -1) continue;
        int out = -1;
        if (vst_process_clip(P, c, plug, sidx, np, dir, relprefix, &idx)) {
            out = c->audio_media_override;
            done++;
        }
        cache[ncache].src = src;
        snprintf(cache[ncache].key, sizeof cache[ncache].key, "%s", fullkey);
        cache[ncache].out = out;
        ncache++;
    }
    free(cache);
    if (done) fprintf(stderr, "tved: VST bridge processed %d clip(s)\n", done);
    (void)made;
    return 1;
}

/* ------------------------------------------------------- multipitch support */

static void mp_cleanup(Opt *o)
{
    if (!o->mpdir[0]) return;
    if (getenv("TVED_VST_KEEP")) {
        fprintf(stderr, "tved: audio effects kept in %s\n", o->mpdir);
        o->mpdir[0] = 0;
        return;
    }
    Str c = {0};
    sa(&c, "rm -rf "); shq(&c, o->mpdir); run(c.s);
    sfree(&c);
    o->mpdir[0] = 0;
}

static const char *MP_URL = "https://file.garden/aTXso15ukD3mnuPI/multipitch";

static int download_multipitch(void)
{
    char dir[PATH_MAX], final[PATH_MAX], tmp[PATH_MAX];
    mp_cache_dir(dir, sizeof dir);
    if (!mp_mkdir_p(dir)) {
        fprintf(stderr, "tved: could not create multipitch cache directory %s: %s\n", dir, strerror(errno));
        return 0;
    }
    Str c = {0};

    snprintf(final, sizeof final, "%s/multipitch", dir);
    snprintf(tmp, sizeof tmp, "%s/.multipitch.%ld.part", dir, (long)getpid());

    char curl[PATH_MAX], wget[PATH_MAX];
    int has_curl = mp_find_cmd("curl", curl, sizeof curl);
    int has_wget = mp_find_cmd("wget", wget, sizeof wget);
    if (!has_curl && !has_wget) {
        fprintf(stderr, "tved: curl or wget is required to download multipitch;\n"
                        "      set TVED_MULTIPITCH to a local binary instead.\n");
        return 0;
    }

    int rc = 1;
    if (has_curl) {
        shq(&c, curl);
        sa(&c, " -fLsS --connect-timeout 20 --max-time 180 --retry 2 -o ");
        shq(&c, tmp);
        sa(&c, " "); shq(&c, MP_URL);
        rc = run(c.s);
        sfree(&c);
    }
    if (rc && has_wget) {
        shq(&c, wget);
        sa(&c, " -q --tries=2 --timeout=20 -O ");
        shq(&c, tmp);
        sa(&c, " "); shq(&c, MP_URL);
        rc = run(c.s);
        sfree(&c);
    }
    if (rc) {
        unlink(tmp);
        fprintf(stderr, "tved: could not download multipitch from %s\n"
                        "      (curl and wget both failed); set TVED_MULTIPITCH to a local binary.\n", MP_URL);
        return 0;
    }

    struct stat st;
    if (stat(tmp, &st) != 0 || st.st_size < 1000000) {
        unlink(tmp);
        fprintf(stderr, "tved: downloaded multipitch is empty or too small\n");
        return 0;
    }
    FILE *f = fopen(tmp, "rb");
    unsigned char magic[4] = {0};
    int elf = f && fread(magic, 1, 4, f) == 4 && !memcmp(magic, "\x7f" "ELF", 4);
    if (f) fclose(f);
    if (!elf) {
        unlink(tmp);
        fprintf(stderr, "tved: downloaded multipitch is not a Linux ELF executable\n");
        return 0;
    }
    if (chmod(tmp, 0755) != 0 || rename(tmp, final) != 0) {
        unlink(tmp);
        fprintf(stderr, "tved: could not install downloaded multipitch at %s: %s\n", final, strerror(errno));
        return 0;
    }
    snprintf(g_multipitch_bin, sizeof g_multipitch_bin, "%s", final);
    fprintf(stderr, "tved: downloaded multipitch to %s\n", final);
    return 1;
}

/* Preprocess whole audio sources into WAV files with the external multipitch tool.
 * A processed media entry is appended and only the audio side of a clip is redirected;
 * av clips keep their original video source. */
static int prepare_multipitch(Project *P, Opt *o, const char *outdir, const char *relprefix)
{
    if (o->no_audio) return 1;
    int needed = 0;
    for (int i = 0; i < P->nc; i++) {
        Clip *c = &P->c[i];
        if (c->multipitch[0] && (c->kind == K_AUDIO || c->kind == K_VIDEO)) { needed = 1; break; }
    }
    if (!needed) return 1;
    if (!g_multipitch_enabled) {
        fprintf(stderr, "tved: this project uses multipitch; add --enable-multipitch to use it\n");
        return 0;
    }
    if (!find_multipitch()) {
        fprintf(stderr, "tved: multipitch tool not found; downloading it...\n");
        if (!download_multipitch()) return 0;
    }

    char dir[PATH_MAX];
    int made = 0;
    if (!fx_dir(o, outdir, dir, sizeof dir, &made)) return 1;

    MpCache *cache = calloc((size_t)(P->nc + 1), sizeof *cache);
    int ncache = 0, idx = 0, ok = 1;
    for (int i = 0; i < P->nc && ok; i++) {
        Clip *c = &P->c[i];
        if (!c->multipitch[0] || (c->kind != K_AUDIO && c->kind != K_VIDEO)) continue;
        int src = audio_media_of(c);
        if (src < 0 || src >= P->nm) {
            fprintf(stderr, "tved: multipitch clip has no media source\n");
            ok = 0;
            break;
        }
        int found = -1;
        for (int k = 0; k < ncache; k++)
            if (cache[k].src == src && !strcmp(cache[k].list, c->multipitch)) { found = cache[k].out; break; }
        if (found >= 0) { c->audio_media_override = found; continue; }
        if (!P->m[src].has_a) {
            fprintf(stderr, "tved: multipitch: source '%s' has no audio\n", P->m[src].name);
            ok = 0;
            break;
        }

        char srcpath[2048];
        double sdur = P->m[src].dur;
        snprintf(srcpath, sizeof srcpath, "%s", P->m[src].path);
        int n = ++idx;
        char inwav[PATH_MAX], outwav[PATH_MAX], fname[64];
        snprintf(inwav, sizeof inwav, "%s/mp_in_%03d.wav", dir, n);
        snprintf(fname, sizeof fname, "mp_%03d.wav", n);
        snprintf(outwav, sizeof outwav, "%s/%s", dir, fname);

        Str cmd = {0};
        sa(&cmd, "ffmpeg -y -hide_banner -loglevel error -nostdin -i ");
        shq(&cmd, srcpath);
        sa(&cmd, " -map 0:a:0 -vn -ac 2 -ar %d -c:a pcm_s16le ", P->ar);
        shq(&cmd, inwav);
        int rc = run(cmd.s);
        sfree(&cmd);
        if (rc) {
            fprintf(stderr, "tved: multipitch: could not extract audio from %s\n", srcpath);
            unlink(inwav);
            ok = 0;
            break;
        }

        Str mp = {0};
        shq(&mp, g_multipitch_bin);
        sa(&mp, " ");
        shq(&mp, inwav);
        sa(&mp, " ");
        shq(&mp, outwav);
        sa(&mp, " ");
        shq(&mp, c->multipitch);
        rc = run(mp.s);
        sfree(&mp);
        unlink(inwav);
        if (rc) {
            fprintf(stderr, "tved: multipitch failed for %s (%s)\n", srcpath, c->multipitch);
            unlink(outwav);
            ok = 0;
            break;
        }

        P->m = xrealloc(P->m, sizeof(Media) * (size_t)(P->nm + 1));
        Media *nm = &P->m[P->nm];
        memset(nm, 0, sizeof *nm);
        snprintf(nm->name, sizeof nm->name, "__mp_%d", n);
        if (relprefix) snprintf(nm->path, sizeof nm->path, "%s/%s", relprefix, fname);
        else snprintf(nm->path, sizeof nm->path, "%s", outwav);
        nm->dur = sdur;
        nm->probed = 1;
        nm->has_a = 1;
        nm->used = 1;
        int out = P->nm++;
        cache[ncache].src = src;
        snprintf(cache[ncache].list, sizeof cache[ncache].list, "%s", c->multipitch);
        cache[ncache].out = out;
        ncache++;
        c->audio_media_override = out;
    }
    free(cache);
    if (!ok) {
        if (made) {
            Str rm = {0};
            sa(&rm, "rm -rf "); shq(&rm, dir); run(rm.s); sfree(&rm);
            o->mpdir[0] = 0;
        }
        return 0;
    }
    return 1;
}

static int render_frame(Project *P, Opt *o, double t, const char *png)
{
    detect_ffmpeg();
    char work[2100];
    snprintf(work, sizeof work, "%s.tved-tmp", png);
    if (!mkdir_p(work)) return 1;
    int nvis;
    Clip **vis = visual_list(P, &nvis);
    double t0 = floor(t * P->fps + 1e-6) / P->fps, t1 = t0 + 1.0 / P->fps;
    Str g = {0}, cmd = {0};
    InSpec *used = malloc(sizeof(InSpec) * (size_t)(P->nc + P->nm + 1));
    int nused;
    build_graph(P, o, vis, nvis, t0, t1, 0, work, &g, used, &nused);
    char fpath[2300];
    snprintf(fpath, sizeof fpath, "%s/frame.txt", work);
    int rc = 1;
    if (write_file(fpath, g.s)) {
        sa(&cmd, "ffmpeg -y -hide_banner -loglevel error -nostdin");
        input_args(&cmd, P, used, nused);
        sa(&cmd, g_newfc ? " -/filter_complex " : " -filter_complex_script ");
        shq(&cmd, fpath);
        sa(&cmd, " -map '[vout]' -frames:v 1 -update 1 ");
        shq(&cmd, png);
        if (o->quiet) sa(&cmd, " >/dev/null 2>&1");
        if (o->print_only) { printf("%s\n", cmd.s); rc = 0; }
        else {
            rc = run(cmd.s);
            if (rc && !o->quiet) fprintf(stderr, "tved: ffmpeg failed (%d). The filter graph is in %s\n", rc, fpath);
            else if (!rc && !o->quiet) printf("wrote %s (t=%.3f s)\n", png, t0);
        }
    }
    if (rc == 0 && !o->keep && !o->print_only) {
        Str rm = {0};
        sa(&rm, "rm -rf ");
        shq(&rm, work);
        run(rm.s);
        sfree(&rm);
    }
    sfree(&g); sfree(&cmd); free(used); free(vis);
    return rc;
}

static int render(Project *P, Opt *o)
{
    detect_ffmpeg();
    double end = project_end(P);
    double from = o->from > 0 ? o->from : 0, to = o->to > 0 ? fmin(o->to, end) : end;
    from = floor(from * P->fps + 1e-6) / P->fps;
    to = ceil(to * P->fps - 1e-3) / P->fps;
    if (to - from < 1.0 / P->fps) { fprintf(stderr, "tved: nothing to render (%.3f-%.3f s)\n", from, to); return 1; }
    if (!prepare_vstfx(P, o, NULL, NULL)) return 1;
    if (!prepare_multipitch(P, o, NULL, NULL)) return 1;
    char work[2100];
    snprintf(work, sizeof work, "%s.parts", o->out);
    if (!mkdir_p(work)) { mp_cleanup(o); return 1; }

    int nvis;
    Clip **vis = visual_list(P, &nvis);
    /* chunks are whole numbers of frames, so the grid never leaves an empty (or part-frame) last chunk */
    long tot_fr = lround((to - from) * P->fps);
    long chunk_fr = lround(o->chunk * P->fps);
    if (chunk_fr < 1) chunk_fr = 1;
    int nch = (int)((tot_fr + chunk_fr - 1) / chunk_fr);
    if (nch < 1) nch = 1;
    char **cmds = calloc((size_t)nch, sizeof(char *));
    double *len = calloc((size_t)nch, sizeof(double));
    Str list = {0};
    InSpec *used = malloc(sizeof(InSpec) * (size_t)(P->nc + P->nm + 1));
    int nused;
    for (int k = 0; k < nch; k++) {
        double t0 = from + (double)(k * chunk_fr) / P->fps;
        double t1 = (k == nch - 1) ? to : from + (double)((k + 1) * chunk_fr) / P->fps;
        len[k] = t1 - t0;
        Str g = {0}, c = {0};
        build_graph(P, o, vis, nvis, t0, t1, !o->no_audio, work, &g, used, &nused);
        char fpath[2300], part[2300];
        snprintf(fpath, sizeof fpath, "%s/filter_%03d.txt", work, k + 1);
        snprintf(part, sizeof part, "%s/part_%03d.mkv", work, k + 1);
        if (!write_file(fpath, g.s)) return 1;
        sa(&c, "ffmpeg -y -hide_banner -loglevel error -nostdin");
        input_args(&c, P, used, nused);
        sa(&c, g_newfc ? " -/filter_complex " : " -filter_complex_script ");
        shq(&c, fpath);
        sa(&c, " -map '[vout]'");
        if (!o->no_audio) sa(&c, " -map '[aout]'");
        video_args(&c, o);
        sa(&c, o->no_audio ? " -an" : " -c:a pcm_s16le");
        sa(&c, " -t %.6f ", t1 - t0);
        shq(&c, part);
        cmds[k] = c.s;
        /* concat resolves names relative to the list file, which sits next to the parts */
        sa(&list, "file 'part_%03d.mkv'\n", k + 1);
        sfree(&g);
    }
    char lpath[2300];
    snprintf(lpath, sizeof lpath, "%s/concat.txt", work);
    write_file(lpath, list.s);
    Str fin = {0};
    sa(&fin, "ffmpeg -y -hide_banner -loglevel error -nostdin -f concat -safe 0 -i ");
    shq(&fin, lpath);
    sa(&fin, " -c:v copy");
    if (o->no_audio) sa(&fin, " -an "); else sa(&fin, " -c:a aac -b:a %s ", o->ab);
    shq(&fin, o->out);

    int rc = 0;
    if (o->print_only) {
        for (int k = 0; k < nch; k++) printf("%s\n", cmds[k]);
        printf("%s\n", fin.s);
    } else {
        printf("rendering %.3f-%.3f s in %d chunk(s) of ~%g s, %dx%d, %s%s%s, %d job(s)\n",
               from, to, nch, o->chunk, o->W, o->H, o->vcodec,
               strncmp(o->vcodec, "lib", 3) ? "" : " ", strncmp(o->vcodec, "lib", 3) ? "" : o->preset, o->jobs);
        double t_start = now_s();
        int next = 0, done = 0, running = 0;
        pid_t *pids = calloc((size_t)o->jobs, sizeof(pid_t));
        int *slot_chunk = calloc((size_t)o->jobs, sizeof(int));
        double secs_done = 0;
        while (done < nch && !rc) {
            while (running < o->jobs && next < nch) {
                int s = 0;
                while (pids[s]) s++;
                pid_t p = fork();
                if (p < 0) { perror("fork"); rc = 1; break; }
                if (p == 0) { int r = run(cmds[next]); _exit(r < 0 ? 127 : r); }
                pids[s] = p; slot_chunk[s] = next; next++; running++;
            }
            int st;
            pid_t p = wait(&st);
            if (p < 0) break;
            for (int s = 0; s < o->jobs; s++) {
                if (pids[s] != p) continue;
                pids[s] = 0; running--; done++;
                int k = slot_chunk[s];
                if (!WIFEXITED(st) || WEXITSTATUS(st)) {
                    fprintf(stderr, "tved: chunk %d failed. Command:\n%s\n", k + 1, cmds[k]);
                    rc = 1;
                } else {
                    secs_done += len[k];
                    double el = now_s() - t_start;
                    double eta = el / secs_done * ((to - from) - secs_done);
                    printf("  chunk %d/%d done  (%.0f%%, %.0f s so far, about %.0f s left)\n", done, nch,
                           100 * secs_done / (to - from), el, eta);
                    fflush(stdout);
                }
            }
        }
        if (rc) for (int s = 0; s < o->jobs; s++) if (pids[s]) { kill(pids[s], SIGTERM); waitpid(pids[s], NULL, 0); }
        free(pids); free(slot_chunk);
        if (!rc) {
            rc = run(fin.s);
            if (rc) fprintf(stderr, "tved: joining the chunks failed:\n%s\n", fin.s);
            else printf("wrote %s (%.3f s) in %.0f s\n", o->out, to - from, now_s() - t_start);
        }
        if (!rc && !o->keep) {
            Str rm = {0};
            sa(&rm, "rm -rf ");
            shq(&rm, work);
            run(rm.s);
            sfree(&rm);
        } else if (rc) fprintf(stderr, "tved: the filter graphs and parts are kept in %s\n", work);
    }
    for (int k = 0; k < nch; k++) free(cmds[k]);
    free(cmds); free(len); free(used); free(vis);
    sfree(&list); sfree(&fin);
    if (o->print_only) {
        if (o->mpdir[0]) fprintf(stderr, "tved: multipitch audio kept in %s\n", o->mpdir);
    } else mp_cleanup(o);
    return rc;
}


/* ---------------------------------------------------------------- exportsh */

static const char B64CHARS[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_encode_file(Str *b, const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char in[57];
    size_t n;
    int col = 0;
    while ((n = fread(in, 1, sizeof in, f)) > 0) {
        for (size_t i = 0; i < n; i += 3) {
            unsigned v = (unsigned)in[i] << 16;
            int rem = (int)(n - i);
            if (rem > 1) v |= (unsigned)in[i + 1] << 8;
            if (rem > 2) v |= (unsigned)in[i + 2];
            char q[4];
            q[0] = B64CHARS[(v >> 18) & 63];
            q[1] = B64CHARS[(v >> 12) & 63];
            q[2] = rem > 1 ? B64CHARS[(v >> 6) & 63] : '=';
            q[3] = rem > 2 ? B64CHARS[v & 63] : '=';
            for (int k = 0; k < 4; k++) {
                sa(b, "%c", q[k]);
                if (++col == 76) { sa(b, "\n"); col = 0; }
            }
        }
    }
    int ok = !ferror(f);
    fclose(f);
    if (col) sa(b, "\n");
    return ok;
}

static void sh_tmp_aux_path(Str *b, const char *rel)
{
    sa(b, "\"$TMP/tved-export-files/");
    for (; *rel; rel++) {
        if (*rel == '\\' || *rel == '"' || *rel == '$' || *rel == '`') sa(b, "\\%c", *rel);
        else sa(b, "%c", *rel);
    }
    sa(b, "\"");
}

static int export_pack_file(Str *b, const char *abs, const char *rel, int *id)
{
    char parent[PATH_MAX];
    snprintf(parent, sizeof parent, "%s", rel);
    char *slash = strrchr(parent, '/');
    if (slash) {
        *slash = 0;
        if (parent[0]) {
            sa(b, "mkdir -p ");
            sh_tmp_aux_path(b, parent);
            sa(b, "\n");
        }
    }
    int code = (*id)++;
    sa(b, "decode_to ");
    sh_tmp_aux_path(b, rel);
    sa(b, " <<'TVED_B64_%04d'\n", code);
    if (!b64_encode_file(b, abs)) return 0;
    sa(b, "TVED_B64_%04d\n\n", code);
    return 1;
}

static void export_pack_dir(Str *b, const char *root, const char *rel, int *id)
{
    DIR *d = opendir(root);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char abs[PATH_MAX], r[PATH_MAX];
        snprintf(abs, sizeof abs, "%s/%s", root, de->d_name);
        if (rel[0]) snprintf(r, sizeof r, "%s/%s", rel, de->d_name);
        else snprintf(r, sizeof r, "%s", de->d_name);
        struct stat st;
        if (stat(abs, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) export_pack_dir(b, abs, r, id);
        else if (S_ISREG(st.st_mode) && !export_pack_file(b, abs, r, id))
            fprintf(stderr, "tved: could not read %s for the exported script\n", abs);
    }
    closedir(d);
}

static void export_graph_block(Str *s, int k, const Str *g)
{
    int id = k + 1;
    sa(s, "cat > \"$TMP/filter_%03d.txt\" <<'TVED_GRAPH_%04d'\n", id, id);
    sa(s, "%s", g->s ? g->s : "");
    if (g->n && g->s[g->n - 1] != '\n') sa(s, "\n");
    sa(s, "TVED_GRAPH_%04d\n\n", id);
}

/* Write a self-contained shell script whose ffmpeg commands are exactly the ones
 * tved would run. Generated LUTs, warp maps, text files and pitch scripts are
 * embedded as base64 so the receiving machine only needs ffmpeg. */
static int export_sh(Project *P, Opt *o, const char *script_path, const char *label)
{
    if (!o->out) { fprintf(stderr, "tved: exportsh needs an output video path\n"); return 1; }
    char vout[PATH_MAX];
    abs_path(o->out, vout, sizeof vout);
    o->out = vout;
    for (int i = 0; i < P->nm; i++) {
        char ap[2048];
        abs_path(P->m[i].path, ap, sizeof ap);
        snprintf(P->m[i].path, sizeof P->m[i].path, "%s", ap);
    }
    if (P->font[0]) {
        char fa[2048];
        abs_path(P->font, fa, sizeof fa);
        snprintf(P->font, sizeof P->font, "%s", fa);
    }

    double end = project_end(P);
    double from = o->from > 0 ? o->from : 0, to = o->to > 0 ? fmin(o->to, end) : end;
    from = floor(from * P->fps + 1e-6) / P->fps;
    to = ceil(to * P->fps - 1e-3) / P->fps;
    if (to - from < 1.0 / P->fps) {
        fprintf(stderr, "tved: nothing to export (%.3f-%.3f s)\n", from, to);
        return 1;
    }

    long tot_fr = lround((to - from) * P->fps);
    long chunk_fr = lround(o->chunk * P->fps);
    if (chunk_fr < 1) chunk_fr = 1;
    int nch = (int)((tot_fr + chunk_fr - 1) / chunk_fr);
    if (nch < 1) nch = 1;

    char stage[PATH_MAX];
    const char *td = getenv("TMPDIR");
    snprintf(stage, sizeof stage, "%s/tved-export.XXXXXX", td && td[0] ? td : "/tmp");
    if (!mkdtemp(stage)) {
        fprintf(stderr, "tved: can't create a temporary export directory: %s\n", strerror(errno));
        return 1;
    }
    char auxabs[PATH_MAX];
    snprintf(auxabs, sizeof auxabs, "%s/tved-export-files", stage);
    if (mkdir(auxabs, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "tved: can't create %s: %s\n", auxabs, strerror(errno));
        Str rm = {0};
        sa(&rm, "rm -rf "); shq(&rm, stage); run(rm.s); sfree(&rm);
        return 1;
    }

    if (!prepare_vstfx(P, o, auxabs, "tved-export-files")) return 1;
    if (!prepare_multipitch(P, o, auxabs, "tved-export-files")) {
        Str rm = {0};
        sa(&rm, "rm -rf "); shq(&rm, stage); run(rm.s); sfree(&rm);
        return 1;
    }

    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
    int nvis;
    Clip **vis = visual_list(P, &nvis);
    InSpec *used = malloc(sizeof(InSpec) * (size_t)(P->nc + P->nm + 1));
    Str *graphs = calloc((size_t)nch, sizeof *graphs);
    char **cmds = calloc((size_t)nch, sizeof *cmds);
    double *len = calloc((size_t)nch, sizeof *len);
    int nused = 0, rc = 0;

    if (chdir(stage) != 0) {
        fprintf(stderr, "tved: can't enter %s: %s\n", stage, strerror(errno));
        rc = 1;
        goto done;
    }
    for (int k = 0; k < nch; k++) {
        double t0 = from + (double)(k * chunk_fr) / P->fps;
        double t1 = (k == nch - 1) ? to : from + (double)((k + 1) * chunk_fr) / P->fps;
        len[k] = t1 - t0;
        build_graph(P, o, vis, nvis, t0, t1, !o->no_audio, "tved-export-files", &graphs[k], used, &nused);
        Str c = {0};
        sa(&c, "\"$FFMPEG\" -y -hide_banner -loglevel error -nostdin");
        input_args(&c, P, used, nused);
        sa(&c, " \"$FILTEROPT\" \"$TMP/filter_%03d.txt\" -map '[vout]'", k + 1);
        if (!o->no_audio) sa(&c, " -map '[aout]'");
        video_args(&c, o);
        sa(&c, o->no_audio ? " -an" : " -c:a pcm_s16le");
        sa(&c, " -t %.6f \"$TMP/part_%03d.mkv\"\n", t1 - t0, k + 1);
        cmds[k] = c.s;
    }
    if (cwd[0] && chdir(cwd) != 0)
        fprintf(stderr, "tved: warning: can't return to %s\n", cwd);

    Str aux = {0};
    int b64id = 1;
    export_pack_dir(&aux, auxabs, "", &b64id);

    Str s = {0};
    sa(&s, "#!/bin/sh\n");
    sa(&s, "# Generated by tved exportsh from %s\n", label);
    sa(&s, "# Runs the same ffmpeg commands and filter graphs as tved; tved is not needed.\n");
    sa(&s, "set -eu\n\n");
    sa(&s, "FFMPEG=\"${FFMPEG:-ffmpeg}\"\n");
    sa(&s, "FFVER=$(\"$FFMPEG\" -hide_banner -version 2>/dev/null | sed -n '1s/.*version n\\{0,1\\}\\([0-9][0-9]*\\).*/\\1/p' | head -n 1)\n");
    sa(&s, "if [ -n \"${FFVER:-}\" ] && [ \"$FFVER\" -ge 7 ]; then\n");
    sa(&s, "    FILTEROPT='-/filter_complex'\nelse\n    FILTEROPT='-filter_complex_script'\nfi\n\n");
    sa(&s, "TMP=$(mktemp -d \"${TMPDIR:-/tmp}/tved-export.XXXXXX\")\n");
    sa(&s, "cleanup() {\n"
            "    if [ \"${TVED_KEEP:-0}\" = \"1\" ]; then echo \"kept $TMP\";\n"
            "    else rm -rf \"$TMP\"; fi\n"
            "}\n"
            "trap cleanup EXIT INT TERM HUP\n\n");
    sa(&s, "decode_to() {\n"
            "    if command -v base64 >/dev/null 2>&1; then base64 -d > \"$1\"\n"
            "    else openssl base64 -d > \"$1\"; fi\n"
            "}\n\n");
    sa(&s, "mkdir -p \"$TMP/tved-export-files\"\n\n");
    if (aux.s) sa(&s, "%s", aux.s);
    sa(&s, "cd \"$TMP\"\n\n");

    for (int k = 0; k < nch; k++) {
        export_graph_block(&s, k, &graphs[k]);
        sa(&s, "%s", cmds[k] ? cmds[k] : "");
        sa(&s, "\n");
    }
    sa(&s, "cat > \"$TMP/concat.txt\" <<'TVED_CONCAT'\n");
    for (int k = 0; k < nch; k++) sa(&s, "file 'part_%03d.mkv'\n", k + 1);
    sa(&s, "TVED_CONCAT\n\n");
    sa(&s, "\"$FFMPEG\" -y -hide_banner -loglevel error -nostdin -f concat -safe 0 -i \"$TMP/concat.txt\" -c:v copy");
    if (o->no_audio) sa(&s, " -an ");
    else sa(&s, " -c:a aac -b:a %s ", o->ab);
    shq(&s, o->out);
    sa(&s, "\nprintf 'wrote %%s\\n' ");
    shq(&s, o->out);
    sa(&s, "\n");

    if (o->print_only || !strcmp(script_path, "-")) {
        fputs(s.s, stdout);
    } else {
        if (!write_file(script_path, s.s)) {
            rc = 1;
        } else {
            chmod(script_path, 0755);
            printf("wrote %s (%d ffmpeg chunk command(s), %d embedded file(s))\n", script_path, nch, b64id - 1);
            printf("run: %s\n", script_path);
        }
    }
    sfree(&s);
    sfree(&aux);

done:
    if (cwd[0]) chdir(cwd);
    for (int k = 0; k < nch; k++) { sfree(&graphs[k]); free(cmds[k]); }
    free(graphs); free(cmds); free(len); free(used); free(vis);
    Str rm = {0};
    sa(&rm, "rm -rf "); shq(&rm, stage); run(rm.s); sfree(&rm);
    return rc;
}

/* ================================================================== .veg import
 * Reads a Vegas Pro project (reverse-engineered; best-effort) and turns it into a tved project.
 * This is the C port of the older Python importer. Used by `tved import`, `tved veginfo`, and
 * by render/check/frame/timeline/edit when they are given a .veg file.
 *
 * File layout: Wave64-style chunks (16-byte GUID + 8-byte size) nested in "riff"/"list" chunks.
 * Times are 100 ns ticks (Vegas 10 and 13; --time-unit 1e6 for older files).
 */

#include <stdint.h>

static const char *G_EVENT = "168d206a-2321-11d2-86b0-00c04f8edb8a";
static const char *G_TAKE = "168d206d-2321-11d2-86b0-00c04f8edb8a";
static const char *G_PITCH = "d54ad82a-efa7-4c24-8c0c-316427a5f209";
static const char *G_TRACK = "4d6c0749-2316-11d2-86b0-00c04f8edb8a";
static const char *G_MEDIA = "b28f2d5d-230f-11d2-86af-00c04f8edb8a";
static const uint8_t SOLID_GEN[16] = {0xfc,0x0d,0xdd,0xd9,0x4f,0x27,0xa7,0x45,0xb8,0x74,0x3d,0x2b,0xcf,0xa6,0x1f,0xe9};
static const uint8_t TEXT_GEN[16] = {0x9d,0x78,0xe8,0x0f,0x47,0x0c,0x2a,0x44,0xaf,0xb0,0x0d,0xaf,0x97,0x66,0x93,0x17};
static const char *NEW_SOLID_ID = "{Svfx:com.vegascreativesoftware:solidcolor}";
static const char *OLD_SOLID_ID = "{Svfx:com.sonycreativesoftware:solidcolor}"; /* Sony-era solid colour source */
static const char *GRADIENT_ID = "{8B5DEABC-53BD-49F6-9803-367478307A59}";        /* Sony Color Gradient generator */
static const char *LIGHTFLARE_ID = "{Svfx:com.FXHOME.HitFilm.LightFlares}";         /* HitFilm light flares generator */
static const uint8_t NOISE_NAME[6] = {0xce,0x30,0xa4,0x30,0xba,0x30};          /* ノイズ in UTF-16LE */
static const uint8_t MEDIA_ID_MARK[12] = {0xff,0xff,0xff,0xff,0,0,0,0,1,0,0,0};
static const uint8_t PRESET_MARK[12] = {0x0b,0,0,0,0x06,0x01,0,0,1,0,0,0};
static const char *FX_BW = "e87674d5-e8f2-11d1-9aa9-00a0c99b12c5";               /* Black and White */
static const char *FX_CONV_OLD = "5911b14a-d65c-4820-aa01-630064f1a66d";        /* Convolution Kernel (old) */
static const char *FX_CC_OLD = "d74190dc-109b-11d3-bc43-00c04f6b803e";          /* Color Curves (old) */
static const char *FX_SPHERE_OLD = "944dfde0-62cb-467d-bf49-05d4bc95be3b";       /* Spherize (old) */
static const char *FX_SHARP_OLD = "ecfe0463-09e4-11d2-9aab-00a0c99b12c5";        /* Sharpen (old) */
static const char *FX_UNSHARP_OLD = "167aebed-32eb-4be1-bb4a-50595939ca8d";      /* Unsharp Mask (old) */
static const char *FX_FLARE_OLD = "9cd51ee3-dad7-11d1-9aa8-00a0c99b12c5";        /* Lens Flare (old) */
static const char *FX_STARBURST_OLD = "a6debbbb-05bd-49b3-a628-6211ffda08f7";    /* Starburst (old) */
static const char *FX_INVERT = "c3062be7-e69d-11d1-9aa9-00a0c99b12c5";            /* Invert */
static const char *FX_HSL_DXT = "b432972d-e08d-11d2-bf8a-006097c9ebf7";         /* HSL Adjust (DXT) */
static const char *FX_GBLUR = "1485b954-eb62-11d1-9aa9-00a0c99b12c5";           /* Gaussian Blur */
static const char *FX_SWIRL = "b3a8c4cf-e5ad-4b2f-a603-2f0fcb3b546e";           /* Swirl */
static const char *FX_PINCH = "c8e20570-4059-4edf-9cae-eef966df3b19";           /* Pinch/Punch */
static const char *FX_THRESH = "c3062be8-e69d-11d1-9aa9-00a0c99b12c5";           /* Threshold */
static const char *FX_WAVE = "ec1a2314-0c38-11d2-9aac-00a0c99b12c5";            /* Wave */
static const char *FX_OFX = "a2fc1a41-01f6-460e-ae5a-2be4af57b92e";             /* OFX host wrapper */
static const char *FX_CHANBLEND = "0bc15b73-83b9-11d4-9f67-00485481bd31";        /* Channel Blend (DXT) */
static const char *FX_GRADMAP = "300f2f5f-d7c7-48be-b796-90fc740b654e";          /* Gradient Map (DXT) */
static const char *FX_LINBLUR8 = "8dbe8301-d9a5-4fd5-8901-1d8bf4d3a6c0";        /* Linear Blur (Vegas 8, DXT) */
static const char *FX_DEFORM = "f4205ab4-e8c1-468f-9ad2-4feb8df04538";          /* Deform (DXT) */
static const char *FX_COOKIE = "d76643c7-95bd-4519-9718-4115c692ea7d";          /* Cookie Cutter (DXT) */
static const char *FX_TV = "b892d510-9487-4022-b261-738123b55e47";               /* TV Simulator */
static const char *FX_DUNAJ = "83b0931a-2df6-11df-9559-00ff34e99d0f";            /* Dunaj Flip/Rotate */
static const char *FX_FILM = "d9a65ba3-0d06-11d2-9aac-00a0c99b12c5";             /* Film Effects */
static const char *FX_SECCC_DXT = "9193cc19-c0e6-4919-a832-5493df971ad8";        /* Color Corrector (Secondary) */
static const char *FX_MIRROR_DXT = "9f96f056-9ebd-4880-b120-1292f7faff29";       /* Mirror */
static const char *FX_NEWSPRINT_DXT = "f32240a5-0996-475c-973a-bfccf166e472";    /* News Print */
static const char *FX_BORDER_DXT = "7f6b9fb2-61d8-4d24-999b-405396b27769";       /* Border */
static const char *FX_LIGHTRAYS_DXT = "1ef9e213-8361-48f6-9911-7221ed1dbc4a";    /* Light Rays */
static const char *FX_SOFTLIGHT_DXT = "0065ed0e-1232-42bf-a455-133867ee9a4a";    /* Softlight */
static const char *FX_HSLWRAP_DXT = "8efd2490-1362-4ee2-90f1-158ed2ea24ac";      /* OFX HSL wrapper */

#define VFX_UNKNOWN (-2)
#define VFX_NOOP (-1)
#define VFX_INVERT FXE_INVERT
#define VFX_GRAYSCALE FXE_GRAY
#define VFX_HSL FXE_HSL
#define VFX_SEPIA FXE_SEPIA
#define VFX_BRICON FXE_BRICON
#define VFX_MATRIX FXE_MATRIX
#define VFX_LAB FXE_LAB
#define VFX_COLORCORR FXE_COLORCORR
#define VFX_GRADIENT FXE_GRADIENT
#define VFX_LINEARBLUR FXE_LINEARBLUR
#define VFX_RADIALBLUR FXE_RADIALBLUR
#define VFX_GAUSSBLUR FXE_GAUSSBLUR
#define VFX_THRESHOLD FXE_THRESHOLD
#define VFX_SECCC FXE_SECCC
#define VFX_DEFORM FXE_DEFORM
#define VFX_SWIRL FXE_SWIRL
#define VFX_WAVE FXE_WAVE
#define VFX_COOKIE FXE_COOKIE
#define VFX_SPHERIZE FXE_SPHERIZE
#define VFX_PINCH FXE_PINCH

typedef struct { double t, w, h, cx, cy, rot; } VKey;
typedef struct { char id[200], preset[256]; int np; OfxParam ps[48]; } VfxAnim;
/* A video effect read from the .veg. Layout follows VegPlayer's VegVfx: the renderer and the
 * reader share these numbers. */
typedef struct {
    int type;
    int orig_type;                   /* parsed kind before a neutral no-op */
    char plugin[40];                 /* GUID */
    char preset[256];                /* preset name / OFX id */
    char name[256];                  /* printable name */
    VFxKey key[6]; int nkey;
    VfxAnim *anim;                   /* full OFX parameter keyframes for generic sampling */
    double amount, hue, sat, lum, bright, contrast, a, b;
    int invert, desat;
    double angle, cx, cy;
    float mtx[12];
    int nstops;
    double stop_pos[8], stop_rgb[8][3], stop_a[8];
    int ncurve[4], curve_hok[4];
    float curve_x[4][16], curve_y[4][16];
    float curve_ix[4][16], curve_iy[4][16], curve_ox[4][16], curve_oy[4][16];
    double prm[24];
    int ip[4];
} VFx;

/* The Color Curves Property is a UTF-16 base64 string containing:
 *   u32 version=1, four u32 point counts (R,G,B,Master), then 104-byte
 *   points. The first two doubles of a point are its x/y in 0..255. */
static int colorcurves_blob(const OfxParam *p, VFx *v)
{
    if (!p || !p->raw || p->rawlen < 8) return 0;
    char b64[16384];
    size_t n = 0;
    for (uint32_t i = 4; i + 1 < p->rawlen && n < sizeof b64 - 1; i += 2) {
        char c = (char)p->raw[i];
        if (!c) break;
        if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
        b64[n++] = c;
    }
    b64[n] = 0;
    uint8_t raw[8192];
    size_t rl = b64_decode(b64, raw, sizeof raw);
    if (rl < 20 || rd32(raw) != 1) return 0;
    uint32_t cnt[4];
    for (int i = 0; i < 4; i++) {
        cnt[i] = rd32(raw + 4 + i * 4);
        if (cnt[i] > 16) return 0;
    }
    size_t q = 20;
    for (int c = 0; c < 4; c++) {
        v->ncurve[c] = (int)cnt[c];
        v->curve_hok[c] = 1;
        for (uint32_t i = 0; i < cnt[c]; i++) {
            if (q + 96 > rl) return 0;
            double x = rdd(raw + q), y = rdd(raw + q + 8);
            double ix = rdd(raw + q + 40), iy = rdd(raw + q + 48);
            double ox = rdd(raw + q + 80), oy = rdd(raw + q + 88);
            q += 104;
            if (!(x >= -1 && x <= 256 && y >= -1 && y <= 256)) return 0;
            v->curve_x[c][i] = (float)(fx_clamp(x / 255.0, 0, 1));
            v->curve_y[c][i] = (float)(fx_clamp(y / 255.0, 0, 1));
            /* Most presets store small relative control handles.  A few old ones
             * carry huge values in these fields; rather than rejecting the whole
             * curve (which loses the effect), mark the handles unusable so the
             * knot-only monotone spline is used. */
            if (isfinite(ix) && isfinite(iy) && isfinite(ox) && isfinite(oy) &&
                fabs(ix) < 1021 && fabs(iy) < 1021 && fabs(ox) < 1021 && fabs(oy) < 1021) {
                v->curve_ix[c][i] = (float)(ix / 255.0);
                v->curve_iy[c][i] = (float)(iy / 255.0);
                v->curve_ox[c][i] = (float)(ox / 255.0);
                v->curve_oy[c][i] = (float)(oy / 255.0);
            } else {
                v->curve_ix[c][i] = v->curve_iy[c][i] = v->curve_ox[c][i] = v->curve_oy[c][i] = 0;
                v->curve_hok[c] = 0;
            }
        }
    }
    return 1;
}

typedef struct { int type; long id; char name[128]; double rgba[4]; char text[1024]; char font[128]; int size, align; double px, py; int has_pos;
                 int grad_n; double grad_pos[8], grad_rgb[8][3]; } VGen;  /* type 1 solid 2 text 3 noise 4 gradient */

typedef struct {
    int track, kind;                     /* kind: 0 audio, 1 video, 2 other */
    double start, length, offset, rate, pitch;
    double fade_in, fade_out;
    int fade_in_curve, fade_out_curve;
    double level;                        /* event opacity / audio gain (1 = 100%) */
    int reversed;                        /* Vegas reversed subclip */
    double afx_pitch; int has_afx_pitch, afx_preserve; /* Sony Pitch Shift plug-in */
    int has_pitch, has_mid, gen;         /* gen: index into gens, or -1 */
    long media_id;
    char name[512];                      /* source name; after import: the file path */
    char orig[512];
    char vstfx[8][128]; int nvstfx;      /* custom VST audio effects on this event */
    char vstpreset[8][64];               /* saved VST preset/program name */
    char vstset[8][1024];                /* saved VST parameter values */
    char vstchunk[8][4096];              /* saved VST2 chunk (base64) */
    VKey *pc; int npc, pcw, pch;
    VFx *fx; int nfx;
    int seq;                             /* file order, for stable sorts */
    int split_pc;                        /* pc was sampled for a keyframe segment */
    int trackfx_done;                    /* track effects were sampled into fx[] */
} VEv;

typedef struct { int has, shadow; double x, y, w, h, sh_dx, sh_dy, sh_blur, sh_op; } VTm;
typedef struct { int has; unsigned a; int b; int plug; double level; int level_has; double avolume; int avolume_has; } VComp;

typedef struct {
    const uint8_t *d; size_t n;
    double tu;
    VEv *ev; int nev;
    VTm tm[512]; VComp comp[512];
    VFx *tfx[512]; int ntfx[512];          /* track-level video effects */
    VGen *gen; int ngen;
    char (*mname)[512]; char (*mpath)[2048]; int nmedia;
    int proj_w, proj_h; double proj_fps;
    /* walking state */
    int cur; size_t scope_lo, scope_hi; int have_scope;
    double *pitch_values; int npitch, cap_pitch;
} Veg;

static uint64_t rd64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static double rdd(const uint8_t *p) { uint64_t v = rd64(p); double d; memcpy(&d, &v, 8); return d; }
static float rdf(const uint8_t *p) { uint32_t v = rd32(p); float f; memcpy(&f, &v, 4); return f; }

static void guid_str(const uint8_t *b, char out[37])
{
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[3], b[2], b[1], b[0], b[5], b[4], b[7], b[6], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static const uint8_t *mem_find(const uint8_t *h, size_t hn, const uint8_t *n, size_t nn)
{
    if (nn == 0 || hn < nn) return NULL;
    for (size_t i = 0; i + nn <= hn; i++)
        if (h[i] == n[0] && !memcmp(h + i, n, nn)) return h + i;
    return NULL;
}

static const uint8_t *mem_find_u16_last(const uint8_t *h, size_t hn, const char *s)
{
    uint8_t n[512];
    size_t m = 0;
    for (; *s && m + 2 <= sizeof n; s++) { n[m++] = (uint8_t)*s; n[m++] = 0; }
    if (!m || hn < m) return NULL;
    for (size_t i = hn - m + 1; i-- > 0; )
        if (h[i] == n[0] && !memcmp(h + i, n, m)) return h + i;
    return NULL;
}

/* UTF-16LE (until NUL or n bytes) -> UTF-8, dropping invalid code units */
static void u16_to_utf8(const uint8_t *p, size_t nbytes, char *out, size_t outsz)
{
    size_t o = 0;
    for (size_t i = 0; i + 1 < nbytes; i += 2) {
        uint32_t c = (uint32_t)p[i] | (uint32_t)p[i + 1] << 8;
        if (c == 0) break;
        if (c >= 0xd800 && c <= 0xdbff && i + 3 < nbytes) {
            uint32_t c2 = (uint32_t)p[i + 2] | (uint32_t)p[i + 3] << 8;
            if (c2 >= 0xdc00 && c2 <= 0xdfff) { c = 0x10000 + ((c - 0xd800) << 10) + (c2 - 0xdc00); i += 2; }
            else continue;
        } else if (c >= 0xd800 && c <= 0xdfff) continue;
        char buf[4]; int k;
        if (c < 0x80) { buf[0] = (char)c; k = 1; }
        else if (c < 0x800) { buf[0] = (char)(0xc0 | c >> 6); buf[1] = (char)(0x80 | (c & 63)); k = 2; }
        else if (c < 0x10000) { buf[0] = (char)(0xe0 | c >> 12); buf[1] = (char)(0x80 | (c >> 6 & 63)); buf[2] = (char)(0x80 | (c & 63)); k = 3; }
        else { buf[0] = (char)(0xf0 | c >> 18); buf[1] = (char)(0x80 | (c >> 12 & 63)); buf[2] = (char)(0x80 | (c >> 6 & 63)); buf[3] = (char)(0x80 | (c & 63)); k = 4; }
        if (o + (size_t)k + 1 > outsz) break;
        memcpy(out + o, buf, (size_t)k); o += (size_t)k;
    }
    out[o] = 0;
}

static void rstrip_ws(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s + i, strlen(s + i) + 1);
}

/* ---- .veg video-effect decoding (ported from VegPlayer) ---- */

static void vfx_defaults(VFx *v)
{
    memset(v, 0, sizeof *v);
    v->orig_type = VFX_UNKNOWN;
    v->amount = 1; v->sat = 1; v->lum = 1;
}

static void vfx_capture_key(VFx *v, int field, const OfxParam *p)
{
    if (!p || p->nk <= 1 || v->nkey >= 6) return;
    VFxKey *k = &v->key[v->nkey++];
    k->field = field;
    k->n = p->nk < 16 ? p->nk : 16;
    for (int i = 0; i < k->n; i++) {
        k->t[i] = p->kt[i];
        k->v[i] = p->kv[i];
    }
}

static double g_key_fps = 25.0;

static double vfx_key_at(const VFxKey *k, double t)
{
    if (k->n <= 0) return 0;
    double f = g_key_fps > 1e-6 ? g_key_fps : 25.0;
    double t0 = k->t[0] / f, tn = k->t[k->n - 1] / f;
    if (t <= t0) return k->v[0];
    if (t >= tn) return k->v[k->n - 1];
    int i = 0;
    while (i + 1 < k->n && k->t[i + 1] / f < t) i++;
    double a = k->t[i] / f, b = k->t[i + 1] / f;
    double d = b - a;
    if (d < 1e-9) return k->v[i + 1];
    double u = (t - a) / d;
    return k->v[i] + (k->v[i + 1] - k->v[i]) * u;
}

static double vfx_param_at(const OfxParam *p, double t_sec)
{
    if (!p || p->nk <= 0) return 0;
    double f = g_key_fps > 1e-6 ? g_key_fps : 25.0;
    double t = t_sec * f;
    if (t <= p->kt[0]) return p->kv[0];
    if (t >= p->kt[p->nk - 1]) return p->kv[p->nk - 1];
    int i = 0;
    while (i + 1 < p->nk && p->kt[i + 1] < t) i++;
    double d = p->kt[i + 1] - p->kt[i];
    return d < 1e-9 ? p->kv[i + 1] : p->kv[i] + (p->kv[i + 1] - p->kv[i]) * ((t - p->kt[i]) / d);
}

static void ofx_effect(VFx *v, const char *id, const char *preset, const OfxParam *ps, int np);

static void vfx_resample(VFx *v, double t_sec)
{
    if (!v || !v->anim) return;
    VfxAnim *a = v->anim;
    OfxParam ps[48];
    memcpy(ps, a->ps, sizeof(OfxParam) * (size_t)a->np);
    for (int i = 0; i < a->np; i++)
        if (ps[i].nk > 1) ps[i].v[0] = vfx_param_at(&ps[i], t_sec);
    char name[256], plugin[40], preset[256];
    snprintf(name, sizeof name, "%s", v->name);
    snprintf(plugin, sizeof plugin, "%s", v->plugin);
    snprintf(preset, sizeof preset, "%s", v->preset);
    VFx nv;
    vfx_defaults(&nv);
    ofx_effect(&nv, a->id, a->preset, ps, a->np);
    snprintf(nv.name, sizeof nv.name, "%s", name);
    snprintf(nv.plugin, sizeof nv.plugin, "%s", plugin);
    snprintf(nv.preset, sizeof nv.preset, "%s", preset);
    nv.anim = a;
    *v = nv;
}

static void vfx_apply_key(VFx *v, const VFxKey *k, double t)
{
    double x = vfx_key_at(k, t);
    switch (k->field) {
    case VKF_AMOUNT: v->amount = x; break;
    case VKF_AMOUNT1: v->prm[1] = x; break;
    case VKF_ANGLE: v->angle = x; break;
    case VKF_HUE: v->hue = x; break;
    case VKF_SAT: v->sat = x; break;
    case VKF_LUM: v->lum = x; break;
    case VKF_CX: v->cx = x; break;
    case VKF_CY: v->cy = x; break;
    case VKF_BRIGHT: v->bright = x; break;
    case VKF_CONTRAST: v->contrast = x; break;
    case VKF_P0: v->prm[0] = x; break;
    case VKF_P1: v->prm[1] = x; break;
    case VKF_P2: v->prm[2] = x; break;
    case VKF_P3: v->prm[3] = x; break;
    case VKF_P4: v->prm[4] = x; break;
    }
}

/* Legacy DXT effect: header 0x38, preset name (UTF-16, byte length @0x34), then parameters. */
static size_t dxt_param_off(const uint8_t *b, size_t bl)
{
    if (bl < 0x38) return 0;
    if (rd32(b) == 0x34) return 0x34;     /* header without a preset-name field */
    uint32_t n = rd32(b + 0x34);
    if (n >= 400 || 0x38 + (size_t)n > bl) return 0;
    return 0x38 + n;
}

static double dxt_param(const uint8_t *b, size_t bl, double dflt)
{
    size_t q = dxt_param_off(b, bl);
    if (!q || q + 8 > bl) return dflt;
    double v = rdd(b + q);
    for (size_t k = q + 8; k + 12 <= bl; k += 2) {
        if (rd32(b + k) == 8) {
            double kv = rdd(b + k + 4);
            if (kv >= 0 && kv <= 1.0000001 && (kv != 0 || v == 0)) return kv;
        }
    }
    return (v >= 0 && v <= 1.0000001) ? v : dflt;
}

/* The first keyframe's copy of a legacy parameter block (the static block can be stale). */
static const uint8_t *dxt_params(const uint8_t *b, size_t bl, size_t *len)
{
    size_t q = dxt_param_off(b, bl);
    if (!q || q > bl) return NULL;
    for (size_t k = q + 8; k + 0x1c <= bl; k += 4) {
        if (rd32(b + k) != 0x1c) continue;
        uint32_t S = rd32(b + k + 0x18);
        if ((S == k - q || (k - q < 32 && S >= 8 && S <= 64)) && k + 0x1c + S <= bl) {
            *len = S;
            return b + k + 0x1c;
        }
    }
    *len = bl - q;
    return b + q;
}

static void lab_or_blur_ofx(VFx *v, const char *id, const OfxParam *ps, int np)
{
    if (ci_contains(id, ":labadjust")) {
        v->type = VFX_LAB;
        v->lum = ofx_get(ps, np, "Lightness", 1);
        v->a = ofx_get(ps, np, "Channela", 0);
        v->b = ofx_get(ps, np, "Channelb", 0);
        v->invert = ofx_get(ps, np, "InvertLuminance", 0) != 0;
        v->desat = ofx_get(ps, np, "Desaturate", 0) != 0;
    } else if (ci_contains(id, ":linearblur")) {
        v->type = VFX_LINEARBLUR;
        v->angle = ofx_get(ps, np, "Angle", 0);
        v->amount = ofx_get(ps, np, "Amount", 0.05);
        vfx_capture_key(v, VKF_ANGLE, ofx_find(ps, np, "Angle"));
        vfx_capture_key(v, VKF_AMOUNT, ofx_find(ps, np, "Amount"));
    } else if (ci_contains(id, ":radialblur")) {
        v->type = VFX_RADIALBLUR;
        v->amount = ofx_get(ps, np, "Amount", 0.1);
        vfx_capture_key(v, VKF_AMOUNT, ofx_find(ps, np, "Amount"));
        const OfxParam *c = ofx_find(ps, np, "Center");
        v->cx = c && c->nv >= 2 ? c->v[0] : 0.5;
        v->cy = c && c->nv >= 2 ? 1.0 - c->v[1] : 0.5;
    } else if (ci_contains(id, ":spherize")) {
        v->type = VFX_SPHERIZE;
        const OfxParam *c = ofx_find(ps, np, "Center");
        v->prm[0] = ofx_get(ps, np, "Amount", 1);
        v->prm[1] = c && c->nv >= 2 ? c->v[0] : 0.5;
        v->prm[2] = c && c->nv >= 2 ? 1.0 - c->v[1] : 0.5;
        v->prm[3] = ofx_get(ps, np, "ScalingHorizontal", 1);
        v->prm[4] = ofx_get(ps, np, "ScalingVertical", 1);
        vfx_capture_key(v, VKF_P0, ofx_find(ps, np, "Amount"));
        vfx_capture_key(v, VKF_P3, ofx_find(ps, np, "ScalingHorizontal"));
        vfx_capture_key(v, VKF_P4, ofx_find(ps, np, "ScalingVertical"));
        v->orig_type = VFX_SPHERIZE;
        if (v->prm[0] == 0) v->type = VFX_NOOP;
    } else if (ci_contains(id, ":gaussianblur")) {
        v->type = VFX_GAUSSBLUR;
        v->amount = ofx_get(ps, np, "HorizontalRange", 0);
        v->prm[1] = ofx_get(ps, np, "VerticalRange", 0);
        vfx_capture_key(v, VKF_AMOUNT, ofx_find(ps, np, "HorizontalRange"));
        vfx_capture_key(v, VKF_AMOUNT1, ofx_find(ps, np, "VerticalRange"));
        v->orig_type = VFX_GAUSSBLUR;
        if (v->amount <= 0 && v->prm[1] <= 0) v->type = VFX_NOOP;
    }
}

static void ofx_effect(VFx *v, const char *id, const char *preset, const OfxParam *ps, int np)
{
    if (ci_contains(id, ":mirror")) {
        /* VEGAS Mirror: reflect one half across the line through Center at Angle.
         * The presets are the common cases (Reflect Right/Left/Top/Bottom). */
        v->type = FXE_MIRROR;
        int m = 0;
        if (ci_contains(preset, "right")) m = 1;        /* keep the left half, copy it right */
        else if (ci_contains(preset, "left")) m = 2;   /* keep the right half, copy it left */
        else if (ci_contains(preset, "bottom")) m = 3; /* keep the top half, copy it down */
        else if (ci_contains(preset, "top")) m = 4;    /* keep the bottom half, copy it up */
        else {
            double a = ofx_get(ps, np, "Angle", -90);
            a = fmod(a, 360); if (a < 0) a += 360;
            if (a > 315 || a < 45) m = 4;              /* horizontal mirror line: Reflect Top */
            else if (a < 135) m = 2;                   /* +90: Reflect Left */
            else if (a < 225) m = 3;                   /* 180: Reflect Bottom */
            else m = 1;                                /* -90/270: Reflect Right */
        }
        v->prm[0] = m;
        return;
    }
    if (ci_contains(id, ":chromakeyer")) {
        v->type = FXE_CHROMAKEY;
        const OfxParam *c = ofx_find(ps, np, "Color");
        for (int i = 0; i < 3; i++) v->prm[i] = c && i < c->nv ? c->v[i] : (i == 1 ? 1 : 0);
        v->prm[3] = ofx_get(ps, np, "LowThreshold", 0);
        v->prm[4] = ofx_get(ps, np, "HighThreshold", 1);
        v->prm[5] = ofx_get(ps, np, "BlurAmount", 0);
        v->ip[0] = ofx_get(ps, np, "ShowMaskOnly", 0) != 0;
        return;
    }
    if (ci_contains(id, ":levels")) {
        v->type = FXE_LEVELS;
        v->ip[0] = (int)ofx_get(ps, np, "Channel", 0);
        v->prm[0] = ofx_get(ps, np, "InputStart", 0);
        v->prm[1] = ofx_get(ps, np, "InputEnd", 1);
        v->prm[2] = ofx_get(ps, np, "OutputStart", 0);
        v->prm[3] = ofx_get(ps, np, "OutputEnd", 1);
        v->prm[4] = ofx_get(ps, np, "Gamma", 1);
        if (v->prm[1] - v->prm[0] < 1e-5) v->prm[1] = v->prm[0] + 1e-5;
        if (v->prm[4] < 0.01) v->prm[4] = 0.01;
        v->orig_type = FXE_LEVELS;
        if (fabs(v->prm[0]) < 1e-9 && fabs(v->prm[1] - 1) < 1e-9 &&
            fabs(v->prm[2]) < 1e-9 && fabs(v->prm[3] - 1) < 1e-9 &&
            fabs(v->prm[4] - 1) < 1e-9) v->type = VFX_NOOP;
        return;
    }
    if (ci_contains(id, ":defocusvelvetmatter") || ci_contains(id, ":defocus")) {
        v->type = FXE_GAUSSBLUR;
        double radius = ofx_get(ps, np, "Radius", 5);
        v->amount = v->prm[1] = fx_clamp(radius * 2.0, 0, 100);
        return;
    }
    if (ci_contains(id, ":autolooks")) {
        /* The exact AutoLooks LUT lives in VEGAS's .cube files. Keep a neutral
         * cinematic grade so imported projects retain the look instead of dropping it. */
        v->type = FXE_COLORCORR;
        int look = (int)ofx_get(ps, np, "autolooksLook", 0);
        double gain = ofx_get(ps, np, "Gain", 1);
        double m[12] = {1.04, 0.04, -0.02, -0.004,
                        0.01, 1.01, 0.02, -0.004,
                        -0.02, 0.02, 1.05, 0.004};
        if (look == 8) { m[0] = 1.02; m[2] = 0.03; m[6] = 0.0; m[7] = 1.03; m[11] = 0.012; }
        for (int i = 0; i < 12; i++) v->mtx[i] = (float)(m[i] * gain);
        return;
    }
    if (ci_contains(id, ":layerdimensionality")) {
        v->type = FXE_LAYERDIM;
        v->ip[0] = (int)ofx_get(ps, np, "ShadowType", 1);
        v->ip[1] = ofx_get(ps, np, "Glow", 0) != 0;
        v->ip[2] = ci_contains(preset, "top left") ? 2 : ci_contains(preset, "top right") ? 3 :
                   ci_contains(preset, "bottom right") ? 1 : 0;
        v->prm[0] = ofx_get(ps, np, "ShadowHeight", 0.04);
        v->prm[1] = ofx_get(ps, np, "ShadowBlur", 0.5);
        v->prm[2] = ofx_get(ps, np, "ShadowAmount", 0.8);
        const OfxParam *c = ofx_find(ps, np, "GlowColor");
        for (int k = 0; k < 3; k++) v->prm[3 + k] = c && k < c->nv ? c->v[k] : 1;
        v->prm[6] = ofx_get(ps, np, "GlowAmount", 0);
        int emboss = ofx_get(ps, np, "Emboss", 0) != 0;
        v->orig_type = FXE_LAYERDIM;
        if (v->ip[0] == 0 && !v->ip[1] && !emboss) v->type = VFX_NOOP;
        return;
    }
    if (ci_contains(id, ":minandmax")) {
        v->type = FXE_MINMAX;
        v->ip[0] = (int)ofx_get(ps, np, "Operation", 1);
        v->prm[0] = ofx_get(ps, np, "HorizontalRange", 0.08);
        v->prm[1] = ofx_get(ps, np, "VerticalRange", 0.08);
        v->ip[1] = ofx_get(ps, np, "CircularAreaProcessing", 0) != 0;
        return;
    }
    if (ci_contains(id, ":saturationadjust")) {
        v->type = VFX_HSL;
        v->hue = 0;
        v->sat = ofx_get(ps, np, "Saturation", ofx_get(ps, np, "Amount", 1));
        v->lum = 1;
        v->orig_type = VFX_HSL;
        if (fabs(v->sat - 1) < 1e-6) v->type = VFX_NOOP;
        return;
    }
    if (ci_contains(id, ":sharpen")) {
        v->type = FXE_SHARPEN;
        v->prm[0] = ofx_get(ps, np, "Amount", 1);
        return;
    }
    if (ci_contains(id, ":newsprint")) {
        v->type = FXE_NEWSPRINT;
        v->ip[0] = (int)ofx_get(ps, np, "Type", 1);
        v->prm[0] = ofx_get(ps, np, "DotSize", 0.12);
        return;
    }
    if (ci_contains(id, ":glow")) {
        v->type = FXE_GLOW;
        v->prm[0] = ofx_get(ps, np, "GlowPercent", 0.1);
        v->prm[1] = fx_clamp(ofx_get(ps, np, "Intensity", 1) / 4.0, 0, 1);
        v->prm[2] = ofx_get(ps, np, "Suppression", 0);
        const OfxParam *c = ofx_find(ps, np, "Color");
        for (int k = 0; k < 3; k++) v->prm[3 + k] = c && k < c->nv ? c->v[k] : 1;
        v->prm[6] = 1; v->prm[7] = 0; v->prm[8] = 0; v->prm[9] = 0;
        return;
    }
    if (ci_contains(id, ":starburstvelvetmatter")) {
        v->type = FXE_LENSFLARE;
        v->prm[0] = v->prm[1] = v->prm[2] = 1;
        v->prm[3] = 0.5; v->prm[4] = -0.5;
        v->prm[7] = ofx_get(ps, np, "Strength", 0.5);
        v->prm[9] = ofx_get(ps, np, "Radius", 0.5);
        v->prm[8] = 1;
        return;
    }
    if (ci_contains(id, ":tvsimulator")) {
        v->type = FXE_TV;
        v->ip[0] = 0;
        v->prm[3] = ofx_get(ps, np, "LineSync", 0);
        return;
    }
    if (ci_contains(id, ":addnoise")) {
        v->type = FXE_ADDNOISE;
        v->prm[0] = ofx_get(ps, np, "NoiseLevel", 0.5);
        v->ip[0] = ofx_get(ps, np, "Monochromatic", 0) != 0;
        v->ip[1] = ofx_get(ps, np, "GaussianNoise", 0) != 0;
        v->ip[2] = ofx_get(ps, np, "Animate", 1) != 0;
        v->orig_type = FXE_ADDNOISE;
        if (v->prm[0] <= 0.0001) v->type = VFX_NOOP;
        return;
    }
    if (ci_contains(id, ":radialpixelate")) {
        v->type = FXE_RADIALPIXELATE;
        v->prm[0] = ofx_get(ps, np, "Level", ofx_get(ps, np, "Strength", 0.5));
        const OfxParam *c = ofx_find(ps, np, "Center");
        v->prm[1] = c && c->nv >= 2 ? c->v[0] : 0.5;
        v->prm[2] = c && c->nv >= 2 ? 1.0 - c->v[1] : 0.5;
        v->ip[0] = (int)ofx_get(ps, np, "Type", 0);
        v->orig_type = FXE_RADIALPIXELATE;
        if (v->prm[0] <= 0.0001) v->type = VFX_NOOP;
        return;
    }
    if (ci_contains(id, ":border")) {
        /* VEGAS Border: Type 0/1/2 = soft/bevel/solid. tved's border renderer
         * stores 1=soft, 0=bevel, 2=solid; Size is a fraction of the short side. */
        int type = (int)ofx_get(ps, np, "Type", 2);
        v->type = FXE_BORDER;
        v->ip[0] = type == 1 ? 0 : type == 2 ? 2 : 1;
        v->prm[0] = ofx_get(ps, np, "Size", 0.1);
        v->prm[1] = ofx_get(ps, np, "Angle", 325);
        const OfxParam *c = ofx_find(ps, np, "color");
        if (!c) c = ofx_find(ps, np, "color_rgb");
        for (int k = 0; k < 4; k++) v->prm[2 + k] = c && k < c->nv ? c->v[k] : 1;
        return;
    }
    if (ci_contains(id, ":bumpmap")) {
        v->type = FXE_BUMPMAP;
        v->ip[0] = (int)ofx_get(ps, np, "Type", 0);
        v->prm[0] = ofx_get(ps, np, "Intensity", 0.25);
        v->prm[1] = ofx_get(ps, np, "Focus", 0.5);
        v->prm[2] = ofx_get(ps, np, "Ambience", 0.1);
        v->prm[3] = ofx_get(ps, np, "Shininess", 0.5);
        v->prm[4] = ofx_get(ps, np, "BumpHeight", 0.5);
        v->prm[5] = ofx_get(ps, np, "BumpChannel", 1);
        v->prm[6] = ofx_get(ps, np, "WhiteIsHigh", 1) != 0;
        const OfxParam *ls = ofx_find(ps, np, "LocationSrc");
        const OfxParam *ld = ofx_find(ps, np, "LocationDst");
        for (int i = 0; i < 3; i++) v->prm[7 + i] = ls && i < ls->nv ? ls->v[i] : (i == 2 ? 3 : 0);
        for (int i = 0; i < 2; i++) v->prm[10 + i] = ld && i < ld->nv ? ld->v[i] : 0;
        return;
    }
    if (ci_contains(id, ":lensflare")) {
        v->type = FXE_LENSFLARE;
        const OfxParam *c = ofx_find(ps, np, "LightColor");
        for (int i = 0; i < 3; i++) v->prm[i] = c && i < c->nv ? c->v[i] : 1;
        const OfxParam *pos = ofx_find(ps, np, "LightPosition");
        v->prm[3] = pos && pos->nv >= 2 ? pos->v[0] : 0.5;
        v->prm[4] = pos && pos->nv >= 2 ? pos->v[1] : -0.5;
        v->prm[5] = ofx_get(ps, np, "LensType", 0);
        v->prm[6] = ofx_get(ps, np, "Tint", 0);
        v->prm[7] = ofx_get(ps, np, "Intensity", 0.5);
        v->prm[8] = ofx_get(ps, np, "Blend", 1);
        v->prm[9] = ofx_get(ps, np, "Size", 1);
        v->prm[10] = ofx_get(ps, np, "Perspective", 0);
        return;
    }
    if (ci_contains(id, ":crop")) {
        v->type = FXE_CROP;
        v->prm[0] = ofx_get(ps, np, "Anchor", 2);
        v->prm[1] = ofx_get(ps, np, "XScale", 1);
        v->prm[2] = ofx_get(ps, np, "YScale", 1);
        const OfxParam *loc = ofx_find(ps, np, "Location");
        v->prm[3] = loc && loc->nv >= 2 ? loc->v[0] : 0.5;
        v->prm[4] = loc && loc->nv >= 2 ? 1.0 - loc->v[1] : 0.5;
        v->prm[5] = ofx_get(ps, np, "Angle", 0);
        v->prm[6] = ofx_get(ps, np, "Opacity", 1);
        v->orig_type = FXE_CROP;
        if (v->prm[1] >= 0.999 && v->prm[2] >= 0.999 && v->prm[6] >= 0.999) v->type = VFX_NOOP;
        return;
    }
    if (ci_contains(id, "wiggle")) {
        v->type = FXE_WAVE;
        double amt = ofx_get(ps, np, "0", 30), speed = ofx_get(ps, np, "1", 30);
        double dir = ofx_get(ps, np, "5", 0);
        double a = fx_clamp(amt / 1000.0, 0.005, 0.08);
        v->prm[0] = dir > 0.5 ? 0 : 2;
        v->prm[1] = dir > 0.5 ? 2 : 0;
        v->prm[2] = dir > 0.5 ? 0 : a;
        v->prm[3] = dir > 0.5 ? a : 0;
        if (ci_contains(preset, "wiggle")) { v->prm[0] = v->prm[1] = 2; v->prm[2] = v->prm[3] = a; }
        (void)speed;
        return;
    }
    if (ci_contains(id, "betafx")) {
        /* Third-party custom OpenCL kernel: nothing generic we can reproduce. */
        v->orig_type = VFX_UNKNOWN;
        v->type = VFX_NOOP;
        return;
    }
    if (ci_contains(id, ":flip")) {
        v->type = FXE_FLIP;
        v->prm[0] = ci_contains(preset, "vertical") && !ci_contains(preset, "horizontal") ? 2 : 1;
        return;
    }
    if (ci_contains(id, ":hsladjust")) {
        v->type = VFX_HSL;
        v->hue = ofx_get(ps, np, "AddToHue", 0);
        v->sat = ofx_get(ps, np, "Saturation", 1);
        v->lum = ofx_get(ps, np, "Luminance", 1);
        vfx_capture_key(v, VKF_HUE, ofx_find(ps, np, "AddToHue"));
        vfx_capture_key(v, VKF_SAT, ofx_find(ps, np, "Saturation"));
        vfx_capture_key(v, VKF_LUM, ofx_find(ps, np, "Luminance"));
        v->orig_type = VFX_HSL;
        if (fabs(v->hue) < 1e-9 && fabs(v->sat - 1) < 1e-9 && fabs(v->lum - 1) < 1e-9) v->type = VFX_NOOP;
    } else if (ci_contains(id, ":invert")) {
        v->type = VFX_INVERT;
        v->amount = ofx_get(ps, np, "Amount", ofx_get(ps, np, "Blend", ofx_get(ps, np, "BlendAmount", 1)));
        vfx_capture_key(v, VKF_AMOUNT, ofx_find(ps, np, "Amount"));
        vfx_capture_key(v, VKF_AMOUNT, ofx_find(ps, np, "BlendAmount"));
    } else if (ci_contains(id, ":channelblend")) {
        static const char *OUT[3] = { "RED", "GREEN", "BLUE" }, *IN[4] = { "R", "G", "B", "Offset" };
        int norm = ofx_get(ps, np, "Normalize", 0) != 0;
        v->type = VFX_MATRIX;
        for (int o = 0; o < 3; o++) {
            double w[4], sum = 0;
            for (int k = 0; k < 4; k++) {
                char nm[48];
                snprintf(nm, sizeof nm, "%s weight %s", OUT[o], IN[k]);
                w[k] = ofx_get(ps, np, nm, k == o ? 1 : 0);
                if (!(w[k] > -16 && w[k] < 16)) w[k] = 0;
                if (k < 3) sum += w[k];
            }
            double d = norm && fabs(sum) > 1e-9 ? sum : 1;
            for (int k = 0; k < 3; k++) v->mtx[o * 4 + k] = (float)(w[k] / d);
            v->mtx[o * 4 + 3] = (float)w[3];
        }
    } else if (ci_contains(id, ":blackandwhite") || ci_contains(id, ":monochrome") || ci_contains(id, ":grayscale")) {
        v->type = VFX_GRAYSCALE;
        v->amount = ofx_get(ps, np, "Amount", ofx_get(ps, np, "Blend", 1));
        vfx_capture_key(v, VKF_AMOUNT, ofx_find(ps, np, "Amount"));
        vfx_capture_key(v, VKF_AMOUNT, ofx_find(ps, np, "BlendAmount"));
    } else if (ci_contains(id, ":sepia")) {
        v->type = VFX_SEPIA;
        v->amount = ofx_get(ps, np, "Amount", ofx_get(ps, np, "Blend", 1));
        const OfxParam *c = ofx_find(ps, np, "Color");
        if (c || ofx_find(ps, np, "BlendingStrength")) {
            v->ip[0] = 1;
            for (int k = 0; k < 3; k++) v->prm[k] = c && k < c->nv ? c->v[k] : 0.65;
            v->prm[3] = ofx_get(ps, np, "BlendingStrength", 0);
            v->prm[4] = ofx_get(ps, np, "BlendingFalloff", 0);
            v->amount = fmin(1.0, 1.475 * v->prm[3]);
            v->orig_type = VFX_SEPIA;
            if (v->prm[3] <= 0) v->type = VFX_NOOP;
        }
    } else if (ci_contains(id, ":brightnessandcontrast") || ci_contains(id, ":brightnesscontrast")) {
        v->type = VFX_BRICON;
        v->bright = ofx_get(ps, np, "Brightness", 0);
        v->contrast = ofx_get(ps, np, "Contrast", 0);
        vfx_capture_key(v, VKF_BRIGHT, ofx_find(ps, np, "Brightness"));
        vfx_capture_key(v, VKF_CONTRAST, ofx_find(ps, np, "Contrast"));
    } else if (ci_contains(id, ":labadjust") || ci_contains(id, ":linearblur") || ci_contains(id, ":radialblur") ||
               ci_contains(id, ":gaussianblur") || ci_contains(id, ":spherize")) {
        lab_or_blur_ofx(v, id, ps, np);
    } else if (ci_contains(id, ":convolutionkernel")) {
        v->type = FXE_CONV;
        v->prm[4] = 1;
        for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) {
            char nm[32];
            snprintf(nm, sizeof nm, "Row%dColumn%d", r + 1, c + 1);
            double x = ofx_get(ps, np, nm, r == 1 && c == 1 ? 1 : 0);
            v->prm[r * 3 + c] = x > -1000 && x < 1000 ? x : 0;
        }
        v->prm[9] = ofx_get(ps, np, "Scale", 1);
        v->prm[10] = ofx_get(ps, np, "Offset", 0);
        v->prm[11] = ofx_get(ps, np, "AutoNormalize", 0) != 0;
        v->prm[12] = ofx_get(ps, np, "Rotation", 0);
    } else if (ci_contains(id, ":unsharpmask")) {
        v->type = FXE_UNSHARP;
        v->prm[0] = ofx_get(ps, np, "Amount", 1);
        v->prm[1] = ofx_get(ps, np, "Radius", 0.025);
        v->prm[2] = ofx_get(ps, np, "Threshold", 0);
    } else if (ci_contains(id, ":pixelate")) {
        /* The Vegas sliders are fractions of the project resolution: 0.5 means half width
         * (2x2 blocks), 0.75 means quarter width (4x4 blocks). Store the block size in
         * project pixels and scale it to the actual layer at render time. */
        double hx = ofx_get(ps, np, "HorizontalPixelization", 0);
        double vy = ofx_get(ps, np, "VerticalPixelization", 0);
        if (!(hx >= 0 && hx < 0.999)) hx = 0;
        if (!(vy >= 0 && vy < 0.999)) vy = 0;
        v->type = FXE_PIXELATE;
        v->ip[0] = 1;
        v->prm[0] = hx > 0 ? ceil(1.0 / (1.0 - hx) - 1e-9) : 1.0;
        v->prm[1] = vy > 0 ? ceil(1.0 / (1.0 - vy) - 1e-9) : 1.0;
        v->orig_type = FXE_PIXELATE;
        if (v->prm[0] <= 1.0 && v->prm[1] <= 1.0) v->type = VFX_NOOP;
    } else if (ci_contains(id, ":colorcurves")) {
        const OfxParam *prop = ofx_find(ps, np, "Property");
        v->orig_type = FXE_CURVES;
        v->type = !prop ? VFX_NOOP : colorcurves_blob(prop, v) ? FXE_CURVES : VFX_UNKNOWN;
    } else if (ci_contains(id, ":timecode")) {
        v->type = FXE_TIMECODE;
        v->ip[0] = (int)ofx_get(ps, np, "TimecodeFormat", 10);
        v->ip[1] = (int)ofx_get(ps, np, "HorizontalAlignment", 2);
        v->ip[2] = (int)ofx_get(ps, np, "VerticalAlignment", 2);
        v->prm[0] = ofx_get(ps, np, "Width", 1);
        v->prm[1] = ofx_get(ps, np, "Height", 1);
    } else if (ci_contains(id, ":colorcorrectorsecondary")) {
        double *q = v->prm;
        q[0] = ofx_get(ps, np, "RotateHue", 0); q[1] = ofx_get(ps, np, "Saturation", 1);
        q[2] = ofx_get(ps, np, "Gamma", 1); q[3] = ofx_get(ps, np, "Gain", 1); q[4] = ofx_get(ps, np, "Offset", 0);
        int el = ofx_get(ps, np, "EnableLimitLuminance", 1) != 0, eh = ofx_get(ps, np, "EnableLimitHue", 1) != 0;
        q[5] = el ? ofx_get(ps, np, "LimitLuminanceLow", 0) : 0;
        q[6] = el ? ofx_get(ps, np, "LimitLuminanceHigh", 255) : 255;
        q[7] = el ? ofx_get(ps, np, "LimitLuminanceSmooth", 0) : 0;
        q[8] = ofx_get(ps, np, "LimitHueCenter", 180);
        q[9] = eh ? ofx_get(ps, np, "LimitHueWidth", 360) : 360;
        q[10] = ofx_get(ps, np, "LimitHueSmooth", 0);
        if (q[9] >= 360) q[9] = 1000;
        int noop = fabs(q[0]) < 1e-6 && fabs(q[1] - 1) < 1e-6 && fabs(q[2] - 1) < 1e-6 &&
                   fabs(q[3] - 1) < 1e-6 && fabs(q[4]) < 1e-6;
        v->orig_type = VFX_SECCC;
        v->type = noop ? VFX_NOOP : VFX_SECCC;
    } else if (ci_contains(id, ":cookiecutter")) {
        double *q = v->prm;
        const OfxParam *col = ofx_find(ps, np, "Color"), *cen = ofx_find(ps, np, "Center");
        v->ip[0] = (int)ofx_get(ps, np, "Shape", 0); v->ip[1] = (int)ofx_get(ps, np, "Method", 0);
        q[0] = ofx_get(ps, np, "Size", 0.25); q[1] = ofx_get(ps, np, "Feather", 0); q[2] = ofx_get(ps, np, "Border", 0);
        q[3] = ofx_get(ps, np, "RepeatX", 1); q[4] = ofx_get(ps, np, "RepeatY", 1);
        q[5] = cen && cen->nv >= 2 ? cen->v[0] : 0.5; q[6] = cen && cen->nv >= 2 ? cen->v[1] : 0.5;
        for (int k = 0; k < 3; k++) q[7 + k] = col && col->nv >= 3 ? col->v[k] : 0;
        if (q[3] < 1) q[3] = 1;
        if (q[4] < 1) q[4] = 1;
        v->type = VFX_COOKIE;
    } else if (ci_contains(id, ":colorcorrector") && !ci_contains(id, "secondary")) {
        double sat = ofx_get(ps, np, "Saturation", 1), gain = ofx_get(ps, np, "Gain", 1), off = ofx_get(ps, np, "Offset", 0);
        v->orig_type = VFX_COLORCORR;
        v->type = fabs(sat - 1) < 1e-6 && fabs(gain - 1) < 1e-6 && fabs(off) < 1e-6 ? VFX_NOOP : VFX_COLORCORR;
        static const double L[3] = { 0.299, 0.587, 0.114 };
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) v->mtx[i * 4 + j] = (float)(gain * ((1 - sat) * L[j] + (i == j ? sat : 0)));
            v->mtx[i * 4 + 3] = (float)off;
        }
    } else if (ci_contains(id, ":colorbalance")) {
        double r = ofx_get(ps, np, "Red", 0), g = ofx_get(ps, np, "Green", 0), bb = ofx_get(ps, np, "Blue", 0);
        v->orig_type = VFX_COLORCORR;
        v->type = fabs(r) + fabs(g) + fabs(bb) < 1e-6 ? VFX_NOOP : VFX_COLORCORR;
        for (int i = 0; i < 12; i++) v->mtx[i] = i % 5 == 0 ? 1.0f : 0.0f;
        v->mtx[3] = (float)(r * 0.5); v->mtx[7] = (float)(g * 0.5); v->mtx[11] = (float)(bb * 0.5);
    } else if (ci_contains(id, "newblue.elimageMapper")) {
        if (ci_contains(preset, "rotate")) {
            v->type = FXE_SWIRL_DEG;
            v->prm[0] = -22; v->prm[1] = 1;
        } else {
            v->type = FXE_WAVE;
            v->prm[0] = 2; v->prm[1] = 1; v->prm[2] = 0.015; v->prm[3] = 0.015;
            if (ci_contains(preset, "streak")) v->prm[3] = 0.045;
            if (ci_contains(preset, "jumbotron")) { v->prm[2] = 0.025; v->prm[3] = 0.025; }
        }
    } else if (ci_contains(id, "newblue.stcoloredpencil")) {
        v->type = FXE_COLORPENCIL;
        if (ci_contains(preset, "dark")) {
            double q[9] = {0, 0.45, -0.03, 1.15, 0.55, 0.72, 0.62, 0.62, 0.68};
            for (int k = 0; k < 9; k++) v->prm[k] = q[k];
        } else if (ci_contains(preset, "colored")) {
            double q[9] = {0, 1.25, 0.0, 1.10, 0.72, 0.78, 1.12, 0.72, 0.52};
            for (int k = 0; k < 9; k++) v->prm[k] = q[k];
        } else {
            double q[9] = {0, 0.9, 0.02, 1.10, 0.65, 0.74, 1.0, 1.0, 1.0};
            for (int k = 0; k < 9; k++) v->prm[k] = q[k];
        }
    } else if (ci_contains(id, "newblue.elactivacamera")) {
        v->type = FXE_WIGGLE;
        v->prm[0] = 25; v->prm[1] = 1.2; v->prm[2] = 0.8;
    } else if (ci_contains(id, "newblue.fidreamglow")) {
        v->type = FXE_GLOW;
        v->prm[0] = 0.08; v->prm[1] = 0.8; v->prm[2] = 0;
        v->prm[3] = 0.8; v->prm[4] = 0.9; v->prm[5] = 1;
        v->prm[6] = 0.8; v->prm[7] = 0; v->prm[8] = 0.2; v->prm[9] = 0;
    } else if (ci_contains(id, "newblue.fifilmcamera")) {
        v->type = FXE_WIGGLE;
        v->prm[0] = 35; v->prm[1] = 2.0; v->prm[2] = 1.5;
    } else if (ci_contains(id, "newblue.fifilmcolor")) {
        v->type = FXE_COLORCORR;
        for (int i = 0; i < 12; i++) v->mtx[i] = i % 5 == 0 ? 1.0f : 0.0f;
        v->mtx[0] = v->mtx[5] = v->mtx[10] = ci_contains(preset, "bright") ? 1.18f : 1.05f;
    } else if (ci_contains(id, "newblue.fefilm") || ci_contains(id, "newblue.fifilm") ||
               ci_contains(id, "newblue.fefilmpro")) {
        v->type = FXE_FILM;
        v->prm[0] = ci_contains(preset, "home") || ci_contains(preset, "worn") ? 3 :
                    ci_contains(preset, "unusable") ? 1 : 0;
    } else if (ci_contains(id, "genarts.sapphire.stylize.s_zebrafy")) {
        v->type = FXE_EDGES;
    } else if (ci_contains(id, "genarts.sapphire.distort.s_shake")) {
        v->type = FXE_WIGGLE;
        v->prm[0] = 30; v->prm[1] = 1.5; v->prm[2] = 0.9;
    } else if (ci_contains(id, "genarts.sapphire.distort.s_warpwaves") ||
               ci_contains(id, "genarts.sapphire.distort.s_warpuddle")) {
        /* S_WarpWaves, S_WarpPuddle and NewBlue STRipple use the radial ripple below. */
        v->type = FXE_RIPPLE;
        v->orig_type = FXE_RIPPLE;
        v->prm[0] = 20; v->prm[1] = 1; v->prm[2] = 20;
        v->prm[3] = 0.5; v->prm[4] = 0.5; v->prm[5] = 0;
    } else if (ci_contains(id, "genarts.sapphire.distort.s_warp")) {
        v->type = FXE_SWIRL_DEG;
        v->prm[0] = 24; v->prm[1] = 1;
    } else if (ci_contains(id, "genarts.sapphire.stylize.s_bandpass")) {
        v->type = FXE_EDGES;
    } else if (ci_contains(id, "genarts.sapphire.adjust.s_threshold")) {
        v->type = FXE_THRESHOLD; v->prm[0] = 0.5;
    } else if (ci_contains(id, "genarts.sapphire.stylize.s_tvdamage") ||
               ci_contains(id, "genarts.sapphire.stylize.s_psykostripes")) {
        v->type = FXE_TV;
    } else if (ci_contains(id, "genarts.sapphire.stylize.s_technicolor")) {
        v->type = FXE_SEPIA; v->amount = 1;
    } else if (ci_contains(id, "genarts.sapphire.blursharpen.s_blurmotion")) {
        v->type = FXE_LINEARBLUR;
        v->prm[0] = 0; v->prm[1] = 0.06;
    } else if (ci_contains(id, "genarts.sapphire")) {
        v->type = FXE_COLORCORR;
        for (int i = 0; i < 12; i++) v->mtx[i] = i % 5 == 0 ? 1.0f : 0.0f;
        v->mtx[0] = v->mtx[5] = v->mtx[10] = 1.05f;
    } else if (ci_contains(id, "borisfx:bcc3unsharp") || ci_contains(id, "borisfx:bcc3unsharp_mask")) {
        v->type = FXE_UNSHARP; v->prm[0] = 1; v->prm[1] = 0.025; v->prm[2] = 0;
    } else if (ci_contains(id, "borisfx:bcc_lens_correction")) {
        v->type = FXE_FISHEYE; v->prm[0] = 0.35; v->prm[1] = 0.5; v->prm[2] = 0.5;
    } else if (ci_contains(id, "borisfx:bcc3displacement_map")) {
        v->type = FXE_SWIRL_DEG; v->prm[0] = 22; v->prm[1] = 1;
    } else if (ci_contains(id, "borisfx:bcc4led")) {
        v->type = FXE_GLOW;
        v->prm[0] = 0.08; v->prm[1] = 0.8; v->prm[2] = 1; v->prm[3] = v->prm[4] = v->prm[5] = 1;
        v->prm[6] = 1; v->prm[7] = 0; v->prm[8] = 0; v->prm[9] = 0;
    } else if (ci_contains(id, "borisfx:bcc_pin_art_3d")) {
        v->type = FXE_EDGES;
    } else if (ci_contains(id, "borisfx:bcc4prism")) {
        v->type = FXE_LENSFLARE;
        v->prm[0] = v->prm[1] = v->prm[2] = 1; v->prm[3] = 0.5; v->prm[4] = -0.5;
        v->prm[5] = 0; v->prm[6] = 0; v->prm[7] = 0.5; v->prm[8] = 1; v->prm[9] = 1; v->prm[10] = 0;
    } else if (ci_contains(id, "borisfx:bcc3clouds")) {
        v->type = FXE_GLOW;
        v->prm[0] = 0.12; v->prm[1] = 0.6; v->prm[6] = 1;
    } else if (ci_contains(id, "borisfx:bcc3twirl")) {
        v->type = FXE_SWIRL_DEG; v->prm[0] = 35; v->prm[1] = 1;
    } else if (ci_contains(id, "borisfx")) {
        v->type = FXE_COLORCORR;
        for (int i = 0; i < 12; i++) v->mtx[i] = i % 5 == 0 ? 1.0f : 0.0f;
    } else if (ci_contains(id, "redgiantsoftware.universe_stylize_vhs") ||
               ci_contains(id, "redgiantsoftware.universe_stylize_glitch")) {
        v->type = FXE_TV;
    } else if (ci_contains(id, "redgiantsoftware.universe_stylize_retrograde")) {
        v->type = FXE_FILM; v->prm[0] = 3;
    } else if (ci_contains(id, "redgiantsoftware.universe_stylize_carousel")) {
        v->type = FXE_GAUSSBLUR; v->prm[0] = v->prm[1] = 6;
    } else if (ci_contains(id, "redgiantsoftware")) {
        v->type = FXE_COLORCORR;
        for (int i = 0; i < 12; i++) v->mtx[i] = i % 5 == 0 ? 1.0f : 0.0f;
    } else if (ci_contains(id, "fxhome.hitfilm.tvdmage") || ci_contains(id, "fxhome.hitfilm.tvdamage")) {
        v->type = FXE_TV;
    } else if (ci_contains(id, "newblue.stripple")) {
        v->type = FXE_RIPPLE;
        v->orig_type = FXE_RIPPLE;
        v->prm[0] = 20; v->prm[1] = 1; v->prm[2] = 20;
        v->prm[3] = 0.5; v->prm[4] = 0.5; v->prm[5] = 0;
    } else if (ci_contains(id, "newblue")) {
        v->type = FXE_COLORCORR;
        for (int i = 0; i < 12; i++) v->mtx[i] = i % 5 == 0 ? 1.0f : 0.0f;
    } else {
        v->type = VFX_UNKNOWN;
    }
}

static double xml_num(const uint8_t *b, size_t bl, const char *tag, double def)
{
    char pat[80];
    snprintf(pat, sizeof pat, "<%s>", tag);
    const uint8_t *p = mem_find(b, bl, (const uint8_t *)pat, strlen(pat));
    if (!p) return def;
    p += strlen(pat);
    char tmp[96];
    size_t n = 0;
    while (p + n < b + bl && p[n] != '<' && n + 1 < sizeof tmp) { tmp[n] = (char)p[n]; n++; }
    tmp[n] = 0;
    char *end = NULL;
    double x = strtod(tmp, &end);
    return end && end != tmp ? x : def;
}

static double nb_param(const uint8_t *b, size_t bl, size_t off, int i, double dflt)
{
    size_t o = off + (size_t)i * 8;
    if (o + 4 > bl) return dflt;
    float f;
    memcpy(&f, b + o, 4);
    return isfinite(f) ? (double)f : dflt;
}

static unsigned nb_u32(const uint8_t *b, size_t bl, size_t off, int i, unsigned dflt)
{
    size_t o = off + (size_t)i * 8;
    if (o + 4 > bl) return dflt;
    return rd32(b + o);
}

static void legacy_curve(VFx *v, int ch, const double *xs, const double *ys, int n)
{
    v->ncurve[ch] = n;
    v->curve_hok[ch] = 0;
    for (int i = 0; i < n; i++) {
        v->curve_x[ch][i] = (float)xs[i];
        v->curve_y[ch][i] = (float)ys[i];
    }
}

static void legacy_colorcurves(VFx *v, const char *preset)
{
    static const double s_x[5] = {0, 0.25, 0.5, 0.75, 1};
    static const double s_y[5] = {0, 0.15, 0.5, 0.85, 1};
    static const double inv_x[2] = {0, 1}, inv_y[2] = {1, 0};
    static const double night_y[4] = {0, 0.15, 0.55, 0.85};
    static const double blue_y[3] = {0.2, 0.5, 1};
    static const double warm_y[3] = {0, 0.5, 0.9};
    v->type = FXE_CURVES;
    v->ncurve[0] = v->ncurve[1] = v->ncurve[2] = v->ncurve[3] = 0;
    if (ci_contains(preset, "infrared")) {
        legacy_curve(v, 0, inv_x, inv_y, 2);
        legacy_curve(v, 1, s_x, s_y, 5);
        legacy_curve(v, 2, s_x, s_y, 5);
    } else if (ci_contains(preset, "night")) {
        legacy_curve(v, 3, s_x, night_y, 4);
        legacy_curve(v, 2, s_x, blue_y, 3);
    } else if (ci_contains(preset, "negative shadows")) {
        static const double x[5] = {0, 0.25, 0.5, 0.75, 1};
        static const double y[5] = {0.3, 0.2, 0.5, 0.8, 1};
        legacy_curve(v, 3, x, y, 5);
    } else if (ci_contains(preset, "blues and yellows")) {
        legacy_curve(v, 0, s_x, warm_y, 3);
        legacy_curve(v, 2, s_x, blue_y, 3);
    } else {
        legacy_curve(v, 3, s_x, s_y, 5);
    }
}

static void parse_vfx_one(const uint8_t *b, size_t bl, VFx *v)
{
    vfx_defaults(v);
    if (bl < 0x20) { v->type = VFX_UNKNOWN; return; }
    char plug[37];
    guid_str(b + 4, plug);
    snprintf(v->plugin, sizeof v->plugin, "%s", plug);
    if (!strcmp(plug, FX_OFX)) {
        char id[200] = "", preset[256] = "";
        OfxParam ps[48];
        memset(ps, 0, sizeof ps);
        int np = ofx_params(b, bl, id, sizeof id, preset, sizeof preset, ps, 48);
        snprintf(v->preset, sizeof v->preset, "%s", preset);
        snprintf(v->name, sizeof v->name, "%s%s%s", preset, *preset ? " " : "", id);
        ofx_effect(v, id, preset, ps, np);
        int any = 0;
        for (int i = 0; i < np; i++) if (ps[i].nk > 1) any = 1;
        if (any) {
            VfxAnim *a = malloc(sizeof(VfxAnim));
            if (a) {
                memset(a, 0, sizeof *a);
                snprintf(a->id, sizeof a->id, "%s", id);
                snprintf(a->preset, sizeof a->preset, "%s", preset);
                a->np = np;
                memcpy(a->ps, ps, sizeof(OfxParam) * (size_t)np);
                v->anim = a;
            }
        }
    } else {
        uint32_t hdr = bl >= 4 ? rd32(b) : 0x38;
        uint32_t n = 0;
        size_t poff = 0x38;
        char preset[128] = "";
        if (hdr == 0x34) {
            poff = 0x34;
        } else if (bl >= 0x38) {
            n = rd32(b + 0x34);
            if (n > 0 && n < 400 && 0x38 + (size_t)n <= bl) {
                u16_to_utf8(b + 0x38, n, preset, sizeof preset);
                poff = 0x38 + n;
            } else {
                n = 0;
                poff = 0x38;
            }
        }
        snprintf(v->preset, sizeof v->preset, "%s", preset);
        if (!strcmp(plug, FX_CC_OLD)) {
            legacy_colorcurves(v, preset);
        } else if (!strcmp(plug, FX_SPHERE_OLD)) {
            v->type = FXE_SPHERIZE;
            v->prm[0] = ci_contains(preset, "out") ? -1 : 1;
            v->prm[1] = v->prm[2] = 0.5;
            v->prm[3] = v->prm[4] = 1;
        } else if (!strcmp(plug, FX_SHARP_OLD)) {
            v->type = FXE_SHARPEN;
            v->prm[0] = 1.5;
        } else if (!strcmp(plug, FX_UNSHARP_OLD)) {
            v->type = FXE_UNSHARP;
            v->prm[0] = 0.1;
            v->prm[1] = 0.025;
            v->prm[2] = 4.0;
        } else if (!strcmp(plug, FX_FLARE_OLD) || !strcmp(plug, FX_STARBURST_OLD)) {
            v->type = FXE_LENSFLARE;
            double *q = v->prm;
            q[0] = q[1] = q[2] = 1; q[3] = 0.5; q[4] = -0.5;
            q[5] = 0; q[6] = 0; q[7] = 0.5; q[8] = 1; q[9] = 1; q[10] = 0;
        } else if (!strcmp(plug, "784ac605-39d0-4aa0-9cef-1bd943ba4442")) {
            v->type = FXE_FISHEYE;
            v->prm[0] = 0.6; v->prm[1] = 0.5; v->prm[2] = 0.5;
        } else if (!strcmp(plug, "b78cbe2c-9292-4c7c-9682-5d8a71cc984b")) {
            /* Legacy "Color" wrapper: use its RGB tint as a diagonal color grade. */
            v->type = FXE_COLORCORR;
            double rr = poff + 8 <= bl ? rdd(b + poff) : 1;
            double gg = poff + 16 <= bl ? rdd(b + poff + 8) : 1;
            double bb = poff + 24 <= bl ? rdd(b + poff + 16) : 1;
            double mx = fmax(rr, fmax(gg, bb));
            if (mx < 0.01) mx = 1;
            v->mtx[0] = (float)(rr / mx); v->mtx[5] = (float)(gg / mx); v->mtx[10] = (float)(bb / mx);
        } else if (!strcmp(plug, "cc3eeb08-c381-4421-85df-4db84c10843d")) {
            v->type = FXE_GLOW;
            v->prm[0] = 0.08; v->prm[1] = 0.6; v->prm[2] = 0;
            v->prm[3] = v->prm[4] = v->prm[5] = 1; v->prm[6] = 1;
        } else if (!strcmp(plug, FX_CONV_OLD)) {
            v->type = FXE_CONV;
            for (int k = 0; k < 9; k++) v->prm[k] = poff + 16 + 4 * k + 4 <= bl ? rdf(b + poff + 16 + 4 * k) : 0;
            v->prm[9] = 1;
        } else if (!strcmp(plug, FX_DUNAJ)) {
            /* Dunaj Flip: mode 1 = vertical, 2 = horizontal, 3 = 180 degree rotate. */
            uint32_t mode = 0;
            size_t mo = poff;
            if (mo + 4 <= bl) mode = rd32(b + mo);
            if (mode >= 1 && mode <= 3) {
                v->type = FXE_FLIP;
                /* Dunaj's mode 1 is vertical, 2 horizontal; tved's flip bit 1 is horizontal. */
                v->prm[0] = mode == 1 ? 2 : mode == 2 ? 1 : 3;
            } else if (ci_contains(preset, "vertical")) {
                v->type = FXE_FLIP; v->prm[0] = 2;
            } else if (ci_contains(preset, "horizontal")) {
                v->type = FXE_FLIP; v->prm[0] = 1;
            }
        } else if (!strcmp(plug, FX_FILM)) {
            /* Sony Film Effects: the preset is the look; the stored numbers are a mix of
             * generated grain/scratch seeds, so use preset-fitted colour and texture. */
            v->type = FXE_FILM;
            v->prm[0] = ci_contains(preset, "circa 1980") ? 3 :
                        ci_contains(preset, "circa 1908") ? 2 :
                        ci_contains(preset, "low quality") ? 1 : 0;
        } else if (!strcmp(plug, FX_NEWSPRINT_DXT)) {
            v->type = FXE_NEWSPRINT;
            v->ip[0] = ci_contains(preset, "offset") ? 2 : ci_contains(preset, "color") ? 0 : 1;
            v->prm[0] = ci_contains(preset, "zoom") ? 0.62 : 0.12;
        } else if (!strcmp(plug, FX_BORDER_DXT)) {
            v->type = FXE_BORDER;
            double *q = v->prm;
            if (ci_contains(preset, "pyramid")) {
                v->ip[0] = 0; q[0] = 1.0; q[1] = 240;
                q[2] = 1.0; q[3] = 0.976471; q[4] = 0.686275; q[5] = 1;
            } else if (ci_contains(preset, "soft")) {
                v->ip[0] = 1; q[0] = 0.05; q[1] = 0; q[2] = q[3] = q[4] = q[5] = 0;
            } else if (ci_contains(preset, "translucent blue")) {
                v->ip[0] = 2; q[0] = 0.1; q[1] = 325; q[2] = 0; q[3] = 0; q[4] = 1; q[5] = 0.5;
            } else if (ci_contains(preset, "solid white")) {
                v->ip[0] = 2; q[0] = 0.1; q[1] = 325; q[2] = q[3] = q[4] = q[5] = 1;
            } else {
                v->ip[0] = 0; q[0] = 0.1; q[1] = 325; q[2] = q[3] = q[4] = q[5] = 1;
            }
        } else if (!strcmp(plug, FX_LIGHTRAYS_DXT)) {
            v->type = FXE_LIGHTRAYS;
            double *q = v->prm;
            double dd[13] = {0.5,0.5,1,1,1,0.6,0.6,0,0.5,0.5,0.5,0,0};
            for (int i = 0; i < 13; i++) q[i] = dd[i];
            if (ci_contains(preset, "intense")) q[6] = 0.95;
            else if (ci_contains(preset, "moderate")) q[6] = 0.6;
            else if (ci_contains(preset, "weak")) q[6] = 0.25;
            else if (ci_contains(preset, "sparkling")) { q[5] = 0.2; q[6] = 0.8; q[10] = 0; q[12] = 0.2; }
            else if (ci_contains(preset, "high sensitivity")) q[5] = 1.0;
            else if (ci_contains(preset, "low sensitivity")) q[5] = 0.0;
            else if (ci_contains(preset, "cyan")) { q[2] = 0; q[3] = 1; q[4] = 0.983333; q[5] = 0.8; q[7] = 1; q[8] = q[9] = 0.12; }
            else if (ci_contains(preset, "ambient red")) { q[2] = 1; q[3] = 0.2; q[4] = 0; q[5] = 0.8; q[7] = 1; q[8] = q[9] = 0.12; q[11] = 0.16; }
            else if (ci_contains(preset, "bright yellow")) { q[2] = 1; q[3] = 1; q[4] = 0; q[5] = 0.8; q[7] = 1; q[8] = q[9] = 0.12; q[10] = 0.3; q[11] = 0.08; }
            else if (ci_contains(preset, "spotlight")) { q[5] = 0.6; q[6] = 0.6; q[7] = 1; q[8] = q[9] = 0.2; }
            else if (ci_contains(preset, "red")) { q[2] = 1; q[3] = 0.15; q[4] = 0; }
        } else if (!strcmp(plug, FX_SECCC_DXT)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 17 * 8) {
                double d[21];
                for (size_t i = 0; i < 21; i++) d[i] = i * 8 + 8 <= pl ? rdd(pp + i * 8) : 0;
                int base = (rd32(b) == 0x38) ? 1 : 0;
                double *q = v->prm;
                q[0] = d[base + 6];                 /* rotate hue */
                q[1] = d[base + 3];                 /* saturation */
                q[2] = d[base + 4];                 /* gamma */
                q[3] = d[base + 5];                 /* gain */
                q[4] = 0;                           /* offset */
                q[5] = d[base + 8]; q[6] = d[base + 9]; q[7] = d[base + 10];
                q[8] = d[base + 14]; q[9] = d[base + 15] > 0 ? d[base + 15] : 1000;
                q[10] = d[base + 16];
                if (q[9] >= 360) q[9] = 1000;
                int noop = fabs(q[0]) < 1e-6 && fabs(q[1] - 1) < 1e-6 && fabs(q[2] - 1) < 1e-6 &&
                           fabs(q[3] - 1) < 1e-6 && fabs(q[4]) < 1e-6;
                v->orig_type = VFX_SECCC;
                v->type = noop ? VFX_NOOP : VFX_SECCC;
            }
        } else if (!strcmp(plug, FX_MIRROR_DXT)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 16) {
                double angle = rdf(pp + 8) * 180.0 / M_PI;
                if (angle < 0) angle += 360;
                int m;
                if (angle > 315 || angle < 45) m = 4;
                else if (angle < 135) m = 2;
                else if (angle < 225) m = 3;
                else m = 1;
                v->type = FXE_MIRROR;
                v->prm[0] = m;
            }
        } else if (!strcmp(plug, FX_SOFTLIGHT_DXT)) {
            v->type = FXE_GLOW;
            double stretch = xml_num(b, bl, "Stretch", 0.18);
            double strength = xml_num(b, bl, "Strength", 0.65);
            double diffusion = xml_num(b, bl, "Diffusion", 0.08);
            double sat = xml_num(b, bl, "Saturation", 1);
            double hue = xml_num(b, bl, "Hue", 0);
            v->prm[0] = fx_clamp(stretch * 0.12 + diffusion * 0.30, 0.005, 0.4);
            v->prm[1] = fx_clamp(strength, 0, 1);
            v->prm[2] = 0;
            v->prm[3] = v->prm[4] = v->prm[5] = 1;
            v->prm[6] = sat > 0.01 ? sat : 1;
            v->prm[7] = hue;
            v->prm[8] = mem_find(b, bl, (const uint8_t *)"VignetteEffect", 14) ? 0.5 : 0;
            v->prm[9] = 0;
        } else if (!strcmp(plug, FX_HSLWRAP_DXT)) {
            v->type = FXE_HSL;
            v->hue = mem_find(b, bl, (const uint8_t *)"Invert Color", 12) ? 0.5 : 0;
            v->sat = 1;
            v->lum = 1;
            v->orig_type = FXE_HSL;
            if (v->hue == 0) v->type = VFX_NOOP;
        } else if (!strcmp(plug, "65d82d1b-0629-4a62-8eb5-bbea16d56fb2")) {
            /* NewBlue FE Film Camera: Train Ride */
            v->type = FXE_FILM;
            v->prm[0] = 4;
        } else if (!strcmp(plug, "a5d0e7a3-e80b-42dc-abcc-43d7ea0be402")) {
            v->type = FXE_FILM;
            v->prm[0] = ci_contains(preset, "blue") ? 5 : 6;
        } else if (!strcmp(plug, "0aba150b-7b80-4fe6-945d-5f7a74d2bc48")) {
            v->type = FXE_FILM;
            v->prm[0] = 7;
        } else if (!strcmp(plug, "dbb1ef99-3deb-4bba-8461-a4226cacb4c5")) {
            /* NewBlue AE Dream Glow */
            v->type = FXE_GLOW;
            double *q = v->prm;
            if (ci_contains(preset, "night")) {
                q[0] = 0.06; q[1] = 0.8; q[2] = 0; q[3] = 0.15; q[4] = 1; q[5] = 0.15;
                q[6] = 1; q[7] = 0; q[8] = 0.5; q[9] = 1;
            } else {
                q[0] = 0.08; q[1] = 0.9; q[2] = 0; q[3] = 0.8; q[4] = 0.9; q[5] = 1;
                q[6] = 0.8; q[7] = 0; q[8] = 0.2; q[9] = 0;
            }
        } else if (!strcmp(plug, "eccd97fa-0799-4982-9ef1-0c0ec7c58a23")) {
            /* NewBlue ME Warp */
            double *q = v->prm;
            if (ci_contains(preset, "double")) {
                v->type = FXE_ECHO; q[0] = 4; q[1] = 0.55;
            } else if (ci_contains(preset, "molten")) {
                v->type = FXE_WAVE;
                q[0] = 2; q[1] = 2; q[2] = 0.025; q[3] = 0.018; q[4] = 0; q[5] = 0;
            } else {
                v->type = FXE_WAVE;
                q[0] = 6; q[1] = 6; q[2] = 0.035; q[3] = 0.025; q[4] = 1.2; q[5] = 0.7;
            }
        } else if (!strcmp(plug, "e9000877-3f53-4b24-a88c-e2c5841d8cc1")) {
            /* NewBlue AE Ghost */
            v->type = FXE_GHOST;
            v->prm[0] = fx_clamp(nb_param(b, bl, poff, 1, 1), 0, 1);
            v->prm[1] = fx_clamp(nb_param(b, bl, poff, 3, 0.03), 0.001, 0.4);
            unsigned c = nb_u32(b, bl, poff, 2, 0xffffff);
            v->prm[2] = ((c >> 16) & 255) / 255.0;
            v->prm[3] = ((c >> 8) & 255) / 255.0;
            v->prm[4] = (c & 255) / 255.0;
        } else if (!strcmp(plug, "67eceffc-0dd6-4f9d-a709-1ce0f0dbed2a")) {
            /* NewBlue AE Line Drawing */
            v->type = FXE_LINEDRAW;
            int pen = ci_contains(preset, "pen") || ci_contains(preset, "paper");
            v->ip[0] = pen;
            unsigned c = nb_u32(b, bl, poff, pen ? 1 : 2, pen ? 0x202020 : 0xdec7bc);
            v->prm[0] = ((c >> 16) & 255) / 255.0;
            v->prm[1] = ((c >> 8) & 255) / 255.0;
            v->prm[2] = (c & 255) / 255.0;
            v->prm[3] = fx_clamp(nb_param(b, bl, poff, pen ? 3 : 4, 0.6), 0.02, 1);
        } else if (!strcmp(plug, "5b9a8fb4-a4e5-42ec-96fe-0d7a9ba2a992")) {
            /* NewBlue LE Glow Pro */
            v->type = FXE_GLOWPRO;
            unsigned c = nb_u32(b, bl, poff, 3, 0xffffff);
            v->prm[0] = fx_clamp(nb_param(b, bl, poff, 4, 0.1) * 0.2, 0.005, 0.4);
            v->prm[1] = fx_clamp(nb_param(b, bl, poff, 5, 0.7), 0.05, 1);
            v->prm[2] = 0;
            v->prm[3] = ((c >> 16) & 255) / 255.0;
            v->prm[4] = ((c >> 8) & 255) / 255.0;
            v->prm[5] = (c & 255) / 255.0;
            v->prm[6] = 1;
        } else if (!strcmp(plug, "ced66f98-947b-4616-95bf-1ef3d4a6a906")) {
            /* NewBlue ME Wiggle */
            v->type = FXE_WIGGLE;
            v->prm[0] = fx_clamp(nb_param(b, bl, poff, 2, 0.2) * 100, 0, 100);
            v->prm[1] = fx_clamp(nb_param(b, bl, poff, 3, 1), 0.05, 50);
            v->prm[2] = fx_clamp(nb_param(b, bl, poff, 1, 0.5), 0, 20);
        } else if (!strcmp(plug, "8caaa2ea-af79-49df-9916-6d2c26cc2935")) {
            /* NewBlue V4 Fish Eye */
            v->type = FXE_FISHEYE;
            double fa = nb_param(b, bl, poff, 3, 0);
            if (fabs(fa) < 1e-5) fa = nb_param(b, bl, poff, 2, 0.545);
            v->prm[0] = fx_clamp(fa, -1, 1);
            v->prm[1] = fx_clamp(nb_param(b, bl, poff, 1, 0.5), 0, 1);
            v->prm[2] = 0.5;
        } else if (!strcmp(plug, "befbeec5-6bae-426b-b2e8-76d19b37810e")) {
            /* NewBlue AE DuoChrome */
            v->type = FXE_DUOCHROME;
            unsigned c0 = nb_u32(b, bl, poff, 1, 0x00800080);
            unsigned c1 = nb_u32(b, bl, poff, 2, 0x0000ff00);
            v->prm[0] = ((c0 >> 16) & 255) / 255.0;
            v->prm[1] = ((c0 >> 8) & 255) / 255.0;
            v->prm[2] = (c0 & 255) / 255.0;
            v->prm[3] = ((c1 >> 16) & 255) / 255.0;
            v->prm[4] = ((c1 >> 8) & 255) / 255.0;
            v->prm[5] = (c1 & 255) / 255.0;
            v->prm[6] = fx_clamp(nb_param(b, bl, poff, 3, 1), 0, 1);
        } else if (!strcmp(plug, "b0be237a-5b9f-4f9e-8660-0b5b2f0f5039")) {
            v->type = FXE_SWIRL_DEG; v->prm[0] = 35; v->prm[1] = 1.1;
        } else if (!strcmp(plug, "ef36937c-ed89-4587-a052-a51f966da593")) {
            v->type = FXE_ECHO; v->prm[0] = 5; v->prm[1] = 0.5;
        } else if (!strcmp(plug, "58fa9b1f-2c60-4cdf-b68f-1da10f18e199")) {
            v->type = FXE_SHAKE; v->prm[0] = 12; v->prm[1] = 9;
        } else if (!strcmp(plug, "11c9191d-d44c-4fe9-85bb-3fe627bb4661")) {
            v->type = FXE_LINEARBLUR; v->angle = 0; v->amount = 0.035;
        } else if (!strcmp(plug, "26367f65-7462-453a-b16f-f3a90e9d5969")) {
            v->type = FXE_RADIALBLUR; v->amount = 0.18; v->cx = v->cy = 0.5;
        } else if (!strcmp(plug, "c6001e1f-0dbf-456b-a844-e17efd873b67")) {
            v->type = FXE_WAVE;
            v->prm[0] = 6; v->prm[1] = 6; v->prm[2] = 0.018; v->prm[3] = 0.018; v->prm[4] = 0; v->prm[5] = 0;
        } else if (!strcmp(plug, "2246e033-7543-42b7-ae6c-af60237216fa")) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = FXE_VIGNETTE;
            v->prm[0] = 0.65; v->prm[1] = 0.8; v->prm[2] = 0.5; v->prm[3] = 0.5; v->prm[4] = 0.5;
            if (pp && pl >= 10 * 8) {
                double x = rdd(pp + 9 * 8);
                if (x >= 0 && x <= 1) v->prm[0] = x;
            }
        } else if (!strcmp(plug, FX_INVERT)) {
            v->type = VFX_INVERT;
            v->amount = dxt_param(b, bl, 1.0);
            if (v->amount <= 0) v->amount = 1.0;
        } else if (!strcmp(plug, FX_BW)) {
            v->type = VFX_GRAYSCALE;
            v->amount = dxt_param(b, bl, 1.0);
        } else if (!strcmp(plug, FX_CHANBLEND)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            if (pp && pl >= 20 * 8) {
                v->type = VFX_MATRIX;
                for (int o = 0; o < 3; o++) {
                    double row[4], sum = 0;
                    for (int in = 0; in < 4; in++) {
                        double w = rdd(pp + (size_t)(o * 5 + in) * 8);
                        row[in] = w > -16 && w < 16 ? w : 0;
                        sum += row[in];
                    }
                    double norm = sum > 1 ? sum : 1;
                    for (int in = 0; in < 3; in++) v->mtx[o * 4 + in] = (float)(row[in] / norm);
                    v->mtx[o * 4 + 3] = (float)(row[3] / norm);
                }
            } else v->type = VFX_UNKNOWN;
        } else if (!strcmp(plug, FX_COOKIE)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 60) {
                double *q = v->prm;
                q[0] = rdf(pp + 56); q[1] = 0; q[2] = 0;
                q[3] = (float)rd32(pp + 36); q[4] = (float)rd32(pp + 40);
                q[5] = rdf(pp); q[6] = rdf(pp + 4);
                v->ip[0] = (int)rd32(pp + 44); v->ip[1] = rd32(pp + 52) ? 0 : 1;
                if (q[3] < 1 || q[3] > 100) q[3] = 1;
                if (q[4] < 1 || q[4] > 100) q[4] = 1;
                if (v->ip[0] < 0 || v->ip[0] > 6) v->ip[0] = 0;
                if (q[0] >= 0 && q[0] <= 10) v->type = VFX_COOKIE;
            }
        } else if (!strcmp(plug, FX_GBLUR)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 32) {
                double h = rdd(pp), vv = rdd(pp + 24);
                if (h >= 0 && h <= 10 && vv >= 0 && vv <= 10) {
                    v->orig_type = VFX_GAUSSBLUR;
                    v->type = h > 0 || vv > 0 ? VFX_GAUSSBLUR : VFX_NOOP;
                    v->amount = h; v->prm[1] = vv;
                }
            }
        } else if (!strcmp(plug, FX_THRESH)) {
            size_t q = poff;
            float t = q + 4 <= bl ? rdf(b + q) : 0.5f;
            for (size_t k = q + 4; k + 8 <= bl; k += 4) if (rd32(b + k) == 4) { float x = rdf(b + k + 4); if (x >= 0 && x <= 1) t = x; }
            v->type = VFX_THRESHOLD;
            v->amount = t >= 0 && t <= 1 ? t : 0.5;
        } else if (!strcmp(plug, FX_DEFORM) || !strcmp(plug, FX_SWIRL) || !strcmp(plug, FX_WAVE)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            int deform = !strcmp(plug, FX_DEFORM), swirl = !strcmp(plug, FX_SWIRL);
            int need = deform ? 14 : swirl ? 5 : 6;
            v->type = VFX_UNKNOWN;
            if (pp && pl >= (size_t)need * 8) {
                int ok = 1;
                for (int k = 0; k < need; k++) {
                    double x = deform && k == 1 ? (double)rd32(pp + 8) : rdd(pp + (size_t)k * 8);
                    /* Deform's value 3 is a pair of 32-bit flags in several Vegas 15/17 files;
                     * read as a double it is garbage and the whole preset would be dropped. */
                    if (deform && k == 3) x = 0;
                    if (!(x > -1000 && x < 1000)) ok = 0;
                    v->prm[k] = x;
                }
                if (ok) {
                    v->orig_type = deform ? VFX_DEFORM : swirl ? VFX_SWIRL : VFX_WAVE;
                    v->type = deform ? VFX_DEFORM : swirl ? VFX_SWIRL : VFX_WAVE;
                    int zero = 1;
                    if (deform) { if (v->prm[0] == 0) zero = 1; else for (int k = 4; k < 14; k++) if (v->prm[k] != 0) zero = 0; }
                    else if (swirl) zero = v->prm[0] == 0;
                    else {
                        double old[6];
                        for (int k = 0; k < 6; k++) old[k] = v->prm[k];
                        v->prm[0] = 0; v->prm[1] = old[0]; v->prm[2] = old[2]; v->prm[3] = old[4];
                        v->prm[4] = 0; v->prm[5] = old[1]; v->prm[6] = old[3]; v->prm[7] = old[5];
                        v->prm[8] = 0; v->prm[9] = 0;
                        zero = (v->prm[2] == 0 || v->prm[1] == 0) && (v->prm[6] == 0 || v->prm[5] == 0);
                    }
                    if (zero) v->type = VFX_NOOP;
                }
            }
        } else if (!strcmp(plug, FX_PINCH)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 40) {
                double a = rdd(pp), cx = rdd(pp + 8), cy = rdd(pp + 16), sx = rdd(pp + 24), sy = rdd(pp + 32);
                if (a >= -10 && a <= 10 && fabs(cx) < 100 && fabs(cy) < 100 && fabs(sx) < 100 && fabs(sy) < 100) {
                    v->orig_type = VFX_PINCH;
                    v->type = a == 0 ? VFX_NOOP : VFX_PINCH;
                    v->prm[0] = a; v->prm[1] = 0.5 + 0.5 * cx; v->prm[2] = 0.5 - 0.5 * cy;
                    v->prm[3] = sx; v->prm[4] = sy;
                }
            }
        } else if (!strcmp(plug, FX_HSL_DXT)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 24) {
                double h = rdd(pp), sa = rdd(pp + 8), lu = rdd(pp + 16);
                if (h > -100 && h < 100 && sa >= 0 && sa < 100 && lu >= 0 && lu < 100) {
                    v->type = VFX_HSL; v->hue = h; v->sat = sa; v->lum = lu;
                    v->orig_type = VFX_HSL;
                    if (fabs(h) < 1e-9 && fabs(sa - 1) < 1e-9 && fabs(lu - 1) < 1e-9) v->type = VFX_NOOP;
                }
            }
        } else if (!strcmp(plug, FX_LINBLUR8)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_LINEARBLUR;
            v->angle = 0; v->amount = 0.05;
            if (pp && pl >= 16) {
                double a = rdd(pp), am = rdd(pp + 8);
                if (a > -1000 && a < 1000) v->angle = a;
                if (am >= 0 && am <= 1) v->amount = am;
            }
        } else if (!strcmp(plug, FX_GRADMAP)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            uint32_t ns = pp && pl >= 0x10 ? rd32(pp + 0x0c) : 0;
            if (ns >= 1 && ns <= 8 && 0x10 + (size_t)ns * 0x20 <= pl) {
                v->type = VFX_GRADIENT;
                double amt = rdd(pp);
                v->amount = amt >= 0 && amt <= 1 ? amt : 1.0;
                v->ip[0] = (int)rd32(pp + 8);
                v->nstops = (int)ns;
                for (uint32_t i = 0; i < ns; i++) {
                    const uint8_t *st = pp + 0x10 + i * 0x20;
                    double pos = rdd(st + 16);
                    v->stop_pos[i] = pos >= 0 && pos <= 1 ? pos : (double)i / (ns > 1 ? ns - 1 : 1);
                    for (int c = 0; c < 3; c++) {
                        float x = rdf(st + 8 - c * 4);
                        v->stop_rgb[i][c] = x < 0 ? 0 : x > 1 ? 1 : x;
                    }
                    float aa = rdf(st + 12);
                    v->stop_a[i] = aa < 0 ? 0 : aa > 1 ? 1 : aa;
                }
                for (int i = 1; i < v->nstops; i++)
                    for (int j = i; j > 0 && v->stop_pos[j] < v->stop_pos[j - 1]; j--) {
                        double tp = v->stop_pos[j]; v->stop_pos[j] = v->stop_pos[j - 1]; v->stop_pos[j - 1] = tp;
                        for (int c = 0; c < 3; c++) { double t = v->stop_rgb[j][c]; v->stop_rgb[j][c] = v->stop_rgb[j - 1][c]; v->stop_rgb[j - 1][c] = t; }
                    }
            } else v->type = VFX_UNKNOWN;
        } else if (!strcmp(plug, FX_TV)) {
            v->type = FXE_TV;
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->prm[0] = 1;
            if (pp && pl >= 64) for (int i = 0; i < 8; i++) v->prm[i] = rdd(pp + i * 8);
        } else if (ci_contains(preset, "flip") || strstr(preset, "Flip")) {
            v->type = FXE_FLIP;
            v->prm[0] = (ci_contains(preset, "vertical") ? 2 : 0) | (ci_contains(preset, "horizontal") ? 1 : 0);
            if (v->prm[0] == 0) v->prm[0] = 1;
        } else {
            v->type = VFX_UNKNOWN;
        }
        snprintf(v->name, sizeof v->name, "%s%s%.8s", preset, *preset ? " " : "", plug);
    }
    if (!isfinite(v->amount)) v->amount = 1;
    if (v->amount < 0) v->amount = 0;
    if (v->amount > 1) v->amount = 1;
    /* "Reset to None" is only a preset label; the stored parameters are the real
     * effect state and may still describe an active effect (localized/backported projects). */
    if (ci_contains(v->preset, "reset to none") && v->type == VFX_UNKNOWN) {
        v->orig_type = VFX_UNKNOWN;
        v->type = VFX_NOOP;
    }
    for (int i = 0; i < 24; i++) if (!isfinite(v->prm[i]) || fabs(v->prm[i]) < 1e-12) v->prm[i] = 0;
    for (int i = 0; i < 12; i++) if (!isfinite(v->mtx[i]) || fabs(v->mtx[i]) < 1e-12) v->mtx[i] = 0;
    for (int i = 0; i < v->nstops; i++) {
        if (!isfinite(v->stop_pos[i])) v->stop_pos[i] = 0;
        for (int c = 0; c < 3; c++) if (!isfinite(v->stop_rgb[i][c])) v->stop_rgb[i][c] = 0;
        if (!isfinite(v->stop_a[i])) v->stop_a[i] = 1;
        if (v->stop_a[i] < 0) v->stop_a[i] = 0;
        if (v->stop_a[i] > 1) v->stop_a[i] = 1;
    }
}

/* Audio plug-in chain: find custom VST effects and decode the preset state VEGAS saved
 * in the b66a95ce chunk. Two layouts are used:
 *   CcnK + BE32 length + FxCk + ...  (preset name + big-endian parameter values)
 *   CcnK + BE32 length + FPCh + ...  (preset name + VST program chunk)
 */
static uint32_t rd32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static float rdfloatbe(const uint8_t *p)
{
    uint32_t u = rd32be(p);
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

static void b64_encode(const uint8_t *in, size_t n, char *out, size_t os)
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n && o + 4 < os; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        int left = (int)(n - i);
        if (left > 1) v |= (uint32_t)in[i + 1] << 8;
        if (left > 2) v |= in[i + 2];
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = left > 1 ? tab[(v >> 6) & 63] : '=';
        out[o++] = left > 2 ? tab[v & 63] : '=';
    }
    if (os) out[o < os ? o : os - 1] = 0;
}

static void state_preset_name(const uint8_t *blk, size_t blen, char *out, size_t n)
{
    size_t k = 0;
    for (size_t i = 20; i < blen && i < 48 && blk[i] && k + 1 < n; i++)
        if (blk[i] >= 0x20 && blk[i] < 0x7f) out[k++] = (char)blk[i];
    out[k] = 0;
}

static void vst_extract_names(const uint8_t *b, size_t bl, VEv *e)
{
    for (size_t q = 0; q + 20 < bl; q += 2) {
        uint32_t n = rd32(b + q);
        if (n < 4 || n > 512 || (n & 1) || q + 4 + n + 16 > bl) continue;
        char name[128];
        u16_to_utf8(b + q + 4, n, name, sizeof name);
        if (!name[0] || !strcmp(name, "Empty Graph")) continue;
        int good = 1;
        for (const char *p = name; *p; p++)
            if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7e) { good = 0; break; }
        if (!good) continue;
        char guid[37];
        guid_str(b + q + 4 + n, guid);
        size_t gl = strlen(guid);
        if (gl < 12 || strcmp(guid + gl - 12, "0007e95d36fa")) continue;

        size_t after = q + 4 + n + 16;
        char preset[64] = "", set[1024] = "", chunk[4096] = "";
        if (after + 8 <= bl) {
            uint32_t size1 = rd32(b + after);
            const uint8_t *state = b + after + 8;
            const uint8_t *blk = state;
            size_t blen = size1;
            if (size1 >= 8 && after + 8 + (size_t)size1 <= bl &&
                !memcmp(state, "CcnK", 4)) {
                blk = state + 8;
                blen = (size_t)size1 - 8;
            }
            if (blen >= 52 && !memcmp(blk, "FxCk", 4)) {
                uint32_t pc = rd32be(blk + 16);
                if (pc <= 4096 && 48 + (size_t)pc * 4 <= blen) {
                    state_preset_name(blk, blen, preset, sizeof preset);
                    size_t o = 0;
                    for (uint32_t i = 0; i < pc && o + 24 < sizeof set; i++) {
                        int w = snprintf(set + o, sizeof set - o, "%s%u=%.9g", i ? ";" : "", i,
                                         rdfloatbe(blk + 48 + (size_t)i * 4));
                        if (w <= 0) break;
                        o += (size_t)w;
                    }
                }
            } else if (blen >= 56 && !memcmp(blk, "FPCh", 4)) {
                uint32_t pc = rd32be(blk + 16);
                uint32_t cs = rd32be(blk + 48);
                (void)pc;
                if (cs > 0 && cs <= 3000 && 52 + (size_t)cs <= blen) {
                    state_preset_name(blk, blen, preset, sizeof preset);
                    b64_encode(blk + 52, cs, chunk, sizeof chunk);
                }
            }
        }

        int dup = 0;
        for (int i = 0; i < e->nvstfx; i++)
            if (!strcmp(e->vstfx[i], name) && !strcmp(e->vstpreset[i], preset) &&
                !strcmp(e->vstset[i], set) && !strcmp(e->vstchunk[i], chunk))
                dup = 1;
        if (!dup && e->nvstfx < 8) {
            int i = e->nvstfx++;
            snprintf(e->vstfx[i], sizeof e->vstfx[0], "%s", name);
            snprintf(e->vstpreset[i], sizeof e->vstpreset[0], "%s", preset);
            snprintf(e->vstset[i], sizeof e->vstset[0], "%s", set);
            snprintf(e->vstchunk[i], sizeof e->vstchunk[0], "%s", chunk);
        }
    }
}

static void parse_afx_chain_tved(const uint8_t *b, size_t bl, VEv *e)
{
    static const char *PITCH_GUID = "ed1b4100-93be-11d0-aebc-00a0c9053912";
    vst_extract_names(b, bl, e);
    for (size_t i = 0; i + 24 <= bl; i++) {
        if (rd32(b + i + 16) != 0) continue;
        uint32_t nl = rd32(b + i + 20);
        if (nl < 4 || nl > 512 || (nl & 1)) continue;
        size_t j = i + 24 + nl;
        if (j + 24 > bl || memcmp(b + i, b + j, 16)) continue;
        if (!memcmp(b + i, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16)) continue;
        uint32_t n1 = rd32(b + j + 16), n2 = rd32(b + j + 20);
        if (n1 != n2 || n1 < 16 || j + 24 + n1 > bl) continue;
        const uint8_t *data = b + j + 24 + 16;
        size_t dl = n1 - 16;
        char clsid[37];
        guid_str(b + i, clsid);
        char name[256];
        u16_to_utf8(b + i + 24, nl, name, sizeof name);
        int is_pitch = !strcmp(clsid, PITCH_GUID) || ci_contains(name, "pitch shift");
        if (is_pitch && dl >= 0x20) {
            int32_t semis = (int32_t)rd32(data), cents = (int32_t)rd32(data + 4);
            double ratio = rdd(data + 0x18), from_int = semis + cents / 100.0;
            if (ratio > 0.01 && ratio < 100) {
                double from_ratio = 12.0 * log2(ratio);
                e->afx_pitch = fabs(from_ratio - from_int) < 0.05 ? from_int : from_ratio;
            } else e->afx_pitch = from_int;
            e->afx_preserve = rd32(data + 0x0c) != 0;
            e->has_afx_pitch = fabs(e->afx_pitch) > 1e-6;
        }
        i = j + 24 + n1 - 1;
    }
}

/* iterate the chunks directly inside [off, end) */
typedef int (*chunk_fn)(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx);
static void kids(Veg *V, size_t off, size_t end, chunk_fn fn, void *ctx)
{
    while (off + 24 <= end) {
        uint64_t sz = rd64(V->d + off + 16);
        if (sz < 24 || off + sz > end) break;
        char g[37];
        guid_str(V->d + off, g);
        int isl = !memcmp(V->d + off, "riff", 4) || !memcmp(V->d + off, "list", 4);
        if (fn(V, g, off, (size_t)sz, isl, ctx)) return;
        off += (size_t)((sz + 7) & ~(uint64_t)7);
    }
}

/* ---- tracks */
typedef struct { size_t o[512], sz[512]; int n; } TrackList;
static int first_kid_is_track(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx)
{
    (void)V; (void)o; (void)sz; (void)isl;
    *(int *)ctx = !strcmp(g, G_TRACK);
    return 1;   /* only the first child */
}
static int find_tracks_cb(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx);
static void find_tracks(Veg *V, size_t off, size_t end, TrackList *T) { kids(V, off, end, find_tracks_cb, T); }
static int find_tracks_cb(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx)
{
    (void)g;
    TrackList *T = ctx;
    if (!isl) return 0;
    int is = 0;
    kids(V, o + 40, o + sz, first_kid_is_track, &is);
    if (is) { if (T->n < 512) { T->o[T->n] = o; T->sz[T->n] = sz; T->n++; } }
    else find_tracks(V, o + 40, o + sz, T);
    return 0;
}

/* ---- events inside one track */
typedef struct { int ti; size_t lo, hi; } CollectCtx;
static int collect_cb(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx);
static void pitch_add(Veg *V, double pitch)
{
    if (V->npitch >= V->cap_pitch) {
        int nc = V->cap_pitch ? V->cap_pitch * 2 : 64;
        V->pitch_values = xrealloc(V->pitch_values, sizeof(double) * (size_t)nc);
        V->cap_pitch = nc;
    }
    V->pitch_values[V->npitch++] = pitch;
}

static void collect(Veg *V, size_t off, size_t end, int ti)
{
    CollectCtx c = { ti, off, end };
    kids(V, off, end, collect_cb, &c);
}
static int collect_cb(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx)
{
    CollectCtx *C = ctx;
    const uint8_t *b = V->d + o + 24;
    size_t bl = sz - 24;

    /* Global pitch-only pass */
    if (C->ti < 0) {
        if (!strcmp(g, G_PITCH) && !isl && bl == 40) {
            double pitch = rdd(b + 20);
            if (isfinite(pitch) && pitch >= -100.0 && pitch <= 100.0)
                pitch_add(V, round(pitch * 100.0) / 100.0);
        }
        if (isl) collect(V, o + 40, o + sz, -1);
        return 0;
    }

    VEv *cur = V->cur >= 0 ? &V->ev[V->cur] : NULL;
    if (!strcmp(g, G_EVENT) && bl >= 72) {
        V->ev = xrealloc(V->ev, sizeof(VEv) * (size_t)(V->nev + 1));
        VEv *e = &V->ev[V->nev];
        memset(e, 0, sizeof *e);
        e->track = C->ti; e->gen = -1; e->seq = V->nev;
        e->start = (double)rd64(b + 16) / V->tu;
        e->length = (double)rd64(b + 24) / V->tu;
        e->rate = rdd(b + 40);
        e->level = 1;
        e->kind = b[71] == 0x20 ? 0 : b[71] == 0x30 ? 1 : 2;
        e->fade_in_curve = e->fade_out_curve = e->kind == 1 ? 4 : 1;
        {
            /* two event layouts: 184-byte chunks and 160-byte ones with the fields 8 bytes earlier */
            int sh = bl >= 0xb8 ? 0 : 8;
            if (bl >= (size_t)(0x70 - sh)) {
                float lv = rdf(b + 0x6c - sh);
                if (lv >= 0 && lv <= 16) e->level = lv;
            }
            if (bl >= (size_t)(0x7c - sh)) {
                int ci = (int32_t)rd32(b + 0x74 - sh), co = (int32_t)rd32(b + 0x78 - sh);
                if (ci == 1 || ci == 2 || ci == -2 || ci == 4 || ci == -4) e->fade_in_curve = ci;
                if (co == 1 || co == 2 || co == -2 || co == 4 || co == -4) e->fade_out_curve = co;
            }
            if (bl >= (size_t)(0x98 - sh) && (e->kind == 0 || e->kind == 1)) {
                e->fade_in = (double)rd64(b + 0x88 - sh) / V->tu;
                e->fade_out = (double)rd64(b + 0x90 - sh) / V->tu;
                if (e->fade_in > e->length) e->fade_in = e->length;
                if (e->fade_out > e->length) e->fade_out = e->length;
            }
        }
        V->cur = V->nev++;
        V->scope_lo = C->lo; V->scope_hi = C->hi; V->have_scope = 1;
    } else if (!strcmp(g, G_TAKE) && cur && bl >= 42) {
        cur->offset = (double)rd64(b + 16) / V->tu;
        cur->media_id = rd32(b + 36); cur->has_mid = 1;
        u16_to_utf8(b + 42, bl - 42, cur->name, sizeof cur->name);
        rstrip_ws(cur->name);
        if (ci_contains(cur->name, "(reversed)")) cur->reversed = 1;
    } else if (!strcmp(g, G_PITCH) && cur && bl == 240) {
        double r = rdd(b + 206);
        if (r > 0.01 && r < 100) { cur->pitch = round(12 * log2(r) * 100) / 100; cur->has_pitch = cur->pitch != 0; }
    } else if (!strncmp(g, "b66a95ce", 8) && cur && V->have_scope && o >= V->scope_lo && o < V->scope_hi) {
        parse_afx_chain_tved(b, bl, cur);
    } else if (!strncmp(g, "884bacff", 8) && cur) {
        /* Pan/Crop keyframes ("POSK"): time, then w h cx cy rot; the window is in the source's pixels */
        int n = 0;
        VKey k[64];
        for (size_t p = 0; p + 8 <= bl && n < 64; ) {
            const uint8_t *hit = mem_find(b + p, bl - p, (const uint8_t *)"POSK", 4);
            if (!hit) break;
            size_t q = (size_t)(hit - b);
            if (q + 8 > bl) break;
            uint32_t s2 = rd32(b + q + 4);
            const uint8_t *pl = b + q + 8;
            size_t avail = bl - q - 8;
            if (s2 >= 80 && avail >= 80) {
                k[n].t = (double)(int64_t)rd64(pl) / V->tu;
                k[n].w = rdd(pl + 20); k[n].h = rdd(pl + 28); k[n].cx = rdd(pl + 36); k[n].cy = rdd(pl + 44);
                k[n].rot = rdd(pl + 52);
                n++;
            }
            p = q + 4;
        }
        if (n) {
            free(cur->pc);
            cur->pc = malloc(sizeof(VKey) * (size_t)n);
            memcpy(cur->pc, k, sizeof(VKey) * (size_t)n);
            cur->npc = n;
            if (bl >= 72) {
                uint32_t fw = rd32(b + 64), fh = rd32(b + 68);
                if (fw >= 16 && fw <= 16384 && fh >= 16 && fh <= 16384) { cur->pcw = (int)fw; cur->pch = (int)fh; }
            }
        }
    } else if (!strncmp(g, "1af0e4e6", 8) && bl >= 0x20) {
        int in_event = cur && V->have_scope && o >= V->scope_lo && o < V->scope_hi;
        VFx f;
        parse_vfx_one(b, bl, &f);
        if (in_event) {
            cur->fx = xrealloc(cur->fx, sizeof(VFx) * (size_t)(cur->nfx + 1));
            cur->fx[cur->nfx++] = f;
        } else if (C->ti >= 0 && C->ti < 512) {
            V->tfx[C->ti] = xrealloc(V->tfx[C->ti], sizeof(VFx) * (size_t)(V->ntfx[C->ti] + 1));
            V->tfx[C->ti][V->ntfx[C->ti]++] = f;
        }
    } else if (!strncmp(g, "69d46c29", 8) && bl >= 0x84 && C->ti < 512) {
        VComp *cp = &V->comp[C->ti];
        cp->has = 1; cp->a = rd32(b + 0x60); cp->b = (int)rd32(b + 0x64); cp->plug = cp->b == -1;
        double lv = rdf(b + 0x68);   /* video track Level (opacity) */
        if (lv >= 0 && lv <= 1) { cp->level = lv; cp->level_has = 1; }
    } else if (!strncmp(g, "69d46c27", 8) && bl >= 0x10 && C->ti < 512) {
        VComp *cp = &V->comp[C->ti];
        double vol = rdf(b + 0x0c);  /* audio track volume, linear gain */
        if (vol >= 0 && vol <= 4.5) { cp->avolume = vol; cp->avolume_has = 1; }
    } else if (!strncmp(g, "cd6915d8", 8) && bl >= 136 && C->ti < 512) {
        VTm *t = &V->tm[C->ti];
        t->has = 1; t->x = rdd(b + 88); t->y = rdd(b + 96); t->w = rdd(b + 120); t->h = rdd(b + 128);
        if (bl >= 0x1d0) {
            double sx = rdd(b + 0x138), sy = rdd(b + 0x140), blur = rdd(b + 0x1c8);
            if (isfinite(sx) && isfinite(sy) && isfinite(blur) &&
                fabs(sx) < 4 && fabs(sy) < 4 && blur >= 0 && blur < 4 &&
                (fabs(sx) > 1e-6 || fabs(sy) > 1e-6 || blur > 1e-6)) {
                t->shadow = 1;
                t->sh_dx = sx; t->sh_dy = sy; t->sh_blur = blur; t->sh_op = 0.6;
            }
        }
    }
    if (isl) collect(V, o + 40, o + sz, C->ti);
    return 0;
}

/* ---- media pool: generators */
static void rtf_text(const char *rtf, VGen *g)
{
    const char *fs = strstr(rtf, "\\fs");
    g->size = 56;
    const char *body = rtf;
    if (fs && isdigit((unsigned char)fs[3])) {
        g->size = atoi(fs + 3);
        body = fs + 3;
        while (isdigit((unsigned char)*body)) body++;
        if (*body == ' ' || *body == '\t' || *body == '\r' || *body == '\n') body++;
    }
    Str out = {0}, line = {0};
    for (const char *p = body; *p; ) {
        if (*p == '\\' && !strncmp(p, "\\par", 4) && !isalpha((unsigned char)p[4])) {
            rstrip_ws(line.s ? line.s : (char *)"");
            if (line.s && line.s[0]) { if (out.n) sa(&out, "\n"); sa(&out, "%s", line.s); }
            sfree(&line);
            p += 4;
            if (*p == ' ') p++;
            continue;
        }
        if (*p == '\\' && p[1] == '\'' && isxdigit((unsigned char)p[2]) && isxdigit((unsigned char)p[3])) {
            char hx[3] = {p[2], p[3], 0};
            int v = (int)strtol(hx, NULL, 16);
            sa(&line, "%c", v < 128 ? v : '?');
            p += 4; continue;
        }
        if (*p == '\\' && p[1] == 'u' && (isdigit((unsigned char)p[2]) || p[2] == '-')) {
            long v = strtol(p + 2, (char **)&p, 10);
            if (*p == '?') p++;
            uint8_t u[2] = {(uint8_t)(v & 255), (uint8_t)((v >> 8) & 255)};
            char tmp[8];
            u16_to_utf8(u, 2, tmp, sizeof tmp);
            sa(&line, "%s", tmp);
            continue;
        }
        if (*p == '\\' && isalpha((unsigned char)p[1])) {      /* control word */
            p++;
            while (isalpha((unsigned char)*p)) p++;
            if (*p == '-') p++;
            while (isdigit((unsigned char)*p)) p++;
            if (*p == ' ') p++;
            continue;
        }
        if (*p == '{' || *p == '}' || *p == '\r' || *p == '\n') { p++; continue; }
        sa(&line, "%c", *p++);
    }
    if (line.s) { rstrip_ws(line.s); if (line.s[0]) { if (out.n) sa(&out, "\n"); sa(&out, "%s", line.s); } }
    snprintf(g->text, sizeof g->text, "%s", out.s ? out.s : "");
    sfree(&out); sfree(&line);
}

static void rtf_font(const char *rtf, char *out, size_t n)
{
    out[0] = 0;
    const char *ft = strstr(rtf, "\\fonttbl");
    if (!ft) return;
    const char *p = strstr(ft, "\\fcharset");
    if (p) {
        p += 9;
        while (isdigit((unsigned char)*p)) p++;
        while (*p == ' ' || *p == '\t') p++;
    } else {
        p = strstr(ft, "{\\f0");
        if (!p) return;
        p += 4;
        while (*p && *p != ' ' && *p != '\\' && *p != ';') p++;
        while (*p == ' ' || *p == '\t') p++;
    }
    const char *e = p;
    while (*e && *e != ';' && *e != '}' && *e != '\\') e++;
    while (e > p && (e[-1] == ' ' || e[-1] == '\t')) e--;
    size_t len = (size_t)(e - p);
    if (len >= n) len = n - 1;
    memcpy(out, p, len);
    out[len] = 0;
}

static int rtf_align(const char *rtf)
{
    if (strstr(rtf, "\\ql")) return 1;
    if (strstr(rtf, "\\qr")) return 2;
    return 0;
}

static int media_cb(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx);
static int media_cb(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx)
{
    (void)ctx;
    if (!strcmp(g, G_MEDIA)) {
        const uint8_t *b = V->d + o + 24;
        size_t bl = sz - 24;
        const uint8_t *m = mem_find(b, bl, MEDIA_ID_MARK, 12);
        if (m && bl >= 0x200 && (size_t)(m - b) + 16 <= bl) {
            VGen G;
            memset(&G, 0, sizeof G);
            G.id = rd32(m + 12);
            const uint8_t *ns = mem_find_u16_last(b, bl, NEW_SOLID_ID);
            if (!ns) ns = mem_find_u16_last(b, bl, OLD_SOLID_ID);
            if (mem_find(b, bl, SOLID_GEN, 16)) {
                const uint8_t *j = mem_find(b, bl, PRESET_MARK, 12);
                if (j && (size_t)(j - b) + 16 <= bl) {
                    uint32_t n = rd32(j + 12);
                    if ((size_t)(j - b) + 32 + n <= bl) {
                        u16_to_utf8(j + 16, n, G.name, sizeof G.name);
                        double bb = rdf(j + 16 + n), gg = rdf(j + 20 + n), rr = rdf(j + 24 + n), aa = rdf(j + 28 + n);
                        G.rgba[0] = rr; G.rgba[1] = gg; G.rgba[2] = bb; G.rgba[3] = aa; G.type = 1;
                    }
                }
            } else if (ns) {
                /* VEGAS 15+ represents the solid colour generator as an OFX media
                 * source: {Svfx:...:solidcolor}, then a preset name and Colour. */
                size_t off = (size_t)(ns - b);
                if (off >= 8) {
                    uint32_t idl = rd32(ns - 8), prl = rd32(ns - 4);
                    if (idl < 512 && prl < 512 && off + idl + prl + 8 <= bl) {
                        size_t q = off + idl + prl;
                        uint32_t cnt = rd32(b + q + 4);
                        q += 8;
                        for (uint32_t k = 0; k < cnt && q + 8 <= bl; k++) {
                            uint32_t vs = rd32(b + q), nl = rd32(b + q + 4);
                            if (nl > 256 || vs > 4096 || q + 8 + nl + vs > bl) break;
                            char pname[64];
                            u16_to_utf8(b + q + 8, nl, pname, sizeof pname);
                            if (ci_contains(pname, "color") && vs >= 32) {
                                G.rgba[0] = rdd(b + q + 8 + nl);
                                G.rgba[1] = rdd(b + q + 16 + nl);
                                G.rgba[2] = rdd(b + q + 24 + nl);
                                G.rgba[3] = rdd(b + q + 32 + nl);
                                G.type = 1;
                                snprintf(G.name, sizeof G.name, "VEGAS Solid Color");
                            }
                            q += 8 + nl + vs;
                        }
                    }
                }
            } else if (mem_find_u16_last(b, bl, LIGHTFLARE_ID)) {
                G.type = 5;
                snprintf(G.name, sizeof G.name, "HitFilm Light Flares");
            } else if (mem_find_u16_last(b, bl, GRADIENT_ID)) {
                G.type = 4;
                snprintf(G.name, sizeof G.name, "Sony Color Gradient");
                G.grad_n = 2;
                G.grad_pos[0] = 0; G.grad_pos[1] = 1;
                G.grad_rgb[0][0] = G.grad_rgb[0][1] = G.grad_rgb[0][2] = 0;
                G.grad_rgb[1][0] = G.grad_rgb[1][1] = G.grad_rgb[1][2] = 1;
                if (mem_find_u16_last(b, bl, "Linear Red, Green and Blue")) {
                    G.grad_n = 3;
                    G.grad_pos[1] = 0.5;
                    G.grad_rgb[0][0] = 1; G.grad_rgb[0][1] = G.grad_rgb[0][2] = 0;
                    G.grad_rgb[1][0] = 0; G.grad_rgb[1][1] = 1; G.grad_rgb[1][2] = 0;
                    G.grad_rgb[2][0] = 0; G.grad_rgb[2][1] = 0; G.grad_rgb[2][2] = 1;
                }
            } else if (mem_find(b, bl, TEXT_GEN, 16)) {
                const uint8_t *j = mem_find(b, bl, (const uint8_t *)"{\\rtf", 5);
                if (j) {
                    size_t k = (size_t)(j - b), e = k;
                    while (e < bl && b[e]) e++;
                    char *rtf = malloc(e - k + 1);
                    memcpy(rtf, j, e - k); rtf[e - k] = 0;
                    rtf_text(rtf, &G);
                    rtf_font(rtf, G.font, sizeof G.font);
                    G.align = rtf_align(rtf);
                    free(rtf);
                    if (k >= 0x24) {
                        double px = rdd(b + k - 0x24), py = rdd(b + k - 0x14);
                        if (isfinite(px) && isfinite(py) && px >= -2 && px <= 2 && py >= -2 && py <= 2) {
                            G.px = px; G.py = py; G.has_pos = 1;
                        }
                    }
                    G.type = 2;
                }
            } else if (mem_find(b, bl, NOISE_NAME, 6)) G.type = 3;
            if (G.type) {
                V->gen = xrealloc(V->gen, sizeof(VGen) * (size_t)(V->ngen + 1));
                V->gen[V->ngen++] = G;
            }
        }
    }
    if (isl) kids(V, o + 40, o + sz, media_cb, NULL);
    return 0;
}

/* ---- media paths: drive-letter paths found in ASCII / UTF-16 text runs */
static const char *MEDIA_EXTS[] = {"mp4", "mov", "mkv", "avi", "wmv", "m4v", "mpg", "mpeg", "mts", "m2ts", "wav", "mp3",
                                   "m4a", "aac", "flac", "ogg", "wma", "png", "jpg", "jpeg", "bmp", "gif", NULL};
static void add_media(Veg *V, const char *path)
{
    const char *base = strrchr(path, '\\');
    base = base ? base + 1 : path;
    char stem[512];
    snprintf(stem, sizeof stem, "%.511s", base);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = 0;
    for (int i = 0; i < V->nmedia; i++) if (!strcmp(V->mname[i], stem)) return;   /* first one wins */
    V->mname = xrealloc(V->mname, sizeof *V->mname * (size_t)(V->nmedia + 1));
    V->mpath = xrealloc(V->mpath, sizeof *V->mpath * (size_t)(V->nmedia + 1));
    snprintf(V->mname[V->nmedia], 512, "%s", stem);
    snprintf(V->mpath[V->nmedia], 2048, "%s", path);
    V->nmedia++;
}
static void paths_in(Veg *V, const char *s)
{
    size_t n = strlen(s);
    for (size_t i = 0; i + 3 < n; i++) {
        if (!isalpha((unsigned char)s[i]) || s[i + 1] != ':' || s[i + 2] != '\\') continue;
        for (size_t j = i + 3; j < n; j++) {     /* shortest match ending in .ext */
            if (s[j] != '.') continue;
            for (int x = 0; MEDIA_EXTS[x]; x++) {
                size_t L = strlen(MEDIA_EXTS[x]);
                if (j + 1 + L <= n && !strncasecmp(s + j + 1, MEDIA_EXTS[x], L)) {
                    char path[2048];
                    snprintf(path, sizeof path, "%.*s", (int)(j + 1 + L - i), s + i);
                    add_media(V, path);
                    i = j + L;
                    goto next;
                }
            }
        }
        next:;
    }
}
static int u16_allowed(uint32_t c) { return (c >= 0x20 && c <= 0x7e) || (c >= 0x3000 && c <= 0x9fff) || (c >= 0xff01 && c <= 0xff5e); }
static void scan_media_paths(Veg *V)
{
    /* ASCII runs first, then UTF-16 at both byte phases (the old importer's order) */
    for (size_t i = 0; i < V->n; ) {
        size_t j = i;
        while (j < V->n && V->d[j] >= 0x20 && V->d[j] <= 0x7e) j++;
        if (j - i >= 4) {
            char *s = malloc(j - i + 1);
            memcpy(s, V->d + i, j - i); s[j - i] = 0;
            if (strstr(s, ":\\")) paths_in(V, s);
            free(s);
        }
        i = j + 1;
    }
    for (int ph = 0; ph < 2; ph++) {
        for (size_t i = (size_t)ph; i + 1 < V->n; ) {
            size_t j = i;
            while (j + 1 < V->n && u16_allowed((uint32_t)V->d[j] | (uint32_t)V->d[j + 1] << 8)) j += 2;
            if ((j - i) / 2 >= 4) {
                size_t cap = (j - i) / 2 * 3 + 1;
                char *s = malloc(cap);
                u16_to_utf8(V->d + i, j - i, s, cap);
                if (strstr(s, ":\\")) paths_in(V, s);
                free(s);
            }
            i = j + 2;
        }
    }
}

static int settings_cb(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx)
{
    int *done = ctx;
    if (*done) return 1;
    if (!strncmp(g, "b28f2d5a", 8) && !isl) {
        const uint8_t *b = V->d + o + 24;
        size_t bl = sz - 24;
        if (bl >= 24) { double f = rdd(b + 16); if (f >= 1 && f <= 240) V->proj_fps = f; }
        for (size_t k = 0; k + 12 <= bl; k += 2) {
            uint32_t w = rd32(b + k), h = rd32(b + k + 4), tag = rd32(b + k + 8);
            if (tag == 0x1c && w >= 16 && w <= 16384 && h >= 16 && h <= 16384 && !(w & 1) && !(h & 1)) {
                V->proj_w = (int)w; V->proj_h = (int)h; break;
            }
        }
        *done = 1;
        return 1;
    }
    if (isl) kids(V, o + 40, o + sz, settings_cb, ctx);
    return *done;
}

static int load_veg(Veg *V, const char *file, double tu)
{
    memset(V, 0, sizeof *V);
    V->tu = tu; V->cur = -1;
    FILE *f = fopen(file, "rb");
    if (!f) { fprintf(stderr, "tved: can't open %s: %s\n", file, strerror(errno)); return 0; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)(n > 0 ? n : 1));
    if (n <= 0 || fread(d, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(d); fprintf(stderr, "tved: can't read %s\n", file); return 0; }
    fclose(f);
    V->d = d; V->n = (size_t)n;
    if (V->n < 24 || memcmp(d, "riff", 4)) fprintf(stderr, "tved: warning: %s doesn't look like a Vegas project\n", file);
    int done = 0;
    kids(V, 0, V->n, settings_cb, &done);
    TrackList T = {0};
    find_tracks(V, 0, V->n, &T);
    for (int t = 0; t < T.n; t++) {
        V->cur = -1; V->have_scope = 0;
        collect(V, T.o[t] + 40, T.o[t] + T.sz[t], t);
    }

    V->npitch = 0;
    kids(V, 0, V->n, collect_cb, &(CollectCtx){ -1, 0, V->n });

    /* Associate pitch #N with audio event #N in project/file order. */
    int pi = 0;
    for (int i = 0; i < V->nev && pi < V->npitch; i++) {
        if (V->ev[i].kind != 0) continue;
        V->ev[i].pitch = V->pitch_values[pi++];
        V->ev[i].has_pitch = fabs(V->ev[i].pitch) > 0.0001;
    }
    free(V->pitch_values);
    V->pitch_values = NULL;
    V->npitch = V->cap_pitch = 0;

    kids(V, 0, V->n, media_cb, NULL);
    for (int i = 0; i < V->nev; i++) {
        VEv *e = &V->ev[i];
        if (e->kind != 1 || !e->has_mid) continue;
        for (int g = 0; g < V->ngen; g++) if (V->gen[g].id == e->media_id) { e->gen = g; break; }
    }
    scan_media_paths(V);
    return 1;
}

/* ------------------------------------------------------------ veg -> tved */

typedef struct {
    const char *media_dir, *all_media, *font, *coord, *music, *music_override, *fx_report;
    char *media_over[64]; int nmedia_over;
    char *skip_audio[64]; int nskip;
    char *repl_m[64], *repl_a[64];          /* -m1 .. -m64, -a1 .. */
    char fx_clip[64][512]; int fx_clip_num[64]; int nfx_clip;
    int blend_trk[64]; char blend_mode[64][16]; int nblend;
    int size_w, size_h, ar, no_audio, no_video, no_pancrop, no_track_shadow, no_speed, no_cutoff, last_in_front,
        no_rubberband, no_generators, no_fx, extra_keyframes, quiet;
    double fps, limit, src_offset, tu;
} VegOpt;

static const char *VIDEO_EXTS[] = {".mp4", ".mov", ".mkv", ".avi", ".wmv", ".m4v", ".mpg", ".mpeg", ".mts", ".m2ts",
                                   ".webm", ".3gp", ".ts", ".flv", ".png", ".jpg", ".jpeg", ".bmp", ".webp", NULL};
static const char *AUDIO_EXTS[] = {".wav", ".mp3", ".m4a", ".aac", ".flac", ".ogg", ".wma", ".opus", NULL};
static const char *MUSIC_EXTS[] = {".mp3", ".wav", ".m4a", ".aac", ".flac", ".ogg", ".wma", ".opus", NULL};

static int has_ext(const char *p, const char **list)
{
    for (int i = 0; list[i]; i++) if (ends_with_ci(p, list[i])) return 1;
    return 0;
}

static double pyround(double v) { return nearbyint(v); }   /* round half to even, like Python's round() */

static void abs_path(const char *in, char *out, size_t n)
{
    if (in[0] == '~' && getenv("HOME")) { snprintf(out, n, "%s%s", getenv("HOME"), in + 1); return; }
    if (in[0] == '/' || (isalpha((unsigned char)in[0]) && in[1] == ':') || (in[0] == '\\' && in[1] == '\\')) {
        snprintf(out, n, "%s", in);
        return;
    }
    char cwd[1024];
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
    snprintf(out, n, "%.1023s/%.1000s", cwd, in[0] == '.' && in[1] == '/' ? in + 2 : in);
}

static int ff_has_stream(const char *path, char kind)
{
    Str c = {0};
    sa(&c, "ffprobe -v error -select_streams %c -show_entries stream=index -of csv=p=0 ", kind);
    shq(&c, path);
    sa(&c, " 2>/dev/null");
    FILE *f = popen(c.s, "r");
    sfree(&c);
    if (!f) return 1;
    char line[64];
    int any = 0;
    while (fgets(line, sizeof line, f)) if (line[0] >= '0' && line[0] <= '9') any = 1;
    int rc = pclose(f);
    return rc != 0 ? 1 : any;
}

static int path_of(Veg *V, const char *name)
{
    for (int i = 0; i < V->nmedia; i++) if (!strcmp(V->mname[i], name)) return i;
    return -1;
}

static int cmp_start_track(const void *a, const void *b)
{
    const VEv *x = *(VEv *const *)a, *y = *(VEv *const *)b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    if (x->track != y->track) return x->track - y->track;
    return x->seq - y->seq;
}

static VegOpt *g_vo_sort;
static int cmp_vid_order(const void *a, const void *b)
{
    const VEv *x = *(VEv *const *)a, *y = *(VEv *const *)b;
    int kx = g_vo_sort->last_in_front ? x->track : -x->track, ky = g_vo_sort->last_in_front ? y->track : -y->track;
    if (kx != ky) return kx < ky ? -1 : 1;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return x->seq - y->seq;
}
static int cmp_track_start(const void *a, const void *b)
{
    const VEv *x = *(VEv *const *)a, *y = *(VEv *const *)b;
    if (x->track != y->track) return x->track - y->track;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return x->seq - y->seq;
}

static void track_motion(Veg *V, VegOpt *O, VEv *e, int W, int H, double *sx, double *sy, int *fh, int *fv,
                         double *cx, double *cy)
{
    VTm *t = e->track < 512 ? &V->tm[e->track] : NULL;
    *sx = *sy = 1; *fh = *fv = 0; *cx = W / 2.0; *cy = H / 2.0;
    if (!t || !t->has || O->no_pancrop) return;
    double asp = V->proj_w ? (double)V->proj_w / V->proj_h : (double)W / H;
    double tw = t->w != 0 ? t->w : asp, th = t->h != 0 ? t->h : 1.0;
    *sx = fabs(tw) / asp; *sy = fabs(th); *fh = tw < 0; *fv = th < 0;
    *cx = W / 2.0 + t->x * H / 2; *cy = H / 2.0 - t->y * H / 2;
}

static const char *default_blend_of(Veg *V, VEv *e)
{
    VComp *c = e->track < 512 ? &V->comp[e->track] : NULL;
    if (!c || !c->has) return "normal";
    if (c->plug) return "hide";
    return c->a == 1 ? "addition" : c->a == 2 ? "subtract" : "normal";
}

static void quote_tved(Str *b, const char *s)
{
    sa(b, "\"");
    for (; *s; s++) {
        if (*s == '\\') sa(b, "\\\\");
        else if (*s == '"') sa(b, "\\\"");
        else if (*s == '\n') sa(b, "\\n");
        else sa(b, "%c", *s);
    }
    sa(b, "\"");
}

/* tved media name for a file: its name with anything but A-Z a-z 0-9 _ - turned into "_",
 * made unique (the same rule the old Python importer used) */
static const char *media_name_for(char (**paths)[2048], char (**names)[128], int *nm, const char *path)
{
    for (int i = 0; i < *nm; i++) if (!strcmp((*paths)[i], path)) return (*names)[i];
    const char *s = strrchr(path, '/');
    s = s ? s + 1 : path;
    const char *dot = strrchr(s, '.');
    int len = dot ? (int)(dot - s) : (int)strlen(s), o = 0, under = 0;
    char b[128];
    for (int i = 0; i < len && o < 120; i++) {
        char ch = s[i];
        if (isalnum((unsigned char)ch) || ch == '-' || ch == '_') { b[o++] = ch; under = 0; }
        else if (!under) { b[o++] = '_'; under = 1; }
    }
    b[o] = 0;
    while (o && b[o - 1] == '_') b[--o] = 0;
    char *st = b;
    while (*st == '_') st++;
    if (!*st) st = (char *)"media";
    char c[128];
    snprintf(c, sizeof c, "%s", st);
    for (int k = 2;; k++) {
        int dup = 0;
        for (int i = 0; i < *nm; i++) if (!strcmp((*names)[i], c)) dup = 1;
        if (!dup) break;
        snprintf(c, sizeof c, "%.100s_%d", st, k);
    }
    *paths = xrealloc(*paths, sizeof **paths * (size_t)(*nm + 1));
    *names = xrealloc(*names, sizeof **names * (size_t)(*nm + 1));
    snprintf((*paths)[*nm], 2048, "%s", path);
    snprintf((*names)[*nm], 128, "%s", c);
    return (*names)[(*nm)++];
}

typedef struct { char key[512]; int n; } Count;
static void count_add(Count **c, int *n, const char *key)
{
    for (int i = 0; i < *n; i++) if (!strcmp((*c)[i].key, key)) { (*c)[i].n++; return; }
    *c = xrealloc(*c, sizeof(Count) * (size_t)(*n + 1));
    snprintf((*c)[*n].key, sizeof (*c)[*n].key, "%s", key);
    (*c)[(*n)++].n = 1;
}

static const char *vfx_type_name(int t);

static const char *vfx_done_name(const VFx *f)
{
    if (ci_contains(f->preset, "reset to none")) {
        const char *type = vfx_type_name(f->type);
        if (strcmp(type, "effect")) return type;
    }
    return f->name[0] ? f->name : f->plugin;
}

static const char *vfx_type_name(int t)
{
    switch (t) {
    case FXE_INVERT: return "Invert";
    case FXE_GRAY: return "Black and White";
    case FXE_HSL: return "HSL Adjust";
    case FXE_SEPIA: return "Sepia";
    case FXE_BRICON: return "Brightness and Contrast";
    case FXE_MATRIX: return "Channel Blend";
    case FXE_LAB: return "LAB Adjust";
    case FXE_COLORCORR: return "Color Corrector";
    case FXE_GRADIENT: return "Gradient Map";
    case FXE_LINEARBLUR: return "Linear Blur";
    case FXE_RADIALBLUR: return "Radial Blur";
    case FXE_GAUSSBLUR: return "Gaussian Blur";
    case FXE_THRESHOLD: return "Threshold";
    case FXE_SECCC: return "Color Corrector (Secondary)";
    case FXE_DEFORM: return "Deform";
    case FXE_SWIRL: return "Swirl";
    case FXE_WAVE: return "Wave";
    case FXE_RIPPLE: return "Ripple";
    case FXE_COOKIE: return "Cookie Cutter";
    case FXE_SPHERIZE: return "Spherize";
    case FXE_PINCH: return "Pinch/Punch";
    case FXE_TV: return "TV Simulator";
    case FXE_CURVES: return "Color Curves";
    case FXE_TIMECODE: return "Timecode";
    case FXE_FILM: return "Film Effects";
    case FXE_NEWSPRINT: return "News Print";
    case FXE_LIGHTRAYS: return "Light Rays";
    case FXE_BORDER: return "Border";
    case FXE_BUMPMAP: return "Bump Map";
    case FXE_LENSFLARE: return "Lens Flare";
    case FXE_GLOW: return "Glow";
    case FXE_ECHO: return "Echo";
    case FXE_SHAKE: return "Shake";
    case FXE_VIGNETTE: return "Vignette";
    case FXE_CROP: return "Crop";
    case FXE_LEVELS: return "Levels";
    case FXE_CHROMAKEY: return "Chroma Keyer";
    case FXE_GHOST: return "AE Ghost";
    case FXE_LINEDRAW: return "AE Line Drawing";
    case FXE_GLOWPRO: return "LE Glow Pro";
    case FXE_WIGGLE: return "ME Wiggle";
    case FXE_FISHEYE: return "V4 Fish Eye";
    case FXE_DUOCHROME: return "AE DuoChrome";
    case FXE_SHADOW3D: return "3D Shadow";
    case FXE_MIRROR: return "Mirror";
    case FXE_FLIP: return "Flip";
    case FXE_RADIALPIXELATE: return "Radial Pixelate";
    case FXE_ADDNOISE: return "Add Noise";
    case FXE_MINMAX: return "Min and Max";
    case FXE_LAYERDIM: return "Layer Dimensionality";
    case FXE_LINESYNC: return "Line Sync";
    case FXE_GRADBG: return "Color Gradient";
    case FXE_COLORPENCIL: return "Colored Pencil";
    case FXE_CONV: return "Convolution Kernel";
    case FXE_UNSHARP: return "Unsharp Mask";
    default: return "effect";
    }
}

static const char *vfx_display_type(const VFx *f)
{
    if (f->type == VFX_UNKNOWN) return "Unsupported effect";
    if (f->type == VFX_NOOP) {
        if (f->orig_type >= 0) return vfx_type_name(f->orig_type);
        return "Unsupported effect";
    }
    return vfx_type_name(f->type);
}

static const char *vfx_noop_reason(const VFx *f)
{
    if (f->orig_type == VFX_UNKNOWN) return "unsupported plugin / reset slot";
    if (ci_contains(f->preset, "reset to none")) return "neutral settings (Reset to None)";
    return "neutral settings";
}

static void vfx_noop_key(const VFx *f, char *out, size_t n)
{
    const char *type = f->orig_type >= 0 ? vfx_type_name(f->orig_type) : "Unsupported effect";
    snprintf(out, n, "%s '%s' [%s] - %s", type,
             f->preset[0] ? f->preset : "(default)", f->plugin, vfx_noop_reason(f));
}

static void report_md_text(Str *b, const char *s)
{
    for (; *s; s++) {
        if (*s == '|' || *s == '\\') sa(b, "\\%c", *s);
        else if (*s == '\n' || *s == '\r' || *s == '\t') sa(b, " ");
        else sa(b, "%c", *s);
    }
}

static void report_effect_row(Str *b, const VFx *f, double t, int track,
                              const char *kind, const char *reason)
{
    const char *type = vfx_display_type(f);
    sa(b, "| %s | %d | %.3f | ", kind, track + 1, t);
    report_md_text(b, type); sa(b, " | ");
    report_md_text(b, f->preset[0] ? f->preset : "(default)"); sa(b, " | ");
    report_md_text(b, f->plugin); sa(b, " | ");
    report_md_text(b, reason); sa(b, " |\n");
}

static int count_total(const Count *c, int n)
{
    int total = 0;
    for (int i = 0; i < n; i++) total += c[i].n;
    return total;
}

/* Serialize one VFx as a tved fx="name:numbers" option. */
static void emit_vfx(Str *b, const VFx *v)
{
    double *q = (double *)v->prm;
    switch (v->type) {
    case FXE_INVERT: sa(b, " fx=\"invert:%.9g\"", v->amount); break;
    case FXE_GRAY: sa(b, " fx=\"gray:%.9g\"", v->amount); break;
    case FXE_HSL: sa(b, " fx=\"hsl:%.9g,%.9g,%.9g\"", v->hue, v->sat, v->lum); break;
    case FXE_SEPIA:
        if (v->ip[0]) sa(b, " fx=\"sepia:%.9g,%.9g,%.9g,%.9g,%.9g\"", v->prm[3], v->prm[4], v->prm[0], v->prm[1], v->prm[2]);
        else sa(b, " fx=\"sepia:%.9g\"", v->amount);
        break;
    case FXE_BRICON: sa(b, " fx=\"bricon:%.9g,%.9g\"", v->bright, v->contrast); break;
    case FXE_MATRIX: case FXE_COLORCORR:
        sa(b, " fx=\"matrix:");
        for (int i = 0; i < 12; i++) sa(b, "%s%.9g", i ? "," : "", v->mtx[i]);
        sa(b, "\"");
        break;
    case FXE_LAB: sa(b, " fx=\"lab:%.9g,%.9g,%.9g,%d,%d\"", v->lum, v->a, v->b, v->invert, v->desat); break;
    case FXE_GRADIENT:
        sa(b, " fx=\"%s:%.9g,%d", v->ip[0] ? "gradadd" : "gradient", v->amount, v->nstops);
        for (int i = 0; i < v->nstops; i++)
            sa(b, ",%.9g,%.9g,%.9g,%.9g,%.9g", v->stop_pos[i], v->stop_rgb[i][0], v->stop_rgb[i][1],
               v->stop_rgb[i][2], v->stop_a[i]);
        sa(b, "\"");
        break;
    case FXE_LINEARBLUR: sa(b, " fx=\"linearblur:%.9g,%.9g\"", v->angle, v->amount); break;
    case FXE_RADIALBLUR: sa(b, " fx=\"radialblur:%.9g,%.9g,%.9g\"", v->amount, v->cx, v->cy); break;
    case FXE_GAUSSBLUR: sa(b, " fx=\"gblur:%.9g,%.9g\"", v->amount, v->prm[1]); break;
    case FXE_THRESHOLD: sa(b, " fx=\"threshold:%.9g\"", v->amount); break;
    case FXE_SECCC:
        sa(b, " fx=\"seccc:");
        for (int i = 0; i < 11; i++) sa(b, "%s%.9g", i ? "," : "", q[i]);
        sa(b, "\"");
        break;
    case FXE_DEFORM: {
        const char *dn = deform_preset_name(q);
        if (dn) sa(b, " fx=\"deform:%s\"", dn);
        else {
            sa(b, " fx=\"deform:");
            for (int i = 0; i < 14; i++) sa(b, "%s%.9g", i ? "," : "", q[i]);
            sa(b, "\"");
        }
        break;
    }
    case FXE_SWIRL: sa(b, " fx=\"vswirl:%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\"", q[0], q[1], q[2], q[3], q[4], q[5]); break;
    case FXE_SWIRL_DEG: sa(b, " fx=\"swirl2:%.9g,%.9g\"", q[0], q[1]); break;
    case FXE_BULGE: sa(b, " fx=\"bulge:%.9g,%.9g\"", q[0], q[1]); break;
    case FXE_WAVE_PIX: sa(b, " fx=\"wavepix:%.9g,%.9g\"", q[0], q[1]); break;
    case FXE_SHARPEN: sa(b, " fx=\"sharpen:%.9g\"", q[0]); break;
    case FXE_EDGES: sa(b, " fx=\"edges\""); break;
    case FXE_WAVE:
        if (q[0] == 0 && q[4] == 0 && q[8] == 0 && q[9] == 0)
            sa(b, " fx=\"vwave:%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\"", q[1], q[5], q[2], q[6], q[3], q[7]);
        else
            sa(b, " fx=\"vwave:%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%d,%d\"",
               q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8] != 0, q[9] != 0);
        break;
    case FXE_RIPPLE: sa(b, " fx=\"ripple:%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\"", q[0], q[1], q[2], q[3], q[4], q[5]); break;
    case FXE_COOKIE:
        sa(b, " fx=\"cookie:%d,%d,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\"",
           v->ip[0], v->ip[1], q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9]);
        break;
    case FXE_SPHERIZE: sa(b, " fx=\"spherize:%.9g,%.9g,%.9g,%.9g,%.9g\"", q[0], q[1], q[2], q[3], q[4]); break;
    case FXE_PINCH: sa(b, " fx=\"vpinch:%.9g,%.9g,%.9g,%.9g,%.9g\"", q[0], q[1], q[2], q[3], q[4]); break;
    case FXE_TV: {
        const char *nm = ci_contains(v->preset, "bad sync") ? "badsync" :
                         ci_contains(v->preset, "tv look") ? "tvlook" : "tv";
        sa(b, " fx=\"%s:", nm);
        for (int i = 0; i < 8; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, "\"");
        break;
    }
    case FXE_MIRROR: sa(b, " fx=\"mirror:%d\"", (int)v->prm[0]); break;
    case FXE_FLIP: sa(b, " fx=\"flip:%d\"", (int)v->prm[0]); break;
    case FXE_CONV:
        sa(b, " fx=\"conv:");
        for (int i = 0; i < 13; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, "\"");
        break;
    case FXE_UNSHARP: sa(b, " fx=\"unsharp:%.9g,%.9g,%.9g\"", v->prm[0], v->prm[1], v->prm[2]); break;
    case FXE_PIXELATE:
        if (v->ip[0]) sa(b, " fx=\"vpixelate:%.9g,%.9g\"", v->prm[0], v->prm[1]);
        else sa(b, " fx=\"pixelate:%d\"", (int)v->prm[0]);
        break;
    case FXE_RADIALPIXELATE:
        sa(b, " fx=\"radialpixelate:%.9g,%.9g,%.9g,%d\"", v->prm[0], v->prm[1], v->prm[2], v->ip[0]);
        break;
    case FXE_ADDNOISE:
        sa(b, " fx=\"addnoise:%.9g,%d,%d,%d\"", v->prm[0], v->ip[0], v->ip[1], v->ip[2]);
        break;
    case FXE_MINMAX:
        sa(b, " fx=\"minmax:%d,%.9g,%.9g,%d\"", v->ip[0], v->prm[0], v->prm[1], v->ip[1]);
        break;
    case FXE_LAYERDIM:
        sa(b, " fx=\"layerdim:%d,%.9g,%.9g,%.9g,%d,%.9g,%.9g,%.9g,%.9g,%d\"",
           v->ip[0], v->prm[0], v->prm[1], v->prm[2], v->ip[1], v->prm[6],
           v->prm[3], v->prm[4], v->prm[5], v->ip[2]);
        break;
    case FXE_LINESYNC:
        sa(b, " fx=\"linesync:%.9g\"", v->prm[0]);
        break;
    case FXE_GRADBG:
        sa(b, " fx=\"gradbg:%.9g,%d", v->prm[0], (int)v->prm[1]);
        for (int k = 0; k < (int)v->prm[1] * 3; k++) sa(b, ",%.9g", v->prm[2 + k]);
        sa(b, "\"");
        break;
    case FXE_COLORPENCIL:
        sa(b, " fx=\"colorpencil:");
        for (int i = 0; i < 9; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, "\"");
        break;
    case FXE_CURVES:
        sa(b, " fx=\"curves:");
        for (int k = 0; k < 4; k++) sa(b, "%s%d", k ? "," : "", v->ncurve[k]);
        int hok = 0;
        for (int k = 0; k < 4; k++) if (v->curve_hok[k]) hok |= 1 << k;
        sa(b, ",%d", hok);
        for (int k = 0; k < 4; k++)
            for (int i = 0; i < v->ncurve[k]; i++)
                sa(b, ",%.6f,%.6f,%.6f,%.6f,%.6f,%.6f",
                   v->curve_x[k][i], v->curve_y[k][i],
                   v->curve_hok[k] ? v->curve_ix[k][i] : 0.0f,
                   v->curve_hok[k] ? v->curve_iy[k][i] : 0.0f,
                   v->curve_hok[k] ? v->curve_ox[k][i] : 0.0f,
                   v->curve_hok[k] ? v->curve_oy[k][i] : 0.0f);
        sa(b, "\"");
        break;
    case FXE_TIMECODE:
        sa(b, " fx=\"timecode:%d,%d,%d,%.9g,%.9g\"", v->ip[0], v->ip[1], v->ip[2], v->prm[0], v->prm[1]);
        break;
    case FXE_FILM: sa(b, " fx=\"film:%d\"", (int)v->prm[0]); break;
    case FXE_NEWSPRINT:
        sa(b, " fx=\"newspaper:%d,%.9g\"", v->ip[0], v->prm[0]);
        break;
    case FXE_LIGHTRAYS:
        sa(b, " fx=\"lightrays:");
        for (int i = 0; i < 13; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, "\"");
        break;
    case FXE_BORDER:
        sa(b, " fx=\"border:%d,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\"",
           v->ip[0], v->prm[0], v->prm[1], v->prm[2], v->prm[3], v->prm[4], v->prm[5]);
        break;
    case FXE_BUMPMAP:
        sa(b, " fx=\"bumpmap:%d,", v->ip[0]);
        for (int i = 0; i < 12; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, "\"");
        break;
    case FXE_LENSFLARE:
        sa(b, " fx=\"lensflare:");
        for (int i = 0; i < 11; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, "\"");
        break;
    case FXE_GHOST:
        sa(b, " fx=\"aeghost:");
        for (int i = 0; i < 5; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, "\"");
        break;
    case FXE_LINEDRAW:
        sa(b, " fx=\"linedraw:%d,%.9g,%.9g,%.9g,%.9g\"", v->ip[0],
           v->prm[0], v->prm[1], v->prm[2], v->prm[3]);
        break;
    case FXE_GLOWPRO:
        sa(b, " fx=\"glowpro:");
        for (int i = 0; i < 10; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, "\"");
        break;
    case FXE_WIGGLE:
        sa(b, " fx=\"wiggle:%.9g,%.9g,%.9g\"", v->prm[0], v->prm[1], v->prm[2]);
        break;
    case FXE_FISHEYE:
        sa(b, " fx=\"fisheye:%.9g,%.9g,%.9g\"", v->prm[0], v->prm[1], v->prm[2]);
        break;
    case FXE_DUOCHROME:
        sa(b, " fx=\"duochrome:");
        for (int i = 0; i < 6; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, ",%.9g\"", v->prm[6]);
        break;
    case FXE_SHADOW3D:
        sa(b, " fx=\"3dshadow:");
        for (int i = 0; i < 7; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, "\"");
        break;
    case FXE_GLOW:
        sa(b, " fx=\"glow:");
        for (int i = 0; i < 10; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, "\"");
        break;
    case FXE_ECHO: sa(b, " fx=\"echo:%d,%.9g\"", (int)v->prm[0], v->prm[1]); break;
    case FXE_SHAKE: sa(b, " fx=\"shake:%.9g,%.9g\"", v->prm[0], v->prm[1]); break;
    case FXE_VIGNETTE: sa(b, " fx=\"vignette:%.9g,%.9g,%.9g,%.9g,%.9g\"",
                          v->prm[0], v->prm[1], v->prm[2], v->prm[3], v->prm[4]); break;
    case FXE_CROP:
        sa(b, " fx=\"crop:%d,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\"",
           (int)v->prm[0], v->prm[1], v->prm[2], v->prm[3], v->prm[4], v->prm[5], v->prm[6]);
        break;
    case FXE_LEVELS:
        sa(b, " fx=\"levels:%d,%.9g,%.9g,%.9g,%.9g,%.9g\"", v->ip[0],
           v->prm[0], v->prm[1], v->prm[2], v->prm[3], v->prm[4]);
        break;
    case FXE_CHROMAKEY:
        sa(b, " fx=\"chromakey:");
        for (int i = 0; i < 6; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, ",%d\"", v->ip[0]);
        break;
    default: break;
    }
}

/* --music on a plain .tved project: replace all music-source media paths with one file. */
static int apply_music_paths(Project *P, const char *music)
{
    if (!music || !*music) return 0;
    char mp[2048];
    abs_path(music, mp, sizeof mp);
    if (access(mp, R_OK)) {
        fprintf(stderr, "tved: replacement file cannot be opened: %s\n", mp);
        return -1;
    }
    int replaced = 0;
    for (int i = 0; i < P->nm; i++) {
        if (!is_music_path(P->m[i].path)) continue;
        snprintf(P->m[i].path, sizeof P->m[i].path, "%s", mp);
        replaced = 1;
    }
    if (!replaced) fprintf(stderr, "tved: warning: no music source found in project\n");
    return replaced;
}

/* Convert: returns the tved project text (caller frees), or NULL on a fatal error. */
static void vkey_sample(const VKey *pc, int n, double t, VKey *out)
{
    if (n <= 0) { memset(out, 0, sizeof *out); return; }
    if (t <= pc[0].t) { *out = pc[0]; return; }
    if (t >= pc[n - 1].t) { *out = pc[n - 1]; return; }
    int i = 0;
    while (i + 1 < n && pc[i + 1].t < t) i++;
    double d = pc[i + 1].t - pc[i].t;
    double u = d > 1e-9 ? (t - pc[i].t) / d : 1;
    out->t = t;
    out->w = pc[i].w + (pc[i + 1].w - pc[i].w) * u;
    out->h = pc[i].h + (pc[i + 1].h - pc[i].h) * u;
    out->cx = pc[i].cx + (pc[i + 1].cx - pc[i].cx) * u;
    out->cy = pc[i].cy + (pc[i + 1].cy - pc[i].cy) * u;
    out->rot = pc[i].rot + (pc[i + 1].rot - pc[i].rot) * u;
}

/* Split events with animated OFX effects into short static segments. The renderer's
 * effect graphs are static, so sampling the interpolated parameters every 0.2 s keeps
 * keyframed blur/HSL/spherize effects moving without a per-frame filter rebuild. */
static VEv **keyframe_split(Veg *V, VegOpt *O, VEv **vids, int *nvp, VEv ***allocp, int *nallocp)
{
    (void)O;
    double kfps = V->proj_fps > 1e-6 ? V->proj_fps : 25.0;
    g_key_fps = kfps;
    int nv = *nvp, cap = nv * 4 + 16, nout = 0, nalloc = 0;
    VEv **out = malloc(sizeof(VEv *) * (size_t)cap);
    VEv **alloc = malloc(sizeof(VEv *) * (size_t)(nv * 32 + 16));
    if (!out || !alloc) { free(out); free(alloc); return vids; }
    for (int i = 0; i < nv; i++) {
        VEv *e = vids[i];
        int has = 0;
        for (int k = 0; k < e->nfx; k++) if (e->fx[k].nkey || e->fx[k].anim) has = 1;
        int has_pc = e->npc > 1;
        int ntfx = (e->track >= 0 && e->track < 512) ? V->ntfx[e->track] : 0;
        int has_tfx = 0;
        for (int k = 0; k < ntfx; k++) if (V->tfx[e->track][k].nkey || V->tfx[e->track][k].anim) has_tfx = 1;
        if ((!has && !has_pc && !has_tfx) || e->gen >= 0 || e->length <= 0.001) {
            if (nout >= cap) { cap *= 2; out = realloc(out, sizeof(VEv *) * (size_t)cap); }
            out[nout++] = e;
            continue;
        }
        double *br = NULL; int nb = 0, bcap = 0;
        #define ADD_BR(x) do { double _x = (x); if (_x > 1e-6 && _x < e->length - 1e-6) {             if (nb >= bcap) { bcap = bcap ? bcap * 2 : 32; br = realloc(br, sizeof(double) * (size_t)bcap); }             br[nb++] = _x; } } while (0)
        for (int k = 0; k < e->nfx; k++) {
            for (int q = 0; q < e->fx[k].nkey; q++)
                for (int j = 0; j < e->fx[k].key[q].n; j++)
                    ADD_BR(e->fx[k].key[q].t[j] / kfps);
            if (e->fx[k].anim)
                for (int q = 0; q < e->fx[k].anim->np; q++)
                    for (int j = 0; j < e->fx[k].anim->ps[q].nk; j++)
                        ADD_BR(e->fx[k].anim->ps[q].kt[j] / kfps);
        }
        if (has_pc)
            for (int j = 0; j < e->npc; j++) ADD_BR(e->pc[j].t);
        if (has_tfx)
            for (int k = 0; k < ntfx; k++) {
                for (int q = 0; q < V->tfx[e->track][k].nkey; q++)
                    for (int j = 0; j < V->tfx[e->track][k].key[q].n; j++)
                        ADD_BR(V->tfx[e->track][k].key[q].t[j] / kfps - e->start);
                if (V->tfx[e->track][k].anim)
                    for (int q = 0; q < V->tfx[e->track][k].anim->np; q++)
                        for (int j = 0; j < V->tfx[e->track][k].anim->ps[q].nk; j++)
                            ADD_BR(V->tfx[e->track][k].anim->ps[q].kt[j] / kfps - e->start);
            }
        #undef ADD_BR
        for (int a = 0; a < nb; a++) for (int b = a + 1; b < nb; b++)
            if (br[b] < br[a]) { double z = br[a]; br[a] = br[b]; br[b] = z; }
        int uniq = 0;
        for (int a = 0; a < nb; a++) if (!uniq || br[a] - br[uniq - 1] > 1e-5) br[uniq++] = br[a];
        nb = uniq;
        double cur = 0;
        /* keyframe boundaries plus a 0.2 s ceiling between them */
        for (int a = 0; a <= nb; a++) {
            double nxt = a < nb ? br[a] : e->length;
            if (nxt <= cur + 1e-6) continue;
            int parts = (int)ceil((nxt - cur) / 0.2 - 1e-9);
            if (parts < 1) parts = 1;
            for (int q = 0; q < parts; q++) {
                double s0 = cur + (nxt - cur) * q / parts;
                double s1 = q == parts - 1 ? nxt : cur + (nxt - cur) * (q + 1) / parts;
                if (s1 - s0 < 1e-5) continue;
                VEv *se = malloc(sizeof(VEv));
                if (!se) break;
                *se = *e;
                int totalfx = e->nfx + (has_tfx ? ntfx : 0);
                se->fx = malloc(sizeof(VFx) * (size_t)(totalfx ? totalfx : 1));
                if (!se->fx) { free(se); break; }
                if (e->nfx) memcpy(se->fx, e->fx, sizeof(VFx) * (size_t)e->nfx);
                if (has_tfx) {
                    memcpy(se->fx + e->nfx, V->tfx[e->track], sizeof(VFx) * (size_t)ntfx);
                    se->nfx = totalfx;
                    se->trackfx_done = 1;
                }
                double mid = (s0 + s1) * 0.5, off = s0 * (e->rate > 0 ? e->rate : 1.0);
                for (int k = 0; k < e->nfx; k++) {
                    if (se->fx[k].anim) vfx_resample(&se->fx[k], mid);
                    else for (int q = 0; q < se->fx[k].nkey; q++)
                        vfx_apply_key(&se->fx[k], &se->fx[k].key[q], mid);
                }
                if (has_tfx)
                    for (int k = 0; k < ntfx; k++) {
                        if (se->fx[e->nfx + k].anim) vfx_resample(&se->fx[e->nfx + k], e->start + mid);
                        else for (int q = 0; q < se->fx[e->nfx + k].nkey; q++)
                            vfx_apply_key(&se->fx[e->nfx + k], &se->fx[e->nfx + k].key[q], e->start + mid);
                    }
                se->start = e->start + s0;
                se->length = s1 - s0;
                se->offset = e->offset + off;
                if (e->npc > 1) {
                    se->pc = malloc(sizeof(VKey) * 2);
                    if (se->pc) {
                        vkey_sample(e->pc, e->npc, s0, &se->pc[0]);
                        vkey_sample(e->pc, e->npc, s1, &se->pc[1]);
                        se->pc[0].t = 0;
                        se->pc[1].t = se->length;
                        se->npc = 2;
                        se->split_pc = 1;
                    } else se->npc = e->npc;
                }
                se->fade_in = a == 0 && s0 < 1e-6 ? e->fade_in : 0;
                se->fade_out = s1 >= e->length - 1e-6 ? e->fade_out : 0;
                if (se->fade_in > se->length) se->fade_in = se->length;
                if (se->fade_out > se->length) se->fade_out = se->length;
                if (nout >= cap) { cap *= 2; out = realloc(out, sizeof(VEv *) * (size_t)cap); }
                if (nalloc >= nv * 32 + 16) { /* extremely dense: stop splitting */ free(se->fx); free(se); goto next_event; }
                out[nout++] = se;
                alloc[nalloc++] = se;
            }
            cur = nxt;
        }
next_event:
        free(br);
    }
    *nvp = nout;
    *allocp = alloc; *nallocp = nalloc;
    return out;
}

static char *veg_to_tved(const char *vegfile, VegOpt *O)
{
    Veg V;
    if (!load_veg(&V, vegfile, O->tu)) return NULL;
    int W = O->size_w ? O->size_w : (V.proj_w ? V.proj_w : 1280);
    int H = O->size_h ? O->size_h : (V.proj_h ? V.proj_h : 720);
    double fps = O->fps > 0 ? O->fps : (V.proj_fps > 0 ? V.proj_fps : 25.0);
    int ar = O->ar ? O->ar : 44100;

    /* where each source is */
    for (int i = 0; i < V.nmedia; i++) {
        if (O->media_dir) {
            const char *b1 = strrchr(V.mpath[i], '\\'), *b2 = strrchr(V.mpath[i], '/');
            const char *base = b1 > b2 ? b1 + 1 : b2 ? b2 + 1 : V.mpath[i];
            char tmp[2048];
            snprintf(tmp, sizeof tmp, "%.1000s/%.1000s", O->media_dir, base);
            snprintf(V.mpath[i], 2048, "%s", tmp);
        }
    }
    for (int i = 0; i < O->nmedia_over; i++) {
        char *eq = strchr(O->media_over[i], '=');
        if (!eq) { fprintf(stderr, "tved: --media needs NAME=FILE: %s\n", O->media_over[i]); return NULL; }
        *eq = 0;
        int k = path_of(&V, O->media_over[i]);
        if (k < 0) {
            V.mname = xrealloc(V.mname, sizeof *V.mname * (size_t)(V.nmedia + 1));
            V.mpath = xrealloc(V.mpath, sizeof *V.mpath * (size_t)(V.nmedia + 1));
            k = V.nmedia++;
            snprintf(V.mname[k], 512, "%s", O->media_over[i]);
        }
        snprintf(V.mpath[k], 2048, "%s", eq + 1);
        *eq = '=';
    }
    for (int i = 0; i < V.nmedia; i++) {
        char tmp[2048];
        abs_path(V.mpath[i], tmp, sizeof tmp);
        snprintf(V.mpath[i], 2048, "%s", tmp);
    }

    /* --music: replace audio-only (mp3/wav) sources with the user's file */
    if (O->music) {
        char mpath[2048];
        abs_path(O->music, mpath, sizeof mpath);
        if (access(mpath, R_OK)) { fprintf(stderr, "tved: replacement file cannot be opened: %s\n", mpath); return NULL; }
        int replaced = 0;
        for (int i = 0; i < V.nmedia; i++) {
            if (is_music_path(V.mpath[i])) {
                snprintf(V.mpath[i], 2048, "%s", mpath);
                replaced = 1;
            }
        }
        if (!replaced) fprintf(stderr, "tved: warning: no MP3/WAV audio source found in project\n");
    }

    char music_override[2048] = "";
    if (O->music_override) {
        abs_path(O->music_override, music_override, sizeof music_override);
        if (access(music_override, R_OK)) {
            fprintf(stderr, "tved: music override file cannot be opened: %s\n", music_override);
            return NULL;
        }
    }

    /* If the project's music has no media path at all, create a synthetic media
     * entry for --musicoverride and attach those otherwise-unusable audio events
     * to it. This is how the Sparta remix's missing music track works. */
    int music_mi = -1;
    if (music_override[0]) {
        music_mi = V.nmedia;
        V.mname = xrealloc(V.mname, sizeof *V.mname * (size_t)(V.nmedia + 1));
        V.mpath = xrealloc(V.mpath, sizeof *V.mpath * (size_t)(V.nmedia + 1));
        snprintf(V.mname[music_mi], 512, "__music_override__");
        snprintf(V.mpath[music_mi], 2048, "%s", music_override);
        V.nmedia++;
        for (int i = 0; i < V.nev; i++) {
            VEv *e = &V.ev[i];
            if (e->kind != 0 || path_of(&V, e->name) >= 0) continue;
            snprintf(e->name, sizeof e->name, "%s", V.mname[music_mi]);
        }
    }

    /* which events are used */
    VEv **vids = malloc(sizeof(VEv *) * (size_t)(V.nev + 1)), **auds = malloc(sizeof(VEv *) * (size_t)(V.nev + 1));
    int nv = 0, na = 0;
    Count *skipped = NULL; int nsk = 0;
    for (int i = 0; i < V.nev; i++) {
        VEv *e = &V.ev[i];
        if (O->limit > 0 && e->start >= O->limit) continue;
        int mi = path_of(&V, e->name);
        if (e->kind == 1 && e->gen >= 0) {
            if (!O->no_video && !O->no_generators) vids[nv++] = e;
            else count_add(&skipped, &nsk, e->name);
        } else if (e->kind == 1 && mi >= 0 && has_ext(V.mpath[mi], VIDEO_EXTS)) {
            if (!O->no_video) vids[nv++] = e;
        } else if (e->kind == 0 && mi >= 0 && (has_ext(V.mpath[mi], VIDEO_EXTS) || has_ext(V.mpath[mi], AUDIO_EXTS))) {
            int skip = O->no_audio;
            for (int s = 0; s < O->nskip; s++) if (!strcmp(O->skip_audio[s], e->name)) skip = 1;
            if (!skip) auds[na++] = e;
        } else if (mi < 0 && O->all_media && e->gen < 0 && (e->kind == 0 || e->kind == 1)) {
            /* --all-media replaces every source, so unresolved Vegas subclips (including
             * reversed subclips) can still be imported and mapped to the stand-in file. */
            if (e->kind == 1 && !O->no_video) vids[nv++] = e;
            else if (e->kind == 0 && !O->no_audio) auds[na++] = e;
            else count_add(&skipped, &nsk, e->name[0] ? e->name : "(no source)");
        } else count_add(&skipped, &nsk, e->name[0] ? e->name : "(no source)");
    }
    if (!nv && !na) { fprintf(stderr, "tved: no usable clips found in %s\n", vegfile); return NULL; }

    /* Work out which original sources are music before --all-media overwrites
     * their paths. --musicoverride can then put music back into those sources
     * while video sources keep the --all-media file. */
    int *music_media = calloc(V.nmedia ? (size_t)V.nmedia : 1, sizeof(int));
    int *used_v = calloc(V.nmedia ? (size_t)V.nmedia : 1, sizeof(int));
    int *used_a = calloc(V.nmedia ? (size_t)V.nmedia : 1, sizeof(int));
    int any_music = 0;
    for (int i = 0; i < V.nev; i++) {
        int mi = path_of(&V, V.ev[i].name);
        if (mi < 0) continue;
        if (V.ev[i].kind == 1) used_v[mi] = 1;
        else if (V.ev[i].kind == 0) used_a[mi] = 1;
    }
    for (int i = 0; i < V.nmedia; i++)
        if (!used_v[i] && (used_a[i] || is_music_path(V.mpath[i]))) { music_media[i] = 1; any_music = 1; }
    if (music_mi >= 0) { music_media[music_mi] = 1; any_music = 1; }

    /* replacing sources: -mN / -aN / --all-media / --musicoverride */
    char all_media[2048] = "";
    if (O->all_media) {
        abs_path(O->all_media, all_media, sizeof all_media);
        if (access(all_media, R_OK)) { fprintf(stderr, "tved: replacement file not found: %s\n", all_media); return NULL; }
    }
    if (O->music_override && !any_music)
        fprintf(stderr, "tved: warning: --musicoverride found no music sources\n");
    Str listing = {0};
    for (int pass = 0; pass < 2; pass++) {
        VEv **grp = pass ? auds : vids;
        int *ng = pass ? &na : &nv;
        char **repl = pass ? O->repl_a : O->repl_m;
        const char *label = pass ? "audio" : "video", letter = pass ? 'a' : 'm';
        VEv **srt = malloc(sizeof(VEv *) * (size_t)(*ng + 1));
        memcpy(srt, grp, sizeof(VEv *) * (size_t)*ng);
        qsort(srt, (size_t)*ng, sizeof *srt, cmp_start_track);
        char (*order)[512] = malloc(512 * (size_t)(*ng + 1));
        int no = 0;
        for (int i = 0; i < *ng; i++) {
            if (srt[i]->gen >= 0) continue;
            int seen = 0;
            for (int k = 0; k < no; k++) if (!strcmp(order[k], srt[i]->name)) seen = 1;
            if (!seen) snprintf(order[no++], 512, "%s", srt[i]->name);
        }
        free(srt);
        int any_repl = 0;
        for (int k = 0; k < 64; k++) if (repl[k]) {
            any_repl = 1;
            if (k + 1 > no) {
                fprintf(stderr, "tved: -%c%d: the project has only %d %s source(s):", letter, k + 1, no, label);
                for (int q = 0; q < no; q++) fprintf(stderr, " %c%d=\"%s\"", letter, q + 1, order[q]);
                fprintf(stderr, "\n");
                return NULL;
            }
        }
        if (!no) {
            if (any_repl && !O->quiet) printf("note: -%cN given but there are no %s sources to replace\n", letter, label);
            free(order);
            continue;
        }
        char (*src)[2048] = malloc(2048 * (size_t)no);
        int *drop = calloc((size_t)no, sizeof(int));
        for (int k = 0; k < no; k++) {
            char nw[2048] = "";
            if (k < 64 && repl[k]) {
                abs_path(repl[k], nw, sizeof nw);
                if (access(nw, R_OK)) { fprintf(stderr, "tved: replacement file not found: %s\n", nw); return NULL; }
            } else if (all_media[0]) snprintf(nw, sizeof nw, "%s", all_media);
            int mi = path_of(&V, order[k]);
            int use_music = music_override[0] && mi >= 0 && music_media[mi];
            const char *final = use_music ? music_override : (nw[0] ? nw : (mi >= 0 ? V.mpath[mi] : order[k]));
            if ((nw[0] || use_music) && !ff_has_stream(final, pass ? 'a' : 'v')) {
                fprintf(stderr, "tved: warning: %s has no %s stream; leaving out %s source %c%d (\"%s\")\n",
                        final, label, label, letter, k + 1, order[k]);
                drop[k] = 1;
            }
            snprintf(src[k], 2048, "%s", final);
            sa(&listing, "  %s %c%d: \"%s\" -> %s%s\n", label, letter, k + 1, order[k], src[k],
               use_music ? "  (music override)" : !nw[0] ? "  (original)" : drop[k] ? "  (no such stream, skipped)" : "");
        }
        int w = 0;
        for (int i = 0; i < *ng; i++) {
            VEv *e = grp[i];
            if (e->gen >= 0) { grp[w++] = e; continue; }
            int k;
            for (k = 0; k < no; k++) if (!strcmp(order[k], e->name)) break;
            if (k < no && drop[k]) continue;
            snprintf(e->orig, sizeof e->orig, "%s", e->name);
            if (k < no) snprintf(e->name, sizeof e->name, "%.511s", src[k]);
            grp[w++] = e;
        }
        *ng = w;
        free(order); free(src); free(drop);
    }
    if (!nv && !na) { fprintf(stderr, "tved: no usable clips left\n"); return NULL; }
    if (!O->quiet) {
        for (int i = 0; i < nv + na; i++) {
            VEv *e = i < nv ? vids[i] : auds[i - nv];
            if (e->gen >= 0 || !access(e->name, R_OK)) continue;
            int dup = 0;
            for (int j = 0; j < i; j++) { VEv *x = j < nv ? vids[j] : auds[j - nv]; if (x->gen < 0 && !strcmp(x->name, e->name)) dup = 1; }
            if (!dup) fprintf(stderr, "tved: warning: media file not found: %s (use --media-dir, --media or -m1/-a1)\n", e->name);
        }
    }
    if (O->no_speed)
        for (int i = 0; i < nv + na; i++) {
            VEv *e = i < nv ? vids[i] : auds[i - nv];
            if (e->rate > 0) e->offset *= e->rate;
            e->rate = 1;
        }
    /* Overlapping events are Vegas crossfades: keeping both layers and letting the incoming
     * event fade in over the overlap is what makes the transition. Cutting the previous clip
     * at the next start (the old behaviour) turned normal fades into full-clip fades and made
     * clips flash to black every time two events touched. */
    for (int pass = 0; pass < 2; pass++) {
        VEv **grp = pass ? auds : vids;
        int ng = pass ? na : nv;
        VEv **s = malloc(sizeof(VEv *) * (size_t)(ng + 1));
        memcpy(s, grp, sizeof(VEv *) * (size_t)ng);
        qsort(s, (size_t)ng, sizeof *s, cmp_track_start);
        for (int i = 0; i + 1 < ng; i++) {
            if (s[i]->track != s[i + 1]->track) continue;
            double ov = fmin(s[i]->start + s[i]->length, s[i + 1]->start + s[i + 1]->length) - s[i + 1]->start;
            if (ov <= 1e-6) continue;
            s[i]->fade_out = 0;                    /* the incoming event fades in over it */
            if (s[i + 1]->fade_in < ov) s[i + 1]->fade_in = ov;
        }
        free(s);
    }
    double total = 0;
    for (int i = 0; i < nv + na; i++) { VEv *e = i < nv ? vids[i] : auds[i - nv]; total = fmax(total, e->start + e->length); }
    if (O->limit > 0) total = fmin(total, O->limit);
    total = ceil(total * fps - 1e-6) / fps;
    g_vo_sort = O;
    qsort(vids, (size_t)nv, sizeof *vids, cmp_vid_order);
    qsort(auds, (size_t)na, sizeof *auds, cmp_start_track);
    for (int k = 0; k < O->nfx_clip; k++)
        if (O->fx_clip_num[k] > nv) {
            fprintf(stderr, "tved: --fx-clip %d=...: the project has only %d video clip(s) after the timeline is built\n",
                    O->fx_clip_num[k], nv);
            return NULL;
        }

    VEv **orig_vids = vids;
    VEv **split_alloc = NULL; int nsplit = 0;
    if (O->extra_keyframes) {
        vids = keyframe_split(&V, O, vids, &nv, &split_alloc, &nsplit);
    }

    /* write the project */
    int maxtrack = 0;
    for (int i = 0; i < nv; i++) if (vids[i]->track > maxtrack) maxtrack = vids[i]->track;
    char (*mpaths)[2048] = NULL, (*mnames)[128] = NULL;
    int nm = 0;
    Str lines = {0}, alines = {0};
    Count *fxdone = NULL, *fxskip = NULL, *fxnoop = NULL; int nfd = 0, nfs = 0, nfnoop = 0;
    Str noop_rows = {0}, skip_rows = {0};

    for (int i = 0; i < nv; i++) {
        VEv *e = vids[i];
        if (e->length <= 0.0005 || e->start >= total - 1e-6) continue;
        int t = O->last_in_front ? e->track + 1 : maxtrack - e->track + 1;
        double sxm, sym, tcx, tcy; int tfh, tfv;
        track_motion(&V, O, e, W, H, &sxm, &sym, &tfh, &tfv, &tcx, &tcy);
        double vlevel = e->level < 0 ? 0 : e->level > 1 ? 1 : e->level;
        if (e->track >= 0 && e->track < 512 && V.comp[e->track].level_has)
            vlevel *= V.comp[e->track].level;
        /* Vegas clip effects, then the track's effects (they run after the event's), in order */
        Str fxo = {0};
        if (!O->no_fx) {
            for (int k = 0; k < e->nfx; k++) {
                VFx *f = &e->fx[k];
                if (f->type >= 0) { emit_vfx(&fxo, f); count_add(&fxdone, &nfd, vfx_done_name(f)); }
                else if (f->type == VFX_NOOP) {
                    char key[512];
                    vfx_noop_key(f, key, sizeof key);
                    count_add(&fxnoop, &nfnoop, key);
                    if (O->fx_report) report_effect_row(&noop_rows, f, e->start, e->track, "no-op", vfx_noop_reason(f));
                } else if (f->type == VFX_UNKNOWN) {
                    char key[300];
                    snprintf(key, sizeof key, "'%s' (%.8s)", f->preset, f->plugin);
                    count_add(&fxskip, &nfs, key);
                    if (O->fx_report) report_effect_row(&skip_rows, f, e->start, e->track, "unsupported", "plugin is not implemented");
                }
            }
            if (e->track >= 0 && e->track < 512 && !e->trackfx_done)
                for (int k = 0; k < V.ntfx[e->track]; k++) {
                    VFx *f = &V.tfx[e->track][k];
                    if (f->type >= 0) { emit_vfx(&fxo, f); count_add(&fxdone, &nfd, vfx_done_name(f)); }
                    else if (f->type == VFX_NOOP) {
                        char key[512];
                        vfx_noop_key(f, key, sizeof key);
                        count_add(&fxnoop, &nfnoop, key);
                        if (O->fx_report) report_effect_row(&noop_rows, f, e->start, e->track, "no-op", vfx_noop_reason(f));
                    } else if (f->type == VFX_UNKNOWN) {
                        char key[300];
                        snprintf(key, sizeof key, "'%s' (%.8s)", f->preset, f->plugin);
                        count_add(&fxskip, &nfs, key);
                        if (O->fx_report) report_effect_row(&skip_rows, f, e->start, e->track, "unsupported", "plugin is not implemented");
                    }
                }
        }
        /* --fx-clip extras are appended after the project's effects */
        for (int k = 0; k < O->nfx_clip; k++) {
            if (O->fx_clip_num[k] != i + 1) continue;
            sa(&fxo, " fx=\"%s\"", O->fx_clip[k]);
            count_add(&fxdone, &nfd, O->fx_clip[k]);
        }
        Str fdf = {0};
        if (e->fade_in > 1e-6) sa(&fdf, " fadein=%.6f,%s", e->fade_in, fade_curve_name(e->fade_in_curve));
        if (e->fade_out > 1e-6) sa(&fdf, " fadeout=%.6f,%s", e->fade_out, fade_curve_name(e->fade_out_curve));
        if (e->gen >= 0) {
            VGen *g = &V.gen[e->gen];
            const char *mode = default_blend_of(&V, e);
            for (int k = 0; k < O->nblend; k++) if (O->blend_trk[k] == e->track + 1) mode = O->blend_mode[k];
            if (!strcmp(mode, "hide")) {
                sa(&lines, "# hidden %s layer on Vegas track %d (plugin compositing): %.6f %.6f\n",
                   g->type == 1 ? "solid" : g->type == 2 ? "text" : "noise", e->track + 1, e->start, e->length);
                sfree(&fxo); sfree(&fdf);
                continue;
            }
            Str bl = {0};
            if (strcmp(mode, "normal")) sa(&bl, " blend=%s", mode);
            if (g->type == 1 || g->type == 3 || g->type == 4 || g->type == 5) {
                double bw = W, bh = H;
                if (e->npc && !O->no_pancrop && fabs(e->pc[0].w) >= 1 && fabs(e->pc[0].h) >= 1) {
                    double k = fmin(W / fabs(e->pc[0].w), H / fabs(e->pc[0].h));
                    bw = fabs(e->pc[0].w) * k; bh = fabs(e->pc[0].h) * k;
                }
                bw *= sxm; bh *= sym;
                double x0 = fmax(0, pyround(tcx - bw / 2)), y0 = fmax(0, pyround(tcy - bh / 2));
                double x1 = fmin(W, pyround(tcx + bw / 2)), y1 = fmin(H, pyround(tcy + bh / 2));
                if (x1 - x0 < 2 || y1 - y0 < 2) { sfree(&bl); sfree(&fxo); continue; }
                int rw = ((int)(x1 - x0)) / 2 * 2, rh = ((int)(y1 - y0)) / 2 * 2;
                if (!(x0 == 0 && y0 == 0 && rw == W && rh == H)) sa(&bl, " x=%d y=%d w=%d h=%d", (int)x0, (int)y0, rw, rh);
            }
            if (g->type == 5) {
                sa(&lines, "color %d %.6f %.6f #000000", t, e->start, e->length);
                if (vlevel < 0.999) sa(&lines, " opacity=%.6f", vlevel);
                if (!bl.s) sa(&lines, " blend=screen");
                sa(&lines, "%s fx=\"lensflare:1,1,1,0.5,-0.5,0,0,0.5,1,1,0\"   # %s\n",
                   bl.s ? bl.s : "", g->name);
            } else if (g->type == 4) {
                sa(&lines, "color %d %.6f %.6f #000000", t, e->start, e->length);
                if (vlevel < 0.999) sa(&lines, " opacity=%.6f", vlevel);
                sa(&lines, "%s fx=\"gradbg:0,%d", bl.s ? bl.s : "", g->grad_n);
                for (int k = 0; k < g->grad_n * 3; k++)
                    sa(&lines, ",%.9g", g->grad_rgb[k / 3][k % 3]);
                sa(&lines, "\"%s   # %s\n", fdf.s ? fdf.s : "", g->name);
            } else if (g->type == 1) {
                double c[4];
                for (int k = 0; k < 4; k++) c[k] = fmax(0, fmin(1, g->rgba[k]));
                double op = c[3] * vlevel;
                sa(&lines, "color %d %.6f %.6f #%02x%02x%02x", t, e->start, e->length,
                   (int)pyround(c[0] * 255), (int)pyround(c[1] * 255), (int)pyround(c[2] * 255));
                if (op < 0.999) sa(&lines, " opacity=%.6f", op);
                sa(&lines, "%s%s%s   # %s\n", bl.s ? bl.s : "", fxo.s ? fxo.s : "", fdf.s ? fdf.s : "", g->name);
            } else if (g->type == 3) {
                sa(&lines, "noise %d %.6f %.6f", t, e->start, e->length);
                if (vlevel < 0.999) sa(&lines, " opacity=%.6f", vlevel);
                sa(&lines, "%s%s%s   # approximated\n", bl.s ? bl.s : "", fxo.s ? fxo.s : "", fdf.s ? fdf.s : "");
            } else {
                int px = (int)pyround(g->size / 2.0 * H / 360);
                sa(&lines, "text %d %.6f %.6f ", t, e->start, e->length);
                quote_tved(&lines, g->text);
                sa(&lines, " size=%d color=white", px < 8 ? 8 : px);
                if (g->font[0]) { sa(&lines, " font="); quote_tved(&lines, g->font); }
                int ax = g->align == 1 ? 1 : g->align == 2 ? 2 : 0;
                int ay = 0;
                if (g->has_pos) {
                    ax = g->px < 0.34 ? 1 : g->px > 0.66 ? 2 : 0;
                    ay = g->py < 0.34 ? 2 : g->py > 0.66 ? 1 : 0;
                }
                sa(&lines, " align=%s valign=%s", ax == 1 ? "left" : ax == 2 ? "right" : "center",
                   ay == 1 ? "top" : ay == 2 ? "bottom" : "center");
                if (vlevel < 0.999) sa(&lines, " opacity=%.6f", vlevel);
                sa(&lines, "%s%s\n", fxo.s ? fxo.s : "", fdf.s ? fdf.s : "");
            }
            sfree(&bl); sfree(&fxo); sfree(&fdf);
            continue;
        }
        double rate = e->rate > 0 ? e->rate : 1.0;
        const char *mn;
        mn = media_name_for(&mpaths, &mnames, &nm, e->name);
        sa(&lines, "video %d %.6f %.6f %s in=%.6f", t, e->start, e->length, mn, O->src_offset + e->offset * rate);
        if (fabs(rate - 1) > 1e-9) sa(&lines, " speed=%.6f", rate);
        if (e->reversed) sa(&lines, " reverse=1");
        int fh = tfh, fv = tfv;
        int haspc = e->npc && !O->no_pancrop &&
                    fmin(fmin(fabs(e->pc[0].w), fabs(e->pc[0].h)), fmin(fabs(e->pc[e->npc - 1].w), fabs(e->pc[e->npc - 1].h))) >= 1;
        if (haspc) {
            VKey *k0 = &e->pc[0], *k1 = &e->pc[e->npc - 1];
            int SW = 848, SH = 480;
            if (O->coord) sscanf(O->coord, "%dx%d", &SW, &SH);
            else if (e->pcw) { SW = e->pcw; SH = e->pch; }
            fh = (k0->w < 0) != tfh; fv = (k0->h < 0) != tfv;
            sa(&lines, " src=%dx%d win=%.4f,%.4f,%.4f,%.4f,%.4f", SW, SH, k0->cx, k0->cy, fabs(k0->w), fabs(k0->h), k0->rot * 180 / M_PI);
            if (e->npc > 1)
                sa(&lines, " win2=%.4f,%.4f,%.4f,%.4f,%.4f wint=%.6f", k1->cx, k1->cy, fabs(k1->w), fabs(k1->h),
                   k1->rot * 180 / M_PI, fmax(k1->t, 1e-3));
        }
        if (fh || fv) sa(&lines, " flip=%s", fh && !fv ? "h" : fv && !fh ? "v" : "hv");
        double rw = W * sxm, rh = H * sym, rx = tcx - rw / 2, ry = tcy - rh / 2;
        if (fabs(rx) > 0.5 || fabs(ry) > 0.5 || fabs(rw - W) > 0.5 || fabs(rh - H) > 0.5)
            sa(&lines, " x=%d y=%d w=%d h=%d", (int)pyround(rx), (int)pyround(ry), (int)pyround(rw), (int)pyround(rh));
        if (!O->no_track_shadow && e->track >= 0 && e->track < 512 && V.tm[e->track].shadow) {
            VTm *tm = &V.tm[e->track];
            sa(&lines, " shadow=%.4f,%.4f,%.4f,%.4f",
               tm->sh_dx * H, -tm->sh_dy * H, fabs(tm->sh_blur) * H, tm->sh_op);
        }
        if (fxo.s) sa(&lines, "%s", fxo.s);
        if (vlevel < 0.999) sa(&lines, " opacity=%.6f", vlevel);
        if (e->fade_in > 1e-6) sa(&lines, " fadein=%.6f,%s", e->fade_in, fade_curve_name(e->fade_in_curve));
        if (e->fade_out > 1e-6) sa(&lines, " fadeout=%.6f,%s", e->fade_out, fade_curve_name(e->fade_out_curve));
        sa(&lines, "\n");
        sfree(&fxo); sfree(&fdf);
    }
    for (int i = 0; i < na; i++) {
        VEv *e = auds[i];
        if (e->length <= 0.0005 || e->start >= total - 1e-6) continue;
        double rate = e->rate > 0 ? e->rate : 1.0;
        const char *mn;
        mn = media_name_for(&mpaths, &mnames, &nm, e->name);
        sa(&alines, "audio %d %.6f %.6f %s in=%.6f", e->track + 1, e->start, e->length, mn, O->src_offset + e->offset * rate);
        double avol = e->level;
        if (e->track >= 0 && e->track < 512 && V.comp[e->track].avolume_has)
            avol *= V.comp[e->track].avolume;
        if (fabs(rate - 1) > 1e-9) sa(&alines, " speed=%.6f", rate);
        if (e->reversed) sa(&alines, " reverse=1");
        double apitch = e->has_pitch ? e->pitch : 0;
        if (e->has_afx_pitch) apitch += e->afx_pitch;
        if (fabs(apitch) > 1e-6) sa(&alines, " pitch=%.4f", apitch);
        if (fabs(avol - 1) > 1e-6) sa(&alines, " vol=%.6f", avol);
        if (e->fade_in > 1e-6) sa(&alines, " fadein=%.6f,%s", e->fade_in, fade_curve_name(e->fade_in_curve));
        if (e->fade_out > 1e-6) sa(&alines, " fadeout=%.6f,%s", e->fade_out, fade_curve_name(e->fade_out_curve));
        for (int v = 0; v < e->nvstfx; v++) {
            sa(&alines, " vstfx="); quote_tved(&alines, e->vstfx[v]);
            if (e->vstpreset[v][0]) { sa(&alines, " vstpreset="); quote_tved(&alines, e->vstpreset[v]); }
            if (e->vstset[v][0]) { sa(&alines, " vstset="); quote_tved(&alines, e->vstset[v]); }
            if (e->vstchunk[v][0]) { sa(&alines, " vstchunk="); quote_tved(&alines, e->vstchunk[v]); }
        }
        sa(&alines, "\n");
    }
    Str out = {0};
    const char *vb = strrchr(vegfile, '/');
    sa(&out, "# imported by tved from %s\n", vb ? vb + 1 : vegfile);
    sa(&out, "# edit freely; `tved check` validates, `tved frame FILE TIME out.png` previews a frame\n");
    sa(&out, "size %dx%d\nfps %g\nrate %d\npitch %s\nlength %.6f\n", W, H, fps, ar, O->no_rubberband ? "resample" : "rubberband", total);
    if (O->font) { char fp[2048]; abs_path(O->font, fp, sizeof fp); sa(&out, "font "); quote_tved(&out, fp); sa(&out, "\n"); }
    sa(&out, "\n");
    for (int i = 0; i < nm; i++) { sa(&out, "media %s ", mnames[i]); quote_tved(&out, mpaths[i]); sa(&out, "\n"); }
    sa(&out, "\n# video (higher track = drawn on top)\n%s\n# audio\n%s", lines.s ? lines.s : "", alines.s ? alines.s : "");

    if (!O->quiet) {
        printf("%s: %dx%d, %g fps, %.3f s, %d video + %d audio clips\n", vb ? vb + 1 : vegfile, W, H, fps, total, nv, na);
        if (listing.s) printf("sources:\n%s", listing.s);
        for (int i = 0; i < nfd; i++) printf("Vegas effects copied: %s on %d clip(s)\n", fxdone[i].key, fxdone[i].n);
        if (nfnoop) {
            printf("Vegas effects suppressed (no visible change): %d effect(s)\n", count_total(fxnoop, nfnoop));
            for (int i = 0; i < nfnoop; i++) printf("  %s on %d clip(s)\n", fxnoop[i].key, fxnoop[i].n);
        }
        if (nfs) {
            printf("Vegas effects NOT copied yet: %d effect(s)\n", count_total(fxskip, nfs));
            for (int i = 0; i < nfs; i++) printf("  %s on %d clip(s)\n", fxskip[i].key, fxskip[i].n);
        }
        if (nsk) {
            printf("not rebuilt (no media file / generator):");
            for (int i = 0; i < nsk; i++) printf(" %s x%d%s", skipped[i].key, skipped[i].n, i + 1 < nsk ? "," : "");
            printf("\n");
        }
    }
    if (O->fx_report) {
        Str rep = {0};
        const char *vb = strrchr(vegfile, '/');
        sa(&rep, "# VEGAS import effect report\n\n");
        sa(&rep, "- Project: `%s`\n", vb ? vb + 1 : vegfile);
        sa(&rep, "- Format: %dx%d, %g fps, %.3f s\n", W, H, fps, total);
        sa(&rep, "- Copied effects: %d application(s)\n", count_total(fxdone, nfd));
        sa(&rep, "- Suppressed/no-op effects: %d application(s)\n", count_total(fxnoop, nfnoop));
        sa(&rep, "- Unsupported effects: %d application(s)\n\n", count_total(fxskip, nfs));
        sa(&rep, "## Suppressed / no-op effects\n\n");
        if (nfnoop) {
            sa(&rep, "| Kind | Track | Time (s) | Effect | Preset | Plugin | Reason |\n");
            sa(&rep, "|---|---:|---:|---|---|---|---|\n%s\n", noop_rows.s ? noop_rows.s : "");
        } else sa(&rep, "None.\n\n");
        sa(&rep, "## Unsupported effects\n\n");
        if (nfs) {
            sa(&rep, "| Kind | Track | Time (s) | Effect | Preset | Plugin | Reason |\n");
            sa(&rep, "|---|---:|---:|---|---|---|---|\n%s\n", skip_rows.s ? skip_rows.s : "");
        } else sa(&rep, "None.\n");
        char rp[2100];
        abs_path(O->fx_report, rp, sizeof rp);
        if (write_file(rp, rep.s)) {
            if (!O->quiet) printf("wrote FX report to %s\n", rp);
        } else fprintf(stderr, "tved: could not write FX report to %s\n", rp);
        sfree(&rep);
    }
    for (int i = 0; i < nsplit; i++) { free(split_alloc[i]->fx); if (split_alloc[i]->split_pc) free(split_alloc[i]->pc); free(split_alloc[i]); }
    free(split_alloc);
    free(vids);
    if (orig_vids != vids) free(orig_vids);
    free(auds); free(mpaths); free(mnames); free(skipped); free(fxdone); free(fxskip); free(fxnoop);
    sfree(&noop_rows); sfree(&skip_rows);
    free(music_media); free(used_v); free(used_a);
    sfree(&lines); sfree(&alines); sfree(&listing);
    return out.s;
}

/* Take the .veg options out of argv (the rest are render options). Returns the new argc. */
static int pull_veg_opts(int argc, char **argv, int from, VegOpt *O)
{
    memset(O, 0, sizeof *O);
    O->tu = 1e7;
    int w = from;
    for (int i = from; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        int num;
        char letter;
#define TAKE() do { if (!v) { fprintf(stderr, "tved: %s needs a value\n", a); exit(1); } i++; } while (0)
        if (sscanf(a, "-%c%d", &letter, &num) == 2 && (letter == 'm' || letter == 'a') && num >= 1 && num <= 64 &&
            strspn(a + 2, "0123456789") == strlen(a + 2)) {
            TAKE();
            (letter == 'm' ? O->repl_m : O->repl_a)[num - 1] = argv[i];
        }
        else if (!strcmp(a, "--media-dir")) { TAKE(); O->media_dir = argv[i]; }
        else if (!strcmp(a, "--media")) { TAKE(); if (O->nmedia_over < 64) O->media_over[O->nmedia_over++] = argv[i]; }
        else if (!strncmp(a, "--skip-audio=", 13)) { if (O->nskip < 64) O->skip_audio[O->nskip++] = (char *)a + 13; }
        else if (!strcmp(a, "--skip-audio")) { TAKE(); if (O->nskip < 64) O->skip_audio[O->nskip++] = argv[i]; }
        else if (!strcmp(a, "--all-media")) { TAKE(); O->all_media = argv[i]; }
        else if (!strcmp(a, "--musicoverride")) { TAKE(); O->music_override = argv[i]; }
        else if (!strcmp(a, "--music")) { TAKE(); O->music = argv[i]; }
        else if (!strcmp(a, "--fx-report")) { TAKE(); O->fx_report = argv[i]; }
        else if (!strcmp(a, "--font")) { TAKE(); O->font = argv[i]; }
        else if (!strcmp(a, "--coord")) { TAKE(); O->coord = argv[i]; }
        else if (!strcmp(a, "--size")) { TAKE(); if (sscanf(argv[i], "%dx%d", &O->size_w, &O->size_h) != 2) { fprintf(stderr, "tved: --size WxH\n"); exit(1); } O->size_w &= ~1; O->size_h &= ~1; }
        else if (!strcmp(a, "--fps")) { TAKE(); O->fps = atof(argv[i]); }
        else if (!strcmp(a, "--ar")) { TAKE(); O->ar = atoi(argv[i]); }
        else if (!strcmp(a, "--limit")) { TAKE(); O->limit = atof(argv[i]); }
        else if (!strcmp(a, "--src-offset")) { TAKE(); O->src_offset = atof(argv[i]); }
        else if (!strcmp(a, "--time-unit")) { TAKE(); O->tu = atof(argv[i]); if (O->tu <= 0) O->tu = 1e7; }
        else if (!strcmp(a, "--blend")) {
            TAKE();
            char *eq = strchr(argv[i], '=');
            if (!eq || O->nblend >= 64) { fprintf(stderr, "tved: --blend TRACK=MODE\n"); exit(1); }
            O->blend_trk[O->nblend] = atoi(argv[i]);
            snprintf(O->blend_mode[O->nblend++], 16, "%s", eq + 1);
        }
        else if (!strcmp(a, "--fx-clip")) {
            TAKE();
            const char *eq = strchr(argv[i], '=');
            int idx = eq ? atoi(argv[i]) : 0;
            if (!eq || idx < 1 || O->nfx_clip >= 64) {
                fprintf(stderr, "tved: --fx-clip N=EFFECT[=VALUE]  e.g. 3=tv 8=wavev 1=invert 1=hue=180 1=punch=1  (N = clip number on the video track)\n");
                exit(1);
            }
            const char *name = eq + 1, *val = strchr(name, '=');
            char nm[32] = "", out[512] = "";
            if (val) { snprintf(nm, sizeof nm, "%.*s", (int)(val - name), name); val++; }
            else snprintf(nm, sizeof nm, "%s", name);
            if (!strcmp(nm, "tv")) snprintf(out, sizeof out, "tv:1");
            else if (!strcmp(nm, "wavev")) snprintf(out, sizeof out, "wavev:1");
            else if (!strcmp(nm, "invlum")) snprintf(out, sizeof out, "invlum:1");
            else if (!strcmp(nm, "invert")) snprintf(out, sizeof out, "invert:%s", val ? val : "1");
            else if (!strcmp(nm, "gray")) snprintf(out, sizeof out, "gray:%s", val ? val : "1");
            else if (!strcmp(nm, "hue")) snprintf(out, sizeof out, "hsl:%.9g,1,1", (val ? atof(val) : 1.0) / 360.0);
            else if (!strcmp(nm, "sat")) snprintf(out, sizeof out, "hsl:0,%s,1", val ? val : "1");
            else if (!strcmp(nm, "bright")) snprintf(out, sizeof out, "bricon:%s,0", val ? val : "0");
            else if (!strcmp(nm, "contrast")) snprintf(out, sizeof out, "bricon:0,%.9g", (val ? atof(val) : 1.0) - 1.0);
            else if (!strcmp(nm, "punch")) snprintf(out, sizeof out, "punch:%s", val ? val : "1");
            else if (!strcmp(nm, "chmix")) snprintf(out, sizeof out, "chmix:%s", val ? val : "");
            else if (strchr(nm, ':')) snprintf(out, sizeof out, "%s", nm);
            else if (val) snprintf(out, sizeof out, "%s:%s", nm, val);
            else snprintf(out, sizeof out, "%s:1", nm);
            O->fx_clip_num[O->nfx_clip] = idx;
            snprintf(O->fx_clip[O->nfx_clip++], sizeof O->fx_clip[0], "%s", out);
        }
        else if (!strcmp(a, "--no-video")) O->no_video = 1;
        else if (!strcmp(a, "--no-pancrop")) O->no_pancrop = 1;
        else if (!strcmp(a, "--no-track-shadow")) O->no_track_shadow = 1;
        else if (!strcmp(a, "--no-speed")) O->no_speed = 1;
        else if (!strcmp(a, "--no-cutoff")) O->no_cutoff = 1;
        else if (!strcmp(a, "--last-in-front")) O->last_in_front = 1;
        else if (!strcmp(a, "--no-rubberband")) O->no_rubberband = 1;
        else if (!strcmp(a, "--no-generators")) O->no_generators = 1;
        else if (!strcmp(a, "--no-fx")) O->no_fx = 1;
        else if (!strcmp(a, "--enable-extra-keyframes")) O->extra_keyframes = 1;
        else if (!strcmp(a, "--enable-multipitch")) g_multipitch_enabled = 1;
        else if (!strcmp(a, "--vst-plugin")) { TAKE(); vst_add(argv[i], 0); }
        else if (!strcmp(a, "--modern-vst-plugin")) { TAKE(); vst_add(argv[i], 1); }
        else if (!strcmp(a, "--multiple-vsts")) {
            if (v && v[0] != '-') { vst_add_list(v); i++; }
            else vst_add_list("");
        }
        else {
            if (!strcmp(a, "--no-audio")) O->no_audio = 1;   /* also a render option: keep it */
            argv[w++] = argv[i];
            continue;
        }
#undef TAKE
    }
    return w;
}

/* `tved veginfo`: what's in a Vegas project */
static int veg_info(const char *file, double tu)
{
    Veg V;
    if (!load_veg(&V, file, tu)) return 1;
    printf("%s\n  project: %dx%d, %g fps\n  sources:\n", file, V.proj_w, V.proj_h, V.proj_fps);
    for (int i = 0; i < V.nmedia; i++) printf("    %-36s %s\n", V.mname[i], V.mpath[i]);
    int maxt = -1;
    for (int i = 0; i < V.nev; i++) if (V.ev[i].track > maxt) maxt = V.ev[i].track;
    printf("  tracks (first = in front in Vegas):\n");
    for (int t = 0; t <= maxt; t++) {
        int n = 0, npc = 0, nfx = 0, kind = -1; double s = 1e18, e2 = 0;
        char name[512] = "";
        for (int i = 0; i < V.nev; i++) {
            VEv *e = &V.ev[i];
            if (e->track != t) continue;
            n++; kind = e->kind; s = fmin(s, e->start); e2 = fmax(e2, e->start + e->length);
            if (e->npc) npc++;
            nfx += e->nfx;
            if (!name[0]) snprintf(name, sizeof name, "%s", e->gen >= 0 ? (V.gen[e->gen].type == 1 ? "(solid color)" : V.gen[e->gen].type == 2 ? "(text)" : "(noise)") : e->name);
        }
        if (!n) continue;
        printf("    %2d %-5s %4d clips  %8.3f-%8.3f s  %-28.28s", t + 1, kind == 0 ? "audio" : kind == 1 ? "video" : "?", n, s, e2, name);
        if (npc) printf("  pan/crop %d", npc);
        if (t < 512 && V.tm[t].has) {
            printf("  motion x=%.3g y=%.3g", V.tm[t].x, V.tm[t].y);
            if (V.tm[t].shadow) printf(" shadow %.3g,%.3g blur %.3g", V.tm[t].sh_dx, V.tm[t].sh_dy, V.tm[t].sh_blur);
        }
        if (t < 512 && V.comp[t].has && (V.comp[t].a || V.comp[t].plug)) printf("  composite %u%s", V.comp[t].a, V.comp[t].plug ? "+plugin" : "");
        if (t < 512) nfx += V.ntfx[t];
        if (nfx) printf("  effects %d", nfx);
        printf("\n");
    }
    if (V.ngen) {
        printf("  generators:\n");
        for (int g = 0; g < V.ngen; g++) {
            VGen *G = &V.gen[g];
            if (G->type == 1) printf("    solid '%s' rgba %.2f %.2f %.2f %.2f\n", G->name, G->rgba[0], G->rgba[1], G->rgba[2], G->rgba[3]);
            else if (G->type == 2) {
                printf("    text \"%s\" size %d", G->text, G->size);
                if (G->font[0]) printf(" font '%s'", G->font);
                printf(" align %s\n", G->align == 1 ? "left" : G->align == 2 ? "right" : "center");
            }
            else printf("    noise texture\n");
        }
    }
    int fx = 0;
    for (int i = 0; i < V.nev; i++) fx += V.ev[i].nfx;
    for (int t = 0; t < 512; t++) fx += V.ntfx[t];
    if (fx) {
        printf("  clip effects:\n");
        for (int i = 0; i < V.nev; i++)
            for (int k = 0; k < V.ev[i].nfx; k++)
                printf("    track %d at %.3f s: %s%s '%s'\n", V.ev[i].track + 1, V.ev[i].start,
                       vfx_display_type(&V.ev[i].fx[k]), V.ev[i].fx[k].type == VFX_NOOP ? " (no-op)" : "",
                       V.ev[i].fx[k].name[0] ? V.ev[i].fx[k].name : V.ev[i].fx[k].plugin);
        for (int t = 0; t < 512; t++)
            for (int k = 0; k < V.ntfx[t]; k++)
                printf("    track %d (track FX): %s%s '%s'\n", t + 1,
                       vfx_display_type(&V.tfx[t][k]), V.tfx[t][k].type == VFX_NOOP ? " (no-op)" : "",
                       V.tfx[t][k].name[0] ? V.tfx[t][k].name : V.tfx[t][k].plugin);
    }
    return 0;
}

/* render/check/frame/timeline on a .veg: convert to a temporary tved project and load that */
static int load_veg_project(Project *P, const char *vegfile, VegOpt *O, char *tmp, size_t tmpn)
{
    char *text = veg_to_tved(vegfile, O);
    if (!text) return 0;
    const char *td = getenv("TMPDIR");
    snprintf(tmp, tmpn, "%s/tved-import-%ld.tved", td && td[0] ? td : ".", (long)getpid());
    if (!write_file(tmp, text)) { free(text); return 0; }
    free(text);
    int ok = load_project(P, tmp, NULL);
    return ok;
}

/* -------------------------------------------------------------- commands */

static const char *EXAMPLE =
"# tved project. One setting or one clip per line; '# ' starts a comment.\n"
"# Times are seconds (2.5) or minutes:seconds (1:02.5). Sizes/positions are in pixels\n"
"# of the project size below. Higher video track numbers are drawn on top.\n"
"\n"
"size 1280x720\n"
"fps 25\n"
"rate 44100\n"
"pitch resample          # or: rubberband (better quality, slower)\n"
"# font /system/fonts/Roboto-Regular.ttf\n"
"\n"
"media clip  clip.mp4    # paths are relative to this file\n"
"media song  song.mp3\n"
"\n"
"# av = video + its own sound.   av TRACK START LENGTH MEDIA [options]\n"
"av    1  0    2     clip  in=1.5\n"
"av    1  2    1     clip  in=1.5 speed=2 pitch=12        # twice as fast, an octave up\n"
"video 1  3    2     clip  in=4   flip=1\n"
"\n"
"# picture-in-picture: x y w h place the clip; win zooms into the source (Pan/Crop)\n"
"video 2  0.5  2.5   clip  in=0 x=880 y=40 w=360 h=202 opacity=0.9\n"
"# win is in the source's own pixels: for a 1280x720 file this zooms from 2x in to 2x out\n"
"video 2  3    2     clip  in=6 win=640,360,640,360 win2=640,360,2560,1440\n"
"\n"
"# effects: flip=h|v|hv  hue= sat= bright= contrast= gray=1 invert=1  swirl=DEG[,RADIUS]\n"
"video 3  2    0.5   clip  in=2 flip=v hue=180 sat=2\n"
"video 3  3.5  1     clip  in=8 swirl=360,1.5 invert=1\n"
"# Vegas effects: fx=\"NAME:numbers\" (repeatable, in order). Examples:\n"
"video 3  4.5  0.5   clip  in=2 tv=1 punch=0.5\n"
"video 3  5.0  0.5   clip  in=3 fx=\"sepia:0.7,0.2,0.8,0.65,0.5\" fx=\"gradient:0.8,2,0,0,0,0,1,1,1,1\"\n"
"video 3  5.5  0.5   clip  in=4 fx=\"vswirl:1,0,0,1,1\" fx=\"vwave:2,2,0.02,0.02,0,0\" fx=\"cookie:0,0,0.3,0.05,0.02,1,1,0.5,0.5,1,0.5,0.2\"\n"
"# more: bulge=0.6 (fisheye) / bulge=-0.6 (pinch) blur=4 sharpen=1 pixelate=12 mirror=left edges=1 shadow=1\n"
"#       fx=\"ripple:20,1,20,0.5,0.5,0\" (S_WarpWaves/STRipple radial ripple)\n"
"#       fadein=0.5,smooth fadeout=0.8,fast\n"
"# audio: vibrato=6,0.5 tremolo=8 echo=250,0.4 reverb=0.5 chorus=1 flanger=1 phaser=1\n"
"#        bass=8 treble=-6 lowpass=800 highpass=300 crush=6 fadein=0.2 fadeout=0.5\n"
"\n"
"color 3  4.5  0.5   #ffffff  blend=addition              # white flash\n"
"text  4  0    1.5   \"Hello!\"  size=72 color=yellow y=60\n"
"\n"
"audio 2  0    5     song  vol=0.6\n";

static void usage(void)
{
    puts("tved - tiny text-driven video editor (renders with ffmpeg)\n"
         "\n"
         "  tved new      PROJECT                 write an example project to start from\n"
         "  tved check    PROJECT                 validate it and list every clip with its numbers\n"
         "  tved timeline PROJECT [WIDTH]         draw the tracks as text\n"
         "  tved frame    PROJECT TIME OUT.png    render one frame (fast preview)\n"
         "  tved render   PROJECT -o OUT.mp4 [options]\n"
         "  tved exportsh PROJECT [-o SCRIPT.sh] [--video OUT.mp4] [options]\n"
         "                                              write a standalone shell script with the ffmpeg commands\n"
         "  tved edit     PROJECT [veg options]  VEGAS-style terminal timeline editor\n"
         "  tved import   X.veg|X.vf [veg options] [-o X.tved]   turn a Vegas project into a tved project\n"
         "  tved veginfo  X.veg|X.vf                    list a Vegas project's tracks, sources, effects\n"
         "  tved relink   PROJECT [-o OUT] [--search DIR]  find missing media by filename\n"
         "  tved pack     PROJECT -o DIR [--search DIR]    copy media and write a portable project\n"
         "\n"
         "PROJECT can also be a .veg or .vf file (render, check, frame, timeline and exportsh import it on the fly).\n"
         "Vegas import options (for import, render, frame, edit, exportsh):\n"
         "  --media-dir DIR            find the sources in DIR (by file name)\n"
         "  --media NAME=FILE          use FILE for the source called NAME\n"
         "  --all-media FILE           use FILE for every source\n"
         "  --fx-report FILE           write a detailed report of suppressed/no-op and unsupported effects\n"
         "  --musicoverride FILE       required (no default): replace music sources with FILE\n"
         "  --music (path to audio/video here)   replace MP3/WAV music sources (optional; also works on .tved render/frame)\n"
         "  -m1 FILE -m2 ...           replace the 1st, 2nd... video source (numbered by first use)\n"
         "  -a1 FILE -a2 ...           the same for audio sources\n"
         "  --skip-audio NAME          leave out that source's sound (repeatable)\n"
         "  --size WxH --fps N --ar HZ (default: the project's own)   --limit SEC  --src-offset SEC\n"
         "  --no-speed --no-cutoff --no-pancrop --no-track-shadow --no-generators --no-fx --no-video --no-rubberband\n"
         "  --enable-extra-keyframes  split animated OFX effects into interpolated clip segments\n"
         "  --enable-multipitch       allow multipitch= audio clips (finds or downloads multipitch)\n"
         "  --vst-plugin FILE         bridge one VST2 DLL or native program\n"
         "  --modern-vst-plugin FILE  bridge a VST3 plugin (64-bit, via bundled host)\n"
         "  --multiple-vsts [DIRS]    scan dirs for VSTs/native programs (default: .)\n"
         "  --fx-clip N=EFFECT[=VALUE]  extra effect on video clip N (tv wavev invert gray hue sat punch ripple ...)\n"
         "  --last-in-front  --blend TRACK=MODE  --font FILE  --coord WxH  --time-unit N (default 1e7)\n"
         "\n"
         "render / frame options:\n"
         "  --music FILE        on a .tved project, replace MP3/WAV/audio-only sources\n"
         "  --from T --to T     render only part of the timeline\n"
         "  --size WxH          output size (positions scale with it); --preview = half size + ultrafast\n"
         "  --preset NAME       libx264/libx265 speed: ultrafast superfast veryfast faster fast medium slow\n"
         "                      slower veryslow (default veryfast; 'normal' = medium)\n"
         "  --crf N             quality for libx264/libx265/vp9 (default 18, lower = better)\n"
         "  -c:v CODEC          video encoder (default libx264; e.g. h264_mediacodec on Android)\n"
         "  --vb RATE           bitrate for encoders without crf (default 8M for hardware encoders)\n"
         "  --ab RATE           AAC bitrate (default 192k)\n"
         "  --chunk SEC         render in pieces of this length (default 2; smaller = less memory)\n"
         "  -j N                render N pieces at once (default 1; 2-3 helps on 8-core phones)\n"
         "  --seek              give every clip its own input that jumps to its in-point: faster when\n"
         "                      clips come from all over a long source (default: decode each file once)\n"
         "  --no-audio          picture only\n"
         "  --keep              keep the per-chunk filter graphs and parts\n"
         "  --print             print the ffmpeg commands instead of running them\n"
         "\n"
         "exportsh options:\n"
         "  -o FILE, --script FILE   shell script to write (default: PROJECT.sh; '-' = stdout)\n"
         "  --video FILE             video file named inside the script (default: PROJECT.mp4)\n"
         "  --print                  print the script to stdout instead of writing it\n"
         "\n"
         "project lines:\n"
         "  size WxH | fps N | rate HZ | font FILE | pitch resample|rubberband | background COLOR | length T\n"
         "  media NAME FILE\n"
         "  outputfx \"NAME[:numbers]\"                project-wide video output effect (after compositing)\n"
         "  video|audio|av TRACK START LENGTH MEDIA  [in= speed= reverse=1 pitch= vol= x= y= w= h= opacity=\n"
         "                                            win=cx,cy,w,h[,rot] win2=... wint=T  + effects]\n"
         "  color TRACK START LENGTH COLOR           [x= y= w= h= opacity= blend=MODE]\n"
         "  noise TRACK START LENGTH                 [color= x= y= w= h= opacity= blend=MODE]\n"
         "  text  TRACK START LENGTH \"TEXT\"          [size= color= font= align=left|center|right\n"
         "                                             valign=top|center|bottom x= y= opacity=]\n"
         "\n"
         "  in     where to start in the source (seconds)   speed  playback rate (2 = twice as fast)\n"
         "  reverse=1  play the clip backwards              pitch  semitones (+12 = octave up)\n"
         "  vol    volume (1 = unchanged)              volkey=T,V;T,V  animated audio gain\n"
         "  pitchkey=T,S;T,S  animated pitch in semitones (smooth with pitch rubberband)\n"
         "  multipitch=S1,S2,...  multi-voice pitch mix (needs --enable-multipitch)\n"
         "  vstfx=\"NAME\"  audio-side VST effect marker (needs --vst-plugin)\n"
         "  vstpreset=\"NAME\"  saved VST preset/program name\n"
         "  vstset=\"i=v;...\"  saved VST2 parameter values\n"
         "  vstchunk=\"BASE64\"  saved VST2 program chunk\n"
         "  native programs: ov vocodex 4orm grumble vocoder (next to tved or TVED_PROGRAMS)\n"
         "  x y w h  where the clip's frame goes (default: the whole frame). The picture is fitted\n"
         "         inside keeping its shape; the rest is see-through, so lower tracks show\n"
         "  win    Pan/Crop like Vegas: the part of the source to show, centre x,y and width,height\n"
         "         in the source's own pixels (src=WxH, default: the file's size). A window bigger\n"
         "         than the source zooms out (picture-in-picture); win2 animates it to a second\n"
         "         window over wint seconds (default: the clip length); rot is degrees\n"
         "\n"
         "video effects:\n"
         "  flip=h|v|hv   mirror left-right (h, same as flip=1), upside down (v) or both\n"
         "  hue=DEG       rotate the colours (e.g. 180)     sat=N    saturation (0 = grey, 2 = vivid)\n"
         "  bright=N      -1..1 (0 = unchanged)              contrast=N  (1 = unchanged)\n"
         "  gray=1        black and white                    invert=1 negative colours\n"
         "  swirl=DEG[,R] twist the picture DEG degrees at the centre, fading out at radius R\n"
         "                (1 = circle touching the shorter edge, default; 2 = reaches the corners)\n"
         "  bulge=A[,R]   Pinch/Bulge like Vegas: 1 = strongest fisheye, -1 = strongest pinch\n"
         "                (pinch=A is bulge=-A, fisheye=A is bulge=A; R = radius, default 1)\n"
         "  blur=PX       soften (pixels)                       sharpen=A   0..5 (1 = a little)\n"
         "  pixelate=N    blocks of N pixels                    edges=1     outline the edges\n"
         "  mirror=left|right|top|bottom  keep that half and mirror it onto the other\n"
         "  fadein=SEC[,CURVE] fadeout=SEC[,CURVE]  fade to/from transparent\n"
         "                CURVE: linear (default audio) fast slow smooth (default video) sharp\n"
         "  shadow=DX,DY[,BLUR[,OPACITY]]  drop shadow (pixels; default 8,8,6,0.6; shadow=1 = default)\n"
         "  tv=1 / wavev=1  TV / VHS wobble          invlum=1  invert brightness only\n"
         "  fx=\"tv:...,LINE_SYNC\"  fourth TV value: 0 = full line sync, 1 = clean\n"
         "  punch=A       0..2 contrast+colour boost  chmix=9 weights  channel mixer\n"
         "  fx=\"NAME[:numbers]\"  any Vegas effect, repeatable and applied in order:\n"
         "    invert=A gray=A hsl=H,S,L sepia=A or sepia=STRENGTH,FALLOFF,R,G,B\n"
         "    bricon=BRIGHT,CONTRAST matrix=12 values lab=L,A,B,INVERT,DESAT\n"
         "    cc=SAT,GAIN,OFFSET gradient=AMOUNT,COUNT,pos,r,g,b,...\n"
         "    linearblur=ANGLE,AMOUNT radialblur=AMOUNT,CX,CY gblur=H,V threshold=T\n"
         "    curves=COUNTS,HOK,x,y,inX,inY,outX,outY,...  (VEGAS Color Curves; usually imported)\n"
         "    seccc=ROT,SAT,GAMMA,GAIN,OFFSET,LO,HI,SMOOTH,HUEC,HUEW,HUES\n"
         "    newspaper=TYPE,DOTSIZE  lightrays=X,Y,R,G,B,SENS,STRENGTH,BOUND,RX,RY,FEATHER,BLEND,NOISE\n"
         "    border=TYPE,SIZE,ANGLE,R,G,B,A  bumpmap=TYPE,INTENSITY,FOCUS,AMBIENCE,SHINE,HEIGHT,CHANNEL,WHITEHIGH,SX,SY,SZ,DX,DY\n"
         "    lensflare=R,G,B,X,Y,LENSTYPE,TINT,INTENSITY,BLEND,SIZE,PERSPECTIVE\n"
         "    glow=RADIUS,INTENSITY,THRESHOLD,R,G,B,SAT,HUE,VIGNETTE,MONOCHROME\n"
         "    echo=FRAMES,OPACITY shake=AMPLITUDE,FREQUENCY vignette=STRENGTH,RADIUS,SOFTNESS,CX,CY\n"
         "    crop=ANCHOR,XSCALE,YSCALE,X,Y,ANGLE,OPACITY\n"
         "    levels=CHANNEL,IN_LO,IN_HI,OUT_LO,OUT_HI,GAMMA\n"
         "    chromakey=R,G,B,LOW,HIGH,BLUR[,SHOWMASK]\n"
         "    aeghost=AMOUNT,RADIUS,R,G,B linedraw=MODE,R,G,B,STRENGTH glowpro=RADIUS,INTENSITY,R,G,B\n"
         "    wiggle=AMOUNT,FREQ,SPEED fisheye=AMOUNT,CX,CY duochrome=R0,G0,B0,R1,G1,B1[,MIX]\n"
         "    3dshadow=SCALE,DX%,DY%,DEPTH%,LAYERS,BLUR%,OPACITY  floating card with an extruded shadow\n"
         "    deform=14 values|divided|multiplied|shear-horizontally|...\n"
         "    vswirl=AMOUNT,CX,CY,SX,SY[,LINEAR]  Vegas Swirl (LINEAR=1: linear falloff)\n"
         "    vwave=H_SPEED,H_FREQ,H_AMP,H_PHASE,V_SPEED,V_FREQ,V_AMP,V_PHASE[,SEPARATE[,NO_CLIP]]\n"
         "             Vegas Wave; six-value VF,HF,VA,HA,VP,HP is also accepted; flags accept 0/1 or true/false\n"
         "    ripple=AMP,HZ,WAVELENGTH,CX,CY,PHASE  radial ripple\n"
         "    cookie=SHAPE,METHOD,SIZE,FEATHER,BORDER,REPX,REPY,CX,CY,R,G,B\n"
         "    spherize=AMOUNT,CX,CY,SX,SY vpinch=AMOUNT,CX,CY,SX,SY\n"
         "             SX/SY are VEGAS Scaling: 1.0 reaches the frame edge, 0.5 is half frame\n"
         "    timecode=FORMAT,HALIGN,VALIGN,WIDTH,HEIGHT   event timecode overlay\n"
         "    vpixelate=BX,BY  Vegas pixel blocks     film=0..7  Film Effects / NewBlue film looks\n"
         "    radialpixelate=LEVEL,CX,CY,TYPE  radial (0) / concentric (1) pixelate\n"
         "    addnoise=LEVEL,MONO,GAUSSIAN,ANIMATE  VEGAS Add Noise (LEVEL 0..1)\n"
         "    minmax=MAX,H_RANGE,V_RANGE,CIRCULAR  VEGAS Min and Max\n"
         "    layerdim=SHADOW_TYPE,HEIGHT,BLUR,OPACITY,GLOW,GLOW_AMOUNT,R,G,B,DIRECTION\n"
         "    defocus=RADIUS  Defocus/bloom approximation\n"
         "    gradbg=ANGLE,COUNT,R,G,B,...  linear multi-stop background gradient\n"
         "    colorpencil=SAT,BRIGHT,CONTRAST,DETAIL,FILL,R,G,B  colored-pencil approximation\n"
         "    linesync=SYNC   VEGAS TV line-sync displacement (0 = full, 1 = clean)\n"
         "\n"
         "audio effects (audio and av clips):\n"
         "  vibrato=HZ[,DEPTH]   pitch wobble (e.g. 6,0.5)       tremolo=HZ[,DEPTH]  volume wobble\n"
         "  echo=MS[,DECAY]      one echo (e.g. 250,0.4)          reverb=AMOUNT       0..1 room sound\n"
         "  chorus=1  flanger=1  phaser=1                         crush=BITS  bitcrusher (e.g. 6)\n"
         "  bass=DB  treble=DB   boost/cut (e.g. bass=8)          lowpass=HZ  highpass=HZ\n"
         "  fadein=SEC[,CURVE]  fadeout=SEC[,CURVE]  (same curves as video)\n"
         "\n"
         "  blend  normal addition subtract multiply screen overlay difference lighten darken ...\n"
         "         (color/noise clips)\n"
         "\n"
         "Import a Vegas project:  tved import project.veg --all-media clip.mp4 -o project.tved\n"
         "Or edit it directly:     tved edit project.veg --all-media clip.mp4");
}

static int parse_opts(Opt *o, Project *P, int argc, char **argv, int i)
{
    memset(o, 0, sizeof *o);
    o->vcodec = "libx264"; o->preset = "veryfast"; o->crf = 18; o->ab = "192k"; o->chunk = 2; o->jobs = 1;
    o->shared = 1;
    o->W = P->W; o->H = P->H;
    int preview = 0;
    for (; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
#define NEEDV() do { if (!v) { fprintf(stderr, "tved: %s needs a value\n", a); return 0; } i++; } while (0)
        if (!strcmp(a, "-o")) { NEEDV(); o->out = v; }
        else if (!strcmp(a, "--from")) { NEEDV(); if (!parse_time(v, &o->from)) goto bad; }
        else if (!strcmp(a, "--to")) { NEEDV(); if (!parse_time(v, &o->to)) goto bad; }
        else if (!strcmp(a, "--size")) {
            NEEDV(); int w, h; char x;
            if (sscanf(v, "%d%c%d", &w, &x, &h) != 3 || w < 16 || h < 16) goto bad;
            o->W = w & ~1; o->H = h & ~1; o->scale_given = 1;
        }
        else if (!strcmp(a, "--music") || !strcmp(a, "--musicoverride")) { NEEDV(); o->music = v; }
        else if (!strcmp(a, "--preview")) preview = 1;
        else if (!strcmp(a, "--preset")) {
            NEEDV();
            static char p[32];
            int n = 0;
            for (const char *s = v; *s && n < 31; s++) if (!isspace((unsigned char)*s) && *s != '-' && *s != '_') p[n++] = (char)tolower((unsigned char)*s);
            p[n] = 0;
            if (!strcmp(p, "normal") || !strcmp(p, "default")) strcpy(p, "medium");
            const char *ok[] = {"ultrafast","superfast","veryfast","faster","fast","medium","slow","slower","veryslow","placebo",NULL};
            int good = 0;
            for (int k = 0; ok[k]; k++) if (!strcmp(p, ok[k])) good = 1;
            if (!good) { fprintf(stderr, "tved: --preset '%s': use ultrafast superfast veryfast faster fast medium slow slower veryslow\n", v); return 0; }
            o->preset = p;
        }
        else if (!strcmp(a, "--crf")) { NEEDV(); double d; if (!parse_num(v, &d) || d < 0 || d > 63) goto bad; o->crf = (int)d; }
        else if (!strcmp(a, "-c:v") || !strcmp(a, "--vcodec")) { NEEDV(); o->vcodec = v; }
        else if (!strcmp(a, "--vb")) { NEEDV(); o->vb = v; }
        else if (!strcmp(a, "--ab")) { NEEDV(); o->ab = v; }
        else if (!strcmp(a, "--chunk")) { NEEDV(); if (!parse_num(v, &o->chunk) || o->chunk < 0.5) goto bad; }
        else if (!strcmp(a, "-j")) { NEEDV(); double d; if (!parse_num(v, &d) || d < 1 || d > 16) goto bad; o->jobs = (int)d; }
        else if (!strcmp(a, "--no-audio")) o->no_audio = 1;
        else if (!strcmp(a, "--shared")) o->shared = 1;
        else if (!strcmp(a, "--seek")) o->shared = 0;
        else if (!strcmp(a, "--keep")) o->keep = 1;
        else if (!strcmp(a, "--print")) o->print_only = 1;
        else if (!strcmp(a, "--enable-multipitch")) g_multipitch_enabled = 1;
        else if (!strcmp(a, "--vst-plugin")) { NEEDV(); vst_add(v, 0); }
        else if (!strcmp(a, "--modern-vst-plugin")) { NEEDV(); vst_add(v, 1); }
        else if (!strcmp(a, "--multiple-vsts")) {
            if (v && v[0] != '-') { vst_add_list(v); i++; }
            else vst_add_list("");
        }
        else { fprintf(stderr, "tved: unknown option %s (see `tved help`)\n", a); return 0; }
        continue;
bad:
        fprintf(stderr, "tved: bad value for %s: '%s'\n", a, v);
        return 0;
#undef NEEDV
    }
    if (preview) {
        if (!o->scale_given) { o->W = (P->W / 2) & ~1; o->H = (P->H / 2) & ~1; }
        o->preset = "ultrafast";
    }
    return 1;
}

/* ================================================================== TUI editor
 * A VEGAS-like terminal editor. It keeps the project as text lines, so moving or
 * trimming a clip is a small edit to its line; effects and comments survive
 * untouched. The preview is a low-resolution frame drawn with half blocks. */

typedef struct { char **v; int n, cap; } TextLines;

static void tl_add(TextLines *L, const char *s)
{
    if (L->n >= L->cap) {
        L->cap = L->cap ? L->cap * 2 : 64;
        L->v = xrealloc(L->v, sizeof *L->v * (size_t)L->cap);
    }
    L->v[L->n++] = strdup(s);
}

static void tl_free(TextLines *L)
{
    for (int i = 0; i < L->n; i++) free(L->v[i]);
    free(L->v);
    memset(L, 0, sizeof *L);
}

static void tl_load(TextLines *L, const char *path)
{
    memset(L, 0, sizeof *L);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) >= 0) tl_add(L, line);
    free(line);
    fclose(f);
}

static void tl_from_text(TextLines *L, const char *text)
{
    memset(L, 0, sizeof *L);
    const char *p = text;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p + 1) : strlen(p);
        char *s = malloc(n + 1);
        memcpy(s, p, n);
        s[n] = 0;
        tl_add(L, s);
        free(s);
        if (!e) break;
        p = e + 1;
    }
}

static int tl_write(TextLines *L, const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    for (int i = 0; i < L->n; i++) {
        size_t n = strlen(L->v[i]);
        if (n) fwrite(L->v[i], 1, n, f);
        if (!n || L->v[i][n - 1] != '\n') fputc('\n', f);
    }
    return fclose(f) == 0;
}

static void tl_insert(TextLines *L, int at, char *s)
{
    if (at < 0) at = 0;
    if (at > L->n) at = L->n;
    if (L->n >= L->cap) {
        L->cap = L->cap ? L->cap * 2 : 64;
        L->v = xrealloc(L->v, sizeof *L->v * (size_t)L->cap);
    }
    memmove(L->v + at + 1, L->v + at, sizeof *L->v * (size_t)(L->n - at));
    L->v[at] = s;
    L->n++;
}

static void tl_delete(TextLines *L, int at)
{
    if (at < 0 || at >= L->n) return;
    free(L->v[at]);
    memmove(L->v + at, L->v + at + 1, sizeof *L->v * (size_t)(L->n - at - 1));
    L->n--;
}

typedef struct { int track, audio; } TRow;

typedef struct {
    Project P;
    TextLines L;
    char path[2304];          /* save destination */
    char tmp[2304];           /* same-directory file used to reparse edits */
    char title[320];
    int from_veg, loaded, dirty, quit, confirm;
    double cur, view_start, view_span;
    int playing, play_dir;
    double play_wall;
    int sel_line, sel_clip, sel_row, row_off;
    TRow rows[96];
    int nrows;
    char msg[256];
    double msg_until;
    int show_help;
    unsigned char *pix;
    int pix_w, pix_h, pix_ok;
    double pix_t;
    int pix_vw, pix_vh;
    double last_preview, last_draw;
    int last_w, last_h;
    TextLines undo[8];
    int nundo;
    int drag, drag_line, drag_moved;
    double drag_grab, drag_start;
    int prompt;
    char prompt_label[512];
    char prompt_text[2048];
    int prompt_len;
} Ed;

static void free_project_data(Project *P)
{
    for (int i = 0; i < P->nc; i++) free(P->c[i].fx);
    free(P->c);
    free(P->gfx);
    free(P->m);
    memset(P, 0, sizeof *P);
}

static void ed_msg(Ed *E, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(E->msg, sizeof E->msg, fmt, ap);
    va_end(ap);
    E->msg_until = now_s() + 4.0;
}

static int capture_load(Project *P, const char *path, char *err, size_t errn)
{
    char ep[2500];
    snprintf(ep, sizeof ep, "%s.err", path);
    fflush(stderr);
    int old = dup(STDERR_FILENO);
    int fd = open(ep, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0 && old >= 0) dup2(fd, STDERR_FILENO);
    int ok = load_project(P, path, NULL);
    fflush(stderr);
    if (fd >= 0 && old >= 0) { dup2(old, STDERR_FILENO); close(old); close(fd); }
    err[0] = 0;
    FILE *f = fopen(ep, "r");
    if (f) {
        if (!fgets(err, (int)errn, f)) err[0] = 0;
        fclose(f);
    }
    unlink(ep);
    err[strcspn(err, "\r\n")] = 0;
    return ok;
}

static void ed_make_rows(Ed *E)
{
    E->nrows = 0;
    for (int i = 0; i < E->P.nc && E->nrows < (int)(sizeof E->rows / sizeof E->rows[0]); i++) {
        Clip *c = &E->P.c[i];
        int audio = c->kind == K_AUDIO;
        int found = 0;
        for (int k = 0; k < E->nrows; k++)
            if (E->rows[k].track == c->track && E->rows[k].audio == audio) { found = 1; break; }
        if (!found) {
            E->rows[E->nrows].track = c->track;
            E->rows[E->nrows].audio = audio;
            E->nrows++;
        }
    }
    for (int i = 1; i < E->nrows; i++)
        for (int j = i; j > 0; j--) {
            TRow a = E->rows[j], b = E->rows[j - 1];
            int sw = (a.audio != b.audio) ? (a.audio < b.audio) :
                     (!a.audio ? a.track > b.track : a.track < b.track);
            if (!sw) break;
            E->rows[j] = b; E->rows[j - 1] = a;
        }
}

static int clip_in_row(Ed *E, int i, int row)
{
    if (i < 0 || i >= E->P.nc || row < 0 || row >= E->nrows) return 0;
    Clip *c = &E->P.c[i];
    return c->track == E->rows[row].track && (c->kind == K_AUDIO) == E->rows[row].audio;
}

static int clip_for_line(Ed *E, int line, int prefer_video)
{
    int any = -1;
    for (int i = 0; i < E->P.nc; i++) {
        if (E->P.c[i].line != line) continue;
        if (any < 0) any = i;
        if (prefer_video && E->P.c[i].kind != K_AUDIO) return i;
        if (!prefer_video) return i;
    }
    return any;
}

static void ed_select(Ed *E, int line)
{
    E->sel_line = line;
    E->sel_clip = clip_for_line(E, line, 1);
    if (E->sel_clip < 0) return;
    Clip *c = &E->P.c[E->sel_clip];
    E->sel_row = 0;
    for (int i = 0; i < E->nrows; i++)
        if (clip_in_row(E, E->sel_clip, i)) { E->sel_row = i; break; }
    (void)c;
}

static int ed_clip_at(Ed *E, int row, double t, int *line_out)
{
    int best = -1;
    double bestd = 1e30;
    for (int i = 0; i < E->P.nc; i++) {
        if (!clip_in_row(E, i, row)) continue;
        Clip *c = &E->P.c[i];
        double d = t < c->start ? c->start - t : t > c->start + c->len ? t - (c->start + c->len) : 0;
        if (d < bestd) { bestd = d; best = i; }
    }
    if (best >= 0 && line_out) *line_out = E->P.c[best].line;
    return best;
}

static void ed_select_at(Ed *E, int row, double t)
{
    if (row < 0) row = 0;
    if (row >= E->nrows) row = E->nrows ? E->nrows - 1 : 0;
    E->sel_row = row;
    int line = 0;
    if (ed_clip_at(E, row, t, &line) >= 0) ed_select(E, line);
}

static int clip_has_in(const Clip *c)
{
    return c->kind == K_VIDEO || c->kind == K_AUDIO;
}

/* Rewrite the four fixed fields of a clip line; everything from the media/text
 * argument onward (effects, fades, Pan/Crop...) is copied verbatim. */
static char *line_header(const char *line, int track, double start, double len)
{
    int st[5], en[5], n = 0;
    const char *p = line;
    while (*p && n < 4) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '\n' || *p == '\r') break;
        st[n] = (int)(p - line);
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
        en[n++] = (int)(p - line);
    }
    if (n < 4) return strdup(line);
    const char *rest = line + en[3];
    while (*rest == ' ' || *rest == '\t') rest++;
    Str s = {0};
    sa(&s, "%.*s %d %.6f %.6f", en[0] - st[0], line + st[0], track, start, len);
    if (*rest && *rest != '\n' && *rest != '\r') sa(&s, " %s", rest);
    else sa(&s, "\n");
    return s.s;
}

/* End of the option part of a line: the start of a # comment (outside a
 * quoted string) or the newline. */
static const char *line_end(const char *line)
{
    int q = 0;
    for (const char *p = line; *p; p++) {
        if (*p == '"') q = !q;
        else if (!q && (*p == '\n' || *p == '\r')) return p;
        else if (!q && *p == '#' && (p == line || isspace((unsigned char)p[-1]))) return p;
    }
    return line + strlen(line);
}

static char *line_opt(const char *line, const char *key, double val)
{
    size_t kl = strlen(key);
    const char *end = line_end(line);
    size_t bl = (size_t)(end - line);
    const char *p = line;
    Str s = {0};
    int done = 0;
    while (p < line + bl) {
        while (p < line + bl && (*p == ' ' || *p == '\t')) sa(&s, "%c", *p++);
        const char *st = p;
        while (p < line + bl && *p != ' ' && *p != '\t') p++;
        size_t n = (size_t)(p - st);
        if (n > kl && !strncmp(st, key, kl) && st[kl] == '=') {
            sa(&s, "%s=%.6f", key, val);
            done = 1;
        } else {
            sa(&s, "%.*s", (int)n, st);
        }
    }
    if (!done) sa(&s, " %s=%.6f", key, val);
    if (*end == '#') sa(&s, " ");
    if (*end) sa(&s, "%s", end);
    else sa(&s, "\n");
    return s.s;
}

static char *line_add_fx(const char *line, const char *spec)
{
    const char *end = line_end(line);
    Str s = {0};
    sa(&s, "%.*s", (int)(end - line), line);
    sa(&s, " fx=");
    quote_tved(&s, spec);
    if (*end == '#') sa(&s, " ");
    if (*end) sa(&s, "%s", end);
    else sa(&s, "\n");
    return s.s;
}

static char *line_drop_fx(const char *line)
{
    const char *end = line_end(line);
    const char *last = NULL;
    for (const char *p = line; p + 4 < end; p++)
        if (!strncmp(p, "fx=\"", 4) && (p == line || isspace((unsigned char)p[-1]))) last = p;
    if (!last) return NULL;
    const char *q = last + 4;
    while (q < end && *q != '"') {
        if (*q == '\\' && q + 1 < end) q++;
        q++;
    }
    if (q >= end) return NULL;
    const char *cut = last;
    while (cut > line && (cut[-1] == ' ' || cut[-1] == '\t')) cut--;
    Str s = {0};
    sa(&s, "%.*s", (int)(cut - line), line);
    sa(&s, "%s", q + 1);
    return s.s;
}

static char *line_clip_patch(const char *line, const Clip *c, int track, double start, double len,
                             int has_in, double in)
{
    (void)c;
    char *a = line_header(line, track, start, len);
    if (!has_in) return a;
    char *b = line_opt(a, "in", in);
    free(a);
    return b;
}

/* Replace one line and reparse. Keeps the selection on the same clip. */
static int ed_apply(Ed *E, int line, char *newline)
{
    if (line < 1 || line > E->L.n || !newline) { free(newline); return 0; }
    free(E->L.v[line - 1]);
    E->L.v[line - 1] = newline;
    E->dirty = 1;
    return 1;
}

static int ed_reload(Ed *E)
{
    if (!tl_write(&E->L, E->tmp)) {
        ed_msg(E, "can't write %s", E->tmp);
        return 0;
    }
    char err[512] = "";
    free_project_data(&E->P);
    int ok = capture_load(&E->P, E->tmp, err, sizeof err);
    for (int i = 0; i < E->P.nm; i++) probe(&E->P, &E->P.m[i]);
    fix_win_src(&E->P);
    E->loaded = E->P.nc > 0;
    ed_make_rows(E);
    int has = 0;
    for (int i = 0; i < E->P.nc; i++) if (E->P.c[i].line == E->sel_line) has = 1;
    if (!has) {
        int pick = -1;
        for (int i = 0; i < E->P.nc; i++) if (E->P.c[i].kind != K_AUDIO) { pick = i; break; }
        if (pick < 0 && E->P.nc) pick = 0;
        E->sel_line = pick >= 0 ? E->P.c[pick].line : 0;
        E->sel_clip = pick;
    } else ed_select(E, E->sel_line);
    /* The text project's length is the timeline end. If a clip was dragged
     * past it, grow the length line instead of hiding the clip. */
    double maxend = 0;
    for (int i = 0; i < E->P.nc; i++)
        if (E->P.c[i].start + E->P.c[i].len > maxend) maxend = E->P.c[i].start + E->P.c[i].len;
    if (E->P.length > 0 && maxend > E->P.length + 0.5 / (E->P.fps > 0 ? E->P.fps : 25)) {
        for (int i = 0; i < E->L.n; i++) {
            if (!strncmp(E->L.v[i], "length ", 7)) {
                char *nl = malloc(64);
                snprintf(nl, 64, "length %.6f\n", maxend);
                free(E->L.v[i]);
                E->L.v[i] = nl;
                break;
            }
        }
        E->P.length = maxend;
    }
    if (E->view_span <= 0) {
        double end = project_end(&E->P);
        E->view_span = end > 0.5 ? end : 1;
    }
    if (E->cur > project_end(&E->P)) E->cur = project_end(&E->P);
    E->pix_ok = 0;
    E->pix_t = -1;
    if (!ok && err[0]) ed_msg(E, "%s", err);
    else if (!E->loaded) ed_msg(E, "project has no clips");
    return ok || E->P.nc > 0;
}

static void path_stem(const char *in, char *out, size_t n)
{
    snprintf(out, n, "%s", in);
    char *dot = strrchr(out, '.');
    char *slash = strrchr(out, '/');
    if (dot && (!slash || dot > slash)) *dot = 0;
}

static void path_base(const char *in, char *out, size_t n)
{
    const char *s = strrchr(in, '/');
    snprintf(out, n, "%s", s ? s + 1 : in);
}

/* ------------------------------------------------------------ terminal UI */

static struct termios g_oldterm;
static int g_raw;
static int g_tui_on;

static void tui_restore(void)
{
    if (g_tui_on) {
        fputs("\033[?25h\033[?1000l\033[?1006l\033[?7h\033[?1049l", stdout);
        fflush(stdout);
        g_tui_on = 0;
    }
    if (g_raw) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_oldterm);
        g_raw = 0;
    }
}

static int tui_enter(void)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return 0;
    if (tcgetattr(STDIN_FILENO, &g_oldterm) != 0) return 0;
    struct termios t = g_oldterm;
    t.c_lflag &= (tcflag_t)~(ICANON | ECHO | ISIG | IEXTEN);
    t.c_iflag &= (tcflag_t)~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
    t.c_oflag &= (tcflag_t)~OPOST;
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &t) != 0) return 0;
    g_raw = 1;
    atexit(tui_restore);
    fputs("\033[?1049h\033[?25l\033[?7l\033[?1000h\033[?1006h\033[2J", stdout);
    fflush(stdout);
    g_tui_on = 1;
    return 1;
}

static void tui_size(int *w, int *h)
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        *w = ws.ws_col; *h = ws.ws_row;
    } else {
        *w = 100; *h = 30;
    }
    if (*w < 40) *w = 40;
    if (*h < 16) *h = 16;
}

/* Count UTF-8 columns and copy at most `cols` of them. */
static int u8_cols(const char *s)
{
    int n = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xc0) != 0x80) n++;
    return n;
}

static size_t u8_copy(char *d, size_t dn, const char *s, int cols)
{
    size_t o = 0;
    int c = 0;
    while (*s && c < cols && o + 1 < dn) {
        unsigned char ch = (unsigned char)*s;
        int len = ch < 0x80 ? 1 : (ch & 0xe0) == 0xc0 ? 2 : (ch & 0xf0) == 0xe0 ? 3 : (ch & 0xf8) == 0xf0 ? 4 : 1;
        if (o + (size_t)len >= dn) break;
        memcpy(d + o, s, (size_t)len);
        o += (size_t)len;
        s += len;
        c++;
    }
    d[o] = 0;
    return o;
}

static void tput(Str *o, int y, int x, int fg, int bg, const char *s)
{
    char buf[8192];
    u8_copy(buf, sizeof buf, s, 100000);
    sa(o, "\033[%d;%dH\033[38;5;%d;48;5;%dm%s", y + 1, x + 1, fg, bg, buf);
}

static void tputn(Str *o, int y, int x, int fg, int bg, int cols, const char *s)
{
    char buf[8192];
    u8_copy(buf, sizeof buf, s, cols);
    sa(o, "\033[%d;%dH\033[38;5;%d;48;5;%dm%s", y + 1, x + 1, fg, bg, buf);
}

static void tfill(Str *o, int y, int x, int w, int h, int bg)
{
    if (w <= 0 || h <= 0) return;
    for (int r = 0; r < h; r++) {
        sa(o, "\033[%d;%dH\033[48;5;%dm", y + r + 1, x + 1, bg);
        for (int c = 0; c < w; c++) sa(o, " ");
    }
}

static void tbox(Str *o, int y, int x, int w, int h, int fg, int bg, int pbg, const char *title)
{
    if (w < 2 || h < 2) return;
    tfill(o, y, x, w, h, pbg);
    tputn(o, y, x, fg, pbg, w, "╭");
    tputn(o, y, x + w - 1, fg, pbg, 1, "╮");
    tputn(o, y + h - 1, x, fg, pbg, 1, "╰");
    tputn(o, y + h - 1, x + w - 1, fg, pbg, 1, "╯");
    for (int c = 1; c < w - 1; c++) {
        tputn(o, y, x + c, fg, pbg, 1, "─");
        tputn(o, y + h - 1, x + c, fg, pbg, 1, "─");
    }
    for (int r = 1; r < h - 1; r++) {
        tputn(o, y + r, x, fg, pbg, 1, "│");
        tputn(o, y + r, x + w - 1, fg, pbg, 1, "│");
    }
    if (title) {
        char t[256];
        snprintf(t, sizeof t, " %s ", title);
        int tw = u8_cols(t);
        if (tw > w - 4) { t[0] = 0; tw = 0; }
        if (tw) tputn(o, y, x + 2, 252, pbg, tw, t);
    }
    (void)bg;
}

enum {
    CT_BG = 234, CT_PANEL = 236, CT_PANEL2 = 237, CT_BORDER = 240,
    CT_TEXT = 252, CT_DIM = 245, CT_FAINT = 238,
    CT_ORANGE = 208, CT_ORANGE2 = 214, CT_SELBG = 94,
    CT_VIDEOBG = 24, CT_AUDIOBG = 22, CT_COLORBG = 53, CT_TEXTBG = 58,
    CT_RED = 203, CT_GREEN = 70, CT_YELLOW = 220, CT_CYAN = 45
};

static void fmt_tc(double t, double fps, char *out, size_t n)
{
    long f = lround(t * fps);
    int nom = (int)lround(fps);
    if (nom < 1) nom = 1;
    long hh = f / (nom * 3600L);
    long mm = (f / (nom * 60L)) % 60;
    long ss = (f / nom) % 60;
    long ff = f % nom;
    snprintf(out, n, "%02ld:%02ld:%02ld:%02ld", hh, mm, ss, ff);
}

/* Windows fonts that VEGAS projects commonly name are not installed on most
 * Linux/Android systems. Prefer a close installed face instead of letting
 * fontconfig pick an unrelated font (Impact's fallback often has no digits). */
static void glob_ci_name(const char *file, char *out, size_t n)
{
    size_t o = 0;
    for (const char *p = file; *p && o + 6 < n; p++) {
        if (isalpha((unsigned char)*p))
            o += (size_t)snprintf(out + o, n - o, "[%c%c]",
                                  tolower((unsigned char)*p), toupper((unsigned char)*p));
        else out[o++] = *p;
    }
    if (o < n) out[o] = 0;
}

/* Return a real font file for a Windows font name. A mounted Windows
 * partition is checked first (exact VEGAS font), then close Linux faces. */
static const char *font_fallback(const char *name)
{
    static const struct { const char *name, *win, *linux1, *linux2; } map[] = {
        { "impact",        "impact.ttf",   "/usr/share/fonts/gsfonts/NimbusSansNarrow-Bold.otf",
                                             "/usr/share/fonts/TTF/DejaVuSansCondensed-Bold.ttf" },
        { "arial",         "arial.ttf",    "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
                                             "/usr/share/fonts/TTF/DejaVuSans.ttf" },
        { "arial black",   "ariblk.ttf",   "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
                                             "/usr/share/fonts/TTF/DejaVuSansCondensed-Bold.ttf" },
        { "times new roman","times.ttf",   "/usr/share/fonts/liberation/LiberationSerif-Regular.ttf",
                                             "/usr/share/fonts/TTF/DejaVuSerif.ttf" },
        { "courier new",   "cour.ttf",     "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
                                             "/usr/share/fonts/TTF/DejaVuSansMono.ttf" },
        { "verdana",       "verdana.ttf",  "/usr/share/fonts/TTF/DejaVuSans.ttf", NULL },
        { "tahoma",        "tahoma.ttf",   "/usr/share/fonts/TTF/DejaVuSans.ttf", NULL },
        { "comic sans ms", "comic.ttf",    "/usr/share/fonts/TTF/DejaVuSans.ttf", NULL },
    };
    static struct { char name[256]; char path[1200]; } cache[32];
    static int ncache;
    for (int i = 0; i < ncache; i++)
        if (!strcasecmp(name, cache[i].name)) return cache[i].path[0] ? cache[i].path : NULL;
    const size_t maxc = sizeof cache / sizeof cache[0];
    if (ncache >= (int)maxc) ncache = 0;   /* reuse an old slot if a project has many fonts */
    char *out = cache[ncache].path;
    snprintf(cache[ncache].name, sizeof cache[ncache].name, "%s", name);
    out[0] = 0;
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) {
        if (strcasecmp(name, map[i].name)) continue;
        char ci[128];
        glob_ci_name(map[i].win, ci, sizeof ci);
        const char *roots[] = {
            "/mnt/*/Windows/Fonts/%.100s",
            "/mnt/*/*/Windows/Fonts/%.100s",
            "/run/media/*/*/Windows/Fonts/%.100s",
            "/media/*/*/Windows/Fonts/%.100s",
        };
        for (size_t r = 0; r < sizeof roots / sizeof roots[0] && !out[0]; r++) {
            char pattern[512];
            snprintf(pattern, sizeof pattern, roots[r], ci);
            glob_t gl;
            if (glob(pattern, 0, NULL, &gl) == 0) {
                if (gl.gl_pathc > 0) snprintf(out, 1200, "%s", gl.gl_pathv[0]);
                globfree(&gl);
            }
        }
        if (!out[0] && map[i].linux1 && access(map[i].linux1, R_OK) == 0)
            snprintf(out, 1200, "%s", map[i].linux1);
        if (!out[0] && map[i].linux2 && access(map[i].linux2, R_OK) == 0)
            snprintf(out, 1200, "%s", map[i].linux2);
        break;
    }
    ncache++;
    return out[0] ? out : NULL;
}

static void fmt_time_short(double t, char *out, size_t n)
{
    if (t < 0) t = 0;
    int m = (int)(t / 60), s = (int)fmod(t, 60);
    if (t < 10 && t != floor(t)) snprintf(out, n, "%d.%02d", (int)t, (int)lround((t - floor(t)) * 100));
    else snprintf(out, n, "%02d:%02d", m, s);
}

typedef struct {
    int W, H;
    int menu_y, top_y, top_h;
    int bin_x, bin_w;
    int prev_x, prev_y, prev_w, prev_h;
    int tl_y, tl_h, hdr_w, ruler_y, track_y, track_rows;
    int status_y;
} Layout;

static void tui_layout(Ed *E, Layout *L)
{
    (void)E;
    tui_size(&L->W, &L->H);
    L->menu_y = 1;
    L->top_y = 2;
    int avail = L->H - 4;
    if (avail < 6) avail = 6;
    L->top_h = avail * 52 / 100;
    if (L->top_h < 7) L->top_h = 7;
    if (L->top_h > avail - 4) L->top_h = avail > 8 ? avail - 4 : 7;
    L->bin_x = 0;
    L->bin_w = L->W * 22 / 100;
    if (L->bin_w < 22) L->bin_w = 22;
    if (L->bin_w > L->W / 2) L->bin_w = L->W / 2;
    L->prev_x = L->bin_w;
    L->prev_y = L->top_y;
    L->prev_w = L->W - L->bin_w;
    L->prev_h = L->top_h;
    L->tl_y = L->top_y + L->top_h;
    L->tl_h = L->H - 2 - L->tl_y;
    if (L->tl_h < 3) L->tl_h = 3;
    L->hdr_w = 18;
    if (L->hdr_w > L->W / 3) L->hdr_w = L->W / 3;
    L->ruler_y = L->tl_y;
    L->track_y = L->tl_y + 1;
    L->track_rows = L->tl_h - 1;
    if (L->track_rows < 1) L->track_rows = 1;
    L->status_y = L->H - 2;
}

static int ppm_read(const char *path, unsigned char **out, int *w, int *h)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char tok[64];
    if (fscanf(f, "%63s", tok) != 1 || strcmp(tok, "P6")) { fclose(f); return 0; }
    int vals[3];
    for (int i = 0; i < 3; ) {
        int ch;
        do { ch = fgetc(f); } while (ch == '#' ? 0 : 0);
        if (ch == '#') { while (ch != '\n' && ch != EOF) ch = fgetc(f); continue; }
        if (ch == EOF) { fclose(f); return 0; }
        ungetc(ch, f);
        if (fscanf(f, "%d", &vals[i]) != 1) { fclose(f); return 0; }
        i++;
    }
    if (vals[0] < 2 || vals[1] < 2 || vals[2] != 255) { fclose(f); return 0; }
    int ch;
    do { ch = fgetc(f); } while (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t');
    if (ch != EOF) ungetc(ch, f);
    size_t sz = (size_t)vals[0] * (size_t)vals[1] * 3;
    unsigned char *p = malloc(sz);
    if (!p || fread(p, 1, sz, f) != sz) { free(p); fclose(f); return 0; }
    fclose(f);
    *out = p; *w = vals[0]; *h = vals[1];
    return 1;
}

static void preview_free(Ed *E)
{
    free(E->pix);
    E->pix = NULL;
    E->pix_w = E->pix_h = 0;
    E->pix_ok = 0;
}

static void preview_update(Ed *E, const Layout *L)
{
    int pw = L->prev_w - 2, ph = L->prev_h - 3;
    if (pw < 4 || ph < 2) { preview_free(E); return; }
    int iw = pw, ih = ph * 2;
    if (E->P.W > 0 && E->P.H > 0) {
        double ar = (double)E->P.W / E->P.H;
        ih = (int)lround(iw / ar);
        if (ih > ph * 2) { ih = ph * 2; iw = (int)lround(ih * ar); }
    }
    if (iw < 2) iw = 2;
    if (ih < 2) ih = 2;
    if (iw & 1) iw--;
    if (ih & 1) ih--;
    double frame = floor(E->cur * E->P.fps + 1e-6);
    if (E->pix_ok && E->pix_vw == iw && E->pix_vh == ih &&
        fabs(E->pix_t - frame) < 0.1) return;
    if (E->playing && now_s() - E->last_preview < 0.10) return;
    E->last_preview = now_s();
    E->pix_t = frame;
    E->pix_vw = iw;
    E->pix_vh = ih;
    E->pix_ok = 0;
    if (!E->loaded) return;
    Opt o;
    memset(&o, 0, sizeof o);
    o.W = iw; o.H = ih; o.shared = 1; o.quiet = 1;
    char path[2304];
    const char *tmp = getenv("TMPDIR");
    snprintf(path, sizeof path, "%s/tved-tui-%ld.ppm", tmp && *tmp ? tmp : "/tmp", (long)getpid());
    if (render_frame(&E->P, &o, E->cur, path) == 0) {
        unsigned char *p = NULL;
        int w = 0, h = 0;
        if (ppm_read(path, &p, &w, &h)) {
            free(E->pix);
            E->pix = p; E->pix_w = w; E->pix_h = h; E->pix_ok = 1;
        }
    } else if (E->msg_until < now_s()) {
        ed_msg(E, "preview failed (missing media or invalid project)");
    }
    unlink(path);
}

static double nice_step(double span, int cols)
{
    static const double steps[] = { 1.0 / 30, 1.0 / 15, 0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600 };
    double target = span / (cols > 20 ? 6 : 4);
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) if (steps[i] >= target) return steps[i];
    return 600;
}

static void draw_title(Str *o, Ed *E, const Layout *L)
{
    tfill(o, 0, 0, L->W, 1, 235);
    tput(o, 0, 0, 16, CT_ORANGE, " tved ");
    tputn(o, 0, 7, CT_ORANGE2, 235, L->W - 7, "  VEGAS-style editor");
    char right[512];
    snprintf(right, sizeof right, "%.60s%s   %dx%d  %.2f fps  ",
             E->title, E->dirty ? " *" : "", E->P.W, E->P.H, E->P.fps);
    int rw = u8_cols(right);
    if (L->W > rw + 4) tputn(o, 0, L->W - rw, CT_DIM, 235, rw, right);
    tfill(o, 1, 0, L->W, 1, CT_PANEL);
    tput(o, 1, 1, CT_TEXT, CT_PANEL, "File   Edit   View   Insert   Tools   Options   Help");
    if (L->W >= 92) tputn(o, 1, L->W - 34, CT_FAINT, CT_PANEL, 33, "VEGAS Pro 15 / tved");
}

static void draw_media(Str *o, Ed *E, const Layout *L)
{
    tbox(o, L->top_y, L->bin_x, L->bin_w, L->top_h, CT_BORDER, CT_PANEL, CT_PANEL, "Project Media");
    int x = L->bin_x + 1, y = L->top_y + 1, w = L->bin_w - 2;
    tfill(o, y, x, w, 1, CT_PANEL2);
    tputn(o, y, x + 1, CT_TEXT, CT_PANEL2, w - 2, "Project Media");
    tputn(o, y, x + 16, CT_FAINT, CT_PANEL2, w > 16 ? w - 16 : 1, " Explorer   Video FX");
    int maxrows = L->top_h - 6;
    if (maxrows < 1) maxrows = 1;
    int selmedia = -1;
    if (E->sel_clip >= 0 && E->sel_clip < E->P.nc) selmedia = E->P.c[E->sel_clip].media;
    for (int i = 0; i < E->P.nm && i < maxrows; i++) {
        Media *m = &E->P.m[i];
        int bg = i == selmedia ? CT_SELBG : CT_PANEL;
        tfill(o, y + 1 + i, x, w, 1, bg);
        tputn(o, y + 1 + i, x + 1, m->has_v ? CT_CYAN : CT_GREEN, bg, 2, m->has_v ? "V " : "A ");
        char name[256];
        path_base(m->name, name, sizeof name);
        tputn(o, y + 1 + i, x + 3, i == selmedia ? 255 : CT_TEXT, bg, w - 4, name);
    }
    if (E->P.nm == 0) tputn(o, y + 2, x + 2, CT_FAINT, CT_PANEL, w - 4, "(no media)");
    int info_y = L->top_y + L->top_h - 2;
    tfill(o, info_y, x, w, 1, CT_PANEL2);
    char info[256];
    snprintf(info, sizeof info, "%dx%d  %g fps  %.2fs", E->P.W, E->P.H, E->P.fps, project_end(&E->P));
    tputn(o, info_y, x + 1, CT_DIM, CT_PANEL2, w - 2, info);
}

static void draw_preview(Str *o, Ed *E, const Layout *L)
{
    tbox(o, L->prev_y, L->prev_x, L->prev_w, L->prev_h, CT_BORDER, CT_PANEL, 16, "Video Preview");
    int ix = L->prev_x + 1, iy = L->prev_y + 1;
    int iw = L->prev_w - 2, ih = L->prev_h - 3;
    tfill(o, iy, ix, iw, ih, 16);
    if (E->pix_ok && E->pix && E->pix_w > 0) {
        int cw = E->pix_w, ch = (E->pix_h + 1) / 2;
        int ox = ix + (iw - cw) / 2, oy = iy + (ih - ch) / 2;
        if (ox < ix) ox = ix;
        if (oy < iy) oy = iy;
        for (int r = 0; r < ch && oy + r < iy + ih; r++) {
            sa(o, "\033[%d;%dH", oy + r + 1, ox + 1);
            for (int c = 0; c < cw && ox + c < ix + iw; c++) {
                const unsigned char *a = E->pix + ((size_t)(r * 2) * E->pix_w + c) * 3;
                const unsigned char *b = E->pix + ((size_t)(r * 2 + (r * 2 + 1 < E->pix_h ? 1 : 0)) * E->pix_w + c) * 3;
                sa(o, "\033[38;2;%d;%d;%d;48;2;%d;%d;%dm▀", a[0], a[1], a[2], b[0], b[1], b[2]);
            }
        }
    } else {
        int cy = iy + ih / 2;
        tputn(o, cy, ix + (iw > 20 ? 4 : 1), CT_FAINT, 16, iw - 2, "NO PREVIEW");
        tputn(o, cy + 1, ix + (iw > 20 ? 4 : 1), CT_FAINT, 16, iw - 2, "press Space or move the playhead");
    }
    char tc[64], tot[64];
    fmt_tc(E->cur, E->P.fps, tc, sizeof tc);
    fmt_tc(project_end(&E->P), E->P.fps, tot, sizeof tot);
    int ty = L->prev_y + L->prev_h - 2;
    tfill(o, ty, ix, iw, 1, CT_PANEL2);
    tputn(o, ty, ix + 1, CT_ORANGE, CT_PANEL2, 3, E->playing ? "||" : "> ");
    char line[256];
    snprintf(line, sizeof line, "%s / %s", tc, tot);
    tputn(o, ty, ix + 5, 255, CT_PANEL2, iw - 6, line);
    tputn(o, ty, L->prev_x + L->prev_w - 15, CT_DIM, CT_PANEL2, 13, "Fit  100%   ");
}

static void tui_draw_timeline(Str *o, Ed *E, const Layout *L)
{
    int x0 = L->hdr_w, tw = L->W - x0;
    if (tw < 2) return;
    double vs = E->view_start, span = E->view_span > 0 ? E->view_span : 1;
    int maxrows = L->track_rows;
    if (E->sel_row < E->row_off) E->row_off = E->sel_row;
    if (E->sel_row >= E->row_off + maxrows) E->row_off = E->sel_row - maxrows + 1;
    if (E->row_off < 0) E->row_off = 0;
    tfill(o, L->ruler_y, 0, L->W, 1, 235);
    tput(o, L->ruler_y, 1, CT_ORANGE, 235, "TIME");
    double step = nice_step(span, tw);
    double first = floor(vs / step) * step;
    for (double t = first; t <= vs + span + 1e-9; t += step) {
        int x = x0 + (int)floor((t - vs) / span * tw + 1e-9);
        if (x < x0 || x >= x0 + tw) continue;
        tputn(o, L->ruler_y, x, CT_DIM, 235, 1, "┬");
        double sub = step / 5;
        for (int k = 1; k < 5; k++) {
            int sx = x0 + (int)floor((t + k * sub - vs) / span * tw + 1e-9);
            if (sx > x0 && sx < x0 + tw) tputn(o, L->ruler_y, sx, CT_FAINT, 235, 1, "·");
        }
    }
    for (double t = first; t <= vs + span + 1e-9; t += step) {
        int x = x0 + (int)floor((t - vs) / span * tw + 1e-9);
        if (x < x0 || x >= x0 + tw) continue;
        char lab[32];
        fmt_time_short(t, lab, sizeof lab);
        if (x + 1 < x0 + tw) tputn(o, L->ruler_y, x + 1, CT_DIM, 235, (int)fmin(8, x0 + tw - x - 1), lab);
    }
    for (int r = 0; r < maxrows; r++) {
        int ri = E->row_off + r;
        int y = L->track_y + r;
        if (ri >= E->nrows) {
            tfill(o, y, 0, L->W, 1, CT_BG);
            continue;
        }
        TRow *R = &E->rows[ri];
        int sbg = ri == E->sel_row ? CT_SELBG : CT_PANEL2;
        tfill(o, y, 0, L->W, 1, CT_BG);
        tfill(o, y, 0, L->hdr_w, 1, sbg);
        char hdr[64];
        snprintf(hdr, sizeof hdr, "%c%d", R->audio ? 'A' : 'V', R->track);
        tputn(o, y, 2, ri == E->sel_row ? 255 : (R->audio ? CT_GREEN : CT_CYAN), sbg, 6, hdr);
        if (L->hdr_w > 10) tputn(o, y, 9, CT_FAINT, sbg, L->hdr_w - 10, "[M]  [S]");
        /* light timeline baseline first; clip bars paint over it */
        for (int x = x0; x < L->W; x++)
            if (x % 2 == 0) tputn(o, y, x, CT_FAINT, CT_BG, 1, "·");
        /* clips */
        for (int i = 0; i < E->P.nc; i++) {
            Clip *c = &E->P.c[i];
            if (!clip_in_row(E, i, ri)) continue;
            double cstart = c->start, cend = c->start + c->len;
            if (E->drag && c->line == E->drag_line) {
                cstart = E->drag_start;
                cend = E->drag_start + c->len;
            }
            int cx0 = x0 + (int)floor((cstart - vs) / span * tw + 1e-9);
            int cx1 = x0 + (int)ceil((cend - vs) / span * tw - 1e-9);
            if (cx1 <= x0 || cx0 >= x0 + tw) continue;
            if (cx0 < x0) cx0 = x0;
            if (cx1 > x0 + tw) cx1 = x0 + tw;
            if (cx1 <= cx0) cx1 = cx0 + 1;
            int sel = c->line == E->sel_line;
            int bg = sel ? CT_SELBG : c->kind == K_AUDIO ? CT_AUDIOBG :
                     c->kind == K_COLOR ? CT_COLORBG : c->kind == K_TEXT ? CT_TEXTBG : CT_VIDEOBG;
            tfill(o, y, cx0, cx1 - cx0, 1, bg);
            char label[256];
            if (c->kind == K_AUDIO) {
                const char *n = c->media >= 0 ? E->P.m[c->media].name : "audio";
                path_base(n, label, sizeof label);
            } else if (c->kind == K_COLOR) {
                snprintf(label, sizeof label, "color %s", c->color);
            } else if (c->kind == K_NOISE) {
                snprintf(label, sizeof label, "noise");
            } else if (c->kind == K_TEXT) {
                snprintf(label, sizeof label, "T %.200s", c->text);
            } else {
                const char *n = c->media >= 0 ? E->P.m[c->media].name : "video";
                path_base(n, label, sizeof label);
            }
            int lw = cx1 - cx0 - 2;
            if (lw >= 3) {
                char pref[260];
                snprintf(pref, sizeof pref, "%s%s", c->kind == K_AUDIO ? "≈ " : "", label);
                tputn(o, y, cx0 + 1, sel ? 255 : CT_TEXT, bg, lw, pref);
            }
            if (sel) {
                tputn(o, y, cx0, CT_ORANGE2, bg, 1, "▌");
                if (cx1 - 1 > cx0) tputn(o, y, cx1 - 1, CT_ORANGE2, bg, 1, "▐");
            } else {
                tputn(o, y, cx0, 16, bg, 1, "│");
            }
        }
    }
    /* playhead over ruler and tracks */
    int px = x0 + (int)floor((E->cur - vs) / span * tw + 1e-9);
    if (px >= x0 && px < x0 + tw) {
        tputn(o, L->ruler_y, px, CT_ORANGE2, 235, 1, "▼");
        for (int r = 0; r < maxrows; r++) {
            int y = L->track_y + r;
            if (y >= L->status_y) break;
            tputn(o, y, px, CT_ORANGE2, CT_BG, 1, "│");
        }
    }
    if (E->nrows == 0) tputn(o, L->track_y + 1, x0 + 2, CT_FAINT, CT_BG, tw - 4, "no clips - insert media or edit the project text");
}

static void draw_help(Str *o, Ed *E, const Layout *L)
{
    (void)E;
    int w = L->W * 66 / 100, h = L->H * 88 / 100;
    if (w < 48) w = 48;
    if (h < 14) h = 14;
    if (w > L->W - 4) w = L->W - 4;
    if (h > L->H - 4) h = L->H - 4;
    int x = (L->W - w) / 2, y = (L->H - h) / 2;
    tbox(o, y, x, w, h, CT_ORANGE, CT_PANEL, CT_PANEL, "Keyboard");
    const char *lines[] = {
        "Space          play / pause",
        "J / K / L      reverse / stop / play",
        "Left / Right   scrub one frame",
        "Shift Left/Right  move selected clip",
        "Up / Down      choose track",
        "Tab / Shift-Tab  next / previous clip",
        "[ / ]          trim in / out to playhead",
        "S              split selected clip at playhead",
        "M              replace the selected clip's media file",
        "F / X          add effect / remove the last effect",
        "P              change audio pitch in semitones",
        "Del            delete selected clip",
        "+ / -          zoom timeline",
        "0              fit project",
        "Home / End     go to start / end",
        "W              save project",
        "R              render to mp4 / mov / mkv",
        "Ctrl-Z         undo",
        "Q              quit",
        "",
        "Mouse: click timeline to seek/select, drag clips, wheel to zoom.",
        "Effects and fades are preserved in the text project.",
        NULL
    };
    int yy = y + 2;
    for (int i = 0; lines[i] && yy < y + h - 2; i++, yy++)
        tputn(o, yy, x + 3, i == 0 ? CT_ORANGE2 : CT_TEXT, CT_PANEL, w - 6, lines[i]);
}

static int line_is_audio_kw(const char *line);

static void draw_status(Str *o, Ed *E, const Layout *L)
{
    int y = L->status_y;
    tfill(o, y, 0, L->W, 2, 235);
    char right[160];
    double span = E->view_span > 0 ? project_end(&E->P) / E->view_span : 0;
    snprintf(right, sizeof right, "zoom %.1fx   %s", span,
             E->playing ? (E->play_dir < 0 ? "REVERSE" : "PLAYING") : "paused");
    int rw = u8_cols(right);
    int right_x = L->W > rw + 3 ? L->W - rw - 2 : L->W;
    int avail = right_x - 3;
    if (E->confirm) {
        tput(o, y, 2, CT_ORANGE2, 235, "Save changes before quitting?  [Y] save   [N] discard   [Esc] cancel");
        tputn(o, L->H - 1, 2, CT_DIM, 235, L->W - 4, "Y save   N discard   Esc cancel");
        return;
    }
    if (E->msg[0] && E->msg_until > now_s()) {
        tputn(o, y, 2, CT_YELLOW, 235, avail > 8 ? avail : L->W - 4, E->msg);
    } else if (E->sel_line > 0 && E->sel_clip >= 0) {
        Clip *c = &E->P.c[E->sel_clip];
        char name[256], tc[64];
        if (c->media >= 0) path_base(E->P.m[c->media].name, name, sizeof name);
        else if (c->kind == K_TEXT) snprintf(name, sizeof name, "%.40s", c->text);
        else snprintf(name, sizeof name, "%s", c->color);
        fmt_tc(c->start, E->P.fps, tc, sizeof tc);
        char line[512];
        snprintf(line, sizeof line, "%s %c%d   %s   at %s   length %.2fs   in %.2fs%s",
                 c->kind == K_AUDIO ? "AUDIO" : c->kind == K_VIDEO ? "VIDEO" : "CLIP",
                 c->kind == K_AUDIO ? 'A' : 'V', c->track, name, tc, c->len, c->in,
                 E->dirty ? "   *modified" : "");
        if (c->nfx) {
            char fx[64];
            snprintf(fx, sizeof fx, "   fx %d", c->nfx);
            strncat(line, fx, sizeof line - strlen(line) - 1);
        }
        if ((c->kind == K_AUDIO || line_is_audio_kw(E->L.v[c->line - 1])) && fabs(c->pitch) > 1e-9) {
            char pt[64];
            snprintf(pt, sizeof pt, "   pitch %+.1f", c->pitch);
            strncat(line, pt, sizeof line - strlen(line) - 1);
        }
        tputn(o, y, 2, 255, 235, avail > 8 ? avail : L->W - 4, line);
    } else {
        tput(o, y, 2, CT_DIM, 235, "No clip selected");
    }
    if (right_x < L->W) tputn(o, y, right_x, E->playing ? CT_GREEN : CT_DIM, 235, rw, right);
    tfill(o, L->H - 1, 0, L->W, 1, CT_PANEL2);
    tputn(o, L->H - 1, 1, CT_DIM, CT_PANEL2, L->W - 2,
           "Space play ←→ ↑↓ track Tab clip [] trim S split Del +/- zoom W save R render ? help Q");
}

static void draw_prompt(Str *o, Ed *E, const Layout *L)
{
    if (!E->prompt) return;
    int w = L->W * 74 / 100;
    if (w > 90) w = 90;
    if (w < 44) w = 44;
    if (w > L->W - 4) w = L->W - 4;
    int h = 6;
    int x = (L->W - w) / 2, y = (L->H - h) / 2;
    int kind = E->prompt;
    const char *title = kind == 2 ? "Render Project" : kind == 3 ? "Add Effect" :
                        kind == 4 ? "Clip Pitch" : "Replace Media";
    tbox(o, y, x, w, h, CT_ORANGE, CT_PANEL, CT_PANEL, title);
    tputn(o, y + 1, x + 2, CT_DIM, CT_PANEL, w - 4, E->prompt_label);
    /* Show the tail of a long path so the cursor stays visible. */
    char vis[2048];
    int cols = u8_cols(E->prompt_text);
    int avail = w - 5;
    if (avail < 4) avail = 4;
    if (cols > avail - 1) {
        size_t skip = 0;
        int c = 0, want = cols - (avail - 1);
        while (E->prompt_text[skip] && c < want) {
            skip++;
            while (((unsigned char)E->prompt_text[skip] & 0xc0) == 0x80) skip++;
            c++;
        }
        snprintf(vis, sizeof vis, "%s", E->prompt_text + skip);
    } else snprintf(vis, sizeof vis, "%s", E->prompt_text);
    int vcols = u8_cols(vis);
    tputn(o, y + 2, x + 2, 255, CT_PANEL, vcols, vis);
    tputn(o, y + 2, x + 2 + vcols, CT_ORANGE2, CT_PANEL, 1, "▏");
    const char *footer = kind == 2 ? "Enter render   Esc cancel   Ctrl-U clear" :
                         kind == 3 ? "Enter add effect   Esc cancel   Ctrl-U clear" :
                         kind == 4 ? "Enter set pitch   Esc cancel   Ctrl-U clear" :
                                     "Enter apply   Esc cancel   Ctrl-U clear";
    const char *hint = kind == 2 ? "The project is saved first; mp4, mov and mkv all work." :
                       kind == 3 ? "Examples: invert  gblur:4  hsl:0.5,1,1  tv  film:0" :
                       kind == 4 ? "Semitones: +12 = octave up, -2 = down two semitones." :
                                   "This changes the media line, so all clips using it change too.";
    tputn(o, y + 3, x + 2, CT_DIM, CT_PANEL, w - 4, footer);
    tputn(o, y + 4, x + 2, CT_FAINT, CT_PANEL, w - 4, hint);
}

static void tui_draw(Ed *E, const Layout *L)
{
    Str o = {0};
    sa(&o, "\033[H");
    tfill(&o, 0, 0, L->W, L->H, CT_BG);
    draw_title(&o, E, L);
    draw_media(&o, E, L);
    draw_preview(&o, E, L);
    tui_draw_timeline(&o, E, L);
    draw_status(&o, E, L);
    draw_prompt(&o, E, L);
    if (E->show_help) draw_help(&o, E, L);
    fwrite(o.s, 1, o.n, stdout);
    fflush(stdout);
    sfree(&o);
}

static void tl_copy(TextLines *d, const TextLines *s)
{
    memset(d, 0, sizeof *d);
    for (int i = 0; i < s->n; i++) tl_add(d, s->v[i]);
}

static void ed_push_undo(Ed *E)
{
    if (E->nundo >= (int)(sizeof E->undo / sizeof E->undo[0])) {
        tl_free(&E->undo[0]);
        memmove(E->undo, E->undo + 1, sizeof E->undo[0] * (size_t)(E->nundo - 1));
        E->nundo--;
    }
    tl_copy(&E->undo[E->nundo], &E->L);
    E->nundo++;
}

static int ed_save(Ed *E)
{
    char tmp[2500];
    snprintf(tmp, sizeof tmp, "%s.save-%ld", E->path, (long)getpid());
    if (!tl_write(&E->L, tmp)) {
        ed_msg(E, "can't write %s", tmp);
        return 0;
    }
    if (rename(tmp, E->path) != 0) {
        unlink(tmp);
        ed_msg(E, "can't save %s", E->path);
        return 0;
    }
    E->dirty = 0;
    ed_msg(E, "saved %s", E->path);
    return 1;
}

static void ed_replace_music(Ed *E, const char *music)
{
    char mp[2048];
    abs_path(music, mp, sizeof mp);
    int replaced = 0;
    for (int i = 0; i < E->L.n; i++) {
        char *line = E->L.v[i];
        if (strncmp(line, "media", 5) || !isspace((unsigned char)line[5])) continue;
        char *tmp = strdup(line);
        if (!tmp) continue;
        char *t[4];
        int bad = 0, n = tokenize(tmp, t, 4, &bad);
        if (!bad && n >= 3 && has_ext(t[n - 1], MUSIC_EXTS)) {
            Str nl = {0};
            sa(&nl, "media %s ", t[1]);
            quote_tved(&nl, mp);
            free(E->L.v[i]);
            E->L.v[i] = nl.s;
            replaced = 1;
        }
        free(tmp);
    }
    if (!replaced) fprintf(stderr, "tved: warning: no music source found in project\n");
}

static int ed_open(Ed *E, const char *file, int argc, char **argv, int from)
{
    memset(E, 0, sizeof *E);
    path_base(file, E->title, sizeof E->title);
    E->last_w = E->last_h = -1;
    if (is_vegas_project(file)) {
        VegOpt VO;
        int a2 = pull_veg_opts(argc, argv, from, &VO);
        VO.quiet = 1;
        (void)a2;
        char *text = veg_to_tved(file, &VO);
        if (!text) { fprintf(stderr, "tved: could not import %s\n", file); return 0; }
        tl_from_text(&E->L, text);
        free(text);
        path_stem(file, E->path, sizeof E->path);
        strncat(E->path, ".tved", sizeof E->path - strlen(E->path) - 1);
        E->from_veg = 1;
        E->dirty = 0;
    } else {
        tl_load(&E->L, file);
        snprintf(E->path, sizeof E->path, "%s", file);
        for (int i = from; i + 1 < argc; i++)
            if (!strcmp(argv[i], "--music")) { ed_replace_music(E, argv[i + 1]); break; }
    }
    if (E->L.n == 0) {
        fprintf(stderr, "tved: %s is empty or missing\n", file);
        return 0;
    }
    snprintf(E->tmp, sizeof E->tmp, "%s.tui-%ld", E->path, (long)getpid());
    E->view_span = 1;
    if (!ed_reload(E)) {
        /* Parsing errors are common enough that we still open the editor; the
         * text lines are all there and the user can fix them in another pane. */
    }
    double end = project_end(&E->P);
    E->view_span = end > 1 ? end : 1;
    E->view_start = 0;
    E->cur = 0;
    int pick = -1;
    for (int i = 0; i < E->P.nc; i++) if (E->P.c[i].kind != K_AUDIO) { pick = i; break; }
    if (pick < 0 && E->P.nc) pick = 0;
    if (pick >= 0) ed_select(E, E->P.c[pick].line);
    E->last_preview = 0;
    if (E->from_veg) ed_msg(E, "opened %s; W saves %s", E->title, E->path);
    return 1;
}

static Clip *ed_clip(Ed *E)
{
    if (E->sel_clip < 0 || E->sel_clip >= E->P.nc) {
        int i = clip_for_line(E, E->sel_line, 1);
        if (i < 0) return NULL;
        E->sel_clip = i;
    }
    return &E->P.c[E->sel_clip];
}

static double ed_quant(Ed *E, double t)
{
    if (E->P.fps <= 0) return t;
    return lround(t * E->P.fps) / E->P.fps;
}

static void ed_zoom(Ed *E, double factor)
{
    double end = project_end(&E->P);
    if (end < 1) end = 1;
    E->view_span *= factor;
    double minspan = 12.0 / (E->P.fps > 0 ? E->P.fps : 25);
    if (E->view_span < minspan) E->view_span = minspan;
    if (E->view_span > end * 4 + 1) E->view_span = end * 4 + 1;
    E->view_start = E->cur - E->view_span / 2;
    if (E->view_start < 0) E->view_start = 0;
    if (E->view_start > end - E->view_span && end > E->view_span) E->view_start = end - E->view_span;
}

static void ed_fit(Ed *E)
{
    double end = project_end(&E->P);
    E->view_span = end > 1 ? end : 1;
    E->view_start = 0;
}

static void ed_move_clip(Ed *E, double dt, int dtrack)
{
    Clip *c = ed_clip(E);
    if (!c) return;
    double ns = ed_quant(E, c->start + dt);
    if (ns < 0) ns = 0;
    int nt = c->track + dtrack;
    if (nt < 0) nt = 0;
    if (fabs(ns - c->start) < 1e-9 && nt == c->track) return;
    char *line = E->L.v[c->line - 1];
    char *nl = line_clip_patch(line, c, nt, ns, c->len, clip_has_in(c), c->in);
    ed_push_undo(E);
    ed_apply(E, c->line, nl);
    int line_no = c->line;
    ed_reload(E);
    ed_select(E, line_no);
}

static void ed_trim(Ed *E, int left)
{
    Clip *c = ed_clip(E);
    if (!c) return;
    double t = ed_quant(E, E->cur);
    double end = c->start + c->len;
    double min = 1.0 / (E->P.fps > 0 ? E->P.fps : 25);
    if (t <= c->start + min / 2 || t >= end - min / 2) {
        ed_msg(E, "put the playhead inside the clip first");
        return;
    }
    double ns = c->start, nl, ni = c->in;
    if (left) {
        ns = t;
        nl = end - t;
        ni = c->in + (t - c->start) * c->speed;
    } else {
        nl = t - c->start;
    }
    if (nl < min) return;
    char *nl_line = line_clip_patch(E->L.v[c->line - 1], c, c->track, ns, nl,
                                    clip_has_in(c), ni);
    ed_push_undo(E);
    int line_no = c->line;
    ed_apply(E, line_no, nl_line);
    ed_reload(E);
    ed_select(E, line_no);
}

static void ed_split(Ed *E)
{
    Clip *c = ed_clip(E);
    if (!c) return;
    double t = ed_quant(E, E->cur);
    double min = 1.0 / (E->P.fps > 0 ? E->P.fps : 25);
    if (t <= c->start + min / 2 || t >= c->start + c->len - min / 2) {
        ed_msg(E, "put the playhead inside the clip first");
        return;
    }
    char *orig = E->L.v[c->line - 1];
    int has_in = clip_has_in(c);
    char *left = line_clip_patch(orig, c, c->track, c->start, t - c->start, has_in, c->in);
    char *right = line_clip_patch(orig, c, c->track, t, c->start + c->len - t, has_in,
                                  c->in + (t - c->start) * c->speed);
    ed_push_undo(E);
    int line_no = c->line;
    ed_apply(E, line_no, left);
    tl_insert(&E->L, line_no, right);
    E->dirty = 1;
    ed_reload(E);
    ed_select(E, line_no + 1);
    ed_msg(E, "split at %.2fs", t);
}

static void ed_delete(Ed *E)
{
    Clip *c = ed_clip(E);
    if (!c) return;
    ed_push_undo(E);
    int line = c->line;
    tl_delete(&E->L, line - 1);
    E->dirty = 1;
    if (line > E->L.n) line = E->L.n;
    E->sel_line = line;
    ed_reload(E);
    if (E->P.nc) {
        int pick = clip_for_line(E, line, 1);
        if (pick < 0) pick = 0;
        ed_select(E, E->P.c[pick].line);
    }
    ed_msg(E, "deleted");
}

static void ed_undo(Ed *E)
{
    if (E->nundo <= 0) { ed_msg(E, "nothing to undo"); return; }
    tl_free(&E->L);
    E->L = E->undo[--E->nundo];
    memset(&E->undo[E->nundo], 0, sizeof E->undo[E->nundo]);
    E->dirty = 1;
    ed_reload(E);
    ed_msg(E, "undo");
}

static void ed_replace_media(Ed *E, const char *path)
{
    Clip *c = ed_clip(E);
    if (!c || c->media < 0) {
        ed_msg(E, "the selected clip has no media file (text/colour clips)");
        return;
    }
    if (!path[0]) {
        ed_msg(E, "media replacement cancelled");
        return;
    }
    char name[512];
    snprintf(name, sizeof name, "%s", E->P.m[c->media].name);
    if (!strcmp(path, E->P.m[c->media].path)) {
        ed_msg(E, "that is already the selected media");
        return;
    }
    Str nl = {0};
    sa(&nl, "media ");
    quote_tved(&nl, name);
    sa(&nl, " ");
    quote_tved(&nl, path);
    sa(&nl, "\n");
    int line = -1;
    for (int i = 0; i < E->L.n && line < 0; i++) {
        char tmp[8192];
        snprintf(tmp, sizeof tmp, "%s", E->L.v[i]);
        char *t[8];
        int bad = 0;
        int n = tokenize(tmp, t, 8, &bad);
        if (n >= 3 && !strcmp(t[0], "media") && !strcmp(t[1], name)) line = i + 1;
    }
    if (line < 1) {
        sfree(&nl);
        ed_msg(E, "can't find the media line for %s", name);
        return;
    }
    ed_push_undo(E);
    free(E->L.v[line - 1]);
    E->L.v[line - 1] = nl.s;
    E->dirty = 1;
    ed_reload(E);
    ed_msg(E, "media %s -> %s", name, path);
}

static int line_is_audio_kw(const char *line)
{
    char tmp[8192];
    snprintf(tmp, sizeof tmp, "%s", line);
    char *t[4];
    int bad = 0, n = tokenize(tmp, t, 4, &bad);
    return n > 0 && (!strcmp(t[0], "audio") || !strcmp(t[0], "av"));
}

static int effect_valid(Ed *E, const char *spec)
{
    int saved = E->P.errors;
    int old = dup(STDERR_FILENO);
    int fd = open("/dev/null", O_WRONLY);
    if (fd >= 0 && old >= 0) dup2(fd, STDERR_FILENO);
    Clip tmp;
    memset(&tmp, 0, sizeof tmp);
    int ok = fx_parse(&E->P, 0, &tmp, spec);
    fflush(stderr);
    if (fd >= 0 && old >= 0) { dup2(old, STDERR_FILENO); close(old); close(fd); }
    free(tmp.fx);
    E->P.errors = saved;
    return ok && tmp.nfx > 0;
}

static void ed_add_effect(Ed *E, const char *text)
{
    Clip *c = ed_clip(E);
    if (!c) {
        ed_msg(E, "no clip selected");
        return;
    }
    if (c->kind == K_AUDIO) {
        ed_msg(E, "select the video clip (an av line works too)");
        return;
    }
    char spec[1024];
    snprintf(spec, sizeof spec, "%s", text);
    rstrip_ws(spec);
    if (!strncmp(spec, "fx=", 3)) memmove(spec, spec + 3, strlen(spec + 3) + 1);
    size_t sl = strlen(spec);
    if (sl >= 2 && spec[0] == '"' && spec[sl - 1] == '"') {
        memmove(spec, spec + 1, sl - 2);
        spec[sl - 2] = 0;
    }
    if (!strchr(spec, ':') && strchr(spec, '=')) *strchr(spec, '=') = ':';
    if (!spec[0]) { ed_msg(E, "effect cancelled"); return; }
    if (!effect_valid(E, spec)) {
        ed_msg(E, "unknown effect or bad values: %s", spec);
        return;
    }
    char *nl = line_add_fx(E->L.v[c->line - 1], spec);
    ed_push_undo(E);
    int line = c->line;
    ed_apply(E, line, nl);
    ed_reload(E);
    ed_select(E, line);
    ed_msg(E, "added fx=%s", spec);
}

static void ed_remove_effect(Ed *E)
{
    Clip *c = ed_clip(E);
    if (!c) { ed_msg(E, "no clip selected"); return; }
    char *nl = line_drop_fx(E->L.v[c->line - 1]);
    if (!nl) { ed_msg(E, "no fx=... effect on this clip"); return; }
    ed_push_undo(E);
    int line = c->line;
    ed_apply(E, line, nl);
    ed_reload(E);
    ed_select(E, line);
    ed_msg(E, "removed last effect");
}

static void ed_set_pitch(Ed *E, const char *text)
{
    Clip *c = ed_clip(E);
    if (!c) { ed_msg(E, "no clip selected"); return; }
    if (!line_is_audio_kw(E->L.v[c->line - 1])) {
        ed_msg(E, "select an audio clip, or an av clip");
        return;
    }
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s", text);
    rstrip_ws(tmp);
    char *end = NULL;
    double v = strtod(tmp, &end);
    if (!tmp[0] || !end || *end || !isfinite(v) || v < -60 || v > 60) {
        ed_msg(E, "pitch must be semitones from -60 to 60");
        return;
    }
    char *nl = line_opt(E->L.v[c->line - 1], "pitch", v);
    ed_push_undo(E);
    int line = c->line;
    ed_apply(E, line, nl);
    ed_reload(E);
    ed_select(E, line);
    ed_msg(E, "pitch %+.2f semitones", v);
}

static void ed_export(Ed *E, const char *wanted)
{
    if (!wanted[0]) {
        ed_msg(E, "render cancelled");
        return;
    }
    if (E->dirty && !ed_save(E)) return;
    char path[2400], out[2600];
    snprintf(path, sizeof path, "%s", wanted);
    size_t pl = strlen(path);
    char *slash = strrchr(path, '/');
    char *dot = strrchr(path, '.');
    int has_ext = dot && (!slash || dot > slash);
    if (!has_ext && pl + 5 < sizeof path) strcat(path, ".mp4");
    if (path[0] == '~' && getenv("HOME"))
        snprintf(out, sizeof out, "%s%s", getenv("HOME"), path + 1);
    else if (path[0] == '/' || !E->P.dir[0])
        snprintf(out, sizeof out, "%s", path);
    else
        snprintf(out, sizeof out, "%s/%s", E->P.dir, path);
    tui_restore();
    deep_check(&E->P, 0);
    if (E->P.errors) {
        printf("\nCannot render: the project has errors (run `tved check` for details).\nPress Enter to return to the editor...");
        fflush(stdout);
        int ch;
        while ((ch = getchar()) != '\n' && ch != EOF) {}
        if (!tui_enter()) E->quit = 1;
        E->last_w = E->last_h = -1;
        E->pix_ok = 0;
        E->pix_t = -1;
        return;
    }
    printf("\nRendering %s ...\n\n", out);
    fflush(stdout);
    Opt o;
    memset(&o, 0, sizeof o);
    o.out = out;
    o.vcodec = "libx264";
    o.preset = "veryfast";
    o.crf = 18;
    o.ab = "192k";
    o.W = E->P.W;
    o.H = E->P.H;
    o.chunk = 2;
    o.jobs = 1;
    o.shared = 1;
    int rc = render(&E->P, &o);
    printf("\n%s\nPress Enter to return to the editor...", rc ? "Render failed." : "Render complete.");
    fflush(stdout);
    int c;
    while ((c = getchar()) != '\n' && c != EOF) {}
    if (!tui_enter()) {
        E->quit = 1;
        return;
    }
    E->last_w = E->last_h = -1;
    E->pix_ok = 0;
    E->pix_t = -1;
    ed_msg(E, rc ? "render failed" : "rendered %s", out);
}

static void ed_next_clip(Ed *E, int dir)
{
    if (E->P.nc == 0) return;
    int cur = E->sel_clip;
    double ct = cur >= 0 && cur < E->P.nc ? E->P.c[cur].start : E->cur;
    int best = -1;
    double bd = 1e30;
    for (int i = 0; i < E->P.nc; i++) {
        if (i == cur) continue;
        if (E->P.c[i].kind == K_AUDIO && E->P.c[i].line == (cur >= 0 ? E->P.c[cur].line : -1)) continue;
        double d = dir > 0 ? E->P.c[i].start - ct : ct - E->P.c[i].start;
        if (dir > 0 ? d <= 1e-9 : d <= 1e-9) continue;
        if (d < bd) { bd = d; best = i; }
    }
    if (best < 0) {
        if (dir > 0) {
            best = 0;
            for (int i = 1; i < E->P.nc; i++) if (E->P.c[i].start < E->P.c[best].start) best = i;
        } else {
            best = 0;
            for (int i = 1; i < E->P.nc; i++) if (E->P.c[i].start > E->P.c[best].start) best = i;
        }
    }
    if (best >= 0) {
        ed_select(E, E->P.c[best].line);
        E->playing = 0;
        E->cur = E->P.c[best].start;
        E->play_wall = now_s();
        if (E->cur < E->view_start || E->cur > E->view_start + E->view_span) ed_zoom(E, 1.0);
    }
}

static int tui_read_key(char *b, size_t n, int ms)
{
    struct pollfd p;
    p.fd = STDIN_FILENO;
    p.events = POLLIN;
    p.revents = 0;
    int pr = poll(&p, 1, ms);
    if (pr <= 0) return 0;
    ssize_t r = read(STDIN_FILENO, b, n - 1);
    if (r <= 0) return 0;
    if (r == 1 && b[0] == 27) {
        /* Slow serial/SSH links can deliver an escape sequence in pieces. */
        struct pollfd q = { STDIN_FILENO, POLLIN, 0 };
        if (poll(&q, 1, 6) > 0) {
            ssize_t r2 = read(STDIN_FILENO, b + 1, n - 2);
            if (r2 > 0) r += r2;
        }
    }
    b[r] = 0;
    return (int)r;
}

static int tui_mouse(Ed *E, const Layout *L, const char *seq)
{
    int b, x, y;
    char m;
    if (sscanf(seq, "\033[<%d;%d;%d%c", &b, &x, &y, &m) != 4) return 0;
    x--; y--;
    if (b == 64 || b == 65) {
        ed_zoom(E, b == 64 ? 0.82 : 1.22);
        return 1;
    }
    int tw = L->W - L->hdr_w;
    double span = E->view_span > 0 ? E->view_span : 1;
    double t = E->view_start + (double)(x - L->hdr_w) / (tw > 0 ? tw : 1) * span;
    if (t < 0) t = 0;
    if (t > project_end(&E->P)) t = project_end(&E->P);
    if (m == 'm') {
        if (E->drag) {
            Clip *c = ed_clip(E);
            if (E->drag_moved && c && c->line == E->drag_line) {
                char *nl = line_clip_patch(E->L.v[c->line - 1], c, c->track, E->drag_start, c->len,
                                           clip_has_in(c), c->in);
                ed_push_undo(E);
                int line = c->line;
                ed_apply(E, line, nl);
                ed_reload(E);
                ed_select(E, line);
                E->dirty = 1;
            }
            E->drag = 0;
            E->drag_moved = 0;
        }
        return 1;
    }
    if (m != 'M') return 0;
    if (E->drag && (b & 32) && y >= L->ruler_y && y < L->status_y && x >= L->hdr_w) {
        double ns = ed_quant(E, t - E->drag_grab);
        if (ns < 0) ns = 0;
        if (fabs(ns - E->drag_start) > 1e-9) E->drag_moved = 1;
        E->drag_start = ns;
        return 1;
    }
    if (y >= L->ruler_y && y < L->status_y && x >= L->hdr_w) {
        E->playing = 0;
        E->cur = ed_quant(E, t);
        if (y > L->ruler_y) {
            int row = E->row_off + (y - L->track_y);
            if (row >= 0 && row < E->nrows) {
                ed_select_at(E, row, E->cur);
                Clip *c = ed_clip(E);
                if (c) {
                    E->drag = 1;
                    E->drag_moved = 0;
                    E->drag_line = c->line;
                    E->drag_grab = E->cur - c->start;
                    if (E->drag_grab < 0) E->drag_grab = 0;
                    if (E->drag_grab > c->len) E->drag_grab = c->len;
                    E->drag_start = c->start;
                }
            }
        }
        return 1;
    }
    return 0;
}

enum { K_UP = 0x101, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_DEL, K_PGUP, K_PGDN, K_BTAB };

static void ed_seek(Ed *E, double dt)
{
    if (E->P.fps <= 0) return;
    E->playing = 0;
    E->cur = ed_quant(E, E->cur + dt);
    if (E->cur < 0) E->cur = 0;
    double end = project_end(&E->P);
    if (E->cur > end) E->cur = end;
}

static int tui_editor(Ed *E)
{
    if (!tui_enter()) {
        fprintf(stderr, "tved: this terminal is not interactive\n");
        return 1;
    }
    E->play_wall = now_s();
    double last_draw = 0;
    int need_draw = 1;
    char b[256];
    while (!E->quit) {
        Layout L;
        tui_layout(E, &L);
        if (E->playing) {
            double now = now_s();
            double end = project_end(&E->P);
            E->cur += (now - E->play_wall) * E->play_dir;
            E->play_wall = now;
            if (E->play_dir > 0 && E->cur >= end) { E->cur = end; E->playing = 0; }
            if (E->play_dir < 0 && E->cur <= 0) { E->cur = 0; E->playing = 0; }
        }
        double now = now_s();
        if (E->msg[0] && E->msg_until <= now) { E->msg[0] = 0; need_draw = 1; }
        int resized = L.W != E->last_w || L.H != E->last_h;
        if (need_draw || resized || (E->playing && now - last_draw > 0.08)) {
            preview_update(E, &L);
            tui_draw(E, &L);
            E->last_w = L.W;
            E->last_h = L.H;
            last_draw = now;
            need_draw = 0;
        }
        int n = tui_read_key(b, sizeof b, E->playing ? 20 : 220);
        if (!n) continue;
        need_draw = 1;
        if (E->prompt) {
            if (b[0] == 27) {
                if (b[1] == 0) E->prompt = 0;   /* Esc cancels; arrows are ignored */
            } else if (b[0] == '\r' || b[0] == '\n') {
                int kind = E->prompt;
                E->prompt = 0;
                if (kind == 2) ed_export(E, E->prompt_text);
                else if (kind == 3) ed_add_effect(E, E->prompt_text);
                else if (kind == 4) ed_set_pitch(E, E->prompt_text);
                else ed_replace_media(E, E->prompt_text);
            } else if (b[0] == 3) {
                E->prompt = 0;
            } else {
                for (int k = 0; b[k]; k++) {
                    unsigned char ch = (unsigned char)b[k];
                    if (ch == 21) {
                        E->prompt_len = 0; E->prompt_text[0] = 0;
                    } else if (ch == 23) {
                        while (E->prompt_len > 0 && E->prompt_text[E->prompt_len - 1] == ' ') E->prompt_len--;
                        while (E->prompt_len > 0 && E->prompt_text[E->prompt_len - 1] != ' ' &&
                               E->prompt_text[E->prompt_len - 1] != '/') E->prompt_len--;
                        E->prompt_text[E->prompt_len] = 0;
                    } else if (ch == 127 || ch == 8) {
                        while (E->prompt_len > 0) {
                            E->prompt_len--;
                            unsigned char c2 = (unsigned char)E->prompt_text[E->prompt_len];
                            E->prompt_text[E->prompt_len] = 0;
                            if ((c2 & 0xc0) != 0x80) break;
                        }
                    } else if (ch >= 32 || ch >= 128) {
                        if (E->prompt_len < (int)sizeof E->prompt_text - 1) {
                            E->prompt_text[E->prompt_len++] = (char)ch;
                            E->prompt_text[E->prompt_len] = 0;
                        }
                    }
                }
            }
            continue;
        }
        if (E->confirm) {
            if (b[0] == 'y' || b[0] == 'Y' || b[0] == '\r' || b[0] == '\n') {
                if (ed_save(E)) E->quit = 1;
                else E->confirm = 0;
            } else if (b[0] == 'n' || b[0] == 'N') {
                E->quit = 1;
            } else if (b[0] == 27 || b[0] == 3) {
                E->confirm = 0;
            }
            continue;
        }
        if (E->show_help) {
            if (b[0] == 27 || b[0] == '?' || b[0] == 'q' || b[0] == 'Q') E->show_help = 0;
            continue;
        }
        if (b[0] == 27 && b[1] == '[' && b[2] == '<') {
            if (tui_mouse(E, &L, b)) continue;
        }
        int shift = 0, ctrl = 0;
        int key = 0;
        if (b[0] == 27 && b[1] == '[') {
            char *p = b + 2;
            if (*p == 'A') key = K_UP;
            else if (*p == 'B') key = K_DOWN;
            else if (*p == 'C') key = K_RIGHT;
            else if (*p == 'D') key = K_LEFT;
            else if (*p == 'H') key = K_HOME;
            else if (*p == 'F') key = K_END;
            else if (*p == 'Z') key = K_BTAB;
            else if (*p == '3' && p[1] == '~') key = K_DEL;
            else if (*p == '5' && p[1] == '~') key = K_PGUP;
            else if (*p == '6' && p[1] == '~') key = K_PGDN;
            else if (*p == '1' && p[1] == ';' && p[3]) {
                shift = p[2] == '2';
                ctrl = p[2] == '5';
                key = p[3] == 'A' ? K_UP : p[3] == 'B' ? K_DOWN : p[3] == 'C' ? K_RIGHT :
                      p[3] == 'D' ? K_LEFT : p[3] == 'Z' ? K_BTAB : 0;
            } else if (*p == '1' && p[1] == '~') key = K_HOME;
            else if (*p == '4' && p[1] == '~') key = K_END;
        } else if (b[0] == 27) {
            key = 27;
        } else {
            key = (unsigned char)b[0];
            if (key == 26) key = 'z';
            if (key == 19) key = 'w';
            if (key == 17) key = 'Q';
        }
        if (!key) continue;
        double fr = 1.0 / (E->P.fps > 0 ? E->P.fps : 25);
        switch (key) {
        case 3:
            E->playing = 0;
            if (E->dirty) E->confirm = 1; else E->quit = 1;
            break;
        case 'q': case 'Q':
            E->playing = 0;
            if (E->dirty) E->confirm = 1; else E->quit = 1;
            break;
        case 'w':
            ed_save(E);
            break;
        case ' ':
            if (E->playing) {
                E->playing = 0;
                E->cur = ed_quant(E, E->cur);
            } else {
                E->playing = 1;
                E->play_dir = 1;
                E->play_wall = now_s();
            }
            break;
        case 'k': case 'K':
            E->playing = 0;
            E->cur = ed_quant(E, E->cur);
            break;
        case 'j': case 'J':
            E->playing = 1;
            E->play_dir = -1;
            E->play_wall = now_s();
            break;
        case 'l': case 'L':
            E->playing = 1;
            E->play_dir = 1;
            E->play_wall = now_s();
            break;
        case K_LEFT:
            if (shift) ed_move_clip(E, -fr, 0);
            else ed_seek(E, -fr);
            break;
        case K_RIGHT:
            if (shift) ed_move_clip(E, fr, 0);
            else ed_seek(E, fr);
            break;
        case K_UP:
            if (shift || ctrl) ed_move_clip(E, 0, 1);
            else {
                int row = E->sel_row - 1;
                if (row < 0 && E->nrows) row = 0;
                ed_select_at(E, row, E->cur);
            }
            break;
        case K_DOWN:
            if (shift || ctrl) ed_move_clip(E, 0, -1);
            else {
                int row = E->sel_row + 1;
                if (row >= E->nrows && E->nrows) row = E->nrows - 1;
                ed_select_at(E, row, E->cur);
            }
            break;
        case K_HOME:
            E->playing = 0; E->cur = 0;
            break;
        case K_END:
            E->playing = 0; E->cur = project_end(&E->P);
            break;
        case K_PGUP:
            ed_seek(E, -5.0);
            break;
        case K_PGDN:
            ed_seek(E, 5.0);
            break;
        case K_DEL: case 127: case 8:
            ed_delete(E);
            break;
        case K_BTAB:
            ed_next_clip(E, -1);
            break;
        case '\t':
            ed_next_clip(E, 1);
            break;
        case '[':
            ed_trim(E, 1);
            break;
        case ']':
            ed_trim(E, 0);
            break;
        case 'M': case 'm': {
            Clip *c = ed_clip(E);
            if (!c || c->media < 0) {
                ed_msg(E, "the selected clip has no media file");
            } else {
                E->playing = 0;
                E->prompt = 1;
                E->prompt_len = 0;
                E->prompt_text[0] = 0;
                snprintf(E->prompt_label, sizeof E->prompt_label,
                         "File for media \"%.80s\":", E->P.m[c->media].name);
                snprintf(E->prompt_text, sizeof E->prompt_text, "%s", E->P.m[c->media].path);
                E->prompt_len = (int)strlen(E->prompt_text);
            }
            break;
        }
        case 'R': case 'r': {
            E->playing = 0;
            E->prompt = 2;
            char base[2304], stem[2304];
            path_base(E->path, base, sizeof base);
            path_stem(base, stem, sizeof stem);
            snprintf(E->prompt_label, sizeof E->prompt_label, "Output file (mp4/mov/mkv):");
            snprintf(E->prompt_text, sizeof E->prompt_text, "%.2000s.mp4", stem);
            E->prompt_len = (int)strlen(E->prompt_text);
            break;
        }
        case 'F': case 'f': {
            Clip *c = ed_clip(E);
            if (!c && E->P.nc == 0) {
                ed_msg(E, "no clip selected");
            } else if (c && c->kind == K_AUDIO) {
                ed_msg(E, "select a video, colour or text clip");
            } else {
                E->playing = 0;
                E->prompt = 3;
                E->prompt_len = 0;
                E->prompt_text[0] = 0;
                snprintf(E->prompt_label, sizeof E->prompt_label,
                         "Effect for selected clip (name[:values]):");
            }
            break;
        }
        case 'P': case 'p': {
            Clip *c = ed_clip(E);
            if (!c || !line_is_audio_kw(E->L.v[c->line - 1])) {
                ed_msg(E, "select an audio clip, or an av clip");
            } else {
                E->playing = 0;
                E->prompt = 4;
                snprintf(E->prompt_label, sizeof E->prompt_label,
                         "Semitones for selected clip:");
                snprintf(E->prompt_text, sizeof E->prompt_text, "%.4g", c->pitch);
                E->prompt_len = (int)strlen(E->prompt_text);
            }
            break;
        }
        case 'X': case 'x':
            ed_remove_effect(E);
            break;
        case 's': case 'S':
            ed_split(E);
            break;
        case '+': case '=':
            ed_zoom(E, 0.80);
            break;
        case '-': case '_':
            ed_zoom(E, 1.25);
            break;
        case '0':
            ed_fit(E);
            break;
        case '?':
            E->show_help = 1;
            break;
        case 'z':
            ed_undo(E);
            break;
        case 27:
            E->playing = 0;
            E->confirm = 0;
            break;
        default:
            break;
        }
    }
    tui_restore();
    unlink(E->tmp);
    return 0;
}

/* ---- relink / pack ------------------------------------------------------- */

static const char *path_leaf(const char *p)
{
    const char *a = strrchr(p, '/'), *b = strrchr(p, '\\');
    return b > a ? b + 1 : a ? a + 1 : p;
}

static int leaf_eq(const char *path, const char *want)
{
    return strcasecmp(path_leaf(path), want) == 0;
}

static int search_tree(const char *dir, const char *want, char *out, size_t n, int depth)
{
    if (depth > 14) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    int found = 0;
    while (!found && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 14) found = search_tree(path, want, out, n, depth + 1);
        } else if (S_ISREG(st.st_mode) && leaf_eq(path, want)) {
            snprintf(out, n, "%s", path);
            found = 1;
        }
    }
    closedir(d);
    return found;
}

static int is_abs_path(const char *p)
{
    return p[0] == '/' || (isalpha((unsigned char)p[0]) && p[1] == ':') ||
           (p[0] == '\\' && p[1] == '\\');
}

static int resolve_media_path(const char *project_dir, const char *path,
                              char **roots, int nroots, char *out, size_t n)
{
    if (access(path, R_OK) == 0) {
        snprintf(out, n, "%s", path);
        return 1;
    }
    if (!is_abs_path(path)) {
        char cand[PATH_MAX];
        snprintf(cand, sizeof cand, "%s/%s", project_dir, path);
        if (access(cand, R_OK) == 0) { snprintf(out, n, "%s", cand); return 1; }
    }
    const char *want = path_leaf(path);
    for (int i = 0; i < nroots; i++)
        if (search_tree(roots[i], want, out, n, 0)) return 1;
    return 0;
}

static int mkdir_p_rec(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    size_t len = strlen(tmp);
    if (!len) return 0;
    for (size_t i = 1; i <= len; i++) {
        if (tmp[i] == '/' || tmp[i] == 0) {
            char c = tmp[i];
            tmp[i] = 0;
            if (tmp[0] && mkdir(tmp, 0755) != 0 && errno != EEXIST) return 0;
            tmp[i] = c;
        }
    }
    return 1;
}

static int copy_file(const char *src, const char *dst)
{
    FILE *a = fopen(src, "rb"), *b = fopen(dst, "wb");
    if (!a || !b) { if (a) fclose(a); if (b) fclose(b); return 0; }
    char buf[65536];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof buf, a)) > 0)
        if (fwrite(buf, 1, n, b) != n) { ok = 0; break; }
    if (ferror(a)) ok = 0;
    fclose(a); fclose(b);
    return ok;
}

static void collect_search_roots(const char *project_dir, char **argv, int argc,
                                 char **roots, int *nr, int max)
{
    *nr = 0;
    if (*nr < max) roots[(*nr)++] = strdup(project_dir);
    for (int i = 0; i < argc; i++)
        if ((!strcmp(argv[i], "--search") || !strcmp(argv[i], "--media-dir")) && i + 1 < argc) {
            char ab[PATH_MAX];
            abs_path(argv[i + 1], ab, sizeof ab);
            roots[(*nr)++] = strdup(ab);
        }
    if (*nr == 1) {
        const char *h = getenv("HOME");
        if (h && *nr < max) roots[(*nr)++] = strdup(h);
        const char *u = getenv("USER");
        char m[PATH_MAX];
        if (u && *nr < max) { snprintf(m, sizeof m, "/run/media/%s", u); roots[(*nr)++] = strdup(m); }
        if (*nr < max) roots[(*nr)++] = strdup("/mnt");
        if (*nr < max) roots[(*nr)++] = strdup("/media");
    }
}

static int relink_file(const char *file, const char *outfile, char **roots, int nroots,
                       int dry, int do_pack, const char *packdir)
{
    FILE *fp = fopen(file, "r");
    if (!fp) { fprintf(stderr, "tved: cannot open %s\n", file); return 0; }
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", file);
    char *sl = strrchr(dir, '/');
    if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
    Str out = {0};
    char *line = NULL; size_t cap = 0;
    int changed = 0, missing = 0;
    char (*pairs)[2][PATH_MAX] = NULL;
    int npairs = 0;
    if (do_pack) {
        char md[PATH_MAX];
        snprintf(md, sizeof md, "%s/media", packdir);
        if (!mkdir_p_rec(packdir) || !mkdir_p_rec(md)) { fclose(fp); return 0; }
    }
    while (getline(&line, &cap, fp) >= 0) {
        char copy[8192];
        snprintf(copy, sizeof copy, "%s", line);
        char *t[4]; int bad = 0;
        int n = tokenize(copy, t, 4, &bad);
        if (n >= 3 && !strcmp(t[0], "media") && !bad) {
            char found[PATH_MAX];
            if (resolve_media_path(dir, t[2], roots, nroots, found, sizeof found)) {
                if (strcmp(found, t[2])) changed++;
                if (do_pack) {
                    char base[512], rel[PATH_MAX], dst[PATH_MAX];
                    snprintf(base, sizeof base, "%s", path_leaf(found));
                    /* keep names unique inside the pack */
                    int dup = 0;
                    for (int i = 0; i < npairs; i++) if (!strcmp(pairs[i][1], base)) dup = 1;
                    if (dup) {
                        char stem[512], ext[64] = "";
                        snprintf(stem, sizeof stem, "%s", base);
                        char *dot = strrchr(stem, '.');
                        if (dot && dot != stem) { snprintf(ext, sizeof ext, "%s", dot); *dot = 0; }
                        for (int k = 2; ; k++) {
                            snprintf(base, sizeof base, "%s_%d%s", stem, k, ext);
                            dup = 0;
                            for (int i = 0; i < npairs; i++) if (!strcmp(pairs[i][1], base)) dup = 1;
                            if (!dup) break;
                        }
                    }
                    snprintf(rel, sizeof rel, "media/%s", base);
                    snprintf(dst, sizeof dst, "%s/%s", packdir, rel);
                    pairs = realloc(pairs, sizeof(*pairs) * (size_t)(npairs + 1));
                    snprintf(pairs[npairs][0], PATH_MAX, "%s", t[1]);
                    snprintf(pairs[npairs][1], PATH_MAX, "%s", base);
                    npairs++;
                    if (!copy_file(found, dst)) {
                        fprintf(stderr, "tved: could not copy %s\n", found);
                        missing++;
                    }
                    sa(&out, "media "); quote_tved(&out, t[1]); sa(&out, " "); quote_tved(&out, rel); sa(&out, "\n");
                } else {
                    sa(&out, "media "); quote_tved(&out, t[1]); sa(&out, " "); quote_tved(&out, found); sa(&out, "\n");
                }
            } else {
                missing++;
                fprintf(stderr, "tved: missing media: %s (from %s)\n", t[2], t[1]);
                if (do_pack) { free(line); fclose(fp); free(out.s); free(pairs); return 0; }
                sa(&out, "%s", line);
            }
        } else sa(&out, "%s", line);
    }
    free(line); fclose(fp);
    if (dry) {
        printf("%d media path(s) changed, %d missing\n", changed, missing);
        free(out.s); free(pairs);
        return missing == 0;
    }
    if (!outfile) outfile = file;
    int ok = write_file(outfile, out.s);
    free(out.s); free(pairs);
    if (ok) printf("%d media path(s) changed, %d missing\n", changed, missing);
    return ok && missing == 0;
}

int main(int argc, char **argv)
{
    setlocale(LC_NUMERIC, "C");
    if (argc < 2 || !strcmp(argv[1], "help") || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
        usage();
        return argc < 2;
    }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "new")) {
        if (argc != 3) { fprintf(stderr, "usage: tved new PROJECT\n"); return 1; }
        if (access(argv[2], F_OK) == 0) { fprintf(stderr, "tved: %s already exists\n", argv[2]); return 1; }
        if (!write_file(argv[2], EXAMPLE)) return 1;
        printf("wrote %s - put clip.mp4 and song.mp3 next to it (or edit the media lines), then:\n"
               "  tved check %s\n  tved frame %s 1 test.png\n  tved render %s -o out.mp4\n",
               argv[2], argv[2], argv[2], argv[2]);
        return 0;
    }
    if (argc < 3) { usage(); return 1; }
    if (!strcmp(cmd, "edit") || !strcmp(cmd, "tui")) {
        Ed E;
        if (!ed_open(&E, argv[2], argc, argv, 3)) {
            tl_free(&E.L);
            free_project_data(&E.P);
            free(E.pix);
            for (int i = 0; i < E.nundo; i++) tl_free(&E.undo[i]);
            return 1;
        }
        int rc = tui_editor(&E);
        free_project_data(&E.P);
        tl_free(&E.L);
        free(E.pix);
        for (int i = 0; i < E.nundo; i++) tl_free(&E.undo[i]);
        unlink(E.tmp);
        return rc;
    }
    if (!strcmp(cmd, "veginfo")) {
        double tu = 1e7;
        for (int i = 3; i + 1 < argc; i++) if (!strcmp(argv[i], "--time-unit")) tu = atof(argv[i + 1]);
        return veg_info(argv[2], tu > 0 ? tu : 1e7);
    }
    if (!strcmp(cmd, "import")) {
        VegOpt VO;
        argc = pull_veg_opts(argc, argv, 3, &VO);
        const char *out = NULL;
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
            else if (!strcmp(argv[i], "--no-audio")) ;
            else { fprintf(stderr, "tved: unknown option for import: %s\n", argv[i]); return 1; }
        }
        char def[2100];
        if (!out) {
            snprintf(def, sizeof def, "%s", argv[2]);
            char *dot = strrchr(def, '.');
            if (dot && strchr(dot, '/') == NULL) *dot = 0;
            strcat(def, ".tved");
            out = def;
        }
        char *text = veg_to_tved(argv[2], &VO);
        if (!text) return 1;
        int okw = write_file(out, text);
        free(text);
        if (okw) printf("wrote %s\n", out);
        return okw ? 0 : 1;
    }
    if (!strcmp(cmd, "relink")) {
        const char *out = NULL, *file = argv[2];
        int inplace = 0, dry = 0;
        char *roots[64]; int nroots = 0;
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
            else if (!strcmp(argv[i], "--in-place")) inplace = 1;
            else if (!strcmp(argv[i], "--dry-run")) dry = 1;
            else if (!strcmp(argv[i], "--search") || !strcmp(argv[i], "--media-dir")) { if (i + 1 < argc) i++; }
            else { fprintf(stderr, "tved: unknown relink option %s\n", argv[i]); return 1; }
        }
        char defout[PATH_MAX];
        if (!out && !inplace) { snprintf(defout, sizeof defout, "%s.relinked.tved", file); out = defout; }
        collect_search_roots(file, argv, argc, roots, &nroots, 64);
        return relink_file(file, inplace ? file : out, roots, nroots, dry, 0, NULL) ? 0 : 1;
    }
    if (!strcmp(cmd, "pack")) {
        const char *file = argv[2], *packdir = NULL;
        char *roots[64]; int nroots = 0;
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "-o") && i + 1 < argc) packdir = argv[++i];
            else if (!strcmp(argv[i], "--search") || !strcmp(argv[i], "--media-dir")) { if (i + 1 < argc) i++; }
            else { fprintf(stderr, "tved: unknown pack option %s\n", argv[i]); return 1; }
        }
        if (!packdir) { fprintf(stderr, "tved: pack needs -o DIR\n"); return 1; }
        char outfile[PATH_MAX];
        snprintf(outfile, sizeof outfile, "%s/%s", packdir, path_leaf(file));
        collect_search_roots(file, argv, argc, roots, &nroots, 64);
        return relink_file(file, outfile, roots, nroots, 0, 1, packdir) ? 0 : 1;
    }
    Project P;
    int ok;
    char vegtmp[2300] = "";
    const char *music_opt = NULL;
    int export_stdout = 0;
    if (!strcmp(cmd, "exportsh"))
        for (int i = 3; i < argc; i++) {
            if ((!strcmp(argv[i], "-o") || !strcmp(argv[i], "--script")) && i + 1 < argc &&
                !strcmp(argv[i + 1], "-")) export_stdout = 1;
            else if (!strcmp(argv[i], "--print")) export_stdout = 1;
        }
    for (int i = 3; i + 1 < argc; i++) if (!strcmp(argv[i], "--music")) { music_opt = argv[i + 1]; break; }
    if (is_vegas_project(argv[2])) {
        VegOpt VO;
        int from = !strcmp(cmd, "frame") ? 5 : 3;
        if (from > argc) from = argc;
        argc = pull_veg_opts(argc, argv, from, &VO);
        VO.quiet = export_stdout;
        ok = load_veg_project(&P, argv[2], &VO, vegtmp, sizeof vegtmp);
        if (vegtmp[0]) unlink(vegtmp);
        if (!ok && !P.nc && !P.errors) return 1;
    } else ok = load_project(&P, argv[2], music_opt);

    if (!strcmp(cmd, "check")) {
        deep_check(&P, 1);   /* even with errors: report everything in one go */
        if (P.nc) print_table(&P);
        printf("\n%d error(s), %d warning(s)\n", P.errors, P.warnings);
        return P.errors ? 1 : 0;
    }
    if (!strcmp(cmd, "timeline")) {
        if (!ok) return 1;
        int w = argc > 3 ? atoi(argv[3]) : 0;
        if (w <= 0) { const char *c = getenv("COLUMNS"); w = c ? atoi(c) : 80; }
        draw_timeline(&P, w);
        return 0;
    }
    if (!strcmp(cmd, "frame")) {
        if (argc < 5) { fprintf(stderr, "usage: tved frame PROJECT TIME OUT.png [--size WxH]\n"); return 1; }
        double t;
        if (!parse_time(argv[3], &t) || t < 0) { fprintf(stderr, "tved: bad time '%s'\n", argv[3]); return 1; }
        if (!ok) return 1;
        if (t >= project_end(&P)) {
            fprintf(stderr, "tved: %.3f s is after the end of the project (%.3f s)\n", t, project_end(&P));
            return 1;
        }
        deep_check(&P, 0);
        if (P.errors) return 1;
        Opt o;
        if (!parse_opts(&o, &P, argc, argv, 5)) return 1;
        if (o.music && apply_music_paths(&P, o.music) < 0) return 1;
        return render_frame(&P, &o, t, argv[4]);
    }
    if (!strcmp(cmd, "render")) {
        Opt o;
        if (!parse_opts(&o, &P, argc, argv, 3)) return 1;
        if (!o.out) { fprintf(stderr, "tved: render needs -o OUT.mp4\n"); return 1; }
        if (!ok) return 1;
        if (o.music && apply_music_paths(&P, o.music) < 0) return 1;
        deep_check(&P, 0);
        if (P.errors) { fprintf(stderr, "tved: fix the errors above first (tved check shows everything)\n"); return 1; }
        return render(&P, &o);
    }
    if (!strcmp(cmd, "exportsh")) {
        if (!ok) return 1;
        const char *script = NULL, *video = NULL;
        char **av = calloc((size_t)argc + 1, sizeof *av);
        if (!av) return 1;
        int ac = 0;
        for (int i = 0; i < 3 && i < argc; i++) av[ac++] = argv[i];
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "-o") || !strcmp(argv[i], "--script")) {
                if (i + 1 >= argc) { fprintf(stderr, "tved: %s needs a value\n", argv[i]); free(av); return 1; }
                script = argv[++i];
            } else if (!strcmp(argv[i], "--video") || !strcmp(argv[i], "--output")) {
                if (i + 1 >= argc) { fprintf(stderr, "tved: %s needs a value\n", argv[i]); free(av); return 1; }
                video = argv[++i];
            } else av[ac++] = argv[i];
        }
        av[ac] = NULL;
        Opt o;
        if (!parse_opts(&o, &P, ac, av, 3)) { free(av); return 1; }
        char stem[PATH_MAX], defscript[PATH_MAX], defvideo[PATH_MAX];
        path_stem(argv[2], stem, sizeof stem);
        if (!script) { snprintf(defscript, sizeof defscript, "%s.sh", stem); script = defscript; }
        if (!video) { snprintf(defvideo, sizeof defvideo, "%s.mp4", stem); video = defvideo; }
        o.out = video;
        if (o.music && apply_music_paths(&P, o.music) < 0) { free(av); return 1; }
        deep_check(&P, 0);
        if (P.errors) {
            fprintf(stderr, "tved: fix the errors above first (tved check shows everything)\n");
            free(av);
            return 1;
        }
        int rc = export_sh(&P, &o, script, argv[2]);
        free(av);
        return rc;
    }
    fprintf(stderr, "tved: unknown command '%s' (see `tved help`)\n", cmd);
    return 1;
}
