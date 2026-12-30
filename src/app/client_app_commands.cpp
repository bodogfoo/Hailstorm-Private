// ClientApp: the original's slash commands that act on the client rather than the connection (the rules
// are game/option_commands.h): the windows (/filter, /note, /map, /loadskin), the
// chat windows (/chatfontsize, /clearchat, /clearallchat, /usercolor), hot buttons (/hotbutton), and the display,
// sound and mouse settings, which go to hailstone.ini as the Options window's do (the original's eqclient.ini
// [Defaults] / [Options]). GameConnection::run_slash_command hands them here (set_client_commands).
//

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <format>
#include <limits>
#include <sstream>

#include <imgui.h>

#include "app/chat_tabs_command.h"
#include "app/client_app_internal.h"
#include "app/lua_ui.h"
#include "app/lua_ui_windows.h"
#include "combat/class_profiles.h"
#include "combat/profile_migration.h"
#include "core/ascii_case.h"
#include "core/group_profile.h"
#include "core/msvc_atoi.h"
#include "game/chat_windows.h"
#include "game/companion_call.h"
#include "game/hotbuttons.h"
#include "game/item_compare.h"
#include "game/item_moves.h"
#include "game/mechanics/character.h"
#include "game/option_commands.h"
#include "game/server_ext.h"
#include "game/slash_commands.h"
#include "game/xtarget.h"
#include "mq/rgmercs_bridge.h"
#include "platform/paths.h"

namespace hailstone::app {

namespace client_internal {

static net::ItemSlot find_bridle_item(const game::Inventory& inventory) {
    auto is_bridle = [](std::string_view name) {
        std::string low(name);
        std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return low.find("bridle") != std::string::npos;
    };
    for (const auto& [key, item] : inventory.items()) {
        if (key.first != net::kInvPossessions) continue;
        if (is_bridle(item.name)) return net::ItemSlot::possessions(key.second);
        for (const auto& bag : item.contents) {
            if (is_bridle(bag.item.name))
                return net::ItemSlot::possessions(key.second, static_cast<std::int16_t>(bag.index));
        }
    }
    return net::ItemSlot::invalid();
}

// Cmd_xtarget @0x4e4780 (the usage: Cmd_xtarget_PrintUsage @0x4e3530). Up to three
// words (GetNextCmdArg). A first word starting with a digit targets that slot (1-based); "show" (any prefix of it)
// shows the window with "on", hides it with "off", else toggles it; "target <n>" targets slot n; "add" puts the
// target (a player 2, an NPC 3, by name) in the first auto hater slot; "remove" turns the last specific slot back
// into an auto hater, "remove target" every specific slot holding the target; "set <n> <type or name>" sets slot n
// to a type (XTarget_ParseTargetType; CurrentTarget takes the target) or to an existing player or NPC by that
// name; "auto" (any prefix) sets the auto add flag ("on", "off", else toggled), which the window stores.
void ClientApp::xtarget_command(const std::string& args) {
    net::GameConnection& c = *conn_;
    const std::uint32_t expansions = c.profile() ? c.profile()->expansions : 0;
    if (!(expansions & 0x8000)) {
        c.show_chat("In order to gain access to this feature, you must purchase the EverQuest expansion: Underfoot.");
        return;
    }
    auto usage = [&] {
        static constexpr std::pair<const char*, int> kUsage[] = {
            {"/xtarget USAGE:", 15},
            {"/xtarget show <on/off>", 15},
            {" /xtarget show is used to toggle the visiblity of the window", 15},
            {"\t---example: /xtarget show on", 15},
            {"", -1},
            {"/xtarget set <slot> <role>", 15},
            {"OR: /xtarget set <slot> <player_name>", 15},
            {" /xtarget set is used to assign a role, player, or NPC to a specific slot", 15},
            {"\t---example: /xtarget set 3 grouptank ", 15},
            {"\t---example: /xtarget set 3 Lorudan ", 15},
            {"", -1},
            {"/xtarget target <slot>", 15},
            {" /xtarget target is used to select a target at a specific slot", 15},
            {"\t---example: /xtarget target 7", 15},
            {"\t---shortcut example: /xtarget 7", 15},
            {"", -1},
            {"/xtarget auto <on/off>", 15},
            {" /xtarget auto is used to toggle auto-hater-targeting", 15},
            {"\t---example: /xtarget auto on", 15},
            {"", -1},
            {"/xtarget add", 15},
            {" /xtarget add will add current target to your next available slot", 15},
            {"", -1},
            {"/xtarget remove", 15},
            {" /xtarget remove will remove the last added target", 15},
            {"\t---example: /xtarget remove", 15},
            {" /xtarget remove target will remove targeted player from slots not using rolls (specific PC/NPC slots)", 15},
            {"\t---example: /xtarget remove target", 15},
        };
        for (auto [text, color] : kUsage) c.show_chat(text, color < 0 ? 0u : static_cast<std::uint32_t>(color));
    };
    if (args.empty()) {
        c.show_chat("You must enter a valid Extended Target command.", 0xd);
        usage();
        return;
    }
    std::string word[3];
    std::string_view rest = args;
    for (auto& w : word) {
        w = game::next_cmd_arg(rest).substr(0, 0x7f);
        if (w.empty()) break;
    }
    auto prefix = [](const std::string& w, std::string_view of, std::size_t n) { // strnicmp(w, of, n) == 0
        for (std::size_t i = 0; i < n; ++i) {
            char a = i < w.size() ? w[i] : 0, b = i < of.size() ? of[i] : 0;
            if (std::tolower(static_cast<unsigned char>(a)) != std::tolower(static_cast<unsigned char>(b))) return false;
            if (!a) break;
        }
        return true;
    };
    auto digit = [](const std::string& w) { return !w.empty() && w[0] >= '0' && w[0] <= '9'; }; // Utf8IsDigit
    const game::XTargetState& list = c.xtargets();
    const int count = static_cast<int>(list.slots.size());
    auto range = [&] {
        c.show_chat(std::format("Slot_number must be between 1 and {} (your current maximum number of slots).", count));
    };
    auto target_slot = [&](const std::string& w) {
        // In 64 bits: "2147483648" is INT_MIN, and INT_MIN - 1 overflowed.
        const std::int64_t n = std::int64_t{core::msvc_atoi(w)} - 1;
        if (n < 0 || n >= count) return range();
        c.target_xtarget(static_cast<int>(n));
    };
    auto incorrect = [&] { c.show_chat("Incorrect Usage. Type /xtarget for correct usage.", 0xd); };
    const game::Spawn* target = nullptr;
    if (auto it = c.world().spawns.find(c.world().target_id); it != c.world().spawns.end()) target = &it->second;
    // A player 2, an NPC 3; corpses none.
    auto specific = [](const game::Spawn& s) -> std::optional<std::uint32_t> {
        if (s.is_corpse) return std::nullopt;
        return s.is_npc ? game::kXTargetSpecificNpc : game::kXTargetSpecificPc;
    };
    if (digit(word[0])) return target_slot(word[0]);
    if (prefix(word[0], "show", word[0].size())) {
        if (!ui_api_) return;
        if (prefix(word[1], "off", 3)) ui_api_->show("ExtendedTargetWnd", false);
        else if (prefix(word[1], "on", 2)) ui_api_->show("ExtendedTargetWnd", true);
        else ui_api_->toggle("ExtendedTargetWnd");
        return;
    }
    if (prefix(word[0], "target", 6)) {
        if (!digit(word[1])) return incorrect();
        return target_slot(word[1]);
    }
    if (prefix(word[0], "add", 3)) {
        if (!target || target->name.empty()) return;
        int slot = game::xtarget_first_auto_hater_slot(list, [&c](int i) { return c.xtarget_slot_hidden(i); });
        auto type = specific(*target);
        if (slot < 0 || !type) return;
        c.xtarget_request(slot, *type, target->name);
        return;
    }
    if (prefix(word[0], "remove", 6)) {
        if (prefix(word[1], "target", 6)) c.remove_target_xtargets();
        else c.remove_last_xtarget();
        return;
    }
    if (prefix(word[0], "set", 3)) {
        if (!digit(word[1])) return incorrect();
        const std::int64_t wide = std::int64_t{core::msvc_atoi(word[1])} - 1;
        if (wide < 0) return incorrect();
        const int slot = static_cast<int>(wide);
        std::uint32_t type = 0;
        std::string name;
        if (auto parsed = game::parse_xtarget_type(word[2])) {
            type = *parsed;
            if (type == game::kXTargetSpecificPc) { // CurrentTarget
                if (!target || target->name.empty()) return;
                auto t = specific(*target);
                if (!t) return;
                type = *t;
                name = target->name;
            }
        } else {
            // PlayerManagerClient::GetSpawnByName: the name as typed is sent.
            const game::Spawn* who = nullptr;
            for (const auto& [id, s] : c.world().spawns)
                if (game::same_no_case(s.name, word[2])) {
                    who = &s;
                    break;
                }
            if (!who) {
                c.show_chat("That is neither a valid slot type nor an existing player or NPC name.", 0xd);
                return incorrect();
            }
            auto t = specific(*who);
            if (!t) return;
            type = *t;
            name = word[2];
        }
        if (slot >= count) return range();
        c.xtarget_request(slot, type, name);
        return;
    }
    if (prefix(word[0], "auto", word[0].size())) {
        bool on = prefix(word[1], "off", 3) ? false : prefix(word[1], "on", 2) ? true : !list.auto_haters;
        c.set_xtarget_auto_haters(on); // the window stores its settings (StoreIniInfo) when it sees the change
        return;
    }
    incorrect();
}

bool ClientApp::client_command(std::string_view h, const std::string& args) {
    if (!conn_) return false;
    net::GameConnection& c = *conn_;
    auto eqstr = [&](std::uint32_t id) { return c.strings().format(id, {}); };
    auto save = [&] { config_.save(config_path_); };
    const std::string off = eqstr(12946), on = eqstr(12947);

    // ---- windows
    if (h == "Hailstone_abilitybook") {
        // The Ability Book (game/ability_book.h): no argument shows or hides it; "auto" toggles autoskill, "auto on"
        // / "auto off" set it.
        if (!ui_api_) return true;
        std::string_view rest = args;
        std::string word = game::next_cmd_arg(rest);
        for (char& ch : word) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (word.empty()) {
            ui_api_->show("AbilityBookWnd", !ui_api_->shown("AbilityBookWnd"));
        } else if (word == "auto") {
            std::string to = game::next_cmd_arg(rest);
            for (char& ch : to) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            ui_api_->click_child("AbilityBookWnd", to == "on" ? "AutoskillOn" : to == "off" ? "AutoskillOff" : "AutoskillToggle");
        } else {
            c.show_chat("Usage: /abilitybook [auto [on|off]]", 15);
        }
        return true;
    }
    if (h == "Hailstone_camera") {
        camera_command(args);
        return true;
    }
    if (h == "Hailstone_combat") {
        run_slash_combat(args);
        return true;
    }
    if (h == "Hailstone_estop") {
        std::string msg;
        handle_combat_command("estop", {}, msg);
        c.show_chat(msg.empty() ? "Emergency stop activated." : msg, 0xd);
        return true;
    }
    if (h == "Hailstone_finditem") {
        // The Advanced Inventory (/finditem, /advi): no argument shows or hides it; text opens it searching for that
        // (its filters cleared, so the search covers everything the character has).
        if (!ui_api_) return true;
        std::string text = args;
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.pop_back();
        if (text.empty()) {
            ui_api_->toggle("InventoryManagerWnd");
        } else {
            ui_host_.item_search = text;
            ui_api_->show("InventoryManagerWnd", true);
        }
        return true;
    }
    if (h == "Cmd_xtarget") {
        xtarget_command(args);
        return true;
    }
    if (h == "Cmd_filter") {
        // Cmd_filter @0x4e83a0: the options window shown on its chat filter page (4).
        if (ui_api_) {
            ui_api_->show("OptionsWindow", true);
            ui_api_->set_tab_page("OptionsWindow", "OPTW_OptionsSubwindows", 4);
        }
        return true;
    }
    if (h == "Cmd_note") {
        // Cmd_note @0x4f5e50: no text opens the notes window; text is added to it (13224 when that fails).
        if (!ui_api_) return true;
        if (args.empty()) ui_api_->show("PlayerNotesWindow", true);
        else if (!ui_api_->add_player_note(args)) c.show_eqstr(13224);
        return true;
    }
    if (h == "Cmd_map") {
        if (ui_api_)
            for (std::uint32_t id : ui_api_->map_command(args)) c.show_eqstr(id);
        return true;
    }
    if (h == "Cmd_loadskin") {
        // Cmd_loadskin @0x4f31e0: the skin is this client's user interface (ui/<pack>). No argument: the load-skin
        // window (LoadskinWnd, app/lua_ui_layout.cpp: the user interfaces). Not while the give, trade or send-money window is
        // open (3192, colour 0xf). "<skin> [flag]" writes the skin (the server's UI choice, as the Options window
        // does), says 3125 and loads it before the next frame; the flag (reload the window settings) is not used: the
        // window places are the character's and stay. (Its zone check, zone type 0xbc: 6028, has no such zone here.)
        if (!ui_api_) return true;
        if (args.empty()) {
            ui_api_->show("LoadskinWnd", true);
            return true;
        }
        if (ui_api_->shown("GiveWnd") || ui_api_->shown("TradeWnd") || c.trade().has_value()) {
            c.show_eqstr(3192, {}, 0xf);
            return true;
        }
        std::string_view rest = args;
        std::string skin = game::next_cmd_arg(rest);
        if (skin.empty()) return c.show_eqstr(3124), true;
        c.show_eqstr(3125, {skin});
        for (std::size_t i = 0; i < ui_packs_.size(); ++i)
            if (game::same_no_case(ui_packs_[i].id, skin) || game::same_no_case(ui_packs_[i].name, skin)) {
                select_ui_pack(ui_packs_[i].id);
                return true;
            }
        log::warn("/loadskin: no user interface named {}", skin);
        return true;
    }

    if (h == "Cmd_copylayout") {
        // Cmd_copylayout @0x4f33d0: no argument opens the layout copy window
        // (LayoutCopyWindow, app/lua_ui_layout.cpp); not while the give, trade or send-money window is open (3192,
        // colour 0xf); "usage" / "help" print 6335; "restore" is the screen's size as "%dx%d", else the first two
        // words are the size and the ini file (none: the current one; neither: 6335). It prints 6336 and copies
        // (UiHost::copy_layout, the boxes off). The ini file is UI_<name>_<server>.ini, default(s).ini or a
        // character's name here; the posted message's own reading of it (WndProc 0x4646) is not decoded
        // (docs/unknowns.md).
        if (!ui_api_) return true;
        if (args.empty()) {
            ui_api_->show("LayoutCopyWindow", true);
            return true;
        }
        if (ui_api_->shown("GiveWnd") || ui_api_->shown("TradeWnd") || c.trade().has_value()) {
            c.show_eqstr(3192, {}, 0xf);
            return true;
        }
        if (game::same_no_case(args, "usage") || game::same_no_case(args, "help")) return c.show_eqstr(6335), true;
        std::string resolution, ini;
        if (game::same_no_case(args, "restore")) {
            resolution = std::format("{}x{}", static_cast<int>(ImGui::GetIO().DisplaySize.x), static_cast<int>(ImGui::GetIO().DisplaySize.y));
        } else {
            std::string_view rest = args;
            resolution = game::next_cmd_arg(rest);
            ini = game::next_cmd_arg(rest);
        }
        if (resolution.empty()) return c.show_eqstr(6335), true;
        std::vector<UiHost::LayoutSource> sources = ui_host_.layout_sources ? ui_host_.layout_sources() : std::vector<UiHost::LayoutSource>{};
        auto names = [&](const UiHost::LayoutSource& s) {
            if (ini.empty()) return s.file == ui_api_->layout_file();
            if (s.label == "Defaults.ini") return game::same_no_case(ini, "defaults.ini") || game::same_no_case(ini, "default.ini");
            return game::same_no_case(ini, s.label) || game::same_no_case(ini, "UI_" + s.label + "_" + char_view_.server_name + ".ini");
        };
        UiHost::LayoutSource from;
        from.mode = game::same_no_case(resolution, "windowed") ? "Windowed" : resolution;
        from.label = ini.empty() ? "UI.ini" : ini;
        for (const auto& s : sources)
            if (names(s)) {
                from.file = s.file;
                from.label = s.label;
                break;
            }
        // An ini no source names is looked for beside the current layout file, by its bare name only: a path (a
        // folder, "..", a drive) is no layout, and copy_layout gives 6338 for the empty file as for a missing one.
        if (from.file.empty()) {
            if (ini.empty()) from.file = ui_api_->layout_file();
            else if (game::bare_file_name(ini) && !ui_api_->layout_file().empty())
                from.file = ui_api_->layout_file().parent_path() / ini;
        }
        c.show_eqstr(6336, {from.label, resolution});
        if (ui_host_.copy_layout)
            if (auto refused = ui_host_.copy_layout(from, {})) c.show_eqstr(refused->first, refused->second);
        return true;
    }

    // ---- chat windows
    if (h == "Hailstone_chattabs") {
        run_chat_tabs_command(c, args);
        return true;
    }
    if (h == "Cmd_chatfontsize") {
        // Cmd_chatfontsize @0x4e9a10: atoi 0..10 for the active chat window (a word that is not a number is 0);
        // otherwise 13270 (colour 0x111, to the active window in the original).
        if (!args.empty()) {
            auto size = static_cast<std::uint32_t>(game::eq_atoi(args));
            if (size <= 10) {
                set_active_chat_font(static_cast<int>(size));
                return true;
            }
        }
        c.show_eqstr(13270, {}, 0x111);
        return true;
    }
    if (h == "Cmd_clearchat" || h == "Cmd_clearallchat") {
        clear_chat_windows(h == "Cmd_clearallchat");
        return true;
    }
    if (h == "Cmd_usercolor") {
        // Cmd_usercolor @0x4e9b60 (game::usercolor_command): a help page, or the colour set (SetUserDefinedColor with
        // index - 1, which ignores anything outside 0..98) and kept (User_<n>_Red / _Green / _Blue in chat.ini).
        game::UserColor u = game::usercolor_command(args);
        if (u.page) {
            for (const char* line : game::usercolor_help_lines(*u.page)) c.show_chat(line, 0x111);
            return true;
        }
        // Hailstone's extended colours (indices 99..152) are not /usercolor's: the original's 100 is a no-op still.
        if (u.index - 1 >= game::kChatUserColorCountRoF2) return true;
        std::uint32_t rgb = u.reset ? default_user_color_rgb(u.index - 1)
                                    : static_cast<std::uint32_t>(u.red << 16 | u.green << 8 | u.blue);
        set_user_color(ui_host_, u.index - 1, rgb);
        return true;
    }
    if (h == "Cmd_hotbutton") {
        // Cmd_hotbutton @0x4f79b0: a social made from the line (game::hotbutton_command), put on the cursor (the
        // original's 0x4ea9f0 with start -1); 13282 made, 13283 not; no name the usage.
        game::HotButtonCommand hb = game::hotbutton_command(args);
        if (hb.usage) {
            for (std::uint32_t id = game::kStrHotButtonUsage; id <= game::kStrHotButtonUsage + 3; ++id) c.show_eqstr(id);
            return true;
        }
        int index = actions_ui_ ? actions_ui_->store_social(hb.name, hb.line, hb.color) : -1;
        if (index >= 0) {
            game::HotButton b;
            b.type = game::HotButtonType::Social;
            b.slot = index;
            ui_host_.cursor_button = b;
            ++ui_host_.cursor_serial;
        }
        c.show_eqstr(index >= 0 ? game::kStrHotButtonMade : game::kStrHotButtonFailed);
        return true;
    }

    // ---- display
    if (h == "Cmd_shownames") {
        // Cmd_shownames @0x4eb0f0: the line first, then the names (CDisplay::ToggleCharacterNameSprites) and the
        // level (__ShowNames, the name sprite's parts: draw_nameplates); ShowNamesLevel and PCNames kept.
        game::ShowNames n = game::shownames_command(args, off);
        c.show_eqstr(n.eqstr, {}, 0x111);
        if (n.usage) return true;
        pc_names_ = !n.off;
        if (!n.off) show_names_ = n.level;
        config_.set_int("display.show_names", n.off ? 0 : n.level);
        config_.set_bool("display.pc_names", pc_names_);
        save();
        return true;
    }
    if (h == "Cmd_showspelleffects") {
        // Cmd_showspelleffects @0x4e5780: "off" turns the spell particles off, any other word on; no word the usage
        // (13168, 13169); then the state (13170 / 13171). ShowSpellEffects kept.
        if (!args.empty()) {
            spell_effects_ = !game::same_no_case(args, off);
            config_.set_bool("display.spell_effects", spell_effects_);
            save();
        } else {
            c.show_eqstr(13168);
            c.show_eqstr(13169);
        }
        c.show_eqstr(spell_effects_ ? 13170 : 13171);
        return true;
    }
    if (h == "Cmd_dynamiclights") {
        // Cmd_dynamiclights @0x4e98f0: off / on (3 / 2 characters) / toggle; ShowDynamicLights kept; 13268 / 13269
        // (colour 0x111) say it takes effect at the next zone.
        bool lights = config_.get_bool("display.dynamic_lights", true);
        switch (game::off_on_toggle(args, off, on)) {
        case game::Switch::Off: lights = false; break;
        case game::Switch::On: lights = true; break;
        case game::Switch::Toggle: lights = !lights; break;
        }
        config_.set_bool("display.dynamic_lights", lights);
        save();
        c.show_eqstr(lights ? 13268 : 13269, {}, 0x111);
        return true;
    }
    if (h == "Cmd_showgrass") {
        // Cmd_showgrass @0x4e6da0: on / off when it is not so already (13179 / 13182; 13181 / 13183 when it is);
        // anything else the usage (13184) and the state. ShowGrass kept.
        bool grass = grass_;
        if (!args.empty() && (game::same_no_case(args, on) || game::same_no_case(args, off))) {
            bool want = game::same_no_case(args, on);
            if (grass == want) {
                c.show_eqstr(want ? 13181 : 13183);
            } else {
                grass_ = want; // the scene's virtual +0xb8: the flora drawn or not
                config_.set_bool("display.grass", want);
                save();
                c.show_eqstr(want ? 13179 : 13182);
            }
            return true;
        }
        c.show_eqstr(13184);
        c.show_eqstr(grass ? 13179 : 13182);
        return true;
    }
    if (h == "Cmd_shadows") {
        // Cmd_shadows @0x4de880: "on" turns shadows on (7002; here the Options window's shadows at Medium when they
        // were off) and a number after it is the shadow clip distance (0..100, ShadowClipPlane); "off" (7003);
        // anything else 7001.
        std::string_view rest = args;
        std::string first = game::next_cmd_arg(rest).substr(0, 0x27), second = game::next_cmd_arg(rest).substr(0, 0x27);
        if (game::same_no_case(first, on)) {
            if (display_option("shadows").value_or(0) == 0) set_display_option("shadows", 2);
            c.show_eqstr(7002);
            if (game::is_numeric_string(second)) {
                shadow_clip_plane_ = std::clamp(game::eq_atoi(second), 0, 100);
                config_.set_int("display.shadow_clip_plane", shadow_clip_plane_);
                save();
            }
        } else if (game::same_no_case(first, off)) {
            set_display_option("shadows", 0);
            c.show_eqstr(7003);
        } else {
            c.show_eqstr(7001);
        }
        return true;
    }
    if (h == "Cmd_particledensity") {
        // Cmd_particledensity @0x4ea740: 0..3 or OFF / LOW / MED / HIG(H); the line repeats the argument.
        // Cmd_particledensity_Set: the zone's particle clouds' density (EnvironmentParticleDensity).
        auto level = game::particle_density(args);
        if (!level) return c.show_chat(game::kParticleDensityUsage), true;
        set_particle_density("environment", game::particle_density_value(*level));
        save();
        c.show_chat(game::particle_density_line(args));
        return true;
    }
    if (h == "Cmd_viewport") {
        // Cmd_viewport @0x4eb380 (game::viewport_command): set, reset, or else the current one and the usage
        // (colour 0x111). The 3D view is drawn in it from the next frame (CDisplay::UpdateCameraFov; update_view_area),
        // kept as display.viewport (the original: the UI ini's ViewPort section per resolution). The screen is the
        // window, in its own coordinates (the UI's).
        ImVec2 screen = ImGui::GetIO().DisplaySize;
        auto sw = static_cast<std::int32_t>(screen.x), sh = static_cast<std::int32_t>(screen.y);
        if (auto v = game::viewport_command(args, sw, sh)) {
            viewport_ = *v;
            config_.set("display.viewport", game::viewport_text(*v));
            save();
            return true;
        }
        // The current one: the globals as the frame drew them (the whole screen without one).
        game::Viewport now;
        now.v = {static_cast<std::int32_t>(view_area_.x), static_cast<std::int32_t>(view_area_.y),
                 static_cast<std::int32_t>(view_area_.x + view_area_.w), static_cast<std::int32_t>(view_area_.y + view_area_.h),
                 0, 0, 100, 100};
        if (viewport_) {
            for (int k = 4; k < 8; ++k) now.v[k] = viewport_->v[k];
            if (!viewport_->scaled()) now.v[6] = now.v[7] = 0;
        }
        c.show_chat(game::viewport_line(now), 0x111);
        c.show_eqstr(game::kStrViewportUsage, {}, 0x111);
        return true;
    }
    if (h == "Cmd_indicator") {
        // Cmd_indicator @0x5c5530: the target indicator off / on (__stricmp) for this session (its flag, which
        // Show3dTargetIndicator sets at the start); "on" reads TargetIndicator.ini again.
        if (args.empty()) return true;
        if (game::same_no_case(args, off)) {
            c.set_client_option_for_session(game::ClientOption::ShowTargetRing, 0);
        } else if (game::same_no_case(args, on)) {
            c.set_client_option_for_session(game::ClientOption::ShowTargetRing, 1);
            target_indicator_.reset();
        }
        return true;
    }
    if (h == "Cmd_fullscreen") {
        // Cmd_fullscreen @0x478140: "on" when windowed, "off" when full screen, "toggle" either way.
        bool full = video_option("window_mode").value_or(0) != 0;
        bool want = full;
        if (game::same_no_case(args, "on")) want = true;
        else if (game::same_no_case(args, "off")) want = false;
        else if (game::same_no_case(args, "toggle")) want = !full;
        if (want != full) set_video_option("window_mode", want ? 2 : 0);
        return true;
    }
    if (h == "Cmd_fontface") {
        // Cmd_fontface @0x4de560: no face 3378 (colour 0xf); else Fonts / Font.<language>.0 (kept as ui.font_face).
        if (args.empty()) return c.show_eqstr(3378, {}, 0xf), true;
        config_.set("ui.font_face", args);
        save();
        apply_font_face(); // the font manager's +0x90: every UI font in the face from the next frame
        return true;
    }

    // ---- sound and mouse
    if (h == "Cmd_combatmusic") {
        // Cmd_combatmusic @0x4e5880: "off" off, any other word on (CombatMusic); no word 7523; then 7524 / 7525.
        if (!args.empty()) set_option_value("combat_music", game::same_no_case(args, off) ? 0 : 1);
        else c.show_eqstr(7523);
        c.show_eqstr(option_value("combat_music").value_or(1) ? 7524 : 7525);
        return true;
    }
    if (h == "Cmd_reversesound") {
        // Cmd_reversesound @0x4e81e0: "normal" (4 characters) / "reverse" (3) swap the stereo channels back or over;
        // no word 13214 and 13215; then the state (13217 / 13218); ReverseSound kept either way.
        bool reverse = option_value("reverse_sound").value_or(0) != 0;
        if (args.empty()) {
            c.show_eqstr(13214);
            c.show_eqstr(13215);
        } else if (game::starts_no_case(args, eqstr(13120), 4)) {
            reverse = false;
        } else if (game::starts_no_case(args, eqstr(13216), 3)) {
            reverse = true;
        }
        c.show_eqstr(reverse ? 13217 : 13218);
        set_option_value("reverse_sound", reverse ? 1 : 0);
        return true;
    }
    if (h == "Cmd_mixahead") {
        // Cmd_mixahead @0x4f5230: 1..100 kept (SoundMixAhead); else 7528; then 7529 with the value.
        // EqSoundManager::SetMixAhead: the output's buffer (audio::mix_ahead_ms).
        audio::AudioSettings settings = audio_ ? audio_->settings() : audio::load_audio_settings(config_);
        int value = settings.mix_ahead;
        if (auto v = game::mixahead_value(args)) {
            value = settings.mix_ahead = *v;
            if (audio_) audio_->set_settings(settings);
            audio::store_audio_settings(settings, config_);
            save();
        } else {
            c.show_eqstr(game::kStrMixAheadUsage);
        }
        c.show_eqstr(game::kStrMixAhead, {std::to_string(value)});
        return true;
    }
    if (h == "Cmd_mousespeed") {
        // Cmd_mousespeed @0x4f5130: a number kept as the pointer speed (MousePointerSpeedMod, the argument as typed);
        // else 13165, 13166; then 13167 with the value. A deliberate change: the number is held to 0..10, the range
        // eqclient.ini's is read in (game::held_pointer_speed), and that is what is applied, saved and shown.
        int value = window_.pointer_speed();
        if (game::is_numeric_string(args)) {
            value = game::held_pointer_speed(game::eq_atoi(args));
            set_pointer_speed(value);
            config_.set_int("mouse.pointer_speed", value);
            save();
        } else {
            c.show_eqstr(game::kStrMouseSpeedUsage);
            c.show_eqstr(game::kStrMouseSpeedUsage + 1);
        }
        c.show_eqstr(game::kStrMouseSpeed, {std::to_string(value)});
        return true;
    }
    return client_info_command(h, args);
}

// Reads combat.native.* and decides which engine owns this character. Called at
// a zone load and on /hcombat reload, so a changed flag takes effect there rather
// than mid-fight. Setting no flag leaves combat_selection_ unset and the native
// controller behaves as it did before the flags existed.
void ClientApp::refresh_combat_engine_selection(std::string_view group_id, std::string_view character_name) {
    if (!combat_engine_) return;
    combat_selection_group_.assign(group_id);
    combat_selection_character_.assign(character_name);
    const bool legacy_requested = automation_ && automation_->scripts().running("rgmercs");
    combat_selection_ = combat::resolve_engine_from_settings(config_, group_id, character_name, legacy_requested);
    if (combat_selection_) {
        log::info("combat: engine selection {} ({}), legacy {}, suppressed {}",
                  combat::combat_engine_kind_name(combat_selection_->kind), combat_selection_->detail,
                  legacy_requested ? "requested" : "not running", combat_selection_->suppressed_reason);
    }
}

// One gate per tick. The legacy add-on is stood down (paused, not stopped, so the
// player can resume it) the first time the native engine owns the character, and
// only while the native engine keeps that ownership. Nothing is done when no
// flag is set, which is how every existing install behaves.
void ClientApp::enforce_combat_engine_ownership(std::uint64_t now_ms) {
    if (!combat_selection_) {
        combat_gate_.reset();
        return;
    }
    combat_gate_.begin_tick(*combat_selection_, now_ms);
    if (combat::legacy_may_issue_actions(*combat_selection_)) {
        legacy_stand_down_logged_ = false;
        return;
    }
    if (!automation_ || !combat::native_may_issue_actions(*combat_selection_)) return;
    // Re-checked every tick, not latched once: RGMercs restarts itself (a reload, an
    // error repair, the autoload at a new zone), and a one-shot pause left it running
    // and competing with the native engine -- which the dashboard then reported,
    // truthfully, as rgmercs:RUNNING.
    const auto scripts = automation_->scripts().list();
    const auto it = std::find_if(scripts.begin(), scripts.end(),
                                 [](const auto& script) { return script.name == "rgmercs"; });
    const combat::LegacyScriptState state =
        it == scripts.end() ? combat::LegacyScriptState::Absent
                            : combat::legacy_script_state_from_status(it->status);
    if (combat::plan_legacy_stand_down(combat_selection_, state) != combat::LegacyStandDown::PauseNow) return;
    if (!automation_->scripts().pause("rgmercs", true)) return;
    automation_->rgmercs().set_script_status("paused", "Native Hailstone engine owns this character");
    if (!legacy_stand_down_logged_) {
        legacy_stand_down_logged_ = true;
        log::info("combat: native engine owns this character; legacy rgmercs paused");
    }
}

// One client's answer to the commander's All Assist Me and reload (bus verb
// /hengine, from handle_commander_command). Whichever engine owns this character
// applies it: the native engine takes the assist target into its own profile (and
// saves it, so a zone change keeps it), and RG Mercs is asked to reload ONLY where
// it owns the character -- reloading it under the native engine is what used to
// bring the add-on back after the gate had paused it.
bool ClientApp::handle_engine_command(std::string_view action, std::string_view arg, std::string& out_msg) {
    if (!combat_selection_ || !player_ready_ || screen_ != Screen::InGame) {
        out_msg = "not in game yet; skipped";
        return true;
    }
    const bool native_owns = combat::native_may_issue_actions(*combat_selection_);
    const std::string local_char = conn_ ? conn_->character_name() : std::string();

    if (action == "assist") {
        if (arg.empty()) {
            out_msg = "usage: /hengine assist <character>";
            return false;
        }
        if (native_owns) {
            if (!combat_engine_) {
                out_msg = "native engine unavailable";
                return false;
            }
            // The leader does not assist itself: it picks the target the others take.
            const auto same_name = [](std::string_view a, std::string_view b) {
                return a.size() == b.size() &&
                       std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
                           return std::tolower(static_cast<unsigned char>(x)) ==
                                  std::tolower(static_cast<unsigned char>(y));
                       });
            };
            const std::string target = same_name(arg, local_char) ? std::string() : std::string(arg);
            std::string msg;
            if (!handle_combat_command("assist_target", target, msg)) {
                out_msg = msg;
                return false;
            }
            // Persisted through the same guarded path as /combat save, so a zone
            // change or a profile reload keeps the assist list the button just set.
            std::string save_msg;
            if (!handle_combat_command("save", std::string(), save_msg)) {
                out_msg = std::format("native engine: assist -> {}{}",
                                      target.empty() ? "self" : target,
                                      save_msg.empty() ? std::string() : std::format(" (not saved: {})", save_msg));
                return false;
            }
            out_msg = target.empty() ? std::format("native engine: {} leads; no assist target set", local_char)
                                     : std::format("native engine: assist -> {}", target);
            return true;
        }
        // RG Mercs owns this character: its binds, then the reload that makes the
        // new assist list live (the behaviour All Assist Me always had).
        const std::vector<std::string> commands = {
            "/rglua assistclear",
            "/rglua set UseAssistList true",
            "/rglua assistadd " + std::string(arg),
            "/script reload rgmercs",
        };
        for (const auto& command : commands) {
            ipc::CommandPacket pkt;
            pkt.target = session_id_;
            pkt.command = command;
            const auto ack = handle_bus_command(pkt);
            if (!ack.ok) {
                out_msg = std::format("{} failed: {}", command, ack.message);
                return false;
            }
        }
        out_msg = std::format("RGMercs: assist -> {}", arg);
        return true;
    }

