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
// Game hooks for Minecraft Bedrock 1.26.6X.X (arm64).
//
// The byte signatures and the memory offsets below are taken from BedrockTools
// (https://github.com/QYCottage/BedrockTools, MIT License, Copyright (c) 2026 RadiantByte).
// See THIRD_PARTY_NOTICES.md. When Minecraft updates, copy the new "NormalTick" and
// "LocalPlayerChangeDimension" signatures (and offsets, if they changed) from BedrockTools'
// src/sdk/memory/Signatures.cpp and include/bedrocktools/sdk/offsets/*.hpp into this file.
// ---------------------------------------------------------------------------------------------

namespace gamebridge {
namespace {

// Signature of the local player's per-tick function (BedrockTools: SignatureId::NormalTick).
constexpr const char *kSigNormalTick =
    "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D1 54 D0 3B D5 F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? 39";
// Signature of LocalPlayer::handle(ChangeDimensionPacket) (BedrockTools: LocalPlayerChangeDimension).
constexpr const char *kSigChangeDimension =
    "? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 5A D0 3B D5 F6 03 01 AA F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? ? ? ? ? B9";

// Offsets (BedrockTools offsets/World.hpp and offsets/Network.hpp).
constexpr size_t kActorStateVectorComponent = 0x228; // Actor -> pointer to a component starting with Vec3 position
constexpr size_t kPacketSize = 0x30;                 // ChangeDimensionPacket payload starts here (int dimensionId)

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
  void *component = *reinterpret_cast<void **>(base + kActorStateVectorComponent);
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
  const uintptr_t dimension = pl::memory::resolveSignature(kSigChangeDimension, "libminecraftpe.so");
  if (!gRunning) return;

  std::string status = "game hooks:";
  if (tick &&
      pl::memory::hook(reinterpret_cast<void *>(tick), reinterpret_cast<void *>(&tickDetour),
                       reinterpret_cast<void **>(&gTickOriginal)) == 0) {
    gTickTarget = reinterpret_cast<void *>(tick);
    status += " tick=ok";
  } else {
    status += " tick=NOT FOUND (unsupported Minecraft version?)";
  }
  if (dimension &&
      pl::memory::hook(reinterpret_cast<void *>(dimension), reinterpret_cast<void *>(&changeDimensionDetour),
                       reinterpret_cast<void **>(&gChangeDimensionOriginal)) == 0) {
    gChangeDimensionTarget = reinterpret_cast<void *>(dimension);
    status += " dimension=ok";
  } else {
    status += " dimension=not found";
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
