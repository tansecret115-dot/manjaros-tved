#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/plugprovider.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/processdata.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/vstspeaker.h"
#include "public.sdk/source/vst/utility/stringconvert.h"

#include <cstdio>
#include <cstdint>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <windows.h>

using namespace Steinberg;
using namespace Steinberg::Vst;

static int read_wav(const char *path, std::vector<short> &samples, int &frames, int &channels, int &rate)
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
    if (!data_off || !(((fmt == 1 || fmt == 0xFFFE) && bits == 16) || (fmt == 3 && bits == 32)) ||
        ch < 1 || ch > 32 || sr <= 0) { fclose(f); return 0; }
    if (fseek(f, data_off, SEEK_SET) != 0) { fclose(f); return 0; }
    int n = 0;
    if (fmt == 3) {
        n = (int)(data_size / 4);
        std::vector<float> fbuf((size_t)n);
        if (fread(fbuf.data(), 4, (size_t)n, f) != (size_t)n) { fclose(f); return 0; }
        samples.resize((size_t)n);
        for (int i = 0; i < n; i++) {
            float v = fbuf[(size_t)i];
            if (v > 1) v = 1;
            if (v < -1) v = -1;
            samples[(size_t)i] = (short)lrintf(v * 32767.0f);
        }
    } else {
        n = (int)(data_size / 2);
        samples.resize((size_t)n);
        if (fread(samples.data(), 2, (size_t)n, f) != (size_t)n) { fclose(f); return 0; }
    }
    fclose(f);
    frames = n / ch; channels = ch; rate = sr;
    return 1;
}

