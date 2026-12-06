// Weather on a 1.54" 4-color e-Paper (G) with ESP32
// Version 0.14 (see "Version history" in README.md)
//
// Wakes up, connects to WiFi, fetches current weather from Open-Meteo
// (no API key needed), redraws the screen, puts the panel to sleep, then
// deep-sleeps the ESP32 until the next refresh. A press of the push button
// during deep sleep does the same right away. A wake within MIN_FETCH_INTERVAL_MINUTES
// of the last fetch redraws without going online. Once a day an online wake also sets
// the clock from NTP, so the header can show the real time of the last fetch.
// The bottom half of the screen changes on every refresh between views:
// a 3-day forecast, a 12-hour temperature/humidity graph, height / pressure / sunrise-sunset
// and an optional picture (see "bottom area").
//
// SETUP
//  1. Library Manager: install "ArduinoJson" (v7), "DHT sensor library" (Adafruit,
//     also installs "Adafruit Unified Sensor") and "Adafruit BMP280 Library"
//     (also installs "Adafruit BusIO").
//  2. Open this .ino from its folder "ESP32_WEATHER_EPAPER" (the Arduino IDE needs the
//     folder name to match). The Waveshare driver files are already in this folder.
//  3. WiFi: after power-up / reset, join the "Weather-Setup" network with a phone and
//     enter your WiFi name and password (open for SETUP_PORTAL_SECONDS). The same page
//     sets the location (name, LAT, LON) and whether the picture view is shown.
//     Optional default WiFi: copy secrets.example.h to secrets.h and fill it in.
//  4. Board: ESP32 Dev Module.

/*
 * Wiring: Waveshare 1.54" e-Paper (G), 4-color  ->  ESP32 Dev Module
 * (pin numbers match the silkscreen Dxx labels = GPIO numbers; defined in DEV_Config.h)
 *
 *   e-Paper pin | ESP32 pin | Note
 *   ------------+-----------+-----------------------------------
 *   VCC         | 3V3       | 3.3 V
 *   GND         | GND       |
 *   DIN         | D14       | SPI MOSI  (EPD_MOSI_PIN)
 *   CLK         | D13       | SPI SCK   (EPD_SCK_PIN)
 *   CS          | D15       | chip select (EPD_CS_PIN)
 *   DC          | D27       | data/command (EPD_DC_PIN)
 *   RST         | D26       | reset (EPD_RST_PIN)
 *   BUSY        | D25       | busy flag (EPD_BUSY_PIN)
 *
 *
 *   DHT22 module | ESP32 pin | Note
 *   -------------+-----------+-----------------------------------
 *   + / VCC      | 3V3       | keeps power in deep sleep, so no warm-up wait
 *   OUT / DATA   | D32       | DHT22_PIN in local_sensor.cpp
 *   - / GND      | GND       |
 *
 *   BMP280 module | ESP32 pin | Note
 *   --------------+-----------+-----------------------------------
 *   VCC / VIN     | 3V3       | forced mode: sleeps between readings
 *   GND           | GND       |
 *   SDA           | D21       | BMP_SDA in local_sensor.cpp
 *   SCL           | D22       | BMP_SCL in local_sensor.cpp
 *   (I2C address 0x76 or 0x77, both are tried)
 *
 *   Push button   | ESP32 pin | Note
 *   --------------+-----------+-----------------------------------
 *   pin 1         | D33       | BUTTON_PIN below; internal pull-up, so no resistor needed
 *   pin 2         | GND       | normally open; press = refresh now + next bottom view
 *   (optional: 100 kOhm D33 -> 3V3 and 100 nF across the button, see README)
 *
 * BS jumper on the display: 0 (4-line SPI).
 * Leave D12 unconnected (strapping pin, can block boot/flashing).
 * Upload tip: if "Wrong boot mode" appears, hold BOOT, tap EN, release BOOT.
 */

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <esp_sleep.h>
#include <esp_sntp.h>
#include <time.h>
#include <driver/rtc_io.h>
#include "DEV_Config.h"
#include "panel.h"
#include "GUI_Paint.h"
#include "fonts.h"
#include "weather_icons.h"
#include "local_sensor.h"
#include "wifi_setup.h"
#include "settings.h"
#include "bottom_image.h"

// ---------- settings ----------

// Location (name, LAT, LON), the refresh period and the picture view on/off are set in
// the setup portal and stored in flash. Defaults and quick-fill locations: LOCATION_PRESETS
// in settings.cpp. Refresh period default and limits: REFRESH_* in settings.h.

const uint32_t RETRY_MINUTES = 1;    // used when WiFi/fetch fails
// Each failure in a row adds one more RETRY_MINUTES to the wait (1, 2, 3 ... min),
// up to this many times, so a long outage doesn't drain the battery with retries.
const uint8_t MAX_FAIL_COUNT = 15;

// Shortest time between two Open-Meteo fetches (minutes). Screen refreshes can still
// come sooner (button, or a refresh period under this); they then reuse the last data.
// What happens: on a button or timer wake less than MIN_FETCH_INTERVAL_MINUTES after the last
// good fetch, WiFi stays off. The screen is redrawn from the saved weather (lastW) with
// fresh indoor readings and the next bottom view. The "Updated" time stays the time of
// that fetch.
// Why: Open-Meteo's "current" values only change every 15 min, so fetching sooner
// (e.g. a button press right after a refresh) costs WiFi time and battery for the same data.
// Why 14 and not 15: the ESP32's sleep timer drifts a little, so a normal 15-min timer
// wake could look like 14:59 and wrongly skip its fetch.
// Set to 0 to fetch on every wake. Power-up / reset always fetches.
const uint32_t MIN_FETCH_INTERVAL_MINUTES = 14;

// Fast WiFi connect: true = on, false = always the normal connect (as before 0.13).
// On: after a good connect the router's channel and BSSID (its MAC address) are kept in
// RTC memory, so the next wake joins it directly instead of scanning all channels first.
// That usually takes well under 1 s instead of 1-3 s. If the router changed channel or
// was replaced, the fast try gives up after WIFI_FAST_CONNECT_MS and a normal connect
// (with scan) follows. Turn it off if your network has several access points with the
// same name and the station should always pick the strongest one.
const bool WIFI_FAST_CONNECT = true;
const uint32_t WIFI_FAST_CONNECT_MS = 5000;   // fast try time limit (milliseconds)
const uint32_t WIFI_CONNECT_MS = 20000;       // normal connect limit; after this the wake counts as failed

// Clock from NTP: true = on, false = no clock (as before 0.14).
// On: once per calendar day (UTC date), the first wake that goes online anyway asks the
// servers below, in order, until one answers. Then time() gives the real time and the
// header shows when the weather was really fetched. Until NTP has worked once since
// power-up / reset, the header shows Open-Meteo's time of the data instead (as before).
// A failure never fails the wake: the weather fetch goes on, the old clock is kept.
const bool NTP_CLOCK_SYNC = true;
const char *const NTP_SERVERS[] = {"pool.ntp.org", "time.google.com", "time.cloudflare.com"};
const uint32_t NTP_TIMEOUT_MS = 3000;     // wait per server before trying the next one
// After all servers failed, skip NTP for this long. On a network that blocks NTP this
// saves up to 3 x NTP_TIMEOUT_MS of WiFi time on every online wake.
const uint32_t NTP_RETRY_MINUTES = 60;

// WiFi setup portal: open this long after power-up / reset, never after deep sleep
// (timer or button wake).
const uint32_t SETUP_PORTAL_SECONDS = 120;

// Push button to GND. Wakes the ESP32 from deep sleep only (ignored while awake).
// Must be an RTC pin to wake from deep sleep; GPIO33 also has an internal pull-up.
#define BUTTON_PIN GPIO_NUM_33

#define DEBUG_LOG 1   // 1 = print progress to the Serial Monitor, 0 = silent (battery runs)
// ------------------------------

#if DEBUG_LOG
  #define LOG(...) Serial.printf(__VA_ARGS__)
#else
  #define LOG(...) ((void)0)
#endif

static UBYTE img[PANEL_IMAGE_BYTES];

