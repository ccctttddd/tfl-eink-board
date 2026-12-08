// TfL departure board for the TRMNL 7.5" DIY kit (XIAO ESP32-S3 Plus, 800x480 mono e-paper).
// Build, release and recovery: see README.md.

#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Update.h>
#include <esp_ota_ops.h>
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

EPaper epaper;

// ================= settings =================
const int   FW_VERSION = 6;                          // bump for every release; boards install any higher version
const char* OTA_BASE   = "https://ccctttddd.github.io/tfl-eink-board/";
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

const uint32_t REFRESH_DAY_SEC   = 120;
const uint32_t REFRESH_NIGHT_SEC = 900;
const uint32_t RETRY_SEC         = 60;
const uint32_t INFO_SHOW_SEC     = 300;
const uint32_t STALE_MAX_SEC     = 600;              // how long saved departures may stand in for a failed fetch
const uint32_t UPDATE_CHECK_SEC  = 24 * 3600;
const uint32_t HEARTBEAT_SEC     = 3600;
const int      HEARTBEAT_FAIL_AT = 15;               // consecutive failed updates before the heartbeat reports failure
const int NIGHT_FROM = 1, NIGHT_TO = 5;              // local hours using REFRESH_NIGHT_SEC
const int ROWS_OVERVIEW = 3;
const int ROWS_BUSPAGE  = 6;
const bool DEBUG_SERIAL_WAIT = false;                // true: wait up to 2 s for USB serial on each wake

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

// ================= departure lists =================
struct Dep { String route; String dest; String platform; String dir; int secs; };

enum { L_ARCH_N, L_ARCH_S, L_OVG_GO, L_OVG_BK, L_BUS_A, L_BUS_B, NLISTS };
enum { S_ARCH, S_OVG, S_BUS_A, S_BUS_B, NSOURCES };
const char* SOURCE_NAME[NSOURCES] = { "Archway", "Upper Holloway", "Bus stop P", "Bus stop S" };

int sourceOf(int list) {
  if (list <= L_ARCH_S) return S_ARCH;
  if (list <= L_OVG_BK) return S_OVG;
  return list == L_BUS_A ? S_BUS_A : S_BUS_B;
}

// ======= state kept across deep sleep =======
// RTC memory survives deep sleep but not a reset. After an OTA rollback the older firmware
// wakes with this firmware's RTC contents, so everything is checked against rtcMagic first.
const uint32_t RTC_MAGIC = 0xD0A12000u + FW_VERSION;
struct SavedDep { char route[8]; char dest[24]; time_t at; };

RTC_DATA_ATTR uint32_t rtcMagic;
RTC_DATA_ATTR int      view;                         // 0 = overview, 1 = bus page
RTC_DATA_ATTR int      failCount;
RTC_DATA_ATTR time_t   lastOk;
RTC_DATA_ATTR char     lastErr[80];
RTC_DATA_ATTR time_t   lastUpdateCheck;
RTC_DATA_ATTR time_t   lastHeartbeat;
RTC_DATA_ATTR SavedDep savedDeps[NLISTS][ROWS_BUSPAGE];
RTC_DATA_ATTR int      savedN[NLISTS];
RTC_DATA_ATTR time_t   savedAt[NSOURCES];
RTC_DATA_ATTR char     savedNorthern[32];
RTC_DATA_ATTR char     savedSuffragette[32];

void resetRtcState() {
  view = 0;
  failCount = 0;
  lastOk = lastUpdateCheck = lastHeartbeat = 0;
  strlcpy(lastErr, "none", sizeof(lastErr));
  memset(savedN, 0, sizeof(savedN));
  memset(savedAt, 0, sizeof(savedAt));
  savedNorthern[0] = savedSuffragette[0] = 0;
  rtcMagic = RTC_MAGIC;
}

void setError(const String& e) { strlcpy(lastErr, e.c_str(), sizeof(lastErr)); }

// ================= network =================
String withKey(String url) {
  if (strlen(TFL_APP_KEY)) url += String(url.indexOf('?') < 0 ? "?" : "&") + "app_key=" + TFL_APP_KEY;
  return url;
}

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
    DeserializationError e = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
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

