// Utilization Observatory : real RTX 5090 / CUDA / NVML proof (paths A-F).
// Exit codes: 0 pass, 1 fail, 2 no accelerator. Copyright 2026 Summon Software Labs. Apache-2.0.
#include "uo/observatory.hpp"
#include "uo/source.hpp"
#include "uo/time.hpp"
#include "uo/view.hpp"
#include "nvml_util.hpp"

#include <algorithm>
#include <cstdio>
#include <vector>

extern "C" int uo_cuda_device_count();
extern "C" const char* uo_cuda_device_name(int index);
extern "C" bool uo_cuda_alloc(void** ptr, size_t bytes);
extern "C" bool uo_cuda_free(void* ptr);
extern "C" size_t uo_cuda_held_bytes();
extern "C" bool uo_cuda_sync();
extern "C" bool uo_cuda_fill(void* ptr, int value, size_t bytes);
extern "C" bool uo_cuda_holds(const void* ptr, int value, size_t bytes);
extern "C" double uo_cuda_run_busy_ms(int ms);
extern "C" double uo_cuda_useful_work(int ms, float* host_out, size_t n);
extern "C" double uo_cuda_measure_h2d(size_t bytes, void* device, const void* host);
extern "C" double uo_cuda_measure_d2h(size_t bytes, void* host, const void* device);
extern "C" bool uo_cuda_parity(const float* buf, size_t n);
extern "C" const char* uo_cuda_last_error();

using namespace uo;

namespace {
SteadyClock g_clock;
UtilizationObservatory g_obs;
std::uint64_t g_next = 1;
bool g_accepted = true;
int g_pass = 0, g_fail = 0;

void report(const char* path, bool ok) {
    std::printf("Path %-2s: %s\n", path, ok ? "PASS" : "FAIL");
    if (!ok) std::printf("  last CUDA error: %s\n", uo_cuda_last_error());
    ++(ok ? g_pass : g_fail);
}

Observation make_obs(ObservationType type, Tick at, StateCategory cat) {
    Observation o;
    o.id = ObservationId(g_next++);
    o.coordinator_epoch = CoordinatorEpoch(1);
    o.type = type;
    o.begin = at; o.end = at;
    o.source = SourceId(1); o.source_generation = SourceGeneration(1);
    o.worker = WorkerId(1); o.worker_boot = WorkerBootId(1);
    o.device = DeviceId(1); o.device_generation = DeviceGeneration(1);
    o.state = cat;
    const bool derived = cat == StateCategory::FragmentationStranded;
    o.provenance = derived ? Provenance::Derived : Provenance::Measured;
    o.evidence_label = derived ? EvidenceLabel::Derived : EvidenceLabel::Real;
    return o;
}
void record(const Observation& o) { g_accepted = g_obs.ingest(o).ok() && g_accepted; }
Tick interval(ObservationType begin, ObservationType end, Tick b, Tick e, StateCategory cat, std::uint64_t bytes = 0) {
    Observation o = make_obs(begin, b, cat);
    o.bytes = bytes;
    record(o);
    record(make_obs(end, e, cat));
    return e - b;
}
Tick execution(Tick b, Tick e, StateCategory cat) { return interval(ObservationType::ExecutionBegin, ObservationType::ExecutionEnd, b, e, cat); }

NvmlDeviceInfo sample_nvml(Tick t) {
    NvmlDeviceInfo info;
    if (!nvml_sample_device(0, info)) return info;
    if (info.supported) {
        Observation s = make_obs(ObservationType::DeviceSample, t, StateCategory::Unknown);
        s.semantics = SampleSemantics::AveragedPriorInterval;
        s.percent = static_cast<double>(info.compute_util_percent);
        record(s);
    }
    if (info.memory_supported) {
        Observation m = make_obs(ObservationType::MemorySample, t, StateCategory::Unknown);
        m.bytes = info.memory_free_bytes;
        m.capacity_bytes = info.memory_total_bytes;
        record(m);
    }
    return info;
}
} // namespace

