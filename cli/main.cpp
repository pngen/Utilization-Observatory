// Utilization Observatory : focused CLI.
// Copyright 2026 Summon Software Labs. Apache-2.0.
#include "uo/observatory.hpp"
#include "uo/source.hpp"
#include "uo/time.hpp"
#include "uo/view.hpp"
#include "uo/status.hpp"
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <limits>
#include <string>
#include <system_error>
#include <vector>

using namespace uo;

// Build a deterministic synthetic demonstration dataset if no file is loaded.
static UtilizationObservatory build_demo(bool& good) {
    UtilizationObservatory obs;
    SourceInfo si;
    si.id = SourceId(1); si.generation = SourceGeneration(1);
    si.worker = WorkerId(1); si.boot = WorkerBootId(1);
    si.name = "demo"; si.backend = "synthetic";
    good = obs.register_source(si).ok();
    ObservationId n(1);
    auto mk = [&](ObservationType t, Tick at, StateCategory c, std::uint64_t bytes = 0, std::uint64_t capacity = 0) {
        Observation o;
        o.id = n++;
        o.coordinator_epoch = CoordinatorEpoch(1);
        o.type = t; o.begin = at; o.end = at;
        o.source = SourceId(1); o.source_generation = SourceGeneration(1);
        o.worker = WorkerId(1); o.worker_boot = WorkerBootId(1);
        o.device = DeviceId(1); o.device_generation = DeviceGeneration(1);
        o.state = c;
        o.bytes = bytes; o.capacity_bytes = capacity;
        o.provenance = Provenance::Synthetic; o.evidence_label = EvidenceLabel::Synthetic;
        good = obs.ingest(o).ok() && good;
    };
    // A window [100, 2000] ns.
    mk(ObservationType::ExecutionBegin, 100, StateCategory::UsefulExecution);
    mk(ObservationType::ExecutionEnd, 1000, StateCategory::UsefulExecution);
    mk(ObservationType::ExecutionBegin, 1000, StateCategory::RetryExecution);
    mk(ObservationType::ExecutionEnd, 1400, StateCategory::RetryExecution);
    mk(ObservationType::TransferBegin, 700, StateCategory::TransferActive);
    mk(ObservationType::TransferEnd, 1200, StateCategory::TransferActive);
    mk(ObservationType::ReservationBegin, 1400, StateCategory::ReservedIdle);
    mk(ObservationType::ReservationEnd, 1800, StateCategory::ReservedIdle);
    mk(ObservationType::ExecutionBegin, 1800, StateCategory::DeviceIdle);
    mk(ObservationType::ExecutionEnd, 2000, StateCategory::DeviceIdle);
    mk(ObservationType::FragmentationObserved, 1500, StateCategory::FragmentationStranded, 12ull << 30, 32607ull << 20);
    return obs;
}

static int usage() {
    std::printf("usage: uo <command> [options]\n"
                "commands: summary gap snapshot sources source-health timeline device workload idle busy\n"
                "          reserved stranded digest replay validate-state\n"
                "options:  --file <path>     a saved history instead of the demonstration data\n"
                "          --device <id> --source <id> --workload <id> --from <tick> --to <tick>\n");
    return 1;
}

static unsigned long long n(std::uint64_t v) { return static_cast<unsigned long long>(v); }

