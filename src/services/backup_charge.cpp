#include "services/backup_charge.h"
#include "utils/logging.h"
#include <cmath>

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kDeg2Rad = kPi / 180.0;
} // namespace

BackupChargeController::BackupChargeController(IForecastProvider& provider,
                                               const BackupChargeConfig& config)
    : provider_(&provider), config_(config) {}

float BackupChargeController::theoreticalMiddayPmaxW(long localDayNumber,
                                                  double latitudeDeg,
                                                  int pmaxSummerMiddayW) {
    if (pmaxSummerMiddayW <= 0) return -1.0f; // feature disabled

    // Calendar day of the year (1..365) from the Unix day number, via
    // Hinnant's civil_from_days (its doy is March-based: 0 = Mar 1).
    const long z = localDayNumber + 719468L;
    const long era = (z >= 0 ? z : z - 146096L) / 146097L;
    const unsigned long doe = (unsigned long)(z - era * 146097L);
    const unsigned long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned long marchDoy = doe - (365 * yoe + yoe / 4 - yoe / 100); // [0,365]
    const unsigned long dayOfYear =
        (marchDoy >= 306) ? marchDoy - 305 : marchDoy + 60; // Jan 1 = 1

    // Solar declination (Cooper's approximation) and noon elevation.
    const double decl = -23.44 * std::cos(2.0 * kPi * (double)(dayOfYear + 10) / 365.0);
    const double lat = latitudeDeg * kDeg2Rad;
    const double elevNoonDeg = 90.0 - std::fabs(lat - decl * kDeg2Rad) / kDeg2Rad;

    // Clear-sky model: power ~ sin(noon elevation), normalized so that the
    // summer solstice (decl = +23.44 deg) equals pmaxSummerMiddayW.
    const double elevSummerDeg =
        90.0 - std::fabs(lat - 23.44 * kDeg2Rad) / kDeg2Rad;
    const double ratio = std::sin(elevNoonDeg * kDeg2Rad) /
                         std::sin(elevSummerDeg * kDeg2Rad);
    return (float)(pmaxSummerMiddayW * ratio);
}

void BackupChargeController::tick(unsigned long localEpochSeconds,
                                  const ActivationTracker& tracker) {
    if (localEpochSeconds == 0) return; // no valid clock

    // Housekeeping: a schedule that is past its window is dropped.
    if (hasSchedule_ && localEpochSeconds >= endEpoch_) {
        hasSchedule_ = false;
    }

    const long day = (long)(localEpochSeconds / 86400UL);
    const int hour = (int)((localEpochSeconds / 3600UL) % 24UL);

    // Boot recovery: until the first daily evaluation has run, the RAM
    // history is empty (a restart forgets it) and any schedule made before
    // the restart is lost. If we are already inside today's charge window
    // and the sun cannot heat the boiler today, force the remainder of the
    // window now — a restart must fail toward overheating, never toward
    // cold water. Seasonal model only (no forecast fetch at boot); this
    // check disarms itself after the first daily evaluation.
    if (lastEvaluateDay_ == kNeverEvaluated && !hasSchedule_ &&
        hour >= (int)config_.startHour &&
        hour < (int)config_.startHour + (int)config_.chargeDurationHours &&
        config_.installPmaxSummerMiddayW > 0) {
        const uint32_t onMs =
            tracker.onMsInLastDays(localEpochSeconds, config_.historyDays);
        const uint32_t thresholdMs =
            (uint32_t)(config_.minActivationHours * 3600.0f) * 1000UL;
        const float pmax = theoreticalMiddayPmaxW(day, config_.latitudeDeg,
                                                  config_.installPmaxSummerMiddayW);
        if (onMs < thresholdMs && pmax >= 0.0f &&
            pmax < (float)config_.switchOnThresholdW) {
            startEpoch_ = (unsigned long)day * 86400UL +
                          (unsigned long)config_.startHour * 3600UL;
            endEpoch_ = startEpoch_ +
                        (unsigned long)config_.chargeDurationHours * 3600UL;
            hasSchedule_ = true;
            LOG_INFO("BACKUP", "boot inside charge window, forcing remainder");
        }
    }

    // One evaluation per day, inside the fetch hour.
    if (hour != config_.fetchHour) return;
    if (lastEvaluateDay_ == day) return;
    lastEvaluateDay_ = day; // evaluated (real forecast or 0 h fallback)

    const auto forecast = provider_->getTomorrowSunshineHours(localEpochSeconds);
    float sunshineHours = 0.0f;
    if (forecast.isError()) {
        // No access to the weather: conservative hypothesis of 0 sunshine
        // hours tomorrow (worst case for solar heating), so an under-heated
        // boiler still gets its grid charge. Logged so a permanently broken
        // forecast path (e.g. https:// on a TLS-less transport) is visible.
        LOG_VALUE("BACKUP", "no forecast, assuming 0h sun, err=",
                  (int)forecast.unwrapErr());
    } else {
        sunshineHours = forecast.unwrap();
    }

    const uint32_t onMs =
        tracker.onMsInLastDays(localEpochSeconds, config_.historyDays);
    const uint32_t thresholdMs =
        (uint32_t)(config_.minActivationHours * 3600.0f) * 1000UL;

    const bool notEnoughHeating = onMs < thresholdMs;
    bool poorSunTomorrow = sunshineHours < config_.sunshineThresholdHours;

    // Seasonal override: if the theoretical midday Pmax of the charge day
    // (tomorrow) is below the switch ON threshold, the sun cannot turn the
    // boiler on that day at all -> force the grid charge regardless of
    // the weather forecast.
    if (!poorSunTomorrow && config_.installPmaxSummerMiddayW > 0) {
        const float pmax = theoreticalMiddayPmaxW(day + 1, config_.latitudeDeg,
                                                  config_.installPmaxSummerMiddayW);
        LOG_VALUE("BACKUP", "theoretical midday Pmax tomorrow W=", (int)(pmax + 0.5f));
        if (pmax >= 0.0f && pmax < (float)config_.switchOnThresholdW) {
            poorSunTomorrow = true;
            LOG_INFO("BACKUP", "seasonal Pmax too low, forcing grid charge");
        }
    }

    if (!notEnoughHeating || !poorSunTomorrow) {
        return;
    }

    // Tomorrow, from startHour local, for chargeDurationHours.
    startEpoch_ = ((unsigned long)day + 1UL) * 86400UL +
                  (unsigned long)config_.startHour * 3600UL;
    endEpoch_ = startEpoch_ + (unsigned long)config_.chargeDurationHours * 3600UL;
    hasSchedule_ = true;
}

bool BackupChargeController::shouldForceOn(unsigned long localEpochSeconds) const {
    if (!hasSchedule_ || localEpochSeconds == 0) return false;
    return localEpochSeconds >= startEpoch_ && localEpochSeconds < endEpoch_;
}
