// GameBridge: the ONLY place that touches Minecraft's internals.
// Everything else in the mod (network, audio, proximity) is version independent.
#pragma once

#include <cstdint>
#include <string>

namespace gamebridge {

struct PlayerState {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
  uint8_t dimension = 0; // 0 = Overworld, 1 = Nether, 2 = End
};

// Called when the mod is enabled / disabled. init() starts a background thread that waits for the game
// library and installs the hooks; shutdown() removes them.
void init();
void shutdown();

// Status messages (hook installed / not found, first position...). The voice engine forwards them
// to the server log. Call before init().
void setLogCallback(void (*callback)(const std::string &));

// Your hooks call these (e.g. from a per-tick hook of the local player).
void updateLocalPlayer(float x, float y, float z, uint8_t dimension);
// A string that is the same for everyone in the same world / server (e.g. the server address or
// the level id). Empty = unknown. Call it with "" when the player leaves the world.
void setWorldKey(const std::string &key);

// Used by the voice engine.
bool getLocalPlayer(PlayerState &out); // false = no fresh position (not in a world / no hook)
std::string getWorldKey();

// Manual test mode (Mod Menu): lets you test proximity without any game hook.
void setTestMode(bool enabled);
void setTestX(float x);
void setTestZ(float z);

} // namespace gamebridge
