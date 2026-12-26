# IP microphone reliability development branch

Hardware-tested baseline: `72b047ca9fe3e3e600d98f200306c59f77cddbd7`
(`feature/m5stickc-plus-pdm`). The user confirmed simultaneous HTTP and RTSP/TCP, plus
browser playback, approximately under 600 ms by ear,
no audible distortion, and working LCD. Keep that branch available for
USB recovery. The reliability branch is experimental and has **not**
been tested on the physical StickC Plus.

## Update with USB first

```powershell
git fetch origin
git switch -c feature/ip-mic-reliability --track origin/feature/ip-mic-reliability
python -m platformio run -e m5stickc_plus -t upload
```

If the local branch already exists use `git switch feature/ip-mic-reliability`
then `git pull --ff-only`. Do not erase flash: Wi-Fi configuration survives
normal USB uploads.

## What changed

- Single contiguous socket writes for each RTP and WebSocket frame,
  with a maximum of 512 PCM frames per send; bounded RTSP control replies.
  This reduces packet overhead but does not guarantee elimination of
  skipped samples. Clients still have independent cursors and a bounded
  audio history. Session byte/skip counters are now 64 bit; legacy
  aggregate counters are still 32 bit.
- Latency setting saved to NVS (`mic_stream`), defaults to 170 ms.
- The existing Wi-Fi manager already retries saved credentials. mDNS
  restarts on a detected disconnect or changed IP. Wi-Fi-loss count is
  available from `/api/device`. A stale/no-capture watchdog tries to
  restart audio after 10 seconds without samples, rate-limited to once
  per minute. Quiet PCM is not a failure. The server disconnects a
  blocked/idle client; external players must reconnect themselves.
- Capture samples/s, age of latest capture, RMS, battery voltage and
  charging/USB state in the web monitor. The raw sample count wraps at
  2^32; browser computes short-interval deltas. Battery voltage is not
  a calibrated state-of-charge percentage.
- Hostname and Basic authentication username/password saved together
  in `mic_device` and applied after reboot. Use lowercase letters,
  digits and hyphens in the hostname; username letters/digits/._-;
  password 12–64 printable non-space ASCII characters. Leave blank
  to retain the current password. Auth is off by default. Compile-time
  auth defaults remain supported, but saved settings override them.
  Passwords are stored in non-encrypted NVS on this device. Restrict
  access to your trusted LAN/VPN. HTTP, RTSP and WebSocket are plaintext.
  If forgotten, USB flash erase and reinstall is the recovery route
  and will also erase saved Wi-Fi/settings; avoid unless necessary.
- Select brightness level/timeout (0, 30, 60 or 300 seconds).
  LCD brightness uses the AXP192 backlight supply, not calibrated PWM;
  the panel and backlight behavior require hardware verification.
  GPIO37/39 buttons wake the LCD. Battery readout is specific to AXP192;
  Wemos has no battery or LCD configuration.
- OTA is intentionally unavailable until password authentication is
  enabled and the device is connected to STA. It is an experimental
  local USB-powered test feature; it requires authenticated HTTP and
  CSRF headers, drains listeners, validates expected byte count and
  uses the ESP32 Update library's inactive application partition.
  It does not cryptographically authenticate the image, identify the
  board variant, or guarantee rollback. Never upload an arbitrary
  binary: only the PlatformIO `m5stickc_plus/firmware.bin` from your
  own trusted checkout. Keep USB connected and a recovery build ready.

## Testing

1. Confirm baseline HTTP WAV, TCP RTSP and browser playback with
   Balanced (170 ms), then 80 and 500 ms. Listen simultaneously.
2. Check `/api/clients` and `/api/device`; compare skips over the same
   duration before/after, capture rate near 24000 samples/s and no
   increase in I2S errors. Test 24-hour soak with periodic snapshots.
3. Disconnect the AP for 30 seconds; verify device reconnects, hostname
   resolves again and new streams work. Test an abandoned TCP reader.
4. Save latency and hostname, reboot, verify both persist. Verify
   management/API, HTTP/RTSP and WebSocket reject unauthenticated access
   after setting password. Test correct credentials on each transport.
5. Check battery voltage against a meter, charging/USB status, LCD
   brightness/timeout and wake buttons. Confirm microphone remains live
   when panel is off.
6. Only after password validation, upload the same trusted firmware via
   OTA with USB attached. Verify invalid/truncated uploads fail and
   normal streams resume. Reboot and test all transports. If OTA fails,
   use the USB flashing command above.
7. Test restart button and watch the heap/stack after repeated sessions.

AGC, actual waveform reporting, MQTT/Home Assistant discovery and
cryptographically signed OTA are deliberately deferred. This update
does not create recordings or send microphone data to cloud services.

## Diagnostics examples

```powershell
Invoke-RestMethod http://192.168.10.65/api/device | Format-List
Invoke-RestMethod http://192.168.10.65/api/clients | ConvertTo-Json -Depth 5
Invoke-RestMethod http://192.168.10.65/api/perf_status | Format-List
```

When auth is enabled, use your client application's Basic authentication
option or a PowerShell authenticated request. Do not share passwords or
WebSocket tokens in diagnostic screenshots.
