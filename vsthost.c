/*
 * tved VST2 host: runs a Windows VST2 effect over a 16-bit PCM WAV.
 * Built with MinGW and run through Wine. This is intentionally small; it
 * implements the host callbacks that effects actually use and feeds the
 * stereo clip to every input pair (needed by vocoders such as IL Vocodex).
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

typedef struct AEffect AEffect;
typedef intptr_t (*audioMasterCallback)(AEffect *, int32_t, int32_t, intptr_t, void *, float);
typedef AEffect *(*VSTPluginMain)(audioMasterCallback);
typedef intptr_t (*DispatcherProc)(AEffect *, int32_t, int32_t, intptr_t, void *, float);
typedef void (*ProcessProc)(AEffect *, float **, float **, int32_t);
typedef float (*GetParameterProc)(AEffect *, int32_t);
typedef void (*SetParameterProc)(AEffect *, int32_t, float);

struct AEffect {
    int32_t magic;
    intptr_t dispatcher;
    intptr_t process;
    intptr_t setParameter;
    intptr_t getParameter;
    int32_t numPrograms;
    int32_t numParams;
    int32_t numInputs;
    int32_t numOutputs;
    int32_t flags;
    intptr_t resvd1;
    intptr_t resvd2;
    int32_t initialDelay;
    int32_t realQualities;
    int32_t offQualities;
    float ioRatio;
    void *object;
    void *user;
    int32_t uniqueID;
    int32_t version;
    intptr_t processReplacing;
    intptr_t processDoubleReplacing;
    char future[56];
};

typedef struct {
    double samplePos;
    double sampleRate;
    double nanoSeconds;
    double ppqPos;
    double tempo;
    double barStartPos;
    double cycleStartPos;
    double cycleEndPos;
    int32_t timeSigNumerator;
    int32_t timeSigDenominator;
    int32_t smpteOffset;
    int32_t smpteFrameRate;
    int32_t samplesToNextClock;
    int32_t flags;
} VstTimeInfo;

static int g_block = 512;
static double g_rate = 44100.0;
static VstTimeInfo g_time;
static VstTimeInfo *g_timep = &g_time;
static char g_plugin_dir[1024];

static intptr_t host_callback(AEffect *e, int32_t opcode, int32_t index, intptr_t value, void *ptr, float opt)
{
    (void)index; (void)value; (void)opt;
    switch (opcode) {
    case 0:  return 0;                    /* automate */
    case 1:  return 2400;                 /* version */
    case 2:  return 0;                    /* current id */
    case 3:  return 0;                    /* idle */
    case 4:  return 1;                    /* pin connected */
    case 6:  return 0;                    /* want midi */
    case 7:  return (intptr_t)g_timep;    /* get time */
    case 8:  return 1;                    /* process events */
    case 10: return 0;                    /* set time */
    case 11: return 120;                  /* tempo at */
    case 12: return e ? e->numParams : 0; /* automatable parameters */
    case 13: return 1;                    /* parameter quantization */
    case 14: return 1;                    /* io changed */
    case 15: return 0;                    /* need idle */
    case 16: return 0;                    /* size window */
    case 17: return (intptr_t)g_rate;     /* sample rate */
    case 18: return (intptr_t)g_block;    /* block size */
    case 19: return 0;                    /* input latency */
    case 20: return 0;                    /* output latency */
    case 21: return 0;                    /* previous plug */
    case 22: return 0;                    /* next plug */
    case 23: return 0;                    /* replace or accumulate */
    case 24: return 0;                    /* process level */
    case 25: return 0;                    /* automation state */
    case 26: case 27: case 28: case 29: case 30: return 0;
    case 31: return 0;                    /* set output sample rate */
    case 32: case 33: return 0;           /* speaker arrangements */
    case 34: if (ptr) { strcpy((char *)ptr, "tved"); return 1; } return 0;
    case 35: if (ptr) { strcpy((char *)ptr, "tved"); return 1; } return 0;
    case 36: return 1;                    /* vendor version */
    case 37: return 0;                    /* vendor specific */
    case 38: return 0;                    /* set icon */
    case 39:                              /* can do */
        if (ptr && (!strcmp((const char *)ptr, "sendVstEvents") ||
                    !strcmp((const char *)ptr, "sendVstMidiEvent") ||
                    !strcmp((const char *)ptr, "receiveVstEvents") ||
                    !strcmp((const char *)ptr, "receiveVstMidiEvent") ||
                    !strcmp((const char *)ptr, "sizeWindow") ||
                    !strcmp((const char *)ptr, "sendVstMidiEventFlagIsRealtime")))
            return 1;
        return 0;
    case 40: return 0;                    /* host language */
    case 41: case 42: return 0;           /* open/close window */
    case 43: return (intptr_t)g_plugin_dir; /* get directory */
    case 44: return 0;                    /* update display */
    case 45: case 46: return 0;           /* begin/end edit */
    case 47: case 48: case 49: case 50: return 0;
    case 51: case 52: return 0;           /* speaker arrangements */
    default: return 0;
    }
}