    if (action == "reload") {
        if (native_owns) {
            out_msg = "native engine owns this character; RG Mercs was not reloaded";
            return true;
        }
        ipc::CommandPacket pkt;
        pkt.target = session_id_;
        pkt.command = "/script reload rgmercs";
        const auto ack = handle_bus_command(pkt);
        out_msg = ack.ok ? "RGMercs reloaded" : std::format("RGMercs reload failed: {}", ack.message);
        return ack.ok;
    }

    out_msg = "usage: /hengine assist <character> | reload";
    return false;
}

void ClientApp::load_combat_profile_for_zone(const std::filesystem::path& char_dir,
                                             std::string_view class_short) {
    if (!combat_engine_) return;
    combat_char_dir_ = char_dir;
    const std::string group_id = active_group_profile_ ? active_group_profile_->id : opts_.profile;
    const std::string character_name = conn_ ? conn_->character_name() : std::string();

    // Group1-4 identity: a box launched with --profile/--slot knows which slot it
    // is, and that slot names the role it was launched as. The character's own
    // class wins when it is known; the slot fills the gap when the world has not
    // told us the class yet (login, char select, a class the client cannot read),
    // and a disagreement is logged rather than silently overridden.
    std::string effective_class(class_short);
    combat_slot_label_.clear();
    if (active_group_profile_) {
        if (const core::GroupSlot* slot = core::resolve_group_slot(*active_group_profile_, opts_.slot)) {
            std::string slot_class = combat::class_short_from_legacy_role(slot->class_role);
            if (slot_class.empty()) slot_class = combat::class_short_from_legacy_role(slot->combat_profile);
            const std::string slot_name = slot->session_id.empty() ? std::to_string(slot->slot_number) : slot->session_id;
            combat_slot_label_ = std::format("{}/{}", active_group_profile_->id, slot_name);
            if (!slot_class.empty()) {
                combat_slot_label_ += std::format(" ({})", slot_class);
            }
            if (effective_class.empty() && !slot_class.empty()) {
                effective_class = slot_class;
                log::info("combat: class {} taken from group slot {}", effective_class, combat_slot_label_);
            } else if (!slot_class.empty() &&
                       slot_class != combat::class_short_from_legacy_role(effective_class)) {
                log::info("combat: group slot {} declares {}; the character's own class {} is used",
                          combat_slot_label_, slot_class, effective_class);
            }
        }
    }

    refresh_combat_engine_selection(group_id, character_name);
    combat::CombatProfile prof;
    std::string err;
    if (!combat::resolve_character_combat_profile(platform::data_dir(), char_dir, group_id,
                                                effective_class, prof, err)) {
        log::warn("combat: profile load note: {}", err);
        prof = combat::default_combat_profile_for_class(effective_class);
    }
    if (!char_dir.empty()) {
        combat::migrate_imported_combat_settings(platform::data_dir(), char_dir / "hailstone.ini", prof);
        if (prof.profile_path.empty()) {
            prof.profile_path = (char_dir / "combat_profile.ini").string();
        }
    }

    // native_class_profiles: the class table is the source of truth for what the
    // class casts, instead of the generic per-class default. Only when the gate
    // says the native engine owns this character, so a saved RGMercs profile is
    // untouched for anyone who has not opted in.
    if (combat_selection_ && combat::native_may_issue_actions(*combat_selection_) &&
        combat_selection_->effective_flags.native_class_profiles) {
        combat::CombatProfile native_prof;
        std::string native_err;
        if (combat::build_native_combat_profile(effective_class, native_prof, native_err)) {
            native_prof.profile_path = prof.profile_path;
            prof = std::move(native_prof);
            log::info("combat: native class profile for {} in use", effective_class);
        } else {
            log::warn("combat: native class profile: {}", native_err);
        }
    }

    combat_diagnostics_.set_identity(character_name, server_profile_.name, effective_class, group_id);
    combat_engine_->set_diagnostics(&combat_diagnostics_);
    combat_engine_->set_profile(std::move(prof));
    HailstoneCombatAdapter actions(conn_.get(), nav_.get(), &ui_host_);
    const std::string zone = conn_ ? conn_->world().zone_short_name : std::string();
    combat_engine_->on_zone_change(&actions, zone);
}

void ClientApp::tick_combat_controller() {
    if (!combat_engine_ || !conn_ || !player_ready_ || screen_ != Screen::InGame) return;
    const std::uint64_t now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());
    enforce_combat_engine_ownership(now_ms);
    const game::mechanics::Character* ch = stats_ui_ ? stats_ui_->character() : nullptr;
    last_combat_snapshot_ = build_combat_snapshot(*conn_, nav_.get(), &bus_, ch,
                                                  combat_engine_->profile(),
                                                  last_player_moved_, last_manual_backward_,
                                                  server_profile_.name, now_ms);
    // The snapshot is still built when another engine owns the character so the
    // combat window keeps showing what the client sees; only the tick is gated.
    if (combat_selection_ && !combat_gate_.allow_native()) {
        tick_loot_distance_retry(now_ms);
        return;
    }
    HailstoneCombatAdapter actions(conn_.get(), nav_.get(), &ui_host_);
    tick_pocket_porter(now_ms);
    tick_shop_routine(now_ms);
    tick_auto_group_reform(now_ms);

    // Absolute "To Me" movement override: drop everything else until within 12u of target_char.
    if (!to_me_move_target_.empty()) {
        if (now_ms >= to_me_move_until_ms_ || last_player_moved_) {
            to_me_move_target_.clear();
        } else {
            const auto& world = conn_->world();
            const game::Spawn* me = world.player();
            std::uint32_t tsid = 0;
            float tdist = 1e9f;
            for (const auto& [sid, sp] : world.spawns) {
                if (!sp.is_npc && !sp.is_corpse && iequals(sp.name, to_me_move_target_)) {
                    tsid = sid;
                    if (me) tdist = game::player_distance(&sp.position, &me->position, 1.0f);
                    break;
                }
            }
            if (tsid == 0 || tdist <= 12.0f) {
                if (nav_ && nav_->has_goal()) nav_->stop("");
                to_me_move_target_.clear();
            } else {
                if (conn_->sitting()) conn_->set_sitting(false);
                if (conn_->auto_attack()) conn_->set_auto_attack(false);
                if (nav_ && (!nav_->has_goal() || (now_ms - last_to_me_nav_ms_) >= 1500)) {
                    last_to_me_nav_ms_ = now_ms;
                    nav_->go_to_spawn(tsid, 8.0f);
                }
                return;
            }
        }
    }

    // Priority "Melee Engage" rush: bring melee classes right into spitting distance of the MA's target.
    if (melee_engage_target_id_ != 0) {
        if (now_ms >= melee_engage_until_ms_ || last_player_moved_) {
            melee_engage_target_id_ = 0;
        } else {
            const auto& world = conn_->world();
            const game::Spawn* me = world.player();
            auto it = world.spawns.find(melee_engage_target_id_);
            if (!me || me->is_corpse || it == world.spawns.end() || it->second.is_corpse) {
                melee_engage_target_id_ = 0;
            } else {
                const float dist = game::player_distance(&it->second.position, &me->position, 1.0f);
                const float melee_stop = std::clamp(it->second.melee_radius * 0.70f, 4.0f, 7.0f);
                if (conn_->world().target_id != melee_engage_target_id_) {
                    conn_->set_target(melee_engage_target_id_);
                }
                if (!conn_->auto_attack()) conn_->set_auto_attack(true);
                if (dist <= melee_stop) {
                    if (nav_ && nav_->has_goal()) nav_->stop("");
                    melee_engage_target_id_ = 0;
                } else {
                    if (conn_->sitting()) conn_->set_sitting(false);
                    if (nav_ && (!nav_->has_goal() || (now_ms - last_melee_engage_nav_ms_) >= 1000)) {
                        last_melee_engage_nav_ms_ = now_ms;
                        // Use straight-line walk when within 120u (or when mesh stops short of off-mesh bosses
                        // like Warlord Statue) so melees always close to spitting distance (2..5u).
                        if (dist <= 120.0f) {
                            nav_->go_to_point(it->second.position, 2.0f, it->second.name, /*straight=*/true);
                        } else {
                            nav_->go_to_spawn(melee_engage_target_id_, 2.0f);
                        }
                    }
                    return;
                }
            }
        }
    }

    const bool porting_active =
        (pocket_porter_.phase != PocketPorterState::Phase::Idle &&
         pocket_porter_.phase != PocketPorterState::Phase::PostZoneMove) ||
        shop_.phase != ShopRoutineState::Phase::Idle;
    if (porting_active) return;

    const bool melee_reposition_active =
        last_melee_reposition_ms_ != 0 && (now_ms - last_melee_reposition_ms_) < 2200 && nav_ && nav_->has_goal();
    const bool combat_or_assist_active =
        conn_->in_combat() || last_combat_snapshot_.has_assist_target ||
        !last_combat_snapshot_.xtarget_haters.empty();
    if (!melee_reposition_active &&
        ((epic_walking_corpse_id_ == 0 && epic_auto_loot_opened_corpse_id_ == 0 &&
          pending_loot_retry_corpse_id_ == 0) ||
         combat_or_assist_active)) {
        combat_engine_->tick(last_combat_snapshot_, actions);
    }
    tick_epic_auto_loot(now_ms);
    tick_auto_equip_armor(now_ms);
    tick_arrange_epic_book(now_ms);
    tick_auto_aa_spend(now_ms);
}

bool ClientApp::handle_combat_command(std::string_view action, std::string_view arg,
                                      std::string& out_msg) {
    if (!combat_engine_) {
        out_msg = "Combat controller not initialized";
        return false;
    }
    auto lower = [](std::string_view v) {
        std::string out(v);
        for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return out;
    };
    auto parse_bool = [&](std::string_view v, bool cur) {
        const std::string lv = lower(v);
        if (lv == "toggle") return !cur;
        if (lv == "1" || lv == "true" || lv == "on" || lv == "yes") return true;
        if (lv == "0" || lv == "false" || lv == "off" || lv == "no") return false;
        return !cur;
    };
    const std::string act = lower(action);
    HailstoneCombatAdapter actions(conn_.get(), nav_.get(), &ui_host_);

    if (act == "start" || act == "on") {
        if (combat_selection_ && !combat::native_may_issue_actions(*combat_selection_)) {
            out_msg = std::format("Native combat is not selected for this character ({})", 
                                  combat_selection_->suppressed_reason.empty() ? combat_selection_->indicator
                                                                               : combat_selection_->suppressed_reason);
            return false;
        }
        combat_engine_->start("Started by player");
        out_msg = "Combat controller started";
        return true;
    }
    if (act == "stop" || act == "off") {
        combat_engine_->stop(&actions, "Stopped by player");
        out_msg = "Combat controller stopped";
        return true;
    }
    if (act == "pause") {
        combat_engine_->pause(&actions, "Paused by player");
        out_msg = "Combat controller paused";
        return true;
    }
    if (act == "resume") {
        combat_engine_->resume("Resumed by player");
        out_msg = "Combat controller resumed";
        return true;
    }
    if (act == "estop" || act == "emergency_stop") {
        combat_engine_->emergency_stop(actions, arg.empty() ? std::string_view("Emergency stop activated") : arg);
        out_msg = "EMERGENCY STOP activated - movement, casting, and attack halted";
        return true;
    }
    if (act == "reset_estop" || act == "reset") {
        const bool ok = combat_engine_->reset_emergency_stop("Emergency stop cleared by player");
        out_msg = ok ? "Emergency stop reset (controller remains Idle)" : "Not in EmergencyStop state";
        return ok;
    }
    if (act == "status") {
        const auto st = combat_engine_->status_snapshot(last_combat_snapshot_.in_zone ? &last_combat_snapshot_ : nullptr);
        std::string engine = combat_selection_
                                 ? std::format(" | Engine: {} ({})", combat_selection_->indicator,
                                               combat_selection_->detail)
                                 : std::string(" | Engine: unconfigured (native controller only)");
        if (combat_selection_ && combat_gate_.violation_count() > 0) {
            engine += std::format(" | ownership violations: {}", combat_gate_.violation_count());
        }
        if (!combat_slot_label_.empty()) {
            engine += std::format(" | Slot: {}", combat_slot_label_);
        }
        out_msg = std::format("Combat: {} | Move: {} | Target: {} | Reason: {}{}{}",
                              combat::combat_state_name(st.state),
                              combat::movement_mode_name(st.movement_mode),
                              st.target_name.empty() ? "none" : st.target_name,
                              st.idle_reason.empty() ? st.transition_reason : st.idle_reason,
                              st.dry_run ? " [DRY-RUN]" : "",
                              engine);
        return true;
    }
    if (act == "reload") {
        std::string cls;
        if (conn_) {
            if (const game::Spawn* me = conn_->world().player()) {
                cls = std::string(game::class_short_name(me->class_id));
            }
        }
        load_combat_profile_for_zone(combat_char_dir_, cls);
        out_msg = "Combat profile reloaded";
        return true;
    }
    if (act == "save") {
        std::filesystem::path target = combat_char_dir_.empty()
            ? std::filesystem::path(combat_engine_->profile().profile_path)
            : (combat_char_dir_ / "combat_profile.ini");
        if (target.empty() || !combat::is_path_within_root(platform::data_dir(), target)) {
            out_msg = "Refused: combat profile path outside Hailstone data root";
            return false;
        }
        combat_engine_->mutable_profile().profile_path = target.string();
        const bool ok = combat::save_combat_profile(combat_engine_->profile(), target, out_msg);
        if (ok) out_msg = std::format("Saved {}", target.filename().string());
        return ok;
    }
    if (act == "dry_run") {
        const bool next = parse_bool(arg, combat_engine_->profile().dry_run);
        combat_engine_->set_dry_run(next);
        out_msg = next ? "Dry-run enabled" : "Dry-run disabled";
        return true;
    }
    if (act == "auto_loadout") {
        const bool next = parse_bool(arg, combat_engine_->profile().auto_loadout);
        combat_engine_->set_auto_loadout(next);
        out_msg = next ? "Automatic gem loadout overwrite ENABLED" : "Automatic gem loadout disabled (manual gems protected)";
        return true;
    }
    if (act == "rememorize_missing") {
        combat_engine_->mutable_profile().rememorize_missing =
            parse_bool(arg, combat_engine_->profile().rememorize_missing);
        out_msg = "Updated rememorize_missing";
        return true;
    }
    if (act == "rememorize_now") {
        combat_engine_->request_rememorize();
        out_msg = "Requested safe missing-gem memorization";
        return true;
    }
    if (act == "allow_melee_attack") {
        const bool next = parse_bool(arg, combat_engine_->profile().allow_melee_attack);
        combat_engine_->mutable_profile().allow_melee_attack = next;
        if (!next) actions.set_auto_attack(false);
        out_msg = next ? "Melee auto-attack enabled" : "Melee auto-attack disabled";
        return true;
    }
    if (act == "allow_pet_attack") {
        const bool next = parse_bool(arg, combat_engine_->profile().allow_pet_attack);
        combat_engine_->mutable_profile().allow_pet_attack = next;
        if (!next) actions.pet_back();
        out_msg = next ? "Pet attack enabled" : "Pet attack disabled";
        return true;
    }
    if (act == "use_abilities") {
        combat_engine_->mutable_profile().use_abilities =
            parse_bool(arg, combat_engine_->profile().use_abilities);
        out_msg = "Updated use_abilities";
        return true;
    }
    if (act == "melee_behind") {
        combat_engine_->mutable_profile().melee_behind =
            parse_bool(arg, combat_engine_->profile().melee_behind);
        out_msg = "Updated melee_behind";
        return true;
    }
    if (act == "pause_on_manual_move") {
        combat_engine_->mutable_profile().pause_on_manual_move =
            parse_bool(arg, combat_engine_->profile().pause_on_manual_move);
        out_msg = "Updated pause_on_manual_move";
        return true;
    }
    if (act == "movement_mode") {
        const auto m = combat::parse_movement_mode(arg, combat_engine_->profile().movement_mode);
        combat_engine_->set_movement_mode(m);
        out_msg = std::format("Movement mode: {}", combat::movement_mode_name(m));
        return true;
    }
    if (act == "assist_target") {
        std::string target(arg);
        if (lower(target) == "none") target.clear();
        combat_engine_->set_assist_target(target);
        out_msg = target.empty() ? "Assist target cleared" : std::format("Assist target: {}", target);
        return true;
    }
    if (act == "follow_target") {
        std::string target(arg);
        if (lower(target) == "none") target.clear();
        combat_engine_->set_follow_target(target);
        out_msg = target.empty() ? "Follow target cleared" : std::format("Follow target: {}", target);
        return true;
    }
    if (act == "retreat_hp_pct" || act == "engage_at_hp_pct") {
        try {
            const int v = std::clamp(std::stoi(std::string(arg)), 0, 100);
            if (act == "retreat_hp_pct") combat_engine_->mutable_profile().retreat_hp_pct = v;
            else combat_engine_->mutable_profile().engage_at_hp_pct = v;
            out_msg = std::format("{} = {}%", act, v);
            return true;
        } catch (...) {
            out_msg = "Invalid percentage";
            return false;
        }
    }
    if (act == "assist_range" || act == "melee_range" || act == "ranged_min_range" ||
        act == "ranged_max_range" || act == "disengage_distance" || act == "follow_distance") {
        try {
            const float v = std::clamp(std::stof(std::string(arg)), 0.0f, 500.0f);
            auto& p = combat_engine_->mutable_profile();
            if (act == "assist_range") p.assist_range = v;
            else if (act == "melee_range") p.melee_range = v;
            else if (act == "ranged_min_range") p.ranged_min_range = v;
            else if (act == "ranged_max_range") p.ranged_max_range = v;
            else if (act == "disengage_distance") p.disengage_distance = v;
            else p.follow_distance = v;
            out_msg = std::format("{} = {:.1f}", act, v);
            return true;
        } catch (...) {
            out_msg = "Invalid distance";
            return false;
        }
    }
    if (act == "toggle_rule") {
        auto& rules = combat_engine_->mutable_profile().rules;
        try {
            const std::size_t idx = static_cast<std::size_t>(std::stoul(std::string(arg)));
            if (idx >= 1 && idx <= rules.size()) {
                rules[idx - 1].enabled = !rules[idx - 1].enabled;
                out_msg = std::format("Rule {} {}", rules[idx - 1].name,
                                      rules[idx - 1].enabled ? "enabled" : "disabled");
                return true;
            }
        } catch (...) {}
        for (auto& r : rules) {
            if (lower(r.name) == lower(arg)) {
                r.enabled = !r.enabled;
                out_msg = std::format("Rule {} {}", r.name, r.enabled ? "enabled" : "disabled");
                return true;
            }
        }
        out_msg = "Unknown rule";
        return false;
    }
    if (act == "pull_mode" || act == "pullmode") {
        const std::string m = lower(arg);
        if (m == "none" || m == "off") {
            combat_engine_->set_pull_mode(combat::PullMode::None);
        } else if (m == "fightto" || m == "fighttotarget" || m == "fight_to_target") {
            combat_engine_->set_pull_mode(combat::PullMode::FightToTarget);
        } else if (m == "pullcamp" || m == "pulltocamp" || m == "pull_to_camp") {
            combat_engine_->set_pull_mode(combat::PullMode::PullToCamp);
        } else {
            out_msg = "Unknown pull mode (use none, fightto, or pullcamp)";
            return false;
        }
        out_msg = std::format("Pull mode: {}", combat::pull_mode_name(combat_engine_->status_snapshot().pull_mode));
        return true;
    }
    if (act == "set_fight_to_target") {
        if (!conn_ || conn_->state() != net::ConnectionState::InZone) {
            out_msg = "Must be in zone to set Fight To target";
            return false;
        }
        const std::uint32_t sid = conn_->target();
        const auto it = conn_->world().spawns.find(sid);
        if (it == conn_->world().spawns.end() || !it->second.is_npc || it->second.is_corpse) {
            out_msg = "Target a living NPC first";
            return false;
        }
        const std::string name = game::display_name(it->second.name);
        combat_engine_->set_fight_to_target(sid, name);
        out_msg = std::format("Fight To target set: {}", name);
        return true;
    }
    if (act == "pull" || act == "pull_toggle" || act == "start_pulling") {
        const std::string a = lower(arg);
        const bool currently_active = combat_engine_->status_snapshot().pull_active;
        bool turn_on = !currently_active;
        if (act == "start_pulling" || a == "on" || a == "start" || a == "1") turn_on = true;
        else if (a == "off" || a == "stop" || a == "0") turn_on = false;

        if (!turn_on) {
            combat_engine_->stop_pulling(&actions, "Pulling OFF");
            out_msg = "Pull Mode OFF";
            return true;
        }
        if (!conn_ || conn_->state() != net::ConnectionState::InZone) {
            out_msg = "Must be in zone to start pulling";
            return false;
        }
        const game::Spawn* me = conn_->world().player();
        combat::Vec3 pos{};
        const combat::Vec3* pos_ptr = nullptr;
        if (me) {
            pos = {me->position.x, me->position.y, me->position.z};
            pos_ptr = &pos;
        }
        if (!combat_engine_->start_pulling(pos_ptr)) {
            out_msg = combat_engine_->status_snapshot().pull_status;
            if (out_msg.empty()) out_msg = "Cannot start pulling";
            return false;
        }
        out_msg = "Pull Mode ON";
        return true;
    }
    if (act == "fight_to_target" || act == "fightto") {
        if (!conn_ || conn_->state() != net::ConnectionState::InZone) {
            out_msg = "Must be in zone to Fight To target";
            return false;
        }
        std::uint32_t sid = 0;
        if (!arg.empty()) {
            try {
                sid = static_cast<std::uint32_t>(std::stoul(std::string(arg)));
            } catch (...) {
                out_msg = "Invalid spawn ID";
                return false;
            }
        } else {
            sid = conn_->target();
        }
        const auto it = conn_->world().spawns.find(sid);
        if (it == conn_->world().spawns.end() || !it->second.is_npc || it->second.is_corpse) {
            out_msg = "Target a living NPC first";
            return false;
        }
        const std::string name = game::display_name(it->second.name);
        if (!combat_engine_->start_fight_to_target(sid, name)) {
            out_msg = "Cannot start Fight To (EmergencyStop active?)";
            return false;
        }
        out_msg = std::format("Fight To Target: {}", name);
        return true;
    }
    if (act == "pull_to_camp" || act == "pullcamp") {
        if (!conn_ || conn_->state() != net::ConnectionState::InZone) {
            out_msg = "Must be in zone to Pull to Camp";
            return false;
        }
        const game::Spawn* me = conn_->world().player();
        combat::Vec3 pos{};
        const combat::Vec3* pos_ptr = nullptr;
        if (me) {
            pos = {me->position.x, me->position.y, me->position.z};
            pos_ptr = &pos;
        }
        if (!combat_engine_->start_pull_to_camp(pos_ptr)) {
            out_msg = "Cannot start Pull to Camp (EmergencyStop active?)";
            return false;
        }
        out_msg = "Pull to Camp started";
        return true;
    }
    if (act == "stop_pulling" || act == "stoppull") {
        combat_engine_->stop_pulling(&actions, "Pulling stopped by user");
        out_msg = "Pulling stopped";
        return true;
    }
    if (act == "set_camp" || act == "setcamp") {
        if (!conn_ || conn_->state() != net::ConnectionState::InZone || !conn_->world().player()) {
            out_msg = "Must be in zone to set camp";
            return false;
        }
        const auto& p = conn_->world().player()->position;
        combat_engine_->set_camp_position({p.x, p.y, p.z});
        out_msg = std::format("Camp set ({:.0f}, {:.0f}, {:.0f})", p.y, p.x, p.z);
        return true;
    }
    if (act == "clear_camp" || act == "clearcamp") {
        combat_engine_->clear_camp_position();
        out_msg = "Camp cleared";
        return true;
    }
    if (act == "pull_radius" || act == "pullradius") {
        try {
            const float v = std::clamp(std::stof(std::string(arg)), 15.0f, 1000.0f);
            combat_engine_->set_pull_radius(v);
            out_msg = std::format("Pull radius = {:.0f}", v);
            return true;
        } catch (...) {
            out_msg = "Invalid pull radius";
            return false;
        }
    }
    if (act == "pull_count" || act == "pullcount") {
        try {
            const int v = std::clamp(std::stoi(std::string(arg)), 1, 5);
            combat_engine_->set_pull_count(v);
            out_msg = std::format("Mobs per pull = {}", v);
            return true;
        } catch (...) {
            out_msg = "Invalid pull count (1-5)";
            return false;
        }
    }
    if (act == "clear_logs") {
        combat_engine_->clear_logs();
        out_msg = "Combat logs cleared";
        return true;
    }
    if (act == "ui" || act == "toggle") {
        if (ui_api_) ui_api_->toggle("CombatWnd");
        out_msg = "Toggled Combat window";
        return true;
    }
    if (act == "show") {
        if (ui_api_) ui_api_->show("CombatWnd", true);
        out_msg = "Shown Combat window";
        return true;
    }
    if (act == "hide") {
        if (ui_api_) ui_api_->show("CombatWnd", false);
        out_msg = "Hidden Combat window";
        return true;
    }

    out_msg = std::format("Unknown combat action: {}", action);
    return false;
}