// Points in the hourly graph: the current hour and the 11 after it (12 fit 200 px well).
#define HOURS_SHOWN 12

// One forecast day for the bottom area.
struct DayForecast {
  int code;            // WMO weather code
  float tmax, tmin;
  int rain;            // max. chance of rain, %
  uint8_t windBft;     // highest sustained wind of the day, Beaufort 0..12; BFT_NONE = missing
  uint8_t wday;        // 0 = Sunday
};
#define BFT_NONE 255   // no wind value in the reply: the forecast shows "--"

struct Weather {
  float temp, feels, wind;
  int hum, code;
  char hhmm[6];
  char ddmm[6];
  DayForecast days[3];   // today and the next 2 days
  bool haveDays;         // false if the forecast part of the reply was missing
  int8_t htemp[HOURS_SHOWN];   // hourly temperature, rounded (small, as this lives in RTC memory)
  uint8_t hhum[HOURS_SHOWN];   // hourly humidity, %
  uint8_t hour0;               // hour of day (0..23) of the first point
  bool haveHours;              // false if the hourly part of the reply was missing
  float elevation;             // metres above sea level of the location, NAN if missing
  float pressureMsl;           // sea-level pressure from Open-Meteo, hPa, NAN if missing
  char sunrise[6], sunset[6];  // today, local time "06:58"; "--:--" if missing or polar day/night
  int32_t utcOffsetSec;        // local time = UTC + this (follows summer time); 0 if missing
};

// Views for the bottom area (see "bottom area" below). Defined up here, before any
// function, so the prototypes the Arduino IDE generates can use the type.
enum BottomView { VIEW_FORECAST, VIEW_HOURLY, VIEW_LOCATION, VIEW_IMAGE };

// Kept in RTC memory so they survive deep sleep.
RTC_DATA_ATTR static Weather lastW;
RTC_DATA_ATTR static bool haveLast = false;
// System time of the last good fetch. time() keeps counting through deep sleep even
// though the clock is never set, so "now - lastFetchTime" is the real age of lastW.
RTC_DATA_ATTR static time_t lastFetchTime = 0;
// Clock from NTP (see NTP_CLOCK_SYNC). All cleared at power-up / reset.
RTC_DATA_ATTR static bool clockSet = false;     // NTP has worked at least once since power-up
RTC_DATA_ATTR static int32_t lastNtpDay = 0;    // UTC day number (time / 86400) of the last good sync
RTC_DATA_ATTR static time_t lastNtpTry = 0;     // time of the last failed try, 0 = none
// Router of the last good WiFi connect, for the fast connect. wifiChannel 0 = not known.
RTC_DATA_ATTR static uint8_t wifiChannel = 0;
RTC_DATA_ATTR static uint8_t wifiBssid[6];
RTC_DATA_ATTR static bool errShown = false;
RTC_DATA_ATTR static uint8_t failCount = 0;   // failed fetches in a row, 0..MAX_FAIL_COUNT
// Indoor values as currently drawn on the panel (rounded, like on screen).
// Saved only after a real panel refresh, so they always match what is shown.
RTC_DATA_ATTR static bool shownLocOk = false;   // false = screen shows "--"
RTC_DATA_ATTR static int shownTemp = 0;
RTC_DATA_ATTR static int shownHum = 0;
RTC_DATA_ATTR static bool shownPressOk = false;  // false = screen shows "--" for pressure
RTC_DATA_ATTR static int shownPress = 0;         // hPa

// Settings from the setup portal (flash), read again on every wake in setup().
static StationSettings cfg;

// Retry wait grows with failCount. At least 1x, so a failure with failCount = 0
// (e.g. the display init fails after a good fetch) never sleeps for 0 s.
static uint32_t retrySeconds() {
  return RETRY_MINUTES * 60 * (failCount > 0 ? failCount : 1);
}

static const char *wmoText(int c) {
  if (c == 0) return "Clear";
  if (c == 1) return "Mainly clear";
  if (c == 2) return "Partly cloudy";
  if (c == 3) return "Overcast";
  if (c == 45 || c == 48) return "Fog";
  if (c >= 51 && c <= 57) return "Drizzle";
  if (c >= 61 && c <= 67) return "Rain";
  if (c >= 71 && c <= 77) return "Snow";
  if (c >= 80 && c <= 82) return "Showers";
  if (c == 85 || c == 86) return "Snow showers";
  if (c >= 95) return "Thunderstorm";
  return "Unknown";
}

// Beaufort force 0..12 from km/h. LIMITS[i] is the lowest speed of force i+1.
// Note: static makes function visible only from this module
static int beaufort(float kmh) {
  //Note: static is avoid reinit constant var at every function call. (memory optimization)
  static const float LIMITS[12] = {1, 6, 12, 20, 29, 39, 50, 62, 75, 89, 103, 118};
  int b = 0;
  while (b < 12 && kmh >= LIMITS[b]) b++;
  return b;
}

