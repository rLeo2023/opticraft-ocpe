#include "net/minecraft/src/SoundManager.h"
#include "platform/Log.h"

#ifdef PSP_PLATFORM

#include <pspaudio.h>
#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <pspsysmem.h>
#include <pspthreadman.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "net/minecraft/src/EntityLiving.h"
#include "net/minecraft/src/GameSettings.h"
#include "net/minecraft/src/SoundPoolEntry.h"
#include "platform/Storage.h"
#include "platform/audio/AdpAssetDecode.h"
#include "platform/audio/AudioAssetFormat.h"
#include "platform/audio/AudioConvert.h"
#include "platform/audio/AudioSpatialization.h"
#include "platform/storage/AssetPak.h"
#include "psp/system/PspBootstrap.h"
#include "psp/system/PspMeOffload.h"

namespace
{
// Native PSP hardware output rate for sceAudio (matches Minecraft-beta-1.7.3-PSP-main).
constexpr int PSP_AUDIO_RATE = 44100;
constexpr int PSP_AUDIO_SAMPLES = 512; // ~11.6 ms per buffer (tight footstep latency)
constexpr int PSP_MAX_SFX_VOICES = 12;
constexpr float PSP_MUSIC_GAIN_BOOST = 1.6f; // calm*.pcm peaks around ~21% full scale
static std::size_t s_maxSampleCacheBytes = 3u * 1024u * 1024u;

struct PspDecodedSample
{
    std::vector<std::int16_t> pcm; // mono or interleaved stereo s16
    int channels = 1;
    int sampleRate = 22050;
    std::size_t frames = 0;
    std::size_t byteSize = 0;
    std::uint64_t lastUsed = 0;
    bool failed = false;
};

struct PspActiveVoice
{
    bool active = false;
    bool isMusic = false;
    std::vector<std::int16_t> ownedPcm;
    const std::int16_t *pcm = nullptr;
    int channels = 1;
    std::uint32_t frames = 0;
    std::uint32_t frameIdx = 0;
    std::uint32_t frac16 = 0;
    std::uint32_t stepInt = 0;
    std::uint32_t stepFrac16 = 0;
    int gainFixed = 256; // 0..512+ (clamped at 32-bit mix)
    std::uint64_t startOrder = 0;
    bool streaming = false;          // raw .pcm streamed in 32 KB windows
    bool streamFromPak = false;      // true when reading directly via dedicated sceIo fd
    std::uint32_t streamPakOffset = 0;
    std::string streamPath;
    std::uint32_t streamTotal = 0;   // total mono frames in the stream
};

int s_audioChannel = -1;
SceUID s_audioThread = -1;
SceUID s_musicIoThread = -1;
SceUID s_audioMutex = -1;
SceUID s_audioReadySema = -1;
SceUID s_musicIoSema = -1;
SceUID s_streamPakFd = -1;
volatile bool s_audioRunning = false;

// Incremental footstep/UI sample pre-warming cursor (1 file per tick).
const char *const kPrewarmKeys[] = {
    "step.grass", "step.stone", "step.wood", "step.gravel",
    "step.sand", "step.cloth", "step.snow", "random.click"
};
constexpr std::size_t kPrewarmKeyCount = sizeof(kPrewarmKeys) / sizeof(kPrewarmKeys[0]);
std::size_t s_prewarmKeyIdx = 0;
std::size_t s_prewarmVarIdx = 0;

AudioListenerState s_listener{};
float s_soundVolume = 1.0f;
float s_musicVolume = 1.0f;
std::uint64_t s_useCounter = 0;
std::size_t s_cachedBytes = 0;
std::unordered_map<std::string, PspDecodedSample> s_sampleCache;
PspActiveVoice s_sfxVoices[PSP_MAX_SFX_VOICES];
PspActiveVoice s_musicVoice;
float s_musicGain = PSP_MUSIC_GAIN_BOOST;

std::int16_t s_audioBuf[2][PSP_AUDIO_SAMPLES * 2] __attribute__((aligned(64)));
std::int32_t s_mixAccum[PSP_AUDIO_SAMPLES * 2] __attribute__((aligned(64)));

// Dual-slot ping-pong streaming ring buffer (2 x 32 KB = ~1.48 s buffered ahead).
// Filled exclusively by the low-priority OptiCraftAudIO thread so the real-time
// audio thread never touches Memory Stick I/O.
constexpr std::uint32_t kMusicWinFrames = 16384;
std::int16_t s_musicSlot[2][kMusicWinFrames] __attribute__((aligned(64)));
std::uint32_t s_slotStart[2] = {0, 0};
std::uint32_t s_slotFrames[2] = {0, 0};
std::uint64_t s_slotOwner[2] = {0, 0};
int s_lastFilledSlot = 1;
int s_lastMixSlot = -1;

// Bounded per-session diagnostic log (overwritten once per launch, capped at 16 lines).
int s_diagLines = 0;
bool s_diagCreated = false;
unsigned int s_statAddSfx = 0;
unsigned int s_statAddMus = 0;
unsigned int s_statPlayFx = 0;
unsigned int s_statPlay3d = 0;
unsigned int s_statPlayMus = 0;
unsigned int s_statBuffers = 0;
unsigned int s_statActiveMixes = 0;
unsigned int s_statNonZeroBufs = 0;
int s_statMaxPeak = 0;
bool s_reportedFirstNonZero = false;

static void audioDiag(const char *fmt, ...)
{
#if !defined(MC_LOG_LEVEL) || MC_LOG_LEVEL == 0
    (void)fmt;
    return;
#else
    if (s_diagLines >= 16)
        return;
    ++s_diagLines;
    char buf[240];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    const std::size_t len = static_cast<std::size_t>(n) < sizeof(buf)
        ? static_cast<std::size_t>(n) : sizeof(buf) - 1u;
    if (!s_diagCreated)
    {
        s_diagCreated = true;
        PlatformStorage::writeFile("audio_diag.txt", buf, len);
    }
    else
    {
        PlatformStorage::appendFile("audio_diag.txt", buf, len);
    }
#endif
}

inline void audioLock()
{
    if (s_audioMutex >= 0)
        sceKernelWaitSema(s_audioMutex, 1, nullptr);
}

inline void audioUnlock()
{
    if (s_audioMutex >= 0)
        sceKernelSignalSema(s_audioMutex, 1);
}

static float clamp01(float v)
{
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static int musicGainFixed(float busVol, float trackGain)
{
    const float g = clamp01(busVol) * trackGain;
    int fixed = static_cast<int>(g * 256.0f + 0.5f);
    if (fixed < 0) fixed = 0;
    if (fixed > 1024) fixed = 1024;
    return fixed;
}

static void computeStep(int sampleRate, float pitch, std::uint32_t &outInt, std::uint32_t &outFrac16)
{
    const float ratio = (static_cast<float>(sampleRate) * pitch) / static_cast<float>(PSP_AUDIO_RATE);
    if (ratio <= 0.0f)
    {
        outInt = 0;
        outFrac16 = 0;
        return;
    }
    const float intPart = std::floor(ratio);
    outInt = static_cast<std::uint32_t>(intPart);
    outFrac16 = static_cast<std::uint32_t>((ratio - intPart) * 65536.0f + 0.5f);
    if (outFrac16 >= 65536u)
    {
        outInt += 1u;
        outFrac16 -= 65536u;
    }
}

static bool decodeAudioAsset(const std::string &path, PspDecodedSample &out)
{
    std::vector<unsigned char> raw;
    if (!PlatformStorage::readFile(path, raw) || raw.empty())
        return false;

    if (audioPathHasExtension(path, ".wav"))
    {
        if (!AudioConvert::wavDecodeS16(raw.data(), raw.size(), out.pcm, out.channels, out.sampleRate))
            return false;
        out.frames = out.pcm.size() / static_cast<std::size_t>(std::max(1, out.channels));
        out.byteSize = out.pcm.size() * sizeof(std::int16_t);
        return out.frames > 0;
    }

    if (audioPathHasExtension(path, ".adp"))
    {
        Ps2AdpcmStream::Header header{};
        if (!AdpAssetDecode::probe(raw.data(), raw.size(), header))
            return false;
        const std::uint32_t decodedFrames = AdpAssetDecode::decode(raw.data(), raw.size(), header, out.pcm);
        if (decodedFrames == 0)
            return false;
        out.channels = header.channels;
        out.sampleRate = static_cast<int>(header.sampleRate);
        out.frames = decodedFrames;
        out.byteSize = out.pcm.size() * sizeof(std::int16_t);
        return true;
    }

    if (audioPathHasExtension(path, ".pcm"))
    {
        const std::size_t sampleCount = raw.size() / sizeof(std::int16_t);
        if (sampleCount == 0)
            return false;
        out.pcm.resize(sampleCount);
        std::memcpy(out.pcm.data(), raw.data(), sampleCount * sizeof(std::int16_t));
        out.channels = 1;
        out.sampleRate = 22050;
        out.frames = sampleCount;
        out.byteSize = sampleCount * sizeof(std::int16_t);
        return true;
    }

    return false;
}

static void evictSampleCacheIfNeeded(std::size_t incomingBytes)
{
    while (s_cachedBytes + incomingBytes > s_maxSampleCacheBytes && !s_sampleCache.empty())
    {
        auto oldestIt = s_sampleCache.end();
        for (auto it = s_sampleCache.begin(); it != s_sampleCache.end(); ++it)
        {
            bool inUse = false;
            if (!it->second.pcm.empty())
            {
                const std::int16_t *ptr = it->second.pcm.data();
                for (int i = 0; i < PSP_MAX_SFX_VOICES; ++i)
                {
                    if (s_sfxVoices[i].active && s_sfxVoices[i].pcm == ptr)
                    {
                        inUse = true;
                        break;
                    }
                }
            }
            if (inUse)
                continue;
            if (oldestIt == s_sampleCache.end() || it->second.lastUsed < oldestIt->second.lastUsed)
                oldestIt = it;
        }
        if (oldestIt == s_sampleCache.end())
            break;
        s_cachedBytes -= oldestIt->second.byteSize;
        s_sampleCache.erase(oldestIt);
    }
}

static const PspDecodedSample *getCachedSample(const std::string &path)
{
    auto it = s_sampleCache.find(path);
    if (it != s_sampleCache.end())
    {
        it->second.lastUsed = ++s_useCounter;
        return it->second.failed ? nullptr : &it->second;
    }

    PspDecodedSample decoded;
    if (!decodeAudioAsset(path, decoded))
    {
        MC_LOG_DEBUG("audio", "[PSP] failed to decode audio asset: %s\n", path.c_str());
        audioDiag("decode fail: %s\n", path.c_str());
        PspDecodedSample failedEntry;
        failedEntry.failed = true;
        failedEntry.lastUsed = ++s_useCounter;
        s_sampleCache.emplace(path, std::move(failedEntry));
        return nullptr;
    }

    s_maxSampleCacheBytes = PspBootstrap::isSlimRam() ? (2u * 1024u * 1024u) : (384u * 1024u);

    audioLock();
    evictSampleCacheIfNeeded(decoded.byteSize);
    decoded.lastUsed = ++s_useCounter;
    s_cachedBytes += decoded.byteSize;
    auto inserted = s_sampleCache.emplace(path, std::move(decoded));
    audioUnlock();

    return &inserted.first->second;
}

static int findCoveringSlotLocked(std::uint64_t order, std::uint32_t framePos)
{
    for (int s = 0; s < 2; ++s)
    {
        if (s_slotOwner[s] == order &&
            s_slotFrames[s] > 0 &&
            framePos >= s_slotStart[s] &&
            framePos < s_slotStart[s] + s_slotFrames[s])
            return s;
    }
    return -1;
}

static int pspMusicIoThreadEntry(SceSize /*args*/, void * /*argp*/)
{
    while (s_audioRunning)
    {
        SceUInt timeout = 100000; // 100 ms idle poll safety
        sceKernelWaitSema(s_musicIoSema, 1, &timeout);
        if (!s_audioRunning)
            break;

        for (int tries = 0; tries < 2 && s_audioRunning; ++tries)
        {
            bool need = false;
            bool fromPak = false;
            std::uint32_t pakOffset = 0;
            std::uint32_t targetStart = 0;
            std::uint32_t total = 0;
            std::uint64_t order = 0;
            int targetSlot = 0;
            std::string path;

            audioLock();
            if (s_musicVoice.active && s_musicVoice.streaming)
            {
                const std::uint32_t pos = s_musicVoice.frameIdx;
                total = s_musicVoice.streamTotal;
                order = s_musicVoice.startOrder;
                const int curSlot = findCoveringSlotLocked(order, pos);
                if (curSlot < 0 && pos < total)
                {
                    need = true;
                    targetStart = pos;
                    targetSlot = s_lastFilledSlot ^ 1;
                }
                else if (curSlot >= 0)
                {
                    const std::uint32_t coverEnd = s_slotStart[curSlot] + s_slotFrames[curSlot];
                    if (coverEnd < total && findCoveringSlotLocked(order, coverEnd) < 0)
                    {
                        need = true;
                        targetStart = coverEnd;
                        targetSlot = 1 - curSlot;
                    }
                }
                if (need)
                {
                    fromPak = s_musicVoice.streamFromPak;
                    pakOffset = s_musicVoice.streamPakOffset;
                    if (!fromPak)
                        path = s_musicVoice.streamPath;
                }
            }
            audioUnlock();

            if (!need)
                break;

            const std::uint32_t n = std::min<std::uint32_t>(kMusicWinFrames, total - targetStart);
            const std::size_t readBytes = static_cast<std::size_t>(n) * sizeof(std::int16_t);
            bool ok = false;

            if (fromPak)
            {
                // Dedicated sceIo fd: zero std::mutex or newlib FILE* lock contention with the main thread.
                if (s_streamPakFd < 0 && AssetPak::mounted())
                    s_streamPakFd = sceIoOpen(AssetPak::archivePath().c_str(), PSP_O_RDONLY, 0);
                if (s_streamPakFd >= 0)
                {
                    const SceOff target = static_cast<SceOff>(pakOffset) + static_cast<SceOff>(targetStart) * 2;
                    if (sceIoLseek(s_streamPakFd, target, PSP_SEEK_SET) == target)
                    {
                        unsigned char *dst = reinterpret_cast<unsigned char *>(s_musicSlot[targetSlot]);
                        std::size_t rem = readBytes;
                        ok = true;
                        while (rem > 0)
                        {
                            const int got = sceIoRead(s_streamPakFd, dst, rem);
                            if (got <= 0)
                            {
                                ok = false;
                                break;
                            }
                            dst += got;
                            rem -= static_cast<std::size_t>(got);
                        }
                    }
                }
            }
            else
            {
                ok = PlatformStorage::readFileRange(path, static_cast<std::size_t>(targetStart) * 2u,
                                                    s_musicSlot[targetSlot], readBytes);
            }

            if (ok)
            {
                audioLock();
                if (s_musicVoice.active && s_musicVoice.streaming && s_musicVoice.startOrder == order)
                {
                    s_slotStart[targetSlot] = targetStart;
                    s_slotFrames[targetSlot] = n;
                    s_slotOwner[targetSlot] = order;
                    s_lastFilledSlot = targetSlot;
                }
                audioUnlock();
            }
            else
            {
                audioDiag("music read fail fromPak=%d fd=%d pos=%u n=%u\n", fromPak ? 1 : 0, s_streamPakFd, targetStart, n);
                audioLock();
                if (s_musicVoice.startOrder == order)
                    s_musicVoice.active = false;
                audioUnlock();
                break;
            }
        }
    }

    if (s_streamPakFd >= 0)
    {
        sceIoClose(s_streamPakFd);
        s_streamPakFd = -1;
    }
    return 0;
}

static void mixVoice(PspActiveVoice &voice, const std::int16_t *pcm, std::uint32_t idx, std::uint32_t maxFrames, bool &finished)
{
    const std::uint32_t stepI = voice.stepInt;
    const std::uint32_t stepF = voice.stepFrac16;
    std::uint32_t frac = voice.frac16;
    const int gain = voice.gainFixed;
    const int ch = voice.channels;
    finished = false;

    for (int i = 0; i < PSP_AUDIO_SAMPLES; ++i)
    {
        if (idx >= maxFrames)
        {
            finished = true;
            break;
        }

        std::int32_t l, r;
        const std::uint32_t nextIdx = (idx + 1u < maxFrames) ? (idx + 1u) : idx;
        const std::int32_t alpha = static_cast<std::int32_t>(frac >> 8); // 0..255
        if (ch == 1)
        {
            const std::int32_t s0 = static_cast<std::int32_t>(pcm[idx]);
            const std::int32_t s1 = static_cast<std::int32_t>(pcm[nextIdx]);
            l = s0 + (((s1 - s0) * alpha) >> 8);
            r = l;
        }
        else
        {
            const std::uint32_t b0 = idx * static_cast<std::uint32_t>(ch);
            const std::uint32_t b1 = nextIdx * static_cast<std::uint32_t>(ch);
            const std::int32_t l0 = static_cast<std::int32_t>(pcm[b0]);
            const std::int32_t l1 = static_cast<std::int32_t>(pcm[b1]);
            const std::int32_t r0 = static_cast<std::int32_t>(pcm[b0 + 1u]);
            const std::int32_t r1 = static_cast<std::int32_t>(pcm[b1 + 1u]);
            l = l0 + (((l1 - l0) * alpha) >> 8);
            r = r0 + (((r1 - r0) * alpha) >> 8);
        }

        s_mixAccum[i * 2 + 0] += (l * gain) >> 8;
        s_mixAccum[i * 2 + 1] += (r * gain) >> 8;

        frac += stepF;
        idx += stepI + (frac >> 16);
        frac &= 0xFFFFu;
    }

    if (idx >= maxFrames)
        finished = true;

    voice.frac16 = frac;
    voice.frameIdx = idx;
}

static int mixBufferDirect(std::int16_t *outStereo)
{
    // Opportunistic Media Engine audio offload on real PSP hardware (both 2 MB Fat
    // and 4 MB Slim eDRAM). Falls back seamlessly to SC if ME is unavailable (PPSSPP),
    // busy with Perlin terrain generation, or if any buffer sits in Slim upper 32 MB.
    if (pspMeIsAvailable())
    {
        PspMeAudioJob job{};
        job.outStereo = outStereo;
        job.frames = PSP_AUDIO_SAMPLES;

        bool anyMeActive = false;
        bool needSignalIoMe = false;
        bool musicStreamingMe = false;
        std::uint32_t musicSlotStartMe = 0;
        std::uint32_t musicStreamTotalMe = 0;
        std::uint64_t musicOrderMe = 0;
        std::uint64_t sfxOrdersMe[PSP_MAX_SFX_VOICES] = {};

        audioLock();
        if (s_musicVoice.active && s_musicVoice.gainFixed > 0)
        {
            musicOrderMe = s_musicVoice.startOrder;
            if (s_musicVoice.streaming)
            {
                const int curSlot = findCoveringSlotLocked(musicOrderMe, s_musicVoice.frameIdx);
                if (curSlot >= 0)
                {
                    anyMeActive = true;
                    musicStreamingMe = true;
                    musicSlotStartMe = s_slotStart[curSlot];
                    musicStreamTotalMe = s_musicVoice.streamTotal;
                    PspMeAudioVoiceJob &v = job.voices[0];
                    v.pcm = s_musicSlot[curSlot];
                    v.frames = s_slotFrames[curSlot];
                    v.frameIdx = s_musicVoice.frameIdx - musicSlotStartMe;
                    v.frac16 = s_musicVoice.frac16;
                    v.stepInt = s_musicVoice.stepInt;
                    v.stepFrac16 = s_musicVoice.stepFrac16;
                    v.gainFixed = s_musicVoice.gainFixed;
                    v.channels = static_cast<std::int16_t>(s_musicVoice.channels);
                    v.active = 1;
                    const std::uint32_t coverEnd = musicSlotStartMe + s_slotFrames[curSlot];
                    if (curSlot != s_lastMixSlot ||
                        (coverEnd < musicStreamTotalMe && findCoveringSlotLocked(musicOrderMe, coverEnd) < 0))
                        needSignalIoMe = true;
                    s_lastMixSlot = curSlot;
                }
                else if (s_musicVoice.frameIdx < s_musicVoice.streamTotal)
                {
                    needSignalIoMe = true;
                }
            }
            else if (s_musicVoice.pcm != nullptr && s_musicVoice.frames > 0)
            {
                anyMeActive = true;
                PspMeAudioVoiceJob &v = job.voices[0];
                v.pcm = s_musicVoice.pcm;
                v.frames = s_musicVoice.frames;
                v.frameIdx = s_musicVoice.frameIdx;
                v.frac16 = s_musicVoice.frac16;
                v.stepInt = s_musicVoice.stepInt;
                v.stepFrac16 = s_musicVoice.stepFrac16;
                v.gainFixed = s_musicVoice.gainFixed;
                v.channels = static_cast<std::int16_t>(s_musicVoice.channels);
                v.active = 1;
            }
        }

        for (int i = 0; i < PSP_MAX_SFX_VOICES; ++i)
        {
            const PspActiveVoice &sv = s_sfxVoices[i];
            if (!sv.active || sv.pcm == nullptr || sv.frames == 0 || sv.gainFixed <= 0)
                continue;
            anyMeActive = true;
            sfxOrdersMe[i] = sv.startOrder;
            PspMeAudioVoiceJob &v = job.voices[i + 1];
            v.pcm = sv.pcm;
            v.frames = sv.frames;
            v.frameIdx = sv.frameIdx;
            v.frac16 = sv.frac16;
            v.stepInt = sv.stepInt;
            v.stepFrac16 = sv.stepFrac16;
            v.gainFixed = sv.gainFixed;
            v.channels = static_cast<std::int16_t>(sv.channels);
            v.active = 1;
        }

        const int submittedToMe = anyMeActive ? pspMeAudioSubmit(&job) : 0;
        audioUnlock();

        if (needSignalIoMe && s_musicIoSema >= 0)
            sceKernelSignalSema(s_musicIoSema, 1);

        if (submittedToMe)
        {
            pspMeAudioCollect(&job, 1);
            audioLock();
            if (job.voices[0].pcm != nullptr && s_musicVoice.active && s_musicVoice.startOrder == musicOrderMe)
            {
                if (musicStreamingMe)
                {
                    const std::uint32_t absIdx = musicSlotStartMe + job.voices[0].frameIdx;
                    s_musicVoice.frameIdx = absIdx;
                    s_musicVoice.frac16 = job.voices[0].frac16;
                    if (absIdx >= musicStreamTotalMe)
                        s_musicVoice.active = false;
                }
                else
                {
                    s_musicVoice.frameIdx = job.voices[0].frameIdx;
                    s_musicVoice.frac16 = job.voices[0].frac16;
                    if (!job.voices[0].active)
                        s_musicVoice.active = false;
                }
            }
            for (int i = 0; i < PSP_MAX_SFX_VOICES; ++i)
            {
                if (job.voices[i + 1].pcm != nullptr &&
                    s_sfxVoices[i].active &&
                    s_sfxVoices[i].startOrder == sfxOrdersMe[i])
                {
                    s_sfxVoices[i].frameIdx = job.voices[i + 1].frameIdx;
                    s_sfxVoices[i].frac16 = job.voices[i + 1].frac16;
                    if (!job.voices[i + 1].active)
                        s_sfxVoices[i].active = false;
                }
            }
            audioUnlock();
            ++s_statActiveMixes;
            return 1;
        }
    }

    std::memset(s_mixAccum, 0, sizeof(s_mixAccum));
    bool anyActive = false;
    bool needSignalIo = false;

    audioLock();
    if (s_musicVoice.active && s_musicVoice.gainFixed > 0)
    {
        if (s_musicVoice.streaming)
        {
            const std::uint64_t order = s_musicVoice.startOrder;
            const int curSlot = findCoveringSlotLocked(order, s_musicVoice.frameIdx);
            if (curSlot >= 0)
            {
                anyActive = true;
                const std::uint32_t slotStart = s_slotStart[curSlot];
                const std::uint32_t relIdx = s_musicVoice.frameIdx - slotStart;
                bool winDone = false;
                mixVoice(s_musicVoice, s_musicSlot[curSlot], relIdx, s_slotFrames[curSlot], winDone);
                const std::uint32_t absIdx = slotStart + s_musicVoice.frameIdx;
                s_musicVoice.frameIdx = absIdx;
                if (absIdx >= s_musicVoice.streamTotal)
                {
                    s_musicVoice.active = false;
                }
                else
                {
                    const std::uint32_t coverEnd = slotStart + s_slotFrames[curSlot];
                    if (curSlot != s_lastMixSlot ||
                        (coverEnd < s_musicVoice.streamTotal && findCoveringSlotLocked(order, coverEnd) < 0))
                    {
                        needSignalIo = true;
                    }
                    s_lastMixSlot = curSlot;
                }
            }
            else if (s_musicVoice.frameIdx < s_musicVoice.streamTotal)
            {
                needSignalIo = true;
            }
        }
        else if (s_musicVoice.pcm != nullptr && s_musicVoice.frames > 0)
        {
            anyActive = true;
            bool done = false;
            mixVoice(s_musicVoice, s_musicVoice.pcm, s_musicVoice.frameIdx, s_musicVoice.frames, done);
            if (done)
                s_musicVoice.active = false;
        }
    }

    for (int i = 0; i < PSP_MAX_SFX_VOICES; ++i)
    {
        PspActiveVoice &v = s_sfxVoices[i];
        if (!v.active || v.pcm == nullptr || v.frames == 0 || v.gainFixed <= 0)
            continue;
        anyActive = true;
        bool done = false;
        mixVoice(v, v.pcm, v.frameIdx, v.frames, done);
        if (done)
            v.active = false;
    }
    audioUnlock();

    if (needSignalIo && s_musicIoSema >= 0)
        sceKernelSignalSema(s_musicIoSema, 1);

    if (!anyActive)
    {
        std::memset(outStereo, 0, PSP_AUDIO_SAMPLES * 2 * sizeof(std::int16_t));
        return 0;
    }

    ++s_statActiveMixes;
    int peak = 0;
    for (int i = 0; i < PSP_AUDIO_SAMPLES * 2; ++i)
    {
        std::int32_t s = s_mixAccum[i];
        if (s < -32768) s = -32768;
        else if (s > 32767) s = 32767;
        const int a = s < 0 ? -s : s;
        if (a > peak) peak = a;
        outStereo[i] = static_cast<std::int16_t>(s);
    }
    if (peak > 0)
        ++s_statNonZeroBufs;
    if (peak > s_statMaxPeak)
        s_statMaxPeak = peak;
    return peak;
}

static int pspAudioThreadEntry(SceSize /*args*/, void * /*argp*/)
{
    // Reserve the hardware audio channel on the thread that calls sceAudioOutputPannedBlocking.
    s_audioChannel = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, PSP_AUDIO_SAMPLES, PSP_AUDIO_FORMAT_STEREO);
    audioDiag("audio thread: chReserve=%d slim=%d\n", s_audioChannel, PspBootstrap::isSlimRam() ? 1 : 0);
    if (s_audioReadySema >= 0)
        sceKernelSignalSema(s_audioReadySema, 1);
    if (s_audioChannel < 0)
    {
        s_audioRunning = false;
        return 0;
    }

    int cur = 0;
    while (s_audioRunning)
    {
        const int peak = mixBufferDirect(s_audioBuf[cur]);
        ++s_statBuffers;

        if (!s_reportedFirstNonZero && peak > 0)
        {
            s_reportedFirstNonZero = true;
            audioDiag("first audio buf=%u peak=%d sfx=%u mus=%u fx=%u s3d=%u pM=%u\n",
                      s_statBuffers, peak, s_statAddSfx, s_statAddMus, s_statPlayFx, s_statPlay3d, s_statPlayMus);
        }
        else if (s_statBuffers == 80)
        {
            audioDiag("summary@80: nz=%u maxPeak=%d act=%u sfx=%u mus=%u fx=%u s3d=%u pM=%u\n",
                      s_statNonZeroBufs, s_statMaxPeak, s_statActiveMixes,
                      s_statAddSfx, s_statAddMus, s_statPlayFx, s_statPlay3d, s_statPlayMus);
        }

        // Flush D-cache before real-PSP audio DMA reads s_audioBuf[cur].
        sceKernelDcacheWritebackRange(s_audioBuf[cur], sizeof(s_audioBuf[cur]));

        const int outRes = sceAudioOutputPannedBlocking(
            s_audioChannel, PSP_AUDIO_VOLUME_MAX, PSP_AUDIO_VOLUME_MAX, s_audioBuf[cur]);
        if (outRes < 0)
            audioDiag("output err %08x\n", static_cast<unsigned>(outRes));

        cur ^= 1;
    }

    sceAudioChRelease(s_audioChannel);
    s_audioChannel = -1;
    return 0;
}

static void ensureAudioOpened()
{
    if (s_audioChannel >= 0)
        return;

    s_diagLines = 0;
    s_diagCreated = false;

    if (s_audioMutex < 0)
        s_audioMutex = sceKernelCreateSema("OptiCraftAudMtx", 0, 1, 1, nullptr);
    if (s_audioMutex < 0)
        return;

    if (s_audioReadySema < 0)
        s_audioReadySema = sceKernelCreateSema("OptiCraftAudRdy", 0, 0, 1, nullptr);
    if (s_audioReadySema < 0)
        return;

    if (s_musicIoSema < 0)
        s_musicIoSema = sceKernelCreateSema("OptiCraftAudIoS", 0, 0, 2, nullptr);
    if (s_musicIoSema < 0)
        return;

    s_audioRunning = true;
    // Low-priority background I/O thread for streaming music (never blocks audio or render).
    s_musicIoThread = sceKernelCreateThread(
        "OptiCraftAudIO",
        pspMusicIoThreadEntry,
        0x28,
        0x4000,
        PSP_THREAD_ATTR_USER,
        nullptr);
    if (s_musicIoThread >= 0)
    {
        if (sceKernelStartThread(s_musicIoThread, 0, nullptr) < 0)
        {
            sceKernelDeleteThread(s_musicIoThread);
            s_musicIoThread = -1;
        }
    }

    // Priority 0x12, 64 KB stack (matches Minecraft-beta-1.7.3-PSP-main/src/psp/sound.cpp).
    s_audioThread = sceKernelCreateThread(
        "OptiCraftAudio",
        pspAudioThreadEntry,
        0x12,
        0x10000,
        PSP_THREAD_ATTR_USER,
        nullptr);
    if (s_audioThread < 0 || sceKernelStartThread(s_audioThread, 0, nullptr) < 0)
    {
        s_audioRunning = false;
        if (s_audioThread >= 0)
        {
            sceKernelDeleteThread(s_audioThread);
            s_audioThread = -1;
        }
        audioDiag("failed to start audio thread: %d\n", s_audioThread);
        MC_LOG_WARN("audio", "[PSP] failed to start audio thread\n");
        return;
    }

    SceUInt timeout = 1000000;
    sceKernelWaitSema(s_audioReadySema, 1, &timeout);
    if (s_audioChannel < 0)
    {
        s_audioRunning = false;
        SceUInt waitT = 500000;
        if (sceKernelWaitThreadEnd(s_audioThread, &waitT) < 0)
            sceKernelTerminateDeleteThread(s_audioThread);
        else
            sceKernelDeleteThread(s_audioThread);
        s_audioThread = -1;
        audioDiag("ensureAudioOpened failed: ch=%d\n", s_audioChannel);
        MC_LOG_WARN("audio", "[PSP] sceAudioChReserve failed on audio thread\n");
        return;
    }

    MC_LOG_INFO("audio", "[PSP] sceAudio initialized (%d Hz stereo, %d samples, ch=%d)\n",
                PSP_AUDIO_RATE, PSP_AUDIO_SAMPLES, s_audioChannel);
}

static void startSfxVoice(const PspDecodedSample *sample, float gain, float pitch)
{
    if (sample == nullptr || sample->frames == 0 || s_audioChannel < 0)
        return;

    const float clampedGain = clamp01(gain);
    if (clampedGain <= 0.001f)
        return;

    float clampedPitch = pitch;
    if (clampedPitch < 0.25f) clampedPitch = 0.25f;
    if (clampedPitch > 4.0f) clampedPitch = 4.0f;

    std::uint32_t stepInt = 0;
    std::uint32_t stepFrac16 = 0;
    computeStep(sample->sampleRate, clampedPitch, stepInt, stepFrac16);
    if (stepInt == 0 && stepFrac16 == 0)
        return;

    audioLock();
    int slotIdx = -1;
    std::uint64_t oldestOrder = UINT64_MAX;
    for (int i = 0; i < PSP_MAX_SFX_VOICES; ++i)
    {
        if (!s_sfxVoices[i].active)
        {
            slotIdx = i;
            break;
        }
        if (s_sfxVoices[i].startOrder < oldestOrder)
        {
            oldestOrder = s_sfxVoices[i].startOrder;
            slotIdx = i;
        }
    }

    if (slotIdx >= 0)
    {
        PspActiveVoice &v = s_sfxVoices[slotIdx];
        v.active = true;
        v.isMusic = false;
        v.ownedPcm.clear();
        v.pcm = sample->pcm.data();
        v.channels = sample->channels;
        v.frames = static_cast<std::uint32_t>(sample->frames);
        v.frameIdx = 0;
        v.frac16 = 0;
        v.stepInt = stepInt;
        v.stepFrac16 = stepFrac16;
        v.gainFixed = static_cast<int>(clampedGain * 256.0f + 0.5f);
        v.startOrder = ++s_useCounter;
    }
    audioUnlock();
}
} // namespace

