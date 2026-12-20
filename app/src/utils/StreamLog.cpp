//
//  StreamLog.cpp
//  Moonlight
//

#include "StreamLog.hpp"

#include "AVFrameHolder.hpp"
#include "GameStreamClient.hpp"
#include "MoonlightSession.hpp"
#include "Settings.hpp"

#include <borealis.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#ifdef __SWITCH__
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;

// Stream logs kept in the logs directory; the oldest are removed when a new
// stream starts.
constexpr size_t kKeepLogs = 10;
constexpr const char* kLogDir = "logs";
constexpr const char* kLogPrefix = "stream-";

std::mutex g_mutex;
std::atomic<bool> g_installed { false };
std::atomic<bool> g_active { false };
FILE* g_file = nullptr;
std::string g_path;
std::chrono::steady_clock::time_point g_started;

#ifdef __SWITCH__
int g_saved_stderr = -1;
#endif

std::string format_wall_time(std::chrono::system_clock::time_point time, const char* format) {
    const std::time_t tt = std::chrono::system_clock::to_time_t(time);
    const std::tm tm = *std::localtime(&tt);
    char buffer[64] = { };
    std::strftime(buffer, sizeof(buffer), format, &tm);
    return buffer;
}

const char* level_name(brls::LogLevel level) {
    switch (level) {
        case brls::LogLevel::LOG_ERROR:
            return "ERROR";
        case brls::LogLevel::LOG_WARNING:
            return "WARN";
        case brls::LogLevel::LOG_INFO:
            return "INFO";
        case brls::LogLevel::LOG_DEBUG:
            return "DEBUG";
        case brls::LogLevel::LOG_VERBOSE:
            return "VERBOSE";
    }
    return "LOG";
}

// Called by brls::Logger after every log line, with the logger mutex held,
// from whichever thread logged. Never call brls::Logger from here.
void log_sink(brls::Logger::TimePoint now, brls::LogLevel level, const std::string& message) {
    if (!g_active.load(std::memory_order_relaxed))
        return;

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    const std::tm tm = *std::localtime(&tt);

    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_file)
        return;
    std::fprintf(g_file, "%02d:%02d:%02d.%03d [%s] %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, int(ms), level_name(level),
        message.c_str());
    std::fflush(g_file);
}

const char* platform_name() {
#if defined(__SWITCH2__)
    return "Switch 2";
#elif defined(__SWITCH__)
    return "Switch";
#elif defined(__PSV__)
    return "PS Vita";
#elif defined(__ANDROID__)
    return "Android";
#elif defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "Apple";
#else
    return "Linux";
#endif
}

const char* codec_name(VideoCodec codec) {
    switch (codec) {
        case H265:
            return "HEVC";
        case AV1:
            return "AV1";
        case H264:
        default:
            return "H.264";
    }
}

const char* stream_format_name(int video_format) {
    if (video_format & VIDEO_FORMAT_MASK_AV1)
        return "AV1";
    if (video_format & VIDEO_FORMAT_MASK_H265)
        return "HEVC";
    return "H.264";
}

std::string describe_requested() {
    const auto& settings = Settings::instance();
    const int height = settings.resolution();
    const std::string size = height > 0 ? fmt::format("{}x{}", height * 16 / 9, height) : std::string("native");
    return fmt::format("{}@{} {} {} kbps, HDR {}, decoder threads {}, frame queue {}, hardware decoding {}, audio {}",
        size, settings.fps(), codec_name(settings.video_codec()), settings.bitrate(), settings.request_hdr() ? "on" : "off",
        settings.decoder_threads(), settings.frames_queue_size(), settings.use_hw_decoding() ? "on" : "off",
        settings.play_audio() ? "on" : "off");
}

