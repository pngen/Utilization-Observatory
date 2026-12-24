#include "uo/observatory.hpp"
#include "uo/arithmetic.hpp"
#include "uo/codec.hpp"
#include "uo/crc.hpp"
#include "uo/digest.hpp"
#include "uo/interval.hpp"
#include "uo/model.hpp"
#include "uo/observation.hpp"
#include "uo/source.hpp"
#include "uo/status.hpp"
#include "uo/summary.hpp"
#include "uo/time.hpp"
#include "uo/view.hpp"
#include "state_file.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace uo {
namespace {

// Interval key couples a BEGIN to its matching END. It identifies the event kind
// (Execution/Transfer/Reservation/Residency/Wait/Recovery/Attempt) plus the
// semantic scope, but deliberately excludes the state category so BEGIN and END
// always match regardless of how the category is labeled on either side.
struct IntervalKey {
    SourceId src;
    DeviceId dev;
    ObservationType type{ObservationType::ExecutionBegin};
    WorkloadId wl;
    AttemptId att;
    ReservationId res;
    ResidencyId resi;
    TransferId tr;
    RecoveryId rec;
    AllocationId alloc;

    bool operator==(const IntervalKey& o) const noexcept {
        return src == o.src && dev == o.dev && type == o.type && wl == o.wl && att == o.att &&
               res == o.res && resi == o.resi && tr == o.tr && rec == o.rec && alloc == o.alloc;
    }
};

struct IntervalKeyHash {
    size_t operator()(const IntervalKey& k) const noexcept {
        size_t h = static_cast<size_t>(0x9e3779b9u);
        for (std::uint64_t v : {k.src.value(), k.dev.value(), static_cast<std::uint64_t>(k.type), k.wl.value(),
                                k.att.value(), k.res.value(), k.resi.value(), k.tr.value(), k.rec.value(), k.alloc.value()})
            h ^= static_cast<size_t>(v) + 0x9e3779b9u + (h << 6) + (h >> 2);
        return h;
    }
};

struct EventSpan {
    Interval span;
    ObservationType type{ObservationType::ExecutionBegin};
    StateCategory cat{StateCategory::Unknown};
    SourceId src;
    SourceGeneration srcgen;
    WorkloadId wl;
    WorkloadGeneration wlgen;
    DeviceGeneration devgen;
    Provenance prov{Provenance::Unknown};
    bool historical{false};   // recovered, not observed by this incarnation
    ObservationId obs;
    std::uint64_t bytes{0};
};

struct OpenEvent {
    std::uint64_t seq{0};     // of its BEGIN in the history
    EventSpan event;          // the category as the BEGIN states it; no end yet
    WorkerBootId boot;
};

struct SamplePoint {
    Tick at{0};
    double percent{0.0};
    WallTime wall{0};
    Provenance prov{Provenance::Unknown};
    EvidenceLabel label{EvidenceLabel::Derived};
};

// Efficiency-Ledger-compatible evidence: the useful share of the busy time in a span.
struct UsefulBand {
    Interval span;
    double useful_ratio{0.0};
    EvidenceGeneration generation;
    ObservationId obs;
};

struct SourceState {
    SourceInfo info;
    bool connected{false};
    bool heard{false};        // evidence of this incarnation has arrived
    Tick received{0};         // when the last of it arrived, by the clock of the observatory
    std::unordered_set<WorkerBootId> retired;   // boots that were replaced
    std::uint64_t accepted{0};
    std::uint64_t rejected{0};
    std::uint64_t duplicates{0};
    std::uint64_t stale{0};
};

// The latest value by observation time; evidence that arrives late does not replace it.
struct LatestAt {
    Tick at{0};
    bool set{false};
    bool take(Tick t) {
        if (set && t < at) return false;
        at = t;
        set = true;
        return true;
    }
};

struct DeviceAccum {
    SourceId authoritative;
    SourceGeneration authoritative_gen;
    BackendCapabilities caps;
    CapacityState cap;
    LatestAt memory_at, published_at, fragmentation_at, state_at, evidence_at;
    DeviceState physical{DeviceState::Unknown};
    // Keyed by the history position of the observation they rest on (for an interval its
    // BEGIN), so that they leave together with it.
    std::map<std::uint64_t, EventSpan> events;
    std::map<std::uint64_t, UsefulBand> useful_bands;
    std::unordered_map<IntervalKey, OpenEvent, IntervalKeyHash> open;
    std::deque<SamplePoint> samples;
};

struct WorkloadInfo {
    WorkloadGeneration generation;
    WorkloadState state{WorkloadState::Unknown};
    LatestAt state_at;
};

constexpr std::size_t kCategories = static_cast<std::size_t>(StateCategory::Unknown) + 1;
constexpr std::size_t kMaxSamples = 1024;

bool is_begin_pair(ObservationType t) {
    switch (t) {
        case ObservationType::ExecutionBegin:
        case ObservationType::TransferBegin:
        case ObservationType::ReservationBegin:
        case ObservationType::ResidencyBegin:
        case ObservationType::WaitBegin:
        case ObservationType::RecoveryBegin:
        case ObservationType::AttemptBegin:
            return true;
        default:
            return false;
    }
}

// The BEGIN an END closes; any other type is returned as it is.
ObservationType pair_type(ObservationType t) {
    switch (t) {
        case ObservationType::ExecutionEnd: return ObservationType::ExecutionBegin;
        case ObservationType::TransferEnd: return ObservationType::TransferBegin;
        case ObservationType::ReservationEnd: return ObservationType::ReservationBegin;
        case ObservationType::ResidencyEnd: return ObservationType::ResidencyBegin;
        case ObservationType::WaitEnd: return ObservationType::WaitBegin;
        case ObservationType::RecoveryEnd: return ObservationType::RecoveryBegin;
        case ObservationType::AttemptEnd: return ObservationType::AttemptBegin;
        default: return t;
    }
}
bool is_end_pair(ObservationType t) { return pair_type(t) != t; }

IntervalKey key_of(const Observation& o) {
    return IntervalKey{o.source, o.device, pair_type(o.type), o.workload, o.attempt,
                       o.reservation, o.residency, o.transfer, o.recovery, o.allocation};
}

// The category an observation states: by its state, else by its classification or by
// the reason it gives. Unknown when it states none.
StateCategory stated_category(const Observation& o) {
    if (o.state != StateCategory::Unknown) return o.state;
    const ObservationType t = pair_type(o.type);
    if (t == ObservationType::ExecutionBegin || t == ObservationType::AttemptBegin) {
        switch (o.classification) {
            case Classification::Useful: return StateCategory::UsefulExecution;
            case Classification::NecessaryOverhead: return StateCategory::NecessaryOverhead;
            case Classification::AvoidableWaste: return StateCategory::NonUsefulExecution;
            case Classification::AvoidedWork: return StateCategory::DeviceIdle;
            default: break;
        }
        switch (o.busy_reason) {
            case BusyReason::Useful: return StateCategory::UsefulExecution;
            case BusyReason::AvoidableWaste:
            case BusyReason::Recomputation: return StateCategory::NonUsefulExecution;
            case BusyReason::Retry: return StateCategory::RetryExecution;
            case BusyReason::NecessaryOverhead:
            case BusyReason::Recovery:
            case BusyReason::TransferAssist: return StateCategory::NecessaryOverhead;
            case BusyReason::UnknownBusy: break;
        }
    }
    switch (o.idle_reason) {
        case IdleReason::AvailableIdle:
        case IdleReason::WorkloadStarved: return StateCategory::DeviceIdle;
        case IdleReason::ReservedIdle: return StateCategory::ReservedIdle;
        case IdleReason::ResidencyIdle: return StateCategory::ResidencyIdle;
        case IdleReason::DependencyBlocked: return StateCategory::WaitingDependency;
        case IdleReason::AuthorityFenced: return StateCategory::AuthorityFenced;
        case IdleReason::FragmentationStranded: return StateCategory::FragmentationStranded;
        case IdleReason::RecoveryWait: return StateCategory::WaitingRecovery;
        case IdleReason::CapacityUnfit:
        case IdleReason::UnknownIdle: break;
    }
    return StateCategory::Unknown;
}

// The category of an interval neither end of which states one.
StateCategory default_category(ObservationType begin_type) {
    switch (begin_type) {
        case ObservationType::TransferBegin: return StateCategory::TransferActive;
        case ObservationType::ReservationBegin: return StateCategory::ReservedIdle;
        case ObservationType::ResidencyBegin: return StateCategory::ResidencyIdle;
        case ObservationType::WaitBegin: return StateCategory::WaitingQueue;
        case ObservationType::RecoveryBegin: return StateCategory::WaitingRecovery;
        case ObservationType::AttemptBegin: return StateCategory::RetryExecution;
        default: return StateCategory::Unknown;
    }
}

BusyReason busy_reason(StateCategory c) {
    switch (c) {
        case StateCategory::UsefulExecution: return BusyReason::Useful;
        case StateCategory::NonUsefulExecution: return BusyReason::AvoidableWaste;
        case StateCategory::NecessaryOverhead: return BusyReason::NecessaryOverhead;
        case StateCategory::RetryExecution: return BusyReason::Retry;
        default: return BusyReason::UnknownBusy;
    }
}
IdleReason idle_reason(StateCategory c) {
    switch (c) {
        case StateCategory::DeviceIdle: return IdleReason::AvailableIdle;
        case StateCategory::ReservedIdle: return IdleReason::ReservedIdle;
        case StateCategory::ResidencyIdle: return IdleReason::ResidencyIdle;
        case StateCategory::WaitingDependency: return IdleReason::DependencyBlocked;
        case StateCategory::AuthorityFenced: return IdleReason::AuthorityFenced;
        case StateCategory::FragmentationStranded: return IdleReason::FragmentationStranded;
        case StateCategory::WaitingRecovery: return IdleReason::RecoveryWait;
        default: return IdleReason::UnknownIdle;
    }
}

using Intervals = std::vector<Interval>;

// Disjoint, ordered and without empty ones. The other functions expect such lists.
Intervals merge_intervals(Intervals ivs) {
    std::sort(ivs.begin(), ivs.end(), [](const Interval& a, const Interval& b) {
        if (a.begin != b.begin) return a.begin < b.begin;
        return a.end < b.end;
    });
    Intervals out;
    for (const auto& iv : ivs) {
        if (iv.end <= iv.begin) continue;
        if (out.empty() || iv.begin >= out.back().end) out.push_back(iv);
        else if (iv.end > out.back().end) out.back().end = iv.end;
    }
    return out;
}

Tick duration(const Intervals& merged) {
    Tick total = 0;
    for (const auto& iv : merged) total += iv.duration();
    return total;
}
Tick union_duration(Intervals ivs) { return duration(merge_intervals(std::move(ivs))); }

Intervals common(const Intervals& a, const Intervals& b) {
    Intervals out;
    for (size_t i = 0, j = 0; i < a.size() && j < b.size();) {
        const Interval x = intersect(a[i], b[j]);
        if (!x.is_empty()) out.push_back(x);
        if (a[i].end < b[j].end) ++i; else ++j;
    }
    return out;
}

Intervals without(const Intervals& a, const Intervals& b) {
    Intervals out;
    size_t j = 0;
    for (Interval rest : a) {
        while (j < b.size() && b[j].end <= rest.begin) ++j;
        for (size_t k = j; k < b.size() && b[k].begin < rest.end; ++k) {
            if (b[k].begin > rest.begin) out.push_back(Interval{rest.begin, b[k].begin});
            rest.begin = std::min(rest.end, b[k].end);
        }
        if (!rest.is_empty()) out.push_back(rest);
    }
    return out;
}

// What the evidence of a device says about a window.
struct Window {
    UtilizationVector v;
    std::array<Tick, kCategories> by{};   // time per category; Unknown is unexplained busy time
    Tick non_useful_busy{0};              // waste, overhead and retry, each moment once
    Tick known{0};                        // time some category explains
    bool useful_known{false};             // something says which busy time was useful
};

Window compute_window(const DeviceAccum& d, Interval win) {
    Window w;
    UtilizationVector& v = w.v;
    v.window_span = win.duration();
    std::array<Intervals, kCategories> in;
    const auto at = [&in](StateCategory c) -> Intervals& { return in[static_cast<std::size_t>(c)]; };
    Intervals known;
    for (const auto& [seq, e] : d.events) {
        (void)seq;
        const Interval x = intersect(e.span, win);
        if (x.is_empty()) continue;
        // An execution nobody has classified is busy all the same.
        if (e.cat == StateCategory::Unknown && e.type != ObservationType::ExecutionBegin) continue;
        at(e.cat).push_back(x);
        if (e.cat != StateCategory::Unknown) known.push_back(x);
    }
    const auto together = [&at](std::initializer_list<StateCategory> cats) {
        Intervals all;
        for (StateCategory c : cats) all.insert(all.end(), at(c).begin(), at(c).end());
        return merge_intervals(std::move(all));
    };
    const Intervals attributed = together({StateCategory::UsefulExecution, StateCategory::NonUsefulExecution,
                                           StateCategory::NecessaryOverhead, StateCategory::RetryExecution});
    const Intervals explained = together({StateCategory::UsefulExecution, StateCategory::NonUsefulExecution, StateCategory::NecessaryOverhead,
                                          StateCategory::RetryExecution, StateCategory::MemoryBound});
    const Intervals busy = together({StateCategory::UsefulExecution, StateCategory::NonUsefulExecution, StateCategory::NecessaryOverhead,
                                     StateCategory::RetryExecution, StateCategory::MemoryBound, StateCategory::Unknown});
    for (std::size_t c = 0; c < kCategories; ++c) w.by[c] = union_duration(in[c]);

    // Busy time without a classification of its own: a useful-work summary divides it.
    // Where summaries overlap, the later evidence generation counts.
    Intervals open = without(merge_intervals(at(StateCategory::Unknown)), explained);
    std::vector<UsefulBand> bands;
    for (const auto& [seq, b] : d.useful_bands) { (void)seq; if (!intersect(b.span, win).is_empty()) bands.push_back(b); }
    std::sort(bands.begin(), bands.end(), [](const UsefulBand& a, const UsefulBand& b) {
        if (a.generation != b.generation) return a.generation > b.generation;
        if (a.span.begin != b.span.begin) return a.span.begin < b.span.begin;
        return a.obs < b.obs;
    });
    Tick shared_useful = 0, shared_other = 0;
    for (const UsefulBand& b : bands) {
        const Intervals part = common(open, {intersect(b.span, win)});
        const Tick time = duration(part);
        if (time == 0) continue;
        const Tick useful = std::min(time, static_cast<Tick>(static_cast<double>(time) * b.useful_ratio));
        shared_useful += useful;
        shared_other += time - useful;
        known.insert(known.end(), part.begin(), part.end());
        open = without(open, part);
    }
    const auto time_of = [&w](StateCategory c) -> Tick& { return w.by[static_cast<std::size_t>(c)]; };
    time_of(StateCategory::UsefulExecution) += shared_useful;
    time_of(StateCategory::NonUsefulExecution) += shared_other;
    time_of(StateCategory::Unknown) = duration(open);
    w.non_useful_busy = shared_other + duration(together({StateCategory::NonUsefulExecution, StateCategory::NecessaryOverhead, StateCategory::RetryExecution}));
    w.known = union_duration(std::move(known));
    w.useful_known = busy.empty() ? w.known > 0 : !attributed.empty() || shared_useful + shared_other > 0;

    v.compute_busy_time = duration(busy);
    v.unknown_busy_time = time_of(StateCategory::Unknown);
    v.useful_compute_time = time_of(StateCategory::UsefulExecution);
    v.non_useful_compute_time = time_of(StateCategory::NonUsefulExecution);
    v.necessary_overhead_time = time_of(StateCategory::NecessaryOverhead);
    v.retry_time = time_of(StateCategory::RetryExecution);
    v.memory_pressure_time = time_of(StateCategory::MemoryBound);
    v.transfer_active_time = time_of(StateCategory::TransferActive);
    v.compute_idle_time = time_of(StateCategory::DeviceIdle);
    v.reserved_idle_time = time_of(StateCategory::ReservedIdle);
    v.residency_idle_time = time_of(StateCategory::ResidencyIdle);
    v.fenced_time = time_of(StateCategory::AuthorityFenced);
    v.unavailable_time = time_of(StateCategory::DeviceUnavailable);
    v.stranded_capacity_time = time_of(StateCategory::FragmentationStranded);
    v.queue_wait_time = time_of(StateCategory::WaitingQueue);
    v.dependency_wait_time = time_of(StateCategory::WaitingDependency);
    v.waiting_transfer_time = time_of(StateCategory::WaitingTransfer);
    v.waiting_memory_time = time_of(StateCategory::WaitingMemory);
    v.recovery_wait_time = time_of(StateCategory::WaitingRecovery);
    v.compute_transfer_overlap_time = duration(common(busy, merge_intervals(at(StateCategory::TransferActive))));
    return w;
}

// What filled the window, the largest part first.
std::vector<Contribution> contributors_of(const Window& w) {
    std::vector<Contribution> out;
    for (std::size_t i = 0; i < kCategories; ++i) {
        if (w.by[i] == 0 || w.v.window_span == 0) continue;
        Contribution c;
        c.category = static_cast<StateCategory>(i);
        c.busy = busy_reason(c.category);
        c.idle = idle_reason(c.category);
        c.raw_time = static_cast<double>(w.by[i]);
        c.ratio = c.raw_time / static_cast<double>(w.v.window_span);
        c.provenance = Provenance::Derived;
        out.push_back(c);
    }
    std::sort(out.begin(), out.end(), [](const Contribution& a, const Contribution& b) {
        if (a.ratio != b.ratio) return a.ratio > b.ratio;
        return static_cast<int>(a.category) < static_cast<int>(b.category);
    });
    return out;
}

} // namespace

