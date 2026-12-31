// The two-machine session over the loopback interface: joining, handing over the host's terms, pads
// in step under packet loss, refusing a different game, noticing that the games differ.
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "../net.h"

using namespace dreamcomp::net;

namespace {

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        std::exit(1);
    }
}

constexpr std::uint16_t kTestPort = 47991;
const std::string kHere = "127.0.0.1:47991";

bool meet(Session& a, Session& b) {
    for (int i = 0; i < 20000 && !(a.state() == State::Ready && b.state() == State::Ready); ++i) {
        if (a.state() == State::Ended || b.state() == State::Ended)
            return false;
        a.poll();
        b.poll();
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    return a.state() == State::Ready && b.state() == State::Ready;
}

Pad pad_of(unsigned player, std::uint64_t frame) {
    Pad p;
    p.buttons = static_cast<std::uint16_t>(frame * 31 + player);
    p.x = static_cast<std::uint8_t>(frame >> 3);
    p.rtrigger = static_cast<std::uint8_t>(player);
    return p;
}

void play(Session& s, std::uint64_t frames, std::uint64_t bad_digest_at) {
    for (std::uint64_t f = 0; f < frames && s.active(); ++f) {
        s.submit(f, pad_of(s.player(), f));
        std::array<Pad, 2> got;
        if (!s.wait(f, got, std::chrono::milliseconds(15000)))
            break;
        const unsigned d = s.terms().delay;
        for (unsigned p = 0; p < 2; ++p)
            check(got[p] == (f < d ? Pad{} : pad_of(p, f - d)), "both see the same pads");
        if (f % 64 == 63)
            s.digest(f, f == bad_digest_at && !s.host() ? 1 : f * 7);
    }
}

void run(Session& a, Session& b, std::uint64_t frames, std::uint64_t bad = ~0ull) {
    std::thread t([&] { play(b, frames, bad); });
    play(a, frames, bad);
    t.join();
}

}  // namespace

int main() {
    Terms host;
    host.id = "game/1";
    host.state = "moves = on\n";
    host.card.resize(131072);
    for (std::size_t i = 0; i < host.card.size(); ++i) host.card[i] = static_cast<std::uint8_t>(i * 7 >> 3);
    host.clock = 1234567;
    host.delay = 3;
    Terms guest;
    guest.id = "game/1";

    for (double lose : {0.0, 0.2}) {
        Session a, b;
        a.lose = b.lose = lose;
        check(a.begin(true, "", host, kTestPort), "host begins");
        check(b.begin(false, kHere, guest), "guest begins");
        check(meet(a, b), "they meet");
        check(b.terms().state == host.state && b.terms().card == host.card &&
                  b.terms().clock == host.clock && b.terms().delay == 3,
              "the host's terms arrive whole");
        run(a, b, 3000);
        check(a.active() && b.active(), "still in step after 3000 frames");
        a.lose = 0;
        a.end("done");
        for (int i = 0; i < 100 && b.active(); ++i) {
            b.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(!b.active() && b.error() == "The other player left.", "the other side hears about it");
        std::printf("loss %.0f%%: ok (waits %llu / %llu)\n", lose * 100,
                    static_cast<unsigned long long>(a.waits), static_cast<unsigned long long>(b.waits));
    }
    {
        Session a, b;
        Terms other = guest;
        other.id = "game/2";
        check(a.begin(true, "", host, kTestPort), "host begins");
        check(b.begin(false, kHere, other), "guest begins");
        check(!meet(a, b) && b.state() == State::Ended && a.state() == State::Waiting,
              "a different game is refused and the host keeps waiting");
        check(b.begin(false, kHere, guest) && meet(a, b), "the right one can still join");
    }
    {
        Session a, b;
        check(a.begin(true, "", host, kTestPort) && b.begin(false, kHere, guest) && meet(a, b),
              "they meet");
        run(a, b, 1000, 639);
        check(!a.active() && !b.active(), "a difference in the game's memory ends the session");
        std::printf("%s\n", a.error().c_str());
    }
    {
        Session a, b;
        check(a.begin(true, "", host, kTestPort), "host begins");
        check(!b.begin(true, "", host, kTestPort) && !b.error().empty(), "a second host is told why");
    }
    std::printf("net tests: all passed\n");
}