void ClientApp::run_slash_combat(const std::string& args) {
    std::string_view rest = args;
    std::string word = game::next_cmd_arg(rest);
    if (word.empty()) {
        if (ui_api_) ui_api_->toggle("CombatWnd");
        return;
    }
    std::string msg;
    std::string rem(rest);
    while (!rem.empty() && (rem.front() == ' ' || rem.front() == '\t')) rem.erase(rem.begin());
    while (!rem.empty() && (rem.back() == ' ' || rem.back() == '\t')) rem.pop_back();
    const bool ok = handle_combat_command(word, rem, msg);
    if (conn_ && !msg.empty()) {
        conn_->show_chat(msg, ok ? 15 : 0xd);
    }
    if (!ok && conn_) {
        conn_->show_chat("Usage: /hcombat [start|stop|pause|resume|estop|reset|reload|save|dry_run on|off|status|ui]", 15);
    }
}

ipc::CommandAckPacket ClientApp::handle_bus_command(const ipc::CommandPacket& cmd) {
    ipc::CommandAckPacket ack;
    ack.seq = cmd.seq;

    auto trim = [](std::string_view sv) {
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n'))
            sv.remove_prefix(1);
        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n'))
            sv.remove_suffix(1);
        return sv;
    };
    auto lower_str = [](std::string_view sv) {
        std::string out(sv);
        std::transform(out.begin(), out.end(), out.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    };

    const std::string_view full = trim(cmd.command);
    if (full.empty()) {
        ack.ok = false;
        ack.message = "empty command";
        return ack;
    }

    std::string_view rest = full;
    const std::string verb = lower_str(game::next_cmd_arg(rest));
    rest = trim(rest);
    const bool in_game = conn_ && screen_ == Screen::InGame && player_ready_;

    if (verb == "/estop") {
        std::string msg;
        ack.ok = handle_combat_command("estop", rest, msg);
        if (conn_) conn_->stop_follow(false);
        ack.message = msg.empty() ? "emergency stop activated" : msg;
        return ack;
    }

    if (verb == "/hcombat") {
        run_slash_combat(std::string(rest));
        ack.ok = true;
        ack.message = "combat command dispatched";
        return ack;
    }

    if (verb == "/epic_corpse_lock" || verb == "/epic_corpse_unlock" ||
        verb == "/epic_corpse_empty" || verb == "/epic_handoff") {
        std::string_view arg_rest = rest;
        const std::string_view cid_tok = game::next_cmd_arg(arg_rest);
        const std::string_view owner_tok = trim(arg_rest);
        std::uint32_t cid = 0;
        try { cid = static_cast<std::uint32_t>(std::stoul(std::string(cid_tok))); } catch (...) {}
        if (cid != 0) {
            const auto now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());
            const std::string my_name = conn_ ? conn_->character_name() : "";
            if (verb == "/epic_corpse_lock") {
                const bool i_hold_lock = (epic_locked_corpse_id_ == cid || epic_auto_loot_opened_corpse_id_ == cid);
                // Deterministic tie-breaker: if two clients race on the exact same tick,
                // only the lexicographically larger name yields, and it never broadcasts unlock.
                const bool peer_wins = !i_hold_lock ||
                    (epic_auto_loot_opened_corpse_id_ != cid && !owner_tok.empty() && owner_tok < my_name);
                if (peer_wins) {
                    peer_corpse_locked_until_ms_[cid] = now_ms + 8000;
                    if (epic_locked_corpse_id_ == cid) epic_locked_corpse_id_ = 0;
                    if (epic_walking_corpse_id_ == cid && epic_auto_loot_opened_corpse_id_ != cid) {
                        epic_walking_corpse_id_ = 0;
                        if (nav_ && nav_->has_goal()) nav_->stop("");
                    }
                }
            } else if (verb == "/epic_corpse_unlock") {
                peer_corpse_locked_until_ms_.erase(cid);
                // Re-stagger remaining peers so all 23 do not race on the same tick.
                corpse_first_seen_ms_[cid] = now_ms;
            } else if (verb == "/epic_handoff") {
                // Format: "/epic_handoff <corpse_id> <recipient_name>"
                // Broadcast over AllExceptSelf so it matches by character_name reliably (never dropped by session_id mismatch).
                if (!owner_tok.empty() && !iequals(my_name, owner_tok)) {
                    ack.ok = true;
                    ack.message = "handoff for another character";
                    return ack;
                }
                recently_looted_corpses_.erase(cid);
                corpse_busy_until_ms_.erase(cid);
                peer_corpse_locked_until_ms_.erase(cid);
                corpse_first_seen_ms_.erase(cid);
                epic_handoff_corpse_id_ = cid;
                force_epic_corpse_check_until_ms_ = now_ms + 20000;
                log::info("[epic_loot] char={} received handoff for corpse {} -> looting immediately",
                          my_name, cid);
                if (conn_) {
                    conn_->show_chat(std::format("Master Looter handoff: heading to corpse {} for your loot!", cid), 15);
                }
            } else if (verb == "/epic_corpse_empty") {
                peer_corpse_locked_until_ms_.erase(cid);
                recently_looted_corpses_[cid] = now_ms;
                corpse_busy_until_ms_.erase(cid);
                if (epic_locked_corpse_id_ == cid) epic_locked_corpse_id_ = 0;
                if (epic_walking_corpse_id_ == cid && epic_auto_loot_opened_corpse_id_ != cid) {
                    epic_walking_corpse_id_ = 0;
                    if (nav_ && nav_->has_goal()) nav_->stop("");
                }
            }
        }
        ack.ok = true;
        ack.message = "ok";
        return ack;
    }

    if (verb == "/epic_gear_need") {
        // Format: cid|id|equip_slots|classes|races|ac|hp|mana|damage|delay|req_level|lore_group|item_type|haste|attack|name
        if (conn_ && player_ready_ && screen_ == Screen::InGame && stats_ui_ && stats_ui_->character() && bus_.connected()) {
            std::vector<std::string_view> parts;
            std::size_t pos = 0;
            while (pos <= rest.size() && parts.size() < 15) {
                const std::size_t bar = rest.find('|', pos);
                if (bar == std::string_view::npos) break;
                parts.push_back(rest.substr(pos, bar - pos));
                pos = bar + 1;
            }
            if (parts.size() == 15 && pos <= rest.size()) {
                parts.push_back(rest.substr(pos));
                std::uint32_t cid = 0;
                net::Item probe;
                probe.no_rent = 1;
                try {
                    cid = static_cast<std::uint32_t>(std::stoul(std::string(parts[0])));
                    probe.id = static_cast<std::uint32_t>(std::stoul(std::string(parts[1])));
                    probe.equip_slots = static_cast<std::uint32_t>(std::stoul(std::string(parts[2])));
                    probe.classes = static_cast<std::uint32_t>(std::stoul(std::string(parts[3])));
                    probe.races = static_cast<std::uint32_t>(std::stoul(std::string(parts[4])));
                    probe.ac = static_cast<std::int32_t>(std::stol(std::string(parts[5])));
                    probe.hp = static_cast<std::int32_t>(std::stol(std::string(parts[6])));
                    probe.mana = static_cast<std::int32_t>(std::stol(std::string(parts[7])));
                    probe.damage = static_cast<std::int32_t>(std::stol(std::string(parts[8])));
                    probe.delay = static_cast<std::uint8_t>(std::stoul(std::string(parts[9])));
                    probe.req_level = static_cast<std::int32_t>(std::stol(std::string(parts[10])));
                    probe.lore_group = static_cast<std::int32_t>(std::stol(std::string(parts[11])));
                    probe.item_type = static_cast<std::uint8_t>(std::stoul(std::string(parts[12])));
                    probe.haste = static_cast<std::int32_t>(std::stol(std::string(parts[13])));
                    probe.attack = static_cast<std::int32_t>(std::stol(std::string(parts[14])));
                    probe.name = std::string(parts[15]);
                } catch (...) {
                    cid = 0;
                }
                const auto& spawns = conn_->world().spawns;
                const auto sp_it = (cid != 0) ? spawns.find(cid) : spawns.end();
                if (sp_it != spawns.end() && sp_it->second.is_corpse && probe.equip_slots != 0) {
                    bool lore_owned = false;
                    if (probe.is_lore()) {
                        for (const auto& [slot, inv_item] : conn_->inventory().items()) {
                            if (inv_item.id == probe.id) { lore_owned = true; break; }
                            for (const auto& bi : inv_item.contents) {
                                if (bi.item.id == probe.id) { lore_owned = true; break; }
                            }
                            if (lore_owned) break;
                        }
                    }
                    if (!lore_owned) {
                        game::CompareOptions cmp_opts;
                        cmp_opts.class_mask = conn_->player_class_mask();
                        cmp_opts.can_use_all = conn_->server_ext().can_use_all_items(*conn_);
                        const auto& profile = conn_->profile();
                        cmp_opts.dual_wield = profile && profile->skills.size() > 22 && profile->skills[22] > 0;
                        cmp_opts.slots_available = 0;
                        for (int s = 0; s < 23; ++s) {
                            if (game::inv_slot_available(s, profile ? profile->inventory_slot_mask : 0xffffffffu,
                                                         profile ? profile->expansions : 0, 32)) {
                                cmp_opts.slots_available |= 1u << s;
                            }
                        }
                        game::mechanics::CharacterSheet cmp_scratch;
                        if (auto cmp = game::compare_item(*stats_ui_->character(), probe, cmp_opts, cmp_scratch);
                            cmp && cmp->usable && !cmp->slots.empty()) {
                            const auto& best = cmp->slots.front();
                            if (best.verdict == game::Verdict::Upgrade ||
                                (best.verdict == game::Verdict::Mixed && best.score > 0.0)) {
                                ipc::CommandPacket bid;
                                bid.scope = ipc::CommandScope::AllExceptSelf;
                                bid.command = std::format("/epic_gear_bid {} {} {:.2f}",
                                                          cid, conn_->character_name(), best.score);
                                bus_.send_command(std::move(bid));
                                log::info("[epic_loot] char={} bid +{:.1f} for \"{}\" on corpse {}",
                                          conn_->character_name(), best.score, probe.name, cid);
                            }
                        }
                    }
                }
            }
        }
        ack.ok = true;
        ack.message = "ok";
        return ack;
    }

    if (verb == "/epic_gear_bid") {
        // Format: "/epic_gear_bid <corpse_id> <bidder_name> <score>"
        std::string_view arg_rest = rest;
        const std::string_view cid_tok = game::next_cmd_arg(arg_rest);
        const std::string_view bidder_tok = game::next_cmd_arg(arg_rest);
        const std::string_view score_tok = trim(arg_rest);
        std::uint32_t cid = 0;
        double score = 0.0;
        try { cid = static_cast<std::uint32_t>(std::stoul(std::string(cid_tok))); } catch (...) {}
        try { score = std::stod(std::string(score_tok)); } catch (...) {}
        if (cid != 0 && cid == gear_poll_corpse_id_ && !bidder_tok.empty() && score > 0.0) {
            const std::string bidder(bidder_tok);
            if (gear_poll_best_char_.empty() ||
                score > gear_poll_best_score_ + 0.01 ||
                (std::abs(score - gear_poll_best_score_) <= 0.01 && bidder < gear_poll_best_char_)) {
                gear_poll_best_char_ = bidder;
                gear_poll_best_score_ = score;
            }
        }
        ack.ok = true;
        ack.message = "ok";
        return ack;
    }

    if (verb == "/epic_diag") {
        if (epic_manager_) {
            // Format: ts|char|class|item_id|outcome_int|dry_run|recipient|item_name|reason
            std::vector<std::string_view> parts;
            std::size_t pos = 0;
            while (pos <= rest.size() && parts.size() < 8) {
                const std::size_t bar = rest.find('|', pos);
                if (bar == std::string_view::npos) break;
                parts.push_back(rest.substr(pos, bar - pos));
                pos = bar + 1;
            }
            if (parts.size() == 8 && pos <= rest.size()) {
                parts.push_back(rest.substr(pos));
                epic::EpicDiagnosticEntry diag;
                try { diag.timestamp_ms = std::stoull(std::string(parts[0])); } catch (...) {}
                diag.character = std::string(parts[1]);
                diag.class_short = std::string(parts[2]);
                try { diag.item_id = static_cast<std::uint32_t>(std::stoul(std::string(parts[3]))); } catch (...) {}
                try {
                    const unsigned long ov = std::stoul(std::string(parts[4]));
                    if (ov <= static_cast<unsigned long>(epic::LootDecisionOutcome::NeverLoot)) {
                        diag.decision = static_cast<epic::LootDecisionOutcome>(ov);
                    }
                } catch (...) {}
                diag.dry_run = (parts[5] == "1");
                diag.recipient = std::string(parts[6]);
                diag.item_name = std::string(parts[7]);
                diag.reason = std::string(parts[8]);
                diag.source = epic::SignalSource::PeerBus;
                diag.success = (diag.decision != epic::LootDecisionOutcome::ManualReviewRequired);
                epic_manager_->record_loot_decision(std::move(diag), false);
            }
        }
        ack.ok = true;
        ack.message = "recorded";
        return ack;
    }

    if (verb == "/epic" || verb == "/epicloot") {
        run_slash_epic(rest);
        ack.ok = true;
        ack.message = "epic command dispatched";
        return ack;
    }

    if (verb == "/autoaa") {
        run_slash_auto_aa(rest);
        ack.ok = true;
        ack.message = "autoaa command dispatched";
        return ack;
    }

    if (verb == "/hmelee_engage") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot melee engage while not in game";
            return ack;
        }
        const auto& world = conn_->world();
        const game::Spawn* me = world.player();
        if (!me || me->is_corpse) {
            ack.ok = false;
            ack.message = "dead or no player spawn";
            return ack;
        }
        const std::string cls = std::string(game::class_short_name(me->class_id));
        const bool is_melee_class =
            cls == "WAR" || cls == "PAL" || cls == "SHD" || cls == "MNK" ||
            cls == "ROG" || cls == "RNG" || cls == "BRD" || cls == "BST" || cls == "BER";
        const bool melee_enabled = combat_engine_ && combat_engine_->profile().allow_melee_attack;
        if (!is_melee_class && !melee_enabled) {
            ack.ok = true;
            ack.message = "skipped (caster)";
            return ack;
        }
        std::uint32_t tid = 0;
        const std::string tok = game::next_cmd_arg(rest);
        if (!tok.empty()) {
            try { tid = static_cast<std::uint32_t>(std::stoul(tok)); } catch (...) {}
        }
        if (tid == 0) tid = world.target_id;
        auto it = world.spawns.find(tid);
        if (tid == 0 || it == world.spawns.end() || it->second.is_corpse || !it->second.is_npc) {
            ack.ok = false;
            ack.message = "no valid live NPC target in zone";
            return ack;
        }
        const std::uint64_t now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());
        conn_->stop_follow(false);
        epic_walking_corpse_id_ = 0;
        to_me_move_target_.clear();
        if (conn_->sitting()) conn_->set_sitting(false);
        if (combat_engine_ && !combat_engine_->running()) {
            combat_engine_->start();
        }
        conn_->set_target(tid);
        conn_->set_auto_attack(true);
        melee_engage_target_id_ = tid;
        melee_engage_until_ms_ = now_ms + 15000;
        last_melee_engage_nav_ms_ = now_ms;
        const float init_dist = game::player_distance(&it->second.position, &me->position, 1.0f);
        if (nav_) {
            if (init_dist <= 120.0f) {
                nav_->go_to_point(it->second.position, 2.0f, it->second.name, /*straight=*/true);
            } else {
                nav_->go_to_spawn(tid, 2.0f);
            }
        }
        log::info("[melee_engage] char={} ({}) rushing target {} ({})",
                  conn_->character_name(), cls, tid, it->second.name);
        ack.ok = true;
        ack.message = "rushing " + it->second.name;
        return ack;
    }

    if (verb == "/sellgems") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot sell gems while not in game";
            return ack;
        }
        start_shop_routine();
        ack.ok = true;
        ack.message = "SELLGEMS_START: selling gems & shopping in qrg";
        return ack;
    }

    if (verb == "/gearaudit") {
        last_auto_equip_scan_ms_ = 0;
        last_book_arrange_scan_ms_ = 0;
        if (conn_) conn_->show_chat("Gear Audit: scanning inventory for armor/weapon upgrades & arranging epic book...", 15);
        ack.ok = true;
        ack.message = "gear audit triggered";
        return ack;
    }

    if (verb == "/hlineup") {
        const auto sc = combat::parse_lineup_scenario(rest);
        apply_local_lineup_scenario(sc);
        ack.ok = true;
        ack.message = std::string("Applied lineup scenario: ") + combat::lineup_scenario_name(sc);
        return ack;
    }

    // Commander -> one client, engine-aware: the All Assist Me and reload buttons
    // broadcast this so each client applies it on the engine that owns it (the
    // native profile, or RG Mercs' own binds) and answers with its own result.
    if (verb == "/hengine") {
        std::string_view sub = rest;
        const std::string action = lower_str(game::next_cmd_arg(sub));
        std::string msg;
        ack.ok = handle_engine_command(action, trim(sub), msg);
        ack.message = msg;
        return ack;
    }

    if (verb == "/combatstick") {
        if (!in_game || !conn_ || !nav_) {
            ack.ok = false;
            ack.message = "cannot stick while not in game";
            return ack;
        }
        const std::string mode = lower_str(rest);
        if (mode == "off" || mode == "stop") {
            nav_->unstick("Combat stick stopped");
            ack.ok = true;
            ack.message = "combat stick stopped";
            return ack;
        }
        const std::uint32_t target_id = conn_->world().target_id;
        const auto it = conn_->world().spawns.find(target_id);
        const game::Spawn* target = it != conn_->world().spawns.end() ? &it->second : nullptr;
        if (target_id == 0 || !target || target_id == conn_->world().player_id || !target->is_npc) {
            ack.ok = false;
            ack.message = "target an NPC first";
            return ack;
        }
        nav::StickOptions opt;
        opt.distance = combat_engine_ ? combat_engine_->profile().melee_range : 12.0f;
        if (!rest.empty()) {
            try { opt.distance = std::max(1.0f, std::stof(std::string(rest))); }
            catch (...) {
                ack.ok = false;
                ack.message = "usage: /combatstick [distance] | off";
                return ack;
            }
        }
        const std::string err = nav_->stick(target_id, opt);
        if (!err.empty()) {
            ack.ok = false;
            ack.message = err;
            return ack;
        }
        if (combat_engine_) {
            combat_engine_->mutable_profile().movement_mode = combat::MovementMode::MeleeRange;
            combat_engine_->mutable_profile().allow_melee_attack = true;
            combat_engine_->start("Combat stick enabled");
        }
        ack.ok = true;
        ack.message = std::format("combat stick enabled at {:.1f}", opt.distance);
        return ack;
    }

    if (verb == "/stopfollow" || (verb == "/follow" && (rest.empty() || lower_str(rest) == "off" || lower_str(rest) == "stop"))) {
        if (conn_) conn_->stop_follow(false);
        if (combat_engine_) {
            combat_engine_->set_follow_target("");
            if (combat_engine_->profile().movement_mode == combat::MovementMode::Follow)
                combat_engine_->set_movement_mode(combat::MovementMode::None);
        }
        ack.ok = true;
        ack.message = "stopped following";
        return ack;
    }

    if (verb == "/follow") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot follow while not in game";
            return ack;
        }
        const std::string target_name(rest);
        std::uint32_t match_id = 0;
        for (const auto& [sid, sp] : conn_->world().spawns) {
            if (iequals(game::display_name(sp.name), target_name) || iequals(sp.name, target_name)) {
                match_id = sid;
                break;
            }
        }
        if (match_id == 0) {
            ack.ok = false;
            ack.message = std::format("follow target '{}' not found in zone", target_name);
            return ack;
        }
        conn_->set_target(match_id);
        conn_->send_command("/follow");
        if (combat_engine_) {
            combat_engine_->set_follow_target(target_name);
            combat_engine_->set_movement_mode(combat::MovementMode::Follow);
        }
        ack.ok = true;
        ack.message = std::format("following {}", target_name);
        return ack;
    }

    if (verb == "/assist") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot assist while not in game";
            return ack;
        }
        if (rest.empty()) {
            ack.ok = false;
            ack.message = "assist target is required";
            return ack;
        }
        const std::string target_name(rest);
        if (combat_engine_) combat_engine_->set_assist_target(target_name);
        conn_->send_command("/assist " + target_name);
        ack.ok = true;
        ack.message = std::format("assisting {}", target_name);
        return ack;
    }

    if (verb == "/attack") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot toggle attack while not in game";
            return ack;
        }
        const std::string mode = lower_str(rest);
        const bool turn_on = (mode.empty() || mode == "on" || mode == "1" || mode == "true");
        conn_->set_auto_attack(turn_on);
        std::string msg;
        if (combat_engine_) {
            if (turn_on) handle_combat_command("start", {}, msg);
            else handle_combat_command("stop", {}, msg);
        }
        ack.ok = true;
        ack.message = turn_on ? "attack enabled" : "attack stopped";
        return ack;
    }

    if (verb == "/mount_bridle") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot mount while not in game";
            return ack;
        }
        const auto bridle = client_internal::find_bridle_item(conn_->inventory());
        if (!bridle.valid()) {
            ack.ok = false;
            ack.message = "no bridle found in carried inventory";
            return ack;
        }
        ack.ok = conn_->use_item(bridle);
        ack.message = ack.ok ? "bridle activated" : "bridle could not be activated";
        return ack;
    }

    if (verb == "/unmount") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot dismount while not in game";
            return ack;
        }
        conn_->dismount_command();
        ack.ok = true;
        ack.message = "dismount requested";
        return ack;
    }

    if (verb == "/hail_target") {
        if (!in_game || rest.empty()) {
            ack.ok = false;
            ack.message = "target name is required while in game";
            return ack;
        }
        conn_->send_command("/target " + std::string(rest));
        conn_->send_command("/hail");
        ack.ok = true;
        ack.message = "hailed " + std::string(rest);
        return ack;
    }

    if (verb == "/hail_say_target") {
        const auto sep = rest.find('|');
        const std::string_view tgt = sep == std::string_view::npos ? rest : rest.substr(0, sep);
        const std::string_view phrase = sep == std::string_view::npos ? std::string_view{} : rest.substr(sep + 1);
        if (!in_game || tgt.empty() || phrase.empty()) {
            ack.ok = false;
            ack.message = "target and say phrase are required while in game";
            return ack;
        }
        conn_->send_command("/target " + std::string(tgt));
        conn_->send_command("/hail");
        conn_->send_command("/say " + std::string(phrase));
        ack.ok = true;
        ack.message = "hailed " + std::string(tgt) + " and said: " + std::string(phrase);
        return ack;
    }

    if (verb == "/hotbutton_all_clients") {
        if (!in_game || rest.empty()) {
            ack.ok = false;
            ack.message = "hotbutton definition is required while in game";
            return ack;
        }
        conn_->send_command("/hotbutton " + std::string(rest));
        ack.ok = true;
        ack.message = "hotbutton created";
        return ack;
    }

    if (verb == "/script") {
        if (!automation_) {
            ack.ok = false;
            ack.message = "script host unavailable";
            return ack;
        }
        std::string_view srest = rest;
        const std::string sub = lower_str(game::next_cmd_arg(srest));
        srest = trim(srest);
        std::string script_name = std::string(srest);
        if (script_name.empty()) {
            const auto running = automation_->scripts().list();
            script_name = running.empty() ? std::string("rgmercs") : running.front().name;
        }
        std::string why;
        if (sub == "pause") {
            bool is_running = false;
            for (const auto& s : automation_->scripts().list()) {
                if (s.name == script_name && s.status == "RUNNING") is_running = true;
            }
            if (!is_running) {
                ack.ok = false;
                ack.message = std::format("script '{}' is not running", script_name);
                return ack;
            }
            ack.ok = automation_->scripts().pause(script_name);
            ack.message = ack.ok ? std::format("paused {}", script_name) : std::format("failed to pause {}", script_name);
            return ack;
        }
        if (sub == "resume") {
            bool is_paused = false;
            for (const auto& s : automation_->scripts().list()) {
                if (s.name == script_name && s.status == "PAUSED") is_paused = true;
            }
            if (!is_paused) {
                ack.ok = false;
                ack.message = std::format("script '{}' is not paused", script_name);
                return ack;
            }
            ack.ok = automation_->scripts().pause(script_name);
            ack.message = ack.ok ? std::format("resumed {}", script_name) : std::format("failed to resume {}", script_name);
            return ack;
        }
        if (sub == "restart" || sub == "reload") {
            ack.ok = automation_->scripts().reload(script_name, {}, &why);
            ack.message = ack.ok ? std::format("reloaded {}", script_name)
                                 : (why.empty() ? std::format("failed to reload {}", script_name) : why);
            return ack;
        }
        if (sub == "start" || sub == "run") {
            ack.ok = automation_->scripts().run(script_name, {}, &why);
            ack.message = ack.ok ? std::format("started {}", script_name)
                                 : (why.empty() ? std::format("failed to start {}", script_name) : why);
            return ack;
        }
        if (sub == "stop") {
            ack.ok = automation_->scripts().stop(script_name);
            ack.message = ack.ok ? std::format("stopped {}", script_name) : std::format("script '{}' is not running", script_name);
            return ack;
        }
        ack.ok = false;
        ack.message = std::format("unknown /script action '{}'", sub);
        return ack;
    }

    if (verb == "/reloadprofile") {
        std::string msg;
        if (!rest.empty()) {
            const std::string pname(rest);
            active_commander_profile_ = pname;
            const auto gp = core::make_named_group_profile_preset(pname, server_profile_.name);
            if (combat_engine_ && !gp.slots.empty()) {
                const std::string my_name = in_game ? conn_->character_name() : opts_.auto_character;
                for (const auto& slot : gp.slots) {
                    if (iequals(slot.character, my_name) || gp.slots.size() == 1) {
                        if (!slot.follow_target.empty()) combat_engine_->set_follow_target(slot.follow_target);
                        if (!slot.class_role.empty()) combat_engine_->mutable_profile().role = slot.class_role;
                        if (!slot.combat_profile.empty()) combat_engine_->mutable_profile().profile_name = slot.combat_profile;
                        break;
                    }
                }
            }
            ack.ok = true;
            ack.message = std::format("profile '{}' applied", pname);
            return ack;
        }
        ack.ok = handle_combat_command("reload", {}, msg);
        ack.message = msg;
        return ack;
    }

    if (verb == "/reloadspells") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot reload spells while not in game";
            return ack;
        }
        if (conn_->in_combat() || (combat_engine_ && combat_engine_->state() == combat::CombatState::Combat)) {
            ack.ok = false;
            ack.message = "cannot memorize spells during combat";
            return ack;
        }
        if (!combat_engine_) {
            ack.ok = false;
            ack.message = "combat engine unavailable";
            return ack;
        }
        combat_engine_->request_rememorize();
        const auto st = combat_engine_->status_snapshot(last_combat_snapshot_.in_zone ? &last_combat_snapshot_ : nullptr);
        if (!st.loadout_audit.level_restricted_spells.empty() || !st.loadout_audit.missing_spell_data.empty() ||
            !st.loadout_audit.unknown_spells.empty()) {
            ack.ok = false;
            ack.message = std::format("spell loadout issues: {} unavailable, {} level-restricted, {} missing spell data",
                                      st.loadout_audit.unknown_spells.size(),
                                      st.loadout_audit.level_restricted_spells.size(),
                                      st.loadout_audit.missing_spell_data.size());
            return ack;
        }
        ack.ok = true;
        ack.message = "safe spell loadout reload requested";
        return ack;
    }

    if (verb == "/camp") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "not in game to camp";
            return ack;
        }
        conn_->send_command("/camp");
        ack.ok = true;
        ack.message = "camp initiated";
        return ack;
    }

    if (verb == "/bind" || verb == "/returntobind") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot return to bind while not in game";
            return ack;
        }
        const std::string safe_bind_cmd = config_.get_string("commander.safe_bind_cmd", "");
        if (!safe_bind_cmd.empty() && safe_bind_cmd.front() == '/') {
            conn_->send_command(safe_bind_cmd);
            ack.ok = true;
            ack.message = std::format("dispatched server-authorized bind command '{}'", safe_bind_cmd);
            return ack;
        }
        // Check if character has a memorized Gate spell (safe standard game cast).
        if (last_combat_snapshot_.in_zone) {
            for (const auto& g : last_combat_snapshot_.gems) {
                if (g.spell_id != 0 && iequals(g.spell_name, "Gate")) {
                    conn_->send_command(std::format("/cast {}", g.gem_index + 1));
                    ack.ok = true;
                    ack.message = "casting memorized Gate";
                    return ack;
                }
            }
        }
        ack.ok = false;
        ack.message = "no server-authorized return-to-bind command or memorized Gate spell available";
        return ack;
    }

    if (verb == "/tptome" || verb == "/tphere") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot teleport while not in game";
            return ack;
        }
        const std::string safe_tp_cmd = config_.get_string("commander.safe_teleport_cmd", "");
        if (safe_tp_cmd.empty() || safe_tp_cmd.front() != '/') {
            ack.ok = false;
            ack.message = "teleport refused: no server-authorized safe teleport command configured (commander.safe_teleport_cmd)";
            return ack;
        }
        const std::string full_tp = rest.empty() ? safe_tp_cmd : (safe_tp_cmd + " " + std::string(rest));
        conn_->send_command(full_tp);
        ack.ok = true;
        ack.message = std::format("dispatched server-authorized '{}'", full_tp);
        return ack;
    }

    if (verb == "/tome") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot move/port while not in game";
            return ack;
        }
        std::string_view trest = rest;
        const std::string target_char = game::next_cmd_arg(trest);
        const std::string target_zone = lower_str(game::next_cmd_arg(trest));
        const std::string stop_tok = lower_str(game::next_cmd_arg(trest));
        const bool stop_at_entrance = (stop_tok == "1" || stop_tok == "true" || stop_tok == "stop");

        if (target_char.empty() && target_zone.empty()) {
            ack.ok = false;
            ack.message = "tome requires target character or zone";
            return ack;
        }
        // If we are the target character ourselves, do nothing.
        if (!target_char.empty() && iequals(target_char, conn_->character_name())) {
            ack.ok = true;
            ack.message = "already at target (self)";
            return ack;
        }

        // To Me is ABSOLUTE: drop combat, casting, looting, shopping, and auto-equip immediately!
        shop_ = {};
        if (conn_->merchant()) conn_->close_merchant();
        if (conn_->loot_session()) conn_->end_loot();
        if (auto_equip_.phase != AutoEquipState::Phase::Idle) {
            if (conn_->inventory().cursor()) conn_->auto_inventory();
            auto_equip_ = {};
        }
        if (book_arrange_.phase != BookArrangeState::Phase::Idle) {
            if (conn_->inventory().cursor()) conn_->auto_inventory();
            book_arrange_ = {};
        }
        epic_walking_corpse_id_ = 0;
        pending_loot_retry_corpse_id_ = 0;
        force_epic_corpse_check_until_ms_ = 0;
        epic_locked_corpse_id_ = 0;
        to_me_move_target_.clear();
        if (conn_->auto_attack()) conn_->set_auto_attack(false);
        if (conn_->sitting()) conn_->set_sitting(false);
        conn_->stop_follow(false);
        if (nav_) nav_->stop("");

        const std::string my_zone = lower_str(conn_->world().zone_short_name);
        if (!target_zone.empty() && my_zone != target_zone) {
            start_pocket_porter(target_zone, stop_at_entrance ? std::string{} : target_char, stop_at_entrance);
            ack.ok = true;
            ack.message = std::format("TOME_PORT: summoning pocket porter -> {} ({})",
                                      target_zone, stop_at_entrance ? "stop at entrance" : ("move to " + target_char));
            return ack;
        }

        // Already in the same zone.
        if (stop_at_entrance) {
            conn_->show_chat(std::format("To Me: already in {} (stop at zone entrance enabled).", my_zone), 15);
            ack.ok = true;
            ack.message = "already in zone (stopped)";
            return ack;
        }

        // Move to target_char in this zone with absolute priority (blocks combat/loot until arrived).
        std::uint32_t target_sid = 0;
        for (const auto& [sid, sp] : conn_->world().spawns) {
            if (!sp.is_npc && !sp.is_corpse && iequals(sp.name, target_char)) {
                target_sid = sid;
                break;
            }
        }
        if (target_sid != 0) {
            const std::uint64_t now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());
            to_me_move_target_ = target_char;
            to_me_move_until_ms_ = now_ms + 30000;
            last_to_me_nav_ms_ = now_ms;
            if (combat_engine_) {
                combat_engine_->set_follow_target(target_char);
                combat_engine_->set_movement_mode(combat::MovementMode::Follow);
            }
            if (nav_) nav_->go_to_spawn(target_sid, 8.0f);
            else {
                conn_->set_target(target_sid);
                conn_->send_command("/follow");
            }
            conn_->show_chat(std::format("To Me: dropping everything and moving to {}!", target_char), 15);
            ack.ok = true;
            ack.message = std::format("TOME_MOVE: moving to {}", target_char);
            return ack;
        }
        ack.ok = false;
        ack.message = std::format("TOME_FAIL: '{}' not found in {}", target_char, my_zone);
        return ack;
    }

    if (verb == "/porter" || verb == "/porterall") {
        if (!in_game) {
            ack.ok = false;
            ack.message = "cannot use porter while not in game";
            return ack;
        }
        std::string_view prest = rest;
        std::string zone = lower_str(game::next_cmd_arg(prest));
        if (zone.empty()) {
            ack.ok = false;
            ack.message = "porter destination zone is required";
            return ack;
        }
        std::string driver;
        std::string mode = "auto";
        while (!prest.empty()) {
            std::string tok = game::next_cmd_arg(prest);
            if (tok.empty()) break;
            const std::string low = lower_str(tok);
            if (low.starts_with("driver=")) {
                driver = tok.substr(7);
            } else if (low.starts_with("mode=")) {
                mode = lower_str(tok.substr(5));
            }
        }

        if (mode == "script" && automation_) {
            std::error_code ec;
            const auto scripts_root = platform::scripts_dir();
            const bool has_porter_script =
                std::filesystem::is_regular_file(scripts_root / "porter_go.lua", ec) ||
                std::filesystem::is_regular_file(scripts_root / "porter_go" / "init.lua", ec);
            if (has_porter_script) {
                conn_->stop_follow(false);
                if (nav_) nav_->stop("");
                std::vector<std::string> script_args;
                script_args.push_back(zone);
                if (!driver.empty()) script_args.push_back("driver=" + driver);
                std::string why;
                if (automation_->scripts().run("porter_go", script_args, &why)) {
                    ack.ok = true;
                    ack.message = std::format("PORTER_START: porter_go {}", zone);
                    return ack;
                }
                ack.ok = false;
                ack.message = why.empty() ? "failed to start porter_go" : why;
                return ack;
            }
            ack.ok = false;
            ack.message = "porter_go.lua not found in scripts/ directory";
            return ack;
        }

        if (!driver.empty() && combat_engine_) {
            combat_engine_->set_follow_target(driver);
        }
        start_pocket_porter(zone, {}, false);
        ack.ok = true;
        ack.message = std::format("PORTER_START: summoning pocket porter -> {}", zone);
        return ack;
    }

    if (automation_) {
        automation_->run_command(cmd.command);
        ack.ok = true;
        ack.message = "dispatched";
    } else {
        ack.ok = false;
        ack.message = "client command router unavailable";
    }
    return ack;
}