static int write_wav(const char *path, const std::vector<short> &samples, int frames, int channels, int rate)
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
    if (fwrite(riff, 1, 44, f) != 44 || fwrite(samples.data(), 2, (size_t)frames * channels, f) != (size_t)frames * channels) {
        fclose(f); return 0;
    }
    fclose(f);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: vst3host <plugin.vst3> [in.wav out.wav [rate]]\n");
        return 2;
    }
    std::string error;
    auto module = VST3::Hosting::Module::create(argv[1], error);
    if (!module) {
        fprintf(stderr, "could not load module: %s\n", error.c_str());
        return 1;
    }
    auto factory = module->getFactory();
    VST3::Hosting::ClassInfo info;
    bool found = false;
    for (auto &ci : factory.classInfos()) {
        if (getenv("TVED_VST3_VERBOSE"))
            fprintf(stderr, "class: %s category=%s\n", ci.name().c_str(), ci.category().c_str());
        if (ci.category() == kVstAudioEffectClass) {
            info = ci; found = true; break;
        }
    }
    if (!found) { fprintf(stderr, "no audio effect class\n"); return 1; }

    auto host = new HostApplication();
    PluginContextFactory::instance().setPluginContext(host);
    PlugProvider provider(factory, info, true);
    if (!provider.initialize()) { fprintf(stderr, "provider initialize failed\n"); return 1; }
    auto component = provider.getComponentPtr();
    auto controller = provider.getControllerPtr();
    if (!component) { fprintf(stderr, "no component\n"); return 1; }
    auto processor = U::cast<IAudioProcessor>(component);
    if (!processor) { fprintf(stderr, "no audio processor\n"); return 1; }

    if (argc == 3 && !strcmp(argv[2], "--params")) {
        if (!controller) { fprintf(stderr, "no edit controller\n"); return 1; }
        int32 np = controller->getParameterCount();
        printf("parameters=%d\n", np);
        for (int32 i = 0; i < np; i++) {
            ParameterInfo pi = {};
            if (controller->getParameterInfo(i, pi) != kResultOk) continue;
            String128 valstr = {};
            controller->getParamStringByValue(pi.id, controller->getParamNormalized(pi.id), valstr);
            printf("id=%u title=%s short=%s units=%s steps=%d default=%.6f current=%.6f value=%s flags=%08x\n",
                   (unsigned)pi.id,
                   Steinberg::Vst::StringConvert::convert(pi.title).c_str(),
                   Steinberg::Vst::StringConvert::convert(pi.shortTitle).c_str(),
                   Steinberg::Vst::StringConvert::convert(pi.units).c_str(),
                   (int)pi.stepCount, pi.defaultNormalizedValue,
                   controller->getParamNormalized(pi.id),
                   Steinberg::Vst::StringConvert::convert(valstr).c_str(),
                   (unsigned)pi.flags);
        }
        return 0;
    }
    if (argc == 2) {
        int32 nin = component->getBusCount(kAudio, kInput);
        int32 nout = component->getBusCount(kAudio, kOutput);
        printf("inputs=%d outputs=%d\n", nin, nout);
        for (int32 i = 0; i < nin; i++) {
            BusInfo bi = {};
            component->getBusInfo(kAudio, kInput, i, bi);
            SpeakerArrangement arr = 0;
            processor->getBusArrangement(kInput, i, arr);
            printf("in[%d] channels=%d type=%d arr=%08x name=%s\n", i, bi.channelCount, bi.busType, arr, bi.name);
        }
        for (int32 i = 0; i < nout; i++) {
            BusInfo bi = {};
            component->getBusInfo(kAudio, kOutput, i, bi);
            SpeakerArrangement arr = 0;
            processor->getBusArrangement(kOutput, i, arr);
            printf("out[%d] channels=%d type=%d arr=%08x name=%s\n", i, bi.channelCount, bi.busType, arr, bi.name);
        }
        return 0;
    }

    if (argc < 4) return 2;
    std::vector<short> input;
    int frames = 0, channels = 0, rate = 0;
    if (!read_wav(argv[2], input, frames, channels, rate)) {
        fprintf(stderr, "could not read input WAV\n");
        return 1;
    }
    if (argc > 4) rate = atoi(argv[4]);

    ProcessSetup setup = {};
    setup.processMode = kOffline;
    setup.symbolicSampleSize = kSample32;
    setup.maxSamplesPerBlock = 512;
    setup.sampleRate = rate;
    {
        int32 ni = component->getBusCount(kAudio, kInput);
        int32 no = component->getBusCount(kAudio, kOutput);
        for (int32 i = 0; i < ni; i++) component->activateBus(kAudio, kInput, i, true);
        for (int32 i = 0; i < no; i++) component->activateBus(kAudio, kOutput, i, true);
    }
    if (processor->setupProcessing(setup) != kResultOk) {
        fprintf(stderr, "setupProcessing failed\n");
        return 1;
    }
    if (component->setActive(true) != kResultOk) {
        fprintf(stderr, "setActive failed\n");
        return 1;
    }
    if (processor->setProcessing(true) != kResultOk) {
        fprintf(stderr, "setProcessing failed\n");
        return 1;
    }

    HostProcessData data;
    if (!data.prepare(*component, setup.maxSamplesPerBlock, kSample32)) {
        fprintf(stderr, "prepare failed\n");
        return 1;
    }

    for (int32 i = 0; i < data.numInputs; i++) data.inputs[i].silenceFlags = 0;
    for (int32 i = 0; i < data.numOutputs; i++) data.outputs[i].silenceFlags = 0;
    std::vector<short> output((size_t)frames * 2);
    std::vector<float> inl(512), inr(512), outl(512), outr(512);
    ProcessContext ctx = {};
    ctx.sampleRate = rate;
    ctx.tempo = 120;
    ctx.timeSigNumerator = 4;
    ctx.timeSigDenominator = 4;
    ctx.state = ProcessContext::kPlaying | ProcessContext::kTempoValid |
                ProcessContext::kTimeSigValid;
    data.processContext = &ctx;

    int pos = 0;
    while (pos < frames) {
        int n = frames - pos; if (n > 512) n = 512;
        for (int i = 0; i < n; i++) {
            int at = (pos + i) * channels;
            float l = input[at] / 32768.0f;
            float r = channels > 1 ? input[at + 1] / 32768.0f : l;
            inl[i] = l; inr[i] = r;
        }
        for (int c = 0; c < data.numInputs; c++) {
            if (data.inputs[c].numChannels > 0 && data.inputs[c].channelBuffers32)
                memcpy(data.inputs[c].channelBuffers32[0], inl.data(), sizeof(float) * n);
            if (data.inputs[c].numChannels > 1 && data.inputs[c].channelBuffers32)
                memcpy(data.inputs[c].channelBuffers32[1], inr.data(), sizeof(float) * n);
        }
        for (int c = 0; c < data.numOutputs; c++) {
            for (int ch = 0; ch < data.outputs[c].numChannels; ch++)
                if (data.outputs[c].channelBuffers32)
                    memset(data.outputs[c].channelBuffers32[ch], 0, sizeof(float) * n);
        }
        data.numSamples = n;
        ctx.projectTimeSamples = pos;
        tresult tr = processor->process(data);
        if (tr != kResultOk) fprintf(stderr, "process failed at %d: %d\n", pos, (int)tr);
        for (int i = 0; i < n; i++) {
            float l = 0, r = 0;
            if (data.numOutputs > 0 && data.outputs[0].numChannels > 0 && data.outputs[0].channelBuffers32)
                l = data.outputs[0].channelBuffers32[0][i];
            if (data.numOutputs > 0 && data.outputs[0].numChannels > 1 && data.outputs[0].channelBuffers32)
                r = data.outputs[0].channelBuffers32[1][i];
            if (l > 1) l = 1; if (l < -1) l = -1;
            if (r > 1) r = 1; if (r < -1) r = -1;
            int at = (pos + i) * 2;
            output[at] = (short)lrintf(l * 32767.0f);
            output[at + 1] = (short)lrintf(r * 32767.0f);
        }
        pos += n;
    }
    processor->setProcessing(false);
    component->setActive(false);
    data.unprepare();
    int ok = write_wav(argv[3], output, frames, 2, rate);
    return ok ? 0 : 1;
}
