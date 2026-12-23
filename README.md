# Solar Panels / Inverter Arduino Switch

## What this application does

This firmware runs on an **Arduino MKR WiFi 1010** (WiFi) or an **Arduino
MKR Zero with the MKR ETH Shield** (Ethernet). Every 90 seconds it polls the
power currently produced by your solar inverter and drives a configurable
digital signal on **pin 6** that can trigger an external switch — typically
the contactor of a water boiler. By default, `SWITCH_ACTIVE_LOW=true` means
ON is **LOW (0 V)**; set it to `false` for an active-high 3.3 V signal:

- the switch goes **ON** when production reaches the ON threshold (default
  5000 W), subject to the minimum OFF time, so the boiler heats only from
  solar surplus;
- the switch goes **OFF** at or below the OFF threshold (default 4800 W).
  The gap between the two thresholds is a hysteresis: the relay never
  chatters when production oscillates around the limit;
- minimum ON and OFF durations (5 min by default) protect the relay and
  the boiler from rapid cycling;
- if the inverter cannot be read for several polls in a row, the switch is
  forced **OFF** (fail-safe: the boiler must never heat from grid power
  unknowingly);
- at night (from 21:00 by default) the switch is cut, the network link is
  dropped (and the WiFi radio powered down on WiFi builds), and the board
  deep-sleeps until morning.

### Backup grid charge (anti-cold-water)

Solar production is not guaranteed: after a few very cloudy days the
boiler may end up lukewarm. Once per day (at 18:00 by default) the board
evaluates both of these conditions:

1. the switch has been **ON less than 5 hours** over the last
   **2 days** (the sun did not heat the boiler enough), AND
2. tomorrow's forecast promises **less than 4 hours of sunshine**
   (tomorrow will not fix it either).

When both hold, the boiler is charged **from the grid** the next day:
the switch is forced ON at **13:00** for **2 hours**, regardless of
production. In addition, if `INSTALL_PMAX_SUMMER_MIDDAY_W` is set, the
theoretical midday Pmax of the charge day is computed from the day of the
year (clear-sky solar model); when it is below the ON threshold, the sun
cannot switch the boiler on that day at all and the grid charge is
forced regardless of the forecast (deep winter). Without a valid clock
nothing is ever forced ON from the grid; when the forecast cannot be
fetched, 0 sunshine hours are assumed for tomorrow (conservative worst
case). All thresholds are configurable (see below).

**Restart behavior (anti-cold-water):** the ON-hours history and any
pending schedule live in RAM only. After a restart the history reads as
**0 hours** (the array is zero-initialized, never garbage), so the
firmware treats the boiler as under-heated. Moreover, if the restart
happens while the current time is already inside the day's charge window
and the seasonal model says the sun cannot heat the boiler today, the
remainder of the window is forced immediately. A restart therefore fails
toward **overheating, never toward cold water**.

