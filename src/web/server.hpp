#pragma once

#include <atomic>
#include <filesystem>
#include <map>
#include <functional>
#include <optional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/room.hpp"
#include "core/time.hpp"

namespace httplib {
class Server;
}

namespace hb {

// Latest controller state, written by the control loop and read by web requests.
class StatusBoard {
public:
    void set(nlohmann::json status) {
        std::lock_guard lock(mutex_);
        status_ = std::move(status);
    }
    nlohmann::json get() const {
        std::lock_guard lock(mutex_);
        return status_;
    }

private:
    mutable std::mutex mutex_;
    nlohmann::json status_ = nlohmann::json::object();
};

struct WebConfig {
    bool enabled = true;
    std::string bind = "0.0.0.0";
    int port = 8080;
};

WebConfig parseWebConfig(const nlohmann::json& cfg);  // HEATBRAIN_WEB_PORT (Docker) wins over web.port
std::optional<int> fixedWebPort();

struct WebContext {
    std::filesystem::path dataDir;
    std::filesystem::path configFile;
    std::filesystem::path webRoot;           // empty: API only
    std::function<void()> onOverride;        // an override was set/cleared: re-plan now
    std::function<void()> onConfigSaved;     // config replaced: reload the controller
};

// JSON API + static frontend, served from its own thread.
//
// Dashboard:
//   GET    /api/status                      current decisions, plugs, problems, prices, sensors
//   GET    /api/rooms/<id>/history?hours=N  temperatures, decisions, events, prices
//   POST   /api/rooms/<id>/override         {"on": true, "minutes": 60}
//   DELETE /api/rooms/<id>/override
// Settings:
//   GET    /api/config                      config with secrets masked
//   POST   /api/config/validate             {"errors": [...]}
//   PUT    /api/config                      validate, back up, save, reload
//   GET    /api/meter/status                household meter (Eloverblik): points, last reading, error
//   POST   /api/meter/sync                  fetch meter readings now
//   GET    /api/usage?days=N                measured household use vs. heatbrain's radiators
//   POST   /api/rooms/<id>/bookings         {"from", "until", "target"}: heat the room for a while
//   DELETE /api/bookings/<id>               cancel a booking
//   GET    /api/cameras/<id>/picture        an outdoor camera's latest picture (?maxAge=ms)
//   GET    /api/devi                        paired DEVIreg Smart thermostats and their state
//   POST   /api/devi/pair                   {"code": "<from the DEVI app>"}: pair, list thermostats
//   POST   /api/export?history=1            everything needed to move heatbrain, as one JSON file
//   POST   /api/import                      that file: validate, back up, replace, reload
//   POST   /api/import/history              a history database (weekly backup) as the body: replace, reload
//   GET    /api/backups                     the automatic backups: folder and files, newest first
//   POST   /api/backups                     back up settings and history now
//   POST   /api/backups/restore             {"settings": "<file>", "history": "<file>"}, either may be left out
//   GET    /api/plugs                       live status + fail-safe check of configured plugs
//   POST   /api/plugs/<id>/provision        {"force": false}
//   POST   /api/plugs/<id>/restore          refused while the plug is live
//   POST   /api/discover                    {"subnet": "192.168.1.0/24"}
//   POST   /api/notify/test
//   PUT    /api/bookings/<id>               change a booking {room, from, until, target}
//   GET    /api/sensor-days?key=...         a sensor's last year: daily min/avg/max temperature, humidity
//   GET    /api/batteries                   battery level per sensor per day, and days until empty
//   GET    /api/power-mix                   the price area's power mix per hour (wind, solar, ...)
//   GET    /api/firmware/latest             newest Tasmota release (cached 12 h)
//   POST   /api/plugs/<id>/upgrade          background job: OTA upgrade + fail-safe test
//   POST   /api/plugs/<id>/test             background job: fail-safe function test
//   POST   /api/plugs/<id>/restart
//   GET    /api/jobs                        progress of running/finished jobs per plug

// A long-running device operation with a progress log, polled by the UI.
struct Job {
    std::string plugId;
    std::string kind;              // "upgrade" | "test"
    std::string state = "running"; // running | done | failed
    std::vector<std::pair<long long, std::string>> log;  // (unix time, message)
    long long started = 0;
    long long finished = 0;
};

class WebServer {
public:
    WebServer(WebConfig cfg, const StatusBoard& board, WebContext ctx);
    ~WebServer();

    void start();  // throws if the port cannot be bound
    void stop();
    void setRooms(std::vector<RoomConfig> rooms);

private:
    void routes();
    std::vector<RoomConfig> rooms() const;
    nlohmann::json latestFirmware();
    // Starts fn on a worker thread as the job for plugId; false if any job is running.
    bool startJob(const std::string& plugId, const std::string& kind,
                  std::function<bool(const std::function<void(const std::string&)>& log)> fn);
    void jobSleep(std::chrono::milliseconds d) const;  // throws when the server stops

    WebConfig cfg_;
    const StatusBoard& board_;
    WebContext ctx_;
    mutable std::mutex roomsMutex_;
    std::vector<RoomConfig> rooms_;
    std::unique_ptr<httplib::Server> server_;
    std::thread thread_;

    mutable std::mutex jobsMutex_;
    std::map<std::string, Job> jobs_;
    std::vector<std::thread> workers_;
    std::atomic<bool> stopping_{false};
};

// Finds the frontend files: <source>/web in dev builds, /app/web in Docker, ./web otherwise.
std::filesystem::path locateWebRoot(const std::vector<std::filesystem::path>& candidates);

}  // namespace hb
