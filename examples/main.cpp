// Utilization Observatory : runnable examples (the scenarios in the spec).
// Copyright 2026 Summon Software Labs. Apache-2.0.
#include "uo/observatory.hpp"
#include "uo/source.hpp"
#include "uo/time.hpp"
#include "uo/view.hpp"
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>

using namespace uo;

// An example that does not come to the result it describes ends the run with an error.
static int g_failed = 0;
static void expect(bool good, const char* what) {
    if (!good) { std::printf("FAILED: %s\n", what); ++g_failed; }
}
static void ingest(UtilizationObservatory& o, const Observation& obs) { expect(o.ingest(obs).ok(), "observation accepted"); }

static Observation make(ObservationId id, ObservationType t, Tick b, Tick e, StateCategory c) {
    Observation o;
    o.id = id; o.coordinator_epoch = CoordinatorEpoch(1); o.type = t;
    o.begin = b; o.end = e;
    o.source = SourceId(1); o.source_generation = SourceGeneration(1);
    o.worker = WorkerId(1); o.worker_boot = WorkerBootId(1);
    o.device = DeviceId(1); o.device_generation = DeviceGeneration(1);
    o.state = c;
    return o;
}

int main() {
    std::printf("Utilization Observatory examples\n");

    {
        UtilizationObservatory o;
        ingest(o, make(ObservationId(1), ObservationType::ExecutionBegin, 0, 0, StateCategory::UsefulExecution));
        ingest(o, make(ObservationId(2), ObservationType::ExecutionEnd, 100, 100, StateCategory::UsefulExecution));
        auto v = o.device_window(DeviceId(1), Interval{0, 100});
        expect(v.compute_busy_time == 100 && v.useful_compute_time == 100, "all of it is useful");
        std::printf("[example] basic device utilization: busy=%llu ns useful=%llu ns\n",
                    (unsigned long long)v.compute_busy_time, (unsigned long long)v.useful_compute_time);
    }
    {
        UtilizationObservatory o;
        ingest(o, make(ObservationId(1), ObservationType::ExecutionBegin, 0, 0, StateCategory::UsefulExecution));
        ingest(o, make(ObservationId(2), ObservationType::ExecutionEnd, 100, 100, StateCategory::UsefulExecution));
        ingest(o, make(ObservationId(3), ObservationType::ExecutionBegin, 100, 100, StateCategory::RetryExecution));
        ingest(o, make(ObservationId(4), ObservationType::ExecutionEnd, 200, 200, StateCategory::RetryExecution));
        auto g = o.gap(DeviceId(1), Interval{0, 200});
        expect(g.headline_busy.value() == 1.0 && g.useful_execution.value() == 0.5, "half of the busy time is a retry");
        std::printf("[example] headline vs useful: headline=%.2f%% useful=%.2f%% gap=%.2f pts\n",
                    g.headline_busy.value() * 100.0, g.useful_execution.value() * 100.0, g.gap_points);
    }
    {
        UtilizationObservatory o;
        ingest(o, make(ObservationId(1), ObservationType::ReservationBegin, 0, 0, StateCategory::ReservedIdle));
        ingest(o, make(ObservationId(2), ObservationType::ReservationEnd, 100, 100, StateCategory::ReservedIdle));
        auto v = o.device_window(DeviceId(1), Interval{0, 100});
        expect(v.reserved_idle_time == 100 && v.compute_idle_time == 0, "reserved is not available");
        std::printf("[example] idle reservation: reserved_idle=%llu ns (distinct from available idle)\n",
                    (unsigned long long)v.reserved_idle_time);
    }
    {
        UtilizationObservatory o;
        ingest(o, make(ObservationId(1), ObservationType::ResidencyBegin, 0, 0, StateCategory::ResidencyIdle));
        ingest(o, make(ObservationId(2), ObservationType::ResidencyEnd, 100, 100, StateCategory::ResidencyIdle));
        auto v = o.device_window(DeviceId(1), Interval{0, 100});
        expect(v.residency_idle_time == 100 && v.compute_idle_time == 0, "resident is not available");
        std::printf("[example] idle residency: residency_idle=%llu ns, compute_idle=%llu ns\n",
                    (unsigned long long)v.residency_idle_time, (unsigned long long)v.compute_idle_time);
    }
    {
        UtilizationObservatory o;
        Observation f = make(ObservationId(1), ObservationType::FragmentationObserved, 0, 0, StateCategory::FragmentationStranded);
        f.bytes = 12ull << 30; f.capacity_bytes = 32607ull << 20;
        ingest(o, f);
        auto c = o.capacity(DeviceId(1), 0);
        expect(c.stranded_bytes == 12ull << 30, "stranded capacity");
        std::printf("[example] fragmentation-stranded: stranded=%llu bytes, free-but-unusable capacity\n",
                    (unsigned long long)c.stranded_bytes);
    }
    {
        UtilizationObservatory o;
        ingest(o, make(ObservationId(1), ObservationType::TransferBegin, 0, 0, StateCategory::TransferActive));
        ingest(o, make(ObservationId(2), ObservationType::TransferEnd, 100, 100, StateCategory::TransferActive));
        auto v = o.device_window(DeviceId(1), Interval{0, 100});
        expect(v.transfer_active_time == 100 && v.compute_busy_time == 0, "a transfer is not compute");
        std::printf("[example] transfer-heavy: transfer_active=%llu ns (distinct from compute)\n",
                    (unsigned long long)v.transfer_active_time);
    }
    {
        auto clk = std::make_shared<ScriptedClock>(0);
        UtilizationObservatory::Config cfg;
        cfg.stale_after_ns = 100; cfg.expire_after_ns = 500;
        UtilizationObservatory o(cfg, clk);
        clk->set(1000);
        ingest(o, make(ObservationId(1), ObservationType::DeviceSample, 1000, 1000, StateCategory::Unknown));
        auto s = o.snapshot(DeviceId(1), 1000);
        std::printf("[example] source freshness current: %s; after stale delay: ", to_string(s.freshness));
        clk->set(5000);
        auto s2 = o.snapshot(DeviceId(1), 1000);
        std::printf("%s", to_string(s2.freshness));
        expect(s.freshness == Freshness::Current && s2.freshness == Freshness::Expired, "silence ages");
        // The worker is lost: its boot is over, a fresh one has to establish itself.
        expect(o.mark_source_disconnected(SourceId(1), 5000).ok(), "disconnect");
        const Freshness lost = o.source_health(SourceId(1)).freshness;
        Observation again = make(ObservationId(2), ObservationType::DeviceSample, 5000, 5000, StateCategory::Unknown);
        expect(!o.ingest(again).ok(), "the lost boot is refused");
        again.worker_boot = WorkerBootId(2);
        ingest(o, again);
        std::printf("; after worker loss: %s, with a fresh boot: %s\n", to_string(lost), to_string(o.source_health(SourceId(1)).freshness));
        expect(lost == Freshness::RevalidationRequired && o.source_health(SourceId(1)).freshness == Freshness::Current, "revalidation");
    }
    {
        UtilizationObservatory o;
        auto v = o.device_window(DeviceId(1), Interval{0, 100});
        auto g = o.gap(DeviceId(1), Interval{0, 100});
        expect(!g.headline_busy.defined() && g.unknown.value() == 1.0 && v.compute_busy_time == 0, "no evidence is not zero");
        std::printf("[example] unknown source state: busy=0 but unknown ratio=%.2f (not fabricating zero)\n", g.unknown.value());
    }
    {
        // Multi-source timeline.
        UtilizationObservatory o;
        Observation o1 = make(ObservationId(1), ObservationType::ExecutionBegin, 0, 0, StateCategory::UsefulExecution);
        o1.source = SourceId(1); ingest(o, o1);
        Observation o2 = make(ObservationId(2), ObservationType::ExecutionBegin, 50, 50, StateCategory::UsefulExecution);
        o2.source = SourceId(2); o2.worker = WorkerId(2); ingest(o, o2);
        Observation o3 = make(ObservationId(3), ObservationType::ExecutionEnd, 100, 100, StateCategory::UsefulExecution);
        o3.source = SourceId(1); ingest(o, o3);
        Observation o4 = make(ObservationId(4), ObservationType::ExecutionEnd, 80, 80, StateCategory::UsefulExecution);
        o4.source = SourceId(2); o4.worker = WorkerId(2); ingest(o, o4);
        auto tl = o.timeline(Interval{0, 100});
        expect(tl.size() == 2 && tl[0].source == SourceId(1) && tl[1].source == SourceId(2), "both sources in order");
        std::printf("[example] multi-source timeline: %llu events\n", (unsigned long long)tl.size());
    }
    {
        // Unsupported telemetry remains UNSUPPORTED.
        UtilizationObservatory o;
        SourceInfo si; si.id = SourceId(1); si.generation = SourceGeneration(1);
        si.worker = WorkerId(1); si.boot = WorkerBootId(1);
        si.capabilities.power = false;
        si.capabilities.memory_bytes = true;
        expect(o.register_source(si).ok(), "register");
        ingest(o, make(ObservationId(1), ObservationType::DeviceSample, 0, 0, StateCategory::Unknown));
        auto caps = o.capabilities(DeviceId(1));
        expect(!caps.power && caps.memory_bytes, "each capability on its own");
        std::printf("[example] unsupported telemetry: power=%d (UNSUPPORTED, not zero)\n", caps.power ? 1 : 0);
    }
    {
        // Persistence + replay example.
        UtilizationObservatory o;
        ingest(o, make(ObservationId(1), ObservationType::ExecutionBegin, 0, 0, StateCategory::UsefulExecution));
        ingest(o, make(ObservationId(2), ObservationType::ExecutionEnd, 100, 100, StateCategory::UsefulExecution));
        const std::string p = (std::filesystem::temp_directory_path() / ("uo_example_" + std::to_string(SteadyClock().now_tick()) + ".uobs")).string();
        expect(o.save(p).ok(), "save");
        ReplayResult rr = o.replay(p);
        expect(rr.digests_equal && rr.observations_replayed == 2, "the replay is identical");
        std::printf("[example] historical replay: digest_equal=%d replayed=%llu\n",
                    rr.digests_equal ? 1 : 0, (unsigned long long)rr.observations_replayed);
        std::remove(p.c_str());
    }
    std::printf("examples complete\n");
    return g_failed == 0 ? 0 : 1;
}