struct UtilizationObservatory::Impl {
    Config cfg;
    std::shared_ptr<MonotonicClock> clock;
    CoordinatorEpoch epoch;
    ObservatoryGeneration generation;

    mutable std::mutex persist_mtx;   // taken before mtx: an older state never replaces a newer one
    mutable std::shared_mutex mtx;

    // Everything the history determines; a load replaces it as a whole.
    struct State {
        std::unordered_map<SourceId, SourceState> sources;
        std::unordered_map<DeviceId, DeviceAccum> devices;
        std::unordered_map<WorkloadId, WorkloadInfo> workloads;
        std::unordered_map<EvidenceId, EvidenceGeneration> evidence_gens;
        std::unordered_map<DeviceId, DeviceGeneration> device_gens;
        std::deque<Observation> history;
        std::uint64_t first_seq{0};   // of the oldest observation in the history
        std::unordered_set<ObservationId> dedup;
        std::deque<ObservationId> dedup_order;
    } st;
    bool historical_mode{false};   // set while a history is replayed; relaxes epoch/authority gating

    std::atomic<std::uint64_t> a_accepted{0};
    std::atomic<std::uint64_t> a_rejected{0};
    std::atomic<std::uint64_t> a_duplicates{0};
    std::atomic<std::uint64_t> a_stale{0};
    std::atomic<std::uint64_t> a_disconnects{0};
    std::atomic<std::uint64_t> a_reconnects{0};
    std::atomic<std::uint64_t> a_persist_errors{0};
    std::atomic<std::uint64_t> a_backend_errors{0};
    std::atomic<std::uint64_t> a_dropped{0};
    mutable std::atomic<std::uint64_t> next_snapshot{1};

