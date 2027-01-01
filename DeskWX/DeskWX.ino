/*
  DeskWX: a desk display for the Tempest weather station
  Runs on the ESP32-2432S028R ("Cheap Yellow Display")

  Listens for the broadcasts the Tempest hub sends on your home network
  (UDP port 50222), so the basic display needs no account. US weather alerts
  come from the National Weather Service over the internet.

  Tap the screen (or press the BOOT button) to move through five pages:
  1. Full weather   2. Storm Stats   3. Wind   4. Weather alerts
  5. Forecast

  Optional extras, set in the Serial Monitor at 115200 baud. They are kept on the
  board, not in this file. Send "off" in place of the value to remove one.
    token YOUR_TOKEN      Forecast and missed readings from your Tempest account.
                          Create it at tempestwx.com, Settings > Data Authorizations
    update YOUR_PASSWORD  Wireless updates. Make up a password of 8 or more
                          characters; the Arduino IDE asks for it when you upload

  Arduino IDE setup
    Boards Manager : "esp32" by Espressif Systems
    Library Manager: "LovyanGFX" by lovyan03, "ArduinoJson" by Benoit Blanchon (v7)
    Tools > Board  : "ESP32 Dev Module"
    Tools > Partition Scheme : "Minimal SPIFFS (1.9MB APP with OTA/128KB SPIFFS)"
*/

// ====================== EDIT THESE SETTINGS ======================
const char* WIFI_SSID     = "YOUR_WIFI_NAME";      // must be a 2.4 GHz network
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";

const bool  USE_METRIC    = false;   // false = F, mph, inHg, in   true = C, km/h, mb, mm
const float ELEVATION_FT  = 0;       // your elevation, so pressure matches the Tempest app

// Your location, for National Weather Service alerts (US only). Right-click
// your home in Google Maps to see both numbers. Leave at 0 to turn alerts off.
const float LATITUDE      = 0;       // such as 47.6062
const float LONGITUDE     = 0;       // such as -122.3321 (negative in the US)

// Time zone rule. This one is US Pacific, with daylight saving.
// Mountain: "MST7MDT,M3.2.0,M11.1.0"  Central: "CST6CDT,M3.2.0,M11.1.0"
// Eastern:  "EST5EDT,M3.2.0,M11.1.0"
const char* TIME_ZONE     = "PST8PDT,M3.2.0,M11.1.0";

const bool  FLIP_SCREEN      = true; // true = turned 180 degrees
const bool  AUTO_SHOW_WARNINGS = true; // jump to Weather Alerts for a new warning
const int   DAY_BRIGHTNESS   = 200;  // 0-255
const int   NIGHT_BRIGHTNESS = 30;
const int   NIGHT_START_HOUR = 22;   // dims from 10 PM...
const int   NIGHT_END_HOUR   = 6;    // ...to 6 AM
// =================================================================

#define LGFX_USE_V1
#define LGFX_ESP32_2432S028          // picks ILI9341 or ST7789 automatically
#include <LovyanGFX.hpp>
#include <LGFX_AUTODETECT.hpp>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <esp_ota_ops.h>
#include <math.h>
#include <sys/time.h>
#include <time.h>

const uint16_t TEMPEST_PORT = 50222;
const int      BOOT_BUTTON  = 0;
const uint32_t STALE_MS     = 5UL * 60UL * 1000UL;   // full readings normally come each minute
const uint32_t WIND_MS      = 90UL * 1000UL;         // live wind normally comes every few seconds
const uint32_t SILENT_MS    = 45UL * 1000UL;         // nothing heard: reopen the listener
const uint32_t REJOIN_MS    = 2UL * 60UL * 1000UL;   // still nothing: rejoin the WiFi

// Screen colors (positions in the canvas palette)
enum Ink { BG, CARD, LINE_C, DIM, TEXT, BLUE, CYAN, GREEN, YELLOW, ORANGE, RED, INK_COUNT };
const uint8_t INK_RGB[INK_COUNT][3] = {
  {8, 12, 20}, {24, 32, 46}, {58, 72, 94}, {150, 166, 188}, {244, 247, 250},
  {86, 156, 255}, {80, 214, 232}, {98, 210, 120}, {250, 212, 76}, {255, 150, 60}, {255, 92, 92}
};

struct Weather {                     // latest readings, in the hub's metric units
  float tempC = NAN, humidity = NAN, pressureMb = NAN;
  float windAvg = NAN, windGust = NAN, windNow = NAN, windDir = NAN;
  float uv = NAN, solar = NAN, battery = NAN;
  float rainLastMin = 0;
};

struct DayTotals {                   // kept in flash so a restart doesn't lose them
  int32_t  dayKey = -1;
  float    hiC = NAN, loC = NAN, rainMm = 0;
  uint32_t strikes = 0;
  uint32_t lastObs = 0;
  uint32_t lastStrike = 0;
  float    strikeKm = NAN;
};

LGFX        lcd;
LGFX_Sprite canvas(&lcd);
WiFiUDP     udp;
Preferences prefs;
Weather     wx;
DayTotals   today;

bool     haveObs = false, hubSeen = false, udpOpen = false;
bool     needSave = false, canvasOk = false;
volatile bool needDraw = true;
enum Page { PAGE_WEATHER, PAGE_STORM, PAGE_WIND, PAGE_ALERTS, PAGE_FORECAST, PAGE_COUNT };
int      page = PAGE_WEATHER;
// Every page gets the clock bar. This is what it says after the clock and
// signal bars: nullptr = the date, "" = nothing, or a page title.
const char* PAGE_TITLE[PAGE_COUNT] = {nullptr, "Storm Stats", "", "Weather Alerts", "Forecast"};
int      pageBefore = -1;            // page to go back to after a warning popped up
uint32_t autoShownMs = 0;
const uint32_t AUTO_SHOW_MS = 5UL * 60UL * 1000UL;
uint32_t lastPacketMs = 0;           // any message from the hub
uint32_t lastWindMs = 0;             // live wind message
uint32_t lastReopenMs = 0, lastJoinMs = 0;
volatile int wifiReason = 0;         // why the last try to join failed, 0 = not known
uint32_t lastObsMs = 0, lastSaveMs = 0, lastDrawMs = 0;

// Wind for the last 30 minutes, one slot every 10 seconds
const int WIND_SLOTS = 180;
float    windMean[WIND_SLOTS], windPeak[WIND_SLOTS];   // m/s, NAN = nothing heard
int      windCount = 0;              // readings in the newest slot
uint32_t windSlot = 0;

// Pressure for the last 12 hours, one slot every 5 minutes. Kept in flash.
const int BARO_SLOTS = 144;
struct BaroLog {
  uint32_t slot = 0;                 // newest slot: hub time / 300
  uint16_t tenthMb[BARO_SLOTS] = {}; // 0 = missing
} baro;

// Lightning strikes in each of the last 60 minutes
uint16_t strikeLog[60] = {};
uint32_t strikeMinute = 0;

// National Weather Service alerts
const uint32_t ALERT_CHECK_MS = 3UL * 60UL * 1000UL;
const uint32_t ALERT_RETRY_MS = 60UL * 1000UL;
const uint32_t ALERT_OLD_MS   = 15UL * 60UL * 1000UL;  // checks have been failing
const int MAX_ALERTS = 6;
struct Alert {
  char   event[56];
  char   text[260];
  time_t starts, ends;               // 0 = not given
  uint8_t rank;                      // 3 warning, 2 watch, 1 advisory or statement
};
struct AlertList {
  Alert    item[MAX_ALERTS];
  int      count = 0;
  bool     checked = false;          // at least one check has worked
  uint32_t checkedMs = 0;
};
AlertList alerts;                    // shared by two tasks: use alertLock
SemaphoreHandle_t alertLock;

// Rain in each of the last 60 minutes, in mm
float    rainLog[60] = {};
uint32_t rainMinute = 0;

// Which of the last 60 minutes brought a full reading over WiFi
uint8_t  heardLog[60] = {};
uint32_t heardMinute = 0, firstMinute = 0;
uint32_t rainStartMs = 0;            // when the hub last said rain has started

// Latest reading from the Tempest account, used to fill in what WiFi missed
struct CloudReading {
  uint32_t time = 0;
  float tempC = NAN, humidity = NAN, pressureMb = NAN, windAvg = NAN, windGust = NAN;
  float windDir = NAN, uv = NAN, solar = NAN, rainDayMm = NAN, strikeKm = NAN;
  float rainMinMm = 0, rainHourMm = NAN;
  uint32_t lastStrike = 0;
};
const uint32_t CLOUD_CHECK_MS = 2UL * 60UL * 1000UL;
CloudReading cloud;                  // shared by two tasks: use alertLock
volatile bool cloudReady = false, tokenRejected = false;
char tempestToken[80] = "";          // shared by two tasks: use alertLock
long stationId = 0;

// Daily forecast from the Tempest account
const uint32_t FORECAST_CHECK_MS = 30UL * 60UL * 1000UL;
const uint32_t FORECAST_OLD_MS   = 3UL * 60UL * 60UL * 1000UL;
const int MAX_DAYS = 6;
struct ForecastDay {
  time_t start, sunrise, sunset;
  float  highC, lowC;
  int    chance;                     // of rain or snow, percent
  char   type[8], conditions[32], icon[28];
};
struct Forecast {
  ForecastDay day[MAX_DAYS];
  int      count = 0;
  uint32_t checkedMs = 0;
};
Forecast forecast;                   // shared by two tasks: use alertLock

// Wireless updates
char updatePassword[40] = "";
bool updatesOn = false;
volatile bool updating = false;

// ---------------------------- helpers ----------------------------

bool clockIsSet() { return time(nullptr) > 1700000000; }

int32_t dayKeyFor(time_t t) {
  struct tm lt;
  localtime_r(&t, &lt);
  return lt.tm_year * 1000 + lt.tm_yday;
}

float showTemp(float c)  { return USE_METRIC ? c : c * 9.0f / 5.0f + 32.0f; }
float showWind(float ms) { return USE_METRIC ? ms * 3.6f : ms * 2.23694f; }

float seaLevelMb(float mb) {
  float meters = ELEVATION_FT * 0.3048f;
  return mb * powf(1.0f - 0.0065f * meters / 288.15f, -5.255f);
}

float dewPointC(float c, float rh) {
  if (isnan(c) || isnan(rh) || rh <= 0) return NAN;
  float g = logf(rh / 100.0f) + 17.625f * c / (243.04f + c);
  return 243.04f * g / (17.625f - g);
}

// US National Weather Service wind chill and heat index formulas
float feelsLikeC(float c, float rh, float windMs) {
  if (isnan(c)) return NAN;
  float f = c * 9.0f / 5.0f + 32.0f, mph = windMs * 2.23694f, out = f;
  if (f <= 50 && mph > 3) {
    float v = powf(mph, 0.16f);
    out = 35.74f + 0.6215f * f - 35.75f * v + 0.4275f * f * v;
  } else if (f >= 80 && rh >= 40) {
    out = -42.379f + 2.04901523f * f + 10.14333127f * rh - 0.22475541f * f * rh
        - 0.00683783f * f * f - 0.05481717f * rh * rh + 0.00122874f * f * f * rh
        + 0.00085282f * f * rh * rh - 0.00000199f * f * f * rh * rh;
    if (out < f) out = f;
  }
  return (out - 32.0f) * 5.0f / 9.0f;
}

