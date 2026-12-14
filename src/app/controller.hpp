#pragma once

#include <map>
#include <tuple>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "app/rooms.hpp"
#include "app/thermostats.hpp"
#include "core/forecast.hpp"
#include "core/thermal.hpp"
#include "core/window.hpp"
#include "net/http.hpp"
#include "core/alerts.hpp"
#include "core/battery.hpp"
#include "core/offline.hpp"
#include "core/planner.hpp"
#include "plugs/plugs.hpp"
#include "providers/price_model.hpp"
#include "sensors/temperature_source.hpp"
#include "storage/history.hpp"

namespace hb {

// A booking as the controller plans it: when warming up starts and on what that is based.
struct BookingPlan {
    std::string id;
    Booking booking;            // warmup = the estimate (or the room's setting)
    std::string basis;          // "learned" (from the room's history) | "set" (the room's warm-up setting)
    bool reachable = true;      // false: the room may not reach the target in time (or at all)
    std::optional<Instant> warmingSince;
};

struct RoomResult {
    const RoomConfig* room = nullptr;
    std::vector<BookingPlan> bookings;
    std::optional<ThermalModel> thermal;  // when learned well enough to use
    std::optional<double> coolingRate, coastRate;  // per hour: settled, and the first hours after switching off
    std::optional<ThermalModel> recentThermal, earlierThermal;  // last 7 days / the 4 weeks before
    std::optional<double> overshoot;  // learned rise after switching off (heating stops that much early)
    Decision decision;
    std::vector<PlanSegment> plan;  // next 24 h
    bool changed = false;
    nlohmann::json plugs = nlohmann::json::array();
};

struct TickResult {
    std::vector<RoomResult> rooms;
    std::vector<Problem> problems;  // fed to the AlertManager
    // Keys of problems left out because they are expected right now (the Wi-Fi off period): an alert
    // already sent for one is neither resolved nor repeated until they are reported again.
    std::vector<std::string> held;
};

nlohmann::json toJson(const DecisionInputs& in);

// One control step: read prices and sensors, decide every room, switch live plugs,
// record history. The same code backs `heatbrain plan` (apply = false) and `heatbrain run`.
class Controller {
public:
    Controller(const TimeZone& tz, PriceModel& prices, std::vector<std::unique_ptr<TemperatureSource>>& sources,
               std::vector<Plug>& plugs, std::vector<RoomConfig> rooms, const Overrides* overrides,
               History* history);

    // apply = false: decide only - no plug commands, no history writes.
    TickResult tick(Instant now, bool apply);
    void checkCameras(TickResult& result);

    const std::vector<RoomConfig>& rooms() const { return rooms_; }
    const PriceTable& prices() const { return prices_; }
    const std::map<std::string, SensorReading>& readings() const { return readings_; }
    void setDataDir(std::filesystem::path dir) {
        dataDir_ = std::move(dir);
        loadReadings();
    }
    void setAwayStore(const AwayStore* away) { away_ = away; }
    void setBookingStore(const BookingStore* bookings) { bookings_ = bookings; }
    void setOutdoorSensor(std::string ref) { outdoorSensor_ = std::move(ref); }
    void setThermostats(std::vector<ThermostatConfig> t) { thermostats_ = std::move(t); }
    void setOpenWindow(OpenWindowConfig cfg) { openWindow_ = cfg; }
    // Weather forecast for pre-heating and warm-up: fetched through `http` for `location` (latitude,
    // longitude), or where the Netatmo station is when no location is set. nullptr = no forecast.
    void setForecast(CachingHttpClient* http, std::optional<std::pair<double, double>> location) {
        forecastHttp_ = http;
        forecastLocation_ = location;
    }
    struct ForecastInfo {
        std::optional<std::pair<double, double>> location;
        std::string locationFrom;  // "settings" | "netatmo"
        std::shared_ptr<const OutdoorForecast> forecast;  // corrected to the outdoor sensor
        std::string error;
    };
    const ForecastInfo& forecast() const { return forecastInfo_; }
    // The outdoor reading used in the last tick, if any.
    struct OutdoorUsed {
        std::string key;   // "<source>:<sensor id>" as stored in the history
        std::string name;
        double temperature = 0;
    };
    const std::optional<OutdoorUsed>& outdoor() const { return outdoorUsed_; }

