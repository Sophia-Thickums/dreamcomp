# Play over a local network

Two computers, one match. The game runs on both; only the pads travel. It stays the same on both
because everything it depends on is the same: the pads of each frame, the memory card, the clock,
the picture's shape and whatever the port changed about the game.

## Playing

Launcher, Settings, **Online**. One player presses **Host**, the other **Join**; the game starts on
both when they have met. The host is player 1. In the game, choose its own two-player mode: both
screens show what one console with two pads would show.

| Row | Meaning |
|---|---|
| Host a match | waits on UDP port 47771 |
| Join a match | asks the local network, or the address in the next row |
| Host's address | an address or name, `:port` optional; empty searches |
| Input delay | host's: frames between a button and the game (1-10, default 3 = 50 ms) |

Both need the same version of the port, the same mods in the same order and a disc of the same
release; otherwise the host refuses and says so. The host's firewall must let UDP 47771 in. The
memory card used is a copy of the host's (`<settings dir>/online/`): nothing is saved to either
player's own.

Without the launcher: `--net-host`, `--net-join <address|search>`, `--net-port N`.

## How it works

| Part | Where |
|---|---|
| Session: meeting, terms, pads, digests | `src/net.h`, `src/net.cpp` |
| Pads into the game, pausing, digest of memory, terms | `src/core.cpp` (`online_begin`, `online_apply`, `on_pads`) |
| Rows and dialogs | `src/frontend/menu_ui.cpp` (`tab_online`, `start_online`) |
| Engine hook | `Extension::on_pads`, `fixed_players` (`host_ext.h`) |
| A port's part | `PortInfo::netplay` |

- **Meeting.** The joining side sends its identity until the host answers with an offer, then asks
  for the host's terms piece by piece (card, clock, delay, picture shape, the port's text). Whoever
  asks repeats, so nothing here depends on a packet arriving.
- **Pads.** At vblank *f* each side sends its pad for *f + delay* and hands the game both pads of
  *f*. Every packet repeats all pads the other side has not confirmed, so one lost packet costs
  nothing if the next arrives within the delay.
- **Late pads.** The game holds at its vblank with the window still answering
  (`guest_paused`). After 10 s of silence (60 s before the first pad) the session ends.
- **Digest.** A 64th of the game's 16 MB of memory is hashed each vblank; the sums are compared
  every 64 frames. A difference ends the session with a message rather than letting two different
  matches go on.
- **At the end** the other player's pad is released, a message appears, and the game can be played
  on alone.

What a port must see to: everything it changes in the game's memory or timing has to come from
`netplay.state` / `set_state`, not from the player's settings. Drawing changes need not match.

## Limits

- Two players. Delay-based: no rollback, so the delay is felt, and the slower connection sets it.
- IPv4. Meant for a local network; over the internet the host has to forward the port, and nothing
  is encrypted or authenticated.

## Long run

2026-12-30, Heavy Metal: Geomatrix: two copies on one machine stayed in step for 108,000 frames
(30 minutes of play) to the end. Two computers have not been tried.
