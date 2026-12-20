#!/usr/bin/env python3
"""Run StreamLog against host fixtures.

Compiles the real app/src/utils/StreamLog.cpp with stubbed app headers and
checks the per-stream log file: header, tee of logger lines, stderr capture,
footer statistics, rotation and teardown.
"""

import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

STUBS = {
    "borealis.hpp": r"""
#pragma once
#include <chrono>
#include <functional>
#include <list>
#include <string>
#include <vector>
#include <fmt/format.h>

namespace brls {
enum class LogLevel { LOG_ERROR = 0, LOG_WARNING, LOG_INFO, LOG_DEBUG, LOG_VERBOSE };

template <typename... Ts>
class Event {
  public:
    using Callback = std::function<void(Ts...)>;
    void subscribe(Callback cb) { callbacks.push_back(std::move(cb)); }
    bool fire(Ts... args) {
        for (auto& cb : callbacks)
            cb(args...);
        return !callbacks.empty();
    }
  private:
    std::list<Callback> callbacks;
};

class Logger {
  public:
    using TimePoint = std::chrono::system_clock::time_point;
    static Event<TimePoint, LogLevel, std::string>* getLogEvent() {
        static Event<TimePoint, LogLevel, std::string> event;
        return &event;
    }
    template <typename... Args>
    static void log(LogLevel level, fmt::format_string<Args...> format, Args&&... args) {
        std::string line = fmt::format(format, std::forward<Args>(args)...);
        lines.push_back(line);
        getLogEvent()->fire(std::chrono::system_clock::now(), level, line);
    }
    template <typename... Args> static void info(fmt::format_string<Args...> format, Args&&... args) {
        log(LogLevel::LOG_INFO, format, std::forward<Args>(args)...);
    }
    template <typename... Args> static void warning(fmt::format_string<Args...> format, Args&&... args) {
        log(LogLevel::LOG_WARNING, format, std::forward<Args>(args)...);
    }
    static std::vector<std::string> lines;
};
inline std::vector<std::string> Logger::lines;
}
""",
    "Settings.hpp": r"""
#pragma once
#include <string>

enum VideoCodec : int { H264, H265, AV1 };

struct Host {
    std::string address;
    std::string remoteAddress;
    std::string hostname;
    std::string mac;
};

class Settings {
  public:
    static Settings& instance() {
        static Settings settings;
        return settings;
    }
    [[nodiscard]] std::string working_dir() const { return dir; }
    [[nodiscard]] int resolution() const { return 1080; }
    [[nodiscard]] int fps() const { return 60; }
    [[nodiscard]] VideoCodec video_codec() const { return H265; }
    [[nodiscard]] int bitrate() const { return 10000; }
    [[nodiscard]] bool request_hdr() const { return false; }
    [[nodiscard]] int decoder_threads() const { return 4; }
    [[nodiscard]] int frames_queue_size() const { return 3; }
    [[nodiscard]] bool use_hw_decoding() const { return true; }
    [[nodiscard]] bool play_audio() const { return false; }

    std::string dir;
};
""",
    "GameStreamClient.hpp": r"""
#pragma once
#include <string>

struct AppInfo {
    std::string name;
    int app_id;
};
""",
    "MoonlightSession.hpp": r"""
#pragma once
#include <cstdint>

#define VIDEO_FORMAT_H264 0x0001
#define VIDEO_FORMAT_H265 0x0100
#define VIDEO_FORMAT_AV1_MAIN8 0x1000
#define VIDEO_FORMAT_MASK_H264 0x000F
#define VIDEO_FORMAT_MASK_H265 0x0F00
#define VIDEO_FORMAT_MASK_AV1 0xF000

struct VideoDecodeStats {
    uint32_t network_dropped_frames = 2;
    uint32_t total_frames = 4000;
    uint32_t total_received_frames = 3998;
    uint32_t total_decoded_frames = 3997;
    float current_host_fps = 59.9f;
    float current_received_fps = 59.8f;
    float current_decoded_fps = 59.7f;
    float current_receive_time = 1.25f;
    float current_decoding_time = 2.5f;
    float current_decoder_delay = 3.75f;
    float session_receive_time = 1.5f;
    float session_decoding_time = 2.75f;
    float session_decoder_delay = 4.0f;
};

struct VideoRenderStats {
    uint32_t gpu_timed_frames = 0;
    float rendered_fps = 59.6f;
    float rendering_time = 1.1f;
    float gpu_rendering_time = 0.5f;
};

struct SessionStats {
    VideoDecodeStats video_decode_stats;
    VideoRenderStats video_render_stats;
};

struct STREAM_CONFIGURATION {
    int width = 1920;
    int height = 1080;
    int fps = 60;
    int bitrate = 10000;
    int supportedVideoFormats = VIDEO_FORMAT_H265;
};

class MoonlightSession {
  public:
    static MoonlightSession* activeSession() { return active; }

    [[nodiscard]] bool is_active() const { return active_flag; }
    [[nodiscard]] bool is_terminated() const { return terminated; }
    [[nodiscard]] int termination_error() const { return error; }
    [[nodiscard]] const STREAM_CONFIGURATION& requested_config() const { return config; }
    [[nodiscard]] int stream_format() const { return format; }
    [[nodiscard]] int stream_height() const { return height; }
    [[nodiscard]] int stream_fps() const { return fps; }
    [[nodiscard]] SessionStats* session_stats() const { return const_cast<SessionStats*>(&stats); }

    static MoonlightSession* active;
    bool active_flag = true;
    bool terminated = true;
    int error = 0;
    STREAM_CONFIGURATION config;
    int format = VIDEO_FORMAT_H265;
    int height = 1080;
    int fps = 60;
    SessionStats stats;
};
inline MoonlightSession* MoonlightSession::active = nullptr;
""",
    "AVFrameHolder.hpp": r"""
#pragma once
#include <cstddef>
#include <cstdint>

struct FrameCounter {
    uint64_t second = 0;
    size_t presented = 0;
    size_t skipped = 0;
    double latencyMs = -1.0;
};

class AVFrameHolder {
  public:
    static AVFrameHolder& instance() {
        static AVFrameHolder holder;
        return holder;
    }
    [[nodiscard]] FrameCounter getFrameCounter() const { return counter; }
    [[nodiscard]] size_t getFrameQueueSize() const { return 2; }
    [[nodiscard]] size_t getFrameQueueTargetDepth() const { return 3; }
    [[nodiscard]] size_t getFrameQueueCapacity() const { return 4; }
    [[nodiscard]] size_t getFrameQueueEmptyStat() const { return 1; }
    [[nodiscard]] size_t getFrameQueueRebufferHoldStat() const { return 2; }
    [[nodiscard]] size_t getFrameQueueOverflowDropStat() const { return 3; }
    [[nodiscard]] size_t getFrameQueuePacingSkipStat() const { return 4; }
    [[nodiscard]] size_t getFrameQueueScheduledHoldStat() const { return 5; }
    [[nodiscard]] size_t getFrameQueueLocalClockPacedFrameStat() const { return 6; }
    [[nodiscard]] size_t getFrameQueuePlayoutResyncStat() const { return 7; }
    [[nodiscard]] double getFrameQueueEstimatedSourceFps() const { return 59.94; }
    FrameCounter counter { 0, 1234, 5, 12.5 };
};
""",
}

