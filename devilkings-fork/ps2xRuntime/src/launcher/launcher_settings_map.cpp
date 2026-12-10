// See launcher_settings_map.h.
#include <cctype>
#include "launcher_settings_map.h"
#include "../lib/net/ps2_lobby_default.h"

#include <algorithm>
#include <cstdlib>
#include <sstream>

namespace launcher
{
    namespace
    {
        struct Bind
        {
            const char *key;
            const char *fallback; // the game's default (ps2_settings.cpp)
        };
        // GitHub issue #20: WASD moves (left stick only, move_*); the D-pad is the arrow keys.
        // 0.7 PC layout: Q shuriken, E next ninjutsu, R lock-on, F camera reset (same as ps2_settings.cpp).
        const Bind kBinds[] = {{"up", "UP"},         {"down", "DOWN"},       {"left", "LEFT"},     {"right", "RIGHT,E"},
                               {"move_up", "W"},     {"move_down", "S"},     {"move_left", "A"},   {"move_right", "D"},
                               {"cross", "X,SPACE"}, {"circle", "C,ESCAPE"}, {"square", "Z,KP_0"}, {"triangle", "Q,V,KP_1"},
                               {"l1", "F"},          {"r1", "R"},            {"l2", "LEFT_SHIFT"}, {"r2", "RIGHT_SHIFT"},
                               {"start", "ENTER"},   {"select", "TAB"},
                               {"camera_up", "I"},   {"camera_down", "K"},   {"camera_left", "J"}, {"camera_right", "L"}};
        // LOCAL PATCH (controller remapping): the game buttons; [controls] pad_<name> = the controller button that presses it.
        const char *const kPadButtons[] = {"up", "down", "left", "right", "cross", "circle", "square", "triangle",
                                           "l1", "r1", "l2", "r2", "start", "select", "l3", "r3"};
        bool padName(const std::string &v)
        {
            if (v == "none")
                return true;
            for (const char *n : kPadButtons)
                if (v == n)
                    return true;
            return false;
        }
    }

    bool truthy(const std::string &v)
    {
        return v == "true" || v == "1" || v == "on" || v == "yes";
    }

    std::string jsonString(const std::string &v)
    {
        std::string out = "\"";
        for (char c : v)
        {
            if (c == '"' || c == '\\')
                out += '\\';
            if (static_cast<unsigned char>(c) >= 0x20)
                out += c;
        }
        return out + "\"";
    }

    // "#rrggbb" in lower case, or "" for the original colour (anything else).
    static std::string scarfColour(std::string value)
    {
        for (char &c : value)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (value.size() != 7u || value[0] != '#')
            return std::string();
        for (size_t i = 1; i < 7u; ++i)
            if (!std::isxdigit(static_cast<unsigned char>(value[i])))
                return std::string();
        return value;
    }