// Day of the week, 0 = Sunday (Sakamoto's method).
static uint8_t dayOfWeek(int y, int m, int d) {
  static const int T[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  if (m < 3) y -= 1;
  return (y + y / 4 - y / 100 + y / 400 + T[m - 1] + d) % 7;
}

// Picks the icon for a WMO weather code (same ranges as wmoText). Icons live in weather_icons.cpp.
static void drawWeatherIcon(int c, int cx, int cy) {
  LOG("Icon for code %d: %s\n", c, wmoText(c));
  if (c == 0 || c == 1) iconClear(cx, cy);
  else if (c == 2) iconPartlyCloudy(cx, cy);
  else if (c == 3) iconOvercast(cx, cy);
  else if (c == 45 || c == 48) iconFog(cx, cy);
  else if (c >= 51 && c <= 57) iconDrizzle(cx, cy);
  else if ((c >= 61 && c <= 67) || (c >= 80 && c <= 82)) iconRain(cx, cy);
  else if ((c >= 71 && c <= 77) || c == 85 || c == 86) iconSnow(cx, cy);
  else if (c >= 95) iconThunderstorm(cx, cy);
  else iconUnknown(cx, cy);
}

// Copies the "06:58" out of a local time like "2026-11-12T06:58", or "--:--" if the text
// is missing or too short. out needs 6 chars.
static void copyHHMM(char *out, const char *ts) {
  if (strlen(ts) >= 16) {
    memcpy(out, ts + 11, 5);
    out[5] = 0;
  } else {
    strcpy(out, "--:--");
  }
}

static bool fetchWeather(Weather &w, float lat, float lon) {
  WiFiClientSecure client;
  client.setInsecure();  // skips certificate check; fine for public weather data

  // "daily" with forecast_days=3 gives today (index 0) and the next 2 days, as shown in the bottom area.
  // "hourly" with forecast_hours starts at the current hour (local time), so index 0 is now.
  // Asking only for the HOURS_SHOWN hours we draw keeps the reply small (was 72 rows).
  char url[480];
  snprintf(url, sizeof(url),
           "https://api.open-meteo.com/v1/forecast?latitude=%.2f&longitude=%.2f"
           "&current=temperature_2m,apparent_temperature,relative_humidity_2m,"
           "wind_speed_10m,weather_code,pressure_msl"
           "&hourly=temperature_2m,relative_humidity_2m"
           "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,"
           "wind_speed_10m_max,sunrise,sunset"
           "&forecast_days=3&forecast_hours=%d&timezone=auto",
           lat, lon, HOURS_SHOWN);

  HTTPClient http;
  if (!http.begin(client, url)) {
    LOG("http.begin failed\n");
    return false;
  }
  int status = http.GET();
  LOG("HTTP status %d\n", status);
  if (status != 200) {
    http.end();
    return false;
  }
  String payload = http.getString();
  http.end();
  LOG("Reply %u bytes\n", (unsigned)payload.length());

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    LOG("JSON error: %s\n", err.c_str());
    return false;
  }

  JsonObject cur = doc["current"];
  if (cur.isNull()) {
    LOG("JSON has no 'current' object\n");
    return false;
  }

  w.temp = cur["temperature_2m"] | 0.0f;
  w.feels = cur["apparent_temperature"] | 0.0f;
  w.hum = cur["relative_humidity_2m"] | 0;
  w.wind = cur["wind_speed_10m"] | 0.0f;
  w.code = cur["weather_code"] | -1;
  // Height of the location (top level of the reply), used to turn the BMP280's
  // station pressure into sea-level pressure.
  w.elevation = doc["elevation"] | NAN;
  // Sea-level pressure at the location right now, from the weather model. Together with
  // the BMP280's station pressure it gives the sensor's height (view 3).
  w.pressureMsl = cur["pressure_msl"] | NAN;
  // The place's offset from UTC (top level of the reply, thanks to timezone=auto). NTP gives
  // UTC; this turns it into local time for the header without any time-zone tables.
  w.utcOffsetSec = doc["utc_offset_seconds"] | 0;

  strcpy(w.hhmm, "--:--");
  const char *ts = cur["time"] | "";  // e.g. "2026-10-07T21:45" (local time)
  strcpy(w.ddmm, "--/--");
  if (strlen(ts) >= 16) {
    memcpy(w.hhmm, ts + 11, 5);
    w.hhmm[5] = 0;
    // "2026-10-07T..." -> "07/10"
    memcpy(w.ddmm, ts + 8, 2);
    w.ddmm[2] = '/';
    memcpy(w.ddmm + 3, ts + 5, 2);
    w.ddmm[5] = 0;
  }

  // Forecast for the bottom area. Missing data only hides the forecast, the fetch still counts as OK.
  w.haveDays = false;
  JsonObject daily = doc["daily"];
  // Today's values are for the whole day, including the hours already past.
  if (!daily.isNull() && daily["time"].size() >= 3) {
    w.haveDays = true;
    for (int i = 0; i < 3; i++) {
      int k = i;   // 0 = today
      DayForecast &d = w.days[i];
      d.code = daily["weather_code"][k] | -1;
      d.tmax = daily["temperature_2m_max"][k] | 0.0f;
      d.tmin = daily["temperature_2m_min"][k] | 0.0f;
      d.rain = daily["precipitation_probability_max"][k] | 0;   // can be null; then 0
      // km/h, like the current wind. Stored as Beaufort: one byte instead of a float in RTC memory.
      // A missing value only hides the wind (shown as "--"), not the whole forecast.
      float windMax = daily["wind_speed_10m_max"][k] | NAN;
      d.windBft = isnan(windMax) ? BFT_NONE : beaufort(windMax);
      int yy = 0, mm = 0, dd = 0;
      const char *date = daily["time"][k] | "";   // e.g. "2026-10-31"
      if (sscanf(date, "%d-%d-%d", &yy, &mm, &dd) == 3 && mm >= 1 && mm <= 12) {
        d.wday = dayOfWeek(yy, mm, dd);
      } else {
        w.haveDays = false;   // without a date the day names would be wrong
      }
    }
  }

  // Today's sunrise and sunset (index 0), local time thanks to timezone=auto. Not tied to
  // haveDays: they don't need the rest of the forecast. In polar day or night Open-Meteo
  // gives the same time for both (or nothing); both are then shown as "--:--".
  copyHHMM(w.sunrise, daily["sunrise"][0] | "");
  copyHHMM(w.sunset, daily["sunset"][0] | "");
  if (strcmp(w.sunrise, w.sunset) == 0) {
    strcpy(w.sunrise, "--:--");
    strcpy(w.sunset, "--:--");
  }

  // Hourly graph: the reply holds HOURS_SHOWN points from the current hour.
  // Missing or unexpected data only hides the graph.
  w.haveHours = false;
  JsonObject hourly = doc["hourly"];
  int hour = strlen(ts) >= 16 ? atoi(ts + 11) : -1;   // "2026-10-07T21:45" -> 21
  if (!hourly.isNull() && hour >= 0 && hour <= 23 &&
      hourly["temperature_2m"].size() >= (size_t)HOURS_SHOWN &&
      hourly["relative_humidity_2m"].size() >= (size_t)HOURS_SHOWN) {
    // Row 0 should be this hour: "2026-10-07T21:00" vs current "2026-10-07T21:45".
    const char *t0 = hourly["time"][0] | "";
    if (strncmp(t0, ts, 13) == 0) {
      w.haveHours = true;
      w.hour0 = hour;
      for (int i = 0; i < HOURS_SHOWN; i++) {
        w.htemp[i] = (int8_t)lroundf(hourly["temperature_2m"][i] | 0.0f);
        w.hhum[i] = hourly["relative_humidity_2m"][i] | 0;
      }
    } else {
      LOG("Hourly data does not start at the current hour (%s)\n", t0);
    }
  }
  return true;
}

// Screen layout (numbers are for 200 x 200; things tied to the right or bottom edge are
// placed from EPD_WIDTH / EPD_HEIGHT). Weather uses the top part down to the divider;
// everything below it (y 106..199) is free for other information.
//   y  0..20  black header: city left, update time right
//   y 21..23  yellow accent line
//   y 26..66  icon left (cx 26), description right of it, temp + humidity below that
//   y 69..102 tiles: FEELS (x 2), WIND (x 54, under the temp)
//   y 67..104 INDOOR box (x 110..199): T/H, pressure below, "INDOOR" written vertically on the right
//   y 105     divider (1X1 lines land 1 px up/left, so its pixels are really on row 104)
// Note: Paint_DrawString_EN takes the BACKGROUND colour first, then the TEXT colour
// (GUI_Paint.h names them the other way round, but the code swaps them):
//   Paint_DrawString_EN(x, y, "Hello", &Font16, COL_WHITE, COL_RED);
//                       pos   text     size     BACKGROUND TEXT colour
// Paint_DrawChar and Paint_DrawNum take the TEXT colour first.
#define ICON_X    26
#define ICON_Y    41
#define TEXT_X    54    // description, temperature and the WIND tile start here
#define TILE_Y    69    // tile titles; values go 13 px lower
#define DIVIDER_Y 105
#define HUM_X     (EPD_WIDTH - 60)   // 140
// INDOOR box. Passed to Paint_DrawRectangle like the divider, so the lines land 1 px
// up/left: left edge on x 110, top on y 67, right on x 199, bottom on the divider row.
#define INDOOR_BOX_X (EPD_WIDTH - 89)       // 111 -> pixel column 110
#define INDOOR_BOX_Y 68                     // -> pixel row 67 (outdoor humidity ends at 65)
#define INDOOR_VAL_X (INDOOR_BOX_X + 1)     // 112: T/H and pressure start here
#define INDOOR_VAL_W 77                     // 112..188, then the vertical "INDOOR" at 190..197

// One reading: the number in black (big Font20 unless told otherwise) and its unit in
// small red Font12, bottoms lined up. Returns the x just after the unit, so the next
// value can follow. Font20 is 14 px and Font12 7 px wide; a reading wraps if it runs past x 199.
static int drawReading(int x, int y, const char *num, const char *unit,
                       sFONT *numFont = &Font20, sFONT *unitFont = &Font12) {
  Paint_DrawString_EN(x, y, num, numFont, COL_WHITE, COL_BLACK);
  x += numFont->Width * strlen(num);
  Paint_DrawString_EN(x, y + numFont->Height - unitFont->Height, unit, unitFont, COL_WHITE, COL_RED);
  return x + unitFont->Width * strlen(unit);
}

// Width in px of a reading drawn by drawReading, used to centre it.
static int readingWidth(const char *num, const char *unit, sFONT *numFont, sFONT *unitFont = &Font12) {
  return numFont->Width * strlen(num) + unitFont->Width * strlen(unit);
}

// Small black Font12 title above a tile.
static void drawTitle(int x, const char *title) {
  Paint_DrawString_EN(x, TILE_Y, title, &Font12, COL_WHITE, COL_BLACK);
}

