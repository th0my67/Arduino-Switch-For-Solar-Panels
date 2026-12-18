#include <unity.h>
#include <Arduino.h>
#include "config.h"
#include "services/backup_charge.h"
#include "services/activation_tracker.h"
#include "switch_controller.h"

// Integration regression suite for the wiring in src/main.cpp.
//
// Why this file exists: main.cpp is excluded from the native test build
// (it pulls in WiFi/RTC/LowPower), so the per-poll sequence that actually
// drives the boiler was never executed by any test. A shipped bug gated
// the whole backup feature behind `#if BACKUP_ENABLED` with BACKUP_ENABLED
// declared as a constexpr bool — the preprocessor evaluated it as 0 and
// compiled the feature OUT of the firmware while all 167 unit tests
// passed. This suite mirrors main.cpp's loop() backup wiring statement
// for statement, with the REAL config.h values, and proves end-to-end
// that the boiler is forced ON at BACKUP_START_HOUR when it should be.
// Keep this mirror in sync with src/main.cpp loop() steps 2 and 4.

#if !BACKUP_ENABLED
#error "BACKUP_ENABLED must be a preprocessor macro evaluating to 1 here"
#endif

namespace {

// Scripted forecast provider.
class FakeForecast : public IForecastProvider {
public:
    float hours = 8.0f; // sunny by default
    bool fail = false;
    int calls = 0;

    Result<float, ForecastError> getTomorrowSunshineHours(
        unsigned long) override {
        ++calls;
        if (fail) {
            return Result<float, ForecastError>::err(ForecastError::NetworkFailure);
        }
        return Result<float, ForecastError>::ok(hours);
    }
};

// Mirror of main.cpp's globals + loop() steps 2 and 4 (BACKUP_ENABLED
// branch). nowMs uses a boot-rebased monotonic domain (the firmware uses
// RTC epoch*1000 mod 2^32; both are rollover-safe for interval maths).
struct LoopMirror {
    FakeForecast forecast;
    ActivationTracker tracker;
    SwitchController switchCtl;
    BackupChargeController backup;
    bool backupWindowWasActive = false;
    unsigned long bootEpoch = 0;

    LoopMirror()
        : switchCtl(config::SWITCH_PIN, config::POWER_ON_THRESHOLD_W,
                    config::POWER_OFF_THRESHOLD_W, config::MIN_ON_TIME_MS,
                    config::MIN_OFF_TIME_MS,
                    config::FAILURES_BEFORE_FORCED_OFF,
                    config::SWITCH_ACTIVE_LOW),
          backup(forecast, makeBackupConfig()) {}

    static BackupChargeConfig makeBackupConfig() {
        // Same construction as main.cpp.
        return BackupChargeConfig(config::BACKUP_MIN_ACTIVATION_H,
                                  config::BACKUP_HISTORY_DAYS,
                                  config::BACKUP_SUNSHINE_THRESHOLD_H,
                                  config::BACKUP_START_HOUR,
                                  config::BACKUP_CHARGE_DURATION_H,
                                  config::WEATHER_FETCH_HOUR,
                                  config::INSTALL_PMAX_SUMMER_MIDDAY_W,
                                  config::WEATHER_LATITUDE,
                                  config::POWER_ON_THRESHOLD_W);
    }

    void boot(unsigned long localEpoch) {
        bootEpoch = localEpoch;
        switchCtl.begin(0);
    }

