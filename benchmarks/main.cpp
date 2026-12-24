// Utilization Observatory : benchmarks (completed operations, not timeouts).
// Copyright 2026 Summon Software Labs. Apache-2.0.
#include "uo/observatory.hpp"
#include "uo/source.hpp"
#include "uo/time.hpp"
#include "uo/view.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

using namespace uo;

static bool g_failed = false;
static void require(bool good, const char* what) {
    if (!good) { std::printf("  FAILED: %s\n", what); g_failed = true; }
}

static const char* scale_name(size_t n) {
    if (n >= 1000000) return "1M";
    if (n >= 100000) return "100k";
    if (n >= 10000) return "10k";
    if (n >= 1000) return "1k";
    return "100";
}

// Observations 2i+1 and 2i+2: a useful interval of 40 ns every 100 ns.
static Observation interval_end(size_t i, bool end) {
    Observation o;
    o.id = ObservationId(i * 2 + (end ? 2 : 1));
    o.coordinator_epoch = CoordinatorEpoch(1);
    o.type = end ? ObservationType::ExecutionEnd : ObservationType::ExecutionBegin;
    o.begin = static_cast<Tick>(i * 100 + (end ? 40 : 0));
    o.end = o.begin;
    o.source = SourceId(1); o.source_generation = SourceGeneration(1);
    o.worker = WorkerId(1); o.worker_boot = WorkerBootId(1);
    o.device = DeviceId(1); o.device_generation = DeviceGeneration(1);
    o.state = StateCategory::UsefulExecution;
    return o;
}
static void fill(UtilizationObservatory& obs, size_t n) {
    size_t accepted = 0;
    for (size_t i = 0; i < n; ++i)
        for (const bool end : {false, true}) if (obs.ingest(interval_end(i, end)).ok()) ++accepted;
    require(accepted == n * 2, "every observation is accepted");
}

static double ms_since(std::chrono::steady_clock::time_point a) {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - a).count() / 1000.0;
}

static void bench_ingest(size_t n) {
    UtilizationObservatory obs;
    auto t0 = std::chrono::steady_clock::now();
    fill(obs, n);
    double ms = ms_since(t0);
    size_t ops = n * 2;
    std::printf("  ingest %-6s: %8zu obs in %8.2f ms  (%.0f ops/s)\n", scale_name(ops), ops, ms,
                static_cast<double>(ops) / (std::max(ms, 0.001) / 1000.0));
}

static void bench_query(size_t n) {
    UtilizationObservatory obs;
    fill(obs, n);
    const Interval all{0, static_cast<Tick>(n * 100)};
    bool good = true;
    auto t0 = std::chrono::steady_clock::now();
    for (int rep = 0; rep < 100; ++rep) {
        good = obs.device_window(DeviceId(1), all).compute_busy_time == n * 40 && good;
        good = obs.gap(DeviceId(1), all).useful_execution.numerator == static_cast<double>(n * 40) && good;
    }
    double ms = ms_since(t0);
    require(good, "every query has the right totals");
    std::printf("  window+gap %-5s: %d reps in %8.2f ms\n", scale_name(n), 100, ms);
}

static void bench_persistence(size_t n) {
    UtilizationObservatory obs;
    fill(obs, n);
    const std::string p = (std::filesystem::temp_directory_path() / ("uo_bench_" + std::to_string(SteadyClock().now_tick()) + ".uobs")).string();
    auto t0 = std::chrono::steady_clock::now();
    require(obs.save(p).ok(), "save");
    double save_ms = ms_since(t0);
    UtilizationObservatory l;
    t0 = std::chrono::steady_clock::now();
    require(l.load(p).ok(), "load");
    double load_ms = ms_since(t0);
    t0 = std::chrono::steady_clock::now();
    std::uint64_t d = obs.canonical_digest();
    double dig_ms = ms_since(t0);
    t0 = std::chrono::steady_clock::now();
    ReplayResult rr = obs.replay(p);
    double rp_ms = ms_since(t0);
    require(rr.digests_equal && l.canonical_digest() == d, "the loaded history is the saved one");
    std::printf("  persist %-5s: save=%7.2fms load=%7.2fms digest=%6.2fms replay=%6.2fms (equal=%d)\n",
                scale_name(n), save_ms, load_ms, dig_ms, rp_ms, rr.digests_equal ? 1 : 0);
    std::remove(p.c_str());
}

int main() {
    std::printf("Utilization Observatory benchmarks\n");
    const size_t scales[] = {100, 1000, 10000, 100000};
    for (size_t n : scales) {
        bench_ingest(n);
        bench_query(n);
        bench_persistence(n);
    }
    return g_failed ? 1 : 0;
}
