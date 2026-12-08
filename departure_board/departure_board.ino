// TfL departure board for the TRMNL 7.5" DIY kit (XIAO ESP32-S3 Plus, 800x480 mono e-paper).
// Designed for permanent USB power: stays awake and redraws only what changed.
// Build, release and recovery: see README.md.

#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_task_wdt.h>
#include <time.h>
#include <vector>
#include <algorithm>
#include "driver/rtc_io.h"
#include <SPI.h>
#include <TFT_eSPI.h>

#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef TFL_APP_KEY
#define TFL_APP_KEY ""
#endif
#ifndef HEALTHCHECK_URL
#define HEALTHCHECK_URL ""
#endif

// Partial refresh that sends the panel both the previous and the new image for the window.
// The library's updataPartial() resets the panel and sends only the new image, so the controller
// compares against stale memory and leaves ghosted pixels behind.
class Panel : public EPaper {
public:
  // x and w must be multiples of 8. oldFrame is what the panel currently shows.
  void partial(const uint8_t* oldFrame, int x, int y, int w, int h) {
#ifdef EPD_HORIZONTAL_MIRROR
#error "Panel::partial() doesn't handle mirrored panels"
#endif
    EPD_WAKEUP_PARTIAL();
    setWindow(x, y, x + w - 1, y + h - 1);
    pushWindow(0x10, oldFrame, x, y, w, h);          // DTM1: old image
    pushWindow(0x13, (const uint8_t*)getPointer(), x, y, w, h);   // DTM2: new image
    EPD_UPDATE_PARTIAL();
    EPD_SLEEP();
  }

private:
  // Same commands as the library's EPD_SET_WINDOW, which subtracts 1 from the low byte of each end
  // coordinate: that drops the window's bottom row (left uncleared) and wraps when the low byte is 0.
  void setWindow(int x1, int y1, int x2, int y2) {
    writecommand(0x50); writedata(0xA9); writedata(0x07);   // border and data interval, as the library
    writecommand(0x91);                                     // partial mode in
    writecommand(0x90);                                     // partial window, end coordinates inclusive
    writedata(x1 >> 8); writedata(x1 & 0xFF);
    writedata(x2 >> 8); writedata(x2 & 0xFF);
    writedata(y1 >> 8); writedata(y1 & 0xFF);
    writedata(y2 >> 8); writedata(y2 & 0xFF);
    writedata(0x01);                                        // scan inside and outside the window
  }

  void pushWindow(uint8_t cmd, const uint8_t* frame, int x, int y, int w, int h) {
    writecommand(cmd);
    for (int row = y; row < y + h; row++)
      for (int b = x / 8; b < (x + w) / 8; b++) writedata(frame[row * (800 / 8) + b]);
  }
};

Panel epaper;
Preferences prefs;

// ================= settings =================
const int   FW_VERSION = 13;                          // bump for every release; boards install any higher version
const char* OTA_BASE   = "https://ccctttddd.github.io/tfl-eink-board/";   // stable; beta lives under beta/
const char* SETUP_AP   = "Departure-Board-Setup";
const char* TZ_LONDON  = "GMT0BST,M3.5.0/1,M10.5.0";

const char* TUBE_STOP    = "940GZZLUACY";            // Archway (Northern)
const char* OVG_STOP     = "910GUPRHLWY";            // Upper Holloway (Suffragette)
const char* BUS_A_STOP   = "490006550P";
const char* BUS_A_LETTER = "P";
const char* BUS_A_NAME   = "Elthorne Road";
const char* BUS_A_TO     = "to Archway";
const char* BUS_B_STOP   = "490001302S";
const char* BUS_B_LETTER = "S";
const char* BUS_B_NAME   = "Upper Holloway";
const char* BUS_B_TO     = "to Nag's Head";

const uint32_t REFRESH_SEC        = 60;
const uint32_t REFRESH_NIGHT_SEC  = 600;
const uint32_t STATUS_REFRESH_SEC = 300;             // line status changes slowly
const uint32_t FULL_REFRESH_SEC   = 3 * 3600;        // partial updates in between; a full refresh clears ghosting
const uint32_t INFO_SHOW_SEC      = 120;
const uint32_t STALE_MAX_SEC      = 600;             // how long cached departures may stand in for a failed fetch
const uint32_t UPDATE_CHECK_SEC   = 24 * 3600;
const uint32_t HEARTBEAT_SEC      = 3600;
const int      HEARTBEAT_FAIL_AT  = 15;              // consecutive failed refreshes before the heartbeat reports failure
const uint32_t WIFI_LOST_RESTART_SEC = 600;
const uint32_t WATCHDOG_SEC       = 180;             // longer than the slowest blocking step (OTA download)
const int      RESTART_HOUR       = 4;               // daily restart: clears heap fragmentation, rechecks for updates
const float    LOW_BATTERY_V      = 3.45;            // only reachable when unplugged; see checkBattery()
const unsigned long HOLD_FORGET_MS = 5000;
const int NIGHT_FROM = 1, NIGHT_TO = 5;              // local hours using REFRESH_NIGHT_SEC
const int ROWS_OVERVIEW = 3;
const int ROWS_BUSPAGE  = 6;

const int BTN_REFRESH = D1;
const int BTN_VIEW    = D2;
const int BTN_INFO    = D4;
const int BATTERY_PIN = 1;
const int ADC_EN_PIN  = 6;

// ================= layout (pixels) =================
const int MARGIN = 18;                               // clearance for a picture-frame mount
const int GAP    = 12;
const int CARD_W = (800 - 2 * MARGIN - GAP) / 2;
const int COL_L  = MARGIN;
const int COL_R  = MARGIN + CARD_W + GAP;
const int TRAIN_Y = 16,  TRAIN_H = 222;
const int BUS_Y   = 248, BUS_H   = 192;
const int FOOTER_Y = 457;

// ================= data =================
struct Dep { String route; String dest; String platform; String dir; String towards; int secs; };