    std::string pageValues(const SettingGet &get, bool diagnostics)
    {
        const std::string scale = get("video", "render_scale", "4");
        const std::string res = scale == "1"   ? "Native"
                                : scale == "3" ? "1080p"
                                : scale == "4" ? "1440p"
                                : scale == "12"                  ? "8K"
                                : (scale == "6" || scale == "8") ? "4K"
                                                                 : "720p";
        const std::string aspect = get("video", "aspect", "16:9");
        const bool ws = aspect == "16:9" || aspect == "21:9" || aspect == "32:9" || aspect == "auto";
        const std::string shape = aspect == "auto" ? "Auto" : ws ? aspect : "16:9";
        const std::string aniso = get("video", "anisotropic", "2");
        const int tex = aniso == "2" ? 1 : aniso == "4" ? 2 : aniso == "8" ? 3 : aniso == "16" ? 4 : 0;
        const int sharp = std::atoi(get("video", "sharpening", "20").c_str());
        const int fx = sharp <= 0 ? 0 : sharp <= 25 ? 1 : sharp <= 50 ? 2 : sharp <= 75 ? 3 : 4;
        const std::string aa = truthy(get("video", "edge_aa", "false"))     ? "Edge AA"
                               : truthy(get("video", "antialias", "true")) ? "FXAA"
                                                                            : "Off";
        const std::string fps = get("video", "fps_target", "60");
        const auto b = [](bool x) { return x ? "true" : "false"; };
        std::ostringstream js;
        js << "settings:{res:" << jsonString(res)
           << ",renderer:" << jsonString(get("video", "pcsx2_renderer", "d3d11") == "vulkan" ? "Vulkan" : "D3D11")
           << ",fps:" << jsonString(fps == "unlocked" ? "Unlocked" : (fps == "30" || fps == "50") ? fps : "60")
           << ",ws:" << b(ws) << ",wsShape:" << jsonString(shape) << ",vsync:" << b(truthy(get("video", "vsync", "true")))
           << ",tex:" << tex << ",fx:" << fx << ",aa:" << jsonString(aa)
           << ",blend:" << jsonString(get("video", "blending", "basic"))
           << ",texf:" << jsonString(get("video", "texture_filter", "ps2") == "bilinear" ? "bilinear" : "ps2")
           << ",scrf:" << jsonString(get("video", "filter", "smooth"))
           << ",dith:" << b(get("video", "dithering", "on") != "off") << ",mip:" << b(get("video", "mipmapping", "on") != "off")
           << ",upfix:" << b(get("video", "upscale_fixes", "on") != "off")
           << ",ovl:" << b(truthy(get("performance", "stats_overlay", "true")))
           << ",cam:" << b(truthy(get("game", "close_camera", "false")))
           << ",hud:" << b(truthy(get("game", "hide_hud", "false")))
           << ",bars:" << b(truthy(get("game", "hide_cinema_bars", "true")))
           << ",scol:" << b(truthy(get("game", "scarf_collision", "false")))
           << ",noscarf:" << b(truthy(get("game", "hide_scarf", "false")))
           << ",nohunger:" << b(truthy(get("game", "no_sword_hunger", "false")))
           << ",norecenter:" << b(truthy(get("game", "no_camera_recenter", "false")))
           << ",roundhud:" << b(get("video", "hud_shape", "round") != "stretched")
           << ",coop:" << b(truthy(get("coop", "enabled", "false")))
           << ",cooptb:" << b(get("coop", "split", "vertical") == "horizontal")
           << ",p2pad:" << b(get("coop", "p2_input", "keyboard") == "pad2")
           << ",p2kb:" << b(get("coop", "p2_input", "keyboard") == "keyboard_shared")
           << ",coopdev:" << jsonString(get("coop", "devices", "pad1:p1,kb1:p2"))
           << ",coopperf:" << jsonString(get("coop", "performance", "auto"))
           << ",coopresp:" << jsonString(get("coop", "respawn", "10"))
           << ",lobby:" << jsonString([&]() { // (the built-in lobby when none is set, src/lib/net/ps2_lobby_default.h)
                  const std::string l = get("online", "lobby", "");
                  return l.empty() ? std::string(PS2X_DEFAULT_LOBBY) : l;
              }())
           << ",opub:" << b(truthy(get("online", "public", "true")))
           << ",oname:" << jsonString(get("online", "name", ""))
           << ",octl:" << jsonString(get("online", "controls", "any")) // (2026-12-05) online control scheme
           << ",unlockall:" << b(truthy(get("game", "unlock_all", "false")))
           << ",fairboss:" << b(truthy(get("game", "fair_final_boss", "true")))
           << ",bosshp:'" << get("game", "final_boss_health", "50") << "'"
           << ",infhealth:" << b(truthy(get("game", "infinite_health", "false")))
           << ",hdtex:" << b(truthy(get("video", "hd_textures", "true")))
           << ",hdmov:" << b(truthy(get("video", "hd_movies", "true"))) // LOCAL PATCH (HD movies, GitHub #31)
           << ",dumptex:" << b(truthy(get("video", "dump_textures", "false")))
           << ",fg:" << b(truthy(get("video", "frame_generation", "false")))
           << ",lowlat:" << b(truthy(get("video", "low_latency", "true")))
           << ",fgt:" << jsonString(get("video", "framegen_target", "monitor"))
           << ",vol:" << jsonString(get("audio", "volume", "100"))
           << ",fov:" << jsonString(get("video", "fov", "100")) // LOCAL PATCH (issue #23)
           << ",lvoice:" << jsonString(get("language", "voice", "en"))   // LOCAL PATCH: Languages
           << ",ltext:" << jsonString(get("language", "text", "en"))
           << ",euDisc:" << jsonString(get("language", "eu_disc", ""))
           << ",scarf:" << jsonString(scarfColour(get("game", "scarf_color", "original")))
           << ",win:" << jsonString(get("video", "window", "borderless"))
           << ",haptics:" << b(truthy(get("input", "haptics", "true")))
           << ",hapStr:" << std::clamp((std::atoi(get("input", "haptic_strength", "100").c_str()) + 5) / 10, 1, 10)
           << ",trig:" << b(truthy(get("input", "trigger_resistance", "true")))
           << ",invX:" << b(truthy(get("input", "invert_camera_x", "false")))
           << ",invY:" << b(truthy(get("input", "invert_camera_y", "false"))) << "},pbinds:{";
        {
            bool firstPad = true;
            for (const char *name : kPadButtons)
            {
                const std::string padKey = std::string("pad_") + name;
                std::string v = get("controls", padKey.c_str(), name);
                if (!padName(v))
                    v = name;
                js << (firstPad ? "" : ",") << name << ":" << jsonString(v);
                firstPad = false;
            }
        }
        js << "},binds:{";
        bool first = true;
        for (const Bind &bind : kBinds)
        {
            js << (first ? "" : ",") << bind.key << ":" << jsonString(get("controls", bind.key, bind.fallback));
            first = false;
        }
        const std::string window = get("video", "window", "borderless");
        js << "},mods:{intro:" << b(truthy(get("game", "skip_intro", "true")))
           << ",studio:" << b(truthy(get("game", "studio_intro", "false"))) << ",full:" << b(window != "windowed")
           << ",fastvu:" << b(get("performance", "fast_vu", "off") == "on")
           << ",dbg:" << b(truthy(get("performance", "show_fps", "false"))) << ",diag:" << b(diagnostics)
           << ",legacy:" << b(get("audio", "sound_chip", "pcsx2") == "legacy")
           << ",k8:" << b(truthy(get("video", "allow_8k", "false")) || get("video", "render_scale", "4") == "12")
           << ",nscale:" << b(get("effects", "native_scaling", "normal") != "off")
           << ",rr5fix:" << b(truthy(get("effects", "rr5_dof_fix", "false")))
           << ",dropst:" << b(get("effects", "large_st", "keep") == "drop")
           << ",record:" << b(truthy(get("effects", "record_drawing", "false"))) << "}";
        return js.str();
    }