const char* compassName(float deg) {
  static const char* names[16] = {"N","NNE","NE","ENE","E","ESE","SE","SSE",
                                  "S","SSW","SW","WSW","W","WNW","NW","NNW"};
  if (isnan(deg)) return "--";
  return names[((int)lroundf(deg / 22.5f)) & 15];
}

void fmt(char* out, size_t n, float v, int decimals) {
  if (isnan(v)) snprintf(out, n, "--");
  else {
    if (fabsf(v) < 0.5f * powf(10, -decimals)) v = 0;   // no "-0"
    snprintf(out, n, "%.*f", decimals, v);
  }
}

// ------------------------- Tempest messages ----------------------

float num(JsonVariantConst v) { return v.is<float>() ? v.as<float>() : NAN; }

void rollDay(uint32_t epoch) {
  int32_t key = dayKeyFor(epoch);
  if (key == today.dayKey) return;
  uint32_t strikeAt = today.lastStrike;
  float    strikeKm = today.strikeKm;
  today = DayTotals();
  today.dayKey = key;
  today.lastStrike = strikeAt;
  today.strikeKm = strikeKm;
  needSave = true;
}

uint32_t secondsUp() {               // like millis(), without the 49 day rollover
  static uint32_t last = 0;
  static uint64_t total = 0;
  uint32_t now = millis();
  total += now - last;
  last = now;
  return total / 1000;
}

// Move the wind log up to the present, leaving gaps where nothing was heard
void advanceWind() {
  uint32_t slot = secondsUp() / 10;
  if (slot - windSlot >= (uint32_t)WIND_SLOTS) windSlot = slot - WIND_SLOTS;
  while (windSlot != slot) {
    windSlot++;
    windMean[windSlot % WIND_SLOTS] = windPeak[windSlot % WIND_SLOTS] = NAN;
    windCount = 0;
  }
}

void logWind(float speed, float peak) {
  if (isnan(speed)) return;
  advanceWind();
  float &mean = windMean[windSlot % WIND_SLOTS], &top = windPeak[windSlot % WIND_SLOTS];
  mean = windCount ? mean + (speed - mean) / (windCount + 1) : speed;
  top  = windCount ? fmaxf(top, peak) : peak;
  windCount++;
}

void logPressure(uint32_t epoch, float mb) {
  uint32_t slot = epoch / 300;
  if (isnan(mb) || slot < baro.slot) return;
  if (slot - baro.slot >= (uint32_t)BARO_SLOTS) {
    memset(baro.tenthMb, 0, sizeof(baro.tenthMb));
    baro.slot = slot;
  }
  while (baro.slot != slot) baro.tenthMb[++baro.slot % BARO_SLOTS] = 0;
  baro.tenthMb[slot % BARO_SLOTS] = (uint16_t)lroundf(mb * 10);
}

// Drop minutes that are now more than an hour old
void advanceStrikes(uint32_t epoch) {
  uint32_t minute = epoch / 60;
  if (minute <= strikeMinute) return;
  if (minute - strikeMinute >= 60) {
    memset(strikeLog, 0, sizeof(strikeLog));
    strikeMinute = minute;
  }
  while (strikeMinute != minute) strikeLog[++strikeMinute % 60] = 0;
}

int strikesPastHour() {
  int sum = 0;
  for (int i = 0; i < 60; i++) sum += strikeLog[i];
  return sum;
}

void logHeard(uint32_t epoch) {
  uint32_t minute = epoch / 60;
  if (!firstMinute) firstMinute = heardMinute = minute;
  if (minute < heardMinute) return;
  if (minute - heardMinute >= 60) {
    memset(heardLog, 0, sizeof(heardLog));
    heardMinute = minute;
  }
  while (heardMinute != minute) heardLog[++heardMinute % 60] = 0;
  heardLog[minute % 60] = 1;
}

// Percent of the past hour's readings that arrived, or -1 in the first 10 minutes
int percentHeard() {
  if (!firstMinute || !clockIsSet()) return -1;
  uint32_t now = (uint32_t)time(nullptr) / 60;
  int span = min((int)(now - firstMinute), 60), heard = 0;
  if (span < 10) return -1;
  for (int i = 1; i <= span; i++) {              // the current minute may still arrive
    uint32_t m = now - i;
    if (m <= heardMinute && heardMinute - m < 60) heard += heardLog[m % 60];
  }
  return heard * 100 / span;
}

void advanceRain(uint32_t epoch) {
  uint32_t minute = epoch / 60;
  if (minute <= rainMinute) return;
  if (minute - rainMinute >= 60) {
    memset(rainLog, 0, sizeof(rainLog));
    rainMinute = minute;
  }
  while (rainMinute != minute) rainLog[++rainMinute % 60] = 0;
}

void logRain(uint32_t epoch, float mm) {
  advanceRain(epoch);
  if (rainMinute - epoch / 60 < 60) rainLog[(epoch / 60) % 60] = mm;
}

float rainPastHour() {
  uint32_t now = (uint32_t)time(nullptr);
  if (clockIsSet()) advanceRain(now);
  float sum = 0;
  for (float mm : rainLog) sum += mm;
  // The Tempest account also knows about minutes that were missed here
  if (tempestToken[0] && cloud.time && now < cloud.time + 600 && cloud.rainHourMm > sum) sum = cloud.rainHourMm;
  return sum;
}

bool rainingNow() {
  if (rainStartMs && millis() - rainStartMs < 120000UL) return true;
  return wx.rainLastMin > 0 && millis() - lastObsMs < STALE_MS;
}

void trackHighLow() {
  if (isnan(wx.tempC)) return;
  if (isnan(today.hiC) || wx.tempC > today.hiC) today.hiC = wx.tempC;
  if (isnan(today.loC) || wx.tempC < today.loC) today.loC = wx.tempC;
}

// Fill in from the Tempest account. Runs in the main program.
void applyCloud() {
  xSemaphoreTake(alertLock, portMAX_DELAY);
  CloudReading c = cloud;
  cloudReady = false;
  xSemaphoreGive(alertLock);
  if (!c.time || c.time < today.lastObs - min(today.lastObs, (uint32_t)3600)) return;

  if (c.time > today.lastObs) {                  // WiFi missed at least one reading
    rollDay(c.time);
    if (!isnan(c.rainDayMm)) today.rainMm = c.rainDayMm;
    today.lastObs = c.time;
    wx.tempC = c.tempC;           wx.humidity = c.humidity;
    wx.pressureMb = c.pressureMb; wx.uv = c.uv;
    wx.solar = c.solar;           wx.windAvg = c.windAvg;
    wx.windGust = c.windGust;     wx.rainLastMin = c.rainMinMm;
    if (!lastWindMs || millis() - lastWindMs > WIND_MS) wx.windDir = c.windDir;
    trackHighLow();
    logPressure(c.time, wx.pressureMb);
    uint32_t now = (uint32_t)time(nullptr);
    uint32_t age = clockIsSet() && now > c.time ? now - c.time : 0;
    lastObsMs = millis() - min(age, (uint32_t)86400) * 1000UL;
    haveObs = true;
  } else if (dayKeyFor(c.time) == today.dayKey && c.rainDayMm > today.rainMm) {
    today.rainMm = c.rainDayMm;                  // rain from minutes that were missed
  }
  if (c.lastStrike > today.lastStrike) {
    today.lastStrike = c.lastStrike;
    today.strikeKm = c.strikeKm;
  }
  needSave = needDraw = true;
}

bool lightningPastHour() {
  uint32_t now = (uint32_t)time(nullptr);
  return today.lastStrike && now + 120 >= today.lastStrike && now < today.lastStrike + 3600;
}

void onObservation(JsonArrayConst o) {
  uint32_t epoch = o[0] | 0UL;
  if (epoch == 0) return;

  // With no internet time, take the time from the hub instead.
  if (!clockIsSet()) {
    struct timeval tv = {(time_t)epoch, 0};
    settimeofday(&tv, nullptr);
  }

  wx.windAvg    = num(o[2]);
  wx.windGust   = num(o[3]);
  wx.windDir    = num(o[4]);
  wx.pressureMb = num(o[6]);
  wx.tempC      = num(o[7]);
  wx.humidity   = num(o[8]);
  wx.uv         = num(o[10]);
  wx.solar      = num(o[11]);
  wx.battery    = num(o[16]);
  wx.rainLastMin = o[12] | 0.0f;

  haveObs = true;
  lastObsMs = millis();
  logHeard(epoch);
  needDraw = true;

  if (epoch <= today.lastObs) return;            // repeat: don't count rain twice
  rollDay(epoch);
  today.lastObs = epoch;
  today.rainMm += wx.rainLastMin;
  logRain(epoch, wx.rainLastMin);
  unsigned strikes = o[15] | 0U;
  today.strikes += strikes;
  advanceStrikes(epoch);
  if (strikes) {
    strikeLog[(epoch / 60) % 60] += strikes;
    if (today.lastStrike + 60 < epoch) {         // the live strike message was missed
      today.lastStrike = epoch;
      today.strikeKm = num(o[14]);
    }
  }
  trackHighLow();
  needSave = true;

  logPressure(epoch, wx.pressureMb);
  if (!lastWindMs || millis() - lastWindMs > WIND_MS) logWind(wx.windAvg, wx.windGust);
}

void handleMessage(const char* text, size_t len) {
  JsonDocument doc;
  if (deserializeJson(doc, text, len)) return;
  const char* type = doc["type"] | "";

  if (!strcmp(type, "obs_st")) {
    onObservation(doc["obs"][0]);
  } else if (!strcmp(type, "rapid_wind")) {
    wx.windNow = num(doc["ob"][1]);
    lastWindMs = millis();
    logWind(wx.windNow, wx.windNow);
    if (wx.windNow > 0) wx.windDir = num(doc["ob"][2]);
    needDraw = true;
  } else if (!strcmp(type, "evt_strike")) {
    today.lastStrike = doc["evt"][0] | 0UL;
    today.strikeKm   = num(doc["evt"][1]);
    needSave = needDraw = true;
  } else if (!strcmp(type, "evt_precip")) {
    rainStartMs = millis();
    needDraw = true;
  } else if (strcmp(type, "hub_status") && strcmp(type, "device_status")) {
    return;
  }
  lastPacketMs = millis();
  if (!hubSeen) { hubSeen = true; needDraw = true; }
}

void readPackets() {
  static char buf[1500];
  while (udp.parsePacket() > 0) {
    int n = udp.read(buf, sizeof(buf));
    if (n > 0) handleMessage(buf, n);
  }
}

// ------------------------- weather alerts ------------------------

// "2026-12-29T18:00:00-08:00" to seconds since 1970, or 0
time_t parseIsoTime(const char* t) {
  int y, mo, d, h, mi, se, oh = 0, om = 0;
  char sign = '+';
  if (!t || sscanf(t, "%d-%d-%dT%d:%d:%d%c%d:%d", &y, &mo, &d, &h, &mi, &se, &sign, &oh, &om) < 6)
    return 0;
  if (mo <= 2) { y--; mo += 12; }                       // days since 1970
  long days = 365L * y + y / 4 - y / 100 + y / 400 + (153 * (mo - 3) + 2) / 5 + d - 1 - 719468L;
  long offset = (oh * 60L + om) * 60L * (sign == '-' ? -1 : 1);
  return (time_t)days * 86400 + h * 3600L + mi * 60L + se - offset;
}

