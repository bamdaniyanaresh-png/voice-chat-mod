#include "GameBridge.hpp"

#include <dlfcn.h>
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

// ---------------------------------------------------------------------------------------------
// Game hooks for Minecraft Bedrock 1.26.7X.X and 1.26.6X.X (arm64), detected automatically.
//
// The byte signatures and the memory offsets below are taken from BedrockTools
// (https://github.com/QYCottage/BedrockTools, MIT License, Copyright (c) 2026 RadiantByte).
// See THIRD_PARTY_NOTICES.md. When Minecraft updates, take the new "NormalTick" and
// "LocalPlayerChangeDimension" signatures (and offsets, if they changed) from BedrockTools'
// src/sdk/memory/Signatures.cpp and include/bedrocktools/sdk/offsets/*.hpp and give them to the
// GitHub workflow (see docs/GAME_BRIDGE.md).
// ---------------------------------------------------------------------------------------------

// PRIMARY set = newest supported version (Minecraft 1.26.7X.X). The GitHub workflow can override it (inputs
// sig_tick, sig_dimension, off_state_vector, off_packet_size) by writing src/GameSignatures.override.hpp, so a
// newer Minecraft version only needs the new values from BedrockTools, no code change.
// FALLBACK set = Minecraft 1.26.6X.X (built in below). The version is detected by which
// "LocalPlayerChangeDimension" signature is found in the game.
#if __has_include("GameSignatures.override.hpp")
#include "GameSignatures.override.hpp"
#endif
#ifndef VC_SIG_TICK
#define VC_SIG_TICK "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D1 54 D0 3B D5 F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? 39"
#endif
#ifndef VC_SIG_CHANGE_DIMENSION
#define VC_SIG_CHANGE_DIMENSION "? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 5A D0 3B D5 F6 03 01 AA F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? ? ? ? ? F9 ? ? ? B9"
#endif
#ifndef VC_OFF_STATE_VECTOR
#define VC_OFF_STATE_VECTOR 0x230 /* Actor -> pointer to a component starting with Vec3 position */
#endif
#ifndef VC_OFF_PACKET_SIZE
#define VC_OFF_PACKET_SIZE 0x30 /* ChangeDimensionPacket payload starts here (int dimensionId) */
#endif
// Built-in fallback for Minecraft 1.26.6X.X.
#define VC_SIG_CHANGE_DIMENSION_66 "? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 5A D0 3B D5 F6 03 01 AA F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? ? ? ? ? B9"
#define VC_OFF_STATE_VECTOR_66 0x228