// Black band with the city on the left and a short text (time or status) on the right,
// then the yellow accent line. red = true draws the right text white on red (stale data).
// The city (max 10 chars, ends at x 114) leaves room for "07/10 21:45" from x 119.
static void drawHeader(const char *right, bool red) {
  Paint_DrawRectangle(0, 0, EPD_WIDTH, 20, COL_BLACK, DOT_PIXEL_1X1, DRAW_FILL_FULL);
  Paint_DrawRectangle(0, 21, EPD_WIDTH, 24, COL_YELLOW, DOT_PIXEL_1X1, DRAW_FILL_FULL);
  char city[CITY_MAX_LEN + 1];
  cleanCityName(cfg.city, city);   // same trim / length check as the setup form
  Paint_DrawString_EN(4, 2, city, &Font16, COL_WHITE, COL_BLACK);
  int x = EPD_WIDTH - 4 - Font12.Width * strlen(right);   // right-aligned
  if (red) Paint_DrawString_EN(x, 4, right, &Font12, COL_RED, COL_WHITE);
  else     Paint_DrawString_EN(x, 4, right, &Font12, COL_WHITE, COL_BLACK);
}

// Text turned 90 degrees clockwise, read from top to bottom; (x, y) is its top-left corner.
// Paint_DrawString_EN can't rotate one string, so this reads the font bitmap the same way
// Paint_DrawChar does (one bit per pixel, leftmost pixel in the top bit) and turns each
// glyph row into a column. The text is font->Height px wide and font->Width px per char tall.
static void drawVerticalText(int x, int y, const char *s, sFONT *font, UWORD color) {
  const int rowBytes = (font->Width + 7) / 8;
  for (int i = 0; s[i]; i++) {
    const uint8_t *glyph = &font->table[(s[i] - ' ') * font->Height * rowBytes];
    for (int r = 0; r < font->Height; r++) {
      for (int c = 0; c < font->Width; c++) {
        if (glyph[r * rowBytes + c / 8] & (0x80 >> (c % 8))) {
          // glyph top (r = 0) faces right, glyph left (c = 0) faces up
          Paint_SetPixel(x + font->Height - 1 - r, y + i * font->Width + c, color);
        }
      }
    }
  }
}

// Indoor box, x 110..199, y 67..104 (its bottom edge is the divider):
//   y 69..88   temperature and humidity side by side (Font20, x 112..188)
//   y 88..103  sea-level pressure, e.g. "1013hPa" (Font16 digits, Font12 unit, 65 px)
//   x 190..197 "INDOOR" written vertically (Font8, y 71..100)
// ok = false (DHT22 read failed) shows "--" for T/H. seaLevelPressure NAN (BMP280 failed, or
// no location height yet) shows "--".
static void drawLocal(const LocalReading &loc, bool ok) {
  char t[8], h[8], p[8];
  Paint_DrawRectangle(INDOOR_BOX_X, INDOOR_BOX_Y, EPD_WIDTH, DIVIDER_Y,
                      COL_BLACK, DOT_PIXEL_1X1, DRAW_FILL_EMPTY);
  drawVerticalText(EPD_WIDTH - 10, INDOOR_BOX_Y + 3, "INDOOR", &Font8, COL_BLACK);

  // lroundf here and in setup()'s "indoor changed?" check, so both round the same way
  if (ok) {
    snprintf(t, sizeof(t), "%d", (int)lroundf(loc.temp));
    snprintf(h, sizeof(h), "%d", (int)lroundf(loc.hum));
  } else {
    snprintf(t, sizeof(t), "--");
    snprintf(h, sizeof(h), "--");
  }
  // "22C 55%" is 73 px in Font20; something wider like "-5C 55%" drops to Font16 to stay
  // clear of the vertical "INDOOR".
  sFONT *f = &Font20;
  if (readingWidth(t, "C", f) + 3 + readingWidth(h, "%", f) > INDOOR_VAL_W) f = &Font16;
  int x = drawReading(INDOOR_VAL_X, INDOOR_BOX_Y + 1, t, "C", f);
  drawReading(x + 3, INDOOR_BOX_Y + 1, h, "%", f);

  if (isnan(loc.seaLevelPressure)) snprintf(p, sizeof(p), "--");
  else                             snprintf(p, sizeof(p), "%d", (int)lroundf(loc.seaLevelPressure));
  // Font16 cell is y 88..103: its top row overlaps the T/H cell's last row, but both are
  // blank there, and it stops just above the box's bottom edge on row 104.
  drawReading(INDOOR_VAL_X, INDOOR_BOX_Y + 20, p, "hPa", &Font16, &Font12);
}

static void drawDivider() {
  Paint_DrawLine(0, DIVIDER_Y, EPD_WIDTH - 1, DIVIDER_Y, COL_BLACK, DOT_PIXEL_1X1, LINE_STYLE_SOLID);
}

static void startImage() {
  Paint_NewImage(img, EPD_WIDTH, EPD_HEIGHT, 0, COL_WHITE);
  Paint_SetScale(PANEL_SCALE);
  Paint_SelectImage(img);
  Paint_Clear(COL_WHITE);
}

// ---------- bottom area ----------
// Everything below the divider: 200 x 94 px. It shows one "view" per panel refresh and
// moves on to the next view in BOTTOM_ROTATION after each refresh. Views turned off in
// the setup portal are skipped (see viewEnabled()).
// To add a view: add it to the BottomView enum (near struct Weather), write a
// drawBottom...() function for it, add a case in drawBottom(), and list it in BOTTOM_ROTATION.
#define BOTTOM_Y (DIVIDER_Y + 1)                  // 106
#define BOTTOM_W EPD_WIDTH                 // 200
#define BOTTOM_H (EPD_HEIGHT - BOTTOM_Y)   // 94

static const BottomView BOTTOM_ROTATION[] = { VIEW_FORECAST, VIEW_HOURLY, VIEW_LOCATION, VIEW_IMAGE };
static const uint8_t BOTTOM_VIEWS = sizeof(BOTTOM_ROTATION) / sizeof(BOTTOM_ROTATION[0]);
RTC_DATA_ATTR static uint8_t bottomIndex = 0;   // which entry of BOTTOM_ROTATION is next

static const char *DAY_NAMES[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};

// Font12 text centred horizontally on cx.
static void drawCentered(int cx, int y, const char *s) {
  Paint_DrawString_EN(cx - Font12.Width * strlen(s) / 2, y, s, &Font12, COL_WHITE, COL_BLACK);
}

// View 1: today and the next 2 days in three 66 px columns: day name, icon, max/min,
// and on the last line the chance of rain and the day's highest wind force side by side.
// w = nullptr (no weather ever fetched) or no forecast data shows "No forecast".
static void drawBottomForecast(const Weather *w) {
  if (w == nullptr || !w->haveDays) {
    drawCentered(BOTTOM_W / 2, BOTTOM_Y + (BOTTOM_H - Font12.Height) / 2, "No forecast");
    return;
  }
  char buf[16];
  const int dayW = (BOTTOM_W + 1) / 3;   // 67: a 66 px column plus the 1 px line after it
  for (int i = 0; i < 3; i++) {
    const DayForecast &d = w->days[i];
    int x0 = i * dayW;        // columns at x 0, 67, 134
    int cx = x0 + dayW / 2;   // column centre
    if (i > 0) {              // thin line between columns, at x 66 and 133
      Paint_DrawLine(x0 - 1, BOTTOM_Y + 2, x0 - 1, EPD_HEIGHT - 2, COL_BLACK, DOT_PIXEL_1X1, LINE_STYLE_SOLID);
    }

    drawCentered(cx, BOTTOM_Y + 2, DAY_NAMES[d.wday % 7]);    // y 108..119
    drawWeatherIcon(d.code, cx, BOTTOM_Y + 31);                // icons span cy-15..cy+25: y 122..162

    // "24/15" + "C" in Font16 is 62 px; longer text such as "-12/-15" drops to Font12 to stay in the column
    snprintf(buf, sizeof(buf), "%d/%d", (int)lroundf(d.tmax), (int)lroundf(d.tmin));
    sFONT *f = strlen(buf) <= 5 ? &Font16 : &Font12;
    drawReading(cx - readingWidth(buf, "C", f) / 2, EPD_HEIGHT - 35, buf, "C", f);   // y 165..181

    // Rain and wind side by side, centred as a pair in the 66 px column (y 186..198).
    // Widest case "100%" (28 px) + "12Bft" (35 px) still fits with a 3 px gap.
    char wind[4];
    snprintf(buf, sizeof(buf), "%d", d.rain);
    if (d.windBft == BFT_NONE) snprintf(wind, sizeof(wind), "--");
    else                       snprintf(wind, sizeof(wind), "%d", d.windBft);
    int wRain = readingWidth(buf, "%", &Font12);
    int wWind = readingWidth(wind, "Bft", &Font12);
    int gap = dayW - 1 - wRain - wWind;   // dayW - 1 = 66, the column without its line
    if (gap > 8) gap = 8;                 // keep the two close together when there is room
    int x = x0 + (dayW - 1 - wRain - gap - wWind) / 2;
    x = drawReading(x, EPD_HEIGHT - 14, buf, "%", &Font12);
    drawReading(x + gap, EPD_HEIGHT - 14, wind, "Bft", &Font12);
  }
}