    explicit Impl(Config c, std::shared_ptr<MonotonicClock> clk)
        : cfg(std::move(c)), clock(std::move(clk)),
          epoch(cfg.epoch), generation(cfg.generation) {}

    Tick now() const { return clock ? clock->now_tick() : Tick{0}; }

    Freshness eval_freshness(const SourceState& s, Tick now) const {
        if (!s.connected) return Freshness::RevalidationRequired;
        if (!s.heard) return Freshness::Unknown;
        // Evidence dated in the future ages from its arrival.
        const Tick last = std::min(s.info.last_observation, s.received);
        if (now >= last && (now - last) > cfg.expire_after_ns) return Freshness::Expired;
        if (now >= last && (now - last) > cfg.stale_after_ns) return Freshness::Stale;
        return Freshness::Current;
    }

    SourceHealth eval_health(const SourceState& s, Tick now) const {
        switch (eval_freshness(s, now)) {
            case Freshness::Current: return SourceHealth::Healthy;
            case Freshness::Stale:
            case Freshness::Expired: return SourceHealth::Stale;
            case Freshness::RevalidationRequired: return SourceHealth::Disconnected;
            case Freshness::Unknown:
            case Freshness::Historical: return SourceHealth::Unknown;
        }
        return SourceHealth::Unknown;
    }

