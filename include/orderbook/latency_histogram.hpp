#pragma once

// ────────────────────────────────────────────────────────────────────────────
// latency_histogram.hpp — Per-Operation Latency Distribution & CPU Cycle Utils
//
// Measures operation latency in nanoseconds and summarizes distributions via
// percentiles (p50, p90, p95, p99, p99.9, p99.99), max, min, mean, stddev,
// and an ASCII bucketed histogram.
//
// Averages hide tail latency; percentiles + max + histogram expose cache
// misses, allocator stalls, OS jitter, and WAL flush spikes.
// ────────────────────────────────────────────────────────────────────────────

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#elif defined(__linux__)
  #include <pthread.h>
  #include <sched.h>
#endif

namespace orderbook {

// ── Platform Helpers: Core Affinity & Thread Cycle Counter ───────────────────

inline bool pin_thread_to_core(unsigned core_id) {
#ifdef _WIN32
    if (core_id >= 64) return false;
    DWORD_PTR mask = (static_cast<DWORD_PTR>(1) << core_id);
    return SetThreadAffinityMask(GetCurrentThread(), mask) != 0;
#elif defined(__linux__)
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core_id, &cpuset);
    return pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) == 0;
#else
    (void)core_id;
    return false;
#endif
}

// Returns hardware CPU cycles retired/elapsed for the calling thread (if supported).
inline uint64_t read_thread_cycles() {
#ifdef _WIN32
    ULONG64 cycles = 0;
    if (QueryThreadCycleTime(GetCurrentThread(), &cycles)) {
        return static_cast<uint64_t>(cycles);
    }
    return 0;
#else
    return 0;
#endif
}

// ── Latency Histogram ────────────────────────────────────────────────────────

class LatencyHistogram {
public:
    static constexpr size_t NUM_BUCKETS = 14;

    void reserve(size_t n) {
        samples_.reserve(n);
    }

    void record(uint64_t ns) {
        samples_.push_back(ns);
        sorted_ = false;
        buckets_[bucket_index(ns)]++;
    }

    void clear() {
        samples_.clear();
        buckets_.fill(0);
        sorted_ = true;
    }

    void merge(const LatencyHistogram& other) {
        samples_.insert(samples_.end(), other.samples_.begin(), other.samples_.end());
        for (size_t i = 0; i < NUM_BUCKETS; ++i) {
            buckets_[i] += other.buckets_[i];
        }
        sorted_ = false;
    }

    size_t count() const { return samples_.size(); }
    bool   empty() const { return samples_.empty(); }

    uint64_t min() const {
        if (samples_.empty()) return 0;
        ensure_sorted();
        return samples_.front();
    }

    uint64_t max() const {
        if (samples_.empty()) return 0;
        ensure_sorted();
        return samples_.back();
    }

    double mean() const {
        if (samples_.empty()) return 0.0;
        double sum = 0.0;
        for (uint64_t v : samples_) sum += static_cast<double>(v);
        return sum / static_cast<double>(samples_.size());
    }

    double stddev() const {
        if (samples_.size() < 2) return 0.0;
        double m = mean();
        double sq_sum = 0.0;
        for (uint64_t v : samples_) {
            double d = static_cast<double>(v) - m;
            sq_sum += d * d;
        }
        return std::sqrt(sq_sum / static_cast<double>(samples_.size() - 1));
    }

    // Nearest-rank percentile for p in [0.0, 100.0]
    uint64_t percentile(double p) const {
        if (samples_.empty()) return 0;
        ensure_sorted();
        if (p <= 0.0) return samples_.front();
        if (p >= 100.0) return samples_.back();
        double rank = (p * static_cast<double>(samples_.size())) / 100.0;
        size_t idx = static_cast<size_t>(std::ceil(rank - 1e-9));
        if (idx == 0) idx = 1;
        if (idx > samples_.size()) idx = samples_.size();
        return samples_[idx - 1];
    }

    const std::array<uint64_t, NUM_BUCKETS>& buckets() const { return buckets_; }

    static const char* bucket_label(size_t idx) {
        static constexpr const char* labels[NUM_BUCKETS] = {
            "[   0 ns,  100 ns)",
            "[ 100 ns,  200 ns)",
            "[ 200 ns,  500 ns)",
            "[ 500 ns,    1 us)",
            "[   1 us,    2 us)",
            "[   2 us,    5 us)",
            "[   5 us,   10 us)",
            "[  10 us,   20 us)",
            "[  20 us,   50 us)",
            "[  50 us,  100 us)",
            "[ 100 us,  250 us)",
            "[ 250 us,  500 us)",
            "[ 500 us,    1 ms)",
            "[   1 ms,    +inf)"
        };
        return idx < NUM_BUCKETS ? labels[idx] : "[unknown]";
    }

    std::string format_report(const std::string& title = "Latency Distribution") const {
        std::ostringstream ss;
        ss << "=== " << title << " (n=" << count() << ") ===\n";
        if (samples_.empty()) {
            ss << "  (no samples)\n";
            return ss.str();
        }

        ss << std::fixed << std::setprecision(1);
        ss << "  min    : " << min() << " ns\n";
        ss << "  p50    : " << percentile(50.0) << " ns\n";
        ss << "  p90    : " << percentile(90.0) << " ns\n";
        ss << "  p95    : " << percentile(95.0) << " ns\n";
        ss << "  p99    : " << percentile(99.0) << " ns\n";
        ss << "  p99.9  : " << percentile(99.9) << " ns\n";
        ss << "  p99.99 : " << percentile(99.99) << " ns\n";
        ss << "  max    : " << max() << " ns\n";
        ss << "  mean   : " << mean() << " ns  (stddev: " << stddev() << " ns)\n\n";

        ss << "  Histogram:\n";
        uint64_t max_bucket = 0;
        for (uint64_t c : buckets_) {
            if (c > max_bucket) max_bucket = c;
        }

        constexpr int BAR_WIDTH = 32;
        for (size_t i = 0; i < NUM_BUCKETS; ++i) {
            uint64_t c = buckets_[i];
            if (c == 0) continue;
            double pct = (100.0 * static_cast<double>(c)) / static_cast<double>(samples_.size());
            int bar_len = max_bucket > 0
                ? static_cast<int>(std::round((static_cast<double>(c) / static_cast<double>(max_bucket)) * BAR_WIDTH))
                : 0;
            if (bar_len == 0 && c > 0) bar_len = 1;

            ss << "    " << bucket_label(i) << " | "
               << std::setw(8) << c << " ("
               << std::setw(5) << std::setprecision(2) << pct << "%) | "
               << std::string(static_cast<size_t>(bar_len), '#') << "\n";
        }
        return ss.str();
    }

private:
    static size_t bucket_index(uint64_t ns) {
        if (ns < 100)       return 0;
        if (ns < 200)       return 1;
        if (ns < 500)       return 2;
        if (ns < 1000)      return 3;
        if (ns < 2000)      return 4;
        if (ns < 5000)      return 5;
        if (ns < 10000)     return 6;
        if (ns < 20000)     return 7;
        if (ns < 50000)     return 8;
        if (ns < 100000)    return 9;
        if (ns < 250000)    return 10;
        if (ns < 500000)    return 11;
        if (ns < 1000000)   return 12;
        return 13;
    }

    void ensure_sorted() const {
        if (!sorted_) {
            std::sort(samples_.begin(), samples_.end());
            sorted_ = true;
        }
    }

    mutable std::vector<uint64_t> samples_;
    mutable bool sorted_{true};
    std::array<uint64_t, NUM_BUCKETS> buckets_{};
};

} // namespace orderbook