    // One poll iteration, mirroring main.cpp loop() steps 2 and 4.
    // powerW < 0 simulates an inverter read error.
    void poll(unsigned long localEpoch, int powerW) {
        const uint32_t nowMs = (uint32_t)((localEpoch - bootEpoch) * 1000UL);
        const Result<int, PowerError> reading =
            (powerW >= 0)
                ? Result<int, PowerError>::ok(powerW)
                : Result<int, PowerError>::err(PowerError::NetworkDown);

        // --- main.cpp step 2 (verbatim logic) ---
        backup.tick(localEpoch, tracker);
        if (backup.shouldForceOn(localEpoch)) {
            switchCtl.forceOn(nowMs);
            backupWindowWasActive = true;
        } else {
            if (backupWindowWasActive) {
                switchCtl.forceOff(nowMs); // window just ended
                backupWindowWasActive = false;
            }
            switchCtl.applyReading(reading, nowMs);
        }
        if (localEpoch != 0) {
            // A forced grid charge is not solar heating: do not count it.
            tracker.record(localEpoch,
                           switchCtl.isOn() && !backupWindowWasActive);
        }

        // --- main.cpp step 4 (night) ---
        const int hour = (int)((localEpoch / 3600UL) % 24UL);
        if (hour >= config::SLEEP_START_HOUR) {
            switchCtl.forceOff(nowMs);
            tracker.record(localEpoch, false);
        }
    }
};

const unsigned long kDay = 86400UL;
unsigned long at(long day, int hour, int minute = 0) {
    return (unsigned long)day * kDay + (unsigned long)hour * 3600UL +
           (unsigned long)minute * 60UL;
}

// Polls every DELAY_BETWEEN_CHECKS_MS from start to end inclusive,
// jumping 9 h ahead after each poll that falls in the night hours
// (mirrors main.cpp's night sleep). powerAt(t) gives the inverter reading.
template <typename PowerFn>
void runPolls(LoopMirror& m, unsigned long startEpoch, unsigned long endEpoch,
              PowerFn powerAt) {
    unsigned long t = startEpoch;
    while (t <= endEpoch) {
        m.poll(t, powerAt(t));
        const int hour = (int)((t / 3600UL) % 24UL);
        if (hour >= config::SLEEP_START_HOUR) {
            t += config::NIGHT_SLEEP_DURATION_MS / 1000UL;
        } else {
            t += config::DELAY_BETWEEN_CHECKS_MS / 1000UL;
        }
    }
}

// December 2026 day numbers (local civil days): 16th = 20803, 17th = 20804,
// 18th = 20805. At latitude 46.5 with INSTALL_PMAX_SUMMER_MIDDAY_W = 12000
// and POWER_ON_THRESHOLD_W = 5000, the theoretical midday Pmax is ~4500 W
// — below the ON threshold — so the seasonal override must force a grid
// charge whenever the boiler has not heated enough, regardless of forecast.
const long kDec16 = 20803;
const long kDec17 = 20804;
const long kDec18 = 20805;

} // namespace

void setUp(void) { stubs::resetStubs(); }
void tearDown(void) {}

void test_december_no_sun_forces_charge_at_13h_every_day(void) {
    // The user's scenario: mid-December, no solar production at all, and
    // even a SUNNY forecast — the charge must still happen at 13:00.
    LoopMirror m;
    m.forecast.hours = 8.0f; // sunny forecast on purpose
    m.boot(at(kDec16, 6));

    runPolls(m, at(kDec16, 6), at(kDec17, 12, 58), [](unsigned long) { return 0; });

    // Dec 17, 12:59 — before the window: OFF (no sun, nothing forced yet).
    m.poll(at(kDec17, 12, 59), 0);
    TEST_ASSERT_FALSE(m.switchCtl.isOn());

    // Dec 17, 13:00 — the scheduled window starts: forced ON from the grid.
    m.poll(at(kDec17, 13, 0), 0);
    TEST_ASSERT_TRUE(m.switchCtl.isOn());
    TEST_ASSERT_TRUE(m.backupWindowWasActive);

    // Still ON at 14:59, OFF when the window ends at 15:00.
    m.poll(at(kDec17, 14, 59), 0);
    TEST_ASSERT_TRUE(m.switchCtl.isOn());
    m.poll(at(kDec17, 15, 0), 0);
    TEST_ASSERT_FALSE(m.switchCtl.isOn());
    TEST_ASSERT_FALSE(m.backupWindowWasActive);

    // The forced grid charge must NOT be credited as solar heating...
    TEST_ASSERT_EQUAL_UINT32(0, m.tracker.onMsInLastDays(at(kDec17, 18), 2));

    // ...so the Dec 17 18:00 evaluation schedules Dec 18 again, and the
    // boiler is forced ON at Dec 18 13:00 — the exact reported failure.
    runPolls(m, at(kDec17, 15), at(kDec18, 12, 59), [](unsigned long) { return 0; });
    m.poll(at(kDec18, 13, 0), 0);
    TEST_ASSERT_TRUE(m.switchCtl.isOn());
    TEST_ASSERT_TRUE(m.backupWindowWasActive);

    // Two daily evaluations ran (Dec 16 + Dec 17 at 18:00); the boot
    // recovery does not fetch the forecast.
    TEST_ASSERT_EQUAL_INT(2, m.forecast.calls);
}

