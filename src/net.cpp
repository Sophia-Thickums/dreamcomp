#include "net.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using socklen_t = int;
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace dreamcomp::net {

namespace {

using std::chrono::milliseconds;

constexpr std::uint8_t kMagic[4] = {'D', 'C', 'N', '1'};
enum Type : std::uint8_t { kHello, kRefuse, kOffer, kGet, kData, kReady, kGo, kInput, kBye };
constexpr std::size_t kChunk = 1024;
constexpr std::size_t kMaxBlob = 4u << 20;
constexpr int kMaxSend = 64;  // pads in one packet

struct Writer {
    std::vector<std::uint8_t> b{kMagic, kMagic + 4};
    explicit Writer(Type t) { b.push_back(t); }
    Writer& num(std::uint64_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        return *this;
    }
    Writer& raw(const void* p, std::size_t n) {
        const auto* c = static_cast<const std::uint8_t*>(p);
        b.insert(b.end(), c, c + n);
        return *this;
    }
};

struct Reader {
    const std::uint8_t* p;
    std::size_t n;
    bool ok = true;
    std::uint64_t num(int bytes) {
        if (n < static_cast<std::size_t>(bytes)) {
            ok = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
        p += bytes;
        n -= static_cast<std::size_t>(bytes);
        return v;
    }
    std::string rest() { return {reinterpret_cast<const char*>(p), n}; }
};

}  // namespace

struct Session::Socket {
#ifdef _WIN32
    SOCKET fd = INVALID_SOCKET;
    bool valid() const { return fd != INVALID_SOCKET; }
#else
    int fd = -1;
    bool valid() const { return fd >= 0; }
#endif
    sockaddr_storage peer{};
    socklen_t peer_len = 0;

    ~Socket() { close(); }
    void close() {
        if (!valid())
            return;
#ifdef _WIN32
        ::closesocket(fd);
        fd = INVALID_SOCKET;
#else
        ::close(fd);
        fd = -1;
#endif
    }
    bool open(std::uint16_t port) {
#ifdef _WIN32
        static const bool started = [] {
            WSADATA d;
            return WSAStartup(MAKEWORD(2, 2), &d) == 0;
        }();
        if (!started)
            return false;
#endif
        fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (!valid())
            return false;
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&one), sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons(port);
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0)
            return false;
#ifdef _WIN32
        u_long nb = 1;
        return ::ioctlsocket(fd, FIONBIO, &nb) == 0;
#else
        return ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK) == 0;
#endif
    }
    void send_to(const std::vector<std::uint8_t>& b, const sockaddr* to, socklen_t len) {
        // A lost packet is sent again by its owner, so the result does not matter here.
        (void)::sendto(fd, reinterpret_cast<const char*>(b.data()),
#ifdef _WIN32
                       static_cast<int>(b.size()),
#else
                       b.size(),
#endif
                       0, to, len);
    }
};

Session::Session() = default;
Session::~Session() { end(""); }

Session& session() {
    static Session s;
    return s;
}

void Session::fail(const std::string& why) {
    if (state_ == State::Ended)
        return;
    state_ = State::Ended;
    error_ = why;
}

void Session::end(const std::string& why) {
    if (s_ && s_->valid() && peer_known_ && state_ != State::Ended)
        for (int i = 0; i < 3; ++i) send(Writer(kBye).b);
    if (state_ != State::Idle)
        fail(why);
    if (s_)
        s_->close();
}

