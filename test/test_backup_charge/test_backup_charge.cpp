#include <unity.h>
#include <Arduino.h>
#include <vector>
#include "services/backup_charge.h"

// Scripted forecast provider.
class FakeForecastProvider : public IForecastProvider {
public:
    std::vector<Result<float, ForecastError>> scripted;
    int calls = 0;

    Result<float, ForecastError> getTomorrowSunshineHours(
        unsigned long localEpochSeconds) override {
        (void)localEpochSeconds;
        ++calls;
        if (scripted.empty()) {
            return Result<float, ForecastError>::err(ForecastError::NetworkFailure);
        }
        auto r = scripted.front();
        scripted.erase(scripted.begin());
        return r;
    }
};

static BackupChargeConfig makeConfig() {
    BackupChargeConfig c;
    c.minActivationHours = 2.0f;       // boiler must have been ON >= 2 h
    c.historyDays = 2;
    c.sunshineThresholdHours = 4.0f;   // tomorrow below 4 h sunshine -> charge
    c.startHour = 13;
    c.chargeDurationHours = 3;
    c.fetchHour = 18;
    return c;
}

static const unsigned long kDay = 86400UL;
static unsigned long at(long day, int hour, int minute = 0) {
    return (unsigned long)day * kDay + (unsigned long)hour * 3600UL +
           (unsigned long)minute * 60UL;
}

void setUp(void) {}
void tearDown(void) {}

static void heatDay(ActivationTracker& tracker, long day, unsigned long secondsOn,
                    unsigned long startHour = 12) {
    tracker.record(at(day, startHour), true);
    tracker.record(at(day, startHour) + secondsOn, false);
}

void test_schedule_created_when_cold_and_gloomy(void) {
    FakeForecastProvider provider;
    provider.scripted.push_back(Result<float, ForecastError>::ok(1.5f));
    auto config = makeConfig();
    BackupChargeController backup(provider, config);
    ActivationTracker tracker;
    // Less than 2 h of ON time over the last 2 days.
    tracker.record(at(20736, 12), true);
    tracker.record(at(20736, 12) + 3600, false);

    backup.tick(at(20736, 18), tracker);
    TEST_ASSERT_TRUE(backup.isScheduled());
    // Tomorrow = day 20737, 13:00 local, for 3 h.
    TEST_ASSERT_EQUAL_UINT32(at(20737, 13), backup.scheduledStartEpoch());
    TEST_ASSERT_EQUAL_UINT32(at(20737, 16), backup.scheduledEndEpoch());
    TEST_ASSERT_EQUAL_INT(1, provider.calls);
}

void test_no_schedule_when_boiler_already_heated(void) {
    FakeForecastProvider provider;
    provider.scripted.push_back(Result<float, ForecastError>::ok(1.5f));
    BackupChargeController backup(provider, makeConfig());
    ActivationTracker tracker;
    // 3 h ON: above the 2 h requirement.
    tracker.record(at(20736, 12), true);
    tracker.record(at(20736, 12) + 3UL * 3600UL, false);

    backup.tick(at(20736, 18), tracker);
    TEST_ASSERT_FALSE(backup.isScheduled());
}

void test_no_schedule_when_forecast_is_sunny(void) {
    FakeForecastProvider provider;
    provider.scripted.push_back(Result<float, ForecastError>::ok(6.0f));
    BackupChargeController backup(provider, makeConfig());
    ActivationTracker tracker;
    tracker.record(at(20736, 12), true);
    tracker.record(at(20736, 12) + 3600, false); // cold boiler

    backup.tick(at(20736, 18), tracker);
    TEST_ASSERT_FALSE(backup.isScheduled()); // but tomorrow is sunny
}

void test_forced_window_active_only_between_start_and_end(void) {
    FakeForecastProvider provider;
    provider.scripted.push_back(Result<float, ForecastError>::ok(1.5f));
    BackupChargeController backup(provider, makeConfig());
    ActivationTracker tracker;
    tracker.record(at(20736, 12), true);
    tracker.record(at(20736, 12) + 3600, false);

    backup.tick(at(20736, 18), tracker);
    TEST_ASSERT_TRUE(backup.isScheduled());
    // Before the window.
    TEST_ASSERT_FALSE(backup.shouldForceOn(at(20737, 12, 59)));
    // Within the window.
    TEST_ASSERT_TRUE(backup.shouldForceOn(at(20737, 13, 0)));
    TEST_ASSERT_TRUE(backup.shouldForceOn(at(20737, 15, 59)));
    // At the end (exclusive).
    TEST_ASSERT_FALSE(backup.shouldForceOn(at(20737, 16, 0)));
}