// Arrivals for one stop, soonest first.
bool fetchArrivals(const char* stop, std::vector<Dep>& deps, String& err) {
  JsonDocument filter;
  filter[0]["lineName"] = true;
  filter[0]["destinationName"] = true;
  filter[0]["platformName"] = true;
  filter[0]["direction"] = true;
  filter[0]["timeToStation"] = true;
  JsonDocument doc;
  if (!fetchJson(withKey(String("https://api.tfl.gov.uk/StopPoint/") + stop + "/Arrivals"), doc, filter, err))
    return false;
  for (JsonObject a : doc.as<JsonArray>()) {
    Dep d;
    d.platform = a["platformName"] | "";
    d.route = a["lineName"] | "";
    d.dest  = a["destinationName"] | "";
    d.dir   = a["direction"] | "";
    d.secs  = a["timeToStation"] | 0;
    deps.push_back(d);
  }
  std::sort(deps.begin(), deps.end(), [](const Dep& x, const Dep& y) { return x.secs < y.secs; });
  return true;
}

// Leaves the strings empty if the request fails.
void fetchLineStatus(String& northern, String& suffragette) {
  JsonDocument filter;
  filter[0]["id"] = true;
  filter[0]["lineStatuses"][0]["statusSeverityDescription"] = true;
  JsonDocument doc;
  String err;
  if (!fetchJson(withKey("https://api.tfl.gov.uk/Line/northern,suffragette/Status"), doc, filter, err)) {
    Serial.println("[tfl] line status failed: " + err);
    return;
  }
  for (JsonObject l : doc.as<JsonArray>()) {
    String id = l["id"] | "";
    String s  = l["lineStatuses"][0]["statusSeverityDescription"] | "";
    if (id == "northern") northern = s;
    if (id == "suffragette") suffragette = s;
  }
}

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

// Truncates with "." so the text fits in maxW pixels in the current font.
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

String clockIn(time_t now, int secs) {
  if (secs < 60) return "due";
  return hhmm(now + secs);
}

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

bool anyButtonDown() {
  return !digitalRead(BTN_REFRESH) || !digitalRead(BTN_VIEW) || !digitalRead(BTN_INFO);
}

// ================= heartbeat =================
// Pings healthchecks.io at most hourly. Missing pings (dead battery, lost Wi-Fi) trigger its alert;
// a long run of failed updates pings /fail instead. The body shows up in the healthchecks.io log.
void heartbeat() {
  if (!strlen(HEALTHCHECK_URL) || WiFi.status() != WL_CONNECTED) return;
  time_t now = time(nullptr);
  if (now < 1700000000 || now - lastHeartbeat < (time_t)HEARTBEAT_SEC) return;
  WiFiClientSecure client;
  client.useBuiltinCACertBundle();
  HTTPClient http;
  http.setTimeout(10000);
  String url = String(HEALTHCHECK_URL) + (failCount >= HEARTBEAT_FAIL_AT ? "/fail" : "");
  if (!http.begin(client, url)) return;
  String body = "v" + String(FW_VERSION) + " failCount=" + failCount + " lastErr=" + lastErr +
                " lastOk=" + (lastOk ? hhmm(lastOk) : String("never")) +
                " rssi=" + WiFi.RSSI() + " battery=" + String(readBattery(), 2);
  int code = http.POST(body);
  http.end();
  Serial.printf("[heartbeat] HTTP %d\n", code);
  if (code == 200) lastHeartbeat = now;
}

// Sleep until the timer runs out or any button is pressed.
void sleepFor(uint32_t sec) {
  heartbeat();
  epaper.sleep();
  unsigned long t = millis();
  while (anyButtonDown() && millis() - t < 10000) delay(20);
  const int pins[] = { BTN_REFRESH, BTN_VIEW, BTN_INFO };
  uint64_t mask = 0;
  for (int p : pins) {
    rtc_gpio_init((gpio_num_t)p);
    rtc_gpio_set_direction((gpio_num_t)p, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en((gpio_num_t)p);
    rtc_gpio_pulldown_dis((gpio_num_t)p);
    mask |= 1ULL << p;
  }
  esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);   // keeps the button pull-ups powered
  esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW);
  esp_sleep_enable_timer_wakeup((uint64_t)sec * 1000000ULL);
  Serial.printf("[sleep] %u s\n", sec);
  Serial.flush();
  esp_deep_sleep_start();
}