    void remember_obs_id(ObservationId id) {
        if (st.dedup.size() >= cfg.dedup_capacity && !st.dedup_order.empty()) {
            ObservationId oldest = st.dedup_order.front();
            st.dedup_order.pop_front();
            st.dedup.erase(oldest);
        }
        st.dedup.insert(id);
        st.dedup_order.push_back(id);
    }
    bool seen_obs_id(ObservationId id) const { return st.dedup.count(id) != 0; }

    // Whether an incarnation may take over a known source: it is neither one that was
    // replaced before nor of an older generation.
    static bool may_succeed(const SourceState& s, SourceGeneration gen, WorkerBootId boot) {
        return gen >= s.info.generation && s.retired.count(boot) == 0;
    }
    static void take_over(SourceState& s, SourceGeneration gen, WorkerBootId boot) {
        if (s.info.boot != boot) s.retired.insert(s.info.boot);
        s.info.generation = gen;
        s.info.boot = boot;
        s.connected = true;
        s.heard = false;
    }

    // The oldest observation leaves the history, and with it what rests on it alone: a
    // later load comes to the same timeline and totals.
    void drop_oldest() {
        const Observation& o = st.history.front();
        const std::uint64_t seq = st.first_seq++;
        if (const auto d = st.devices.find(o.device); d != st.devices.end()) {
            d->second.events.erase(seq);
            d->second.useful_bands.erase(seq);
            if (is_begin_pair(o.type)) {
                const auto open = d->second.open.find(key_of(o));
                if (open != d->second.open.end() && open->second.seq == seq) d->second.open.erase(open);
            }
        }
        st.history.pop_front();
        a_dropped.fetch_add(1, std::memory_order_relaxed);
    }

    void apply(const Observation& obs, SourceState& src, std::uint64_t seq);
};

UtilizationObservatory::UtilizationObservatory() : UtilizationObservatory(Config{}) {}

UtilizationObservatory::UtilizationObservatory(Config cfg)
    : UtilizationObservatory(std::move(cfg), std::make_shared<SteadyClock>()) {}

UtilizationObservatory::UtilizationObservatory(Config cfg, std::shared_ptr<MonotonicClock> clock)
    : impl_(std::make_unique<Impl>(std::move(cfg), std::move(clock))), cfg_(impl_->cfg) {}

UtilizationObservatory::~UtilizationObservatory() = default;
UtilizationObservatory::UtilizationObservatory(UtilizationObservatory&&) noexcept = default;
UtilizationObservatory& UtilizationObservatory::operator=(UtilizationObservatory&&) noexcept = default;

CoordinatorEpoch UtilizationObservatory::epoch() const noexcept {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    return impl_->epoch;
}

void UtilizationObservatory::advance_epoch() {
    std::unique_lock<std::shared_mutex> lock(impl_->mtx);
    impl_->epoch = CoordinatorEpoch(impl_->epoch.value() + 1);
    impl_->cfg.epoch = impl_->epoch;
    // The authority domain has changed: every source has to establish itself again.
    for (auto& [id, s] : impl_->st.sources) { (void)id; s.connected = false; }
}

Status UtilizationObservatory::register_source(SourceInfo& info) {
    std::unique_lock<std::shared_mutex> lock(impl_->mtx);
    auto& I = *impl_;
    if (!info.id.valid()) return Status(StatusCode::InvalidInput, "invalid source id");
    auto it = I.st.sources.find(info.id);
    if (it == I.st.sources.end()) {
        if (I.st.sources.size() >= I.cfg.max_sources) return Status(StatusCode::ResourceExhausted, "too many sources");
        it = I.st.sources.emplace(info.id, SourceState{}).first;
        it->second.info = info;
        it->second.connected = true;
    } else {
        SourceState& s = it->second;
        if (info.generation != s.info.generation || info.boot != s.info.boot) {
            if (!Impl::may_succeed(s, info.generation, info.boot))
                return Status(StatusCode::StaleAuthority, "stale source generation or boot");
            if (!s.connected) I.a_reconnects.fetch_add(1, std::memory_order_relaxed);
            Impl::take_over(s, info.generation, info.boot);
        } else if (!s.connected) {
            return Status(StatusCode::SourceDisconnected, "a disconnected source needs a fresh boot or generation");
        }
        const SourceInfo before = s.info;
        s.info = info;
        s.info.last_observation = before.last_observation;
        s.info.last_successful_sample = before.last_successful_sample;
        s.info.last_wall = before.last_wall;
    }
    it->second.info.freshness = Freshness::Current;
    it->second.info.health = SourceHealth::Healthy;
    return Status::success();
}

Status UtilizationObservatory::mark_source_connected(SourceId id, Tick t) {
    std::unique_lock<std::shared_mutex> lock(impl_->mtx);
    auto it = impl_->st.sources.find(id);
    if (it == impl_->st.sources.end()) return Status(StatusCode::InvalidInput, "unknown source");
    SourceState& s = it->second;
    if (!s.connected) impl_->a_reconnects.fetch_add(1, std::memory_order_relaxed);
    s.connected = true;
    s.heard = true;
    s.received = impl_->now();
    s.info.last_observation = std::max(s.info.last_observation, t);
    return Status::success();
}

Status UtilizationObservatory::mark_source_disconnected(SourceId id, Tick) {
    // The loss of a source is not an observation of it: the last one stays on record.
    std::unique_lock<std::shared_mutex> lock(impl_->mtx);
    auto it = impl_->st.sources.find(id);
    if (it == impl_->st.sources.end()) return Status(StatusCode::InvalidInput, "unknown source");
    if (it->second.connected) impl_->a_disconnects.fetch_add(1, std::memory_order_relaxed);
    it->second.connected = false;
    return Status::success();
}

Status UtilizationObservatory::ingest(const Observation& obs) {
    std::unique_lock<std::shared_mutex> lock(impl_->mtx);
    return ingest_locked(obs);
}