// Smallest and largest of n values.
static void minMax(const int *v, int n, int &lo, int &hi) {
  lo = hi = v[0];
  for (int i = 1; i < n; i++) {
    if (v[i] < lo) lo = v[i];
    if (v[i] > hi) hi = v[i];
  }
}

// View 2: the next 12 hours as a graph. Temperature is a thick red line, humidity a thin
// black one, each scaled to its own min..max (shown at the top). Hour labels every 3 hours.
//   y 108..119  ranges: "14..19C" red on the left, "45..80%" black on the right
//   y 124..180  plot, y 182 time axis
//   y 186..197  hour labels
// Note: Paint_DrawLine draws 1 px left/up of the given point (2X2 lines: 3 px wide, ending there).
static void drawBottomHourly(const Weather *w) {
  if (w == nullptr || !w->haveHours) {
    drawCentered(BOTTOM_W / 2, BOTTOM_Y + (BOTTOM_H - Font12.Height) / 2, "No hourly data");
    return;
  }
  int t[HOURS_SHOWN], h[HOURS_SHOWN];
  for (int i = 0; i < HOURS_SHOWN; i++) {
    t[i] = w->htemp[i];
    h[i] = w->hhum[i];
  }
  int tLo, tHi, hLo, hHi;
  minMax(t, HOURS_SHOWN, tLo, tHi);
  minMax(h, HOURS_SHOWN, hLo, hHi);

  // Each range is drawn in its line's colour, so the ranges double as the legend.
  char buf[16];
  snprintf(buf, sizeof(buf), "%d..%dC", tLo, tHi);
  Paint_DrawString_EN(4, BOTTOM_Y + 2, buf, &Font12, COL_WHITE, COL_RED);
  snprintf(buf, sizeof(buf), "%d..%d%%", hLo, hHi);
  Paint_DrawString_EN(BOTTOM_W - 4 - Font12.Width * strlen(buf), BOTTOM_Y + 2, buf, &Font12,
                      COL_WHITE, COL_BLACK);

  // Minimum spans, so a nearly flat day stays a nearly flat line instead of a zig-zag.
  int tSpan = tHi - tLo < 4 ? 4 : tHi - tLo;
  int hSpan = hHi - hLo < 10 ? 10 : hHi - hLo;
  const int X0 = 9, X1 = BOTTOM_W - 8;                // first and last point
  const int Y0 = BOTTOM_Y + 20, Y1 = EPD_HEIGHT - 20; // top (126) and bottom (180) of the plot

  int px = 0, pt = 0, ph = 0;   // previous point
  for (int i = 0; i < HOURS_SHOWN; i++) {
    int x = X0 + (X1 - X0) * i / (HOURS_SHOWN - 1);
    int ty = Y1 - (Y1 - Y0) * (t[i] - tLo) / tSpan;
    int hy = Y1 - (Y1 - Y0) * (h[i] - hLo) / hSpan;
    if (i > 0) {
      // humidity first, so the red temperature line stays on top where they cross
      Paint_DrawLine(px, ph, x, hy, COL_BLACK, DOT_PIXEL_1X1, LINE_STYLE_SOLID);
      Paint_DrawLine(px, pt, x, ty, COL_RED, DOT_PIXEL_2X2, LINE_STYLE_SOLID);
    }
    px = x; pt = ty; ph = hy;
    if (i % 3 == 0) {   // e.g. "21", "00", "03", "06"
      snprintf(buf, sizeof(buf), "%02d", (w->hour0 + i) % 24);
      drawCentered(x, EPD_HEIGHT - 14, buf);
    }
  }
  Paint_DrawLine(X0, Y1 + 3, X1, Y1 + 3, COL_BLACK, DOT_PIXEL_1X1, LINE_STYLE_SOLID);   // time axis, y 182
}

// View 3: facts about the place, in titled tiles like FEELS / WIND (columns at x 4 and
// LOC_COL2_X), then today's sunrise and sunset. Anything missing shows "--".
//   y 108..119  titles: HEIGHT (sensor height from air pressure), MAP HEIGHT (Open-Meteo's ground height)
//   y 121..140  values, Font20 + red "m", e.g. "152m" and "160m"
//   y 143..154  titles: AT SENSOR (BMP280 as measured), SEA LEVEL (converted, same as INDOOR)
//   y 156..171  values, Font16 + red "hPa", e.g. "1001hPa" and "1013hPa"
//   y 177..197  red sun, "06:58 - 17:12" (Font16, y 179..194), black moon; 186 px, centred
// w = nullptr (no weather ever fetched): only AT SENSOR can be shown.
// The weather values come from w (this fetch, or the last good one kept in RTC memory);
// the sensor value is read on every wake.
#define LOC_COL2_X 104

// Small black Font12 title for the view-3 tiles.
static void drawLocTitle(int x, int y, const char *title) {
  Paint_DrawString_EN(x, y, title, &Font12, COL_WHITE, COL_BLACK);
}

static void drawBottomLocation(const Weather *w, const LocalReading &loc) {
  char buf[16];
  bool haveStation = !isnan(loc.pressure);                 // BMP280 read OK
  bool haveElev = w != nullptr && !isnan(w->elevation);    // map height known
  bool haveMsl = w != nullptr && !isnan(w->pressureMsl);   // weather's sea-level pressure known

  // Row 1: heights in metres.
  drawLocTitle(4, BOTTOM_Y + 2, "HEIGHT");
  if (haveStation && haveMsl) {
    snprintf(buf, sizeof(buf), "%d", (int)lroundf(altitudeFromPressure(loc.pressure, w->pressureMsl)));
  } else {
    snprintf(buf, sizeof(buf), "--");
  }
  drawReading(4, BOTTOM_Y + 15, buf, "m");

  drawLocTitle(LOC_COL2_X, BOTTOM_Y + 2, "MAP HEIGHT");
  if (haveElev) snprintf(buf, sizeof(buf), "%d", (int)lroundf(w->elevation));
  else          snprintf(buf, sizeof(buf), "--");
  drawReading(LOC_COL2_X, BOTTOM_Y + 15, buf, "m");

  // Row 2: pressure as measured, and converted to sea level (the same value as the INDOOR box).
  drawLocTitle(4, BOTTOM_Y + 37, "AT SENSOR");
  if (haveStation) snprintf(buf, sizeof(buf), "%d", (int)lroundf(loc.pressure));
  else             snprintf(buf, sizeof(buf), "--");
  drawReading(4, BOTTOM_Y + 50, buf, "hPa", &Font16, &Font12);

  drawLocTitle(LOC_COL2_X, BOTTOM_Y + 37, "SEA LEVEL");
  if (isnan(loc.seaLevelPressure)) snprintf(buf, sizeof(buf), "--");
  else                             snprintf(buf, sizeof(buf), "%d", (int)lroundf(loc.seaLevelPressure));
  drawReading(LOC_COL2_X, BOTTOM_Y + 50, buf, "hPa", &Font16, &Font12);

  // Row 3: sun icon, "06:58 - 17:12", moon icon, centred as one group.
  snprintf(buf, sizeof(buf), "%s - %s",               // always 13 chars, 143 px
           w != nullptr ? w->sunrise : "--:--", w != nullptr ? w->sunset : "--:--");
  const int SUN_W = 20, MOON_W = 15, GAP = 4;         // icon widths, see weather_icons.cpp
  const int textW = Font16.Width * strlen(buf);
  const int ty = EPD_HEIGHT - 21;                     // text y 179..194, icons centred on y 187
  int x = (BOTTOM_W - (SUN_W + GAP + textW + GAP + MOON_W)) / 2;   // 7
  iconSunrise(x + SUN_W / 2, ty + 8);
  x += SUN_W + GAP;
  Paint_DrawString_EN(x, ty, buf, &Font16, COL_WHITE, COL_BLACK);
  x += textW + GAP;
  iconMoon(x + MOON_W / 2, ty + 8);
}

