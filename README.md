# ESP32 e-Paper Weather Station

A low-power weather station built on an ESP32 and a Waveshare 1.54" (G) 4-colour e-paper display.
It shows the current outdoor weather from an online forecast service together with indoor
temperature, humidity and air pressure from local sensors. Between updates the ESP32 deep-sleeps and the
panel is powered down, so the image stays on screen while drawing almost no power.
Initial Implementation is based on the examples and libraries provided by Waveshare website.
Other useful source was: https://esp32io.com/tutorials/
Screen design, code architecture and features is mainly decided by human (me).
Claude code is used as coding assistant.

Current version: **0.14** (see [Version history](#version-history)).

## What it shows

- **Header:** city name on the left, date and time of the last successful update on the right
  (the real local time of the fetch once the clock is set from NTP, see [Clock](#clock))
- **Weather icon** on the left, with the condition text (e.g. "Partly cloudy") to its right
- **Outdoor temperature and humidity**, without titles (the units say what they are)
- **FEELS:** "feels like" temperature, in whole degrees
- **WIND:** wind force in Beaufort (0-12 Bft). Open-Meteo has no Beaufort option, so the
  ESP32 converts it from km/h.
- **INDOOR** (boxed, with the word written vertically on the right): temperature and
  humidity from the DHT22, and below them the air pressure from the BMP280 in hPa
  (`--` for a sensor that can't be read). The pressure is converted to **sea level**, like
  weather reports, using the elevation Open-Meteo returns for the location. Until the first
  good update it shows `--`, since the elevation isn't known yet. The raw value at the
  sensor is always shown as AT SENSOR in [view 3](#view-3-height-pressure-sun).

Numbers are black and their units (C, %, Bft, hPa) are red, so they are easy to tell apart.
The current weather takes the top half of the screen. The **bottom area** (below the
divider, 200×94 px) switches view on every refresh:

1. **3-day forecast:** today and the next 2 days, each with the day name, icon,
   max/min temperature, chance of rain and the day's highest wind force (Bft).
2. **Hourly graph:** temperature (red) and humidity (black) for the next 12 hours, with
   each one's min..max at the top and the hour every 3 hours along the bottom.
3. **Height, pressure, sun:** the sensor's height worked out from air pressure next to the
   map height, the air pressure as measured and at sea level, and today's sunrise and
   sunset. See [View 3: height, pressure, sun](#view-3-height-pressure-sun).
4. **Picture (optional, off by default):** an image from `bottom_image.cpp` (a sample
   picture at first; see [Custom picture](#custom-picture)). Turn it on with
   *Show the picture view* in the [setup portal](#setup-portal); while it is off, the
   rotation skips it.

### Screen layout

```
+------------------------------+
|ATHENS            07/10 21:45 |  black header: city, last update
|==============================|  yellow line
| (icon)  Partly cloudy        |  condition text
| (icon)  23.5C     65%        |  outdoor temperature, humidity
|                 +-----------+|
|FEELS   WIND     |22C 55%   I||  tile titles; indoor T/H
|21C     4Bft     |1013hPa   N||  values, units in red; pressure
|-----------------+-----------+|  divider (y 105) = bottom of the box
|  SAT   |   SUN    |   MON    |  bottom area, view 1: 3-day forecast
| (icon) |  (icon)  |  (icon)  |
| 24/15C |  22/14C  |  19/12C  |  max/min
|10% 3Bft| 60% 5Bft | 80% 2Bft |  chance of rain, max wind
+------------------------------+  (view 2: hourly graph, view 3: see below, view 4: picture)
```

View 3 in the bottom area:

```
|------------------------------|  divider
|HEIGHT        MAP HEIGHT      |  titles
|152m          160m            |  height from pressure, ground height of the place
|AT SENSOR     SEA LEVEL       |  titles
|1001hPa       1013hPa         |  pressure as measured, converted to sea level
| (sun) 06:58 - 17:12 (moon)   |  today's sunrise and sunset
+------------------------------+
```

### View 3: height, pressure, sun

| Value | What it shows |
|---|---|
| **HEIGHT** | How high the sensor is above sea level, worked out from air pressure. The BMP280 reading is compared with the sea-level pressure Open-Meteo reports for the location right now (`pressure_msl`). Air pressure drops by about 1 hPa for every 8 m you go up, so the difference between the two gives the height. It includes the floor you are on. Accuracy is about ±10-20 m, mostly from the sensor's ±1 hPa. |
| **MAP HEIGHT** | The ground height at the set latitude and longitude, from Open-Meteo's terrain data. It is fixed for the place and does not change with the weather. HEIGHT minus MAP HEIGHT is roughly how high the sensor sits above the ground, plus the measurement error. |
| **AT SENSOR** | The real air pressure where the sensor is ("station pressure"). It is lower the higher up you are, so it can't be compared with weather reports directly. |
| **SEA LEVEL** | The AT SENSOR value converted to what it would be at sea level, using MAP HEIGHT. Weather reports give pressure this way, so it can be compared between places. It is the same number as in the INDOOR box. |
| **Sun / moon line** | Today's sunrise (red sun) and sunset (black moon) at the set location, in local 24-hour time, from Open-Meteo. |

Values that can't be shown appear as `--` (`--:--` for the times):

- **No BMP280 reading:** HEIGHT, AT SENSOR and SEA LEVEL.
- **No good update yet** since the last reset: HEIGHT, MAP HEIGHT, SEA LEVEL and the times.
- **Polar day or night** (no sunrise or sunset): the times.

The values from Open-Meteo (sea-level pressure, map height, sunrise and sunset) are saved
in RTC memory after every good update. When later updates fail, they stay on screen. The
times may then be from an earlier day, but they change by only a minute or two a day.
RTC memory is RAM, so writing it on every update does not wear out the chip. The sensor
values are read again on every wake.

The bottom area is drawn by `drawBottom()` in the "bottom area" section of the `.ino`.
To add another view, add it to the `BottomView` enum, write a `drawBottom...()` function,
add a `case` in `drawBottom()` and list it in `BOTTOM_ROTATION`. To make it optional,
give it a flag bit in `settings.h`, a checkbox in the portal and a line in `viewEnabled()`.

### Custom picture

The picture is stored in `bottom_image.cpp` / `bottom_image.h`, which are generated by
`tools/img2epd.ps1` (Windows PowerShell, nothing to install). To use your own picture:

```
powershell -ExecutionPolicy Bypass -File tools\img2epd.ps1 -In C:\path\to\picture.png
```

The script scales the picture to fit 200×94 px, maps every pixel to the nearest of the 4
panel colours (black, white, yellow, red) and overwrites both files. Then upload the
sketch again. Simple flat-colour pictures (logos, drawings) work best; photos lose most
detail. `-Demo` recreates the sample picture.

## How it works

At power-up or reset (not when waking from deep sleep) it first opens the
[setup portal](#setup-portal) for 2 minutes.

The ESP32 wakes when the refresh period is over, or right away when the
[push button](#push-button) is pressed. Each time it wakes it:

1. Reads the indoor sensors (DHT22, BMP280).
2. Connects to WiFi and fetches current weather from [Open-Meteo](https://open-meteo.com/) (no API key needed).
   The request asks only for the 12 hours the graph shows, which keeps the reply small.
   After the first good connect it remembers the router (channel and BSSID) and rejoins it
   directly on later wakes, without scanning, which takes well under 1 s. If that fails
   (the router changed channel or was replaced) it connects the normal way.
   `WIFI_FAST_CONNECT = false` in the `.ino` turns this off.
   Once per day (UTC date), the first wake that goes online also sets the clock from NTP
   before the fetch (see [Clock](#clock) below).
3. Redraws the display, puts the panel to sleep, then deep-sleeps until the next update.

**Fresh data is reused:** Open-Meteo's current values only change every 15 minutes. If the
last good fetch is less than `MIN_FETCH_INTERVAL_MINUTES` old (default 14, set in the `.ino`),
for example after a button press right after a refresh, step 2 is skipped and WiFi stays off.
The screen is redrawn from the saved weather with fresh indoor values and the next bottom
view, and the header keeps the time of that fetch. Set it to 0 to fetch on every wake.
A power-up or reset always fetches.

<a id="clock"></a>**Clock:** the ESP32 has no clock that knows the date by itself, so once per
calendar day (UTC date) an online wake asks an NTP time server. It tries `pool.ntp.org`, then
`time.google.com`, then `time.cloudflare.com` (`NTP_SERVERS` in the `.ino`), waiting up to 3 s
for each, and stops at the first answer. The clock keeps running through deep sleep.
- **Header time:** once NTP has worked, the header shows the real local time of the last good
  fetch (local time via Open-Meteo's `utc_offset_seconds`, so it follows summer time). Until NTP
  has worked once since power-up / reset, it shows Open-Meteo's own time of the data instead
  (the start of its 15-minute slot, up to 15 min earlier), as before 0.14.
- **If NTP fails:** the weather update goes on as normal and the old clock is kept. The servers
  are tried again after `NTP_RETRY_MINUTES` (60), so a network that blocks NTP doesn't cost
  WiFi time on every wake. `NTP_CLOCK_SYNC = false` in the `.ino` turns the clock off.

When the update fails (no WiFi or the API is unreachable):

- **After at least one good update:** the last known weather stays on screen and the
  update time in the header turns white on red.
- **If no data was ever fetched:** the header shows a red "No update", and "No data"
  appears next to a "?" icon. The indoor reading is still shown.
- **Retries back off:** each failure in a row waits one step longer (1, 2, 3 ... minutes,
  up to 15 steps), so a long outage doesn't drain the battery.
- **No needless refreshes:** while it keeps failing, the panel is only refreshed again
  if the indoor reading on screen would change. Each full refresh takes 15-20 s.
  A button press always redraws, so it still moves on to the next bottom view.

Values that must survive deep sleep (last weather, failure count, what is on screen) are kept in RTC memory.
A reset or power loss clears them. The settings from the setup portal (WiFi, location,
options) are kept in flash and are never cleared.

## Hardware

| Part | Notes |
|---|---|
| ESP32 dev board | "ESP32 Dev Module" (ESP32-WROOM-32)  |
| Waveshare 1.54" e-Paper (G) | 200×200, black / white / yellow / red ((https://www.waveshare.com/wiki/1.54inch_e-Paper_Module_(G)_Manual)) |
| DHT22 (AM2302) module | temperature and humidity |
| BMP280 module (I2C) | air pressure |
| Push button (normally open) | refresh now; optional 100 kΩ resistor and 100 nF capacitor |
| Jumper wires, USB cable | |

## Wiring

GPIO numbers match the `Dxx` labels on most ESP32 dev boards.

Overview (the tables below are the exact reference; keep both in sync when a pin changes):

```mermaid
flowchart LR
  subgraph EPD["Waveshare 1.54 inch e-Paper (G)"]
    E_VCC[VCC]
    E_GND[GND]
    E_DIN[DIN]
    E_CLK[CLK]
    E_CS[CS]
    E_DC[DC]
    E_RST[RST]
    E_BUSY[BUSY]
  end

  subgraph ESP["ESP32 Dev Module"]
    P_3V3[3V3]
    P_GND[GND]
    P14[GPIO14]
    P13[GPIO13]
    P15[GPIO15]
    P27[GPIO27]
    P26[GPIO26]
    P25[GPIO25]
    P32[GPIO32]
    P21[GPIO21]
    P22[GPIO22]
    P33[GPIO33]
    P12["GPIO12 (leave free)"]
  end

  subgraph DHT["DHT22"]
    D_VCC["+ / VCC"]
    D_DATA[OUT / DATA]
    D_GND["- / GND"]
  end

  subgraph BMP["BMP280 (I2C)"]
    B_VCC[VCC / VIN]
    B_SDA[SDA]
    B_SCL[SCL]
    B_GND[GND]
  end

  subgraph BTN["Push button"]
    K_A["pin 1"]
    K_B["pin 2"]
  end

  %% e-Paper (left) to ESP32
  E_VCC --- P_3V3
  E_GND --- P_GND
  E_DIN ---|SPI MOSI| P14
  E_CLK ---|SPI clock| P13
  E_CS ---|chip select| P15
  E_DC ---|data / command| P27
  E_RST ---|reset| P26
  E_BUSY ---|busy| P25

  %% ESP32 to the sensors (right)
  P_3V3 --- D_VCC
  P32 ---|data| D_DATA
  P_GND --- D_GND
  D_DATA -.-|bare sensor only| R["10 kΩ pull-up to 3V3"]

  P_3V3 --- B_VCC
  P21 ---|I2C data| B_SDA
  P22 ---|I2C clock| B_SCL
  P_GND --- B_GND

  %% Normally-open button, GPIO33 to GND (internal pull-up, wakes from deep sleep)
  P33 ---|"press = refresh now"| K_A
  P_GND --- K_B
  K_A -.-|optional| R2["100 kΩ pull-up to 3V3"]
  K_A -.-|optional, across the button| C1["100 nF to GND"]

  classDef power fill:#f8d7da,stroke:#c0392b,color:#000
  classDef ground fill:#d6d8db,stroke:#333,color:#000
  classDef free fill:#fff3cd,stroke:#b8860b,color:#000,stroke-dasharray:4 3
  class E_VCC,P_3V3,D_VCC,B_VCC power
  class E_GND,P_GND,D_GND,B_GND ground
  class P12,R,R2,C1 free
```

The yellow dashed parts are optional or must stay free: the DHT22 pull-up (bare sensor
only), the button's resistor and capacitor (see [Push button](#push-button)), and GPIO12.

### e-Paper display

| e-Paper pin | ESP32 pin | Function |
|---|---|---|
| VCC  | 3V3 | 3.3 V |
| GND  | GND | |
| DIN  | GPIO14 | SPI MOSI |
| CLK  | GPIO13 | SPI clock |
| CS   | GPIO15 | chip select |
| DC   | GPIO27 | data / command |
| RST  | GPIO26 | reset |
| BUSY | GPIO25 | busy flag |

Set the **BS** jumper on the display board to **0** (4-line SPI). The pins are defined in `DEV_Config.h`.

### DHT22 sensor

| DHT22 pin | ESP32 pin | Note |
|---|---|---|
| + / VCC | 3V3 | Use 3.3 V, not 5 V, so the data line stays at a safe level |
| OUT / DATA | GPIO32 | Set by `DHT22_PIN` in `local_sensor.cpp` |
| - / GND | GND | |

Most DHT22 modules already have a pull-up resistor on the data line.
A bare 4-pin sensor needs about 10 kΩ between DATA and 3V3.

### BMP280 sensor

| BMP280 pin | ESP32 pin | Note |
|---|---|---|
| VCC / VIN | 3V3 | |
| GND | GND | |
| SDA | GPIO21 | Set by `BMP_SDA` in `local_sensor.cpp` |
| SCL | GPIO22 | Set by `BMP_SCL` in `local_sensor.cpp` |

The sketch tries I2C address 0x76 and 0x77 (set by the SDO pin on the module), and accepts
a BME280 too, since some boards sold as "BMP280" carry one. The sensor runs in forced
mode: it takes one reading when asked and then sleeps, so it draws almost nothing while
the ESP32 deep-sleeps. Module boards already have the I2C pull-up resistors.

### Push button

| Button pin | ESP32 pin | Note |
|---|---|---|
| pin 1 | GPIO33 | Set by `BUTTON_PIN` in `ESP32_WEATHER_EPAPER.ino` |
| pin 2 | GND | |

A press while the ESP32 deep-sleeps wakes it at once. It reads the sensors, fetches the
weather and refreshes the screen, which also moves the bottom area on to the next view.
After that it sleeps a full refresh period again. If the last fetch is less than
`MIN_FETCH_INTERVAL_MINUTES` old, it skips the fetch and redraws the saved weather (see
[How it works](#how-it-works)).

- **Only while asleep:** the button is armed as the very last step before deep sleep.
  Presses while the ESP32 is awake (setup portal, fetch, the 15-20 s refresh) do nothing.
- **Held button:** if the button is still pressed when the ESP32 goes to sleep, it is not
  armed for that sleep (it would wake the chip again at once). That sleep ends on the timer.
- **No 3-minute guard yet:** Waveshare asks for at least 3 minutes between refreshes, but
  a press right after a refresh starts another one. Don't press it repeatedly (see `TODO.md`).
- A button wake never opens the setup portal. Use EN (reset) for that.

**Why a pull-up?** One side of the button goes to GND, so a press pulls GPIO33 LOW. When the
button is not pressed, the pin is connected to nothing. Such a "floating" input picks up
electrical noise and can read LOW by chance, which would wake the ESP32 at random. A
pull-up resistor to 3V3 holds the pin HIGH until the button pulls it LOW.

**No resistor needed:** the sketch turns on the ESP32's own internal pull-up (about 45 kΩ),
both while awake and in deep sleep, so the two wires above are enough.

**Optional, recommended for long wires or a noisy place:**

```
3V3 ──[100 kΩ]──┬──────────── GPIO33
                │
             ┌──┴──┐
          button  100 nF
             └──┬──┘
                │
GND ────────────┴────────────
```

- **100 kΩ from GPIO33 to 3V3:** an external pull-up, in parallel with the internal one.
  It keeps the pin HIGH even if the internal pull-up is not set up, for example during
  boot, and makes it less sensitive to noise. It draws nothing while the button is up.
  During a press it draws only 33 µA.
- **100 nF across the button (GPIO33 to GND):** smooths the contact bounce of the button and
  short noise spikes on the wire, so they don't cause false wake-ups.

### Pins to keep free

- **GPIO12:** leave unconnected. It is a strapping pin and can block boot or flashing.
- **GPIO33** is used by the push button. Keep it for that even if no button is fitted.

## Software setup

1. **Get the code:** clone the repo or download the ZIP. The sketch is in the
   `ESP32_WEATHER_EPAPER/` subfolder. Open `ESP32_WEATHER_EPAPER/ESP32_WEATHER_EPAPER.ino`
   in the Arduino IDE. The outer folder can have any name.
2. **Arduino IDE** with the ESP32 board package (Espressif) installed.
3. **Libraries** (Library Manager):
   - `ArduinoJson` (v7)
   - `DHT sensor library` by Adafruit (also install `Adafruit Unified Sensor` when asked)
   - `Adafruit BMP280 Library` (also install `Adafruit BusIO` when asked)
4. **WiFi credentials and location:** set them from your phone with the
   [setup portal](#setup-portal), no code change needed. Optional: to build in a default
   WiFi, copy `secrets.example.h` to `secrets.h` in the sketch folder and fill it in.
   `secrets.h` is in `.gitignore`, so it is never committed.
5. **Settings** at the top of `ESP32_WEATHER_EPAPER.ino`:

   | Setting | Default | Meaning |
   |---|---|---|
   | `RETRY_MINUTES` | `1` | Base retry wait after a failure |
   | `MAX_FAIL_COUNT` | `15` | Maximum backoff steps |
   | `SETUP_PORTAL_SECONDS` | `120` | How long the WiFi setup portal stays open after power-up |
   | `DEBUG_LOG` | `1` | `1` = progress on the Serial Monitor (115200 baud), `0` = silent for battery use |

   The default location (used until the portal saves one) and the quick-fill buttons
   on the setup page are `LOCATION_PRESETS` in `settings.cpp`. The first entry is the default.
   The default refresh period (15 min) and its limits (3 to 1440 min) are `REFRESH_*` in
   `settings.h`.

6. **Board:** Tools → Board → *ESP32 Dev Module*, select the COM port, then Upload.

Keep the sketch folder named `ESP32_WEATHER_EPAPER`. The Arduino IDE needs it to match the `.ino` file name.

## Setup portal

After every power-up or press of EN (reset), the display shows a **WIFI SETUP** screen and
the ESP32 opens its own WiFi network for 2 minutes:

1. On your phone, join the WiFi network **`Weather-Setup`**, password **`44444444`**
   (also shown on the screen; change `SETUP_AP_PASS` in `wifi_setup.h`, at least 8 characters).
2. The setup page usually opens by itself. If not, open **http://192.168.4.1** in the browser.
3. Fill in the page (it shows the values stored now) and press **Save**.
   Press **Skip** to keep everything as it is and start right away.

The page has four parts:

| Part | Fields |
|---|---|
| **WiFi** | Network name and password. Leave the name empty to keep the current network. |
| **Location** | Name shown in the header (up to 10 plain ASCII characters, spaces at the ends are removed), latitude (-90 to 90) and longitude (-180 to 180). A **Fill in ATHENS** button fills in all three. |
| **Updates** | *Refresh every*: minutes between screen updates, 3 to 1440 (default 15). Waveshare recommends at least 3; longer means longer battery life. |
| **Bottom area** | *Show the picture view* (view 4): ticked = the picture is part of the rotation, not ticked (default) = it is skipped. |

The station then connects and shows the weather. If nobody connects within 2 minutes, it
continues with the saved settings. Everything is stored in the ESP32's flash (NVS), so it
survives deep sleep, resets and power loss. On/off options share one byte (`flags`, one
bit per option; bit 0 = picture view). Wake-ups from deep sleep (timer or push button) never
open the portal, so it costs no battery in normal running.

The ESP32 only supports 2.4 GHz WiFi. If the password was wrong, press EN and set it again.

### Finding the latitude and longitude

- Open-Meteo's geocoding (free, no key): open this in a browser, with your place as `name`:
  `https://geocoding-api.open-meteo.com/v1/search?name=Athens&count=5&language=en&format=json&countryCode=GR`
  and copy `latitude` and `longitude` from the right entry (check `country` and `admin1`
  if several places share the name). `&countryCode=GR` is optional: it keeps only places in
  that country (2-letter ISO code, e.g. `IT`, `DE`, `US`). Leave it out to search all countries.
- Or Google Maps: right-click the spot; the first line of the menu is `lat, lon`
  (click it to copy).

The setup page shows the same link, but the `Weather-Setup` network has no internet, so
open the link on another device (or on the phone with mobile data) and type the numbers in.
Two decimals are enough (about 1 km); the sketch sends only two anyway. South and west are
negative, e.g. New York is `40.71`, `-74.01`.

## First start

1. Open the Serial Monitor at 115200 baud.
2. Press EN (reset) on the ESP32 and set up WiFi and the location as described above.
3. You should see the indoor reading, `WiFi connected`, `Fetch OK`, and then the panel
   refresh, which takes about 15-20 s.
4. The ESP32 then deep-sleeps for the refresh period set in the portal (default 15 min)
   and repeats.

**Troubleshooting**

| Symptom | Check |
|---|---|
| Upload fails with "Wrong boot mode" | Hold BOOT, tap EN, release BOOT, then upload again |
| `Indoor sensor read failed`, `--` on screen | DHT22 data wire on GPIO32, 3V3 power, pull-up resistor |
| `Pressure sensor not found`, `--hPa` on screen | BMP280 SDA on GPIO21, SCL on GPIO22, 3V3 power |
| Pressure a few hPa off from weather reports | Open-Meteo's elevation is for the area, not your floor: about 1 hPa per 8 m of height difference |
| `WiFi failed` | Press EN and re-enter WiFi name and password in the setup portal; the ESP32 only supports 2.4 GHz WiFi |
| Display stays blank | Wiring, BS jumper at 0, BUSY pin connected |
| Button does nothing | Wait until the refresh is over and the ESP32 sleeps (presses while awake are ignored); button between GPIO33 and GND. The log shows `cause=2 (button)` on a button wake |
| Refreshes by itself, `cause=2 (button)` in the log | Noise on the button wire: add the optional 100 kΩ pull-up and 100 nF capacitor, keep the wires short |

## Project files

All code is in the `ESP32_WEATHER_EPAPER/` sketch folder.

| File | Purpose |
|---|---|
| `ESP32_WEATHER_EPAPER.ino` | Main program: WiFi, fetch, layout, sleep and retry logic |
| `local_sensor.cpp/.h` | Indoor sensor reading (DHT22, BMP280), sea-level and height-from-pressure conversion |
| `weather_icons.cpp/.h` | Weather icons drawn for each condition, plus the sunrise/sunset icons |
| `panel.h` | The one place that names the display: size, colours and panel calls |
| `wifi_setup.cpp/.h` | Setup portal (access point, web page, saving WiFi credentials and settings) |
| `settings.cpp/.h` | Stored settings: location, option flags, location presets |
| `bottom_image.cpp/.h` | Picture for the bottom area (generated, do not edit by hand) |
| `tools/img2epd.ps1` (repo root) | Converts a picture into `bottom_image.cpp/.h` |
| `secrets.example.h` | Template for the optional `secrets.h` (default WiFi credentials) |
| `EPD_1in54g.*`, `DEV_Config.*`, `GUI_Paint.*`, `font*.cpp`, `fonts.h` | Waveshare display driver and drawing library |
| `TODO.md` (repo root) | Planned improvements |

## Other displays

The sketch is set up for the 1.54" (G) panel: 200×200 pixels and 4 colours. To support
another Waveshare panel, swap the driver files and update `panel.h`, which holds the panel's
size, colours (`COL_WHITE`, `COL_BLACK`, `COL_RED`, `COL_YELLOW`) and init, display and sleep
calls. A panel with fewer colours maps the missing ones to a colour it has. Items at the right
and bottom edges follow `EPD_WIDTH` and `EPD_HEIGHT`, but fonts have a fixed size, so a much
smaller screen still needs layout changes. Also regenerate `bottom_image.cpp`, as it stores
the panel's raw colour codes.

## Version history

### 0.14
- Clock from NTP once per calendar day (UTC date), on a wake that is online anyway, before the
  weather fetch. Three servers are tried in order (`NTP_SERVERS`, 3 s each); if all fail, the
  next try waits `NTP_RETRY_MINUTES` (60). A failure never fails the wake. On/off with
  `NTP_CLOCK_SYNC` in the `.ino`. See [Clock](#clock).
- The header shows the real local time of the last good fetch once the clock is set, instead of
  Open-Meteo's data time (up to 15 min earlier). Until NTP has worked once since power-up /
  reset, it shows the data time as before.

### 0.13
- Faster WiFi connect: the router's channel and BSSID are kept in RTC memory after a good
  connect, so later wakes join it directly instead of scanning all channels (usually well
  under 1 s instead of 1-3 s). If the fast try fails within 5 s, a normal connect follows.
  On/off with `WIFI_FAST_CONNECT` in the `.ino`.

### 0.12
- Fetch less: the request asks only for the 12 hours the graph shows (`forecast_hours=12`)
  instead of 3 days of hourly data, so the reply is much smaller.
- A wake less than `MIN_FETCH_INTERVAL_MINUTES` (default 14) after the last good fetch skips WiFi
  and redraws the saved weather with fresh indoor values and the next bottom view.
  Open-Meteo's current values only change every 15 minutes anyway. 0 = always fetch.

### 0.11
- Push button on GPIO33 to GND. A press during deep sleep wakes the ESP32 for a refresh
  right away, which also shows the next bottom view. Presses while it is awake are ignored.
  It uses the internal pull-up, so no resistor is needed (optional 100 kΩ + 100 nF for
  noisy setups). See [Push button](#push-button).
- A button wake never opens the setup portal, and always redraws the panel, even while updates
  keep failing.

### 0.10
- New bottom view 3 shows the height worked out from air pressure next to Open-Meteo's
  map height, the pressure as measured and at sea level, and today's sunrise and sunset
  with new sun and moon icons. See [View 3](#view-3-height-pressure-sun).
- The picture moves from view 3 to view 4. It is still optional in the setup portal.
- The INDOOR pressure shows `--` until the first good update, instead of the raw sensor
  value, which is much lower than sea-level pressure and easy to misread.
- The fetch also asks Open-Meteo for `pressure_msl` (current) and `sunrise`/`sunset`
  (daily). They are kept in RTC memory like the rest of the weather, so they survive failed updates.

### 0.9
- The 3-day forecast shows each day's highest wind force in Beaufort next to the chance of
  rain. It comes from Open-Meteo's daily `wind_speed_10m_max`: sustained wind (not gusts)
  10 m above ground, the standard height the Beaufort scale is defined for, the same as
  the WIND tile. Today's column shows the day's peak, so it can be higher than the WIND
  tile, which is the wind right now. A missing value shows `--`.

### 0.8
- Wiring diagram (Mermaid) at the top of the Wiring section: e-paper, DHT22 and BMP280
  wired to the ESP32, power and ground colour-coded, GPIO12 marked as "leave free". The
  planned push button on GPIO33 is drawn dashed. Documentation only, no firmware change.

### 0.7
- The refresh period is set in the setup portal ("Updates" section) and stored in flash,
  instead of `REFRESH_MINUTES` in the code. Whole minutes, 3 to 1440; the default is
  15 min (`REFRESH_*` in `settings.h`). Out-of-range values are refused by the page and
  clamped when read from flash, so the panel never refreshes more often than every 3 min.

### 0.6
- Indoor air pressure from a BMP280 on I2C (GPIO21 / GPIO22), shown in hPa under the indoor
  temperature and humidity. It is converted to sea level with the elevation from Open-Meteo.
- The INDOOR tile is now a box with the title written vertically on its right side.
- A change in pressure also counts as "indoor changed" for the refresh-skip check while
  updates fail.
- The forecast view shows today and the next 2 days (was tomorrow and the 2 days after).

### 0.5
- Location (name, latitude, longitude) is set in the setup portal and stored in flash,
  instead of `CITY` / `LAT` / `LON` in the code. The name is limited to 10 characters and
  trimmed. A "Fill in ATHENS" button fills in the default (presets in `settings.cpp`).
- The setup page links to Open-Meteo's geocoding search for finding the coordinates.
- The picture view in the bottom area is optional: a checkbox in the setup portal, off by
  default. On/off options are stored as bits of one `flags` byte (bit 0 = picture view).
- One Save button for all settings; an empty WiFi name keeps the current network.
- The header shows "No update" instead of "Update failed" when no weather was ever fetched,
  so it doesn't cover a 10-character name.

### 0.4
- Centralized panel dimensions, colour names and init/display/sleep calls in `panel.h`,
  making it easier to adapt the sketch to other e-paper displays.
- Updated drawing code to use the shared colour names and panel dimensions where possible.

### 0.3
- Compact screen layout: the weather now fits in the top half, leaving about half of the
  screen free (below a divider) for more information later.
- Weather icon on the left with the condition text beside it.
- Feels, Wind and Indoor are shown as titled tiles. Temperature and humidity have no titles.
- Wind is shown in Beaufort (Bft) instead of km/h.
- Units (C, %, Bft) are drawn in red so they stand out from the numbers.
- The last-update time moved into the header. It turns red when updates fail.
- The bottom area alternates on every refresh between a 3-day forecast, an hourly temp/hum graph and a picture.
  The picture comes from `bottom_image.cpp`, made with the new `tools/img2epd.ps1` converter.

### 0.2
- WiFi setup portal: after power-up or reset the ESP32 opens the `Weather-Setup` network
  for 2 minutes, so the WiFi name and password can be set from a phone. They are saved in
  flash (NVS), so `secrets.h` is now optional.
- The sketch moved into the `ESP32_WEATHER_EPAPER/` subfolder, so a clone or ZIP opens
  directly in the Arduino IDE.

### 0.1
- First version: current weather from Open-Meteo with condition icons, indoor temperature
  and humidity from a DHT22, and deep sleep between updates.
- When an update fails, the last good weather stays on screen with a red status, and
  retries back off step by step.
- WiFi name and password set in `secrets.h`.