std::string build_header(const Host& host, const AppInfo& app) {
    std::string text;
    text += "================ Moonlight-Switch stream log ================\n";
    text += fmt::format("Started: {}\n", format_wall_time(std::chrono::system_clock::now(), "%Y-%m-%d %H:%M:%S"));
    text += fmt::format("Version: {} ({})\n", APP_VERSION, platform_name());

    std::string host_line = host.hostname.empty() ? std::string("(unnamed)") : host.hostname;
    if (!host.address.empty())
        host_line += fmt::format(" address={}", host.address);
    if (!host.remoteAddress.empty() && host.remoteAddress != host.address)
        host_line += fmt::format(" remote={}", host.remoteAddress);
    if (!host.mac.empty())
        host_line += fmt::format(" mac={}", host.mac);
    text += fmt::format("Host: {}\n", host_line);
    text += fmt::format("App: {} (id {})\n", app.name, app.app_id);
    text += fmt::format("Requested: {}\n", describe_requested());
    text += "============================================================\n";
    return text;
}

std::string build_footer(const std::string& reason) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - g_started).count();
    std::string text = fmt::format("\n================ Stream ended ================\n"
                                   "Ended: {} (duration {:02}:{:02}:{:02})\n"
                                   "Reason: {}\n",
        format_wall_time(std::chrono::system_clock::now(), "%Y-%m-%d %H:%M:%S"), elapsed / 3600, elapsed / 60 % 60,
        elapsed % 60, reason);

    if (MoonlightSession* session = MoonlightSession::activeSession()) {
        const auto& config = session->requested_config();
        const auto* stats = session->session_stats();
        const auto& decode = stats->video_decode_stats;
        const auto& render = stats->video_render_stats;
        const auto frames = AVFrameHolder::instance().getFrameCounter();
        const auto& holder = AVFrameHolder::instance();

        text += fmt::format("Session: active={} terminated={} terminationError={}\n", session->is_active(),
            session->is_terminated(), session->termination_error());
        text += fmt::format("Requested: {}x{}@{} {} {} kbps\n", config.width, config.height, config.fps,
            stream_format_name(config.supportedVideoFormats), config.bitrate);
        if (session->stream_height() > 0)
            text += fmt::format("Stream: {}p{} {}\n", session->stream_height(), session->stream_fps(),
                stream_format_name(session->stream_format()));
        else
            text += "Stream: not negotiated\n";
        text += fmt::format("Video decode: host {:.1f} fps, received {:.1f} fps, decoded {:.1f} fps, network dropped {}\n",
            decode.current_host_fps, decode.current_received_fps, decode.current_decoded_fps,
            decode.network_dropped_frames);
        text += fmt::format("  frames: received {}, decoded {}, total {}\n", decode.total_received_frames,
            decode.total_decoded_frames, decode.total_frames);
        text += fmt::format("  latency: receive {:.2f} ms, decode {:.2f} ms, decoder delay {:.2f} ms\n",
            decode.current_receive_time, decode.current_decoding_time, decode.current_decoder_delay);
        text += fmt::format("  session average: receive {:.2f} ms, decode {:.2f} ms, decoder delay {:.2f} ms\n",
            decode.session_receive_time, decode.session_decoding_time, decode.session_decoder_delay);
        text += fmt::format("Video render: {:.1f} fps, render {:.2f} ms, gpu {:.2f} ms (gpu timed frames {})\n",
            render.rendered_fps, render.rendering_time, render.gpu_rendering_time, render.gpu_timed_frames);
        text += fmt::format("Frames: shown {}, skipped {}, arrival to draw {:.1f} ms\n", frames.presented, frames.skipped,
            frames.latencyMs);
        text += fmt::format("Queue: size {}, target {}, capacity {}, empty {}, rebuffer holds {}, overflow drops {}, "
                            "pacing skips {}, scheduled holds {}, local clock paced {}, playout resyncs {}, source {:.2f} fps\n",
            holder.getFrameQueueSize(), holder.getFrameQueueTargetDepth(), holder.getFrameQueueCapacity(),
            holder.getFrameQueueEmptyStat(), holder.getFrameQueueRebufferHoldStat(), holder.getFrameQueueOverflowDropStat(),
            holder.getFrameQueuePacingSkipStat(), holder.getFrameQueueScheduledHoldStat(),
            holder.getFrameQueueLocalClockPacedFrameStat(), holder.getFrameQueuePlayoutResyncStat(),
            holder.getFrameQueueEstimatedSourceFps());
    } else {
        text += "Session: none\n";
    }

    text += fmt::format("Log saved: {}\n==============================================\n", g_path);
    return text;
}