void test_window_is_dropped_after_it_ends(void) {
    FakeForecastProvider provider;
    BackupChargeController backup(provider, makeConfig());
    ActivationTracker tracker;
    tracker.record(at(20736, 12), true);
    tracker.record(at(20736, 12) + 3600, false);

    provider.scripted.push_back(Result<float, ForecastError>::ok(1.5f));
    backup.tick(at(20736, 18), tracker);
    TEST_ASSERT_TRUE(backup.isScheduled());

    // Time passes beyond the window: tick clears the schedule.
    backup.tick(at(20737, 17), tracker);
    TEST_ASSERT_FALSE(backup.isScheduled());
    TEST_ASSERT_FALSE(backup.shouldForceOn(at(20737, 17)));
}

void test_evaluation_runs_once_per_day(void) {
    FakeForecastProvider provider;
    provider.scripted.push_back(Result<float, ForecastError>::ok(1.5f));
    BackupChargeController backup(provider, makeConfig());
    ActivationTracker tracker;

    backup.tick(at(20736, 18), tracker);
    TEST_ASSERT_EQUAL_INT(1, provider.calls);
    // A second tick the same day: no new fetch, even outside the fetch
    // hour, and the provider would fail (empty script) if called.
    backup.tick(at(20736, 19), tracker);
    backup.tick(at(20736, 20), tracker);
    TEST_ASSERT_EQUAL_INT(1, provider.calls);
    TEST_ASSERT_EQUAL_INT(0, provider.scripted.size());
}

void test_failed_forecast_assumes_zero_sun_and_forces_when_cold(void) {
    FakeForecastProvider provider; // always fails (empty script)
    BackupChargeController backup(provider, makeConfig());
    ActivationTracker tracker;
    tracker.record(at(20736, 12), true);
    tracker.record(at(20736, 12) + 3600, false); // 1 h ON < 2 h: cold boiler

    // No weather access -> conservative 0 h sunshine tomorrow -> the
    // under-heated boiler gets its grid charge.
    backup.tick(at(20736, 18, 0), tracker);
    TEST_ASSERT_EQUAL_INT(1, provider.calls);
    TEST_ASSERT_TRUE(backup.isScheduled());
    TEST_ASSERT_EQUAL_UINT32(at(20737, 13), backup.scheduledStartEpoch());
    TEST_ASSERT_EQUAL_UINT32(at(20737, 16), backup.scheduledEndEpoch());
    // One evaluation per day: no retry, even later in the fetch hour.
    backup.tick(at(20736, 18, 20), tracker);
    backup.tick(at(20736, 20), tracker);
    TEST_ASSERT_EQUAL_INT(1, provider.calls);
}

void test_failed_forecast_does_not_force_when_boiler_heated(void) {
    FakeForecastProvider provider; // always fails (empty script)
    BackupChargeController backup(provider, makeConfig());
    ActivationTracker tracker;
    // 3 h ON: above the 2 h requirement.
    tracker.record(at(20736, 12), true);
    tracker.record(at(20736, 12) + 3UL * 3600UL, false);

    // 0 h fallback alone is not enough: the boiler was heated enough.
    backup.tick(at(20736, 18, 0), tracker);
    TEST_ASSERT_EQUAL_INT(1, provider.calls);
    TEST_ASSERT_FALSE(backup.isScheduled());
}

void test_fetch_only_happens_in_the_fetch_hour(void) {
    FakeForecastProvider provider;
    BackupChargeController backup(provider, makeConfig());
    ActivationTracker tracker;

    backup.tick(at(20736, 17), tracker);
    backup.tick(at(20736, 19), tracker);
    TEST_ASSERT_EQUAL_INT(0, provider.calls); // wrong hours: no fetch
}

void test_invalid_clock_does_nothing(void) {
    FakeForecastProvider provider;
    BackupChargeController backup(provider, makeConfig());
    ActivationTracker tracker;

    backup.tick(0, tracker); // clock invalid
    TEST_ASSERT_EQUAL_INT(0, provider.calls);
    TEST_ASSERT_FALSE(backup.isScheduled());
    TEST_ASSERT_FALSE(backup.shouldForceOn(0));
}

void test_no_forcing_before_first_evaluation(void) {
    FakeForecastProvider provider;
    BackupChargeController backup(provider, makeConfig());
    // Fresh boot, clock valid: nothing scheduled, nothing forced.
    TEST_ASSERT_FALSE(backup.shouldForceOn(at(20736, 13)));
    TEST_ASSERT_FALSE(backup.shouldForceOn(at(20737, 13)));
}

void test_next_day_can_schedule_again(void) {
    FakeForecastProvider provider;
    BackupChargeController backup(provider, makeConfig());
    ActivationTracker tracker;
    tracker.record(at(20736, 12), true);
    tracker.record(at(20736, 12) + 3600, false);

    provider.scripted.push_back(Result<float, ForecastError>::ok(1.5f));
    backup.tick(at(20736, 18), tracker);
    TEST_ASSERT_TRUE(backup.isScheduled());

    // Day 2: yesterday's window has expired (tick clears it), tomorrow
    // is sunny -> no new schedule.
    provider.scripted.push_back(Result<float, ForecastError>::ok(9.0f));
    backup.tick(at(20737, 18), tracker);
    TEST_ASSERT_FALSE(backup.isScheduled());

    // Day 3: schedule from day 1 has expired; cold + gloomy -> reschedule.
    tracker.record(at(20738, 12), true);
    tracker.record(at(20738, 12) + 3600, false);
    provider.scripted.push_back(Result<float, ForecastError>::ok(1.5f));
    backup.tick(at(20738, 18), tracker);
    TEST_ASSERT_EQUAL_UINT32(at(20739, 13), backup.scheduledStartEpoch());
}