// Keep the "WHAT" part of the message if there is one, as plain one-line text
void copyAlertText(char* out, size_t n, const char* from) {
  const char* what = strstr(from, "WHAT...");
  if (what) from = what + 7;
  size_t len = 0;
  bool space = false;
  for (const char* c = from; *c && len + 2 < n; c++) {
    if (what && c[0] == '\n' && (c[1] == '*' || (c[1] == '\n' && c[2] == '*'))) break;
    if ((unsigned char)*c <= ' ') { space = len > 0; continue; }
    if ((unsigned char)*c > 126) continue;
    if (space) { out[len++] = ' '; space = false; }
    out[len++] = *c;
  }
  out[len] = 0;
}

template <typename Source>
bool readAlerts(Source& source, AlertList& list) {
  JsonDocument filter, doc;
  JsonObject want = filter["features"][0]["properties"].to<JsonObject>();
  for (const char* key : {"event", "status", "messageType", "onset", "ends", "expires", "headline", "description"})
    want[key] = true;
  filter["type"] = true;
  if (deserializeJson(doc, source, DeserializationOption::Filter(filter))) return false;
  if (strcmp(doc["type"] | "", "FeatureCollection")) return false;

  list.count = 0;
  for (JsonObjectConst f : doc["features"].as<JsonArrayConst>()) {
    JsonObjectConst a = f["properties"];
    if (strcmp(a["status"] | "", "Actual") || !strcmp(a["messageType"] | "", "Cancel")) continue;
    Alert n = {};
    strlcpy(n.event, a["event"] | "Weather alert", sizeof(n.event));
    const char* text = a["description"] | "";
    copyAlertText(n.text, sizeof(n.text), *text ? text : (a["headline"] | ""));
    n.starts = parseIsoTime(a["onset"] | "");
    n.ends = parseIsoTime(a["ends"] | (a["expires"] | ""));
    n.rank = strstr(n.event, "Warning") || strstr(n.event, "Emergency") ? 3 : strstr(n.event, "Watch") ? 2 : 1;

    bool repeat = false;
    for (int i = 0; i < list.count; i++)
      repeat |= !strcmp(list.item[i].event, n.event) && list.item[i].ends == n.ends;
    if (repeat) continue;
    // Most serious first. When full, the least serious drops off the end.
    int at = list.count;
    while (at > 0 && list.item[at - 1].rank < n.rank) at--;
    if (at >= MAX_ALERTS) continue;
    if (list.count < MAX_ALERTS) list.count++;
    for (int i = list.count - 1; i > at; i--) list.item[i] = list.item[i - 1];
    list.item[at] = n;
  }
  return true;
}

bool fetchAlerts() {
  static AlertList fresh;
  char url[96];
  snprintf(url, sizeof(url), "https://api.weather.gov/alerts/active?point=%.4f,%.4f", LATITUDE, LONGITUDE);
  WiFiClientSecure client;
  client.setInsecure();              // public data, nothing private is sent
  HTTPClient http;
  http.useHTTP10(true);              // lets the reply be read as it arrives
  http.setConnectTimeout(10000);
  http.setTimeout(10000);
  http.setUserAgent("DeskWX/1.0 (ESP32 hobby weather display)");
  if (!http.begin(client, url)) return false;
  http.addHeader("Accept", "application/geo+json");
  int code = http.GET();
  bool ok = code == 200 && readAlerts(http.getStream(), fresh);
  http.end();
  Serial.print("Weather alerts: ");
  Serial.println(ok ? "checked" : code == 200 ? "reply not understood" : "no reply from weather.gov");
  if (!ok) return false;
  fresh.checked = true;
  fresh.checkedMs = millis();
  xSemaphoreTake(alertLock, portMAX_DELAY);
  alerts = fresh;
  xSemaphoreGive(alertLock);
  needDraw = true;
  return true;
}

bool alertsOn() { return LATITUDE != 0 || LONGITUDE != 0; }

// ----------------------- Tempest account -------------------------

// The token is private, so check the server's certificate where the installed
// ESP32 package supports it. (Kept in a struct so older packages still build.)
struct Tls {
  template <typename C> static auto secure(C& c, int) -> decltype(c.useBuiltinCACertBundle(), void()) {
    c.useBuiltinCACertBundle();
  }
  template <typename C> static void secure(C& c, long) { c.setInsecure(); }
};

int cloudGet(const char* url, JsonDocument& filter, JsonDocument& doc) {
  WiFiClientSecure client;
  Tls::secure(client, 0);
  HTTPClient http;
  http.useHTTP10(true);
  http.setConnectTimeout(10000);
  http.setTimeout(10000);
  if (!http.begin(client, url)) return -1;
  int code = http.GET();
  if (code == 200 && deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter))) code = -2;
  http.end();
  return code;
}

bool fetchCloud() {
  char token[sizeof(tempestToken)], url[200];
  xSemaphoreTake(alertLock, portMAX_DELAY);
  strlcpy(token, tempestToken, sizeof(token));
  long station = stationId;
  xSemaphoreGive(alertLock);

  if (!station) {                                // look up the station once
    JsonDocument filter, doc;
    filter["stations"][0]["station_id"] = true;
    filter["stations"][0]["devices"][0]["device_type"] = true;
    snprintf(url, sizeof(url), "https://swd.weatherflow.com/swd/rest/stations?token=%s", token);
    int code = cloudGet(url, filter, doc);
    if (code == 401 || code == 403) { tokenRejected = true; needDraw = true; }
    for (JsonObjectConst st : doc["stations"].as<JsonArrayConst>()) {
      if (!station) station = st["station_id"] | 0L;
      bool tempest = false;
      for (JsonObjectConst d : st["devices"].as<JsonArrayConst>()) tempest |= !strcmp(d["device_type"] | "", "ST");
      if (tempest) { station = st["station_id"] | 0L; break; }
    }
    Serial.print("Tempest account: ");
    Serial.println(station ? "station found" : code == 200 ? "no station on this account" : "could not sign in, code");
    if (!station && code != 200) Serial.println(code);
    if (!station) return false;
    tokenRejected = false;
    xSemaphoreTake(alertLock, portMAX_DELAY);
    if (!strcmp(token, tempestToken)) stationId = station;
    xSemaphoreGive(alertLock);
  }

  JsonDocument filter, doc;
  for (const char* key : {"timestamp", "air_temperature", "relative_humidity", "station_pressure", "wind_avg",
                          "wind_gust", "wind_direction", "uv", "solar_radiation", "precip_accum_local_day",
                          "precip", "precip_accum_last_1hr",
                          "lightning_strike_last_epoch", "lightning_strike_last_distance"})
    filter["obs"][0][key] = true;
  snprintf(url, sizeof(url), "https://swd.weatherflow.com/swd/rest/observations/station/%ld?token=%s", station, token);
  int code = cloudGet(url, filter, doc);
  JsonObjectConst o = doc["obs"][0];
  CloudReading c;
  c.time = o["timestamp"] | 0UL;
  if (code != 200 || !c.time) {
    if (code == 401 || code == 403) { tokenRejected = true; needDraw = true; }
    Serial.print("Tempest account: no reading, code ");
    Serial.println(code);
    return false;
  }
  tokenRejected = false;
  c.tempC = num(o["air_temperature"]);       c.humidity = num(o["relative_humidity"]);
  c.pressureMb = num(o["station_pressure"]); c.windAvg = num(o["wind_avg"]);
  c.windGust = num(o["wind_gust"]);          c.windDir = num(o["wind_direction"]);
  c.uv = num(o["uv"]);                       c.solar = num(o["solar_radiation"]);
  c.rainDayMm = num(o["precip_accum_local_day"]);
  c.rainMinMm = o["precip"] | 0.0f;          c.rainHourMm = num(o["precip_accum_last_1hr"]);
  c.lastStrike = o["lightning_strike_last_epoch"] | 0UL;
  c.strikeKm = num(o["lightning_strike_last_distance"]);
  xSemaphoreTake(alertLock, portMAX_DELAY);
  cloud = c;
  cloudReady = true;
  xSemaphoreGive(alertLock);
  return true;
}

bool fetchForecast() {
  static Forecast fresh;
  char url[220];
  JsonDocument filter, doc;
  for (const char* key : {"day_start_local", "sunrise", "sunset", "air_temp_high", "air_temp_low",
                          "precip_probability", "precip_type", "conditions", "icon"})
    filter["forecast"]["daily"][0][key] = true;
  xSemaphoreTake(alertLock, portMAX_DELAY);
  snprintf(url, sizeof(url), "https://swd.weatherflow.com/swd/rest/better_forecast?station_id=%ld&token=%s&units_temp=c",
           stationId, tempestToken);
  xSemaphoreGive(alertLock);
  int code = cloudGet(url, filter, doc);
  fresh.count = 0;
  for (JsonObjectConst d : doc["forecast"]["daily"].as<JsonArrayConst>()) {
    if (fresh.count == MAX_DAYS) break;
    ForecastDay& f = fresh.day[fresh.count];
    f = {};
    f.start = (time_t)(d["day_start_local"] | 0UL);
    if (!f.start) continue;
    f.sunrise = (time_t)(d["sunrise"] | 0UL);
    f.sunset = (time_t)(d["sunset"] | 0UL);
    f.highC = num(d["air_temp_high"]);
    f.lowC = num(d["air_temp_low"]);
    f.chance = d["precip_probability"] | 0;
    strlcpy(f.type, d["precip_type"] | "rain", sizeof(f.type));
    strlcpy(f.conditions, d["conditions"] | "", sizeof(f.conditions));
    strlcpy(f.icon, d["icon"] | "", sizeof(f.icon));
    fresh.count++;
  }
  Serial.print("Forecast: ");
  Serial.println(fresh.count ? "updated" : "not available, code");
  if (!fresh.count) { Serial.println(code); return false; }
  fresh.checkedMs = millis();
  xSemaphoreTake(alertLock, portMAX_DELAY);
  forecast = fresh;
  xSemaphoreGive(alertLock);
  needDraw = true;
  return true;
}

// Runs beside the main program, so a slow website never blocks the Tempest data
void internetTask(void*) {
  uint32_t alertTry = 0, cloudTry = 0, alertWait = 0, cloudWait = 0;
  uint32_t forecastTry = 0, forecastWait = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(2000));
    if (WiFi.status() != WL_CONNECTED || updating) continue;
    if (alertsOn() && millis() - alertTry >= alertWait) {
      bool ok = fetchAlerts();
      alertTry = millis();
      alertWait = ok ? ALERT_CHECK_MS : ALERT_RETRY_MS;
    }
    if (!tempestToken[0]) cloudWait = forecastWait = 0;         // check right away once a token is set
    else if (millis() - cloudTry >= cloudWait) {
      bool ok = fetchCloud();
      cloudTry = millis();
      cloudWait = ok ? CLOUD_CHECK_MS : tokenRejected ? 10 * CLOUD_CHECK_MS : CLOUD_CHECK_MS;
    }
    if (tempestToken[0] && stationId && !tokenRejected && !updating && millis() - forecastTry >= forecastWait) {
      bool ok = fetchForecast();
      forecastTry = millis();
      forecastWait = ok ? FORECAST_CHECK_MS : FORECAST_CHECK_MS / 6;
    }
  }
}