void pspTrimAudioSampleCache()
{
    audioLock();
    for (int i = 0; i < PSP_MAX_SFX_VOICES; ++i)
    {
        s_sfxVoices[i].active = false;
        s_sfxVoices[i].pcm = nullptr;
        std::vector<std::int16_t>().swap(s_sfxVoices[i].ownedPcm);
    }
    std::unordered_map<std::string, PspDecodedSample>().swap(s_sampleCache);
    s_cachedBytes = 0;
    s_prewarmKeyIdx = 0;
    s_prewarmVarIdx = 0;
    audioUnlock();
}

void *SoundManager::sndSystem = nullptr;
bool  SoundManager::loaded    = false;

SoundManager::SoundManager()
    : soundPoolSounds(), soundPoolStreaming(), soundPoolMusic(), soundVolume(0),
      options(nullptr), rand(), ticksBeforeMusic(0)
{
    ticksBeforeMusic = rand.nextInt(100) + 40;
}

void SoundManager::loadSoundSettings(GameSettings *gamesettings)
{
    options = gamesettings;
    if (options != nullptr)
    {
        s_soundVolume = clamp01(options->soundVolume);
        s_musicVolume = clamp01(options->musicVolume);
    }
    tryToSetLibraryAndCodecs();
}

void SoundManager::tryToSetLibraryAndCodecs()
{
    if (!loaded && (s_soundVolume > 0.0f || s_musicVolume > 0.0f))
    {
        ensureAudioOpened();
        loaded = (s_audioChannel >= 0);
        sndSystem = loaded ? reinterpret_cast<void *>(static_cast<std::uintptr_t>(s_audioChannel + 1)) : nullptr;
    }
}