enum { L_ARCH_N, L_ARCH_S, L_OVG_GO, L_OVG_BK, L_BUS_A, L_BUS_B, NLISTS };
enum { S_ARCH, S_OVG, S_BUS_A, S_BUS_B, NSOURCES };
const char* SOURCE_NAME[NSOURCES] = { "Archway", "Upper Holloway", "Bus stop P", "Bus stop S" };
const char* SOURCE_STOP[NSOURCES] = { TUBE_STOP, OVG_STOP, BUS_A_STOP, BUS_B_STOP };

int sourceOf(int list) {
  if (list <= L_ARCH_S) return S_ARCH;
  if (list <= L_OVG_BK) return S_OVG;
  return list == L_BUS_A ? S_BUS_A : S_BUS_B;
}

// ================= state =================
enum Screen { SCR_OVERVIEW, SCR_BUSES, SCR_INFO };
int view = SCR_OVERVIEW;                             // SCR_OVERVIEW or SCR_BUSES; info is shown on top
int failCount = 0;
time_t lastOk = 0;
String lastErr = "none";

std::vector<Dep> lists[NLISTS];                      // last good data; secs relative to fetchedAt
time_t fetchedAt[NSOURCES] = { 0 };
String northern, suffragette;                      // TfL status description, e.g. "Good Service"
time_t statusAt = 0;

String channel = "stable";                           // per board, in NVS; "beta" for the test board
String heartbeatUrl = HEALTHCHECK_URL;               // per board override in NVS ("" disables)
time_t lastUpdateCheck = 0, lastHeartbeat = 0, lastFull = 0;
unsigned long nextRefreshMs = 0, infoUntilMs = 0, wifiLostSinceMs = 0;
int lowBatteryCount = 0;
bool forceFull = true;
uint8_t* shownFrame = nullptr;                       // copy of what the panel currently shows
const size_t FRAME_BYTES = 800 * 480 / 8;

volatile bool btnFlag[3] = { false, false, false };
const int BTN_PINS[3] = { BTN_REFRESH, BTN_VIEW, BTN_INFO };
// A press is a fall after 50 ms of quiet, so contact bounce on release doesn't count as another.
// It's remembered even if the button is let go while the board is busy.
volatile uint32_t btnEdgeMs[3] = { 0, 0, 0 };
void IRAM_ATTR buttonEdge(int i) {
  uint32_t ms = millis();
  if (!digitalRead(BTN_PINS[i]) && ms - btnEdgeMs[i] > 50) btnFlag[i] = true;
  btnEdgeMs[i] = ms;
}
void IRAM_ATTR onBtn0() { buttonEdge(0); }
void IRAM_ATTR onBtn1() { buttonEdge(1); }
void IRAM_ATTR onBtn2() { buttonEdge(2); }

// ================= helpers =================
String cleanName(String s) {
  if (s.length() == 0) return "Check front";
  int comma = s.indexOf(',');
  if (comma > 0) s = s.substring(0, comma);
  s.replace(" Underground Station", "");
  s.replace(" Rail Station", "");
  s.replace(" Station", "");
  s.replace("Battersea Power", "Battersea");
  return s;
}

// "Morden via Bank" / "Battersea via Charing X" for southbound Northern line trains.
String branchName(const Dep& d) {
  String t = d.towards;
  if (t.indexOf(" via ") < 0) return cleanName(d.dest);
  t.replace("via CX", "via Charing X");
  t.replace("Battersea Power Station", "Battersea");
  return t;
}

String fitText(String s, int maxW) {
  if (epaper.textWidth(s) <= maxW) return s;
  while (s.length() > 1 && epaper.textWidth(s + ".") > maxW) s.remove(s.length() - 1);
  s.trim();
  return s + ".";
}

String hhmm(time_t t) {
  struct tm lt;
  localtime_r(&t, &lt);
  char buf[6];
  strftime(buf, sizeof(buf), "%H:%M", &lt);
  return String(buf);
}

String dateText(time_t t) {
  struct tm lt;
  localtime_r(&t, &lt);
  char buf[20];
  strftime(buf, sizeof(buf), "%a %e %b", &lt);
  String s(buf);
  s.replace("  ", " ");
  return s;
}

int localHour(time_t t) { struct tm lt; localtime_r(&t, &lt); return lt.tm_hour; }

String clockIn(time_t now, int secs) {
  if (secs < 60) return "due";
  return hhmm(now + secs);
}

bool timeValid(time_t t) { return t > 1700000000; }

float readBattery() {
  pinMode(ADC_EN_PIN, OUTPUT);
  digitalWrite(ADC_EN_PIN, HIGH);
  delay(10);
  analogReadResolution(12);
  analogSetPinAttenuation(BATTERY_PIN, ADC_11db);
  long sum = 0;
  for (int i = 0; i < 30; i++) { sum += analogRead(BATTERY_PIN); delayMicroseconds(100); }
  digitalWrite(ADC_EN_PIN, LOW);
  return (sum / 30.0) / 4095.0 * 3.6 * 2.0 * 0.968;   // 1:2 divider, calibrated against a multimeter
}

void setError(const String& e) { lastErr = e; }

// ================= network =================
String withKey(String url) {
  if (strlen(TFL_APP_KEY)) url += String(url.indexOf('?') < 0 ? "?" : "&") + "app_key=" + TFL_APP_KEY;
  return url;
}

// Hands the response body to the JSON parser, waiting for data that hasn't arrived yet.
// (Reading the TLS stream directly gives up at once: data is often still on its way.)
struct HttpBody {
  NetworkClient& client;
  int left;                                          // bytes still expected, -1 if unknown
  uint8_t buf[512];
  int pos = 0, len = 0;
  HttpBody(NetworkClient& c, int size) : client(c), left(size) {}

  int read() {
    if (pos == len) {
      if (left == 0) return -1;
      unsigned long start = millis();
      while (!client.available()) {
        if (!client.connected() || millis() - start > 10000) return -1;
        delay(2);
      }
      int n = client.read(buf, left > 0 ? min(left, (int)sizeof(buf)) : (int)sizeof(buf));
      if (n <= 0) return -1;
      if (left > 0) left -= n;
      pos = 0;
      len = n;
    }
    return buf[pos++];
  }

