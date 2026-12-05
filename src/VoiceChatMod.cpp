// Simple (non-proximity) voice chat for LeviLauncher Android.
// Mic (AAudio) -> Opus -> UDP relay -> Opus -> mix -> speaker (AAudio).

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <opus.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>

#ifndef VC_SERVER_HOST
#define VC_SERVER_HOST "127.0.0.1"
#endif
#ifndef VC_SERVER_PORT
#define VC_SERVER_PORT 24454
#endif

namespace {

constexpr const char *kTag = "VoiceChat";
constexpr const char *kModuleId = "voice_chat.main";
constexpr const char *kMuteButtonId = "voice_chat.mute_button";
constexpr const char *kVolumeKey = "volume";

constexpr int kSampleRate = 48000;
constexpr int kFrame = 960; // 20 ms @ 48 kHz, mono
constexpr int kMaxQueuedFrames = 10;
constexpr int kVoiceGatePeak = 400; // simple noise gate (0..32767)
constexpr int kVoiceHangFrames = 15;

enum : uint8_t { kPktHello = 0, kPktVoice = 1 };

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kTag, __VA_ARGS__)

struct Peer {
  OpusDecoder *dec = nullptr;
  std::deque<std::vector<int16_t>> queue;
  bool primed = false;
};

class VoiceEngine {
public:
  void start() {
    if (mRunning.exchange(true)) {
      return;
    }
    int err = 0;
    mEncoder = opus_encoder_create(kSampleRate, 1, OPUS_APPLICATION_VOIP, &err);
    if (!mEncoder || err != OPUS_OK) {
      LOGE("opus_encoder_create failed: %d", err);
      mRunning = false;
      return;
    }
    opus_encoder_ctl(mEncoder, OPUS_SET_BITRATE(24000));
    opus_encoder_ctl(mEncoder, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(mEncoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

    mIn = openStream(AAUDIO_DIRECTION_INPUT);
    mOut = openStream(AAUDIO_DIRECTION_OUTPUT);
    if (!mIn) {
      LOGE("Mic stream failed. Is the microphone permission granted to the launcher?");
    }
    if (!mOut) {
      LOGE("Speaker stream failed.");
    }

    mNetThread = std::thread([this] { netLoop(); });
    if (mIn) {
      mCaptureThread = std::thread([this] { captureLoop(); });
    }
    if (mOut) {
      mPlayThread = std::thread([this] { playLoop(); });
    }
    LOGI("Started, server %s:%d", VC_SERVER_HOST, VC_SERVER_PORT);
  }

  void stop() {
    if (!mRunning.exchange(false)) {
      return;
    }
    if (mCaptureThread.joinable()) mCaptureThread.join();
    if (mPlayThread.joinable()) mPlayThread.join();
    if (mNetThread.joinable()) mNetThread.join();

    closeStream(mIn);
    closeStream(mOut);
    if (mSock >= 0) {
      close(mSock);
      mSock = -1;
    }
    if (mEncoder) {
      opus_encoder_destroy(mEncoder);
      mEncoder = nullptr;
    }
    {
      std::lock_guard lock(mPeersMutex);
      for (auto &[id, peer] : mPeers) {
        if (peer.dec) opus_decoder_destroy(peer.dec);
      }
      mPeers.clear();
    }
    LOGI("Stopped");
  }

  void setMuted(bool muted) { mMuted = muted; }
  void setVolume(float volume) { mVolume = volume; }

private:
  std::atomic_bool mRunning{false};
  std::atomic_bool mMuted{false};
  std::atomic<float> mVolume{1.0f};
  std::atomic_int mSock{-1};

  OpusEncoder *mEncoder = nullptr;
  AAudioStream *mIn = nullptr;
  AAudioStream *mOut = nullptr;
  std::thread mCaptureThread, mPlayThread, mNetThread;

  std::mutex mPeersMutex;
  std::unordered_map<uint16_t, Peer> mPeers;

  static AAudioStream *openStream(aaudio_direction_t dir) {
    AAudioStreamBuilder *b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return nullptr;
    AAudioStreamBuilder_setDirection(b, dir);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 1);
    AAudioStreamBuilder_setSampleRate(b, kSampleRate);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    if (dir == AAUDIO_DIRECTION_INPUT) {
      AAudioStreamBuilder_setInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION);
    } else {
      AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
    }
    AAudioStream *s = nullptr;
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &s);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) {
      LOGE("openStream(%d) failed: %s", dir, AAudio_convertResultToText(r));
      return nullptr;
    }
    if (AAudioStream_requestStart(s) != AAUDIO_OK) {
      AAudioStream_close(s);
      return nullptr;
    }
    return s;
  }

  static void closeStream(AAudioStream *&s) {
    if (s) {
      AAudioStream_requestStop(s);
      AAudioStream_close(s);
      s = nullptr;
    }
  }

  bool openSocket() {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo *res = nullptr;
    const std::string port = std::to_string(VC_SERVER_PORT);
    if (getaddrinfo(VC_SERVER_HOST, port.c_str(), &hints, &res) != 0 || !res) {
      LOGE("Cannot resolve %s", VC_SERVER_HOST);
      return false;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
      LOGE("Socket connect failed");
      if (fd >= 0) close(fd);
      freeaddrinfo(res);
      return false;
    }
    freeaddrinfo(res);
    timeval tv{0, 200 * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    mSock = fd;
    return true;
  }

  // Receives voice from the server, decodes it and queues it per speaker.
  void netLoop() {
    while (mRunning && !openSocket()) {
      std::this_thread::sleep_for(std::chrono::seconds(3));
    }
    auto lastHello = std::chrono::steady_clock::time_point{};
    unsigned char buf[1500];

    while (mRunning) {
      const auto now = std::chrono::steady_clock::now();
      if (now - lastHello >= std::chrono::seconds(2)) {
        const unsigned char hello = kPktHello;
        send(mSock, &hello, 1, 0);
        lastHello = now;
      }
      const ssize_t n = recv(mSock, buf, sizeof(buf), 0);
      if (n < 4 || buf[0] != kPktVoice) continue;

      const uint16_t id = static_cast<uint16_t>((buf[1] << 8) | buf[2]);
      int16_t pcm[kFrame];
      std::lock_guard lock(mPeersMutex);
      Peer &peer = mPeers[id];
      if (!peer.dec) {
        int err = 0;
        peer.dec = opus_decoder_create(kSampleRate, 1, &err);
        if (!peer.dec || err != OPUS_OK) {
          peer.dec = nullptr;
          mPeers.erase(id);
          continue;
        }
      }
      const int got = opus_decode(peer.dec, buf + 3, static_cast<opus_int32>(n - 3),
                                  pcm, kFrame, 0);
      if (got <= 0) continue;
      std::vector<int16_t> frame(kFrame, 0);
      std::copy(pcm, pcm + std::min(got, kFrame), frame.begin());
      peer.queue.push_back(std::move(frame));
      while (peer.queue.size() > kMaxQueuedFrames) peer.queue.pop_front();
    }
  }

  // Reads the mic, encodes 20 ms frames and sends them.
  void captureLoop() {
    int16_t pcm[kFrame];
    unsigned char out[1 + 400];
    int hang = 0;

    while (mRunning) {
      int got = 0;
      while (got < kFrame && mRunning) {
        const int32_t r = AAudioStream_read(mIn, pcm + got, kFrame - got, 100 * 1000000LL);
        if (r < 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
          break;
        }
        got += r;
      }
      if (got < kFrame || mMuted || mSock < 0) continue;

      int peak = 0;
      for (int i = 0; i < kFrame; ++i) peak = std::max(peak, std::abs(static_cast<int>(pcm[i])));
      if (peak > kVoiceGatePeak) {
        hang = kVoiceHangFrames;
      } else if (hang > 0) {
        --hang;
      }
      if (hang == 0) continue; // silence: don't waste bandwidth

      const opus_int32 bytes = opus_encode(mEncoder, pcm, kFrame, out + 1, sizeof(out) - 1);
      if (bytes > 0) {
        out[0] = kPktVoice;
        send(mSock, out, static_cast<size_t>(bytes) + 1, 0);
      }
    }
  }

  // Mixes every speaker's queued frame and writes it to the speaker.
  void playLoop() {
    int16_t mix[kFrame];
    int32_t acc[kFrame];

    while (mRunning) {
      std::memset(acc, 0, sizeof(acc));
      {
        std::lock_guard lock(mPeersMutex);
        for (auto &[id, peer] : mPeers) {
          if (!peer.primed) {
            if (peer.queue.size() < 2) continue; // small jitter buffer
            peer.primed = true;
          }
          if (peer.queue.empty()) {
            peer.primed = false;
            continue;
          }
          const auto &frame = peer.queue.front();
          for (int i = 0; i < kFrame; ++i) acc[i] += frame[i];
          peer.queue.pop_front();
        }
      }
      const float gain = mVolume;
      for (int i = 0; i < kFrame; ++i) {
        const int32_t v = static_cast<int32_t>(acc[i] * gain);
        mix[i] = static_cast<int16_t>(std::clamp(v, -32768, 32767));
      }
      const int32_t r = AAudioStream_write(mOut, mix, kFrame, 100 * 1000000LL);
      if (r < 0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
};

class VoiceChatMod {
public:
  static VoiceChatMod &instance() {
    static VoiceChatMod mod;
    return mod;
  }

  VoiceChatMod() : mSelf(*ll::mod::NativeMod::current()) {}

  bool load() {
    mSelf.getLogger().info("Voice chat loaded");
    return true;
  }

  bool enable() {
    const bool moduleOk =
        pl::modmenu::ModuleBuilder(kModuleId, "Voice Chat")
            .modId(mSelf.getId())
            .description("Simple voice chat over a UDP relay server.")
            .defaultEnabled(true)
            .onToggle(onModuleToggle)
            .config(kVolumeKey, "Volume", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .onConfigChanged(onConfigChanged)
            .registerModule();

    const bool buttonOk =
        moduleOk &&
        pl::modmenu::ButtonBuilder(kMuteButtonId, "Voice Chat Mute")
            .moduleId(kModuleId)
            .label("Mute")
            .behavior(pl::modmenu::ButtonBehavior::Toggle)
            .onEvent(onButtonEvent)
            .registerButton();

    if (!moduleOk || !buttonOk) {
      mSelf.getLogger().error("Mod Menu registration failed (module={} button={})",
                              moduleOk, buttonOk);
    }
    mEngine.start();
    return true;
  }

  bool disable() {
    mEngine.stop();
    unregisterMenu();
    return true;
  }

  bool unload() {
    mEngine.stop();
    unregisterMenu();
    return true;
  }

private:
  ll::mod::NativeMod &mSelf;
  VoiceEngine mEngine;

  void unregisterMenu() {
    pl::modmenu::unregisterButton(kMuteButtonId);
    pl::modmenu::unregisterModule(kModuleId);
  }

  static void onModuleToggle(std::string_view moduleId, bool enabled) {
    if (moduleId != kModuleId) return;
    if (enabled) {
      instance().mEngine.start();
    } else {
      instance().mEngine.stop();
    }
  }

  static void onConfigChanged(std::string_view moduleId, std::string_view key,
                              std::string_view value) {
    if (moduleId != kModuleId || key != kVolumeKey) return;
    const int percent = std::atoi(std::string(value).c_str());
    instance().mEngine.setVolume(std::clamp(percent, 0, 200) / 100.0f);
  }

  static void onButtonEvent(std::string_view buttonId, pl::modmenu::ButtonEvent event,
                            float value) {
    if (buttonId == kMuteButtonId && event == pl::modmenu::ButtonEvent::StateChanged) {
      instance().mEngine.setMuted(value > 0.5f);
    }
  }
};

} // namespace

PL_REGISTER_MOD(VoiceChatMod, VoiceChatMod::instance())
