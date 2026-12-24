#pragma once
// Utilization Observatory : framed TCP transport protocol.
// Frame = [version u32][total_length u32][crc32c u32][payload]. Version and length
// bounds are enforced; the CRC rejects corruption/truncation; trailing garbage and
// unknown version are rejected. Partial reads/writes are handled by the socket
// layer. Copyright 2026 Summon Software Labs. Apache-2.0.
#include "uo/observation.hpp"
#include "uo/status.hpp"
#include <charconv>
#include <cstdint>
#include <string>
#include <system_error>
#include <vector>

namespace uo {
namespace dist {

constexpr std::uint32_t kFrameVersion = 2;
constexpr std::uint32_t kMaxFrame = 16u * 1024u * 1024u;
constexpr std::uint32_t kHeaderSize = 12;

enum class MsgKind : std::uint8_t {
    Hello = 1,        // body: HelloPayload; a connection speaks for one worker
    Observation = 2,  // body: one encoded observation of that worker
    Query = 3,
    Snapshot = 4,     // body: SnapshotPayload
    Close = 5,
    HelloReply = 6,   // body: status u8, coordinator epoch u64
    Ack = 7,          // body: status u8; an accepted observation is durable
    Shutdown = 8,     // refused from a worker
};

struct HelloPayload {
    std::uint32_t worker_id{0};
    std::uint64_t boot_id{0};
    std::uint32_t source_generation{0};
};

// The totals of device 1 over everything on record.
struct SnapshotPayload {
    std::uint64_t accepted{0};
    std::uint64_t busy_ns{0};
    std::uint64_t useful_ns{0};
    std::uint64_t retry_ns{0};
    std::uint64_t reserved_ns{0};
    std::uint64_t stranded_bytes{0};
    std::uint64_t digest{0};
    std::uint64_t sources{0};
    std::uint64_t connected_sources{0};
    std::uint64_t epoch{0};
};

struct Frame {
    MsgKind kind{MsgKind::Close};
    std::vector<std::uint8_t> body;
};

enum class DecodeResult { Ok, Incomplete, Corrupt };

DecodeResult try_decode(const std::uint8_t* data, std::size_t n, std::size_t& consumed, Frame& out);
bool encode_frame(MsgKind kind, const std::vector<std::uint8_t>& payload, std::vector<std::uint8_t>& out);

void put_u32(std::vector<std::uint8_t>& b, std::uint32_t v);
void put_u64(std::vector<std::uint8_t>& b, std::uint64_t v);
// These throw std::runtime_error when the message is too short.
std::uint8_t get_u8(const std::vector<std::uint8_t>& b, std::size_t& off);
std::uint32_t get_u32(const std::vector<std::uint8_t>& b, std::size_t& off);
std::uint64_t get_u64(const std::vector<std::uint8_t>& b, std::size_t& off);

std::vector<std::uint8_t> encode(const HelloPayload& h);
std::vector<std::uint8_t> encode(const SnapshotPayload& s);
void decode(const std::vector<std::uint8_t>& b, HelloPayload& h);
void decode(const std::vector<std::uint8_t>& b, SnapshotPayload& s);

// The whole text must be a number the target holds.
template <typename T>
bool parse_number(const std::string& text, T& out) {
    const char* end = text.data() + text.size();
    const auto [stop, error] = std::from_chars(text.data(), end, out);
    return !text.empty() && error == std::errc() && stop == end;
}

using Socket = std::uintptr_t;
constexpr Socket kNoSocket = ~static_cast<Socket>(0);

struct Network {   // the socket library of the process
    Network();
    ~Network();
    Network(const Network&) = delete;
    Network& operator=(const Network&) = delete;
};
// Loopback only. kNoSocket on failure; no other process can share a listening port.
Socket listen_on(std::uint16_t port);
Socket accept_on(Socket listener);
Socket connect_to(std::uint16_t port);
std::uint16_t local_port(Socket s);
void close_socket(Socket s);

class FramedConnection {
public:
    explicit FramedConnection(Socket sock);
    ~FramedConnection();
    FramedConnection(const FramedConnection&) = delete;
    FramedConnection& operator=(const FramedConnection&) = delete;

    bool send_frame(MsgKind kind, const std::vector<std::uint8_t>& payload);
    bool send_raw(const std::vector<std::uint8_t>& bytes);
    bool recv_frame(Frame& out, bool& closed);
    // Ends a transfer another thread waits in; the socket stays open.
    void interrupt();

private:
    Socket sock_;
    std::vector<std::uint8_t> rbuf_;
};

// A client of the coordinator. Every call is answered; it throws std::runtime_error when
// the connection ends instead.
class Client {
public:
    explicit Client(std::uint16_t port);
    StatusCode hello(std::uint32_t worker, std::uint64_t boot, std::uint32_t generation = 1);
    StatusCode send(const Observation& o);
    SnapshotPayload query();
    StatusCode shutdown();
    bool send_raw(const std::vector<std::uint8_t>& bytes) { return conn_.send_raw(bytes); }
    void wait_for_end();
    std::uint64_t epoch{0};   // as the coordinator said in its answer to the hello

private:
    std::vector<std::uint8_t> call(MsgKind kind, const std::vector<std::uint8_t>& body, MsgKind answer);
    FramedConnection conn_;
};

} // namespace dist
} // namespace uo