// View 4: a picture from bottom_image.cpp (made with tools/img2epd.ps1), centred in the area.
// The data uses the panel's own 2-bit colour codes, 4 pixels per byte, leftmost pixel in the top bits.
static void drawBottomImage() {
  static_assert(BOTTOM_IMAGE_W <= BOTTOM_W && BOTTOM_IMAGE_H <= BOTTOM_H,
                "bottom_image is larger than the bottom area (200 x 94)");
  const int x0 = (BOTTOM_W - BOTTOM_IMAGE_W) / 2;
  const int y0 = BOTTOM_Y + (BOTTOM_H - BOTTOM_IMAGE_H) / 2;
  const int rowBytes = (BOTTOM_IMAGE_W + 3) / 4;
  for (int y = 0; y < BOTTOM_IMAGE_H; y++) {
    for (int x = 0; x < BOTTOM_IMAGE_W; x++) {
      uint8_t b = bottomImage[y * rowBytes + x / 4];
      uint8_t color = (b >> (6 - 2 * (x % 4))) & 0x3;
      Paint_SetPixel(x0 + x, y0 + y, color);
    }
  }
}

static const char *viewName(BottomView v) {
  switch (v) {
    case VIEW_FORECAST: return "forecast";
    case VIEW_HOURLY:   return "hourly";
    case VIEW_LOCATION: return "location";
    case VIEW_IMAGE:    return "image";
  }
  return "?";
}

// false = the view is turned off in the setup portal and left out of the rotation.
static bool viewEnabled(BottomView v) {
  if (v == VIEW_IMAGE) return (cfg.flags & FLAG_SHOW_IMAGE) != 0;
  return true;
}

// The view that is due now. If it is turned off, moves bottomIndex on to the next one
// that is on, so nextBottomView() continues from the view really shown.
static BottomView dueBottomView() {
  for (uint8_t i = 0; i < BOTTOM_VIEWS; i++) {
    BottomView v = BOTTOM_ROTATION[bottomIndex % BOTTOM_VIEWS];
    if (viewEnabled(v)) return v;
    LOG("Bottom view %s is off, skipping\n", viewName(v));
    bottomIndex = (bottomIndex + 1) % BOTTOM_VIEWS;
  }
  return VIEW_FORECAST;   // every view off (can't happen now: forecast is always on)
}

// Draws the bottom area with the view that is due now. w may be nullptr (no data yet).
// loc is the indoor reading of this wake (view 3 shows its pressure).
static void drawBottom(const Weather *w, const LocalReading &loc) {
  BottomView v = dueBottomView();
  LOG("Bottom view: %s\n", viewName(v));
  switch (v) {
    case VIEW_FORECAST: drawBottomForecast(w);      break;
    case VIEW_HOURLY:   drawBottomHourly(w);        break;
    case VIEW_LOCATION: drawBottomLocation(w, loc); break;
    case VIEW_IMAGE:    drawBottomImage();          break;
  }
}

// Call after each real panel refresh, so the next refresh shows the next view.
static void nextBottomView() {
  bottomIndex = (bottomIndex + 1) % BOTTOM_VIEWS;
}
// ---------- end of bottom area ----------

// stale = true when the data is old because the last update failed:
// the update time in the header is then drawn white on red.
static void drawWeather(const Weather &w, const LocalReading &loc, bool locOk, bool stale = false) {
  char buf[16];
  startImage();

  // Header time: once NTP has set the clock, the real local time of the last good fetch.
  // Until then Open-Meteo's own time of the data (start of its 15-min slot), as before 0.14.
  if (clockSet && lastFetchTime > 0) {
    time_t local = lastFetchTime + w.utcOffsetSec;
    struct tm t;
    gmtime_r(&local, &t);   // gmtime, as the offset is already added
    snprintf(buf, sizeof(buf), "%02d/%02d %02d:%02d", t.tm_mday, t.tm_mon + 1, t.tm_hour, t.tm_min);
  } else {
    snprintf(buf, sizeof(buf), "%s %s", w.ddmm, w.hhmm);
  }
  LOG("Header time %s (%s)\n", buf, clockSet ? "fetch time, from the clock" : "data time, from Open-Meteo");
  drawHeader(buf, stale);

  drawWeatherIcon(w.code, ICON_X, ICON_Y);
  // "Partly cloudy" (13 chars x 11 px) is the longest and ends at x 197
  Paint_DrawString_EN(TEXT_X, 27, wmoText(w.code), &Font16, COL_BLACK, COL_WHITE);

  // Temperature and humidity: no titles, the units say what they are.
  // "-12.5C" ends at x 131, before the humidity at x 140.
  snprintf(buf, sizeof(buf), "%.1f", w.temp);
  drawReading(TEXT_X, 46, buf, "C");
  snprintf(buf, sizeof(buf), "%d", w.hum);
  drawReading(HUM_X, 46, buf, "%");

  // Feels is rounded like the indoor values, so "-12C" (49 px) stays left of the WIND tile.
  drawTitle(2, "FEELS");
  snprintf(buf, sizeof(buf), "%d", (int)lroundf(w.feels));
  drawReading(2, TILE_Y + 13, buf, "C");

  drawTitle(TEXT_X, "WIND");
  snprintf(buf, sizeof(buf), "%d", beaufort(w.wind));
  drawReading(TEXT_X, TILE_Y + 13, buf, "Bft");

  drawLocal(loc, locOk);
  drawDivider();
  drawBottom(&w, loc);
}

// Used when the very first fetch fails and there is no old data to show.
static void drawNoData(const LocalReading &loc, bool locOk) {
  startImage();
  drawHeader("No update", true);   // short enough not to cover a 10-char city name
  iconUnknown(ICON_X, ICON_Y);
  Paint_DrawString_EN(TEXT_X, 27, "No data", &Font16, COL_BLACK, COL_WHITE);
  drawLocal(loc, locOk);
  drawDivider();
  drawBottom(nullptr, loc);
}

// Shown while the WiFi setup portal is open, so the user knows what to join.
static void drawSetupScreen() {
  char buf[24];
  startImage();
  Paint_DrawRectangle(0, 0, EPD_WIDTH, 30, COL_BLACK, DOT_PIXEL_1X1, DRAW_FILL_FULL);
  Paint_DrawRectangle(0, 31, EPD_WIDTH, 35, COL_YELLOW, DOT_PIXEL_1X1, DRAW_FILL_FULL);
  Paint_DrawString_EN(8, 3, "WIFI SETUP", &Font24, COL_WHITE, COL_BLACK);
  Paint_DrawString_EN(8, 48, "Join WiFi:", &Font16, COL_WHITE, COL_BLACK);
  Paint_DrawString_EN(8, 68, SETUP_AP_NAME, &Font16, COL_RED, COL_WHITE);
  Paint_DrawString_EN(8, 88, "Pass " SETUP_AP_PASS, &Font16, COL_WHITE, COL_BLACK);
  Paint_DrawString_EN(8, 114, "Then open:", &Font16, COL_WHITE, COL_BLACK);
  Paint_DrawString_EN(8, 134, SETUP_AP_IP, &Font16, COL_RED, COL_WHITE);
  snprintf(buf, sizeof(buf), "Open for %u min", (unsigned)(SETUP_PORTAL_SECONDS / 60));
  Paint_DrawString_EN(8, 162, buf, &Font12, COL_WHITE, COL_BLACK);
  Paint_DrawString_EN(8, 176, "then weather starts", &Font12, COL_WHITE, COL_BLACK);
}

