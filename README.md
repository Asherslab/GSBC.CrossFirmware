# GSBC CrossFirmware

Two firmwares on one ESP32-S3 (SuperMini, 4MB flash), one in each OTA slot:

- **Sleep firmware** (`sleep/`): every power-up boots this. It lights the LEDs from WLED's own
  saved settings, asks GitHub what to do, and then deep-sleeps (about 10 µA) with the data line
  held low, so the LEDs keep their colour until the power goes off.
- **WLED 16.0.1** (`wled/`): the official `ESP32-S3_4M_qspi` build plus one small usermod,
  `xfw_return`, which makes it a one-boot visit (see below).

It's for lights whose job is "come on in one colour at power-up": WLED's colour and brightness
settings still apply, but the ESP32 isn't running WiFi all day.

## Switching between them: `mode.json`

On every power-up the sleep firmware reads `mode.json` from `main`:

```json
{ "mode": "sleep", "devices": { "aabbccddeeff": "wled" } }
```

`devices` (MAC address, lower case, no colons) overrides `mode` for one controller. `"wled"` boots
WLED **until the next reset**: power cycling, rebooting from WLED, or saving WLED settings that
reboot it all go back through the sleep firmware, which checks `mode.json` again. Anything else
(including no WiFi or GitHub unreachable) means sleep.

Changing `mode.json` doesn't affect a controller that is already running or asleep. Power-cycle it.

## What the sleep firmware takes from WLED

It reads WLED's files (`cfg.json`, `wsec.json`, `presets.json`) and never writes them:

- outputs: pin, length, start, skipped LEDs, reverse, colour order, LED type (RGB or RGBW,
  400/800 kHz)
- the **boot preset** (Settings → LED → "Apply preset at boot") and "Turn LEDs on after power up":
  each segment's first colour, segment brightness, grouping and spacing, the preset brightness
- gamma correction and the current limiter (same maths as WLED 16)
- WiFi network, password, static IP and transmit power

Effects aren't run: a segment with an effect shows its first colour. Without a usable boot preset
it shows warm white (`#FFA03C`) at brightness 128.

So to change the colour, switch to WLED, set it, save it to the boot preset, and switch back.

## Updates

Every push to `main` that changes the firmware builds both images in GitHub Actions and publishes
a release (`v<VERSION>.<n>`, with `sleep.bin` and `wled.bin`). The sleep firmware checks the latest
release on every power-up:

- a newer `wled.bin` is installed into WLED's slot;
- a newer `sleep.bin` is installed over WLED and booted, and it then reinstalls WLED into the slot
  it came from (there are only two slots). WLED is unavailable for that one boot.

NVS namespace `xfw` holds `wledv` (the release WLED was installed from) and `ret` (the slot WLED
hands back to).

**Don't update WLED from its own update page.** That writes over the sleep firmware, and plain
WLED stays put. To recover, upload `sleep.bin` from the latest release on WLED's update page
again. WLED's "Revert update" button does no harm: it just boots the sleep firmware early.

## First install on a controller running WLED

On WLED's update page (Settings → Security & Updates → Manual OTA update), tick **Ignore firmware
validation** and upload `sleep.bin` from the latest release. It boots, lights the LEDs, installs
`wled.bin` over the old WLED (a minute or so), then sleeps. Your WLED settings and presets stay as
they were: both firmwares use the same filesystem.

Over USB instead (WLED's partition table, `sleep/partitions.csv`):
`cd sleep && pio run -t upload`. A deep-sleeping S3 doesn't show up on USB. Hold BOOT while
plugging it in to get the bootloader.

## Building locally

PlatformIO 6.2 (Python 3.14 or older), Node 20+:

```sh
uv venv -p 3.14 .venv && uv pip install -p .venv platformio==6.2.0
PIO=.venv/bin/pio ./build-sleep.sh     # build/sleep.bin
PIO=.venv/bin/pio ./build-wled.sh      # build/wled.bin (clones WLED into .wled-src)
```

A local sleep build (no `FW_VERSION`) never replaces itself from GitHub, but still installs WLED.
The sleep firmware uses the standard Espressif platform (Arduino 2.0.17, IDF 4.4.7): Tasmota's
build, which WLED uses, leaves out `WiFiClientSecure` and `HTTPUpdate`.

## Hardware notes

- The LEDs are only sent data at power-up (twice: at boot and again just before sleeping). If
  the LED supply comes up more than a few seconds after the ESP32, they stay dark.
- Asleep, the board still draws whatever its power LED and regulator use.