  size_t readBytes(char* out, size_t n) {
    size_t i = 0;
    for (int c; i < n && (c = read()) >= 0; i++) out[i] = c;
    return i;
  }
};

// TfL data is public and read-only, so its certificate isn't checked.
bool fetchJson(const String& url, JsonDocument& doc, JsonDocument& filter, String& err) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.useHTTP10(true);                              // no chunked encoding, so the stream can be parsed directly
  http.setTimeout(15000);
  if (!http.begin(client, url)) { err = "can't open connection"; return false; }
  int code = http.GET();
  bool ok = false;
  if (code == 200) {
    HttpBody body(http.getStream(), http.getSize());
    DeserializationError e = deserializeJson(doc, body, DeserializationOption::Filter(filter));
    if (e) err = String("bad data from TfL (") + e.c_str() + ")";
    else ok = true;
  } else if (code == 429) {
    err = "TfL busy (HTTP 429) - consider a TfL key";
  } else if (code > 0) {
    err = "TfL error HTTP " + String(code);
  } else {
    err = "no connection to TfL (" + http.errorToString(code) + ")";
  }
  http.end();
  return ok;
}

// Arrivals for one stop, soonest first. Retries once: TfL occasionally cuts a response short.
bool fetchArrivals(const char* stop, std::vector<Dep>& deps, String& err) {
  JsonDocument filter;
  filter[0]["lineName"] = true;
  filter[0]["destinationName"] = true;
  filter[0]["platformName"] = true;
  filter[0]["direction"] = true;
  filter[0]["towards"] = true;
  filter[0]["timeToStation"] = true;
  String url = withKey(String("https://api.tfl.gov.uk/StopPoint/") + stop + "/Arrivals");
  JsonDocument doc;
  if (!fetchJson(url, doc, filter, err)) {
    esp_task_wdt_reset();
    doc.clear();
    if (!fetchJson(url, doc, filter, err)) return false;
  }
  for (JsonObject a : doc.as<JsonArray>()) {
    Dep d;
    d.platform = a["platformName"] | "";
    d.route    = a["lineName"] | "";
    d.dest     = a["destinationName"] | "";
    d.dir      = a["direction"] | "";
    d.towards  = a["towards"] | "";
    d.secs     = a["timeToStation"] | 0;
    deps.push_back(d);
  }
  std::sort(deps.begin(), deps.end(), [](const Dep& x, const Dep& y) { return x.secs < y.secs; });
  return true;
}

// TfL line status descriptions, most severe first. Problems are drawn white-on-black.
// Each has up to three wordings, longest first; the longest that fits the card header is used.
struct StatusLabel { const char* tfl; bool problem; const char* forms[3]; };
const StatusLabel STATUS_LABELS[] = {
  { "Closed",              true,  { "Closed" } },
  { "Suspended",           true,  { "Suspended" } },
  { "Part Suspended",      true,  { "Part suspended", "Part susp." } },
  { "Planned Closure",     true,  { "Planned closure", "Closure" } },
  { "Part Closure",        true,  { "Part closure", "Part closed" } },
  { "Part Closed",         true,  { "Part closed" } },
  { "Not Running",         true,  { "Not running", "No trains" } },
  { "Severe Delays",       true,  { "Severe delays", "Sev. delays" } },
  { "Reduced Service",     true,  { "Reduced service", "Reduced svc", "Reduced" } },
  { "Bus Service",         true,  { "Bus service", "Bus svc" } },
  { "Minor Delays",        true,  { "Minor delays", "Min. delays", "Delays" } },
  { "Diverted",            true,  { "Diverted" } },
  { "Change of frequency", true,  { "Change of frequency", "Freq. change", "Freq. chg." } },
  { "Special Service",     true,  { "Special service", "Special svc" } },
  { "Issues Reported",     true,  { "Issues reported", "Issues" } },
  { "Service Closed",      false, { "Closed tonight", "Closed" } },   // normal after the last train
  { "Information",         false, { "Information", "Info" } },
  { "No Issues",           false, { "No issues" } },
  { "Good Service",        false, { "Good service" } },
};
const int NSTATUS = sizeof(STATUS_LABELS) / sizeof(STATUS_LABELS[0]);
const int UNKNOWN_STATUS_RANK = 14;                  // descriptions not in the table rank as a minor problem

int statusIndex(const String& tfl) {
  for (int i = 0; i < NSTATUS; i++) if (tfl.equalsIgnoreCase(STATUS_LABELS[i].tfl)) return i;
  return -1;
}

int statusRank(const String& tfl) {
  int i = statusIndex(tfl);
  return i < 0 ? UNKNOWN_STATUS_RANK : i;
}

// A line can have several statuses at once (e.g. a planned closure and minor delays); keeps the worst.
bool fetchLineStatus() {
  JsonDocument filter;
  filter[0]["id"] = true;
  filter[0]["lineStatuses"][0]["statusSeverityDescription"] = true;
  JsonDocument doc;
  String err;
  if (!fetchJson(withKey("https://api.tfl.gov.uk/Line/northern,suffragette/Status"), doc, filter, err)) {
    Serial.println("[tfl] line status failed: " + err);
    return false;
  }
  for (JsonObject l : doc.as<JsonArray>()) {
    String id = l["id"] | "";
    String worst;
    for (JsonObject st : l["lineStatuses"].as<JsonArray>()) {
      String d = st["statusSeverityDescription"] | "";
      if (d.length() && (!worst.length() || statusRank(d) < statusRank(worst))) worst = d;
    }
    if (id == "northern") northern = worst;
    if (id == "suffragette") suffragette = worst;
  }
  return true;
}

// ================= drawing: components =================
void drawRoundel(int cx, int cy) {
  epaper.fillCircle(cx, cy, 15, TFT_BLACK);
  epaper.fillCircle(cx, cy, 9, TFT_WHITE);
  epaper.fillRect(cx - 22, cy - 6, 44, 12, TFT_WHITE);   // white edge separates bar from ring in mono
  epaper.fillRect(cx - 20, cy - 4, 40, 8, TFT_BLACK);
}