void saveDay() {
  prefs.putBytes("today", &today, sizeof(today));
  prefs.putBytes("baro", &baro, sizeof(baro));
}

void startUpdates() {
  if (!updatePassword[0] || updatesOn) return;
  const esp_partition_t* spare = esp_ota_get_next_update_partition(nullptr);
  if (!spare || spare == esp_ota_get_running_partition()) {
    Serial.println("Wireless updates need Tools > Partition Scheme > Minimal SPIFFS. Upload once by USB with that.");
    return;
  }
  ArduinoOTA.setHostname("deskwx");
  ArduinoOTA.setPassword(updatePassword);
  ArduinoOTA.begin();
  updatesOn = true;
  Serial.println("Wireless updates are on. Look for deskwx under Tools > Port.");
}

void stopUpdates() {
  if (updatesOn) ArduinoOTA.end();
  updatesOn = false;
}

void setToken(const char* value, bool off) {
  bool valid = strlen(value) >= 8 && strlen(value) < sizeof(tempestToken);
  for (const char* c = value; *c; c++) valid &= isalnum((unsigned char)*c) || *c == '-' || *c == '_';
  if (!off && !valid) {
    Serial.println("That doesn't look like a token. Nothing was changed.");
    return;
  }
  xSemaphoreTake(alertLock, portMAX_DELAY);
  strlcpy(tempestToken, off ? "" : value, sizeof(tempestToken));
  stationId = 0;
  forecast.count = 0;
  cloud = CloudReading();
  xSemaphoreGive(alertLock);
  tokenRejected = false;
  needDraw = true;
  prefs.putString("token", tempestToken);
  Serial.println(off ? "Token removed." : "Token saved on the board. Checking it now...");
}

void setUpdatePassword(const char* value, bool off) {
  size_t n = strlen(value);
  if (!off && (n < 8 || n >= sizeof(updatePassword) || strchr(value, ' '))) {
    Serial.println("Use 8 to 39 characters with no spaces. Nothing was changed.");
    return;
  }
  stopUpdates();
  strlcpy(updatePassword, off ? "" : value, sizeof(updatePassword));
  prefs.putString("update", updatePassword);
  Serial.println(off ? "Wireless updates are off." : "Update password saved on the board.");
  if (WiFi.status() == WL_CONNECTED) startUpdates();
}

// Serial Monitor commands: token and update
void readSerial() {
  static char line[120];
  static size_t len = 0;
  static uint32_t lastChar = 0;
  bool done = false;
  while (Serial.available() > 0) {
    char c = Serial.read();
    lastChar = millis();
    if (c == '\n' || c == '\r') { if (len) { done = true; break; } continue; }
    if (len < sizeof(line) - 1) line[len++] = c;
  }
  if (!done && len && millis() - lastChar > 500) done = true;   // "No Line Ending" mode
  if (!done) return;
  while (len && line[len - 1] == ' ') len--;
  line[len] = 0;
  len = 0;
  bool isToken = !strncmp(line, "token ", 6), isUpdate = !strncmp(line, "update ", 7);
  if (!isToken && !isUpdate) {
    Serial.println("Commands:  token YOUR_TOKEN   or   update YOUR_PASSWORD");
    return;
  }
  const char* value = line + (isToken ? 6 : 7);
  while (*value == ' ') value++;
  bool off = !strcmp(value, "off");
  if (isToken) setToken(value, off);
  else setUpdatePassword(value, off);
}

// Copies the alerts that haven't ended yet
void currentAlerts(AlertList& out) {
  xSemaphoreTake(alertLock, portMAX_DELAY);
  out = alerts;
  xSemaphoreGive(alertLock);
  int kept = 0;
  time_t now = time(nullptr);
  for (int i = 0; i < out.count; i++)
    if (!clockIsSet() || !out.item[i].ends || out.item[i].ends > now) out.item[kept++] = out.item[i];
  out.count = kept;
}

int alertColor(int rank) { return rank == 3 ? RED : rank == 2 ? ORANGE : YELLOW; }

// -------------------------- connection ---------------------------

// Plain words for the ESP32's WiFi disconnect codes
void explainWifi(int code, const char** title, const char** tip1, const char** tip2) {
  switch (code) {
    case 0:
      *title = "Trying to connect...";
      *tip1 = "This can take a minute.";
      *tip2 = "";
      break;
    case 201: case 212:
      *title = "Network not found";
      *tip1 = "Check the exact name, and that the";
      *tip2 = "router's 2.4 GHz band is turned on.";
      break;
    case 210: case 211:
      *title = "Router security doesn't match";
      *tip1 = "Set the router's WiFi security";
      *tip2 = "to WPA2 or WPA2/WPA3.";
      break;
    case 15: case 202: case 204:
      *title = "Password not accepted";
      *tip1 = "Check capital letters, spaces and";
      *tip2 = "punctuation in the settings.";
      break;
    default:
      *title = "The router dropped the connection";
      *tip1 = "Restart the router, or move this";
      *tip2 = "display closer to it.";
  }
}