// ================= saved departures =================
// Stored as clock times so they stay correct while the board sleeps.
void saveList(int li, std::vector<Dep>& v, time_t now) {
  int n = 0;
  for (int i = 0; i < (int)v.size() && n < ROWS_BUSPAGE; i++, n++) {
    strlcpy(savedDeps[li][n].route, v[i].route.c_str(), sizeof(savedDeps[li][n].route));
    strlcpy(savedDeps[li][n].dest, cleanName(v[i].dest).c_str(), sizeof(savedDeps[li][n].dest));
    savedDeps[li][n].at = now + v[i].secs;
  }
  savedN[li] = n;
}

void loadList(int li, std::vector<Dep>& v, time_t now) {
  v.clear();
  int n = constrain(savedN[li], 0, ROWS_BUSPAGE);
  for (int i = 0; i < n; i++) {
    int secs = (int)(savedDeps[li][i].at - now);
    if (secs < 0) continue;
    Dep d;
    d.route = savedDeps[li][i].route;
    d.dest  = savedDeps[li][i].dest;
    d.secs  = secs;
    v.push_back(d);
  }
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
  epaper.drawRoundRect(x, y, w, h, 12, TFT_BLACK);
  epaper.drawRoundRect(x + 1, y + 1, w - 2, h - 2, 11, TFT_BLACK);
}

// Right-aligned at xr. Anything other than good service is drawn inverted.
void drawStatusTag(int xr, int cy, const String& status) {
  if (status.length() == 0) return;
  epaper.setFreeFont(&FreeSans9pt7b);
  epaper.setTextDatum(MR_DATUM);
  bool good = status.indexOf("Good") >= 0;
  String s = fitText(good ? String("Good service") : status, 150);
  if (good) {
    epaper.setTextColor(TFT_BLACK, TFT_WHITE);
    epaper.drawString(s, xr, cy);
  } else {
    int w = epaper.textWidth(s);
    epaper.fillRoundRect(xr - w - 16, cy - 13, w + 16, 26, 13, TFT_BLACK);
    epaper.setTextColor(TFT_WHITE, TFT_BLACK);
    epaper.drawString(s, xr - 8, cy);
  }
}

// Title right of the (caller-drawn) icon, text or status tag on the right, rule below.
void drawCardHeader(int x, int y, int w, const char* title, const String& rightText, bool rightIsStatus) {
  epaper.setTextColor(TFT_BLACK, TFT_WHITE);
  epaper.setTextDatum(ML_DATUM);
  epaper.setFreeFont(&FreeSansBold12pt7b);
  epaper.drawString(title, x + 62, y + 26);
  if (rightIsStatus) drawStatusTag(x + w - 14, y + 26, rightText);
  else {
    epaper.setTextColor(TFT_BLACK, TFT_WHITE);
    epaper.setFreeFont(&FreeSans9pt7b);
    epaper.setTextDatum(MR_DATUM);
    epaper.drawString(rightText, x + w - 14, y + 26);
  }
  epaper.drawFastHLine(x + 12, y + 48, w - 24, TFT_BLACK);
}

// Label, then rows of large time with an optional destination caption.
void drawTrainColumn(int x, int y, int w, const char* label, std::vector<Dep>& v, bool haveData, bool showDest, time_t now) {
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
  for (int i = 0; i < (int)v.size() && i < ROWS_OVERVIEW; i++) {
    epaper.setTextDatum(TL_DATUM);
    epaper.setFreeFont(&FreeSansBold18pt7b);
    epaper.drawString(clockIn(now, v[i].secs), x, ry);
    if (showDest) {
      epaper.setFreeFont(&FreeSans9pt7b);
      epaper.drawString(fitText(cleanName(v[i].dest), w), x, ry + 28);
      ry += 44;
    } else {
      ry += 40;
    }
  }
}

void drawTrainCard(int x, const char* title, const String& status,
                   const char* labelL, std::vector<Dep>& l,
                   const char* labelR, std::vector<Dep>& r,
                   bool haveData, bool showDest, time_t now) {
  int y = TRAIN_Y, w = CARD_W, h = TRAIN_H;
  drawCard(x, y, w, h);
  drawRoundel(x + 32, y + 26);
  drawCardHeader(x, y, w, title, status, true);
  int colW = (w - 24 - 12) / 2;
  drawTrainColumn(x + 14, y + 58, colW, labelL, l, haveData, showDest, now);
  drawTrainColumn(x + 14 + colW + 12, y + 58, colW, labelR, r, haveData, showDest, now);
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
  drawCardHeader(x, y, w, name, to, false);
  int ry = y + 60;
  if (!haveData || v.empty()) {
    epaper.setTextColor(TFT_BLACK, TFT_WHITE);
    epaper.setTextDatum(TL_DATUM);
    epaper.setFreeFont(&FreeSans9pt7b);
    epaper.drawString(haveData ? "No buses listed" : "No data", x + 14, ry + 6);
    return;
  }
  for (int i = 0; i < (int)v.size() && i < rows; i++, ry += rowStep)
    drawBusRow(x, w, ry, rowH, badgeW, badgeFont, v[i], now);
}