// A ratio without a denominator is unknown, not zero.
static std::string text(const Ratio& r) {
    if (!r.defined()) return "UNKNOWN";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.4f", r.value());
    return buf;
}

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    const std::string cmd = argv[1];
    std::string file;
    std::uint64_t device = 0, source = 1, workload = 0, from = 0, to = 0;
    bool to_given = false;
    for (int i = 2; i < argc; i += 2) {
        const std::string option = argv[i];
        if (i + 1 == argc) return usage();
        const std::string value = argv[i + 1];
        if (option == "--file") { file = value; continue; }
        std::uint64_t* target = option == "--device" ? &device : option == "--source" ? &source : option == "--workload" ? &workload
                              : option == "--from" ? &from : option == "--to" ? &to : nullptr;
        if (!target) return usage();
        const auto [stop, error] = std::from_chars(value.data(), value.data() + value.size(), *target);
        if (error != std::errc() || stop != value.data() + value.size()) return usage();
        to_given = to_given || target == &to;
    }

    bool good = true;
    UtilizationObservatory obs = file.empty() ? build_demo(good) : UtilizationObservatory();
    if (!good) { std::printf("the demonstration data was refused\n"); return 1; }
    if (!file.empty()) {
        if (const Status s = obs.load(file); !s.ok()) {
            std::printf("could not load '%s': %s\n", file.c_str(), s.message().c_str());
            return 1;
        }
    }
    // By default the first device, and everything that is on record.
    const std::vector<DeviceId> devices = obs.all_devices();
    if (device == 0) device = devices.empty() ? 1 : devices.front().value();
    if (!to_given)
        for (const auto& e : obs.timeline(Interval{0, std::numeric_limits<Tick>::max()})) to = std::max(to, e.span.end);
    const DeviceId dev(device);
    const Interval win{from, to};
    if (to < from) return usage();

    if (cmd == "summary") {
        auto v = obs.device_window(dev, win);
        std::printf("device=%llu window=[%llu,%llu] span=%llu\n", n(device), n(win.begin), n(win.end), n(v.window_span));
        std::printf("  busy=%llu useful=%llu non_useful=%llu overhead=%llu retry=%llu memory_bound=%llu unknown_busy=%llu\n",
                    n(v.compute_busy_time), n(v.useful_compute_time), n(v.non_useful_compute_time), n(v.necessary_overhead_time),
                    n(v.retry_time), n(v.memory_pressure_time), n(v.unknown_busy_time));
        std::printf("  transfer=%llu overlap=%llu idle=%llu reserved_idle=%llu residency_idle=%llu stranded=%llu\n",
                    n(v.transfer_active_time), n(v.compute_transfer_overlap_time), n(v.compute_idle_time), n(v.reserved_idle_time),
                    n(v.residency_idle_time), n(v.stranded_capacity_time));
    } else if (cmd == "gap") {
        auto g = obs.gap(dev, win);
        std::printf("headline_busy=%s useful=%s non_useful=%s overhead=%s gap_points=%.2f\n", text(g.headline_busy).c_str(),
                    text(g.useful_execution).c_str(), text(g.non_useful_busy).c_str(), text(g.overhead).c_str(), g.gap_points);
        std::printf("  idle=%s reserved_idle=%s stranded=%s unknown=%s\n", text(g.idle).c_str(), text(g.reserved_idle).c_str(),
                    text(g.stranded_capacity).c_str(), text(g.unknown).c_str());
        for (const auto& c : g.contributors) std::printf("  %-24s %.4f\n", to_string(c.category), c.ratio);
    } else if (cmd == "snapshot") {
        auto s = obs.snapshot(dev, win.end);
        std::printf("state=%s freshness=%s vendor=%.1f%%(defined=%d) consistent=%d\n",
                    to_string(s.state), to_string(s.freshness), s.vendor_percent,
                    s.vendor_percent_defined ? 1 : 0, s.consistent ? 1 : 0);
    } else if (cmd == "sources") {
        for (auto& s : obs.all_sources())
            std::printf("source=%llu gen=%llu boot=%llu health=%s freshness=%s backend=%s\n", n(s.id.value()), n(s.generation.value()),
                        n(s.boot.value()), to_string(s.health), to_string(s.freshness), s.backend.c_str());
    } else if (cmd == "source-health") {
        auto s = obs.source_health(SourceId(source));
        if (!s.id.valid()) { std::printf("no such source: %llu\n", n(source)); return 1; }
        std::printf("source=%llu health=%s freshness=%s last_obs=%llu backend=%s\n", n(s.id.value()), to_string(s.health),
                    to_string(s.freshness), n(s.last_observation), s.backend.c_str());
    } else if (cmd == "timeline") {
        for (auto& e : obs.timeline(win))
            std::printf("  [%llu,%llu] dev=%llu state=%s prov=%s freshness=%s\n", n(e.span.begin), n(e.span.end), n(e.device.value()),
                        to_string(e.state), to_string(e.provenance), to_string(e.freshness));
    } else if (cmd == "device") {
        auto c = obs.capacity(dev, win.end);
        std::printf("capacity physical=%llu allocated=%llu reserved=%llu resident=%llu stranded=%llu fit=%llu\n", n(c.physical_bytes),
                    n(c.allocated_bytes), n(c.reserved_bytes), n(c.resident_bytes), n(c.stranded_bytes), n(c.fit_qualified_bytes));
    } else if (cmd == "workload") {
        auto w = obs.workload(WorkloadId(workload), win);
        std::printf("workload=%llu active=%llu useful=%llu non_useful=%llu retry=%llu transfer=%llu queue_wait=%llu blocked=%llu\n", n(workload),
                    n(w.active_execution), n(w.useful_execution), n(w.non_useful_execution), n(w.retry_time), n(w.transfer_time),
                    n(w.queue_wait), n(w.blocked_time));
    } else if (cmd == "idle" || cmd == "busy" || cmd == "reserved" || cmd == "stranded") {
        auto v = obs.device_window(dev, win);
        if (cmd == "idle") std::printf("available_idle=%llu\n", n(v.compute_idle_time));
        else if (cmd == "busy") std::printf("busy=%llu useful=%llu\n", n(v.compute_busy_time), n(v.useful_compute_time));
        else if (cmd == "reserved") std::printf("reserved_idle=%llu\n", n(v.reserved_idle_time));
        else std::printf("stranded_time=%llu stranded_bytes=%llu\n", n(v.stranded_capacity_time), n(obs.capacity(dev, win.end).stranded_bytes));
    } else if (cmd == "digest") {
        std::printf("canonical_digest=0x%016llx\n", n(obs.canonical_digest()));
    } else if (cmd == "replay") {
        if (file.empty()) { std::printf("replay needs --file\n"); return 1; }
        const ReplayResult r = obs.replay(file);
        std::printf("replay: observations=%llu intervals=%llu digest_equal=%d\n", n(r.observations_replayed), n(r.intervals_reconstructed), r.digests_equal ? 1 : 0);
        return r.digests_equal ? 0 : 1;
    } else if (cmd == "validate-state") {
        for (const DeviceId d : devices) {
            auto v = obs.device_window(d, win);
            auto g = obs.gap(d, win);
            const Tick parts[] = {v.useful_compute_time, v.non_useful_compute_time, v.necessary_overhead_time, v.retry_time,
                                  v.memory_pressure_time, v.unknown_busy_time, v.compute_transfer_overlap_time};
            for (const Tick p : parts) good = good && p <= v.compute_busy_time;
            good = good && v.compute_transfer_overlap_time <= v.transfer_active_time && g.non_useful_busy.value() <= g.headline_busy.value();
        }
        std::printf("validate-state: %s\n", good ? "OK" : "FAIL");
        return good ? 0 : 1;
    } else {
        std::printf("unknown command '%s'\n", cmd.c_str());
        return 1;
    }
    return 0;
}