void joinWifi() {
  lastJoinMs = millis();
  WiFi.disconnect();
  delay(100);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

void closeListener() {
  stopUpdates();
  udp.stop();
  udpOpen = false;
  needDraw = true;
}

// WiFi can look connected while the hub's broadcasts have stopped arriving,
// so watch for silence and recover without needing a restart.
void keepConnected() {
  uint32_t now = millis();
  bool online = WiFi.status() == WL_CONNECTED;

  if (!online) {
    if (udpOpen) closeListener();
    if (now - lastJoinMs > 30000UL) {
      Serial.println("No WiFi, trying again");
      joinWifi();
    }
    return;
  }
  if (!udpOpen) {
    Serial.print("WiFi connected: ");
    Serial.println(WiFi.localIP());
    configTzTime(TIME_ZONE, "pool.ntp.org", "time.nist.gov");
    udpOpen = udp.begin(TEMPEST_PORT);
    lastReopenMs = now;
    startUpdates();
    needDraw = true;
    return;
  }
  uint32_t quiet = now - lastPacketMs;
  if (quiet > REJOIN_MS && now - lastJoinMs > REJOIN_MS) {
    Serial.println("Hub is silent, rejoining WiFi");
    closeListener();
    joinWifi();
  } else if (quiet > SILENT_MS && now - lastReopenMs > SILENT_MS) {
    Serial.println("Hub is silent, reopening the listener");
    udp.stop();
    udpOpen = udp.begin(TEMPEST_PORT);
    lastReopenMs = now;
  }
}

// ---------------------------- drawing ----------------------------

// Live wind if we have it, then the last minute's average, otherwise nothing
float currentWind() {
  uint32_t now = millis();
  if (lastWindMs && now - lastWindMs < WIND_MS) return wx.windNow;
  if (now - lastObsMs < STALE_MS) return wx.windAvg;
  return NAN;
}

// Fills in a warning and its color. Returns false when all is well.
bool warning(char* s, size_t n, int* color) {
  uint32_t now = millis(), age = now - lastObsMs;
  unsigned long minutes = age / 60000UL;
  *color = RED;
  if (WiFi.status() != WL_CONNECTED) snprintf(s, n, "No WiFi");
  else if (age <= STALE_MS) return false;
  else if (page == PAGE_WIND && now - lastWindMs < WIND_MS) return false;   // wind is live
  else if (now - lastPacketMs > WIND_MS) snprintf(s, n, "No data %lu min", minutes);
  else {                             // hub is talking, but no full reading lately
    snprintf(s, n, "%s %lu min old", page == PAGE_STORM ? "Baro" : page >= PAGE_ALERTS ? "Tempest" : "Temp", minutes);
    *color = ORANGE;
  }
  return true;
}

// Compares now with 3 hours ago: 1 rising, -1 falling, 0 steady, 2 not known yet
int pressureTrend() {
  uint16_t now = baro.tenthMb[baro.slot % BARO_SLOTS];
  for (uint32_t back = 36; now && back <= 38 && back < baro.slot; back++) {
    uint16_t then = baro.tenthMb[(baro.slot - back) % BARO_SLOTS];
    if (then) return now >= then + 10 ? 1 : now + 10 <= then ? -1 : 0;
  }
  return 2;
}

void drawTile(int col, int row, const char* label, const char* value,
              const char* note, int color) {
  int x = 2 + col * 106, y = 148 + row * 46;
  canvas.fillRoundRect(x, y, 104, 44, 5, (int)CARD);
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setFont(&fonts::DejaVu9);
  canvas.setTextColor((int)DIM);
  canvas.drawString(label, x + 7, y + 5);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(color);
  canvas.drawString(value, x + 6, y + 19);
  int noteX = x + 10 + canvas.textWidth(value);
  canvas.setFont(&fonts::DejaVu9);
  canvas.setTextColor((int)DIM);
  if (noteX + canvas.textWidth(note) <= x + 102) {
    canvas.drawString(note, noteX, y + 27);
  } else {                                       // no room: use the label row
    canvas.setTextDatum(textdatum_t::top_right);
    canvas.drawString(note, x + 101, y + 5);
  }
}

// WiFi signal: 4 bars is strong, 1 is weak
void drawSignal(int x) {
  int bars = 0;
  if (WiFi.status() == WL_CONNECTED) {
    int rssi = WiFi.RSSI();
    bars = rssi >= -60 ? 4 : rssi >= -67 ? 3 : rssi >= -75 ? 2 : 1;
  }
  int color = bars >= 3 ? GREEN : bars == 2 ? YELLOW : RED;
  for (int i = 0; i < 4; i++) {
    int h = 4 + i * 3;
    canvas.fillRect(x + i * 4, 18 - h, 3, h, i < bars ? color : (int)LINE_C);
  }
}

// Clock, signal bars, then the date or a page title, with status on the right
void drawHeader(const char* title) {
  char s[40];
  int x = 6;
  canvas.setFont(&fonts::DejaVu12);
  canvas.setTextColor((int)TEXT);
  canvas.setTextDatum(textdatum_t::top_left);
  time_t now = time(nullptr);
  struct tm lt;
  localtime_r(&now, &lt);
  if (clockIsSet()) {
    strftime(s, sizeof(s), USE_METRIC ? "%H:%M" : "%I:%M %p", &lt);
    const char* clock = s[0] == '0' && !USE_METRIC ? s + 1 : s;
    canvas.drawString(clock, x, 6);
    x += canvas.textWidth(clock) + 7;
  }
  drawSignal(x);
  x += 24;
  if (title) {
    canvas.drawString(title, x, 6);
  } else if (clockIsSet()) {
    strftime(s, sizeof(s), USE_METRIC ? "%a %d %b" : "%a %b %d", &lt);
    canvas.drawString(s, x, 6);
  }

  int color = DIM;
  if (!warning(s, sizeof(s), &color)) {
    char v[12];
    fmt(v, sizeof(v), wx.battery, 2);
    snprintf(s, sizeof(s), title ? "" : "Battery %s V", v);
    color = DIM;
    int heard = percentHeard();
    if (!title && tokenRejected) {
      snprintf(s, sizeof(s), "Token rejected");
      color = ORANGE;
    } else if (!title && !tempestToken[0] && heard >= 0 && heard < 80) {
      snprintf(s, sizeof(s), "Received %d%%", heard);   // of the past hour's readings
      color = YELLOW;
    }
  }
  canvas.setTextDatum(textdatum_t::top_right);
  canvas.setTextColor(color);
  canvas.drawString(s, 315, 6);

  // The line under the clock lights up on every page while an alert is active
  static AlertList list;
  currentAlerts(list);
  if (list.count) canvas.fillRect(0, 23, 320, 3, alertColor(list.item[0].rank));
  else canvas.drawFastHLine(0, 24, 320, (int)LINE_C);
}

void drawTemperature() {
  char s[40], a[12], b[12];
  float t = showTemp(wx.tempC);
  fmt(s, sizeof(s), t, (t >= 99.95f || t <= -9.95f) ? 0 : 1);
  canvas.setFont(&fonts::DejaVu56);
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setTextColor((int)TEXT);
  canvas.drawString(s, 6, 34);
  int x = 6 + canvas.textWidth(s) + 8;
  canvas.drawCircle(x, 44, 4, (int)TEXT);
  canvas.drawCircle(x, 44, 3, (int)TEXT);
  canvas.setFont(&fonts::DejaVu18);
  canvas.drawString(USE_METRIC ? "C" : "F", x + 7, 38);

  fmt(a, sizeof(a), showTemp(feelsLikeC(wx.tempC, wx.humidity, wx.windAvg)), 0);
  snprintf(s, sizeof(s), "Feels like %s", a);
  canvas.setFont(&fonts::DejaVu12);
  canvas.setTextColor((int)DIM);
  canvas.drawString(s, 8, 98);

  fmt(a, sizeof(a), showTemp(today.hiC), 0);
  fmt(b, sizeof(b), showTemp(today.loC), 0);
  snprintf(s, sizeof(s), "High %s", a);
  canvas.setTextColor((int)ORANGE);
  canvas.drawString(s, 8, 119);
  snprintf(s, sizeof(s), "Low %s", b);
  canvas.setTextColor((int)BLUE);
  canvas.drawString(s, 82, 119);
}

void drawWind() {
  const float wind = currentWind();
  const int cx = 256, cy = 84, r = 46;
  char s[24], g[12];
  canvas.drawCircle(cx, cy, r, (int)LINE_C);
  canvas.drawCircle(cx, cy, r - 1, (int)LINE_C);
  for (int d = 0; d < 360; d += 30) {
    float a = d * DEG_TO_RAD;
    canvas.drawLine(cx + sinf(a) * (r - 5), cy - cosf(a) * (r - 5),
                    cx + sinf(a) * r, cy - cosf(a) * r, (int)DIM);
  }
  canvas.setFont(&fonts::DejaVu9);
  canvas.setTextColor((int)DIM);
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.drawString("N", cx, cy - r - 7);
  canvas.drawString("S", cx, cy + r + 8);
  canvas.drawString("E", cx + r + 9, cy);
  canvas.drawString("W", cx - r - 9, cy);

  // The pointer sits on the side the wind is coming from
  if (!isnan(wx.windDir) && wind > 0) {
    float a = wx.windDir * DEG_TO_RAD, w = 0.17f;
    canvas.fillTriangle(cx + sinf(a) * (r - 16), cy - cosf(a) * (r - 16),
                        cx + sinf(a - w) * (r + 2), cy - cosf(a - w) * (r + 2),
                        cx + sinf(a + w) * (r + 2), cy - cosf(a + w) * (r + 2), (int)CYAN);
  }

  fmt(s, sizeof(s), showWind(currentWind()), 0);
  canvas.setFont(&fonts::FreeSansBold18pt7b);
  canvas.setTextColor((int)TEXT);
  canvas.drawString(s, cx, cy - 6);
  canvas.setFont(&fonts::DejaVu9);
  canvas.setTextColor((int)DIM);
  canvas.drawString(USE_METRIC ? "km/h" : "mph", cx, cy + 14);

  canvas.setFont(&fonts::DejaVu12);
  canvas.setTextColor((int)CYAN);
  canvas.setTextDatum(textdatum_t::top_right);
  canvas.drawString(isnan(wind) ? "--" : wind > 0 ? compassName(wx.windDir) : "Calm", 316, 28);
  fmt(g, sizeof(g), showWind(fmaxf(wx.windGust, wind)), 0);
  snprintf(s, sizeof(s), "Gust %s", g);
  canvas.setFont(&fonts::DejaVu9);
  canvas.setTextColor((int)DIM);
  canvas.drawString(s, 316, 133);
}

void drawTiles() {
  char v[16], n[24], t[12];

  fmt(v, sizeof(v), wx.humidity, 0);
  if (!isnan(wx.humidity)) strcat(v, "%");
  fmt(t, sizeof(t), showTemp(dewPointC(wx.tempC, wx.humidity)), 0);
  snprintf(n, sizeof(n), "dew %s", t);
  drawTile(0, 0, "HUMIDITY", v, n, TEXT);

  float p = seaLevelMb(wx.pressureMb);
  fmt(v, sizeof(v), USE_METRIC ? p : p * 0.02953f, USE_METRIC ? 0 : 2);
  int d = pressureTrend();
  const char* trend = d == 1 ? "up" : d == -1 ? "down" : d == 0 ? "flat" : "";
  drawTile(1, 0, "PRESSURE", v, trend[0] ? trend : (USE_METRIC ? "mb" : "inHg"), TEXT);

  fmt(v, sizeof(v), USE_METRIC ? today.rainMm : today.rainMm / 25.4f, USE_METRIC ? 1 : 2);
  drawTile(2, 0, rainingNow() ? "RAINING NOW" : "RAIN TODAY", v,
           USE_METRIC ? "mm" : "in", today.rainMm > 0 ? BLUE : TEXT);

  fmt(v, sizeof(v), wx.uv, wx.uv >= 9.95f ? 0 : 1);
  float u = isnan(wx.uv) ? 0 : wx.uv;
  drawTile(0, 1, "UV INDEX", v,
           u < 3 ? "low" : u < 6 ? "moderate" : u < 8 ? "high" : u < 11 ? "very high" : "extreme",
           u < 3 ? GREEN : u < 6 ? YELLOW : u < 8 ? ORANGE : RED);

  fmt(v, sizeof(v), wx.solar, 0);
  drawTile(1, 1, "SUNLIGHT", v, "W/m2", TEXT);

  snprintf(v, sizeof(v), "%lu", (unsigned long)today.strikes);
  uint32_t now = (uint32_t)time(nullptr);
  bool recent = lightningPastHour();
  char label[24] = "LIGHTNING";
  if (recent && !isnan(today.strikeKm)) {
    fmt(t, sizeof(t), USE_METRIC ? today.strikeKm : today.strikeKm * 0.621371f, 0);
    snprintf(label, sizeof(label), "STRIKE %s %s", t, USE_METRIC ? "KM" : "MI");
    snprintf(n, sizeof(n), "%lum ago", (unsigned long)(now > today.lastStrike ? (now - today.lastStrike) / 60 : 0));
  } else {
    snprintf(n, sizeof(n), "today");
  }
  drawTile(2, 1, label, v, n, recent ? YELLOW : TEXT);
}

// ----------------------------- Wind page -------------------------

void drawWindPage() {
  const int cx = 160, cy = 133, r = 88;
  const float wind = currentWind();
  char s[16];
  for (int i = 0; i < 3; i++) canvas.drawCircle(cx, cy, r - i, (int)LINE_C);
  for (int d = 0; d < 360; d += 15) {
    float a = d * DEG_TO_RAD;
    int len = d % 90 == 0 ? 12 : d % 45 == 0 ? 9 : 5;
    canvas.drawLine(cx + sinf(a) * (r - len), cy - cosf(a) * (r - len),
                    cx + sinf(a) * (r - 3), cy - cosf(a) * (r - 3), (int)DIM);
  }
  canvas.setFont(&fonts::DejaVu12);
  canvas.setTextColor((int)DIM);
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.drawString("N", cx, cy - r - 9);
  canvas.drawString("S", cx, cy + r + 10);
  canvas.drawString("E", cx + r + 12, cy);
  canvas.drawString("W", cx - r - 12, cy);

  // The pointer sits on the side the wind is coming from
  if (!isnan(wx.windDir) && wind > 0) {
    float a = wx.windDir * DEG_TO_RAD, w = 0.15f;
    canvas.fillTriangle(cx + sinf(a) * (r - 24), cy - cosf(a) * (r - 24),
                        cx + sinf(a - w) * (r + 2), cy - cosf(a - w) * (r + 2),
                        cx + sinf(a + w) * (r + 2), cy - cosf(a + w) * (r + 2), (int)CYAN);
  }

  fmt(s, sizeof(s), showWind(wind), 0);
  canvas.setFont(&fonts::DejaVu72);
  if (strlen(s) > 2) canvas.setFont(&fonts::DejaVu56);
  canvas.setTextColor((int)TEXT);
  canvas.drawString(s, cx, cy - 8);
  canvas.setFont(&fonts::DejaVu18);
  canvas.setTextColor((int)DIM);
  canvas.drawString(USE_METRIC ? "km/h" : "mph", cx, cy + 40);

  canvas.setFont(&fonts::DejaVu24);
  canvas.setTextColor((int)CYAN);
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.drawString(isnan(wind) ? "--" : wind > 0 ? compassName(wx.windDir) : "Calm", 8, 36);
}

// ------------------------- Storm Stats page ----------------------

void smallText(const char* text, int x, int y, int color, textdatum_t datum) {
  canvas.setFont(&fonts::DejaVu9);
  canvas.setTextColor(color);
  canvas.setTextDatum(datum);
  canvas.drawString(text, x, y);
}

// Joins neighboring points, and leaves a gap where readings are missing.
// v holds n values from oldest to newest, NAN where missing.
void plotLine(const float* v, int n, int maxGap, int x, int y, int w, int h,
              float lo, float hi, int color, bool thick) {
  int last = -1, lastX = 0, lastY = 0;
  for (int i = 0; i < n; i++) {
    if (isnan(v[i])) continue;
    int px = x + i * (w - 1) / (n - 1);
    int py = y + h - 1 - (int)lroundf((v[i] - lo) / (hi - lo) * (h - 1));
    bool join = last >= 0 && i - last <= maxGap;
    if (!join) { lastX = px; lastY = py; }
    canvas.drawLine(lastX, lastY, px, py, color);
    if (thick) canvas.drawLine(lastX, lastY - 1, px, py - 1, color);
    last = i; lastX = px; lastY = py;
  }
}

void drawWindPanel() {
  char s[24], g[12];
  float wind = currentWind();
  canvas.fillRoundRect(2, 28, 104, 92, 5, (int)CARD);
  smallText("WIND", 9, 34, DIM, textdatum_t::top_left);
  smallText(isnan(wind) ? "--" : wind > 0 ? compassName(wx.windDir) : "Calm",
            99, 34, CYAN, textdatum_t::top_right);

  // Small live compass: the pointer sits on the side the wind comes from
  const int cx = 54, cy = 77, r = 26;
  canvas.drawCircle(cx, cy, r, (int)LINE_C);
  canvas.drawCircle(cx, cy, r - 1, (int)LINE_C);
  for (int d = 0; d < 360; d += 45) {
    float a = d * DEG_TO_RAD;
    canvas.drawLine(cx + sinf(a) * (r - 4), cy - cosf(a) * (r - 4),
                    cx + sinf(a) * r, cy - cosf(a) * r, (int)DIM);
  }
  smallText("N", cx, cy - r - 7, DIM, textdatum_t::middle_center);
  if (!isnan(wx.windDir) && wind > 0) {
    float a = wx.windDir * DEG_TO_RAD, w = 0.24f;
    canvas.fillTriangle(cx + sinf(a) * (r - 8), cy - cosf(a) * (r - 8),
                        cx + sinf(a - w) * (r + 1), cy - cosf(a - w) * (r + 1),
                        cx + sinf(a + w) * (r + 1), cy - cosf(a + w) * (r + 1), (int)CYAN);
  }
  fmt(s, sizeof(s), showWind(wind), 0);
  if (strlen(s) > 2) canvas.setFont(&fonts::FreeSansBold9pt7b);
  else canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor((int)TEXT);
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.drawString(s, cx, cy - 6);
  smallText(USE_METRIC ? "km/h" : "mph", cx, cy + 8, DIM, textdatum_t::middle_center);

  float top = NAN;                              // strongest wind on the graph
  advanceWind();
  for (float v : windPeak) top = fmaxf(top, v);
  fmt(g, sizeof(g), showWind(top), 0);
  snprintf(s, sizeof(s), "30 min peak %s", g);
  smallText(s, 54, 108, DIM, textdatum_t::top_center);
}

void drawWindGraph() {
  static float mean[WIND_SLOTS], peak[WIND_SLOTS];
  char s[12];
  canvas.fillRoundRect(108, 28, 210, 92, 5, (int)CARD);
  smallText("WIND SPEED, 30 MIN", 115, 34, DIM, textdatum_t::top_left);

  advanceWind();
  float top = 0;
  int points = 0;
  for (int i = 0; i < WIND_SLOTS; i++) {        // oldest first
    int k = (windSlot + 1 + i) % WIND_SLOTS;
    mean[i] = showWind(windMean[k]);
    peak[i] = showWind(windPeak[k]);
    if (!isnan(peak[i])) { points++; top = fmaxf(top, peak[i]); }
  }
  int step = top <= 10 ? 5 : top <= 20 ? 10 : top <= 40 ? 20 : top <= 80 ? 40 : top <= 100 ? 50 : 100;
  const int x = 134, y = 50, w = 178, h = 54;
  for (int i = 0; i <= 2; i++) {
    int gy = y + h - 1 - i * (h - 1) / 2;
    canvas.drawFastHLine(x, gy, w, (int)LINE_C);
    snprintf(s, sizeof(s), "%d", i * step);
    smallText(s, x - 4, gy, DIM, textdatum_t::middle_right);
  }
  smallText("30 min ago", x, 108, DIM, textdatum_t::top_left);
  smallText("now", x + w, 108, DIM, textdatum_t::top_right);
  if (points < 2) {
    smallText("Collecting data", x + w / 2, y + 15, DIM, textdatum_t::middle_center);
    return;
  }
  plotLine(peak, WIND_SLOTS, 12, x, y, w, h, 0, step * 2, BLUE, false);
  plotLine(mean, WIND_SLOTS, 12, x, y, w, h, 0, step * 2, CYAN, true);
}

void drawBolt(int cx, int top, bool lit) {
  // Two overlapping triangles make the bolt
  int fill = lit ? YELLOW : LINE_C;
  if (lit) {                                    // short rays around a lit bolt
    static const int8_t ray[6][4] = {{-24,8,-31,4},{-27,24,-35,24},{-24,40,-31,44},
                                     {24,8,31,4},{27,24,35,24},{24,40,31,44}};
    for (auto& v : ray)
      for (int k = 0; k < 2; k++)
        canvas.drawLine(cx + v[0], top + v[1] + k, cx + v[2], top + v[3] + k, (int)ORANGE);
  }
  canvas.fillTriangle(cx + 8, top, cx - 16, top + 28, cx + 4, top + 28, fill);
  canvas.fillTriangle(cx - 8, top + 48, cx + 16, top + 20, cx - 4, top + 20, fill);
}

void drawLightningPanel() {
  char s[28], d[12];
  bool lit = lightningPastHour();
  canvas.fillRoundRect(2, 122, 104, 92, 5, (int)CARD);
  smallText("LIGHTNING", 9, 127, lit ? YELLOW : DIM, textdatum_t::top_left);
  drawBolt(54, 140, lit);
  if (!lit) {
    smallText("None in the", 54, 191, DIM, textdatum_t::top_center);
    smallText("past hour", 54, 202, DIM, textdatum_t::top_center);
    return;
  }
  uint32_t now = (uint32_t)time(nullptr);
  unsigned long ago = now > today.lastStrike ? (now - today.lastStrike) / 60 : 0;
  fmt(d, sizeof(d), USE_METRIC ? today.strikeKm : today.strikeKm * 0.621371f, 0);
  snprintf(s, sizeof(s), "%s %s, %lum ago", d, USE_METRIC ? "km" : "mi", ago);
  smallText(s, 54, 191, TEXT, textdatum_t::top_center);
  int count = strikesPastHour();
  if (count) {
    snprintf(s, sizeof(s), "%d past hour", count);
    smallText(s, 54, 202, DIM, textdatum_t::top_center);
  }
}

void drawBarometer() {
  static float v[BARO_SLOTS];
  char s[24], n[12];
  const float unit = USE_METRIC ? 1.0f : 0.02953f;
  const int places = USE_METRIC ? 0 : 2;
  canvas.fillRoundRect(108, 122, 210, 92, 5, (int)CARD);
  smallText("BAROMETER, 12 HR", 115, 127, DIM, textdatum_t::top_left);

  // Line the graph up with the present, so missing hours show as a gap
  uint32_t end = clockIsSet() ? (uint32_t)time(nullptr) / 300 : baro.slot;
  if (end < baro.slot) end = baro.slot;
  float lo = 1e9, hi = -1e9;
  int points = 0;
  for (int i = 0; i < BARO_SLOTS; i++) {
    uint32_t slot = end - (BARO_SLOTS - 1) + i;
    bool have = slot <= baro.slot && baro.slot - slot < (uint32_t)BARO_SLOTS;
    uint16_t raw = have ? baro.tenthMb[slot % BARO_SLOTS] : 0;
    v[i] = raw ? seaLevelMb(raw / 10.0f) * unit : NAN;
    if (raw) { points++; lo = fminf(lo, v[i]); hi = fmaxf(hi, v[i]); }
  }

  fmt(n, sizeof(n), seaLevelMb(wx.pressureMb) * unit, places);
  int d = pressureTrend();
  snprintf(s, sizeof(s), "%s%s", n, d == 1 ? " rising" : d == -1 ? " falling" : d == 0 ? " steady" : "");
  smallText(s, 312, 127, d == -1 ? ORANGE : TEXT, textdatum_t::top_right);

  const int x = 146, y = 144, w = 166, h = 54;
  smallText("12 hr ago", x, 202, DIM, textdatum_t::top_left);
  smallText("now", x + w, 202, DIM, textdatum_t::top_right);
  if (points < 2) {
    canvas.drawFastHLine(x, y + h - 1, w, (int)LINE_C);
    smallText("Collecting data", x + w / 2, y + 28, DIM, textdatum_t::middle_center);
    return;
  }
  float room = (USE_METRIC ? 4.0f : 0.12f) - (hi - lo);   // keep tiny wiggles small
  if (room > 0) { lo -= room / 2; hi += room / 2; }
  for (int i = 0; i <= 2; i++) {
    int gy = y + h - 1 - i * (h - 1) / 2;
    canvas.drawFastHLine(x, gy, w, (int)LINE_C);
    fmt(n, sizeof(n), lo + (hi - lo) * i / 2, places);
    smallText(n, x - 4, gy, DIM, textdatum_t::middle_right);
  }
  plotLine(v, BARO_SLOTS, 3, x, y, w, h, lo, hi, GREEN, true);
}

void drawRainStrip() {
  char s[32], v[12];
  const float unit = USE_METRIC ? 1.0f : 1 / 25.4f;
  const int places = USE_METRIC ? 1 : 2;
  const char* name = USE_METRIC ? "mm" : "in";
  bool wet = rainingNow();
  bool fresh = millis() - lastObsMs < STALE_MS;
  canvas.fillRoundRect(2, 216, 316, 22, 5, (int)CARD);
  fmt(v, sizeof(v), fresh ? wx.rainLastMin * 60 * unit : NAN, places);
  snprintf(s, sizeof(s), "Rain %s %s/hr", v, name);
  smallText(s, 9, 227, wet ? BLUE : DIM, textdatum_t::middle_left);
  float hour = rainPastHour();
  fmt(v, sizeof(v), hour * unit, places);
  snprintf(s, sizeof(s), "Past hour %s", v);
  smallText(s, 168, 227, hour > 0 ? TEXT : DIM, textdatum_t::middle_center);
  fmt(v, sizeof(v), today.rainMm * unit, places);
  snprintf(s, sizeof(s), "Today %s %s", v, name);
  smallText(s, 311, 227, today.rainMm > 0 ? TEXT : DIM, textdatum_t::middle_right);
}

void drawStormStats() {
  drawWindPanel();
  drawWindGraph();
  drawLightningPanel();
  drawBarometer();
  drawRainStrip();
}

// ------------------------ Weather Alerts page --------------------

// Draws wrapped text and returns the y just below it. Ends with "..." if cut.
int drawWrapped(const char* text, int x, int y, int w, int lineH, int maxLines) {
  char line[80];
  while (*text && maxLines-- > 0) {
    int fits = 0;
    for (int i = 1; i < (int)sizeof(line) - 4; i++) {   // longest run of whole words
      if (text[i] != ' ' && text[i] != 0) continue;
      memcpy(line, text, i);
      line[i] = 0;
      if (canvas.textWidth(line) > w) break;
      fits = i;
      if (!text[i]) break;
    }
    if (!fits) fits = strnlen(text, 12);                // one very long word
    memcpy(line, text, fits);
    line[fits] = 0;
    text += fits;
    while (*text == ' ') text++;
    if (*text && maxLines == 0) {
      while (fits && (canvas.textWidth(line) > w - 12 || line[fits - 1] == ' ')) line[--fits] = 0;
      strcat(line, "...");
    }
    canvas.drawString(line, x, y);
    y += lineH;
  }
  return y;
}

void alertTime(char* out, size_t n, time_t t) {
  char s[24];
  struct tm lt;
  localtime_r(&t, &lt);
  strftime(s, sizeof(s), USE_METRIC ? "%a %H:%M" : "%a %I:%M %p", &lt);
  if (!USE_METRIC && s[4] == '0') memmove(s + 4, s + 5, strlen(s + 5) + 1);
  strlcpy(out, s, n);
}

void drawAlertCard(const Alert& a, int y, int h) {
  char s[64], t[24];
  canvas.fillRoundRect(2, y, 316, h, 5, (int)CARD);
  canvas.fillRect(2, y + 5, 5, h - 10, alertColor(a.rank));
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setTextColor(alertColor(a.rank));
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  if (h < 90 || canvas.textWidth(a.event) > 298) canvas.setFont(&fonts::FreeSansBold9pt7b);
  if (canvas.textWidth(a.event) > 298) canvas.setFont(&fonts::DejaVu12);
  canvas.drawString(a.event, 14, y + 7);
  int ty = y + (h < 90 ? 25 : 32);

  s[0] = 0;
  if (a.starts && clockIsSet() && a.starts > time(nullptr)) {
    alertTime(t, sizeof(t), a.starts);
    snprintf(s, sizeof(s), "Starts %s", t);
  }
  if (a.ends) {
    alertTime(t, sizeof(t), a.ends);
    size_t used = strlen(s);
    snprintf(s + used, sizeof(s) - used, used ? ", ends %s" : "Until %s", t);
  }
  canvas.setFont(&fonts::DejaVu12);
  canvas.setTextColor((int)TEXT);
  canvas.drawString(s, 14, ty);
  ty += 18;
  bool small = h < 90;
  if (small) canvas.setFont(&fonts::DejaVu9);
  int lineH = small ? 12 : 16;
  canvas.setTextColor((int)DIM);
  drawWrapped(a.text, 14, ty, 296, lineH, (y + h - 3 - ty) / lineH);
}

void drawAlerts() {
  static AlertList list;
  char s[48];
  currentAlerts(list);
  uint32_t age = millis() - list.checkedMs;
  bool old = !list.checked || age > ALERT_OLD_MS;

  if (list.count) {
    int shown = min(list.count, 3);
    int foot = old || list.count > 3 ? 14 : 0;
    int h = (212 - foot) / shown;
    for (int i = 0; i < shown; i++) drawAlertCard(list.item[i], 28 + i * h, h - 3);
    if (old) snprintf(s, sizeof(s), "Can't reach weather.gov. Checked %lu min ago", (unsigned long)(age / 60000UL));
    else snprintf(s, sizeof(s), "+%d more", list.count - shown);
    if (foot) smallText(s, 160, 228, old ? ORANGE : DIM, textdatum_t::top_center);
    return;
  }

  const char *title, *note;
  int color = DIM;
  if (!alertsOn())        { title = "Alerts are off";   note = "Add your latitude and longitude in the settings"; }
  else if (!list.checked) { title = "Checking...";      note = "Waiting for the National Weather Service"; }
  else if (old) {
    title = "Alerts unknown";
    snprintf(s, sizeof(s), "Can't reach weather.gov. Checked %lu min ago", (unsigned long)(age / 60000UL));
    note = s;
    color = ORANGE;
  } else {
    title = "No active alerts";
    if (age < 60000UL) snprintf(s, sizeof(s), "Checked just now");
    else snprintf(s, sizeof(s), "Checked %lu min ago", (unsigned long)(age / 60000UL));
    note = s;
    color = GREEN;
    for (int i = -2; i <= 2; i++) {                    // check mark
      canvas.drawLine(140, 92 + i, 154, 106 + i, (int)GREEN);
      canvas.drawLine(154, 106 + i, 182, 76 + i, (int)GREEN);
    }
  }
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(color == DIM ? (int)TEXT : color);
  canvas.drawString(title, 160, 140);
  smallText(note, 160, 166, DIM, textdatum_t::middle_center);
  smallText("National Weather Service", 160, 226, DIM, textdatum_t::middle_center);
}

// --------------------------- Forecast page -----------------------

void drawSun(float x, float y, float s) {
  canvas.fillCircle(x, y, 6 * s, (int)YELLOW);
  for (int d = 0; d < 360; d += 45) {
    float a = d * DEG_TO_RAD;
    for (int k = 0; k < (s > 1.5f ? 3 : 1); k++)
      canvas.drawLine(x + sinf(a) * 8 * s + k, y - cosf(a) * 8 * s, x + sinf(a) * 11 * s + k, y - cosf(a) * 11 * s, (int)YELLOW);
  }
}

void drawCloud(float x, float y, float s, int color) {
  canvas.fillCircle(x - 7 * s, y + 2 * s, 5 * s, color);
  canvas.fillCircle(x, y - 2 * s, 7 * s, color);
  canvas.fillCircle(x + 8 * s, y + 2 * s, 5 * s, color);
  canvas.fillRect(x - 7 * s, y + 2 * s, 15 * s, 5 * s + 1, color);
}

// name is a Tempest icon name, such as "possibly-rainy-day"
void drawWeatherIcon(const char* name, float x, float y, float s) {
  auto has = [name](const char* part) { return strstr(name, part) != nullptr; };
  if (has("clear")) { drawSun(x, y, s * 1.2f); return; }
  if (has("wind")) {
    for (int i = 0; i < 3; i++)
      canvas.fillRoundRect(x - 13 * s + i * 4 * s, y - 8 * s + i * 7 * s, (i == 1 ? 24 : 18) * s, 2.5f * s, 1, (int)CYAN);
    return;
  }
  if (has("fog")) {
    for (int i = 0; i < 4; i++)
      canvas.fillRoundRect(x - (i % 2 ? 9 : 13) * s, y - 9 * s + i * 6 * s, 22 * s, 2.5f * s, 1, (int)DIM);
    return;
  }
  bool falling = has("rain") || has("snow") || has("sleet") || has("thunder");
  float cy = falling ? y - 4 * s : y + s;
  if (has("partly") || has("possibly")) drawSun(x + 7 * s, cy - 6 * s, s * 0.8f);
  drawCloud(x, cy, s, falling || !has("partly") ? DIM : TEXT);
  if (has("thunder")) {
    canvas.fillTriangle(x + 3 * s, cy + 5 * s, x - 5 * s, cy + 14 * s, x + s, cy + 13 * s, (int)YELLOW);
    canvas.fillTriangle(x - 3 * s, cy + 20 * s, x + 5 * s, cy + 11 * s, x - s, cy + 12 * s, (int)YELLOW);
  } else if (falling) {
    for (int i = -1; i <= 1; i++) {
      bool flake = has("snow") || (has("sleet") && i == 0);
      float px = x + i * 7 * s;
      if (flake) canvas.fillCircle(px, cy + 13 * s, 1.7f * s, (int)TEXT);
      else for (int k = 0; k < (s > 1.5f ? 3 : 2); k++)
        canvas.drawLine(px + s + k, cy + 10 * s, px - s + k, cy + 16 * s, (int)BLUE);
    }
  }
}

void clockTime(char* out, size_t n, time_t t) {
  char s[16];
  struct tm lt;
  localtime_r(&t, &lt);
  strftime(s, sizeof(s), USE_METRIC ? "%H:%M" : "%I:%M %p", &lt);
  strlcpy(out, s[0] == '0' && !USE_METRIC ? s + 1 : s, n);
}

void drawForecast() {
  static Forecast f;
  char s[64], a[16], b[16];
  xSemaphoreTake(alertLock, portMAX_DELAY);
  f = forecast;
  xSemaphoreGive(alertLock);

  int first = 0;                                 // skip days that are over
  while (first < f.count && clockIsSet() && f.day[first].start + 86400 <= time(nullptr)) first++;
  uint32_t age = millis() - f.checkedMs;
  if (first >= f.count) {
    canvas.setTextDatum(textdatum_t::middle_center);
    canvas.setFont(&fonts::FreeSansBold12pt7b);
    canvas.setTextColor((int)TEXT);
    canvas.drawString(!tempestToken[0] ? "Not set up yet" : tokenRejected ? "Token rejected" : "Getting the forecast...", 160, 120);
    smallText(!tempestToken[0] || tokenRejected ? "Add your Tempest token in the Serial Monitor" : "This can take a minute",
              160, 148, DIM, textdatum_t::middle_center);
    return;
  }

  const ForecastDay& t = f.day[first];
  canvas.fillRoundRect(2, 28, 316, 118, 5, (int)CARD);
  drawWeatherIcon(t.icon, 52, 86, 2.5f);
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setTextColor((int)TEXT);
  canvas.setFont(&fonts::DejaVu18);
  if (canvas.textWidth(t.conditions) > 208) canvas.setFont(&fonts::DejaVu12);
  canvas.drawString(t.conditions, 104, 37);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  fmt(a, sizeof(a), showTemp(t.highC), 0);
  snprintf(s, sizeof(s), "High %s", a);
  canvas.setTextColor((int)ORANGE);
  canvas.drawString(s, 104, 64);
  fmt(a, sizeof(a), showTemp(t.lowC), 0);
  snprintf(s, sizeof(s), "Low %s", a);
  canvas.setTextColor((int)BLUE);
  canvas.drawString(s, 212, 64);
  canvas.setFont(&fonts::DejaVu12);
  canvas.setTextColor(t.chance >= 30 ? (int)CYAN : (int)DIM);
  snprintf(s, sizeof(s), "Chance of %s: %d%%", t.type, t.chance);
  canvas.drawString(s, 104, 96);
  if (age > FORECAST_OLD_MS) {
    snprintf(s, sizeof(s), "Forecast is %lu hours old", (unsigned long)(age / 3600000UL));
    smallText(s, 104, 122, ORANGE, textdatum_t::top_left);
  } else if (t.sunrise && t.sunset) {
    clockTime(a, sizeof(a), t.sunrise);
    clockTime(b, sizeof(b), t.sunset);
    snprintf(s, sizeof(s), "Sunrise %s, sunset %s", a, b);
    smallText(s, 104, 122, DIM, textdatum_t::top_left);
  }

  for (int i = 0; i < 4 && first + 1 + i < f.count; i++) {
    const ForecastDay& d = f.day[first + 1 + i];
    int x = 2 + i * 80, mid = x + 38;
    canvas.fillRoundRect(x, 150, 76, 88, 5, (int)CARD);
    time_t noon = d.start + 43200;
    struct tm lt;
    localtime_r(&noon, &lt);
    strftime(s, sizeof(s), "%a", &lt);
    canvas.setTextDatum(textdatum_t::top_center);
    canvas.setFont(&fonts::DejaVu12);
    canvas.setTextColor((int)TEXT);
    canvas.drawString(s, mid, 154);
    drawWeatherIcon(d.icon, mid, 185, 1.05f);
    fmt(a, sizeof(a), showTemp(d.highC), 0);
    fmt(b, sizeof(b), showTemp(d.lowC), 0);
    canvas.setFont(&fonts::DejaVu12);
    canvas.setTextDatum(textdatum_t::top_right);
    canvas.setTextColor((int)ORANGE);
    canvas.drawString(a, mid - 4, 207);
    canvas.setTextDatum(textdatum_t::top_left);
    canvas.setTextColor((int)BLUE);
    canvas.drawString(b, mid + 4, 207);
    snprintf(s, sizeof(s), "%d%%", d.chance);
    smallText(s, mid, 225, d.chance >= 30 ? CYAN : DIM, textdatum_t::top_center);
  }
}

// ------------------------- wireless updates ----------------------

void drawUpdating(const char* note, int percent) {
  char s[8];
  canvas.fillScreen((int)BG);
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor((int)TEXT);
  canvas.drawString(note, 160, 90);
  canvas.drawRoundRect(40, 120, 240, 18, 5, (int)LINE_C);
  canvas.fillRoundRect(43, 123, 234 * percent / 100, 12, 3, (int)GREEN);
  snprintf(s, sizeof(s), "%d%%", percent);
  smallText(s, 160, 156, DIM, textdatum_t::middle_center);
  smallText("Keep the power on", 160, 180, DIM, textdatum_t::middle_center);
  canvas.pushSprite(0, 0);
}

void prepareUpdates() {
  ArduinoOTA.onStart([]() {
    updating = true;
    saveDay();                       // keep rain, highs and lows, and the graph
    drawUpdating("Updating", 0);
  });
  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    static int shown = -1;
    int percent = total ? (int)(done * 100ULL / total) : 0;
    if (percent / 2 == shown) return;
    shown = percent / 2;
    drawUpdating("Updating", percent);
  });
  ArduinoOTA.onEnd([]() { drawUpdating("Restarting", 100); });
  ArduinoOTA.onError([](ota_error_t) {
    updating = false;
    needDraw = true;
    Serial.println("Wireless update failed. The old version is still running.");
  });
}

