# tfl-eink-board

E-ink London transport departure board with self-updating firmware.

Shows the next Northern line trains at Archway (southbound with their Bank / Charing Cross branch), Overground trains at Upper Holloway and two nearby bus stops. Each train card shows TfL's line status in its header; disruptions are white-on-black and shortened to fit where needed. Runs from USB power and stays awake, refreshing every minute (10 minutes overnight). Only the parts of the screen that change are redrawn, so it doesn't flash. A full refresh every few hours clears ghosting.

## Hardware

TRMNL 7.5" (OG) DIY kit: Seeed XIAO ESP32-S3 Plus, 800x480 monochrome e-paper (UC8179). Powered over USB-C; the battery is only a backup. If the board is unplugged and the battery runs low, it shows "Please plug me in" and sleeps.

The buttons are labelled KEY1, KEY2 and KEY3 on the board (D1, D2 and D4 in the code and serial log). The fourth is reset.

| Button | Action |
|---|---|
| KEY1 | Refresh now and check for a software update |
| KEY2 | Switch between overview and bus page |
| KEY3 | Info screen for 2 minutes: Wi-Fi, last update, last error, battery, version |
| KEY3 held 5 s | Forget Wi-Fi and open the setup hotspot `Departure-Board-Setup` |

## Releases

Two channels, both served from `docs/` by GitHub Pages at `https://ccctttddd.github.io/tfl-eink-board/`:

- **beta** (`docs/beta/`): followed by the test board.
- **stable** (`docs/`): followed by every other board.

To release:

1. Make the change and increase `FW_VERSION` in `departure_board/departure_board.ino`.
2. Push to `main`. The `build` workflow compiles it with pinned versions and publishes it to beta.
3. The test board installs it within a day, or immediately when KEY1 is pressed. Let it run.
4. Run the `promote` workflow (Actions → promote → Run workflow, enter the version). It copies the exact beta files to stable.

Pushes that don't change `FW_VERSION` are built and checked but not published.

Boards check their channel's `version.json` on startup, at the daily 04:00 restart, and when KEY1 is pressed. A newer version is downloaded over verified HTTPS, checked against its MD5, installed into the spare app slot, and the board restarts. The new version is kept only after it has reached the update server again. If it crashes or can't connect first, the bootloader returns to the previous version, and the board skips the failed version until a newer one is published.

`OTA_BASE` in the sketch is built into every board. Changing the repo name, owner or Pages setup breaks updates for boards already deployed.

### Build pins

The workflow pins arduino-cli 1.6.0, ESP32 core 4.0.0, ArduinoJson 7.4.3, WiFiManager 2.0.17, and Seeed_GFX at commit `0dfdd71` (not a tagged release; its `library.properties` still says 2.0.3). Change them in `.github/workflows/build.yml` and test on the beta channel first.

Repository secrets used by the build: `HEALTHCHECK_URL`, and optionally `TFL_APP_KEY`. They end up inside the published firmware, so treat both as low-value.

## Setting up a board

Local builds use the same script as CI. Locally they need the versions above installed, and optionally `departure_board/secrets.h` (see `secrets.h.example`).

```sh
tools/build.sh
arduino-cli upload --fqbn esp32:esp32:XIAO_ESP32S3_Plus -p /dev/cu.usbmodem* --input-dir build/compile departure_board
```

If the port doesn't appear, hold B, tap R, release B (bootloader mode).

Per-board settings are typed into the serial monitor (115200 baud) and kept across updates:

| Command | Effect |
|---|---|
| `channel beta` / `channel stable` | Release channel this board follows (default stable) |
| `heartbeat <url>` / `heartbeat off` | Override the built-in healthchecks.io URL (the test board should use its own or `off`) |
| `status <line> <status>` | Preview a status label until the next status fetch, e.g. `status suffragette Part Suspended` (`northern` or `suffragette`) |
| `update` | Check for an update now |

## Monitoring

Each board pings its healthchecks.io URL hourly. The ping body carries the version, channel, failure count, last error, Wi-Fi signal, battery voltage, free heap and uptime. After 15 failed refreshes in a row it pings `/fail` instead. Suggested check settings: period 1 hour, grace 3 hours.

A watchdog restarts the board if it hangs for 3 minutes, and it restarts itself if Wi-Fi has been down for 10 minutes.

## Recovery

If an update can't fix the board (corrupted flash, or a release that broke updating itself), reinstall it from the web installer at `https://ccctttddd.github.io/tfl-eink-board/`. It works over USB in Chrome or Edge, and the page explains the steps for a non-technical person.

## Serial log

115200 baud. Tagged lines: `[wifi]`, `[ota]`, `[tfl]`, `[screen]`, `[button]`, `[heartbeat]`, `[battery]`.
