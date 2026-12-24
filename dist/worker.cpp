// Utilization Observatory : distributed worker (real OS process, TCP).
//   uo_worker <port> <worker_id> <boot_id> <active|idle|retry|reserved|stranded|once> <stay_alive>
// Sends Hello, learns the coordinator epoch, then publishes observations for a
// scenario and (optionally) stays connected so the coordinator can observe its
// death as a real source loss. Prints "READY epoch=n", then "DONE n" once n observations
// are accepted. Exit codes: 0 all accepted, 1 anything else, 3 the boot was refused.
// Copyright 2026 Summon Software Labs. Apache-2.0.
#include "protocol.hpp"
#include "uo/model.hpp"
#include "uo/observation.hpp"
#include "uo/time.hpp"
#include <cstdio>
#include <stdexcept>
#include <string>

using namespace uo;
using namespace uo::dist;

namespace {

class Worker {
public:
    Worker(std::uint16_t port, std::uint32_t id, std::uint64_t boot) : client_(port), id_(id), boot_(boot), t_(SteadyClock().now_tick()) {
        refused = client_.hello(id, boot);
    }
    std::uint64_t epoch() const { return client_.epoch; }
    std::uint64_t sent() const { return count_; }
    void wait_for_end() { client_.wait_for_end(); }

    void send(ObservationType type, Tick at, StateCategory cat, std::uint64_t bytes = 0, std::uint64_t capacity = 0) {
        Observation o;
        // Unique over all incarnations of all workers.
        o.id = ObservationId((std::uint64_t{id_} << 44) + (boot_ << 24) + ++count_);
        o.coordinator_epoch = CoordinatorEpoch(client_.epoch);
        o.type = type;
        o.begin = at; o.end = at;
        o.source = SourceId(id_); o.source_generation = SourceGeneration(1);
        o.worker = WorkerId(id_); o.worker_boot = WorkerBootId(boot_);
        o.device = DeviceId(1); o.device_generation = DeviceGeneration(1);
        o.state = cat;
        o.provenance = Provenance::Synthetic; o.evidence_label = EvidenceLabel::Synthetic;
        o.bytes = bytes; o.capacity_bytes = capacity;
        if (type == ObservationType::DeviceSample) o.percent = 5.0;
        if (const StatusCode c = client_.send(o); c != StatusCode::Ok) throw std::runtime_error(std::string("observation refused: ") + to_string(c));
    }
    void interval(ObservationType begin, ObservationType end, Tick length, StateCategory cat) {
        const Tick b = next();
        send(begin, b, cat);
        send(end, b + length, cat);
    }
    Tick next() { return t_ += 10000; }

    StatusCode refused{StatusCode::Ok};

private:
    Client client_;
    std::uint32_t id_;
    std::uint64_t boot_;
    std::uint64_t count_{0};
    Tick t_;
};

} // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 0;
    std::uint32_t id = 0;
    std::uint64_t boot = 0;
    const std::string mode = argc == 6 ? argv[4] : "", stay = argc == 6 ? argv[5] : "";
    const bool known = mode == "active" || mode == "idle" || mode == "retry" || mode == "reserved" || mode == "stranded" || mode == "once";
    if (!known || (stay != "0" && stay != "1") || !parse_number(argv[1], port) || !parse_number(argv[2], id) || id == 0 || !parse_number(argv[3], boot) || boot == 0) {
        std::fprintf(stderr, "usage: uo_worker <port> <worker_id> <boot_id> <active|idle|retry|reserved|stranded|once> <0|1>\n");
        return 1;
    }
    try {
        Network net;
        Worker w(port, id, boot);
        if (w.refused != StatusCode::Ok) { std::printf("REFUSED %s\n", to_string(w.refused)); return 3; }
        std::printf("READY epoch=%llu\n", static_cast<unsigned long long>(w.epoch()));
        std::fflush(stdout);
        const auto execute = [&w](int times, Tick length, StateCategory cat) {
            for (int i = 0; i < times; ++i) w.interval(ObservationType::ExecutionBegin, ObservationType::ExecutionEnd, length, cat);
        };
        if (mode == "active") execute(20, 500, StateCategory::UsefulExecution);
        else if (mode == "once") execute(1, 1000, StateCategory::UsefulExecution);
        else if (mode == "idle") w.send(ObservationType::DeviceSample, w.next(), StateCategory::Unknown);
        else if (mode == "retry") { execute(5, 400, StateCategory::RetryExecution); execute(5, 400, StateCategory::UsefulExecution); }
        else if (mode == "reserved") w.interval(ObservationType::ReservationBegin, ObservationType::ReservationEnd, 5000, StateCategory::ReservedIdle);
        else w.send(ObservationType::FragmentationObserved, w.next(), StateCategory::FragmentationStranded, 12ull << 30, 32607ull << 20);
        std::printf("DONE %llu\n", static_cast<unsigned long long>(w.sent()));
        std::fflush(stdout);
        if (stay == "1") w.wait_for_end();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "worker: %s\n", e.what());
        return 1;
    }
}