void drawStopLetter(int cx, int cy, const char* letter) {
  epaper.fillCircle(cx, cy, 16, TFT_BLACK);
  epaper.setTextColor(TFT_WHITE, TFT_BLACK);
  epaper.setTextDatum(MC_DATUM);
  epaper.setFreeFont(&FreeSansBold12pt7b);
  epaper.drawString(letter, cx, cy + 1);
}

void drawCard(int x, int y, int w, int h) {
  epaper.fillRoundRect(x, y, w, h, 12, TFT_BLACK);
  epaper.fillRoundRect(x + 2, y + 2, w - 4, h - 4, 10, TFT_WHITE);
}

// Fits the status between left and right, shortening the wording if needed.
void drawStatusTag(int left, int right, int cy, const String& tfl) {
  if (tfl.length() == 0) return;
  int i = statusIndex(tfl);
  bool problem = i < 0 || STATUS_LABELS[i].problem;
  int pad = problem ? 12 : 0;
  int room = right - left;
  epaper.setFreeFont(&FreeSans9pt7b);
  epaper.setTextDatum(MR_DATUM);
  String s = tfl;
  if (i >= 0) {
    for (const char* form : STATUS_LABELS[i].forms) {
      if (!form) break;
      s = form;
      if (epaper.textWidth(s) + pad <= room) break;
    }
  }
  s = fitText(s, room - pad);
  if (!problem) {
    epaper.setTextColor(TFT_BLACK, TFT_WHITE);
    epaper.drawString(s, right, cy);
  } else {
    int w = epaper.textWidth(s);
    epaper.fillRoundRect(right - w - pad, cy - 13, w + pad, 26, 13, TFT_BLACK);
    epaper.setTextColor(TFT_WHITE, TFT_BLACK);
    epaper.drawString(s, right - pad / 2, cy);
  }
}

// Returns the x where the title ends.
int drawCardTitle(int x, int y, int w, const char* title) {
  epaper.setTextColor(TFT_BLACK, TFT_WHITE);
  epaper.setTextDatum(ML_DATUM);
  epaper.setFreeFont(&FreeSansBold12pt7b);
  epaper.drawString(title, x + 62, y + 26);
  epaper.drawFastHLine(x + 12, y + 48, w - 24, TFT_BLACK);
  return x + 62 + epaper.textWidth(title);
}

// Label, then rows of large time with an optional caption underneath.
void drawTrainColumn(int x, int y, int w, int rows, const char* label, std::vector<Dep>& v,
                     bool haveData, String (*caption)(const Dep&), time_t now) {
  epaper.setTextColor(TFT_BLACK, TFT_WHITE);
  epaper.setTextDatum(TL_DATUM);
  epaper.setFreeFont(&FreeSansBold9pt7b);
  epaper.drawString(label, x, y);
  int ry = y + 22;
  if (!haveData || v.empty()) {
    epaper.setFreeFont(&FreeSans9pt7b);
    epaper.drawString(haveData ? "No trains listed" : "No data", x, ry + 6);
    return;
  }
  for (int i = 0; i < (int)v.size() && i < rows; i++) {
    epaper.setTextDatum(TL_DATUM);
    epaper.setFreeFont(&FreeSansBold18pt7b);
    epaper.drawString(clockIn(now, v[i].secs), x, ry);
    if (caption) {
      epaper.setFreeFont(&FreeSans9pt7b);
      epaper.drawString(fitText(caption(v[i]), w), x, ry + 28);
      ry += 44;
    } else {
      ry += 40;
    }
  }
}

String destCaption(const Dep& d) { return cleanName(d.dest); }
String branchCaption(const Dep& d) { return branchName(d); }

void drawTrainCard(int x, const char* title, const String& status,
                   const char* labelL, std::vector<Dep>& l, String (*capL)(const Dep&),
                   const char* labelR, std::vector<Dep>& r, String (*capR)(const Dep&),
                   bool haveData, time_t now) {
  int y = TRAIN_Y, w = CARD_W, h = TRAIN_H;
  drawCard(x, y, w, h);
  drawRoundel(x + 32, y + 26);
  int titleEnd = drawCardTitle(x, y, w, title);
  drawStatusTag(titleEnd + 8, x + w - 14, y + 26, status);
  int colW = (w - 24 - 12) / 2;
  drawTrainColumn(x + 14, y + 58, colW, ROWS_OVERVIEW, labelL, l, haveData, capL, now);
  drawTrainColumn(x + 14 + colW + 12, y + 58, colW, ROWS_OVERVIEW, labelR, r, haveData, capR, now);
  epaper.drawFastVLine(x + 12 + colW + 6, y + 60, h - 72, TFT_BLACK);
}

// Route badge, destination, time on the right.
void drawBusRow(int x, int w, int ry, int rowH, int badgeW, const GFXfont* badgeFont, Dep& d, time_t now) {
  int cy = ry + rowH / 2;
  epaper.fillRoundRect(x + 14, ry, badgeW, rowH, 6, TFT_BLACK);
  epaper.setTextColor(TFT_WHITE, TFT_BLACK);
  epaper.setTextDatum(MC_DATUM);
  epaper.setFreeFont(badgeFont);
  epaper.drawString(d.route, x + 14 + badgeW / 2, cy + 1);
  epaper.setTextColor(TFT_BLACK, TFT_WHITE);
  epaper.setTextDatum(MR_DATUM);
  epaper.setFreeFont(&FreeSansBold18pt7b);
  String t = clockIn(now, d.secs);
  int tw = epaper.textWidth(t);
  epaper.drawString(t, x + w - 14, cy);
  int destX = x + 14 + badgeW + 12;
  epaper.setTextDatum(ML_DATUM);
  epaper.setFreeFont(&FreeSans12pt7b);
  epaper.drawString(fitText(cleanName(d.dest), x + w - 14 - tw - 12 - destX), destX, cy);
}