The sunshine forecast comes from the Open-Meteo daily API — see
[Sunshine forecast](#sunshine-forecast) for why not MeteoSwiss.

### Supported inverters

Two inverter backends are available, selected by a single constant in
`src/config.h` (`INVERTER_BRAND`):

| Brand | API | Where | Transport |
|---|---|---|---|
| **Fronius** (default) | Solar API v1 `GetInverterRealtimeData` | inverter IP on the LAN | HTTP, no authentication |
| **SolarEdge** | Monitoring API v2 `power-flow` | `monitoringapi.solaredge.com` (cloud) | HTTPS + site API key |

Practical differences:

- **Fronius**: inverter readings are purely local and instantaneous. Point
  `INVERTER_IP` at the inverter. NTP synchronization and the optional
  Open-Meteo backup-charge feature still require Internet access.
- **SolarEdge**: cloud. The board needs Internet access and a site API key
  (monitoring portal, "site details", API access). Values are delayed by
  the SolarEdge platform (typically a few minutes), and each poll performs
  a TLS handshake, which costs a little more energy than local HTTP. The
  payload unit (`W`/`kW`/`MW`) is honored automatically — an unknown or
  missing unit is treated as an error rather than guessed.

## Architecture

```
src/
├── main.cpp                     # orchestration + power management
├── config.h                     # all tunables in one place
├── api/
│   ├── fronius_solar_api_v1.*   # Fronius local Solar API v1 client
│   ├── solaredge_api_v2.*       # SolarEdge cloud Monitoring API v2 client
│   └── open_meteo_forecast.*    # Open-Meteo sunshine forecast client
├── services/
│   ├── power_monitor.*          # bounded retries, error mapping, caching
│   ├── activation_tracker.*     # ON hours per day over the last days
│   └── backup_charge.*          # backup grid-charge decision + scheduling
├── switch_controller.*          # hysteresis, min durations, fail-safe OFF
├── time_manager.*               # SNTP client + night detection (RTC-backed)
├── hal/
│   ├── interfaces/              # IInverterAPI, IHttpClient, INetworkInterface,
│   │                            # IForecastProvider
│   └── implementations/         # WiFiNINA / HTTP adapter (+ Ethernet build)
└── utils/                       # Result<T,E>, URL parser, logging
```

Both API clients implement the same `IInverterAPI` interface
(`getCurrentPower()` / `getStatus()`), return a `Result<int, InverterError>`
and never abort: every failure (network, timeout, malformed JSON, rejected
API key, rate limit) is a typed error the caller can act on.

## Low power

The board is asleep almost all the time:

- between polls (90 s): the CPU deep-sleeps; the radio stays associated in
  DTIM power save (`WiFi.lowPowerMode()`);
- at night (21:00): switch OFF, radio fully powered down (`WiFi.end()`),
  9 h of deep sleep;
- wall-clock time comes from the on-chip RTC, which keeps running while
  the CPU sleeps (it is also the wake-up source). `millis()` freezes in
  deep sleep, so it is never used for durations;
- if the network is unreachable, retries back off (10 min) instead of
  busy-looping;
- release builds contain no serial logging and no LED activity.

Typical consumption on a MKR WiFi 1010: a few mA while polling, dominated
by the radio; micro-amps range for the CPU during standby sleep.

## Parameters (src/config.h)

### Inverter selection

| Parameter | Default | Description |
|---|---|---|
| `INVERTER_BRAND` | `INVERTER_BRAND_FRONIUS` | `INVERTER_BRAND_FRONIUS` or `INVERTER_BRAND_SOLAREDGE`. The `mkr1010_solaredge` build environment selects SolarEdge via a compiler flag. |

### Fronius (local API)

| Parameter | Default | Description |
|---|---|---|
| `INVERTER_IP` | `192.168.0.50` | LAN IP address of the inverter. |

### SolarEdge (cloud API)

| Parameter | Default | Description |
|---|---|---|
| `SOLAREDGE_SITE_ID` | `1234567` | Numeric site id from the monitoring portal (in `arduino_secrets.h`: `SECRET_SOLAREDGE_SITE_ID`). |
| `SOLAREDGE_API_KEY` | placeholder | Site API key (in `arduino_secrets.h`: `SECRET_SOLAREDGE_API_KEY`). |
| `SOLAREDGE_HOST` | `monitoringapi.solaredge.com` | API host; overridable for testing. |

### Switch / boiler

| Parameter | Default | Description |
|---|---|---|
| `SWITCH_PIN` | `6` | Digital pin driving the external switch. |
| `SWITCH_ACTIVE_LOW` | `true` | Physical level of `SWITCH_PIN` when the switch is ON: `false` = ON is HIGH (3.3 V); `true` = ON is LOW (0 V, current default), for active-low relays. OFF is always the opposite level, including at boot and in fail-safe. |
| `POWER_ON_THRESHOLD_W` | `5000` | Production (W) at/above which the switch turns ON. |
| `POWER_OFF_THRESHOLD_W` | `4800` | Production (W) at/below which it turns OFF. Must be below the ON threshold; an inverted pair fails the firmware build through a `static_assert`. |
| `MIN_ON_TIME_MS` | `300000` | Minimum time the switch stays ON (5 min). |
| `MIN_OFF_TIME_MS` | `300000` | Minimum time it stays OFF (5 min). |
| `FAILURES_BEFORE_FORCED_OFF` | `5` | Consecutive failed readings that force the switch OFF (fail-safe). |

### Polling and night sleep

| Parameter | Default | Description |
|---|---|---|
| `DELAY_BETWEEN_CHECKS_MS` | `90000` | Interval between two production polls (90 s). |
| `SLEEP_START_HOUR` | `21` | Local hour from which the night sleep starts (inclusive; the guard rejects 0 and >= 24). |
| `NIGHT_SLEEP_DURATION_MS` | `32400000` | Night deep-sleep length (9 h). |
| `NETWORK_FAILURE_RETRY_MS` | `600000` | Low-power backoff before retrying a lost network (10 min). |

### Time synchronization

| Parameter | Default | Description |
|---|---|---|
| `NTP_SERVER` | `pool.ntp.org` | SNTP server (UDP 123). |
| `UTC_OFFSET_SECONDS` | `3600` | Local hour offset (CET). DST is not tracked: the night bound shifts by 1 h for a few weeks a year. |
| `NTP_SYNC_INTERVAL_S` | `86400` | Resync period once synchronized (RTC-based). |
| `NTP_RETRY_INTERVAL_MS` | `1800000` | Retry period while unsynchronized (30 min). |
| `NTP_TIMEOUT_MS` | `5000` | SNTP response timeout. |

### Network and HTTP

| Parameter | Default | Description |
|---|---|---|
| `WIFI_SSID` / `WIFI_PASS` | from secrets | WiFi credentials (`SECRET_SSID`, `SECRET_PASS` in `arduino_secrets.h`). |
| `WIFI_CONNECT_TIMEOUT_MS` | `20000` | Maximum blocking time to join WiFi. A rejected password fails immediately instead of retrying. |
| `HTTP_TIMEOUT_MS` | `5000` | Per-request timeout (connection, response, body). |
| `HTTP_MAX_BODY_BYTES` | `4096` | Response size cap — protects the 32 KB RAM of the SAMD21. |

### Ethernet (MKR ETH Shield)

Ethernet builds use DHCP by default and derive a stable, locally administered
MAC address from the SAMD21 unique serial number. The following parameters
are in `src/config.h`:

| Parameter | Default | Description |
|---|---|---|
| `ETHERNET_USE_STATIC_MAC` | `false` | Set to `true` to use `ETHERNET_MAC` instead of the address derived from the board serial number. |
| `ETHERNET_MAC` | `DE:AD:BE:EF:FE:ED` | Fixed MAC address used when `ETHERNET_USE_STATIC_MAC` is `true`. |
| `ETHERNET_DHCP_TIMEOUT_MS` | `10000` | DHCP lease timeout. |
| `ETHERNET_USE_STATIC_IP` | `false` | Set to `true` to bypass DHCP and use the static addresses below. |
| `ETHERNET_IP` | `192.168.0.60` | Static board IP address. |
| `ETHERNET_DNS` | `192.168.0.254` | Static DNS server address. |
| `ETHERNET_GATEWAY` | `192.168.0.254` | Static gateway address. |
| `ETHERNET_SUBNET` | `255.255.255.0` | Static subnet mask. |

### Backup grid charge and sunshine forecast

| Parameter | Default | Description |
|---|---|---|
| `BACKUP_ENABLED` | `1` | Master switch of the feature. **Must stay a preprocessor macro** (`#define`, overridable with `-DBACKUP_ENABLED=0`): `main.cpp` gates the feature behind `#if BACKUP_ENABLED`, and a `constexpr bool` would be evaluated as 0 by the preprocessor, silently compiling the feature out. |
| `BACKUP_MIN_ACTIVATION_H` | `5.0` | The boiler is considered "not heated enough" if the switch was ON less than this many hours over the history window. |
| `BACKUP_HISTORY_DAYS` | `2` | Look-back window (days, including today) for the ON-hours check. |
| `BACKUP_SUNSHINE_THRESHOLD_H` | `4.0` | Below this many forecast sunshine hours tomorrow counts as a "poor solar day". |
| `BACKUP_START_HOUR` | `13` | Local hour at which the forced grid charge starts the next day. Keep it before `SLEEP_START_HOUR`. |
| `BACKUP_CHARGE_DURATION_H` | `2` | Forced charge duration (hours). |
| `WEATHER_FETCH_HOUR` | `18` | Local hour at which the daily evaluation runs (after the solar peak, before night sleep). |
| `WEATHER_LATITUDE` / `WEATHER_LONGITUDE` | `46.5` / `6.6` | Forecast location. |
| `WEATHER_TIMEZONE` | `Europe/Zurich` | Timezone sent to Open-Meteo so that forecast days match local days. |
| `INSTALL_PMAX_SUMMER_MIDDAY_W` | `12000` | Pmax (W) the installation actually delivers at solar noon on a clear **summer** day (≈ the kWc rating, e.g. `6000`). From this, the day of the year and `WEATHER_LATITUDE`, the firmware computes each day's theoretical clear-sky midday Pmax. When it falls below `POWER_ON_THRESHOLD_W`, the sun cannot switch the boiler on that day at all (deep winter), so the backup grid charge is forced at `BACKUP_START_HOUR` regardless of the weather forecast. `0` disables the seasonal override. |

Behavior notes:

- these time-related parameters are checked at **compile time**
  (`static_assert` in `config.h`): a backup window that would overlap the
  night sleep, an out-of-range hour, an inverted hysteresis pair or a
  history window beyond the tracker capacity all fail the build instead
  of misbehaving at runtime;
- the ON-hours history lives in RAM: a power cycle forgets it, which can
  cause one extra grid charge while the history rebuilds (fail direction
  chosen deliberately: comfort over strict grid frugality);
- the forecast is evaluated once per day inside the fetch hour; when the
  weather cannot be fetched, a conservative **0 sunshine hours** is assumed
  for tomorrow (worst case), so an under-heated boiler still gets its grid
  charge — same fail direction as the RAM history (comfort over strict
  grid frugality). The fallback is logged on the serial console.

#### Sunshine forecast

The forecast provider is pluggable (`IForecastProvider`). The shipped
implementation is **Open-Meteo** (HTTPS, free, no API key, ~250-byte
response, official `sunshine_duration` daily variable, reported in seconds
and converted to hours by the client). The scheme is `https://` on WiFi
builds and plain `http://` on Ethernet builds (the W5500 shield has no TLS
client; Open-Meteo serves the same payload on port 80). MeteoSwiss was
evaluated first but is not usable from this board:

- its open data publishes the sunshine forecast (`sre000h0`) only as
  files containing **all ~6'000 forecast points at once** — several
  megabytes, impossible to download or parse with 32 KB of RAM;
- the JSON API used by the official app has no sunshine field at all
  (only temperature, precipitation, wind and weather icons).

If MeteoSwiss ever publishes a compact per-location forecast API, a
`MeteoSwissForecast` class can be dropped in behind the same interface.

## Build and test

Requirements: [PlatformIO](https://platformio.org/).

```bash
tools/build.sh                       # unit tests + all firmware builds
pio test -e native_test              # host unit tests
tools/upload.sh                      # upload Fronius WiFi release firmware
tools/upload.sh mkr1010_solaredge    # upload SolarEdge WiFi firmware
tools/upload.sh mkrzero_release      # upload Fronius Ethernet firmware
pio device monitor -e mkr1010_debug  # serial console (debug env)
```

Unit tests run on the host against small Arduino stubs (`test/arduino_stubs`)
with the real ArduinoJson and ArduinoHttpClient libraries: parsing (all
malformed/absent-field variants), both unit conversions (kW/W/MW), URL
validation, HTTP classification (401/403/404/429/5xx, TLS, truncated or
oversized bodies), retry bounds, hysteresis, rollover (the `wallClockMs()`
`(uint32_t)(epoch * 1000UL)` domain wraps every ~49.7 days: modular
differences stay exact across the wrap, and the one-time domain jump at
the first NTP sync can only affect a single switch decision), NTP packet
validation, night detection, sunshine forecast extraction (date parsing,
null values, day matching), ON-hours tracking (day boundaries, capped
gaps, history windows) and the full backup-charge decision matrix.
`test_backup_integration` additionally mirrors `main.cpp`'s per-poll
wiring statement for statement with the real `config.h` values and
simulates full days (including night sleeps), proving end-to-end that
the boiler is forced ON at `BACKUP_START_HOUR` in the December
no-sun scenario — the suite that would have caught the shipped
`#if BACKUP_ENABLED` bug (main.cpp itself is excluded from the native
build, so its wiring is otherwise untested).

### Build environments (platformio.ini)

| Environment | Purpose |
|---|---|
| `mkr1010_release` | Fronius production build, `-Os`, no logging |
| `mkr1010_solaredge` | SolarEdge production build (HTTPS) |
| `mkr1010_debug` | verbose serial (LED never driven: LED_BUILTIN = pin 6 = `SWITCH_PIN`) |
| `mkr1010_ethernet` | adds the Ethernet (SPI shield) backend |
| `mkr1010_ota` | links ArduinoOTA and defines `OTA_ENABLED=1`; no OTA update handler is implemented in `main.cpp` yet |
| `mkrzero_release` | MKR Zero + MKR ETH Shield, production (`-Os`, no logging) |
| `mkrzero_debug` | MKR Zero + MKR ETH Shield, verbose serial + LED blink (1 s ON / 1 s OFF per poll) |
| `native_test` | host unit tests |

Debug LED (debug env only): the on-board LED blinks once per daytime
poll (ON 1 s / OFF 1 s) before the 90 s sleep; there is no LED
signaling on connection failure or during requests. At night the LED
stays off while the board sleeps. On boards where the LED shares
`SWITCH_PIN` (MKR WiFi 1010: LED_BUILTIN is pin 6), the firmware never
drives the LED, so the switch pin is driven only by the switch
controller.

## Setup

1. For WiFi builds, copy `src/arduino_secrets_example.h` to
   `src/arduino_secrets.h` (gitignored) and fill in your WiFi credentials.
   For SolarEdge, also fill in your site id and API key. Ethernet-only
   Fronius builds can keep the placeholders for unused WiFi settings.
2. Pick `INVERTER_BRAND` in `src/config.h` and check the inverter parameters
   and switch active level. The `mkr1010_solaredge` environment selects
   SolarEdge automatically through a compiler flag.
3. Run `tools/upload.sh` for the MKR WiFi 1010 Fronius firmware,
   `tools/upload.sh mkr1010_solaredge` for SolarEdge, or
   `tools/upload.sh mkrzero_release` for the MKR Zero Ethernet firmware.

## Warning

This drives mains-powered equipment through an external switch. Make sure
your wiring, relay and isolation are appropriate before connecting any
load. The backup grid-charge feature is enabled by default and can force the
switch ON regardless of solar production; review its settings or set
`BACKUP_ENABLED=0` before uploading.

## License

This project is provided under the terms of the MIT License.
