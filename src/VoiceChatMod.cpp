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
#include <cctype>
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
constexpr const char *kMicButtonId = "voice_chat.mic_button";
constexpr const char *kDeafenButtonId = "voice_chat.deafen_button";
constexpr int kMaxTrackedPeers = 6;

// Button icons (SVG). Replace these strings with your own SVG to change the icons.
constexpr const char *kMicSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64"><rect x="24" y="8" width="16" height="30" rx="8" fill="#FFFFFF"/><path d="M16 30a16 16 0 0 0 32 0" fill="none" stroke="#FFFFFF" stroke-width="4" stroke-linecap="round"/><path d="M32 46v10M24 56h16" stroke="#FFFFFF" stroke-width="4" stroke-linecap="round"/></svg>)svg";
constexpr const char *kHeadphonesSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64"><path d="M12 40V32a20 20 0 0 1 40 0v8" fill="none" stroke="#FFFFFF" stroke-width="5" stroke-linecap="round"/><rect x="8" y="36" width="12" height="20" rx="5" fill="#FFFFFF"/><rect x="44" y="36" width="12" height="20" rx="5" fill="#FFFFFF"/></svg>)svg";
constexpr const char *kVolumeKey = "volume";
constexpr const char *kRoomKey = "room";
constexpr const char *kPinKey = "pin";

constexpr int kSampleRate = 48000;
constexpr int kFrame = 960; // 20 ms @ 48 kHz, mono
constexpr int kMaxQueuedFrames = 10;
constexpr int kVoiceGatePeak = 400; // simple noise gate (0..32767)
constexpr int kVoiceHangFrames = 15;

enum : uint8_t { kPktHello = 0, kPktVoice = 1, kPktDiag = 2 };

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kTag, __VA_ARGS__)

// Keep only letters, digits and "_" (max 16) so the room key is always valid.
std::string sanitizePin(std::string_view value) {
  std::string out;
  for (const char c : value) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') out.push_back(c);
    if (out.size() >= 16) break;
  }
  return out;
}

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

  VoiceEngine() {
    for (auto &v : mPeerVol) v = 1.0f;
  }

  // Room 0 = not in any room (silent). Room 1..99 + PIN 0..9999 = private group.
  void setRoom(int room) {
    mRoomNumber = room;
    applyRoom();
  }
  void setPin(const std::string &pin) {
    {
      std::lock_guard lock(mRoomMutex);
      mRoomPin = pin;
    }
    applyRoom();
  }

  // Short status text; the net thread sends it to the server, which prints it in Termux.
  void note(const std::string &text) {
    LOGI("%s", text.c_str());
    std::lock_guard lock(mDiagMutex);
    if (mDiag.size() < 30) mDiag.push_back(text);
  }

  void setMuted(bool muted) { mMuted = muted; }
  void setDeafened(bool deafened) { mDeafened = deafened; }
  // Player ids are assigned by the server in join order (1, 2, 3...). 0.0 = muted.
  void setPeerVolume(int id, float volume) {
    if (id >= 1 && id <= kMaxTrackedPeers) mPeerVol[id - 1] = volume;
  }
  void setVolume(float volume) { mVolume = volume; }