void drawBusCard(int x, int y, int h, int rows, int rowH, int rowStep, int badgeW, const GFXfont* badgeFont,
                 const char* letter, const char* name, const char* to,
                 std::vector<Dep>& v, bool haveData, time_t now) {
  int w = CARD_W;
  drawCard(x, y, w, h);
  drawStopLetter(x + 32, y + 26, letter);
  drawCardTitle(x, y, w, name);
  epaper.setFreeFont(&FreeSans9pt7b);
  epaper.setTextDatum(MR_DATUM);
  epaper.drawString(to, x + w - 14, y + 26);
  int ry = y + 60;
  if (!haveData || v.empty()) {
    epaper.setTextColor(TFT_BLACK, TFT_WHITE);
    epaper.setTextDatum(TL_DATUM);
    epaper.drawString(haveData ? "No buses listed" : "No data", x + 14, ry + 6);
    return;
  }
  for (int i = 0; i < (int)v.size() && i < rows; i++, ry += rowStep)
    drawBusRow(x, w, ry, rowH, badgeW, badgeFont, v[i], now);
}

// Date and time of the shown data on the left; last problem and version on the right.
void drawFooterLine(time_t dataTime) {
  epaper.setTextColor(TFT_BLACK, TFT_WHITE);
  epaper.setFreeFont(&FreeSans9pt7b);
  epaper.setTextDatum(ML_DATUM);
  epaper.drawString(dateText(dataTime) + "   |   Updated " + hhmm(dataTime), MARGIN + 4, FOOTER_Y);
  epaper.setTextFont(1);
  epaper.setTextDatum(MR_DATUM);
  String ver = "v" + String(FW_VERSION) + (channel == "beta" ? " beta" : "");
  int verW = epaper.textWidth(ver);
  epaper.drawString(ver, 800 - MARGIN - 4, FOOTER_Y + 2);
  if (failCount > 0) {
    epaper.setFreeFont(&FreeSans9pt7b);
    epaper.drawString(fitText("! " + lastErr, 400), 800 - MARGIN - 4 - verW - 12, FOOTER_Y);
  }
}

// ================= drawing: screens =================
// Sends the frame buffer to the panel. Partial updates cover only the changed rectangle and
// don't flash; a full update is forced periodically and after a restart to clear ghosting.
void show() {
  uint8_t* frame = (uint8_t*)epaper.getPointer();
  time_t now = time(nullptr);
  bool full = forceFull || !shownFrame || (timeValid(now) && now - lastFull >= (time_t)FULL_REFRESH_SEC);
  if (full) {
    epaper.update();
    lastFull = now;
    forceFull = false;
    Serial.println("[screen] full refresh");
  } else {
    const int stride = 800 / 8;
    int top = -1, bottom = -1, left = stride, right = -1;
    for (int y = 0; y < 480; y++) {
      const uint8_t* a = frame + y * stride;
      const uint8_t* b = shownFrame + y * stride;
      if (!memcmp(a, b, stride)) continue;
      if (top < 0) top = y;
      bottom = y;
      for (int x = 0; x < stride; x++) if (a[x] != b[x]) { left = min(left, x); right = max(right, x); }
    }
    if (top < 0) return;
    epaper.partial(shownFrame, left * 8, top, (right - left + 1) * 8, bottom - top + 1);
    Serial.printf("[screen] partial refresh x=%d y=%d w=%d h=%d\n", left * 8, top, (right - left + 1) * 8, bottom - top + 1);
  }
  if (shownFrame) memcpy(shownFrame, frame, FRAME_BYTES);
}

void messageScreen(const String& line1, const String& line2) {
  epaper.fillScreen(TFT_WHITE);
  epaper.setTextColor(TFT_BLACK, TFT_WHITE);
  epaper.setTextDatum(MC_DATUM);
  epaper.setFreeFont(&FreeSansBold18pt7b);
  epaper.drawString(line1, 400, 200);
  epaper.setFreeFont(&FreeSans12pt7b);
  epaper.drawString(fitText(line2, 760), 400, 260);
  forceFull = true;
  show();
}

// Copies cached lists, ageing them to now and dropping departures that have left.
void currentLists(std::vector<Dep>* out, bool* have, time_t now) {
  for (int li = 0; li < NLISTS; li++) {
    int s = sourceOf(li);
    out[li].clear();
    have[s] = fetchedAt[s] && now - fetchedAt[s] <= (time_t)STALE_MAX_SEC;
    if (!have[s]) continue;
    int age = (int)(now - fetchedAt[s]);
    for (const Dep& d : lists[li]) {
      if (d.secs - age < 0) continue;
      Dep c = d;
      c.secs -= age;
      out[li].push_back(c);
    }
  }
}

void drawDepartures(time_t now) {
  std::vector<Dep> cur[NLISTS];
  bool have[NSOURCES];
  currentLists(cur, have, now);
  time_t dataTime = failCount > 0 && lastOk ? lastOk : now;
  epaper.fillScreen(TFT_WHITE);
  if (view == SCR_OVERVIEW) {
    drawTrainCard(COL_L, "Archway", northern,
                  "NORTHBOUND", cur[L_ARCH_N], destCaption,
                  "SOUTHBOUND", cur[L_ARCH_S], branchCaption, have[S_ARCH], now);
    drawTrainCard(COL_R, "Upper Holloway", suffragette,
                  "TO GOSPEL OAK", cur[L_OVG_GO], nullptr,
                  "TO BARKING", cur[L_OVG_BK], nullptr, have[S_OVG], now);
    drawBusCard(COL_L, BUS_Y, BUS_H, ROWS_OVERVIEW, 34, 43, 62, &FreeSansBold12pt7b,
                BUS_A_LETTER, BUS_A_NAME, BUS_A_TO, cur[L_BUS_A], have[S_BUS_A], now);
    drawBusCard(COL_R, BUS_Y, BUS_H, ROWS_OVERVIEW, 34, 43, 62, &FreeSansBold12pt7b,
                BUS_B_LETTER, BUS_B_NAME, BUS_B_TO, cur[L_BUS_B], have[S_BUS_B], now);
  } else {
    drawBusCard(COL_L, 16, 424, ROWS_BUSPAGE, 42, 58, 80, &FreeSansBold18pt7b,
                BUS_A_LETTER, BUS_A_NAME, BUS_A_TO, cur[L_BUS_A], have[S_BUS_A], now);
    drawBusCard(COL_R, 16, 424, ROWS_BUSPAGE, 42, 58, 80, &FreeSansBold18pt7b,
                BUS_B_LETTER, BUS_B_NAME, BUS_B_TO, cur[L_BUS_B], have[S_BUS_B], now);
  }
  drawFooterLine(dataTime);
  show();
}