void SoundManager::onSoundOptionsChanged()
{
    if (options != nullptr)
    {
        s_soundVolume = clamp01(options->soundVolume);
        s_musicVolume = clamp01(options->musicVolume);
    }

    tryToSetLibraryAndCodecs();

    if (s_audioChannel >= 0)
    {
        audioLock();
        if (s_musicVoice.active)
        {
            if (s_musicVolume <= 0.0f)
                s_musicVoice.active = false;
            else
                s_musicVoice.gainFixed = musicGainFixed(s_musicVolume, s_musicGain);
        }
        if (s_soundVolume <= 0.0f)
        {
            for (int i = 0; i < PSP_MAX_SFX_VOICES; ++i)
                s_sfxVoices[i].active = false;
        }
        audioUnlock();
    }
}

void SoundManager::closeMinecraft()
{
    if (s_audioRunning)
    {
        s_audioRunning = false;
        if (s_musicIoSema >= 0)
            sceKernelSignalSema(s_musicIoSema, 1);
        if (s_audioThread >= 0)
        {
            SceUInt timeout = 500000;
            if (sceKernelWaitThreadEnd(s_audioThread, &timeout) < 0)
                sceKernelTerminateDeleteThread(s_audioThread);
            else
                sceKernelDeleteThread(s_audioThread);
            s_audioThread = -1;
        }
        if (s_musicIoThread >= 0)
        {
            SceUInt timeout = 500000;
            if (sceKernelWaitThreadEnd(s_musicIoThread, &timeout) < 0)
                sceKernelTerminateDeleteThread(s_musicIoThread);
            else
                sceKernelDeleteThread(s_musicIoThread);
            s_musicIoThread = -1;
        }
    }

    if (s_audioMutex >= 0)
        audioLock();
    s_musicVoice = PspActiveVoice{};
    for (int i = 0; i < PSP_MAX_SFX_VOICES; ++i)
        s_sfxVoices[i] = PspActiveVoice{};
    s_slotOwner[0] = s_slotOwner[1] = 0;
    s_slotStart[0] = s_slotStart[1] = 0;
    s_slotFrames[0] = s_slotFrames[1] = 0;
    s_lastMixSlot = -1;
    if (s_audioMutex >= 0)
        audioUnlock();

    if (s_streamPakFd >= 0)
    {
        sceIoClose(s_streamPakFd);
        s_streamPakFd = -1;
    }

    if (s_audioChannel >= 0)
    {
        sceAudioChRelease(s_audioChannel);
        s_audioChannel = -1;
    }

    if (s_musicIoSema >= 0)
    {
        sceKernelDeleteSema(s_musicIoSema);
        s_musicIoSema = -1;
    }

    if (s_audioReadySema >= 0)
    {
        sceKernelDeleteSema(s_audioReadySema);
        s_audioReadySema = -1;
    }

    if (s_audioMutex >= 0)
    {
        sceKernelDeleteSema(s_audioMutex);
        s_audioMutex = -1;
    }

    std::unordered_map<std::string, PspDecodedSample>().swap(s_sampleCache);
    s_cachedBytes = 0;
    sndSystem = nullptr;
    loaded = false;
}

