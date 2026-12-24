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
    FXE_LEVELS, FXE_CHROMAKEY, FXE_VBAL, FXE_VSAT,
    FXE_GHOST, FXE_LINEDRAW, FXE_GLOWPRO, FXE_WIGGLE, FXE_FISHEYE, FXE_DUOCHROME,
    FXE_COLORFIXER, FXE_SHADOW3D,
    /* legacy tved effects, kept so older projects and the short text options still work */
    FXE_SWIRL_DEG, FXE_BULGE, FXE_WAVE_PIX, FXE_SHARPEN, FXE_UNSHARP, FXE_PIXELATE,
    FXE_RADIALPIXELATE, FXE_ADDNOISE, FXE_MINMAX, FXE_LAYERDIM, FXE_LINESYNC, FXE_GRADBG, FXE_COLORPENCIL, FXE_MIRROR, FXE_FLIP, FXE_EDGES, FXE_CONV,
    FXE_LUTFILTER, FXE_BCCBULGE, FXE_WARPWAVES
};
#define FX_MAXP 512
enum {
    VKF_AMOUNT, VKF_AMOUNT1, VKF_ANGLE, VKF_HUE, VKF_SAT, VKF_LUM,
    VKF_CX, VKF_CY, VKF_BRIGHT, VKF_CONTRAST,
    VKF_P0, VKF_P1, VKF_P2, VKF_P3, VKF_P4,
    VKF_P5, VKF_P6, VKF_P7, VKF_P8, VKF_P9, VKF_P10, VKF_P11,
    VKF_P12, VKF_P13, VKF_P14, VKF_P15, VKF_P16, VKF_P17, VKF_P18,
    VKF_P19, VKF_P20, VKF_P21, VKF_P22, VKF_P23,
    VKF_BCENTER, VKF_A, VKF_B, VKF_DESAT
};
#define VKF_MAXP 24

typedef struct { int field, n; double t[16], v[16]; } VFxKey;
typedef struct { int field, n; double *t, *v; } VFxTrack;
typedef struct { int nk; VFxTrack k[VKF_MAXP + 16]; } VLegacyAnim;

typedef struct {
    int type;
    double p[FX_MAXP];
    double p2[FX_MAXP];              /* end values for a linear tween */
    int tween;
    int ip[4];
    float mtx[12];
    int nstops;
    double stop_pos[9], stop_rgb[9][3], stop_a[9];
    int ncurve[4], curve_hok[4];
    float curve_x[4][16], curve_y[4][16];
    float curve_ix[4][16], curve_iy[4][16], curve_ox[4][16], curve_oy[4][16];
    char name[80];
    char path[2048];                 /* LUT Filter .cube path */
} Fx;

static const double TV_DEFAULT[8] = { 1.6, 0.32, 0.66, 1.0, 1.0, 0.15, 0.5, 0.0 };
static double fx_corr_power(double gamma);

/* Convert the legacy 11-value Color Corrector (Secondary) layout
 * (RotateHue, Saturation, Gamma, Gain, Offset, LumaLow, LumaHigh, LumaSmooth,
 *  HueCenter, HueWidth, HueSmooth) to the 23-value measured layout. */
static void fx_sec_old_to_new(double *q, const double old[11])
{
    double o0 = old[0], o1 = old[1], o2 = old[2], o3 = old[3], o4 = old[4];
    double o5 = old[5], o6 = old[6], o7 = old[7], o8 = old[8], o9 = old[9], o10 = old[10];
    if (o9 >= 360) o9 = 360;
    for (int k = 0; k < 23; k++) q[k] = 0;
    q[0] = 1; q[1] = o5 / 255.0; q[2] = o6 / 255.0; q[3] = o7 / 255.0;
    q[4] = 1; q[5] = 0; q[6] = 162.0 / 255.0; q[7] = 0;
    q[8] = 1; q[9] = o8; q[10] = o9 / 2.0; q[11] = o10;
    q[12] = 0; q[13] = 0;
    double ang = o0 * M_PI / 180.0;
    q[14] = cos(ang); q[15] = sin(ang); q[16] = 0; q[17] = 0;
    q[18] = fmax(0, o1); q[19] = fx_corr_power(o2); q[20] = o3; q[21] = o4 / 255.0; q[22] = 1;
}

typedef struct {
    int kind, line, track;
    double start, len;
    int media;                       /* video / audio */
    double in, speed, pitch, vol;
    char multipitch[256];             /* comma-separated semitone voices */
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
    int mute, locked, loop;             /* event switches; loop defaults to on */
    int has_sub; double sub_start, sub_len;
    int channels;                       /* 0 both, 1 left, 2 right, 3 combine, 4 swap */
    int invert_phase;
    double normalize;                   /* Normalize gain (1 = off) */
    int reduce_interlace;
    double undersample;                 /* 0 or 1 = every source frame */
    int stretch;                        /* 0 smooth, 1 deep, 2 quick, 3 pieces, 4 none */
    int formants;                       /* 1 = preserved */
    int has_win, has_win2; double win[5], win2[5], wint;   /* Pan/Crop window: cx cy w h rot(deg) */
    double fx_off, fx_dur; int has_fxspan;   /* linear tween time base for fxtween effects */
    int srcw, srch;                  /* the pixel frame win is measured in (default: the media's size) */
    char color[64];                  /* color / noise base / text color */
    char text[1024]; char font[256]; int text_align, text_valign; double size; int has_tx, has_ty; double tx, ty;
} Clip;