void drawInfo(time_t now) {
  epaper.fillScreen(TFT_WHITE);
  drawCard(MARGIN, 16, 800 - 2 * MARGIN, 424);
  epaper.setTextColor(TFT_BLACK, TFT_WHITE);
  epaper.setTextDatum(ML_DATUM);
  epaper.setFreeFont(&FreeSansBold18pt7b);
  epaper.drawString("Board info", MARGIN + 20, 48);
  epaper.drawFastHLine(MARGIN + 14, 76, 800 - 2 * MARGIN - 28, TFT_BLACK);
  int rssi = WiFi.RSSI();
  String quality = rssi > -60 ? "strong" : rssi > -72 ? "OK" : "weak";
  float bat = readBattery();
  unsigned long upMin = millis() / 60000;
  String lines[] = {
    "Wi-Fi network:   " + WiFi.SSID(),
    "Wi-Fi signal:    " + quality + " (" + String(rssi) + " dBm)",
    "Last good update: " + (lastOk ? hhmm(lastOk) : String("never")),
    "Failed updates in a row: " + String(failCount),
    "Last problem:    " + lastErr,
    "Battery:         " + (bat > 4.3 ? String("not connected / USB") : String(bat, 2) + " V"),
    "Software v" + String(FW_VERSION) + " (" + channel + ")   |   up " + String(upMin / 60) + " h " + String(upMin % 60) + " min",
  };
  epaper.setTextDatum(TL_DATUM);
  epaper.setFreeFont(&FreeSans12pt7b);
  int y = 92;
  for (String& l : lines) { epaper.drawString(fitText(l, 720), MARGIN + 20, y); y += 48; }
  epaper.setFreeFont(&FreeSans9pt7b);
  epaper.setTextDatum(ML_DATUM);
  epaper.drawString("KEY1 refresh   |   KEY2 overview / buses   |   hold KEY3 5 s: forget Wi-Fi", MARGIN + 4, FOOTER_Y);
  show();
}

// ================= refresh =================
void refresh() {
  time_t now = time(nullptr);
  bool need[NSOURCES] = { view == SCR_OVERVIEW, view == SCR_OVERVIEW, true, true };
  int failed = 0;
  String firstErr;

  for (int s = 0; s < NSOURCES; s++) {
    if (!need[s]) continue;
    esp_task_wdt_reset();
    std::vector<Dep> all;
    String err;
    if (!fetchArrivals(SOURCE_STOP[s], all, err)) {
      failed++;
      if (firstErr.length() == 0) firstErr = String(SOURCE_NAME[s]) + ": " + err;
      Serial.printf("[tfl] %s failed: %s\n", SOURCE_NAME[s], err.c_str());
      continue;
    }
    for (int li = 0; li < NLISTS; li++) if (sourceOf(li) == s) lists[li].clear();
    if (s == S_ARCH) {
      for (Dep& d : all) {
        if (d.platform.indexOf("North") >= 0) lists[L_ARCH_N].push_back(d);
        else if (d.platform.indexOf("South") >= 0) lists[L_ARCH_S].push_back(d);
      }
    } else if (s == S_OVG) {
      // platformName is often "Platform Unknown" for the Overground, so split on direction
      for (Dep& d : all) {
        bool toGospelOak = d.dir == "inbound" || d.dest.indexOf("Gospel") >= 0;
        lists[toGospelOak ? L_OVG_GO : L_OVG_BK].push_back(d);
      }
    } else {
      lists[s == S_BUS_A ? L_BUS_A : L_BUS_B] = all;
    }
    fetchedAt[s] = now;
  }

  if (view == SCR_OVERVIEW && (!statusAt || now - statusAt >= (time_t)STATUS_REFRESH_SEC)) {
    esp_task_wdt_reset();
    if (fetchLineStatus()) statusAt = now;
  }

  if (failed) {
    failCount++;
    setError(firstErr);
  } else {
    failCount = 0;
    lastOk = now;
  }
  Serial.printf("[tfl] refresh %s, heap %u\n", failed ? "had failures" : "ok", ESP.getFreeHeap());
  drawDepartures(now);
}

// ================= over-the-air updates =================
// The channel's version.json ({"version":N,"bin":"firmware.bin","md5":"...","size":N}) and firmware
// are published by the GitHub workflows. Certificates are verified against the built-in CA bundle.

// Take over confirming a freshly installed image (see setup); the core would otherwise confirm it at boot.
extern "C" bool verifyRollbackLater() { return true; }

String otaBase() { return String(OTA_BASE) + (channel == "beta" ? "beta/" : ""); }

bool otaPendingVerify() {
  esp_ota_img_states_t state;
  return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
         state == ESP_OTA_IMG_PENDING_VERIFY;
}

void installUpdate(int version, const String& bin, const String& md5, int size) {
  Serial.printf("[ota] installing v%d\n", version);
  messageScreen("Updating", "Installing new software, this takes about a minute.");
  esp_task_wdt_reset();
  WiFiClientSecure client;
  client.useBuiltinCACertBundle();
  HTTPClient http;
  http.setTimeout(30000);
  if (!http.begin(client, otaBase() + bin)) return;
  int code = http.GET();
  int len = http.getSize();
  if (code != 200 || len <= 0 || (size > 0 && len != size)) {
    Serial.printf("[ota] download failed: HTTP %d, %d bytes\n", code, len);
    setError("update download failed (HTTP " + String(code) + ")");
    http.end();
    forceFull = true;
    return;
  }
  bool ok = Update.begin(len);
  if (ok && md5.length() == 32) Update.setMD5(md5.c_str());
  ok = ok && Update.writeStream(http.getStream()) == (size_t)len && Update.end();
  http.end();
  if (!ok) {
    Serial.printf("[ota] install failed: %s\n", Update.errorString());
    setError(String("update failed: ") + Update.errorString());
    Update.abort();
    forceFull = true;
    return;
  }
  prefs.putInt("tried", version);
  Serial.println("[ota] installed, restarting");
  delay(500);
  ESP.restart();
}