Status UtilizationObservatory::ingest_locked(const Observation& obs) {
    auto& I = *impl_;
    auto& S = I.st;
    const bool live = !I.historical_mode;
    const auto refuse = [](std::atomic<std::uint64_t>& counter, StatusCode code, const char* why) {
        counter.fetch_add(1, std::memory_order_relaxed);
        return Status(code, why);
    };

    if (live && obs.coordinator_epoch != I.epoch) return refuse(I.a_stale, StatusCode::StaleAuthority, "old coordinator epoch");
    // Everything that refuses an observation comes first; it changes nothing: no source,
    // no authority, no generation and no observation id.
    if (obs.end < obs.begin || !defined_values(obs) || !std::isfinite(obs.ratio) || obs.ratio < 0.0 || obs.ratio > 1.0 ||
        !std::isfinite(obs.percent) || obs.percent < 0.0 || obs.percent > 100.0 ||
        (live && (!obs.id.valid() || !obs.source.valid())))
        return refuse(I.a_rejected, StatusCode::InvalidInput, "malformed observation");

    const auto srcIt = S.sources.find(obs.source);
    SourceState* src = srcIt == S.sources.end() ? nullptr : &srcIt->second;
    const bool same = src && obs.source_generation == src->info.generation && obs.worker_boot == src->info.boot;
    if (!src) {
        if (live && S.sources.size() >= I.cfg.max_sources) return refuse(I.a_rejected, StatusCode::ResourceExhausted, "too many sources");
    } else if (live && same && !src->connected) {
        ++src->rejected;
        return refuse(I.a_rejected, StatusCode::SourceDisconnected, "source disconnected");
    } else if (live && !same && (src->connected || !Impl::may_succeed(*src, obs.source_generation, obs.worker_boot))) {
        // A disconnected source (e.g. worker death / coordinator restart) may
        // re-establish authority with a fresh boot/generation, a connected one not.
        ++src->stale;
        return refuse(I.a_stale, StatusCode::StaleAuthority, "stale source generation or boot");
    }

    const auto stale_in = [](const auto& gens, const auto& key, const auto& gen) {
        const auto it = gens.find(key);
        return key.valid() && it != gens.end() && gen < it->second;
    };
    const auto wl = S.workloads.find(obs.workload);
    const char* stale = stale_in(S.device_gens, obs.device, obs.device_generation) ? "stale device generation"
                      : stale_in(S.evidence_gens, obs.evidence, obs.evidence_generation) ? "stale evidence generation"
                      : wl != S.workloads.end() && obs.workload_generation < wl->second.generation ? "stale workload generation" : nullptr;
    if (stale) {
        if (src) ++src->stale;
        return refuse(I.a_stale, StatusCode::StaleEvidence, stale);
    }
    if (I.seen_obs_id(obs.id)) {
        if (src) ++src->duplicates;
        return refuse(I.a_duplicates, StatusCode::DuplicateObservation, "duplicate observation id");
    }
    if (live && obs.device.valid()) {
        const auto d = S.devices.find(obs.device);
        if (d == S.devices.end() ? S.devices.size() >= I.cfg.max_devices
                                 : is_begin_pair(obs.type) && d->second.open.size() >= I.cfg.max_open_intervals && !d->second.open.count(key_of(obs)))
            return refuse(I.a_rejected, StatusCode::ResourceExhausted, "too many devices or open intervals");
    }

    // Accepted.
    if (!src) {
        src = &S.sources[obs.source];
        src->info.id = obs.source;
        src->info.generation = obs.source_generation;
        src->info.worker = obs.worker;
        src->info.boot = obs.worker_boot;
        src->info.host = obs.host;
        src->info.host_generation = obs.host_generation;
        src->info.backend = "unknown";
        src->connected = true;
    } else if (!same) {
        // In a replay the history decides, also where an incarnation came back.
        if (live) I.a_reconnects.fetch_add(1, std::memory_order_relaxed);
        Impl::take_over(*src, obs.source_generation, obs.worker_boot);
    }
    src->info.last_observation = src->heard ? std::max(src->info.last_observation, obs.begin) : obs.begin;
    src->heard = true;
    src->received = I.now();
    if (obs.wall_time != 0) src->info.last_wall = obs.wall_time;
    if (src->info.backend.empty()) src->info.backend = "unknown";
    if (obs.device.valid()) S.device_gens[obs.device] = obs.device_generation;
    if (obs.evidence.valid()) S.evidence_gens[obs.evidence] = obs.evidence_generation;
    if (obs.workload.valid()) {
        WorkloadInfo& w = S.workloads[obs.workload];
        w.generation = obs.workload_generation;
        if (obs.workload_state != WorkloadState::Unknown && w.state_at.take(obs.begin)) w.state = obs.workload_state;
    }
    I.remember_obs_id(obs.id);

    const std::uint64_t seq = S.first_seq + S.history.size();
    S.history.push_back(obs);
    if (obs.device.valid()) I.apply(obs, *src, seq);
    while (S.history.size() > I.cfg.max_observations) I.drop_oldest();

    ++src->accepted;
    I.a_accepted.fetch_add(1, std::memory_order_relaxed);
    return Status::success();
}

// What an accepted observation says about its device.
void UtilizationObservatory::Impl::apply(const Observation& obs, SourceState& src, std::uint64_t seq) {
    DeviceAccum& dev = st.devices[obs.device];
    // The first source of a device speaks for it until it is lost.
    const auto speaker = st.sources.find(dev.authoritative);
    if (speaker == st.sources.end() || !speaker->second.connected || obs.source == dev.authoritative) {
        dev.authoritative = obs.source;
        dev.authoritative_gen = obs.source_generation;
        dev.caps = src.info.capabilities;
    }
    dev.evidence_at.take(obs.begin);
    if (obs.device_state != DeviceState::Unknown && dev.state_at.take(obs.begin)) dev.physical = obs.device_state;

    if (is_begin_pair(obs.type)) {
        EventSpan e;
        e.span = Interval{obs.begin, obs.begin};
        e.type = obs.type;
        e.cat = stated_category(obs);
        e.src = obs.source; e.srcgen = obs.source_generation;
        e.wl = obs.workload; e.wlgen = obs.workload_generation;
        e.devgen = obs.device_generation;
        e.prov = obs.provenance;
        e.historical = historical_mode;
        e.obs = obs.id;
        e.bytes = obs.bytes;
        dev.open[key_of(obs)] = OpenEvent{seq, e, obs.worker_boot};
        return;
    }
    if (is_end_pair(obs.type)) {
        const auto it = dev.open.find(key_of(obs));
        const Tick end = std::max(obs.begin, obs.end);
        // An END closes what its own incarnation has begun before it, on the same
        // generation of the device. Anything else would invent an extent.
        if (it == dev.open.end() || it->second.boot != obs.worker_boot || it->second.event.srcgen != obs.source_generation ||
            it->second.event.devgen != obs.device_generation || end < it->second.event.span.begin) return;
        EventSpan e = it->second.event;
        e.span.end = end;
        if (const StateCategory stated = stated_category(obs); stated != StateCategory::Unknown) e.cat = stated;
        if (e.cat == StateCategory::Unknown) e.cat = default_category(e.type);
        e.historical = historical_mode;
        dev.events.emplace(it->second.seq, e);
        dev.open.erase(it);
        return;
    }
    switch (obs.type) {
        case ObservationType::DeviceSample:
            if (dev.samples.size() >= kMaxSamples) dev.samples.pop_front();
            dev.samples.push_back(SamplePoint{obs.begin, obs.percent, obs.wall_time, obs.provenance, obs.evidence_label});
            break;
        case ObservationType::MemorySample:
            if (obs.capacity_bytes > 0 && dev.memory_at.take(obs.begin)) {
                dev.cap.physical_bytes = obs.capacity_bytes;
                dev.cap.available_bytes = obs.bytes;
                dev.cap.allocated_bytes = obs.capacity_bytes - std::min(obs.bytes, obs.capacity_bytes);
            }
            break;
        case ObservationType::UsefulWorkSummary:
        case ObservationType::EfficiencySummary:
            if (obs.end > obs.begin) dev.useful_bands.emplace(seq, UsefulBand{obs.interval(), obs.ratio, obs.evidence_generation, obs.id});
            break;
        case ObservationType::CapacityPublished:
            if (dev.published_at.take(obs.begin)) {
                dev.cap.published_bytes = obs.capacity_bytes;
                dev.cap.physical_bytes = std::max(dev.cap.physical_bytes, obs.capacity_bytes);
            }
            break;
        case ObservationType::CapacityInvalidated:
            if (dev.published_at.take(obs.begin)) dev.cap.published_bytes = 0;
            break;
        case ObservationType::FragmentationObserved:
            if (dev.fragmentation_at.take(obs.begin)) {
                dev.cap.stranded_bytes = obs.bytes;
                dev.cap.fit_qualified_bytes = obs.capacity_bytes;
            }
            break;
        case ObservationType::FragmentationCleared:
            if (dev.fragmentation_at.take(obs.begin)) dev.cap.stranded_bytes = 0;
            break;
        default:
            break;   // on record in the history; nothing here is derived from it
    }
}

