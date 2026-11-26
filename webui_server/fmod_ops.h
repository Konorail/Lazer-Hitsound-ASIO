#pragma once
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>
#include "../fmod/inc/fmod.h"
#include "../fmod/inc/fmod_errors.h"
#include "../i18n.h"

namespace webui::fmod {

struct DriverInfo {
    int id = 0;
    std::string name;
    int defaultRate = 0;
    int channels = 0;
};

struct EnumerationResult {
    bool ok = false;
    std::vector<DriverInfo> drivers;
    std::string error;
};

struct VerifyResult {
    bool ok = false;
    int resolvedRate = 0;
    unsigned actualBufferLen = 0;
    int actualBufferNum = 0;
    int actualRate = 0;
    std::string driverName;
    std::string error;
};

struct PhysicalChannel {
    int index = 0;
    std::string name;
    int speaker = -1;
};

struct StereoTestResult {
    bool ok = false;
    std::string driverName;
    int actualRate = 0;
    std::vector<PhysicalChannel> channels;
    std::vector<std::string> playedSides;
    std::string error;
};

struct SelfTestResult {
    bool ok = false;
    bool pcmOk = false;
    double peak = 0.0;
    double durationSec = 0.35;
    std::string silentFmodResult;
    std::string error;
};

class AudioController {
    std::mutex mutex_;

    struct SystemGuard {
        FMOD_SYSTEM *sys = nullptr;
        void release() {
            if (sys) {
                FMOD_System_Close(sys);
                FMOD_System_Release(sys);
                sys = nullptr;
            }
        }
        ~SystemGuard() { release(); }
    };

    static std::vector<float> makeTone(float frequency) {
        const int rate = 48000, frames = 16800, fade = 480;
        std::vector<float> pcm(frames);
        for (int i = 0; i < frames; ++i) {
            float env = std::min(1.0f, std::min(float(i) / fade, float(frames - 1 - i) / fade));
            pcm[i] = 0.05f * env * std::sin(6.283185307179586f * frequency * i / rate);
        }
        return pcm;
    }

    static FMOD_RESULT playSide(FMOD_SYSTEM *system, bool left) {
        auto pcm = makeTone(left ? 440.0f : 660.0f);
        FMOD_CREATESOUNDEXINFO info = {};
        info.cbsize = sizeof(info);
        info.length = unsigned(pcm.size() * sizeof(float));
        info.numchannels = 1;
        info.defaultfrequency = 48000;
        info.format = FMOD_SOUND_FORMAT_PCMFLOAT;
        FMOD_SOUND *sound = nullptr;
        FMOD_CHANNEL *channel = nullptr;
        FMOD_RESULT result = FMOD_System_CreateSound(
            system,
            reinterpret_cast<const char *>(pcm.data()),
            FMOD_OPENMEMORY | FMOD_OPENRAW | FMOD_CREATESAMPLE | FMOD_2D | FMOD_LOOP_OFF,
            &info,
            &sound);
        if (result == FMOD_OK) result = FMOD_System_PlaySound(system, sound, nullptr, true, &channel);
        float matrix[2] = { left ? 1.0f : 0.0f, left ? 0.0f : 1.0f };
        if (result == FMOD_OK) result = FMOD_Channel_SetMixMatrix(channel, matrix, 2, 1, 0);
        if (result == FMOD_OK) result = FMOD_Channel_SetPaused(channel, false);
        DWORD start = GetTickCount();
        while (result == FMOD_OK && DWORD(GetTickCount() - start) < 420) {
            result = FMOD_System_Update(system);
            Sleep(5);
        }
        if (channel) FMOD_Channel_Stop(channel);
        if (sound) FMOD_Sound_Release(sound);
        return result;
    }

public:
    // Enumerates ASIO drivers without ever calling FMOD_System_Init.
    EnumerationResult listDrivers() {
        std::lock_guard<std::mutex> lock(mutex_);
        EnumerationResult out;
        SystemGuard guard;
        FMOD_RESULT res = FMOD_System_Create(&guard.sys, FMOD_VERSION);
        if (res != FMOD_OK) {
            out.error = asio::i18n::text("config.create_failed", { FMOD_ErrorString(res) });
            return out;
        }
        res = FMOD_System_SetOutput(guard.sys, FMOD_OUTPUTTYPE_ASIO);
        int count = 0;
        if (res == FMOD_OK) res = FMOD_System_GetNumDrivers(guard.sys, &count);
        if (res != FMOD_OK) {
            out.error = asio::i18n::text("config.enumerate_failed", { FMOD_ErrorString(res) });
            return out;
        }
        for (int i = 0; i < count; ++i) {
            char name[256] = {};
            int rate = 0, channels = 0;
            if (FMOD_System_GetDriverInfo(guard.sys, i, name, sizeof(name), nullptr, &rate, nullptr, &channels) == FMOD_OK) {
                DriverInfo d;
                d.id = i;
                d.name = name;
                d.defaultRate = rate;
                d.channels = channels;
                out.drivers.push_back(std::move(d));
            }
        }
        out.ok = true;
        return out;
    }