static intptr_t dispatch(AEffect *e, int op, int idx, intptr_t val, void *ptr, float opt)
{
    if (!e || !e->dispatcher) return 0;
    return ((DispatcherProc)e->dispatcher)(e, op, idx, val, ptr, opt);
}

static int read_wav(const char *path, short **samples, int *frames, int *channels, int *rate)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
        fclose(f);
        return 0;
    }
    int fmt = 0, bits = 0, ch = 0, sr = 0;
    long data_off = 0, data_size = 0;
    for (;;) {
        unsigned char c[8];
        if (fread(c, 1, 8, f) != 8) break;
        uint32_t sz = (uint32_t)c[4] | ((uint32_t)c[5] << 8) | ((uint32_t)c[6] << 16) | ((uint32_t)c[7] << 24);
        long next = ftell(f) + (long)sz + (sz & 1);
        if (!memcmp(c, "fmt ", 4)) {
            unsigned char b[16];
            if (sz < 16 || fread(b, 1, 16, f) != 16) break;
            fmt = b[0] | (b[1] << 8);
            ch = b[2] | (b[3] << 8);
            sr = b[4] | (b[5] << 8) | (b[6] << 16) | ((uint32_t)b[7] << 24);
            bits = b[14] | (b[15] << 8);
        } else if (!memcmp(c, "data", 4)) {
            data_off = ftell(f);
            data_size = sz;
            break;
        }
        if (fseek(f, next, SEEK_SET) != 0) break;
    }
    if (!data_off || !(fmt == 1 && bits == 16) && !(fmt == 3 && bits == 32)) {
        fclose(f);
        return 0;
    }
    if (ch < 1 || ch > 32 || sr <= 0 || data_size <= 0 ||
        fseek(f, data_off, SEEK_SET) != 0) {
        fclose(f);
        return 0;
    }
    if (fmt == 3) {
        int n = (int)(data_size / 4);
        float *fbuf = malloc((size_t)n * sizeof(float));
        if (!fbuf || fread(fbuf, sizeof(float), (size_t)n, f) != (size_t)n) {
            free(fbuf);
            fclose(f);
            return 0;
        }
        short *buf = malloc((size_t)n * sizeof(short));
        if (!buf) {
            free(fbuf);
            fclose(f);
            return 0;
        }
        for (int i = 0; i < n; i++) {
            float v = fbuf[i];
            if (v > 1) v = 1;
            if (v < -1) v = -1;
            buf[i] = (short)lrintf(v * 32767.0f);
        }
        free(fbuf);
        fclose(f);
        *samples = buf;
        *frames = n / ch;
        *channels = ch;
        *rate = sr;
        return 1;
    }
    int n = (int)(data_size / 2);
    short *buf = malloc((size_t)n * sizeof(short));
    if (!buf || fread(buf, sizeof(short), (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return 0;
    }
    fclose(f);
    *samples = buf;
    *frames = n / ch;
    *channels = ch;
    *rate = sr;
    return 1;
}

static int write_wav(const char *path, const short *samples, int frames, int channels, int rate)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    uint32_t data = (uint32_t)frames * (uint32_t)channels * 2;
    unsigned char riff[44] = {0};
    memcpy(riff, "RIFF", 4);
    uint32_t rsz = data + 36;
    riff[4] = rsz & 255; riff[5] = (rsz >> 8) & 255; riff[6] = (rsz >> 16) & 255; riff[7] = (rsz >> 24) & 255;
    memcpy(riff + 8, "WAVEfmt ", 8);
    riff[16] = 16; riff[20] = 1; riff[22] = (unsigned char)channels;
    riff[24] = rate & 255; riff[25] = (rate >> 8) & 255; riff[26] = (rate >> 16) & 255; riff[27] = (rate >> 24) & 255;
    uint32_t br = (uint32_t)rate * (uint32_t)channels * 2;
    riff[28] = br & 255; riff[29] = (br >> 8) & 255; riff[30] = (br >> 16) & 255; riff[31] = (br >> 24) & 255;
    riff[32] = (unsigned char)(channels * 2); riff[34] = 16;
    memcpy(riff + 36, "data", 4);
    riff[40] = data & 255; riff[41] = (data >> 8) & 255; riff[42] = (data >> 16) & 255; riff[43] = (data >> 24) & 255;
    if (fwrite(riff, 1, 44, f) != 44 ||
        fwrite(samples, 2, (size_t)frames * channels, f) != (size_t)frames * channels) {
        fclose(f);
        return 0;
    }
    fclose(f);
    return 1;
}

