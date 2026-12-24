// What the observatory promises, one case per promise.
#include "test_framework.hpp"
#include "uo/codec.hpp"
#include "uo/crc.hpp"
#include "uo/observatory.hpp"
#include "uo/source.hpp"
#include "uo/time.hpp"
#include "uo/view.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace uo;
namespace fs = std::filesystem;

namespace {

constexpr Interval kHundred{0, 100};
const DeviceId kDevice(1);

struct Fixture {
    std::shared_ptr<ScriptedClock> clock = std::make_shared<ScriptedClock>(0);
    UtilizationObservatory obs;
    std::uint64_t next = 1;

    explicit Fixture(UtilizationObservatory::Config cfg = UtilizationObservatory::Config{}) : obs(cfg, clock) {}

    Observation make(ObservationType type, Tick at, StateCategory state = StateCategory::Unknown) {
        Observation o;
        o.id = ObservationId(next++);
        o.coordinator_epoch = obs.epoch();
        o.type = type; o.begin = at; o.end = at;
        o.source = SourceId(1); o.source_generation = SourceGeneration(1);
        o.worker = WorkerId(1); o.worker_boot = WorkerBootId(1);
        o.device = kDevice; o.device_generation = DeviceGeneration(1);
        o.state = state;
        return o;
    }
    void in(const Observation& o) { CHECK(obs.ingest(o).ok()); }
    void sample(Tick at, double percent) { Observation o = make(ObservationType::DeviceSample, at); o.percent = percent; in(o); }
    // An execution; `id` keeps overlapping ones apart.
    void run(Tick b, Tick e, StateCategory state, std::uint64_t id = 0, std::uint64_t workload = 0) {
        for (const bool end : {false, true}) {
            Observation o = make(end ? ObservationType::ExecutionEnd : ObservationType::ExecutionBegin, end ? e : b, state);
            o.attempt = AttemptId(id);
            o.workload = WorkloadId(workload);
            in(o);
        }
    }
    void summary(Tick b, Tick e, double ratio, std::uint64_t generation = 1) {
        Observation o = make(ObservationType::EfficiencySummary, b);
        o.end = e; o.ratio = ratio; o.evidence_generation = EvidenceGeneration(generation);
        in(o);
    }
    UtilizationVector window(Interval w = kHundred) const { return obs.device_window(kDevice, w); }
    UtilizationGap gap(Interval w = kHundred) const { return obs.gap(kDevice, w); }
};

SourceInfo source(std::uint64_t id, std::uint64_t boot, std::uint64_t generation = 1) {
    SourceInfo s;
    s.id = SourceId(id); s.generation = SourceGeneration(generation); s.worker = WorkerId(id); s.boot = WorkerBootId(boot);
    return s;
}
bool contributes(const UtilizationGap& g, StateCategory c) {
    return std::any_of(g.contributors.begin(), g.contributors.end(), [c](const Contribution& x) { return x.category == c; });
}

struct TempFile {
    std::string path = (fs::temp_directory_path() / ("uo_contract_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".uobs")).string();
    ~TempFile() { std::error_code ec; fs::remove_all(path, ec); }
    std::vector<char> bytes() const {
        std::ifstream f(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    }
    void write(const std::vector<char>& b) const {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(b.data(), static_cast<std::streamsize>(b.size()));
    }
};

} // namespace

// --- busy, useful, unknown --------------------------------------------------
TEST(contract_unclassified_execution_is_busy) {
    Fixture f;
    f.run(0, 40, StateCategory::Unknown);
    CHECK_EQ(f.window().compute_busy_time, 40u);
    CHECK_EQ(f.window().unknown_busy_time, 40u);
    CHECK_NEAR(f.gap().headline_busy.value(), 0.4, 1e-9);
    CHECK_NEAR(f.gap().unknown.value(), 1.0, 1e-9);   // nothing explains it
}
TEST(contract_useful_time_without_evidence_is_unknown) {
    Fixture f;
    f.run(0, 100, StateCategory::Unknown);
    const auto g = f.gap();
    CHECK(g.headline_busy.defined());
    CHECK(!g.useful_execution.defined());
    CHECK(!f.obs.explain(kDevice, kHundred).unknown_reasons.empty());
    CHECK_NEAR(f.obs.explain(kDevice, kHundred).unknown_busy, 1.0, 1e-9);
}
TEST(contract_an_efficiency_summary_divides_busy_time) {
    Fixture f;
    f.run(0, 100, StateCategory::Unknown);
    f.summary(0, 100, 0.25);
    const auto g = f.gap();
    CHECK_NEAR(g.useful_execution.value(), 0.25, 1e-9);
    CHECK_NEAR(g.non_useful_busy.value(), 0.75, 1e-9);
    CHECK_NEAR(g.gap_points, 75.0, 1e-9);
    CHECK_NEAR(g.unknown.value(), 0.0, 1e-9);
}
TEST(contract_the_later_summary_counts) {
    Fixture f;
    f.run(0, 100, StateCategory::Unknown);
    f.summary(0, 100, 1.0, 1);
    f.summary(0, 50, 0.0, 2);
    CHECK_EQ(f.window().useful_compute_time, 50u);
    CHECK_EQ(f.window().non_useful_compute_time, 50u);
}
TEST(contract_a_summary_leaves_classified_time_alone) {
    Fixture f;
    f.run(0, 50, StateCategory::RetryExecution, 1);
    f.run(50, 100, StateCategory::Unknown, 2);
    f.summary(0, 100, 1.0);
    CHECK_EQ(f.window().retry_time, 50u);
    CHECK_EQ(f.window().useful_compute_time, 50u);
}
TEST(contract_overlapping_waste_counts_once) {
    Fixture f;
    f.run(0, 100, StateCategory::RetryExecution, 1);
    f.run(0, 100, StateCategory::NecessaryOverhead, 2);
    CHECK_NEAR(f.gap().non_useful_busy.value(), 1.0, 1e-9);
    CHECK_NEAR(f.obs.explain(kDevice, kHundred).non_useful_busy, 1.0, 1e-9);
}
TEST(contract_a_window_without_evidence_is_unknown) {
    Fixture f;
    f.run(0, 100, StateCategory::UsefulExecution);
    const auto g = f.gap(Interval{200, 300});
    CHECK(!g.headline_busy.defined());
    CHECK(!g.idle.defined());
    CHECK_NEAR(g.unknown.value(), 1.0, 1e-9);
}
TEST(contract_a_begin_states_its_category) {
    Fixture f;
    f.in(f.make(ObservationType::WaitBegin, 0, StateCategory::WaitingDependency));
    f.in(f.make(ObservationType::WaitEnd, 100));
    CHECK_EQ(f.window().dependency_wait_time, 100u);
    CHECK_EQ(f.window().queue_wait_time, 0u);
}
TEST(contract_a_begin_states_its_classification) {
    Fixture f;
    Observation b = f.make(ObservationType::ExecutionBegin, 0);
    b.classification = Classification::Useful;
    f.in(b);
    f.in(f.make(ObservationType::ExecutionEnd, 100));
    CHECK_EQ(f.window().useful_compute_time, 100u);
}
TEST(contract_a_stated_reason_is_a_classification) {
    Fixture f;
    Observation b = f.make(ObservationType::ExecutionBegin, 0);
    b.busy_reason = BusyReason::Recomputation;
    f.in(b);
    f.in(f.make(ObservationType::ExecutionEnd, 60));
    Observation w = f.make(ObservationType::WaitBegin, 60);
    w.idle_reason = IdleReason::DependencyBlocked;
    f.in(w);
    f.in(f.make(ObservationType::WaitEnd, 100));
    CHECK_EQ(f.window().non_useful_compute_time, 60u);
    CHECK_EQ(f.window().dependency_wait_time, 40u);
}
TEST(contract_every_category_contributes) {
    Fixture f;
    const StateCategory all[] = {StateCategory::MemoryBound, StateCategory::AuthorityFenced, StateCategory::DeviceUnavailable, StateCategory::WaitingMemory, StateCategory::WaitingTransfer};
    std::uint64_t id = 0;
    for (const StateCategory c : all) { f.run(id * 10, id * 10 + 10, c, id + 1); ++id; }
    for (const StateCategory c : all) CHECK(contributes(f.gap(), c));
}
TEST(contract_an_explanation_ranks_its_contributors) {
    Fixture f;
    f.run(0, 30, StateCategory::UsefulExecution, 1);
    f.run(30, 100, StateCategory::RetryExecution, 2);
    const auto ex = f.obs.explain(kDevice, kHundred);
    CHECK_EQ(ex.contributors.size(), 2u);
    CHECK(!ex.contributors.empty() && ex.contributors[0].category == StateCategory::RetryExecution && ex.contributors[0].busy == BusyReason::Retry);
}

// --- authority --------------------------------------------------------------
TEST(contract_a_refused_observation_revives_no_source) {
    Fixture f;
    f.sample(10, 1.0);
    CHECK(f.obs.mark_source_disconnected(SourceId(1), 20).ok());
    Observation o = f.make(ObservationType::DeviceSample, 30);
    o.id = ObservationId(1);   // on record already
    o.worker_boot = WorkerBootId(2);
    CHECK(f.obs.ingest(o).code() == StatusCode::DuplicateObservation);
    CHECK(f.obs.source_health(SourceId(1)).boot == WorkerBootId(1));
    CHECK(f.obs.source_health(SourceId(1)).freshness == Freshness::RevalidationRequired);
}
TEST(contract_a_refused_observation_registers_no_source) {
    Fixture f;
    Observation o = f.make(ObservationType::DeviceSample, 10);
    o.device_generation = DeviceGeneration(5);
    f.in(o);
    o = f.make(ObservationType::DeviceSample, 20);
    o.source = SourceId(2); o.device_generation = DeviceGeneration(4);
    CHECK(f.obs.ingest(o).code() == StatusCode::StaleEvidence);
    CHECK_EQ(f.obs.all_sources().size(), 1u);
}
TEST(contract_a_replaced_boot_does_not_come_back) {
    Fixture f;
    f.sample(10, 1.0);
    CHECK(f.obs.mark_source_disconnected(SourceId(1), 20).ok());
    Observation o = f.make(ObservationType::DeviceSample, 30);
    o.worker_boot = WorkerBootId(2);
    f.in(o);
    CHECK(f.obs.mark_source_disconnected(SourceId(1), 40).ok());
    CHECK(f.obs.ingest(f.make(ObservationType::DeviceSample, 50)).code() == StatusCode::StaleAuthority);   // boot 1
    SourceInfo old = source(1, 1);
    CHECK(f.obs.register_source(old).code() == StatusCode::StaleAuthority);
}
TEST(contract_an_older_source_generation_does_not_take_over) {
    Fixture f;
    SourceInfo s = source(1, 1, 5);
    CHECK(f.obs.register_source(s).ok());
    CHECK(f.obs.mark_source_disconnected(SourceId(1), 20).ok());
    Observation o = f.make(ObservationType::DeviceSample, 30);   // generation 1
    o.worker_boot = WorkerBootId(9);
    CHECK(f.obs.ingest(o).code() == StatusCode::StaleAuthority);
    SourceInfo older = source(1, 9, 4);
    CHECK(f.obs.register_source(older).code() == StatusCode::StaleAuthority);
}
TEST(contract_a_lost_boot_does_not_register_again) {
    Fixture f;
    SourceInfo s = source(1, 1), fresh = source(1, 2);
    CHECK(f.obs.register_source(s).ok());
    CHECK(f.obs.mark_source_disconnected(SourceId(1), 20).ok());
    CHECK(f.obs.register_source(s).code() == StatusCode::SourceDisconnected);
    CHECK(f.obs.register_source(fresh).ok());
}
TEST(contract_an_epoch_change_needs_revalidation) {
    Fixture f;
    f.sample(10, 1.0);
    f.obs.advance_epoch();
    CHECK(f.obs.source_health(SourceId(1)).freshness == Freshness::RevalidationRequired);
    CHECK(f.obs.ingest(f.make(ObservationType::DeviceSample, 20)).code() == StatusCode::SourceDisconnected);
    Observation o = f.make(ObservationType::DeviceSample, 30);
    o.worker_boot = WorkerBootId(2);
    f.in(o);
}
TEST(contract_an_observation_has_an_identity) {
    Fixture f;
    Observation o = f.make(ObservationType::DeviceSample, 10);
    o.id = ObservationId(0);
    CHECK(f.obs.ingest(o).code() == StatusCode::InvalidInput);
    o = f.make(ObservationType::DeviceSample, 10);
    o.source = SourceId(0);
    CHECK(f.obs.ingest(o).code() == StatusCode::InvalidInput);
}
TEST(contract_undefined_values_are_refused) {
    Fixture f;
    Observation o = f.make(ObservationType::ExecutionBegin, 10);
    o.state = static_cast<StateCategory>(200);
    CHECK(f.obs.ingest(o).code() == StatusCode::InvalidInput);
    std::vector<std::uint8_t> bytes;
    encode_observation(bytes, o);
    std::size_t used = 0;
    Observation back;
    CHECK(!decode_observation(bytes.data(), bytes.size(), used, back));
}

// --- limits -----------------------------------------------------------------
TEST(contract_the_source_and_device_limits_hold) {
    UtilizationObservatory::Config cfg;
    cfg.max_sources = 1; cfg.max_devices = 2;
    Fixture f(cfg);
    f.sample(10, 1.0);
    Observation o = f.make(ObservationType::DeviceSample, 20);
    o.source = SourceId(2);
    CHECK(f.obs.ingest(o).code() == StatusCode::ResourceExhausted);
    SourceInfo s = source(3, 1);
    CHECK(f.obs.register_source(s).code() == StatusCode::ResourceExhausted);
    o = f.make(ObservationType::DeviceSample, 20); o.device = DeviceId(2);
    f.in(o);
    o = f.make(ObservationType::DeviceSample, 20); o.device = DeviceId(3);
    CHECK(f.obs.ingest(o).code() == StatusCode::ResourceExhausted);
    CHECK_EQ(f.obs.all_devices().size(), 2u);
}
TEST(contract_the_open_interval_limit_holds) {
    UtilizationObservatory::Config cfg;
    cfg.max_open_intervals = 1;
    Fixture f(cfg);
    f.in(f.make(ObservationType::ExecutionBegin, 0));
    CHECK(f.obs.ingest(f.make(ObservationType::TransferBegin, 0)).code() == StatusCode::ResourceExhausted);
    f.in(f.make(ObservationType::ExecutionEnd, 10));
    f.in(f.make(ObservationType::TransferBegin, 20));
}
TEST(contract_the_query_limit_holds) {
    UtilizationObservatory::Config cfg;
    cfg.max_events_per_query = 3;
    Fixture f(cfg);
    for (Tick t = 50; t > 0; t -= 10) f.run(t, t + 5, StateCategory::UsefulExecution);
    const auto events = f.obs.timeline(kHundred);
    CHECK_EQ(events.size(), 3u);
    CHECK_EQ(events.front().span.begin, 10u);   // the earliest ones, in order
}
TEST(contract_what_is_dropped_leaves_the_totals) {
    UtilizationObservatory::Config cfg;
    cfg.max_observations = 5;   // two and a half intervals
    Fixture f(cfg);
    for (Tick t = 0; t < 50; t += 10) f.run(t, t + 10, StateCategory::UsefulExecution);
    CHECK_EQ(f.window().compute_busy_time, 20u);
    TempFile file;
    CHECK(f.obs.save(file.path).ok());
    UtilizationObservatory next(cfg);
    CHECK(next.load(file.path).ok());
    CHECK_EQ(next.device_window(kDevice, kHundred).compute_busy_time, f.window().compute_busy_time);
    CHECK_EQ(next.timeline(kHundred).size(), f.obs.timeline(kHundred).size());
}

// --- intervals --------------------------------------------------------------
TEST(contract_a_new_incarnation_does_not_close_old_intervals) {
    Fixture f;
    f.in(f.make(ObservationType::ExecutionBegin, 0, StateCategory::UsefulExecution));
    CHECK(f.obs.mark_source_disconnected(SourceId(1), 10).ok());
    Observation end = f.make(ObservationType::ExecutionEnd, 90, StateCategory::UsefulExecution);
    end.worker_boot = WorkerBootId(2);
    f.in(end);
    CHECK_EQ(f.window().compute_busy_time, 0u);
}
TEST(contract_an_end_before_the_begin_closes_nothing) {
    Fixture f;
    f.in(f.make(ObservationType::ExecutionBegin, 50, StateCategory::UsefulExecution));
    f.in(f.make(ObservationType::ExecutionEnd, 20, StateCategory::UsefulExecution));   // late, of an earlier interval
    f.in(f.make(ObservationType::ExecutionEnd, 100, StateCategory::UsefulExecution));
    CHECK_EQ(f.window().compute_busy_time, 50u);
}

// --- snapshots and capacity -------------------------------------------------
TEST(contract_a_late_sample_does_not_replace_a_newer_one) {
    Fixture f;
    f.sample(500, 80.0);
    f.sample(50, 10.0);
    CHECK_NEAR(f.obs.snapshot(kDevice, 500).vendor_percent, 80.0, 1e-9);
    CHECK_NEAR(f.obs.snapshot(kDevice, 100).vendor_percent, 10.0, 1e-9);
    CHECK(!f.obs.snapshot(kDevice, 20).vendor_percent_defined);
}
TEST(contract_late_capacity_does_not_replace_newer) {
    Fixture f;
    Observation now = f.make(ObservationType::MemorySample, 500), late = f.make(ObservationType::MemorySample, 50);
    now.bytes = 10; now.capacity_bytes = 100; late.bytes = 90; late.capacity_bytes = 100;
    f.in(now); f.in(late);
    CHECK_EQ(f.obs.capacity(kDevice, 500).available_bytes, 10u);
    CHECK_EQ(f.obs.capacity(kDevice, 500).allocated_bytes, 90u);
}
TEST(contract_a_snapshot_names_its_evidence) {
    Fixture f;
    Observation o = f.make(ObservationType::DeviceSample, 10);
    o.provenance = Provenance::Measured; o.evidence_label = EvidenceLabel::Real; o.wall_time = 1700000000;
    f.in(o);
    const auto s = f.obs.snapshot(kDevice, 10);
    CHECK(s.provenance == Provenance::Measured && s.label == EvidenceLabel::Real);
    CHECK_EQ(s.wall_time, 1700000000);
    CHECK(f.obs.snapshot(kDevice, 10).id != s.id);
}
TEST(contract_a_snapshot_of_another_time_is_not_consistent) {
    UtilizationObservatory::Config cfg;
    cfg.stale_after_ns = 100;
    Fixture f(cfg);
    f.clock->set(5000);
    f.sample(5000, 1.0);
    CHECK(f.obs.snapshot(kDevice, 5000).consistent);
    CHECK(!f.obs.snapshot(kDevice, 10).consistent);
}
TEST(contract_held_memory_shows_in_the_capacity) {
    Fixture f;
    Observation r = f.make(ObservationType::ResidencyBegin, 10), v = f.make(ObservationType::ReservationBegin, 10);
    r.bytes = 28; v.bytes = 5;
    f.in(r); f.in(v);
    CHECK_EQ(f.obs.capacity(kDevice, 20).resident_bytes, 28u);
    CHECK_EQ(f.obs.capacity(kDevice, 20).reserved_bytes, 5u);
    f.in(f.make(ObservationType::ResidencyEnd, 30));
    CHECK_EQ(f.obs.capacity(kDevice, 20).resident_bytes, 28u);
    CHECK_EQ(f.obs.capacity(kDevice, 40).resident_bytes, 0u);
}

// --- freshness --------------------------------------------------------------
TEST(contract_evidence_from_the_future_ages) {
    UtilizationObservatory::Config cfg;
    cfg.stale_after_ns = 100; cfg.expire_after_ns = 500;
    Fixture f(cfg);
    f.clock->set(1000);
    f.sample(1'000'000, 1.0);
    f.clock->set(3000);
    CHECK(f.obs.source_health(SourceId(1)).freshness == Freshness::Expired);
}
TEST(contract_tick_zero_is_an_origin) {
    Fixture f;
    f.sample(0, 1.0);
    CHECK(f.obs.source_health(SourceId(1)).freshness == Freshness::Current);
}
TEST(contract_a_loss_is_not_an_observation) {
    Fixture f;
    f.sample(70, 1.0);
    CHECK(f.obs.mark_source_disconnected(SourceId(1), 0).ok());
    CHECK_EQ(f.obs.source_health(SourceId(1)).last_observation, 70u);
}
TEST(contract_another_source_speaks_for_a_lost_one) {
    Fixture f;
    f.sample(10, 1.0);
    CHECK(f.obs.mark_source_disconnected(SourceId(1), 20).ok());
    Observation o = f.make(ObservationType::DeviceSample, 30);
    o.source = SourceId(2); o.worker = WorkerId(2);
    f.in(o);
    CHECK(f.obs.snapshot(kDevice, 30).source == SourceId(2));
    CHECK(f.obs.snapshot(kDevice, 30).freshness == Freshness::Current);
}

// --- workloads --------------------------------------------------------------
TEST(contract_a_workload_shows_waiting_and_overhead) {
    Fixture f;
    f.run(0, 10, StateCategory::NecessaryOverhead, 1, 7);
    f.run(10, 30, StateCategory::WaitingQueue, 2, 7);
    f.run(30, 60, StateCategory::WaitingMemory, 3, 7);
    f.run(60, 65, StateCategory::Unknown, 4, 7);
    const auto w = f.obs.workload(WorkloadId(7), kHundred);
    CHECK_EQ(w.active_execution, 15u);
    CHECK_EQ(w.queue_wait, 20u);
    CHECK_EQ(w.blocked_time, 30u);
}
TEST(contract_a_workload_has_a_state_and_a_generation) {
    Fixture f;
    Observation o = f.make(ObservationType::WorkloadSample, 50);
    o.workload = WorkloadId(7); o.workload_generation = WorkloadGeneration(3); o.workload_state = WorkloadState::Running;
    f.in(o);
    const auto w = f.obs.workload(WorkloadId(7), kHundred);
    CHECK(w.state == WorkloadState::Running && w.generation == WorkloadGeneration(3));
}

// --- persistence ------------------------------------------------------------
TEST(contract_the_file_format_is_unchanged) {
    Fixture f;
    f.run(0, 10, StateCategory::UsefulExecution, 1, 7);
    f.sample(20, 12.5);
    TempFile file;
    CHECK(f.obs.save(file.path).ok());
    const auto b = file.bytes();
    CHECK_EQ(b.size(), std::size_t{980});
    CHECK_EQ(crc32c(b.data(), b.size()), std::uint32_t{2453129157});
}
TEST(contract_the_digest_ignores_the_wall_clock) {
    Fixture a, b;
    Observation o = a.make(ObservationType::DeviceSample, 10);
    o.wall_time = 1;
    a.in(o);
    o.wall_time = 2;
    b.in(o);
    CHECK_EQ(a.obs.canonical_digest(), b.obs.canonical_digest());
}
TEST(contract_a_failed_load_changes_nothing) {
    Fixture f, other;
    f.run(0, 30, StateCategory::UsefulExecution);
    other.sample(10, 1.0);
    TempFile file;
    CHECK(other.obs.save(file.path).ok());
    auto b = file.bytes();
    const std::vector<char> record(b.begin() + 32, b.end());
    b.insert(b.end(), record.begin(), record.end());   // the same observation twice
    b[24] = 2;
    file.write(b);
    CHECK(f.obs.load(file.path).code() == StatusCode::PersistenceCorrupt);
    CHECK_EQ(f.window().compute_busy_time, 30u);
    CHECK_EQ(f.obs.health().accepted, 2u);
}
TEST(contract_recovered_events_are_historical) {
    Fixture f;
    f.run(0, 30, StateCategory::UsefulExecution);
    CHECK(f.obs.timeline(kHundred).at(0).freshness == Freshness::Current);
    TempFile file;
    CHECK(f.obs.save(file.path).ok());
    UtilizationObservatory next;
    CHECK(next.load(file.path).ok());
    CHECK(next.timeline(kHundred).at(0).freshness == Freshness::Historical);
}
TEST(contract_a_replay_counts_its_intervals) {
    Fixture f;
    f.run(0, 30, StateCategory::UsefulExecution);
    f.run(30, 50, StateCategory::RetryExecution);
    TempFile file;
    CHECK(f.obs.save(file.path).ok());
    CHECK_EQ(f.obs.replay(file.path).intervals_reconstructed, 2u);
}
TEST(contract_a_foreign_file_beside_the_state_survives) {
    Fixture f;
    f.sample(10, 1.0);
    TempFile file, beside;
    beside.path = file.path + ".tmp";
    beside.write({'m', 'i', 'n', 'e'});
    CHECK(f.obs.save(file.path).ok());
    CHECK(beside.bytes() == std::vector<char>({'m', 'i', 'n', 'e'}));
}
TEST(contract_a_save_that_fails_removes_nothing) {
    Fixture f;
    f.sample(10, 1.0);
    TempFile dir;
    fs::create_directory(dir.path);
    CHECK(!f.obs.save(dir.path).ok());
    CHECK(fs::is_directory(dir.path));
}
TEST(contract_the_latest_state_is_the_saved_one) {
    UtilizationObservatory obs;
    TempFile file;
    std::vector<std::thread> threads;
    std::vector<int> failed(4, 0);
    for (std::size_t t = 0; t < failed.size(); ++t)
        threads.emplace_back([&obs, &file, &failed, t] {
            for (std::uint64_t i = 0; i < 20; ++i) {
                Observation o;
                o.id = ObservationId(1 + t * 100 + i);
                o.source = SourceId(t + 1); o.device = kDevice;
                if (!obs.ingest(o).ok() || !obs.save(file.path).ok()) ++failed[t];
            }
        });
    for (auto& t : threads) t.join();
    for (const int n : failed) CHECK_EQ(n, 0);
    UtilizationObservatory next;
    CHECK(next.load(file.path).ok());
    CHECK_EQ(next.health().accepted, 80u);
}