// -------------------------- new warnings -------------------------

// Jump to Weather Alerts when a warning appears that wasn't there before
void checkWarnings() {
  static AlertList list;
  static char seen[MAX_ALERTS][sizeof(Alert::event)];
  static int seenCount = 0;
  static uint32_t lastCheck = 0;
  uint32_t now = millis();
  if (now - lastCheck < 1000) return;
  lastCheck = now;

  if (pageBefore >= 0 && now - autoShownMs > AUTO_SHOW_MS) {   // time to go back
    page = pageBefore;
    pageBefore = -1;
    needDraw = true;
  }
  currentAlerts(list);
  if (!list.checked) return;
  bool isNew = false;
  for (int i = 0; i < list.count; i++) {
    if (list.item[i].rank < 3) continue;
    bool known = false;
    for (int k = 0; k < seenCount; k++) known |= !strcmp(seen[k], list.item[i].event);
    isNew |= !known;
  }
  seenCount = 0;
  for (int i = 0; i < list.count; i++)
    if (list.item[i].rank == 3) strlcpy(seen[seenCount++], list.item[i].event, sizeof(seen[0]));
  if (!isNew || !AUTO_SHOW_WARNINGS) return;
  if (pageBefore < 0) pageBefore = page;
  page = PAGE_ALERTS;
  autoShownMs = now;
  needDraw = true;
}

