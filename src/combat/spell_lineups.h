#pragma once

// Scenario-based spell lineups (Combat, Regular Combat, Boss Mode) for all
// 16 EverQuest classes, with RGMercs-inspired role behavior and multi-process
// JSON persistence under <data_dir>/spell_lineups.json.

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "combat/combat_types.h"

namespace hailstone::combat {

enum class LineupScenario : std::uint8_t {
    Combat = 0,
    RegularCombat = 1,
    BossMode = 2,
};

const char* lineup_scenario_name(LineupScenario s) noexcept;
LineupScenario parse_lineup_scenario(std::string_view s, LineupScenario fallback = LineupScenario::Combat) noexcept;

struct ScenarioGemSlot {
    int gem_index = 0; // 0-based (Gem 1 = 0)
    std::string spell_name;
    TargetKind target_kind = TargetKind::HostileTarget;
    CombatCondition condition = CombatCondition::InCombatOnly;
    int priority = 50;
    int min_hp_pct = 0;
    int max_hp_pct = 100;
    std::uint32_t cooldown_ms = 0;
    bool enabled = true;
};

struct CharacterLineupConfig {
    std::string server;
    std::string character;
    std::string class_short;
    std::string group_name;
    LineupScenario active_scenario = LineupScenario::Combat;
    std::vector<ScenarioGemSlot> combat_slots;
    std::vector<ScenarioGemSlot> regular_slots;
    std::vector<ScenarioGemSlot> boss_slots;
    std::uint64_t updated_ms = 0;

    const std::vector<ScenarioGemSlot>& slots_for(LineupScenario s) const;
    std::vector<ScenarioGemSlot>& mutable_slots_for(LineupScenario s);
};

// Built-in RGMercs-inspired scenario defaults for all 16 classes.
std::vector<ScenarioGemSlot> default_scenario_lineup(std::string_view class_short, LineupScenario scenario);

// Applies a character's chosen scenario lineup onto a CombatProfile (loadout, rules, burn, auto_loadout).
void apply_lineup_to_profile(const CharacterLineupConfig& cfg, LineupScenario scenario, CombatProfile& out);

class SpellLineupStore {
public:
    explicit SpellLineupStore(std::filesystem::path data_dir = {});

    void set_data_dir(std::filesystem::path data_dir);
    std::filesystem::path db_path() const;

    bool initialize(std::string* error = nullptr);

    // Ensure a character entry exists (initializing defaults if new) and return a copy.
    CharacterLineupConfig ensure_character(std::string_view server,
                                           std::string_view character,
                                           std::string_view class_short,
                                           std::string_view group_name,
                                           std::uint64_t now_ms);

    bool set_active_scenario(std::string_view character, LineupScenario scenario, std::uint64_t now_ms);
    void set_all_scenario(LineupScenario scenario, std::uint64_t now_ms, std::string_view group_filter = {});
    bool set_slot(std::string_view character, LineupScenario scenario, const ScenarioGemSlot& slot, std::uint64_t now_ms);
    bool reset_character_scenario(std::string_view character, LineupScenario scenario, std::uint64_t now_ms);

    std::vector<CharacterLineupConfig> all_snapshots() const;
    const CharacterLineupConfig* find_character(std::string_view character, std::vector<CharacterLineupConfig>& buf) const;

private:
    void sync_from_disk_if_newer_unlocked() const;
    void save_unlocked() const;
    std::string export_json_unlocked() const;
    bool import_json_unlocked(std::string_view text, bool merge);

    mutable std::mutex mu_;
    std::filesystem::path data_dir_;
    mutable std::filesystem::file_time_type last_mtime_{};
    mutable std::vector<CharacterLineupConfig> configs_;
};

} // namespace hailstone::combat
