// What a port tells dreamcomp about its game. One registration per executable, from the port's
// own sources:
//
//     static const dreamcomp::PortInfo kInfo = [] {
//         dreamcomp::PortInfo p;
//         p.id = "soulcalibur";
//         p.title = "Soulcalibur";
//         p.widescreen = &apply_widescreen;
//         return p;
//     }();
//     static dreamcomp::RegisterPort reg(kInfo);
//
// Every field is optional except id/title; a missing capability simply hides that option.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace dream {
class System;
}

namespace dream::render {
struct Frame;
}

namespace dreamcomp {

class Settings;

// One row a port adds to the menus (docs/FRONTEND.md "Port options"): stored in settings.ini under
// `key`, shown in the launcher and in game. Everything a port changes about its game has one, so
// it can be turned on and off without a command line.
struct PortOption {
    enum class Kind {
        OnOff,   // "true" / "false"
        Choice,  // one of `choices` (value, label)
        Slider,  // 0..100 in steps of 10
        Text,    // typed on the keyboard: letters, digits and . : - (an address)
        Note,    // no setting: a line of text (`name`)
        List,    // like Choice, shown one at a time: for more choices than fit in a row
        Number,  // a whole number from `min` to `max` in steps of `step`
        Folder,  // no setting: a button that opens <settings dir>/<key>, made if missing
    };
    std::string tab = "mods";  // "general", "graphics", "sound", "mods", "moves" or "online" (the
                               // last two exist only when a port puts an option in them)
    Kind kind = Kind::OnOff;
    std::string key, name, help;
    std::string def = "false";  // the value when settings.ini does not have the key
    std::vector<std::pair<std::string, std::string>> choices;
    bool live = false;          // read again after Apply in game; otherwise next start
    int min = 0, max = 100, step = 1;  // Number
};

// What PortInfo::prepare gets: called once per start, after the launcher, before the disc opens.
struct PrepareContext {
    Settings& settings;
    std::filesystem::path disc;        // the player's image ("" if none was chosen)
    std::filesystem::path cache_dir;   // <settings dir>/generated: files made from that image
    std::filesystem::path config_dir;  // <settings dir>
    std::vector<std::filesystem::path> mods;  // mod roots to add after the player's own
    std::vector<std::string> args;            // extra engine flags
};

struct PortInfo {
    const char* id = nullptr;     // settings folder name, e.g. "soulcalibur"
    const char* title = nullptr;  // shown in the window title and menus
    unsigned players = 4;         // player cards in the Controls tab (1..4, Maple ports A-D)

    // Widescreen. Called every vblank on the guest thread with the target aspect ratio (4/3 means
    // off: restore the original), so it can re-assert values the game recomputes. `anamorphic`
    // means the game still renders into its 640x480 framebuffer with a horizontally squeezed
    // view: the engine then draws into a render target of the target's shape (--render-aspect),
    // which undoes the squeeze at full horizontal resolution. `max_aspect` caps what the port has
    // been verified with.
    void (*widescreen)(dream::System& sys, float aspect) = nullptr;
    bool widescreen_anamorphic = true;
    float max_aspect = 32.0f / 9.0f;

    // Widescreen HUD correction (anamorphic ports). The game draws its 2D HUD in 640x480 screen
    // space, so the horizontal stretch that widens the 3D view also widens the HUD. Primitives
    // the rule matches are scaled back around the screen centre: the HUD keeps its original 4:3
    // layout and proportions, centred. Measured per game (docs/HUD.md); off when !enabled.
    // The rule: a sprite (PCW para type 5) drawn at a single depth is HUD when another sprite in
    // the same frame shares that exact depth (2D layers are drawn at a common 1/w; 3D particles
    // each have their own), or when its depth is at least `overlay_z` (a fixed overlay layer).
    struct HudRule {
        bool enabled = false;
        unsigned min_shared = 2;      // sprites at one depth for that depth to count as a 2D layer
        float overlay_z = 1000.0f;    // 1/w at or above this is always a 2D overlay
        float full_width = 600.0f;    // wider than this: a fade or flash covering the screen; left
        // Flat polygons too, not only sprites (dreamcomp): some 2D screens draw their pieces as
        // ordinary polygons at one depth (Soulcalibur's character select portraits).
        bool polygons = false;
        // A depth whose flat pieces together cover more than this share of the 640x480 screen is
        // a backdrop (tiled full-screen art, e.g. Soulcalibur's attract-mode character intros),
        // not HUD; it is left to fill the widened picture (dreamcomp).
        float backdrop_cover = 0.6f;
        // Flat pieces farther than `world_below` (1/w below it) are part of the 3D world, never HUD, and no
        // override reaches them. Sprites among them are markers the game places over something in
        // the world (an enemy's health bar): each keeps its place and is un-stretched about its
        // own centre. Everything nearer is 2D or a HUD model, whether or not it lies at one depth
        // (letters that turn as they fly in). For games whose HUD has a camera and a depth range
        // of its own. 0: no such limit.
        float world_below = 0.0f;
    };
    HudRule hud;
    // True when what is on screen has no widened 3D view: menus, versus screens, movies. The
    // whole picture is then shown in its 4:3 shape with bars beside it. Called for every frame
    // drawn, on the game thread.
    bool (*original_layout)() = nullptr;

    // The port's own rows in the menus.
    std::vector<PortOption> options;
    // Rows that depend on other rows or on the running game (an editor: pick a thing, then change
    // its values). Called before the menu is drawn anew with a copy of `options` to change; `get`
    // reads a setting as it stands in the menu, applied or not. In game this is the game thread;
    // in the launcher no game is running.
    using OptionReader =
        std::function<std::string(const std::string& key, const std::string& def)>;
    void (*refresh_options)(std::vector<PortOption>& options, const OptionReader& get,
                            const std::filesystem::path& settings_dir) = nullptr;
    // Builds what the enabled options need from the player's own disc (converted models...) into
    // cache_dir and names it as mod roots. Nothing made here is ever shipped or committed.
    void (*prepare)(PrepareContext& ctx) = nullptr;
    // After Apply in the in-game menu (game thread): re-read the live options.
    void (*on_settings)(Settings& settings) = nullptr;

    // Two-player play over a local network (docs/NETPLAY.md): an Online tab with Host and Join.
    // `state` is the text of whatever the port has changed about the game itself on this machine
    // (edited moves...), asked of the host; `set_state` makes this machine's game use it for this
    // run, on both sides, instead of the player's settings.
    struct Netplay {
        bool enabled = false;
        std::string (*state)(Settings& settings, const std::filesystem::path& disc) = nullptr;
        void (*set_state)(const std::string& state) = nullptr;
    };
    Netplay netplay;

    // Anything else the port wants each vblank (cheats, debug overlays...).
    void (*on_vblank)(dream::System& sys, Settings& settings) = nullptr;
    // Every display list about to be drawn (game thread), before the HUD correction: a port can
    // replace or add geometry here. Never called in a headless run.
    void (*on_frame)(dream::render::Frame& frame) = nullptr;
    // Once, before the first guest instruction.
    void (*on_start)(dream::System& sys, Settings& settings) = nullptr;
};

const PortInfo* port();
Settings& settings();

struct RegisterPort {
    explicit RegisterPort(const PortInfo& info);
};

}  // namespace dreamcomp