void SoundManager::addSound(const jstring &s, const std::string &file)
{
    if (audioPathHasExtension(file, ".adp") || audioPathHasExtension(file, ".wav"))
    {
        soundPoolSounds.addSound(s, file);
        ++s_statAddSfx;
    }
}

void SoundManager::addStreaming(const jstring &s, const std::string &file)
{
    if (audioPathHasExtension(file, ".pcm") || audioPathHasExtension(file, ".adp") || audioPathHasExtension(file, ".wav"))
        soundPoolStreaming.addSound(s, file);
}

void SoundManager::addMusic(const jstring &s, const std::string &file)
{
    if (audioPathHasExtension(file, ".pcm") || audioPathHasExtension(file, ".adp") || audioPathHasExtension(file, ".wav"))
    {
        soundPoolMusic.addSound(s, file);
        ++s_statAddMus;
    }
}

bool SoundManager::playMusicFileNow(const std::string &file)
{
    if (!loaded || s_audioChannel < 0 || s_musicVolume <= 0.0f || file.empty())
        return false;

    // Raw .pcm music streams from the pak through a fixed 32 KB window via a dedicated sceIo fd.
    if (audioPathHasExtension(file, ".pcm"))
    {
        bool fromPak = false;
        std::uint32_t pakOff = 0;
        std::uint32_t pakSize = 0;
        std::int64_t bytes = 0;
        if (AssetPak::isPakPath(file) && AssetPak::locate(AssetPak::keyOf(file), &pakOff, &pakSize))
        {
            fromPak = true;
            bytes = static_cast<std::int64_t>(pakSize);
        }
        else
        {
            bytes = PlatformStorage::getFileSize(file);
        }
        if (bytes < 4)
            return false;

        std::uint32_t sInt = 0;
        std::uint32_t sFrac = 0;
        computeStep(22050, 1.0f, sInt, sFrac);
        if (sInt == 0 && sFrac == 0)
            return false;

        ++s_statPlayMus;
        audioLock();
        s_musicVoice.active = true;
        s_musicVoice.isMusic = true;
        std::vector<std::int16_t>().swap(s_musicVoice.ownedPcm);
        s_musicVoice.pcm = nullptr;
        s_musicVoice.channels = 1;
        s_musicVoice.streaming = true;
        s_musicVoice.streamFromPak = fromPak;
        s_musicVoice.streamPakOffset = pakOff;
        s_musicVoice.streamPath = fromPak ? std::string() : file;
        s_musicVoice.streamTotal = static_cast<std::uint32_t>(bytes / 2);
        s_musicVoice.frames = s_musicVoice.streamTotal;
        s_musicVoice.frameIdx = 0;
        s_musicVoice.frac16 = 0;
        s_musicVoice.stepInt = sInt;
        s_musicVoice.stepFrac16 = sFrac;
        s_musicGain = PSP_MUSIC_GAIN_BOOST;
        s_musicVoice.gainFixed = musicGainFixed(s_musicVolume, s_musicGain);
        s_musicVoice.startOrder = ++s_useCounter;
        s_slotOwner[0] = s_slotOwner[1] = 0;
        s_slotStart[0] = s_slotStart[1] = 0;
        s_slotFrames[0] = s_slotFrames[1] = 0;
        s_lastMixSlot = -1;
        audioUnlock();
        if (s_musicIoSema >= 0)
            sceKernelSignalSema(s_musicIoSema, 1);
        return true;
    }

    PspDecodedSample decoded;
    if (!decodeAudioAsset(file, decoded))
        return false;

    std::uint32_t stepInt = 0;
    std::uint32_t stepFrac16 = 0;
    computeStep(decoded.sampleRate, 1.0f, stepInt, stepFrac16);
    if (stepInt == 0 && stepFrac16 == 0)
        return false;

    ++s_statPlayMus;
    audioLock();
    s_musicVoice.active = true;
    s_musicVoice.isMusic = true;
    s_musicVoice.streaming = false;
    s_musicVoice.streamFromPak = false;
    s_musicVoice.streamPakOffset = 0;
    s_musicVoice.streamPath.clear();
    s_musicVoice.ownedPcm = std::move(decoded.pcm);
    s_musicVoice.pcm = s_musicVoice.ownedPcm.data();
    s_musicVoice.channels = decoded.channels;
    s_musicVoice.frames = static_cast<std::uint32_t>(decoded.frames);
    s_musicVoice.frameIdx = 0;
    s_musicVoice.frac16 = 0;
    s_musicVoice.stepInt = stepInt;
    s_musicVoice.stepFrac16 = stepFrac16;
    s_musicGain = 1.0f;
    s_musicVoice.gainFixed = musicGainFixed(s_musicVolume, s_musicGain);
    s_musicVoice.startOrder = ++s_useCounter;
    s_slotOwner[0] = s_slotOwner[1] = 0;
    s_lastMixSlot = -1;
    audioUnlock();
    return true;
}

