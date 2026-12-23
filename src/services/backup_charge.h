#ifndef BACKUP_CHARGE_H
#define BACKUP_CHARGE_H

#include "hal/interfaces/i_forecast_provider.h"
#include "services/activation_tracker.h"
#include <Arduino.h>

// Backup grid-charging of the boiler.
//
// Once per day (at fetchHour), if the switch has been ON less than
// minActivationHours over the last historyDays AND the charge day is
// expected to be solar-poor, the boiler is charged from the grid the NEXT
// day: the switch is forced ON from startHour for chargeDurationHours.
// "Solar-poor" means the sunshine forecast is below sunshineThresholdHours
// OR (seasonal override) the theoretical midday Pmax of the charge day
// is below switchOnThresholdW, i.e. a day where the sun cannot switch the
// boiler on at all.
//
// Fail-safe: without a valid clock, nothing is ever forced ON from the
// grid. Without access to the weather, a conservative 0 sunshine hours is
// assumed for tomorrow (worst case for solar heating), so an under-heated
// boiler still gets its grid charge; the fallback is logged.
//
// C++11 note: this struct has an explicit constructor on purpose. The
// firmware is built with -std=gnu++11, where a struct with in-class member
// initializers is NOT an aggregate — brace-initializing it (as main.cpp
// once did) is ill-formed there even though the C++17 native tests accept
// it. Always construct through this constructor.
struct BackupChargeConfig {
    BackupChargeConfig(float minActivationHours, uint8_t historyDays,
                       float sunshineThresholdHours, uint8_t startHour,
                       uint8_t chargeDurationHours, uint8_t fetchHour,
                       int installPmaxSummerMiddayW = 0,
                       double latitudeDeg = 46.5,
                       int switchOnThresholdW = 5000)
        : minActivationHours(minActivationHours),
          historyDays(historyDays),
          sunshineThresholdHours(sunshineThresholdHours),
          startHour(startHour),
          chargeDurationHours(chargeDurationHours),
          fetchHour(fetchHour),
          installPmaxSummerMiddayW(installPmaxSummerMiddayW),
          latitudeDeg(latitudeDeg),
          switchOnThresholdW(switchOnThresholdW) {}

    float minActivationHours;      // e.g. 2.0
    uint8_t historyDays;          // e.g. 2 (look-back window)
    float sunshineThresholdHours; // e.g. 4.0
    uint8_t startHour;            // e.g. 13 (local)
    uint8_t chargeDurationHours;  // e.g. 3
    uint8_t fetchHour;            // e.g. 18 (local, daily evaluation)
    // Seasonal theoretical peak power (0 = feature disabled):
    int installPmaxSummerMiddayW; // Pmax at solar noon on a summer day
    double latitudeDeg;           // for the solar elevation model
    int switchOnThresholdW;       // "too low" = theoretical midday Pmax
                                   // below this: the sun cannot turn the
                                   // switch ON that day
};

class BackupChargeController {
public:
    // Sentinel for "no evaluation has ever run since boot" (RAM-only
    // state: a restart forgets both the schedule and the day counter).
    static const long kNeverEvaluated = -1000000000L;

    BackupChargeController(IForecastProvider& provider,
                           const BackupChargeConfig& config);

    // Daily evaluation + window housekeeping. Call every poll with the
    // current LOCAL epoch seconds (0 = clock invalid: does nothing).
    //
    // Boot recovery (anti-cold-water): on the first ticks after a restart,
    // while no daily evaluation has run yet, if the current time is already
    // inside today's charge window, the RAM history reads as "not heated
    // enough" and the seasonal model says the sun cannot switch the boiler
    // ON today, the remainder of today's window is forced immediately.
    // A restart therefore fails toward overheating, never toward cold
    // water. This check stops after the first daily evaluation.
    void tick(unsigned long localEpochSeconds, const ActivationTracker& tracker);

    // True while the forced-charge window is active.
    bool shouldForceOn(unsigned long localEpochSeconds) const;

    bool isScheduled() const { return hasSchedule_; }
    unsigned long scheduledStartEpoch() const { return startEpoch_; }
    unsigned long scheduledEndEpoch() const { return endEpoch_; }
    bool evaluatedToday(long localDayNumber) const {
        return lastEvaluateDay_ == localDayNumber;
    }

    // Theoretical clear-sky midday peak power (W) of the installation for
    // the given local day number (days since 1970-01-01), from the day of
    // year and the latitude: solar declination (Cooper) -> noon elevation
    // -> power ~ sin(elevation), normalized so the summer solstice equals
    // pmaxSummerMiddayW. Returns -1 when the feature is disabled (<= 0).
    static float theoreticalMiddayPmaxW(long localDayNumber,
                                      double latitudeDeg,
                                      int pmaxSummerMiddayW);

private:
    IForecastProvider* provider_;
    BackupChargeConfig config_;
    bool hasSchedule_ = false;
    unsigned long startEpoch_ = 0;
    unsigned long endEpoch_ = 0;
    long lastEvaluateDay_ = kNeverEvaluated;
};

#endif
