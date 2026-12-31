// Two-machine play over a local network (docs/NETPLAY.md): the pads of both players travel, the
// game runs on both machines and stays the same because it gets the same input on the same frame.
//
// One UDP socket. The host waits; the other side finds it by address or by asking the local
// network. The host hands over what the game must start with (its memory card, the clock, the
// port's settings that change the game), then both start and exchange pads every frame.
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dreamcomp::net {

constexpr std::uint16_t kPort = 47771;

// A Dreamcast controller's condition, 8 bytes on the wire.
struct Pad {
    std::uint16_t buttons = 0xFFFF;
    std::uint8_t rtrigger = 0, ltrigger = 0, x = 0x80, y = 0x80, x2 = 0x80, y2 = 0x80;
    bool operator==(const Pad&) const = default;
};

// What both sides must agree on.
struct Terms {
    std::string id;     // game, versions, enabled mods: must be equal on both sides
    std::string state;  // host's: settings that change the game (the port's text)
    std::vector<std::uint8_t> card;  // host's memory card image
    std::uint32_t clock = 1;         // host's: the console clock both start with
    unsigned delay = 3;              // host's: frames between pressing and the game seeing it
};

enum class State { Idle, Waiting, Ready, Playing, Ended };

class Session {
public:
    Session();
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Host: waits on `port`. Otherwise joins `address` ("host" or "host:port"; empty: whoever
    // answers on the local network). False with a message in `error()`.
    bool begin(bool host, const std::string& address, Terms mine, std::uint16_t port = kPort);
    // Works off what arrived and sends what is due. Never blocks. Any one thread at a time.
    void poll();
    void end(const std::string& why);  // tells the other side

    State state() const { return state_; }
    bool active() const { return state_ == State::Ready || state_ == State::Playing; }
    bool host() const { return host_; }
    unsigned player() const { return host_ ? 0u : 1u; }  // this machine's player
    const std::string& error() const { return error_; }  // why it ended or could not begin
    const Terms& terms() const { return terms_; }        // once Ready: the host's

    // This machine's pad as read at vblank `frame`; it is played at frame + delay.
    void submit(std::uint64_t frame, const Pad& pad);
    // Both pads of `frame`, if the other side's has arrived.
    bool pads(std::uint64_t frame, std::array<Pad, 2>& out) const;
    // Waits for them up to `limit`, sending again meanwhile. False: not here yet, or ended.
    bool wait(std::uint64_t frame, std::array<Pad, 2>& out, std::chrono::milliseconds limit);
    // A digest of the game's memory at `frame`; a different one from the other side ends the
    // session. Call at the same frames on both sides.
    void digest(std::uint64_t frame, std::uint64_t value);

    // For the report.
    std::uint64_t waits = 0;       // frames that had to wait for the other side
    double wait_ms_max = 0;

    // Tests: drops this share of the packets sent (0..1).
    double lose = 0;

private:
    struct Socket;
    using Clock = std::chrono::steady_clock;
    void send(const std::vector<std::uint8_t>& packet);
    void handle(const std::uint8_t* p, std::size_t n, const void* from, unsigned from_len);
    void send_inputs();
    void fail(const std::string& why);

    std::unique_ptr<Socket> s_;
    State state_ = State::Idle;
    bool host_ = false, peer_known_ = false, ready_seen_ = false, peer_started_ = false;
    std::string error_;
    Terms terms_;
    std::vector<std::uint8_t> blob_;  // state + card as sent; on the joining side, as it arrives
    std::size_t state_size_ = 0, blob_have_ = 0;
    Clock::time_point sent_{}, heard_{}, began_{};
    // Pads by frame, a ring: enough for the delay and everything in flight.
    static constexpr std::size_t kRing = 256;
    struct Slot {
        std::uint64_t frame = ~0ull;
        Pad pad;
    };
    std::array<std::array<Slot, kRing>, 2> ring_{};
    std::uint64_t mine_next_ = 0;    // first frame without a local pad
    std::uint64_t theirs_next_ = 0;  // first frame whose remote pad has not arrived
    std::uint64_t acked_ = 0;        // the other side has ours up to here
    struct Digest {
        std::uint64_t frame = ~0ull, value = 0;
    };
    std::array<Digest, 16> digests_{}, theirs_digests_{};
    Digest last_digest_;
    std::uint32_t rng_ = 1;
    void compare(std::uint64_t frame);
};

// The process's one session: begun in the launcher, used by the game that starts after it.
Session& session();

}  // namespace dreamcomp::net