// Returns true if version.json was read. Installs and restarts if it lists a newer version.
bool checkForUpdate() {
  esp_task_wdt_reset();
  lastUpdateCheck = time(nullptr);                   // also on failure, so the loop doesn't retry immediately
  WiFiClientSecure client;
  client.useBuiltinCACertBundle();
  HTTPClient http;
  http.setTimeout(15000);
  if (!http.begin(client, otaBase() + "version.json")) return false;
  int code = http.GET();
  if (code != 200) {
    Serial.printf("[ota] version check failed: HTTP %d\n", code);
    http.end();
    return false;
  }
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, http.getString());
  http.end();
  if (e) return false;
  int latest = doc["version"] | 0;
  Serial.printf("[ota] %s channel: running v%d, published v%d\n", channel.c_str(), FW_VERSION, latest);
  // Still running something older than what was last installed means that version was rolled back.
  // Don't install it again, or the board would loop; wait for a newer one.
  if (latest > FW_VERSION && latest == prefs.getInt("tried", 0))
    Serial.printf("[ota] v%d failed here before, skipping it\n", latest);
  else if (latest > FW_VERSION)
    installUpdate(latest, doc["bin"] | "firmware.bin", doc["md5"] | "", doc["size"] | 0);
  return true;
}

// ================= heartbeat =================
// Pings healthchecks.io hourly. Missing pings (no power, lost Wi-Fi) trigger its alert;
// a long run of failed refreshes pings /fail instead. The body shows up in the healthchecks.io log.
void heartbeat(time_t now) {
  if (!heartbeatUrl.length() || WiFi.status() != WL_CONNECTED || !timeValid(now)) return;
  if (lastHeartbeat && now - lastHeartbeat < (time_t)HEARTBEAT_SEC) return;
  esp_task_wdt_reset();
  WiFiClientSecure client;
  client.useBuiltinCACertBundle();
  HTTPClient http;
  http.setTimeout(10000);
  String url = heartbeatUrl + (failCount >= HEARTBEAT_FAIL_AT ? "/fail" : "");
  if (!http.begin(client, url)) return;
  String body = "v" + String(FW_VERSION) + " " + channel + " failCount=" + failCount + " lastErr=" + lastErr +
                " lastOk=" + (lastOk ? hhmm(lastOk) : String("never")) + " rssi=" + WiFi.RSSI() +
                " battery=" + String(readBattery(), 2) + " heap=" + ESP.getFreeHeap() +
                " uptime=" + String(millis() / 3600000) + "h";
  int code = http.POST(body);
  http.end();
  Serial.printf("[heartbeat] HTTP %d\n", code);
  lastHeartbeat = now;                               // retry next hour even on failure
}

// ================= battery =================
// On USB the charger holds the battery above LOW_BATTERY_V. If the board is unplugged it keeps
// running on the battery; before that runs out, say so on screen and sleep until replugged.
void sleepUntilPluggedIn() {
  Serial.println("[battery] low, sleeping");
  Serial.flush();
  uint64_t mask = 0;
  for (int p : BTN_PINS) {
    rtc_gpio_init((gpio_num_t)p);
    rtc_gpio_set_direction((gpio_num_t)p, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en((gpio_num_t)p);
    rtc_gpio_pulldown_dis((gpio_num_t)p);
    mask |= 1ULL << p;
  }
  esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
  esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW);
  esp_sleep_enable_timer_wakeup(30ULL * 60 * 1000000ULL);
  esp_deep_sleep_start();
}

bool batteryLow() {
  float v = readBattery();
  return v > 3.0 && v < LOW_BATTERY_V;               // below 3.0 means no battery fitted
}

void checkBattery() {
  lowBatteryCount = batteryLow() ? lowBatteryCount + 1 : 0;
  if (lowBatteryCount < 3) return;
  messageScreen("Please plug me in", "The board is running on its battery, which is nearly empty.");
  epaper.sleep();
  sleepUntilPluggedIn();
}

// ================= buttons and serial =================
void forgetWifi() {
  Serial.println("[button] D4 held: forgetting Wi-Fi");
  messageScreen("Forgetting Wi-Fi", "Wi-Fi setup will start in a moment");
  WiFiManager wm;
  wm.resetSettings();
  delay(1000);
  ESP.restart();
}

void handleButtons() {
  for (int i = 0; i < 3; i++) {
    if (!btnFlag[i]) continue;
    btnFlag[i] = false;
    unsigned long t = millis();
    while (!digitalRead(BTN_PINS[i])) {              // wait for release; D4 held long enough forgets Wi-Fi
      esp_task_wdt_reset();
      if (i == 2 && millis() - t >= HOLD_FORGET_MS) forgetWifi();
      delay(20);
    }
    delay(60);
    btnFlag[i] = false;                              // the contacts bouncing on release aren't a second press
    time_t now = time(nullptr);
    if (i == 0) {
      Serial.println("[button] D1: refresh and check for updates");
      infoUntilMs = 0;
      checkForUpdate();
      nextRefreshMs = 0;
    } else if (i == 1) {
      view = view == SCR_OVERVIEW ? SCR_BUSES : SCR_OVERVIEW;
      Serial.printf("[button] D2: %s\n", view == SCR_OVERVIEW ? "overview" : "bus page");
      infoUntilMs = 0;
      nextRefreshMs = 0;
    } else {
      Serial.println("[button] D4: info screen");
      infoUntilMs = millis() + INFO_SHOW_SEC * 1000UL;
      drawInfo(now);
    }
  }
}

