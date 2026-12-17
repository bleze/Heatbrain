#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>

#include "app/backup.hpp"
#include "app/transfer.hpp"
#include "storage/history.hpp"
#include "test_support.hpp"

using namespace hb;
using namespace std::chrono;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

const TimeZone kTz("Europe/Copenhagen");

void writeJson(const fs::path& file, const json& j) {
    fs::create_directories(file.parent_path());
    std::ofstream(file) << j.dump();
}
json readJson(const fs::path& file) { return json::parse(std::ifstream(file)); }

json config(const std::string& tz = "Europe/Copenhagen") {
    return json{{"timezone", tz},
                {"price", {{"components", json::array({{{"type", "fixed"}, {"name", "Tax"}, {"amount", 0.1}}})}}}};
}

Instant at(const char* utc) { return *parseIsoUtc(utc); }

int count(const fs::path& dir, BackupKind kind) {
    return static_cast<int>(std::ranges::count(listBackups(dir), kind, &BackupFile::kind));
}

}  // namespace

TEST_CASE("Backup file names") {
    const auto s = parseBackupName("heatbrain-settings-20261217T020000Z.json");
    REQUIRE(s);
    CHECK(s->kind == BackupKind::Settings);
    CHECK(s->at == at("2026-12-17T02:00:00"));
    CHECK(parseBackupName("heatbrain-history-20261217T020000Z.db"));
    CHECK_FALSE(parseBackupName("heatbrain-history-20261217T020000Z.json"));
    CHECK_FALSE(parseBackupName("../heatbrain-settings-20261217T020000Z.json"));
    CHECK_FALSE(parseBackupName("heatbrain-backup.tmp"));
}

TEST_CASE("Backups are due every night and every week") {
    const auto b = [](BackupKind k, const char* t) { return BackupFile{"", k, at(t), 0}; };
    CHECK(backupDue({}, kTz, at("2026-12-17T12:00:00")).settings);  // none yet: at once
    CHECK(backupDue({}, kTz, at("2026-12-17T12:00:00")).history);
    const std::vector<BackupFile> have{b(BackupKind::Settings, "2026-12-17T02:00:00"), b(BackupKind::History, "2026-12-14T02:00:00")};
    CHECK_FALSE(backupDue(have, kTz, at("2026-12-17T22:00:00")).settings);
    CHECK_FALSE(backupDue(have, kTz, at("2026-12-18T01:55:00")).settings);  // 02:55 local
    CHECK(backupDue(have, kTz, at("2026-12-18T02:00:00")).settings);        // 03:00 local
    CHECK_FALSE(backupDue(have, kTz, at("2026-12-18T02:00:00")).history);
    CHECK(backupDue(have, kTz, at("2026-12-21T02:00:00")).history);
}

TEST_CASE("Backup, lose the data, restore") {
    test::TempDir data, backup, fresh;
    writeJson(data.path() / "heatbrain.json", config());
    writeJson(data.path() / "netatmo-tokens.json", {{"refresh_token", "old"}});
    {
        History h(data.path() / "history.db");
        h.recordTemperature({at("2026-12-16T12:00:00"), "netatmo:a", "bedroom", 19.5, std::nullopt});
    }
    BackupSchedule schedule;
    CHECK(schedule.run(data.path(), data.path() / "heatbrain.json", backup.path(), kTz, at("2026-12-17T02:00:00")).empty());
    CHECK(schedule.run(data.path(), data.path() / "heatbrain.json", backup.path(), kTz, at("2026-12-17T02:05:00")).empty());
    REQUIRE(listBackups(backup.path()).size() == 2);
    CHECK_FALSE(fs::exists(backup.path() / "heatbrain-backup.tmp"));

    const json bundle = readJson(backup.path() / "heatbrain-settings-20261217T020000Z.json");
    applyImport(bundle, fresh.path(), fresh.path() / "heatbrain.json");
    CHECK(readJson(fresh.path() / "netatmo-tokens.json")["refresh_token"] == "old");
    const fs::path copy = fresh.path() / "copy.db";
    fs::copy_file(backup.path() / "heatbrain-history-20261217T020000Z.db", copy);
    importHistory(copy, fresh.path());
    CHECK_FALSE(fs::exists(copy));
    {
        History h(fresh.path() / "history.db");
        CHECK(h.temperatures("bedroom", Instant{}, at("2026-12-18T00:00:00")).size() == 1);
    }

    // Restored where heatbrain still has a login: that one is newer than the backup's.
    writeJson(data.path() / "netatmo-tokens.json", {{"refresh_token", "newer"}});
    applyImport(bundle, data.path(), data.path() / "heatbrain.json");
    CHECK(readJson(data.path() / "netatmo-tokens.json")["refresh_token"] == "newer");
}

TEST_CASE("Old backups are removed, other files are not") {
    test::TempDir data, backup;
    writeJson(data.path() / "heatbrain.json", config());
    { History h(data.path() / "history.db"); }
    writeJson(backup.path() / "mine.json", json::object());
    const Instant start = at("2026-10-01T02:00:00");
    for (int d = 0; d < kKeepSettingsBackups + 3; ++d) {
        writeBackups(data.path(), data.path() / "heatbrain.json", backup.path(), {true, d < kKeepHistoryBackups + 2}, start + days{d});
    }
    CHECK(count(backup.path(), BackupKind::Settings) == kKeepSettingsBackups);
    CHECK(count(backup.path(), BackupKind::History) == kKeepHistoryBackups);
    CHECK(listBackups(backup.path()).front().at == start + days{kKeepSettingsBackups + 2});
    CHECK(fs::exists(backup.path() / "mine.json"));
}

TEST_CASE("A backup that fails says so, and is tried again after an hour") {
    test::TempDir data;
    writeJson(data.path() / "heatbrain.json", config());
    const fs::path dir = data.path() / "blocked";
    std::ofstream(dir) << "a file where the folder should be";
    BackupSchedule schedule;
    const auto run = [&](const char* t) { return schedule.run(data.path(), data.path() / "heatbrain.json", dir, kTz, at(t)); };
    CHECK_FALSE(run("2026-12-17T02:00:00").empty());
    fs::remove(dir);
    CHECK_FALSE(run("2026-12-17T02:30:00").empty());
    CHECK(run("2026-12-17T03:00:00").empty());
    CHECK(count(dir, BackupKind::Settings) == 1);
}

TEST_CASE("Only a heatbrain history replaces the history") {
    test::TempDir dir;
    {
        History h(dir.path() / "history.db");
        h.recordTemperature({at("2026-12-16T12:00:00"), "netatmo:a", "bedroom", 19.5, std::nullopt});
    }
    const fs::path bad = dir.path() / "bad.db";
    std::ofstream(bad) << "hello";
    CHECK_THROWS_AS(importHistory(bad, dir.path()), std::invalid_argument);
    CHECK_FALSE(fs::exists(bad));
    History h(dir.path() / "history.db");
    CHECK(h.temperatures("bedroom", Instant{}, at("2026-12-18T00:00:00")).size() == 1);
}