SCENARIOS = r"""
#include <borealis.hpp>
#include "StreamLog.hpp"
#include "Settings.hpp"
#include "GameStreamClient.hpp"
#include "MoonlightSession.hpp"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

static std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    std::string text;
    for (char c : buffer.str())
        if (c != '\r') // hosts may open files in text mode
            text += c;
    return text;
}

static bool contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

int main(int argc, char** argv) {
    assert(argc == 2);
    Settings::instance().dir = argv[1];

    StreamLog::install();
    StreamLog::install(); // idempotent
    StreamLog::end("nothing to save"); // no-op before begin
    assert(!StreamLog::active());

    Host host;
    host.hostname = "Test PC";
    host.address = "192.168.1.10";
    host.mac = "AA:BB:CC:DD:EE:FF";
    AppInfo app { "Steam", 123456 };

    // begin(): timestamped file under <working dir>/logs with header
    assert(StreamLog::begin(host, app));
    assert(StreamLog::active());
    const std::string path = StreamLog::current_path();
    assert(fs::path(path).parent_path().filename() == "logs");
    assert(fs::path(path).filename().string().rfind("stream-", 0) == 0);
    std::string log = read_file(path);
    assert(contains(log, "Moonlight-Switch stream log"));
    assert(contains(log, "Version: 1.6.0 (Switch)"));
    assert(contains(log, "Host: Test PC address=192.168.1.10 mac=AA:BB:CC:DD:EE:FF"));
    assert(contains(log, "App: Steam (id 123456)"));
    assert(contains(log, "Requested: 1920x1080@60 HEVC 10000 kbps"));
    assert(contains(log, "StreamLog: recording to " + path));

    // Every brls::Logger line is teed into the stream log.
    brls::Logger::info("hello {}", 42);
    brls::Logger::warning("careful");
    log = read_file(path);
    assert(contains(log, "[INFO] hello 42\n"));
    assert(contains(log, "[WARN] careful\n"));
    assert(brls::Logger::lines.back() == "careful"); // regular log still gets it

    // stderr (curl, FFmpeg, OpenSSL) is captured while the log is open.
    std::fprintf(stderr, "curl verbose line\n");
    std::fflush(stderr);
    assert(contains(read_file(path), "curl verbose line\n"));

    // end(): footer with reason, session state and statistics, then close.
    MoonlightSession session;
    MoonlightSession::active = &session;
    StreamLog::end("user disconnect");
    assert(!StreamLog::active());
    log = read_file(path);
    assert(contains(log, "Reason: user disconnect\n"));
    assert(contains(log, "Session: active=true terminated=true terminationError=0\n"));
    assert(contains(log, "Requested: 1920x1080@60 HEVC 10000 kbps\n"));
    assert(contains(log, "Stream: 1080p60 HEVC\n"));
    assert(contains(log, "Video decode: host 59.9 fps, received 59.8 fps, decoded 59.7 fps, network dropped 2\n"));
    assert(contains(log, "  frames: received 3998, decoded 3997, total 4000\n"));
    assert(contains(log, "  latency: receive 1.25 ms, decode 2.50 ms, decoder delay 3.75 ms\n"));
    assert(contains(log, "  session average: receive 1.50 ms, decode 2.75 ms, decoder delay 4.00 ms\n"));
    assert(contains(log, "Video render: 59.6 fps, render 1.10 ms, gpu 0.50 ms (gpu timed frames 0)\n"));
    assert(contains(log, "Frames: shown 1234, skipped 5, arrival to draw 12.5 ms\n"));
    assert(contains(log, "Queue: size 2, target 3, capacity 4, empty 1, rebuffer holds 2, overflow drops 3, "
                         "pacing skips 4, scheduled holds 5, local clock paced 6, playout resyncs 7, source 59.94 fps\n"));
    assert(contains(log, "Log saved: " + path + "\n"));
    // The "saved" marker is logged after closing, so it only reaches the regular log.
    assert(!contains(log, "StreamLog: saved stream log to"));
    assert(brls::Logger::lines.back() == "StreamLog: saved stream log to " + path);
    StreamLog::end("second end is a no-op");
    assert(read_file(path) == log);

    // stderr is restored once the log is closed.
    std::fprintf(stderr, "after close\n");
    std::fflush(stderr);
    assert(read_file(path) == log);

    // A second stream never reuses the running file.
    assert(StreamLog::begin(host, app));
    const std::string second = StreamLog::current_path();
    assert(second != path);
    StreamLog::end("second stream");

    // Rotation keeps the newest logs and removes the oldest ones.
    const fs::path dir = fs::path(path).parent_path();
    for (int i = 0; i < 12; ++i) {
        std::ofstream(dir / ("stream-20200101-0000" + std::to_string(10 + i) + ".log")) << "old";
    }
    assert(StreamLog::begin(host, app));
    StreamLog::end("rotation");
    int count = 0;
    for (const auto& entry : fs::directory_iterator(dir))
        count += entry.path().filename().string().rfind("stream-", 0) == 0;
    assert(count == 10);
    assert(!fs::exists(dir / "stream-20200101-000010.log"));
    assert(!fs::exists(dir / "stream-20200101-000014.log"));
    assert(fs::exists(dir / "stream-20200101-000015.log"));
}
"""