void drawFooterLine(time_t now) {
  epaper.setTextColor(TFT_BLACK, TFT_WHITE);
  epaper.setFreeFont(&FreeSans9pt7b);
  epaper.setTextDatum(ML_DATUM);
  epaper.drawString(dateText(now) + "   |   Updated " + hhmm(now), MARGIN + 4, FOOTER_Y);
  epaper.setTextFont(1);
  epaper.setTextDatum(MR_DATUM);
  String ver = "v" + String(FW_VERSION);
  int verW = epaper.textWidth(ver);
  epaper.drawString(ver, 800 - MARGIN - 4, FOOTER_Y + 2);
  if (failCount > 0) {
    epaper.setFreeFont(&FreeSans9pt7b);
    epaper.drawString(fitText("! " + String(lastErr), 400), 800 - MARGIN - 4 - verW - 12, FOOTER_Y);
  }
}

// ================= drawing: screens =================
void messageScreen(const String& line1, const String& line2) {
  epaper.fillScreen(TFT_WHITE);
  epaper.setTextColor(TFT_BLACK, TFT_WHITE);
  epaper.setTextDatum(MC_DATUM);
  epaper.setFreeFont(&FreeSansBold18pt7b);
  epaper.drawString(line1, 400, 200);
  epaper.setFreeFont(&FreeSans12pt7b);
  epaper.drawString(fitText(line2, 760), 400, 260);
  epaper.update();
}

void drawOverview(std::vector<Dep>* lists, bool* have, const String& northern, const String& suffragette, time_t now) {
  epaper.fillScreen(TFT_WHITE);
  drawTrainCard(COL_L, "Archway", northern,
                "NORTHBOUND", lists[L_ARCH_N], "SOUTHBOUND", lists[L_ARCH_S], have[S_ARCH], true, now);
  drawTrainCard(COL_R, "Upper Holloway", suffragette,
                "TO GOSPEL OAK", lists[L_OVG_GO], "TO BARKING", lists[L_OVG_BK], have[S_OVG], false, now);
  drawBusCard(COL_L, BUS_Y, BUS_H, ROWS_OVERVIEW, 34, 43, 62, &FreeSansBold12pt7b,
              BUS_A_LETTER, BUS_A_NAME, BUS_A_TO, lists[L_BUS_A], have[S_BUS_A], now);
  drawBusCard(COL_R, BUS_Y, BUS_H, ROWS_OVERVIEW, 34, 43, 62, &FreeSansBold12pt7b,
              BUS_B_LETTER, BUS_B_NAME, BUS_B_TO, lists[L_BUS_B], have[S_BUS_B], now);
  drawFooterLine(now);
  epaper.update();
}

void drawBusPage(std::vector<Dep>* lists, bool* have, time_t now) {
  epaper.fillScreen(TFT_WHITE);
  drawBusCard(COL_L, 16, 424, ROWS_BUSPAGE, 42, 58, 80, &FreeSansBold18pt7b,
              BUS_A_LETTER, BUS_A_NAME, BUS_A_TO, lists[L_BUS_A], have[S_BUS_A], now);
  drawBusCard(COL_R, 16, 424, ROWS_BUSPAGE, 42, 58, 80, &FreeSansBold18pt7b,
              BUS_B_LETTER, BUS_B_NAME, BUS_B_TO, lists[L_BUS_B], have[S_BUS_B], now);
  drawFooterLine(now);
  epaper.update();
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
  String lines[] = {
    "Wi-Fi network:   " + WiFi.SSID(),
    "Wi-Fi signal:    " + quality + " (" + String(rssi) + " dBm)",
    "Last good update: " + (lastOk ? hhmm(lastOk) : String("never")),
    "Failed updates in a row: " + String(failCount),
    "Last problem:    " + String(lastErr),
    "Battery:         " + (bat > 4.3 ? String("not connected / USB") : String(bat, 2) + " V"),
    "Software v" + String(FW_VERSION) + "   |   IP " + WiFi.localIP().toString(),
  };
  epaper.setTextDatum(TL_DATUM);
  epaper.setFreeFont(&FreeSans12pt7b);
  int y = 92;
  for (String& l : lines) { epaper.drawString(fitText(l, 720), MARGIN + 20, y); y += 48; }
  epaper.setFreeFont(&FreeSans9pt7b);
  epaper.setTextDatum(ML_DATUM);
  epaper.drawString("D1 refresh   |   D2 overview / buses   |   hold D4 5 s: forget Wi-Fi", MARGIN + 4, FOOTER_Y);
  epaper.update();
}