// Serial commands, for setting up a board over USB:
//   channel beta|stable    which release channel this board follows
//   heartbeat <url>|off    override the compiled-in healthchecks.io URL for this board
//   status <line> <status> preview a line status label, e.g. "status northern Severe Delays"
//   update                 check for an update now
void handleSerial() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') { line += c; continue; }
    line.trim();
    if (line.startsWith("channel ")) {
      String ch = line.substring(8);
      if (ch == "beta" || ch == "stable") { channel = ch; prefs.putString("channel", ch); }
      Serial.println("[serial] channel = " + channel);
      forceFull = true;
      nextRefreshMs = 0;
    } else if (line.startsWith("heartbeat ")) {
      String url = line.substring(10);
      heartbeatUrl = url == "off" ? "" : url;
      prefs.putString("heartbeat", heartbeatUrl);
      Serial.println("[serial] heartbeat = " + (heartbeatUrl.length() ? heartbeatUrl : String("off")));
    } else if (line.startsWith("status ")) {
      // Preview a status label until the next real status fetch, e.g. "status northern Severe Delays".
      String rest = line.substring(7);
      int sp = rest.indexOf(' ');
      String which = sp < 0 ? rest : rest.substring(0, sp), desc = sp < 0 ? "" : rest.substring(sp + 1);
      if (which == "northern") northern = desc;
      if (which == "suffragette") suffragette = desc;
      statusAt = time(nullptr);
      nextRefreshMs = 0;
      Serial.println("[serial] " + which + " status = " + desc);
    } else if (line == "update") {
      checkForUpdate();
    } else if (line.length()) {
      Serial.println("[serial] commands: channel beta|stable, heartbeat <url>|off, status <line> <status>, update");
    }
    line = "";
  }
}

// ================= main =================
void setup() {
  Serial.begin(115200);
  for (int p : BTN_PINS) { rtc_gpio_deinit((gpio_num_t)p); pinMode(p, INPUT_PULLUP); }

  prefs.begin("board", false);
  channel = prefs.getString("channel", "stable");
  if (prefs.isKey("heartbeat")) heartbeatUrl = prefs.getString("heartbeat", "");

  bool otaPending = otaPendingVerify();
  Serial.printf("\n===== departure board v%d (%s)%s =====\n", FW_VERSION, channel.c_str(), otaPending ? " new, unconfirmed" : "");

  // Woken from the low-battery sleep and still not plugged in: keep the message, sleep again.
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER && batteryLow()) sleepUntilPluggedIn();

  epaper.begin();
  shownFrame = (uint8_t*)malloc(FRAME_BYTES);
  if (shownFrame) memset(shownFrame, 0, FRAME_BYTES);

  WiFiManager wm;
  wm.setConfigPortalTimeout(300);
  wm.setAPCallback([](WiFiManager*) {
    messageScreen("Wi-Fi setup", String("On your phone, join the Wi-Fi network \"") + SETUP_AP + "\"");
  });
  if (!wm.autoConnect(SETUP_AP)) {
    Serial.println("[wifi] failed, restarting in 5 minutes");
    messageScreen("No Wi-Fi", "Retrying in 5 minutes. Hold KEY3 for 5 s to set up Wi-Fi again.");
    delay(300000);
    ESP.restart();
  }
  WiFi.setAutoReconnect(true);
  Serial.printf("[wifi] %s, %d dBm\n", WiFi.SSID().c_str(), WiFi.RSSI());

  esp_task_wdt_config_t wdt = { .timeout_ms = WATCHDOG_SEC * 1000, .idle_core_mask = 0, .trigger_panic = true };
  if (esp_task_wdt_reconfigure(&wdt) != ESP_OK) esp_task_wdt_init(&wdt);
  esp_task_wdt_add(NULL);

  configTzTime(TZ_LONDON, "pool.ntp.org", "time.google.com");
  struct tm lt;
  if (!getLocalTime(&lt, 15000)) Serial.println("[time] not set yet");

  // A newly installed image must prove it can still reach the update server before it is kept.
  bool reached = false;
  for (int attempt = 0; attempt < (otaPending ? 3 : 1) && !reached; attempt++) {
    if (attempt) delay(10000);
    reached = checkForUpdate();
  }
  if (otaPending) {
    if (reached) {
      esp_ota_mark_app_valid_cancel_rollback();
      Serial.println("[ota] new version confirmed");
    } else {
      Serial.println("[ota] new version can't reach the update server, rolling back");
      esp_ota_mark_app_invalid_rollback_and_reboot();
    }
  }

  attachInterrupt(digitalPinToInterrupt(BTN_REFRESH), onBtn0, CHANGE);
  attachInterrupt(digitalPinToInterrupt(BTN_VIEW), onBtn1, CHANGE);
  attachInterrupt(digitalPinToInterrupt(BTN_INFO), onBtn2, CHANGE);
}

void loop() {
  esp_task_wdt_reset();
  handleSerial();
  handleButtons();

  time_t now = time(nullptr);
  if (WiFi.status() != WL_CONNECTED) {
    if (!wifiLostSinceMs) wifiLostSinceMs = millis();
    if (millis() - wifiLostSinceMs > WIFI_LOST_RESTART_SEC * 1000UL) ESP.restart();
  } else {
    wifiLostSinceMs = 0;
  }

  if (infoUntilMs && millis() > infoUntilMs) { infoUntilMs = 0; nextRefreshMs = 0; }

  if (!infoUntilMs && millis() >= nextRefreshMs) {
    bool night = timeValid(now) && localHour(now) >= NIGHT_FROM && localHour(now) < NIGHT_TO;
    nextRefreshMs = millis() + (night ? REFRESH_NIGHT_SEC : REFRESH_SEC) * 1000UL;
    if (WiFi.status() == WL_CONNECTED && timeValid(now)) refresh();
    checkBattery();
  }

  if (timeValid(now)) {
    if (now - lastUpdateCheck >= (time_t)UPDATE_CHECK_SEC) checkForUpdate();
    heartbeat(now);
    if (localHour(now) == RESTART_HOUR && millis() > 2 * 3600 * 1000UL) {
      Serial.println("[main] daily restart");
      ESP.restart();
    }
  }
  delay(20);
}
