#pragma once

#include "../common/resources.hpp"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <memory>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>
#include <sstream>
#include <string>
#include <syslog.h>

enum class LogLevel : std::uint8_t { DEBUG, INFO, WARN, ERROR };

class ILogger {
public:
    virtual ~ILogger() = default;
    ILogger() = default;
    ILogger(const ILogger&) = delete;
    ILogger& operator=(const ILogger&) = delete;
    ILogger(ILogger&&) = delete;
    ILogger& operator=(ILogger&&) = delete;
    virtual void log(LogLevel level, const std::string& msg) = 0;
};

class SyslogLogger : public ILogger {
    std::string ident_;
public:
    explicit SyslogLogger(std::string ident) : ident_(std::move(ident)) {
        openlog(ident_.c_str(), LOG_PID | LOG_NDELAY, LOG_DAEMON);
    }
    ~SyslogLogger() override {
        closelog();
    }
    SyslogLogger(const SyslogLogger&) = delete;
    SyslogLogger& operator=(const SyslogLogger&) = delete;
    SyslogLogger(SyslogLogger&&) = delete;
    SyslogLogger& operator=(SyslogLogger&&) = delete;
    void log(LogLevel level, const std::string& msg) override {
        int priority = LOG_INFO;
        switch (level) {
            case LogLevel::DEBUG: priority = LOG_DEBUG; break;
            case LogLevel::INFO:  priority = LOG_INFO; break;
            case LogLevel::WARN:  priority = LOG_WARNING; break;
            case LogLevel::ERROR: priority = LOG_ERR; break;
            default: priority = LOG_INFO; break;
        }
        syslog(priority, "%s", msg.c_str());
    }
};

class Logger {
public:
    static void setLevel(LogLevel level) {
        current_level_.store(level, std::memory_order_relaxed);
    }

    static LogLevel getLevel() {
        return current_level_.load(std::memory_order_relaxed);
    }

    static void setLogFile(const std::string& path) {
        std::scoped_lock lock(mutex_);
        log_file_.reset();
        const int fd = open(path.c_str(),
                            O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (fd < 0) {
            std::cerr << "[Logger] Failed to open log file: " << path << '\n';
            return;
        }
        // cppcheck-suppress constVariablePointer
        FILE *const file = fdopen(fd, "a");
        if (file == nullptr) {
            close(fd);
            std::cerr << "[Logger] Failed to open log file: " << path << '\n';
            return;
        }
        log_file_.reset(file);
    }

    static void enableSyslog(const std::string& ident) {
        std::scoped_lock lock(mutex_);
        syslog_logger_ = std::make_unique<SyslogLogger>(ident);
    }

    static void log(LogLevel level, const std::string& msg) {
        std::scoped_lock lock(mutex_);
        if (level < current_level_.load(std::memory_order_relaxed)) {
            return;
        }

        std::string safe_msg;
        safe_msg.reserve(msg.size());
        for (char c : msg) {
            const auto uc = static_cast<unsigned char>(c);
            safe_msg += (std::iscntrl(uc) != 0 && c != '\n') ? '?' : c;
        }

        if (syslog_logger_) {
            syslog_logger_->log(level, safe_msg);
        }

        auto now = std::chrono::system_clock::now();
        auto in_time_t = std::chrono::system_clock::to_time_t(now);
        std::tm timeinfo{};
        localtime_r(&in_time_t, &timeinfo);
        std::stringstream ss;
        ss << std::put_time(&timeinfo, "%Y-%m-%d %H:%M:%S");

        std::string levelStr;
        switch (level) {
            case LogLevel::DEBUG: levelStr = "[DEBUG]"; break;
            case LogLevel::INFO:  levelStr = "[INFO ]"; break;
            case LogLevel::WARN:  levelStr = "[WARN ]"; break;
            case LogLevel::ERROR: levelStr = "[ERROR]"; break;
        }

        std::string fullMsg = ss.str() + " " + levelStr + " " + safe_msg;

        if (level >= LogLevel::ERROR) {
            std::cerr << fullMsg << '\n';
        } else {
            std::cout << fullMsg << '\n';
        }

        if (log_file_) {
            (void)std::fwrite(fullMsg.data(), 1, fullMsg.size(),
                              log_file_.get());
            (void)std::fputc('\n', log_file_.get());
        }
    }

private:
    static inline std::mutex mutex_;
    static inline std::atomic<LogLevel> current_level_{LogLevel::INFO};
    static inline linuxcampam::FileHandle log_file_;
    static inline std::unique_ptr<ILogger> syslog_logger_;
};

template <typename T>
inline void log_debug(const T& msg) {
    if (Logger::getLevel() <= LogLevel::DEBUG) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
        Logger::log(LogLevel::DEBUG, std::string(msg));
    }
}

template <typename T>
inline void log_info(const T& msg) {
    if (Logger::getLevel() <= LogLevel::INFO) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
        Logger::log(LogLevel::INFO, std::string(msg));
    }
}

template <typename T>
inline void log_warn(const T& msg) {
    if (Logger::getLevel() <= LogLevel::WARN) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
        Logger::log(LogLevel::WARN, std::string(msg));
    }
}

template <typename T>
inline void log_error(const T& msg) {
    if (Logger::getLevel() <= LogLevel::ERROR) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay)
        Logger::log(LogLevel::ERROR, std::string(msg));
    }
}