UiHost::CommanderStatusSnapshot ClientApp::commander_status() {
    UiHost::CommanderStatusSnapshot out;
    out.session_id = session_id_;
    out.character_name = (conn_ && screen_ == Screen::InGame && player_ready_)
                             ? conn_->character_name()
                             : (opts_.auto_character.empty() ? opts_.account : opts_.auto_character);
    out.execution_state = execution_state_name(execution_.state());
    out.bus_connected = bus_.connected();
    out.auto_headless_others = auto_headless_others_;
    out.active_profile_id = active_commander_profile_.empty() && combat_engine_
                                ? combat_engine_->profile().profile_name
                                : active_commander_profile_;
    out.available_profiles = core::default_group_profile_preset_names();
    for (const auto& p : core::list_group_profiles(platform::data_dir() / "profiles")) {
        if (std::find(out.available_profiles.begin(), out.available_profiles.end(), p.name) ==
            out.available_profiles.end()) {
            out.available_profiles.push_back(p.name);
        }
    }

    if (bus_.connected()) {
        out.peers = bus_.cached_roster();
        out.tracked_commands = bus_.tracked_commands();
    }
    const bool has_self = std::any_of(out.peers.begin(), out.peers.end(), [&](const ipc::SessionSnapshot& p) {
        return p.session_id == session_id_;
    });
    if (!has_self) {
        ipc::SessionSnapshot self;
        self.session_id = session_id_;
        self.pid = static_cast<std::uint32_t>(platform::process_id());
        self.character_name = out.character_name;
        self.server_name = server_profile_.name.empty() ? char_view_.server_name : server_profile_.name;
        self.exec_state = execution_.state();
        self.online = conn_ && screen_ == Screen::InGame && player_ready_;
        self.connection_state = self.online ? "in_game" : "login";
        if (self.online) {
            self.zone_short = conn_->world().zone_short_name;
            if (const game::Spawn* me = conn_->world().player()) {
                self.class_short = game::class_short_name(me->class_id);
                self.level = me->level;
            }
        }
        self.combat_state = combat_engine_
                                ? std::string(combat::combat_state_name(combat_engine_->state()))
                                : "Idle";
        self.combat_engine = combat_selection_
                                 ? std::string(combat::combat_engine_kind_name(combat_selection_->kind))
                                 : std::string();
        if (automation_) {
            const auto running = automation_->scripts().list();
            const auto combat_it = std::find_if(running.begin(), running.end(), [](const auto& script) {
                return combat::legacy_script_name(script.name);
            });
            if (combat_it != running.end()) {
                self.script_name = combat_it->name;
                self.script_state = combat_it->status;
            } else if (!running.empty()) {
                self.script_name = running.front().name;
                self.script_state = running.front().status;
            } else {
                const auto rg = automation_->rgmercs().snapshot();
                self.script_state = rg.script_status == "error" ? "error" : "stopped";
            }
        }
        self.active_profile = out.active_profile_id;
        if (combat_engine_) self.follow_target = combat_engine_->profile().follow_target;
        out.peers.insert(out.peers.begin(), std::move(self));
    }
    return out;
}

bool ClientApp::handle_commander_command(std::string_view action, std::string_view target,
                                         std::string_view arg, std::string& out_msg) {
    auto lower_str = [](std::string_view sv) {
        std::string out(sv);
        std::transform(out.begin(), out.end(), out.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    };
    const std::string act = lower_str(action);
    const std::string local_char = (conn_ && screen_ == Screen::InGame && player_ready_)
                                       ? conn_->character_name()
                                       : (opts_.auto_character.empty() ? opts_.account : opts_.auto_character);
    const bool targets_self = target.empty() || target == session_id_ ||
                              (!local_char.empty() && iequals(target, local_char));

    if (act == "summon_companion" || act == "summoncompanion") {
        if (!targets_self) {
            out_msg = "summon companion must run on the character using the horn";
            return false;
        }
        if (!conn_ || screen_ != Screen::InGame || !player_ready_) {
            out_msg = "cannot summon companions while not in game";
            return false;
        }
        if (ui_host_.confirm) {
            out_msg = "another confirmation is already pending";
            return false;
        }

        const net::ItemSlot horn = game::find_companion_call_item(conn_->inventory());
        if (!horn.valid()) {
            out_msg = "Summon Companion was not found in carried inventory";
            return false;
        }

        const std::string prompt = arg.empty()
                                       ? "Group members are out of range or stuck. Summon them now?"
                                       : std::format("{} is out of range or stuck. Summon them now?", std::string(arg));
        ui_host_.confirm = UiHost::Confirm{
            prompt,
            3000,
            [this, horn](bool yes) {
                if (yes && conn_ && screen_ == Screen::InGame && player_ready_) {
                    conn_->use_item(horn);
                    conn_->show_chat("Summon Companion activated", 15);
                }
            },
            true};
        out_msg = "Summon Companion confirmation shown (timeout: Yes)";
        return true;
    }

    if (act == "hail_all") {
        if (!conn_ || screen_ != Screen::InGame || !player_ready_) {
            out_msg = "cannot hail while not in game";
            return false;
        }
        std::string hail_target(arg);
        if (hail_target.empty()) {
            const auto target_id = conn_->world().target_id;
            const auto it = conn_->world().spawns.find(target_id);
            if (it != conn_->world().spawns.end()) hail_target = it->second.name;
        }
        if (hail_target.empty()) {
            out_msg = "target the buff bot first";
            return false;
        }
        const std::string command = "/target " + hail_target;
        conn_->send_command(command);
        conn_->send_command("/hail");
        if (bus_.connected()) {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::AllExceptSelf;
            pkt.command = "/hail_target " + hail_target;
            bus_.send_command(std::move(pkt));
        }
        out_msg = std::format("All connected clients hailed {}", hail_target);
        return true;
    }

    if (act == "hail_say_all") {
        if (!conn_ || screen_ != Screen::InGame || !player_ready_) {
            out_msg = "cannot hail and say while not in game";
            return false;
        }
        std::string_view phrase = arg;
        while (!phrase.empty() && std::isspace(static_cast<unsigned char>(phrase.front()))) phrase.remove_prefix(1);
        while (!phrase.empty() && std::isspace(static_cast<unsigned char>(phrase.back()))) phrase.remove_suffix(1);
        if (phrase.empty()) {
            out_msg = "enter a phrase to say first";
            return false;
        }
        std::string hail_target;
        const auto target_id = conn_->world().target_id;
        const auto it = conn_->world().spawns.find(target_id);
        if (it != conn_->world().spawns.end()) hail_target = it->second.name;
        if (hail_target.empty()) {
            out_msg = "target an NPC first";
            return false;
        }
        conn_->send_command("/target " + hail_target);
        conn_->send_command("/hail");
        conn_->send_command("/say " + std::string(phrase));
        if (bus_.connected()) {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::AllExceptSelf;
            pkt.command = std::format("/hail_say_target {}|{}", hail_target, phrase);
            bus_.send_command(std::move(pkt));
        }
        out_msg = std::format("All connected clients hailed {} and said '{}'", hail_target, phrase);
        return true;
    }

    if (act == "mount_all" || act == "unmount_all") {
        if (!conn_ || screen_ != Screen::InGame || !player_ready_) {
            out_msg = "cannot change mount state while not in game";
            return false;
        }
        const std::string verb = act == "mount_all" ? "/mount_bridle" : "/unmount";
        ipc::CommandPacket local_pkt;
        local_pkt.command = verb;
        const auto local_ack = handle_bus_command(local_pkt);
        if (bus_.connected()) {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::AllExceptSelf;
            pkt.command = verb;
            bus_.send_command(std::move(pkt));
        }
        out_msg = act == "mount_all"
                      ? "Mount requested for all connected characters (bridles only)"
                      : "Unmount requested for all connected characters";
        if (!local_ack.ok && act == "mount_all") out_msg += "; this character has no bridle";
        return true;
    }

    if (act == "corpse_hotbuttons_all") {
        if (!conn_ || screen_ != Screen::InGame || !player_ready_) {
            out_msg = "cannot create hotbuttons while not in game";
            return false;
        }
        const std::array<std::string, 2> commands{
            "/hotbutton HideLooted 1 /hidecorpse looted",
            "/hotbutton ShowCorpses 1 /hidecorpse none",
        };
        for (const auto& command : commands) conn_->send_command(command);
        if (bus_.connected()) {
            for (const auto& command : commands) {
                ipc::CommandPacket pkt;
                pkt.scope = ipc::CommandScope::AllExceptSelf;
                pkt.command = "/hotbutton_all_clients " + command.substr(11);
                bus_.send_command(std::move(pkt));
            }
        }
        out_msg = "Added HideLooted and ShowCorpses hotbuttons to all connected clients";
        return true;
    }

    if (act == "clear_acks") {
        bus_.clear_tracked_commands();
        out_msg = "Cleared command acknowledgements";
        return true;
    }

    if (act == "set_auto_headless") {
        const std::string v = lower_str(arg);
        auto_headless_others_ = (v == "1" || v == "true" || v == "on" || v == "yes");
        config_.set_bool("multibox.auto_headless_others", auto_headless_others_);
        out_msg = auto_headless_others_
                      ? "Auto-headless background clients on tab switch: ON"
                      : "Auto-headless background clients on tab switch: OFF";
        return true;
    }

    if (act == "switch_tab") {
        if (targets_self) {
            apply_execution_state(ExecutionState::ForegroundFull);
            if (auto_headless_others_ && bus_.connected()) {
                bus_.request_state_control(session_id_, ExecutionState::ForegroundFull, true);
            }
            out_msg = std::format("Switched live view to {}", local_char.empty() ? session_id_ : local_char);
            return true;
        }
        if (!bus_.connected()) {
            out_msg = "Session bus disconnected; cannot switch remote client tab";
            return false;
        }
        bus_.request_state_control(std::string(target), ExecutionState::ForegroundFull, auto_headless_others_);
        out_msg = std::format("Activated client tab '{}'", target);
        return true;
    }

    // The assist/reload buttons mean "the engine that owns you does this". The old
    // implementation pushed RGMercs' own binds plus a `/script reload rgmercs` to
    // every client: under the native engine that reload revived the add-on the
    // ownership gate had just stood down (the dashboard's rgmercs:RUNNING rows),
    // and the assist list it wrote was never read. /hengine is the one command that
    // each client answers for itself, on its own engine, with its own ack.
    if (act == "all_assist_me" || act == "reload_all") {
        if (!bus_.connected() && !targets_self) {
            out_msg = "Session bus disconnected; cannot update all clients";
            return false;
        }
        if (act == "all_assist_me" && local_char.empty()) {
            out_msg = "current character is unavailable";
            return false;
        }
        const std::string command = act == "all_assist_me" ? "/hengine assist " + local_char : "/hengine reload";
        ipc::CommandPacket local_pkt;
        local_pkt.target = session_id_;
        local_pkt.command = command;
        const auto local_ack = handle_bus_command(local_pkt);
        if (!local_ack.ok) {
            out_msg = std::format("{} failed locally: {}", command, local_ack.message);
            return false;
        }
        std::uint64_t last_seq = 0;
        if (bus_.connected()) {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::AllExceptSelf;
            pkt.command = command;
            last_seq = bus_.send_command(std::move(pkt));
        }
        out_msg = act == "all_assist_me"
                      ? std::format("All clients assist {}: {} (seq #{})", local_char, local_ack.message, last_seq)
                      : std::format("{} (seq #{})", local_ack.message, last_seq);
        return true;
    }

    if (act == "make_live") {
        if (targets_self) {
            apply_execution_state(ExecutionState::ForegroundFull);
            out_msg = "Client set to Live (Foreground)";
            return true;
        }
        if (!bus_.connected()) {
            out_msg = "Session bus disconnected";
            return false;
        }
        bus_.request_state_control(std::string(target), ExecutionState::ForegroundFull, false);
        out_msg = std::format("Requested Live mode for '{}'", target);
        return true;
    }

    if (act == "make_headless") {
        if (targets_self) {
            apply_execution_state(ExecutionState::BackgroundHeadless);
            out_msg = "Client set to Headless (Background)";
            return true;
        }
        if (!bus_.connected()) {
            out_msg = "Session bus disconnected";
            return false;
        }
        bus_.request_state_control(std::string(target), ExecutionState::BackgroundHeadless, false);
        out_msg = std::format("Requested Headless mode for '{}'", target);
        return true;
    }

    // Build canonical slash command for local/bus dispatch
    std::string slash_cmd;
    if (act == "follow") {
        const std::string who = arg.empty() ? local_char : std::string(arg);
        slash_cmd = who.empty() ? "/follow" : ("/follow " + who);
    } else if (act == "stop_follow") {
        slash_cmd = "/follow off";
    } else if (act == "stop") {
        slash_cmd = "/estop";
    } else if (act == "assist") {
        const std::string who = arg.empty() ? local_char : std::string(arg);
        slash_cmd = who.empty() ? "/assist" : ("/assist " + who);
    } else if (act == "attack_on") {
        // The Combat GUI button means "enable the combat controller". Do
        // not turn native melee auto-attack on for casters or idle clients;
        // the combat engine enables melee attack only once its class profile
        // has a valid target and wants melee engagement.
        slash_cmd = "/hcombat start";
    } else if (act == "attack_off") {
        slash_cmd = "/hcombat stop";
    } else if (act == "pause_script") {
        slash_cmd = arg.empty() ? "/script pause" : ("/script pause " + std::string(arg));
    } else if (act == "resume_script") {
        slash_cmd = arg.empty() ? "/script resume" : ("/script resume " + std::string(arg));
    } else if (act == "restart_script") {
        slash_cmd = arg.empty() ? "/script restart" : ("/script restart " + std::string(arg));
    } else if (act == "reload_profile" || act == "apply_profile") {
        slash_cmd = arg.empty() ? "/reloadprofile" : ("/reloadprofile " + std::string(arg));
    } else if (act == "reload_spells") {
        slash_cmd = "/reloadspells";
    } else if (act == "camp") {
        slash_cmd = "/camp";
    } else if (act == "return_to_bind") {
        slash_cmd = "/returntobind";
    } else if (act == "tp_to_me") {
        const std::string who = arg.empty() ? local_char : std::string(arg);
        slash_cmd = who.empty() ? "/tptome" : ("/tptome " + who);
    } else if (act == "tp_here") {
        slash_cmd = arg.empty() ? "/tphere" : ("/tphere " + std::string(arg));
    } else if (act == "sell_gems") {
        slash_cmd = "/sellgems";
    } else if (act == "melee_engage") {
        std::uint32_t tid = 0;
        if (conn_ && conn_->world().target_id != 0) {
            const auto& sp_map = conn_->world().spawns;
            if (auto it = sp_map.find(conn_->world().target_id);
                it != sp_map.end() && it->second.is_npc && !it->second.is_corpse) {
                tid = it->first;
            }
        }
        if (tid == 0 && bus_.connected()) {
            std::string ma_name = (combat_engine_ && !combat_engine_->profile().assist_target.empty())
                ? combat_engine_->profile().assist_target : std::string("Yavaha");
            for (const auto& p : bus_.cached_roster()) {
                if (iequals(p.character_name, ma_name) && p.target_id != 0) {
                    tid = p.target_id;
                    break;
                }
            }
        }
        if (tid == 0) {
            out_msg = "Melee Engage: target a live mob on Main Assist first.";
            return false;
        }
        slash_cmd = std::format("/hmelee_engage {}", tid);
    } else if (act == "gear_audit") {
        slash_cmd = "/gearaudit";
    } else if (act == "to_me") {
        // arg format: "<stop_at_entrance:0|1> [dest_char] [dest_zone]"
        std::string_view a = arg;
        const std::string stop_flag = game::next_cmd_arg(a);
        std::string dest_char = game::next_cmd_arg(a);
        std::string dest_zone = game::next_cmd_arg(a);
        if (dest_char.empty()) {
            // Default to Main Assist if configured and found on bus, else local character.
            if (combat_engine_ && !combat_engine_->profile().assist_target.empty()) {
                dest_char = combat_engine_->profile().assist_target;
            } else {
                dest_char = local_char;
            }
        }
        if (dest_zone.empty()) {
            if (iequals(dest_char, local_char) && conn_) {
                dest_zone = conn_->world().zone_short_name;
            } else if (bus_.connected()) {
                for (const auto& peer : bus_.cached_roster()) {
                    if (iequals(peer.character_name, dest_char) && !peer.zone_short.empty()) {
                        dest_zone = peer.zone_short;
                        break;
                    }
                }
            }
            if (dest_zone.empty() && conn_) dest_zone = conn_->world().zone_short_name;
        }
        if (dest_zone.empty()) {
            out_msg = "Cannot determine destination zone for To Me";
            return false;
        }
        const std::string stop_s = (stop_flag == "1" || stop_flag == "true" || stop_flag == "stop") ? "1" : "0";
        slash_cmd = std::format("/tome {} {} {}", dest_char, dest_zone, stop_s);
    } else if (act == "porter_all" || act == "porter") {
        std::string_view parg = arg;
        while (!parg.empty() && (parg.front() == ' ' || parg.front() == '\t')) parg.remove_prefix(1);
        while (!parg.empty() && (parg.back() == ' ' || parg.back() == '\t')) parg.remove_suffix(1);
        if (parg.empty()) {
            out_msg = "Porter destination zone is required";
            return false;
        }
        slash_cmd = "/porter " + std::string(parg);
    } else {
        out_msg = std::format("Unknown commander action '{}'", action);
        return false;
    }

    const std::string scope =
        (act == "porter_all") ? std::string("all")
                              : (target.empty() ? std::string("all") : std::string(target));
    bool local_ok = true;
    std::string local_msg;

    if (scope == "all" || targets_self) {
        ipc::CommandPacket local_pkt;
        local_pkt.target = session_id_;
        local_pkt.command = slash_cmd;
        const auto ack = handle_bus_command(local_pkt);
        local_ok = ack.ok;
        local_msg = ack.message;
    }

    if (scope == "all") {
        if (bus_.connected()) {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::AllExceptSelf;
            pkt.command = slash_cmd;
            const auto seq = bus_.send_command(std::move(pkt));
            out_msg = std::format("Sent '{}' to group (local: {}; bus seq #{})", slash_cmd, local_msg, seq);
            return local_ok;
        }
        out_msg = local_msg.empty() ? std::format("Executed '{}' locally", slash_cmd) : local_msg;
        return local_ok;
    }

    if (targets_self) {
        out_msg = local_msg;
        return local_ok;
    }

    if (!bus_.connected()) {
        out_msg = "Session bus disconnected; remote command not sent";
        return false;
    }
    ipc::CommandPacket pkt;
    pkt.scope = ipc::CommandScope::TargetPeer;
    pkt.target = scope;
    pkt.command = slash_cmd;
    const auto seq = bus_.send_command(std::move(pkt));
    out_msg = std::format("Dispatched '{}' to '{}' (seq #{})", slash_cmd, scope, seq);
    return seq != 0;
}

void ClientApp::scan_epic_self() {
    if (!epic_manager_ || !conn_ || !player_ready_ || screen_ != Screen::InGame) return;
    const auto& world = conn_->world();
    auto me_it = world.spawns.find(world.player_id);
    std::string cls = me_it != world.spawns.end() ? std::string(game::class_short_name(me_it->second.class_id)) : "";
    std::string srv = !server_profile_.name.empty() ? server_profile_.name : server_profile_.id;
    if (srv.empty()) srv = "default";
    std::string grp = active_commander_profile_;
    if (grp.empty() && !opts_.profile.empty()) {
        grp = std::filesystem::path(opts_.profile).stem().string();
    }
    if (grp.empty() && !combat_selection_group_.empty()) {
        grp = combat_selection_group_;
    }
    if (iequals(grp, "mq_group1") || iequals(grp, "group1")) grp = "Group 1";
    else if (iequals(grp, "mq_group2") || iequals(grp, "group2")) grp = "Group 2";
    else if (iequals(grp, "mq_group3") || iequals(grp, "group3")) grp = "Group 3";
    else if (iequals(grp, "mq_group4") || iequals(grp, "group4")) grp = "Group 4";
    if (grp.empty() && !conn_->group().leader.empty()) {
        grp = conn_->group().leader;
    }
    const auto now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    const auto snap = epic::snapshot_from_inventory(
        conn_->inventory(), srv, conn_->character_name(), cls, grp, opts_.account, now_ms, {}, &conn_->tasks());
    epic_manager_->scan_character(snap);
    if (lineup_store_ && !cls.empty()) {
        lineup_store_->ensure_character(srv, conn_->character_name(), cls, grp, now_ms);
    }
}

void ClientApp::evaluate_epic_loot_session() {
    if (!epic_manager_ || !conn_ || !player_ready_ || screen_ != Screen::InGame) return;
    const auto& sess = conn_->loot_session();
    if (!sess || !sess->open || !sess->complete) return;

    const auto& world = conn_->world();
    auto me_it = world.spawns.find(world.player_id);
    epic::LootEvaluationContext ctx;
    ctx.looter_server = !server_profile_.name.empty() ? server_profile_.name : server_profile_.id;
    if (ctx.looter_server.empty()) ctx.looter_server = "default";
    ctx.looter_character = conn_->character_name();
    ctx.looter_class = me_it != world.spawns.end() ? std::string(game::class_short_name(me_it->second.class_id)) : "";
    ctx.looter_group = active_commander_profile_;
    ctx.looter_online = true;
    ctx.looter_zoning = (screen_ != Screen::InGame);
    ctx.looter_dead = (me_it != world.spawns.end() && me_it->second.is_corpse);
    ctx.now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

    if (bus_.connected()) {
        for (const auto& peer : bus_.cached_roster()) {
            epic::PeerAvailability pa;
            pa.server = peer.server_name;
            pa.character = peer.character_name;
            pa.class_short = peer.class_short;
            pa.group_name = peer.active_profile;
            pa.online = peer.online;
            pa.in_same_group = !peer.group_leader.empty() && iequals(peer.group_leader, conn_->group().leader);
            pa.in_same_zone = iequals(peer.zone_short, world.zone_short_name);
            ctx.peers.push_back(std::move(pa));
        }
    }

    game::CompareOptions cmp_opts;
    cmp_opts.class_mask = conn_->player_class_mask();
    cmp_opts.can_use_all = conn_->server_ext().can_use_all_items(*conn_);
    const auto& profile = conn_->profile();
    cmp_opts.dual_wield = profile && profile->skills.size() > 22 && profile->skills[22] > 0;
    cmp_opts.slots_available = 0;
    for (int s = 0; s < 23; ++s) {
        if (game::inv_slot_available(s, profile ? profile->inventory_slot_mask : 0xffffffffu,
                                     profile ? profile->expansions : 0, 32)) {
            cmp_opts.slots_available |= 1u << s;
        }
    }
    game::mechanics::CharacterSheet cmp_scratch;
    const game::mechanics::Character* me_char = stats_ui_ ? stats_ui_->character() : nullptr;

    auto sanitize_diag = [](std::string_view sv) {
        std::string out(sv);
        for (char& ch : out) {
            if (ch == '|' || ch == '\r' || ch == '\n') ch = ' ';
        }
        return out;
    };

    // Master Looter mode: quest items (Epic + Casters'/Fighters' Guild) + gems only (no gear upgrades for now).
    constexpr bool kQuestAndGemsOnly = true;
    constexpr std::string_view kMasterLooter = "Dunos";
    const bool i_am_master_looter = iequals(ctx.looter_character, kMasterLooter);
    bool master_looter_in_zone = i_am_master_looter;
    if (!master_looter_in_zone && bus_.connected()) {
        for (const auto& p : ctx.peers) {
            if (p.online && p.in_same_zone && iequals(p.character, kMasterLooter)) {
                master_looter_in_zone = true;
                break;
            }
        }
    }
    const bool can_loot_gems = i_am_master_looter || !master_looter_in_zone;

    const auto all_profiles = epic_manager_->profiles_snapshot();
    auto is_peer_online_in_zone = [&](std::string_view ch_name) -> bool {
        if (iequals(ch_name, ctx.looter_character)) return true;
        for (const auto& p : ctx.peers) {
            if (p.online && p.in_same_zone && iequals(p.character, ch_name)) return true;
        }
        return false;
    };
    auto count_in_my_inventory = [&](std::string_view item_name) -> int {
        int count = 0;
        for (const auto& [k, inv_it] : conn_->inventory().items()) {
            (void)k;
            if (iequals(inv_it.name, item_name)) {
                count += static_cast<int>(std::max<std::uint32_t>(1, inv_it.stack_count));
            }
            for (const auto& b : inv_it.contents) {
                if (iequals(b.item.name, item_name)) {
                    count += static_cast<int>(std::max<std::uint32_t>(1, b.item.stack_count));
                }
            }
        }
        return count;
    };
    auto is_lore_owned = [&](const net::Item& it) -> bool {
        if (!it.is_lore()) return false;
        for (const auto& [k, inv_it] : conn_->inventory().items()) {
            (void)k;
            if (inv_it.id == it.id) return true;
            for (const auto& b : inv_it.contents) {
                if (b.item.id == it.id) return true;
            }
        }
        return false;
    };

    std::vector<std::int16_t> slots_to_loot;
    std::unordered_set<std::uint32_t> planned_epic_ids;
    std::unordered_map<std::string, int> planned_guild_self_qty;
    for (const auto& [slot, item] : sess->items) {
        const auto cand = epic::candidate_from_net_item(sess->corpse_id, slot, item);
        const auto dec = epic_manager_->evaluate_loot(cand, ctx, true);
        epic::LootDecisionOutcome final_outcome = dec.outcome;
        std::string final_recipient = dec.recipient;
        std::string final_reason = dec.reason;
        bool should_loot = !dec.dry_run &&
            (dec.outcome == epic::LootDecisionOutcome::LootForCharacter ||
             (dec.outcome == epic::LootDecisionOutcome::LootAndAssignLater && !dec.requires_confirmation));
        // Never loot duplicate copies of the same epic item/page on the same corpse (leave extras for other toons).
        if (should_loot && item.id != 0 && planned_epic_ids.contains(item.id)) {
            should_loot = false;
            final_outcome = epic::LootDecisionOutcome::LeaveBecauseUnnecessary;
            final_recipient.clear();
            final_reason = "Already looting 1 copy of this epic item from this corpse";
        }
        if (should_loot && item.id != 0) {
            planned_epic_ids.insert(item.id);
        }

        // Check Casters' Guild & Fighters' Guild quest item needs BEFORE gems/chests (e.g. King's Chest, A Glowing Black Stone).
        bool handled_by_guild_quest = false;
        if (!should_loot && !epic_manager_->policy().dry_run && !item.name.empty()) {
            const bool lore_owned = is_lore_owned(item);
            // 1. Does the local character need this item for an active Casters'/Fighters' Guild task?
            if (!lore_owned) {
                for (const auto& prof : all_profiles) {
                    if (!iequals(prof.character, ctx.looter_character)) continue;
                    for (const auto& gq : prof.guild_quests) {
                        if (!iequals(gq.state, "In Progress")) continue;
                        for (const auto& obj : gq.objectives) {
                            if (obj.done || obj.done_count >= obj.goal_count) continue;
                            if (!iequals(obj.item_name, item.name)) continue;
                            const int have_inv = count_in_my_inventory(item.name);
                            const int planned = planned_guild_self_qty[item.name];
                            if (obj.done_count + have_inv + planned < obj.goal_count) {
                                should_loot = true;
                                handled_by_guild_quest = true;
                                planned_guild_self_qty[item.name] = planned + 1;
                                final_outcome = epic::LootDecisionOutcome::LootForCharacter;
                                final_recipient = ctx.looter_character;
                                final_reason = std::format("Guild Quest ({}): need {} ({}/{})",
                                                           gq.guild_type, item.name, obj.done_count, obj.goal_count);
                                epic_manager_->update_last_diagnostic(ctx.looter_character, item.id,
                                                                      final_outcome, final_recipient, final_reason);
                                log::info("[epic_loot] char={} item_id={} item=\"{}\" decision=\"{}\"",
                                          ctx.looter_character, item.id, item.name, final_reason);
                                break;
                            }
                        }
                        if (handled_by_guild_quest) break;
                    }
                    break;
                }
            }
            // 2. Otherwise, does another online in-zone raid member need it for Casters'/Fighters' Guild?
            if (!handled_by_guild_quest && !should_loot &&
                final_outcome != epic::LootDecisionOutcome::LootForAnotherCharacter) {
                for (const auto& prof : all_profiles) {
                    if (iequals(prof.character, ctx.looter_character)) continue;
                    if (!is_peer_online_in_zone(prof.character)) continue;
                    for (const auto& gq : prof.guild_quests) {
                        if (!iequals(gq.state, "In Progress")) continue;
                        for (const auto& obj : gq.objectives) {
                            if (obj.done || obj.done_count >= obj.goal_count) continue;
                            if (!iequals(obj.item_name, item.name)) continue;
                            handled_by_guild_quest = true;
                            final_outcome = epic::LootDecisionOutcome::LootForAnotherCharacter;
                            final_recipient = prof.character;
                            final_reason = std::format("Guild Quest ({}): {} needs {} ({}/{})",
                                                       gq.guild_type, prof.character, item.name,
                                                       obj.done_count, obj.goal_count);
                            epic_manager_->update_last_diagnostic(ctx.looter_character, item.id,
                                                                  final_outcome, final_recipient, final_reason);
                            log::info("[epic_loot] char={} item_id={} item=\"{}\" decision=\"{}\"",
                                      ctx.looter_character, item.id, item.name, final_reason);
                            break;
                        }
                        if (handled_by_guild_quest) break;
                    }
                    if (handled_by_guild_quest) break;
                }
            }
        }

        if (!should_loot && !handled_by_guild_quest && !epic_manager_->policy().dry_run) {
            const bool lore_owned = is_lore_owned(item);
            if (!lore_owned) {
                if (can_loot_gems && epic::is_gem_or_diamond(item)) {
                    should_loot = true;
                    final_outcome = epic::LootDecisionOutcome::LootForCharacter;
                    final_recipient = ctx.looter_character;
                    final_reason = "Loot gem/diamond";
                    epic_manager_->update_last_diagnostic(ctx.looter_character, item.id,
                                                          final_outcome, final_recipient, final_reason);
                    log::info("[epic_loot] char={} class={} item_id={} item=\"{}\" decision=\"Loot gem/diamond\"",
                              ctx.looter_character, ctx.looter_class, item.id, item.name);
                } else if (!kQuestAndGemsOnly && can_loot_gems && epic::is_lootable_chest(item)) {
                    should_loot = true;
                    final_outcome = epic::LootDecisionOutcome::LootForCharacter;
                    final_recipient = ctx.looter_character;
                    final_reason = "Loot chest";
                    epic_manager_->update_last_diagnostic(ctx.looter_character, item.id,
                                                          final_outcome, final_recipient, final_reason);
                    log::info("[epic_loot] char={} class={} item_id={} item=\"{}\" decision=\"Loot chest\"",
                              ctx.looter_character, ctx.looter_class, item.id, item.name);
                } else if (!kQuestAndGemsOnly && item.equip_slots != 0 && me_char != nullptr) {
                    if (auto cmp = game::compare_item(*me_char, item, cmp_opts, cmp_scratch);
                        cmp && cmp->usable && !cmp->slots.empty()) {
                        const auto& best = cmp->slots.front();
                        if (best.verdict == game::Verdict::Upgrade ||
                            (best.verdict == game::Verdict::Mixed && best.score > 0.0)) {
                            should_loot = true;
                            final_outcome = epic::LootDecisionOutcome::LootForCharacter;
                            final_recipient = ctx.looter_character;
                            final_reason = std::format("Loot gear upgrade (slot {}, +{:.1f})", best.slot, best.score);
                            epic_manager_->update_last_diagnostic(ctx.looter_character, item.id,
                                                                  final_outcome, final_recipient, final_reason);
                            log::info("[epic_loot] char={} class={} item_id={} item=\"{}\" "
                                      "decision=\"Loot gear upgrade\" slot={} score={:.1f}",
                                      ctx.looter_character, ctx.looter_class, item.id, item.name,
                                      best.slot, best.score);
                        }
                    }
                }
            }
        }
        if (bus_.connected()) {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::AllExceptSelf;
            pkt.command = std::format("/epic_diag {}|{}|{}|{}|{}|{}|{}|{}|{}",
                                      ctx.now_ms,
                                      sanitize_diag(ctx.looter_character),
                                      sanitize_diag(ctx.looter_class),
                                      item.id,
                                      static_cast<unsigned>(final_outcome),
                                      dec.dry_run ? 1 : 0,
                                      sanitize_diag(final_recipient),
                                      sanitize_diag(item.name),
                                      sanitize_diag(final_reason));
            bus_.send_command(std::move(pkt));
        }
        if (should_loot) {
            slots_to_loot.push_back(slot);
            epic_manager_->mark_slot_looted(sess->corpse_id, slot, ctx.looter_character);
        } else if ((final_outcome == epic::LootDecisionOutcome::LootForAnotherCharacter ||
                    final_outcome == epic::LootDecisionOutcome::LeaveForAnotherGroup) &&
                   !final_recipient.empty() && !iequals(final_recipient, ctx.looter_character)) {
            const bool already_queued = std::any_of(
                pending_epic_handoffs_.begin(), pending_epic_handoffs_.end(),
                [&](const auto& h) { return h.first == sess->corpse_id && iequals(h.second, final_recipient); });
            if (!already_queued) {
                pending_epic_handoffs_.emplace_back(sess->corpse_id, final_recipient);
            }
        } else if (!kQuestAndGemsOnly && item.equip_slots != 0 && !item.is_bag() && item.no_rent != 0 &&
                   !epic_manager_->policy().dry_run && bus_.connected()) {
            // Master Looter gear-upgrade auction: broadcast item stats to raid peers so they evaluate
            // in-memory without walking to or opening the corpse; highest upgrade bidder gets handed off.
            const auto mono_now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());
            if (gear_poll_corpse_id_ != sess->corpse_id) {
                gear_poll_corpse_id_ = sess->corpse_id;
                gear_poll_best_char_.clear();
                gear_poll_best_score_ = 0.0;
            }
            gear_poll_resolve_at_ms_ = mono_now_ms + 450;
            ipc::CommandPacket poll;
            poll.scope = ipc::CommandScope::AllExceptSelf;
            poll.command = std::format("/epic_gear_need {}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
                                       sess->corpse_id,
                                       item.id,
                                       item.equip_slots,
                                       item.classes,
                                       item.races,
                                       item.ac,
                                       item.hp,
                                       item.mana,
                                       item.damage,
                                       item.delay,
                                       item.req_level,
                                       item.lore_group,
                                       static_cast<unsigned>(item.item_type),
                                       item.haste,
                                       item.attack,
                                       sanitize_diag(item.name));
            bus_.send_command(std::move(poll));
        }
    }
    if (!slots_to_loot.empty()) {
        conn_->auto_loot_slots_confirmed(slots_to_loot);
    }
}