typedef struct {
    int W, H; double fps; int ar;
    char font[2048]; int rubberband; char bg[64]; double length;
    double track_pitch[512];         /* track-level Pitch Shift in semitones */
    int track_invert[512];           /* track Invert Phase switch */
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
    int is_lut = !strcmp(n, "lutfilter") || !strcmp(n, "lut");
    const double *dp = (!strcmp(n, "deform") && params) ? deform_preset_lookup(params) : NULL;
    int nv = 0;
    if (is_lut) {
        char rest[4096];
        snprintf(rest, sizeof rest, "%s", params ? params : "");
        double gain = 1; int interp = 0;
        char *c2 = strrchr(rest, ',');
        if (c2) {
            double iv = 0;
            if (parse_num(c2 + 1, &iv) && (iv == 0 || iv == 1 || iv == 2)) interp = (int)iv;
            *c2 = 0;
            char *c1 = strrchr(rest, ',');
            if (c1) {
                if (parse_num(c1 + 1, &gain)) *c1 = 0;
                else gain = 1;
            }
        }
        f->type = FXE_LUTFILTER;
        f->ip[0] = interp;
        f->p[0] = fx_clamp(gain, 0, 1);
        snprintf(f->path, sizeof f->path, "%s", rest);
        nv = 0;
    } else if (dp) {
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
        q[2] = nv > 2 ? q[2] : 0.5;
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
        f->ip[0] = nv > 3 && q[3] != 0;
        q[4] = nv > 4 ? fx_clamp(q[4], 0, 1) : 0;
    }
    else if (!strcmp(n, "colorfixer") || !strcmp(n, "colorfixerpro") || !strcmp(n, "newbluecolorfixer")) {
        f->type = FXE_COLORFIXER;
        q[0] = nv > 0 ? fx_clamp(q[0], 0, 1) : 0;
        q[1] = nv > 1 ? fx_clamp(q[1], -1, 1) : 0;
        q[2] = nv > 2 ? fx_clamp(q[2], -1, 1) : 0;
        q[3] = nv > 3 ? fx_clamp(q[3], 0, 1) : 0;
        q[4] = nv > 4 ? fx_clamp(q[4], 0, 1) : 0;
        q[5] = nv > 5 ? fx_clamp(q[5], 0, 1) : 1;
        q[6] = nv > 6 ? fx_clamp(q[6], 0, 1) : 1;
        q[7] = nv > 7 ? fx_clamp(q[7], 0, 1) : 1;
        q[8] = nv > 8 ? fx_clamp(q[8], 0, 1) : 1;
    }
    else if (!strcmp(n, "bccbulge") || !strcmp(n, "bcc_bulge")) {
        f->type = FXE_BCCBULGE;
        q[0] = nv > 0 ? q[0] : 100;      /* height */
        q[1] = nv > 1 ? q[1] : 0;        /* perspective */
        q[2] = nv > 2 ? q[2] : 100;      /* radius */
        q[3] = nv > 3 ? q[3] : 0;        /* taper */
        q[4] = nv > 4 ? q[4] : 0;        /* stretch */
        q[5] = nv > 5 ? q[5] : 0;        /* stretch angle */
        q[6] = nv > 6 ? fx_clamp(q[6], 0, 1) : 0.5;
        q[7] = nv > 7 ? fx_clamp(q[7], 0, 1) : 0.5;
    }
    else if (!strcmp(n, "warpwaves") || !strcmp(n, "s_warpwaves") || !strcmp(n, "sapphirewarps")) {
        f->type = FXE_WARPWAVES;
        q[0] = nv > 0 ? q[0] : 0.1;      /* amplitude */
        q[1] = nv > 1 ? q[1] : 8.0;      /* frequency */
        q[2] = nv > 2 ? q[2] : 45.0;     /* angle */
        q[3] = nv > 3 ? q[3] : 90.0;     /* displace angle */
        q[4] = nv > 4 ? q[4] : 0.0;      /* phase start */
        q[5] = nv > 5 ? q[5] : 0.0;      /* phase speed */
        q[6] = nv > 6 && q[6] > 0.001 ? q[6] : 1.0; /* z dist */
        q[7] = nv > 7 ? q[7] : 2;        /* wrap mode */
    }
    else if (!strcmp(n, "vcc")) {
        f->type = FXE_COLORCORR; f->ip[0] = 1;
        for (int k = 0; k < 10; k++) q[k] = nv > k ? q[k] : (k == 6 ? 1 : k == 7 ? 1 : k == 8 ? 1 : 0);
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
        if (ns < 1 || ns > 9 || nv != 2 + ns * stride) {
            perr(P, ln, "fx=gradient needs amount,count,pos,r,g,b[,a],... (up to 9 stops)");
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
        /* Legacy 8-bit VEGAS projects (before Pro 18) compare in 16-235 video levels. */
        if (nv > 1 && q[1] != 0) q[0] = (q[0] * 255.0 - 16.0) / 219.0;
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
        f->p[0] = nv > 1 ? fx_clamp(q[1], 0, 1) : 0.25;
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
    else if (!strcmp(n, "vbal")) {
        f->type = FXE_VBAL;
        for (int k = 0; k < 4; k++) q[k] = nv > k ? q[k] : (k == 3 ? 1 : 0);
        q[3] = (int)fx_clamp(q[3], 0, 2);
    }
    else if (!strcmp(n, "vsat")) {
        f->type = FXE_VSAT;
        double d[5] = {0, 0.5, 0.25, 0, 0};
        for (int k = 0; k < 5; k++) q[k] = nv > k ? q[k] : d[k];
        q[2] = fmax(1e-6, q[2]);
    }
    else if (!strcmp(n, "levels")) {
        f->type = FXE_LEVELS;
        f->ip[0] = nv > 0 ? (int)fx_clamp(q[0], 0, 4) : 0;
        double d[5] = { 0, 1, 0, 1, 1 };
        for (int k = 0; k < 5; k++) q[k] = nv > k + 1 ? q[k + 1] : d[k];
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
        if (nv > 11) {
            static const double d[23] = {1,0,1,0, 1,0,162.0/255,0, 1,180,180,0, 0,0, 1,0, 0,0, 1,1,1,0,1};
            for (int k = 0; k < 23; k++) q[k] = nv > k ? q[k] : d[k];
        } else {
            double old[11] = {0,1,1,1,0, 0,255,0, 180,360,0};
            for (int k = 0; k < 11; k++) if (nv > k) old[k] = q[k];
            fx_sec_old_to_new(q, old);
        }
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
    else if (!strcmp(n, "ripple") || !strcmp(n, "stripple")) {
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
        for (int k = 0; k < 8; k++) if (k >= nv) q[k] = TV_DEFAULT[k];
        q[0] = fx_clamp(q[0], 1, 4);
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
    else if (!strcmp(n, "film2")) {
        f->type = FXE_FILM; f->ip[0] = 1;
        double d[6] = {0.15, 0.35, 0.352941, 0.717647, 0.74902, 1};
        for (int k = 0; k < 6; k++) q[k] = nv > k ? q[k] : d[k];
        q[0] = fx_clamp(q[0], 0, 1); q[1] = fx_clamp(q[1], 0, 1);
        for (int k = 2; k < 5; k++) q[k] = fx_clamp(q[k], 0, 1);
        q[5] = q[5] != 0;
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
    else if (is_lut) { f->type = FXE_LUTFILTER; }
    else { perr(P, ln, "unknown effect '%s' in fx='%s'", n, s); c->nfx--; return 0; }
    return 1;
}

/* fxtween="name:start-params|name:end-params" - one effect linearly interpolated
 * across its clip from the start parameters to the end parameters. */
static int fx_parse_tween(Project *P, int ln, Clip *c, const char *s)
{
    char b1[2048], b2[2048];
    const char *bar = strchr(s, '|');
    if (!bar || bar == s || !bar[1]) { perr(P, ln, "fxtween needs start|end effects: '%s'", s); return 0; }
    size_t n1 = (size_t)(bar - s), n2 = strlen(bar + 1);
    if (n1 >= sizeof b1 || n2 >= sizeof b2) { perr(P, ln, "fxtween is too long"); return 0; }
    memcpy(b1, s, n1); b1[n1] = 0;
    memcpy(b2, bar + 1, n2 + 1);
    if (!fx_parse(P, ln, c, b1)) return 0;
    int idx = c->nfx - 1;
    Clip tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.kind = K_VIDEO;
    if (!fx_parse(P, ln, &tmp, b2) || tmp.nfx != 1) {
        c->nfx = idx;
        free(tmp.fx);
        return 0;
    }
    Fx *es = &c->fx[idx], *ee = &tmp.fx[0];
    if (es->type != ee->type) {
        perr(P, ln, "fxtween start/end effect types differ: '%s'", s);
        c->nfx = idx;
        free(tmp.fx);
        return 0;
    }
    memcpy(es->p2, ee->p, sizeof es->p2);
    es->tween = 1;
    free(tmp.fx);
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
    c.loop = 1; c.normalize = 1;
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
        if (!strcmp(k, "in")) { applies = isav; ok = parse_time(v, &c.in) && c.in >= 0; }
        else if (!strcmp(k, "speed")) { applies = isav; ok = parse_num(v, &c.speed) && c.speed > 0; }
        else if (!strcmp(k, "reverse")) { applies = isav; ok = parse_num(v, &d) && (d == 0 || d == 1); c.reverse = d != 0; }
        else if (!strcmp(k, "pitch")) { applies = kind == K_AUDIO || both; ok = parse_num(v, &c.pitch) && fabs(c.pitch) <= 60; }
        else if (!strcmp(k, "multipitch") || !strcmp(k, "mp")) {
            applies = kind == K_AUDIO || both;
            ok = parse_multipitch_list(v, c.multipitch, sizeof c.multipitch);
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
            if (ok) { Fx *f = fx_new(&c); f->type = FXE_BRICON; f->p[0] = c.bright; f->p[1] = 0; f->p[2] = 0.5; }
        }
        else if (!strcmp(k, "contrast")) {
            applies = kind == K_VIDEO; ok = parse_num(v, &c.contrast) && c.contrast >= -10 && c.contrast <= 10;
            if (ok) {
                Fx *f = fx_new(&c); f->type = FXE_BRICON; f->p[0] = 0;
                double m = c.contrast;
                f->p[1] = m <= 1 ? m - 1 : 1 - 1 / m;
                f->p[2] = 0.5;
            }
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
        else if (!strcmp(k, "mute") || !strcmp(k, "locked") || !strcmp(k, "loop") ||
                 !strcmp(k, "invertphase") || !strcmp(k, "invert_phase")) {
            applies = (!strcmp(k, "invertphase") || !strcmp(k, "invert_phase")) ? (kind == K_AUDIO || both) : 1;
            ok = parse_num(v, &d) && (d == 0 || d == 1);
            if (ok) {
                if (!strcmp(k, "mute")) c.mute = d != 0;
                else if (!strcmp(k, "locked")) c.locked = d != 0;
                else if (!strcmp(k, "loop")) c.loop = d != 0;
                else c.invert_phase = d != 0;
            }
        }
        else if (!strcmp(k, "clip")) {
            applies = kind == K_VIDEO || kind == K_AUDIO;
            double sv[2];
            int cnt = parse_list(v, sv, 2, 2);
            ok = cnt == 2 && sv[0] >= 0 && sv[1] > 0;
            if (ok) { c.has_sub = 1; c.sub_start = sv[0]; c.sub_len = sv[1]; }
        }
        else if (!strcmp(k, "channels")) {
            applies = kind == K_AUDIO || both;
            ok = 1;
            if (!strcmp(v, "both")) c.channels = 0;
            else if (!strcmp(v, "left") || !strcmp(v, "leftonly")) c.channels = 1;
            else if (!strcmp(v, "right") || !strcmp(v, "rightonly")) c.channels = 2;
            else if (!strcmp(v, "combine")) c.channels = 3;
            else if (!strcmp(v, "swap")) c.channels = 4;
            else ok = 0;
        }
        else if (!strcmp(k, "normalize")) {
            applies = kind == K_AUDIO || both;
            ok = parse_num(v, &c.normalize) && c.normalize > 0 && c.normalize <= 1000;
        }
        else if (!strcmp(k, "undersample")) {
            applies = kind == K_VIDEO;
            ok = parse_num(v, &d) && d > 0 && d <= 1;
            if (ok) c.undersample = d < 1 ? d : 0;
        }
        else if (!strcmp(k, "interlace") || !strcmp(k, "reduceinterlace")) {
            applies = kind == K_VIDEO;
            ok = parse_num(v, &d) && (d == 0 || d == 1);
            if (ok) c.reduce_interlace = d != 0;
        }
        else if (!strcmp(k, "stretch")) {
            applies = kind == K_AUDIO || both;
            ok = 1;
            if (!strcmp(v, "smooth")) c.stretch = 0;
            else if (!strcmp(v, "deep")) c.stretch = 1;
            else if (!strcmp(v, "quick")) c.stretch = 2;
            else if (!strcmp(v, "pieces")) c.stretch = 3;
            else if (!strcmp(v, "none")) c.stretch = 4;
            else ok = parse_num(v, &d) && d >= 0 && d <= 4 && (c.stretch = (int)d, 1);
        }
        else if (!strcmp(k, "formants") || !strcmp(k, "preserveformants") || !strcmp(k, "formant")) {
            applies = kind == K_AUDIO || both;
            if (!strcmp(v, "preserved") || !strcmp(v, "preserve")) { c.formants = 1; ok = 1; }
            else if (!strcmp(v, "shifted") || !strcmp(v, "shift")) { c.formants = 0; ok = 1; }
            else { ok = parse_num(v, &d) && (d == 0 || d == 1); if (ok) c.formants = d != 0; }
        }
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
            if (ok && d != 0) { Fx *f = fx_new(&c); f->type = FXE_TV; for (int k = 0; k < 8; k++) f->p[k] = TV_DEFAULT[k]; }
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
        else if (!strcmp(k, "fxtween")) {
            applies = vis;
            ok = fx_parse_tween(P, ln, &c, v);
        }
        else if (!strcmp(k, "sepia") || !strcmp(k, "lab") || !strcmp(k, "labadjust") ||
                 !strcmp(k, "seccc") || !strcmp(k, "colorcorrectorsecondary") ||
                 !strcmp(k, "cc") || !strcmp(k, "colorcorrector") ||
                 !strcmp(k, "cbalance") || !strcmp(k, "colorbalance") ||
                 !strcmp(k, "vcc") || !strcmp(k, "vbal") || !strcmp(k, "vsat") ||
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
        else if (!strcmp(k, "fxspan")) {
            applies = vis;
            double sv[2];
            int cnt = parse_list(v, sv, 2, 2);
            ok = cnt == 2 && sv[1] > 1e-9;
            if (ok) { c.fx_off = sv[0]; c.fx_dur = sv[1]; c.has_fxspan = 1; }
        }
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
        } else if (!strcmp(k, "trackpitch")) {
            double tr, pv;
            if (n != 3 || !parse_num(t[1], &tr) || tr != floor(tr) || tr < 1 || tr > 512 ||
                !parse_num(t[2], &pv) || fabs(pv) > 36)
                perr(P, ln, "trackpitch needs: trackpitch TRACK SEMITONES (track 1..512, +/-36 semitones)");
            else P->track_pitch[(int)tr - 1] = pv;
        } else if (!strcmp(k, "trackinvert") || !strcmp(k, "trackinvertphase")) {
            double tr, pv;
            if (n != 3 || !parse_num(t[1], &tr) || tr != floor(tr) || tr < 1 || tr > 512 ||
                !parse_num(t[2], &pv) || (pv != 0 && pv != 1))
                perr(P, ln, "trackinvert needs: trackinvert TRACK 0|1 (track 1..512)");
            else P->track_invert[(int)tr - 1] = pv != 0;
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
            if (c->loop && !c->has_sub && m->dur > 0 && need > m->dur + 0.02) {   /* reported once per file, below */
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
    for (int t = 0; t < 512; t++) {
        if (fabs(P->track_pitch[t]) > 1e-6) printf("trackpitch %d %+.3f semitones\n", t + 1, P->track_pitch[t]);
        if (P->track_invert[t]) printf("trackinvert %d\n", t + 1);
    }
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
            if (c->mute) printf(" mute");
            if (c->locked) printf(" locked");
            if (!c->loop) printf(" loop=0");
            if (c->has_sub) printf(" clip=%.3f,%.3f", c->sub_start, c->sub_len);
            if (fabs(c->normalize - 1) > 1e-9) printf(" normalize %g", c->normalize);
            if (c->channels) printf(" channels %s", c->channels == 1 ? "left" : c->channels == 2 ? "right" : c->channels == 3 ? "combine" : "swap");
            if (c->invert_phase) printf(" invertphase");
            if (c->stretch) printf(" stretch %s", c->stretch == 1 ? "deep" : c->stretch == 2 ? "quick" : c->stretch == 3 ? "pieces" : "none");
            if (c->formants) printf(" formants");
            if (c->reduce_interlace) printf(" interlace");
            if (c->undersample > 0) printf(" undersample %g", c->undersample);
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

/* Recursively look for one named file below dir. Used only as the final "/"
 * fallback after the direct root check; symlinked directories are skipped to
 * avoid loops, and virtual filesystems need not be walked. */
static int find_file_deep(const char *dir, const char *name, int need_exec, int depth, char *out, size_t n)
{
    if (depth > 32) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int found = 0;
    struct dirent *de;
    while (!found && (de = readdir(d))) {
        const char *nm = de->d_name;
        if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
        if (!strcmp(dir, "/") && (!strcmp(nm, "proc") || !strcmp(nm, "sys") ||
                                  !strcmp(nm, "dev") || !strcmp(nm, "lost+found"))) continue;
        char path[PATH_MAX];
        int k = snprintf(path, sizeof path, "%s%s%s", dir, !strcmp(dir, "/") ? "" : "/", nm);
        if (k < 0 || (size_t)k >= sizeof path) continue;
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (S_ISLNK(st.st_mode)) {
            struct stat st2;
            if (stat(path, &st2) == 0 && S_ISREG(st2.st_mode) && !strcmp(nm, name) &&
                (need_exec ? access(path, X_OK) == 0 : access(path, R_OK) == 0)) {
                snprintf(out, n, "%s", path);
                found = 1;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (!strcmp(nm, name) && (need_exec ? access(path, X_OK) == 0 : access(path, R_OK) == 0)) {
                snprintf(out, n, "%s", path);
                found = 1;
            }
        } else if (S_ISDIR(st.st_mode)) {
            if (depth < 32 && find_file_deep(path, name, need_exec, depth + 1, out, n)) found = 1;
        }
    }
    closedir(d);
    return found;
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

    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof cwd)) {
        snprintf(cand, sizeof cand, "%s/input/multipitch", cwd);
        if (mp_executable(cand)) {
            snprintf(g_multipitch_bin, sizeof g_multipitch_bin, "%s", cand);
            return 1;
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
    if (mp_executable("/multipitch")) {
        snprintf(g_multipitch_bin, sizeof g_multipitch_bin, "%s", "/multipitch");
        return 1;
    }
    if (find_file_deep("/", "multipitch", 1, 0, cand, sizeof cand)) {
        snprintf(g_multipitch_bin, sizeof g_multipitch_bin, "%s", cand);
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
    double base = c->vol * c->normalize;
    Str x = {0};
    sa(&x, "%.8f", c->vol_v[c->nvolk - 1] * base);
    for (int i = c->nvolk - 2; i >= 0; i--) {
        double a = c->vol_t[i], d = c->vol_t[i + 1] - c->vol_t[i];
        Str y = {0};
        sa(&y, "if(lt(%s,%.8f),%.8f+(%.8f-%.8f)*((%s-%.8f)/%.8f),%s)",
           tv, c->vol_t[i + 1], c->vol_v[i] * base, c->vol_v[i + 1] * base,
           c->vol_v[i] * base, tv, a, d < 1e-9 ? 1e-9 : d, x.s);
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
static double mod_pos(double x, double m) { double r = fmod(x, m); return r < 0 ? r + m : r; }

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

static int ofx_name_normeq(const char *a, const char *b)
{
    for (;;) {
        while (*a && !isalnum((unsigned char)*a)) a++;
        while (*b && !isalnum((unsigned char)*b)) b++;
        if (!*a || !*b) return !*a && !*b;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
}

static const OfxParam *ofx_find(const OfxParam *ps, int n, const char *name)
{
    for (int i = 0; i < n; i++) if (!strcmp(ps[i].name, name)) return &ps[i];
    for (int i = 0; i < n; i++) if (ofx_name_normeq(ps[i].name, name)) return &ps[i];
    for (int i = 0; i < n; i++) if (ci_contains(ps[i].name, name)) return &ps[i];
    return NULL;
}

static double ofx_get(const OfxParam *ps, int n, const char *name, double dflt)
{
    const OfxParam *p = ofx_find(ps, n, name);
    return p && p->nv ? p->v[0] : dflt;
}

/* OFX string values in the .veg host wrapper: u32 byte length, then UTF-16LE. */
static int ofx_string(const OfxParam *p, char *out, size_t n)
{
    if (out && n) out[0] = 0;
    if (!p || !p->raw || p->rawlen < 4) return 0;
    uint32_t bytes = rd32(p->raw);
    if (bytes > p->rawlen - 4) bytes = p->rawlen - 4;
    if (bytes < 2) return 0;
    u16_to_utf8(p->raw + 4, bytes, out, n);
    size_t l = strlen(out);
    while (l && (out[l - 1] == '\n' || out[l - 1] == '\r' || out[l - 1] == ' ')) out[--l] = 0;
    return out[0] != 0;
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

static double fx_bricon_slope(const Fx *f)
{
    double co = f->p[1];
    return co <= 0 ? 1 + co : 1.0 / fmax(1e-4, 1 - co);
}

static int fx_is_point(const Fx *f)
{
    switch (f->type) {
    case FXE_INVERT: case FXE_GRAY: case FXE_HSL: case FXE_SEPIA:
    case FXE_MATRIX: return f->ip[3] == 0;
    case FXE_BRICON: return fabs(fx_bricon_slope(f)) <= 4.0;
    case FXE_LAB: case FXE_COLORCORR: case FXE_GRADIENT:
    case FXE_CURVES: case FXE_LEVELS: case FXE_COLORFIXER:
    case FXE_VBAL: case FXE_VSAT:
        return 1;
    case FXE_SECCC:
        return f->p[22] >= 1.0 - 1e-12 || f->p[13] > 0.5;
    case FXE_THRESHOLD:
        return 0;
    default: return 0;
    }
}

/* A linearly tweened parameter as an ffmpeg expression in local clip time T. */
static void fx_param_expr(char *b, size_t n, const Fx *f, int k, double tofs, double len)
{
    double p0 = f->p[k], p1 = f->tween ? f->p2[k] : p0;
    if (!f->tween || fabs(p1 - p0) < 1e-15) snprintf(b, n, "%.12g", p0);
    else snprintf(b, n, "(%.12g+(%.12g)*min(1,max(0,(T+%.12g)/%.12g)))",
                  p0, p1 - p0, tofs, len > 1e-9 ? len : 1.0);
}

static int fx_param_expr_var(const Fx *f, int k)
{
    return f->tween && fabs(f->p2[k] - f->p[k]) >= 1e-15;
}

static void fx_clamp3(double c[3])
{
    for (int i = 0; i < 3; i++) c[i] = fx_clamp(c[i], 0, 1);
}

static void fx_hsl_to_rgb(double h, double s, double l, double c[3])
{
    double q = l < 0.5 ? l * (1 + s) : l + s - l * s;
    double p = 2 * l - q;
    double t[3] = { h + 1.0 / 3.0, h, h - 1.0 / 3.0 };
    for (int i = 0; i < 3; i++) {
        double x = t[i] - floor(t[i]);
        if (x < 1.0 / 6.0) c[i] = p + (q - p) * 6 * x;
        else if (x < 0.5) c[i] = q;
        else if (x < 2.0 / 3.0) c[i] = p + (q - p) * (2.0 / 3.0 - x) * 6;
        else c[i] = p;
    }
}

static void fx_rgb_to_hsl(const double cin[3], double *h, double *s, double *l)
{
    double c[3] = { fx_clamp(cin[0], 0, 1), fx_clamp(cin[1], 0, 1), fx_clamp(cin[2], 0, 1) };
    double mx = fmax(c[0], fmax(c[1], c[2])), mn = fmin(c[0], fmin(c[1], c[2]));
    *l = (mx + mn) / 2;
    double d = mx - mn;
    if (d <= 1e-7) { *h = *s = 0; return; }
    *s = *l <= 0.5 ? d / (mx + mn) : d / (2 - mx - mn);
    double hh;
    if (mx == c[0]) hh = fmod((c[1] - c[2]) / d, 6.0);
    else if (mx == c[1]) hh = (c[2] - c[0]) / d + 2;
    else hh = (c[0] - c[1]) / d + 4;
    if (hh < 0) hh += 6;
    *h = hh / 6;
}

static double fx_corr_power(double gamma)
{
    return gamma < 1 ? 1 + 1.663 * (1 - fmax(0.01, gamma)) : fmax(0.01, 1 - 0.7262 * (gamma - 1));
}

static double fx_corr_gamma(double y, double power)
{
    if (power == 1) return y;
    double base = y < 0.018 ? 4.5 * fmax(0, y) : 1.099 * pow(y, 0.45) - 0.099;
    double v = pow(base, power);
    return v < 0.081 ? v / 4.5 : pow((v + 0.099) / 1.099, 1.0 / 0.45);
}

static void fx_wheel_weights(double y, double k[3])
{
    double t = fx_clamp(y, 0, 1);
    k[0] = pow(2.0, -(t * 3) * (t * 3));
    k[1] = pow(2.0, -((t - 0.5) * 5) * ((t - 0.5) * 5));
    k[2] = pow(2.0, -((t - 1) * 3) * ((t - 1) * 3));
}

static void fx_levels_gamma(double gamma, double out[4])
{
    double g = fx_clamp(gamma, 0.45, 5);
    if (fabs(g - 1) < 1e-6) { out[0] = 1; out[1] = 2; out[2] = 0; out[3] = 1; return; }
    double reach = 0.0381838 * pow(g, -0.941805);
    double slope = pow(g, 1.88361);
    double p = 1.0 / g;
    if (g > 1) {
        double tp = pow(reach, p);
        out[0] = slope; out[1] = reach; out[2] = (slope * reach - tp) / (tp - 1); out[3] = p;
    } else {
        double st = pow(slope * reach, g);
        out[0] = slope; out[1] = reach; out[2] = (reach - st) / (st - 1); out[3] = p;
    }
}

static double fx_levels_curve(double t, const double gp[4])
{
    if (t < gp[1]) return gp[0] * t;
    return gp[3] < 1 ? (1 + gp[2]) * pow(t, gp[3]) - gp[2] : pow((t + gp[2]) / (1 + gp[2]), gp[3]);
}

static double fx_tone_curve(int type, double i)
{
    return type == 0 ? i * (2 - i) : type == 1 ? 4 * i * (1 - i) : type == 2 ? 1 - i * i : 1;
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

/* Gradient Map's spline: VEGAS/BananaV's piecewise cubic through the stops,
 * with handles 0.8 of the way from a straight line to a smooth curve. */
static void fx_grad_handle(const double *t, const double *v, int nch, int ia, int ib, int ic,
                           double *ht, double *hv)
{
    double d1 = 0, d2 = 0;
    for (int c = 0; c < nch; c++) {
        double x = v[ib * nch + c] - v[ia * nch + c]; d1 += x * x;
        double y = v[ic * nch + c] - v[ib * nch + c]; d2 += y * y;
    }
    d1 = sqrt(d1); d2 = sqrt(d2);
    if (d1 < 1e-12 && d2 < 1e-12) {
        *ht = t[ib];
        for (int c = 0; c < nch; c++) hv[c] = v[ib * nch + c];
        return;
    }
    double f, g;
    if (d2 <= d1) { f = (d2 / d1) * 0.5 + 1.0; g = 0.5; }
    else { f = 1.5; g = (d1 / d2) * 0.5; }
    double p = (t[ib] - t[ia]) * f + t[ia];
    double q = (t[ic] - t[ib]) * g + t[ib];
    *ht = (p + q) * 0.5;
    for (int c = 0; c < nch; c++) {
        double x = v[ia * nch + c], y = v[ib * nch + c], z = v[ic * nch + c];
        p = (y - x) * f + x;
        q = (z - y) * g + y;
        hv[c] = (p + q) * 0.5;
    }
}

static void fx_grad_bezier(const double *t, const double *v, int n, int nch, int i, double x, double *out)
{
    if (n <= 1 || i <= 0 || i >= n) {
        int k = i <= 0 ? 0 : n - 1;
        for (int c = 0; c < nch; c++) out[c] = v[k * nch + c];
        return;
    }
    int i0 = i - 2; if (i0 < 0) i0 = 0;
    int i1 = i - 1, i2 = i;
    int i3 = i + 1; if (i3 >= n) i3 = n - 1;
    double h1t, h1[4], h2t, h2[4];
    fx_grad_handle(t, v, nch, i0, i1, i2, &h1t, h1);
    fx_grad_handle(t, v, nch, i3, i2, i1, &h2t, h2);
    double span = t[i2] - t[i1];
    double s = span > 1e-9 ? fx_clamp((x - t[i1]) / span, 0, 1) : 0;
    double r = 1 - s;
    for (int c = 0; c < nch; c++) {
        double a0 = v[i1 * nch + c], a1 = v[i2 * nch + c];
        double l1 = a0 + (a1 - a0) / 3.0, l2 = a1 + (a0 - a1) / 3.0;
        double c1 = l1 + (h1[c] - l1) * 0.8;
        double c2 = l2 + (h2[c] - l2) * 0.8;
        out[c] = r * r * r * a0 + 3 * r * r * s * c1 + 3 * r * s * s * c2 + s * s * s * a1;
    }
}

/* one point effect on one RGB triple, exactly the shader's maths (clamped like saturate()) */
static void fx_point(const Fx *f, double c[3])
{
    double *p = (double *)f->p;
    switch (f->type) {
    case FXE_INVERT: {
        double a = fx_clamp(p[0], 0, 1);
        for (int i = 0; i < 3; i++) c[i] = fx_clamp(c[i] + (1 - 2 * c[i]) * a, 0, 1);
        break;
    }
    case FXE_GRAY: {
        double a = fx_clamp(p[0], 0, 1), g = (c[0] + c[1] + c[2]) / 3.0;
        for (int i = 0; i < 3; i++) c[i] = c[i] + (g - c[i]) * a;
        break;
    }
    case FXE_HSL: {
        double h, s, l;
        fx_rgb_to_hsl(c, &h, &s, &l);
        double hh = h + p[0]; hh -= floor(hh);
        fx_hsl_to_rgb(hh, s * p[1], fx_clamp(l * p[2], 0, 1), c);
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
        double center = p[2];
        double k = fx_bricon_slope(f);
        double b = center + (p[0] - center) * k;
        for (int i = 0; i < 3; i++) c[i] = c[i] * k + b;
        break;
    }
    case FXE_MATRIX: {
        double in[4] = { c[0], c[1], c[2], 1 };
        for (int i = 0; i < 3; i++)
            c[i] = f->mtx[i * 4] * in[0] + f->mtx[i * 4 + 1] * in[1] + f->mtx[i * 4 + 2] * in[2] + f->mtx[i * 4 + 3] * in[3];
        break;
    }
    case FXE_COLORCORR: {
        if (f->ip[0]) {
            double y = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
            double u = 0.492111 * (c[2] - y), v = 0.877283 * (c[0] - y);
            double k[3];
            fx_wheel_weights(y, k);
            double U = (u + k[0] * p[0] + k[1] * p[2] + k[2] * p[4]) * p[6];
            double V = (v + k[0] * p[1] + k[1] * p[3] + k[2] * p[5]) * p[6];
            double Y = p[8] * fx_corr_gamma(y, p[7]) + p[9];
            double b = Y + U / 0.492111;
            double r = Y + V / 0.877283;
            double g = (Y - 0.299 * r - 0.114 * b) / 0.587;
            c[0] = r; c[1] = g; c[2] = b;
        } else {
            double in[4] = { c[0], c[1], c[2], 1 };
            for (int i = 0; i < 3; i++)
                c[i] = f->mtx[i * 4] * in[0] + f->mtx[i * 4 + 1] * in[1] + f->mtx[i * 4 + 2] * in[2] + f->mtx[i * 4 + 3] * in[3];
        }
        break;
    }
    case FXE_LAB: {
        double lin[3];
        for (int i = 0; i < 3; i++) {
            double v = fx_clamp(c[i], 0, 1);
            lin[i] = v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
        }
        double X = lin[0] * 0.4124564 + lin[1] * 0.3575761 + lin[2] * 0.1804375;
        double Y = lin[0] * 0.2126729 + lin[1] * 0.7151522 + lin[2] * 0.0721750;
        double Z = lin[0] * 0.0193339 + lin[1] * 0.1191920 + lin[2] * 0.9503041;
        double xf = X / 0.95047, yf = Y, zf = Z / 1.08883;
        xf = xf > 216.0 / 24389.0 ? cbrt(xf) : ((24389.0 / 27.0) * xf + 16.0) / 116.0;
        yf = yf > 216.0 / 24389.0 ? cbrt(yf) : ((24389.0 / 27.0) * yf + 16.0) / 116.0;
        zf = zf > 216.0 / 24389.0 ? cbrt(zf) : ((24389.0 / 27.0) * zf + 16.0) / 116.0;
        double L = 116 * yf - 16, A = 500 * (xf - yf), B = 200 * (yf - zf);
        L = (f->ip[0] ? 100 - L : L) * p[0];
        double dk = 1 - fx_clamp(p[4], 0, 1);
        A = (A + p[1] * 100.0) * dk;
        B = (B + p[2] * 100.0) * dk;
        double fy = (L + 16) / 116;
        double fx = fy + A / 500, fz = fy - B / 200;
        double xr = fx > 6.0 / 29.0 ? fx * fx * fx : ((116 * fx - 16) * 27.0) / 24389.0;
        double yr = fy > 6.0 / 29.0 ? fy * fy * fy : ((116 * fy - 16) * 27.0) / 24389.0;
        double zr = fz > 6.0 / 29.0 ? fz * fz * fz : ((116 * fz - 16) * 27.0) / 24389.0;
        X = xr * 0.95047; Y = yr; Z = zr * 1.08883;
        lin[0] = 3.2404542 * X - 1.5371385 * Y - 0.4985314 * Z;
        lin[1] = -0.9692660 * X + 1.8760108 * Y + 0.0415560 * Z;
        lin[2] = 0.0556434 * X - 0.2040259 * Y + 1.0572252 * Z;
        for (int i = 0; i < 3; i++)
            c[i] = lin[i] <= 0.0031308 ? 12.92 * lin[i] : 1.055 * pow(lin[i], 1.0 / 2.4) - 0.055;
        break;
    }
    case FXE_COLORFIXER: {
        /* NewBlue Color Fixer Pro: color correction, saturation, brightness, film gamma,
         * and Min Black / Max White output range. */
        double corr = fx_clamp(p[0], 0, 1);
        double sat = fx_clamp(p[1], -1, 1);
        double bright = fx_clamp(p[2], -1, 1);
        double gam = fx_clamp(p[3], 0, 1);
        double minb = fx_clamp(p[4], 0, 1);
        double maxw = fx_clamp(p[5], 0, 1);
        double sr = fx_clamp(p[6], 0, 1), sg = fx_clamp(p[7], 0, 1), sb = fx_clamp(p[8], 0, 1);
        if (corr > 1e-9) {
            double sy = 0.299 * sr + 0.587 * sg + 0.114 * sb;
            double gr = sr > 1e-4 && sy > 1e-4 ? sy / sr : 1.0;
            double gg = sg > 1e-4 && sy > 1e-4 ? sy / sg : 1.0;
            double gb = sb > 1e-4 && sy > 1e-4 ? sy / sb : 1.0;
            c[0] *= 1 + corr * (gr - 1);
            c[1] *= 1 + corr * (gg - 1);
            c[2] *= 1 + corr * (gb - 1);
        }
        double y = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
        for (int i = 0; i < 3; i++) c[i] = y + (c[i] - y) * (1 + sat);
        if (fabs(bright) > 1e-9) for (int i = 0; i < 3; i++) c[i] += bright * 0.5;
        if (gam > 1e-9) {
            for (int i = 0; i < 3; i++) {
                double v = fx_clamp(c[i], 0, 1);
                double sm = v * v * (3 - 2 * v);
                c[i] = v + gam * (sm - v);
            }
        }
        if (maxw < minb + 1e-6) maxw = minb + 1e-6;
        for (int i = 0; i < 3; i++) c[i] = fx_clamp(minb + c[i] * (maxw - minb), 0, 1);
        break;
    }
    case FXE_GRADIENT: {
        double in[3] = { c[0], c[1], c[2] };
        double l = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
        double g[3] = { l, l, l }, ga = 1;
        int n = f->nstops;
        if (n == 1) {
            for (int i = 0; i < 3; i++) g[i] = f->stop_rgb[0][i];
            ga = f->stop_a[0];
        } else if (n >= 2) {
            double at[9], av[9], cv[27];
            for (int k = 0; k < n; k++) {
                at[k] = f->stop_pos[k];
                av[k] = f->stop_a[k];
                for (int ch = 0; ch < 3; ch++) cv[k * 3 + ch] = f->stop_rgb[k][ch] * f->stop_a[k];
            }
            int i = 0;
            while (i < n && at[i] <= l) i++;
            double alpha, col[3];
            fx_grad_bezier(at, av, n, 1, i, l, &alpha);
            fx_grad_bezier(at, cv, n, 3, i, l, col);
            ga = fx_clamp(alpha, 0, 1);
            for (int ch = 0; ch < 3; ch++) g[ch] = fx_clamp(col[ch], 0, ga);
        }
        double amount = p[0];
        if (f->ip[0]) {
            for (int i = 0; i < 3; i++) c[i] = fx_clamp(in[i] + g[i] * amount, 0, 1);
        } else {
            double k = ga * amount;
            for (int i = 0; i < 3; i++) c[i] = fx_clamp(in[i] * (1 - k) + g[i] * k, 0, 1);
        }
        break;
    }
    case FXE_LEVELS: {
        double lo = p[0], hi = p[1], out0 = p[2], out1 = p[3], gam = p[4];
        double span = hi - lo;
        if (fabs(span) < 1.0 / 255.0) span = 1.0 / 255.0;
        double gp[4];
        fx_levels_gamma(gam, gp);
        int ch = f->ip[0];
        for (int i = 0; i < 3; i++) {
            if (ch && ch != i + 1) continue;
            double t = fx_clamp((c[i] - lo) / span, 0, 1);
            double v = fx_clamp(out0 + (out1 - out0) * fx_levels_curve(t, gp), 0, 1);
            c[i] = v;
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
        double u = 0.492111 * (c[2] - y), v = 0.877283 * (c[0] - y);
        double e = 1;
        if (p[0]) {
            double yy = fx_clamp(y, 0, 1);
            double d = fmax(p[1] - yy, yy - p[2]);
            double rr = d <= 0 ? 1 : p[3] <= 0 ? 0 : fmax(0, 1 - d / p[3]);
            e *= rr * rr * (3 - 2 * rr);
        }
        double chroma = hypot(u, v);
        if (p[4]) {
            double yy = fmin(chroma, 162.0 / 255.0);
            double d = fmax(p[5] - yy, yy - p[6]);
            double rr = d <= 0 ? 1 : p[7] <= 0 ? 0 : fmax(0, 1 - d / p[7]);
            e *= rr * rr * (3 - 2 * rr);
        }
        if (p[8]) {
            double h = chroma < 1e-6 ? 0 : atan2(v, u) * 180.0 / M_PI;
            double x = h - p[9] + 180.0;
            x -= 360.0 * floor(x / 360.0);
            double d = fabs(x - 180.0);
            double rr = d <= p[10] ? 1.0 : p[11] <= 0 ? 0.0 : fmax(0.0, 1.0 - (d - p[10]) / p[11]);
            e *= rr;
        }
        double m = e * e;
        if (p[12] > 0.5) m = 1 - m;
        if (p[13] > 0.5) { c[0] = c[1] = c[2] = m; break; }
        double cr = p[14], sn = p[15];
        double u1 = (u * cr - v * sn + p[16]) * p[18];
        double v1 = (u * sn + v * cr + p[17]) * p[18];
        double y1 = p[20] * fx_corr_gamma(y, p[19]) + p[21];
        double Y = y + m * (y1 - y);
        double U = u + m * (u1 - u);
        double V = v + m * (v1 - v);
        double b = Y + U / 0.492111;
        double r = Y + V / 0.877283;
        double g = (Y - 0.299 * r - 0.114 * b) / 0.587;
        c[0] = r; c[1] = g; c[2] = b;
        break;
    }
    case FXE_VBAL: {
        double i = fx_clamp((c[0] + c[1] + c[2]) / 3.0, 0, 1);
        double k = fx_tone_curve((int)p[3], i);
        for (int j = 0; j < 3; j++) c[j] += p[j] * k;
        break;
    }
    case FXE_VSAT: {
        double y = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
        double d[3] = { c[0] - y, c[1] - y, c[2] - y };
        double at = hypot(d[0], hypot(d[1], d[2])) / 0.927204;
        double t = fx_clamp(1 - fabs(at - p[1]) / p[2], 0, 1);
        double k = t * t * (3 - 2 * t);
        double g = 1 + p[0] * k + (at < p[1] ? p[3] : p[4]) * (1 - k);
        for (int j = 0; j < 3; j++) c[j] = y + g * d[j];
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

/* Write a simple thermal-camera palette fallback for VEGAS's Thermal.cube when the
 * original .cube file is not on this machine. */
static int write_thermal_cube(const char *path)
{
    if (access(path, R_OK) == 0) return 1;
    FILE *fp = fopen(path, "w");
    if (!fp) return 0;
    enum { N = 33 };
    static const double pos[6] = { 0.0, 0.18, 0.36, 0.52, 0.72, 1.0 };
    static const double col[6][3] = {
        { 0.00, 0.00, 0.04 }, { 0.06, 0.00, 0.35 }, { 0.48, 0.00, 0.40 },
        { 0.96, 0.04, 0.06 }, { 1.00, 0.64, 0.00 }, { 1.00, 1.00, 0.88 }
    };
    fprintf(fp, "LUT_3D_SIZE %d\n", N);
    for (int b = 0; b < N; b++)
        for (int g = 0; g < N; g++)
            for (int r = 0; r < N; r++) {
                double y = (0.299 * r + 0.587 * g + 0.114 * b) / (N - 1);
                int k = 0;
                while (k < 4 && y > pos[k + 1]) k++;
                double u = (y - pos[k]) / (pos[k + 1] - pos[k]);
                if (u < 0) u = 0;
                if (u > 1) u = 1;
                fprintf(fp, "%.6f %.6f %.6f\n",
                        col[k][0] + (col[k + 1][0] - col[k][0]) * u,
                        col[k][1] + (col[k + 1][1] - col[k][1]) * u,
                        col[k][2] + (col[k + 1][2] - col[k][2]) * u);
            }
    fclose(fp);
    return 1;
}

static const char *path_base_name(const char *p)
{
    const char *a = strrchr(p, '/'), *b = strrchr(p, '\\');
    return b > a ? b + 1 : a ? a + 1 : p;
}

static int lut_try_path(const char *cand, char *out, size_t n)
{
    if (cand && cand[0] && access(cand, R_OK) == 0) {
        snprintf(out, n, "%s", cand);
        return 1;
    }
    return 0;
}

/* Find a LUT Filter's .cube file on this machine. Imported VEGAS projects usually
 * name a Windows path; try the project, media folders, Downloads, and finally a
 * built-in thermal palette for missing Thermal.cube files. */
static int lut_resolve_file(Project *P, const char *name, const char *workdir, char *out, size_t n)
{
    char clean[2048];
    snprintf(clean, sizeof clean, "%s", name ? name : "");
    for (char *p = clean; *p; p++) if (*p == '\\') *p = '/';
    if (lut_try_path(name, out, n) || lut_try_path(clean, out, n)) return 1;
    const char *base = path_base_name(name ? name : "");
    if (!base[0]) return 0;
    char cand[2400];
    char dirs[64][2048]; int nd = 0;
    if (P->dir[0]) snprintf(dirs[nd++], 2048, "%s", P->dir);
    for (int i = 0; i < P->nm && nd < 60; i++) {
        char d[2048];
        snprintf(d, sizeof d, "%s", P->m[i].path);
        char *sl = strrchr(d, '/');
        char *bs = strrchr(d, '\\');
        if (bs > sl) sl = bs;
        if (sl) { *sl = 0; if (d[0]) snprintf(dirs[nd++], 2048, "%s", d); }
    }
    const char *home = getenv("HOME");
    if (home && nd < 64) snprintf(dirs[nd++], 2048, "%s/Downloads", home);
    for (int i = 0; i < nd; i++) {
        snprintf(cand, sizeof cand, "%s/%s", dirs[i], base);
        if (lut_try_path(cand, out, n)) return 1;
    }

    /* Same fallback locations as the multipitch search, but only looking for a
     * readable file (never downloading one). */
    const char *lut_env = getenv("TVED_LUT");
    if (lut_env && *lut_env) {
        if (lut_try_path(lut_env, out, n)) return 1;
        snprintf(cand, sizeof cand, "%s/%s", lut_env, base);
        if (lut_try_path(cand, out, n)) return 1;
    }
    const char *path_env = getenv("PATH");
    if (path_env) {
        for (const char *q = path_env;;) {
            const char *e = strchr(q, ':');
            size_t len = e ? (size_t)(e - q) : strlen(q);
            char d[PATH_MAX];
            if (len == 0) snprintf(d, sizeof d, ".");
            else snprintf(d, sizeof d, "%.*s", (int)len, q);
            snprintf(cand, sizeof cand, "%s/%s", d, base);
            if (lut_try_path(cand, out, n)) return 1;
            if (!e) break;
            q = e + 1;
        }
    }
    char exe[PATH_MAX];
    ssize_t en = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (en > 0) {
        exe[en] = 0;
        char *sl = strrchr(exe, '/');
        if (sl) {
            *sl = 0;
            snprintf(cand, sizeof cand, "%s/%s", exe, base);
            if (lut_try_path(cand, out, n)) return 1;
        }
    }
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof cwd)) {
        snprintf(cand, sizeof cand, "%s/input/%s", cwd, base);
        if (lut_try_path(cand, out, n)) return 1;
    }
    char cache[PATH_MAX];
    if (mp_cache_dir(cache, sizeof cache)) {
        snprintf(cand, sizeof cand, "%s/%s", cache, base);
        if (lut_try_path(cand, out, n)) return 1;
    }
    if (home) {
        static const char *rels[] = {
            "IronVideo/editor", "IronVideo", "tved", ".local/bin", "", NULL
        };
        for (int i = 0; rels[i]; i++) {
            if (rels[i][0]) snprintf(cand, sizeof cand, "%s/%s/%s", home, rels[i], base);
            else snprintf(cand, sizeof cand, "%s/%s", home, base);
            if (lut_try_path(cand, out, n)) return 1;
        }
    }
    static const char *fixed_dirs[] = { ".", "/usr/local/bin", "/usr/bin", "/opt", NULL };
    for (int i = 0; fixed_dirs[i]; i++) {
        snprintf(cand, sizeof cand, "%s/%s", fixed_dirs[i], base);
        if (lut_try_path(cand, out, n)) return 1;
    }
    snprintf(cand, sizeof cand, "%s/%s", workdir, base);
    if (lut_try_path(cand, out, n)) return 1;
    snprintf(cand, sizeof cand, "/%s", base);
    if (lut_try_path(cand, out, n)) return 1;
    if (find_file_deep("/", base, 0, 0, out, n)) return 1;
    if (ci_contains(base, "thermal")) {
        snprintf(out, n, "%s/lut_thermal_fallback.cube", workdir);
        static int warned = 0;
        if (!warned) { warned = 1; fprintf(stderr, "tved: warning: LUT file '%s' not found; using the built-in Thermal palette\n", name); }
        return write_thermal_cube(out);
    }
    fprintf(stderr, "tved: warning: LUT file not found: %s\n", name);
    return 0;
}

static void fx_label(char *b, size_t n, int lbl, int idx, const char *suf)
{
    snprintf(b, n, "fx%d_%d%s", lbl, idx, suf);
}

/* SandBox/VEGAS Deform map (measured): output pixel -> source pixel, both
 * counted in whole pixels with the first pixel's middle at 0. */
static int fx_deform_back(const double *p, int w, int h, double x, double y, double *sx, double *sy)
{
    double hw = w / 2.0, hh = h / 2.0;
    x -= p[12]; y -= p[13];
    double t = x * p[3];
    x -= y * p[2];
    y -= t;
    double across = y * ((p[5] - p[4]) / h) + p[4];
    if (across <= 1e-6) return 0;
    x = ((x - hw) * hw) / across + hw;
    double up = x * ((p[7] - p[6]) / w) + p[6];
    if (up <= 1e-6) return 0;
    y = ((y - hh) * hh) / up + hh;
    double v = ((y - hh) * (y - hh)) / (hh * hh);
    double l = v * p[10] - p[10];
    double r = v * p[11] - p[11] + w;
    if (r - l <= 1e-6) return 0;
    x = ((x - l) / (r - l)) * w;
    double u = ((x - hw) * (x - hw)) / (hw * hw);
    double tt = u * p[8] - p[8];
    double bb = u * p[9] - p[9] + h;
    if (bb - tt <= 1e-6) return 0;
    *sx = x;
    *sy = ((y - tt) / (bb - tt)) * h;
    return 1;
}

/* Precompute source-coordinate maps for the table-based warps (Deform and Radial Pixelate).
 * Values are 16-bit PGM pixels, as ffmpeg's remap wants; pixels whose source does not exist
 * (Deform) are marked with 65535 and filled black. Pinch/Punch, Spherize, Swirl, Wave and
 * Ripple use the exact geq forms below instead, so they keep subpixel sampling. */
static int fx_warp_maps(const char *dir, int w, int h, const Fx *f, char *xp, char *yp, char *ap, size_t n)
{
    uint64_t hash = fx_hash(f, 1);
    snprintf(xp, n, "%s/warp3_%dx%d_%016llx_x.pgm", dir, w, h, (unsigned long long)hash);
    snprintf(yp, n, "%s/warp3_%dx%d_%016llx_y.pgm", dir, w, h, (unsigned long long)hash);
    ap[0] = 0;
    if (f->type == FXE_DEFORM) snprintf(ap, n, "%s/warp3_%dx%d_%016llx_a.pgm", dir, w, h, (unsigned long long)hash);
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
    double dp[14] = {0};
    if (f->type == FXE_DEFORM) {
        double a = f->p[0], hw = w / 2.0, hh = h / 2.0;
        double shH = f->p[4], shV = f->p[5], sT = f->p[6], sB = f->p[7];
        double sL = f->p[8], sR = f->p[9], cT = f->p[10], cB = f->p[11];
        double cL = f->p[12], cR = f->p[13];
        dp[0] = a;
        dp[1] = shH == 0 && shV == 0 && cT == 0 && cB == 0 && cL == 0 && cR == 0 && sT == sB && sL == sR ? 1 : 0;
        dp[2] = h > 1 ? (w * shH * a) / (h - 1) : 0;
        dp[3] = w > 1 ? (h * shV * a) / (w - 1) : 0;
        dp[4] = (1 - a * sT) * hw; dp[5] = (1 - a * sB) * hw;
        dp[6] = (1 - a * sL) * hh; dp[7] = (1 - a * sR) * hh;
        dp[8] = a * cT * hh; dp[9] = a * cB * hh;
        dp[10] = -a * cL * hw; dp[11] = -a * cR * hw;
        if (f->p[1] != 0) {
            double my = (h - dp[9] + dp[8]) * 0.5 - dp[8];
            double b = ((my - hh) * (my - hh)) / (hh * hh);
            double l = b * dp[10] - dp[10];
            double mx = (b * dp[11] - dp[11] + w - l) * 0.5 + l;
            my = ((mx * ((dp[7] - dp[6]) / w) + dp[6]) * (my - hh)) / hh + hh;
            mx = ((my * ((dp[5] - dp[4]) / h) + dp[4]) * (mx - hw)) / hw + hw;
            mx += my * dp[2];
            my += mx * dp[3];
            dp[12] = hw - mx; dp[13] = hh - my;
        }
    }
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
                double sx = 0, sy = 0;
                if (!fx_deform_back(dp, w, h, (double)x, (double)y, &sx, &sy)) valid = 0;
                else { su = (sx + 0.5) / w; sv = (sy + 0.5) / h; }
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
/* Cookie Cutter's signed distance (SandBox/VEGAS measured shapes) and its
 * two anti-aliased coverages: the whole shape and its inner core after Border. */
static double cookie_box(double x, double y, double a, double b)
{
    double px = fabs(x) - a, py = fabs(y) - b;
    return -(hypot(fmax(px, 0), fmax(py, 0)) + fmin(fmax(px, py), 0));
}

static double cookie_inside(int shape, int turns, double x0, double y0,
                            double size, double w, double h)
{
    double x = x0, y = y0;
    if (turns == 1) { x = -y0; y = x0; }
    else if (turns == 2) { x = -x0; y = -y0; }
    else if (turns == 3) { x = y0; y = -x0; }
    double r = size * hypot(w, h);
    double sq = r * sqrt(M_PI) / 2.0;
    if (shape == 0) return r - hypot(x, y);
    if (shape == 1 || shape == 2) {
        double a = shape == 1 ? (size * w * w) / h : size * w;
        double b = shape == 1 ? size * w : (size * w * w) / h;
        if (a < 1e-9) a = 1e-9;
        if (b < 1e-9) b = 1e-9;
        return (1 - hypot(x / a, y / b)) * fmin(a, b);
    }
    if (shape == 3) return cookie_box(x, y, size * w, size * h);
    if (shape == 4) return (sq * sqrt(2.0) - fabs(x) - fabs(y)) / sqrt(2.0);
    if (shape == 5) return cookie_box(x, y, sq, sq);
    /* Triangle (shape 6) and arrowhead (shape 7) as polygons. */
    static const double tri[3][2] = {{0, 2}, {-1.7320508075688772, -1}, {1.7320508075688772, -1}};
    static const double arrow[4][2] = {{0, 2}, {-1.7320508075688772, -1}, {0, -0.25}, {1.7320508075688772, -1}};
    int n = shape == 7 ? 4 : 3;
    const double (*cv)[2] = shape == 7 ? arrow : tri;
    double vx[4], vy[4];
    for (int i = 0; i < n; i++) { vx[i] = cv[i][0] * r; vy[i] = cv[i][1] * r; }
    double d = 1e300;
    int inside = 0;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        double ex = vx[j] - vx[i], ey = vy[j] - vy[i];
        double wx = x - vx[i], wy = y - vy[i];
        double den = ex * ex + ey * ey;
        if (den < 1e-12) den = 1e-12;
        double t = fx_clamp((wx * ex + wy * ey) / den, 0, 1);
        double qx = wx - ex * t, qy = wy - ey * t;
        double dd = qx * qx + qy * qy;
        if (dd < d) d = dd;
        int s0 = y >= vy[i], s1 = y < vy[j], s2 = ex * wy > ey * wx;
        if ((s0 && s1 && s2) || (!s0 && !s1 && !s2)) inside = !inside;
    }
    d = sqrt(d);
    return inside ? d : -d;
}

/* Cookie Cutter masks (8-bit PGM): core (inside border), whole shape, and border ring. */
static int fx_cookie_masks(const char *dir, int w, int h, const Fx *e, char *ip, char *op, char *rp, size_t n)
{
    uint64_t hash = fx_hash(e, 1);
    snprintf(ip, n, "%s/cookie2_%dx%d_%016llx_i.pgm", dir, w, h, (unsigned long long)hash);
    snprintf(op, n, "%s/cookie2_%dx%d_%016llx_o.pgm", dir, w, h, (unsigned long long)hash);
    snprintf(rp, n, "%s/cookie2_%dx%d_%016llx_r.pgm", dir, w, h, (unsigned long long)hash);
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
    int kind = e->ip[0];
    int shape = kind, turns = 0;
    if (kind >= 10) { shape = 7; turns = kind - 10; }
    else if (kind >= 6) { shape = 6; turns = kind - 6; }
    int rx = (int)lround(e->p[3]), ry = (int)lround(e->p[4]);
    if (rx < 1) rx = 1;
    if (rx > 20) rx = 20;
    if (ry < 1) ry = 1;
    if (ry > 20) ry = 20;
    double cw = (double)w / rx, ch = (double)h / ry;
    double size = fmax(0, e->p[0]), feather = fmax(0, e->p[1]), border = fmax(0, e->p[2]);
    double cx = e->p[5], cy = 1.0 - e->p[6];   /* OFX center is bottom-up */
    double soft = fmax(feather * cw / 3.0, 1.0) / 2.0;
    int cut = e->ip[1] != 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double u = fmod(((x + 0.5) / w) * rx, 1.0);
            double v = fmod(((y + 0.5) / h) * ry, 1.0);
            if (u < 0) u += 1;
            if (v < 0) v += 1;
            double d = cookie_inside(shape, turns, (u - cx) * cw, (cy - v) * ch, size, cw, ch);
            double sh = fx_smoothstep(-soft, soft, d);
            double core = fx_smoothstep(-soft, soft, d - border * cw / 2.0);
            double ring = sh - core;
            if (ring < 0) ring = 0;
            /* SandBox's Cookie Cutter output: original*coverage + borderColor*ring, opacity
             * coverage+ring.  Store the opacity and the border's share of the straight color. */
            double cov = cut ? 1.0 - sh : core;
            double alpha = fx_clamp(cov + ring, 0, 1);
            double weight = alpha > 1e-6 ? fx_clamp(ring / alpha, 0, 1) : 0;
            fputc((int)lround(alpha * 255), fi);
            fputc((int)lround(weight * 255), fo);
            fputc((int)lround(fx_clamp(ring, 0, 1) * 255), fr);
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

/* VEGAS's measured geometry for Swirl, Pinch/Punch and Spherize (the
 * 0.2.6 warp pass in SandBox, itself measured on VEGAS renders), plus the
 * Wave displacement.  geq keeps the subpixel sampling of the original. */
static void fx_geq_pinch(Str *f, const Fx *e, int w, int h, double tofs, double ptofs, double plen)
{
    (void)tofs;
    if (!e->tween) {
        double a = fx_clamp(e->p[0], -1, 1);
        double sx = fx_clamp(e->p[3], 0, 1), sy = fx_clamp(e->p[4], 0, 1);
        double cix = trunc(e->p[1] * w), ciy = trunc(e->p[2] * h);
        double rx = (sx + 1e-4) * w / 2, ry = (sy + 1e-4) * h / 2;
        Str r = {0};
        sa(&r, "hypot((X-%.9g)/%.9g,(Y-%.9g)/%.9g)", cix, rx, ciy, ry);
        sa(f, ",format=yuva444p16le,geq='if(lt(%s,1),"
              "p(%.9g+(X-%.9g)*(1-(cos(PI*%s)+1)*%.9g*0.4),"
              "%.9g+(Y-%.9g)*(1-(cos(PI*%s)+1)*%.9g*0.4)),"
              "p(X,Y))':a='alpha(X,Y)',format=yuva420p",
           r.s, cix, cix, r.s, a, ciy, ciy, r.s, a);
        sfree(&r);
        return;
    }
    double a0 = fx_clamp(e->p[0], -1, 1);
    double a1 = fx_clamp(e->tween ? e->p2[0] : e->p[0], -1, 1);
    if (fabs(a0) <= 0.0001 && fabs(a1) <= 0.0001) return;
    char ps[5][220];
    for (int k = 0; k < 5; k++) fx_param_expr(ps[k], sizeof ps[k], e, k, ptofs, plen);
    char a[320], cix[480], ciy[480], rx[480], ry[480];
    snprintf(a, sizeof a, "clip(%s,-1,1)", ps[0]);
    if (!fx_param_expr_var(e, 1))
        snprintf(cix, sizeof cix, "%.9g", trunc(e->p[1] * w));
    else snprintf(cix, sizeof cix, "trunc((%s)*%d)", ps[1], w);
    if (!fx_param_expr_var(e, 2))
        snprintf(ciy, sizeof ciy, "%.9g", trunc(e->p[2] * h));
    else snprintf(ciy, sizeof ciy, "trunc((%s)*%d)", ps[2], h);
    if (!fx_param_expr_var(e, 3))
        snprintf(rx, sizeof rx, "%.9g", (fx_clamp(e->p[3], 0, 1) + 1e-4) * w / 2);
    else snprintf(rx, sizeof rx, "((clip(%s,0,1)+1e-4)*%d/2)", ps[3], w);
    if (!fx_param_expr_var(e, 4))
        snprintf(ry, sizeof ry, "%.9g", (fx_clamp(e->p[4], 0, 1) + 1e-4) * h / 2);
    else snprintf(ry, sizeof ry, "((clip(%s,0,1)+1e-4)*%d/2)", ps[4], h);
    Str r = {0};
    sa(&r, "hypot((X-(%s))/%s,(Y-(%s))/%s)", cix, rx, ciy, ry);
    sa(f, ",format=yuva444p16le,geq='if(lt(%s,1),"
          "p((%s)+(X-(%s))*(1-(cos(PI*%s)+1)*(%s)*0.4),"
          "(%s)+(Y-(%s))*(1-(cos(PI*%s)+1)*(%s)*0.4)),"
          "p(X,Y))':a='alpha(X,Y)',format=yuva420p",
       r.s, cix, cix, r.s, a, ciy, ciy, r.s, a);
    sfree(&r);
}

static void fx_geq_spherize(Str *f, const Fx *e, int w, int h, double tofs, double ptofs, double plen)
{
    (void)tofs;
    if (!e->tween) {
        double a = fx_clamp(e->p[0], -1, 1);
        double sx = fx_clamp(e->p[3], 0, 1), sy = fx_clamp(e->p[4], 0, 1);
        double cix = trunc(e->p[1] * w), ciy = trunc(e->p[2] * h);
        double rx = (sx + 1e-4) * w / 2, ry = (sy + 1e-4) * h / 2;
        Str r = {0};
        sa(&r, "hypot((X-%.9g)/%.9g,(Y-%.9g)/%.9g)", cix, rx, ciy, ry);
        sa(f, ",format=yuva444p16le,geq='if(lt(%s,1),"
              "p(%.9g+(X-%.9g)*(1-cos(%s*PI*0.5)*%.9g*0.8),"
              "%.9g+(Y-%.9g)*(1-cos(%s*PI*0.5)*%.9g*0.8)),"
              "p(X,Y))':a='alpha(X,Y)',format=yuva420p",
           r.s, cix, cix, r.s, a, ciy, ciy, r.s, a);
        sfree(&r);
        return;
    }
    double a0 = fx_clamp(e->p[0], -1, 1);
    double a1 = fx_clamp(e->tween ? e->p2[0] : e->p[0], -1, 1);
    if (fabs(a0) <= 0.0001 && fabs(a1) <= 0.0001) return;
    char ps[5][220];
    for (int k = 0; k < 5; k++) fx_param_expr(ps[k], sizeof ps[k], e, k, ptofs, plen);
    char a[320], cix[480], ciy[480], rx[480], ry[480];
    snprintf(a, sizeof a, "clip(%s,-1,1)", ps[0]);
    if (!fx_param_expr_var(e, 1))
        snprintf(cix, sizeof cix, "%.9g", trunc(e->p[1] * w));
    else snprintf(cix, sizeof cix, "trunc((%s)*%d)", ps[1], w);
    if (!fx_param_expr_var(e, 2))
        snprintf(ciy, sizeof ciy, "%.9g", trunc(e->p[2] * h));
    else snprintf(ciy, sizeof ciy, "trunc((%s)*%d)", ps[2], h);
    if (!fx_param_expr_var(e, 3))
        snprintf(rx, sizeof rx, "%.9g", (fx_clamp(e->p[3], 0, 1) + 1e-4) * w / 2);
    else snprintf(rx, sizeof rx, "((clip(%s,0,1)+1e-4)*%d/2)", ps[3], w);
    if (!fx_param_expr_var(e, 4))
        snprintf(ry, sizeof ry, "%.9g", (fx_clamp(e->p[4], 0, 1) + 1e-4) * h / 2);
    else snprintf(ry, sizeof ry, "((clip(%s,0,1)+1e-4)*%d/2)", ps[4], h);
    Str r = {0};
    sa(&r, "hypot((X-(%s))/%s,(Y-(%s))/%s)", cix, rx, ciy, ry);
    sa(f, ",format=yuva444p16le,geq='if(lt(%s,1),"
          "p((%s)+(X-(%s))*(1-cos(%s*PI*0.5)*(%s)*0.8),"
          "(%s)+(Y-(%s))*(1-cos(%s*PI*0.5)*(%s)*0.8)),"
          "p(X,Y))':a='alpha(X,Y)',format=yuva420p",
       r.s, cix, cix, r.s, a, ciy, ciy, r.s, a);
    sfree(&r);
}

static void fx_geq_swirl(Str *f, const Fx *e, int w, int h, double tofs, double ptofs, double plen)
{
    (void)tofs;
    if (!e->tween) {
        double a = fx_clamp(e->p[0], -1, 1);
        double sx = fx_clamp(e->p[3], 0, 1), sy = fx_clamp(e->p[4], 0, 1);
        double cx = 0.5 + e->p[1], cy = 0.5 + e->p[2];
        double cix = trunc(cx * w), ciy = trunc(cy * h);
        double rx = (sx + 1e-4) * w / 2, ry = (sy + 1e-4) * h / 2;
        int pw = e->p[5] != 0 ? 1 : 2;
        Str dx = {0}, dy = {0}, r = {0}, t = {0};
        sa(&dx, "(X-%.9g)/%.9g", cix, rx);
        sa(&dy, "(Y-%.9g)/%.9g", ciy, ry);
        sa(&r, "hypot(%s,%s)", dx.s, dy.s);
        sa(&t, "15*%.9g*pow(1-%s,%d)", a, r.s, pw);
        sa(f, ",format=yuva444p16le,geq='if(lt(%s,1)*gt(%s,1e-9),"
              "p(%.9g+(cos(%s)*%s+sin(%s)*%s)*%.9g,"
              "%.9g+(cos(%s)*%s-sin(%s)*%s)*%.9g),"
              "p(X,Y))':a='alpha(X,Y)',format=yuva420p",
           r.s, r.s, cix, t.s, dx.s, t.s, dy.s, rx,
           ciy, t.s, dy.s, t.s, dx.s, ry);
        sfree(&dx); sfree(&dy); sfree(&r); sfree(&t);
        return;
    }
    double a0 = fx_clamp(e->p[0], -1, 1);
    double a1 = fx_clamp(e->tween ? e->p2[0] : e->p[0], -1, 1);
    if (fabs(a0) <= 0.0001 && fabs(a1) <= 0.0001) return;
    char ps[5][220];
    for (int k = 0; k < 5; k++) fx_param_expr(ps[k], sizeof ps[k], e, k, ptofs, plen);
    char a[320], sx[320], sy[320], cx[420], cy[420], cix[520], ciy[520], rx[520], ry[520];
    snprintf(a, sizeof a, "clip(%s,-1,1)", ps[0]);
    snprintf(sx, sizeof sx, "clip(%s,0,1)", ps[3]);
    snprintf(sy, sizeof sy, "clip(%s,0,1)", ps[4]);
    /* Legacy VEGAS center is the distance from the frame's middle, down positive. */
    snprintf(cx, sizeof cx, "(0.5+(%s))", ps[1]);
    snprintf(cy, sizeof cy, "(0.5+(%s))", ps[2]);
    if (!fx_param_expr_var(e, 1)) snprintf(cix, sizeof cix, "%.9g", trunc((0.5 + e->p[1]) * w));
    else snprintf(cix, sizeof cix, "trunc((%s)*%d)", cx, w);
    if (!fx_param_expr_var(e, 2)) snprintf(ciy, sizeof ciy, "%.9g", trunc((0.5 + e->p[2]) * h));
    else snprintf(ciy, sizeof ciy, "trunc((%s)*%d)", cy, h);
    if (!fx_param_expr_var(e, 3)) snprintf(rx, sizeof rx, "%.9g", (fx_clamp(e->p[3], 0, 1) + 1e-4) * w / 2);
    else snprintf(rx, sizeof rx, "((clip(%s,0,1)+1e-4)*%d/2)", ps[3], w);
    if (!fx_param_expr_var(e, 4)) snprintf(ry, sizeof ry, "%.9g", (fx_clamp(e->p[4], 0, 1) + 1e-4) * h / 2);
    else snprintf(ry, sizeof ry, "((clip(%s,0,1)+1e-4)*%d/2)", ps[4], h);
    int pw = e->p[5] != 0 ? 1 : 2;
    Str dx = {0}, dy = {0}, r = {0}, t = {0};
    sa(&dx, "(X-(%s))/%s", cix, rx);
    sa(&dy, "(Y-(%s))/%s", ciy, ry);
    sa(&r, "hypot(%s,%s)", dx.s, dy.s);
    sa(&t, "15*(%s)*pow(1-%s,%d)", a, r.s, pw);
    sa(f, ",format=yuva444p16le,geq='if(lt(%s,1)*gt(%s,1e-9),"
          "p((%s)+(cos(%s)*%s+sin(%s)*%s)*%s,"
          "(%s)+(cos(%s)*%s-sin(%s)*%s)*%s),"
          "p(X,Y))':a='alpha(X,Y)',format=yuva420p",
       r.s, r.s, cix, t.s, dx.s, t.s, dy.s, rx,
       ciy, t.s, dy.s, t.s, dx.s, ry);
    sfree(&dx); sfree(&dy); sfree(&r); sfree(&t);
}

static int fx_wave_flat(const Fx *e)
{
    return (fabs(e->p[1]) < 1e-6 || fabs(e->p[2]) < 1e-9) &&
           (fabs(e->p[5]) < 1e-6 || fabs(e->p[6]) < 1e-9);
}

static void fx_geq_wave(Str *f, const Fx *e, int w, int h, double tofs, double ptofs, double plen)
{
    int separate = e->p[8] != 0, noclip = e->p[9] != 0;
    if (!e->tween) {
        double hs = e->p[0], hf = e->p[1], ha = e->p[2], hp = e->p[3];
        double vs = e->p[4], vf = e->p[5], va = e->p[6], vp = e->p[7];
        Str he = {0}, ve = {0};
        if (noclip) sa(f, ",drawbox=t=1");
        sa(f, ",format=yuva444p16le");
        sa(&he, "sin(Y*(3.141*%.9g/%.9g)+(5*%.9g*(T+%.9g)+%.9g))*(%.9g*%.9g)",
           hf, (double)h, hs, tofs, hp, (double)w, ha);
        sa(&ve, "sin(X*(3.141*%.9g/%.9g)+(5*%.9g*(T+%.9g)+%.9g))*(%.9g*%.9g)",
           vf, (double)w, vs, tofs, vp, (double)h, va);
        if (separate) {
            sa(f, ",geq='p(X+(%s),Y)':a='alpha(X,Y)'", he.s);
            sa(f, ",geq='p(X,Y+(%s))':a='alpha(X,Y)'", ve.s);
        } else {
            sa(f, ",geq='p(X+(%s),Y+(%s))':a='alpha(X,Y)'", he.s, ve.s);
        }
        sa(f, ",format=yuva420p");
        sfree(&he); sfree(&ve);
        return;
    }
    if (noclip) sa(f, ",drawbox=t=1");
    sa(f, ",format=yuva444p16le");
    char ps[8][220];
    for (int k = 0; k < 8; k++) fx_param_expr(ps[k], sizeof ps[k], e, k, ptofs, plen);
    Str he = {0}, ve = {0};
    /* VEGAS Wave's measured packing: pi (3.141) per half-wave, amplitude as
     * a share of the frame (width for vertical waves, height for horizontal). */
    sa(&he, "sin(Y*(3.141*(%s)/%.9g)+(5*(%s)*(T+%.9g)+(%s)))*(%.9g*(%s))",
       ps[1], (double)h, ps[0], tofs, ps[3], (double)w, ps[2]);
    sa(&ve, "sin(X*(3.141*(%s)/%.9g)+(5*(%s)*(T+%.9g)+(%s)))*(%.9g*(%s))",
       ps[5], (double)w, ps[4], tofs, ps[7], (double)h, ps[6]);
    if (separate) {
        sa(f, ",geq='p(X+(%s),Y)':a='alpha(X,Y)'", he.s);
        sa(f, ",geq='p(X,Y+(%s))':a='alpha(X,Y)'", ve.s);
    } else {
        sa(f, ",geq='p(X+(%s),Y+(%s))':a='alpha(X,Y)'", he.s, ve.s);
    }
    sa(f, ",format=yuva420p");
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

/* Sapphire WarpWaves: directional sine waves following the documented controls
 * (Amplitude, Frequency, Angle, Displace Angle, Phase Start/Speed, Z Dist). */
static void fx_geq_warpwaves(Str *f, const Fx *e, int w, int h, double tofs)
{
    double amp = e->p[0], freq = e->p[1], ang = e->p[2], disp = e->p[3];
    double phase0 = e->p[4], speed = e->p[5], zd = e->p[6];
    if (zd < 0.001) zd = 1;
    if (fabs(amp) < 1e-9 && fabs(zd - 1) < 1e-9) return;
    double cx = w / 2.0, cy = h / 2.0;
    double th = ang * M_PI / 180.0;
    double td = (ang + disp) * M_PI / 180.0;
    double amp_px = amp * h;
    Str bx = {0}, by = {0}, ph = {0}, sx = {0}, sy = {0};
    sa(&bx, "(%.9g+(X-%.9g)*%.9g)", cx, cx, zd);
    sa(&by, "(%.9g+(Y-%.9g)*%.9g)", cy, cy, zd);
    sa(&ph, "(2*PI*%.9g*(((%s)-%.9g)/%.9g*%.9g+((%s)-%.9g)/%.9g*%.9g)+%.9g+%.9g*(T+%.9g))",
       freq, bx.s, cx, (double)w, cos(th), by.s, cy, (double)h, sin(th), phase0, speed, tofs);
    sa(&sx, "(%s+(%.9g)*sin%s*%.9g)", bx.s, amp_px, ph.s, cos(td));
    sa(&sy, "(%s+(%.9g)*sin%s*%.9g)", by.s, amp_px, ph.s, sin(td));
    sa(f, ",format=yuva444p16le,geq='p(%s,%s)':a='alpha(X,Y)',format=yuva420p", sx.s, sy.s);
    sfree(&bx); sfree(&by); sfree(&ph); sfree(&sx); sfree(&sy);
}

/* Boris BCC Bulge: radial dome/depression with perspective, taper and stretch. */
static void fx_geq_bccbulge(Str *f, const Fx *e, int w, int h)
{
    double height = e->p[0], persp = e->p[1], radius = e->p[2], taper = e->p[3];
    double stretch = e->p[4], sang = e->p[5], cx = fx_clamp(e->p[6], 0, 1) * w, cy = fx_clamp(e->p[7], 0, 1) * h;
    if (fabs(height) < 1e-9) return;
    if (radius <= 0) radius = 0.5 * fmin(w, h);
    double k = fx_clamp(height / fmax(radius, 1.0) * 0.65, -0.9, 0.9);
    double pm = 100.0 / (100.0 + fx_clamp(persp, -95.0, 5000.0));
    k *= fx_clamp(pm, 0.05, 4.0);
    double tp = fx_clamp(taper / 100.0, -0.9, 5.0);
    double shp = 0.5 + fmax(0.0, tp) * 1.5;
    double st = fx_clamp(stretch / 100.0, -0.8, 0.8);
    double ca = cos(sang * M_PI / 180.0), sn = sin(sang * M_PI / 180.0);
    double su = 1.0 + st, sv = 1.0 - st;
    if (su < 0.05) su = 0.05;
    if (sv < 0.05) sv = 0.05;
    Str u = {0}, v = {0}, r2 = {0}, sc = {0}, sx = {0}, sy = {0};
    sa(&u, "(((X-%.9g)*%.9g+(Y-%.9g)*%.9g)/%.9g)", cx, ca, cy, sn, radius * su);
    sa(&v, "((-(X-%.9g)*%.9g+(Y-%.9g)*%.9g)/%.9g)", cx, sn, cy, ca, radius * sv);
    sa(&r2, "((%s)*(%s)+(%s)*(%s))", u.s, u.s, v.s, v.s);
    sa(&sc, "(1-%.9g*if(lt(%s,1),pow(if(gt(1-%s,0),1-%s,0),%.9g),0))", k, r2.s, r2.s, r2.s, shp);
    sa(&sx, "(%.9g+(X-%.9g)*%s)", cx, cx, sc.s);
    sa(&sy, "(%.9g+(Y-%.9g)*%s)", cy, cy, sc.s);
    sa(f, ",format=yuva444p16le,geq='p(%s,%s)':a='alpha(X,Y)',format=yuva420p", sx.s, sy.s);
    sfree(&u); sfree(&v); sfree(&r2); sfree(&sc); sfree(&sx); sfree(&sy);
}

typedef struct { int shape; double power, big, t, r, g, b; } LensElem;
static const LensElem LENS_35MM[] = {
    { 4, 2, 0.2, 0, 1, 1, 1 },
    { 5, 2, 0.3, 0, 0.67, 0.69, 0.93 },
    { 2, 1.2, 0.14, 0, 0.16, 0.18, 0.55 },
    { 0, 1, 0.05, 0.66, 0.48, 0.2, 0.24 },
    { 1, 1, 0.075, 0.72, 0.48, 0.2, 0.24 },
    { 0, 1.2, 0.02, 1.53, 0.44, 0.6, 0.6 },
    { 4, 1, 0.06, 1.7, 0.42, 0.18, 0.5 },
    { 1, 1, 0.3, 1.9, 0.28, 0.36, 0.12 },
    { 2, 0.6, 0.22, 1.91, 0.11, 0.05, 0.13 },
};
static const LensElem LENS_105MM[] = {
    { 1, 1, 0.09, -0.35, 0.46, 0.52, 0.5 },
    { 1, 1, 0.022, -0.95, 0.2, 0.52, 0.34 },
    { 1, 1, 0.012, -0.97, 0.2, 0.52, 0.34 },
    { 4, 0.8, 0.01, -1.01, 0.86, 0.92, 0.44 },
    { 4, 1.6, 0.24, 0, 1, 1, 1 },
    { 5, 2, 0.36, 0, 0.87, 0.74, 0.7 },
    { 2, 1.2, 0.12, 0, 0.32, 0.27, 0.27 },
    { 1, 0.6, 0.07, 0.29, 0.43, 0.48, 0.54 },
    { 4, 1.6, 0.03, 0.66, 0.74, 0.69, 0.47 },
    { 0, 1.4, 0.01, 0.92, 0.4, 0.54, 0.56 },
    { 1, 0.8, 0.06, 1.46, 0.12, 0.16, 0.2 },
    { 0, 1.2, 0.21, 1.46, 0.12, 0.16, 0.2 },
    { 1, 1.2, 0.3, 1.46, 0.09, 0.12, 0.15 },
    { 0, 1.4, 0.08, 1.59, 0.18, 0.24, 0.3 },
    { 1, 1, 0.04, 2.13, 0.22, 0.43, 0.51 },
    { 0, 1, 0.03, 2.17, 0.7, 0.78, 0.82 },
    { 1, 1, 0.09, 2.19, 0.06, 0.1, 0.12 },
    { 1, 1, 0.02, 2.33, 0.66, 0.34, 0.16 },
    { 0, 1, 0.02, 2.36, 0.66, 0.34, 0.16 },
    { 1, 1, 0.02, 2.4, 0.66, 0.34, 0.16 },
    { 1, 1.2, 0.15, 2.84, 0.04, 0.1, 0.06 },
    { 1, 1.2, 0.12, 2.86, 0.04, 0.1, 0.06 },
    { 0, 1.2, 0.1, 2.99, 0.04, 0.1, 0.06 },
};
static const LensElem LENS_70_300MM[] = {
    { 1, 1, 0.1, -0.29, 0.19, 0.24, 0.34 },
    { 4, 1.6, 0.16, 0, 1, 1, 1 },
    { 5, 2, 0.3, 0, 0.67, 0.69, 0.93 },
    { 2, 1.2, 0.14, 0, 0.16, 0.18, 0.55 },
    { 0, 1.2, 0.06, 0.48, 0.39, 0.3, 0.3 },
    { 1, 1, 0.14, 0.56, 0.26, 0.2, 0.2 },
    { 1, 1, 0.07, 0.59, 0.26, 0.2, 0.2 },
    { 0, 1.2, 0.05, 0.8, 0.14, 0.26, 0.48 },
    { 4, 1.2, 0.03, 1.26, 0.46, 0.6, 0.37 },
    { 1, 1, 0.08, 1.41, 0.01, 0.14, 0.26 },
    { 0, 1.2, 0.04, 1.48, 0.01, 0.14, 0.26 },
    { 1, 1, 0.14, 1.48, 0.01, 0.14, 0.26 },
    { 0, 1, 0.07, 1.65, 0.18, 0.24, 0.08 },
    { 4, 1.2, 0.04, 1.67, 0.41, 0.16, 0.05 },
    { 1, 1, 0.2, 2, 0.01, 0.2, 0.24 },
    { 1, 1.2, 0.39, 2.34, 0.08, 0.12, 0.1 },
};
static const LensElem LENS_STANDARD[] = {
    { 1, 1, 0.08, -0.4, 0, 0.15, 0.35 },
    { 1, 1, 0.1, -0.2, 0, 0.15, 0.35 },
    { 0, 1, 0.1, 0, 0.5, 0.5, 0.5 },
    { 4, 1, 0.3, 0, 1, 1, 1 },
    { 5, 1, 0.4, 0.2, 1, 1, 1 },
    { 1, 1, 0.2, 0.3, 0, 0.15, 0.35 },
    { 1, 1, 0.09, 0.7, 0, 0.35, 0.15 },
    { 1, 1, 0.05, 1.05, 0, 0.15, 0.35 },
    { 1, 1, 0.07, 1.24, 0, 0.15, 0.35 },
    { 2, 1, 0.13, 1.26, 0, 0.15, 0.35 },
    { 1, 1, 0.07, 1.34, 0.29, 0.2167, 0.1067 },
    { 1, 1, 0.18, 1.55, 0.29, 0.2167, 0.1067 },
    { 3, 1, 0.14, 1.9, 0, 0.17, 0.07 },
    { 1, 1, 0.07, 2.25, 0.29, 0.2167, 0.1067 },
};
static const LensElem LENS_SUNBURST[] = {
    { 0, 1, 0.1, 0, 0.5, 0.5, 0.5 },
    { 4, 1, 0.3, 0, 1, 1, 1 },
    { 5, 1, 0.8, 0.2, 1, 1, 1 },
    { 1, 1, 0.08, 0.38, 0.4, 0.45, 0.45 },
    { 1, 1, 0.02, 0.8, 0.4, 0.45, 0.45 },
    { 1, 1, 0.16, 1.2, 0.4, 0.45, 0.45 },
    { 1, 0.8, 0.1, 1.6, 0.4, 0.45, 0.45 },
    { 1, 1, 0.24, 2, 0.4, 0.45, 0.45 },
};
static const LensElem *const LENSES[] = { LENS_35MM, LENS_105MM, LENS_70_300MM, LENS_STANDARD, LENS_SUNBURST };
static const int LENS_N[] = { 9, 23, 16, 14, 8 };

static uint32_t fx_hash32(uint32_t x, uint32_t y, uint32_t seed)
{
    uint32_t h = (x * 0x8da6b343u) ^ (y * 0xd8163841u) ^ (seed * 0xcb1ab31fu);
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return h;
}


/* ---- TV Simulator (SandBox 0.2.6 measured passes) ----------------------
 * The noisy parts (tears and static) use SandBox's arithmetic; tears are
 * evaluated once per row on a 1-pixel-wide strip, then spread over the frame
 * with cheap expressions.  A small straight-line expression builder using
 * ffmpeg's st()/ld() variables avoids re-writing shared subexpressions. */
typedef struct { Str *terms; int nterms, capt; unsigned char used[10]; } ExprProg;

static int ep_alloc(ExprProg *p)
{
    for (int i = 0; i < 10; i++) if (!p->used[i]) { p->used[i] = 1; return i; }
    fprintf(stderr, "tved: internal effect expression needs more variables\n");
    exit(2);
}

static void ep_free(ExprProg *p, int v)
{
    if (v >= 0 && v < 10) p->used[v] = 0;
}

static void ep_add_term(ExprProg *p, int v, const char *expr)
{
    if (p->nterms == p->capt) {
        p->capt = p->capt ? p->capt * 2 : 32;
        p->terms = xrealloc(p->terms, sizeof *p->terms * (size_t)p->capt);
    }
    Str *t = &p->terms[p->nterms++];
    memset(t, 0, sizeof *t);
    sa(t, "(st(%d,%s)*0)", v, expr);
}

static int ep_assign(ExprProg *p, const char *fmt, ...)
{
    char buf[16384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    int v = ep_alloc(p);
    ep_add_term(p, v, buf);
    return v;
}

static void ep_set(ExprProg *p, int v, const char *fmt, ...)
{
    char buf[16384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ep_add_term(p, v, buf);
}

static int ep_xor_consume(ExprProg *p, int va, int vb)
{
    ep_set(p, va, "bitor(ld(%d),ld(%d))-bitand(ld(%d),ld(%d))", va, vb, va, vb);
    ep_free(p, vb);
    return va;
}

static int ep_xor_const_consume(ExprProg *p, int va, uint32_t c)
{
    ep_set(p, va, "bitor(ld(%d),%u)-bitand(ld(%d),%u)", va, c, va, c);
    return va;
}

/* Multiply the uint32 in slot va by a constant modulo 2^32, consuming va.
 * Splits live values at 16 bits so every operation stays below 2^53. */
static int ep_mul32_consume(ExprProg *p, int va, uint32_t c)
{
    uint32_t cl = c & 65535u, ch = c >> 16;
    int lo = ep_assign(p, "ld(%d)-65536*floor(ld(%d)/65536)", va, va);
    ep_set(p, va, "floor(ld(%d)/65536)", va);
    Str pl = {0}, sum = {0}, res = {0};
    sa(&pl, "(ld(%d)*%u+ld(%d)*%u)", lo, ch, va, cl);
    sa(&sum, "ld(%d)*%u+((%s)-65536*floor((%s)/65536))*65536", lo, cl, pl.s, pl.s);
    sa(&res, "(%s)-4294967296*floor((%s)/4294967296)", sum.s, sum.s);
    ep_set(p, lo, "%s", res.s);
    sfree(&pl); sfree(&sum); sfree(&res);
    ep_free(p, va);
    return lo;
}

/* hash3(x,y,z) from SandBox effects024, with z a constant.  Consumes the
 * x and y slots (normalized) and returns the uint32 hash in a slot. */
static int ep_hash3_consume(ExprProg *p, int vx, int vy, uint32_t z)
{
    ep_set(p, vx, "ld(%d)-4294967296*floor(ld(%d)/4294967296)", vx, vx);
    ep_set(p, vy, "ld(%d)-4294967296*floor(ld(%d)/4294967296)", vy, vy);
    int ax = ep_mul32_consume(p, vx, 0x8da6b343u);
    int ay = ep_mul32_consume(p, vy, 0xd8163841u);
    ax = ep_xor_consume(p, ax, ay);
    uint32_t zc = (uint32_t)(((uint64_t)z * 0xcb1ab31fu) & 0xffffffffu);
    ax = ep_xor_const_consume(p, ax, zc);
    int t = ep_assign(p, "floor(ld(%d)/65536)", ax);
    ax = ep_xor_consume(p, ax, t);
    ax = ep_mul32_consume(p, ax, 0x7feb352du);
    t = ep_assign(p, "floor(ld(%d)/32768)", ax);
    ax = ep_xor_consume(p, ax, t);
    ax = ep_mul32_consume(p, ax, 0x846ca68bu);
    t = ep_assign(p, "floor(ld(%d)/65536)", ax);
    ax = ep_xor_consume(p, ax, t);
    return ax;
}

/* hash3(x,y,z) with all three values in slots (consumes all three). */
static int ep_hash3_vars(ExprProg *p, int vx, int vy, int vz)
{
    ep_set(p, vx, "ld(%d)-4294967296*floor(ld(%d)/4294967296)", vx, vx);
    ep_set(p, vy, "ld(%d)-4294967296*floor(ld(%d)/4294967296)", vy, vy);
    ep_set(p, vz, "ld(%d)-4294967296*floor(ld(%d)/4294967296)", vz, vz);
    int ax = ep_mul32_consume(p, vx, 0x8da6b343u);
    int ay = ep_mul32_consume(p, vy, 0xd8163841u);
    int az = ep_mul32_consume(p, vz, 0xcb1ab31fu);
    int h = ep_xor_consume(p, ax, ay);
    h = ep_xor_consume(p, h, az);
    int t = ep_assign(p, "floor(ld(%d)/65536)", h);
    h = ep_xor_consume(p, h, t);
    h = ep_mul32_consume(p, h, 0x7feb352du);
    t = ep_assign(p, "floor(ld(%d)/32768)", h);
    h = ep_xor_consume(p, h, t);
    h = ep_mul32_consume(p, h, 0x846ca68bu);
    t = ep_assign(p, "floor(ld(%d)/65536)", h);
    h = ep_xor_consume(p, h, t);
    return h;
}

static void ep_finish(ExprProg *p, int res, Str *out);

static void film_hash_expr(Str *out, double tofs)
{
    ExprProg p;
    memset(&p, 0, sizeof p);
    int xv = ep_assign(&p, "X");
    int yv = ep_assign(&p, "Y");
    int zv = ep_assign(&p, "floor(30*(T+%.12g)+1e-6)", tofs);
    int h = ep_hash3_vars(&p, xv, yv, zv);
    int val = ep_assign(&p, "clip(255*(ld(%d)/4294967296.0),0,255)", h);
    ep_free(&p, h);
    ep_finish(&p, val, out);
    ep_free(&p, val);
}

/* Classic 2D gradient noise from SandBox effects026.  Consumes its two
 * input slots and returns the noise value in a slot. */
static int ep_gradient_noise(ExprProg *p, int vx, int vy)
{
    int ix = ep_assign(p, "floor(ld(%d))", vx);
    int iy = ep_assign(p, "floor(ld(%d))", vy);
    ep_set(p, vx, "ld(%d)-ld(%d)", vx, ix);
    ep_set(p, vy, "ld(%d)-ld(%d)", vy, iy);
    int u = vx, v = vy;
    int xa = ep_assign(p, "ld(%d)", ix);
    int ya = ep_assign(p, "ld(%d)", iy);
    int h = ep_hash3_consume(p, xa, ya, 4567u);
    ep_set(p, h, "cos(2*PI*(ld(%d)/4294967296))*(ld(%d))+sin(2*PI*(ld(%d)/4294967296))*(ld(%d))", h, u, h, v);
    int g00 = h;
    xa = ep_assign(p, "ld(%d)+1", ix);
    ya = ep_assign(p, "ld(%d)", iy);
    h = ep_hash3_consume(p, xa, ya, 4567u);
    ep_set(p, h, "cos(2*PI*(ld(%d)/4294967296))*(ld(%d)-1)+sin(2*PI*(ld(%d)/4294967296))*(ld(%d))", h, u, h, v);
    int g10 = h;
    int su = ep_assign(p, "ld(%d)*ld(%d)*(3-2*ld(%d))", u, u, u);
    ep_set(p, g00, "ld(%d)+(ld(%d)-ld(%d))*ld(%d)", g00, g10, g00, su);
    ep_free(p, g10);
    int top = g00;
    xa = ep_assign(p, "ld(%d)", ix);
    ya = ep_assign(p, "ld(%d)+1", iy);
    h = ep_hash3_consume(p, xa, ya, 4567u);
    ep_set(p, h, "cos(2*PI*(ld(%d)/4294967296))*(ld(%d))+sin(2*PI*(ld(%d)/4294967296))*(ld(%d)-1)", h, u, h, v);
    int g01 = h;
    xa = ep_assign(p, "ld(%d)+1", ix);
    ya = ep_assign(p, "ld(%d)+1", iy);
    ep_free(p, ix); ep_free(p, iy);
    h = ep_hash3_consume(p, xa, ya, 4567u);
    ep_set(p, h, "cos(2*PI*(ld(%d)/4294967296))*(ld(%d)-1)+sin(2*PI*(ld(%d)/4294967296))*(ld(%d)-1)", h, u, h, v);
    int g11 = h;
    int sv = ep_assign(p, "ld(%d)*ld(%d)*(3-2*ld(%d))", v, v, v);
    ep_free(p, u); ep_free(p, v);
    ep_set(p, g01, "ld(%d)+(ld(%d)-ld(%d))*ld(%d)", g01, g11, g01, su);
    ep_free(p, g11); ep_free(p, su);
    ep_set(p, top, "ld(%d)+(ld(%d)-ld(%d))*ld(%d)", top, g01, top, sv);
    ep_free(p, g01); ep_free(p, sv);
    return top;
}

static void ep_combine_terms(Str *out, Str *terms, int lo, int hi)
{
    if (hi - lo == 1) { sa(out, "%s", terms[lo].s); return; }
    int mid = (lo + hi) / 2;
    sa(out, "(");
    ep_combine_terms(out, terms, lo, mid);
    sa(out, "+");
    ep_combine_terms(out, terms, mid, hi);
    sa(out, ")");
}

static void ep_finish(ExprProg *p, int res, Str *out)
{
    if (p->nterms == p->capt) {
        p->capt = p->capt ? p->capt * 2 : 32;
        p->terms = xrealloc(p->terms, sizeof *p->terms * (size_t)p->capt);
    }
    Str *last = &p->terms[p->nterms++];
    memset(last, 0, sizeof *last);
    sa(last, "ld(%d)", res);
    sa(out, "(");
    ep_combine_terms(out, p->terms, 0, p->nterms);
    sa(out, ")");
    for (int i = 0; i < p->nterms; i++) sfree(&p->terms[i]);
    free(p->terms);
    p->terms = NULL; p->nterms = p->capt = 0;
}

static int ep_index_val(ExprProg *p, int idxv, const double *vals, int n)
{
    Str t = {0};
    sa(&t, "%.9g", vals[n - 1]);
    for (int j = n - 2; j >= 0; j--) {
        Str u = {0};
        sa(&u, "if(lt(ld(%d),%d),%.9g,%s)", idxv, j + 1, vals[j], t.s);
        sfree(&t); t = u;
    }
    int v = ep_assign(p, "%s", t.s);
    sfree(&t);
    return v;
}

static int ep_tv_noise(ExprProg *p, int ii, int jj, int beat, int a, int b)
{
    int h = ep_assign(p, "sin((ld(%d)+%d)*12.9898+(ld(%d)+%d)*78.233+ld(%d)*37.719)*43758.5453", ii, a, jj, b, beat);
    ep_set(p, h, "ld(%d)-floor(ld(%d))", h, h);
    ep_set(p, h, "4*ld(%d)-2", h);
    return h;
}

static void tv_tear_expr(Str *out, double p2, double tofs)
{
    ExprProg p;
    memset(&p, 0, sizeof p);
    int total = ep_assign(&p, "0");
    for (int k = 0; k < 5; k++) {
        double mul = (double)(1 << k);
        int xv = ep_assign(&p, "(Y-1)*%.12g", p2 * mul);
        int yv = ep_assign(&p, "6*(T+%.12g)*%.12g", tofs, mul);
        int gn = ep_gradient_noise(&p, xv, yv);
        double wk = pow(0.5, k);
        int nt = ep_assign(&p, "ld(%d)+%.12g*ld(%d)", total, wk, gn);
        ep_free(&p, total); ep_free(&p, gn);
        total = nt;
    }
    int enc = ep_assign(&p, "clip(ld(%d)*4096+32768,0,65535)", total);
    ep_free(&p, total);
    ep_finish(&p, enc, out);
    ep_free(&p, enc);
}

static void tv_color_channel_expr(Str *out, int ch, int w, int h, double tofs,
                                  double z, double p4, double p5, double p6, double snow,
                                  double lines, double scan, double glow, double grill,
                                  double lineSync)
{
    (void)w; (void)grill; (void)lineSync;
    ExprProg ep;
    memset(&ep, 0, sizeof ep);
    const char *fn = ch == 0 ? "r" : ch == 1 ? "g" : "b";
    int v = ep_assign(&ep, "%s(X,Y)/255", fn);
    if (p4 > 1e-9) {
        int snowv = -1;
        if (snow > 1e-9) {
            int beat = ep_assign(&ep, "floor(6000*(T+%.12g)+0.5)", tofs);
            int gx = ep_assign(&ep, "X/%.12g", p5);
            int gy = ep_assign(&ep, "2*(Y/%.12g)", p6);
            int ii = ep_assign(&ep, "floor(ld(%d))", gx);
            int jj = ep_assign(&ep, "floor(ld(%d))", gy);
            int n00 = ep_tv_noise(&ep, ii, jj, beat, 0, 0);
            int n10 = ep_tv_noise(&ep, ii, jj, beat, 1, 0);
            ep_set(&ep, n00, "ld(%d)+(ld(%d)-ld(%d))*(ld(%d)-ld(%d))", n00, n10, n00, gx, ii);
            ep_free(&ep, n10);
            int n01 = ep_tv_noise(&ep, ii, jj, beat, 0, 1);
            int n11 = ep_tv_noise(&ep, ii, jj, beat, 1, 1);
            ep_set(&ep, n01, "ld(%d)+(ld(%d)-ld(%d))*(ld(%d)-ld(%d))", n01, n11, n01, gx, ii);
            ep_free(&ep, n11);
            snowv = ep_assign(&ep, "%.12g*(ld(%d)+(ld(%d)-ld(%d))*(ld(%d)-ld(%d)))",
                              snow, n00, n01, n00, gy, jj);
            ep_free(&ep, n00); ep_free(&ep, n01);
            ep_free(&ep, beat); ep_free(&ep, gx); ep_free(&ep, gy); ep_free(&ep, ii); ep_free(&ep, jj);
        }
        int q = ep_assign(&ep, "X/%.12g-4*floor((X/%.12g)/4)", p5, p5);
        int rr = ep_assign(&ep, "Y/%.12g-floor(Y/%.12g)", p6, p6);
        int down = ep_assign(&ep, "min(1,5*min(ld(%d),1-ld(%d)))", rr, rr);
        ep_free(&ep, rr);
        int tm = ep_assign(&ep, "ld(%d)+%d", q, ch - 1);
        int gr = ep_assign(&ep, "0.746*ld(%d)*max(0,1-abs((ld(%d)-4*floor(ld(%d)/4))-2))", down, tm, tm);
        ep_free(&ep, down); ep_free(&ep, tm); ep_free(&ep, q);
        int g = gr;
        if (snowv >= 0) {
            g = ep_assign(&ep, "ld(%d)+ld(%d)", gr, snowv);
            ep_free(&ep, gr); ep_free(&ep, snowv);
        }
        int nv = ep_assign(&ep, "ld(%d)*(1-%.12g)+%.12g*(0.25*ld(%d)+1.9921875*ld(%d)*ld(%d))",
                           v, p4, p4, g, v, g);
        ep_free(&ep, v); v = nv;
        ep_free(&ep, g);
    }
    int gain;
    if (lines > 1e-9) {
        static const double LINE[10] = {0.8, 1.2, 1.2, 1.2, 1.2, 0.8, 0.5, 0.2, 0.2, 0.5};
        int xv = ep_assign(&ep, "((Y/(2*%.12g))*10)", p6);
        int ix = ep_assign(&ep, "floor(ld(%d))", xv);
        int idx = ep_assign(&ep, "ld(%d)-10*floor(ld(%d)/10)", ix, ix);
        int idx1 = ep_assign(&ep, "ld(%d)+1-10*floor((ld(%d)+1)/10)", idx, idx);
        int a0 = ep_index_val(&ep, idx, LINE, 10);
        int a1 = ep_index_val(&ep, idx1, LINE, 10);
        int along = ep_assign(&ep, "ld(%d)+(ld(%d)-ld(%d))*(ld(%d)-ld(%d))", a0, a1, a0, xv, ix);
        gain = ep_assign(&ep, "1-%.12g+%.12g*ld(%d)", lines, lines, along);
        ep_free(&ep, xv); ep_free(&ep, ix); ep_free(&ep, idx); ep_free(&ep, idx1);
        ep_free(&ep, a0); ep_free(&ep, a1); ep_free(&ep, along);
    } else {
        gain = ep_assign(&ep, "1");
    }
    if (scan > 1e-9) {
        double band = 0.35 * h * z;
        int p9 = ep_assign(&ep, "((3*%.12g*(T+%.12g))-floor(3*%.12g*(T+%.12g)))*%.12g+%.12g",
                           scan, tofs, scan, tofs, h * z, (h - z * h) / 2.0 - band / 2.0);
        int kb = ep_assign(&ep, "((Y-ld(%d))/%.12g)*4", p9, band);
        int bx = ep_assign(&ep, "if(lt(ld(%d),0),1,if(gt(ld(%d),4),1,"
                                "if(lt(ld(%d),1),1+(1.7-1)*ld(%d),"
                                "if(lt(ld(%d),2),1.7+(2.5-1.7)*(ld(%d)-1),"
                                "if(lt(ld(%d),3),2.5+(1.7-2.5)*(ld(%d)-2),"
                                "1.7+(1-1.7)*(ld(%d)-3))))))",
                           kb, kb, kb, kb, kb, kb, kb, kb, kb, kb);
        int ng = ep_assign(&ep, "ld(%d)*ld(%d)", gain, bx);
        ep_free(&ep, gain); gain = ng;
        ep_free(&ep, p9); ep_free(&ep, kb); ep_free(&ep, bx);
    }
    if (glow > 1e-9) {
        static const double GLOWC[3] = {0.15, 0.5, 0.6};
        int beat = ep_assign(&ep, "floor(6000*(T+%.12g)+0.5)", tofs);
        int v7 = ep_assign(&ep, "7");
        int hh = ep_hash3_consume(&ep, beat, v7, 26u);
        int p12 = ep_assign(&ep, "-0.04+0.125*(ld(%d)/4294967296.0)", hh);
        int expo = ep_assign(&ep, "1-%.12g*(%.9g-ld(%d))", glow, GLOWC[ch], p12);
        int nv = ep_assign(&ep, "pow(clip(ld(%d)*ld(%d),0,1),ld(%d))", v, gain, expo);
        ep_free(&ep, v); v = nv;
        ep_free(&ep, hh); ep_free(&ep, p12); ep_free(&ep, expo);
    } else {
        int nv = ep_assign(&ep, "clip(ld(%d)*ld(%d),0,1)", v, gain);
        ep_free(&ep, v); v = nv;
    }
    ep_free(&ep, gain);
    int rounded = ep_assign(&ep, "clip(ld(%d)*255,0,255)", v);
    ep_free(&ep, v);
    ep_finish(&ep, rounded, out);
    ep_free(&ep, rounded);
}

static void tv_u_expr(Str *out, const char *amp, int w)
{
    sa(out, "((st(0,(lum(X,Y+1)-32768)/4096)*0)+"
            "(st(1,(lum(X,Y)-32768)/4096)*0)+"
            "(st(2,X-(%s)*(ld(0)+(ld(1)-ld(0))*X/%.12g))*0)+"
            "((ld(2)-%.12g*floor(ld(2)/%.12g))))",
       amp, (double)w, (double)w, (double)w);
}

static void fx_geq_tv(Str *f, const Fx *e, int w, int h, double fps, double tofs, int lbl, int idx, double ptofs, double plen)
{
    double z = fx_clamp(e->p[0], 1, 4);          /* legacy Detail zoom is stored as size 1..4 */
    double grill = fx_clamp(e->p[1], 0, 1), lines = fx_clamp(e->p[2], 0, 1);
    double lineSync = fx_clamp(e->p[3], 0, 1), vertical = fx_clamp(e->p[4], 0, 1);
    double scan = fx_clamp(e->p[5], 0, 1), glow = fx_clamp(e->p[6], 0, 1), snow = fx_clamp(e->p[7], 0, 1);
    double ls1 = fx_clamp(e->tween ? e->p2[3] : e->p[3], 0, 1);
    if (!grill && !lines && lineSync == 1 && ls1 == 1 && vertical == 1 && !scan && !glow && !snow) return;
    int tween_ls = e->tween && fabs(ls1 - lineSync) > 1e-15;
    char p1s[512];
    if (tween_ls) {
        char ls[240];
        fx_param_expr(ls, sizeof ls, e, 3, ptofs, plen);
        snprintf(p1s, sizeof p1s, "((1-clip(%s,0,1))*%.9g)", ls, 0.3255 * w);
    } else snprintf(p1s, sizeof p1s, "%.12g", (1.0 - lineSync) * 0.3255 * w);
    double p1 = (1.0 - lineSync) * 0.3255 * w;
    double p2 = 4.567 / (h * z);
    double steep = ((1920.0 / w) * h) / 1080.0;
    double p4 = 0.75 * fmax(grill, snow);
    double p5 = ((12.82 / 1920.0) * w * z) / 4.0;
    double p6 = (12.0172 / 1080.0) * h * z;
    double rollStep = (1.0 / fmax(vertical, 0.001) - 1.0) * z * h;
    int need_color = p4 > 1e-9 || lines > 1e-9 || scan > 1e-9 || glow > 1e-9;
    Str er = {0}, eg = {0}, eb = {0};
    if (need_color) {
        tv_color_channel_expr(&er, 0, w, h, tofs, z, p4, p5, p6, snow, lines, scan, glow, grill, lineSync);
        tv_color_channel_expr(&eg, 1, w, h, tofs, z, p4, p5, p6, snow, lines, scan, glow, grill, lineSync);
        tv_color_channel_expr(&eb, 2, w, h, tofs, z, p4, p5, p6, snow, lines, scan, glow, grill, lineSync);
    }

    char T[24][48];
    for (int i = 0; i < 24; i++) {
        char sfx[16];
        snprintf(sfx, sizeof sfx, "tv%d", i);
        fx_label(T[i], sizeof T[i], lbl, idx, sfx);
    }
    int have_tear = tween_ls ? (lineSync < 1.0 - 1e-9 || ls1 < 1.0 - 1e-9) : p1 > 1e-9;
    int have_roll = rollStep > 1e-12;
    if (have_tear) {
        Str tear = {0}, u = {0}, xexpr = {0}, fexpr = {0}, dexpr = {0}, yexpr = {0};
        tv_tear_expr(&tear, p2, tofs);
        sa(f, ",format=rgba,split[%s][%s];", T[0], T[1]);
        sa(f, "nullsrc=s=1x%d:r=%g,format=gray16le,geq=lum='%s'[%s];",
           h + 1, fps, tear.s, T[2]);
        sa(f, "[%s]scale=%d:%d:flags=neighbor,format=gray16le,split=3[%s][%s][%s];",
           T[2], w, h + 1, T[3], T[4], T[5]);
        tv_u_expr(&u, p1s, w);
        sa(&xexpr, "(st(3,%s)*0)+floor(ld(3))", u.s);
        sa(&fexpr, "(st(3,%s)*0)+clip(65535*(ld(3)-floor(ld(3))),0,65535)", u.s);
        sa(f, "[%s]format=gray16le,geq=lum='%s'[%s];", T[3], xexpr.s, T[6]);
        sa(f, "[%s]crop=%d:%d:0:0,format=gray16le,split=2[%s][%s];", T[6], w, h, T[7], T[19]);
        sa(f, "[%s]format=gray16le,geq=lum='if(lt(lum(X,Y)+1,%.9g),lum(X,Y)+1,0)'[%s];",
           T[19], (double)w, T[8]);
        sa(&yexpr, "((Y+floor(%.12g*(T+%.12g)+1e-9))-%.12g*floor((Y+floor(%.12g*(T+%.12g)+1e-9))/%.12g))",
           rollStep, tofs, (double)h, rollStep, tofs, (double)h);
        sa(f, "nullsrc=s=%dx%d:r=%g,format=gray16le,geq=lum='%s',split[%s][%s];",
           w, h, fps, yexpr.s, T[9], T[10]);
        sa(f, "[%s]format=gray16le,geq=lum='%s'[%s];", T[4], fexpr.s, T[11]);
        sa(f, "[%s]crop=%d:%d:0:0,format=gray,format=rgba[%s];", T[11], w, h, T[12]);
        sa(&dexpr, "(st(0,(lum(X,Y+1)-32768)/4096)*0)+(st(1,(lum(X,Y)-32768)/4096)*0)+"
                   "clip(65535*max(0,1-0.18*max(0,abs(ld(1)-ld(0))*(%s)*%.12g-3.4)),0,65535)",
           p1s, steep);
        sa(f, "[%s]format=gray16le,geq=lum='%s'[%s];", T[5], dexpr.s, T[13]);
        sa(f, "[%s]crop=%d:%d:0:0,format=gray,format=rgba[%s];", T[13], w, h, T[14]);
        sa(f, "[%s][%s][%s]remap=fill=black:format=color,format=rgba[%s];", T[0], T[7], T[9], T[15]);
        sa(f, "[%s][%s][%s]remap=fill=black:format=color,format=rgba[%s];", T[1], T[8], T[10], T[16]);
        sa(f, "[%s][%s][%s]maskedmerge[%s];", T[15], T[16], T[12], T[17]);
        sa(f, "[%s][%s]blend=all_mode=multiply:all_opacity=1[%s];", T[17], T[14], T[18]);
        if (need_color) {
            sa(f, "[%s]format=rgba,geq=r='%s':g='%s':b='%s':a='alpha(X,Y)'",
               T[18], er.s, eg.s, eb.s);
        } else {
            sa(f, "[%s]format=rgba", T[18]);
        }
        sfree(&tear); sfree(&u); sfree(&xexpr); sfree(&fexpr); sfree(&dexpr); sfree(&yexpr);
    } else if (have_roll) {
        Str yexpr = {0};
        sa(f, ",format=rgba[%s];", T[0]);
        sa(f, "nullsrc=s=%dx%d:r=%g,format=gray16le,geq=lum='X'[%s];", w, h, fps, T[1]);
        sa(&yexpr, "((Y+floor(%.12g*(T+%.12g)+1e-9))-%.12g*floor((Y+floor(%.12g*(T+%.12g)+1e-9))/%.12g))",
           rollStep, tofs, (double)h, rollStep, tofs, (double)h);
        sa(f, "nullsrc=s=%dx%d:r=%g,format=gray16le,geq=lum='%s'[%s];", w, h, fps, yexpr.s, T[2]);
        sa(f, "[%s][%s][%s]remap=fill=black:format=color,format=rgba[%s];", T[0], T[1], T[2], T[3]);
        if (need_color) {
            sa(f, "[%s]format=rgba,geq=r='%s':g='%s':b='%s':a='alpha(X,Y)'",
               T[3], er.s, eg.s, eb.s);
        } else {
            sa(f, "[%s]format=rgba", T[3]);
        }
        sfree(&yexpr);
    } else if (need_color) {
        sa(f, ",format=rgba,geq=r='%s':g='%s':b='%s':a='alpha(X,Y)'", er.s, eg.s, eb.s);
    }
    sfree(&er); sfree(&eg); sfree(&eb);
}


/* ---- Newsprint (SandBox 0.2.6) -----------------------------------------
 * The halftone grid, blurred dot source and three ink types are the measured
 * VEGAS arithmetic.  A loop over the 4x5 nearby cells is unrolled into a geq
 * expression (at most 7 of ffmpeg's 10 st() variables are live). */
static void newsprint_loop_expr(Str *out, int type, int ch, int w, int h,
                                double cell, double p3, double p4, int p5)
{
    (void)w; (void)h;
    ExprProg ep;
    memset(&ep, 0, sizeof ep);
    int ci = ep_assign(&ep, "floor((X+0.5)/%.12g-%.12g)", cell, p3);
    int cj = ep_assign(&ep, "floor((Y+0.5)/%.12g-%.12g)", cell, p4);
    int sum = ep_assign(&ep, "0");
    for (int dj = -1; dj <= 2; dj++) {
        for (int di = -2; di <= 2; di++) {
            int cx = ep_assign(&ep,
                "(ld(%d)+%d+if(gt((ld(%d)+%d+%.12g)-2*floor((ld(%d)+%d+%.12g)/2),0.5),0.5,0)+%.12g)*%.12g",
                ci, di, cj, dj, (double)p5, cj, dj, (double)p5, p3, cell);
            int cy = ep_assign(&ep, "(ld(%d)+%d+%.12g)*%.12g", cj, dj, p4, cell);
            if (type == 1) {
                int r = ep_assign(&ep, "%.12g*(1-p(ld(%d)-0.5,ld(%d)-0.5)/255)",
                                  cell * 0.625, cx, cy);
                ep_set(&ep, r, "if(gt(ld(%d),%.12g),clip(ld(%d)-hypot((X+0.5)-ld(%d),(Y+0.5)-ld(%d))+0.5,0,1)*min(1,2*ld(%d)),0)",
                       r, 1.0 / 255.0, r, cx, cy, r);
                ep_set(&ep, sum, "ld(%d)+ld(%d)", sum, r);
                ep_free(&ep, r);
            } else {
                int r = ep_assign(&ep,
                    "%.12g*(1-(0.299*r(ld(%d)-0.5,ld(%d)-0.5)+0.587*g(ld(%d)-0.5,ld(%d)-0.5)+0.114*b(ld(%d)-0.5,ld(%d)-0.5))/255)",
                    cell * 0.625, cx, cy, cx, cy, cx, cy);
                const char *fn = ch == 0 ? "r" : ch == 1 ? "g" : "b";
                int m = ep_assign(&ep, "%s(ld(%d)-0.5,ld(%d)-0.5)/255", fn, cx, cy);
                if (type == 0) {
                    ep_set(&ep, m, "if(gt(ld(%d),%.12g),(1-ld(%d))*clip(ld(%d)-hypot((X+0.5)-ld(%d),(Y+0.5)-ld(%d))+0.5,0,1)*min(1,2*ld(%d)),0)",
                           r, 1.0 / 255.0, m, r, cx, cy, r);
                } else {
                    Str dist = {0};
                    if (ch == 0)
                        sa(&dist, "hypot((X+0.5)-ld(%d),(Y+0.5)-ld(%d)-ld(%d)/4)", cx, cy, r);
                    else if (ch == 1)
                        sa(&dist, "hypot((X+0.5)-ld(%d)-ld(%d)/4,(Y+0.5)-ld(%d)+ld(%d)/4)", cx, r, cy, r);
                    else
                        sa(&dist, "hypot((X+0.5)-ld(%d)+ld(%d)/4,(Y+0.5)-ld(%d)+ld(%d)/4)", cx, r, cy, r);
                    ep_set(&ep, m, "if(gt(ld(%d),%.12g),(1-ld(%d))*clip(ld(%d)-(%s)+0.5,0,1)*min(1,2*ld(%d)),0)",
                           r, 1.0 / 255.0, m, r, dist.s, r);
                    sfree(&dist);
                }
                ep_set(&ep, sum, "ld(%d)+ld(%d)", sum, m);
                ep_free(&ep, m); ep_free(&ep, r);
            }
            ep_free(&ep, cx); ep_free(&ep, cy);
        }
    }
    int res = ep_assign(&ep, "255*clip(1-ld(%d),0,1)", sum);
    ep_free(&ep, sum);
    ep_finish(&ep, res, out);
    ep_free(&ep, res);
}

static void fx_geq_newsprint(Str *f, const Fx *e, int w, int h, int lbl, int idx)
{
    int type = (int)fx_clamp(e->ip[0], 0, 2);
    double dot = fx_clamp(e->p[0], 0, 1);
    double longer = w > h ? w : h;
    double cell = (longer * dot) / 20.0 + 3.0;
    double half = (h - h / cell) / 2.0;
    double p3 = -fmod((w - w / cell) / 2.0, 1.0);
    double p4 = -fmod(half, 1.0);
    int ih = (int)trunc(half);
    int p5 = (ih % 2 == 0) ? 1 : 0;
    double p2 = dot < 0.15 ? 1.0 - dot / 0.15 : 0.0;
    double sigma = cell * 0.28868;
    int margin = (int)ceil(3.5 * sigma) + 1;
    if (margin < 1) margin = 1;
    if (margin > 512) margin = 512;
    int use_orig = p2 > 1e-9;

    char T[12][48];
    for (int i = 0; i < 12; i++) {
        char sfx[16];
        snprintf(sfx, sizeof sfx, "np%d", i);
        fx_label(T[i], sizeof T[i], lbl, idx, sfx);
    }
    if (use_orig)
        sa(f, ",format=rgba,split=3[%s][%s][%s];", T[0], T[1], T[2]);
    else
        sa(f, ",format=rgba,split=2[%s][%s];", T[0], T[1]);
    sa(f, "[%s]format=rgba,geq=r='r(X,Y)*alpha(X,Y)/255':g='g(X,Y)*alpha(X,Y)/255'"
          ":b='b(X,Y)*alpha(X,Y)/255':a='alpha(X,Y)',pad=%d:%d:%d:%d:color=black@0,"
          "gblur=sigma=%.6f,crop=%d:%d:%d:%d[%s];",
       T[1], w + 2 * margin, h + 2 * margin, margin, margin, sigma, w, h, margin, margin, T[3]);
    if (type == 1) {
        char lexpr[512];
        snprintf(lexpr, sizeof lexpr,
                 "if(gt(alpha(X,Y),0.000001),255*(0.299*r(X,Y)+0.587*g(X,Y)+0.114*b(X,Y))/alpha(X,Y),0)");
        sa(f, "[%s]format=rgba,geq=r='%s':g='%s':b='%s':a='255',format=gray[%s];",
           T[3], lexpr, lexpr, lexpr, T[4]);
        Str pe = {0};
        newsprint_loop_expr(&pe, 1, 0, w, h, cell, p3, p4, p5);
        sa(f, "[%s]format=gray,geq=lum='%s'[%s];", T[4], pe.s, T[5]);
        sfree(&pe);
        const char *res = T[5];
        if (use_orig) {
            sa(f, "[%s]format=rgba,geq=r='0.299*r(X,Y)+0.587*g(X,Y)+0.114*b(X,Y)'"
                  ":g='0.299*r(X,Y)+0.587*g(X,Y)+0.114*b(X,Y)'"
                  ":b='0.299*r(X,Y)+0.587*g(X,Y)+0.114*b(X,Y)',format=gray[%s];",
               T[2], T[6]);
            sa(f, "[%s][%s]blend=all_expr='A*(1-%.12g)+B*%.12g'[%s];", T[5], T[6], T[7]);
            res = T[7];
        }
        sa(f, "[%s]format=rgba,alphaextract[%s];", T[0], T[8]);
        sa(f, "[%s]format=gray,format=rgba[%s];[%s][%s]alphamerge", res, T[9], T[9], T[8]);
    } else {
        sa(f, "[%s]format=rgba,geq=r='if(gt(alpha(X,Y),0.000001),r(X,Y)*255/alpha(X,Y),0)'"
              ":g='if(gt(alpha(X,Y),0.000001),g(X,Y)*255/alpha(X,Y),0)'"
              ":b='if(gt(alpha(X,Y),0.000001),b(X,Y)*255/alpha(X,Y),0)':a='255',format=rgb24[%s];",
           T[3], T[4]);
        Str er = {0}, eg = {0}, eb = {0};
        newsprint_loop_expr(&er, type, 0, w, h, cell, p3, p4, p5);
        newsprint_loop_expr(&eg, type, 1, w, h, cell, p3, p4, p5);
        newsprint_loop_expr(&eb, type, 2, w, h, cell, p3, p4, p5);
        sa(f, "[%s]format=rgb24,geq=r='%s':g='%s':b='%s'[%s];", T[4], er.s, eg.s, eb.s, T[5]);
        sfree(&er); sfree(&eg); sfree(&eb);
        const char *res = T[5];
        if (use_orig) {
            sa(f, "[%s]format=rgb24[%s];", T[2], T[6]);
            sa(f, "[%s][%s]blend=all_expr='A*(1-%.12g)+B*%.12g'[%s];", T[5], T[6], p2, p2, T[7]);
            res = T[7];
        }
        sa(f, "[%s]format=rgba,alphaextract[%s];", T[0], T[8]);
        sa(f, "[%s]format=rgba[%s];[%s][%s]alphamerge", res, T[9], T[9], T[8]);
    }
}

static void fx_flare_shape(Str *out, int shape, double ex, double ey, double rad,
                           const double *rays)
{
    char u[128], v[128], d[512], hex[1024];
    snprintf(u, sizeof u, "(%.9g-X)/%.9g", ex, rad);
    snprintf(v, sizeof v, "(%.9g-Y)/%.9g", ey, rad);
    snprintf(d, sizeof d, "hypot(%s,%s)", u, v);
    snprintf(hex, sizeof hex, "max(abs(%s)*0.8660254+abs(%s)*0.5,abs(%s))", u, v, v);
    if (shape == 0) {
        sa(out, "if(lt(%s,1),1-clip((%s-0.8)/0.2,0,1),0)", d, d);
    } else if (shape == 1) {
        sa(out, "if(lt(%s,1),max(0,1-abs(%s-0.85)/0.15),0)", d, d);
    } else if (shape == 2) {
        sa(out, "if(lt(%s,1),pow(1-%s,2),0)", d, d);
    } else if (shape == 3) {
        sa(out, "if(lt(%s,1),if(gte(%s,1),0,if(lt(%s,0.2),%s/0.2,(1-%s)/0.8)),0)",
           d, hex, hex, hex, hex);
    } else if (shape == 4) {
        sa(out, "if(lt(%s,1),pow(1-min(1,%s),2),0)", d, hex);
    } else {
        Str a = {0}, ray = {0};
        sa(&a, "mod(atan2(%s,%s)/(2*PI),1)*64", v, u);
        sa(&ray, "%.9g+(%.9g)*(%s-63)", rays[63], rays[0] - rays[63], a.s);
        for (int k = 62; k >= 0; k--) {
            Str nr = {0};
            sa(&nr, "if(lt(%s,%d),%.9g+(%.9g)*(%s-%d),%s)",
               a.s, k + 1, rays[k], rays[(k + 1) % 64] - rays[k], a.s, k, ray.s);
            sfree(&ray); ray = nr;
        }
        sa(out, "if(lt(%s,1),pow(max(0,1-%s/(1-min(1,%s/0.3)+min(1,%s/0.3)*(%s))),3),0)",
           d, d, d, d, ray.s);
        sfree(&a); sfree(&ray);
    }
}

static void fx_geq_lensflare(Str *f, const Fx *e, int w, int h)
{
    int lt = (int)fx_clamp(e->p[5], 0, 4);
    if (lt < 0 || lt >= (int)(sizeof LENS_N / sizeof LENS_N[0])) lt = 0;
    double intensity = fx_clamp(e->p[7], 0, 2);
    double blend = fx_clamp(e->p[8], 0, 1);
    if (intensity <= 0 || blend <= 0) return;
    double size = fmax(0, e->p[9]), perspective = fx_clamp(e->p[10], -1, 1);
    double tint = fx_clamp(e->p[6], 0, 1);
    double lx = e->p[3], ly = -e->p[4];
    double light[3] = { fx_clamp(e->p[0], 0, 1), fx_clamp(e->p[1], 0, 1), fx_clamp(e->p[2], 0, 1) };
    double lean = sin(-perspective * M_PI / 2.0);
    double rays[64];
    for (int k = 0; k < 64; k++)
        rays[k] = 0.35 + 0.65 * (double)(fx_hash32((uint32_t)k, 0x5ca7u, 0x1e75u) & 0xffffu) / 65535.0;
    const LensElem *els = LENSES[lt];
    int nn = LENS_N[lt];
    Str ar = {0}, ag = {0}, ab = {0};
    sa(&ar, "0"); sa(&ag, "0"); sa(&ab, "0");
    for (int i = 0; i < nn; i++) {
        const LensElem *el = &els[i];
        double rad = pow(2.0, (el->t - 1) * lean) * size * el->big * (w < h ? w : h);
        if (rad <= 1e-6) continue;
        double ex = (lx * (1 - el->t) + 1) * w / 2.0;
        double ey = (ly * (1 - el->t) + 1) * h / 2.0;
        Str shape = {0};
        fx_flare_shape(&shape, el->shape, ex, ey, rad, rays);
        double cr = ((1 - tint) * el->r + tint * light[0]) * el->power * intensity;
        double cg = ((1 - tint) * el->g + tint * light[1]) * el->power * intensity;
        double cb = ((1 - tint) * el->b + tint * light[2]) * el->power * intensity;
        sa(&ar, "+%.9g*(%s)", cr, shape.s);
        sa(&ag, "+%.9g*(%s)", cg, shape.s);
        sa(&ab, "+%.9g*(%s)", cb, shape.s);
        sfree(&shape);
    }
    sa(f, ",format=rgba,geq=r='clip(r(X,Y)+(%s)*%.9g*255,0,255)'"
          ":g='clip(g(X,Y)+(%s)*%.9g*255,0,255)'"
          ":b='clip(b(X,Y)+(%s)*%.9g*255,0,255)':a='alpha(X,Y)'",
       ar.s, blend, ag.s, blend, ab.s, blend);
    sfree(&ar); sfree(&ag); sfree(&ab);
}

/* Error function used by Border's blurred sides (SandBox 0.2.6). */
static void fx_phi_expr(Str *out, const char *z)
{
    Str x = {0}, t = {0}, poly = {0};
    sa(&x, "(abs(%s)/1.4142135623730951)", z);
    sa(&t, "(1/(1+0.3275911*%s))", x.s);
    sa(&poly, "(0.254829592+%s*(-0.284496736+%s*(1.421413741+%s*(-1.453152027+%s*1.061405429))))",
       t.s, t.s, t.s, t.s);
    sa(out, "0.5*(1+if(lt(%s,0),-1,1)*(1-(%s)*(%s)*exp(-(%s)*(%s))))",
       z, t.s, poly.s, x.s, x.s);
    sfree(&x); sfree(&t); sfree(&poly);
}

static void fx_geq_border(Str *f, const Fx *e, int w, int h)
{
    double size = fx_clamp(e->p[0], 0, 1);
    double width = size * w / 2.0;
    if (width <= 1e-6) return;
    int btype = e->ip[0] == 1 ? 0 : e->ip[0] == 0 ? 1 : 2;
    double cr = fx_clamp(e->p[2], 0, 1), cg = fx_clamp(e->p[3], 0, 1), cb = fx_clamp(e->p[4], 0, 1);
    double ca = fx_clamp(e->p[5], 0, 1);
    double ang = e->p[1] * M_PI / 180.0;
    if (btype == 0) {
        double p2 = 0.446 * width;
        Str zx1 = {0}, zx2 = {0}, zy1 = {0}, zy2 = {0};
        sa(&zx1, "((X+0.5)-%.9g)/%.9g", width, p2);
        sa(&zx2, "((X+0.5)-(%.9g-%.9g))/%.9g", (double)w, width, p2);
        sa(&zy1, "((Y+0.5)-%.9g)/%.9g", width, p2);
        sa(&zy2, "((Y+0.5)-(%.9g-%.9g))/%.9g", (double)h, width, p2);
        Str px1 = {0}, px2 = {0}, py1 = {0}, py2 = {0};
        fx_phi_expr(&px1, zx1.s); fx_phi_expr(&px2, zx2.s);
        fx_phi_expr(&py1, zy1.s); fx_phi_expr(&py2, zy2.s);
        sa(f, ",format=rgba,geq=r='r(X,Y)'"
              ":g='g(X,Y)'"
              ":b='b(X,Y)'"
              ":a='clip(alpha(X,Y)*max(0,(%s)-(%s))*max(0,(%s)-(%s)),0,255)'",
           px1.s, px2.s, py1.s, py2.s);
        sfree(&zx1); sfree(&zx2); sfree(&zy1); sfree(&zy2);
        sfree(&px1); sfree(&px2); sfree(&py1); sfree(&py2);
        return;
    }
    if (btype == 1) {
        double p3 = fmin(width, w / 2.0), p4 = fmin(width, h / 2.0);
        double kshade[4][3];
        for (int i = 0; i < 4; i++) {
            double k = 1.05 + 0.7 * cos(90.0 * i * M_PI / 180.0 - ang);
            kshade[i][0] = cr * k; kshade[i][1] = cg * k; kshade[i][2] = cb * k;
        }
        Str d0 = {0}, d1 = {0}, d2 = {0}, d3 = {0};
        sa(&d0, "((Y+0.5)/%.9g)", p4);
        sa(&d1, "((%.9g-(X+0.5))/%.9g)", (double)w, p3);
        sa(&d2, "((%.9g-(Y+0.5))/%.9g)", (double)h, p4);
        sa(&d3, "((X+0.5)/%.9g)", p3);
        Str dm = {0};
        sa(&dm, "min(min(%s,%s),min(%s,%s))", d0.s, d1.s, d2.s, d3.s);
        const char *shade = "(if(lte(%s,%s)*lte(%s,%s)*lte(%s,%s),%.9g,"
                            "if(lte(%s,%s)*lte(%s,%s),%.9g,"
                            "if(lte(%s,%s),%.9g,%.9g))))";
        sa(f, ",format=rgba,geq=");
        const char *cfg[3] = {"r", "g", "b"};
        for (int ch = 0; ch < 3; ch++) {
            char sh[1024];
            snprintf(sh, sizeof sh, shade,
                     d0.s, d1.s, d0.s, d2.s, d0.s, d3.s, kshade[0][ch],
                     d1.s, d2.s, d1.s, d3.s, kshade[1][ch],
                     d2.s, d3.s, kshade[2][ch], kshade[3][ch]);
            char tail[1600];
            snprintf(tail, sizeof tail, "%s%s='if(gte(%s,1),%s(X,Y),min(%s(X,Y)*(%s),alpha(X,Y)))'",
                     ch ? ":" : "", cfg[ch], dm.s, cfg[ch], cfg[ch], sh);
            sa(f, "%s", tail);
        }
        sa(f, ":a='alpha(X,Y)'");
        sfree(&d0); sfree(&d1); sfree(&d2); sfree(&d3); sfree(&dm);
        return;
    }
    /* Solid border. */
    Str ax = {0}, ay = {0};
    sa(&ax, "clip(min((X+0.5)+0.5,%.9g-%.9g)-max((X+0.5)-0.5,%.9g),0,1)", (double)w, width, width);
    sa(&ay, "clip(min((Y+0.5)+0.5,%.9g-%.9g)-max((Y+0.5)-0.5,%.9g),0,1)", (double)h, width, width);
    sa(f, ",format=rgba,geq="
          "r='clip(r(X,Y)*(%s)*(%s)+%.9g*255*(1-(%s)*(%s))*(%.9g),0,255)'"
          ":g='clip(g(X,Y)*(%s)*(%s)+%.9g*255*(1-(%s)*(%s))*(%.9g),0,255)'"
          ":b='clip(b(X,Y)*(%s)*(%s)+%.9g*255*(1-(%s)*(%s))*(%.9g),0,255)'"
          ":a='clip(alpha(X,Y)*(%s)*(%s)+255*(1-(%s)*(%s))*(%.9g),0,255)'",
       ax.s, ay.s, cr, ax.s, ay.s, ca, ax.s, ay.s, cg, ax.s, ay.s, ca,
       ax.s, ay.s, cb, ax.s, ay.s, ca, ax.s, ay.s, ax.s, ay.s, ca);
    sfree(&ax); sfree(&ay);
}

/* VEGAS Bump Map (SandBox 0.2.6): one-pixel gradients of the chosen channel,
 * a directional/spot/ominous light with diffuse and specular shading. */
static void fx_geq_bump(Str *f, const Fx *e, int w, int h)
{
    int type = (int)fx_clamp(e->ip[0], 0, 2);
    double intensity = fx_clamp(e->p[0], 0, 1), focus = fx_clamp(e->p[1], 0, 1);
    double ambience = fx_clamp(e->p[2], 0, 1), shininess = fx_clamp(e->p[3], 0, 1);
    double height = fx_clamp(e->p[4], 0, 1);
    int chan = (int)fx_clamp(e->p[5], 0, 3);
    int whiteHigh = e->p[6] != 0;
    double sx = e->p[7], sy = e->p[8], sz = e->p[9];
    double dx = e->p[10], dy = e->p[11];
    double ax0 = sx - (type == 1 ? dx : 0), ay0 = sy - (type == 1 ? dy : 0), az0 = sz;
    double al = hypot(ax0, hypot(ay0, az0));
    double ax = 0, ay = 0, az = 1;
    if (al > 1e-7) { ax = ax0 / al; ay = ay0 / al; az = az0 / al; }
    double cone = cos(focus * M_PI / 4.0);
    double gsc = fmax(w, h) * 0.0015625 * height * height * 0.0625 * (whiteHigh ? 1.0 : -1.0);
    int longer = w > h ? w : h;
    const char *ch = chan == 0 ? "r" : chan == 1 ? "g" : chan == 2 ? "b" : "alpha";
    Str len = {0}, d = {0}, reach = {0};
    Str GX = {0}, GY = {0};
    sa(&GX, "((%s(clip(X-1,0,%d),clip(Y-1,0,%d))+%s(clip(X-1,0,%d),Y)+%s(clip(X-1,0,%d),clip(Y+1,0,%d)))"
            "-(%s(clip(X+1,0,%d),clip(Y-1,0,%d))+%s(clip(X+1,0,%d),Y)+%s(clip(X+1,0,%d),clip(Y+1,0,%d))))*%.9g",
       ch, w - 1, h - 1, ch, w - 1, ch, w - 1, h - 1,
       ch, w - 1, h - 1, ch, w - 1, ch, w - 1, h - 1, gsc);
    sa(&GY, "((%s(clip(X-1,0,%d),clip(Y+1,0,%d))+%s(X,clip(Y+1,0,%d))+%s(clip(X+1,0,%d),clip(Y+1,0,%d)))"
            "-(%s(clip(X-1,0,%d),clip(Y-1,0,%d))+%s(X,clip(Y-1,0,%d))+%s(clip(X+1,0,%d),clip(Y-1,0,%d))))*%.9g",
       ch, w - 1, h - 1, ch, h - 1, ch, w - 1, h - 1,
       ch, w - 1, h - 1, ch, h - 1, ch, w - 1, h - 1, gsc);
    sa(&len, "sqrt((%s)*(%s)+(%s)*(%s)+1)", GX.s, GX.s, GY.s, GY.s);
    Str Lx = {0}, Ly = {0}, Lz = {0}, far = {0};
    char numbuf[64];
    if (type == 0) {
        snprintf(numbuf, sizeof numbuf, "%.9g", ax); sa(&Lx, "%s", numbuf);
        snprintf(numbuf, sizeof numbuf, "%.9g", ay); sa(&Ly, "%s", numbuf);
        snprintf(numbuf, sizeof numbuf, "%.9g", az); sa(&Lz, "%s", numbuf);
        sa(&reach, "1");
    } else {
        double p14 = 2.0 / (double)longer;
        Str vx = {0}, vy = {0}, vz = {0};
        sa(&vx, "(%.9g-(X-%.9g)*%.9g)", sx, w / 2.0, p14);
        sa(&vy, "(%.9g-(%.9g-Y)*%.9g)", sy, h / 2.0, p14);
        sa(&vz, "%.9g", sz);
        sa(&far, "max(1e-6,sqrt((%s)*(%s)+(%s)*(%s)+(%s)*(%s)))", vx.s, vx.s, vy.s, vy.s, vz.s, vz.s);
        sa(&Lx, "(%s)/(%s)", vx.s, far.s);
        sa(&Ly, "(%s)/(%s)", vy.s, far.s);
        sa(&Lz, "(%s)/(%s)", vz.s, far.s);
        if (type == 1) {
            Str beam = {0};
            sa(&beam, "clip(((((%s)*(%.9g)+(%s)*(%.9g)+(%s)*(%.9g))/(%s))-%.9g)/(1-%.9g),0,1)",
               vx.s, ax, vy.s, ay, vz.s, az, far.s, cone, cone);
            sa(&reach, "(2/(%s))*(2*(%s)*(%s))", far.s, beam.s, beam.s);
            sfree(&beam);
        } else {
            sa(&reach, "(2/(%s))", far.s);
        }
        sfree(&vx); sfree(&vy); sfree(&vz);
    }
    sa(&d, "((%s)*(%s)+(%s)*(%s)+(%s))/(%s)", GX.s, Lx.s, GY.s, Ly.s, Lz.s, len.s);
    Str k = {0};
    sa(&k, "max(0,(pow(max(0.01,2*(%s)/(%s)-(%s)),%.9g*8+4)*%.9g*0.5+(%s)*(0.6-%.9g*0.2))*%.9g*8*(%s)+2*%.9g)",
       d.s, len.s, Lz.s, shininess, shininess, d.s, shininess, intensity, reach.s, ambience);
    sa(f, ",format=rgba,geq=r='min(r(X,Y)*(%s),alpha(X,Y))'"
          ":g='min(g(X,Y)*(%s),alpha(X,Y))'"
          ":b='min(b(X,Y)*(%s),alpha(X,Y))':a='alpha(X,Y)'", k.s, k.s, k.s);
    sfree(&GX); sfree(&GY); sfree(&len); sfree(&d); sfree(&Lx); sfree(&Ly); sfree(&Lz);
    sfree(&far); sfree(&reach); sfree(&k);
}

/* The Color Corrector (Secondary) mask as a geq expression, for its Alpha control. */
static void fx_sec_mask_expr(Str *out, const Fx *f)
{
    const double *p = f->p;
    ExprProg ep;
    memset(&ep, 0, sizeof ep);
    int y = ep_assign(&ep, "(0.299*r(X,Y)+0.587*g(X,Y)+0.114*b(X,Y))/255");
    int u = -1, v = -1, ch = -1;
    if (p[4] || p[8]) {
        u = ep_assign(&ep, "0.492111*(b(X,Y)/255-ld(%d))", y);
        v = ep_assign(&ep, "0.877283*(r(X,Y)/255-ld(%d))", y);
        ch = ep_assign(&ep, "hypot(ld(%d),ld(%d))", u, v);
    }
    int e = ep_assign(&ep, "1");
    if (p[0]) {
        int rr;
        if (p[3] > 0)
            rr = ep_assign(&ep, "clip(1-max(%.12g-clip(ld(%d),0,1),clip(ld(%d),0,1)-%.12g)/%.12g,0,1)",
                           p[1], y, y, p[2], p[3]);
        else
            rr = ep_assign(&ep, "if(gt(max(%.12g-clip(ld(%d),0,1),clip(ld(%d),0,1)-%.12g),0),0,1)",
                           p[1], y, y, p[2]);
        ep_set(&ep, rr, "ld(%d)*ld(%d)*(3-2*ld(%d))", rr, rr, rr);
        ep_set(&ep, e, "ld(%d)*ld(%d)", e, rr);
        ep_free(&ep, rr);
    }
    if (p[4]) {
        Str satv = {0};
        sa(&satv, "min(ld(%d),%.12g)", ch, 162.0 / 255.0);
        int rr;
        if (p[7] > 0)
            rr = ep_assign(&ep, "clip(1-max(%.12g-(%s),(%s)-%.12g)/%.12g,0,1)",
                           p[5], satv.s, satv.s, p[6], p[7]);
        else
            rr = ep_assign(&ep, "if(gt(max(%.12g-(%s),(%s)-%.12g),0),0,1)",
                           p[5], satv.s, satv.s, p[6]);
        sfree(&satv);
        ep_set(&ep, rr, "ld(%d)*ld(%d)*(3-2*ld(%d))", rr, rr, rr);
        ep_set(&ep, e, "ld(%d)*ld(%d)", e, rr);
        ep_free(&ep, rr);
    }
    if (p[8]) {
        int h = ep_assign(&ep, "if(lt(ld(%d),1e-6),0,atan2(ld(%d),ld(%d))*57.29577951308232)",
                          ch, v, u);
        int d = ep_assign(&ep, "abs((ld(%d)-%.12g+180)-360*floor((ld(%d)-%.12g+180)/360)-180)",
                          h, p[9], h, p[9]);
        int rr;
        if (p[11] > 0)
            rr = ep_assign(&ep, "clip(1-max(ld(%d)-%.12g,0)/%.12g,0,1)", d, p[10], p[11]);
        else
            rr = ep_assign(&ep, "if(gt(ld(%d),%.12g),0,1)", d, p[10]);
        ep_set(&ep, e, "ld(%d)*ld(%d)", e, rr);
        ep_free(&ep, rr);
        ep_free(&ep, d);
        ep_free(&ep, h);
    }
    if (u >= 0) ep_free(&ep, u);
    if (v >= 0) ep_free(&ep, v);
    if (ch >= 0) ep_free(&ep, ch);
    if (p[12] > 0.5) ep_set(&ep, e, "1-ld(%d)*ld(%d)", e, e);
    else ep_set(&ep, e, "ld(%d)*ld(%d)", e, e);
    ep_finish(&ep, e, out);
    ep_free(&ep, e);
}

static void effects(Str *f, Project *P, Clip *c, int w, int h, const char *workdir, int lbl, double tofs, long N)
{
    int idx = 0;
    double ptofs = tofs + (c->has_fxspan ? c->fx_off : 0.0);
    double plen = c->has_fxspan ? c->fx_dur : c->len;
    for (int i = 0; i < c->nfx; ) {
        if (fx_is_point(&c->fx[i])) {
            int j = i;
            while (j < c->nfx && fx_is_point(&c->fx[j])) j++;
            int tween = 0;
            for (int k = i; k < j; k++) if (c->fx[k].tween) tween = 1;
            if (!tween) {
                char path[2400];
                if (fx_write_lut(workdir, &c->fx[i], j - i, path, sizeof path)) {
                    sa(f, ",format=rgba,lut3d=file=");
                    fesc(f, path);
                    sa(f, ":interp=tetrahedral");
                }
            } else {
                long nf = N > 0 ? N : lround(c->len * P->fps);
                int nfx_run = j - i;
                Fx *run = malloc(sizeof(Fx) * (size_t)nfx_run);
                int wrote = 0;
                if (run) {
                    for (long n = 0; n < nf; n++) {
                        double t = ptofs + (double)n / P->fps;
                        double u = plen > 1e-9 ? fx_clamp(t / plen, 0, 1) : 1.0;
                        for (int k = 0; k < nfx_run; k++) {
                            run[k] = c->fx[i + k];
                            if (run[k].tween) {
                                for (int q = 0; q < FX_MAXP; q++)
                                    run[k].p[q] = c->fx[i + k].p[q] +
                                        (c->fx[i + k].p2[q] - c->fx[i + k].p[q]) * u;
                                run[k].tween = 0;
                            }
                        }
                        char path[2400];
                        if (fx_write_lut(workdir, run, nfx_run, path, sizeof path)) {
                            if (!wrote) { sa(f, ",format=rgba"); wrote = 1; }
                            sa(f, ",lut3d=file=");
                            fesc(f, path);
                            sa(f, ":interp=tetrahedral:enable='eq(n,%ld)'", n);
                        }
                    }
                    free(run);
                }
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
            fx_geq_tv(f, e, w, h, P->fps, tofs, lbl, idx, ptofs, plen);
            break;
        case FXE_WAVEV: {
            sa(f, "[%s];nullsrc=s=%dx%d:r=%g,format=gray16le,geq=lum='X'[%s];", l1, w, h, P->fps, l2);
            sa(f, "nullsrc=s=%dx%d:r=%g,format=gray16le,geq=lum='Y+%.6f*sin(2*PI*1.5*X/%d+(T+%.6f)*8)+"
                  "%.6f*sin(2*PI*3.0*X/%d-(T+%.6f)*5)'[%s];", w, h, P->fps,
               h * 0.035 / 0.9, w, tofs, h / 60.0, w, tofs, l3);
            sa(f, "[%s][%s][%s]remap=fill=black:format=color", l1, l2, l3);
            break;
        }
        case FXE_RIPPLE:
            fx_geq_ripple(f, e, tofs);
            break;
        case FXE_WARPWAVES:
            fx_geq_warpwaves(f, e, w, h, tofs);
            break;
        case FXE_BCCBULGE:
            fx_geq_bccbulge(f, e, w, h);
            break;
        case FXE_LUTFILTER: {
            char lp[2400];
            if (!lut_resolve_file(P, e->path, workdir, lp, sizeof lp)) break;
            const char *itp = e->ip[0] == 1 ? "tetrahedral" : "trilinear";
            double gain = fx_clamp(e->p[0], 0, 1);
            if (gain <= 0) break;
            if (gain < 0.999) {
                sa(f, ",format=rgba,split[%s][%s];", l2, l3);
                sa(f, "[%s]lut3d=file=", l3); fesc(f, lp);
                sa(f, ":interp=%s[%s];", itp, l3);
                sa(f, "[%s][%s]blend=all_mode=normal:all_opacity=%.5f,format=rgba", l2, l3, gain);
            } else {
                sa(f, ",format=rgba,lut3d=file="); fesc(f, lp);
                sa(f, ":interp=%s", itp);
            }
            break;
        }
        case FXE_PINCH: {
            double a1 = e->tween ? e->p2[0] : e->p[0];
            if (fabs(e->p[0]) <= 0.0001 && fabs(a1) <= 0.0001) break;
            fx_geq_pinch(f, e, w, h, tofs, ptofs, plen);
            break;
        }
        case FXE_SPHERIZE: {
            double a1 = e->tween ? e->p2[0] : e->p[0];
            if (fabs(e->p[0]) <= 0.0001 && fabs(a1) <= 0.0001) break;
            fx_geq_spherize(f, e, w, h, tofs, ptofs, plen);
            break;
        }
        case FXE_SWIRL: {
            double a1 = e->tween ? e->p2[0] : e->p[0];
            if (fabs(e->p[0]) <= 0.0001 && fabs(a1) <= 0.0001) break;
            fx_geq_swirl(f, e, w, h, tofs, ptofs, plen);
            break;
        }
        case FXE_WAVE: {
            int flat = fx_wave_flat(e);
            if (flat && e->tween) {
                Fx z = *e;
                for (int k = 0; k < 8; k++) z.p[k] = e->p2[k];
                flat = fx_wave_flat(&z);
            }
            if (flat) break;
            fx_geq_wave(f, e, w, h, tofs, ptofs, plen);
            break;
        }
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
            /* VEGAS Unsharp Mask (SandBox 0.2.6): Gaussian reach by its measured
             * sigma, then the difference added where it clears the threshold. */
            double a = fx_clamp(e->p[0], -10, 10), rad = fx_clamp(e->p[1], 0, 1);
            double th = fx_clamp(e->p[2], 0, 1);
            double reach = rad * fmax(w, h);
            if (fabs(a) < 1e-9 || reach <= 1e-6 || th >= 0.998) break;
            double sigma = fmax(0.6, (fabs(reach) + 1.5) / sqrt(2.0 * log(255.0)));
            char u0[48], u1[48], u2[48];
            fx_label(u0, sizeof u0, lbl, idx, "u0");
            fx_label(u1, sizeof u1, lbl, idx, "u1");
            fx_label(u2, sizeof u2, lbl, idx, "u2");
            sa(f, ",format=yuva444p16le,split[%s][%s];[%s]gblur=sigma=%.6f[%s];"
                  "[%s][%s]blend=all_expr='if(lte(abs(A+(A-B)*%.9g-B),%.9g),A,clip(A+(A-B)*%.9g,0,65535))':shortest=1",
               u0, u1, u1, sigma, u2, u0, u2, a, th * 65535.0, a);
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
            if (e->ip[0]) {
                double grain = fx_clamp(e->p[0], 0, 1), tint = fx_clamp(e->p[1], 0, 1);
                double cols[3] = { fx_clamp(e->p[2], 0, 1), fx_clamp(e->p[3], 0, 1), fx_clamp(e->p[4], 0, 1) };
                int gray = e->p[5] != 0;
                double gain = 1.0;
                double scale = gain * (1.0 - tint);
                double weight = scale * grain;
                double off[3];
                for (int k = 0; k < 3; k++)
                    off[k] = 255.0 * (gain * tint * cols[k] - scale * grain * 0.5);
                sa(f, ",format=rgba");
                if (gray) {
                    const double a = 1.0 / 3.0;
                    sa(f, ",colorchannelmixer=rr=%.9g:rg=%.9g:rb=%.9g:gr=%.9g:gg=%.9g:gb=%.9g:br=%.9g:bg=%.9g:bb=%.9g",
                       a, a, a, a, a, a, a, a, a);
                }
                if (grain <= 1e-9) {
                    sa(f, ",lutrgb=r='clip(val*%.12g+%.12g,0,255)':g='clip(val*%.12g+%.12g,0,255)'"
                          ":b='clip(val*%.12g+%.12g,0,255)'",
                       scale, off[0], scale, off[1], scale, off[2]);
                    break;
                }
                char a[48], b[48];
                fx_label(a, sizeof a, lbl, idx, "f2s");
                fx_label(b, sizeof b, lbl, idx, "f2h");
                sa(f, ",format=gbrap[%s];", a);
                Str hx = {0};
                film_hash_expr(&hx, tofs);
                sa(f, "nullsrc=s=%dx%d:r=%g,format=gray,geq=lum='%s',format=gbrap[%s];",
                   w, h, P->fps, hx.s, b);
                sfree(&hx);
                /* gbrap plane order: G, B, R, A */
                sa(f, "[%s][%s]blend=c0_expr='A*%.12g+B*%.12g+%.6f':c1_expr='A*%.12g+B*%.12g+%.6f'"
                      ":c2_expr='A*%.12g+B*%.12g+%.6f':c3_expr='A',format=rgba",
                   a, b, scale, weight, off[1], scale, weight, off[2], scale, weight, off[0]);
                break;
            }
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
        case FXE_NEWSPRINT:
            fx_geq_newsprint(f, e, w, h, lbl, idx);
            break;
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
        case FXE_BORDER:
            fx_geq_border(f, e, w, h);
            break;
        case FXE_BUMPMAP: {
            if (e->p[0] <= 0 && e->p[2] <= 0) break;
            fx_geq_bump(f, e, w, h);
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
        case FXE_LENSFLARE:
            fx_geq_lensflare(f, e, w, h);
            break;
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
        case FXE_SECCC: {
            Str m = {0};
            fx_sec_mask_expr(&m, e);
            sa(f, ",format=rgba,geq=r='r(X,Y)':g='g(X,Y)':b='b(X,Y)'"
                  ":a='clip(alpha(X,Y)*(1+(%s)*(%.12g-1)),0,255)'", m.s, e->p[22]);
            sfree(&m);
            char path[2400];
            if (fx_write_lut(workdir, e, 1, path, sizeof path)) {
                sa(f, ",format=rgba,lut3d=file=");
                fesc(f, path);
                sa(f, ":interp=tetrahedral");
            }
            break;
        }
        case FXE_THRESHOLD: {
            double t = e->p[0] * 255.0;
            sa(f, ",format=rgba,lutrgb=r='gte(val,%.12g)*255':g='gte(val,%.12g)*255'"
                  ":b='gte(val,%.12g)*255':a='val'", t, t, t);
            break;
        }
        case FXE_BRICON: {
            double k = fx_bricon_slope(e), center = e->p[2];
            double b = center + (e->p[0] - center) * k;
            if (fabs(k - 1) < 1e-12 && fabs(b) < 1e-12) break;
            sa(f, ",format=rgba,lutrgb=r='clip(val*%.12g+(%.12g)*255,0,255)'"
                  ":g='clip(val*%.12g+(%.12g)*255,0,255)'"
                  ":b='clip(val*%.12g+(%.12g)*255,0,255)':a='val'",
               k, b, k, b, k, b);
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
            char ap[2400], wp[2400], rp[2400];
            if (!fx_cookie_masks(workdir, w, h, e, ap, wp, rp, sizeof ap)) break;
            char la[48], lc[48], lw[48], lm[48], aa[48];
            fx_label(la, sizeof la, lbl, idx, "a");
            fx_label(lc, sizeof lc, lbl, idx, "c");
            fx_label(lw, sizeof lw, lbl, idx, "w");
            fx_label(lm, sizeof lm, lbl, idx, "m");
            fx_label(aa, sizeof aa, lbl, idx, "z");
            sa(f, ",format=rgb24[%s];", la);
            sa(f, "color=c=0x%02x%02x%02x:s=%dx%d:r=%g,format=rgb24[%s];",
               (int)lround(fx_clamp(e->p[7], 0, 1) * 255), (int)lround(fx_clamp(e->p[8], 0, 1) * 255),
               (int)lround(fx_clamp(e->p[9], 0, 1) * 255), w, h, P->fps, lc);
            sa(f, "movie="); fesc(f, wp);
            sa(f, ",loop=loop=-1:size=1,setpts=N/%g/TB,format=rgb24[%s];", P->fps, lw);
            sa(f, "[%s][%s][%s]maskedmerge,format=rgb24[%s];", la, lc, lw, lm);
            sa(f, "movie="); fesc(f, ap);
            sa(f, ",loop=loop=-1:size=1,setpts=N/%g/TB,format=gray[%s];", P->fps, aa);
            sa(f, "[%s][%s]alphamerge", lm, aa);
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
/* The source range a clip is held to: its subclip, or the whole file when Loop is off. */
static int clip_range(Project *P, const Clip *c, int media, double *s0, double *len)
{
    if (c->has_sub && c->sub_len > 1e-9) {
        *s0 = c->sub_start > 0 ? c->sub_start : 0.0;
        *len = c->sub_len;
        return 1;
    }
    if (!c->loop && media >= 0 && media < P->nm && P->m[media].dur > 0) {
        *s0 = 0.0;
        *len = P->m[media].dur;
        return 1;
    }
    return 0;
}

static void video_chain(Str *f, Project *P, const Opt *o, Clip *c, double in, double ln, long R, long N,
                        double skip, int *outw, int *outh, int *ox, int *oy, int lbl, const char *workdir)
{
    double rx = (double)o->W / P->W, ry = (double)o->H / P->H, fps = P->fps;
    double fx_tofs = skip;
    for (int k = 0; k < c->nfx; k++)
        if (c->fx[k].tween) {
            fx_tofs += (double)lround(c->start * fps) / fps - c->start;
            break;
        }
    int RW = even((c->w ? c->w : P->W) * rx), RH = even((c->h ? c->h : P->H) * ry);
    int Sw, Sh;
    double rs0, rlen;
    int ranged = clip_range(P, c, c->media, &rs0, &rlen);
    if (ranged) {
        double s0 = rs0, Ls = rlen;
        double rate = c->speed > 0 ? c->speed : 1.0;
        double origin = o->shared ? 0.0 : s0;
        double tw = Ls / rate;
        sa(f, "trim=start=%.9f:end=%.9f,setpts=PTS-STARTPTS,setpts=PTS/%.9f,fps=%g:start_time=0",
           s0 - origin, s0 + Ls - origin, rate, fps);
        double q = c->reverse ? c->in + (c->len - skip - ln) * rate : c->in + skip * rate;
        if (c->loop) {
            long nrep = (long)ceill(tw * fps - 1e-4);
            if (nrep < 1) nrep = 1;
            double phase = mod_pos(q - s0, Ls) / rate;
            long pf = (long)floor(phase * fps + 1e-4);
            if (pf < 0) pf = 0;
            if (pf >= nrep) pf %= nrep;
            sa(f, ",loop=loop=-1:size=%ld:start=0,trim=start_frame=%ld:end_frame=%ld,setpts=PTS-STARTPTS",
               nrep, pf, pf + N);
        } else {
            double t0 = (q - s0) / rate;
            double tend = t0 + (double)N / fps;
            double pad_s = t0 < 0 ? -t0 + 2.0 / fps : 0.0;
            double pad_e = tend > tw ? tend - tw + 2.0 / fps : 2.0 / fps;
            sa(f, ",tpad=start_mode=clone:start_duration=%.9f:stop_mode=clone:stop_duration=%.9f", pad_s, pad_e);
            sa(f, ",trim=start=%.9f:duration=%.9f,setpts=PTS-STARTPTS,trim=end_frame=%ld",
               t0 + pad_s, (double)N / fps + 2.0 / fps, N);
        }
        if (c->undersample > 0 && c->undersample < 1)
            sa(f, ",fps=%.8f:start_time=0,fps=%g:start_time=0,trim=end_frame=%ld", fps * c->undersample, fps, N);
        if (c->reverse) sa(f, ",reverse");
    } else {
        /* Start from this piece's first kept frame, not from the file's absolute timestamp: some
         * files start their video a frame or more after zero, and subtracting the in-point as a
         * decimal made setpts land just below a frame boundary (ffmpeg floors it), which opened
         * a one-frame hole at cuts and made clips flash black. Exactly N frames are kept. */
        sa(f, "trim=start=%.6f:duration=%.6f,setpts=(PTS-STARTPTS)/%.6f", in, (ln + 2.0 / fps) * c->speed, c->speed);
        if (c->undersample > 0 && c->undersample < 1)
            sa(f, ",fps=%.8f:start_time=0,fps=%g:start_time=0,trim=end_frame=%ld", fps * c->undersample, fps, N);
        else
            sa(f, ",fps=%g:start_time=0,trim=end_frame=%ld", fps, N);
        if (c->reverse) sa(f, ",reverse");
    }
    if (c->reduce_interlace)
        sa(f, ",format=rgba,convolution=0m='0 1 0 0 2 0 0 1 0':1m='0 1 0 0 2 0 0 1 0':"
              "2m='0 1 0 0 2 0 0 1 0':3m='0 0 0 0 1 0 0 0 0':0rdiv=4:1rdiv=4:2rdiv=4:"
              "0bias=0:1bias=0:2bias=0");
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
                effects(f, P, c, Sw, Sh, workdir, lbl, fx_tofs, N);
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
    effects(f, P, c, Sw, Sh, workdir, lbl, fx_tofs, N);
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
                if (c->kind != K_AUDIO || c->mute || !cut(c, t0, t1, &rel, &in, &ln, &skip)) continue;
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
            double vs0, vlen;
            if (clip_range(P, c, c->media, &vs0, &vlen)) {
                if (o->shared) sa(f, "[v%d_%d]", c->media, vseen[c->media]++);
                else {
                    sa(f, "[%d:v]", add_input(P, o, ins, nins, c->media, vs0, vlen + 0.25));
                    in = 0;
                }
            } else {
                /* An in-point past the end of the file means "looped": wrap it into the file, or the
                 * looping input would be decoded over and over just to get there. */
                if (P->m[c->media].dur > 0 && in >= P->m[c->media].dur) in = fmod(in, P->m[c->media].dur);
                if (o->shared) sa(f, "[v%d_%d]", c->media, vseen[c->media]++);
                else {   /* its own input, already at the in-point */
                    sa(f, "[%d:v]", add_input(P, o, ins, nins, c->media, in, (N + 2) / fps * c->speed));
                    in = 0;
                }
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
            effects(f, P, c, w, h, workdir, L, 0, N);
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
            effects(f, P, c, W, H, workdir, L, 0, N);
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
        effects(f, P, &gc, W, H, workdir, 9000, 0, 0);
    }
    sa(f, "[vout]");

    /* sound */
    if (audio) {
        sa(f, ";\n");
        int na = 0;
        for (int i = 0; i < P->nc; i++) {
            Clip *c = &P->c[i];
            if (c->kind != K_AUDIO || c->mute || !cut(c, t0, t1, &rel, &in, &ln, &skip)) continue;
            int am = audio_media_of(c);
            double as0, alen;
            if (clip_range(P, c, am, &as0, &alen)) {
                double s0 = as0, Ls = alen;
                double rate = c->speed > 0 ? c->speed : 1.0;
                if (o->shared) sa(f, "[a%d_%d]", am, aseen[am]++);
                else { sa(f, "[%d:a]", add_input(P, o, ins, nins, am, s0, Ls + 0.25)); in = 0; }
                double origin = o->shared ? 0.0 : s0;
                sa(f, "atrim=start=%.9f:end=%.9f,asetpts=PTS-STARTPTS,aresample=%d,"
                      "aformat=sample_fmts=fltp:channel_layouts=stereo",
                   s0 - origin, s0 + Ls - origin, P->ar);
                double q = c->reverse ? c->in + (c->len - skip - ln) * rate : c->in + skip * rate;
                double dur = ln * rate;
                if (c->loop) {
                    long nsamp = llround(Ls * P->ar);
                    if (nsamp < 1) nsamp = 1;
                    double phase = mod_pos(q - s0, Ls);
                    sa(f, ",aloop=loop=-1:size=%ld:start=0,atrim=start=%.9f:duration=%.9f,asetpts=PTS-STARTPTS",
                       nsamp, phase, dur);
                } else {
                    double qe = q + dur, a = fmax(q, s0), b = fmin(qe, s0 + Ls);
                    if (b > a) {
                        sa(f, ",atrim=start=%.9f:end=%.9f,asetpts=PTS-STARTPTS", a - s0, b - s0);
                        double lead = a > q ? a - q : 0.0, tail = qe > b ? qe - b : 0.0;
                        if (lead > 1e-9) sa(f, ",adelay=delays=%.9fS:all=1", lead);
                        if (tail > 1e-9) sa(f, ",apad=pad_dur=%.9f", tail);
                        sa(f, ",atrim=duration=%.9f,asetpts=PTS-STARTPTS", dur);
                    } else {
                        sa(f, ",atrim=start=0:end=%.9f,asetpts=PTS-STARTPTS,volume=0,"
                              "apad=pad_dur=%.9f,atrim=duration=%.9f,asetpts=PTS-STARTPTS",
                           1.0 / P->ar, dur, dur);
                    }
                }
            } else {
                if (c->reverse) {
                    in = c->in + c->len * c->speed - (skip + ln) * c->speed;
                    if (in < 0) in = 0;
                }
                if (P->m[am].dur > 0 && in >= P->m[am].dur) in = fmod(in, P->m[am].dur);
                if (o->shared) sa(f, "[a%d_%d]", am, aseen[am]++);
                else { sa(f, "[%d:a]", add_input(P, o, ins, nins, am, in, ln * c->speed)); in = 0; }
                sa(f, "atrim=start=%.6f:duration=%.6f,asetpts=PTS-STARTPTS,aresample=%d,"
                      "aformat=sample_fmts=fltp:channel_layouts=stereo", in, ln * c->speed, P->ar);
            }
            if (c->reverse) sa(f, ",areverse");
            int tape = c->stretch == 4;
            if (tape) {
                if (fabs(c->speed - 1) > 1e-6)
                    sa(f, ",asetrate=%.3f,aresample=%d", P->ar * c->speed, P->ar);
            } else if (fabs(c->speed - 1) > 1e-6) {
                const char *form = c->formants && c->stretch <= 2 ? ":formant=preserved" : "";
                if (P->rubberband && c->stretch == 1) sa(f, ",rubberband=tempo=%.8f:window=long%s", c->speed, form);
                else if (P->rubberband && c->stretch == 2) sa(f, ",rubberband=tempo=%.8f:window=short%s", c->speed, form);
                else if (P->rubberband && c->stretch == 3) sa(f, ",rubberband=tempo=%.8f:window=short:transients=smooth", c->speed);
                else atempo(f, c->speed);
            }
            double track_pitch = (c->track >= 1 && c->track <= 512) ? P->track_pitch[c->track - 1] : 0;
            double event_pitch = c->pitch;
            if (c->npitchk > 1) event_pitch = audio_key_at(c->pitch_t, c->pitch_v, c->npitchk, skip + ln * 0.5);
            double pitch_val = (tape ? 0.0 : event_pitch) + track_pitch;
            int pitch_commands = c->npitchk > 1 && !tape;
            char pitch_file[PATH_MAX] = "";
            if (pitch_commands) {
                snprintf(pitch_file, sizeof pitch_file, "%s/pitch_%d_%.6f.cmd", workdir, c->line, t0);
                FILE *pf = fopen(pitch_file, "w");
                if (!pf) pitch_commands = 0;
                else {
                    double r0 = pow(2, (audio_key_at(c->pitch_t, c->pitch_v, c->npitchk, skip) + track_pitch) / 12);
                    for (double kt = 0; kt <= ln + 1e-9; kt += 0.02) {
                        double pv = audio_key_at(c->pitch_t, c->pitch_v, c->npitchk, skip + kt) + track_pitch;
                        fprintf(pf, "%.6f [enter] rubberband@rb%d pitch %.9f;\n", kt, c->line, pow(2, pv / 12));
                    }
                    fclose(pf);
                    sa(f, ",asendcmd=f="); fesc(f, pitch_file);
                    sa(f, ",rubberband@rb%d=pitch=%.9f%s", c->line, r0, c->formants ? ":formant=preserved" : "");
                }
            }
            if (!pitch_commands && fabs(pitch_val) > 1e-9) {
                double r = pow(2, pitch_val / 12);
                if (P->rubberband) sa(f, ",rubberband=pitch=%.8f%s", r, c->formants && !tape ? ":formant=preserved" : "");
                else { sa(f, ",asetrate=%.3f,aresample=%d", P->ar * r, P->ar); atempo(f, 1 / r); }
            }
            int track_inv = (c->track >= 1 && c->track <= 512) ? P->track_invert[c->track - 1] : 0;
            if (c->invert_phase != track_inv) sa(f, ",volume=-1");
            if (c->channels == 1) sa(f, ",pan=stereo|c0=c0|c1=c0");
            else if (c->channels == 2) sa(f, ",pan=stereo|c0=c1|c1=c1");
            else if (c->channels == 3) sa(f, ",pan=stereo|c0=0.5*c0+0.5*c1|c1=0.5*c0+0.5*c1");
            else if (c->channels == 4) sa(f, ",pan=stereo|c0=c1|c1=c0");
            if (c->nvolk > 1) {
                Str ve = {0};
                audio_vol_expr(&ve, c, skip);
                sa(f, ",volume=eval=frame:volume='%s'", ve.s);
                sfree(&ve);
            } else {
                double gv = c->vol * c->normalize;
                if (fabs(gv - 1) > 1e-9) sa(f, ",volume=%.6f", gv);
            }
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
    for (int i = 0; i < P->nc; i++) if (P->c[i].kind != K_AUDIO && !P->c[i].mute) v[(*n)++] = &P->c[i];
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

/* ------------------------------------------------------- multipitch support */

static void mp_cleanup(Opt *o)
{
    if (!o->mpdir[0]) return;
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
static const char *G_VEVENT = "fc2b3bcf-7985-11d2-8711-00c04f8edb8a";
static const char *G_TRACK_AUDIO_FX = "f79298f4-5695-4b17-9ddb-19a0912d39f3";
static const char *G_TRACK_AUDIO_FX_ITEM = "69d46c25-7f0b-11d2-8717-00c04f8edb8a";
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
#define VFX_VBAL FXE_VBAL
#define VFX_VSAT FXE_VSAT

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
    VLegacyAnim *lanim;              /* legacy DXT effect keyframes */
    double amount, hue, sat, lum, bright, contrast, bcenter, a, b;
    int invert; double desat;
    double angle, cx, cy;
    float mtx[12];
    int nstops;
    double stop_pos[9], stop_rgb[9][3], stop_a[9];
    int ncurve[4], curve_hok[4];
    float curve_x[4][16], curve_y[4][16];
    float curve_ix[4][16], curve_iy[4][16], curve_ox[4][16], curve_oy[4][16];
    double prm[24];
    int ip[4];
    char path[2048];                 /* OFX LUT Filter .cube path */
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

typedef struct VTake { double offset, remain; long media_id; int reversed; char name[512]; } VTake;

typedef struct {
    int track, kind;                     /* kind: 0 audio, 1 video, 2 other */
    double start, length, offset, rate, pitch;
    double fade_in, fade_out;
    int fade_in_curve, fade_out_curve;
    double level;                        /* event opacity / audio gain (1 = 100%) */
    int reversed;                        /* Vegas reversed subclip */
    double normalize;                    /* Vegas Normalize gain (0 = off) */
    double afx_pitch; int has_afx_pitch, afx_preserve; /* Sony Pitch Shift plug-in */
    int has_pitch, has_mid, gen;         /* gen: index into gens, or -1 */
    long media_id;
    double take_remain;                  /* raw take remaining length */
    int active_take;
    struct VTake *takes; int ntakes;
    char name[512];                      /* source name; after import: the file path */
    char orig[512];
    int has_sub, sub_reverse;
    double sub_start, sub_len;
    int channels;                        /* 0 both, 1 left, 2 right, 3 combine, 4 swap */
    int has_audio_props, audio_method, audio_flags, invert_phase;
    unsigned video_flags;
    double undersample;                  /* 0 or 1 = full rate */
    int reduce_interlace;
    VKey *pc; int npc, pcw, pch;
    VFx *fx; int nfx;
    VFx *fx_end; /* parallel end-state effects for tweened clips */
    double fx_off, fx_dur; int has_fxspan;
    int seq;                             /* file order, for stable sorts */
    int split_pc;                        /* pc was sampled for a keyframe segment */
    int trackfx_done;                    /* track effects were sampled into fx[] */
} VEv;

typedef struct { long id; char path[2048]; char parent[2048]; char stem[512];
                 int has_sub, sub_reverse; double sub_start, sub_len; } VMediaRec;
typedef struct { int track; char plugin[40], name[128]; unsigned words[2]; int unread, bypass;
                 int has_pitch; double pitch; int preserve; } VAudioTrackFx;

typedef struct { int has, shadow; double x, y, w, h, sh_dx, sh_dy, sh_blur, sh_op; } VTm;
typedef struct { int has; unsigned a; int b; int plug; double level; int level_has; double avolume; int avolume_has;
                 int invert_has, invert; } VComp;

typedef struct {
    const uint8_t *d; size_t n;
    double tu;
    VEv *ev; int nev;
    VTm tm[512]; VComp comp[512];
    VFx *tfx[512]; int ntfx[512];          /* track-level video effects */
    VGen *gen; int ngen;
    char (*mname)[512]; char (*mpath)[2048]; int nmedia;
    VMediaRec *vmedia; int nvmedia;
    VAudioTrackFx *tafx; int ntafx;
    int proj_w, proj_h; double proj_fps;
    uint32_t proj_version, proj_pixfmt; int video_levels;
    /* walking state */
    int cur; size_t scope_lo, scope_hi; int have_scope;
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
    v->amount = 1; v->sat = 1; v->lum = 1; v->bcenter = 0.5;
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

static void vfx_set_field(VFx *v, int field, double x)
{
    if (field >= VKF_P0 && field < VKF_P0 + VKF_MAXP) {
        v->prm[field - VKF_P0] = x;
        return;
    }
    switch (field) {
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
    case VKF_BCENTER: v->bcenter = x; break;
    case VKF_A: v->a = x; break;
    case VKF_B: v->b = x; break;
    case VKF_DESAT: v->desat = x; break;
    }
}

static double vfx_get_field(const VFx *v, int field)
{
    if (field >= VKF_P0 && field < VKF_P0 + VKF_MAXP)
        return v->prm[field - VKF_P0];
    switch (field) {
    case VKF_AMOUNT: return v->amount;
    case VKF_AMOUNT1: return v->prm[1];
    case VKF_ANGLE: return v->angle;
    case VKF_HUE: return v->hue;
    case VKF_SAT: return v->sat;
    case VKF_LUM: return v->lum;
    case VKF_CX: return v->cx;
    case VKF_CY: return v->cy;
    case VKF_BRIGHT: return v->bright;
    case VKF_CONTRAST: return v->contrast;
    case VKF_BCENTER: return v->bcenter;
    case VKF_A: return v->a;
    case VKF_B: return v->b;
    case VKF_DESAT: return v->desat;
    }
    return 0;
}

static void vfx_apply_key(VFx *v, const VFxKey *k, double t)
{
    vfx_set_field(v, k->field, vfx_key_at(k, t));
}

static double vfx_track_at(const VFxTrack *k, double t_sec)
{
    if (!k || k->n <= 0) return 0;
    double f = g_key_fps > 1e-6 ? g_key_fps : 25.0;
    double t = t_sec * f;
    if (t <= k->t[0]) return k->v[0];
    if (t >= k->t[k->n - 1]) return k->v[k->n - 1];
    int i = 0;
    while (i + 1 < k->n && k->t[i + 1] < t) i++;
    double d = k->t[i + 1] - k->t[i];
    return d < 1e-9 ? k->v[i + 1] : k->v[i] + (k->v[i + 1] - k->v[i]) * ((t - k->t[i]) / d);
}

static void vfx_apply_legacy_anim(VFx *v, const VLegacyAnim *a, double t_sec)
{
    if (!v || !a) return;
    for (int i = 0; i < a->nk; i++)
        vfx_set_field(v, a->k[i].field, vfx_track_at(&a->k[i], t_sec));
}

static double vfx_rel_change(double a, double b)
{
    if (!isfinite(a) || !isfinite(b)) return 0;
    double d = fabs(b - a), m = fmax(1.0, fmax(fabs(a), fabs(b)));
    return d / m;
}

/* Largest relative parameter movement between t0 and t1 (seconds, relative to the event). */
static double vfx_anim_change(const VFx *fx, double t0, double t1)
{
    double m = 0;
    for (int q = 0; q < fx->nkey; q++) {
        double a = vfx_key_at(&fx->key[q], t0), b = vfx_key_at(&fx->key[q], t1);
        m = fmax(m, vfx_rel_change(a, b));
    }
    if (fx->lanim) {
        const VLegacyAnim *la = fx->lanim;
        for (int i = 0; i < la->nk; i++) {
            double a = vfx_track_at(&la->k[i], t0), b = vfx_track_at(&la->k[i], t1);
            m = fmax(m, vfx_rel_change(a, b));
        }
    }
    if (fx->anim) {
        const VfxAnim *a = fx->anim;
        for (int i = 0; i < a->np; i++)
            if (a->ps[i].nk > 1) {
                double x = vfx_param_at(&a->ps[i], t0), y = vfx_param_at(&a->ps[i], t1);
                m = fmax(m, vfx_rel_change(x, y));
            }
    }
    return m;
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

typedef struct { uint32_t t; const uint8_t *p; uint32_t len; } DxtRec;

/* Legacy effects store one parameter block per keyframe.  Each record is a 0x1c header:
 * u32 tag, u32 time in 100 ns ticks, four zero fields, u32 size, then the block. */
static int dxt_records(const uint8_t *b, size_t bl, DxtRec *out, int max)
{
    size_t q = dxt_param_off(b, bl);
    if (!q || q > bl) return 0;
    size_t k = q + 8;
    int found = 0;
    for (; k + 0x1c <= bl; k += 4) {
        if (rd32(b + k) != 0x1c) continue;
        uint32_t S = rd32(b + k + 0x18);
        if ((S == k - q || (k - q < 32 && S >= 8 && S <= 64)) && k + 0x1c + S <= bl) {
            found = 1;
            break;
        }
    }
    if (!found) return 0;
    int n = 0;
    while (n < max && k + 0x1c <= bl && rd32(b + k) == 0x1c) {
        uint32_t S = rd32(b + k + 0x18);
        if (S < 8 || k + 0x1c + (size_t)S > bl) break;
        out[n].t = rd32(b + k + 4);
        out[n].p = b + k + 0x1c;
        out[n].len = S;
        n++;
        k += 0x1c + (size_t)S;
    }
    return n;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void parse_vfx_one(const uint8_t *b, size_t bl, VFx *v);
static int g_parsing_dxt_record;

/* Re-parse the plugin with one particular legacy parameter block. */
static int parse_dxt_record(const uint8_t *b, size_t bl, const uint8_t *pq, uint32_t pl, VFx *out)
{
    size_t q = dxt_param_off(b, bl);
    if (!q || !pq || pl < 8) return 0;
    size_t nb = q + (size_t)pl + 0x1c + (size_t)pl;
    uint8_t *buf = malloc(nb);
    if (!buf) return 0;
    memcpy(buf, b, q);
    memcpy(buf + q, pq, pl);
    memset(buf + q + pl, 0, 0x1c);
    wr32(buf + q + pl, 0x1c);
    wr32(buf + q + pl + 0x18, pl);
    memcpy(buf + q + pl + 0x1c, pq, pl);
    g_parsing_dxt_record++;
    parse_vfx_one(buf, nb, out);
    g_parsing_dxt_record--;
    free(buf);
    return 1;
}

static const int VKF_LEGACY_FIELDS[] = {
    VKF_AMOUNT, VKF_ANGLE, VKF_HUE, VKF_SAT, VKF_LUM, VKF_CX, VKF_CY,
    VKF_BRIGHT, VKF_CONTRAST, VKF_BCENTER, VKF_A, VKF_B, VKF_DESAT,
    VKF_P0, VKF_P1, VKF_P2, VKF_P3, VKF_P4, VKF_P5, VKF_P6, VKF_P7,
    VKF_P8, VKF_P9, VKF_P10, VKF_P11, VKF_P12, VKF_P13, VKF_P14, VKF_P15,
    VKF_P16, VKF_P17, VKF_P18, VKF_P19, VKF_P20, VKF_P21, VKF_P22, VKF_P23
};

static void vfx_capture_legacy(VFx *v, const uint8_t *b, size_t bl)
{
    if (!v || v->type == VFX_UNKNOWN || g_parsing_dxt_record) return;
    DxtRec rec[256];
    int nr = dxt_records(b, bl, rec, 256);
    if (nr < 2) return;
    for (int i = 1; i < nr; i++) {
        int j = i;
        while (j > 0 && rec[j].t < rec[j - 1].t) { DxtRec t = rec[j]; rec[j] = rec[j - 1]; rec[j - 1] = t; j--; }
    }
    int nf = (int)(sizeof VKF_LEGACY_FIELDS / sizeof VKF_LEGACY_FIELDS[0]);
    double *vals = calloc((size_t)nr * (size_t)nf, sizeof(double));
    if (!vals) return;
    double fps = g_key_fps > 1e-6 ? g_key_fps : 25.0;
    int any_active = v->type >= 0;
    for (int r = 0; r < nr; r++) {
        VFx fx;
        vfx_defaults(&fx);
        if (!parse_dxt_record(b, bl, rec[r].p, rec[r].len, &fx)) continue;
        if (fx.type >= 0) any_active = 1;
        for (int f = 0; f < nf; f++)
            vals[(size_t)r * nf + f] = vfx_get_field(&fx, VKF_LEGACY_FIELDS[f]);
    }
    int varying[VKF_MAXP + 16], nv = 0;
    for (int f = 0; f < nf; f++) {
        int diff = 0;
        for (int r = 1; r < nr; r++) {
            double a = vals[f], b2 = vals[(size_t)r * nf + f];
            if (isfinite(a) != isfinite(b2) || (isfinite(a) && fabs(a - b2) > 1e-8)) { diff = 1; break; }
        }
        if (diff) varying[nv++] = f;
    }
    if (nv) {
        VLegacyAnim *la = calloc(1, sizeof *la);
        if (la) {
            int added = 0;
            for (int q = 0; q < nv && added < (int)(sizeof la->k / sizeof la->k[0]); q++) {
                int f = varying[q];
                VFxTrack *k = &la->k[added];
                k->t = malloc(sizeof(double) * (size_t)nr);
                k->v = malloc(sizeof(double) * (size_t)nr);
                if (!k->t || !k->v) { free(k->t); free(k->v); break; }
                k->field = VKF_LEGACY_FIELDS[f];
                k->n = nr;
                for (int r = 0; r < nr; r++) {
                    k->t[r] = (double)rec[r].t * 1e-7 * fps;
                    k->v[r] = vals[(size_t)r * nf + f];
                }
                added++;
            }
            if (added) {
                la->nk = added;
                v->lanim = la;
                if (any_active && v->type == VFX_NOOP && v->orig_type >= 0) v->type = v->orig_type;
            } else free(la);
        }
    }
    free(vals);
}

static void lab_or_blur_ofx(VFx *v, const char *id, const OfxParam *ps, int np)
{
    if (ci_contains(id, ":labadjust")) {
        v->type = VFX_LAB;
        v->lum = ofx_get(ps, np, "Lightness", 1);
        v->a = ofx_get(ps, np, "Channela", 0);
        v->b = ofx_get(ps, np, "Channelb", 0);
        v->invert = ofx_get(ps, np, "InvertLuminance", 0) != 0;
        v->desat = ofx_get(ps, np, "Desaturate", 0);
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


typedef struct { double t, u, v, slope; } WbLine;
static const WbLine WB_LINES[] = {
    {0, 0.18006, 0.26352, -0.24341}, {10, 0.18066, 0.26589, -0.25479}, {20, 0.18133, 0.26846, -0.26876},
    {30, 0.18208, 0.27119, -0.28539}, {40, 0.18293, 0.27407, -0.3047}, {50, 0.18388, 0.27709, -0.32675},
    {60, 0.18494, 0.28021, -0.35156}, {70, 0.18611, 0.28342, -0.37915}, {80, 0.1874, 0.28668, -0.40955},
    {90, 0.1888, 0.28997, -0.44278}, {100, 0.19032, 0.29326, -0.47888}, {125, 0.19462, 0.30141, -0.58204},
    {150, 0.19962, 0.30921, -0.70471}, {175, 0.20525, 0.31647, -0.84901}, {200, 0.21142, 0.32312, -1.0182},
    {225, 0.21807, 0.32909, -1.2168}, {250, 0.22511, 0.33439, -1.4512}, {275, 0.23247, 0.33904, -1.7298},
    {300, 0.2401, 0.34308, -2.0637}, {325, 0.24702, 0.34655, -2.4681}, {350, 0.25591, 0.34951, -2.9641},
    {375, 0.264, 0.352, -3.5814}, {400, 0.27218, 0.35407, -4.3633}, {425, 0.28039, 0.35577, -5.3762},
    {450, 0.28863, 0.35714, -6.7262}, {475, 0.29685, 0.35823, -8.5955}, {500, 0.30505, 0.35907, -11.324},
    {525, 0.3132, 0.35968, -15.628}, {550, 0.32129, 0.36011, -23.325}, {575, 0.32931, 0.36038, -40.77},
    {600, 0.33724, 0.36051, -116.45}
};

static void fx_wb_chromaticity(double temperature, double tint, double *ox, double *oy)
{
    double r = 1e6 / fmax(1, temperature);
    int i = 0, n = (int)(sizeof WB_LINES / sizeof WB_LINES[0]);
    while (i < n - 2 && !(r < WB_LINES[i + 1].t)) i++;
    WbLine a = WB_LINES[i], b = WB_LINES[i + 1];
    double f = (b.t - r) / (b.t - a.t);
    double la = hypot(1, a.slope), lb = hypot(1, b.slope);
    double du = f / la + (1 - f) / lb;
    double dv = (f * a.slope) / la + ((1 - f) * b.slope) / lb;
    double nn = hypot(du, dv);
    double u = a.u * f + b.u * (1 - f) + ((du / nn) * tint) / -3000.0;
    double v = a.v * f + b.v * (1 - f) + ((dv / nn) * tint) / -3000.0;
    double d = u - 4 * v + 2;
    *ox = 1.5 * u / d;
    *oy = v / d;
}

static void fx_wb_neutral(double temperature, double tint, double c[3])
{
    double x, y;
    fx_wb_chromaticity(temperature, tint, &x, &y);
    double v0 = 0.5 * x / y, v1 = 0.5, v2 = 0.5 * (1 - x - y) / y;
    c[0] = fmax(0, 1.0498110175 * v0 - 0.0000974845 * v2);
    c[1] = fmax(0, -0.4959030231 * v0 + 1.3733130458 * v1 + 0.0982400361 * v2);
    c[2] = fmax(0, 0.9912520182 * v2);
}

static void fx_wb_affine(double temperature, double tint, double amount, double brightness, double m[3][3], double o[3])
{
    temperature = fx_clamp(temperature, 1700, 15000);
    tint = fx_clamp(tint, -100, 100);
    double c[3];
    fx_wb_neutral(temperature, tint, c);
    double y = 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
    double u = 0.492111 * (c[2] - y), v = 0.877283 * (c[0] - y);
    double size = hypot(u, v);
    double a = fx_clamp(amount, 0, 1);
    double k = size > 1e-9 ? (-a * a) / 2.0 / size : 0;
    double b = fmax(0, brightness) - 1;
    double w[3] = {0.299, 0.587, 0.114};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) m[i][j] = (i == j ? 1 : 0) + b * w[j];
    double yy = 0, uu = k * u, vv = k * v;
    double r = yy + vv / 0.877283, bl = yy + uu / 0.492111;
    double g = (yy - 0.299 * r - 0.114 * bl) / 0.587;
    o[0] = r; o[1] = g; o[2] = bl;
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
        if (v->ip[0] < 0 || v->ip[0] > 4) v->ip[0] = 0;
        v->prm[0] = ofx_get(ps, np, "InputStart", 0);
        v->prm[1] = ofx_get(ps, np, "InputEnd", 1);
        v->prm[2] = ofx_get(ps, np, "OutputStart", 0);
        v->prm[3] = ofx_get(ps, np, "OutputEnd", 1);
        v->prm[4] = ofx_get(ps, np, "Gamma", 1);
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
        v->type = VFX_VSAT;
        double *q = v->prm;
        double amount = ofx_get(ps, np, "Amount", 0);
        double center = ofx_get(ps, np, "Center", 0.5);
        double spread = ofx_get(ps, np, "Spread", 0.5);
        double low = ofx_get(ps, np, "Low", 0), high = ofx_get(ps, np, "High", 0);
        q[0] = amount; q[1] = center; q[2] = fmax(1e-6, spread / 2.0); q[3] = low; q[4] = high;
        v->orig_type = VFX_VSAT;
        if (fabs(amount) < 1e-9 && fabs(low) < 1e-9 && fabs(high) < 1e-9) v->type = VFX_NOOP;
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
        v->prm[0] = ofx_get(ps, np, "DotSize", 0.25);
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
        double dz = fx_clamp(ofx_get(ps, np, "DetailZoom", 0.2), 0, 1);
        v->prm[0] = 1.0 + 3.0 * dz;
        v->prm[1] = fx_clamp(ofx_get(ps, np, "ApertureGrill", 0.32), 0, 1);
        v->prm[2] = fx_clamp(ofx_get(ps, np, "Interlacing", 0.66), 0, 1);
        v->prm[3] = fx_clamp(ofx_get(ps, np, "LineSync", 1), 0, 1);
        v->prm[4] = fx_clamp(ofx_get(ps, np, "VerticalSync", 1), 0, 1);
        v->prm[5] = fx_clamp(ofx_get(ps, np, "ScanPhasing", 0.15), 0, 1);
        v->prm[6] = fx_clamp(ofx_get(ps, np, "Phosphorescence", 0.5), 0, 1);
        v->prm[7] = fx_clamp(ofx_get(ps, np, "Static", 0), 0, 1);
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
    if (ci_contains(id, ":lutfilter") || ci_contains(id, "lut filter")) {
        /* VEGAS Pro 15+ LUT Filter: .cube path, interpolation and strength. */
        char path[2048] = "";
        if (!ofx_string(ofx_find(ps, np, "LUTFilename"), path, sizeof path))
            ofx_string(ofx_find(ps, np, "LUTName"), path, sizeof path);
        v->type = FXE_LUTFILTER;
        v->orig_type = FXE_LUTFILTER;
        snprintf(v->path, sizeof v->path, "%s", path);
        v->prm[0] = fx_clamp(ofx_get(ps, np, "Gain", 1), 0, 1);
        v->ip[0] = (int)ofx_get(ps, np, "Interpolation", 0) == 1 ? 1 : 0;
        if (!v->path[0] || v->prm[0] <= 1e-9) v->type = VFX_NOOP;
        return;
    }
    if (ci_contains(id, "bcc3bulge") || ci_contains(id, "bcc3_bulge") ||
        ci_contains(id, "bcc_bulge") || ci_contains(id, "bcc+ bulge")) {
        /* Boris BCC Bulge: Center Point, Height, Perspective, Radius, Taper, Stretch, Stretch Angle. */
        const OfxParam *cp = ofx_find(ps, np, "ParamID.3");
        if (!cp) cp = ofx_find(ps, np, "Center Point");
        v->type = FXE_BCCBULGE;
        v->orig_type = FXE_BCCBULGE;
        v->prm[6] = cp && cp->nv >= 2 ? fx_clamp(cp->v[0], 0, 1) : 0.5;
        v->prm[7] = cp && cp->nv >= 2 ? fx_clamp(cp->v[1], 0, 1) : 0.5;
        v->prm[0] = ofx_get(ps, np, "ParamID.4", ofx_get(ps, np, "Height", 100));
        v->prm[1] = ofx_get(ps, np, "ParamID.5", ofx_get(ps, np, "Perspective", 0));
        v->prm[2] = ofx_get(ps, np, "ParamID.6", ofx_get(ps, np, "Radius", 100));
        v->prm[3] = ofx_get(ps, np, "ParamID.7", ofx_get(ps, np, "Taper", 0));
        v->prm[4] = ofx_get(ps, np, "ParamID.8", ofx_get(ps, np, "Stretch", 0));
        v->prm[5] = ofx_get(ps, np, "ParamID.9", ofx_get(ps, np, "Stretch Angle", 0));
        if (fabs(v->prm[0]) < 1e-9) v->type = VFX_NOOP;
        return;
    }
    if (ci_contains(id, "s_warpwaves")) {
        /* GenArts Sapphire WarpWaves, controls from the Sapphire OFX documentation. */
        v->type = FXE_WARPWAVES;
        v->orig_type = FXE_WARPWAVES;
        v->prm[0] = ofx_get(ps, np, "Amplitude", 0.1);
        v->prm[1] = ofx_get(ps, np, "Frequency", 8);
        v->prm[2] = ofx_get(ps, np, "Angle", 45);
        v->prm[3] = ofx_get(ps, np, "Displace Angle", 90);
        v->prm[4] = ofx_get(ps, np, "Phase Start", 0);
        v->prm[5] = ofx_get(ps, np, "Phase Speed", 0);
        v->prm[6] = ofx_get(ps, np, "Z Dist", 1);
        if (v->prm[6] < 0.001) v->prm[6] = 1;
        v->prm[7] = ofx_get(ps, np, "Wrap X", 2);
        if (fabs(v->prm[0]) < 1e-9 && fabs(v->prm[6] - 1) < 1e-9) v->type = VFX_NOOP;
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
        v->amount = ofx_get(ps, np, "BlendAmount", ofx_get(ps, np, "Amount", ofx_get(ps, np, "Blend", 1)));
        vfx_capture_key(v, VKF_AMOUNT, ofx_find(ps, np, "BlendAmount"));
        vfx_capture_key(v, VKF_AMOUNT, ofx_find(ps, np, "Amount"));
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
        v->bcenter = ofx_get(ps, np, "ContrastCenter", 0.5);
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
        const OfxParam *ch = ofx_find(ps, np, "Chrominance");
        double calpha = ch && ch->nv >= 2 ? ch->v[0] : 0;
        double cmag = ch && ch->nv >= 2 ? ch->v[1] : 0;
        cmag = fx_clamp(cmag, 0, 1);
        double am = 0.5 * cmag * cmag;
        double rot = ofx_get(ps, np, "RotateHue", 0);
        double sat = ofx_get(ps, np, "Saturation", 1), gam = ofx_get(ps, np, "Gamma", 1);
        double gain = ofx_get(ps, np, "Gain", 1), off = ofx_get(ps, np, "Offset", 0);
        double alpha = fx_clamp(ofx_get(ps, np, "Alpha", 1), 0, 1);
        const OfxParam *pm = ofx_find(ps, np, "ShowMask");
        const OfxParam *im = ofx_find(ps, np, "InvertMask");
        int show = pm && pm->nv ? pm->v[0] != 0 : 0;
        int inv = im && im->nv ? im->v[0] != 0 : 0;
        const OfxParam *p;
        q[0] = (p = ofx_find(ps, np, "EnableLimitLuminance")) && p->nv ? p->v[0] != 0 : 1;
        q[1] = ofx_get(ps, np, "LimitLuminanceLow", 0) / 255.0;
        q[2] = ofx_get(ps, np, "LimitLuminanceHigh", 255) / 255.0;
        q[3] = fmax(0, ofx_get(ps, np, "LimitLuminanceSmooth", 0)) / 255.0;
        q[4] = (p = ofx_find(ps, np, "EnableLimitSaturation")) && p->nv ? p->v[0] != 0 : 1;
        q[5] = ofx_get(ps, np, "LimitSaturationLow", 0) / 255.0;
        q[6] = ofx_get(ps, np, "LimitSaturationHigh", 162) / 255.0;
        q[7] = fmax(0, ofx_get(ps, np, "LimitSaturationSmooth", 0)) / 255.0;
        q[8] = (p = ofx_find(ps, np, "EnableLimitHue")) && p->nv ? p->v[0] != 0 : 1;
        q[9] = ofx_get(ps, np, "LimitHueCenter", 180);
        q[10] = fmax(0, ofx_get(ps, np, "LimitHueWidth", 360)) / 2.0;
        q[11] = fmax(0, ofx_get(ps, np, "LimitHueSmooth", 0));
        q[12] = inv; q[13] = show;
        q[14] = cos(rot * M_PI / 180.0); q[15] = sin(rot * M_PI / 180.0);
        q[16] = am * cos(calpha * M_PI / 180.0); q[17] = am * sin(calpha * M_PI / 180.0);
        q[18] = fmax(0, sat); q[19] = fx_corr_power(gam);
        q[20] = gain; q[21] = off / 255.0; q[22] = alpha;
        double rm = fmod(rot, 360.0); if (rm < 0) rm += 360;
        int noop = !show && cmag == 0 && rm == 0 && sat == 1 && gam == 1 && gain == 1 && off == 0 && alpha == 1;
        v->orig_type = VFX_SECCC;
        v->type = noop ? VFX_NOOP : VFX_SECCC;
    } else if (ci_contains(id, ":cookiecutter")) {
        double *q = v->prm;
        const OfxParam *col = ofx_find(ps, np, "Color"), *cen = ofx_find(ps, np, "Center");
        v->ip[0] = (int)ofx_get(ps, np, "Shape", 0); v->ip[1] = (int)ofx_get(ps, np, "Method", 0);
        q[0] = ofx_get(ps, np, "Size", 0.5); q[1] = ofx_get(ps, np, "Feather", 0); q[2] = ofx_get(ps, np, "Border", 0);
        q[3] = ofx_get(ps, np, "RepeatX", 1); q[4] = ofx_get(ps, np, "RepeatY", 1);
        q[5] = cen && cen->nv >= 2 ? cen->v[0] : 0.5; q[6] = cen && cen->nv >= 2 ? cen->v[1] : 0.5;
        for (int k = 0; k < 3; k++) q[7 + k] = col && col->nv >= 3 ? col->v[k] : 1;
        if (q[3] < 1) q[3] = 1;
        if (q[4] < 1) q[4] = 1;
        v->type = VFX_COOKIE;
    } else if (ci_contains(id, ":colorcorrector") && !ci_contains(id, "secondary")) {
        double *q = v->prm;
        static const char *W[3] = { "Low", "Mid", "High" };
        for (int wi = 0; wi < 3; wi++) {
            const OfxParam *w = ofx_find(ps, np, W[wi]);
            double ang = w && w->nv >= 2 ? w->v[0] : 0;
            double mag = w && w->nv >= 2 ? fx_clamp(w->v[1], 0, 1) : 0;
            double a = 0.5 * mag * mag;
            q[wi * 2] = a * cos(ang * M_PI / 180.0);
            q[wi * 2 + 1] = a * sin(ang * M_PI / 180.0);
        }
        double sat = ofx_get(ps, np, "Saturation", 1);
        double gam = ofx_get(ps, np, "Gamma", 1);
        double gain = ofx_get(ps, np, "Gain", 1);
        double off = ofx_get(ps, np, "Offset", 0);
        q[6] = fmax(0, sat);
        q[7] = fx_corr_power(gam);
        q[8] = gain;
        q[9] = off / 255.0;
        int noop = fabs(q[0]) < 1e-9 && fabs(q[1]) < 1e-9 && fabs(q[2]) < 1e-9 &&
                   fabs(q[3]) < 1e-9 && fabs(q[4]) < 1e-9 && fabs(q[5]) < 1e-9 &&
                   fabs(sat - 1) < 1e-9 && fabs(gam - 1) < 1e-9 && fabs(gain - 1) < 1e-9 && fabs(off) < 1e-9;
        v->ip[0] = 1;
        v->orig_type = VFX_COLORCORR;
        v->type = noop ? VFX_NOOP : VFX_COLORCORR;
    } else if (ci_contains(id, ":whitebalance")) {
        double temp = ofx_get(ps, np, "Temperature", 5999);
        double tint = ofx_get(ps, np, "Tint", 10);
        double amount = ofx_get(ps, np, "AmountOfCorrection", 0);
        if (ofx_find(ps, np, "AmountOfCorrection") == NULL) amount = ofx_get(ps, np, "Amount", 0);
        double bright = ofx_get(ps, np, "Brightness", 1);
        double m[3][3], o[3];
        fx_wb_affine(temp, tint, amount, bright, m, o);
        v->type = VFX_MATRIX;
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) v->mtx[i * 4 + j] = (float)m[i][j];
            v->mtx[i * 4 + 3] = (float)o[i];
        }
        int noop = fabs(o[0]) < 1e-12 && fabs(o[1]) < 1e-12 && fabs(o[2]) < 1e-12 && fabs(bright - 1) < 1e-12;
        v->orig_type = VFX_MATRIX;
        if (noop) v->type = VFX_NOOP;
    } else if (ci_contains(id, ":colorbalance")) {
        double r = ofx_get(ps, np, "Red", 0), g = ofx_get(ps, np, "Green", 0), bb = ofx_get(ps, np, "Blue", 0);
        int type = (int)ofx_get(ps, np, "Type", 1);
        if (type < 0 || type > 2) type = 1;
        const OfxParam *pr = ofx_find(ps, np, "PreserveLuminosity");
        if (!pr) pr = ofx_find(ps, np, "Preserve");
        int preserve = pr && pr->nv ? pr->v[0] != 0 : 1;
        if (preserve) {
            double mean = (r + g + bb) / 3.0;
            r = 1.5 * (r - mean); g = 1.5 * (g - mean); bb = 1.5 * (bb - mean);
        }
        double *q = v->prm;
        q[0] = r; q[1] = g; q[2] = bb; q[3] = type;
        v->orig_type = VFX_VBAL;
        v->type = fabs(r) + fabs(g) + fabs(bb) < 1e-9 ? VFX_NOOP : VFX_VBAL;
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
    } else if (ci_contains(id, "genarts.sapphire.distort.s_warpuddle")) {
        /* S_WarpPuddle and NewBlue STRipple use the radial ripple below. */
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
        for (int k = 0; k < 8; k++) v->prm[k] = TV_DEFAULT[k];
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
        for (int k = 0; k < 8; k++) v->prm[k] = TV_DEFAULT[k];
    } else if (ci_contains(id, "redgiantsoftware.universe_stylize_retrograde")) {
        v->type = FXE_FILM; v->prm[0] = 3;
    } else if (ci_contains(id, "redgiantsoftware.universe_stylize_carousel")) {
        v->type = FXE_GAUSSBLUR; v->prm[0] = v->prm[1] = 6;
    } else if (ci_contains(id, "redgiantsoftware")) {
        v->type = FXE_COLORCORR;
        for (int i = 0; i < 12; i++) v->mtx[i] = i % 5 == 0 ? 1.0f : 0.0f;
    } else if (ci_contains(id, "fxhome.hitfilm.tvdmage") || ci_contains(id, "fxhome.hitfilm.tvdamage")) {
        v->type = FXE_TV;
        for (int k = 0; k < 8; k++) v->prm[k] = TV_DEFAULT[k];
    } else if (ci_contains(id, "newblue.stripple")) {
        v->type = FXE_RIPPLE;
        v->orig_type = FXE_RIPPLE;
        v->prm[0] = 20; v->prm[1] = 1; v->prm[2] = 20;
        v->prm[3] = 0.5; v->prm[4] = 0.5; v->prm[5] = 0;
    } else if (ci_contains(id, "escolorfixerpro") || ci_contains(id, "colorfixerpro")) {
        v->type = FXE_COLORFIXER;
        v->prm[0] = fx_clamp(ofx_get(ps, np, "Correction", 0), 0, 1);
        v->prm[1] = fx_clamp(ofx_get(ps, np, "Saturation", 0), -1, 1);
        v->prm[2] = fx_clamp(ofx_get(ps, np, "Brightness", 0), -1, 1);
        v->prm[3] = fx_clamp(ofx_get(ps, np, "FilmGamma", ofx_get(ps, np, "Film Gamma", 0)), 0, 1);
        v->prm[4] = fx_clamp(ofx_get(ps, np, "MinBlack", ofx_get(ps, np, "Min Black", 0)), 0, 1);
        v->prm[5] = fx_clamp(ofx_get(ps, np, "MaxWhite", ofx_get(ps, np, "Max White", 1)), 0, 1);
        const OfxParam *sc = ofx_find(ps, np, "Sample");
        if (!sc) sc = ofx_find(ps, np, "Color");
        v->prm[6] = sc && sc->nv >= 3 ? sc->v[0] : 1;
        v->prm[7] = sc && sc->nv >= 3 ? sc->v[1] : 1;
        v->prm[8] = sc && sc->nv >= 3 ? sc->v[2] : 1;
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
            v->prm[2] = 0.0;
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
            size_t dpl; const uint8_t *dpp = dxt_params(b, bl, &dpl);
            v->type = FXE_FILM;
            if (dpp && dpl >= 48) {
                /* VEGAS's Film Effects record: Grain, grayscale flag, Tint, blue/green/red. */
                double grain = rdd(dpp), tint = rdd(dpp + 16);
                double bb = rdd(dpp + 24), gg = rdd(dpp + 32), rr = rdd(dpp + 40);
                v->ip[0] = 1;
                v->prm[0] = grain >= 0 && grain <= 1 ? grain : 0.15;
                v->prm[1] = tint >= 0 && tint <= 1 ? tint : 0.35;
                v->prm[2] = rr >= 0 && rr <= 1 ? rr : 0.352941;
                v->prm[3] = gg >= 0 && gg <= 1 ? gg : 0.717647;
                v->prm[4] = bb >= 0 && bb <= 1 ? bb : 0.74902;
                v->prm[5] = rd32(dpp + 8) != 0;
            } else {
                v->ip[0] = 0;
                v->prm[0] = ci_contains(preset, "circa 1980") ? 3 :
                            ci_contains(preset, "circa 1908") ? 2 :
                            ci_contains(preset, "low quality") ? 1 : 0;
            }
        } else if (!strcmp(plug, FX_NEWSPRINT_DXT)) {
            v->type = FXE_NEWSPRINT;
            size_t npl; const uint8_t *npp = dxt_params(b, bl, &npl);
            if (npp && npl >= 16) {
                double sz = rdd(npp);
                /* The stored type 0 is the one VEGAS reports as Monochrome; SandBox maps others to it too. */
                v->ip[0] = 1;
                v->prm[0] = sz >= 0 && sz <= 1 ? sz : 0.12;
            } else {
                v->ip[0] = ci_contains(preset, "offset") ? 2 : ci_contains(preset, "color") ? 0 : 1;
                v->prm[0] = ci_contains(preset, "zoom") ? 0.62 : 0.12;
            }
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
            size_t lpl; const uint8_t *lpp = dxt_params(b, bl, &lpl);
            if (lpp && lpl >= 104) {
                q[0] = rdd(lpp); q[1] = rdd(lpp + 8);
                q[5] = rdd(lpp + 16); q[6] = rdd(lpp + 24);
                q[7] = rd32(lpp + 32) != 0;
                q[8] = rdd(lpp + 40); q[9] = rdd(lpp + 48); q[10] = rdd(lpp + 56);
                q[2] = rdd(lpp + 64); q[3] = rdd(lpp + 72); q[4] = rdd(lpp + 80);
                q[11] = rdd(lpp + 88); q[12] = rdd(lpp + 96);
            }
        } else if (!strcmp(plug, FX_SECCC_DXT)) {
            size_t pl;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            v->type = VFX_UNKNOWN;
            if (pp && pl >= 17 * 8) {
                double d[21];
                for (size_t i = 0; i < 21; i++) d[i] = i * 8 + 8 <= pl ? rdd(pp + i * 8) : 0;
                int base = (rd32(b) == 0x38) ? 1 : 0;
                double old[11];
                old[0] = d[base + 6];               /* rotate hue */
                old[1] = d[base + 3];               /* saturation */
                old[2] = d[base + 4];               /* gamma */
                old[3] = d[base + 5];               /* gain */
                old[4] = 0;                         /* offset */
                old[5] = d[base + 8]; old[6] = d[base + 9]; old[7] = d[base + 10];
                old[8] = d[base + 14]; old[9] = d[base + 15] > 0 ? d[base + 15] : 360;
                old[10] = d[base + 16];
                if (old[9] >= 360) old[9] = 360;
                fx_sec_old_to_new(v->prm, old);
                int noop = fabs(old[0]) < 1e-6 && fabs(old[1] - 1) < 1e-6 && fabs(old[2] - 1) < 1e-6 &&
                           fabs(old[3] - 1) < 1e-6 && fabs(old[4]) < 1e-6;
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
        } else if (!strcmp(plug, "0a120792-0a86-439e-af2c-c92b85cfdd8f")) {
            /* NewBlue Video Essentials V: Color Fixer Pro (DXT). Its settings block
             * stores 32-bit values at 8-byte strides: sample color, correction,
             * saturation, brightness, film gamma, min black, max white. */
            size_t pl = 0;
            const uint8_t *pp = dxt_params(b, bl, &pl);
            if (pp && pl >= 64) {
                unsigned col = nb_u32(pp, pl, 0, 1, 0xffffff);
                double corr = nb_param(pp, pl, 0, 2, 0);
                double sraw = nb_param(pp, pl, 0, 3, 0.5);
                double braw = nb_param(pp, pl, 0, 4, 0.5);
                double gamma = nb_param(pp, pl, 0, 5, 0);
                double minb = nb_param(pp, pl, 0, 6, 0);
                double maxw = nb_param(pp, pl, 0, 7, 1);
                v->type = FXE_COLORFIXER;
                v->orig_type = FXE_COLORFIXER;
                v->prm[0] = fx_clamp(corr, 0, 1);
                v->prm[1] = fx_clamp((sraw - 0.5) * 2.0, -1, 1);
                v->prm[2] = fx_clamp((braw - 0.5) * 2.0, -1, 1);
                v->prm[3] = fx_clamp(gamma, 0, 1);
                v->prm[4] = fx_clamp(minb, 0, 1);
                v->prm[5] = fx_clamp(maxw, 0, 1);
                v->prm[6] = ((col >> 16) & 255) / 255.0;
                v->prm[7] = ((col >> 8) & 255) / 255.0;
                v->prm[8] = (col & 255) / 255.0;
                if (v->prm[0] < 1e-6 && fabs(v->prm[1]) < 1e-6 && fabs(v->prm[2]) < 1e-6 &&
                    v->prm[3] < 1e-6 && v->prm[4] < 1e-6 && fabs(v->prm[5] - 1) < 1e-6)
                    v->type = VFX_NOOP;
            } else {
                v->type = VFX_UNKNOWN;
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
                    v->prm[0] = a;
                    v->prm[1] = 0.5 + cx; v->prm[2] = 0.5 + cy;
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
            if (ns >= 1 && ns <= 9 && 0x10 + (size_t)ns * 0x20 <= pl) {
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
            for (int i = 0; i < 8; i++) v->prm[i] = TV_DEFAULT[i];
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
    if (strcmp(plug, FX_OFX)) vfx_capture_legacy(v, b, bl);
}

/* Audio plug-in chain: read Sony Pitch Shift settings. */
static void parse_afx_chain_tved(const uint8_t *b, size_t bl, VEv *e)
{
    static const char *PITCH_GUID = "ed1b4100-93be-11d0-aebc-00a0c9053912";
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

static VAudioTrackFx *tafx_add(Veg *V, int track, const char *plugin, const char *name, unsigned w0, unsigned w1, int unread)
{
    if (V->ntafx >= 2048) return NULL;
    V->tafx = xrealloc(V->tafx, sizeof(VAudioTrackFx) * (size_t)(V->ntafx + 1));
    VAudioTrackFx *a = &V->tafx[V->ntafx++];
    memset(a, 0, sizeof *a);
    a->track = track; a->words[0] = w0; a->words[1] = w1; a->unread = unread;
    snprintf(a->plugin, sizeof a->plugin, "%s", plugin);
    snprintf(a->name, sizeof a->name, "%s", name);
    return a;
}

/* Sony Pitch Shift settings (format GUID, then semitones, cents, accuracy, preserve, mode, ...). */
static void audio_fx_pitch_of(const char *plugin, const char *name, const uint8_t *settings, size_t sl,
                              VAudioTrackFx *a)
{
    static const char *PITCH_GUID = "ed1b4100-93be-11d0-aebc-00a0c9053912";
    int is_pitch = !strcmp(plugin, PITCH_GUID) || ci_contains(name, "pitch shift");
    if (!is_pitch || !settings || sl < 16 + 0x20) return;
    const uint8_t *d = settings + 16;
    int32_t semis = (int32_t)rd32(d), cents = (int32_t)rd32(d + 4);
    double ratio = rdd(d + 0x18), from_int = semis + cents / 100.0, val = from_int;
    if (ratio > 0.01 && ratio < 100) {
        double from_ratio = 12.0 * log2(ratio);
        if (fabs(from_ratio - from_int) < 0.05) val = from_int;
        else val = from_ratio;
    }
    a->has_pitch = fabs(val) > 1e-6;
    a->pitch = val;
    a->preserve = rd32(d + 0x0c) != 0;
}

/* VEGAS 5's Audio Track FX item list (0.3.4 discovery). */
static void parse_old_audio_track_item(Veg *V, int track, const uint8_t *b, size_t bl)
{
    char plugin[40] = "", name[128] = "";
    if (bl >= 0x28 && rd32(b) == 8) {
        uint32_t stated = rd32(b + 4) + 0x0c;
        uint32_t units = rd32(b + 0x24);
        size_t sizes = 0x28 + (size_t)units * 2 + 2;
        if (units <= 512 && stated <= bl + 7 && rd32(b + 0x0c) + 0x14 == stated && sizes + 8 <= bl &&
            !(b[sizes - 2] | b[sizes - 1])) {
            uint32_t s1 = rd32(b + sizes), s2 = rd32(b + sizes + 4);
            if (s1 == s2 && sizes + 8 + s1 <= stated && stated - (sizes + 8 + s1) <= 7) {
                guid_str(b + 0x14, plugin);
                u16_to_utf8(b + 0x28, units * 2, name, sizeof name);
                VAudioTrackFx *a = tafx_add(V, track, plugin, name, rd32(b + 8), rd32(b + 0x10), 0);
                size_t avail = bl > sizes + 8 ? bl - (sizes + 8) : 0;
                if (avail > s1) avail = s1;
                if (a) audio_fx_pitch_of(plugin, name, b + sizes + 8, avail, a);
                return;
            }
        }
    }
    if (bl >= 0x24) { guid_str(b + 0x14, plugin); }
    tafx_add(V, track, plugin, name, 0, 0, 1);
}

/* The later Audio Track FX chain record. */
static void parse_track_audio_chain(Veg *V, int track, const uint8_t *b, size_t bl)
{
    if (bl < 0x28) return;
    uint32_t nameBytes = rd32(b + 0x24);
    if (nameBytes > 1024) return;
    size_t format = 0x28 + nameBytes + 8;
    if (format + 18 > bl) return;
    uint32_t extra = (uint32_t)b[format + 16] | (uint32_t)b[format + 17] << 8;
    size_t at = format + 18 + extra + 4;
    if (at + 8 > bl) return;
    uint32_t count = rd32(b + at);
    at += 8;
    for (uint32_t k = 0; k < count && k < 256 && at + 24 <= bl; k++) {
        char plugin[40]; guid_str(b + at, plugin);
        int bypass = rd32(b + at + 16) != 0;
        uint32_t len = rd32(b + at + 20);
        if (len > 1024 || at + 24 + len > bl) break;
        char name[128] = "";
        u16_to_utf8(b + at + 24, len, name, sizeof name);
        size_t p = at + 24 + len;
        if (p + 24 > bl) break;
        char plugin2[40]; guid_str(b + p, plugin2);
        if (strcmp(plugin, plugin2)) break;
        uint32_t size = rd32(b + p + 16);
        if (p + 24 + size > bl) break;
        VAudioTrackFx *a = tafx_add(V, track, plugin, name, 0, 0, 0);
        if (a) {
            a->bypass = bypass;
            if (!bypass) audio_fx_pitch_of(plugin, name, b + p + 24, size, a);
        }
        at = p + 24 + size;
    }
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
        e->active_take = bl >= 0x24 ? (int32_t)rd32(b + 0x20) : 0;
        {
            uint32_t evflags = bl >= 8 ? rd32(b + 4) : 0;
            uint32_t cb = bl >= 4 ? rd32(b) : 0;
            uint32_t nb = bl >= 0x28 ? rd32(b + 0x24) : 0;
            size_t tail = (size_t)cb + nb;
            int tailok = cb >= 0x10 && (size_t)cb <= bl && (size_t)nb <= bl &&
                         tail + 0x38 <= bl && rd32(b + tail) == 0x48;
            if (tailok) {
                float lv = rdf(b + tail + 0x0c);
                if (isfinite(lv) && lv >= 0 && lv <= 16) e->level = lv;
                if (evflags & 0x200) {
                    float ng = rdf(b + tail + 0x10);
                    if (isfinite(ng) && ng > 0 && ng <= 1000) e->normalize = ng;
                }
                int ci = (int32_t)rd32(b + tail + 0x14), co = (int32_t)rd32(b + tail + 0x18);
                if (ci == 1 || ci == 2 || ci == -2 || ci == 4 || ci == -4) e->fade_in_curve = ci;
                if (co == 1 || co == 2 || co == -2 || co == 4 || co == -4) e->fade_out_curve = co;
                if (e->kind == 0 || e->kind == 1) {
                    e->fade_in = (double)rd64(b + tail + 0x28) / V->tu;
                    e->fade_out = (double)rd64(b + tail + 0x30) / V->tu;
                    if (e->fade_in > e->length) e->fade_in = e->length;
                    if (e->fade_out > e->length) e->fade_out = e->length;
                }
            } else {
                /* older layouts: 160-byte chunks stored the fields 8 bytes earlier */
                int sh = bl >= 0xb8 ? 0 : 8;
                if (bl >= (size_t)(0x70 - sh)) {
                    float lv = rdf(b + 0x6c - sh);
                    if (lv >= 0 && lv <= 16) e->level = lv;
                }
                if ((evflags & 0x200) && bl >= (size_t)(0x78 - sh)) {
                    float ng = rdf(b + 0x70 - sh);
                    if (isfinite(ng) && ng > 0 && ng <= 1000) e->normalize = ng;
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
        }
        V->cur = V->nev++;
        V->scope_lo = C->lo; V->scope_hi = C->hi; V->have_scope = 1;
    } else if (!strcmp(g, G_TAKE) && cur && bl >= 42) {
        cur->takes = xrealloc(cur->takes, sizeof(VTake) * (size_t)(cur->ntakes + 1));
        VTake *tk = &cur->takes[cur->ntakes++];
        memset(tk, 0, sizeof *tk);
        tk->offset = (double)rd64(b + 16) / V->tu;
        tk->remain = (double)(int64_t)rd64(b + 24) / V->tu;
        tk->media_id = (long)rd32(b + 36);
        u16_to_utf8(b + 42, bl - 42, tk->name, sizeof tk->name);
        rstrip_ws(tk->name);
        if (ci_contains(tk->name, "(reversed)")) tk->reversed = 1;
    } else if (!strcmp(g, G_PITCH) && !isl && cur && bl >= 0x10) {
        cur->has_audio_props = 1;
        uint32_t ch = rd32(b + 4);
        cur->channels = ch == 1001 ? 2 : ch == 1002 ? 1 : ch == 1005 ? 3 : ch == 1006 ? 4 : 0;
        cur->audio_flags = (int)rd32(b + 8);
        cur->audio_method = (int)rd32(b + 0x0c);
        uint32_t psize = rd32(b);
        size_t pitch_at = psize >= 0x1c ? 0x14 : 0x10;
        if (pitch_at + 8 <= bl) {
            double pv = rdd(b + pitch_at);
            if (isfinite(pv) && pv >= -100.0 && pv <= 100.0) {
                if (pv > 36.0) pv = 36.0;
                if (pv < -36.0) pv = -36.0;
                cur->pitch = pv; cur->has_pitch = fabs(pv) > 0.0001;
            }
        }
    } else if (!strcmp(g, G_VEVENT) && !isl && cur && bl >= 0x50) {
        cur->video_flags = rd32(b + 4);
        if (cur->video_flags & 0x100) cur->reduce_interlace = 1;
        if (bl >= 0x80) {
            double u = rdd(b + 0x78);
            if (isfinite(u) && u > 0 && u < 1) cur->undersample = u;
        }
    } else if (!strcmp(g, G_TRACK_AUDIO_FX_ITEM) && C->ti >= 0) {
        parse_old_audio_track_item(V, C->ti, b, bl);
    } else if (!strcmp(g, G_TRACK_AUDIO_FX) && C->ti >= 0 && !isl) {
        parse_track_audio_chain(V, C->ti, b, bl);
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
        if (bl >= 0x200) { cp->invert_has = 1; cp->invert = rd32(b + 0x1fc) != 0; }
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

static int add_media(Veg *V, const char *path);

static void media_stem(const char *path, char *out, size_t n)
{
    const char *base = strrchr(path, '\\');
    const char *slash = strrchr(path, '/');
    if (slash > base) base = slash;
    base = base ? base + 1 : path;
    snprintf(out, n, "%.*s", (int)(n - 1), base);
    char *dot = strrchr(out, '.');
    if (dot) *dot = 0;
}

/* META:\SubClip\{parent path} (n)[start][length][reverse], times in 100 ns ticks. */
static int parse_subclip_path(const char *path, char *parent, size_t pn, double *start, double *len, int *rev)
{
    const char *p = path;
    if (strncasecmp(p, "META:\\SubClip\\{", 15) != 0) return 0;
    p += 15;
    const char *close = strchr(p, '}');
    if (!close || close == p) return 0;
    size_t pl = (size_t)(close - p);
    if (pl >= pn) pl = pn - 1;
    memcpy(parent, p, pl); parent[pl] = 0;
    const char *q = close + 1;
    while (*q == ' ' || *q == '\t') q++;
    if (*q == '(') { q++; while (isdigit((unsigned char)*q)) q++; if (*q == ')') q++; }
    double fields[4] = {0, 0, 0, 0};
    int nf = 0;
    while (*q == '[' && nf < 4) {
        q++;
        char *end;
        errno = 0;
        long long v = strtoll(q, &end, 10);
        if (end == q || *end != ']') return 0;
        fields[nf++] = (double)v;
        q = end + 1;
    }
    if (nf < 2) return 0;
    *start = fields[0]; *len = fields[1]; *rev = nf > 2 && fields[2] == 1;
    return 1;
}

static void vmedia_add(Veg *V, long id, const char *path)
{
    for (int i = 0; i < V->nvmedia; i++) if (V->vmedia[i].id == id) return;
    V->vmedia = xrealloc(V->vmedia, sizeof(VMediaRec) * (size_t)(V->nvmedia + 1));
    VMediaRec *m = &V->vmedia[V->nvmedia++];
    memset(m, 0, sizeof *m);
    m->id = id;
    snprintf(m->path, sizeof m->path, "%s", path);
    char parent[2048] = "";
    double st = 0, ln = 0; int rev = 0;
    if (parse_subclip_path(path, parent, sizeof parent, &st, &ln, &rev)) {
        m->has_sub = 1;
        snprintf(m->parent, sizeof m->parent, "%s", parent);
        m->sub_start = st / V->tu;
        m->sub_len = ln / V->tu;
        m->sub_reverse = rev;
    } else if (strncasecmp(path, "META:\\", 6) != 0 && strstr(path, ":\\")) {
        snprintf(m->parent, sizeof m->parent, "%s", path);
    }
    media_stem(m->parent, m->stem, sizeof m->stem);
}

static int media_cb(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx);
static int media_cb(Veg *V, const char *g, size_t o, size_t sz, int isl, void *ctx)
{
    (void)ctx;
    if (!strcmp(g, G_MEDIA)) {
        const uint8_t *b = V->d + o + 24;
        size_t bl = sz - 24;
        if (bl >= 0x40) {
            uint32_t cb = rd32(b), plen = rd32(b + 0x24);
            long id = (long)rd32(b + 0x3c);
            if (cb >= 0x18 && cb <= bl && plen <= bl - cb && plen <= 4096) {
                char path[2048];
                u16_to_utf8(b + cb, plen, path, sizeof path);
                if (path[0]) vmedia_add(V, id, path);
            }
        }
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
static int add_media(Veg *V, const char *path)
{
    const char *base = strrchr(path, '\\');
    base = base ? base + 1 : path;
    char stem[512];
    snprintf(stem, sizeof stem, "%.511s", base);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = 0;
    for (int i = 0; i < V->nmedia; i++) if (!strcmp(V->mname[i], stem)) return i;   /* first one wins */
    V->mname = xrealloc(V->mname, sizeof *V->mname * (size_t)(V->nmedia + 1));
    V->mpath = xrealloc(V->mpath, sizeof *V->mpath * (size_t)(V->nmedia + 1));
    snprintf(V->mname[V->nmedia], 512, "%s", stem);
    snprintf(V->mpath[V->nmedia], 2048, "%s", path);
    return V->nmedia++;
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

/* Resolve takes to their media entries, applying subclip ranges and reversed-subclip offsets. */
static void resolve_veg_media(Veg *V)
{
    for (int k = 0; k < V->nvmedia; k++) {
        VMediaRec *m = &V->vmedia[k];
        if (!m->has_sub) continue;
        if (m->sub_start > 0 && m->sub_len > m->sub_start) {
            int any = 0, all = 1;
            for (int i = 0; i < V->nev && all; i++) {
                VEv *e = &V->ev[i];
                double rate = e->rate > 0 ? e->rate : 1;
                for (int j = 0; j < e->ntakes; j++) {
                    VTake *tk = &e->takes[j];
                    if (tk->media_id != m->id || tk->remain <= 0) continue;
                    any = 1;
                    if (fabs((tk->offset + tk->remain) * rate - (m->sub_len - m->sub_start)) > 0.001) { all = 0; break; }
                }
            }
            if (any && all) m->sub_len -= m->sub_start;
        }
    }
    for (int i = 0; i < V->nev; i++) {
        VEv *e = &V->ev[i];
        if (!e->has_mid) continue;
        VMediaRec *m = NULL;
        for (int k = 0; k < V->nvmedia; k++)
            if (V->vmedia[k].id == e->media_id) { m = &V->vmedia[k]; break; }
        if (!m) continue;
        if (m->has_sub) {
            int mi = add_media(V, m->parent);
            if (mi >= 0) snprintf(e->name, sizeof e->name, "%s", V->mname[mi]);
            double rate = e->rate > 0 ? e->rate : 1;
            double take_off = e->offset;
            if (m->sub_reverse) {
                double source_base = m->sub_start + m->sub_len - take_off * rate;
                e->offset = source_base / rate - e->length;
                e->reversed = 1;
            } else {
                e->offset = m->sub_start / rate + take_off;
            }
            e->has_sub = 1; e->sub_reverse = m->sub_reverse;
            e->sub_start = m->sub_start; e->sub_len = m->sub_len;
        } else if (m->parent[0]) {
            int mi = add_media(V, m->parent);
            if (mi >= 0) snprintf(e->name, sizeof e->name, "%s", V->mname[mi]);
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
        if (bl >= 8) V->proj_version = rd32(b + 4);
        if (bl >= 0x70) {
            size_t at = rd32(b);
            at += rd32(b + 0x3c); at += rd32(b + 0x40);
            at += rd32(b + 0x44); at += rd32(b + 0x6c);
            if (at + 0x10 <= bl) V->proj_pixfmt = rd32(b + at + 0x0c);
        }
        V->video_levels = V->proj_version < 0x120000 && V->proj_pixfmt == 28;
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
    g_key_fps = V->proj_fps > 1e-6 ? V->proj_fps : 25.0;
    TrackList T = {0};
    find_tracks(V, 0, V->n, &T);
    for (int t = 0; t < T.n; t++) {
        V->cur = -1; V->have_scope = 0;
        collect(V, T.o[t] + 40, T.o[t] + T.sz[t], t);
    }

    /* The active take of each event.  A take also carries the event's media name. */
    for (int i = 0; i < V->nev; i++) {
        VEv *e = &V->ev[i];
        int ti = (e->active_take >= 0 && e->active_take < e->ntakes) ? e->active_take : 0;
        if (ti < e->ntakes) {
            VTake *tk = &e->takes[ti];
            e->offset = tk->offset;
            e->take_remain = tk->remain;
            e->media_id = tk->media_id;
            e->has_mid = 1;
            e->reversed = tk->reversed;
            snprintf(e->name, sizeof e->name, "%s", tk->name);
        }
    }

    kids(V, 0, V->n, media_cb, NULL);
    for (int i = 0; i < V->nev; i++) {
        VEv *e = &V->ev[i];
        if (e->kind != 1 || !e->has_mid) continue;
        for (int g = 0; g < V->ngen; g++) if (V->gen[g].id == e->media_id) { e->gen = g; break; }
    }
    scan_media_paths(V);
    resolve_veg_media(V);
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
    case FXE_VBAL: return "Color Balance";
    case FXE_VSAT: return "Saturation Adjust";
    case FXE_GHOST: return "AE Ghost";
    case FXE_LINEDRAW: return "AE Line Drawing";
    case FXE_GLOWPRO: return "LE Glow Pro";
    case FXE_WIGGLE: return "ME Wiggle";
    case FXE_FISHEYE: return "V4 Fish Eye";
    case FXE_DUOCHROME: return "AE DuoChrome";
    case FXE_COLORFIXER: return "Color Fixer Pro";
    case FXE_LUTFILTER: return "LUT Filter";
    case FXE_BCCBULGE: return "BCC Bulge";
    case FXE_WARPWAVES: return "Sapphire WarpWaves";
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
static void emit_vfx(Str *b, const VFx *v, int video_levels)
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
    case FXE_BRICON: sa(b, " fx=\"bricon:%.9g,%.9g,%.9g\"", v->bright, v->contrast, v->bcenter); break;
    case FXE_MATRIX:
        sa(b, " fx=\"matrix:");
        for (int i = 0; i < 12; i++) sa(b, "%s%.9g", i ? "," : "", v->mtx[i]);
        sa(b, "\"");
        break;
    case FXE_COLORCORR:
        if (v->ip[0]) {
            sa(b, " fx=\"vcc:");
            for (int i = 0; i < 10; i++) sa(b, "%s%.9g", i ? "," : "", q[i]);
            sa(b, "\"");
        } else {
            sa(b, " fx=\"matrix:");
            for (int i = 0; i < 12; i++) sa(b, "%s%.9g", i ? "," : "", v->mtx[i]);
            sa(b, "\"");
        }
        break;
    case FXE_COLORFIXER:
        sa(b, " fx=\"colorfixer:%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\"",
           q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8]);
        break;
    case FXE_LUTFILTER: {
        sa(b, " fx=\"lutfilter:");
        for (const char *p = v->path; *p; p++) {
            if (*p == '\\' || *p == '"') sa(b, "\\%c", *p);
            else if (*p == '\n' || *p == '\r') continue;
            else sa(b, "%c", *p);
        }
        sa(b, ",%.9g,%d\"", v->prm[0], v->ip[0]);
        break;
    }
    case FXE_BCCBULGE:
        sa(b, " fx=\"bccbulge:%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\"",
           q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
        break;
    case FXE_WARPWAVES:
        sa(b, " fx=\"warpwaves:%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%d\"",
           q[0], q[1], q[2], q[3], q[4], q[5], q[6], (int)q[7]);
        break;
    case FXE_LAB: sa(b, " fx=\"lab:%.9g,%.9g,%.9g,%d,%.9g\"", v->lum, v->a, v->b, v->invert, v->desat); break;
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
    case FXE_THRESHOLD:
        if (video_levels) sa(b, " fx=\"threshold:%.9g,1\"", v->amount);
        else sa(b, " fx=\"threshold:%.9g\"", v->amount);
        break;
    case FXE_SECCC:
        sa(b, " fx=\"seccc:");
        for (int i = 0; i < 23; i++) sa(b, "%s%.9g", i ? "," : "", q[i]);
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
    case FXE_FILM:
        if (v->ip[0]) sa(b, " fx=\"film2:%.9g,%.9g,%.9g,%.9g,%.9g,%d\"",
                          v->prm[0], v->prm[1], v->prm[2], v->prm[3], v->prm[4], v->prm[5] != 0);
        else sa(b, " fx=\"film:%d\"", (int)v->prm[0]);
        break;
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
    case FXE_VBAL: sa(b, " fx=\"vbal:%.9g,%.9g,%.9g,%d\"", q[0], q[1], q[2], (int)q[3]); break;
    case FXE_VSAT: sa(b, " fx=\"vsat:%.9g,%.9g,%.9g,%.9g,%.9g\"", q[0], q[1], q[2], q[3], q[4]); break;
    case FXE_LEVELS:
        sa(b, " fx=\"levels:%d,%.9g,%.9g,%.9g,%.9g,%.9g\"", (int)v->ip[0],
           q[0], q[1], q[2], q[3], q[4]);
        break;
    case FXE_CHROMAKEY:
        sa(b, " fx=\"chromakey:");
        for (int i = 0; i < 6; i++) sa(b, "%s%.9g", i ? "," : "", v->prm[i]);
        sa(b, ",%d\"", v->ip[0]);
        break;
    default: break;
    }
}

static void emit_vfx_tween(Str *b, const VFx *v, const VFx *v2, int video_levels)
{
    if (!v2) { emit_vfx(b, v, video_levels); return; }
    Str s = {0}, e = {0};
    emit_vfx(&s, v, video_levels);
    emit_vfx(&e, v2, video_levels);
    char *q1 = s.s ? strchr(s.s, '"') : NULL, *q2 = s.s ? strrchr(s.s, '"') : NULL;
    char *r1 = e.s ? strchr(e.s, '"') : NULL, *r2 = e.s ? strrchr(e.s, '"') : NULL;
    if (q1 && q2 && r1 && r2 && q2 > q1 && r2 > r1) {
        size_t n1 = (size_t)(q2 - q1 - 1), n2 = (size_t)(r2 - r1 - 1);
        if (n1 == n2 && !memcmp(q1 + 1, r1 + 1, n1)) emit_vfx(b, v, video_levels);
        else sa(b, " fxtween=\"%.*s|%.*s\"", (int)n1, q1 + 1, (int)n2, r1 + 1);
    } else emit_vfx(b, v, video_levels);
    sfree(&s);
    sfree(&e);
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
typedef struct { long k; double t; } KFrameBr;
static int cmp_kframe_asc(const void *a, const void *b)
{
    const KFrameBr *x = a, *y = b;
    return (x->k > y->k) - (x->k < y->k);
}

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

static int vfx_effective_type(const VFx *f)
{
    if (f->type >= 0) return f->type;
    if (f->type == VFX_NOOP && f->orig_type >= 0) return f->orig_type;
    return f->type;
}

static int vfx_tweenable_type(int t)
{
    switch (t) {
    case FXE_INVERT: case FXE_GRAY: case FXE_HSL: case FXE_SEPIA:
    case FXE_BRICON: case FXE_LAB: case FXE_COLORFIXER:
    case FXE_PINCH: case FXE_SPHERIZE: case FXE_SWIRL:
    case FXE_WAVE: case FXE_TV:
        return 1;
    default:
        return 0;
    }
}

static int vfx_tween_fields_ok(const VFx *f)
{
    if (!f->lanim) return 1;
    int t = vfx_effective_type(f);
    for (int i = 0; i < f->lanim->nk; i++) {
        int fld = f->lanim->k[i].field;
        if (t == FXE_TV && fld != VKF_P3) return 0;
        if (t == FXE_WAVE && (fld < VKF_P0 || fld > VKF_P7)) return 0;
        if (t == FXE_SWIRL && (fld < VKF_P0 || fld > VKF_P4) && fld != VKF_P5) return 0;
    }
    return 1;
}

static int vfx_event_tweenable(const VEv *e, const VFx *tfx, int ntfx)
{
    int any = 0;
    for (int k = 0; k < e->nfx; k++) {
        const VFx *f = &e->fx[k];
        if (!f->nkey && !f->anim && !f->lanim) continue;
        any = 1;
        if (!vfx_tweenable_type(vfx_effective_type(f))) return 0;
        if (!vfx_tween_fields_ok(f)) return 0;
    }
    for (int k = 0; k < ntfx; k++) {
        const VFx *f = &tfx[k];
        if (!f->nkey && !f->anim && !f->lanim) continue;
        any = 1;
        if (!vfx_tweenable_type(vfx_effective_type(f))) return 0;
        if (!vfx_tween_fields_ok(f)) return 0;
    }
    return any;
}

static void vfx_eval_at(const VFx *src, double t_sec, VFx *out)
{
    *out = *src;
    if (src->anim) vfx_resample(out, t_sec);
    else if (src->lanim) vfx_apply_legacy_anim(out, src->lanim, t_sec);
    else for (int q = 0; q < src->nkey; q++)
        vfx_apply_key(out, &src->key[q], t_sec);
}

static void vfx_fix_tween_types(VFx *a, VFx *b)
{
    int ta = vfx_effective_type(a), tb = vfx_effective_type(b);
    if ((a->type >= 0 || b->type >= 0) && ta == tb && ta >= 0) {
        if (a->type < 0) a->type = ta;
        if (b->type < 0) b->type = tb;
    }
}

/* Split events with animated effects at keyframe boundaries.  Supported effects keep
 * their start/end parameter values in one tweened clip so the renderer interpolates
 * them with time expressions / per-frame LUTs instead of creating a clip per frame. */
static VEv **keyframe_split(Veg *V, VegOpt *O, VEv **vids, int *nvp, VEv ***allocp, int *nallocp)
{
    double kfps = V->proj_fps > 1e-6 ? V->proj_fps : 25.0;
    double sfps = O->fps > 0 ? O->fps : kfps;
    g_key_fps = kfps;
    int nv = *nvp, cap = nv * 4 + 16, nout = 0, nalloc = 0;
    int alloc_cap = nv * 32 + 16;
    VEv **out = malloc(sizeof(VEv *) * (size_t)cap);
    VEv **alloc = malloc(sizeof(VEv *) * (size_t)alloc_cap);
    if (!out || !alloc) { free(out); free(alloc); return vids; }
    for (int i = 0; i < nv; i++) {
        VEv *e = vids[i];
        int has = 0;
        for (int k = 0; k < e->nfx; k++)
            if (e->fx[k].nkey || e->fx[k].anim || e->fx[k].lanim) has = 1;
        int has_pc = e->npc > 1;
        int ntfx = (e->track >= 0 && e->track < 512) ? V->ntfx[e->track] : 0;
        int has_tfx = 0;
        for (int k = 0; k < ntfx; k++)
            if (V->tfx[e->track][k].nkey || V->tfx[e->track][k].anim || V->tfx[e->track][k].lanim) has_tfx = 1;
        int use_tween = vfx_event_tweenable(e, ntfx ? V->tfx[e->track] : NULL, ntfx);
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
            if (e->fx[k].lanim)
                for (int q = 0; q < e->fx[k].lanim->nk; q++)
                    for (int j = 0; j < e->fx[k].lanim->k[q].n; j++)
                        ADD_BR(e->fx[k].lanim->k[q].t[j] / kfps);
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
                if (V->tfx[e->track][k].lanim)
                    for (int q = 0; q < V->tfx[e->track][k].lanim->nk; q++)
                        for (int j = 0; j < V->tfx[e->track][k].lanim->k[q].n; j++)
                            ADD_BR(V->tfx[e->track][k].lanim->k[q].t[j] / kfps - e->start);
            }
        #undef ADD_BR
        long S0 = lround(e->start * sfps);
        long E0 = lround((e->start + e->length) * sfps);
        long span = E0 - S0;
        if (span <= 0) {
            if (nout >= cap) { cap *= 2; out = realloc(out, sizeof(VEv *) * (size_t)cap); }
            out[nout++] = e;
            free(br);
            continue;
        }
        /* Snap keyframe boundaries to the output frame grid, then subdivide each span
         * by how fast its parameters move (up to one segment per output frame). */
        KFrameBr *kb = malloc(sizeof(KFrameBr) * (size_t)(nb + 1));
        int nkb = 0;
        if (kb) {
            for (int a = 0; a < nb; a++) {
                long k;
                if (use_tween) k = (long)ceil((e->start + br[a]) * sfps - 1e-6) - S0;
                else k = lround((e->start + br[a]) * sfps) - S0;
                if (k > 0 && k < span) { kb[nkb].k = k; kb[nkb].t = br[a]; nkb++; }
            }
            qsort(kb, (size_t)nkb, sizeof *kb, cmp_kframe_asc);
            int u = 0;
            for (int a = 0; a < nkb; a++) {
                if (!u || kb[a].k != kb[u - 1].k) kb[u++] = kb[a];
                else if (kb[a].t > kb[u - 1].t) kb[u - 1].t = kb[a].t;
            }
            nkb = u;
        }
        long kprev = 0;
        double tkey_prev = 0;
        int ni = nkb + 1;
        for (int a = 0; a < ni; a++) {
            long knext = a < nkb ? kb[a].k : span;
            double tkey_next = a < nkb ? kb[a].t : e->length;
            if (knext <= kprev) { tkey_prev = tkey_next; continue; }
            double cur = kprev == 0 ? 0 : ((double)(S0 + kprev) / sfps - e->start);
            double nxt = knext == span ? e->length : ((double)(S0 + knext) / sfps - e->start);
            if (nxt <= cur + 1e-9) { kprev = knext; tkey_prev = tkey_next; continue; }
            long nframes = knext - kprev;
            int parts = 1;
            if (!use_tween) {
                double rel = 0;
                for (int k = 0; k < e->nfx; k++)
                    rel = fmax(rel, vfx_anim_change(&e->fx[k], cur, nxt));
                if (has_tfx)
                    for (int k = 0; k < ntfx; k++)
                        rel = fmax(rel, vfx_anim_change(&V->tfx[e->track][k], e->start + cur, e->start + nxt));
                parts = (int)ceil((nxt - cur) / 0.2 - 1e-9);
                if (parts < 1) parts = 1;
                if (rel > 1e-9) {
                    int rp = (int)ceil(rel / 0.02 - 1e-9);
                    if (rp > parts) parts = rp;
                }
                if (parts > nframes) parts = (int)nframes;
                if (parts < 1) parts = 1;
            }
            for (int q = 0; q < parts; q++) {
                long jk0, jk1;
                if (use_tween) { jk0 = kprev; jk1 = knext; }
                else {
                    jk0 = kprev + (long)(((long long)q * nframes + parts / 2) / parts);
                    jk1 = q == parts - 1 ? knext : kprev + (long)(((long long)(q + 1) * nframes + parts / 2) / parts);
                }
                if (jk1 <= jk0) continue;
                double s0 = jk0 == 0 ? 0 : ((double)(S0 + jk0) / sfps - e->start);
                double s1 = jk1 == span ? e->length : ((double)(S0 + jk1) / sfps - e->start);
                double t_start_time = s0;
                double t_end_time = s1;
                double tkey0 = use_tween ? tkey_prev : 0;
                double tkey1 = use_tween ? tkey_next : 0;
                if (!use_tween && s1 - s0 < 1e-9) continue;
                VEv *se = malloc(sizeof(VEv));
                if (!se) break;
                *se = *e;
                se->fx_end = NULL;
                se->has_fxspan = 0;
                int totalfx = e->nfx + (has_tfx ? ntfx : 0);
                se->fx = malloc(sizeof(VFx) * (size_t)(totalfx ? totalfx : 1));
                if (!se->fx) { free(se); break; }
                if (use_tween && totalfx) {
                    se->fx_end = malloc(sizeof(VFx) * (size_t)totalfx);
                    if (!se->fx_end) { free(se->fx); free(se); break; }
                }
                if (use_tween) {
                    double dur = tkey1 - tkey0;
                    if (dur < 1e-9) dur = 1e-9;
                    for (int k = 0; k < e->nfx; k++) {
                        vfx_eval_at(&e->fx[k], tkey0, &se->fx[k]);
                        vfx_eval_at(&e->fx[k], tkey1, &se->fx_end[k]);
                        vfx_fix_tween_types(&se->fx[k], &se->fx_end[k]);
                    }
                    if (has_tfx)
                        for (int k = 0; k < ntfx; k++) {
                            vfx_eval_at(&V->tfx[e->track][k], e->start + tkey0, &se->fx[e->nfx + k]);
                            vfx_eval_at(&V->tfx[e->track][k], e->start + tkey1, &se->fx_end[e->nfx + k]);
                            vfx_fix_tween_types(&se->fx[e->nfx + k], &se->fx_end[e->nfx + k]);
                        }
                    if (has_tfx) { se->nfx = totalfx; se->trackfx_done = 1; }
                    se->start = e->start + (jk0 == 0 ? 0 : t_start_time);
                    se->length = t_end_time - (jk0 == 0 ? 0.0 : t_start_time);
                    se->has_fxspan = 1;
                    se->fx_off = t_start_time - tkey0;
                    se->fx_dur = dur;
                    se->offset = e->offset + ((double)jk0 / sfps) * (e->rate > 0 ? e->rate : 1.0);
                } else {
                    if (e->nfx) memcpy(se->fx, e->fx, sizeof(VFx) * (size_t)e->nfx);
                    if (has_tfx) {
                        memcpy(se->fx + e->nfx, V->tfx[e->track], sizeof(VFx) * (size_t)ntfx);
                        se->nfx = totalfx;
                        se->trackfx_done = 1;
                    }
                    /* sample where the output frame(s) actually fall relative to the event start */
                    double et = ((double)(S0 + jk0 + S0 + jk1 - 1) * 0.5 / sfps) - e->start;
                    double off = ((double)jk0 / sfps) * (e->rate > 0 ? e->rate : 1.0);
                    for (int k = 0; k < e->nfx; k++) {
                        if (se->fx[k].anim) vfx_resample(&se->fx[k], et);
                        else if (se->fx[k].lanim) vfx_apply_legacy_anim(&se->fx[k], se->fx[k].lanim, et);
                        else for (int q2 = 0; q2 < se->fx[k].nkey; q2++)
                            vfx_apply_key(&se->fx[k], &se->fx[k].key[q2], et);
                    }
                    if (has_tfx)
                        for (int k = 0; k < ntfx; k++) {
                            if (se->fx[e->nfx + k].anim) vfx_resample(&se->fx[e->nfx + k], e->start + et);
                            else if (se->fx[e->nfx + k].lanim)
                                vfx_apply_legacy_anim(&se->fx[e->nfx + k], se->fx[e->nfx + k].lanim, e->start + et);
                            else for (int q2 = 0; q2 < se->fx[e->nfx + k].nkey; q2++)
                                vfx_apply_key(&se->fx[e->nfx + k], &se->fx[e->nfx + k].key[q2], e->start + et);
                        }
                    se->start = e->start + s0;
                    se->length = s1 - s0;
                    se->offset = e->offset + off;
                }
                if (e->npc > 1) {
                    se->pc = malloc(sizeof(VKey) * 2);
                    if (se->pc) {
                        double pt0 = use_tween ? t_start_time : s0;
                        double pt1 = use_tween ? t_end_time : s1;
                        vkey_sample(e->pc, e->npc, pt0, &se->pc[0]);
                        vkey_sample(e->pc, e->npc, pt1, &se->pc[1]);
                        se->pc[0].t = 0;
                        se->pc[1].t = se->length;
                        se->npc = 2;
                        se->split_pc = 1;
                    } else se->npc = e->npc;
                }
                se->fade_in = jk0 == 0 ? e->fade_in : 0;
                se->fade_out = jk1 == span ? e->fade_out : 0;
                if (se->fade_in > se->length) se->fade_in = se->length;
                if (se->fade_out > se->length) se->fade_out = se->length;
                if (nout >= cap) { cap *= 2; out = realloc(out, sizeof(VEv *) * (size_t)cap); }
                if (nalloc >= alloc_cap) {
                    int nc = alloc_cap * 2;
                    VEv **na = realloc(alloc, sizeof(VEv *) * (size_t)nc);
                    if (!na) { free(se->fx); free(se->fx_end); if (se->pc && se->split_pc) free(se->pc); free(se); goto next_event; }
                    alloc = na; alloc_cap = nc;
                }
                out[nout++] = se;
                alloc[nalloc++] = se;
            }
            kprev = knext;
            tkey_prev = tkey_next;
        }
next_event:
        free(kb);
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
                VFx *fe = e->fx_end ? &e->fx_end[k] : NULL;
                if (f->type >= 0) { emit_vfx_tween(&fxo, f, fe, V.video_levels); count_add(&fxdone, &nfd, vfx_done_name(f)); }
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
                    if (f->type >= 0) { emit_vfx(&fxo, f, V.video_levels); count_add(&fxdone, &nfd, vfx_done_name(f)); }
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
        if (e->has_sub) {
            double lo = e->offset * rate, hi = lo + e->length * rate;
            double over = fmax(e->sub_start - lo, hi - (e->sub_start + e->sub_len));
            int subloop = over > rate / fps;
            sa(&lines, " clip=%.6f,%.6f loop=%d", e->sub_start, e->sub_len, subloop ? 1 : 0);
        }
        if (e->undersample > 0 && e->undersample < 1)
            sa(&lines, " undersample=%.6f", e->undersample);
        if (e->reduce_interlace) sa(&lines, " interlace=1");
        if (e->has_fxspan) sa(&lines, " fxspan=%.9f,%.9f", e->fx_off, e->fx_dur);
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
        if (e->has_sub) {
            double lo = e->offset * rate, hi = lo + e->length * rate;
            double over = fmax(e->sub_start - lo, hi - (e->sub_start + e->sub_len));
            int subloop = over > rate / fps;
            sa(&alines, " clip=%.6f,%.6f loop=%d", e->sub_start, e->sub_len, subloop ? 1 : 0);
        }
        if (e->normalize > 0 && fabs(e->normalize - 1) > 1e-6) sa(&alines, " normalize=%.6f", e->normalize);
        if (e->channels) {
            const char *cn = e->channels == 1 ? "left" : e->channels == 2 ? "right" :
                             e->channels == 3 ? "combine" : e->channels == 4 ? "swap" : "both";
            sa(&alines, " channels=%s", cn);
        }
        if (e->invert_phase) sa(&alines, " invertphase=1");
        double apitch = e->has_pitch ? e->pitch : 0;
        if (e->has_afx_pitch) apitch += e->afx_pitch;
        if (fabs(apitch) > 1e-6) sa(&alines, " pitch=%.4f", apitch);
        if (fabs(avol - 1) > 1e-6) sa(&alines, " vol=%.6f", avol);
        if (e->fade_in > 1e-6) sa(&alines, " fadein=%.6f,%s", e->fade_in, fade_curve_name(e->fade_in_curve));
        if (e->fade_out > 1e-6) sa(&alines, " fadeout=%.6f,%s", e->fade_out, fade_curve_name(e->fade_out_curve));
        sa(&alines, "\n");
    }
    Str out = {0};
    const char *vb = strrchr(vegfile, '/');
    sa(&out, "# imported by tved from %s\n", vb ? vb + 1 : vegfile);
    sa(&out, "# edit freely; `tved check` validates, `tved frame FILE TIME out.png` previews a frame\n");
    sa(&out, "size %dx%d\nfps %g\nrate %d\npitch %s\nlength %.6f\n", W, H, fps, ar, O->no_rubberband ? "resample" : "rubberband", total);
    if (O->font) { char fp[2048]; abs_path(O->font, fp, sizeof fp); sa(&out, "font "); quote_tved(&out, fp); sa(&out, "\n"); }
    double track_pitch_sum[512] = {0};
    for (int i = 0; i < V.ntafx; i++) {
        VAudioTrackFx *a = &V.tafx[i];
        if (a->has_pitch && !a->bypass && a->track >= 0 && a->track < 512)
            track_pitch_sum[a->track] += a->pitch;
    }
    for (int t = 0; t < 512; t++) {
        if (fabs(track_pitch_sum[t]) > 1e-6) sa(&out, "trackpitch %d %.6f\n", t + 1, track_pitch_sum[t]);
        if (V.comp[t].invert_has && V.comp[t].invert) sa(&out, "trackinvert %d 1\n", t + 1);
    }
    sa(&out, "\n");
    for (int i = 0; i < nm; i++) { sa(&out, "media %s ", mnames[i]); quote_tved(&out, mpaths[i]); sa(&out, "\n"); }
    sa(&out, "\n# video (higher track = drawn on top)\n%s\n# audio\n%s", lines.s ? lines.s : "", alines.s ? alines.s : "");

    if (!O->quiet) {
        printf("%s: %dx%d, %g fps, %.3f s, %d video + %d audio clips\n", vb ? vb + 1 : vegfile, W, H, fps, total, nv, na);
        if (listing.s) printf("sources:\n%s", listing.s);
        int nsub = 0;
        for (int i = 0; i < V.nvmedia; i++) if (V.vmedia[i].has_sub) nsub++;
        if (nsub) printf("Vegas subclips: %d (ranges and reverse direction)\n", nsub);
        if (V.ntafx) {
            printf("Vegas audio track FX read: %d (Pitch Shift maps to trackpitch; others kept for reference, not processed)\n", V.ntafx);
            for (int i = 0; i < V.ntafx && i < 64; i++) {
                VAudioTrackFx *a = &V.tafx[i];
                printf("  track %d: %s%s%s\n", a->track + 1, a->name[0] ? a->name : a->plugin,
                       a->bypass ? " (bypassed)" : "", a->unread ? " (unread)" : "");
            }
        }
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
        sa(&rep, "- Unsupported effects: %d application(s)\n", count_total(fxskip, nfs));
        if (V.ntafx) {
            sa(&rep, "- Audio track FX read (not processed): %d\n", V.ntafx);
        }
        sa(&rep, "\n## Suppressed / no-op effects\n\n");
        if (nfnoop) {
            sa(&rep, "| Kind | Track | Time (s) | Effect | Preset | Plugin | Reason |\n");
            sa(&rep, "|---|---:|---:|---|---|---|---|\n%s\n", noop_rows.s ? noop_rows.s : "");
        } else sa(&rep, "None.\n\n");
        sa(&rep, "## Unsupported effects\n\n");
        if (nfs) {
            sa(&rep, "| Kind | Track | Time (s) | Effect | Preset | Plugin | Reason |\n");
            sa(&rep, "|---|---:|---:|---|---|---|---|\n%s\n", skip_rows.s ? skip_rows.s : "");
        } else sa(&rep, "None.\n");
        if (V.ntafx) {
            sa(&rep, "\n## Audio track FX\n\nRead from the project and kept for reference; Pitch Shift maps to `trackpitch`, the others are not processed.\n\n");
            sa(&rep, "| Track | Effect | Plugin |\n|---:|---|---|\n");
            for (int i = 0; i < V.ntafx; i++) {
                VAudioTrackFx *a = &V.tafx[i];
                sa(&rep, "| %d | %s%s | %s |\n", a->track + 1, a->name[0] ? a->name : a->plugin,
                   a->unread ? " (unread)" : a->bypass ? " (bypassed)" : "", a->plugin);
            }
        }
        char rp[2100];
        abs_path(O->fx_report, rp, sizeof rp);
        if (write_file(rp, rep.s)) {
            if (!O->quiet) printf("wrote FX report to %s\n", rp);
        } else fprintf(stderr, "tved: could not write FX report to %s\n", rp);
        sfree(&rep);
    }
    for (int i = 0; i < nsplit; i++) { free(split_alloc[i]->fx); free(split_alloc[i]->fx_end); if (split_alloc[i]->split_pc) free(split_alloc[i]->pc); free(split_alloc[i]); }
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
            else if (!strcmp(nm, "contrast")) {
                double m = val ? atof(val) : 1.0;
                snprintf(out, sizeof out, "bricon:0,%.9g,0.5", m <= 1 ? m - 1 : 1 - 1 / m);
            }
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
    int nsub = 0;
    for (int i = 0; i < V.nvmedia; i++) if (V.vmedia[i].has_sub) nsub++;
    if (nsub) {
        printf("  subclips:\n");
        for (int i = 0; i < V.nvmedia; i++) {
            VMediaRec *m = &V.vmedia[i];
            if (!m->has_sub) continue;
            printf("    %s: %.3f-%.3f s%s\n", m->stem, m->sub_start, m->sub_start + m->sub_len,
                   m->sub_reverse ? " (reversed)" : "");
        }
    }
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
    if (V.ntafx) {
        printf("  audio track FX (VEGAS format %s):\n", V.proj_version < 0x80000 ? "5" : "chain");
        for (int i = 0; i < V.ntafx; i++) {
            VAudioTrackFx *a = &V.tafx[i];
            printf("    track %d: %s%s [%s]\n", a->track + 1,
                   a->name[0] ? a->name : a->plugin, a->unread ? " (unread)" : "", a->plugin);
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
"#       fx=\"warpwaves:0.15,0.5,180,90,0,2,1\" (Sapphire WarpWaves; see help)\n"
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
         "  --enable-extra-keyframes  tween animated OFX and legacy effects into interpolated clip segments\n"
         "  --enable-multipitch       allow multipitch= audio clips (finds or downloads multipitch)\n"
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
         "  trackpitch TRACK SEMITONES             pitch an audio track (1..512, +/-36)\n"
         "  trackinvert TRACK 0|1                  invert phase of an audio track\n"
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
         "  clip=START,LENGTH  source range the clip is held to (subclip); loop=1 repeats it\n"
         "  loop=0  do not repeat past the source or subclip (picture holds, sound ends)\n"
         "  mute=1  show/play nothing   locked=1  protect the clip in the TUI editor\n"
         "  normalize=GAIN  extra linear audio gain (VEGAS Normalize)\n"
         "  channels=both|left|right|combine|swap   audio event channels\n"
         "  invertphase=1  flip audio polarity        stretch=smooth|deep|quick|pieces|none\n"
         "  formants=preserved|shifted  keep formants while shifting pitch (rubberband)\n"
         "  interlace=1  reduce interlace flicker (1-2-1 lines)\n"
         "  undersample=RATE  show that share of frames, each held (0..1; 0.5 = every other)\n"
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
         "  fx=\"tv:ZOOM,GRILL,INTERLACE,LINESYNC,VSYNC,SCAN,GLOW,STATIC\"  Vegas TV Simulator\n"
         "        ZOOM is stored 1..4; the rest are 0..1; tvlook/badsync are aliases\n"
         "  punch=A       0..2 contrast+colour boost  chmix=9 weights  channel mixer\n"
         "  fx=\"NAME[:numbers]\"  any Vegas effect, repeatable and applied in order:\n"
         "    invert=A gray=A hsl=H,S,L sepia=A or sepia=STRENGTH,FALLOFF,R,G,B\n"
         "    colorfixer=CORR,SAT,BRIGHT,GAMMA,MINB,MAXW,R,G,B  NewBlue Color Fixer Pro\n"
         "    lutfilter=FILE,GAIN,INTERP  VEGAS LUT Filter (.cube; INTERP 0 linear, 1 tetrahedral)\n"
         "    bccbulge=HEIGHT,PERSP,RADIUS,TAPER,STRETCH,ANGLE,CX,CY  Boris BCC Bulge\n"
         "    warpwaves=AMP,FREQ,ANGLE,DISPLACE,PHASE,SPEED,ZDIST  Sapphire WarpWaves\n"
         "    bricon=BRIGHT,CONTRAST[,CENTER] matrix=12 values lab=L,A,B,INVERT,DESAT\n"
         "    vcc=LOW_U,LOW_V,MID_U,MID_V,HIGH_U,HIGH_V,SAT,POWER,GAIN,OFFSET  measured Color Corrector\n"
         "    vbal=R,G,B,TYPE(0 highlights 1 midtones 2 shadow)  vsat=AMOUNT,CENTER,HALFSPREAD,LOW,HIGH\n"
         "    cc=SAT,GAIN,OFFSET gradient=AMOUNT,COUNT,pos,r,g,b,...\n"
         "    linearblur=ANGLE,AMOUNT radialblur=AMOUNT,CX,CY gblur=H,V threshold=T[,LEGACY]\n"
         "    curves=COUNTS,HOK,x,y,inX,inY,outX,outY,...  (VEGAS Color Curves; usually imported)\n"
         "    seccc=23 measured values (or ROT,SAT,GAMMA,GAIN,OFFSET,LO,HI,SMOOTH,HUEC,HUEW,HUES)\n"
         "    newspaper=TYPE,DOTSIZE  film2=GRAIN,TINT,R,G,B,GRAY  (dotsize 0..1)\n"
         "    lightrays=X,Y,R,G,B,SENS,STRENGTH,BOUND,RX,RY,FEATHER,BLEND,NOISE\n"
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
         "    ripple=AMP,HZ,WAVELENGTH,CX,CY,PHASE  radial ripple (Sapphire S_WarpPuddle/STRipple)\n"
         "    warpwaves...  Sapphire directional wave warp (see above)\n"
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
    if (E->P.c[E->sel_clip].locked) {
        ed_msg(E, "the selected clip is locked (locked=1); edit the project text to unlock it");
        return NULL;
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
