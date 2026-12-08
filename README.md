# Proximity Voice Chat (LeviLauncher Android)

Mic -> Opus -> UDP relay server -> Opus -> speaker. The mod reads your position from the game
(Minecraft 1.26.6X.X, see `docs/GAME_BRIDGE.md`) and the server fades each voice with the distance
between players (full volume up to 4 blocks, silent at 48 blocks, never across dimensions).
If the game hook does not work (unsupported version), everyone in the same Room hears each other.

## Setup
1. Put this folder in the LeviLauncher repo as `examples/voice-chat-mod/` (or build it with the GitHub Action).
2. Server (a PC/VPS/Termux phone with a public UDP address):  `python3 server/server.py 24454 48`
   (port, range in blocks).
3. Build with your server address (Actions -> Run workflow) and import `voice-chat-mod.levipack`.
4. Give LeviLauncher the Microphone permission.
5. In the Mod Menu -> Voice Chat: choose a Room (1-99) and a PIN (keyboard). Everybody in your group uses the same.

Mod Menu: volume, Room, Room PIN, Mic / Deaf buttons, per-player volume (0 = mute), TEST position settings.

## License

Released under the [MIT License](LICENSE). Copyright (c) 2026 bamdaniyanaresh-png.

Third-party: [Opus](https://opus-codec.org/) (BSD-3-Clause, linked into the built `.so`), structure based on the
examples of [LeviLauncher-Android](https://github.com/LiteLDev/LeviLauncher-Android) (Apache-2.0), and
[preloader-android](https://github.com/LiteLDev/preloader-android) (see its own license).
