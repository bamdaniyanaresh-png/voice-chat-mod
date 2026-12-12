// Proximity voice chat for LeviLauncher Android.
// Mic (AAudio) -> Opus -> UDP relay -> Opus -> per-speaker volume -> mix -> speaker (AAudio).
// The server decides who is close enough to be heard (using the positions the clients send)
// and tells each listener how loud every speaker is.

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
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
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

#include "GameBridge.hpp"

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
constexpr const char *kVolumeKey = "volume";
constexpr const char *kRoomKey = "room";
constexpr const char *kPinKey = "pin";
constexpr const char *kTestModeKey = "test_mode";
constexpr const char *kTestXKey = "test_x";
constexpr const char *kTestZKey = "test_z";
constexpr int kMaxTrackedPeers = 6;

// Button icons (SVG). Vanilla Minecraft style pixel icons.
constexpr const char *kMicSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 27 27" shape-rendering="crispEdges" fill="#1E1B1B"><rect x="10" y="0" width="6" height="1"/><rect x="10" y="1" width="6" height="1"/><rect x="8" y="2" width="10" height="1"/><rect x="8" y="3" width="10" height="1"/><rect x="8" y="4" width="10" height="1"/><rect x="8" y="5" width="10" height="1"/><rect x="8" y="6" width="10" height="1"/><rect x="8" y="7" width="10" height="1"/><rect x="8" y="8" width="10" height="1"/><rect x="8" y="9" width="10" height="1"/><rect x="4" y="10" width="3" height="1"/><rect x="8" y="10" width="10" height="1"/><rect x="19" y="10" width="3" height="1"/><rect x="4" y="11" width="3" height="1"/><rect x="8" y="11" width="10" height="1"/><rect x="19" y="11" width="3" height="1"/><rect x="4" y="12" width="3" height="1"/><rect x="8" y="12" width="10" height="1"/><rect x="19" y="12" width="3" height="1"/><rect x="4" y="13" width="3" height="1"/><rect x="8" y="13" width="10" height="1"/><rect x="19" y="13" width="3" height="1"/><rect x="4" y="14" width="3" height="1"/><rect x="10" y="14" width="6" height="1"/><rect x="19" y="14" width="3" height="1"/><rect x="4" y="15" width="3" height="1"/><rect x="10" y="15" width="6" height="1"/><rect x="19" y="15" width="3" height="1"/><rect x="4" y="16" width="6" height="1"/><rect x="16" y="16" width="6" height="1"/><rect x="4" y="17" width="6" height="1"/><rect x="16" y="17" width="6" height="1"/><rect x="6" y="18" width="14" height="1"/><rect x="6" y="19" width="14" height="1"/><rect x="8" y="20" width="10" height="1"/><rect x="8" y="21" width="10" height="1"/><rect x="11" y="22" width="4" height="1"/><rect x="11" y="23" width="4" height="1"/><rect x="7" y="24" width="12" height="1"/><rect x="7" y="25" width="12" height="1"/><rect x="7" y="26" width="12" height="1"/></svg>)svg";
constexpr const char *kHeadphonesSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 12 12" shape-rendering="crispEdges" fill="#1E1B1B"><rect x="3" y="2" width="6" height="1"/><rect x="2" y="3" width="2" height="1"/><rect x="8" y="3" width="2" height="1"/><rect x="2" y="4" width="1" height="1"/><rect x="9" y="4" width="1" height="1"/><rect x="1" y="5" width="2" height="1"/><rect x="9" y="5" width="2" height="1"/><rect x="0" y="6" width="3" height="1"/><rect x="9" y="6" width="3" height="1"/><rect x="0" y="7" width="3" height="1"/><rect x="9" y="7" width="3" height="1"/><rect x="0" y="8" width="3" height="1"/><rect x="9" y="8" width="3" height="1"/><rect x="1" y="9" width="2" height="1"/><rect x="9" y="9" width="2" height="1"/></svg>)svg";

constexpr int kSampleRate = 48000;
constexpr int kFrame = 960; // 20 ms @ 48 kHz, mono
constexpr int kMaxQueuedFrames = 10;
constexpr int kVoiceGatePeak = 400; // simple noise gate (0..32767)
constexpr int kVoiceHangFrames = 15;
constexpr size_t kMaxKeyBytes = 48;
constexpr const char *kLobby = "lobby";

