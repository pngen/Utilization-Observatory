#include "protocol.hpp"
#include "uo/codec.hpp"
#include "uo/crc.hpp"
#include <algorithm>
#include <stdexcept>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace uo {
namespace dist {

void put_u32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
}
void put_u64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
}
static std::uint64_t get(const std::uint8_t* data, std::size_t size, std::size_t& off, std::size_t n) {
    if (off > size || n > size - off) throw std::runtime_error("truncated message");
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < n; ++i) v |= static_cast<std::uint64_t>(data[off + i]) << (8 * i);
    off += n;
    return v;
}
std::uint8_t get_u8(const std::vector<std::uint8_t>& b, std::size_t& off) { return static_cast<std::uint8_t>(get(b.data(), b.size(), off, 1)); }
std::uint32_t get_u32(const std::vector<std::uint8_t>& b, std::size_t& off) { return static_cast<std::uint32_t>(get(b.data(), b.size(), off, 4)); }
std::uint64_t get_u64(const std::vector<std::uint8_t>& b, std::size_t& off) { return get(b.data(), b.size(), off, 8); }

std::vector<std::uint8_t> encode(const HelloPayload& h) {
    std::vector<std::uint8_t> b;
    put_u32(b, h.worker_id); put_u64(b, h.boot_id); put_u32(b, h.source_generation);
    return b;
}
void decode(const std::vector<std::uint8_t>& b, HelloPayload& h) {
    std::size_t off = 0;
    h.worker_id = get_u32(b, off); h.boot_id = get_u64(b, off); h.source_generation = get_u32(b, off);
    if (off != b.size()) throw std::runtime_error("malformed message");
}
std::vector<std::uint8_t> encode(const SnapshotPayload& s) {
    std::vector<std::uint8_t> b;
    for (std::uint64_t v : {s.accepted, s.busy_ns, s.useful_ns, s.retry_ns, s.reserved_ns, s.stranded_bytes, s.digest, s.sources, s.connected_sources, s.epoch}) put_u64(b, v);
    return b;
}
void decode(const std::vector<std::uint8_t>& b, SnapshotPayload& s) {
    std::size_t off = 0;
    for (std::uint64_t* v : {&s.accepted, &s.busy_ns, &s.useful_ns, &s.retry_ns, &s.reserved_ns, &s.stranded_bytes, &s.digest, &s.sources, &s.connected_sources, &s.epoch}) *v = get_u64(b, off);
    if (off != b.size()) throw std::runtime_error("malformed message");
}

bool encode_frame(MsgKind kind, const std::vector<std::uint8_t>& payload, std::vector<std::uint8_t>& out) {
    std::vector<std::uint8_t> full;
    full.push_back(static_cast<std::uint8_t>(kind));
    full.insert(full.end(), payload.begin(), payload.end());
    if (full.size() > kMaxFrame - kHeaderSize) return false;
    out.clear();
    put_u32(out, kFrameVersion);
    put_u32(out, static_cast<std::uint32_t>(full.size()));
    put_u32(out, crc32c(full.data(), full.size()));
    out.insert(out.end(), full.begin(), full.end());
    return true;
}

DecodeResult try_decode(const std::uint8_t* data, std::size_t n, std::size_t& consumed, Frame& out) {
    consumed = 0;
    if (n < kHeaderSize) return DecodeResult::Incomplete;
    std::size_t off = 0;
    const auto version = static_cast<std::uint32_t>(get(data, n, off, 4));
    const auto length = static_cast<std::uint32_t>(get(data, n, off, 4));
    const auto crc = static_cast<std::uint32_t>(get(data, n, off, 4));
    if (version != kFrameVersion) return DecodeResult::Corrupt;   // unknown version
    if (length < 1 || length > kMaxFrame) return DecodeResult::Corrupt;   // malformed (no kind byte) or oversize
    if (n < kHeaderSize + length) return DecodeResult::Incomplete;
    const std::uint8_t* payload = data + kHeaderSize;
    if (crc32c(payload, length) != crc) return DecodeResult::Corrupt;   // checksum
    if (payload[0] < static_cast<std::uint8_t>(MsgKind::Hello) || payload[0] > static_cast<std::uint8_t>(MsgKind::Shutdown)) return DecodeResult::Corrupt;
    out.kind = static_cast<MsgKind>(payload[0]);
    out.body.assign(payload + 1, payload + length);
    consumed = kHeaderSize + length;
    return DecodeResult::Ok;
}

#ifdef _WIN32
using Native = SOCKET;
using Length = int;
Network::Network() { WSADATA w; if (WSAStartup(MAKEWORD(2, 2), &w) != 0) throw std::runtime_error("no winsock"); }
Network::~Network() { WSACleanup(); }
void close_socket(Socket s) { if (s != kNoSocket) ::closesocket(static_cast<Native>(s)); }
static bool interrupted() { return false; }
#else
using Native = int;
using Length = socklen_t;
Network::Network() = default;
Network::~Network() = default;
void close_socket(Socket s) { if (s != kNoSocket) ::close(static_cast<Native>(s)); }
static bool interrupted() { return errno == EINTR; }
#endif

static sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    return addr;
}
static Socket open_socket() { return static_cast<Socket>(::socket(AF_INET, SOCK_STREAM, 0)); }

