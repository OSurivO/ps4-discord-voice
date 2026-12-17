# PS4 Discord Voice

Bidirectional Discord voice chat in game on a homebrew PS4, using USB headphones. Hardware-tested on firmware 11.50: hear, speak, mute and deafen work in game; background-noise filtering and low delay were confirmed by ear.

No Soundboard, Music, watching other people's shares, overlay, or Go Live capture is included.

## Components

- `discord-ps4-client-voice.elf` — resident daemon: QR login, Discord gateway/voice, DAVE, Opus, phone control page on port 8099.
- `discord-ps4-audio.prx` — GoldHEN plugin loaded in the game process; bridges USB headset output and microphone to the daemon over local UDP.

## Install

1. Copy `discord-ps4-audio.prx` to `/data/GoldHEN/plugins/` on the PS4.
2. Put `plugins.ini` in `/data/GoldHEN/` (it contains a `[default]` section pointing to the plugin), and enable **Enable Plugins Loader** in GoldHEN settings.
3. Start GoldHEN, send `elfldr.bin` to GoldHEN BinLoader (port 9090), then send `discord-ps4-client-voice.elf` to elfldr (port 9021).
4. Open `http://<PS4-IP>:8099/` on phone/PC, log in with the Discord QR code.
5. Open a game, join a voice channel from the page, talk. Mute/Deafen buttons are on the page.

## Build notes

Sources are in `client/` and `plugin/`. The daemon reuses MIT-licensed modules from geodox/ps5-discord-ng (see `LICENSE` and `docs/CREDITS.md`); those upstream sources and the static dependency prefix (BoringSSL, Opus, libdave, mlspp) are not vendored here, so a from-scratch build needs them plus the PS4 payload SDK and OpenOrbis/GoldHEN SDK for the plugin.

## Findings

Sanitized hardware findings from testing are in `docs/FINDINGS.md`. No logs, tokens, addresses or account data are published.
