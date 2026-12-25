#pragma once

#include <thread>
#include <type_traits>
#include <utility>

class ScopedWorker {
    std::thread thread_;

public:
    ScopedWorker() noexcept = default;

    template <typename Function, typename... Args,
              std::enable_if_t<!std::is_same_v<std::decay_t<Function>,
                                               ScopedWorker>,
                               int> = 0>
    explicit ScopedWorker(Function &&f, Args &&...args)
        : thread_(std::forward<Function>(f), std::forward<Args>(args)...) {}

    ~ScopedWorker() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    ScopedWorker(const ScopedWorker&) = delete;
    ScopedWorker& operator=(const ScopedWorker&) = delete;

    ScopedWorker(ScopedWorker&& other) noexcept : thread_(std::exchange(other.thread_, {})) {}

    // NOLINTNEXTLINE(cppcoreguidelines-noexcept-move-operations,performance-noexcept-move-constructor)
    ScopedWorker& operator=(ScopedWorker&& other) {
        if (this != &other) {
            if (thread_.joinable()) {
                thread_.join();
            }
            thread_ = std::exchange(other.thread_, {});
        }
        return *this;
    }

    void join() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    bool joinable() const noexcept {
        return thread_.joinable();
    }
    
    std::thread::id get_id() const noexcept {
        return thread_.get_id();
    }
};