void test_theoretical_pmax_summer_solstice_matches_config(void) {
    // 2026-06-21 = Unix day 20625 (summer solstice).
    const float p = BackupChargeController::theoreticalMiddayPmaxW(20625, 46.5, 6000);
    TEST_ASSERT_FLOAT_WITHIN(30.0f, 6000.0f, p); // normalized to the solstice
}

void test_theoretical_pmax_winter_solstice_is_much_lower(void) {
    // 2026-12-21 = Unix day 20808 (winter solstice).
    const float p = BackupChargeController::theoreticalMiddayPmaxW(20808, 46.5, 6000);
    // sin(20.06 deg)/sin(66.94 deg) ~ 0.373 -> ~2236 W at 46.5 deg N.
    TEST_ASSERT_FLOAT_WITHIN(60.0f, 2236.0f, p);
    TEST_ASSERT_TRUE(p < 5000.0f); // below the ON threshold: sun cannot switch on
}

void test_theoretical_pmax_disabled_returns_minus_one(void) {
    TEST_ASSERT_EQUAL_FLOAT(-1.0f,
        BackupChargeController::theoreticalMiddayPmaxW(20808, 46.5, 0));
}

void test_seasonal_override_forces_charge_on_sunny_winter_day(void) {
    FakeForecastProvider provider;
    provider.scripted.push_back(Result<float, ForecastError>::ok(8.0f)); // sunny!
    auto config = makeConfig();
    config.installPmaxSummerMiddayW = 6000;
    config.latitudeDeg = 46.5;
    config.switchOnThresholdW = 5000;
    BackupChargeController backup(provider, config);
    ActivationTracker tracker;
    tracker.record(at(20808, 12), true);
    tracker.record(at(20808, 12) + 3600, false); // 1 h ON < 2 h: cold boiler

    // Winter day, 18:00: forecast sunny (8 h >= 4 h) would normally NOT
    // charge, but the theoretical Pmax of tomorrow (~2236 W) is below the
    // ON threshold -> the charge is forced anyway.
    backup.tick(at(20808, 18), tracker);
    TEST_ASSERT_TRUE(backup.isScheduled());
    TEST_ASSERT_EQUAL_UINT32(at(20809, 13), backup.scheduledStartEpoch());
}

void test_seasonal_override_does_not_fire_in_summer(void) {
    FakeForecastProvider provider;
    provider.scripted.push_back(Result<float, ForecastError>::ok(8.0f)); // sunny
    auto config = makeConfig();
    config.installPmaxSummerMiddayW = 6000;
    config.latitudeDeg = 46.5;
    config.switchOnThresholdW = 5000;
    BackupChargeController backup(provider, config);
    ActivationTracker tracker;
    tracker.record(at(20625, 12), true);
    tracker.record(at(20625, 12) + 3600, false); // cold boiler

    // Summer day: theoretical Pmax tomorrow ~6000 W >= 5000 W -> no forcing
    // despite the cold boiler and despite... forecast is sunny anyway.
    backup.tick(at(20625, 18), tracker);
    TEST_ASSERT_FALSE(backup.isScheduled());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_schedule_created_when_cold_and_gloomy);
    RUN_TEST(test_no_schedule_when_boiler_already_heated);
    RUN_TEST(test_no_schedule_when_forecast_is_sunny);
    RUN_TEST(test_forced_window_active_only_between_start_and_end);
    RUN_TEST(test_window_is_dropped_after_it_ends);
    RUN_TEST(test_evaluation_runs_once_per_day);
    RUN_TEST(test_failed_forecast_assumes_zero_sun_and_forces_when_cold);
    RUN_TEST(test_failed_forecast_does_not_force_when_boiler_heated);
    RUN_TEST(test_fetch_only_happens_in_the_fetch_hour);
    RUN_TEST(test_invalid_clock_does_nothing);
    RUN_TEST(test_no_forcing_before_first_evaluation);
    RUN_TEST(test_next_day_can_schedule_again);
    RUN_TEST(test_theoretical_pmax_summer_solstice_matches_config);
    RUN_TEST(test_theoretical_pmax_winter_solstice_is_much_lower);
    RUN_TEST(test_theoretical_pmax_disabled_returns_minus_one);
    RUN_TEST(test_seasonal_override_forces_charge_on_sunny_winter_day);
    RUN_TEST(test_seasonal_override_does_not_fire_in_summer);
    return UNITY_END();
}
