#include <Arduino.h>
#include <ArduinoLowPower.h>
#include <RTCZero.h>

#include "config.h"
#if ETHERNET_ENABLED
#include <Ethernet.h>
#include "hal/implementations/ethernet_network.h"
#else
#include "hal/implementations/wifi_network.h"
#endif
#include "hal/implementations/arduino_http_client_adapter.h"
#if INVERTER_BRAND == INVERTER_BRAND_SOLAREDGE
#include "api/solaredge_api_v2.h"
#else
#include "api/fronius_solar_api_v1.h"
#endif
#include "services/power_monitor.h"
#include "services/activation_tracker.h"
#include "services/backup_charge.h"
#include "api/open_meteo_forecast.h"
#include "switch_controller.h"
#include "time_manager.h"
#include "utils/logging.h"

// Never drive the on-board LED when it shares the switch pin: on the
// MKR WiFi 1010 LED_BUILTIN is pin 6 == SWITCH_PIN, so any LED write
// would actuate the boiler relay (in release the per-poll
// digitalWrite(LED_BUILTIN, LOW) below would force the active-low
// switch ON after every controller decision). Compile-time constant:
// the guarded writes are dead-code eliminated on affected boards.
constexpr bool kLedSharesSwitchPin =
    ((int)LED_BUILTIN == (int)config::SWITCH_PIN);

#if DEBUG
// Debug LED (see README): one blink per daytime poll. No-op on boards
// where the LED shares the switch pin (e.g. MKR WiFi 1010).
static void blinkLed(uint32_t onMs, uint32_t offMs) {
    if (kLedSharesSwitchPin) return;
    digitalWrite(LED_BUILTIN, HIGH);
    delay(onMs);
    digitalWrite(LED_BUILTIN, LOW);
    delay(offMs);
}
#endif

