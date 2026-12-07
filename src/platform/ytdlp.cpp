/*
 * SPDX-FileCopyrightText: 2026 CardTube contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include "ytdlp.h"

#include "logger.h"
#include "process.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace platform::ytdlp {
namespace {

constexpr const char* kSearchSeparator = "\t";

std::string sanitize(std::string value) {
    value.erase(std::remove_if(value.begin(),
                               value.end(),
                               [](unsigned char character) {
                                   return character < 0x20 || character == 0x7f;
                               }),
                value.end());
    return platform::trim_copy(value);
}

int parse_duration(const std::string& raw) {
    if (raw.empty() || raw == "NA" || raw == "None" || raw == "null") {
        return 0;
    }
    try {
        const double seconds = std::stod(raw);
        if (seconds <= 0.0 || seconds > 24.0 * 3600.0) {
            return 0;
        }
        return static_cast<int>(seconds + 0.5);
    }
    catch (...) {
        return 0;
    }
}

bool usable_id(const std::string& id) {
    if (id.size() < 6 || id.size() > 32) {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](unsigned char character) {
        return std::isalnum(character) || character == '-' || character == '_';
    });
}

constexpr const char* kReleaseUrl = "https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp";

// $XDG_DATA_HOME/cardtube/yt-dlp, else ~/.local/share/cardtube/yt-dlp.
std::string own_directory() {
#if defined(_WIN32)
    return {};
#else
    std::string base;
    if (const char* data = std::getenv("XDG_DATA_HOME"); data && data[0] != '\0') {
        base = data;
    }
    else if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        base = std::string(home) + "/.local/share";
    }
    else {
        return {};
    }
    return base + "/cardtube/yt-dlp";
#endif
}

std::string own_binary() {
    const std::string directory = own_directory();
    return directory.empty() ? std::string{} : directory + "/yt-dlp";
}

bool have_own_binary() {
    const std::string path = own_binary();
    return !path.empty() && platform::command_exists(path);
}

UpdateResult fetch_own(int timeout_ms) {
    UpdateResult result;
    const std::string directory = own_directory();
    if (directory.empty()) {
        result.message = "no home folder to keep yt-dlp in";
        return result;
    }
    if (!platform::command_exists("curl") || !platform::command_exists("python3")) {
        result.message = "updating yt-dlp needs curl and python3";
        return result;
    }

    std::error_code error;
    std::filesystem::create_directories(directory, error);
    const std::string zip = directory + "/yt-dlp.zip.part";
    const auto download = platform::run_command(
        {"curl", "-fsSL", "--max-time", "150", "-o", zip, kReleaseUrl}, timeout_ms);
    if (!download.started || download.timed_out || download.exit_code != 0) {
        std::filesystem::remove(zip, error);
        result.message = download.timed_out ? "yt-dlp download timed out"
                                             : "could not download yt-dlp";
        return result;
    }

    // Unpacked, Python keeps its bytecode next to the sources: on the
    // Cardputer Zero `--version` takes about 2 s, against about 7 s from the
    // zip, and every search and play starts yt-dlp again.
    const std::string fresh = directory + "/lib.new";
    std::filesystem::remove_all(fresh, error);
    const auto unpack = platform::run_command(
        {"python3", "-c", "import sys,zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])", zip,
         fresh},
        60000);
    std::filesystem::remove(zip, error);
    if (!unpack.started || unpack.exit_code != 0 ||
        !std::filesystem::exists(fresh + "/__main__.py", error)) {
        std::filesystem::remove_all(fresh, error);
        result.message = "the yt-dlp download was not a release";
        return result;
    }

    const std::string lib = directory + "/lib";
    std::filesystem::remove_all(lib, error);
    std::filesystem::rename(fresh, lib, error);
    if (error) {
        result.message = "could not install yt-dlp: " + error.message();
        return result;
    }

    const std::string wrapper = own_binary();
    {
        std::ofstream out(wrapper, std::ios::trunc);
        out << "#!/bin/sh\nexec python3 \"$(dirname \"$0\")/lib\" \"$@\"\n";
        if (!out) {
            result.message = "could not write " + wrapper;
            return result;
        }
    }
    std::filesystem::permissions(wrapper,
                                 std::filesystem::perms::owner_all |
                                     std::filesystem::perms::group_read |
                                     std::filesystem::perms::group_exec |
                                     std::filesystem::perms::others_read |
                                     std::filesystem::perms::others_exec,
                                 error);

    const auto check = platform::run_command({wrapper, "--version"}, 30000);
    if (!check.started || check.exit_code != 0) {
        result.message = "the new yt-dlp does not start";
        return result;
    }
    result.ok = true;
    result.message = "yt-dlp " + platform::trim_copy(check.output) + " installed for CardTube";
    return result;
}

} // namespace

std::string binary() {
    return have_own_binary() ? own_binary() : std::string("yt-dlp");
}

std::string DependencyStatus::summary() const {
    std::string missing;
    const auto append = [&missing](const char* name) {
        if (!missing.empty()) {
            missing += ", ";
        }
        missing += name;
    };
    if (!ytdlp) {
        append("yt-dlp");
    }
    if (!mpv) {
        append("mpv");
    }
    if (!curl) {
        append("curl");
    }
    return missing.empty() ? "yt-dlp, mpv and curl are available" : "Missing: " + missing;
}

SearchResult search(const std::string& query, int limit, int timeout_ms) {
    SearchResult result;
    const std::string trimmed = platform::trim_copy(query);
    if (trimmed.empty()) {
        result.error = "the search box is empty";
        return result;
    }
    const std::string ytdlp = binary();
    if (!platform::command_exists(ytdlp)) {
        result.error = "yt-dlp is not installed";
        return result;
    }

    if (limit <= 0) {
        limit = 12;
    }

    const std::string print_template =
        "%(id)s" + std::string(kSearchSeparator) + "%(title)s" + kSearchSeparator +
        "%(channel,uploader,uploader_id)s" + kSearchSeparator + "%(duration)s";

    const auto command = platform::run_command({ytdlp,
                                               "--flat-playlist",
                                               "--no-warnings",
                                               "--ignore-errors",
                                               "--no-progress",
                                               "--skip-download",
                                               "--print",
                                               print_template,
                                               "ytsearch" + std::to_string(limit) + ":" + trimmed},
                                              timeout_ms);

    if (command.timed_out) {
        result.error = "yt-dlp timed out";
        return result;
    }
    if (!command.started) {
        result.error = command.error.empty() ? "unable to start yt-dlp" : command.error;
        return result;
    }

    std::size_t line_start = 0;
    const std::string& output = command.output;
    while (line_start < output.size()) {
        auto line_end = output.find('\n', line_start);
        if (line_end == std::string::npos) {
            line_end = output.size();
        }
        std::string line = output.substr(line_start, line_end - line_start);
        line_start = line_end + 1;

        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }

        const auto fields = platform::split_string(line, kSearchSeparator[0]);
        if (fields.size() < 4) {
            continue;
        }

        model::TrackInfo track;
        track.id = sanitize(fields[0]);
        if (!usable_id(track.id)) {
            continue;
        }
        track.title = sanitize(fields[1]);
        if (track.title.empty() || track.title == "NA") {
            track.title = "Untitled video";
        }
        track.channel = sanitize(fields[2]);
        if (track.channel.empty() || track.channel == "NA") {
            track.channel = "YouTube";
        }
        track.duration_s = parse_duration(fields[3]);

        const auto duplicate = std::find_if(result.tracks.begin(),
                                            result.tracks.end(),
                                            [&track](const model::TrackInfo& existing) {
                                                return existing.id == track.id;
                                            });
        if (duplicate == result.tracks.end()) {
            result.tracks.push_back(std::move(track));
        }
    }

    if (result.tracks.empty()) {
        const std::string details = platform::trim_copy(command.error);
        result.error = details.empty() ? "no results found" : details;
        return result;
    }

    result.ok = true;
    return result;
}

bool fetch_thumbnail(const std::string& video_id, const std::string& output_path) {
    if (video_id.empty() || output_path.empty() || !platform::command_exists("curl")) {
        return false;
    }

    const std::filesystem::path path(output_path);
    std::error_code filesystem_error;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), filesystem_error);
    }
    std::filesystem::remove(path, filesystem_error);

    const std::string base = "https://i.ytimg.com/vi/" + video_id + "/";
    for (const char* name : {"mqdefault.jpg", "default.jpg"}) {
        const auto command = platform::run_command(
            {"curl", "-fsSL", "--max-time", "12", "-o", output_path, base + name}, 15000);
        if (!command.started || command.exit_code != 0) {
            continue;
        }

        std::error_code size_error;
        const auto size = std::filesystem::file_size(path, size_error);
        if (!size_error && size > 512) {
            return true;
        }
    }

    std::filesystem::remove(path, filesystem_error);
    return false;
}

std::string thumbnail_path(const std::string& video_id) {
    if (video_id.empty()) {
        return {};
    }
    return platform::runtime_directory() + "/thumbs/" + video_id + ".jpg";
}

std::string thumbnail_source(const std::string& video_id) {
    const std::string path = thumbnail_path(video_id);
    if (path.empty()) {
        return {};
    }

    std::string normalized = path;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    return "A:" + normalized;
}

bool thumbnail_cached(const std::string& video_id) {
    const std::string path = thumbnail_path(video_id);
    if (path.empty()) {
        return false;
    }
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    return !error && size > 512;
}

std::string version() {
    const auto command = platform::run_command({binary(), "--version"}, 30000);
    if (!command.started || command.exit_code != 0) {
        return {};
    }
    return platform::trim_copy(command.output);
}

UpdateResult update(int timeout_ms) {
    UpdateResult result;
    const bool had_own = have_own_binary();
    if (!had_own && platform::command_exists("yt-dlp")) {
        const auto command = platform::run_command({"yt-dlp", "-U"}, timeout_ms);
        const std::string output = platform::trim_copy(command.output + "\n" + command.error);
        if (command.timed_out) {
            result.message = "yt-dlp update timed out";
            return result;
        }
        if (command.started && command.exit_code == 0) {
            result.ok = true;
            result.message = output.empty() ? "yt-dlp is already up to date" : output;
        }
    }
    if (!result.ok) {
        result = fetch_own(timeout_ms);
        if (result.ok && !had_own) {
            // The audio player's mpv started with the old yt-dlp.
            result.message += ". Restart CardTube to play with it";
        }
    }

    // Keep messages compact: the toast only has a couple of lines.
    constexpr std::size_t kMaxMessage = 220;
    if (result.message.size() > kMaxMessage) {
        result.message.resize(kMaxMessage);
        result.message += "...";
    }
    return result;
}

DependencyStatus dependencies() {
    DependencyStatus status;
    status.ytdlp = platform::command_exists(binary());
    status.mpv = platform::command_exists("mpv");
    status.curl = platform::command_exists("curl");
    return status;
}

std::string format_selector(bool video, const std::string& quality) {
    if (!video) {
        return "bestaudio/best";
    }

    int height = 480;
    if (quality == "360p") {
        height = 360;
    }
    else if (quality == "480p") {
        height = 480;
    }

    const std::string limit = std::to_string(height);
    return "bestvideo[height<=" + limit + "]+bestaudio/best[height<=" + limit + "]/best";
}

} // namespace platform::ytdlp
