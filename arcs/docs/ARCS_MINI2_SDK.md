# Arcs Mini 2 native firmware SDK

Review proposal for the stationary single-screen ListenAI ARCS Mini / Mini 2 voice companion. This is a new contribution based directly on official `main` (90d1fbd), adapted from the community integration at `LeyiGitHub/impo-arcs-mini-firmware@0d0cc57`; no old PR commits or community Git history are imported. It consolidates and updates the earlier #10 proposal. **Experimental: stability acceptance remains open.**

## Screen previews

![Robin state pages](images/mini2-robin.png)

These are actual host-rendered framebuffers from this source, not device photographs. Top row: idle, listening, thinking, speaking. Bottom: happy, text card, timer, offline. Display acknowledgments do not prove physical panel output. The owner separately confirmed Robin was visible and the reference device's short spoken test was clear and complete.

## What it provides

- A separate `arcs_mini2` board: single 240×240 ST7789P3, PB04 function button, PA01 amplifier, left-channel microphone, original power-latch behavior. Existing robot-dog target remains separate.
- Public C/C++ interfaces in `components/impo_arcs_mini/include`: product identity, configurable preserved wake resources, voice turns, application command/event extension, playback receipts and Robin rendering. Complete button and voice companion examples live in `examples/mini2`.
- Official Robin pixel renderer reused directly from `esp32/avatar`, with optional dynamic 8 KiB grids to prefer PSRAM. Chinese status, product title, short text cards, expressions, local timers, HTTPS JPEG/PNG display and on-demand JPEG camera capture remain available. Camera requires matching hardware; it is not physically accepted on every Mini 2 unit.
- BLE pairing, Wi-Fi, credential refresh, authenticated TLS, Noise Link and mainland routing use official sources. ARCS compiles the shared ESP32 Link source rather than implementing another cloud protocol. Current upstream ESP32/AAC behavior stays upstream-owned; ARCS retains its PCM/WAV voice path.
- ListenAI 0.1.6 and 0.1.8 profiles are explicit and must match the retained AP. The 0.1.8 profile includes IPC, PSRAM-header and boot-watchdog compatibility. A default no-wake product needs no proprietary model; optional wake descriptors validate actual ROMFS bounds, hashes and one-microphone metadata. Editing keyword text does not train a model.
- Complete-note upload and full-text TTS remain conservative defaults. Overlapping upload, adaptive buffering and incremental replies are experimental opt-ins, not measured performance guarantees. Playback completion carries boot/playback IDs; idle alone is not completion. Timer/button/playback notifications are opt-in to avoid acknowledgement loops.

## Build with a licensed ListenAI SDK

Provide your own SDK and toolchain; vendor firmware, acoustic models, credentials and Wi-Fi data are not distributed.

```sh
cd arcs
export ARCS_BASE=/path/to/listenai-sdk-0.1.8
./build.sh -S app -B build-mini2-018 -t mkhdr \
  -DBOARD=arcs_mini2 -DIMPO_LISTENAI_VERSION=0.1.8

# A different build directory for the retained 0.1.6 AP and a custom app:
export ARCS_BASE=/path/to/listenai-sdk-0.1.6
./build.sh -S app -B build-mini2-button-016 -t mkhdr \
  -DBOARD=arcs_mini2 -DIMPO_LISTENAI_VERSION=0.1.6 \
  -DIMPO_PRODUCT_FILE="$PWD/examples/mini2/button_companion/product.json" \
  -DIMPO_APP_DIR="$PWD/examples/mini2/button_companion"
```

CMake validates the product and SDK version and generates product inputs in the build directory. Use a local product JSON to set `product_id` to your own registered product; public defaults contain no account binding. Extend `impo_arcs_mini_application()` with static official-format command/event tables and bounded callbacks. Hardware wiring stays in the board; protocol and startup stay in the SDK. Robin's public renderer is single-display-task only, returns allocation/bounds failure without writing, and does not claim audio-synchronized lip movement or add a touch sensor.

Before flashing, run `python3 tools/check_image.py build-mini2-018 --no-wake --arcs-sdk-version 0.1.8`. Identify the actual recovery chip, retained AP and wake resources. Back up the full flash twice. Update **only CP 0x600000..0xA00000**, independently read it back, and compare every non-CP byte before reboot. Do not use the robot-dog movement self-test on this board. Never replace AP/boot/resources/KV merely to bypass a compatibility check.

## Validation boundaries

`ARCS_BASE=/path/to/sdk sh arcs/tests/mini2/run.sh` exercises real screen, allocation-failure, RGB565/bounds, audio/playback, upload/cancel, receipt, card/timer, routing/TLS and camera paths against deterministic host stubs. Without `ARCS_BASE`, the hardware-independent subset still runs in CI; licensed SDK-dependent checks are explicitly excluded. The existing ARCS host suite remains `arcs/tests/host/run.sh`.

Reference hardware results apply to the community image before this latest-main native layout, not to a flash of this exact PR branch. The 2026-12-01 Mini 2 image (SDK 0.2.3 / ListenAI 0.1.8, SHA-256 `67c5c368b3a6675ea7dc3a4d40249a8232a4bfdf6c061067d82716947a768e45`) passed two equal full backups, a single CP write, independent exact CP readback and equality of all non-CP bytes. Existing pairing, product binding and the original wake resources were retained. The owner confirmed visible Robin and a clear, complete short TTS sentence. Display commands and one playback receipt completed in the same boot; this is not microphone/ASR conversation acceptance.

**At least two resets were observed during ADB verification**, evidenced by three different boot IDs. `reset_record valid=0` supplied no cause, and the attempted UART capture received no data. The cause is unresolved; earlier heap-corruption investigations are not closed or attributed to Robin by this PR. There is no long-term stability, fleet, battery, or production-readiness claim. Raw logs, backups, unique device IDs, product bindings and firmware binaries are excluded.

## Licensing

Integration code retains MIT notices; upstream code retains its original license. Robin is Apache-2.0. Noto Sans SC bitmap glyphs retain SIL OFL-1.1 and attribution in the component's NOTICE/LICENSE-OFL. stb_image retains its MIT notice. No proprietary ListenAI SDK, model, AP, boot or device image is included.