def main():
    cxx = shutil.which("c++") or shutil.which("g++")
    if not cxx:
        raise SystemExit("A host C++ compiler is required for stream log tests")
    fmt = ROOT / "extern/borealis/library/lib/extern/fmt/include"
    with tempfile.TemporaryDirectory(prefix="moonlight-streamlog-") as directory:
        tmp = Path(directory)
        stubs = tmp / "stubs"
        stubs.mkdir()
        for name, content in STUBS.items():
            (stubs / name).write_text(content)
        # Build the real StreamLog.cpp next to the stubs so its quoted
        # includes resolve to them instead of the app headers.
        for name in ("StreamLog.cpp", "StreamLog.hpp"):
            shutil.copy(ROOT / "app/src/utils" / name, stubs / name)
        test = tmp / "test.cpp"
        test.write_text(SCENARIOS)
        binary = tmp / "test"
        subprocess.run(
            [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror",
             "-D__SWITCH__", '-DAPP_VERSION="1.6.0"', "-DFMT_HEADER_ONLY",
             "-I", str(stubs), "-I", str(fmt),
             str(test), str(stubs / "StreamLog.cpp"), "-o", str(binary)],
            check=True,
        )
        work = tmp / "work"
        subprocess.run([str(binary), str(work)], check=True)
    print("StreamLog header, tee, stderr capture, footer, rotation and teardown passed")


if __name__ == "__main__":
    main()