// Same shutdown steps every time the panel has been woken, so no path leaves it powered.
static void panelOff() {
  panelSleep();                // important: never leave the panel powered
  DEV_Delay_ms(2000);          // Waveshare: at least 2 s after sleep
  DEV_Module_Exit();
}

static void goToSleep(uint32_t seconds) {
  LOG("Deep sleep for %u s\n", (unsigned)seconds);
  esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
  // Arm the button only now, as the very last step: presses during the fetch and the
  // panel refresh do nothing, it only works once the chip is asleep.
  // If it is held right now, don't arm it, or it would wake the chip again at once.
  if (digitalRead(BUTTON_PIN) == HIGH) {
    esp_sleep_enable_ext0_wakeup(BUTTON_PIN, 0);   // 0 = wake when the pin goes LOW (pressed)
    // In deep sleep only the RTC part of the chip runs, so its own pull-up must hold the pin HIGH.
    rtc_gpio_pullup_en(BUTTON_PIN); // Needed to keep pin pulled HIGH when the panel is powered off. 
    rtc_gpio_pulldown_dis(BUTTON_PIN); // precaution: It guarantees "pulled up, not pulled down" no matter what ran before. It's also the pattern Espressif's own deep-sleep example uses.
  } else {
    LOG("Button held, timer wake only this time\n");
  }
#if DEBUG_LOG
  Serial.flush();   // let the last line finish printing before the chip sleeps
#endif
  esp_deep_sleep_start();
}

// Waits until WiFi is connected (with an IP address) or timeoutMs has passed.
// Polls every 100 ms, so a fast connect is noticed quickly. True = connected.
static bool waitForWifi(uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) delay(100);
  return WiFi.status() == WL_CONNECTED;
}

// Joins the WiFi network. Tries the fast way first (known channel + BSSID, no scan),
// then the normal way. On success remembers the router for the next wake.
static bool connectWifi(const String &ssid, const String &pass) {
  WiFi.mode(WIFI_STA);
  bool connected = false;

  // Fast connect, only if it is turned on and a previous wake saved the router.
  // Off: this block is skipped and the normal connect below runs, as before 0.13.
  if (WIFI_FAST_CONNECT && wifiChannel != 0) {
    LOG("Connecting to WiFi '%s' (fast, channel %u)...\n", ssid.c_str(), (unsigned)wifiChannel);
    WiFi.begin(ssid.c_str(), pass.c_str(), wifiChannel, wifiBssid);
    connected = waitForWifi(WIFI_FAST_CONNECT_MS);
    if (!connected) {
      // Router moved to another channel or was replaced: stop this try, scan normally.
      LOG("Fast connect failed, trying a normal connect\n");
      WiFi.disconnect();
    }
  }

  // Normal connect: the ESP32 scans for the network first.
  if (!connected) {
    LOG("Connecting to WiFi '%s'...\n", ssid.c_str());
    WiFi.begin(ssid.c_str(), pass.c_str());
    connected = waitForWifi(WIFI_CONNECT_MS);
  }

  // Remember the router for next time, or forget it so the next wake scans again.
  const uint8_t *bssid = WiFi.BSSID();
  if (connected && bssid != nullptr) {
    wifiChannel = WiFi.channel();
    memcpy(wifiBssid, bssid, sizeof(wifiBssid));
  } else {
    wifiChannel = 0;
  }
  return connected;
}

// ---------- clock from NTP ----------
// Until NTP sets it, time() only counts seconds since power-up. NTP gives UTC.

// Day number of a time: changes at 00:00 UTC. Used for "once per calendar day".
static int32_t utcDay(time_t t) {
  return (int32_t)(t / 86400);
}

// Should this online wake ask NTP for the time?
static bool ntpSyncDue() {
  if (!NTP_CLOCK_SYNC) return false;
  time_t now = time(nullptr);
  // All servers failed a short while ago: wait, so a network that blocks NTP
  // doesn't cost seconds of WiFi on every wake.
  if (lastNtpTry != 0 && now - lastNtpTry < (time_t)NTP_RETRY_MINUTES * 60) return false;
  if (!clockSet) return true;            // never set since power-up / reset
  return utcDay(now) != lastNtpDay;      // first online wake of a new day
}

// Asks one server and waits up to NTP_TIMEOUT_MS. True = its answer has set the clock.
// sntp_get_sync_status() reports COMPLETED only after a new answer. (Arduino's getLocalTime()
// would return true at once if the clock already shows a 2016+ date, even with no answer.)
static bool ntpTryServer(const char *server) {
  sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
  configTime(0, 0, server);   // 0, 0 = keep the clock in UTC; local time comes from the weather reply
  uint32_t t0 = millis();
  while (millis() - t0 < NTP_TIMEOUT_MS) {
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) return true;
    delay(50);
  }
  return false;
}

// Call while WiFi is on. If due, sets the clock from the first server that answers.
// A failure only keeps the old clock; the wake goes on as normal.
static void syncClockIfDue() {
  if (!ntpSyncDue()) {
    if (NTP_CLOCK_SYNC) LOG("Clock: NTP not due (synced today, or waiting to retry)\n");
    return;
  }
  uint32_t m0 = millis();
  time_t before = time(nullptr);
  for (const char *server : NTP_SERVERS) {
    if (ntpTryServer(server)) {
      // How far the clock moved, without the time spent waiting for answers.
      time_t jump = time(nullptr) - before - (time_t)((millis() - m0) / 1000);
      // lastFetchTime was taken on the old clock: move it by the same amount, so the
      // "fresh" check and the header time stay right.
      if (haveLast) lastFetchTime += jump;
      clockSet = true;
      lastNtpDay = utcDay(time(nullptr));
      lastNtpTry = 0;
      LOG("Clock: NTP ok via %s after %u ms, corrected by %ld s\n",
          server, (unsigned)(millis() - m0), (long)jump);
      return;
    }
    LOG("Clock: no answer from %s\n", server);
  }
  lastNtpTry = time(nullptr);
  LOG("Clock: NTP failed on all servers, retry in %u min\n", (unsigned)NTP_RETRY_MINUTES);
}