// Packets: client -> server: [0][room key] hello, [1][opus] voice, [2][text] log, [3][pos] position
//          server -> client: [1][sender id:2][volume:1][opus], [4][player id:2][members:1] reply to hello
enum : uint8_t { kPktHello = 0, kPktVoice = 1, kPktDiag = 2, kPktPos = 3, kPktAck = 4 };

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kTag, __VA_ARGS__)

// Keep only letters, digits and "_" (max 16), lower case, so "K7m2" and "k7m2" are the same PIN.
std::string sanitizePin(std::string_view value) {
  std::string out;
  for (const char c : value) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
      out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (out.size() >= 16) break;
  }
  return out;
}

std::string hashHex(const std::string &text) { // FNV-1a 64 bit
  uint64_t h = 1469598103934665603ULL;
  for (const unsigned char c : text) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
  return buf;
}

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct Peer {
  OpusDecoder *dec = nullptr;
  std::deque<std::vector<int16_t>> queue;
  bool primed = false;
  float target = 1.0f; // volume the server asked for (0..1, from distance)
  float current = 1.0f; // smoothed, avoids clicks when the distance changes
};

class VoiceEngine {
public:
  VoiceEngine() {
    for (auto &v : mPeerVol) v = 1.0f;
  }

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
    clearPeers();
    mReady = false;
    LOGI("Stopped");
  }

  // Room 0 = off (silent), unless the game bridge provides a world key (not available yet).
  // Room 1..99 + PIN = a private group. Inside the group the server fades the voice with distance.
  void setRoom(int room) { mRoomNumber = room; }
  void setPin(const std::string &pin) {
    std::lock_guard lock(mRoomMutex);
    mRoomPin = pin;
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
  std::atomic_bool mDeafened{false};
  std::atomic<float> mPeerVol[kMaxTrackedPeers];
  std::atomic<float> mVolume{1.0f};
  std::atomic_int mSock{-1};
  std::atomic_int mRoomNumber{0};
  std::atomic_bool mReady{false}; // true when we are in a real room and the server knows it
  std::atomic<int64_t> mLastAckMs{0}; // last time the server answered our hello

  std::mutex mRoomMutex;
  std::string mRoomPin;
  std::mutex mDiagMutex;
  std::vector<std::string> mDiag;

  OpusEncoder *mEncoder = nullptr;
  AAudioStream *mIn = nullptr;
  AAudioStream *mOut = nullptr;
  std::thread mCaptureThread, mPlayThread, mNetThread;

  std::mutex mPeersMutex;
  std::unordered_map<uint16_t, Peer> mPeers;

  void clearPeers() {
    std::lock_guard lock(mPeersMutex);
    for (auto &[id, peer] : mPeers) {
      if (peer.dec) opus_decoder_destroy(peer.dec);
    }
    mPeers.clear();
  }

  // The room we WANT to be in right now.
  std::string desiredKey() {
    std::string pin;
    {
      std::lock_guard lock(mRoomMutex);
      pin = mRoomPin;
    }
    const int room = mRoomNumber;
    if (room > 0) return "r" + std::to_string(room) + "-" + pin;
    const std::string world = gamebridge::getWorldKey();
    if (!world.empty()) return "w" + hashHex(world) + "-" + pin;
    return kLobby;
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
    timeval tv{0, 50 * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    const int old = mSock.exchange(fd);
    if (old >= 0) { // give other threads a moment to leave send() before the old fd is closed
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      close(old);
    }
    return true;
  }

  void sendHello(const std::string &key) {
    unsigned char hello[1 + kMaxKeyBytes];
    hello[0] = kPktHello;
    const size_t len = std::min<size_t>(key.size(), kMaxKeyBytes);
    std::memcpy(hello + 1, key.data(), len);
    send(mSock, hello, 1 + len, 0);
  }

  void sendPosition(const gamebridge::PlayerState &p) {
    unsigned char msg[1 + 3 * 4 + 1];
    msg[0] = kPktPos;
    std::memcpy(msg + 1, &p.x, 4); // little endian on Android (arm64)
    std::memcpy(msg + 5, &p.y, 4);
    std::memcpy(msg + 9, &p.z, 4);
    msg[13] = p.dimension;
    send(mSock, msg, sizeof(msg), 0);
  }

  // Networking: room handling, position updates, receiving voice.
  void netLoop() {
    while (mRunning && !openSocket()) {
      std::this_thread::sleep_for(std::chrono::seconds(3));
    }
    note(std::string("mod started: mic=") + (mIn ? "ok" : "FAILED") +
         " speaker=" + (mOut ? "ok" : "FAILED"));

    std::string pending, announced;
    int unanswered = 0;
    bool connectedNoted = false;
    auto pendingSince = std::chrono::steady_clock::now();
    auto lastHello = std::chrono::steady_clock::time_point{};
    auto lastPos = std::chrono::steady_clock::time_point{};
    unsigned char buf[1500];

    while (mRunning) {
      const auto now = std::chrono::steady_clock::now();

      // 1) Which room do we want? Wait 600 ms after the last change (PIN typing).
      const std::string desired = desiredKey();
      if (desired != pending) {
        pending = desired;
        pendingSince = now;
      }
      bool announceNow = false;
      if (pending != announced && now - pendingSince >= std::chrono::milliseconds(600)) {
        announced = pending;
        announceNow = true;
        unanswered = 0;
        connectedNoted = false;
        clearPeers(); // forget everyone from the old room
        note("room: " + announced);
      }
      mReady = (pending == announced) && !announced.empty() && announced != kLobby;

      // 2) Hello (keeps us registered in the room on the server).
      // Hello every 0.5 s until the server answers, then every 2 s. If the server stays silent
      // (lost packets, network change, stale tunnel) open a fresh socket and try again.
      const bool acked = mLastAckMs != 0 && nowMs() - mLastAckMs < 6000;
      if (acked) unanswered = 0;
      const auto helloEvery = acked ? std::chrono::milliseconds(2000) : std::chrono::milliseconds(500);
      if (!announced.empty() && (announceNow || now - lastHello >= helloEvery)) {
        sendHello(announced);
        lastHello = now;
        if (!acked) ++unanswered;
      }
      if (unanswered >= 10) {
        note("no reply from server, reconnecting");
        unanswered = 0;
        connectedNoted = false;
        mLastAckMs = 0;
        while (mRunning && !openSocket()) std::this_thread::sleep_for(std::chrono::seconds(2));
        lastHello = std::chrono::steady_clock::time_point{};
        continue;
      }

      // 3) Our position, 10 times per second (only if the game bridge has one).
      if (mReady && now - lastPos >= std::chrono::milliseconds(100)) {
        gamebridge::PlayerState p;
        if (gamebridge::getLocalPlayer(p)) sendPosition(p);
        lastPos = now;
      }

      // 4) Status messages for the server log.
      std::vector<std::string> pendingNotes;
      {
        std::lock_guard lock(mDiagMutex);
        pendingNotes.swap(mDiag);
      }
      for (const auto &text : pendingNotes) {
        unsigned char msg[1 + 120];
        msg[0] = kPktDiag;
        const size_t len = std::min<size_t>(text.size(), 120);
        std::memcpy(msg + 1, text.data(), len);
        send(mSock, msg, 1 + len, 0);
      }

      // 5) Incoming voice: [1][id:2][volume:1][opus].
      const ssize_t n = recv(mSock, buf, sizeof(buf), 0);
      if (n >= 4 && buf[0] == kPktAck) {
        mLastAckMs = nowMs();
        if (!connectedNoted) {
          connectedNoted = true;
          note("connected: player " + std::to_string((buf[1] << 8) | buf[2]) + ", " +
               std::to_string(buf[3]) + " in room");
        }
        continue;
      }
      if (n < 5 || buf[0] != kPktVoice || !mReady) continue;

      const uint16_t id = static_cast<uint16_t>((buf[1] << 8) | buf[2]);
      const float volume = static_cast<float>(buf[3]) / 255.0f;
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
        peer.current = volume; // start at the right loudness
      }
      peer.target = volume;
      const int got = opus_decode(peer.dec, buf + 4, static_cast<opus_int32>(n - 4),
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
      if (got < kFrame || mMuted || mDeafened || !mReady || mSock < 0) continue;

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

  // Mixes every speaker's queued frame (scaled by distance) and writes it to the speaker.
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
          peer.current += (peer.target - peer.current) * 0.25f;
          const float personal =
              (id >= 1 && id <= kMaxTrackedPeers) ? mPeerVol[id - 1].load() : 1.0f;
          const float gain = personal * peer.current;
          if (!mDeafened && gain > 0.001f) {
            for (int i = 0; i < kFrame; ++i) acc[i] += static_cast<int32_t>(frame[i] * gain);
          }
          peer.queue.pop_front();
        }
      }
      const float master = mVolume;
      for (int i = 0; i < kFrame; ++i) {
        const int32_t v = static_cast<int32_t>(acc[i] * master);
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
    gamebridge::setLogCallback(&VoiceChatMod::onBridgeLog);
    gamebridge::init();

    const bool moduleOk =
        pl::modmenu::ModuleBuilder(kModuleId, "Voice Chat")
            .modId(mSelf.getId())
            .description("Proximity voice chat over a UDP relay server.")
            .defaultEnabled(true)
            .onToggle(onModuleToggle)
            .config(kVolumeKey, "Volume", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config(kRoomKey, "Room (0 = off, 1-99 = your group)",
                    pl::modmenu::ConfigType::SliderInt, "0", "0", "99")
            // Type 6 = text box in the launcher's Mod Menu (opens the keyboard).
            .config(kPinKey, "Room PIN (type with keyboard)",
                    static_cast<pl::modmenu::ConfigType>(6), "", "", "")
            .config("vol_1", "Player 1 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_2", "Player 2 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_3", "Player 3 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_4", "Player 4 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_5", "Player 5 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config("vol_6", "Player 6 volume (0 = mute)", pl::modmenu::ConfigType::SliderInt, "100", "0", "200")
            .config(kTestModeKey, "TEST: fake position (0 = off, 1 = on)",
                    pl::modmenu::ConfigType::SliderInt, "0", "0", "1")
            .config(kTestXKey, "TEST: my X position", pl::modmenu::ConfigType::SliderInt, "0", "-500", "500")
            .config(kTestZKey, "TEST: my Z position", pl::modmenu::ConfigType::SliderInt, "0", "-500", "500")
            .onConfigChanged(onConfigChanged)
            .registerModule();

    const bool micOk =
        moduleOk &&
        pl::modmenu::ButtonBuilder(kMicButtonId, "Voice Chat Mic Mute")
            .moduleId(kModuleId)
            .label("Mic")
            .behavior(pl::modmenu::ButtonBehavior::Toggle)
            .stylePreset(pl::modmenu::ButtonStylePreset::Accent)
            .styleColors(0xFF8B8B8BU, 0xFFE04A4AU, 0x99E04A4AU) // red when muted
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
            .styleColors(0xFF8B8B8BU, 0xFFE04A4AU, 0x99E04A4AU) // red when deafened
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
    gamebridge::shutdown();
    return true;
  }

  bool unload() {
    mEngine.stop();
    unregisterMenu();
    gamebridge::shutdown();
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

  static void onBridgeLog(const std::string &text) { instance().mEngine.note(text); }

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
    VoiceEngine &engine = instance().mEngine;
    engine.note("config " + std::string(key) + "=" + std::string(value));

    if (key == kPinKey) {
      engine.setPin(sanitizePin(value));
      return;
    }
    const int v = std::atoi(std::string(value).c_str());
    if (key == kRoomKey) {
      engine.setRoom(std::clamp(v, 0, 99));
    } else if (key == kVolumeKey) {
      engine.setVolume(std::clamp(v, 0, 200) / 100.0f);
    } else if (key == kTestModeKey) {
      gamebridge::setTestMode(v != 0);
    } else if (key == kTestXKey) {
      gamebridge::setTestX(static_cast<float>(v));
    } else if (key == kTestZKey) {
      gamebridge::setTestZ(static_cast<float>(v));
    } else if (key.size() > 4 && key.substr(0, 4) == "vol_") {
      const int id = std::atoi(std::string(key.substr(4)).c_str());
      engine.setPeerVolume(id, std::clamp(v, 0, 200) / 100.0f);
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