Socket listen_on(std::uint16_t port) {
    const Socket s = open_socket();
    if (s == kNoSocket) return s;
    const int on = 1;
#ifdef _WIN32
    const int option = SO_EXCLUSIVEADDRUSE;   // SO_REUSEADDR would share the port with other processes
#else
    const int option = SO_REUSEADDR;
#endif
    sockaddr_in addr = loopback(port);
    const Native n = static_cast<Native>(s);
    if (::setsockopt(n, SOL_SOCKET, option, reinterpret_cast<const char*>(&on), sizeof(on)) != 0 ||
        ::bind(n, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(n, 64) != 0) {
        close_socket(s);
        return kNoSocket;
    }
    return s;
}
Socket accept_on(Socket listener) { return static_cast<Socket>(::accept(static_cast<Native>(listener), nullptr, nullptr)); }
Socket connect_to(std::uint16_t port) {
    const Socket s = open_socket();
    sockaddr_in addr = loopback(port);
    if (s != kNoSocket && ::connect(static_cast<Native>(s), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close_socket(s);
        return kNoSocket;
    }
    return s;
}
std::uint16_t local_port(Socket s) {
    sockaddr_in addr{};
    Length n = sizeof(addr);
    return ::getsockname(static_cast<Native>(s), reinterpret_cast<sockaddr*>(&addr), &n) == 0 ? ntohs(addr.sin_port) : static_cast<std::uint16_t>(0);
}

FramedConnection::FramedConnection(Socket sock) : sock_(sock) {}
FramedConnection::~FramedConnection() { close_socket(sock_); }

void FramedConnection::interrupt() {
    if (sock_ == kNoSocket) return;
#ifdef _WIN32
    ::shutdown(static_cast<Native>(sock_), SD_BOTH);
    ::CancelIoEx(reinterpret_cast<HANDLE>(sock_), nullptr);
#else
    ::shutdown(static_cast<Native>(sock_), SHUT_RDWR);
#endif
}

bool FramedConnection::send_raw(const std::vector<std::uint8_t>& bytes) {
#ifdef _WIN32
    const int flags = 0;
#else
    const int flags = MSG_NOSIGNAL;
#endif
    for (std::size_t sent = 0; sent < bytes.size();) {
        const int part = static_cast<int>(std::min<std::size_t>(bytes.size() - sent, 1u << 20));
        const auto n = ::send(static_cast<Native>(sock_), reinterpret_cast<const char*>(bytes.data()) + sent, part, flags);
        if (n < 0 && interrupted()) continue;
        if (n <= 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}
bool FramedConnection::send_frame(MsgKind kind, const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> frame;
    return encode_frame(kind, payload, frame) && send_raw(frame);
}

bool FramedConnection::recv_frame(Frame& out, bool& closed) {
    closed = false;
    for (;;) {
        std::size_t consumed = 0;
        const DecodeResult d = try_decode(rbuf_.data(), rbuf_.size(), consumed, out);
        if (d == DecodeResult::Ok) {
            rbuf_.erase(rbuf_.begin(), rbuf_.begin() + static_cast<std::ptrdiff_t>(consumed));
            return true;
        }
        if (d == DecodeResult::Corrupt) return false;   // protocol error
        // Incomplete: read more.
        char buf[4096];
        const auto n = ::recv(static_cast<Native>(sock_), buf, static_cast<int>(sizeof(buf)), 0);
        if (n < 0 && interrupted()) continue;
        if (n <= 0) {   // orderly shutdown between frames; anything else truncates one
            closed = n == 0 && rbuf_.empty();
            return false;
        }
        rbuf_.insert(rbuf_.end(), buf, buf + n);
    }
}

static Socket connected(std::uint16_t port) {
    const Socket s = connect_to(port);
    if (s == kNoSocket) throw std::runtime_error("cannot reach the coordinator");
    return s;
}
Client::Client(std::uint16_t port) : conn_(connected(port)) {}
std::vector<std::uint8_t> Client::call(MsgKind kind, const std::vector<std::uint8_t>& body, MsgKind answer) {
    Frame f;
    bool closed = false;
    if (!conn_.send_frame(kind, body) || !conn_.recv_frame(f, closed)) throw std::runtime_error("the coordinator ended the connection");
    if (f.kind != answer) throw std::runtime_error("unexpected answer");
    return f.body;
}
StatusCode Client::hello(std::uint32_t worker, std::uint64_t boot, std::uint32_t generation) {
    const auto b = call(MsgKind::Hello, encode(HelloPayload{worker, boot, generation}), MsgKind::HelloReply);
    std::size_t off = 0;
    const auto code = static_cast<StatusCode>(get_u8(b, off));
    epoch = get_u64(b, off);
    return code;
}
StatusCode Client::send(const Observation& o) {
    std::vector<std::uint8_t> body;
    encode_observation(body, o);
    const auto b = call(MsgKind::Observation, body, MsgKind::Ack);
    std::size_t off = 0;
    return static_cast<StatusCode>(get_u8(b, off));
}
SnapshotPayload Client::query() {
    SnapshotPayload s;
    decode(call(MsgKind::Query, {}, MsgKind::Snapshot), s);
    return s;
}
StatusCode Client::shutdown() {
    const auto b = call(MsgKind::Shutdown, {}, MsgKind::Ack);
    std::size_t off = 0;
    return static_cast<StatusCode>(get_u8(b, off));
}
void Client::wait_for_end() {
    Frame f;
    bool closed = false;
    while (conn_.recv_frame(f, closed)) {}
}

} // namespace dist
} // namespace uo