// Step 1 of a normal wake: WiFi on, one Open-Meteo request, WiFi off. True = w is filled.
static bool connectAndFetch(Weather &w) {
  bool ok = false;
  String ssid, pass;
  getWifiCredentials(ssid, pass);   // saved by the setup portal, or secrets.h
  uint32_t t0 = millis();

  if (connectWifi(ssid, pass)) {
    LOG("WiFi connected in %u ms, IP %s, RSSI %d dBm\n",
        (unsigned)(millis() - t0), WiFi.localIP().toString().c_str(), WiFi.RSSI());
    // Before the fetch, so lastFetchTime (set in setup() after this) is already on the new clock.
    syncClockIfDue();
    ok = fetchWeather(w, cfg.lat, cfg.lon);
    LOG("Fetch %s\n", ok ? "OK" : "FAILED");
    if (ok) {
      LOG("Weather: %.1f C (feels %.1f), hum %d%%, wind %.0f km/h (Bft %d), code %d (%s), %s %s\n",
          w.temp, w.feels, w.hum, w.wind, beaufort(w.wind), w.code, wmoText(w.code), w.ddmm, w.hhmm);
      LOG("Sea-level pressure %.1f hPa, map height %.0f m, sunrise %s, sunset %s\n",
          w.pressureMsl, w.elevation, w.sunrise, w.sunset);
      if (!w.haveDays) LOG("No forecast in the reply\n");
      for (int i = 0; i < 3 && w.haveDays; i++) {
        LOG("Day %d: %s code %d, %.0f/%.0f C, rain %d%%, wind %d Bft\n", i + 1, DAY_NAMES[w.days[i].wday % 7],
            w.days[i].code, w.days[i].tmax, w.days[i].tmin, w.days[i].rain,
            w.days[i].windBft == BFT_NONE ? -1 : w.days[i].windBft);   // -1 = missing
      }
      if (!w.haveHours) LOG("No hourly data in the reply\n");
      for (int i = 0; i < HOURS_SHOWN && w.haveHours; i++) {
        LOG("Hour %02d: %d C, %u%%\n", (w.hour0 + i) % 24, w.htemp[i], (unsigned)w.hhum[i]);
      }
    }
  } else {
    LOG("WiFi failed after %u ms (status %d)\n", (unsigned)(millis() - t0), (int)WiFi.status());
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  return ok;
}

void setup() {
#if DEBUG_LOG
  Serial.begin(115200);
  delay(200);
#endif
  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  bool buttonWake = (cause == ESP_SLEEP_WAKEUP_EXT0);   // woken by the push button
  LOG("\n=== Wake: cause=%d%s haveLast=%d errShown=%d failCount=%u ===\n",
      (int)cause, buttonWake ? " (button)" : "", haveLast, errShown, (unsigned)failCount);

  // After a button wake the pin is still owned by the RTC part; give it back so
  // digitalRead() works in goToSleep(). The pull-up keeps it HIGH while not pressed.
  rtc_gpio_deinit(BUTTON_PIN);
  pinMode(BUTTON_PIN, INPUT_PULLUP);

  // 0a. WiFi setup portal, only at power-up / reset. Timer and button wakes skip it.
  if (cause != ESP_SLEEP_WAKEUP_TIMER && !buttonWake) {
    LOG("Power-up: showing setup screen, then portal '%s' for %u s\n",
        SETUP_AP_NAME, (unsigned)SETUP_PORTAL_SECONDS);
    if (DEV_Module_Init() == 0) {
      drawSetupScreen();
      panelInit();
      panelDisplay(img);
      panelOff();
    } else {
      LOG("DEV_Module_Init failed, portal runs without setup screen\n");
      DEV_Module_Exit();
    }
    // The portal may switch to another network, so the saved router is no longer valid.
    wifiChannel = 0;
    bool saved = runWifiSetupPortal(SETUP_PORTAL_SECONDS);
    LOG(saved ? "New settings saved\n" : "Setup portal closed, keeping current settings\n");
  }

  // Settings from flash, read after the portal so new values apply right away.
  loadSettings(cfg);
  LOG("Location: '%s' (%.2f, %.2f), refresh every %u min, picture view %s\n",
      cfg.city, cfg.lat, cfg.lon, (unsigned)cfg.refreshMin,
      (cfg.flags & FLAG_SHOW_IMAGE) ? "on" : "off");

  // 0b. indoor sensor (independent of WiFi, so it is available even if the fetch fails)
  LocalReading loc = {0, 0, NAN, NAN};
  bool locOk = readLocalSensor(loc);
  if (locOk) LOG("Indoor: %.1f C, %.0f %%\n", loc.temp, loc.hum);
  else       LOG("Indoor sensor read failed\n");
  bool pressOk = readPressureSensor(loc);   // false = loc.pressure is NAN
  if (pressOk) LOG("Pressure: %.1f hPa (station)\n", loc.pressure);
  else         LOG("Pressure sensor not found or read failed\n");

  // 1. Weather: reuse the last fetch if it is still fresh, otherwise go online.
  // Only after a deep-sleep wake: a power-up has no saved weather (and the portal may
  // have changed the location).
  bool sleepWake = (cause == ESP_SLEEP_WAKEUP_TIMER || buttonWake);
  time_t age = time(nullptr) - lastFetchTime;   // seconds since the last good fetch
  bool fresh = sleepWake && haveLast && age < (time_t)MIN_FETCH_INTERVAL_MINUTES * 60;

  Weather w;
  bool ok;
  if (fresh) {
    // Same data Open-Meteo would send now: no WiFi, just redraw it.
    LOG("Last fetch %ld s ago (< %u min): skipping WiFi\n", (long)age, (unsigned)MIN_FETCH_INTERVAL_MINUTES);
    w = lastW;
    ok = true;
  } else {
    ok = connectAndFetch(w);
    if (ok) lastFetchTime = time(nullptr);   // start of the "fresh" window
  }

  // Count failures in a row; a good fetch starts the count again.
  if (ok) failCount = 0;
  else if (failCount < MAX_FAIL_COUNT) failCount++;
  if (!ok) LOG("Failure %u in a row, next retry in %u min\n", (unsigned)failCount, (unsigned)(retrySeconds() / 60));

  // Sea-level pressure needs the location's elevation from Open-Meteo: from this fetch,
  // or from the last good one if this one failed. Before the first good fetch it stays
  // NAN and the screen shows "--" (the raw value is still shown as AT SENSOR in view 3).
  float elev = ok ? w.elevation : (haveLast ? lastW.elevation : NAN);
  if (pressOk && !isnan(elev)) {
    loc.seaLevelPressure = seaLevelPressure(loc.pressure, elev);
    LOG("Pressure: %.1f hPa at sea level (elevation %.0f m)\n", loc.seaLevelPressure, elev);
  }
  bool seaOk = !isnan(loc.seaLevelPressure);   // false = INDOOR box shows "--" for pressure
#if DEBUG_LOG
  // Height from pressure (bottom view 3), logged here so it shows on every wake.
  float msl = ok ? w.pressureMsl : (haveLast ? lastW.pressureMsl : NAN);
  if (pressOk && !isnan(msl)) {
    LOG("Height from pressure: %.0f m (sea-level pressure %.1f hPa from Open-Meteo)\n",
        altitudeFromPressure(loc.pressure, msl), msl);
  }
#endif

  // Would the indoor box look different from what is on the screen now?
  int newTemp = (int)lroundf(loc.temp);
  int newHum = (int)lroundf(loc.hum);
  int newPress = seaOk ? (int)lroundf(loc.seaLevelPressure) : 0;
  bool indoorChanged = (locOk != shownLocOk) ||
                       (locOk && (newTemp != shownTemp || newHum != shownHum)) ||
                       (seaOk != shownPressOk) || (seaOk && newPress != shownPress);

  if (ok) {
    lastW = w;       // remember for later failed attempts (survives deep sleep)
    haveLast = true;
  } else if (errShown && !indoorChanged && !buttonWake) {
    // (a button press always redraws, so the user sees the next bottom view)
    LOG("Still failing, indoor unchanged, red 'Updated' line already on screen: skipping panel refresh\n");
    // Nothing on the screen would change; don't redo a 15-20 s refresh every retry.
    // If the indoor reading changed, fall through and redraw the old weather with the new indoor values.
    // Wake the panel by reset (image stays) so it can be put to sleep the same way.
    // Not needed while the panel is already asleep from the last run:
    // DEV_Module_Init();
    // panelInit();
    // panelOff();
    goToSleep(retrySeconds());
  }

  // 2. draw + refresh
  if (DEV_Module_Init() != 0) {
    LOG("DEV_Module_Init failed\n");
    DEV_Module_Exit();           // panel not initialised, so skip its sleep command (it would wait on BUSY)
    goToSleep(retrySeconds());
  }
  if (ok) {
    LOG("Drawing fresh weather\n");
    drawWeather(w, loc, locOk);
  } else {
    // redraw the last known weather (or a "No data" page) with the red "Updated" line
    LOG("Drawing %s with red status line\n", haveLast ? "last known weather" : "'No data' page");
    if (haveLast) drawWeather(lastW, loc, locOk, true); else drawNoData(loc, locOk);
  }
  errShown = !ok;
#if DEBUG_LOG
  uint32_t tr = millis();   // only used for the refresh timing log
#endif
  LOG("Refreshing panel (takes ~15-20 s)...\n");
  panelInit();
  panelDisplay(img);
  LOG("Refresh done in %u ms\n", (unsigned)(millis() - tr));
  panelOff();
  LOG("Panel asleep\n");

  // The panel now shows this indoor reading; remember it for the next "changed?" check.
  shownLocOk = locOk;
  shownTemp = newTemp;
  shownHum = newHum;
  shownPressOk = seaOk;
  shownPress = newPress;
  // The bottom area alternates: the next refresh shows the next view.
  nextBottomView();

  // 3. sleep until next refresh (retry sooner if this attempt failed)
  goToSleep(ok ? (uint32_t)cfg.refreshMin * 60 : retrySeconds());
}

void loop() {}
