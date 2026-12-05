# Simple Voice Chat (LeviLauncher Android)

Mic -> Opus -> UDP relay server -> Opus -> speaker. **Proximity/3D audio nahi hai** (sab sabko sunte hain).

## Setup
1. Is folder ko LeviLauncher repo me rakho: `examples/voice-chat-mod/`
2. `app/src/main/cpp/preloader` me https://github.com/LiteLDev/preloader-android clone karo (zip me khali tha).
3. Server (PC/VPS par, UDP port open karo):  `python3 server/server.py 24454`
4. Build (NDK + cmake + ninja + zip, Linux/macOS/WSL):
   `export ANDROID_NDK_HOME=/path/to/ndk && ./build.sh <SERVER_IP> 24454`
5. `dist/voice-chat-mod.levipack` ko LeviLauncher me import karo.
6. Android Settings me LeviLauncher ko **Microphone permission** do.

Sab players ko same server IP wala build chahiye (IP .so me compile hota hai).
In-game Mod Menu me "Voice Chat": Volume slider aur "Mute" button.