namespace {

std::uint32_t resolve_active_or_nearest_corpse(const net::GameConnection& conn,
                                               std::uint32_t active_corpse_id) {
    const auto& world = conn.world();
    const game::Spawn* me = world.player();
    if (!me || me->is_corpse) return 0;

    if (active_corpse_id != 0) {
        if (auto it = world.spawns.find(active_corpse_id);
            it != world.spawns.end() && it->second.is_corpse) {
            return active_corpse_id;
        }
    }
    if (world.target_id != 0) {
        if (auto it = world.spawns.find(world.target_id);
            it != world.spawns.end() && it->second.is_corpse) {
            return world.target_id;
        }
    }
    std::uint32_t best_id = 0;
    float best_dist = 250.0f;
    for (const auto& [sid, sp] : world.spawns) {
        if (!sp.is_corpse) continue;
        const float dist = game::player_distance(&sp.position, &me->position, 1.2f);
        if (dist < best_dist) {
            best_dist = dist;
            best_id = sid;
        }
    }
    return best_id;
}

} // namespace

void ClientApp::on_cannot_see_target() {
    if (!conn_ || !player_ready_ || screen_ != Screen::InGame || !nav_ || last_player_moved_) return;
    if (!conn_->auto_attack() && melee_engage_target_id_ == 0) return;

    const auto now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());
    if (now_ms - last_melee_reposition_ms_ < 1200) return;

    const auto& world = conn_->world();
    const game::Spawn* me = world.player();
    const std::uint32_t tid = (world.target_id != 0) ? world.target_id : melee_engage_target_id_;
    if (!me || me->is_corpse || tid == 0) return;
    const auto it = world.spawns.find(tid);
    if (it == world.spawns.end() || !it->second.is_npc || it->second.is_corpse) return;

    const game::Spawn& target = it->second;
    const float dist = game::player_distance(&target.position, &me->position, 1.0f);
    if (dist > 120.0f) return;

    last_melee_reposition_ms_ = now_ms;
    const std::uint32_t step = melee_reposition_step_++ % 4;
    if (conn_->sitting()) conn_->set_sitting(false);
    conn_->set_running(true);
    face_target();

    // Reposition cycle when LOS or range fails during melee:
    // 0 = straight into target center, 1 = 45deg left flank, 2 = 45deg right flank, 3 = behind target.
    const float offset_dist = std::clamp(target.melee_radius * 0.55f, 3.0f, 5.5f);
    glm::vec3 dest = target.position;
    if (step == 1 || step == 2) {
        const float dx = me->position.x - target.position.x;
        const float dy = me->position.y - target.position.y;
        const float base_angle = std::atan2(dy, dx);
        const float angle = base_angle + (step == 1 ? 0.785398f : -0.785398f); // +/- 45 deg
        dest.x = target.position.x + std::cos(angle) * offset_dist;
        dest.y = target.position.y + std::sin(angle) * offset_dist;
    } else if (step == 3) {
        // EQ heading: 0..512 -> radians; move opposite the target's facing direction (behind).
        const float behind_rad = (target.heading * (6.2831853f / 512.0f)) + 3.1415926f;
        dest.x = target.position.x + std::cos(behind_rad) * offset_dist;
        dest.y = target.position.y + std::sin(behind_rad) * offset_dist;
    }

    nav_->go_to_point(dest, step == 0 ? 2.0f : 1.5f, target.name, /*straight=*/true);
    log::info("[melee] char={} cannot see / too far from {} (dist={:.1f}) -> repositioning step={}",
              conn_->character_name(), target.name, dist, step);
}

void ClientApp::on_too_far_to_loot() {
    if (!conn_ || !player_ready_ || screen_ != Screen::InGame) return;
    const auto now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());
    const std::uint32_t cid = resolve_active_or_nearest_corpse(*conn_, epic_auto_loot_opened_corpse_id_);
    if (cid == 0) return;

    recently_looted_corpses_.erase(cid);
    corpse_busy_until_ms_.erase(cid);
    epic_auto_loot_opened_corpse_id_ = 0;
    if (last_evaluated_epic_corpse_id_ == cid) last_evaluated_epic_corpse_id_ = 0;
    pending_loot_retry_corpse_id_ = cid;
    pending_loot_retry_until_ms_ = now_ms + 15000;
    epic_walking_corpse_id_ = cid;
    last_loot_retry_nav_ms_ = now_ms;
    if (nav_) {
        const auto& world = conn_->world();
        const game::Spawn* me = world.player();
        if (auto cit = world.spawns.find(cid); cit != world.spawns.end()) {
            glm::vec3 dest = cit->second.position;
            if (me) {
                const float horiz = glm::length(glm::vec2(dest - me->position));
                const float dz = std::abs(dest.z - me->position.z);
                // If standing directly on top of a prop/sundial/pedestal above the corpse, step 12u
                // sideways off it so gravity drops us down to the corpse's Z level.
                if (horiz < 10.0f && dz > 6.0f) {
                    const float angle = static_cast<float>(now_ms % 628) * 0.01f;
                    dest.x += std::cos(angle) * 12.0f;
                    dest.y += std::sin(angle) * 12.0f;
                }
            }
            nav_->go_to_point(dest, 2.0f, cit->second.name, /*straight=*/true);
        } else {
            nav_->go_to_spawn(cid, 2.0f);
        }
    }
}

void ClientApp::on_corpse_busy() {
    if (!conn_ || !player_ready_ || screen_ != Screen::InGame) return;
    const auto now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());
    const std::uint32_t cid = resolve_active_or_nearest_corpse(*conn_, epic_auto_loot_opened_corpse_id_);
    epic_auto_loot_opened_corpse_id_ = 0;
    pending_loot_retry_corpse_id_ = 0;
    epic_walking_corpse_id_ = 0;
    if (epic_locked_corpse_id_ != 0 && bus_.connected()) {
        ipc::CommandPacket pkt;
        pkt.scope = ipc::CommandScope::AllExceptSelf;
        pkt.command = std::format("/epic_corpse_unlock {}", epic_locked_corpse_id_);
        bus_.send_command(std::move(pkt));
        epic_locked_corpse_id_ = 0;
    }
    if (cid == 0) return;

    const std::uint8_t retries = ++corpse_busy_retries_[cid];
    if (retries >= 3) {
        recently_looted_corpses_[cid] = now_ms;
        corpse_busy_until_ms_.erase(cid);
    } else {
        const std::uint64_t jitter =
            static_cast<std::uint64_t>(std::hash<std::string>{}(conn_->character_name()) % 4000);
        corpse_busy_until_ms_[cid] = now_ms + 8000 + jitter;
        loot_busy_pause_until_ms_ = now_ms + 1200 + (jitter % 1500);
    }
    if (nav_ && nav_->has_goal()) nav_->stop("Corpse busy; waiting");
}

bool ClientApp::tick_loot_distance_retry(std::uint64_t now_ms) {
    if (pending_loot_retry_corpse_id_ == 0) return false;
    if (!conn_ || !player_ready_ || screen_ != Screen::InGame) {
        pending_loot_retry_corpse_id_ = 0;
        epic_walking_corpse_id_ = 0;
        return false;
    }
    if (const auto& sess = conn_->loot_session(); sess && sess->open) {
        pending_loot_retry_corpse_id_ = 0;
        epic_walking_corpse_id_ = 0;
        return false;
    }
    if (last_player_moved_ || now_ms > pending_loot_retry_until_ms_) {
        pending_loot_retry_corpse_id_ = 0;
        epic_walking_corpse_id_ = 0;
        return false;
    }
    const auto& world = conn_->world();
    const game::Spawn* me = world.player();
    const auto it = world.spawns.find(pending_loot_retry_corpse_id_);
    if (!me || me->is_corpse || it == world.spawns.end() || !it->second.is_corpse) {
        pending_loot_retry_corpse_id_ = 0;
        epic_walking_corpse_id_ = 0;
        return false;
    }

    const float dist = game::player_distance(&it->second.position, &me->position, 1.2f);
    if (dist <= 8.0f) {
        const std::uint32_t cid = pending_loot_retry_corpse_id_;
        pending_loot_retry_corpse_id_ = 0;
        epic_walking_corpse_id_ = 0;
        if (nav_ && nav_->has_goal()) nav_->stop("Reached corpse to loot");
        last_epic_loot_attempt_ms_ = now_ms;
        epic_auto_loot_opened_corpse_id_ = cid;
        conn_->set_target(cid);
        conn_->loot(cid);
        return false;
    }

    epic_walking_corpse_id_ = pending_loot_retry_corpse_id_;
    if (nav_ && !nav_->has_goal() && (now_ms - last_loot_retry_nav_ms_) >= 500) {
        last_loot_retry_nav_ms_ = now_ms;
        glm::vec3 dest = it->second.position;
        const float horiz = glm::length(glm::vec2(dest - me->position));
        const float dz = std::abs(dest.z - me->position.z);
        if (horiz < 10.0f && dz > 6.0f) {
            const float angle = static_cast<float>(now_ms % 628) * 0.01f;
            dest.x += std::cos(angle) * 12.0f;
            dest.y += std::sin(angle) * 12.0f;
        }
        nav_->go_to_point(dest, 2.0f, it->second.name, /*straight=*/true);
    }
    return true;
}

