// mixer output through XAudio2, or OpenAL on Linux
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmreg.h>
#include <xaudio2.h>
#else
#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>

#include <algorithm>
#include <cmath>
#endif

#include <atomic>
#include <chrono>
#include <future>
#include <optional>
#include <thread>
#include <vector>

#include "audio/audio.h"
#include "core/log.h"

namespace audio {

namespace {

// the console's stereo downmix in the DOLBY image: centre and back pair at -3 dB, no sub
constexpr float kCentreFold = 0.707f;
constexpr float kBackFold = 0.707f;
#ifdef _WIN32
constexpr DWORD kFront = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY;
constexpr DWORD kBack = SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
constexpr DWORD kSide = SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;
// the speaker of each source channel, in the bins' order
constexpr DWORD kSourceSpeaker[kChannels] = {SPEAKER_FRONT_LEFT, SPEAKER_FRONT_RIGHT, SPEAKER_FRONT_CENTER,
                                             SPEAKER_LOW_FREQUENCY, SPEAKER_BACK_LEFT, SPEAKER_BACK_RIGHT};
#endif

std::atomic<bool> g_surround{false};
std::atomic<bool> g_mono{false};
std::atomic<uint32_t> g_mode{kOutputAuto};
std::atomic<bool> g_mode_changed{false};

#ifdef _WIN32
// XAudio2 stops for good once its device goes (unplugged, an HDMI display changing mode)
struct DeviceWatch : IXAudio2EngineCallback {
    std::atomic<bool> lost{false};
    void STDMETHODCALLTYPE OnProcessingPassStart() override {}
    void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnCriticalError(HRESULT) override { lost = true; }
};
DeviceWatch g_device;
#endif

#ifdef _WIN32
constexpr const char* kBackend = "XAudio2";
#else
constexpr const char* kBackend = "OpenAL";
#endif

constexpr uint32_t kFrames = kRate / 100;  // 10 ms
constexpr uint32_t kRetryBlocks = 100;     // a second between tries to open a device

#ifdef _WIN32
struct Output {
    IXAudio2* xa = nullptr;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
};

// the master's speakers have a centre, a sub and a back or side pair
bool HasSurround(DWORD mask) {
    bool back = (mask & kBack) == kBack;
    bool side = (mask & kSide) == kSide;
    return (mask & kFront) == kFront && (back || side);
}

bool WantSurround(uint32_t mode, DWORD mask) {
    if (mode == kOutputAuto) return HasSurround(mask);
    return mode == kOutputSurround;
}

WAVEFORMATEXTENSIBLE MixFormat() {
    // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: ksmedia.h needs ks.h, which breaks GUID_NULL
    static const GUID kFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
    WAVEFORMATEXTENSIBLE wf{};
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = kChannels;
    wf.Format.nSamplesPerSec = kRate;
    wf.Format.wBitsPerSample = 32;
    wf.Format.nBlockAlign = kChannels * sizeof(float);
    wf.Format.nAvgBytesPerSec = kRate * kChannels * sizeof(float);
    wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask = kFront | kBack;
    wf.SubFormat = kFloat;
    return wf;
}

// output index of a speaker in a channel mask, outputs follow the mask's bit order
int OutputOf(DWORD mask, DWORD speaker) {
    if (!(mask & speaker)) return -1;
    DWORD below = mask & (speaker - 1);
    int index = 0;
    for (; below; below &= below - 1) index++;
    return index;
}

// every source channel on its own speaker, the back pair on the side pair when the master has no back pair
std::vector<float> SurroundMatrix(DWORD mask, uint32_t outputs) {
    std::vector<float> m(outputs * kChannels, 0.0f);
    bool no_back = (mask & kBack) != kBack;
    for (uint32_t s = 0; s < kChannels; s++) {
        DWORD speaker = kSourceSpeaker[s];
        if (no_back && speaker == SPEAKER_BACK_LEFT) speaker = SPEAKER_SIDE_LEFT;
        if (no_back && speaker == SPEAKER_BACK_RIGHT) speaker = SPEAKER_SIDE_RIGHT;
        int o = OutputOf(mask, speaker);
        if (o >= 0) m[o * kChannels + s] = 1.0f;
    }
    return m;
}
#endif

// L = FL + kCentreFold C + kBackFold BL and R = FR + kCentreFold C + kBackFold BR without the sub, on the first two
// outputs. Mono, or a mono master, hears the average of the two, as the console's mono downmix.
std::vector<float> FoldToStereo(uint32_t outputs, bool mono) {
    static const float kLeft[kChannels] = {1, 0, kCentreFold, 0, kBackFold, 0};
    static const float kRight[kChannels] = {0, 1, kCentreFold, 0, 0, kBackFold};
    std::vector<float> m(outputs * kChannels, 0.0f);
    bool average = mono || outputs == 1;
    for (uint32_t s = 0; s < kChannels; s++) {
        float left = kLeft[s];
        float right = kRight[s];
        if (average) {
            left = (kLeft[s] + kRight[s]) * 0.5f;
            right = left;
        }
        m[s] = left;
        if (outputs > 1) m[kChannels + s] = right;
    }
    return m;
}

#ifdef _WIN32
uint32_t MasterOutputs(IXAudio2MasteringVoice* master) {
    XAUDIO2_VOICE_DETAILS details{};
    master->GetVoiceDetails(&details);
    return details.InputChannels;
}

DWORD MasterMask(IXAudio2MasteringVoice* master, uint32_t outputs) {
    DWORD mask = 0;
    master->GetChannelMask(&mask);
    // a stereo device that names no speakers is the front pair
    if (!mask && outputs == 2) mask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    return mask;
}
#endif

const char* OutputName() {
    if (g_mono) return "mono";
    return g_surround ? "5.1" : "stereo";
}

#ifdef _WIN32
void ApplyMatrix(Output& out) {
    uint32_t outputs = MasterOutputs(out.master);
    DWORD mask = MasterMask(out.master, outputs);
    uint32_t mode = g_mode;
    g_surround = WantSurround(mode, mask);
    g_mono = mode == kOutputMono;
    // a 5.1 mix on a device without 5.1 speakers is folded to stereo
    bool own_speakers = g_surround && HasSurround(mask);
    std::vector<float> m = own_speakers ? SurroundMatrix(mask, outputs) : FoldToStereo(outputs, g_mono);
    out.voice->SetOutputMatrix(out.master, kChannels, outputs, m.data());
    LOGR("audio: %s output, %u device channels", OutputName(), outputs);
}

void Close(Output& out) {
    if (out.voice) out.voice->DestroyVoice();
    if (out.master) out.master->DestroyVoice();
    if (out.xa) out.xa->Release();
    out = Output{};
}

std::optional<Output> Open() {
    g_device.lost = false;
    Output out;
    WAVEFORMATEXTENSIBLE wf = MixFormat();
    bool ok = SUCCEEDED(XAudio2Create(&out.xa, 0, XAUDIO2_DEFAULT_PROCESSOR));
    ok = ok && SUCCEEDED(out.xa->RegisterForCallbacks(&g_device));
    ok = ok && SUCCEEDED(out.xa->CreateMasteringVoice(&out.master));
    ok = ok && SUCCEEDED(out.xa->CreateSourceVoice(&out.voice, &wf.Format));
    if (!ok) {
        Close(out);
        return std::nullopt;
    }
    ApplyMatrix(out);
    return out;
}
#endif

// one sleep of the output loops
#ifdef _WIN32
void Nap() { Sleep(2); }
#else
void Nap() { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
#endif

// with no device the mix still runs at its rate, so the title's sounds play out and end
void RenderUnheard(const std::function<void(float*, uint32_t)>& render) {
    std::vector<float> buf(kFrames * kChannels);
    auto start = std::chrono::steady_clock::now();
    for (uint32_t done = 0; done < kRetryBlocks;) {
        auto due = std::chrono::steady_clock::now() - start;
        for (; done < kRetryBlocks && done * std::chrono::milliseconds(10) < due; done++) render(buf.data(), kFrames);
        Nap();
    }
}

#ifdef _WIN32
void Pump(Output& out, const std::function<void(float*, uint32_t)>& render) {
    out.voice->Start();
    constexpr uint32_t kMinQueued = 3;
    constexpr uint32_t kMaxQueued = 10;
    // one slot more than can be queued, so the one rendered is never one XAudio2 still reads
    constexpr uint32_t kSlots = kMaxQueued + 1;
    std::vector<float> bufs(kSlots * kFrames * kChannels);
    uint32_t depth = kMinQueued;
    for (uint32_t n = 0;;) {
        if (g_device.lost) return;
        if (g_mode_changed.exchange(false)) ApplyMatrix(out);
        XAUDIO2_VOICE_STATE st;
        out.voice->GetState(&st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        // a starved voice crackles: queue one buffer more each time, up to kMaxQueued
        if (n && !st.BuffersQueued && depth < kMaxQueued) {
            depth++;
            LOGI("audio: output starved, queueing %u ms", depth * 10);
        }
        if (st.BuffersQueued >= depth) {
            Sleep(2);
            continue;
        }
        float* b = &bufs[(n % kSlots) * kFrames * kChannels];
        render(b, kFrames);
        XAUDIO2_BUFFER xb{};
        xb.AudioBytes = kFrames * kChannels * sizeof(float);
        xb.pAudioData = reinterpret_cast<const BYTE*>(b);
        out.voice->SubmitSourceBuffer(&xb);
        n++;  // only a submitted buffer takes a slot, XAudio2 still reads the queued ones
    }
}

#else

// OpenAL (OpenAL Soft's extensions: float and 5.1 buffers, the device's output mode). The mix is queued on one source as
// 10 ms buffers; 5.1 goes to a device that has the speakers, everything else is folded to stereo here, as the Windows
// output does, rather than by the library's own downmix.
constexpr uint32_t kMinQueued = 3;
constexpr uint32_t kMaxQueued = 10;
constexpr uint32_t kBuffers = kMaxQueued + 1;

struct Output {
    ALCdevice* device = nullptr;
    ALCcontext* context = nullptr;
    ALuint source = 0;
    std::vector<ALuint> buffers;  // all of them
    std::vector<ALuint> idle;     // those not queued
    ALenum surround_format = 0;   // 0 when the library has no 5.1 buffers
    bool float32 = false;
    bool device_surround = false;  // the device has a centre, a sub and a back or side pair
    unsigned device_channels = 2;
    bool six = false;              // 5.1 is queued as it is, else the stereo fold
    std::vector<float> fold;       // the fold's matrix, 2 rows of kChannels
};

bool WantSurround(uint32_t mode, bool device_surround) {
    if (mode == kOutputAuto) return device_surround;
    return mode == kOutputSurround;
}

// the speakers the device was opened with, from the library's output mode
void ReadDevice(Output& out) {
    out.device_surround = false;
    out.device_channels = 2;
    if (!alcIsExtensionPresent(out.device, "ALC_SOFT_output_mode")) return;
    ALCint mode = 0;
    alcGetIntegerv(out.device, ALC_OUTPUT_MODE_SOFT, 1, &mode);
    switch (mode) {
        case ALC_MONO_SOFT: out.device_channels = 1; break;
        case ALC_QUAD_SOFT: out.device_channels = 4; break;
        case ALC_SURROUND_5_1_SOFT: out.device_channels = 6; break;
        case ALC_SURROUND_6_1_SOFT: out.device_channels = 7; break;
        case ALC_SURROUND_7_1_SOFT: out.device_channels = 8; break;
        default: break;
    }
    out.device_surround = out.surround_format && out.device_channels >= 6;
}

// the queue holds one format: a change of it empties the queue
void Unqueue(Output& out) {
    alSourceStop(out.source);
    alSourcei(out.source, AL_BUFFER, 0);
    out.idle = out.buffers;
}

void ApplyMode(Output& out) {
    uint32_t mode = g_mode;
    g_surround = WantSurround(mode, out.device_surround);
    g_mono = mode == kOutputMono;
    // a 5.1 mix on a device without 5.1 speakers is folded to stereo
    bool six = g_surround && out.device_surround;
    if (six != out.six) Unqueue(out);
    out.six = six;
    out.fold = FoldToStereo(2, g_mono);
    LOGR("audio: %s output, %u device channels", OutputName(), out.device_channels);
}

void Close(Output& out) {
    if (out.source) {
        alSourceStop(out.source);
        alSourcei(out.source, AL_BUFFER, 0);
        alDeleteSources(1, &out.source);
    }
    if (!out.buffers.empty()) alDeleteBuffers(ALsizei(out.buffers.size()), out.buffers.data());
    alcMakeContextCurrent(nullptr);
    if (out.context) alcDestroyContext(out.context);
    if (out.device) alcCloseDevice(out.device);
    out = Output{};
}

std::optional<Output> Open() {
    Output out;
    out.device = alcOpenDevice(nullptr);
    if (out.device) out.context = alcCreateContext(out.device, nullptr);
    bool ok = out.context && alcMakeContextCurrent(out.context);
    if (ok) {
        alGetError();
        alGenSources(1, &out.source);
        out.buffers.resize(kBuffers);
        alGenBuffers(ALsizei(kBuffers), out.buffers.data());
        ok = alGetError() == AL_NO_ERROR;
    }
    if (!ok) {
        out.buffers.clear();  // none were made
        Close(out);
        return std::nullopt;
    }
    out.idle = out.buffers;
    out.float32 = alIsExtensionPresent("AL_EXT_FLOAT32");
    if (alIsExtensionPresent("AL_EXT_MCFORMATS")) out.surround_format = alGetEnumValue("AL_FORMAT_51CHN32");
    alSourcei(out.source, AL_SOURCE_RELATIVE, AL_TRUE);  // played as it is, not placed in a scene
    ReadDevice(out);
    ApplyMode(out);
    return out;
}

// the device went (unplugged, the sound server restarted): the library reports it
bool Lost(const Output& out) {
    ALCint connected = 1;
    alcGetIntegerv(out.device, ALC_CONNECTED, 1, &connected);
    return !connected;
}

// the mix, in the format the queue holds
bool Submit(Output& out, ALuint buffer, const float* mix) {
    alGetError();
    if (out.six) {
        alBufferData(buffer, out.surround_format, mix, ALsizei(kFrames * kChannels * sizeof(float)), ALsizei(kRate));
    } else {
        std::vector<float> stereo(kFrames * 2);
        for (uint32_t f = 0; f < kFrames; f++) {
            const float* in = mix + f * kChannels;
            float l = 0.0f, r = 0.0f;
            for (uint32_t s = 0; s < kChannels; s++) {
                l += out.fold[s] * in[s];
                r += out.fold[kChannels + s] * in[s];
            }
            stereo[f * 2] = l;
            stereo[f * 2 + 1] = r;
        }
        if (out.float32) {
            alBufferData(buffer, AL_FORMAT_STEREO_FLOAT32, stereo.data(), ALsizei(stereo.size() * sizeof(float)), ALsizei(kRate));
        } else {
            std::vector<int16_t> pcm(stereo.size());
            for (size_t i = 0; i < stereo.size(); i++) pcm[i] = int16_t(std::lround(std::clamp(stereo[i], -1.0f, 1.0f) * 32767.0f));
            alBufferData(buffer, AL_FORMAT_STEREO16, pcm.data(), ALsizei(pcm.size() * sizeof(int16_t)), ALsizei(kRate));
        }
    }
    return alGetError() == AL_NO_ERROR;
}

void Pump(Output& out, const std::function<void(float*, uint32_t)>& render) {
    std::vector<float> mix(kFrames * kChannels);
    uint32_t depth = kMinQueued;
    uint32_t polls = 0;
    for (uint32_t n = 0;;) {
        if (++polls % 50 == 0 && Lost(out)) return;
        if (g_mode_changed.exchange(false)) ApplyMode(out);
        // buffers the source has played are free again
        ALint processed = 0;
        alGetSourcei(out.source, AL_BUFFERS_PROCESSED, &processed);
        while (processed-- > 0) {
            ALuint b = 0;
            alSourceUnqueueBuffers(out.source, 1, &b);
            out.idle.push_back(b);
        }
        ALint queued = 0, state = 0;
        alGetSourcei(out.source, AL_BUFFERS_QUEUED, &queued);
        alGetSourcei(out.source, AL_SOURCE_STATE, &state);
        // a starved voice crackles: queue one buffer more each time, up to kMaxQueued
        if (n && !queued && depth < kMaxQueued) {
            depth++;
            LOGI("audio: output starved, queueing %u ms", depth * 10);
        }
        // starts once the queue is as deep as it should be, and again after a starve, which stops the source
        if (state != AL_PLAYING && uint32_t(queued) >= depth) alSourcePlay(out.source);
        if (uint32_t(queued) >= depth || out.idle.empty()) {
            Nap();
            continue;
        }
        ALuint b = out.idle.back();
        out.idle.pop_back();
        render(mix.data(), kFrames);
        if (Submit(out, b, mix.data())) {
            alSourceQueueBuffers(out.source, 1, &b);
        } else {
            out.idle.push_back(b);
            LOGE("audio: OpenAL refused a buffer (0x%x)", unsigned(alGetError()));
            return;  // the output is opened again
        }
        n++;
    }
}

#endif

}  // namespace

bool IsSurround() { return g_surround; }

bool IsMono() { return g_mono; }

void SetOutputMode(uint32_t mode) {
    if (g_mode.exchange(mode) != mode) g_mode_changed = true;
}

void StartOutput(std::function<void(float*, uint32_t)> render) {
    std::promise<void> opened;
    std::future<void> known = opened.get_future();
    std::thread([render, opened = std::move(opened)]() mutable {
#ifdef _WIN32
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
        std::optional<Output> out = Open();
        opened.set_value();
        if (!out) LOGE("audio: %s unavailable, no sound", kBackend);
        for (;;) {
            if (out) {
                Pump(*out, render);
                Close(*out);
                LOGR("audio: output device lost, reopening");
            } else {
                RenderUnheard(render);
            }
            out = Open();
        }
    }).detach();
    known.wait();
}

}  // namespace audio
