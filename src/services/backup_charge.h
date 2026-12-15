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
struct BackupChargeConfig {
    float minActivationHours;      // e.g. 2.0
    uint8_t historyDays;          // e.g. 2 (look-back window)
    float sunshineThresholdHours; // e.g. 4.0
    uint8_t startHour;            // e.g. 13 (local)
    uint8_t chargeDurationHours;  // e.g. 3
    uint8_t fetchHour;            // e.g. 18 (local, daily evaluation)
    // Seasonal theoretical peak power (0 = feature disabled):
    int installPmaxSummerMiddayW = 0; // Pmax at solar noon on a summer day
    double latitudeDeg = 46.5;       // for the solar elevation model
    int switchOnThresholdW = 5000;       // "too low" = theoretical midday Pmax
                                       // below this: the sun cannot turn the
                                       // switch ON that day
};

class BackupChargeController {
public:
    BackupChargeController(IForecastProvider& provider,
                           const BackupChargeConfig& config);

    // Daily evaluation + window housekeeping. Call every poll with the
    // current LOCAL epoch seconds (0 = clock invalid: does nothing).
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
    long lastEvaluateDay_ = -1000000000L;
};

#endif