bool Session::begin(bool host, const std::string& address, Terms mine, std::uint16_t port) {
    end("");
    const double keep_lose = lose;
    s_ = std::make_unique<Socket>();
    host_ = host;
    peer_known_ = ready_seen_ = peer_started_ = false;
    error_.clear();
    terms_ = std::move(mine);
    blob_.clear();
    state_size_ = blob_have_ = 0;
    ring_ = {};
    mine_next_ = theirs_next_ = acked_ = 0;
    digests_ = theirs_digests_ = {};
    last_digest_ = {};
    waits = 0, wait_ms_max = 0, lose = keep_lose;
    sent_ = {};
    began_ = heard_ = Clock::now();
    rng_ = static_cast<std::uint32_t>(began_.time_since_epoch().count()) | 1u;
    state_ = State::Idle;
    if (host) {
        if (!s_->open(port)) {
            error_ = "Port " + std::to_string(port) + " is in use on this computer.";
            return false;
        }
        terms_.delay = std::clamp(terms_.delay, 1u, 15u);
        state_size_ = terms_.state.size();
        blob_.assign(terms_.state.begin(), terms_.state.end());
        blob_.insert(blob_.end(), terms_.card.begin(), terms_.card.end());
    } else {
        std::string name = address;
        if (const auto c = name.find(':'); c != std::string::npos) {
            const int p = std::atoi(name.c_str() + c + 1);
            if (p > 0 && p < 65536)
                port = static_cast<std::uint16_t>(p);
            name.resize(c);
        }
        if (!s_->open(0)) {
            error_ = "The network is not available.";
            return false;
        }
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(port);
        to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        if (!name.empty()) {
            addrinfo hints{}, *found = nullptr;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            if (::getaddrinfo(name.c_str(), nullptr, &hints, &found) != 0 || !found) {
                error_ = "No computer called " + name + " was found.";
                return false;
            }
            to.sin_addr = reinterpret_cast<const sockaddr_in*>(found->ai_addr)->sin_addr;
            ::freeaddrinfo(found);
        }
        std::memcpy(&s_->peer, &to, sizeof to);
        s_->peer_len = sizeof to;
    }
    state_ = State::Waiting;
    return true;
}

void Session::send(const std::vector<std::uint8_t>& b) {
    if (!s_ || !s_->valid() || s_->peer_len == 0)
        return;
    if (lose > 0) {
        rng_ = rng_ * 1664525u + 1013904223u;
        if ((rng_ >> 8) / 16777216.0 < lose)
            return;
    }
    s_->send_to(b, reinterpret_cast<const sockaddr*>(&s_->peer), s_->peer_len);
}