namespace gamebridge {
namespace {

constexpr const char *kSigNormalTick = VC_SIG_TICK;
constexpr const char *kSigChangeDimension = VC_SIG_CHANGE_DIMENSION;
constexpr const char *kSigChangeDimension66 = VC_SIG_CHANGE_DIMENSION_66;
constexpr size_t kOffStateVector = VC_OFF_STATE_VECTOR;
constexpr size_t kOffStateVector66 = VC_OFF_STATE_VECTOR_66;
constexpr size_t kPacketSize = VC_OFF_PACKET_SIZE;
std::atomic<size_t> gStateOffset{VC_OFF_STATE_VECTOR};

using TickFn = void (*)(void *);
using ChangeDimensionFn = void (*)(void *, void *);

std::mutex gMutex;
PlayerState gState;
int64_t gStateMs = 0;
std::string gWorldKey;
bool gTestMode = false;
float gTestX = 0.0f;
float gTestZ = 0.0f;

std::atomic_int gDimension{0};
std::atomic_bool gFirstLogged{false};
std::atomic_bool gRunning{false};
std::thread gInstaller;
TickFn gTickOriginal = nullptr;
ChangeDimensionFn gChangeDimensionOriginal = nullptr;
void *gTickTarget = nullptr;
void *gChangeDimensionTarget = nullptr;
void (*gLog)(const std::string &) = nullptr;

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void log(const std::string &text) {
  if (gLog) gLog(text);
}

bool sane(float v) { return std::isfinite(v) && std::fabs(v) < 3.0e7f; }

// Hook: runs after every tick of the local player. "player" is the LocalPlayer.
void tickDetour(void *player) {
  if (gTickOriginal) gTickOriginal(player);
  if (!player) return;
  auto *base = reinterpret_cast<unsigned char *>(player);
  void *component = *reinterpret_cast<void **>(base + gStateOffset.load());
  if (!component) return;
  float v[3];
  std::memcpy(v, component, sizeof(v));
  if (!sane(v[0]) || !sane(v[1]) || !sane(v[2])) return;
  updateLocalPlayer(v[0], v[1], v[2], static_cast<uint8_t>(gDimension.load() & 0xFF));
  if (!gFirstLogged.exchange(true)) {
    char text[96];
    std::snprintf(text, sizeof(text), "first player position: %.1f %.1f %.1f dim=%d",
                  v[0], v[1], v[2], gDimension.load());
    log(text);
  }
}

// Hook: the server moved the local player to another dimension.
void changeDimensionDetour(void *player, void *packet) {
  if (packet) {
    const int dimension = *reinterpret_cast<int *>(reinterpret_cast<unsigned char *>(packet) + kPacketSize);
    if (dimension >= 0 && dimension < 256) gDimension = dimension;
  }
  if (gChangeDimensionOriginal) gChangeDimensionOriginal(player, packet);
}

// Waits for libminecraftpe.so, finds the two functions and installs the hooks.
// Runs on its own thread so the game is never blocked. Fails safely: no hook = no positions.
void installerThread() {
  void *lib = nullptr;
  while (gRunning) {
    lib = dlopen("libminecraftpe.so", RTLD_NOW | RTLD_NOLOAD);
    if (lib) break;
    std::this_thread::sleep_for(std::chrono::seconds(2));
  }
  if (!gRunning) return;
  dlclose(lib);

  const uintptr_t tick = pl::memory::resolveSignature(kSigNormalTick, "libminecraftpe.so");
  uintptr_t dimension = pl::memory::resolveSignature(kSigChangeDimension, "libminecraftpe.so");
  const char *version = "1.26.7X";
  size_t offset = kOffStateVector;
  if (!dimension) { // maybe an older Minecraft (1.26.6X): other signature and other offset
    dimension = pl::memory::resolveSignature(kSigChangeDimension66, "libminecraftpe.so");
    version = "1.26.6X";
    offset = kOffStateVector66;
  }
  if (!gRunning) return;

  std::string status = "game hooks:";
  if (tick && dimension) {
    gStateOffset = offset; // the offset depends on the Minecraft version
    status += std::string(" version=") + version;
  } else {
    status += " NO MATCH (unsupported Minecraft version, or the signatures need an update)";
  }
  if (tick && dimension &&
      pl::memory::hook(reinterpret_cast<void *>(tick), reinterpret_cast<void *>(&tickDetour),
                       reinterpret_cast<void **>(&gTickOriginal)) == 0) {
    gTickTarget = reinterpret_cast<void *>(tick);
    status += " tick=ok";
  } else if (tick && dimension) {
    status += " tick=hook failed";
  }
  if (dimension &&
      pl::memory::hook(reinterpret_cast<void *>(dimension), reinterpret_cast<void *>(&changeDimensionDetour),
                       reinterpret_cast<void **>(&gChangeDimensionOriginal)) == 0) {
    gChangeDimensionTarget = reinterpret_cast<void *>(dimension);
    status += " dimension=ok";
  } else if (dimension) {
    status += " dimension=hook failed";
  }
  log(status);
}

} // namespace

void setLogCallback(void (*callback)(const std::string &)) { gLog = callback; }

void init() {
  if (gRunning.exchange(true)) return;
  gFirstLogged = false;
  gInstaller = std::thread(installerThread);
}

void shutdown() {
  if (!gRunning.exchange(false)) return;
  if (gInstaller.joinable()) gInstaller.join();
  if (gTickTarget) {
    pl::memory::unhook(gTickTarget, reinterpret_cast<void *>(&tickDetour));
    gTickTarget = nullptr;
  }
  if (gChangeDimensionTarget) {
    pl::memory::unhook(gChangeDimensionTarget, reinterpret_cast<void *>(&changeDimensionDetour));
    gChangeDimensionTarget = nullptr;
  }
  std::lock_guard lock(gMutex);
  gStateMs = 0;
  gWorldKey.clear();
}

void updateLocalPlayer(float x, float y, float z, uint8_t dimension) {
  std::lock_guard lock(gMutex);
  gState = PlayerState{x, y, z, dimension};
  gStateMs = nowMs();
}

void setWorldKey(const std::string &key) {
  std::lock_guard lock(gMutex);
  gWorldKey = key;
}

bool getLocalPlayer(PlayerState &out) {
  std::lock_guard lock(gMutex);
  if (gTestMode) {
    out = PlayerState{gTestX, 64.0f, gTestZ, 0};
    return true;
  }
  if (gStateMs == 0 || nowMs() - gStateMs > 1500) return false; // stale: not in a world / hook off
  out = gState;
  return true;
}

std::string getWorldKey() {
  std::lock_guard lock(gMutex);
  return gWorldKey;
}

void setTestMode(bool enabled) {
  std::lock_guard lock(gMutex);
  gTestMode = enabled;
}

void setTestX(float x) {
  std::lock_guard lock(gMutex);
  gTestX = x;
}

void setTestZ(float z) {
  std::lock_guard lock(gMutex);
  gTestZ = z;
}

} // namespace gamebridge