UtilizationVector UtilizationObservatory::device_window(DeviceId dev, Interval win) const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    auto dit = impl_->st.devices.find(dev);
    if (dit == impl_->st.devices.end()) {
        UtilizationVector v;
        v.window_span = win.duration();
        return v;
    }
    return compute_window(dit->second, win).v;
}

UtilizationGap UtilizationObservatory::gap(DeviceId dev, Interval win) const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    UtilizationGap g;
    g.device = dev;
    g.window_begin = win.begin;
    g.window_end = win.end;
    const Tick span = win.duration();
    if (span == 0) return g;
    const double s = static_cast<double>(span);
    const auto ratio = [s](Tick t) { return Ratio{static_cast<double>(t), s}; };
    auto dit = impl_->st.devices.find(dev);
    const Window w = dit == impl_->st.devices.end() ? Window{} : compute_window(dit->second, win);
    // UNKNOWN is the window not attributable to any categorized interval.
    g.unknown = ratio(span - w.known);
    if (w.known == 0 && w.v.compute_busy_time == 0) return g;  // no evidence -> the whole window is UNKNOWN
    g.headline_busy = ratio(w.v.compute_busy_time);
    if (w.useful_known) {
        g.useful_execution = ratio(w.v.useful_compute_time);
        g.non_useful_busy = ratio(w.non_useful_busy);
        g.overhead = ratio(w.v.necessary_overhead_time);
        g.gap_points = (g.headline_busy.value() - g.useful_execution.value()) * 100.0;
    }
    g.idle = ratio(w.v.compute_idle_time);
    g.reserved_idle = ratio(w.v.reserved_idle_time);
    g.stranded_capacity = ratio(w.v.stranded_capacity_time);
    g.contributors = contributors_of(w);
    return g;
}

UtilizationExplanation UtilizationObservatory::explain(DeviceId dev, Interval win) const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    UtilizationExplanation ex;
    ex.device = dev;
    ex.span = win;
    auto dit = impl_->st.devices.find(dev);
    if (dit == impl_->st.devices.end()) {
        ex.unknown_reasons.push_back("no evidence for device");
        return ex;
    }
    const auto& d = dit->second;
    Tick span = win.duration();
    if (span == 0) return ex;
    const double s = static_cast<double>(span);
    const Window w = compute_window(d, win);
    ex.headline_busy = static_cast<double>(w.v.compute_busy_time) / s;
    ex.useful_busy = static_cast<double>(w.v.useful_compute_time) / s;
    ex.non_useful_busy = static_cast<double>(w.non_useful_busy) / s;
    ex.necessary_overhead = static_cast<double>(w.v.necessary_overhead_time) / s;
    ex.unknown_busy = static_cast<double>(w.v.unknown_busy_time) / s;
    ex.idle = static_cast<double>(w.v.compute_idle_time) / s;
    ex.reserved_idle = static_cast<double>(w.v.reserved_idle_time) / s;
    ex.stranded_capacity = static_cast<double>(w.v.stranded_capacity_time) / s;
    ex.contributors = contributors_of(w);

    if (w.known == 0 && w.v.compute_busy_time == 0) ex.unknown_reasons.push_back("no evidence for this window");
    else if (!w.useful_known) {
        ex.unknown_reasons.push_back(
            "no Efficiency Ledger-compatible useful-work evidence; useful busy is UNKNOWN rather than zero");
    } else if (w.v.unknown_busy_time > 0) {
        ex.unknown_reasons.push_back("part of the busy time is not classified by any evidence");
    }
    if (d.samples.empty()) {
        ex.unknown_reasons.push_back(
            "no vendor percentile sample present; headline busy is reconstructed from execution intervals");
    }
    return ex;
}

DeviceSnapshot UtilizationObservatory::snapshot(DeviceId dev, Tick t) const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    DeviceSnapshot s;
    s.device = dev;
    s.at = t;
    auto dit = impl_->st.devices.find(dev);
    if (dit == impl_->st.devices.end()) {
        s.state = DeviceState::Unknown;
        s.freshness = Freshness::Unknown;
        return s;
    }
    const auto& d = dit->second;
    if (const auto gen = impl_->st.device_gens.find(dev); gen != impl_->st.device_gens.end()) s.generation = gen->second;
    s.id = SnapshotId(impl_->next_snapshot.fetch_add(1, std::memory_order_relaxed));
    s.state = d.physical;
    s.capacity = capacity_at(dev, t);
    s.source = d.authoritative;
    s.source_generation = d.authoritative_gen;
    // The latest sample up to t, whatever the order the samples arrived in.
    const SamplePoint* sample = nullptr;
    for (const SamplePoint& p : d.samples)
        if (p.at <= t && (!sample || p.at >= sample->at)) sample = &p;
    if (sample) {
        s.vendor_percent = sample->percent;
        s.vendor_percent_defined = true;
        s.wall_time = sample->wall;
        s.provenance = sample->prov;
        s.label = sample->label;
    }
    auto srcIt = impl_->st.sources.find(d.authoritative);
    if (srcIt != impl_->st.sources.end()) s.freshness = impl_->eval_freshness(srcIt->second, impl_->now());
    // Coherent: from a current source, and about the time asked for.
    const Tick evidence = d.evidence_at.at;
    s.consistent = s.freshness == Freshness::Current &&
                   (evidence > t ? evidence - t : t - evidence) <= impl_->cfg.stale_after_ns;
    return s;
}