namespace {

// Waits ms with the lowest possible power draw. In debug builds a plain
// delay() is used so the USB serial port stays alive; millis() therefore
// stays meaningful in debug. In release, deepSleep() freezes millis(),
// which is why all long durations below come from the RTC instead.
void lowPowerWait(uint32_t ms) {
#if DEBUG
    delay(ms);
#else
    LowPower.deepSleep(ms);
#endif
}

// Wall-clock source backed by the SAMD21 RTC. The RTC keeps running
// through LowPower.deepSleep() (it is the wake-up source).
class RtcEpochSource : public IEpochClock {
public:
    void begin() { rtc_.begin(); }
    unsigned long epoch() override { return rtc_.getEpoch(); }
    void setEpoch(unsigned long epochSeconds) override {
        rtc_.setEpoch(epochSeconds);
        set_ = true;
    }
    bool isSet() const override { return set_; }

private:
    RTCZero rtc_;
    bool set_ = false;
};

#if ETHERNET_ENABLED
EthernetNetwork network(config::ETHERNET_USE_STATIC_MAC, config::ETHERNET_MAC,
                        config::ETHERNET_USE_STATIC_IP,
                        config::ETHERNET_IP, config::ETHERNET_DNS,
                        config::ETHERNET_GATEWAY, config::ETHERNET_SUBNET,
                        config::ETHERNET_DHCP_TIMEOUT_MS);
#else
WiFiNetwork network(config::WIFI_SSID, config::WIFI_PASS,
                    config::WIFI_CONNECT_TIMEOUT_MS);
#endif
INetworkInterface& networkRef = network;
ArduinoHttpClientAdapter httpClient(networkRef, config::HTTP_MAX_BODY_BYTES);

// Low-power wait between PowerMonitor retries: deep sleep in release,
// plain delay in debug so the USB serial port stays alive.
void powerMonitorWait(uint32_t ms) {
#if DEBUG
    delay(ms);
#else
    LowPower.deepSleep(ms);
#endif
}

#if INVERTER_BRAND == INVERTER_BRAND_SOLAREDGE
PowerMonitor powerMonitor(std::unique_ptr<IInverterAPI>(new SolarEdgeApiV2(
    config::SOLAREDGE_SITE_ID, config::SOLAREDGE_API_KEY, httpClient,
    config::SOLAREDGE_HOST)),
    3, 500, powerMonitorWait);
#else
PowerMonitor powerMonitor(std::unique_ptr<IInverterAPI>(new FroniusSolarApiV1(
    IPAddress(config::INVERTER_IP[0], config::INVERTER_IP[1],
              config::INVERTER_IP[2], config::INVERTER_IP[3]),
    httpClient)),
    3, 500, powerMonitorWait);
#endif
SwitchController switchController(config::SWITCH_PIN,
                                    config::POWER_ON_THRESHOLD_W,
                                    config::POWER_OFF_THRESHOLD_W,
                                    config::MIN_ON_TIME_MS,
                                    config::MIN_OFF_TIME_MS,
                                    config::FAILURES_BEFORE_FORCED_OFF,
                                    config::SWITCH_ACTIVE_LOW);
RtcEpochSource rtcEpochSource;
TimeManager timeManager(rtcEpochSource, config::UTC_OFFSET_SECONDS);

#if BACKUP_ENABLED
// Plain http:// on Ethernet builds (the W5500 shield has no TLS client);
// Open-Meteo serves the same payload on port 80. https:// on WiFi builds.
OpenMeteoForecast sunshineForecast(config::WEATHER_LATITUDE,
                                    config::WEATHER_LONGITUDE,
                                    config::WEATHER_TIMEZONE, httpClient,
                                    !ETHERNET_ENABLED);
ActivationTracker activationTracker;
BackupChargeConfig backupConfig(config::BACKUP_MIN_ACTIVATION_H,
                                config::BACKUP_HISTORY_DAYS,
                                config::BACKUP_SUNSHINE_THRESHOLD_H,
                                config::BACKUP_START_HOUR,
                                config::BACKUP_CHARGE_DURATION_H,
                                config::WEATHER_FETCH_HOUR,
                                config::INSTALL_PMAX_SUMMER_MIDDAY_W,
                                config::WEATHER_LATITUDE,
                                config::POWER_ON_THRESHOLD_W);
BackupChargeController backupCharge(sunshineForecast, backupConfig);
bool backupWindowWasActive = false;
#endif

// Monotonic milliseconds for SwitchController timing. Always RTC-based:
// the RTC counter runs from begin() (uptime before the first NTP sync)
// and keeps running through LowPower.deepSleep(), unlike millis() which
// freezes while the CPU sleeps. The one-shot domain switch at the first
// NTP sync can only let a single early or late switch decision slip
// through: the hysteresis bounds the impact to one poll period.
uint32_t wallClockMs() {
    return (uint32_t)(rtcEpochSource.epoch() * 1000UL);
}

bool attemptNtpSync() {
    timeManager.markSyncAttempt();
#if ETHERNET_ENABLED
    EthernetUDP udp;
#else
    WiFiUDP udp;
#endif
    unsigned long epoch = 0;
    if (!NtpSync::sync(udp, config::NTP_SERVER, epoch, config::NTP_TIMEOUT_MS)) {
        LOG_ERROR("NTP", "sync failed");
        return false;
    }
    timeManager.onNtpSync(epoch);
    LOG_VALUE("NTP", "synced, epoch=", epoch);
    return true;
}

bool ensureNetwork() {
    if (networkRef.isConnected()) return true;
    LOG_INFO(networkRef.getConnectionType(), "connecting...");
    const bool ok = networkRef.connect();
    if (!ok) {
        LOG_ERROR(networkRef.getConnectionType(), "connection failed");
    } else {
        LOG_VALUE(networkRef.getConnectionType(), "connected, signal ",
                  networkRef.getSignalQuality());
    }
    return ok;
}

} // namespace

void setup() {
#if DEBUG
    Serial.begin(115200);
    // Give the operator a chance to attach the console; some hosts also
    // need a read before the port is enumerated.
    const unsigned long serialDeadline = millis() + 4000;
    while (!Serial && (long)(serialDeadline - millis()) > 0) {
        delay(100);
    }
    if (kLedSharesSwitchPin) {
        LOG_INFO("LED", "disabled: LED_BUILTIN shares SWITCH_PIN");
    } else {
        pinMode(LED_BUILTIN, OUTPUT);
    }
#endif

    rtcEpochSource.begin(); // must run before the first deepSleep alarm
#if !DEBUG
    // The ArduinoLowPower library drives the SAME hardware RTC through its
    // own private RTCZero instance. Its first deepSleep() calls
    // rtc.begin(false), which performs a full RTC reset and — after a
    // power-on reset — wipes the clock back to 2000-01-01, destroying any
    // epoch set before it (the backup schedule and the night detection
    // would then run on a wrong clock until the next NTP sync). Trigger
    // that one-time library init NOW, while the clock still holds no
    // meaningful time, so the NTP sync below is never wiped afterwards.
    // Debug builds never call LowPower (lowPowerWait() is a plain delay),
    // hence the guard.
    LowPower.attachInterruptWakeup(RTC_ALARM_WAKEUP, NULL, (irq_mode)0);
#endif
    switchController.begin(wallClockMs());

    if (!ensureNetwork()) {
        // No network at boot: keep the switch OFF (fail-safe) and retry
        // from the main loop at a low-power cadence.
        switchController.applyReading(
            Result<int, PowerError>::err(PowerError::NetworkDown), wallClockMs());
    }
    attemptNtpSync();
}

