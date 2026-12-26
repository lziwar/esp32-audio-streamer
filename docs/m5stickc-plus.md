# Original M5StickC Plus: Wi-Fi IP microphone

This target is for the original orange M5StickC Plus (ESP32-PICO-D4, 4 MB
flash, no PSRAM, AXP192), not the Plus2. No external microphone or wiring
is required. The built-in SPM1423 is a PDM microphone, not standard I2S.

## Build and flash

1. Install Python and PlatformIO Core (or PlatformIO IDE in VS Code).
2. Clone this fork and check out the feature branch (or the merged branch).
3. From the repository directory, copy `local_env.ini.example` to
   `local_env.ini` (Windows PowerShell: `Copy-Item local_env.ini.example local_env.ini`).
   The example contains settings for the original Wemos environment only.
   The new target has its own build flags in `platformio.ini`.
4. Connect the StickC Plus with a USB data cable and power it on.

```sh
python -m pip install platformio
python -m platformio run -e m5stickc_plus
python -m platformio run -e m5stickc_plus -t upload
python -m platformio device monitor -e m5stickc_plus -b 115200
```

If there are several USB devices, specify `--upload-port COM3` (replace
with the actual port) or the appropriate Linux /dev/ttyUSB* device.
Close the serial monitor before uploading. The flash replaces the
existing application; back it up first if needed.

The firmware starts the Wi-Fi setup AP on a clean flash. Join
`ESP32-Audio-Setup-XXXXXX` and open http://192.168.4.1/ to configure
your 2.4 GHz Wi-Fi. Read the issued IP address in the serial log or
your router's DHCP leases. Open `http://DEVICE_IP/` for the dashboard.

## Live audio

- HTTP WAV: `http://DEVICE_IP:81/stream.wav`
- Raw PCM: `http://DEVICE_IP:81/stream.pcm`
- RTSP/TCP: `rtsp://DEVICE_IP:8554/audio/`

Only one stream client can connect at a time, as in upstream.

```sh
ffplay http://DEVICE_IP:81/stream.wav
ffplay -rtsp_transport tcp rtsp://DEVICE_IP:8554/audio/
```

In VLC, use Media > Open Network Stream with one of those addresses
and select RTSP over TCP if necessary. Stop the prior client first.

## Target-specific behavior

| Parameter | Value |
|---|---|
| PDM clock / data | GPIO0 / GPIO34 |
| PMU bus | SDA GPIO21, SCL GPIO22, address 0x34 |
| PMU microphone supply | LDOIO0, 3.3 V, using the official Plus library settings |
| I2S peripheral | I2S0, PDM RX; hardware conversion to signed PCM16 |
| Audio profile | 24 kHz mono default, 48 kHz optional |
| PDM conversion | 64x clock, 1.536 MHz at 24 kHz or 3.072 MHz at 48 kHz |
| Digital gain | Convert shift 16: unity; 15: +6 dB; 14: +12 dB; 17: -6 dB |
| Ring buffer | 64 KiB, fallback 48/32/16/8 KiB |
| DMA | 4 buffers, 256 samples; 512-sample producer chunks |
| Scheduling | Deep sleep disabled for continuous operation |
| Brownout detector | Left enabled |
| LCD | No display UI added; use serial/web dashboard |

Gain is digital, not an analog preamplifier: raising it also raises
microphone noise. Existing NVS runtime settings may override default
gain and profile. Use the Audio page and Restart Audio to select 24 kHz
and convert shift 16. Verify clean audio before increasing gain.

The firmware does not change AXP192 battery charging, CPU supply or
display settings; only the microphone rail is initialized. Power
continuously from a suitable USB supply instead of relying on the
small internal battery. The original Wemos environment remains the
default if no -e option is passed.

## Hardware acceptance tests (not yet performed)

- Read serial output: look for `[PMIC] AXP192 microphone rail enabled`,
  successful I2S init at 24 kHz/16-bit, ring buffer allocation, and IP.
- Check the dashboard; speak or clap near the microphone in a
  consented test space. Verify non-zero audio peak and clean playback.
- Verify HTTP WAV and RTSP/TCP separately. Check format with
  `ffprobe -rtsp_transport tcp rtsp://DEVICE_IP:8554/audio/`
  (expected PCM16 mono, 24 kHz with the stability profile).
- Switch to 48 kHz and restart audio. Confirm rate, correct pitch and
  absence of dropouts; if unstable, return to 24 kHz.
- Repeat audio restarts and reconnects. Watch free heap, ring-buffer
  drops, I2S errors and clipping in the dashboard/serial log.
- Disconnect/reconnect Wi-Fi and power-cycle. Run for at least an hour,
  then a longer soak test. Confirm it continues through dusk.
- If silence: check PMU log, GPIO0 clock and GPIO34 data with a logic
  analyzer, and use the correct original Plus hardware.
- Keep the microphone on a trusted network, restrict access to
  authorized clients, and only monitor audio where people consent.
  Do not expose the HTTP/RTSP ports directly to the internet.

## Host regression test

```sh
g++ -std=c++11 -Wall -Wextra -Werror -Iinclude tools/test_pdm_conversion.cpp -o /tmp/test_pdm
/tmp/test_pdm
```

Reference hardware: [M5Stack StickC-Plus](https://docs.m5stack.com/en/core/StickC-Plus),
[M5Stack microphone example](https://docs.m5stack.com/en/arduino/m5stickc_plus/mic),
[official AXP192 source](https://github.com/m5stack/M5StickC-Plus/blob/master/src/AXP192.cpp),
[Espressif I2S PDM conversion](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/peripherals/i2s.html).

## Build verification

PlatformIO Core 6.2.0, Espressif32 6.12.0 / Arduino ESP32 2.0.17:

| Environment | Result | Static RAM | Application flash |
|---|---|---:|---:|
| m5stickc_plus | PASS | 58,768 / 327,680 bytes (17.9%) | 919,921 / 1,310,720 bytes (70.2%) |
| wemos_d1_mini32 | PASS | 62,608 / 327,680 bytes (19.1%) | 904,461 / 1,310,720 bytes (69.0%) |

The host PCM conversion test passed for every 16-bit value at unity gain,
plus positive/negative gain and clipping tests, with undefined-behavior
sanitizer enabled. Static RAM figures exclude runtime allocations
(Wi-Fi, stacks, DMA, ring buffer, etc.). No physical device was available:
microphone power, PDM capture quality, network playback and long-running
stability have not yet been verified on hardware.