void Session::handle(const std::uint8_t* p, std::size_t n, const void* from, unsigned from_len) {
    if (n < 5 || std::memcmp(p, kMagic, 4) != 0)
        return;
    const auto type = static_cast<Type>(p[4]);
    Reader r{p + 5, n - 5};
    const auto* a = static_cast<const sockaddr_in*>(from);
    const auto* peer = reinterpret_cast<const sockaddr_in*>(&s_->peer);
    const bool is_peer = peer_known_ && a->sin_addr.s_addr == peer->sin_addr.s_addr &&
                         a->sin_port == peer->sin_port;

    if (host_ && type == kHello) {
        if (peer_known_ && !is_peer) {
            // Someone else while waiting takes the place of one that gave up; a running session
            // is not disturbed.
            if (state_ != State::Waiting || Clock::now() - heard_ < milliseconds(3000))
                return;
        }
        std::memcpy(&s_->peer, from, from_len);
        s_->peer_len = static_cast<socklen_t>(from_len);
        const std::string theirs = r.rest();
        if (theirs != terms_.id) {
            const std::string text = "The other computer has a different version, game or set of mods.";
            send(Writer(kRefuse).raw(text.data(), text.size()).b);
            s_->peer_len = 0;
            peer_known_ = false;
            return;
        }
        peer_known_ = true;
        heard_ = Clock::now();
        send(Writer(kOffer)
                 .num(terms_.clock, 4)
                 .num(terms_.delay, 1)
                 .num(state_size_, 4)
                 .num(blob_.size(), 4)
                 .b);
        return;
    }
    if (!host_ && !peer_known_ && (type == kOffer || type == kRefuse)) {
        // Asked the whole network, or by a name: from here on, only this one.
        std::memcpy(&s_->peer, from, from_len);
        s_->peer_len = static_cast<socklen_t>(from_len);
        peer_known_ = true;
    } else if (!is_peer) {
        return;
    }
    heard_ = Clock::now();

    switch (type) {
    case kRefuse:
        if (!host_ && state_ == State::Waiting)
            fail(r.rest().substr(0, 200));
        break;
    case kOffer: {
        if (host_ || state_ != State::Waiting || !blob_.empty())
            break;
        const auto clock = static_cast<std::uint32_t>(r.num(4));
        const auto delay = static_cast<unsigned>(r.num(1));
        const auto state_size = static_cast<std::size_t>(r.num(4));
        const auto size = static_cast<std::size_t>(r.num(4));
        if (!r.ok || size > kMaxBlob || state_size > size || delay < 1 || delay > 15)
            break;
        terms_.clock = clock;
        terms_.delay = delay;
        state_size_ = state_size;
        blob_.assign(std::max<std::size_t>(size, 1), 0);  // never empty: the offer is taken once
        blob_have_ = size == 0 ? 1 : 0;
        sent_ = {};
        break;
    }
    case kGet: {
        const auto at = static_cast<std::size_t>(r.num(4));
        if (!host_ || !r.ok || at >= blob_.size())
            break;
        const std::size_t len = std::min(kChunk, blob_.size() - at);
        send(Writer(kData).num(at, 4).raw(blob_.data() + at, len).b);
        break;
    }
    case kData: {
        const auto at = static_cast<std::size_t>(r.num(4));
        if (host_ || !r.ok || state_ != State::Waiting || at != blob_have_ || r.n == 0 ||
            r.n > blob_.size() - std::min(at, blob_.size()))
            break;
        std::memcpy(blob_.data() + at, r.p, r.n);
        blob_have_ = at + r.n;
        sent_ = {};  // the next piece at once
        break;
    }
    case kReady:
        if (!host_)
            break;
        ready_seen_ = true;
        if (state_ == State::Waiting)
            state_ = State::Ready;
        send(Writer(kGo).b);
        break;
    case kGo:
        if (!host_ && state_ == State::Waiting && ready_seen_)
            state_ = State::Ready;
        break;
    case kInput: {
        if (!host_ && state_ == State::Waiting && ready_seen_)
            state_ = State::Ready;  // the go-ahead was lost, but the host is playing
        const std::uint64_t ack = r.num(6), first = r.num(6);
        const auto count = static_cast<std::uint64_t>(r.num(1));
        const std::uint64_t dframe = r.num(6), dvalue = r.num(8);
        if (!r.ok || r.n < count * 8 || !(state_ == State::Ready || state_ == State::Playing))
            break;
        peer_started_ = true;
        // Only what this side can have sent, and only frames that follow on.
        if (ack <= mine_next_)
            acked_ = std::max(acked_, ack);
        for (std::uint64_t i = 0; i < count; ++i) {
            Pad pad;
            pad.buttons = static_cast<std::uint16_t>(r.num(2));
            pad.rtrigger = static_cast<std::uint8_t>(r.num(1));
            pad.ltrigger = static_cast<std::uint8_t>(r.num(1));
            pad.x = static_cast<std::uint8_t>(r.num(1));
            pad.y = static_cast<std::uint8_t>(r.num(1));
            pad.x2 = static_cast<std::uint8_t>(r.num(1));
            pad.y2 = static_cast<std::uint8_t>(r.num(1));
            const std::uint64_t f = first + i;
            if (f != theirs_next_ || f >= mine_next_ + kRing / 2)
                continue;
            ring_[host_ ? 1 : 0][f % kRing] = {f, pad};
            ++theirs_next_;
        }
        if (dframe != 0) {
            theirs_digests_[(dframe >> 4) % theirs_digests_.size()] = {dframe, dvalue};
            compare(dframe);
        }
        break;
    }
    case kBye: fail("The other player left."); break;
    default: break;
    }
}