    // Daily Wi-Fi off period (nullopt = none). The night schedule goes onto the plugs `lead`
    // before it starts - at least one control interval, so a tick is sure to fall in between.
    // Call after setDataDir (the loaded schedules survive a restart in <dataDir>/offline.json).
    void setOfflineWindow(std::optional<WifiOffPlan> plan, std::chrono::minutes lead);
    void setOfflineWindow(DayWindow window, std::chrono::minutes lead) {
        setOfflineWindow(WifiOffPlan{window, std::nullopt}, lead);
    }
    struct OfflineInfo {
        OfflinePeriod period;
        bool active = false;                  // inside the period now
        std::vector<std::string> armedPlugs;  // plugs following a loaded schedule
        std::vector<std::string> radioOff;    // plugs that switch their own Wi-Fi off too
        std::vector<std::string> errors;      // plugs whose schedule could not be loaded
        bool late = false;                    // past the planned end and the network isn't back
        std::optional<Instant> scheduleUntil; // how far the loaded schedule reaches
    };
    std::optional<OfflineInfo> offlineInfo(Instant now) const;
    // Share of time a room heated in heat / keep periods on recent days (decision log).
    OfflineDuty learnedDuty(const std::string& roomId, Instant now) const;

private:
    void refreshPrices(Instant now, TickResult& result);
    // Past prices the history doesn't have yet (it only records from when heatbrain ran): the last
    // 8 days, like the power mix, so the price chart reaches back too. Tried once a day.
    void backfillPrices(Instant now);
    // Battery levels once a day per sensor (<dataDir>/battery.json, 3 years), and the warnings
    // timed by when each battery will run out (or before a planned away period).
    void checkBatteries(Instant now, const std::optional<AwayMode>& away, TickResult& result);
    std::map<std::string, std::vector<BatterySample>> battery_;
    bool batteryLoaded_ = false;
    std::optional<Instant> backfillTried_;
    std::optional<Instant> firstTick_;
    bool sensorDaysFilled_ = false;  // the backfill waits until the start-up requests are done
    void readSensors(TickResult& result);
    const SensorReading* findSensor(const std::string& ref) const;
    // A sensor that only reports changes could not report while the Wi-Fi was off: once an off period
    // has started since its value came, that value is not a reading of now until it reports again.
    bool heldThroughWifiOff(const SensorReading& r, Instant now) const;
    // The Wi-Fi off period running at `now`, or else the last one (needs offlineWindow_).
    OfflinePeriod lastOfflinePeriod(Instant now) const;
    nlohmann::json applyToPlugs(const RoomConfig& room, bool on, Instant now, TickResult& result);
    nlohmann::json applyToThermostat(const RoomConfig& room, const Decision& d, TickResult& result);
    std::vector<ThermostatConfig> thermostats_;
    ThermalModel thermalModel(const RoomConfig& room, Instant now);  // learned, refreshed hourly
    ThermalModel fitBetween(const RoomConfig& room, Instant from, Instant to);
    std::optional<double> learnedOvershoot(const RoomConfig& room, Instant now);  // refreshed hourly
    // The last 7 days and the 4 weeks before them, fitted once a day: has the room started losing
    // heat faster (a window on the latch, a vent, wet insulation)?
    std::map<std::string, std::tuple<Instant, ThermalModel, ThermalModel>> trend_;
    void refreshForecast(Instant now, std::optional<double> outdoor, TickResult& result);
    CachingHttpClient* forecastHttp_ = nullptr;
    std::optional<std::pair<double, double>> forecastLocation_;
    OutdoorForecast rawForecast_;
    std::optional<Instant> forecastFetched_;
    std::optional<Instant> forecastFailedAt_;
    ForecastInfo forecastInfo_;
    OpenWindowConfig openWindow_;
    std::map<std::string, OpenWindowDetector> windows_;  // room id -> detector
    std::map<std::string, std::pair<Instant, ThermalModel>> thermal_;
    std::map<std::string, std::pair<Instant, std::optional<double>>> overshoot_;
    // Empty when the plug may be switched live; otherwise why not.
    std::string failsafeProblem(Plug& plug, Instant now);
    void recheckFailsafe(const std::string& plugId);
    void armOffline(const OfflinePeriod& period, Instant now, std::optional<AwayMode> away);
    // A room's fresh temperature and cooling rate, for the night schedule; nullopt without a reading.
    std::optional<OfflineStart> offlineStart(const RoomConfig& room, Instant now);
    void disarmOffline(Instant now, bool networkBack);
    bool networkBackSince(Instant t) const;  // a sensor reading newer than t arrived
    void loadOfflineState();
    void saveOfflineState() const;
    // The last good readings survive a restart (<dataDir>/readings.json): a restart during a
    // short Netatmo outage then behaves like a continuous run (readings count for 30 min).
    void loadReadings();
    void saveReadings() const;
    std::set<std::string> sourcesAnswered_;  // sources that answered in the current tick