    bool applyPageValues(const std::map<std::string, std::string> &v, const SettingGet &read, const SettingSet &set)
    {
        auto get = [&](const char *k, const char *fallback) {
            const auto it = v.find(k);
            return it == v.end() ? std::string(fallback) : it->second;
        };
        const auto b = [](bool x) { return std::string(x ? "true" : "false"); };
        const std::string res = get("res", "720p");
        set("video", "renderer", "pcsx2");
        set("video", "render_scale", res == "Native" ? "1" : res == "1080p" ? "3" : res == "1440p" ? "4" : res == "4K" ? "6" : res == "8K" ? "12" : "2");
        // LOCAL PATCH: the Mod Menu switch that offers 8K in the Resolution list.
        set("video", "allow_8k", b(get("mod.k8", "0") == "1"));
        set("video", "pcsx2_renderer", get("renderer", "D3D11") == "Vulkan" ? "vulkan" : "d3d11");
        const std::string shape = get("wsShape", "16:9");
        set("video", "aspect", get("ws", "0") == "1" ? (shape == "Auto" ? std::string("auto") : shape) : std::string("4:3"));
        set("video", "vsync", b(get("vsync", "1") == "1"));
        static const char *kAniso[] = {"off", "2", "4", "8", "16"};
        set("video", "anisotropic", kAniso[std::clamp(std::atoi(get("tex", "0").c_str()), 0, 4)]);
        static const char *kSharp[] = {"0", "25", "50", "75", "100"};
        set("video", "sharpening", kSharp[std::clamp(std::atoi(get("fx", "0").c_str()), 0, 4)]);
        const std::string aa = get("aa", "Off");
        set("video", "antialias", b(aa == "FXAA"));
        set("video", "edge_aa", b(aa == "Edge AA"));
        // LOCAL PATCH: PCSX2 blending accuracy, Minimum from the Low-end PC preset (no control of its own on the page).
        {
            // LOCAL PATCH: the Graphics and Effects tabs.
            const std::string blend = get("blend", "basic");
            set("video", "blending",
                (blend == "minimum" || blend == "medium" || blend == "high") ? blend : std::string("basic"));
            set("video", "texture_filter", get("texf", "ps2") == "bilinear" ? "bilinear" : "ps2");
            const std::string scrf = get("scrf", "smooth");
            set("video", "filter",
                (scrf == "sharp" || scrf == "scanlines" || scrf == "crt") ? scrf : std::string("smooth"));
            set("video", "dithering", get("dith", "1") == "1" ? "on" : "off");
            set("video", "mipmapping", get("mip", "1") == "1" ? "on" : "off");
            set("video", "upscale_fixes", get("upfix", "1") == "1" ? "on" : "off");
            set("performance", "stats_overlay", b(get("ovl", "1") == "1"));
            set("game", "close_camera", b(get("cam", "0") == "1"));
            set("game", "hide_hud", b(get("hud", "0") == "1"));
            set("game", "hide_cinema_bars", b(get("bars", "1") == "1"));
            set("game", "scarf_collision", b(get("scol", "0") == "1"));
            set("game", "hide_scarf", b(get("noscarf", "0") == "1"));
            set("game", "no_sword_hunger", b(get("nohunger", "0") == "1"));
            set("game", "no_camera_recenter", b(get("norecenter", "0") == "1"));
            set("video", "hud_shape", get("roundhud", "1") == "1" ? "round" : "stretched");
            // LOCAL PATCH (co-op): 2 players, split left / right (vertical) or top / bottom (horizontal), player 2's input.
            set("coop", "enabled", b(get("coop", "0") == "1"));
            set("coop", "split", get("cooptb", "0") == "1" ? "horizontal" : "vertical");
            set("coop", "p2_input", get("p2pad", "0") == "1" ? "pad2" : get("p2kb", "0") == "1" ? "keyboard_shared" : "keyboard");
            // LOCAL PATCH (co-op side select): which device plays for whom, "pad1:p1,kb1:p2,kb2:,pad2:".
            set("coop", "devices", get("coopdev", "pad1:p1,kb1:p2"));
            // LOCAL PATCH (online co-op): hosting only for the one start the Online card's "Host online" asks for
            // (online=1 comes with that start only), so a normal Play never hosts by accident.
            set("online", "mode", get("online", "0") == "1" ? "host" : "");
            if (v.count("lobby"))
                set("online", "lobby", get("lobby", ""));
            // (server browser) the Online card's "List my room publicly" and "Your name"
            set("online", "public", b(get("opub", "0") == "1"));
            if (v.count("oname"))
                set("online", "name", get("oname", ""));
            if (v.count("octl"))
                set("online", "controls", get("octl", "any"));
            {
                const std::string perf = get("coopperf", "auto");
                set("coop", "performance", (perf == "smooth" || perf == "steady") ? perf : std::string("auto"));
                const std::string resp = get("coopresp", "10"); // (2026-12-02: co-op respawn 10 / 30 / off)
                set("coop", "respawn", (resp == "30" || resp == "off") ? resp : std::string("10"));
            }
            set("game", "unlock_all", b(get("unlockall", "0") == "1"));
            set("game", "fair_final_boss", b(get("fairboss", "1") == "1"));
            set("game", "final_boss_health", get("bosshp", "50"));
            set("game", "infinite_health", b(get("infhealth", "0") == "1"));
            set("video", "hd_textures", b(get("hdtex", "1") == "1"));
            set("video", "hd_movies", b(get("hdmov", "1") == "1")); // LOCAL PATCH (HD movies, GitHub #31)
            set("video", "dump_textures", b(get("dumptex", "0") == "1"));
            set("video", "frame_generation", b(get("fg", "0") == "1"));
            set("video", "low_latency", b(get("lowlat", "1") == "1"));
            {
                // LOCAL PATCH (issue #7): the game's volume, 0..100.
                const int vol = std::atoi(get("vol", "100").c_str());
                set("audio", "volume", std::to_string(std::clamp(vol, 0, 100)));
                // LOCAL PATCH (GitHub issue #23): field of view, 70..150 %.
                const int fov = std::atoi(get("fov", "100").c_str());
                set("video", "fov", std::to_string(std::clamp(fov == 0 ? 100 : fov, 70, 150)));
                // LOCAL PATCH: Languages (the European disc's path is set by its own Choose button, not here).
                const auto langCode = [](const std::string &c) {
                    return (c == "ja" || c == "fr" || c == "de" || c == "it" || c == "es") ? c : std::string("en");
                };
                set("language", "voice", langCode(get("lvoice", "en")));
                set("language", "text", langCode(get("ltext", "en")));
                const std::string fgt = get("fgt", "monitor");
                set("video", "framegen_target",
                    (fgt == "120" || fgt == "144" || fgt == "240" || fgt == "360" || fgt == "unlimited") ? fgt : std::string("monitor"));
            }
        }
        // LOCAL PATCH (mod): Hotsuma's scarf colour, "original" or #rrggbb.
        {
            const std::string scarf = scarfColour(get("scarf", "original"));
            set("game", "scarf_color", scarf.empty() ? std::string("original") : scarf);
        }
        set("game", "skip_intro", b(get("mod.intro", "1") == "1"));
        set("game", "studio_intro", b(get("mod.studio", "0") == "1"));
        const std::string fps = get("fps", "60");
        set("video", "fps_target", fps == "Unlocked" ? std::string("unlocked") : (fps == "30" || fps == "50") ? fps : std::string("60"));
        // Fullscreen on: keep exclusive "fullscreen" if that is what the file has, else borderless.
        // LOCAL PATCH: the Window Mode menu (windowed / borderless / fullscreen). Older pages sent the Mod Menu's
        // Fullscreen switch instead.
        const std::string win = get("win", "");
        if (win == "windowed" || win == "borderless" || win == "fullscreen")
            set("video", "window", win);
        else
        {
            const std::string window = read("video", "window", "borderless");
            set("video", "window", get("mod.full", "1") == "1" ? (window == "fullscreen" ? window : std::string("borderless"))
                                                               : std::string("windowed"));
        }
        // LOCAL PATCH: DualSense haptics (the Controller tab). Strength 1..10 on the page, percent in the file.
        set("input", "haptics", b(get("haptics", "1") == "1"));
        set("input", "haptic_strength", std::to_string(std::clamp(std::atoi(get("hapStr", "10").c_str()), 1, 10) * 10));
        set("input", "trigger_resistance", b(get("trig", "1") == "1"));
        set("input", "invert_camera_x", b(get("invX", "0") == "1"));
        set("input", "invert_camera_y", b(get("invY", "0") == "1"));
        for (const char *name : kPadButtons)
        {
            const auto it = v.find(std::string("pbind.") + name);
            if (it != v.end() && padName(it->second))
                set("controls", (std::string("pad_") + name).c_str(), it->second);
        }
        set("performance", "fast_vu", get("mod.fastvu", "0") == "1" ? "on" : "off");
        set("performance", "show_fps", b(get("mod.dbg", "0") == "1"));
        set("audio", "sound_chip", get("mod.legacy", "0") == "1" ? "legacy" : "pcsx2");
        // Effects (Mod Menu): see the [effects] settings in ps2_settings.cpp. Native scaling on keeps "aggressive" if set.
        const std::string scaling = read("effects", "native_scaling", "normal");
        set("effects", "native_scaling",
            get("mod.nscale", "1") == "1" ? (scaling == "aggressive" ? scaling : std::string("normal")) : std::string("off"));
        set("effects", "rr5_dof_fix", b(get("mod.rr5fix", "0") == "1"));
        set("effects", "large_st", get("mod.dropst", "0") == "1" ? "drop" : "keep");
        set("effects", "record_drawing", b(get("mod.record", "0") == "1"));
        for (const Bind &bind : kBinds)
        {
            const auto it = v.find(std::string("bind.") + bind.key);
            if (it != v.end())
                set("controls", bind.key, it->second == "None" ? std::string() : it->second);
        }
        return get("mod.diag", "0") == "1";
    }
}
