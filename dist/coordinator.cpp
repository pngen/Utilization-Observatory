// Utilization Observatory : distributed coordinator (real OS process, TCP).
//   uo_coordinator <port> <persist_path>
// Thread-per-connection so multiple workers and query clients are served
// concurrently. Prints "PORT n" once it listens (port 0 takes a free one) and "EPOCH n".
// It goes on from the persisted history under the next epoch, which is durable before
// the first connection is served; a file that cannot be read is left alone and ends the
// start. Ends on a shutdown message. Copyright 2026 Summon Software Labs. Apache-2.0.
#include "protocol.hpp"
#include "uo/codec.hpp"
#include "uo/observatory.hpp"
#include "uo/source.hpp"
#include "uo/view.hpp"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace uo;
using namespace uo::dist;

namespace {

class Coordinator {
public:
    explicit Coordinator(std::string persist) : persist_(std::move(persist)) {}

    Status begin() {
        if (std::filesystem::exists(persist_))
            if (Status s = obs_.load(persist_); !s.ok()) return s;
        obs_.advance_epoch();
        return obs_.save(persist_);
    }

    int run(Socket listener) {
        port_ = local_port(listener);
        std::printf("PORT %u\nEPOCH %llu\n", static_cast<unsigned>(port_), static_cast<unsigned long long>(obs_.epoch().value()));
        std::fflush(stdout);
        while (!stopping()) {
            const Socket c = accept_on(listener);
            reap();
            if (c == kNoSocket) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }
            std::lock_guard<std::mutex> lk(mtx_);
            sessions_.push_back(std::make_unique<Session>(c));
            Session* s = sessions_.back().get();
            s->thread = std::thread([this, s] { serve(*s); });
        }
        close_socket(listener);
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto& s : sessions_) if (!s->ended) s->conn.interrupt();
        }
        for (auto& s : sessions_) s->thread.join();
        return obs_.save(persist_).ok() ? 0 : 1;
    }

private:
    // One connection. A worker says who it is once, and speaks for nobody else.
    struct Session {
        explicit Session(Socket s) : conn(s) {}
        FramedConnection conn;
        std::thread thread;
        bool ended{false};        // under mtx_
        bool registered{false};
        SourceInfo source;
    };

    bool stopping() { std::lock_guard<std::mutex> lk(mtx_); return stop_; }
    void reap() {
        std::list<std::unique_ptr<Session>> ended;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto it = sessions_.begin(); it != sessions_.end();) {
                const auto at = it++;
                if ((*at)->ended) ended.splice(ended.end(), sessions_, at);
            }
        }
        for (auto& s : ended) s->thread.join();
    }

    void serve(Session& s) {
        Frame f;
        bool closed = false;
        try {
            // A malformed frame or message ends the connection: nothing after it can be trusted.
            while (s.conn.recv_frame(f, closed) && handle(s, f)) {}
        } catch (const std::exception& e) {
            std::fprintf(stderr, "coordinator: %s\n", e.what());
        }
        std::lock_guard<std::mutex> lk(mtx_);
        // The end of an old connection says nothing about a later incarnation.
        if (s.registered && obs_.source_health(s.source.id).boot == s.source.boot) (void)obs_.mark_source_disconnected(s.source.id, 0);
        s.conn.interrupt();
        s.ended = true;
    }

    static bool answer(Session& s, StatusCode code) { return s.conn.send_frame(MsgKind::Ack, {static_cast<std::uint8_t>(code)}); }

    // False when the connection ends with this message.
    bool handle(Session& s, const Frame& f) {
        switch (f.kind) {
            case MsgKind::Hello: {
                HelloPayload h;
                decode(f.body, h);
                std::lock_guard<std::mutex> lk(mtx_);
                StatusCode code = StatusCode::InvalidInput;
                if (!s.registered && h.worker_id != 0 && h.boot_id != 0) {
                    SourceInfo si;
                    si.id = SourceId(h.worker_id);
                    si.generation = SourceGeneration(h.source_generation);
                    si.worker = WorkerId(h.worker_id);
                    si.boot = WorkerBootId(h.boot_id);
                    si.name = "worker-" + std::to_string(h.worker_id);
                    si.backend = "tcp";
                    const SourceInfo known = obs_.source_health(si.id);
                    // A boot that is on record already belongs to another connection.
                    code = known.id.valid() && known.boot == si.boot ? StatusCode::StaleAuthority : obs_.register_source(si).code();
                    if (code == StatusCode::Ok) { s.registered = true; s.source = si; }
                }
                std::vector<std::uint8_t> reply{static_cast<std::uint8_t>(code)};
                put_u64(reply, obs_.epoch().value());
                return s.conn.send_frame(MsgKind::HelloReply, reply);
            }
            case MsgKind::Observation: {
                Observation o;
                std::size_t off = 0;
                if (!decode_observation(f.body.data(), f.body.size(), off, o)) throw std::runtime_error("malformed observation");
                if (!s.registered || o.source != s.source.id || o.worker != s.source.worker || o.worker_boot != s.source.boot)
                    return answer(s, StatusCode::StaleAuthority);
                const Status st = obs_.ingest(o);
                if (!st.ok()) return answer(s, st.code());
                // Durable before anybody hears that it is accepted.
                return answer(s, obs_.save(persist_).ok() ? StatusCode::Ok : StatusCode::UnknownState);
            }
            case MsgKind::Query: {
                const auto v = obs_.device_window(DeviceId(1), Interval{0, std::numeric_limits<Tick>::max()});
                SnapshotPayload p;
                p.accepted = obs_.health().accepted;
                p.busy_ns = v.compute_busy_time;
                p.useful_ns = v.useful_compute_time;
                p.retry_ns = v.retry_time;
                p.reserved_ns = v.reserved_idle_time;
                p.stranded_bytes = obs_.capacity(DeviceId(1), 0).stranded_bytes;
                p.digest = obs_.canonical_digest();
                for (const SourceInfo& si : obs_.all_sources()) {
                    ++p.sources;
                    if (si.freshness != Freshness::RevalidationRequired) ++p.connected_sources;
                }
                p.epoch = obs_.epoch().value();
                return s.conn.send_frame(MsgKind::Snapshot, encode(p));
            }
            case MsgKind::Shutdown: {
                if (s.registered) return answer(s, StatusCode::InvalidInput);   // workers do not end the coordinator
                { std::lock_guard<std::mutex> lk(mtx_); stop_ = true; }
                answer(s, StatusCode::Ok);
                close_socket(connect_to(port_));   // the accept loop sees the stop
                return false;
            }
            case MsgKind::Close: return false;
            default: throw std::runtime_error("unexpected message");
        }
    }

    UtilizationObservatory obs_;
    std::string persist_;
    std::uint16_t port_{0};
    std::mutex mtx_;
    bool stop_{false};
    std::list<std::unique_ptr<Session>> sessions_;
};

} // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 0;
    if (argc != 3 || !parse_number(argv[1], port)) { std::fprintf(stderr, "usage: uo_coordinator <port> <persist_path>\n"); return 1; }
    try {
        Network net;
        const Socket listener = listen_on(port);
        if (listener == kNoSocket) { std::fprintf(stderr, "coordinator: bind failed\n"); return 1; }
        Coordinator c(argv[2]);
        if (const Status s = c.begin(); !s.ok()) {
            std::fprintf(stderr, "coordinator: cannot start from the state: %s\n", s.message().c_str());
            return 1;
        }
        return c.run(listener);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "coordinator: %s\n", e.what());
        return 1;
    }
}