WorkloadSnapshot UtilizationObservatory::workload(WorkloadId wl, Interval win) const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    WorkloadSnapshot ws;
    ws.workload = wl;
    if (const auto it = impl_->st.workloads.find(wl); it != impl_->st.workloads.end()) {
        ws.generation = it->second.generation;
        ws.state = it->second.state;
    }
    Intervals active, qwait, retry, transfer, residency, reservation, useful, nonuseful, blocked;
    for (const auto& kv : impl_->st.devices) {
        for (const auto& [seq, e] : kv.second.events) {
            (void)seq;
            if (e.wl != wl) continue;
            Interval x = intersect(e.span, win);
            switch (e.cat) {
                case StateCategory::UsefulExecution: useful.push_back(x); active.push_back(x); break;
                case StateCategory::NonUsefulExecution: nonuseful.push_back(x); active.push_back(x); break;
                case StateCategory::RetryExecution: retry.push_back(x); active.push_back(x); break;
                case StateCategory::NecessaryOverhead:
                case StateCategory::MemoryBound: active.push_back(x); break;
                case StateCategory::Unknown: if (e.type == ObservationType::ExecutionBegin) active.push_back(x); break;
                case StateCategory::TransferActive: transfer.push_back(x); break;
                case StateCategory::ResidencyIdle: residency.push_back(x); break;
                case StateCategory::ReservedIdle: reservation.push_back(x); break;
                case StateCategory::WaitingQueue: qwait.push_back(x); break;
                case StateCategory::WaitingDependency:
                case StateCategory::WaitingTransfer:
                case StateCategory::WaitingMemory:
                case StateCategory::WaitingRecovery:
                case StateCategory::AuthorityFenced: blocked.push_back(x); break;
                default: break;
            }
        }
    }
    ws.active_execution = union_duration(active);
    ws.queue_wait = union_duration(qwait);
    ws.blocked_time = union_duration(blocked);
    ws.useful_execution = union_duration(useful);
    ws.non_useful_execution = union_duration(nonuseful);
    ws.retry_time = union_duration(retry);
    ws.transfer_time = union_duration(transfer);
    ws.residency_held = union_duration(residency);
    ws.reservation_held = union_duration(reservation);
    return ws;
}

std::vector<TimelineEvent> UtilizationObservatory::timeline(Interval win) const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    const Tick now = impl_->now();
    std::vector<TimelineEvent> out;
    for (const auto& kv : impl_->st.devices) {
        for (const auto& [seq, e] : kv.second.events) {
            (void)seq;
            Interval x = intersect(e.span, win);
            if (x.duration() == 0 && !(win.contains(e.span.begin))) continue;
            TimelineEvent te;
            te.span = e.span;
            te.source = e.src;
            te.source_generation = e.srcgen;
            te.device = kv.first;
            te.device_generation = e.devgen;
            te.workload = e.wl;
            te.workload_generation = e.wlgen;
            te.state = e.cat;
            te.provenance = e.prov;
            const auto src = impl_->st.sources.find(e.src);
            te.freshness = e.historical ? Freshness::Historical
                         : src == impl_->st.sources.end() ? Freshness::Unknown : impl_->eval_freshness(src->second, now);
            te.observation = e.obs;
            out.push_back(te);
        }
    }
    std::sort(out.begin(), out.end(), [](const TimelineEvent& a, const TimelineEvent& b) {
        if (a.span.begin != b.span.begin) return a.span.begin < b.span.begin;
        if (a.device.value() != b.device.value()) return a.device.value() < b.device.value();
        if (a.source.value() != b.source.value()) return a.source.value() < b.source.value();
        return a.observation.value() < b.observation.value();
    });
    if (out.size() > impl_->cfg.max_events_per_query) out.resize(impl_->cfg.max_events_per_query);
    return out;
}

// The caller holds the lock.
CapacityState UtilizationObservatory::capacity_at(DeviceId dev, Tick t) const {
    const auto dit = impl_->st.devices.find(dev);
    if (dit == impl_->st.devices.end()) return CapacityState{};
    CapacityState c = dit->second.cap;
    // What is reserved and what is resident at t follows from the intervals that cover it.
    const auto hold = [&c](const EventSpan& e) {
        if (e.type == ObservationType::ReservationBegin) c.reserved_bytes = sat_add_u64(c.reserved_bytes, e.bytes);
        if (e.type == ObservationType::ResidencyBegin) c.resident_bytes = sat_add_u64(c.resident_bytes, e.bytes);
    };
    for (const auto& [seq, e] : dit->second.events) { (void)seq; if (e.span.contains(t)) hold(e); }
    for (const auto& [key, o] : dit->second.open) { (void)key; if (o.event.span.begin <= t) hold(o.event); }
    return c;
}

CapacityState UtilizationObservatory::capacity(DeviceId dev, Tick t) const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    return capacity_at(dev, t);
}

BackendCapabilities UtilizationObservatory::capabilities(DeviceId dev) const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    auto dit = impl_->st.devices.find(dev);
    if (dit == impl_->st.devices.end()) return BackendCapabilities{};
    return dit->second.caps;
}

SourceInfo UtilizationObservatory::source_health(SourceId id) const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    auto it = impl_->st.sources.find(id);
    if (it == impl_->st.sources.end()) return SourceInfo{};
    Tick now = impl_->now();
    SourceInfo info = it->second.info;
    info.health = impl_->eval_health(it->second, now);
    info.freshness = impl_->eval_freshness(it->second, now);
    return info;
}

std::vector<SourceInfo> UtilizationObservatory::all_sources() const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    std::vector<SourceInfo> out;
    Tick now = impl_->now();
    for (const auto& kv : impl_->st.sources) {
        SourceInfo info = kv.second.info;
        info.health = impl_->eval_health(kv.second, now);
        info.freshness = impl_->eval_freshness(kv.second, now);
        out.push_back(std::move(info));
    }
    std::sort(out.begin(), out.end(), [](const SourceInfo& a, const SourceInfo& b) {
        return a.id.value() < b.id.value();
    });
    return out;
}

std::vector<DeviceId> UtilizationObservatory::all_devices() const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    std::vector<DeviceId> out;
    for (const auto& kv : impl_->st.devices) out.push_back(kv.first);
    std::sort(out.begin(), out.end(), [](DeviceId a, DeviceId b) { return a.value() < b.value(); });
    return out;
}