static void set_params(AEffect *e)
{
    const char *spec = getenv("TVED_VST_SETP");
    if (!spec || !*spec || !e->setParameter) return;
    char tmp[2048];
    snprintf(tmp, sizeof tmp, "%s", spec);
    char *save = NULL;
    for (char *tok = strtok_r(tmp, ";,", &save); tok; tok = strtok_r(NULL, ";,", &save)) {
        int idx = atoi(tok);
        char *eq = strchr(tok, '=');
        float val = eq ? (float)atof(eq + 1) : 0.5f;
        if (idx >= 0 && idx < e->numParams)
            ((SetParameterProc)(uintptr_t)e->setParameter)(e, idx, val);
    }
}

static void norm_name(const char *s, char *out, size_t n)
{
    size_t k = 0;
    for (; *s && k + 1 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out[k++] = (char)c;
    }
    out[k] = 0;
}

static void set_program_by_name(AEffect *e)
{
    const char *want = getenv("TVED_VST_PROGRAM");
    if (!want || !*want) return;
    char wn[256];
    norm_name(want, wn, sizeof wn);
    if (!wn[0]) return;
    int orig = (int)dispatch(e, 3, 0, 0, NULL, 0); /* effGetProgram */
    for (int i = 0; i < e->numPrograms; i++) {
        char pn[256] = {0};
        dispatch(e, 29, i, 0, pn, 0); /* effGetProgramNameIndexed */
        if (!pn[0]) {
            dispatch(e, 2, 0, i, NULL, 0); /* effSetProgram */
            dispatch(e, 5, 0, 0, pn, 0);   /* effGetProgramName */
        }
        char pnn[256];
        norm_name(pn, pnn, sizeof pnn);
        if (!strcmp(pnn, wn)) {
            dispatch(e, 2, 0, i, NULL, 0);
            return;
        }
    }
    if (orig >= 0 && orig < e->numPrograms)
        dispatch(e, 2, 0, orig, NULL, 0);
}

