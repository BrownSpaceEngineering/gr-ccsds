#pragma once

// A small thread-safe event log for the stack. Every line has the milliseconds since the
// program started and the name of the endpoint that wrote it.

#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>

namespace stack {

class Log {
public:
    // Lines go to file (if open) and, when echo is set, to stderr as well
    static void open(const std::string& path, bool echo) {
        start(); // Fixes time zero
        std::lock_guard<std::mutex> lock(mutex());
        if (file()) {
            std::fclose(file());
        }
        file() = std::fopen(path.c_str(), "w");
        echoFlag() = echo;
    }

    static void line(const std::string& who, const std::string& text) {
        long ms = static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - start())
                                        .count());
        std::lock_guard<std::mutex> lock(mutex());
        if (file()) {
            std::fprintf(file(), "%7ld ms [%s] %s\n", ms, who.c_str(), text.c_str());
            std::fflush(file());
        }
        if (echoFlag()) {
            std::fprintf(stderr, "%7ld ms [%s] %s\n", ms, who.c_str(), text.c_str());
        }
    }

private:
    static std::mutex& mutex() {
        static std::mutex m;
        return m;
    }
    static std::FILE*& file() {
        static std::FILE* f = nullptr;
        return f;
    }
    static bool& echoFlag() {
        static bool e = false;
        return e;
    }
    static std::chrono::steady_clock::time_point start() {
        static const auto t = std::chrono::steady_clock::now();
        return t;
    }
};

} // namespace stack