void prune_logs(const fs::path& dir) {
    std::error_code error;
    std::vector<fs::path> logs;
    fs::directory_iterator it(dir, error);
    const fs::directory_iterator end;
    for (; !error && it != end; it.increment(error)) {
        std::error_code entry_error;
        if (!it->is_regular_file(entry_error))
            continue;
        const std::string name = it->path().filename().string();
        if (name.rfind(kLogPrefix, 0) == 0 && it->path().extension() == ".log")
            logs.push_back(it->path());
    }
    if (logs.size() < kKeepLogs)
        return;

    std::sort(logs.begin(), logs.end());
    // Leave room for the log that is about to be created.
    const size_t remove_count = logs.size() - (kKeepLogs - 1);
    for (size_t i = 0; i < remove_count; ++i) {
        std::error_code remove_error;
        fs::remove(logs[i], remove_error);
    }
}

} // namespace

void StreamLog::install() {
    if (g_installed.exchange(true))
        return;
    brls::Logger::getLogEvent()->subscribe(
        [](brls::Logger::TimePoint now, brls::LogLevel level, const std::string& message) {
            log_sink(now, level, message);
        });
}

bool StreamLog::begin(const Host& host, const AppInfo& app) {
    if (!g_installed.load(std::memory_order_relaxed))
        return false;

    bool opened = false;
    std::string path;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_file)
            return true;

        std::error_code error;
        const fs::path dir = fs::path(Settings::instance().working_dir()) / kLogDir;
        fs::create_directories(dir, error);

        if (fs::is_directory(dir, error)) {
            prune_logs(dir);
            const std::string stamp = format_wall_time(std::chrono::system_clock::now(), "%Y%m%d-%H%M%S");
            fs::path file = dir / fmt::format("{}{}.log", kLogPrefix, stamp);
            for (int suffix = 2; suffix < 1000 && fs::exists(file, error); ++suffix)
                file = dir / fmt::format("{}{}-{}.log", kLogPrefix, stamp, suffix);

            path = file.string();
            if (FILE* stream = std::fopen(path.c_str(), "w")) {
                std::setvbuf(stream, nullptr, _IONBF, 0);
                g_file = stream;
                g_path = path;
                g_started = std::chrono::steady_clock::now();

                const std::string header = build_header(host, app);
                std::fwrite(header.data(), 1, header.size(), g_file);
                std::fflush(g_file);

                g_active.store(true, std::memory_order_relaxed);
#ifdef __SWITCH__
                // stderr carries curl verbose output, FFmpeg warnings and
                // OpenSSL errors; keep it in the stream log while recording.
                g_saved_stderr = dup(STDERR_FILENO);
                if (g_saved_stderr >= 0)
                    dup2(fileno(g_file), STDERR_FILENO);
#endif
                opened = true;
            }
        } else {
            path = dir.string();
        }
    }

    if (!opened) {
        brls::Logger::warning("StreamLog: unable to create stream log at {}", path);
        return false;
    }

    // Logged after activation so the line lands in both the stream log and
    // the regular log.
    brls::Logger::info("StreamLog: recording to {}", path);
    return true;
}

void StreamLog::end(const std::string& reason) {
    if (!g_installed.load(std::memory_order_relaxed))
        return;

    std::string path;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_file)
            return;

        const std::string footer = build_footer(reason);
        std::fwrite(footer.data(), 1, footer.size(), g_file);
        std::fflush(g_file);
#ifdef __SWITCH__
        if (g_saved_stderr >= 0) {
            dup2(g_saved_stderr, STDERR_FILENO);
            close(g_saved_stderr);
            g_saved_stderr = -1;
        }
#endif
        std::fclose(g_file);
        g_file = nullptr;
        g_active.store(false, std::memory_order_relaxed);
        path = g_path;
        g_path.clear();
    }

    // Outside the lock: the sink takes it when the line is written to the
    // regular log (the stream log is already closed).
    brls::Logger::info("StreamLog: saved stream log to {}", path);
}

bool StreamLog::active() {
    return g_active.load(std::memory_order_relaxed);
}

std::string StreamLog::current_path() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_path;
}