void ClientApp::tick_epic_auto_loot(std::uint64_t now_ms) {
    if (!epic_manager_ || !conn_ || !player_ready_ || screen_ != Screen::InGame) return;

    auto broadcast_corpse_bus = [&](std::string_view cmd_name, std::uint32_t cid) {
        if (cid == 0 || !bus_.connected()) return;
        ipc::CommandPacket pkt;
        pkt.scope = ipc::CommandScope::AllExceptSelf;
        if (cmd_name == "/epic_corpse_lock") {
            pkt.command = std::format("{} {} {}", cmd_name, cid, conn_->character_name());
        } else {
            pkt.command = std::format("{} {}", cmd_name, cid);
        }
        bus_.send_command(std::move(pkt));
    };
    auto release_corpse_lock = [&]() {
        if (epic_locked_corpse_id_ != 0) {
            broadcast_corpse_bus("/epic_corpse_unlock", epic_locked_corpse_id_);
            epic_locked_corpse_id_ = 0;
        }
    };

    const auto& sess = conn_->loot_session();
    if (sess && !sess->open) {
        // An OP_LootRequest is currently in flight; wait for the server to open
        // or refuse it before walking to or requesting another corpse.
        // Only time out requests that auto-loot itself initiated; never abort a
        // manual right-click OP_LootRequest that is still waiting for the server.
        if (epic_auto_loot_opened_corpse_id_ != 0 &&
            sess->corpse_id == epic_auto_loot_opened_corpse_id_ &&
            last_epic_loot_attempt_ms_ != 0 && (now_ms - last_epic_loot_attempt_ms_) >= 4000) {
            conn_->end_loot();
            epic_auto_loot_opened_corpse_id_ = 0;
            release_corpse_lock();
        }
        return;
    }
    if (sess && sess->open) {
        pending_loot_retry_corpse_id_ = 0;
        if (sess->complete && sess->corpse_id != last_evaluated_epic_corpse_id_) {
            last_evaluated_epic_corpse_id_ = sess->corpse_id;
            if (epic_handoff_corpse_id_ == sess->corpse_id) epic_handoff_corpse_id_ = 0;
            evaluate_epic_loot_session();
            recently_looted_corpses_[sess->corpse_id] = now_ms;
        } else if (sess->complete && sess->corpse_id == last_evaluated_epic_corpse_id_ &&
                   sess->corpse_id == epic_auto_loot_opened_corpse_id_ && !conn_->auto_loot_in_progress()) {
            const std::uint32_t done_cid = sess->corpse_id;
            const bool corpse_empty = sess->items.empty();
            conn_->end_loot();
            epic_auto_loot_opened_corpse_id_ = 0;
            if (corpse_empty) {
                broadcast_corpse_bus("/epic_corpse_empty", done_cid);
                epic_locked_corpse_id_ = 0;
            } else {
                release_corpse_lock();
            }
            scan_epic_self();
        }
        return;
    }

    if (tick_loot_distance_retry(now_ms)) return;
    if (now_ms < loot_busy_pause_until_ms_) return;

    // Loot window is now closed: notify the next peer we left a NO DROP epic item for so they loot immediately.
    if (!pending_epic_handoffs_.empty() && bus_.connected()) {
        auto handoffs = std::move(pending_epic_handoffs_);
        pending_epic_handoffs_.clear();
        // Broadcast with explicit recipient character name (AllExceptSelf) so broker never drops it on session_id mismatch.
        const auto& [hcid, recipient] = handoffs.front();
        ipc::CommandPacket pkt;
        pkt.scope = ipc::CommandScope::AllExceptSelf;
        pkt.command = std::format("/epic_handoff {} {}", hcid, recipient);
        bus_.send_command(std::move(pkt));
        log::info("[epic_loot] char={} handed off corpse {} to {}",
                  conn_->character_name(), hcid, recipient);
    }

    // Resolve Master Looter gear-upgrade auction once the 450ms peer bid window expires.
    if (gear_poll_corpse_id_ != 0 && now_ms >= gear_poll_resolve_at_ms_) {
        const std::uint32_t gcid = gear_poll_corpse_id_;
        const std::string winner = std::move(gear_poll_best_char_);
        const double best_score = gear_poll_best_score_;
        gear_poll_corpse_id_ = 0;
        gear_poll_resolve_at_ms_ = 0;
        gear_poll_best_char_.clear();
        gear_poll_best_score_ = 0.0;
        if (!winner.empty() && bus_.connected()) {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::AllExceptSelf;
            pkt.command = std::format("/epic_handoff {} {}", gcid, winner);
            bus_.send_command(std::move(pkt));
            log::info("[epic_loot] Master Looter {} calling {} to loot gear upgrade (+{:.1f}) on corpse {}",
                      conn_->character_name(), winner, best_score, gcid);
            conn_->show_chat(std::format("Master Looter: calling {} to loot gear upgrade (+{:.1f}) on corpse {}.",
                                         winner, best_score, gcid), 15);
        }
    }

    last_evaluated_epic_corpse_id_ = 0;
    if (epic_auto_loot_opened_corpse_id_ != 0 && (now_ms - last_epic_loot_attempt_ms_) >= 1500) {
        epic_auto_loot_opened_corpse_id_ = 0;
        release_corpse_lock();
    }

    const bool forced = (now_ms < force_epic_corpse_check_until_ms_);
    const bool has_direct_handoff = (epic_handoff_corpse_id_ != 0);

    // Master Looter architecture: Dunos is the single Master Looter who scans and opens corpses,
    // loots gems/chests/own upgrades, and sends /epic_handoff to the exact toon who needs any NO DROP
    // epic page/book. All other 23 toons stay put unless they received a direct /epic_handoff
    // (or Dunos is not online in this zone, in which case Yavaha/others fall back cleanly).
    constexpr std::string_view kMasterLooter = "Dunos";
    const bool i_am_master_looter = iequals(conn_->character_name(), kMasterLooter);
    bool master_looter_in_zone = i_am_master_looter;
    if (!master_looter_in_zone && bus_.connected()) {
        const std::string my_zone = conn_->world().zone_short_name;
        for (const auto& p : bus_.cached_roster()) {
            if (p.online && iequals(p.character_name, kMasterLooter) && iequals(p.zone_short, my_zone)) {
                master_looter_in_zone = true;
                break;
            }
        }
    }
    if (master_looter_in_zone && !i_am_master_looter && !has_direct_handoff) {
        epic_walking_corpse_id_ = 0;
        release_corpse_lock();
        return;
    }

    const bool combat_or_assist_active = conn_->in_combat();
    if (last_player_moved_ || combat_or_assist_active) {
        epic_walking_corpse_id_ = 0;
        release_corpse_lock();
        return;
    }
    if (!forced && !epic_manager_->is_character_loot_enabled(conn_->character_name())) {
        epic_walking_corpse_id_ = 0;
        release_corpse_lock();
        return;
    }
    if (epic_manager_->policy().dry_run) {
        epic_walking_corpse_id_ = 0;
        release_corpse_lock();
        return;
    }

    for (auto it = recently_looted_corpses_.begin(); it != recently_looted_corpses_.end();) {
        if (now_ms > it->second && (now_ms - it->second) > 1800000) it = recently_looted_corpses_.erase(it);
        else ++it;
    }
    for (auto it = corpse_busy_until_ms_.begin(); it != corpse_busy_until_ms_.end();) {
        if (now_ms >= it->second) it = corpse_busy_until_ms_.erase(it);
        else ++it;
    }
    for (auto it = peer_corpse_locked_until_ms_.begin(); it != peer_corpse_locked_until_ms_.end();) {
        if (now_ms >= it->second) it = peer_corpse_locked_until_ms_.erase(it);
        else ++it;
    }

    const auto& world = conn_->world();
    const game::Spawn* me = world.player();
    if (!me || me->is_corpse || me->invis_rank > 0) {
        epic_walking_corpse_id_ = 0;
        release_corpse_lock();
        return;
    }

    // LootNScoot-inspired safety parameters: keep characters tight to the group,
    // ignore corpses on other floors, and never walk near live mobs to prevent trains.
    const float kMaxCorpseRadius = forced ? 150.0f : 65.0f;
    const float kMaxCorpseZRadius = forced ? 80.0f : 35.0f;
    constexpr float kMaxLeaderCorpseRadius = 65.0f;
    constexpr float kMaxLeaderLeashRadius = 75.0f;
    constexpr float kMobsTooCloseCorpse = 45.0f;
    constexpr float kMobsTooClosePath = 35.0f;

    // Resolve group anchor (follow target or assist leader) if present in zone.
    const game::Spawn* anchor = nullptr;
    if (last_combat_snapshot_.follow_target_id != 0) {
        if (auto ait = world.spawns.find(last_combat_snapshot_.follow_target_id);
            ait != world.spawns.end() && !ait->second.is_corpse) {
            anchor = &ait->second;
        }
    }
    if (!anchor && combat_engine_) {
        const auto& prof = combat_engine_->profile();
        const std::string& leader_name = !prof.follow_target.empty() ? prof.follow_target : prof.assist_target;
        if (!leader_name.empty() && !iequals(leader_name, conn_->character_name())) {
            for (const auto& [sid, sp] : world.spawns) {
                if (!sp.is_npc && !sp.is_corpse && iequals(sp.name, leader_name)) {
                    anchor = &sp;
                    break;
                }
            }
        }
    }
    // If we are already far from the group anchor, catch up to the group instead of wandering off to loot.
    if (anchor && !forced) {
        const float dist_to_anchor = game::player_distance(&anchor->position, &me->position, 1.2f);
        if (dist_to_anchor > kMaxLeaderLeashRadius) {
            if (epic_walking_corpse_id_ != 0 && nav_ && nav_->has_goal()) nav_->stop("");
            epic_walking_corpse_id_ = 0;
            release_corpse_lock();
            return;
        }
    }

    auto is_live_hostile_npc = [](const game::Spawn& sp) -> bool {
        if (!sp.is_npc || sp.is_corpse || !sp.targetable) return false;
        if (sp.pet_owner_id != 0 || sp.summoned || sp.temp_pet || sp.mercenary) return false;
        // Exclude non-combat utility NPCs (guildmasters 20-35, bankers 40, merchants 41, recruiters/tribute/etc. 60-70).
        if (sp.class_id >= 20 && sp.class_id <= 70) return false;
        return true;
    };
    auto is_corpse_safe = [&](const game::Spawn& corpse, float dist_to_me, bool is_handoff) -> bool {
        const float max_z = (is_handoff || forced) ? 80.0f : kMaxCorpseZRadius;
        if (std::abs(corpse.position.z - me->position.z) > max_z) return false;
        if (is_handoff || dist_to_me <= 22.0f || (forced && dist_to_me <= 150.0f)) return true; // standing over corpse, handoff, or explicit Loot (Dunos)
        if (anchor && !forced) {
            if (std::abs(corpse.position.z - anchor->position.z) > kMaxCorpseZRadius) return false;
            if (game::player_distance(&corpse.position, &anchor->position, 1.2f) > kMaxLeaderCorpseRadius) {
                return false;
            }
        }
        const glm::vec3 mid = (me->position + corpse.position) * 0.5f;
        for (const auto& [osid, osp] : world.spawns) {
            if (!is_live_hostile_npc(osp)) continue;
            if (std::abs(osp.position.z - corpse.position.z) <= 35.0f &&
                game::player_distance(&osp.position, &corpse.position, 1.2f) < kMobsTooCloseCorpse) {
                return false;
            }
            if (std::abs(osp.position.z - mid.z) <= 35.0f &&
                game::player_distance(&osp.position, &mid, 1.2f) < kMobsTooClosePath) {
                return false;
            }
        }
        return true;
    };

    // Prune stale first-seen / retry entries for despawned corpses.
    for (auto it = corpse_first_seen_ms_.begin(); it != corpse_first_seen_ms_.end();) {
        if (!world.spawns.contains(it->first)) {
            corpse_busy_retries_.erase(it->first);
            it = corpse_first_seen_ms_.erase(it);
        } else {
            ++it;
        }
    }

    const std::uint64_t stagger_ms =
        forced ? 0ULL : (static_cast<std::uint64_t>(std::hash<std::string>{}(conn_->character_name()) % 24) * 350ULL);

    // Exclude player corpses (e.g. "Yavaha's_corpse") while allowing ALL NPC corpses — including
    // NPC corpses already on the ground at zone-in/reconnect (where s.npc==2 sets is_corpse=true, is_npc=false).
    auto is_player_corpse_name = [&](const std::string& raw_name) -> bool {
        const auto apos = raw_name.find('\'');
        if (apos == std::string::npos) return false;
        const std::string owner = raw_name.substr(0, apos);
        if (iequals(owner, conn_->character_name())) return true;
        if (conn_->group().has_member(owner)) return true;
        if (conn_->raid().is_member(owner)) return true;
        if (bus_.connected()) {
            for (const auto& p : bus_.cached_roster()) {
                if (!p.character_name.empty() && iequals(owner, p.character_name)) return true;
            }
        }
        return false;
    };

    std::uint32_t best_id = 0;
    float best_dist = kMaxCorpseRadius;
    float best_max_reach = 14.0f;
    for (const auto& [sid, sp] : world.spawns) {
        if (!sp.is_corpse) continue;
        if (!sp.is_npc && is_player_corpse_name(sp.name)) continue;
        const bool is_handoff = (epic_handoff_corpse_id_ != 0 && sid == epic_handoff_corpse_id_);
        if (!is_handoff && recently_looted_corpses_.contains(sid)) continue;
        if (corpse_busy_until_ms_.contains(sid)) continue;
        if (!is_handoff && peer_corpse_locked_until_ms_.contains(sid)) continue;
        const float dist = game::player_distance(&sp.position, &me->position, 1.2f);
        if (!is_handoff && dist >= best_dist) continue;
        if (is_handoff && dist > 120.0f) continue;
        if (!is_corpse_safe(sp, dist, is_handoff)) continue;
        if (!is_handoff) {
            const auto [seen_it, inserted] = corpse_first_seen_ms_.emplace(sid, now_ms);
            if (now_ms < seen_it->second + stagger_ms) continue;
        }
        best_dist = is_handoff ? -1.0f : dist;
        best_id = sid;
        best_max_reach = sp.heights.avatar_height * 1.6f + 12.0f;
        if (is_handoff) break;
    }
    if (epic_handoff_corpse_id_ != 0 && !world.spawns.contains(epic_handoff_corpse_id_)) {
        epic_handoff_corpse_id_ = 0;
    }
    if (best_id == 0) {
        if (forced && (now_ms - last_epic_loot_attempt_ms_) >= 3000) {
            last_epic_loot_attempt_ms_ = now_ms;
            int total_corpses = 0;
            float nearest_corpse_dist = 1e9f;
            std::string nearest_corpse_name;
            for (const auto& [sid, sp] : world.spawns) {
                if (!sp.is_corpse) continue;
                ++total_corpses;
                const float d = game::player_distance(&sp.position, &me->position, 1.2f);
                if (d < nearest_corpse_dist) {
                    nearest_corpse_dist = d;
                    nearest_corpse_name = sp.name;
                }
            }
            log::info("[epic_loot] char={} forced check found best_id=0 (corpses_in_zone={} nearest=\"{}\" dist={:.1f} dry_run={} in_combat={} invis={})",
                      conn_->character_name(), total_corpses, nearest_corpse_name,
                      total_corpses > 0 ? nearest_corpse_dist : -1.0f,
                      epic_manager_->policy().dry_run ? 1 : 0,
                      conn_->in_combat() ? 1 : 0,
                      me->invis_rank);
        }
        if (epic_walking_corpse_id_ != 0 && nav_ && nav_->has_goal()) nav_->stop("");
        epic_walking_corpse_id_ = 0;
        release_corpse_lock();
        return;
    }

    if (epic_locked_corpse_id_ != best_id) {
        release_corpse_lock();
        epic_locked_corpse_id_ = best_id;
        broadcast_corpse_bus("/epic_corpse_lock", best_id);
    }

    const bool arrived_at_corpse =
        nav_ && epic_walking_corpse_id_ == best_id && !nav_->has_goal() &&
        (now_ms - last_epic_corpse_nav_ms_) >= 300;
    const float direct_loot_dist = 12.0f;
    const float arrived_loot_dist = std::min(24.0f, best_max_reach);
    if (best_dist <= direct_loot_dist || (arrived_at_corpse && best_dist <= arrived_loot_dist)) {
        if (nav_ && nav_->has_goal()) nav_->stop("Reached corpse for epic loot");
        if ((now_ms - last_epic_loot_attempt_ms_) >= 1500) {
            epic_walking_corpse_id_ = 0;
            last_epic_loot_attempt_ms_ = now_ms;
            epic_auto_loot_opened_corpse_id_ = best_id;
            log::info("[epic_loot] char={} opening corpse {} (dist={:.1f}, max_reach={:.1f}, forced={})",
                      conn_->character_name(), best_id, best_dist, best_max_reach, forced ? 1 : 0);
            conn_->set_target(best_id);
            conn_->loot(best_id);
        } else {
            epic_walking_corpse_id_ = best_id;
        }
    } else if (nav_) {
        const bool stopped_short_on_mesh =
            (epic_walking_corpse_id_ == best_id && !nav_->has_goal() && (now_ms - last_epic_corpse_nav_ms_) >= 600);
        if (epic_walking_corpse_id_ != best_id || stopped_short_on_mesh) {
            epic_walking_corpse_id_ = best_id;
            last_epic_corpse_nav_ms_ = now_ms;
            if (stopped_short_on_mesh) {
                // Mesh returned a partial path stopping short of an off-mesh corpse (e.g. Warlord Statue):
                // walk straight to the corpse from the mesh edge.
                if (auto cit = world.spawns.find(best_id); cit != world.spawns.end()) {
                    nav_->go_to_point(cit->second.position, 6.0f, cit->second.name, /*straight=*/true);
                }
            } else {
                const std::string err = nav_->go_to_spawn(best_id, 6.0f);
                if (!err.empty() || nav_->is_partial()) {
                    if (auto cit = world.spawns.find(best_id); cit != world.spawns.end()) {
                        nav_->go_to_point(cit->second.position, 6.0f, cit->second.name, /*straight=*/true);
                    }
                }
            }
        }
    }
}

void ClientApp::tick_auto_equip_armor(std::uint64_t now_ms) {
    if (!conn_ || !player_ready_ || screen_ != Screen::InGame || !stats_ui_) return;
    const game::mechanics::Character* me_char = stats_ui_->character();
    if (!me_char) return;

    const auto& inv = conn_->inventory();
    const bool has_cursor_coins = std::any_of(
        conn_->cursor_coins().begin(), conn_->cursor_coins().end(), [](std::uint32_t c) { return c != 0; });

    // Advance an in-flight auto-equip state machine.
    if (auto_equip_.phase != AutoEquipState::Phase::Idle) {
        if (auto_equip_.phase == AutoEquipState::Phase::WaitingPickup) {
            if (const auto* cur = inv.cursor(); cur && cur->id == auto_equip_.new_item_id) {
                if ((now_ms - auto_equip_.step_ms) >= 350) {
                    auto_equip_.phase = AutoEquipState::Phase::WaitingSwap;
                    auto_equip_.step_ms = now_ms;
                    conn_->click_slot(net::ItemSlot::possessions(auto_equip_.target_worn_slot));
                }
                return;
            }
            if ((now_ms - auto_equip_.step_ms) >= 3000) {
                if (inv.cursor()) conn_->auto_inventory();
                auto_equip_ = {};
            }
            return;
        }
        if (auto_equip_.phase == AutoEquipState::Phase::WaitingSwap) {
            // Auto-accept Attune confirmation if equipping an Attuneable armor upgrade.
            if (const auto conf = conn_->confirmation(); conf && conf->id == net::kConfirmAttune) {
                conn_->answer_confirmation(true);
                auto_equip_.step_ms = now_ms;
                return;
            }
            const auto* worn = inv.at(net::ItemSlot::possessions(auto_equip_.target_worn_slot));
            if (worn && worn->id == auto_equip_.new_item_id && (now_ms - auto_equip_.step_ms) >= 350) {
                log::info("[auto_equip] char={} equipped \"{}\" in slot {} (replaced \"{}\")",
                          conn_->character_name(), auto_equip_.new_item_name,
                          auto_equip_.target_worn_slot,
                          auto_equip_.old_item_name.empty() ? "<empty>" : auto_equip_.old_item_name);
                conn_->show_chat("Auto-equipped: " + auto_equip_.new_item_name, 15);
                if (auto_equip_.old_item_id != 0 && inv.cursor() && inv.cursor()->id == auto_equip_.old_item_id) {
                    if (auto_equip_.old_keep_in_bag) {
                        conn_->auto_inventory();
                        log::info("[auto_equip] char={} stowed replaced armor \"{}\" in bag (has augments/quest)",
                                  conn_->character_name(), auto_equip_.old_item_name);
                        conn_->show_chat("Kept old armor in bag (augments/quest): " + auto_equip_.old_item_name, 15);
                    } else {
                        conn_->destroy_cursor();
                        log::info("[auto_equip] char={} destroyed lesser armor \"{}\"",
                                  conn_->character_name(), auto_equip_.old_item_name);
                        conn_->show_chat("Destroyed lesser armor: " + auto_equip_.old_item_name, 15);
                    }
                    auto_equip_.phase = AutoEquipState::Phase::WaitingDispose;
                    auto_equip_.step_ms = now_ms;
                    return;
                }
                auto_equip_ = {};
                last_auto_equip_scan_ms_ = now_ms;
                return;
            }
            if ((now_ms - auto_equip_.step_ms) >= 3500) {
                if (inv.cursor()) conn_->auto_inventory();
                auto_equip_ = {};
                last_auto_equip_scan_ms_ = now_ms;
            }
            return;
        }
        if (auto_equip_.phase == AutoEquipState::Phase::WaitingDispose) {
            if (!inv.cursor() || (now_ms - auto_equip_.step_ms) >= 1500) {
                if (inv.cursor()) conn_->auto_inventory();
                auto_equip_ = {};
                last_auto_equip_scan_ms_ = now_ms;
            }
            return;
        }
        return;
    }

    // Idle: only scan periodically and when completely safe (out of combat, no open windows, empty cursor).
    if ((now_ms - last_auto_equip_scan_ms_) < 2000) return;
    if (conn_->in_combat() || !last_combat_snapshot_.xtarget_haters.empty()) return;
    if (conn_->loot_session() || conn_->trade() || conn_->bank() || conn_->merchant()) return;
    if (inv.cursor() || has_cursor_coins || conn_->confirmation()) return;
    if (epic_manager_ && (!epic_manager_->is_character_loot_enabled(conn_->character_name()) ||
                          epic_manager_->policy().dry_run)) {
        return;
    }
    last_auto_equip_scan_ms_ = now_ms;

    game::CompareOptions cmp_opts;
    cmp_opts.class_mask = conn_->player_class_mask();
    cmp_opts.can_use_all = conn_->server_ext().can_use_all_items(*conn_);
    const auto& profile = conn_->profile();
    cmp_opts.dual_wield = profile && profile->skills.size() > 22 && profile->skills[22] > 0;
    cmp_opts.slots_available = 0;
    for (int s = 0; s < 23; ++s) {
        if (game::inv_slot_available(s, profile ? profile->inventory_slot_mask : 0xffffffffu,
                                     profile ? profile->expansions : 0, 32)) {
            cmp_opts.slots_available |= 1u << s;
        }
    }
    const net::Item* primary = inv.at(net::ItemSlot::possessions(net::kSlotPrimary));
    const net::Item* secondary = inv.at(net::ItemSlot::possessions(net::kSlotSecondary));
    game::mechanics::CharacterSheet cmp_scratch;

    auto is_weapon_or_hand_slot = [](int s) -> bool {
        return s == net::kSlotPrimary || s == net::kSlotSecondary || s == net::kSlotRange;
    };

    // Helper to iterate all general-inventory items (both top-level general slots 23..32 and bag contents).
    auto for_each_general_item = [&](const auto& fn) {
        for (const auto& [key, item] : inv.items()) {
            if (key.first != net::kInvPossessions) continue;
            if (key.second < net::kSlotGeneral1 || key.second > net::kSlotGeneral10) continue;
            if (fn(net::ItemSlot::possessions(key.second), item)) return;
            for (const auto& b : item.contents) {
                if (fn(net::ItemSlot::possessions(key.second, static_cast<std::int16_t>(b.index)), b.item)) return;
            }
        }
    };

    // Priority 1: If "Noobie Item v2" is in bags and not worn in Charm slot (0), equip it and keep old charm in bag.
    {
        const net::Item* cur_charm = inv.at(net::ItemSlot::possessions(net::kSlotCharm));
        const bool already_v2 = cur_charm && iequals(cur_charm->name, "Noobie Item v2");
        if (!already_v2) {
            bool started = false;
            for_each_general_item([&](const net::ItemSlot& src_slot, const net::Item& item) -> bool {
                if (!iequals(item.name, "Noobie Item v2")) return false;
                auto_equip_ = {};
                auto_equip_.phase = AutoEquipState::Phase::WaitingPickup;
                auto_equip_.source_slot = src_slot;
                auto_equip_.target_worn_slot = net::kSlotCharm;
                auto_equip_.new_item_id = item.id;
                auto_equip_.new_item_name = item.name;
                if (cur_charm) {
                    auto_equip_.old_item_id = cur_charm->id;
                    auto_equip_.old_item_name = cur_charm->name;
                    auto_equip_.old_keep_in_bag = true; // never destroy old Noobie Item v1 / charm
                }
                auto_equip_.step_ms = now_ms;
                conn_->click_slot(src_slot);
                started = true;
                return true;
            });
            if (started) return;
        }
    }

    // Priority 2: Armor upgrades (equip & destroy lesser armor) and Weapon upgrades (equip & keep old weapon in bag).
    for_each_general_item([&](const net::ItemSlot& src_slot, const net::Item& item) -> bool {
        if (item.equip_slots == 0 || item.is_bag() || item.no_rent == 0) return false;

        auto cmp = game::compare_item(*me_char, item, cmp_opts, cmp_scratch);
        if (!cmp || !cmp->usable || cmp->slots.empty()) return false;

        for (const auto& sc : cmp->slots) {
            const bool armor_slot = epic::is_auto_equip_armor_slot(sc.slot);
            const bool weapon_slot = is_weapon_or_hand_slot(sc.slot);
            if (!armor_slot && !weapon_slot) continue;
            if (sc.verdict != game::Verdict::Upgrade &&
                !(sc.verdict == game::Verdict::Mixed && sc.score > 0.0)) {
                continue;
            }
            if (!game::can_go_in_equip_slot(item, static_cast<std::int16_t>(sc.slot),
                                            primary, secondary, cmp_opts.dual_wield,
                                            (cmp_opts.slots_available & (1u << sc.slot)) != 0)) {
                continue;
            }
            const net::Item* old_item = inv.at(net::ItemSlot::possessions(static_cast<std::int16_t>(sc.slot)));
            if (old_item && old_item->id == item.id) continue;

            auto_equip_ = {};
            auto_equip_.phase = AutoEquipState::Phase::WaitingPickup;
            auto_equip_.source_slot = src_slot;
            auto_equip_.target_worn_slot = static_cast<std::int16_t>(sc.slot);
            auto_equip_.new_item_id = item.id;
            auto_equip_.new_item_name = item.name;
            if (old_item) {
                auto_equip_.old_item_id = old_item->id;
                auto_equip_.old_item_name = old_item->name;
                // Weapons are ALWAYS kept in a bag; lesser armor is destroyed unless augmented/quest/no_destroy.
                auto_equip_.old_keep_in_bag = weapon_slot || (old_item->damage > 0) ||
                    (old_item->quest_item != 0) || !old_item->contents.empty() || old_item->no_destroy();
            }
            auto_equip_.step_ms = now_ms;
            conn_->click_slot(src_slot);
            return true;
        }
        return false;
    });
}

void ClientApp::tick_arrange_epic_book(std::uint64_t now_ms) {
    if (!conn_ || !player_ready_ || screen_ != Screen::InGame) return;
    if (auto_equip_.phase != AutoEquipState::Phase::Idle) return;

    const auto& inv = conn_->inventory();
    const bool has_cursor_coins = std::any_of(
        conn_->cursor_coins().begin(), conn_->cursor_coins().end(), [](std::uint32_t c) { return c != 0; });

    // Advance an in-flight epic book page move.
    if (book_arrange_.phase != BookArrangeState::Phase::Idle) {
        if (book_arrange_.phase == BookArrangeState::Phase::WaitingPickup) {
            if (const auto* cur = inv.cursor(); cur && cur->id == book_arrange_.page_item_id) {
                if ((now_ms - book_arrange_.step_ms) >= 300) {
                    book_arrange_.phase = BookArrangeState::Phase::WaitingDrop;
                    book_arrange_.step_ms = now_ms;
                    conn_->click_slot(book_arrange_.target_slot);
                }
                return;
            }
            if ((now_ms - book_arrange_.step_ms) >= 3000) {
                if (inv.cursor()) conn_->auto_inventory();
                book_arrange_ = {};
                last_book_arrange_scan_ms_ = now_ms;
            }
            return;
        }
        if (book_arrange_.phase == BookArrangeState::Phase::WaitingDrop) {
            if ((now_ms - book_arrange_.step_ms) < 350) return;
            const auto* cur = inv.cursor();
            if (!cur) {
                log::info("[epic_book] char={} placed \"{}\" into book slot {}",
                          conn_->character_name(), book_arrange_.page_item_name,
                          book_arrange_.target_slot.sub + 1);
                book_arrange_ = {};
                last_book_arrange_scan_ms_ = now_ms;
                return;
            }
            if (cur->id != book_arrange_.page_item_id) {
                // Another item was occupying the target page slot and swapped onto cursor — stow it safely.
                conn_->auto_inventory();
                book_arrange_.phase = BookArrangeState::Phase::WaitingStow;
                book_arrange_.step_ms = now_ms;
                return;
            }
            if ((now_ms - book_arrange_.step_ms) >= 3000) {
                conn_->auto_inventory();
                book_arrange_ = {};
                last_book_arrange_scan_ms_ = now_ms;
            }
            return;
        }
        if (book_arrange_.phase == BookArrangeState::Phase::WaitingStow) {
            if (!inv.cursor() || (now_ms - book_arrange_.step_ms) >= 1500) {
                if (inv.cursor()) conn_->auto_inventory();
                book_arrange_ = {};
                last_book_arrange_scan_ms_ = now_ms;
            }
            return;
        }
        return;
    }

    // Idle: only scan periodically and when safe (out of combat, no open windows, empty cursor).
    if ((now_ms - last_book_arrange_scan_ms_) < 1200) return;
    if (conn_->in_combat() || !last_combat_snapshot_.xtarget_haters.empty()) return;
    if (conn_->loot_session() || conn_->trade() || conn_->bank() || conn_->merchant()) return;
    if (inv.cursor() || has_cursor_coins || conn_->confirmation()) return;
    last_book_arrange_scan_ms_ = now_ms;

    // 1. Find Incomplete Weapon Book 1.5 (item_id 99700, 10-slot combine container) in general slots 23..32.
    std::int16_t book_slot = -1;
    const net::Item* book_item = nullptr;
    std::int16_t empty_general_slot = -1;
    for (std::int16_t gs = net::kSlotGeneral1; gs <= net::kSlotGeneral10; ++gs) {
        const net::Item* it = inv.at(net::ItemSlot::possessions(gs));
        if (!it) {
            if (empty_general_slot < 0) empty_general_slot = gs;
            continue;
        }
        if (it->id == 99700 || iequals(it->name, "Incomplete Weapon Book 1.5")) {
            book_slot = gs;
            book_item = it;
            break;
        }
    }
    // If the book was looted inside another bag, pull it out to an empty top-level general slot first.
    if (book_slot < 0 && empty_general_slot >= 0) {
        for (const auto& [key, item] : inv.items()) {
            if (key.first != net::kInvPossessions) continue;
            if (key.second < net::kSlotGeneral1 || key.second > net::kSlotGeneral10) continue;
            for (const auto& b : item.contents) {
                if (b.item.id == 99700 || iequals(b.item.name, "Incomplete Weapon Book 1.5")) {
                    const auto src = net::ItemSlot::possessions(key.second, static_cast<std::int16_t>(b.index));
                    book_arrange_ = {};
                    book_arrange_.phase = BookArrangeState::Phase::WaitingPickup;
                    book_arrange_.source_slot = src;
                    book_arrange_.target_slot = net::ItemSlot::possessions(empty_general_slot);
                    book_arrange_.page_item_id = b.item.id;
                    book_arrange_.page_item_name = b.item.name;
                    book_arrange_.step_ms = now_ms;
                    conn_->click_slot(src);
                    return;
                }
            }
        }
    }
    if (book_slot < 0 || !book_item || book_item->bag_slots < 10) return;

    // Helper: check what item ID is currently at book slot index 0..9.
    auto book_id_at = [&](std::int16_t idx) -> std::uint32_t {
        for (const auto& b : book_item->contents) {
            if (static_cast<std::int16_t>(b.index) == idx) return b.item.id;
        }
        return 0;
    };

    // 2. Find the first Epic 1.5 page (99701..99710) that is not sitting in its matching book slot (page - 1).
    auto try_move_page = [&](const net::ItemSlot& src, const net::Item& it) -> bool {
        if (it.id < 99701 || it.id > 99710) return false;
        const auto target_idx = static_cast<std::int16_t>(it.id - 99701); // Page 1 -> 0 .. Page 10 -> 9
        if (src.slot == book_slot && src.sub == target_idx) return false;
        if (book_id_at(target_idx) == it.id) return false; // duplicate page already placed in that slot

        book_arrange_ = {};
        book_arrange_.phase = BookArrangeState::Phase::WaitingPickup;
        book_arrange_.source_slot = src;
        book_arrange_.target_slot = net::ItemSlot::possessions(book_slot, target_idx);
        book_arrange_.page_item_id = it.id;
        book_arrange_.page_item_name = it.name;
        book_arrange_.step_ms = now_ms;
        conn_->click_slot(src);
        return true;
    };

    // Check pages already inside the book (wrong slot) first, then loose/bagged pages in general inventory.
    for (const auto& b : book_item->contents) {
        if (try_move_page(net::ItemSlot::possessions(book_slot, static_cast<std::int16_t>(b.index)), b.item)) {
            return;
        }
    }
    for (const auto& [key, item] : inv.items()) {
        if (key.first != net::kInvPossessions) continue;
        if (key.second < net::kSlotGeneral1 || key.second > net::kSlotGeneral10) continue;
        if (key.second == book_slot) continue;
        if (try_move_page(net::ItemSlot::possessions(key.second), item)) return;
        for (const auto& b : item.contents) {
            if (try_move_page(net::ItemSlot::possessions(key.second, static_cast<std::int16_t>(b.index)), b.item)) {
                return;
            }
        }
    }
}