void test_heated_boiler_is_not_grid_charged(void) {
    // Strong solar production 09:00-17:00 every day: the boiler heats
    // well above BACKUP_MIN_ACTIVATION_H, so no grid charge may be
    // scheduled on the following days.
    LoopMirror m;
    m.forecast.hours = 8.0f;
    m.boot(at(kDec16, 6));
    const auto solar = [](unsigned long t) {
        const int hour = (int)((t / 3600UL) % 24UL);
        return (hour >= 9 && hour < 17) ? 6000 : 0;
    };

    runPolls(m, at(kDec16, 6), at(kDec18, 12, 59), solar);

    // Dec 18, 13:00: the switch is ON from SOLAR, not from a grid charge.
    m.poll(at(kDec18, 13, 0), 6000);
    TEST_ASSERT_TRUE(m.switchCtl.isOn());
    TEST_ASSERT_FALSE(m.backupWindowWasActive);
    TEST_ASSERT_FALSE(m.backup.isScheduled());

    // After the solar day ends, the switch goes OFF and stays off.
    m.poll(at(kDec18, 17, 30), 0);
    TEST_ASSERT_FALSE(m.switchCtl.isOn());
}

void test_fresh_boot_history_reads_zero_and_charges(void) {
    // Anti-cold-water invariant on restart: the ON-hours array must read
    // as 0 (never garbage), so the backup logic sees an under-heated
    // boiler and charges — overheating is preferred over cold water.
    ActivationTracker fresh;
    TEST_ASSERT_EQUAL_UINT32(
        0, fresh.onMsInLastDays(at(kDec17, 12), config::BACKUP_HISTORY_DAYS));

    LoopMirror m;
    m.forecast.hours = 8.0f; // even with a sunny forecast
    m.boot(at(kDec17, 12));

    // Boot at 12:00, inside the day but before the window: at 13:00 the
    // boot recovery forces the same-day window (December, seasonally poor).
    m.poll(at(kDec17, 13, 0), 0);
    TEST_ASSERT_TRUE(m.switchCtl.isOn());
    TEST_ASSERT_TRUE(m.backupWindowWasActive);

    // And the 18:00 evaluation still schedules the next day.
    runPolls(m, at(kDec17, 13), at(kDec18, 12, 59), [](unsigned long) { return 0; });
    m.poll(at(kDec18, 13, 0), 0);
    TEST_ASSERT_TRUE(m.switchCtl.isOn());
    TEST_ASSERT_TRUE(m.backupWindowWasActive);
}

void test_boot_inside_window_forces_immediately(void) {
    // Restart at 13:30 on a charge day: the remainder of the window must
    // be forced right away (anti-cold-water), not wait for 18:00.
    LoopMirror m;
    m.forecast.hours = 8.0f;
    m.boot(at(kDec18, 13, 30));

    m.poll(at(kDec18, 13, 30), 0);
    TEST_ASSERT_TRUE(m.switchCtl.isOn());
    TEST_ASSERT_TRUE(m.backupWindowWasActive);

    m.poll(at(kDec18, 14, 59), 0);
    TEST_ASSERT_TRUE(m.switchCtl.isOn());
    m.poll(at(kDec18, 15, 0), 0);
    TEST_ASSERT_FALSE(m.switchCtl.isOn());
}

void test_forecast_failure_still_charges(void) {
    // Fail direction: no weather access -> 0 h sunshine assumed -> an
    // under-heated boiler still gets its grid charge.
    LoopMirror m;
    m.forecast.fail = true;
    m.boot(at(kDec17, 6));

    runPolls(m, at(kDec17, 6), at(kDec18, 12, 59), [](unsigned long) { return 0; });
    TEST_ASSERT_TRUE(m.forecast.calls >= 1);

    m.poll(at(kDec18, 13, 0), 0);
    TEST_ASSERT_TRUE(m.switchCtl.isOn());
    TEST_ASSERT_TRUE(m.backupWindowWasActive);
}

void test_inverter_read_errors_do_not_block_backup(void) {
    // The inverter is unreachable (read errors): the fail-safe keeps the
    // switch OFF for solar, but the scheduled grid charge must still run.
    LoopMirror m;
    m.forecast.hours = 8.0f;
    m.boot(at(kDec17, 6));

    runPolls(m, at(kDec17, 6), at(kDec18, 12, 59), [](unsigned long) { return -1; });

    m.poll(at(kDec18, 13, 0), -1);
    TEST_ASSERT_TRUE(m.switchCtl.isOn());
    TEST_ASSERT_TRUE(m.backupWindowWasActive);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_december_no_sun_forces_charge_at_13h_every_day);
    RUN_TEST(test_heated_boiler_is_not_grid_charged);
    RUN_TEST(test_fresh_boot_history_reads_zero_and_charges);
    RUN_TEST(test_boot_inside_window_forces_immediately);
    RUN_TEST(test_forecast_failure_still_charges);
    RUN_TEST(test_inverter_read_errors_do_not_block_backup);
    return UNITY_END();
}
