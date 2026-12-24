// Utilization Observatory : distributed proof runner (real OS processes + TCP).
//   uo_distributed_proof [directory of the executables]
// Starts a coordinator and workers, drives scenarios, and verifies via queries and by
// sending observations as a client. Every check waits for an answer, a line or the end of
// a process, never for a time. Copyright 2026 Summon Software Labs. Apache-2.0.
#include "process.hpp"
#include "protocol.hpp"
#include "uo/model.hpp"
#include "uo/observation.hpp"
#include "uo/time.hpp"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace uo;
using namespace uo::dist;
namespace fs = std::filesystem;

namespace {
int g_pass = 0, g_fail = 0;
void report(const char* name, bool ok) {
    std::printf("Scenario %s: %s\n", name, ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    ++(ok ? g_pass : g_fail);
}

std::string g_dir;
std::string exe(const char* name) {
#ifdef _WIN32
    return (fs::path(g_dir) / (std::string(name) + ".exe")).string();
#else
    return (fs::path(g_dir) / name).string();
#endif
}

struct CoordinatorProcess : Process {
    explicit CoordinatorProcess(const std::string& state) : Process(exe("uo_coordinator"), {"0", state}) {
        if (!parse_number(line("PORT "), port) || !parse_number(line("EPOCH "), epoch)) throw std::runtime_error("unexpected coordinator output");
    }
    std::uint16_t port{0};
    std::uint64_t epoch{0};
};
struct WorkerProcess : Process {
    WorkerProcess(std::uint16_t port, int id, int boot, const char* mode, bool stay)
        : Process(exe("uo_worker"), {std::to_string(port), std::to_string(id), std::to_string(boot), mode, stay ? "1" : "0"}) {}
    std::uint64_t done() { std::uint64_t n = 0; parse_number(line("DONE "), n); return n; }
};

Observation sample(std::uint64_t id, std::uint64_t epoch, std::uint64_t worker, std::uint64_t boot) {
    Observation o;
    o.id = ObservationId(id); o.coordinator_epoch = CoordinatorEpoch(epoch); o.type = ObservationType::DeviceSample;
    o.begin = SteadyClock().now_tick(); o.end = o.begin;
    o.source = SourceId(worker); o.source_generation = SourceGeneration(1);
    o.worker = WorkerId(worker); o.worker_boot = WorkerBootId(boot);
    o.device = DeviceId(1); o.device_generation = DeviceGeneration(1);
    o.percent = 10.0;
    return o;
}

void prove(const std::string& state) {
    auto coordinator = std::make_unique<CoordinatorProcess>(state);
    Client ctl(coordinator->port);
    report("coordinator up", ctl.query().accepted == 0);

    auto a = std::make_unique<WorkerProcess>(coordinator->port, 11, 111, "active", true);
    auto idle = std::make_unique<WorkerProcess>(coordinator->port, 22, 222, "idle", true);
    const std::uint64_t sent = a->done() + idle->done();
    SnapshotPayload s = ctl.query();
    report("A active+idle", sent == 41 && s.accepted == 41 && s.busy_ns == 20 * 500 && s.useful_ns == 20 * 500 && s.sources == 2 && s.connected_sources == 2);

    WorkerProcess retry(coordinator->port, 66, 666, "retry", false);
    const bool retried = retry.done() == 20 && retry.wait() == 0;
    s = ctl.query();
    report("B retry/useful gap", retried && s.retry_ns == 5 * 400 && s.useful_ns == 20 * 500 + 5 * 400 && s.busy_ns == s.useful_ns + s.retry_ns);

    // Nobody speaks without a hello, twice, or in the name of another.
    {
        Client other(coordinator->port);
        report("C needs a hello", other.send(sample(1, coordinator->epoch, 11, 111)) == StatusCode::StaleAuthority);
        report("C live boot refused", other.hello(11, 111) != StatusCode::Ok);
        report("C own identity", other.hello(77, 1) == StatusCode::Ok && other.hello(78, 1) != StatusCode::Ok);
        report("C foreign source refused", other.send(sample(2, other.epoch, 11, 111)) == StatusCode::StaleAuthority);
        report("C duplicate reject", other.send(sample(3, other.epoch, 77, 1)) == StatusCode::Ok && other.send(sample(3, other.epoch, 77, 1)) == StatusCode::DuplicateObservation);
        report("C worker cannot shut down", other.shutdown() != StatusCode::Ok);
    }

    // Kill worker 33 (real OS process death); a fresh boot takes over, the old one is over.
    auto c = std::make_unique<WorkerProcess>(coordinator->port, 33, 333, "active", true);
    c->done();
    c->kill();
    c = std::make_unique<WorkerProcess>(coordinator->port, 33, 444, "active", true);
    report("C fresh boot", c->done() == 40);
    {
        const std::uint64_t accepted = ctl.query().accepted;
        Client stale(coordinator->port);
        report("C worker-death stale-reject", stale.hello(33, 333) != StatusCode::Ok && stale.send(sample(4, stale.epoch, 33, 333)) == StatusCode::StaleAuthority);
        report("C nothing recorded", ctl.query().accepted == accepted);
        report("C old boot of a process", WorkerProcess(coordinator->port, 33, 333, "once", false).wait() == 3);
    }

    WorkerProcess reserved(coordinator->port, 44, 440, "reserved", false), stranded(coordinator->port, 55, 550, "stranded", false);
    report("D workers done", reserved.wait() == 0 && stranded.wait() == 0);
    s = ctl.query();
    report("D reserved distinct", s.reserved_ns == 5000 && s.busy_ns == 60 * 500 + 10 * 400);
    report("D stranded distinct", s.stranded_bytes == 12ull << 30);

    {
        Client bad(coordinator->port);
        bad.send_raw(std::vector<std::uint8_t>(64, 0x5A));
        bad.wait_for_end();
        report("F malformed frame", ctl.query().accepted == s.accepted);
    }

    // Coordinator restart: the history survives, nobody is current any more.
    coordinator->kill();
    report("E workers end", a->wait() == 0 && idle->wait() == 0 && c->wait() == 0);
    const std::uint64_t epoch = coordinator->epoch;
    coordinator = std::make_unique<CoordinatorProcess>(state);
    Client next(coordinator->port);
    const SnapshotPayload after = next.query();
    report("E epoch advances", coordinator->epoch == epoch + 1 && after.epoch == epoch + 1);
    report("E history survives", after.accepted == s.accepted && after.busy_ns == s.busy_ns && after.digest == s.digest && after.digest != 0);
    report("E revalidation required", after.sources == s.sources && after.connected_sources == 0);
    {
        Client back(coordinator->port);
        report("E old boot refused", back.hello(33, 444) != StatusCode::Ok);
        report("E fresh boot", back.hello(33, 445) == StatusCode::Ok && back.epoch == epoch + 1);
        report("E old-epoch reject", back.send(sample(5, epoch, 33, 445)) == StatusCode::StaleAuthority);
        report("E current epoch", back.send(sample(5, epoch + 1, 33, 445)) == StatusCode::Ok && next.query().connected_sources == 1);
    }
    report("shutdown", next.shutdown() == StatusCode::Ok && coordinator->wait() == 0);

    // A state that cannot be read is not started over.
    fs::resize_file(state, fs::file_size(state) - 1);
    const auto size = fs::file_size(state);
    Process broken(exe("uo_coordinator"), {"0", state});
    report("damaged state left alone", broken.wait() == 1 && fs::file_size(state) == size);
}
} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    char self[MAX_PATH + 1] = {};
    GetModuleFileNameA(nullptr, self, MAX_PATH);
#else
    const char* self = argv[0];
#endif
    g_dir = argc > 1 ? argv[1] : fs::absolute(self).parent_path().string();
    const std::string state = (fs::temp_directory_path() / ("uo_proof_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".uobs")).string();
    try {
        Network net;
        prove(state);
    } catch (const std::exception& e) {
        std::printf("%s\n", e.what());
        report("the proof ran to its end", false);
    }
    std::error_code ec;
    fs::remove(state, ec);
    std::printf("=== Distributed result: %d pass, %d fail ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