    const TimeZone& tz_;
    PriceModel& priceModel_;
    std::vector<std::unique_ptr<TemperatureSource>>& sources_;
    std::vector<Plug>& plugs_;
    std::vector<RoomConfig> rooms_;
    const Overrides* overrides_;
    const AwayStore* away_ = nullptr;
    const BookingStore* bookings_ = nullptr;
    std::string outdoorSensor_;  // "<source>:<id or name>"; empty = first outdoor sensor
    std::optional<OutdoorUsed> outdoorUsed_;
    History* history_;

    PriceTable prices_;
    std::map<std::string, SensorReading> readings_;  // "<source>:<sensor id>", last good reading
    std::map<std::string, bool> lastOn_;             // room id -> previous decision
    std::map<std::string, Instant> onSince_;         // room id -> when it last switched on (while on)
    std::map<std::string, Instant> offSince_;        // room id -> when it last switched off
    std::set<std::string> offLookedUp_;              // rooms whose last switch-off was looked up in the history
    std::map<std::string, std::pair<std::string, Instant>> failsafeChecks_;  // plug id -> (problem, checked at)
    std::filesystem::path dataDir_;  // firmware test records; empty = not checked
    std::optional<Instant> lastPrune_;

    std::optional<WifiOffPlan> offlineWindow_;
    std::chrono::minutes offlineLead_{10};
    struct ArmedRoom {
        Instant start;  // when the Wi-Fi goes off
        Instant until;
        std::vector<OnSpan> spans;
        Instant loadedAt;
    };
    std::map<std::string, ArmedRoom> armedRooms_;          // room id -> schedule followed until
    std::map<std::string, Instant> armedPlugs_;            // plug id -> schedule on the device until
    std::map<std::string, Instant> radioOnlyPlugs_;        // dry-run plug id -> only its Wi-Fi off/on loaded, until
    std::set<std::string> radioOffPlugs_;                  // plugs switching their own Wi-Fi off tonight
    std::optional<OfflinePeriod> armedPeriod_;             // the planned period the schedules are for
    std::optional<Instant> lastDisarmTry_;
    std::optional<Instant> handledPeriodEnd_;  // schedules were loaded for the period ending then
    std::map<std::string, std::pair<bool, Instant>> dryRunFailsafe_;  // plug id -> (installed, checked at)
    bool dryRunHasFailsafe(Plug& plug, Instant now);
    std::map<std::string, std::pair<std::string, Instant>> offlineArmErrors_;  // plug id -> (why, period end)
};

}  // namespace hb