int main() {
    std::printf("=== Utilization Observatory CUDA/NVML proof ===\n");
    int nvml_dev = 0;
    const bool nvml = nvml_init() && nvml_device_count(nvml_dev);
    const int cuda_dev = uo_cuda_device_count();
    std::printf("NVML devices: %d, CUDA devices: %d\n", nvml_dev, cuda_dev);
    if (!nvml || nvml_dev < 1 || cuda_dev < 1) {
        std::printf("SKIP: no accelerator present; proof cannot run on this host.\n");
        nvml_shutdown();
        return 2;
    }
    std::printf("Device 0: %s\n", uo_cuda_device_name(0));

    SourceInfo si;
    si.id = SourceId(1); si.generation = SourceGeneration(1);
    si.worker = WorkerId(1); si.boot = WorkerBootId(1);
    si.name = "rtx5090-nvml";
    si.backend = "nvml+cuda";
    si.capabilities.device_identity = true;
    si.capabilities.compute_utilization = true;
    si.capabilities.memory_bytes = true;
    si.capabilities.memory_utilization = true;
    g_accepted = g_obs.register_source(si).ok();

    // What was measured; the observatory has to come to the same totals.
    Tick useful = 0, non_useful = 0, retried = 0, transferred = 0, resident = 0;
    const Tick start = g_clock.now_tick();
    const size_t n = 8ull * 1024 * 1024;
    std::vector<float> host(n);

    // Path A: useful busy work (allocate, H2D, kernel, sync, D2H, CPU parity).
    {
        const Tick b = g_clock.now_tick();
        const double ms = uo_cuda_useful_work(200, host.data(), n);
        const Tick e = g_clock.now_tick();
        const bool parity = ms > 0.0 && uo_cuda_parity(host.data(), n);
        if (parity) useful += execution(b, e, StateCategory::UsefulExecution);
        sample_nvml(e);
        std::printf("  A useful work %.1f ms device-active, CPU parity %s\n", ms, parity ? "OK" : "MISMATCH");
        report("A useful busy", parity);
    }

    // Path B: busy but non-useful (attempt rejected/cancelled before publication).
    {
        const Tick b = g_clock.now_tick();
        const double ms = uo_cuda_run_busy_ms(150);
        const Tick e = g_clock.now_tick();
        if (ms > 0.0) non_useful += execution(b, e, StateCategory::NonUsefulExecution);
        sample_nvml(e);
        std::printf("  B physical busy %.1f ms, classified NON-USEFUL\n", ms);
        report("B non-useful", ms > 0.0);
    }

    // Path C: transfer-heavy (H2D + D2H), events timed; what comes back is what was sent.
    {
        const size_t bytes = 256ull * 1024 * 1024;
        std::vector<float> out(bytes / sizeof(float)), back(bytes / sizeof(float), -1.0f);
        for (size_t i = 0; i < out.size(); ++i) out[i] = static_cast<float>(i % 65521);
        void* d = nullptr;
        bool ok = uo_cuda_alloc(&d, bytes);
        const Tick b = g_clock.now_tick();
        const double h2d = ok ? uo_cuda_measure_h2d(bytes, d, out.data()) : -1.0;
        const double d2h = ok ? uo_cuda_measure_d2h(bytes, back.data(), d) : -1.0;
        const Tick e = g_clock.now_tick();
        ok = ok && h2d > 0.0 && d2h > 0.0 && out == back;
        if (ok) transferred += interval(ObservationType::TransferBegin, ObservationType::TransferEnd, b, e, StateCategory::TransferActive, 2 * bytes);
        ok = (!d || uo_cuda_free(d)) && ok;
        std::printf("  C H2D %.1f ms, D2H %.1f ms (transfer-active).\n", h2d, d2h);
        report("C transfer", ok);
    }

    // Path D: idle residency (hold VRAM without kernels).
    {
        const size_t bytes = 1ull << 30;
        void* buf = nullptr;
        const Tick b = g_clock.now_tick();
        bool ok = uo_cuda_alloc(&buf, bytes) && uo_cuda_fill(buf, 0x5A, bytes) && uo_cuda_sync();
        Observation begin = make_obs(ObservationType::ResidencyBegin, b, StateCategory::ResidencyIdle);
        begin.residency = ResidencyId(1);
        begin.bytes = bytes;
        record(begin);
        const NvmlDeviceInfo info = sample_nvml(g_clock.now_tick());
        const Tick held = g_clock.now_tick();
        const bool seen = g_obs.capacity(DeviceId(1), held).resident_bytes == bytes;
        ok = ok && seen && uo_cuda_holds(buf, 0x5A, bytes);
        const Tick e = g_clock.now_tick();
        Observation end = make_obs(ObservationType::ResidencyEnd, e, StateCategory::ResidencyIdle);
        end.residency = ResidencyId(1);
        record(end);
        resident += e - b;
        ok = (!buf || uo_cuda_free(buf)) && ok;
        std::printf("  D 1 GiB resident and intact, device free=%.1f MiB, compute util=%d%%\n",
                    static_cast<double>(info.memory_free_bytes) / 1048576.0, info.compute_util_percent);
        report("D idle residency", ok);
    }

    // Path E: retry storm -> attempt 1 fails (retry), attempt 2 succeeds (useful).
    {
        const Tick b1 = g_clock.now_tick();
        const double ms1 = uo_cuda_run_busy_ms(100);
        const Tick e1 = g_clock.now_tick();
        if (ms1 > 0.0) retried += execution(b1, e1, StateCategory::RetryExecution);
        const Tick b2 = g_clock.now_tick();
        const double ms2 = uo_cuda_useful_work(100, host.data(), n);
        const Tick e2 = g_clock.now_tick();
        const bool ok = ms1 > 0.0 && ms2 > 0.0 && uo_cuda_parity(host.data(), n);
        if (ok) useful += execution(b2, e2, StateCategory::UsefulExecution);
        std::printf("  E retry %.1f ms (fail) then useful %.1f ms (success)\n", ms1, ms2);
        report("E retry gap", ok);
    }

    // Path F: fragmentation derived from real allocation geometry. Eight blocks fill an
    // arena of real device memory; every second one is given back. Half of the arena is
    // free, and still nothing larger than one block fits.
    {
        const size_t block = 32ull << 20, blocks = 8;
        char* arena = nullptr;
        bool ok = uo_cuda_alloc(reinterpret_cast<void**>(&arena), blocks * block);
        std::vector<bool> used(blocks, true);
        for (size_t i = 0; ok && i < blocks; ++i) ok = uo_cuda_fill(arena + i * block, static_cast<int>(i + 1), block);
        for (size_t i = 0; i < blocks; i += 2) used[i] = false;
        size_t free_bytes = 0, largest = 0, run = 0;
        for (size_t i = 0; i < blocks; ++i) {
            if (used[i]) { run = 0; ok = ok && uo_cuda_holds(arena + i * block, static_cast<int>(i + 1), block); continue; }
            free_bytes += block;
            run += block;
            largest = std::max(largest, run);
        }
        const std::uint64_t stranded = free_bytes - largest;
        Observation frag = make_obs(ObservationType::FragmentationObserved, g_clock.now_tick(), StateCategory::FragmentationStranded);
        frag.bytes = stranded;
        frag.capacity_bytes = largest;
        record(frag);
        const CapacityState c = g_obs.capacity(DeviceId(1), g_clock.now_tick());
        ok = ok && largest == block && c.stranded_bytes == (blocks / 2 - 1) * block && c.fit_qualified_bytes == block;
        ok = (!arena || uo_cuda_free(arena)) && ok;
        std::printf("  F arena %llu MiB: free=%llu MiB, largest_fit=%llu MiB, stranded(derived)=%llu MiB\n", static_cast<unsigned long long>((blocks * block) >> 20),
                    static_cast<unsigned long long>(free_bytes >> 20), static_cast<unsigned long long>(largest >> 20), static_cast<unsigned long long>(stranded >> 20));
        report("F fragmentation", ok);
    }

    // What the proof allocated is given back; other programs share the device.
    report("memory returned", uo_cuda_held_bytes() == 0);

    const Interval all{start, g_clock.now_tick()};
    const auto v = g_obs.device_window(DeviceId(1), all);
    const auto g = g_obs.gap(DeviceId(1), all);
    std::printf("Reconstructed busy=%llu ns, useful=%llu ns, transfer=%llu ns, residency=%llu ns, gap=%.1f points\n",
                static_cast<unsigned long long>(v.compute_busy_time), static_cast<unsigned long long>(v.useful_compute_time),
                static_cast<unsigned long long>(v.transfer_active_time), static_cast<unsigned long long>(v.residency_idle_time), g.gap_points);
    report("reconstruction", g_accepted && v.useful_compute_time == useful && v.non_useful_compute_time == non_useful && v.retry_time == retried &&
                             v.compute_busy_time == useful + non_useful + retried && v.transfer_active_time == transferred &&
                             v.residency_idle_time == resident && g.gap_points > 0.0);
    std::printf("=== Result: %d pass, %d fail ===\n", g_pass, g_fail);
    std::fflush(stdout);
    nvml_shutdown();
    return g_fail == 0 ? 0 : 1;
}