void SoundManager::playRandomMusicIfReady()
{
    if (!loaded || s_audioChannel < 0)
        return;

    // Pre-warm footstep & UI samples one file per tick so the first step never hitches or desyncs.
    if (s_soundVolume > 0.0f && s_prewarmKeyIdx < kPrewarmKeyCount)
    {
        auto it = soundPoolSounds.nameToSoundPoolEntriesMapping.find(kPrewarmKeys[s_prewarmKeyIdx]);
        if (it == soundPoolSounds.nameToSoundPoolEntriesMapping.end() || s_prewarmVarIdx >= it->second.size())
        {
            ++s_prewarmKeyIdx;
            s_prewarmVarIdx = 0;
        }
        else
        {
            SoundPoolEntry *e = it->second[s_prewarmVarIdx++];
            if (e != nullptr && !e->soundUrl.empty())
                (void)getCachedSample(e->soundUrl);
        }
    }

    if (s_musicVolume <= 0.0f)
        return;

    if (s_musicVoice.active)
        return;

    if (ticksBeforeMusic > 0)
    {
        --ticksBeforeMusic;
        return;
    }

    SoundPoolEntry *entry = soundPoolMusic.getRandomSound();
    if (entry != nullptr)
    {
        ticksBeforeMusic = rand.nextInt(1200) + 600;
        playMusicFileNow(entry->soundUrl);
    }
}

