// Commands built on the controller: plan, run, history, override.

#include <algorithm>
#include <atomic>
#include <csignal>
#include <format>
#include <iostream>
#include <memory>
#include <set>
#include <thread>

#include <fstream>
#include "core/version.hpp"
#include "app/backup.hpp"
#include "app/cameras.hpp"
#include "app/cli.hpp"
#include "app/config.hpp"
#include "app/controller.hpp"
#include "app/cost_report.hpp"
#include "app/digest.hpp"
#include "app/meter_sync.hpp"
#include "app/power_mix_sync.hpp"
#include "core/insulation.hpp"
#include "core/air_quality.hpp"
#include "sensors/push.hpp"
#include "app/rooms.hpp"
#include "core/log.hpp"
#include "notify/notifier.hpp"
#include "sensors/sensors.hpp"
#include "web/server.hpp"

namespace hbcli {

using namespace std::chrono;
namespace fs = std::filesystem;
using hb::Instant;

namespace {

Instant nowSeconds() { return floor<seconds>(system_clock::now()); }

// Everything the controller needs, owned in one place (members are declared in
// dependency order: later members hold references to earlier ones).
struct ControlEnv {
    hb::AppConfig cfg;
    std::unique_ptr<hb::TimeZone> tz;
    hb::HttplibClient internet;
    hb::HttplibClient lan{hb::kPlugConnectTimeout, hb::kPlugReadTimeout};
    std::unique_ptr<hb::CachingHttpClient> cache;
    std::unique_ptr<hb::ProviderContext> ctx;
    std::unique_ptr<hb::PriceModel> prices;
    std::vector<std::unique_ptr<hb::TemperatureSource>> sources;
    std::vector<hb::Plug> plugs;
    std::unique_ptr<hb::Overrides> overrides;
    std::unique_ptr<hb::AwayStore> away;
    std::unique_ptr<hb::BookingStore> bookings;
    std::unique_ptr<hb::History> history;
    std::unique_ptr<hb::Controller> controller;
    seconds tick{300};
};

std::unique_ptr<ControlEnv> loadControlEnv(const Args& args) {
    auto e = std::make_unique<ControlEnv>();
    e->cfg = hb::loadConfig(resolveDataDir(args), exampleConfigCandidates());
    e->tz = std::make_unique<hb::TimeZone>(e->cfg.timezone);
    e->cache = std::make_unique<hb::CachingHttpClient>(e->internet, e->cfg.dataDir / "cache");
    e->ctx = std::make_unique<hb::ProviderContext>(hb::ProviderContext{*e->cache, *e->tz, e->cfg.currency, nowSeconds});
    e->prices = std::make_unique<hb::PriceModel>(e->cfg.raw.at("price"), *e->ctx);
    e->sources = hb::loadTemperatureSources(e->cfg.raw, e->internet, e->cfg.dataDir, nowSeconds);
    // Battery sensors that report by themselves (Shelly H&T): there as soon as one has reported.
    hb::PushRegistry::instance().setFile(e->cfg.dataDir / "pushed-sensors.json");
    e->sources.push_back(std::make_unique<hb::PushSource>("shelly", nowSeconds));
    e->plugs = hb::loadPlugs(e->cfg.raw, e->lan);
    auto rooms = hb::parseRooms(e->cfg.raw, e->plugs);
    e->overrides = std::make_unique<hb::Overrides>(e->cfg.dataDir / "overrides.json");
    e->away = std::make_unique<hb::AwayStore>(e->cfg.dataDir / "away.json");
    e->bookings = std::make_unique<hb::BookingStore>(e->cfg.dataDir / "bookings.json");
    e->history = std::make_unique<hb::History>(e->cfg.dataDir / "history.db");
    if (e->cfg.raw.contains("control")) e->tick = seconds{e->cfg.raw["control"].value("tickSeconds", 300)};
    if (e->tick < seconds{60}) throw std::runtime_error("control.tickSeconds must be at least 60");
    e->controller = std::make_unique<hb::Controller>(*e->tz, *e->prices, e->sources, e->plugs, std::move(rooms),
                                                     e->overrides.get(), e->history.get());
    e->controller->setDataDir(e->cfg.dataDir);
    e->controller->setAwayStore(e->away.get());
    e->controller->setBookingStore(e->bookings.get());
    e->controller->setOutdoorSensor(e->cfg.raw.value("outdoorSensor", std::string()));
    {
        // Open-window detection, on unless switched off: "openWindow": {"enabled", "drop", "pauseMinutes"}.
        hb::OpenWindowConfig ow;
        if (const auto& j = e->cfg.raw.value("openWindow", nlohmann::json::object()); j.is_object()) {
            ow.enabled = j.value("enabled", true);
            ow.drop = std::clamp(j.value("drop", 1.0), 0.3, 5.0);
            ow.pause = minutes{std::clamp(j.value("pauseMinutes", 30), 5, 240)};
        }
        e->controller->setOpenWindow(ow);
        // Weather forecast, on unless switched off: "forecast": {"enabled", "latitude", "longitude"}; without a
        // position, where the Netatmo station is.
        const auto& f = e->cfg.raw.value("forecast", nlohmann::json::object());
        if (!f.is_object() || f.value("enabled", true)) {
            std::optional<std::pair<double, double>> at;
            if (f.is_object() && f.contains("latitude") && f.contains("longitude") && f["latitude"].is_number() &&
                f["longitude"].is_number()) {
                at = {{f["latitude"].get<double>(), f["longitude"].get<double>()}};
            }
            e->controller->setForecast(e->cache.get(), at);
        }
    }
    // Thermostats (DEVIreg Smart): their own sensors are a temperature source too.
    hb::DeviRegistry::instance().setDataDir(e->cfg.dataDir);
    if (auto thermostats = hb::parseThermostats(e->cfg.raw); !thermostats.empty()) {
        e->sources.push_back(std::make_unique<hb::DeviSource>(thermostats));
        e->controller->setThermostats(std::move(thermostats));
    }
    // Outdoor cameras, for the dashboard (their pictures) and the alerts (one that stops answering).
    hb::CameraHub::instance().configure(hb::parseCameras(e->cfg.raw));
    // Load the night schedule two control steps before the Wi-Fi goes off (at least 10 minutes).
    e->controller->setOfflineWindow(hb::parseWifiOff(e->cfg.raw),
                                    std::max(minutes{10}, duration_cast<minutes>(e->tick * 2)));
    return e;
}

std::string fmtTemp(const nlohmann::json& j, const char* key) {
    return j.contains(key) ? std::format("{:.1f}°C", j[key].get<double>()) : "-";
}

void printRoomResult(const hb::RoomResult& r, const hb::TimeZone&, const std::string& currency) {
    const auto& d = r.decision;
    const auto& in = d.inputs;
    std::cout << std::format("{} ({})  ->  {:<3}  {}\n", r.room->id, r.room->name, d.on ? "ON" : "OFF",
                             hb::reasonCode(d.reason));
    std::cout << "    " << d.detail << "\n";
    std::string facts;
    if (in.temperature) {
        facts += std::format("{:.1f}°C", *in.temperature);
        if (in.temperatureAgeMinutes) facts += std::format(" ({} min old)", *in.temperatureAgeMinutes);
    } else if (!r.room->priceOnly) {
        facts += "no temperature";
    }
    if (in.target) facts += std::format(", target {:.1f}°C ({})", *in.target, in.targetLabel);
    if (in.price) {
        facts += std::format("{}price {:.2f} {}/kWh", facts.empty() ? "" : ", ", *in.price, currency);
        if (in.medianPrice) facts += std::format(" (24h median {:.2f})", *in.medianPrice);
    }
    if (!facts.empty()) std::cout << "    " << facts << "\n";
}

}  // namespace

int runPlan(const Args& args) {
    auto env = loadControlEnv(args);
    const auto result = env->controller->tick(nowSeconds(), /*apply=*/false);
    std::cout << std::format("What heatbrain would do now ({}):\n\n", hb::formatLocalHm(env->tz->toLocal(nowSeconds())));
    for (const auto& r : result.rooms) {
        printRoomResult(r, *env->tz, env->cfg.currency);
        std::string plugs;
        for (const auto& id : r.room->plugIds) {
            const auto& p = *std::ranges::find_if(env->plugs, [&](const hb::Plug& pl) { return pl.id == id; });
            plugs += std::format("{}{} [{}]", plugs.empty() ? "" : ", ", id,
                                 p.mode == hb::PlugMode::Live ? "live" : "dryrun");
        }
        std::cout << "    plugs: " << plugs << "\n\n";
    }
    for (const auto& p : result.problems) {
        std::cout << std::format("{}: {}  [{}]\n", p.severity == hb::Severity::Critical ? "CRITICAL" : "WARNING",
                                 p.message, p.key);
    }
    return 0;
}

int runNotifyTest(const Args& args) {
    const auto cfg = hb::loadConfig(resolveDataDir(args), exampleConfigCandidates());
    hb::HttplibClient http;
    auto nc = hb::loadNotifications(cfg.raw, http);
    if (nc.channels.empty()) {
        std::cout << "No notification channels configured (notifications.channels in "
                  << cfg.configFile.string() << ")\n";
        return 1;
    }
    int failures = 0;
    for (auto& ch : nc.channels) {
        try {
            ch->sendText("heatbrain test", "If you can read this, notifications work. 🔥");
            std::cout << ch->name() << ": sent\n";
        } catch (const std::exception& e) {
            ++failures;
            std::cout << ch->name() << ": FAILED - " << e.what() << "\n";
        }
    }
    return failures ? 1 : 0;
}

// --- run ---------------------------------------------------------------------------------

namespace {
std::atomic<bool> g_stop{false};
std::atomic<bool> g_wake{false};    // set by the web UI after an override: tick now
std::atomic<bool> g_reload{false};  // set by the web UI after saving settings
extern "C" void onSignal(int) { g_stop = true; }

std::vector<fs::path> webRootCandidates() {
    std::vector<fs::path> c;
#ifdef HEATBRAIN_SOURCE_DIR
    c.push_back(fs::path(HEATBRAIN_SOURCE_DIR) / "web");
#endif
    c.push_back("/app/web");
    c.push_back("web");
    return c;
}

// "airQuality": {"enabled": true, "co2Ppm": 1400}
hb::AirQualityConfig parseAirQuality(const nlohmann::json& cfg) {
    hb::AirQualityConfig c;
    if (cfg.contains("airQuality") && cfg["airQuality"].is_object()) {
        const auto& a = cfg["airQuality"];
        c.enabled = a.value("enabled", true);
        if (a.contains("co2Ppm") && a["co2Ppm"].is_number()) c.highPpm = std::clamp(a["co2Ppm"].get<int>(), 600, 5000);
    }
    return c;
}

// The current reading of a room's chosen sensor ("netatmo:Bedroom" by name, or a full key).
const hb::SensorReading* roomReading(const ControlEnv& env, const hb::RoomConfig& room) {
    const auto& ref = room.sensor;
    if (ref.empty()) return nullptr;
    const std::string source = ref.substr(0, ref.find(':')), key = ref.substr(ref.find(':') + 1);
    for (const auto& [k, reading] : env.controller->readings()) {
        if (k == ref || (k.starts_with(source + ":") && reading.name == key)) return &reading;
    }
    return nullptr;
}

// How well each room keeps its heat (from its learned model and heater power): W/K, per m2 floor
// when set, and the heat it needs for a month at today's outdoor temperature and prices.
struct RoomInsulation {
    double wattsPerK = 0;
    std::optional<double> perM2;
    hb::MonthlyHeat month;
};
std::map<std::string, RoomInsulation> roomInsulation(const ControlEnv& env, const hb::TickResult& result, Instant now) {
    using nlohmann::json;
    std::map<std::string, RoomInsulation> out;
    const auto& cfg = env.cfg.raw;
    std::map<std::string, double> plugWatts, thermostatWatts;
    for (const auto& p : cfg.value("plugs", json::array())) plugWatts[p.value("id", "")] = p.value("watts", 0.0);
    for (const auto& t : cfg.value("thermostats", json::array())) thermostatWatts[t.value("id", "")] = t.value("watts", 0.0);
    // Outdoors over the next 24 h (forecast, else now) and the average price ahead.
    std::optional<double> outside;
    if (const auto& f = env.controller->forecast().forecast) outside = f->meanOver(now, now + hours{24});
    if (!outside && env.controller->outdoor()) outside = env.controller->outdoor()->temperature;
    double priceSum = 0;
    int priceN = 0;
    for (const auto& s : env.controller->prices().slots) {
        if (s.total && s.start >= now - minutes{15} && s.start < now + hours{24}) { priceSum += *s.total; ++priceN; }
    }
    for (const auto& r : result.rooms) {
        if (!r.thermal || r.room->priceOnly) continue;
        double watts = 0;
        if (!r.room->thermostat.empty()) watts = thermostatWatts[r.room->thermostat];
        for (const auto& id : r.room->plugIds) watts += plugWatts[id];
        const auto wpk = hb::heatLossWattsPerK(*r.thermal, watts);
        if (!wpk) continue;
        RoomInsulation ri;
        ri.wattsPerK = *wpk;
        for (const auto& rc : cfg.value("rooms", json::array())) {
            if (rc.value("id", "") == r.room->id && rc.contains("areaM2") && rc["areaM2"].is_number() && rc["areaM2"].get<double>() > 0) {
                ri.perM2 = *wpk / rc["areaM2"].get<double>();
            }
        }
        if (outside && priceN) {
            // The program's average demand over a day: heat/keep hours at their target, off hours none.
            double demand = 0;
            for (int h = 0; h < 24; ++h) {
                const auto p = hb::periodAt(*r.room, h * 60 + 30);
                if (p && p->point.mode != hb::ProgramMode::Off) demand += std::max(0.0, p->point.target - *outside);
            }
            ri.month = hb::monthlyHeat(*wpk, *outside + demand / 24, *outside, priceSum / priceN);
        }
        out[r.room->id] = ri;
    }
    return out;
}

// Insulation notes: a room losing clearly more heat per m2 than the others, and a room that started
// losing heat faster than its own normal.
void insulationProblems(const ControlEnv& env, hb::TickResult& result, Instant now) {
    const auto ins = roomInsulation(env, result, now);
    for (const auto& r : result.rooms) {
        const auto it = ins.find(r.room->id);
        if (it != ins.end() && it->second.perM2) {
            std::vector<double> others;
            for (const auto& [id, o] : ins) if (id != r.room->id && o.perM2) others.push_back(*o.perM2);
            if (hb::poorInsulation(*it->second.perM2, others)) {
                std::string extra = it->second.month.cost > 0
                    ? std::format(" Keeping it warm costs about {:.0f} {} a month at today's temperatures.", it->second.month.cost, env.cfg.currency)
                    : "";
                result.problems.push_back({"room:" + r.room->id + ":insulation", hb::Severity::Info,
                    std::format("{} loses a lot of heat: {:.0f} W per °C, {:.1f} W per °C per m² - worth checking the ceiling, "
                                "windows and vents.{}", r.room->name, it->second.wattsPerK, *it->second.perM2, extra),
                    minutes{0}, hours{24 * 7}});
            }
        }
        if (r.recentThermal && r.earlierThermal && hb::heatLossRose(*r.recentThermal, *r.earlierThermal)) {
            result.problems.push_back({"room:" + r.room->id + ":heatloss-rose", hb::Severity::Warning,
                std::format("{} has been losing heat {:.0f} % faster this week than the weeks before. A window on the latch, "
                            "a vent left open, or something in the insulation?", r.room->name,
                            (r.recentThermal->loss / r.earlierThermal->loss - 1) * 100),
                minutes{0}, hours{24}});
        }
    }
}

// Snapshot for the web UI, rebuilt after every tick.
nlohmann::json buildStatus(const ControlEnv& env, const hb::TickResult& result,
                           const std::vector<hb::Problem>& active, Instant now) {
    using nlohmann::json;
    const auto overrides = env.overrides->load();
    const auto insulation = roomInsulation(env, result, now);
    json rooms = json::array();
    for (const auto& r : result.rooms) {
        json room{{"id", r.room->id},
                  {"name", r.room->name},
                  {"on", r.decision.on},
                  {"reason", hb::reasonCode(r.decision.reason)},
                  {"detail", r.decision.detail},
                  {"inputs", hb::toJson(r.decision.inputs)},
                  {"plugs", r.plugs},
                  {"priceOnly", r.room->priceOnly.has_value()},
                  {"override", nullptr}};
        if (const auto* reading = roomReading(env, *r.room)) {
            if (reading->humidity) room["humidity"] = *reading->humidity;
            if (reading->co2) room["co2"] = *reading->co2;
        }
        json plan = json::array();
        for (const auto& s : r.plan) {
            json seg{{"from", s.from.time_since_epoch().count()}, {"to", s.to.time_since_epoch().count()}, {"kind", s.kind}};
            if (s.target) seg["target"] = *s.target;
            if (s.warmup) seg["warmup"] = true;
            if (s.booked) seg["booked"] = true;
            if (s.coastFrom && s.coastTo) seg["coast"] = {*s.coastFrom, *s.coastTo};
            if (s.coastAbove) seg["coastAbove"] = *s.coastAbove;
            plan.push_back(seg);
        }
        room["plan"] = plan;
        json booked = json::array();
        for (const auto& b : r.bookings) {
            booked.push_back({{"id", b.id}, {"target", b.booking.target},
                              {"from", b.booking.from.time_since_epoch().count()},
                              {"until", b.booking.until.time_since_epoch().count()},
                              {"warmupFrom", (b.booking.from - b.booking.warmup).time_since_epoch().count()},
                              {"warmupMinutes", b.booking.warmup.count()},
                              {"basis", b.basis}, {"reachable", b.reachable},
                              {"active", b.booking.coversAt(now)}});
        }
        room["bookings"] = booked;
        if (r.thermal) room["thermal"] = {{"gain", r.thermal->gain}, {"loss", r.thermal->loss}};
        if (r.overshoot) room["overshoot"] = *r.overshoot;
        if (r.coolingRate) room["coolingRate"] = *r.coolingRate;
        if (r.coastRate) room["coastRate"] = *r.coastRate;
        if (const auto it = insulation.find(r.room->id); it != insulation.end()) {
            room["heatLoss"] = {{"wattsPerK", it->second.wattsPerK}, {"monthKWh", it->second.month.kWh}, {"monthCost", it->second.month.cost}};
            if (it->second.perM2) room["heatLoss"]["perM2"] = *it->second.perM2;
        }
        room["maxTemp"] = r.room->maxTemp;
        if (auto it = overrides.find(r.room->id); it != overrides.end() && it->second.until > now) {
            room["override"] = {{"on", it->second.on}, {"until", it->second.until.time_since_epoch().count()}};
        }
        rooms.push_back(std::move(room));
    }
    json problems = json::array();
    for (const auto& p : active) {
        problems.push_back({{"key", p.key}, {"severity", hb::severityName(p.severity)}, {"message", p.message}});
    }
    json prices = json::array();
    for (const auto& s : env.controller->prices().slots) {
        // From this hour on (the table also holds today's past hours, for the cheapest-hours rooms).
        if (s.total && s.start >= std::chrono::floor<std::chrono::hours>(now)) {
            prices.push_back({s.start.time_since_epoch().count(), *s.total});
        }
    }
    json sensors = json::array();
    for (const auto& [key, r] : env.controller->readings()) {
        json j{{"key", key}, {"name", r.name}, {"kind", r.kind}, {"station", r.station}, {"reachable", r.reachable}};
        if (r.temperature) j["temperature"] = *r.temperature;
        if (r.humidity) j["humidity"] = *r.humidity;
        if (r.co2) j["co2"] = *r.co2;
        if (r.batteryPercent) j["battery"] = *r.batteryPercent;
        if (r.measuredAt) j["ageMinutes"] = duration_cast<minutes>(now - *r.measuredAt).count();
        sensors.push_back(std::move(j));
    }
    json away = nullptr;
    if (const auto a = env.away->load()) {
        away = {{"keepAbove", a->keepAbove}, {"from", a->from.time_since_epoch().count()},
                {"until", a->until.time_since_epoch().count()}, {"active", a->activeAt(now)}};
    }
    json wifiOff = nullptr;
    if (const auto o = env.controller->offlineInfo(now)) {
        wifiOff = {{"start", o->period.start.time_since_epoch().count()},
                   {"end", o->period.end.time_since_epoch().count()},
                   {"active", o->active},
                   {"late", o->late},
                   {"scheduleUntil", o->scheduleUntil ? json(o->scheduleUntil->time_since_epoch().count()) : json(nullptr)},
                   {"armedPlugs", o->armedPlugs},
                   {"radioOff", o->radioOff},
                   {"errors", o->errors}};
    }
    json outdoor = nullptr;
    if (const auto& o = env.controller->outdoor()) outdoor = {{"key", o->key}, {"name", o->name}, {"temperature", o->temperature}};
    // The weather forecast, for Settings and the dashboard: lowest and highest in the next 24 h.
    json forecast = nullptr;
    if (const auto& fi = env.controller->forecast(); fi.location) {
        forecast = {{"latitude", fi.location->first}, {"longitude", fi.location->second}, {"from", fi.locationFrom}};
        if (!fi.error.empty()) forecast["error"] = fi.error;
        if (fi.forecast) {
            std::optional<std::pair<Instant, double>> lo, hi;
            for (Instant t = ceil<hours>(now); t < now + hours{24}; t += hours{1}) {
                const auto v = fi.forecast->at(t);
                if (!v) continue;
                if (!lo || *v < lo->second) lo = {{t, *v}};
                if (!hi || *v > hi->second) hi = {{t, *v}};
            }
            if (lo) forecast["min"] = {{"at", lo->first.time_since_epoch().count()}, {"temperature", lo->second}};
            if (hi) forecast["max"] = {{"at", hi->first.time_since_epoch().count()}, {"temperature", hi->second}};
        }
    }
    json cameras = json::array();
    for (const auto& c : hb::CameraHub::instance().status()) {
        cameras.push_back({{"id", c.id}, {"name", c.name}, {"ownName", c.ownName}, {"model", c.model}, {"firmware", c.firmware},
                           {"ok", c.ok}, {"error", c.error},
                           {"at", c.lastPicture ? json(c.lastPicture->time_since_epoch().count()) : json(nullptr)}});
    }
    return json{{"now", now.time_since_epoch().count()},
                {"away", away},
                {"cameras", cameras},
                {"wifiOff", wifiOff},
                {"outdoor", outdoor},
                {"forecast", forecast},
                {"tickSeconds", env.tick.count()},
                {"version", hb::buildRevision()},
                {"timezone", env.cfg.timezone},
                {"currency", env.cfg.currency},
                // What the dashboard shows under the room chart (Settings -> System).
                {"dashboard", env.cfg.raw.contains("dashboard") && env.cfg.raw["dashboard"].is_object() ? env.cfg.raw["dashboard"]
                                                                                                     : nlohmann::json::object()},
                {"configError", nullptr},
                {"airQuality", {{"enabled", parseAirQuality(env.cfg.raw).enabled}, {"co2Ppm", parseAirQuality(env.cfg.raw).highPpm}}},
                {"rooms", rooms},
                {"problems", problems},
                {"prices", prices},
                {"sensors", sensors}};
}

// Short words for the start message (the web UI has its own, longer labels).
std::string shortReason(hb::Reason r) {
    using hb::Reason;
    switch (r) {
        case Reason::BelowTarget: case Reason::HoldOn: return "heating";
        case Reason::TargetReached: case Reason::HoldOff: return "off, target reached";
        case Reason::PreheatBeforePeak: return "pre-heating before the peak";
        case Reason::PeakAvoid: return "off, expensive now";
        case Reason::BelowComfortDuringPeak: return "heating, too cold to wait";
        case Reason::CheapBoost: return "heating, cheap hour";
        case Reason::CheapHours: return "on, cheapest hours";
        case Reason::NotCheapHours: return "off, waiting for cheap hours";
        case Reason::ScheduledOff: case Reason::AvoidWindow: return "off by program";
        case Reason::KeepAbove: return "heating to stay above the floor";
        case Reason::KeepSatisfied: return "off, above the floor";
        case Reason::StaleDataLimp: return "no temperature yet (limp mode)";
        case Reason::EstimateHeating: return "heating on an estimate (sensor quiet)";
        case Reason::EstimateOff: return "off on an estimate (sensor quiet)";
        case Reason::ManualOn: return "on (manual)";
        case Reason::ManualOff: return "off (manual)";
        case Reason::AboveMax: return "off, above maximum";
        case Reason::BelowMin: return "heating, below minimum";
        case Reason::FrostProtection: return "heating, frost protection";
        case Reason::AwayOff: return "away";
        case Reason::OfflineSchedule: return "following the night schedule";
        case Reason::NoPricesFallback: return "on, no prices (fallback)";
        case Reason::WarmUp: return "warming up for the next period";
        case Reason::WarmUpOnTrack: return "off, on track for the next period";
    }
    return std::string(hb::reasonCode(r));
}

// Title + text for the start notification: updated / restarted / started, then what each room is
// doing, the plugs, tonight's Wi-Fi off period and any problems. Remembers the version it announced.
std::pair<std::string, std::string> startMessage(const ControlEnv& env, const hb::TickResult& result, Instant now) {
    const std::string rev = hb::buildRevision();
    const fs::path versionFile = env.cfg.dataDir / "version.json";
    std::string previous;
    try {
        if (fs::exists(versionFile)) previous = nlohmann::json::parse(std::ifstream(versionFile)).value("revision", "");
    } catch (const std::exception&) {
    }
    std::ofstream(versionFile) << nlohmann::json{{"revision", rev}}.dump();

    std::string title, text;
    if (previous.empty()) title = "heatbrain started";
    else if (previous != rev) title = "heatbrain updated";
    else title = "heatbrain restarted";
    // The version only matters when it changed.
    if (previous != rev && !previous.empty()) text += std::format("New version {} (was {})\n", rev, previous);

    for (const auto& r : result.rooms) {
        const auto& in = r.decision.inputs;
        std::string line = r.room->name;
        if (in.temperature) line += std::format(" {:.1f}°", *in.temperature);
        std::string what = shortReason(r.decision.reason);
        if (what == "heating" && in.target) what = std::format("heating to {:.0f}°", *in.target);
        line += " · " + what;
        text += line + "\n";
    }

    int live = 0, dry = 0;
    for (const auto& p : env.plugs) (p.mode == hb::PlugMode::Live ? live : dry)++;
    std::string tail = live && !dry ? std::format("{} plug{} live", live, live == 1 ? "" : "s")
                       : !live      ? std::format("{} plug{} in dry-run", dry, dry == 1 ? "" : "s")
                                    : std::format("{} live, {} in dry-run", live, dry);
    if (const auto o = env.controller->offlineInfo(now)) {
        const auto start = env.tz->toLocal(o->period.start), end = env.tz->toLocal(o->period.end);
        tail += o->active ? std::format(" · Wi-Fi off until {:%H:%M}", end)
                          : std::format(" · Wi-Fi off {:%H:%M}-{:%H:%M}", start, end);
    }
    const auto problems = result.problems.size();
    tail += problems == 0 ? " · no problems" : std::format(" · {} problem{} (see the dashboard)", problems, problems == 1 ? "" : "s");
    text += tail;
    return {title, text};
}

// The control loop for one configuration. Returns when stopping or when the config changed.
void controlLoop(ControlEnv& env, hb::StatusBoard& board, std::unique_ptr<hb::AlertManager>& alertsPtr, bool announce) {
    hb::log::info("Control: {} room(s), {} plug(s), tick every {} s", env.controller->rooms().size(), env.plugs.size(),
                  env.tick.count());
    for (const auto& p : env.plugs) {
        hb::log::info("  plug {} ({}) {}", p.id, p.host.empty() ? p.type : p.host,
                      p.mode == hb::PlugMode::Live ? "LIVE" : "dryrun");
    }

    auto notifications = hb::loadNotifications(env.cfg.raw, env.internet);
    // Kept across reloads, so saving settings does not re-send alerts already delivered.
    if (!alertsPtr) alertsPtr = std::make_unique<hb::AlertManager>(notifications.policy, *env.tz);
    else alertsPtr->reconfigure(notifications.policy, *env.tz);
    hb::AlertManager& alerts = *alertsPtr;
    static hb::AirQualityTracker air;  // across settings reloads, like the alerts' memory
    hb::log::info("  notifications: {} channel(s)", notifications.channels.size());
    // The start message goes out after the first control step, so it can tell what is happening.
    bool announcePending = announce && notifications.notifyOnStart;
    const auto deliver = [&](const hb::Alert& a) {
        const char* kind = a.kind == hb::Alert::Kind::Resolved   ? "RESOLVED"
                           : a.kind == hb::Alert::Kind::Reminder ? "REMINDER"
                                                                 : "ALERT";
        hb::log::warn("{} [{}] {}", kind, a.key, a.message);
        if (notifications.channels.empty()) return true;  // logging is the delivery
        bool any = false;
        for (auto& ch : notifications.channels) {
            try {
                ch->send(a);
                any = true;
            } catch (const std::exception& e) {
                hb::log::warn("{}: {}", ch->name(), e.what());
            }
        }
        return any;
    };

    const fs::path digestFile = env.cfg.dataDir / "digest.json";
    hb::DigestState digest = hb::loadDigestState(digestFile);
    const auto digestOpts = hb::parseDigestOptions(env.cfg.raw);

    std::set<std::string> seenKeys;
    while (!g_stop && !g_reload) {
        const Instant now = nowSeconds();
        hb::TickResult result;
        try {
            result = env.controller->tick(now, /*apply=*/true);
        } catch (const std::exception& e) {
            result.problems.push_back({"controller:tick", hb::Severity::Critical,
                                       std::string("Control step failed: ") + e.what(), minutes{0}, std::nullopt});
        }
        for (const auto& r : result.rooms) {
            const std::string line = std::format("{}: {} {} - {}", r.room->id, r.decision.on ? "ON " : "OFF",
                                                 hb::reasonCode(r.decision.reason), r.decision.detail);
            if (r.changed) hb::log::info("{}", line);
            else hb::log::debug("{}", line);
        }
        // Problems are logged as soon as they appear; alerts follow the debounce policy.
        std::set<std::string> keys;
        for (const auto& p : result.problems) {
            keys.insert(p.key);
            if (!seenKeys.contains(p.key)) hb::log::info("Problem seen [{}] {}", p.key, p.message);
        }
        seenKeys = keys;
        try {
            insulationProblems(env, result, now);
        } catch (const std::exception& e) {
            hb::log::warn("Insulation: {}", e.what());
        }
        // Air quality: CO2 high in a room (held during quiet hours; what happened in them comes in the morning).
        const auto airCfg = parseAirQuality(env.cfg.raw);
        const bool quietNow = alerts.quietAt(now);
        for (const auto& r : result.rooms) {
            const auto* reading = roomReading(env, *r.room);
            const bool fresh = reading && reading->co2 && reading->reachable && reading->measuredAt && now - *reading->measuredAt < minutes{30};
            air.update(r.room->id, r.room->name, fresh ? reading->co2 : std::nullopt, now, quietNow, *env.tz, airCfg, result.problems);
        }
        if (const auto m = air.morningSummary(quietNow, *env.tz, airCfg)) {
            hb::log::info("{}: {}", m->first, m->second);
            for (auto& ch : notifications.channels) {
                try {
                    ch->sendText(m->first, m->second);
                } catch (const std::exception& e) {
                    hb::log::warn("{}: {}", ch->name(), e.what());
                }
            }
        }
        // The nightly backup. Not before heatbrain is set up: an empty one after losing the data folder
        // must not push the good backups out.
        static hb::BackupSchedule backups;  // across settings reloads: when the last try failed
        if (!env.controller->rooms().empty()) {
            const auto dir = hb::backupDir(env.cfg.dataDir).path;
            if (const auto why = backups.run(env.cfg.dataDir, env.cfg.configFile, dir, *env.tz, now); !why.empty()) {
                result.problems.push_back({"backup:failed", hb::Severity::Warning,
                                           std::format("The backup to {} failed: {}. Tried again every hour.", dir.string(), why),
                                           minutes{0}, std::nullopt});
            }
        }
        alerts.update(now, result.problems, deliver, result.held);
        if (announcePending) {
            announcePending = false;
            const auto [title, text] = startMessage(env, result, now);
            hb::log::info("{}: {}", title, text);
            for (auto& ch : notifications.channels) {
                try {
                    ch->sendText(title, text);
                } catch (const std::exception& e) {
                    hb::log::warn("{}: {}", ch->name(), e.what());
                }
            }
        }
        board.set(buildStatus(env, result, alerts.activeProblems(now), now));

        // Weekly summary (Monday morning), monthly report (the 1st) and tomorrow's-price heads-up.
        try {
            const auto recent = env.history->prices(now - hours{24 * 7}, hb::startOfLocalDay(*env.tz, now));
            const auto messages = hb::dueDigests(
                now, *env.tz, digest, digestOpts,
                [&](Instant end, int days) { return hb::costReport(env.cfg.raw, *env.history, end, days); }, env.controller->prices(),
                recent);
            if (!messages.empty()) hb::saveDigestState(digestFile, digest);
            for (const auto& m : messages) {
                hb::log::info("{}: {}", m.title, m.text);
                for (auto& ch : notifications.channels) {
                    try {
                        ch->sendText(m.title, m.text);
                    } catch (const std::exception& e) {
                        hb::log::warn("{}: {}", ch->name(), e.what());
                    }
                }
            }
        } catch (const std::exception& e) {
            hb::log::warn("Digest: {}", e.what());
        }

        // Once a day: is there a Tasmota release newer than what the plugs run?
        if (hb::firmwareCheckDue(now, *env.tz, digest, digestOpts)) {
            digest.lastFirmwareCheck = hb::formatLocalDate(env.tz->toLocal(now));
            try {
                // Same cached request as the Plugs page (GitHub allows 60 per hour without a token).
                const auto rel = nlohmann::json::parse(
                    env.cache->get("https://api.github.com/repos/arendst/Tasmota/releases/latest", hours{12}).body);
                std::vector<hb::PlugFirmware> fw;
                for (auto& p : env.plugs) {
                    if (p.type != "tasmota") continue;
                    std::string version;
                    try {
                        version = p.sw->status().firmware;
                    } catch (const std::exception&) {
                    }
                    fw.push_back({p.name.empty() ? p.id : p.name, version});
                }
                const std::string tag = rel.value("tag_name", "");
                if (const auto m = hb::firmwareNotice(tag, fw, digest.lastFirmware)) {
                    digest.lastFirmware = tag;
                    hb::log::info("{}: {}", m->title, m->text);
                    for (auto& ch : notifications.channels) {
                        try {
                            ch->sendText(m->title, m->text);
                        } catch (const std::exception& e) {
                            hb::log::warn("{}: {}", ch->name(), e.what());
                        }
                    }
                }
            } catch (const std::exception& e) {
                hb::log::warn("Tasmota release check: {}", e.what());
            }
            hb::saveDigestState(digestFile, digest);
        }

        // Sleep until the next tick boundary; wake early for Ctrl+C/SIGTERM, overrides, reloads.
        const auto tickLen = env.tick;
        const Instant next = Instant{(now.time_since_epoch() / tickLen + 1) * tickLen};
        while (!g_stop && !g_wake && !g_reload && nowSeconds() < next) std::this_thread::sleep_for(milliseconds{250});
        g_wake = false;
    }
}

}  // namespace

int runDaemon(const Args& args) {
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    // The web UI runs for the whole process, even when the configuration is incomplete or
    // invalid: that is where it gets fixed.
    const auto initial = hb::loadConfig(resolveDataDir(args), exampleConfigCandidates());
    hb::log::info("heatbrain started, data in {}", initial.dataDir.string());
    hb::StatusBoard board;
    const auto webCfg = hb::parseWebConfig(initial.raw);
    hb::WebServer web(webCfg, board,
                      hb::WebContext{initial.dataDir, initial.configFile, hb::locateWebRoot(webRootCandidates()),
                                     [] { g_wake = true; }, [] { g_reload = true; }});
    if (webCfg.enabled) web.start();

    bool first = true;
    std::unique_ptr<hb::AlertManager> alerts;
    while (!g_stop) {
        g_reload = false;
        std::unique_ptr<ControlEnv> env;
        try {
            env = loadControlEnv(args);
            for (const auto& p : env->plugs) {
                if (p.mode == hb::PlugMode::Live && env->tick * 2 > duration_cast<seconds>(p.failsafe.pulse)) {
                    throw std::runtime_error(std::format(
                        "plug {}: tick ({} s) must be at most half its fail-safe pulse ({} min)", p.id,
                        env->tick.count(), p.failsafe.pulse.count()));
                }
            }
        } catch (const std::exception& e) {
            hb::log::error("Configuration problem: {}. Fix it in the web UI (Settings).", e.what());
            web.setRooms({});
            board.set(nlohmann::json{{"now", nowSeconds().time_since_epoch().count()},
                                     {"tickSeconds", 300},
                                     {"timezone", initial.timezone},
                                     {"currency", initial.currency},
                                     {"configError", e.what()},
                                     {"rooms", nlohmann::json::array()},
                                     {"problems", nlohmann::json::array()},
                                     {"prices", nlohmann::json::array()},
                                     {"sensors", nlohmann::json::array()}});
            while (!g_stop && !g_reload) std::this_thread::sleep_for(milliseconds{250});
            continue;
        }
        web.setRooms(env->controller->rooms());
        // Meter readings in the background while this configuration runs.
        std::unique_ptr<hb::MeterSync> meter;
        try {
            if (const auto mc = hb::parseMeterConfig(env->cfg.raw)) {
                meter = std::make_unique<hb::MeterSync>(*mc, env->cfg.dataDir, *env->tz);
            }
        } catch (const std::exception& e) {
            hb::log::warn("Meter: {}", e.what());
        }
        // Where the area's electricity comes from (wind, solar, ...), for the room charts.
        std::unique_ptr<hb::PowerMixSync> mix;
        const auto& dash = env->cfg.raw.value("dashboard", nlohmann::json::object());
        const bool mixShown = !dash.is_object() || dash.value("powerMix", true);
        if (const std::string area = hb::spotArea(env->cfg.raw); mixShown && (area == "DK1" || area == "DK2")) {
            mix = std::make_unique<hb::PowerMixSync>(area, env->cfg.dataDir);
        }
        controlLoop(*env, board, alerts, first);
        first = false;
        if (g_reload) hb::log::info("Configuration changed - reloading");
    }
    hb::log::info("heatbrain stopping");
    return 0;
}

// --- history ---------------------------------------------------------------------------

int runHistory(const Args& args) {
    if (args.positional.size() != 1) throw std::runtime_error("Usage: heatbrain history <room> [--hours N] [--all]");
    const auto cfg = hb::loadConfig(resolveDataDir(args), exampleConfigCandidates());
    const hb::TimeZone tz(cfg.timezone);
    hb::History history(cfg.dataDir / "history.db");
    const std::string& room = args.positional[0];
    const Instant to = nowSeconds();
    const Instant from = to - hours{args.hours};

    const auto decisions = history.decisions(room, from, to + seconds{1}, !args.all);
    std::cout << std::format("{} - {} in the last {} h:\n\n", room, args.all ? "all decisions" : "switch events",
                             args.hours);
    std::cout << std::format("  {:<11} {:<3} {:<26} {:>7} {:>7} {:>6}  {}\n", "When", "", "Reason", "Temp", "Target",
                             "Price", "Detail");
    for (const auto& d : decisions) {
        const auto local = tz.toLocal(d.at);
        const std::string when = std::format("{} {}", hb::formatLocalDate(local).substr(5), hb::formatLocalHm(local));
        const std::string price = d.inputs.contains("price") ? std::format("{:.2f}", d.inputs["price"].get<double>()) : "-";
        std::cout << std::format("  {:<11} {:<3} {:<26} {:>7} {:>7} {:>6}  {}\n", when, d.on ? "ON" : "OFF", d.reason,
                                 fmtTemp(d.inputs, "temperature"), fmtTemp(d.inputs, "target"), price, d.detail);
        for (const auto& p : d.plugs) {
            if (p.contains("error")) std::cout << "              ! plug " << p.value("id", "?") << ": " << p["error"].get<std::string>() << "\n";
        }
    }
    if (decisions.empty()) std::cout << "  (nothing recorded - is 'heatbrain run' running?)\n";

    const auto temps = history.temperatures(room, from, to + seconds{1});
    if (!temps.empty()) {
        const auto [mn, mx] = std::ranges::minmax(temps, {}, &hb::TemperatureRecord::temperature);
        std::cout << std::format("\n  Temperature: {} readings, min {:.1f}°C, max {:.1f}°C, latest {:.1f}°C\n",
                                 temps.size(), mn.temperature, mx.temperature, temps.back().temperature);
    }
    return 0;
}

// --- forget ----------------------------------------------------------------------------

int runForget(const Args& args) {
    if (args.positional.size() != 2) throw std::runtime_error("Usage: heatbrain forget <room> <YYYY-MM-DDTHH:MM> [--yes]");
    const auto cfg = hb::loadConfig(resolveDataDir(args), exampleConfigCandidates());
    const hb::TimeZone tz(cfg.timezone);
    const std::string& room = args.positional[0];
    const auto local = hb::parseIsoLocal(args.positional[1]);
    if (!local) throw std::runtime_error("Not a local time: " + args.positional[1] + " (use e.g. 2026-11-25T18:42)");
    const Instant before = tz.toInstant(*local);
    hb::History history(cfg.dataDir / "history.db");

    const auto doomed = history.decisions(room, Instant{}, before, false);
    if (doomed.empty()) {
        std::cout << room << ": no decisions before " << args.positional[1] << "\n";
        return 0;
    }
    // What the plug was on for (each decision until the next, at most 15 minutes: a gap is no control).
    double onHours = 0;
    for (std::size_t i = 0; i + 1 < doomed.size(); ++i) {
        if (doomed[i].on) onHours += duration<double, std::ratio<3600>>(std::min<Instant::duration>(doomed[i + 1].at - doomed[i].at, minutes{15})).count();
    }
    const auto first = tz.toLocal(doomed.front().at), last = tz.toLocal(doomed.back().at);
    std::cout << std::format("{}: {} decisions from {} {} to {} {} (plug on about {:.1f} h)\n", room, doomed.size(),
                             hb::formatLocalDate(first), hb::formatLocalHm(first), hb::formatLocalDate(last),
                             hb::formatLocalHm(last), onHours);
    if (!args.yes) {
        std::cout << "Nothing deleted. Add --yes to delete them (export the history first if you may want them back).\n";
        return 0;
    }
    const auto n = history.forgetDecisions(room, before, hb::formatLocalDate(tz.toLocal(before)));
    std::cout << std::format("Deleted {} decisions. Costs and heating hours no longer count them.\n", n);
    return 0;
}

// --- override --------------------------------------------------------------------------

int runOverride(const Args& args) {
    const auto cfg = hb::loadConfig(resolveDataDir(args), exampleConfigCandidates());
    const hb::TimeZone tz(cfg.timezone);
    const hb::Overrides overrides(cfg.dataDir / "overrides.json");

    if (args.positional.empty()) {
        const auto all = overrides.load();
        if (all.empty()) std::cout << "No manual overrides.\n";
        for (const auto& [room, o] : all) {
            const bool active = o.until > nowSeconds();
            std::cout << std::format("  {:<12} {} until {}{}\n", room, o.on ? "ON " : "OFF",
                                     hb::formatLocalHm(tz.toLocal(o.until)), active ? "" : " (expired)");
        }
        return 0;
    }
    const std::string& room = args.positional[0];
    const std::string action = args.positional.size() > 1 ? args.positional[1] : "";
    if (action == "clear") {
        overrides.clear(room);
        std::cout << room << ": override cleared\n";
        return 0;
    }
    if ((action != "on" && action != "off") || args.positional.size() != 3) {
        throw std::runtime_error("Usage: heatbrain override [<room> on|off <minutes> | <room> clear]");
    }
    const int mins = std::stoi(args.positional[2]);
    if (mins < 1 || mins > 7 * 24 * 60) throw std::runtime_error("minutes must be 1..10080");
    const Instant until = nowSeconds() + minutes{mins};
    overrides.set(room, hb::ManualOverride{action == "on", until});
    std::cout << std::format("{}: manual {} until {} (applied on the next tick of 'heatbrain run')\n", room,
                             action == "on" ? "ON" : "OFF", hb::formatLocalHm(tz.toLocal(until)));
    return 0;
}

}  // namespace hbcli
