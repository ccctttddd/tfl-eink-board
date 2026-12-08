# tfl-eink-board

E-ink London transport departure board with self-updating firmware.

Shows the next Northern line trains at Archway, Overground trains at Upper Holloway and two nearby bus stops, refreshing every 2 minutes (15 minutes overnight). Deep-sleeps between refreshes.

## Hardware

TRMNL 7.5" (OG) DIY kit: Seeed XIAO ESP32-S3 Plus, 800x480 monochrome e-paper (UC8179), battery.

| Button | Action |
|---|---|
| D1 | Refresh now (also checks for a software update) |
| D2 | Switch between overview and bus page |
| D4 | Info screen: Wi-Fi, last update, last error, battery, version |
| D4 held 5 s | Forget Wi-Fi and open the setup hotspot `Departure-Board-Setup` |

## Building

- Arduino IDE 2 / arduino-cli, ESP32 core 4.0.0, board `XIAO_ESP32S3_Plus` (`esp32:esp32:XIAO_ESP32S3_Plus`), default partition scheme (two 2 MB app slots, needed for OTA).
- Libraries: Seeed_GFX 2.0.3, ArduinoJson 7.4.3, WiFiManager 2.0.17.
- Optional: copy `departure_board/secrets.h.example` to `departure_board/secrets.h` for a TfL app key and the heartbeat URL. Not committed, but compiled into the published firmware, so treat both as low-value.

USB upload:

```sh
arduino-cli compile --fqbn esp32:esp32:XIAO_ESP32S3_Plus departure_board
arduino-cli upload  --fqbn esp32:esp32:XIAO_ESP32S3_Plus -p /dev/cu.usbmodem* departure_board
```

The board is asleep most of the time and its USB port disappears. To upload, hold B, tap R, release B (bootloader mode), upload, then tap R.

## Releasing an update

1. Increase `FW_VERSION` in `departure_board/departure_board.ino`.
2. Run `tools/release.sh`. It builds into `docs/` (`firmware.bin`, `version.json`, `firmware-full.bin`, `manifest.json`).
3. Commit and push. GitHub Pages serves `docs/` at `https://ccctttddd.github.io/tfl-eink-board/`.

Boards read `version.json` on power-up, once a day, and when D1 is pressed. If it lists a higher version they download `firmware.bin` over verified HTTPS, check its MD5, install it into the spare app slot and restart.

A new version is kept only once it has reached the update server again. If it crashes, can't connect, or sleeps before confirming, the bootloader returns to the previous version. So a broken release can't strand a board, as long as the previous version still updates normally.

`OTA_BASE` in the sketch is built into every board. Changing the repo name, owner or Pages setup breaks updates for boards already deployed.

## Monitoring

With `HEALTHCHECK_URL` set, the board pings [healthchecks.io](https://healthchecks.io) at most hourly. The ping body carries the version, failure count, last error, Wi-Fi signal and battery voltage. After 15 failed refreshes in a row it pings `/fail` instead. Suggested check settings: period 1 hour, grace 3 hours.

## Recovery

If OTA can't help (corrupted flash, a release that broke updating itself), the board can be reinstalled from the web installer at `https://ccctttddd.github.io/tfl-eink-board/`. It uses Chrome or Edge over USB, and the page explains the steps for a non-technical person.

## Serial log

115200 baud. Each wake logs tagged lines (`[wake]`, `[wifi]`, `[ota]`, `[tfl]`, `[heartbeat]`, `[sleep]`). Set `DEBUG_SERIAL_WAIT` to `true` to catch the start of each wake from a computer.