    // Matches config.cpp silent device check: opens driver briefly without playing audio.
    VerifyResult verifyDevice(int driverId, int bufferSize, int sampleRate) {
        std::lock_guard<std::mutex> lock(mutex_);
        VerifyResult out;
        SystemGuard guard;
        FMOD_RESULT res = FMOD_System_Create(&guard.sys, FMOD_VERSION);
        if (res != FMOD_OK) {
            out.error = asio::i18n::text("config.create_failed", { FMOD_ErrorString(res) });
            return out;
        }
        res = FMOD_System_SetOutput(guard.sys, FMOD_OUTPUTTYPE_ASIO);
        int count = 0;
        if (res == FMOD_OK) res = FMOD_System_GetNumDrivers(guard.sys, &count);
        if (res != FMOD_OK) {
            out.error = asio::i18n::text("config.enumerate_failed", { FMOD_ErrorString(res) });
            return out;
        }
        if (count <= 0) {
            out.error = asio::i18n::text("config.no_devices");
            return out;
        }
        if (driverId < 0 || driverId >= count) {
            out.error = asio::i18n::text("device.invalid");
            return out;
        }
        char name[256] = {};
        int defaultRate = 0;
        res = FMOD_System_GetDriverInfo(guard.sys, driverId, name, sizeof(name), nullptr, &defaultRate, nullptr, nullptr);
        if (res != FMOD_OK) {
            out.error = asio::i18n::text("config.check_failed", { FMOD_ErrorString(res) });
            return out;
        }
        out.driverName = name;
        int effectiveRate = sampleRate;
        if (effectiveRate == 0) {
            if (defaultRate < 8000) {
                out.error = asio::i18n::text("config.default_rate_failed");
                return out;
            }
            effectiveRate = defaultRate;
        }
        out.resolvedRate = effectiveRate;

        res = FMOD_System_SetDriver(guard.sys, driverId);
        if (res == FMOD_OK) res = FMOD_System_SetDSPBufferSize(guard.sys, unsigned(bufferSize), 2);
        if (res == FMOD_OK) res = FMOD_System_SetSoftwareFormat(guard.sys, effectiveRate, FMOD_SPEAKERMODE_STEREO, 0);
        if (res == FMOD_OK) res = FMOD_System_Init(guard.sys, 32, FMOD_INIT_NORMAL, nullptr);
        if (res != FMOD_OK) {
            out.error = asio::i18n::text("config.check_failed", { FMOD_ErrorString(res) });
            return out;
        }
        FMOD_System_GetDSPBufferSize(guard.sys, &out.actualBufferLen, &out.actualBufferNum);
        FMOD_SPEAKERMODE mode = FMOD_SPEAKERMODE_DEFAULT;
        int rawCh = 0;
        FMOD_System_GetSoftwareFormat(guard.sys, &out.actualRate, &mode, &rawCh);
        guard.release();
        out.ok = true;
        return out;
    }

