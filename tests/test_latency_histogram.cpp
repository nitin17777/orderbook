#include <catch2/catch_test_macros.hpp>
#include "orderbook/latency_histogram.hpp"

#include <string>
#include <vector>

using namespace orderbook;

TEST_CASE("LatencyHistogram - Empty State", "[latency]") {
    LatencyHistogram hist;
    CHECK(hist.empty());
    CHECK(hist.count() == 0);
    CHECK(hist.min() == 0);
    CHECK(hist.max() == 0);
    CHECK(hist.mean() == 0.0);
    CHECK(hist.stddev() == 0.0);
    CHECK(hist.percentile(50.0) == 0);
    CHECK(hist.percentile(99.0) == 0);
}

TEST_CASE("LatencyHistogram - Percentiles, Min, Max, and Buckets", "[latency]") {
    LatencyHistogram hist;
    // Insert 1..1000 ns in reverse order to verify sorting
    for (uint64_t v = 1000; v >= 1; --v) {
        hist.record(v);
    }

    REQUIRE(hist.count() == 1000);
    CHECK(hist.min() == 1);
    CHECK(hist.max() == 1000);
    CHECK(hist.mean() == 500.5);
    CHECK(hist.percentile(50.0) == 500);
    CHECK(hist.percentile(90.0) == 900);
    CHECK(hist.percentile(99.0) == 990);
    CHECK(hist.percentile(99.9) == 999);
    CHECK(hist.percentile(100.0) == 1000);

    // Check bucket distribution:
    // [0, 100)     -> 1..99   = 99
    // [100, 200)   -> 100..199 = 100
    // [200, 500)   -> 200..499 = 300
    // [500, 1000)  -> 500..999 = 500
    // [1000, 2000) -> 1000     = 1
    const auto& b = hist.buckets();
    CHECK(b[0] == 99);
    CHECK(b[1] == 100);
    CHECK(b[2] == 300);
    CHECK(b[3] == 500);
    CHECK(b[4] == 1);
}

TEST_CASE("LatencyHistogram - Merge and Report Formatting", "[latency]") {
    LatencyHistogram h1;
    LatencyHistogram h2;
    h1.record(50);
    h1.record(150);
    h2.record(2500);
    h2.record(1500000); // > 1 ms bucket

    h1.merge(h2);
    CHECK(h1.count() == 4);
    CHECK(h1.min() == 50);
    CHECK(h1.max() == 1500000);

    std::string report = h1.format_report("Test Report");
    CHECK(report.find("Test Report (n=4)") != std::string::npos);
    CHECK(report.find("p50") != std::string::npos);
    CHECK(report.find("p99") != std::string::npos);
    CHECK(report.find("max") != std::string::npos);
    CHECK(report.find("Histogram:") != std::string::npos);
}
