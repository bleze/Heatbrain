#include "app/backup.hpp"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <fstream>
#include <mutex>
#include <regex>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "app/transfer.hpp"
#include "core/log.hpp"
#include "storage/history.hpp"

namespace hb {

namespace fs = std::filesystem;
using namespace std::chrono;

namespace {

constexpr int kBackupHour = 3;  // local time
constexpr auto kRetryAfter = hours{1};

std::string backupName(BackupKind kind, Instant at) {
    return kind == BackupKind::Settings ? std::format("heatbrain-settings-{:%Y%m%dT%H%M%SZ}.json", at)
                                        : std::format("heatbrain-history-{:%Y%m%dT%H%M%SZ}.db", at);
}

void removeOldest(const fs::path& dir, BackupKind kind, int keep) {
    int seen = 0;
    for (const auto& b : listBackups(dir)) {  // newest first
        if (b.kind != kind || ++seen <= keep) continue;
        std::error_code ec;
        fs::remove(dir / b.name, ec);
        if (ec) log::warn("Backup: could not remove the old {}: {}", b.name, ec.message());
    }
}

}  // namespace

BackupDir backupDir(const fs::path& dataDir) {
    std::error_code ec;
    if (const char* env = std::getenv("HEATBRAIN_BACKUP_DIR"); env && *env && fs::is_directory(env, ec)) {
        return {env, true};
    }
    return {dataDir / "backups", false};
}

std::optional<BackupFile> parseBackupName(const std::string& name) {
    static const std::regex re(
        R"(^heatbrain-(settings|history)-(\d{4})(\d{2})(\d{2})T(\d{2})(\d{2})(\d{2})Z\.(json|db)$)");
    std::smatch m;
    if (!std::regex_match(name, m, re)) return std::nullopt;
    const bool settings = m[1] == "settings";
    if (settings != (m[8] == "json")) return std::nullopt;
    const auto at = parseIsoUtc(std::format("{}-{}-{}T{}:{}:{}", m[2].str(), m[3].str(), m[4].str(), m[5].str(),
                                            m[6].str(), m[7].str()));
    if (!at) return std::nullopt;
    return BackupFile{name, settings ? BackupKind::Settings : BackupKind::History, *at, 0};
}

std::vector<BackupFile> listBackups(const fs::path& dir) {
    std::vector<BackupFile> out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    for (const auto& e : fs::directory_iterator(dir)) {
        auto b = parseBackupName(e.path().filename().string());
        if (!b || !e.is_regular_file(ec)) continue;
        b->bytes = e.file_size(ec);
        out.push_back(*b);
    }
    std::ranges::sort(out, [](const BackupFile& a, const BackupFile& b) { return a.at > b.at; });
    return out;
}

BackupDue backupDue(const std::vector<BackupFile>& existing, const TimeZone& tz, Instant now) {
    const auto local = tz.toLocal(now);
    const auto due = [&](BackupKind kind, int everyDays) {
        const auto last = std::ranges::find(existing, kind, &BackupFile::kind);  // newest first
        if (last == existing.end()) return true;
        return hourOfDay(local) >= kBackupHour &&
               floor<days>(local) - floor<days>(tz.toLocal(last->at)) >= days{everyDays};
    };
    return {due(BackupKind::Settings, 1), due(BackupKind::History, 7)};
}

void writeBackups(const fs::path& dataDir, const fs::path& configFile, const fs::path& dir, BackupDue what, Instant now) {
    // The control loop and "Back up now" in the web UI.
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    fs::create_directories(dir);
    // Written beside the target, then renamed: a half-written backup never looks like a good one.
    const fs::path tmp = dir / "heatbrain-backup.tmp";
    if (what.settings) {
        auto bundle = buildExport(dataDir, configFile, /*withHistory=*/false);
        bundle["backup"] = true;  // the logins in it may be out of date, see applyImport
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out << bundle.dump(2);
            out.close();
            if (!out) throw std::runtime_error("cannot write to " + dir.string());
        }
        fs::rename(tmp, dir / backupName(BackupKind::Settings, now));
    }
    if (what.history && fs::exists(dataDir / "history.db")) {
        fs::remove(tmp);  // VACUUM INTO wants a new file
        {
            History history(dataDir / "history.db");
            history.snapshotTo(tmp);
        }
        fs::rename(tmp, dir / backupName(BackupKind::History, now));
    }
    if (what.settings) removeOldest(dir, BackupKind::Settings, kKeepSettingsBackups);
    if (what.history) removeOldest(dir, BackupKind::History, kKeepHistoryBackups);
}

std::string BackupSchedule::run(const fs::path& dataDir, const fs::path& configFile, const fs::path& dir,
                                const TimeZone& tz, Instant now) {
    if (failedAt_ && now - *failedAt_ < kRetryAfter) return error_;
    try {
        const BackupDue due = backupDue(listBackups(dir), tz, now);
        if (due.settings || due.history) {
            writeBackups(dataDir, configFile, dir, due, now);
            log::info("Backup: {} saved in {}",
                      due.settings && due.history ? "settings and history" : due.settings ? "settings" : "history",
                      dir.string());
        }
        error_.clear();
        failedAt_.reset();
    } catch (const std::exception& e) {
        error_ = e.what();
        failedAt_ = now;
    }
    return error_;
}

}  // namespace hb
