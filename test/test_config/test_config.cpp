#include <unity.h>
#include "config.h"
#include "services/backup_charge.h"

// Regression guard (shipped bug): main.cpp gates the whole backup feature
// behind `#if BACKUP_ENABLED`. The preprocessor evaluates any identifier
// that is not a macro as 0, so BACKUP_ENABLED declared as a `constexpr
// bool` silently compiled the feature OUT of the firmware while every
// unit test kept passing (main.cpp is excluded from the native build).
// These preprocessor checks fail the build if that ever happens again.
#ifndef BACKUP_ENABLED
#error "BACKUP_ENABLED must be a preprocessor macro: main.cpp uses it in #if guards"
#endif
#if BACKUP_ENABLED != 0 && BACKUP_ENABLED != 1
#error "BACKUP_ENABLED must be 0 or 1"
#endif

// This suite includes src/config.h in the NATIVE build. Its purpose is
// twofold:
//  1. prove that config.h compiles standalone (secrets fallback, no
//     missing includes);
//  2. evaluate the compile-time invariants (static_assert) on the host,
//     since main.cpp (their other inclusion point) is excluded from the
//     native test environment. A violated invariant fails this build.
//
// The runtime assertions below mirror the static_asserts so a failure is
// reported as a normal test result too.

void setUp(void) {}
void tearDown(void) {}

void test_hours_are_in_valid_ranges(void) {
    TEST_ASSERT_TRUE(config::SLEEP_START_HOUR >= 1 &&
                     config::SLEEP_START_HOUR <= 23);
    TEST_ASSERT_TRUE(config::BACKUP_START_HOUR <= 23);
    TEST_ASSERT_TRUE(config::BACKUP_CHARGE_DURATION_H >= 1);
    TEST_ASSERT_TRUE(config::WEATHER_FETCH_HOUR <= 23);
}

void test_backup_window_ends_before_night_sleep(void) {
    TEST_ASSERT_TRUE((long)config::BACKUP_START_HOUR +
                         (long)config::BACKUP_CHARGE_DURATION_H <=
                     (long)config::SLEEP_START_HOUR);
}

void test_weather_fetch_happens_before_night_sleep(void) {
    TEST_ASSERT_TRUE(config::WEATHER_FETCH_HOUR < config::SLEEP_START_HOUR);
}

void test_hysteresis_thresholds_are_ordered(void) {
    TEST_ASSERT_TRUE(config::POWER_OFF_THRESHOLD_W < config::POWER_ON_THRESHOLD_W);
}

void test_history_window_fits_the_tracker_capacity(void) {
    TEST_ASSERT_TRUE(config::BACKUP_HISTORY_DAYS >= 1);
    TEST_ASSERT_TRUE(config::BACKUP_HISTORY_DAYS <= ActivationTracker::kMaxDays);
}

void test_backup_config_constructor_maps_fields_in_order(void) {
    // Mirrors the construction in main.cpp: each argument must land in
    // the intended field (a field-order mix-up would silently move the
    // charge window or the thresholds).
    BackupChargeConfig c(config::BACKUP_MIN_ACTIVATION_H,
                         config::BACKUP_HISTORY_DAYS,
                         config::BACKUP_SUNSHINE_THRESHOLD_H,
                         config::BACKUP_START_HOUR,
                         config::BACKUP_CHARGE_DURATION_H,
                         config::WEATHER_FETCH_HOUR,
                         config::INSTALL_PMAX_SUMMER_MIDDAY_W,
                         config::WEATHER_LATITUDE,
                         config::POWER_ON_THRESHOLD_W);
    TEST_ASSERT_EQUAL_FLOAT(config::BACKUP_MIN_ACTIVATION_H, c.minActivationHours);
    TEST_ASSERT_EQUAL_UINT8(config::BACKUP_HISTORY_DAYS, c.historyDays);
    TEST_ASSERT_EQUAL_FLOAT(config::BACKUP_SUNSHINE_THRESHOLD_H, c.sunshineThresholdHours);
    TEST_ASSERT_EQUAL_UINT8(config::BACKUP_START_HOUR, c.startHour);
    TEST_ASSERT_EQUAL_UINT8(config::BACKUP_CHARGE_DURATION_H, c.chargeDurationHours);
    TEST_ASSERT_EQUAL_UINT8(config::WEATHER_FETCH_HOUR, c.fetchHour);
    TEST_ASSERT_EQUAL_INT(config::INSTALL_PMAX_SUMMER_MIDDAY_W, c.installPmaxSummerMiddayW);
    // 46.5 is exactly representable in binary floating point, so an
    // exact comparison is safe (Unity double-precision asserts are
    // disabled in this build).
    TEST_ASSERT_TRUE(config::WEATHER_LATITUDE == c.latitudeDeg);
    TEST_ASSERT_EQUAL_INT(config::POWER_ON_THRESHOLD_W, c.switchOnThresholdW);
}

void test_fresh_activation_tracker_reads_zero(void) {
    // Anti-cold-water invariant: after a restart the ON-hours history must
    // read as 0 (never garbage, never stale), so the backup logic sees an
    // under-heated boiler and charges — overheating is preferred over cold
    // water.
    ActivationTracker t;
    const unsigned long anyEpoch = 20805UL * 86400UL + 12UL * 3600UL;
    TEST_ASSERT_EQUAL_UINT32(0, t.onMsInLastDays(anyEpoch, config::BACKUP_HISTORY_DAYS));
    TEST_ASSERT_EQUAL_UINT32(0, t.onMsInLastDays(anyEpoch, ActivationTracker::kMaxDays));
    TEST_ASSERT_FALSE(t.wasOnAtLastSample());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_hours_are_in_valid_ranges);
    RUN_TEST(test_backup_window_ends_before_night_sleep);
    RUN_TEST(test_weather_fetch_happens_before_night_sleep);
    RUN_TEST(test_hysteresis_thresholds_are_ordered);
    RUN_TEST(test_history_window_fits_the_tracker_capacity);
    RUN_TEST(test_backup_config_constructor_maps_fields_in_order);
    RUN_TEST(test_fresh_activation_tracker_reads_zero);
    return UNITY_END();
}
