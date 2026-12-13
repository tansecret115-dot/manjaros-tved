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
    int32_t processReplacing;
    int32_t processDoubleReplacing;
    char future[56];
};

static int g_block = 512;
static double g_rate = 44100.0;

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

static VstTimeInfo g_time;

static intptr_t host_callback(AEffect *e, int32_t opcode, int32_t index, intptr_t value, void *ptr, float opt)
{
    (void)e; (void)index; (void)ptr; (void)opt;
    switch (opcode) {
    case 1: return 2400;             /* audioMasterVersion */
    case 2: return 1;                /* current unique id */
    case 3: return (intptr_t)g_block;/* idle */
    case 4: return (intptr_t)g_rate; /* sample rate */
    case 5: return (intptr_t)g_block;/* block size */
    case 6: return 0;                /* get current position */
    case 7: return (intptr_t)&g_time;/* get time */
    case 23: return 2;               /* offline process level */
    case 24: return 1;               /* automation read */
    default: return 0;
    }
}

static int dispatch(AEffect *e, int op, int idx, intptr_t val, void *ptr, float opt)
{
    if (!e || !e->dispatcher) return 0;
    return (int)((DispatcherProc)e->dispatcher)(e, op, idx, val, ptr, opt);
}

static void set_param(AEffect *e, int i, float v)
{
    if (e && e->setParameter) ((SetParameterProc)e->setParameter)(e, i, v);
}

static int read_wav(const char *path, short **samples, int *frames, int *channels, int *rate)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) { fclose(f); return 0; }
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
            data_off = ftell(f); data_size = sz;
            break;
        }
        if (fseek(f, next, SEEK_SET) != 0) break;
    }
    if (!data_off || fmt != 1 || bits != 16 || ch < 1 || ch > 2 || sr <= 0) { fclose(f); return 0; }
    if (data_size <= 0) { fclose(f); return 0; }
    if (fseek(f, data_off, SEEK_SET) != 0) { fclose(f); return 0; }
    int n = (int)(data_size / 2);
    short *buf = malloc((size_t)n * sizeof(short));
    if (!buf || fread(buf, sizeof(short), (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return 0; }
    fclose(f);
    *samples = buf; *frames = n / ch; *channels = ch; *rate = sr;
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
    if (fwrite(riff, 1, 44, f) != 44 || fwrite(samples, 2, (size_t)frames * channels, f) != (size_t)frames * channels) {
        fclose(f); return 0;
    }
    fclose(f);
    return 1;
}

static void print_str(AEffect *e, int op, const char *label)
{
    char buf[512] = {0};
    dispatch(e, op, 0, 0, buf, 0);
    printf("%s=%s\n", label, buf);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: vsthost <plugin.dll> --info\n");
        fprintf(stderr, "       vsthost <plugin.dll> in.wav out.wav [rate]\n");
        return 2;
    }
    const char *dll = argv[1];
    HMODULE mod = LoadLibraryA(dll);
    if (!mod) { fprintf(stderr, "LoadLibrary failed: %lu\n", (unsigned long)GetLastError()); return 1; }
    VSTPluginMain mainfn = (VSTPluginMain)GetProcAddress(mod, "VSTPluginMain");
    if (!mainfn) mainfn = (VSTPluginMain)GetProcAddress(mod, "main");
    if (!mainfn) { fprintf(stderr, "no VSTPluginMain/main export\n"); return 1; }
    AEffect *e = mainfn(host_callback);
    if (!e || e->magic != 0x56737450) { fprintf(stderr, "VSTPluginMain returned invalid effect\n"); return 1; }

    dispatch(e, 0, 0, 0, NULL, 0); /* effOpen */
    char name[256] = {0}, vendor[256] = {0}, product[256] = {0};
    dispatch(e, 45, 0, 0, name, 0);
    dispatch(e, 47, 0, 0, vendor, 0);
    dispatch(e, 48, 0, 0, product, 0);

    if (argc == 3 && !strcmp(argv[2], "--info")) {
        printf("name=%s\nvendor=%s\nproduct=%s\n", name, vendor, product);
        printf("unique=%08x\nprograms=%d\nparams=%d\ninputs=%d\noutputs=%d\n",
               (unsigned)e->uniqueID, e->numPrograms, e->numParams, e->numInputs, e->numOutputs);
        for (int i = 0; i < e->numParams && i < 256; i++) {
            char pn[256] = {0};
            dispatch(e, 8, i, 0, pn, 0);
            printf("param%d=%s\n", i, pn);
        }
        dispatch(e, 1, 0, 0, NULL, 0); /* effClose */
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
    g_time.flags = (1 << 1) | (1 << 2) | (1 << 3); /* sampleRate, tempo, timeSig */
    dispatch(e, 10, 0, 0, NULL, (float)rate); /* effSetSampleRate */
    dispatch(e, 11, 0, (intptr_t)g_block, NULL, 0); /* effSetBlockSize */
    dispatch(e, 21, 0, 0, NULL, 0); /* effSetProcessPrecision float */
    dispatch(e, 12, 0, 1, NULL, 0); /* effMainsChanged */
    if (e->flags & 0x10000) dispatch(e, 71, 0, 0, NULL, 0); /* effStartProcess, if supported */

    short *outbuf = malloc((size_t)frames * 2 * sizeof(short));
    if (!outbuf) { free(inbuf); return 1; }
    float *inl = malloc(sizeof(float) * (size_t)g_block);
    float *inr = malloc(sizeof(float) * (size_t)g_block);
    float *outl = malloc(sizeof(float) * (size_t)g_block);
    float *outr = malloc(sizeof(float) * (size_t)g_block);
    if (!inl || !inr || !outl || !outr) return 1;
    int pos = 0;
    while (pos < frames) {
        int n = frames - pos; if (n > g_block) n = g_block;
        for (int i = 0; i < n; i++) {
            int at = (pos + i) * channels;
            float l = inbuf[at] / 32768.0f;
            float r = channels > 1 ? inbuf[at + 1] / 32768.0f : l;
            inl[i] = l; inr[i] = r;
        }
        float *ip[2] = {inl, inr};
        float *op[2] = {outl, outr};
        if (e->processReplacing) ((ProcessProc)(uintptr_t)e->processReplacing)(e, ip, op, n);
        else if (e->process) ((ProcessProc)(uintptr_t)e->process)(e, ip, op, n);
        else memset(outl, 0, sizeof(float) * (size_t)n), memset(outr, 0, sizeof(float) * (size_t)n);
        for (int i = 0; i < n; i++) {
            float l = outl[i], r = outr[i];
            if (l > 1) l = 1; if (l < -1) l = -1;
            if (r > 1) r = 1; if (r < -1) r = -1;
            int at = (pos + i) * 2;
            outbuf[at] = (short)lrintf(l * 32767.0f);
            outbuf[at + 1] = (short)lrintf(r * 32767.0f);
        }
        pos += n;
    }
    dispatch(e, 12, 0, 0, NULL, 0);
    dispatch(e, 1, 0, 0, NULL, 0);
    int ok = write_wav(argv[3], outbuf, frames, 2, rate);
    free(inl); free(inr); free(outl); free(outr); free(inbuf); free(outbuf);
    return ok ? 0 : 1;
}
