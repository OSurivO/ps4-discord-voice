# Hardware findings (sanitized)

Tested on PS4 firmware 11.508.011 (11.50), GoldHEN with Plugins Loader enabled, USB headphones, in a retail game title.

## Voice (working)

- QR login, gateway, voice join, DAVE E2EE and Opus decode/encode work from a resident payload daemon.
- Direct audio from the payload process is not audible and its microphone does not open; a GoldHEN plugin inside the game process is required as the audio bridge.
- Plugin contract that worked: fake-signed SELF `.prx`, exported `g_pluginName`/`plugin_load`/`plugin_unload`, `module_start` returning 0, notification from `plugin_load`, no file logging from the game process (diagnostics were sent to the daemon over local UDP instead).
- Audio libraries must be linked directly into the plugin; loading them by path from inside the game sandbox failed with ENOENT (0x80020002).
- AudioOut opened with user `0xff`; AudioIn opened with the logged-in user, type 1, 16 kHz. Separate mic/output threads are essential: a single thread starved the microphone and caused growing delay.
- Final result: hear/speak/mute/deafen confirmed in game, mic at full rate, no clipping after gain/soft-clip, noise gate removed background noise in silence.

## Capture libraries observed (read-only)

- Present: `libSceAvcap.sprx`, `libSceRemoteplay.sprx`, `libSceVideoRecording.sprx`. Absent: Avcap2/VshAvcap variants.
- Avcap exports observed include Init/Term/Start/Stop/Close/ReadVideo/ReadAudio; VideoRecording and Remoteplay exports were enumerated by name only.
- Capture initialization succeeded, but opening a 720p video capture from the payload process was refused in both Home and game (error 0x80a7000a), including with a free resource bitmap. No frames were obtained. Go Live is therefore not included.
- System processes observed by name/title only: SceRemotePlay, SceShellUI, SceShellCore, plus the running game title.

No kernel modification, process injection, offsets, raw logs, IP addresses, user IDs or credentials are included in this repository.
