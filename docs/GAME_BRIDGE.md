# GameBridge: how the player position is read

Only `src/GameBridge.cpp` talks to Minecraft. Audio, network and proximity do not depend on the game version.

## What it does (Minecraft Bedrock 1.26.7X.X and 1.26.6X.X, arm64)
1. A background thread waits until `libminecraftpe.so` is loaded.
2. It finds two functions by byte signature and hooks them:
   * `NormalTick` (runs every tick for the local player): after the original function runs, the mod reads the
     player's position (x, y, z) from the player's state-vector component (`player + 0x230` on 1.26.7X,
     `player + 0x228` on 1.26.6X).
   * `LocalPlayerChangeDimension`: the new dimension id is read from the packet (`packet + 0x30`).
   The Minecraft version is detected by which `LocalPlayerChangeDimension` signature is found, and the matching
   offset is used (the server log shows `game hooks: version=1.26.7X tick=ok dimension=ok`).
3. Each tick calls `gamebridge::updateLocalPlayer(x, y, z, dimension)`.
4. If a signature is not found (unsupported Minecraft version), nothing is hooked and the mod keeps working
   without positions: everyone in the same Room hears each other at full volume. The server log shows
   `game hooks: tick=NOT FOUND ...`.

The signatures and offsets come from BedrockTools (MIT), see `THIRD_PARTY_NOTICES.md`.

## Updating for a new Minecraft version (no code change)
1. When BedrockTools is updated for the new version, open its `src/sdk/memory/Signatures.cpp` and copy the new
   `NormalTick` and `LocalPlayerChangeDimension` patterns (the text in quotes). If its offsets changed, also note
   `Actor::mStateVectorComponent` (`include/bedrocktools/sdk/offsets/World.hpp`) and `Packet::Size`
   (`offsets/Network.hpp`).
2. GitHub -> Actions -> Build levipack -> Run workflow, and paste the values into the optional boxes
   (`sig_tick`, `sig_dimension`, `off_state_vector`, `off_packet_size`). Empty box = built-in value.
3. Import the new `.levipack`. The server console must show `game hooks: tick=ok dimension=ok` and
   `first player position: ...`.
If a signature is not found the mod still works without positions (everyone in the Room at full volume).

## Test without the game hook
In the Mod Menu -> Voice Chat: set **TEST: fake position = 1** on both phones, use the same Room and PIN and change
**TEST: my X position** on one phone. The server fades the voice with the distance.

## Rooms
* Room **0** = off. Room **1-99** + PIN = your group. Inside a group only players that are close
  (same dimension, within the server range, default 48 blocks) hear each other.
* Automatic grouping by world/server is not implemented: Minecraft's server address is not available through
  the signatures we have. `gamebridge::setWorldKey()` exists for a future hook.