static void load_chunk(AEffect *e)
{
    const char *path = getenv("TVED_VST_CHUNKFILE");
    if (!path || !*path) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz > 0) {
        void *buf = malloc((size_t)sz);
        if (buf && fread(buf, 1, (size_t)sz, f) == (size_t)sz)
            dispatch(e, 24, 0, (intptr_t)sz, buf, 0);
        free(buf);
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    OleInitialize(NULL);

    if (argc < 3) {
        fprintf(stderr, "usage: vsthost <plugin.dll> --info\n");
        fprintf(stderr, "       vsthost <plugin.dll> in.wav out.wav [rate]\n");
        return 2;
    }
    const char *dll = argv[1];
    snprintf(g_plugin_dir, sizeof g_plugin_dir, "%s", dll);
    {
        char *b1 = strrchr(g_plugin_dir, '\\');
        char *b2 = strrchr(g_plugin_dir, '/');
        char *b = b1 > b2 ? b1 : b2;
        if (b) *b = 0;
    }

    HMODULE mod = LoadLibraryA(dll);
    if (!mod) {
        fprintf(stderr, "LoadLibrary failed: %lu\n", (unsigned long)GetLastError());
        return 1;
    }
    VSTPluginMain mainfn = (VSTPluginMain)GetProcAddress(mod, "VSTPluginMain");
    if (!mainfn) mainfn = (VSTPluginMain)GetProcAddress(mod, "main");
    if (!mainfn) {
        fprintf(stderr, "no VSTPluginMain/main export\n");
        return 1;
    }
    AEffect *e = mainfn(host_callback);
    if (!e || e->magic != 0x56737450) {
        fprintf(stderr, "VSTPluginMain returned invalid effect\n");
        return 1;
    }

    dispatch(e, 0, 0, 0, NULL, 0); /* effOpen */
    char name[256] = {0}, vendor[256] = {0}, product[256] = {0};
    dispatch(e, 45, 0, 0, name, 0);
    dispatch(e, 47, 0, 0, vendor, 0);
    dispatch(e, 48, 0, 0, product, 0);

    if (argc == 3 && !strcmp(argv[2], "--info")) {
        printf("name=%s\nvendor=%s\nproduct=%s\n", name, vendor, product);
        printf("unique=%08x\nprograms=%d\nparams=%d\ninputs=%d\noutputs=%d\n",
               (unsigned)e->uniqueID, e->numPrograms, e->numParams, e->numInputs, e->numOutputs);
        printf("flags=%08x initialDelay=%d\n", (unsigned)e->flags, e->initialDelay);
        const char *cd = getenv("TVED_VST_CHUNKDUMP");
        if (cd && *cd) {
            void *chunk = NULL;
            intptr_t csz = dispatch(e, 23, 0, 0, &chunk, 0);
            printf("chunk=%lld ptr=%p\n", (long long)csz, chunk);
            if (csz > 0 && chunk) {
                FILE *cf = fopen(cd, "wb");
                if (cf) { fwrite(chunk, 1, (size_t)csz, cf); fclose(cf); }
            }
        }
        for (int i = 0; i < e->numParams && i < 256; i++) {
            char pn[256] = {0};
            dispatch(e, 8, i, 0, pn, 0);
            printf("param%d=%s\n", i, pn);
        }
        fflush(stdout);
        return 0;
    }

    if (argc < 4) return 2;
    short *inbuf = NULL;
    int frames = 0, channels = 0, rate = 0;
    if (!read_wav(argv[2], &inbuf, &frames, &channels, &rate)) {
        fprintf(stderr, "could not read input WAV (16-bit PCM only)\n");
        return 1;
    }
    if (argc > 4) rate = atoi(argv[4]);
    g_rate = rate;

    memset(&g_time, 0, sizeof g_time);
    g_time.sampleRate = rate;
    g_time.tempo = 120.0;
    g_time.timeSigNumerator = 4;
    g_time.timeSigDenominator = 4;
    g_time.flags = 0;

    dispatch(e, 10, 0, 0, NULL, (float)rate); /* effSetSampleRate */
    dispatch(e, 11, 0, (intptr_t)g_block, NULL, 0); /* effSetBlockSize */
    dispatch(e, 21, 0, 0, NULL, 0); /* effSetProcessPrecision float */
    load_chunk(e);
    set_params(e);
    set_program_by_name(e);
    if (getenv("TVED_VST_PARAMS")) {
        for (int i = 0; i < e->numParams && i < 128; i++) {
            char pn[256] = {0};
            dispatch(e, 8, i, 0, pn, 0);
            float v = e->getParameter ? ((GetParameterProc)(uintptr_t)e->getParameter)(e, i) : 0;
            fprintf(stderr, "tved-vsthost: param[%d] %-28s %.6f\n", i, pn, v);
        }
    }
    dispatch(e, 12, 0, 1, NULL, 0); /* effMainsChanged */
    if (e->flags & 0x10000) dispatch(e, 71, 0, 0, NULL, 0); /* effStartProcess, if supported */

    int nin = e->numInputs > 0 ? e->numInputs : 2;
    int nout = e->numOutputs > 0 ? e->numOutputs : 2;
    if (nin > 32) nin = 32;
    if (nout > 32) nout = 32;

    float *ip[32] = {0}, *op[32] = {0};
    for (int c = 0; c < nin; c++) {
        ip[c] = malloc(sizeof(float) * (size_t)g_block);
        if (!ip[c]) return 1;
    }
    for (int c = 0; c < nout; c++) {
        op[c] = malloc(sizeof(float) * (size_t)g_block);
        if (!op[c]) return 1;
    }
    short *outbuf = malloc((size_t)frames * 2 * sizeof(short));
    if (!outbuf) return 1;

    int pos = 0;
    while (pos < frames) {
        int n = frames - pos;
        if (n > g_block) n = g_block;
        g_time.samplePos = pos;
        for (int i = 0; i < n; i++) {
            int at = (pos + i) * channels;
            for (int c = 0; c < nin; c++) {
                int ch = channels > 1 ? (c % channels) : 0;
                ip[c][i] = inbuf[at + ch] / 32768.0f;
            }
        }
        for (int c = 0; c < nout; c++) memset(op[c], 0, sizeof(float) * (size_t)n);
        if (e->processReplacing)
            ((ProcessProc)(uintptr_t)e->processReplacing)(e, ip, op, n);
        else if (e->process)
            ((ProcessProc)(uintptr_t)e->process)(e, ip, op, n);
        for (int i = 0; i < n; i++) {
            float l = nout > 0 ? op[0][i] : 0.0f;
            float r = nout > 1 ? op[1][i] : l;
            if (l > 1) l = 1;
            if (l < -1) l = -1;
            if (r > 1) r = 1;
            if (r < -1) r = -1;
            int at = (pos + i) * 2;
            outbuf[at] = (short)lrintf(l * 32767.0f);
            outbuf[at + 1] = (short)lrintf(r * 32767.0f);
        }
        pos += n;
    }

    dispatch(e, 12, 0, 0, NULL, 0); /* effMainsChanged */
    int ok = write_wav(argv[3], outbuf, frames, 2, rate);
    for (int c = 0; c < nin; c++) free(ip[c]);
    for (int c = 0; c < nout; c++) free(op[c]);
    free(inbuf);
    free(outbuf);
    return ok ? 0 : 1;
}