// Shown one at a time while waiting for the first reading. Keep them under 40 characters.
const char* const FUN_LINES[] = {
  "Asking the clouds nicely...",
  "Counting raindrops...",
  "Chasing down the wind...",
  "Waking up the barometer...",
  "Herding a few isobars...",
  "Good weather takes time...",
};
const int FUN_COUNT = sizeof(FUN_LINES) / sizeof(FUN_LINES[0]);

void drawWaiting() {
  static uint32_t since = 0;                     // when the wait for data began
  char s[64];
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor((int)TEXT);
  canvas.drawString("DeskWX", 160, WiFi.status() == WL_CONNECTED ? 45 : 70);
  canvas.setFont(&fonts::DejaVu12);
  canvas.setTextColor((int)CYAN);
  if (WiFi.status() != WL_CONNECTED) {
    since = 0;
    snprintf(s, sizeof(s), "Joining %.32s", WIFI_SSID);
    canvas.drawString(s, 160, 115);
    const char *title, *tip1, *tip2;
    int code = wifiReason;
    explainWifi(code, &title, &tip1, &tip2);
    canvas.setTextColor(code ? (int)ORANGE : (int)DIM);
    canvas.drawString(title, 160, 145);
    canvas.setTextColor((int)DIM);
    canvas.drawString(tip1, 160, 170);
    canvas.drawString(tip2, 160, 188);
    if (code) {
      canvas.setFont(&fonts::DejaVu9);
      snprintf(s, sizeof(s), "WiFi code %d", code);
      canvas.drawString(s, 160, 222);
    }
  } else {
    if (!since) since = millis() | 1;
    uint32_t waited = (millis() - since) / 1000;
    bool slow = waited >= 6 * 60;
    canvas.drawString(hubSeen ? "Found your Tempest hub" : "Listening for the Tempest hub", 160, 82);
    canvas.setTextColor(slow ? (int)ORANGE : (int)YELLOW);
    canvas.drawString(slow ? "This is taking longer than usual." : FUN_LINES[waited / 6 % FUN_COUNT], 160, 112);
    canvas.setTextColor((int)TEXT);
    canvas.drawString(slow ? "Check the hub and the station." : "First data can take up to 5 minutes.", 160, 136);
    canvas.setFont(&fonts::DejaVu24);
    snprintf(s, sizeof(s), "%lu:%02lu", (unsigned long)(waited / 60), (unsigned long)(waited % 60));
    canvas.drawString(s, 160, 170);
    if (!hubSeen) {
      canvas.setFont(&fonts::DejaVu12);
      canvas.setTextColor((int)DIM);
      canvas.drawString("The hub must be on this same network.", 160, 204);
      snprintf(s, sizeof(s), "This screen: %s", WiFi.localIP().toString().c_str());
      canvas.drawString(s, 160, 222);
    }
  }
}