UtilizationObservatory::ObservatoryHealth UtilizationObservatory::health() const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    ObservatoryHealth h;
    h.accepted = impl_->a_accepted.load(std::memory_order_relaxed);
    h.rejected = impl_->a_rejected.load(std::memory_order_relaxed);
    h.duplicates = impl_->a_duplicates.load(std::memory_order_relaxed);
    h.stale = impl_->a_stale.load(std::memory_order_relaxed);
    h.source_disconnects = impl_->a_disconnects.load(std::memory_order_relaxed);
    h.source_reconnects = impl_->a_reconnects.load(std::memory_order_relaxed);
    h.persistence_errors = impl_->a_persist_errors.load(std::memory_order_relaxed);
    h.backend_errors = impl_->a_backend_errors.load(std::memory_order_relaxed);
    h.dropped_bounds = impl_->a_dropped.load(std::memory_order_relaxed);
    h.source_count = impl_->st.sources.size();
    h.device_count = impl_->st.devices.size();
    return h;
}

namespace {
constexpr char kMagic[4] = {'U', 'O', 'B', 'F'};
void put_u32(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
}
void put_u64(std::vector<std::uint8_t>& buf, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) buf.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
}
struct HeaderReader {
    const std::vector<std::uint8_t>& bytes;
    std::size_t off{0};
    bool ok{true};
    std::uint64_t number(std::size_t n) {
        if (n > bytes.size() - off) { ok = false; return 0; }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < n; ++i) v |= static_cast<std::uint64_t>(bytes[off + i]) << (8 * i);
        off += n;
        return v;
    }
};
} // namespace

Status UtilizationObservatory::save(const std::string& path) const {
    std::lock_guard<std::mutex> persist(impl_->persist_mtx);
    std::vector<std::uint8_t> bytes(kMagic, kMagic + 4);
    {
        std::shared_lock<std::shared_mutex> lock(impl_->mtx);
        put_u32(bytes, 1u);                        // format version
        put_u64(bytes, impl_->epoch.value());
        put_u64(bytes, impl_->generation.value());
        put_u64(bytes, impl_->st.history.size());
        std::vector<std::uint8_t> enc;
        for (const auto& o : impl_->st.history) {
            enc.clear();
            encode_observation(enc, o);
            put_u32(bytes, static_cast<std::uint32_t>(enc.size()));
            bytes.insert(bytes.end(), enc.begin(), enc.end());
            put_u32(bytes, crc32c(enc.data(), enc.size()));
        }
    }
    if (const char* failed = state_file::save(path, bytes)) {
        impl_->a_persist_errors.fetch_add(1, std::memory_order_relaxed);
        return Status(StatusCode::PersistenceCorrupt, failed);
    }
    return Status::success();
}

Status UtilizationObservatory::load(const std::string& path) {
    const auto corrupt = [](const char* why) { return Status(StatusCode::PersistenceCorrupt, why); };
    std::ifstream f(path, std::ios::binary);
    if (!f) return corrupt("cannot open");
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    if (bytes.size() < 4 || !std::equal(kMagic, kMagic + 4, bytes.begin())) return corrupt("bad magic");
    HeaderReader r{bytes, 4};
    const std::uint64_t version = r.number(4);
    if (!r.ok) return corrupt("truncated header");
    if (version != 1u) return corrupt("unknown version");
    // Persisted epoch: the running epoch never falls below it, so advancing the
    // epoch after a restart moves past every epoch issued before (also across
    // repeated restarts).
    const std::uint64_t persisted_epoch = r.number(8);
    const std::uint64_t persisted_generation = r.number(8);
    const std::uint64_t count = r.number(8);
    std::vector<std::uint8_t> one;
    encode_observation(one, Observation{});   // every record has this length
    if (!r.ok || count > (bytes.size() - r.off) / (one.size() + 8)) return corrupt("bad count");

    // The history is replayed beside the current state and replaces it only when all of
    // it is good.
    Config cfg = cfg_;
    UtilizationObservatory fresh(cfg, impl_->clock);
    fresh.impl_->historical_mode = true;
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t len = r.number(4);
        if (!r.ok || len != one.size()) return corrupt("bad len");
        if (len + 4 > bytes.size() - r.off) return corrupt("truncated record");
        const std::uint8_t* p = bytes.data() + r.off;
        const std::uint32_t actual = crc32c(p, static_cast<std::size_t>(len));
        r.off += static_cast<std::size_t>(len);
        if (r.number(4) != actual) return corrupt("crc mismatch");
        Observation o;
        std::size_t used = 0;
        if (!decode_observation(p, static_cast<std::size_t>(len), used, o)) return corrupt("decode");
        if (Status s = fresh.ingest_locked(o); !s.ok()) return corrupt("the history does not replay");
    }
    if (r.off != bytes.size()) return corrupt("trailing garbage");

    std::unique_lock<std::shared_mutex> lock(impl_->mtx);
    auto& I = *impl_;
    I.st = std::move(fresh.impl_->st);
    I.a_accepted = count;
    I.a_dropped = fresh.impl_->a_dropped.load();
    for (auto* c : {&I.a_rejected, &I.a_duplicates, &I.a_stale, &I.a_disconnects, &I.a_reconnects, &I.a_persist_errors, &I.a_backend_errors})
        c->store(0, std::memory_order_relaxed);
    for (auto& [id, s] : I.st.sources) { (void)id; s.connected = false; s.heard = false; }
    I.epoch = std::max(I.epoch, CoordinatorEpoch(persisted_epoch));
    I.cfg.epoch = I.epoch;
    I.generation = std::max(I.generation, ObservatoryGeneration(persisted_generation));
    return Status::success();
}

std::uint64_t UtilizationObservatory::canonical_digest() const {
    std::shared_lock<std::shared_mutex> lock(impl_->mtx);
    std::vector<const Observation*> obs;
    obs.reserve(impl_->st.history.size());
    for (const auto& o : impl_->st.history) obs.push_back(&o);
    std::sort(obs.begin(), obs.end(), [](const Observation* a, const Observation* b) {
        if (a->begin != b->begin) return a->begin < b->begin;
        if (a->source.value() != b->source.value()) return a->source.value() < b->source.value();
        return a->id.value() < b->id.value();
    });
    Digest64 d;
    std::vector<std::uint8_t> enc;
    for (const Observation* o : obs) {
        Observation canonical = *o;
        canonical.wall_time = 0;   // presentation time, not evidence
        enc.clear();
        encode_observation(enc, canonical);
        d.put(enc.data(), enc.size());
    }
    return d.value();
}

ReplayResult UtilizationObservatory::replay(const std::string& path) const {
    ReplayResult res;
    res.persistence_path = path;
    UtilizationObservatory clone(cfg_);
    if (!clone.load(path).ok()) return res;
    res.observations_replayed = clone.health().accepted;
    for (const auto& [id, d] : clone.impl_->st.devices) { (void)id; res.intervals_reconstructed += d.events.size(); }
    res.digest_a = canonical_digest();
    res.digest_b = clone.canonical_digest();
    res.digests_equal = (res.digest_a == res.digest_b);
    return res;
}

} // namespace uo