void loop() {
    // 0. Link housekeeping (DHCP lease renewal on Ethernet).
    networkRef.poll();

    // 1. Measure production (bounded retries inside PowerMonitor).
    const auto reading = powerMonitor.getOutputPower();
    if (reading.isOk()) {
        LOG_VALUE("PWR", "W = ", reading.unwrap());
    } else {
        LOG_VALUE("PWR", "read error, code=", (int)reading.unwrapErr());
    }

    // 2. Drive the switch (hysteresis, min durations, fail-safe).
    //    A scheduled backup charge overrides the production logic:
    //    the boiler then heats from the grid, deliberately.
    const uint32_t nowMs = wallClockMs();
#if BACKUP_ENABLED
    const unsigned long localEpoch = timeManager.localEpoch();
    backupCharge.tick(localEpoch, activationTracker);
    if (backupCharge.shouldForceOn(localEpoch)) {
        switchController.forceOn(nowMs);
        backupWindowWasActive = true;
        LOG_INFO("BACKUP", "forced grid charge");
    } else {
        if (backupWindowWasActive) {
            switchController.forceOff(nowMs); // window just ended
            backupWindowWasActive = false;
        }
        switchController.applyReading(reading, nowMs);
    }
    if (localEpoch != 0) {
        // A forced grid charge is not solar heating: do not count it as
        // ON time for the backup decision.
        activationTracker.record(localEpoch,
                                 switchController.isOn() && !backupWindowWasActive);
    }
#else
    switchController.applyReading(reading, nowMs);
#endif

    // 3. Keep time synchronized at a low rate (RTC-based, once synced).
    if (timeManager.shouldAttemptSync(config::NTP_SYNC_INTERVAL_S,
                                      config::NTP_RETRY_INTERVAL_MS)) {
        attemptNtpSync();
    }

    // 4. Night: cut the boiler, power the radio down, deep sleep.
    if (timeManager.isNight(config::SLEEP_START_HOUR)) {
        LOG_INFO("SLEEP", "night sleep");
        switchController.forceOff(wallClockMs());
#if BACKUP_ENABLED
        // Attribute the ON time up to now (the switch just went OFF), so
        // the sleep that follows is not later credited as phantom ON time.
        if (timeManager.localEpoch() != 0) {
            activationTracker.record(timeManager.localEpoch(), false);
        }
#endif
        networkRef.disconnect(); // drop the link; next connect() renews DHCP
        lowPowerWait(config::NIGHT_SLEEP_DURATION_MS);
        // The RTC kept running: time is still valid after the wake.
        if (!ensureNetwork()) {
            lowPowerWait(config::NETWORK_FAILURE_RETRY_MS);
        } else {
            attemptNtpSync();
        }
        return;
    }

    // 5. Network lost during the day: low-power backoff, switch fail-safe
    //    will engage after enough consecutive failed polls.
    if (!ensureNetwork()) {
        switchController.applyReading(
            Result<int, PowerError>::err(PowerError::NetworkDown), wallClockMs());
        lowPowerWait(config::NETWORK_FAILURE_RETRY_MS);
        return;
    }

    // 6. Day: sleep until the next poll. The radio stays associated in
    //    DTIM power save (enabled in WiFiNetwork::connect).
#if DEBUG
    blinkLed(1000, 1000); // no-op when the LED shares the switch pin
#else
    if (!kLedSharesSwitchPin) {
        digitalWrite(LED_BUILTIN, LOW); // keep the LED off
    }
#endif
    lowPowerWait(config::DELAY_BETWEEN_CHECKS_MS);
}