    // Matches AsioDeviceCheck.cpp stereo tone test (left 440Hz / right 660Hz on Playback 1/2).
    StereoTestResult runStereoTest(int driverId, const std::string &side, int bufferSize = 16, int sampleRate = 48000) {
        std::lock_guard<std::mutex> lock(mutex_);
        StereoTestResult out;
        SystemGuard guard;
        FMOD_RESULT res = FMOD_System_Create(&guard.sys, FMOD_VERSION);
        if (res == FMOD_OK) res = FMOD_System_SetOutput(guard.sys, FMOD_OUTPUTTYPE_ASIO);
        int count = 0;
        if (res == FMOD_OK) res = FMOD_System_GetNumDrivers(guard.sys, &count);
        if (res != FMOD_OK) {
            out.error = asio::i18n::text("device.enumerate_failed", { FMOD_ErrorString(res) });
            return out;
        }
        if (count < 1) {
            out.error = asio::i18n::text("device.none");
            return out;
        }
        if (driverId < 0 || driverId >= count) {
            out.error = asio::i18n::text("device.invalid");
            return out;
        }
        char name[256] = {};
        int defaultRate = 48000;
        FMOD_System_GetDriverInfo(guard.sys, driverId, name, sizeof(name), nullptr, &defaultRate, nullptr, nullptr);
        out.driverName = name;
        int effectiveRate = (sampleRate == 0) ? (defaultRate >= 8000 ? defaultRate : 48000) : sampleRate;
        int effectiveBuffer = (bufferSize >= 1 && bufferSize <= 8192) ? bufferSize : 16;

        res = FMOD_System_SetDriver(guard.sys, driverId);
        if (res == FMOD_OK) res = FMOD_System_SetDSPBufferSize(guard.sys, unsigned(effectiveBuffer), 2);
        if (res == FMOD_OK) res = FMOD_System_SetSoftwareFormat(guard.sys, effectiveRate, FMOD_SPEAKERMODE_STEREO, 0);
        if (res == FMOD_OK) res = FMOD_System_Init(guard.sys, 8, FMOD_INIT_NORMAL, nullptr);
        if (res != FMOD_OK) {
            out.error = asio::i18n::text("device.open_failed", { FMOD_ErrorString(res) });
            return out;
        }
        FMOD_SPEAKERMODE mode = FMOD_SPEAKERMODE_DEFAULT;
        int rawCh = 0;
        FMOD_System_GetSoftwareFormat(guard.sys, &out.actualRate, &mode, &rawCh);

        FMOD_ADVANCEDSETTINGS adv = {};
        adv.cbSize = sizeof(adv);
        if (FMOD_System_GetAdvancedSettings(guard.sys, &adv) == FMOD_OK) {
            for (int i = 0; i < adv.ASIONumChannels && i < 64; ++i) {
                PhysicalChannel ch;
                ch.index = i + 1;
                ch.name = (adv.ASIOChannelList && adv.ASIOChannelList[i]) ? adv.ASIOChannelList[i] : "unknown";
                ch.speaker = adv.ASIOSpeakerList ? int(adv.ASIOSpeakerList[i]) : -1;
                out.channels.push_back(std::move(ch));
            }
        }

        if (side == "left" || side == "both") {
            res = playSide(guard.sys, true);
            if (res == FMOD_OK) out.playedSides.push_back("left");
        }
        if (res == FMOD_OK && (side == "right" || side == "both")) {
            res = playSide(guard.sys, false);
            if (res == FMOD_OK) out.playedSides.push_back("right");
        }
        guard.release();
        if (res != FMOD_OK) {
            out.error = asio::i18n::text("device.play_failed", { FMOD_ErrorString(res) });
            return out;
        }
        out.ok = true;
        return out;
    }

    // Matches AsioDeviceCheck.cpp --self-test: hardware-free PCM + FMOD NOSOUND stereo matrix check.
    SelfTestResult runSelfTest() {
        std::lock_guard<std::mutex> lock(mutex_);
        SelfTestResult out;
        auto pcm = makeTone(440.0f);
        float peak = 0.0f;
        double energy = 0.0;
        for (float v : pcm) {
            if (!std::isfinite(v)) {
                out.error = "Non-finite PCM sample";
                return out;
            }
            peak = std::max(peak, std::abs(v));
            energy += double(v) * double(v);
        }
        out.peak = peak;
        out.pcmOk = pcm.size() == 16800 && pcm.front() == 0.0f && pcm.back() == 0.0f &&
                    peak <= 0.050001f && peak > 0.04f && energy > 0.0;
        if (!out.pcmOk) {
            out.error = "PCM tone bounds check failed";
            return out;
        }
        SystemGuard guard;
        FMOD_RESULT res = FMOD_System_Create(&guard.sys, FMOD_VERSION);
        if (res == FMOD_OK) res = FMOD_System_SetOutput(guard.sys, FMOD_OUTPUTTYPE_NOSOUND);
        if (res == FMOD_OK) res = FMOD_System_SetSoftwareFormat(guard.sys, 48000, FMOD_SPEAKERMODE_STEREO, 0);
        if (res == FMOD_OK) res = FMOD_System_Init(guard.sys, 8, FMOD_INIT_NORMAL, nullptr);
        if (res == FMOD_OK) res = playSide(guard.sys, true);
        if (res == FMOD_OK) res = playSide(guard.sys, false);
        out.silentFmodResult = FMOD_ErrorString(res);
        out.ok = (res == FMOD_OK);
        if (!out.ok) out.error = out.silentFmodResult;
        return out;
    }
};

} // namespace webui::fmod
