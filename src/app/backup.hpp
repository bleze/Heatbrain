#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "core/time.hpp"

namespace hb {

// Automatic backups, for when the NAS, its disk or the data folder is lost. Every night the settings
// (an export without history: small), every week a copy of the history database:
//
//   heatbrain-settings-20261217T020000Z.json    the newest 30 are kept
//   heatbrain-history-20261217T020000Z.db       the newest 5 are kept
//
// They go to $HEATBRAIN_BACKUP_DIR when that folder exists (the Docker image sets /backup, which is there
// once the compose file maps it - to another disk than the data), else to <dataDir>/backups.
// Both kinds can be restored in Settings -> System, here or on a new heatbrain.
inline constexpr int kKeepSettingsBackups = 30;
inline constexpr int kKeepHistoryBackups = 5;

struct BackupDir {
    std::filesystem::path path;
    bool separate = false;  // a folder of its own, not below the data folder
};
BackupDir backupDir(const std::filesystem::path& dataDir);

enum class BackupKind { Settings, History };

struct BackupFile {
    std::string name;
    BackupKind kind = BackupKind::Settings;
    Instant at{};
    std::uintmax_t bytes = 0;
};

// The kind and time in a backup's file name; nullopt for any other name (so no path tricks either).
std::optional<BackupFile> parseBackupName(const std::string& name);
// The backups in a folder, newest first. A missing folder is empty.
std::vector<BackupFile> listBackups(const std::filesystem::path& dir);

struct BackupDue {
    bool settings = false;
    bool history = false;
};
// Settings once per local day, history once per 7 days, from 03:00 - or at once when there is none yet.
BackupDue backupDue(const std::vector<BackupFile>& existing, const TimeZone& tz, Instant now);

// Writes the backups asked for, then removes the oldest beyond the number kept. Throws when one cannot
// be written; nothing is removed then.
void writeBackups(const std::filesystem::path& dataDir, const std::filesystem::path& configFile,
                  const std::filesystem::path& dir, BackupDue what, Instant now);

// Run after every control step: makes the backups that are due. Returns what is wrong while the last try
// failed (tried again every hour), else empty.
class BackupSchedule {
public:
    std::string run(const std::filesystem::path& dataDir, const std::filesystem::path& configFile,
                    const std::filesystem::path& dir, const TimeZone& tz, Instant now);

private:
    std::string error_;
    std::optional<Instant> failedAt_;
};

}  // namespace hb