// ================= over-the-air updates =================
// OTA_BASE serves version.json ({"version":N,"bin":"firmware.bin","md5":"...","size":N}) and the
// firmware, both written by tools/release.sh. Certificates are verified against the built-in CA bundle.

// Take over confirming a freshly installed image (see setup); the core would otherwise confirm it at boot.
extern "C" bool verifyRollbackLater() { return true; }

bool otaPendingVerify() {
  esp_ota_img_states_t state;
  return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
         state == ESP_OTA_IMG_PENDING_VERIFY;
}

void installUpdate(int version, const String& bin, const String& md5, int size) {
  Serial.printf("[ota] installing v%d\n", version);
  messageScreen("Updating", "Installing new software, this takes about a minute.");
  WiFiClientSecure client;
  client.useBuiltinCACertBundle();
  HTTPClient http;
  http.setTimeout(30000);
  if (!http.begin(client, String(OTA_BASE) + bin)) return;
  int code = http.GET();
  int len = http.getSize();
  if (code != 200 || len <= 0 || (size > 0 && len != size)) {
    Serial.printf("[ota] download failed: HTTP %d, %d bytes\n", code, len);
    setError("update download failed (HTTP " + String(code) + ")");
    http.end();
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
    return;
  }
  Serial.println("[ota] installed, restarting");
  delay(500);
  ESP.restart();
}

// Returns true if version.json was read. Installs and restarts if it lists a newer version.
bool checkForUpdate() {
  WiFiClientSecure client;
  client.useBuiltinCACertBundle();
  HTTPClient http;
  http.setTimeout(15000);
  if (!http.begin(client, String(OTA_BASE) + "version.json")) return false;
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
  Serial.printf("[ota] running v%d, published v%d\n", FW_VERSION, latest);
  if (latest > FW_VERSION)
    installUpdate(latest, doc["bin"] | "firmware.bin", doc["md5"] | "", doc["size"] | 0);
  return true;
}

