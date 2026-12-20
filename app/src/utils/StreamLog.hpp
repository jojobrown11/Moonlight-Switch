//
//  StreamLog.hpp
//  Moonlight
//
//  Per-stream log files for debugging on Switch.
//

#pragma once

#include <string>

struct Host;
struct AppInfo;

// Saves the log of every streaming session to its own file under
// <working dir>/logs (sdmc:/switch/Moonlight-Switch/logs on Switch) so it
// survives disconnects, crashes and app restarts and can be copied off the
// SD card for debugging.
//
// install() tees every brls::Logger line into the current stream log;
// begin() also redirects stderr (curl, FFmpeg and OpenSSL output) into it.
// Without install() begin() and end() do nothing, so platforms that never
// call it keep their previous behaviour.
class StreamLog {
  public:
    // Subscribes to the log stream once. Call at startup, before the first
    // stream starts.
    static void install();

    // Opens a new timestamped log file and starts recording into it.
    // Returns false when logging is not installed or the file cannot be
    // created.
    static bool begin(const Host& host, const AppInfo& app);

    // Appends a footer with the end reason and the statistics of the active
    // MoonlightSession, flushes and closes the file. Does nothing when no
    // stream log is open, so it is safe to call from every teardown path.
    static void end(const std::string& reason);

    [[nodiscard]] static bool active();
    [[nodiscard]] static std::string current_path();
};
