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

The new live monitor at `http://DEVICE_IP/` uses WebSocket PCM and a
bounded browser audio buffer. Up to three HTTP/WS sessions plus one RTSP
session can run concurrently; each has its own cursor. Use the connected
client list to disconnect individual listeners or all listeners. Other
clients no longer consume each other’s samples. The HTTP single-client
behavior in the first port has been replaced.

```sh
ffplay http://DEVICE_IP:81/stream.wav
ffplay -rtsp_transport tcp rtsp://DEVICE_IP:8554/audio/
```

In VLC, use Media > Open Network Stream with one of those addresses
and select RTSP over TCP if necessary. You can leave the browser
listener running and test either URL in VLC.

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
| DMA | 4 buffers, 256 samples; 256-sample producer chunks |
| Scheduling | Day/night scheduling and deep sleep disabled |
| Brownout detector | Left enabled |
| LCD | ST7789 status display: IP, RSSI, mic level, active/idle |

Gain is digital, not an analog preamplifier: raising it also raises
microphone noise. Existing NVS runtime settings may override default
gain and profile. Use the Audio page and Restart Audio to select 24 kHz
and convert shift 16. Verify clean audio before increasing gain.

The firmware initializes microphone and display rails; it does not change
AXP192 battery charging or CPU supply settings. Power
continuously from a suitable USB supply instead of relying on the
small internal battery. The original Wemos environment remains the
default if no -e option is passed.

## Latency and security

The browser monitor offers 80, 170 (default), or 500 ms maximum server
audio backlog. Changes apply immediately on the server and persist after
rebooting on the reliability branch. Start the browser listener again after applying a preset.
The browser maintains a separate bounded jitter buffer; actual acoustic
latency also depends on network and playback buffering. Slow listeners
skip old samples independently; skipped-sample counts are not I2S errors.
TCP may introduce additional buffering. The browser audio implementation
uses ScriptProcessor, so background/tab throttling or browser policy
may affect playback.

Optional Basic authentication is disabled by default. On the reliability branch, use Device configuration in the monitor, save a password and reboot. Alternatively,
add the following to your untracked `local_env.ini` and rebuild:

```ini
[env:m5stickc_plus]
build_flags =
  ${stick_audio.build_flags}
  '-D STREAM_AUTH_USER="admin"'
  '-D STREAM_AUTH_PASSWORD="replace-with-a-strong-password"'
```

The control API, HTTP/RTSP streams, and WebSocket token are protected
when enabled. Basic authentication and audio are not encrypted; use
a trusted LAN or VPN, never public port forwarding. Flashing normally
preserves saved Wi-Fi settings. The legacy dashboard remains available
at /dashboard for diagnostics.

## Hardware acceptance tests (reliability revision not yet performed)

- Read serial output: look for `[PMIC] AXP192 microphone rail enabled`,
  successful I2S init at 24 kHz/16-bit, ring buffer allocation, and IP.
- Check the dashboard; speak or clap near the microphone in a
  consented test space. Verify non-zero audio peak and clean playback.
- Verify HTTP WAV and RTSP/TCP separately, then simultaneously with the browser. Confirm client entries and disconnect controls. Check format with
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
g++ -std=c++11 -Wall -Wextra -Werror -Iinclude tools/test_audio_history.cpp -o /tmp/test_history
/tmp/test_history
```

Reference hardware: [M5Stack StickC-Plus](https://docs.m5stack.com/en/core/StickC-Plus),
[M5Stack microphone example](https://docs.m5stack.com/en/arduino/m5stickc_plus/mic),
[official AXP192 source](https://github.com/m5stack/M5StickC-Plus/blob/master/src/AXP192.cpp),
[Espressif I2S PDM conversion](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/peripherals/i2s.html).

## Build verification

The initial port successfully streamed HTTP audio from the user's real
M5StickC Plus. The new concurrent-streaming implementation, browser
latency, display and authentication require physical-device acceptance
testing. Static RAM figures exclude allocations at runtime.

See [reliability branch notes and hardware acceptance tests](reliability.md).