void Session::poll() {
    if (!s_ || !s_->valid() || state_ == State::Idle || state_ == State::Ended)
        return;
    std::uint8_t buf[2048];
    for (int i = 0; i < 256; ++i) {
        sockaddr_storage from{};
        socklen_t len = sizeof from;
        const auto n = ::recvfrom(s_->fd, reinterpret_cast<char*>(buf), sizeof buf, 0,
                                  reinterpret_cast<sockaddr*>(&from), &len);
        if (n < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAECONNRESET)
                continue;  // an earlier packet found no one: not this socket's end
#endif
            break;
        }
        if (from.ss_family == AF_INET)
            handle(buf, static_cast<std::size_t>(n), &from, static_cast<unsigned>(len));
        if (state_ == State::Ended)
            return;
    }
    const auto now = Clock::now();
    if (state_ == State::Waiting && !host_) {
        if (peer_known_ && now - heard_ > (ready_seen_ ? milliseconds(60000) : milliseconds(8000))) {
            fail("The other computer stopped answering.");
            return;
        }
        if (now - sent_ < milliseconds(blob_.empty() ? 250 : 40))
            return;
        sent_ = now;
        if (blob_.empty()) {
            send(Writer(kHello).raw(terms_.id.data(), terms_.id.size()).b);
        } else if (blob_have_ < blob_.size()) {
            send(Writer(kGet).num(blob_have_, 4).b);
        } else {
            if (!ready_seen_) {
                terms_.state.assign(blob_.begin(), blob_.begin() + static_cast<std::ptrdiff_t>(state_size_));
                terms_.card.assign(blob_.begin() + static_cast<std::ptrdiff_t>(state_size_), blob_.end());
                ready_seen_ = true;
            }
            send(Writer(kReady).b);
        }
    }
}

void Session::send_inputs() {
    // Everything the other side has not confirmed, so a lost packet costs nothing once the next
    // one arrives.
    Writer w(kInput);
    const std::uint64_t from = acked_;
    const std::uint64_t count = std::min<std::uint64_t>(mine_next_ - acked_, kMaxSend);
    w.num(theirs_next_, 6).num(from, 6).num(count, 1);
    w.num(last_digest_.frame == ~0ull ? 0 : last_digest_.frame, 6).num(last_digest_.value, 8);
    for (std::uint64_t f = from; f < from + count; ++f) {
        const Pad& p = ring_[player()][f % kRing].pad;
        w.num(p.buttons, 2).num(p.rtrigger, 1).num(p.ltrigger, 1);
        w.num(p.x, 1).num(p.y, 1).num(p.x2, 1).num(p.y2, 1);
    }
    send(w.b);
    sent_ = Clock::now();
}

void Session::submit(std::uint64_t frame, const Pad& pad) {
    if (!active())
        return;
    if (state_ == State::Ready) {
        state_ = State::Playing;
        // Nobody has pressed anything before the first frame that input can reach.
        for (; mine_next_ < terms_.delay; ++mine_next_)
            for (auto& r : ring_) r[mine_next_] = {mine_next_, Pad{}};
        theirs_next_ = std::max(theirs_next_, mine_next_);
    }
    if (frame + terms_.delay == mine_next_) {
        ring_[player()][mine_next_ % kRing] = {mine_next_, pad};
        ++mine_next_;
    }
    poll();
    send_inputs();
}

bool Session::pads(std::uint64_t frame, std::array<Pad, 2>& out) const {
    for (std::size_t i = 0; i < 2; ++i) {
        const Slot& s = ring_[i][frame % kRing];
        if (s.frame != frame)
            return false;
        out[i] = s.pad;
    }
    return true;
}

bool Session::wait(std::uint64_t frame, std::array<Pad, 2>& out, milliseconds limit) {
    if (pads(frame, out))
        return true;
    const auto t0 = Clock::now();
    ++waits;
    while (active()) {
        poll();
        if (pads(frame, out)) {
            wait_ms_max = std::max(
                wait_ms_max, std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
            return true;
        }
        const auto now = Clock::now();
        // The other side may still be loading before its first frame.
        if (now - heard_ > (peer_started_ ? milliseconds(10000) : milliseconds(60000))) {
            fail("The connection to the other player was lost.");
            break;
        }
        if (now - t0 >= limit)
            break;
        if (now - sent_ > milliseconds(10))
            send_inputs();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return false;
}

void Session::digest(std::uint64_t frame, std::uint64_t value) {
    if (frame == 0)
        return;
    last_digest_ = {frame, value};
    digests_[(frame >> 4) % digests_.size()] = last_digest_;
    compare(frame);
}

void Session::compare(std::uint64_t frame) {
    const std::size_t i = (frame >> 4) % digests_.size();
    const Digest &a = digests_[i], &b = theirs_digests_[i];
    if (a.frame != frame || b.frame != frame || a.value == b.value)
        return;
    for (int k = 0; k < 3; ++k) send_inputs();  // so the other side finds out as well
    fail("The two games no longer agree (frame " + std::to_string(frame) + ").");
}

}  // namespace dreamcomp::net