void SoundManager::setListenerPosition(EntityLiving *entityliving, float f)
{
    if (!loaded || entityliving == nullptr)
        return;
    updateAudioListener(s_listener, entityliving, f);
}

void SoundManager::playStreaming(const jstring &s, float x, float y, float z, float volume, float pitch)
{
    (void)pitch;
    if (!loaded || s_audioChannel < 0)
        return;

    if (s.empty())
    {
        audioLock();
        s_musicVoice.active = false;
        s_slotOwner[0] = s_slotOwner[1] = 0;
        s_lastMixSlot = -1;
        audioUnlock();
        return;
    }

    if (s_soundVolume <= 0.0f && s_musicVolume <= 0.0f)
        return;

    SoundPoolEntry *entry = soundPoolStreaming.getRandomSoundFromSoundPool(s);
    if (entry == nullptr)
        return;

    const float atten = audioStreamingAttenuation(s_listener, x, y, z);
    const float gain = clamp01(volume * atten);
    if (gain <= 0.001f)
        return;

    if (playMusicFileNow(entry->soundUrl))
    {
        audioLock();
        s_musicGain = gain * PSP_MUSIC_GAIN_BOOST;
        const float busVol = std::max(s_musicVolume, s_soundVolume);
        s_musicVoice.gainFixed = musicGainFixed(busVol, s_musicGain);
        audioUnlock();
    }
}