// ================= main =================
void setup() {
  Serial.begin(115200);

  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  bool fromSleep = cause == ESP_SLEEP_WAKEUP_EXT1 || cause == ESP_SLEEP_WAKEUP_TIMER;
  uint64_t woke = 0;
  if (cause == ESP_SLEEP_WAKEUP_EXT1) woke = esp_sleep_get_ext1_wakeup_status();
  const int pins[] = { BTN_REFRESH, BTN_VIEW, BTN_INFO };
  for (int p : pins) { rtc_gpio_deinit((gpio_num_t)p); pinMode(p, INPUT_PULLUP); }

  if (!fromSleep || rtcMagic != RTC_MAGIC) resetRtcState();
  bool otaPending = otaPendingVerify();

  if (DEBUG_SERIAL_WAIT) { while (!Serial && millis() < 2000) delay(10); }
  Serial.printf("\n===== departure board v%d%s =====\n", FW_VERSION, otaPending ? " (new, unconfirmed)" : "");
  Serial.printf("[wake] cause=%s D1=%s D2=%s D4=%s\n",
    cause == ESP_SLEEP_WAKEUP_EXT1 ? "BUTTON" : cause == ESP_SLEEP_WAKEUP_TIMER ? "TIMER" : "POWER-ON/RESET",
    (woke & (1ULL << BTN_REFRESH)) ? "pressed" : "-",
    (woke & (1ULL << BTN_VIEW))    ? "pressed" : "-",
    (woke & (1ULL << BTN_INFO))    ? "pressed" : "-");
  Serial.printf("[state] view=%s failCount=%d lastErr=%s\n", view == 0 ? "OVERVIEW" : "BUS PAGE", failCount, lastErr);

  epaper.begin();

  bool showInfo = false;
  if (woke & (1ULL << BTN_VIEW)) view = (view + 1) % 2;
  if (woke & (1ULL << BTN_INFO)) {
    while (!digitalRead(BTN_INFO) && millis() < 5000) delay(20);   // millis() starts at the wake-up press
    if (!digitalRead(BTN_INFO)) {
      Serial.println("[button] D4 held: forgetting Wi-Fi");
      messageScreen("Forgetting Wi-Fi", "Wi-Fi setup will start in a moment");
      WiFiManager wm;
      wm.resetSettings();
      delay(1000);
      ESP.restart();
    }
    showInfo = true;
  }

  WiFiManager wm;
  wm.setConfigPortalTimeout(300);
  wm.setAPCallback([](WiFiManager*) {
    messageScreen("Wi-Fi setup", String("On your phone, join the Wi-Fi network \"") + SETUP_AP + "\"");
  });
  if (!wm.autoConnect(SETUP_AP)) {
    Serial.println("[wifi] failed");
    failCount++;
    setError("Wi-Fi not connecting");
    messageScreen("No Wi-Fi", "Retrying in 5 minutes. Hold D4 for 5 s to set up Wi-Fi again.");
    sleepFor(300);
  }
  Serial.printf("[wifi] %s, %d dBm\n", WiFi.SSID().c_str(), WiFi.RSSI());

  configTzTime(TZ_LONDON, "pool.ntp.org", "time.google.com");
  struct tm lt;
  if (!getLocalTime(&lt, 10000)) {
    Serial.println("[time] failed");
    failCount++;
    setError("could not get the time");
    sleepFor(RETRY_SEC);
  }
  time_t now = time(nullptr);
  bool night = lt.tm_hour >= NIGHT_FROM && lt.tm_hour < NIGHT_TO;

  // A newly installed image must prove it can still reach the update server before it is kept.
  // Sleeping without confirming also rolls back: the bootloader rejects it on the next boot.
  bool d1 = woke & (1ULL << BTN_REFRESH);
  if (otaPending || !fromSleep || d1 || now - lastUpdateCheck >= (time_t)UPDATE_CHECK_SEC) {
    lastUpdateCheck = now;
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
  }

  if (showInfo) {
    drawInfo(now);
    sleepFor(INFO_SHOW_SEC);
  }

  std::vector<Dep> lists[NLISTS];
  bool have[NSOURCES] = { false, false, false, false };
  bool need[NSOURCES] = { view == 0, view == 0, true, true };
  const char* STOPS[NSOURCES] = { TUBE_STOP, OVG_STOP, BUS_A_STOP, BUS_B_STOP };
  int failed = 0;
  String firstErr;

  for (int s = 0; s < NSOURCES; s++) {
    if (!need[s]) continue;
    std::vector<Dep> all;
    String err;
    if (fetchArrivals(STOPS[s], all, err)) {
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
      for (int li = 0; li < NLISTS; li++) if (sourceOf(li) == s) saveList(li, lists[li], now);
      savedAt[s] = now;
      have[s] = true;
      Serial.printf("[tfl] %s: %d departures\n", SOURCE_NAME[s], (int)all.size());
    } else {
      failed++;
      if (firstErr.length() == 0) firstErr = String(SOURCE_NAME[s]) + ": " + err;
      Serial.printf("[tfl] %s failed: %s\n", SOURCE_NAME[s], err.c_str());
      if (savedAt[s] && now - savedAt[s] <= (time_t)STALE_MAX_SEC) {
        for (int li = 0; li < NLISTS; li++) if (sourceOf(li) == s) loadList(li, lists[li], now);
        have[s] = true;
      }
    }
  }

  String northern, suffragette;
  if (view == 0) {
    fetchLineStatus(northern, suffragette);
    if (northern.length()) strlcpy(savedNorthern, northern.c_str(), sizeof(savedNorthern)); else northern = savedNorthern;
    if (suffragette.length()) strlcpy(savedSuffragette, suffragette.c_str(), sizeof(savedSuffragette)); else suffragette = savedSuffragette;
  }

  // Before drawing, so the footer reflects this attempt.
  if (failed) {
    failCount++;
    setError(firstErr);
  } else {
    failCount = 0;
    lastOk = now;
  }

  if (view == 0) drawOverview(lists, have, northern, suffragette, now);
  else           drawBusPage(lists, have, now);

  sleepFor(failed ? RETRY_SEC : (night ? REFRESH_NIGHT_SEC : REFRESH_DAY_SEC));
}

void loop() {}