void draw() {
  canvas.fillScreen((int)BG);
  bool ready = haveObs || pageBefore >= 0;       // a warning shows even without the hub
  if (ready) drawHeader(PAGE_TITLE[page]);
  if (haveObs && page == PAGE_WIND) {
    drawWindPage();
  } else if (ready && page == PAGE_ALERTS) {
    drawAlerts();
  } else if (haveObs && page == PAGE_FORECAST) {
    drawForecast();
  } else if (haveObs && page == PAGE_STORM) {
    drawStormStats();
  } else if (haveObs) {
    drawTemperature();
    drawWind();
    drawTiles();
  } else {
    drawWaiting();
  }
  canvas.pushSprite(0, 0);

  int level = DAY_BRIGHTNESS;
  if (clockIsSet()) {
    time_t now = time(nullptr);
    struct tm lt;
    localtime_r(&now, &lt);
    bool night = NIGHT_START_HOUR > NIGHT_END_HOUR
      ? (lt.tm_hour >= NIGHT_START_HOUR || lt.tm_hour < NIGHT_END_HOUR)
      : (lt.tm_hour >= NIGHT_START_HOUR && lt.tm_hour < NIGHT_END_HOUR);
    if (night && pageBefore < 0) level = NIGHT_BRIGHTNESS;
  }
  lcd.setBrightness(level);
}

// Next page once per tap or BOOT press, and remember the choice
void checkTap() {
  static uint32_t lastCheck = 0, lastSwitch = 0;
  static bool wasDown = false;
  uint32_t now = millis();
  if (now - lastCheck < 40) return;
  lastCheck = now;
  int32_t x, y;
  bool down = lcd.getTouch(&x, &y) > 0 || digitalRead(BOOT_BUTTON) == LOW;
  if (down && !wasDown && (haveObs || pageBefore >= 0) && now - lastSwitch > 400) {
    lastSwitch = now;
    if (pageBefore >= 0) {           // a tap closes a warning that popped up
      page = pageBefore;
      pageBefore = -1;
    } else {
      page = (page + 1) % PAGE_COUNT;
      prefs.putInt("page", page);
    }
    needDraw = true;
  }
  wasDown = down;
}

// --------------------------- main program ------------------------

void setup() {
  Serial.begin(115200);

  // Turn off the RGB light on the back (HIGH = off)
  const int led[3] = {4, 16, 17};
  for (int i = 0; i < 3; i++) { pinMode(led[i], OUTPUT); digitalWrite(led[i], HIGH); }

  bool found = lcd.init();
  Serial.println(found ? "Screen found" : "Screen NOT recognized");
  lcd.setRotation(FLIP_SCREEN ? 3 : 1);

  canvas.setColorDepth(lgfx::palette_4bit);
  canvasOk = canvas.createSprite(320, 240) != nullptr;
  if (!canvasOk) Serial.println("Not enough memory for the screen buffer");
  canvas.createPalette();
  for (int i = 0; i < INK_COUNT; i++)
    canvas.setPaletteColor(i, INK_RGB[i][0], INK_RGB[i][1], INK_RGB[i][2]);

  setenv("TZ", TIME_ZONE, 1);
  tzset();

  pinMode(BOOT_BUTTON, INPUT_PULLUP);
  prefs.begin("tempest", false);
  page = prefs.getInt("page", PAGE_WEATHER);
  if (page < 0 || page >= PAGE_COUNT) page = PAGE_WEATHER;
  for (int i = 0; i < WIND_SLOTS; i++) windMean[i] = windPeak[i] = NAN;
  if (prefs.getBytesLength("baro") == sizeof(baro))
    prefs.getBytes("baro", &baro, sizeof(baro));
  if (prefs.getBytesLength("today") == sizeof(today))
    prefs.getBytes("today", &today, sizeof(today));

  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    int code = info.wifi_sta_disconnected.reason;
    if (code == 8) return;           // 8 = we disconnected on purpose
    wifiReason = code;
    needDraw = true;
    Serial.print("WiFi could not connect, code ");
    Serial.println(code);
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.mode(WIFI_STA);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);   // look at every access point...
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);   // ...and join the strongest
  WiFi.setSleep(false);              // power saving drops broadcast messages
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastJoinMs = millis();

  alertLock = xSemaphoreCreateMutex();
  prefs.getString("token", tempestToken, sizeof(tempestToken));
  prefs.getString("update", updatePassword, sizeof(updatePassword));
  prepareUpdates();
  xTaskCreatePinnedToCore(internetTask, "internet", 12288, nullptr, 1, nullptr, 0);
}

void loop() {
  if (udpOpen) readPackets();       // read first, so waiting messages count
  if (cloudReady) applyCloud();
  keepConnected();
  checkTap();
  checkWarnings();
  readSerial();
  if (updatesOn) ArduinoOTA.handle();

  uint32_t now = millis();
  uint32_t drawEvery = haveObs ? 5000 : 1000;     // the waiting timer ticks each second
  if (canvasOk && ((needDraw && now - lastDrawMs > 250) || now - lastDrawMs >= drawEvery)) {
    needDraw = false;
    lastDrawMs = now;
    draw();
  }
  if (needSave && now - lastSaveMs > 5UL * 60UL * 1000UL) {   // easy on the flash
    needSave = false;
    lastSaveMs = now;
    prefs.putBytes("today", &today, sizeof(today));
    static uint32_t savedSlot = 0;                            // graph: every 15 minutes
    if (baro.slot >= savedSlot + 3) {
      savedSlot = baro.slot;
      prefs.putBytes("baro", &baro, sizeof(baro));
    }
  }
  delay(10);
}
