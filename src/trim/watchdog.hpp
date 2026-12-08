
#pragma once

#include <ctime>
#include <chrono>
#include <thread>
#include <string>
#include <condition_variable>
#include <assert.h>

extern "C" {
    #include "../utils/palrup_utils.h"
}

// Aborts the process if it has not been poked for some time
class Watchdog {
    const std::string _label;
    std::atomic<std::time_t> _last_poke;
    const std::time_t _allowed_span;           // seconds, defaults to 1 minute
    const std::time_t _sleep_interval;         // seconds, defaults to 1 second

    std::jthread _thread;

    void run(std::stop_token st) {
        std::mutex mtx;
        std::condition_variable_any cv;
        std::unique_lock lock(mtx);

        while (!cv.wait_for(lock, st, std::chrono::seconds(_sleep_interval),
                            [&st] { return st.stop_requested(); })) {
            std::time_t elapsed = get_time_since_last_poke();
            if (elapsed > _allowed_span) {
                LOG_ERR("TIMEOUT detected by watchdog \"%s\": %ld s since last poke (allowed %ld s)",
                        _label.c_str(), (long) elapsed, (long) _allowed_span);
                abort();
            }
        }
    };

public:
    
    explicit Watchdog(std::string label = "default label",
                      std::time_t allowed_span = 60,
                      std::time_t sleep_interval = 1) : 
        _label(std::move(label)),
        _last_poke(std::time(nullptr)),
        _allowed_span(allowed_span),
        _sleep_interval(sleep_interval),
        _thread([this](std::stop_token st) { run(st); }) {}
    
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;
    ~Watchdog() = default;

    void poke() { _last_poke.store(std::time(nullptr), std::memory_order_relaxed); };
    time_t get_time_since_last_poke() const {
        return std::time(nullptr) - _last_poke.load(std::memory_order_relaxed);
    };
    const std::string& get_label() const { return _label; };
    const std::time_t get_allowed_time_span() const { return _allowed_span; };
};