void SoundManager::playSound(const jstring &s, float x, float y, float z, float volume, float pitch)
{
    if (!loaded || s_audioChannel < 0 || s_soundVolume <= 0.0f)
        return;

    SoundPoolEntry *entry = soundPoolSounds.getRandomSoundFromSoundPool(s);
    if (entry == nullptr)
        return;

    const float atten = audioSpatialAttenuation(s_listener, x, y, z, volume);
    const float gain = clamp01(s_soundVolume * std::min(1.0f, volume) * atten);
    if (gain <= 0.001f)
        return;

    const PspDecodedSample *sample = getCachedSample(entry->soundUrl);
    if (sample != nullptr)
    {
        ++s_statPlay3d;
        startSfxVoice(sample, gain, pitch);
    }
}

void SoundManager::playSoundFX(const jstring &s, float volume, float pitch)
{
    if (!loaded || s_audioChannel < 0 || s_soundVolume <= 0.0f)
        return;

    SoundPoolEntry *entry = soundPoolSounds.getRandomSoundFromSoundPool(s);
    if (entry == nullptr)
    {
        // Standard Minecraft resource packs ship random.click without separate
        // legacy UI focus/scroll/back/action files; synthesize distinct variants
        // via pitch/volume so menu navigation always has audible feedback.
        if (s == "random.focus")
        {
            entry = soundPoolSounds.getRandomSoundFromSoundPool("random.click");
            volume *= 0.45f;
            pitch *= 1.35f;
        }
        else if (s == "random.scroll")
        {
            entry = soundPoolSounds.getRandomSoundFromSoundPool("random.click");
            volume *= 0.40f;
            pitch *= 1.45f;
        }
        else if (s == "random.back")
        {
            entry = soundPoolSounds.getRandomSoundFromSoundPool("random.click");
            volume *= 0.75f;
            pitch *= 0.85f;
        }
        else if (s == "random.action")
        {
            entry = soundPoolSounds.getRandomSoundFromSoundPool("random.click");
        }
    }
    if (entry == nullptr)
        return;

    const float gain = clamp01(s_soundVolume * std::min(1.0f, volume));
    if (gain <= 0.001f)
        return;

    const PspDecodedSample *sample = getCachedSample(entry->soundUrl);
    if (sample != nullptr)
    {
        ++s_statPlayFx;
        startSfxVoice(sample, gain, pitch);
    }
}

#endif // PSP_PLATFORM