void ClientApp::start_pocket_porter(std::string dest_zone, std::string move_target, bool stop_at_entrance) {
    if (!conn_ || dest_zone.empty()) return;
    const std::uint64_t now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());

    // Freeze movement, follow, nav, and auto-loot cleanly before summoning Pocket Porter.
    conn_->stop_follow(false);
    if (nav_) nav_->stop("");
    epic_walking_corpse_id_ = 0;
    pending_loot_retry_corpse_id_ = 0;
    if (conn_->sitting()) conn_->set_sitting(false);
    if (combat_engine_ && combat_engine_->profile().movement_mode == combat::MovementMode::Follow) {
        combat_engine_->set_movement_mode(combat::MovementMode::None);
    }

    pocket_porter_ = {};
    pocket_porter_.phase = PocketPorterState::Phase::StopSettle;
    pocket_porter_.dest_zone = std::move(dest_zone);
    pocket_porter_.start_zone = conn_->world().zone_short_name;
    pocket_porter_.post_zone_move_target = std::move(move_target);
    pocket_porter_.stop_at_entrance = stop_at_entrance;
    pocket_porter_.phase_ms = now_ms;
    pocket_porter_.started_ms = now_ms;
    for (const auto& [sid, sp] : conn_->world().spawns) {
        if (sp.is_npc && !sp.is_corpse) pocket_porter_.pre_existing_spawns.insert(sid);
    }
    log::info("[porter] char={} starting pocket porter -> {} (from {}, stop_at_entrance={}, move_target={})",
              conn_->character_name(), pocket_porter_.dest_zone, pocket_porter_.start_zone,
              stop_at_entrance ? "true" : "false",
              pocket_porter_.post_zone_move_target.empty() ? "<none>" : pocket_porter_.post_zone_move_target);
    conn_->show_chat(std::format("Pocket Porter: stopping & summoning porter for {}...", pocket_porter_.dest_zone), 15);
}

void ClientApp::tick_pocket_porter(std::uint64_t now_ms) {
    if (pocket_porter_.phase == PocketPorterState::Phase::Idle || !conn_) return;

    auto lower_s = [](std::string_view sv) {
        std::string out(sv);
        for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return out;
    };

    // Detect zone change!
    if (pocket_porter_.phase != PocketPorterState::Phase::PostZoneMove) {
        const std::string cur_zone = conn_->world().zone_short_name;
        if (screen_ == Screen::InGame && !cur_zone.empty() && !iequals(cur_zone, pocket_porter_.start_zone)) {
            log::info("[porter] char={} zoned {} -> {}", conn_->character_name(), pocket_porter_.start_zone, cur_zone);
            if (!pocket_porter_.stop_at_entrance && !pocket_porter_.post_zone_move_target.empty()) {
                pocket_porter_.phase = PocketPorterState::Phase::PostZoneMove;
                pocket_porter_.phase_ms = now_ms;
            } else {
                conn_->stop_follow(false);
                if (nav_) nav_->stop("");
                conn_->show_chat(std::format("Pocket Porter: arrived in {} (stopped at zone entrance).", cur_zone), 15);
                pocket_porter_ = {};
            }
            return;
        }
        // Overall safety timeout (25s)
        if ((now_ms - pocket_porter_.started_ms) >= 25000) {
            log::warn("[porter] char={} timed out porting to {}", conn_->character_name(), pocket_porter_.dest_zone);
            conn_->show_chat(std::format("Pocket Porter: timed out porting to {}.", pocket_porter_.dest_zone), 0xd);
            pocket_porter_ = {};
            return;
        }
    }

    if (screen_ != Screen::InGame || !player_ready_) return;

    if (pocket_porter_.phase == PocketPorterState::Phase::PostZoneMove) {
        if ((now_ms - pocket_porter_.phase_ms) < 1200) return; // let spawns settle after zone-in
        std::uint32_t target_sid = 0;
        for (const auto& [sid, sp] : conn_->world().spawns) {
            if (!sp.is_npc && !sp.is_corpse && iequals(sp.name, pocket_porter_.post_zone_move_target)) {
                target_sid = sid;
                break;
            }
        }
        if (target_sid != 0) {
            to_me_move_target_ = pocket_porter_.post_zone_move_target;
            to_me_move_until_ms_ = now_ms + 30000;
            last_to_me_nav_ms_ = now_ms;
            if (combat_engine_) {
                combat_engine_->set_follow_target(pocket_porter_.post_zone_move_target);
                combat_engine_->set_movement_mode(combat::MovementMode::Follow);
            }
            if (nav_) nav_->go_to_spawn(target_sid, 8.0f);
            else {
                conn_->set_target(target_sid);
                conn_->send_command("/follow");
            }
            conn_->show_chat(std::format("To Me: moving to {}.", pocket_porter_.post_zone_move_target), 15);
            pocket_porter_ = {};
            return;
        }
        if ((now_ms - pocket_porter_.phase_ms) >= 12000) {
            conn_->show_chat(std::format("To Me: '{}' not found after zoning.", pocket_porter_.post_zone_move_target), 0xd);
            pocket_porter_ = {};
        }
        return;
    }

    if (pocket_porter_.phase == PocketPorterState::Phase::StopSettle) {
        if ((now_ms - pocket_porter_.phase_ms) < 350) return;
        // Find personal "Summon Teleporter" (item ID 119999) or any "pocket porter" / "summon teleporter" clicky
        // across both top-level possessions slots AND inside bags (item.contents).
        auto is_summon_porter_item = [&](const net::Item& it) -> bool {
            const std::string low = lower_s(it.name);
            return it.id == 119999 ||
                   low.find("summon teleporter") != std::string::npos ||
                   low.find("pocket porter") != std::string::npos;
        };
        std::optional<net::ItemSlot> summon_slot;
        std::string summon_name;
        for (const auto& [key, item] : conn_->inventory().items()) {
            if (key.first != net::kInvPossessions) continue;
            if (is_summon_porter_item(item)) {
                summon_slot = net::ItemSlot::possessions(key.second);
                summon_name = item.name;
                break;
            }
            for (const auto& b : item.contents) {
                if (is_summon_porter_item(b.item)) {
                    summon_slot = net::ItemSlot::possessions(key.second, static_cast<std::int16_t>(b.index));
                    summon_name = b.item.name;
                    break;
                }
            }
            if (summon_slot) break;
        }
        pocket_porter_.had_summon_item = summon_slot.has_value();
        if (summon_slot) {
            log::info("[porter] char={} clicking \"{}\" (slot {}/{})",
                      conn_->character_name(), summon_name, summon_slot->slot, summon_slot->sub);
            conn_->use_item(*summon_slot);
        } else {
            log::info("[porter] char={} no Summon Teleporter item in inventory; looking for nearby porter",
                      conn_->character_name());
        }
        pocket_porter_.phase = PocketPorterState::Phase::WaitSpawn;
        pocket_porter_.phase_ms = now_ms;
        return;
    }

    auto find_personal_porter = [&](bool newly_spawned_only) -> std::uint32_t {
        const game::Spawn* me = conn_->world().player();
        if (!me) return 0;
        std::uint32_t best_id = 0;
        float best_dist = newly_spawned_only ? 20.0f : 18.0f;
        for (const auto& [sid, sp] : conn_->world().spawns) {
            if (!sp.is_npc || sp.is_corpse) continue;
            if (newly_spawned_only && pocket_porter_.pre_existing_spawns.contains(sid)) continue;
            const std::string low = lower_s(game::display_name(sp.name));
            if (low.find("porter") == std::string::npos && low.find("teleport") == std::string::npos) continue;
            const float dist = game::player_distance(&sp.position, &me->position, 1.0f);
            if (dist < best_dist) {
                best_dist = dist;
                best_id = sid;
            }
        }
        return best_id;
    };

    if (pocket_porter_.phase == PocketPorterState::Phase::WaitSpawn) {
        const std::uint64_t elapsed = now_ms - pocket_porter_.phase_ms;
        // Prefer a newly spawned personal porter within 20u; after 4.5s (or if no summon item) allow any porter within 18u.
        std::uint32_t pid = find_personal_porter(true);
        if (pid == 0 && (!pocket_porter_.had_summon_item || elapsed >= 4500)) {
            pid = find_personal_porter(false);
        }
        if (pid != 0) {
            pocket_porter_.porter_spawn_id = pid;
            pocket_porter_.phase = PocketPorterState::Phase::WaitTargetSay;
            pocket_porter_.phase_ms = now_ms;
            conn_->set_target(pid);
            return;
        }
        if (elapsed >= 9000) {
            log::warn("[porter] char={} no personal porter spawned within 9s", conn_->character_name());
            conn_->show_chat("Pocket Porter: failed (no porter spawned nearby).", 0xd);
            pocket_porter_ = {};
        }
        return;
    }

    if (pocket_porter_.phase == PocketPorterState::Phase::WaitTargetSay) {
        if ((now_ms - pocket_porter_.phase_ms) < 250) return;
        if (conn_->world().target_id != pocket_porter_.porter_spawn_id) {
            conn_->set_target(pocket_porter_.porter_spawn_id);
            pocket_porter_.phase_ms = now_ms;
            return;
        }
        ++pocket_porter_.say_attempts;
        log::info("[porter] char={} targeted porter {} -> /say {} (attempt {})",
                  conn_->character_name(), pocket_porter_.porter_spawn_id,
                  pocket_porter_.dest_zone, pocket_porter_.say_attempts);
        conn_->send_command("/say " + pocket_porter_.dest_zone);
        pocket_porter_.phase = PocketPorterState::Phase::WaitZoneChange;
        pocket_porter_.phase_ms = now_ms;
        return;
    }

    if (pocket_porter_.phase == PocketPorterState::Phase::WaitZoneChange) {
        if ((now_ms - pocket_porter_.phase_ms) >= 3500) {
            if (pocket_porter_.say_attempts < 3) {
                conn_->set_target(pocket_porter_.porter_spawn_id);
                pocket_porter_.phase = PocketPorterState::Phase::WaitTargetSay;
                pocket_porter_.phase_ms = now_ms;
            } else {
                log::warn("[porter] char={} did not zone to {} after 3 attempts",
                          conn_->character_name(), pocket_porter_.dest_zone);
                conn_->show_chat(std::format("Pocket Porter: did not zone to {} after 3 attempts.",
                                             pocket_porter_.dest_zone), 0xd);
                pocket_porter_ = {};
            }
        }
    }
}

void ClientApp::tick_auto_group_reform(std::uint64_t now_ms) {
    if (!conn_ || conn_->state() != net::ConnectionState::InZone) return;
    const std::string my_name = conn_->character_name();
    if (my_name.empty()) return;

    auto lower_str = [](std::string_view sv) {
        std::string out(sv);
        for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };

    // Build set of online box peers from the session bus.
    std::unordered_set<std::string> online_peers;
    std::unordered_set<std::string> all_peers;
    if (bus_.connected()) {
        for (const auto& p : bus_.cached_roster()) {
            if (p.character_name.empty()) continue;
            const std::string low = lower_str(p.character_name);
            all_peers.insert(low);
            if (p.online && p.connection_state == "in_game") {
                online_peers.insert(low);
            }
        }
    }

    // Resolve this character's configured GroupProfile (preferring active_group_profile_, else loaded_group_profiles_).
    const core::GroupProfile* my_profile = nullptr;
    auto profile_has_me = [&](const core::GroupProfile& gp) -> bool {
        for (const auto& s : gp.slots) {
            if (s.enabled && !s.character.empty() && iequals(s.character, my_name)) return true;
        }
        return false;
    };
    if (active_group_profile_ && profile_has_me(*active_group_profile_)) {
        my_profile = &*active_group_profile_;
    } else {
        for (const auto& gp : loaded_group_profiles_) {
            if (!profile_has_me(gp)) continue;
            if (!my_profile || lower_str(gp.id).starts_with("mq_group")) {
                my_profile = &gp;
            }
        }
    }

    std::string designated_leader;
    std::vector<std::string> expected_members;
    if (my_profile) {
        for (const auto& s : my_profile->slots) {
            if (!s.enabled || s.character.empty()) continue;
            expected_members.push_back(s.character);
            if (iequals(s.character, my_name) && !s.group_leader.empty()) {
                designated_leader = s.group_leader;
            }
        }
        if (designated_leader.empty() && !expected_members.empty()) {
            designated_leader = expected_members.front();
        }
    }

    auto is_trusted_box_peer = [&](const std::string& who) -> bool {
        if (who.empty()) return false;
        if (!designated_leader.empty() && iequals(who, designated_leader)) return true;
        const std::string low = lower_str(who);
        if (all_peers.contains(low)) return true;
        for (const auto& m : expected_members) {
            if (iequals(m, who)) return true;
        }
        return false;
    };

    // 1. Auto-accept pending group invite from our box team / group leader (500ms settle).
    if (!conn_->group().inviter.empty()) {
        if (is_trusted_box_peer(conn_->group().inviter)) {
            if (group_invite_seen_ms_ == 0) {
                group_invite_seen_ms_ = now_ms;
            } else if ((now_ms - group_invite_seen_ms_) >= 500) {
                log::info("[autogroup] char={} auto-accepting group invite from {}", my_name, conn_->group().inviter);
                conn_->accept_group_invite();
                group_invite_seen_ms_ = 0;
            }
        }
    } else {
        group_invite_seen_ms_ = 0;
    }

    // 2. Auto-accept pending raid invite from our box team (500ms settle).
    if (!conn_->raid().inviter.empty()) {
        if (is_trusted_box_peer(conn_->raid().inviter)) {
            if (raid_invite_seen_ms_ == 0) {
                raid_invite_seen_ms_ = now_ms;
            } else if ((now_ms - raid_invite_seen_ms_) >= 500) {
                log::info("[autogroup] char={} auto-accepting raid invite from {}", my_name, conn_->raid().inviter);
                conn_->answer_raid_invite(true);
                raid_invite_seen_ms_ = 0;
            }
        }
    } else {
        raid_invite_seen_ms_ = 0;
    }

    // 3. Periodic check (every 3s) to invite missing online group members (and missing raid members if Raid Leader).
    if ((now_ms - last_group_reform_ms_) < 3000) return;
    last_group_reform_ms_ = now_ms;
    if ((now_ms - last_group_invite_sent_ms_) < 1500) return;

    const auto& raid = conn_->raid();

    // 3a. Standalone Group reform (only when NOT in a raid — inside a raid, EQ forbids /invite between
    //     raid members and requires the Raid Leader to move members via raid_move_group instead).
    if (!raid.active && my_profile && expected_members.size() > 1) {
        const auto& grp = conn_->group();
        if (grp.active && !designated_leader.empty() && !iequals(designated_leader, my_name) &&
            online_peers.contains(lower_str(designated_leader))) {
            const bool leader_in_my_profile = std::any_of(
                expected_members.begin(), expected_members.end(),
                [&](const std::string& m) { return iequals(m, grp.leader); });
            if (!leader_in_my_profile) {
                const auto it = group_invite_cooldowns_.find("__self_disband__");
                if (it == group_invite_cooldowns_.end() || (now_ms - it->second) >= 30000) {
                    group_invite_cooldowns_["__self_disband__"] = now_ms;
                    last_group_invite_sent_ms_ = now_ms;
                    log::info("[autogroup] char={} in wrong group (leader={}) — disbanding to rejoin {} ({})",
                              my_name, grp.leader, designated_leader, my_profile->id);
                    conn_->send_command("/disband");
                    return;
                }
            }
        }
        const bool can_invite_group = grp.active
            ? iequals(grp.leader, my_name)
            : (!designated_leader.empty() && iequals(designated_leader, my_name));
        if (can_invite_group && grp.count() < game::kGroupSlots) {
            for (const auto& member : expected_members) {
                if (iequals(member, my_name)) continue;
                const std::string mlow = lower_str(member);
                if (!online_peers.contains(mlow)) continue;
                if (grp.has_member(member)) continue;
                const auto it = group_invite_cooldowns_.find(mlow);
                if (it != group_invite_cooldowns_.end() && (now_ms - it->second) < 12000) continue;
                group_invite_cooldowns_[mlow] = now_ms;
                last_group_invite_sent_ms_ = now_ms;
                log::info("[autogroup] char={} inviting missing member {} (profile={})",
                          my_name, member, my_profile->id);
                conn_->group_invite(member);
                return;
            }
        }
    }

    // 3b. Raid reform (Raid Leader only):
    //     - Invite any online box peer not currently in the raid.
    //     - Move any raid member who is ungrouped or in the wrong raid group into their configured
    //       group's raid group (matching their mq_group1..4 profile leader's group).
    if (raid.active && iequals(raid.leader, my_name)) {
        // First: invite missing online peers into the raid.
        if (bus_.connected()) {
            for (const auto& p : bus_.cached_roster()) {
                if (!p.online || p.connection_state != "in_game" || p.character_name.empty()) continue;
                if (iequals(p.character_name, my_name)) continue;
                if (raid.is_member(p.character_name)) continue;
                const std::string plow = lower_str(p.character_name);
                const auto it = raid_invite_cooldowns_.find(plow);
                if (it != raid_invite_cooldowns_.end() && (now_ms - it->second) < 15000) continue;
                raid_invite_cooldowns_[plow] = now_ms;
                last_group_invite_sent_ms_ = now_ms;
                log::info("[autogroup] char={} (Raid Leader) inviting missing raid member {}",
                          my_name, p.character_name);
                conn_->raid_invite(p.character_name);
                return;
            }
        }

        // Second: move any ungrouped or misplaced raid member into their configured mq_group1..4 group.
        auto find_raid_member = [&](const std::string& who) -> const game::RaidMember* {
            for (const auto& m : raid.members) {
                if (iequals(m.name, who)) return &m;
            }
            return nullptr;
        };
        auto group_count_in_raid = [&](std::uint32_t g) -> int {
            int n = 0;
            for (const auto& m : raid.members) {
                if (m.group == g) ++n;
            }
            return n;
        };
        for (const auto& gp : loaded_group_profiles_) {
            const std::string id_low = lower_str(gp.id);
            if (!id_low.starts_with("mq_group")) continue;
            std::string gp_leader;
            std::vector<std::string> gp_members;
            for (const auto& s : gp.slots) {
                if (!s.enabled || s.character.empty()) continue;
                gp_members.push_back(s.character);
                if (gp_leader.empty() && !s.group_leader.empty()) gp_leader = s.group_leader;
            }
            if (gp_leader.empty() && !gp_members.empty()) gp_leader = gp_members.front();
            if (gp_members.empty()) continue;

            // Default 0-based raid group from profile name (mq_group1 -> 0, mq_group2 -> 1, ...).
            std::uint32_t target_group = 0xffffffff;
            if (const auto* lm = find_raid_member(gp_leader); lm && lm->group < 12) {
                target_group = lm->group;
            } else {
                // Fall back to any member of this profile already in a valid raid group, else profile index.
                for (const auto& mem : gp_members) {
                    if (const auto* rm = find_raid_member(mem); rm && rm->group < 12) {
                        target_group = rm->group;
                        break;
                    }
                }
                if (target_group >= 12 && id_low.size() > 8 && std::isdigit(static_cast<unsigned char>(id_low[8]))) {
                    const int idx = (id_low[8] - '1');
                    if (idx >= 0 && idx < 12) target_group = static_cast<std::uint32_t>(idx);
                }
            }
            if (target_group >= 12) continue;
            if (group_count_in_raid(target_group) >= game::kGroupSlots) continue;

            for (const auto& mem : gp_members) {
                const auto* rm = find_raid_member(mem);
                if (!rm) continue;
                if (rm->group == target_group) continue;
                const std::string mkey = "move:" + lower_str(mem);
                const auto it = raid_invite_cooldowns_.find(mkey);
                if (it != raid_invite_cooldowns_.end() && (now_ms - it->second) < 10000) continue;
                raid_invite_cooldowns_[mkey] = now_ms;
                last_group_invite_sent_ms_ = now_ms;
                log::info("[autogroup] char={} (Raid Leader) moving {} into raid group {} (profile={}, leader={})",
                          my_name, rm->name, target_group + 1, gp.id, gp_leader);
                conn_->raid_move_group(rm->name, static_cast<std::int32_t>(target_group));
                return;
            }
        }
    }
}

void ClientApp::start_shop_routine() {
    if (!conn_) return;
    const std::uint64_t now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());
    conn_->stop_follow(false);
    if (nav_) nav_->stop("");
    epic_walking_corpse_id_ = 0;
    if (conn_->sitting()) conn_->set_sitting(false);

    shop_ = {};
    shop_.step_ms = now_ms;
    shop_.started_ms = now_ms;
    if (!iequals(conn_->world().zone_short_name, "nexus")) {
        shop_.phase = ShopRoutineState::Phase::WaitZoneQrg;
        start_pocket_porter("nexus", {}, true);
        conn_->show_chat("Sell Gems & Shop: porting to The Nexus (nexus)...", 15);
    } else {
        shop_.phase = ShopRoutineState::Phase::WalkToVendor;
        conn_->show_chat("Sell Gems & Shop: heading to merchant in The Nexus...", 15);
    }
}