private:
  std::atomic_bool mRunning{false};
  std::atomic_bool mMuted{false};
  std::atomic_int mRoomNumber{0};
  std::atomic<int64_t> mRoomChangedMs{0};
  std::atomic_bool mInRoom{false};
  std::atomic_bool mRoomDirty{true};
  std::mutex mRoomMutex;
  std::string mRoomPin;
  std::mutex mDiagMutex;
  std::vector<std::string> mDiag;
  std::atomic_bool mDeafened{false};
  std::atomic<float> mPeerVol[kMaxTrackedPeers];
  std::atomic<float> mVolume{1.0f};
  std::atomic_int mSock{-1};

  OpusEncoder *mEncoder = nullptr;
  AAudioStream *mIn = nullptr;
  AAudioStream *mOut = nullptr;
  std::thread mCaptureThread, mPlayThread, mNetThread;

  std::mutex mPeersMutex;
  std::unordered_map<uint16_t, Peer> mPeers;

  static int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  std::string roomKey() {
    std::lock_guard lock(mRoomMutex);
    return "r" + std::to_string(mRoomNumber.load()) + "-" + mRoomPin;
  }

  void applyRoom() {
    mInRoom = mRoomNumber > 0;
    mRoomChangedMs = nowMs();
    mRoomDirty = true;
    // Forget everyone from the old room.
    std::lock_guard lock(mPeersMutex);
    for (auto &[id, peer] : mPeers) {
      if (peer.dec) opus_decoder_destroy(peer.dec);
    }
    mPeers.clear();
  }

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
    note(std::string("mod started: mic=") + (mIn ? "ok" : "FAILED") +
         " speaker=" + (mOut ? "ok" : "FAILED"));
    auto lastHello = std::chrono::steady_clock::time_point{};
    unsigned char buf[1500];

    while (mRunning) {
      const auto now = std::chrono::steady_clock::now();
      const bool settled = nowMs() - mRoomChangedMs >= 600; // wait while the PIN is being typed
      if (settled && (mRoomDirty.exchange(false) || now - lastHello >= std::chrono::seconds(2))) {
        // hello = [0][room key]. Room 0 says hello from "lobby" (no voice there).
        const std::string key = mInRoom ? roomKey() : std::string("lobby");
        unsigned char hello[1 + 32];
        hello[0] = kPktHello;
        const size_t roomLen = std::min<size_t>(key.size(), 32);
        std::memcpy(hello + 1, key.data(), roomLen);
        send(mSock, hello, 1 + roomLen, 0);
        lastHello = now;
      }
      std::vector<std::string> pending;
      {
        std::lock_guard lock(mDiagMutex);
        pending.swap(mDiag);
      }
      for (const auto &text : pending) {
        unsigned char msg[1 + 120];
        msg[0] = kPktDiag;
        const size_t len = std::min<size_t>(text.size(), 120);
        std::memcpy(msg + 1, text.data(), len);
        send(mSock, msg, 1 + len, 0);
      }
      const ssize_t n = recv(mSock, buf, sizeof(buf), 0);
      if (n < 4 || buf[0] != kPktVoice || !mInRoom) continue;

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
      if (got < kFrame || mMuted || mDeafened || !mInRoom || mRoomDirty || mSock < 0) continue;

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
          const float pv = (id >= 1 && id <= kMaxTrackedPeers) ? mPeerVol[id - 1].load() : 1.0f;
          if (!mDeafened && pv > 0.0f) {
            for (int i = 0; i < kFrame; ++i) acc[i] += static_cast<int32_t>(frame[i] * pv);
          }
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
            .config(kRoomKey, "Room number (0 = off, 1-99)", pl::modmenu::ConfigType::SliderInt, "0", "0", "99")
            // Type 6 = text box in the launcher's Mod Menu (opens the keyboard).
            .config(kPinKey, "Room PIN (type with keyboard)", static_cast<pl::modmenu::ConfigType>(6), "", "", "")
            .config("vol_1", "Player 1 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_2", "Player 2 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_3", "Player 3 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_4", "Player 4 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_5", "Player 5 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_6", "Player 6 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .onConfigChanged(onConfigChanged)
            .registerModule();

    const bool micOk =
        moduleOk &&
        pl::modmenu::ButtonBuilder(kMicButtonId, "Voice Chat Mic Mute")
            .moduleId(kModuleId)
            .label("Mic")
            .behavior(pl::modmenu::ButtonBehavior::Toggle)
            .stylePreset(pl::modmenu::ButtonStylePreset::Accent)
            .styleColors(0xCC24282CU, 0xFFE04A4AU, 0x99E04A4AU) // red when muted
            .textColor(0xFFFFFFFFU)
            .activeTextColor(0xFFFFFFFFU)
            .svgIcon(kMicSvg)
            .onEvent(onButtonEvent)
            .registerButton();

    const bool deafenOk =
        moduleOk &&
        pl::modmenu::ButtonBuilder(kDeafenButtonId, "Voice Chat Deafen")
            .moduleId(kModuleId)
            .label("Deaf")
            .behavior(pl::modmenu::ButtonBehavior::Toggle)
            .stylePreset(pl::modmenu::ButtonStylePreset::Accent)
            .styleColors(0xCC24282CU, 0xFFE04A4AU, 0x99E04A4AU) // red when deafened
            .textColor(0xFFFFFFFFU)
            .activeTextColor(0xFFFFFFFFU)
            .svgIcon(kHeadphonesSvg)
            .onEvent(onButtonEvent)
            .registerButton();
    const bool buttonOk = micOk && deafenOk;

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
    pl::modmenu::unregisterButton(kMicButtonId);
    pl::modmenu::unregisterButton(kDeafenButtonId);
    pl::modmenu::unregisterModule(kModuleId);
  }

  static void onModuleToggle(std::string_view moduleId, bool enabled) {
    if (moduleId != kModuleId) return;
    instance().mEngine.note(std::string("module toggle: ") + (enabled ? "ON" : "OFF"));
    if (enabled) {
      instance().mEngine.start();
    } else {
      instance().mEngine.stop();
    }
  }

  static void onConfigChanged(std::string_view moduleId, std::string_view key,
                              std::string_view value) {
    if (moduleId != kModuleId) return;
    instance().mEngine.note("config " + std::string(key) + "=" + std::string(value));
    const int percent = std::clamp(std::atoi(std::string(value).c_str()), 0, 200);
    if (key == kRoomKey) {
      instance().mEngine.setRoom(std::clamp(percent, 0, 99));
    } else if (key == kPinKey) {
      instance().mEngine.setPin(sanitizePin(value));
    } else if (key == kVolumeKey) {
      instance().mEngine.setVolume(percent / 100.0f);
    } else if (key.size() > 4 && key.substr(0, 4) == "vol_") {
      const int id = std::atoi(std::string(key.substr(4)).c_str());
      instance().mEngine.setPeerVolume(id, percent / 100.0f);
    }
  }

  static void onButtonEvent(std::string_view buttonId, pl::modmenu::ButtonEvent event,
                            float value) {
    if (event != pl::modmenu::ButtonEvent::StateChanged) return;
    if (buttonId == kMicButtonId) {
      instance().mEngine.setMuted(value > 0.5f);
    } else if (buttonId == kDeafenButtonId) {
      instance().mEngine.setDeafened(value > 0.5f);
    }
  }
};

} // namespace

PL_REGISTER_MOD(VoiceChatMod, VoiceChatMod::instance())