void ClientApp::tick_shop_routine(std::uint64_t now_ms) {
    if (shop_.phase == ShopRoutineState::Phase::Idle || !conn_) return;

    // Overall safety timeout (2 minutes)
    if ((now_ms - shop_.started_ms) >= 120000) {
        if (conn_->merchant()) conn_->close_merchant();
        if (nav_) nav_->stop("");
        conn_->show_chat("Sell Gems & Shop: timed out.", 0xd);
        shop_ = {};
        return;
    }

    if (shop_.phase == ShopRoutineState::Phase::WaitZoneQrg) {
        if (screen_ == Screen::InGame && player_ready_ && iequals(conn_->world().zone_short_name, "nexus") &&
            pocket_porter_.phase == PocketPorterState::Phase::Idle) {
            shop_.phase = ShopRoutineState::Phase::WalkToVendor;
            shop_.step_ms = now_ms;
        }
        return;
    }

    if (screen_ != Screen::InGame || !player_ready_) return;

    auto lower_s = [](std::string_view sv) {
        std::string out(sv);
        for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return out;
    };
    const auto& world = conn_->world();
    const game::Spawn* me = world.player();
    if (!me || me->is_corpse) {
        shop_ = {};
        return;
    }

    auto has_item_named_ci = [&](std::string_view exact_name) -> bool {
        for (const auto& [key, it] : conn_->inventory().items()) {
            if (key.first != net::kInvPossessions) continue;
            if (iequals(it.name, exact_name)) return true;
            for (const auto& b : it.contents) {
                if (iequals(b.item.name, exact_name)) return true;
            }
        }
        return false;
    };
    auto has_bridle = [&]() -> bool {
        auto match = [&](const net::Item& it) {
            const std::string low = lower_s(it.name);
            return low.find("bridle") != std::string::npos || low.find("saddle") != std::string::npos;
        };
        for (const auto& [key, it] : conn_->inventory().items()) {
            if (key.first != net::kInvPossessions) continue;
            if (match(it)) return true;
            for (const auto& b : it.contents) {
                if (match(b.item)) return true;
            }
        }
        return false;
    };
    auto is_caster_class = [&]() -> bool {
        const std::string cls = std::string(game::class_short_name(me->class_id));
        return cls == "CLR" || cls == "DRU" || cls == "SHM" || cls == "NEC" ||
               cls == "WIZ" || cls == "MAG" || cls == "ENC";
    };
    auto total_copper = [&]() -> std::uint64_t {
        const auto& c = conn_->coins();
        return static_cast<std::uint64_t>(c.platinum) * 1000ULL +
               static_cast<std::uint64_t>(c.gold) * 100ULL +
               static_cast<std::uint64_t>(c.silver) * 10ULL +
               static_cast<std::uint64_t>(c.copper);
    };
    auto finish_shop = [&]() {
        if (conn_->merchant()) conn_->close_merchant();
        if (nav_) nav_->stop("");
        last_auto_equip_scan_ms_ = 0; // trigger immediate Gear Audit (equips Noobie Item v2 + upgrades)
        conn_->show_chat(std::format("Sell Gems & Shop done: sold {} gem stacks{}{}. Running gear audit...",
                                     shop_.gems_sold,
                                     shop_.bought_noobie_v2 ? ", bought Noobie Item v2" : "",
                                     shop_.bought_bridle ? ", bought Bridle" : ""), 15);
        log::info("[shop] char={} done: gems_sold={} noobie_v2={} bridle={} plat={}",
                  conn_->character_name(), shop_.gems_sold,
                  shop_.bought_noobie_v2 ? "true" : "false",
                  shop_.bought_bridle ? "true" : "false",
                  conn_->coins().platinum);
        shop_ = {};
    };

    if (shop_.phase == ShopRoutineState::Phase::WalkToVendor) {
        if (shop_.vendor_id == 0 || !world.spawns.contains(shop_.vendor_id)) {
            std::uint32_t noobie_id = 0, any_id = 0;
            float noobie_dist = 1e9f, any_dist = 1e9f;
            for (const auto& [sid, sp] : world.spawns) {
                if (!sp.is_npc || sp.is_corpse || sp.class_id != 41) continue;
                const float d = game::player_distance(&sp.position, &me->position, 1.0f);
                const std::string low = lower_s(game::display_name(sp.name));
                if (low.find("noobie") != std::string::npos || low.find("newbie") != std::string::npos) {
                    if (d < noobie_dist) { noobie_dist = d; noobie_id = sid; }
                }
                if (d < any_dist) { any_dist = d; any_id = sid; }
            }
            shop_.vendor_id = noobie_id != 0 ? noobie_id : any_id;
            if (shop_.vendor_id == 0) {
                conn_->show_chat("Sell Gems & Shop: no merchant found in zone.", 0xd);
                shop_ = {};
                return;
            }
            shop_.step_ms = now_ms;
            if (nav_) nav_->go_to_spawn(shop_.vendor_id, 10.0f);
        }
        const auto& vsp = world.spawns.at(shop_.vendor_id);
        const float dist = game::player_distance(&vsp.position, &me->position, 1.0f);
        if (dist <= 16.0f) {
            if (nav_ && nav_->has_goal()) nav_->stop("");
            conn_->set_target(shop_.vendor_id);
            conn_->open_merchant(shop_.vendor_id);
            shop_.phase = ShopRoutineState::Phase::OpenVendor;
            shop_.step_ms = now_ms;
        } else if (nav_ && !nav_->has_goal() && (now_ms - shop_.step_ms) >= 1500) {
            shop_.step_ms = now_ms;
            nav_->go_to_spawn(shop_.vendor_id, 10.0f);
        }
        return;
    }

    if (shop_.phase == ShopRoutineState::Phase::OpenVendor) {
        if (conn_->merchant() && conn_->merchant()->open && !conn_->merchant()->items.empty()) {
            shop_.phase = ShopRoutineState::Phase::SellGems;
            shop_.step_ms = now_ms;
            return;
        }
        if ((now_ms - shop_.step_ms) >= 5000) {
            conn_->open_merchant(shop_.vendor_id);
            shop_.step_ms = now_ms;
        }
        return;
    }

    if (shop_.phase == ShopRoutineState::Phase::SellGems) {
        const auto& m = conn_->merchant();
        if (!m || !m->open) {
            shop_.phase = ShopRoutineState::Phase::WalkToVendor;
            return;
        }
        if (m->pending != 0 || (now_ms - shop_.step_ms) < 250) return;

        auto is_sellable_gem_or_chest = [](const net::Item& it) -> bool {
            if (it.no_trade() || it.is_bag() || !it.contents.empty()) return false;
            return epic::is_gem_or_diamond(it) || epic::is_lootable_chest(it);
        };
        for (const auto& [key, item] : conn_->inventory().items()) {
            if (key.first != net::kInvPossessions) continue;
            if (key.second < net::kSlotGeneral1 || key.second > net::kSlotGeneral10) continue;
            if (is_sellable_gem_or_chest(item)) {
                const std::uint32_t qty = item.stackable() ? item.stack_count : 1;
                conn_->merchant_sell(net::ItemSlot::possessions(key.second), qty);
                ++shop_.gems_sold;
                shop_.step_ms = now_ms;
                return;
            }
            for (const auto& b : item.contents) {
                if (!is_sellable_gem_or_chest(b.item)) continue;
                const std::uint32_t qty = b.item.stackable() ? b.item.stack_count : 1;
                conn_->merchant_sell(net::ItemSlot::possessions(key.second, static_cast<std::int16_t>(b.index)), qty);
                ++shop_.gems_sold;
                shop_.step_ms = now_ms;
                return;
            }
        }
        // All gems sold -> check Noobie Item v2!
        shop_.phase = ShopRoutineState::Phase::BuyNoobieV2;
        shop_.step_ms = now_ms;
        return;
    }

    if (shop_.phase == ShopRoutineState::Phase::BuyNoobieV2) {
        const auto& m = conn_->merchant();
        if (!m || !m->open) {
            shop_.phase = ShopRoutineState::Phase::FindBridleVendor;
            return;
        }
        if (m->pending != 0 || (now_ms - shop_.step_ms) < 350) return;

        if (!shop_.bought_noobie_v2 && !has_item_named_ci("Noobie Item v2")) {
            for (const auto& [mslot, mitem] : m->items) {
                if (iequals(mitem.name, "Noobie Item v2")) {
                    const std::uint64_t price = mitem.price > 0 ? mitem.price : mitem.value;
                    if (total_copper() >= price) {
                        conn_->merchant_buy(mslot, 1);
                        shop_.bought_noobie_v2 = true;
                        shop_.step_ms = now_ms;
                        log::info("[shop] char={} buying Noobie Item v2 (slot={}, price={}c)",
                                  conn_->character_name(), mslot, price);
                        return;
                    }
                    break;
                }
            }
        }
        // Check if this same merchant already sells a Bridle (if caster needs one).
        if (is_caster_class() && !has_bridle()) {
            shop_.phase = ShopRoutineState::Phase::BuyBridle;
            shop_.tried_bridle_vendors.insert(shop_.vendor_id);
            shop_.step_ms = now_ms;
        } else {
            finish_shop();
        }
        return;
    }

    if (shop_.phase == ShopRoutineState::Phase::BuyBridle) {
        const auto& m = conn_->merchant();
        if (!m || !m->open) {
            shop_.phase = ShopRoutineState::Phase::FindBridleVendor;
            return;
        }
        if (m->pending != 0 || (now_ms - shop_.step_ms) < 350) return;

        if (has_bridle() || shop_.bought_bridle) {
            finish_shop();
            return;
        }
        // Find cheapest affordable Bridle on this merchant.
        std::uint32_t best_slot = 0;
        std::uint64_t best_price = std::numeric_limits<std::uint64_t>::max();
        std::string best_name;
        for (const auto& [mslot, mitem] : m->items) {
            const std::string low = lower_s(mitem.name);
            if (low.find("bridle") == std::string::npos) continue;
            const std::uint64_t price = mitem.price > 0 ? mitem.price : mitem.value;
            if (price <= total_copper() && price < best_price) {
                best_price = price;
                best_slot = mslot;
                best_name = mitem.name;
            }
        }
        if (best_slot != 0) {
            conn_->merchant_buy(best_slot, 1);
            shop_.bought_bridle = true;
            shop_.step_ms = now_ms;
            log::info("[shop] char={} buying bridle \"{}\" (slot={}, price={}c)",
                      conn_->character_name(), best_name, best_slot, best_price);
            return;
        }
        // Not sold by this merchant -> close and try another merchant in zone (horse/stable/bridle vendor).
        conn_->close_merchant();
        shop_.phase = ShopRoutineState::Phase::FindBridleVendor;
        shop_.step_ms = now_ms;
        return;
    }

    if (shop_.phase == ShopRoutineState::Phase::FindBridleVendor) {
        if (!is_caster_class() || has_bridle() || shop_.bought_bridle) {
            finish_shop();
            return;
        }
        std::uint32_t horse_id = 0, next_id = 0;
        float horse_dist = 1e9f, next_dist = 1e9f;
        for (const auto& [sid, sp] : world.spawns) {
            if (!sp.is_npc || sp.is_corpse || sp.class_id != 41) continue;
            if (shop_.tried_bridle_vendors.contains(sid)) continue;
            const float d = game::player_distance(&sp.position, &me->position, 1.0f);
            if (d > 400.0f) continue;
            const std::string low = lower_s(game::display_name(sp.name));
            if (low.find("horse") != std::string::npos || low.find("stable") != std::string::npos ||
                low.find("mount") != std::string::npos || low.find("bridle") != std::string::npos) {
                if (d < horse_dist) { horse_dist = d; horse_id = sid; }
            }
            if (d < next_dist) { next_dist = d; next_id = sid; }
        }
        const std::uint32_t pick = horse_id != 0 ? horse_id : next_id;
        if (pick == 0 || shop_.tried_bridle_vendors.size() >= 6) {
            finish_shop();
            return;
        }
        shop_.vendor_id = pick;
        shop_.tried_bridle_vendors.insert(pick);
        shop_.phase = ShopRoutineState::Phase::WalkToBridleVendor;
        shop_.step_ms = now_ms;
        if (nav_) nav_->go_to_spawn(pick, 10.0f);
        return;
    }

    if (shop_.phase == ShopRoutineState::Phase::WalkToBridleVendor) {
        if (!world.spawns.contains(shop_.vendor_id)) {
            shop_.phase = ShopRoutineState::Phase::FindBridleVendor;
            return;
        }
        const auto& vsp = world.spawns.at(shop_.vendor_id);
        const float dist = game::player_distance(&vsp.position, &me->position, 1.0f);
        if (dist <= 16.0f) {
            if (nav_ && nav_->has_goal()) nav_->stop("");
            conn_->set_target(shop_.vendor_id);
            conn_->open_merchant(shop_.vendor_id);
            shop_.phase = ShopRoutineState::Phase::OpenBridleVendor;
            shop_.step_ms = now_ms;
        } else if (nav_ && !nav_->has_goal() && (now_ms - shop_.step_ms) >= 1500) {
            shop_.step_ms = now_ms;
            nav_->go_to_spawn(shop_.vendor_id, 10.0f);
        }
        return;
    }

    if (shop_.phase == ShopRoutineState::Phase::OpenBridleVendor) {
        if (conn_->merchant() && conn_->merchant()->open && !conn_->merchant()->items.empty()) {
            shop_.phase = ShopRoutineState::Phase::BuyBridle;
            shop_.step_ms = now_ms;
            return;
        }
        if ((now_ms - shop_.step_ms) >= 5000) {
            shop_.phase = ShopRoutineState::Phase::FindBridleVendor;
            shop_.step_ms = now_ms;
        }
    }
}

void ClientApp::tick_auto_aa_spend(std::uint64_t now_ms) {
    if (!conn_ || !player_ready_ || screen_ != Screen::InGame) return;
    if (!auto_aa_initialized_) {
        auto_aa_initialized_ = true;
        auto_aa_enabled_ = config_.get_bool("login.auto_aa_spend", true);
    }
    if (!auto_aa_enabled_) return;

    const auto& aa = conn_->alt_adv();
    if (aa.points == 0 || aa.table.empty()) return;

    // Only spend AAs out of combat, while alive, and not mid-loot.
    if (conn_->in_combat() || !last_combat_snapshot_.xtarget_haters.empty()) return;
    if (conn_->loot_session()) return;
    if (const auto* me = conn_->world().player(); !me || me->is_corpse) return;

    const std::uint64_t interval_ms = auto_aa_stale_count_ >= 3 ? 15000ULL : 2000ULL;
    if (last_auto_aa_attempt_ms_ != 0 && (now_ms - last_auto_aa_attempt_ms_) < interval_ms) return;

    // Track whether the previous purchase succeeded so we back off if the server ignores a rank.
    if (last_auto_aa_rank_id_ != 0) {
        if (aa.points < last_auto_aa_points_before_ || aa.has(last_auto_aa_rank_id_)) {
            auto_aa_stale_count_ = 0;
        } else {
            if (auto_aa_stale_count_ < 10) ++auto_aa_stale_count_;
        }
        last_auto_aa_rank_id_ = 0;
    }

    auto tab_priority = [](std::int32_t type) -> int {
        switch (type) {
        case 2: return 0; // Archetype
        case 3: return 1; // Class
        case 1: return 2; // General
        case 4: return 3; // Special
        default: return 4;
        }
    };

    const game::AltAbility* best = nullptr;
    for (const auto& [rank_id, ab] : aa.table) {
        if (ab.cost <= 0 || static_cast<std::uint32_t>(ab.cost) > aa.points) continue;
        if (ab.monster_only() || ab.grant_only != 0) continue;
        if (!conn_->aa_can_train(rank_id)) continue;
        if (!best) {
            best = &ab;
            continue;
        }
        const auto key_of = [&](const game::AltAbility& x) {
            return std::tuple<int, int, std::int32_t, std::int32_t, std::uint32_t>(
                x.activated() ? 1 : 0, // Passives first
                tab_priority(x.type),
                x.cost,
                x.rank,
                x.id);
        };
        if (key_of(ab) < key_of(*best)) {
            best = &ab;
        }
    }
    if (!best) {
        last_auto_aa_attempt_ms_ = now_ms;
        if (auto_aa_stale_count_ < 3) auto_aa_stale_count_ = 3;
        return;
    }

    last_auto_aa_attempt_ms_ = now_ms;
    last_auto_aa_points_before_ = aa.points;
    last_auto_aa_rank_id_ = best->id;
    const std::string aa_name = conn_->aa_display_name(*best);
    if (conn_->aa_train(best->id, false)) {
        const std::uint32_t est_left = aa.points >= static_cast<std::uint32_t>(best->cost)
            ? (aa.points - static_cast<std::uint32_t>(best->cost)) : 0;
        log::info("[auto_aa] char={} trained \"{}\" (id={} rank={}/{} cost={} est_left={})",
                  conn_->character_name(), aa_name, best->id, best->rank, best->max_rank, best->cost, est_left);
        conn_->show_chat(std::format("Auto-AA: Trained {} (Rank {}/{}, cost {}, {} pts left)",
                                     aa_name, best->rank, best->max_rank, best->cost, est_left), 15);
    }
}

void ClientApp::run_slash_auto_aa(std::string_view args) {
    if (!conn_) return;
    if (!auto_aa_initialized_) {
        auto_aa_initialized_ = true;
        auto_aa_enabled_ = config_.get_bool("login.auto_aa_spend", true);
    }
    auto trim_sv = [](std::string_view sv) {
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
        return sv;
    };
    auto lower_s = [](std::string_view sv) {
        std::string out(sv);
        for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };

    std::string_view rest = trim_sv(args);
    const std::string sub = lower_s(game::next_cmd_arg(rest));
    rest = trim_sv(rest);

    if (sub == "all" && bus_.connected()) {
        const std::string sub2 = lower_s(rest);
        if (sub2 == "on" || sub2 == "off" || sub2 == "now") {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::AllExceptSelf;
            pkt.command = "/autoaa " + sub2;
            bus_.send_command(std::move(pkt));
            run_slash_auto_aa(sub2);
            return;
        }
    }
    if (sub == "on" || sub == "1" || sub == "true") {
        auto_aa_enabled_ = true;
        auto_aa_stale_count_ = 0;
        last_auto_aa_attempt_ms_ = 0;
        conn_->show_chat(std::format("Auto-AA: ENABLED ({} unspent AA pts)", conn_->alt_adv().points), 15);
    } else if (sub == "off" || sub == "0" || sub == "false") {
        auto_aa_enabled_ = false;
        conn_->show_chat("Auto-AA: DISABLED", 15);
    } else if (sub == "now") {
        auto_aa_enabled_ = true;
        auto_aa_stale_count_ = 0;
        last_auto_aa_attempt_ms_ = 0;
        tick_auto_aa_spend(static_cast<std::uint64_t>(net::GameConnection::now_ms()));
    } else {
        conn_->show_chat(std::format("Auto-AA: {} ({} unspent AA pts). Usage: /autoaa [on|off|now|all on|all off]",
                                     auto_aa_enabled_ ? "ON" : "OFF", conn_->alt_adv().points), 15);
    }
}

bool ClientApp::handle_epic_command(std::string_view action, std::string_view arg1, std::string_view arg2,
                                     std::string_view arg3, std::string& out_msg) {
    if (!epic_manager_) {
        out_msg = "Epic manager offline";
        return false;
    }
    const auto now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    auto trim_sv = [](std::string_view sv) -> std::string_view {
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
        return sv;
    };
    auto lower_sv = [](std::string_view sv) -> std::string {
        std::string out(sv);
        for (char& ch : out) ch = ascii_lower(ch);
        return out;
    };
    const std::string act = lower_sv(trim_sv(action));

    auto parse_key = [](std::string_view s) -> epic::CharacterEpicKey {
        // storage_key or "server|character|class|variant"
        epic::CharacterEpicKey k;
        std::vector<std::string> parts;
        std::size_t start = 0;
        while (start <= s.size()) {
            auto pos = s.find('|', start);
            if (pos == std::string_view::npos) {
                parts.emplace_back(s.substr(start));
                break;
            }
            parts.emplace_back(s.substr(start, pos - start));
            start = pos + 1;
        }
        if (parts.size() >= 4) {
            k.server = parts[0];
            k.character = parts[1];
            k.class_short = parts[2];
            k.epic_variant = parts[3];
        }
        return k;
    };

    if (act == "scan_self") {
        scan_epic_self();
        out_msg = "Scanned current character inventory for epic progress.";
        return true;
    }
    if (act == "scan_all") {
        scan_epic_self();
        if (bus_.connected()) {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::AllExceptSelf;
            pkt.command = "/epic scan";
            bus_.send_command(std::move(pkt));
        }
        out_msg = "Triggered epic inventory scan across connected sessions.";
        return true;
    }
    if (act == "check_corpses" || act == "check_corpses_all") {
        const auto game_now_ms = static_cast<std::uint64_t>(net::GameConnection::now_ms());
        recently_looted_corpses_.clear();
        corpse_busy_until_ms_.clear();
        peer_corpse_locked_until_ms_.clear();
        corpse_first_seen_ms_.clear();
        epic_locked_corpse_id_ = 0;
        epic_auto_loot_opened_corpse_id_ = 0;
        epic_walking_corpse_id_ = 0;
        last_epic_loot_attempt_ms_ = 0;
        loot_busy_pause_until_ms_ = 0;
        force_epic_corpse_check_until_ms_ = game_now_ms + 20000;
        if (act == "check_corpses_all" && bus_.connected()) {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::AllExceptSelf;
            pkt.command = "/epic check_corpses";
            bus_.send_command(std::move(pkt));
        }
        log::info("[epic_loot] char={} triggered {} (force window 20s)",
                  conn_ ? conn_->character_name() : "", act);
        out_msg = "All connected characters checking nearby corpses (moving to range & looting)...";
        return true;
    }
    if (act == "emergency_disable") {
        const bool on = (arg1 == "true" || arg1 == "1" || lower_sv(arg1) == "on");
        epic_manager_->set_emergency_disable(on);
        out_msg = on ? "Epic loot EMERGENCY DISABLED." : "Epic loot emergency disable cleared.";
        return true;
    }
    if (act == "dry_run") {
        const bool on = (arg1 == "true" || arg1 == "1" || lower_sv(arg1) == "on");
        epic_manager_->set_dry_run(on);
        out_msg = on ? "Epic loot dry-run enabled." : "Epic loot dry-run disabled.";
        return true;
    }
    if (act == "set_policy") {
        auto pol = epic_manager_->policy();
        const bool bval = (arg2 == "true" || arg2 == "1" || lower_sv(arg2) == "on");
        if (arg1 == "epic_loot_enabled") pol.epic_loot_enabled = bval;
        else if (arg1 == "loot_only_active_stage") pol.loot_only_active_stage = bval;
        else if (arg1 == "loot_future_stage_items") pol.loot_future_stage_items = bval;
        else if (arg1 == "loot_for_other_characters") pol.loot_for_other_characters = bval;
        else if (arg1 == "stop_after_completion") pol.stop_after_completion = bval;
        else if (arg1 == "allow_obsolete_items") pol.allow_obsolete_items = bval;
        else if (arg1 == "require_confirm_no_drop") pol.require_confirm_no_drop = bval;
        else if (arg1 == "allow_manual_conflict_approval") pol.allow_manual_conflict_approval = bval;
        else if (arg1 == "shared_raid_inventory_tracking") pol.shared_raid_inventory_tracking = bval;
        else if (arg1 == "conflict_rule") pol.conflict_rule = epic::parse_conflict_rule(arg2);
        else if (arg1 == "main_character") pol.main_character = std::string(arg2);
        else {
            out_msg = "Unknown policy key: " + std::string(arg1);
            return false;
        }
        epic_manager_->set_policy(std::move(pol));
        out_msg = std::format("Updated epic policy '{}'.", arg1);
        return true;
    }
    if (act == "set_char_priority") {
        int prio = 50;
        try { prio = std::stoi(std::string(arg2)); } catch (...) {}
        epic_manager_->set_character_priority(arg1, prio);
        out_msg = std::format("Set priority for {} to {}.", arg1, prio);
        return true;
    }
    if (act == "set_char_loot") {
        const auto k = parse_key(arg1);
        const bool on = (arg2 == "true" || arg2 == "1" || lower_sv(arg2) == "on");
        const bool ok = epic_manager_->set_character_loot_enabled(k, on);
        out_msg = ok ? std::format("{} auto-loot {}.", k.character, on ? "ENABLED" : "DISABLED")
                     : "Character profile not found.";
        return ok;
    }
    if (act == "reserve_item") {
        epic_manager_->set_reserved_item(arg1, arg2);
        out_msg = std::format("Reserved '{}' for {}.", arg1, arg2);
        return true;
    }
    if (act == "clear_reserve") {
        epic_manager_->clear_reserved_item(arg1);
        out_msg = std::format("Cleared reservation for '{}'.", arg1);
        return true;
    }
    if (act == "mark_stage") {
        const auto k = parse_key(arg1);
        const bool ok = epic_manager_->mark_stage_complete(k, arg2, now_ms, arg3.empty() ? "Marked complete via UI" : arg3);
        out_msg = ok ? std::format("Marked stage '{}' complete for {}.", arg2, k.character)
                     : "Character epic profile not found.";
        return ok;
    }
    if (act == "complete_epic") {
        const auto k = parse_key(arg1);
        const bool ok = epic_manager_->set_manual_state(
            k, epic::EpicProgressState::Completed, "completed", true, false, now_ms, "Confirmed Epic complete by user");
        out_msg = ok ? std::format("Confirmed {} epic complete.", k.character)
                     : "Character epic profile not found.";
        return ok;
    }
    if (act == "set_variant") {
        // arg1 = "server|char|class", arg2 = variant_name
        auto k = parse_key(std::string(arg1) + "|");
        const bool ok = epic_manager_->set_character_variant(k.server, k.character, k.class_short, arg2, now_ms);
        out_msg = ok ? std::format("Assigned epic variant '{}' to {}.", arg2, k.character)
                     : "Failed to assign epic variant.";
        return ok;
    }
    if (act == "rollback") {
        const auto k = parse_key(arg1);
        std::string reason;
        const bool ok = epic_manager_->rollback_manual_change(k, now_ms, &reason);
        out_msg = reason;
        return ok;
    }
    if (act == "clear_review") {
        const auto k = parse_key(arg1);
        const bool ok = epic_manager_->clear_review_flag(k, now_ms);
        out_msg = ok ? "Cleared manual review flag." : "Profile not found.";
        return ok;
    }
    if (act == "clear_diagnostics") {
        epic_manager_->clear_diagnostics();
        out_msg = "Cleared epic loot diagnostic log.";
        return true;
    }
    if (act == "backup") {
        const auto path = platform::data_dir() / "epic_progress.backup.json";
        std::string err;
        const bool ok = epic_manager_->backup_database(path, &err);
        out_msg = ok ? ("Backed up epic database to " + path.string()) : err;
        return ok;
    }
    if (act == "restore") {
        const auto path = platform::data_dir() / "epic_progress.backup.json";
        std::string err;
        const bool ok = epic_manager_->restore_database(path, &err);
        out_msg = ok ? ("Restored epic database from " + path.string()) : err;
        return ok;
    }
    if (act == "evaluate_loot") {
        evaluate_epic_loot_session();
        out_msg = "Evaluated current loot session.";
        return true;
    }

    out_msg = "Unknown epic command: " + act;
    return false;
}

void ClientApp::run_slash_epic(std::string_view args) {
    while (!args.empty() && std::isspace(static_cast<unsigned char>(args.front()))) args.remove_prefix(1);
    while (!args.empty() && std::isspace(static_cast<unsigned char>(args.back()))) args.remove_suffix(1);
    std::string_view rest = args;
    std::string sub(game::next_cmd_arg(rest));
    for (char& ch : sub) ch = ascii_lower(ch);
    while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front()))) rest.remove_prefix(1);
    if (sub.empty() || sub == "ui") {
        if (ui_api_) ui_api_->show("SpecialFunctionsWnd", true);
        return;
    }
    std::string msg;
    const std::string arg1 = std::string(game::next_cmd_arg(rest));
    while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front()))) rest.remove_prefix(1);
    const bool ok = handle_epic_command(sub == "scan" ? "scan_self" : sub, arg1, rest, "", msg);
    if (conn_ && !msg.empty()) {
        conn_->show_chat(msg, ok ? 15 : 0xd);
    }
}

void ClientApp::apply_local_lineup_scenario(combat::LineupScenario scenario) {
    if (!lineup_store_ || !combat_engine_ || !conn_) return;
    const auto& world = conn_->world();
    auto me_it = world.spawns.find(world.player_id);
    std::string cls = me_it != world.spawns.end() ? std::string(game::class_short_name(me_it->second.class_id)) : "";
    std::string srv = !server_profile_.name.empty() ? server_profile_.name : server_profile_.id;
    if (srv.empty()) srv = "default";
    std::string grp = !opts_.profile.empty() ? std::filesystem::path(opts_.profile).stem().string() : active_commander_profile_;
    if (iequals(grp, "mq_group1") || iequals(grp, "group1")) grp = "Group 1";
    else if (iequals(grp, "mq_group2") || iequals(grp, "group2")) grp = "Group 2";
    else if (iequals(grp, "mq_group3") || iequals(grp, "group3")) grp = "Group 3";
    else if (iequals(grp, "mq_group4") || iequals(grp, "group4")) grp = "Group 4";
    const auto now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    auto cfg = lineup_store_->ensure_character(srv, conn_->character_name(), cls, grp, now_ms);
    lineup_store_->set_active_scenario(conn_->character_name(), scenario, now_ms);
    combat::apply_lineup_to_profile(cfg, scenario, combat_engine_->mutable_profile());
    combat_engine_->request_rememorize();
}

bool ClientApp::handle_lineup_command(std::string_view action, std::string_view arg1, std::string_view arg2,
                                      std::string_view arg3, std::string& out_msg) {
    if (!lineup_store_) {
        out_msg = "Spell lineup store offline";
        return false;
    }
    const auto now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

    if (action == "apply") {
        const auto sc = combat::parse_lineup_scenario(arg2);
        if (iequals(arg1, "all")) {
            lineup_store_->set_all_scenario(sc, now_ms);
            apply_local_lineup_scenario(sc);
            if (bus_.connected()) {
                ipc::CommandPacket pkt;
                pkt.scope = ipc::CommandScope::AllExceptSelf;
                pkt.command = std::string("/hlineup apply ") + combat::lineup_scenario_name(sc);
                bus_.send_command(std::move(pkt));
            }
            out_msg = std::format("Applied '{}' lineup to all characters.", combat::lineup_scenario_name(sc));
            return true;
        }
        if (arg1.starts_with("group:")) {
            const std::string_view grp = arg1.substr(6);
            lineup_store_->set_all_scenario(sc, now_ms, grp);
            for (const auto& c : lineup_store_->all_snapshots()) {
                if (!iequals(c.group_name, grp)) continue;
                if (conn_ && iequals(c.character, conn_->character_name())) {
                    apply_local_lineup_scenario(sc);
                } else if (bus_.connected()) {
                    ipc::CommandPacket pkt;
                    pkt.scope = ipc::CommandScope::TargetPeer;
                    pkt.target = c.character;
                    pkt.command = std::string("/hlineup apply ") + combat::lineup_scenario_name(sc);
                    bus_.send_command(std::move(pkt));
                }
            }
            out_msg = std::format("Applied '{}' lineup to {}.", combat::lineup_scenario_name(sc), grp);
            return true;
        }
        lineup_store_->set_active_scenario(arg1, sc, now_ms);
        if (conn_ && iequals(arg1, conn_->character_name())) {
            apply_local_lineup_scenario(sc);
        } else if (bus_.connected()) {
            ipc::CommandPacket pkt;
            pkt.scope = ipc::CommandScope::TargetPeer;
            pkt.target = std::string(arg1);
            pkt.command = std::string("/hlineup apply ") + combat::lineup_scenario_name(sc);
            bus_.send_command(std::move(pkt));
        }
        out_msg = std::format("Applied '{}' lineup to {}.", combat::lineup_scenario_name(sc), arg1);
        return true;
    }

    if (action == "set_slot") {
        // arg1 = character, arg2 = scenario, arg3 = "gem1based|spell_name|target|cond|prio"
        const auto sc = combat::parse_lineup_scenario(arg2);
        std::vector<std::string> parts;
        std::size_t st = 0;
        while (st <= arg3.size()) {
            auto p = arg3.find('|', st);
            if (p == std::string_view::npos) { parts.emplace_back(arg3.substr(st)); break; }
            parts.emplace_back(arg3.substr(st, p - st));
            st = p + 1;
        }
        if (parts.size() < 2) {
            out_msg = "Invalid slot payload";
            return false;
        }
        combat::ScenarioGemSlot slot;
        try { slot.gem_index = std::max(0, std::stoi(parts[0]) - 1); } catch (...) { slot.gem_index = 0; }
        slot.spell_name = parts[1];
        if (parts.size() >= 3) slot.target_kind = combat::parse_target_kind(parts[2]);
        if (parts.size() >= 4) slot.condition = combat::parse_combat_condition(parts[3]);
        if (parts.size() >= 5) {
            try { slot.priority = std::stoi(parts[4]); } catch (...) {}
        }
        const bool ok = lineup_store_->set_slot(arg1, sc, slot, now_ms);
        if (ok && conn_ && iequals(arg1, conn_->character_name())) {
            apply_local_lineup_scenario(sc);
        }
        out_msg = ok ? std::format("Saved Gem {} '{}' for {} ({}).", slot.gem_index + 1, slot.spell_name, arg1, arg2)
                     : "Character not found in lineup store.";
        return ok;
    }

    if (action == "reset") {
        const auto sc = combat::parse_lineup_scenario(arg2);
        const bool ok = lineup_store_->reset_character_scenario(arg1, sc, now_ms);
        if (ok && conn_ && iequals(arg1, conn_->character_name())) {
            apply_local_lineup_scenario(sc);
        }
        out_msg = ok ? std::format("Reset {} ({}) to class defaults.", arg1, arg2) : "Character not found.";
        return ok;
    }

    out_msg = "Unknown lineup command";
    return false;
}

} // namespace client_internal

} // namespace hailstone::app
