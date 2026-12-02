#include "combat/spell_lineups.h"

#include <algorithm>
#include <format>
#include <sstream>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "combat/combat_profile.h"
#include "core/ascii_case.h"
#include "core/atomic_file.h"
#include "core/json_value.h"

namespace hailstone::combat {
namespace {

using core::JsonArray;
using core::JsonValue;

struct ScopedLineupLock {
#ifndef _WIN32
    int fd = -1;
    explicit ScopedLineupLock(const std::filesystem::path& db_path) {
        if (db_path.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(db_path.parent_path(), ec);
        const auto lp = db_path.string() + ".lock";
        fd = ::open(lp.c_str(), O_CREAT | O_RDWR, 0600);
        if (fd >= 0) ::flock(fd, LOCK_EX);
    }
    ~ScopedLineupLock() {
        if (fd >= 0) {
            ::flock(fd, LOCK_UN);
            ::close(fd);
        }
    }
#else
    explicit ScopedLineupLock(const std::filesystem::path&) {}
#endif
};

ScenarioGemSlot make_slot(int gem, std::string spell, TargetKind tgt, CombatCondition cond, int prio,
                          int min_hp = 0, int max_hp = 100, std::uint32_t cd = 0) {
    ScenarioGemSlot s;
    s.gem_index = gem;
    s.spell_name = std::move(spell);
    s.target_kind = tgt;
    s.condition = cond;
    s.priority = prio;
    s.min_hp_pct = min_hp;
    s.max_hp_pct = max_hp;
    s.cooldown_ms = cd;
    s.enabled = true;
    return s;
}

} // namespace

const char* lineup_scenario_name(LineupScenario s) noexcept {
    switch (s) {
    case LineupScenario::Combat: return "Combat";
    case LineupScenario::RegularCombat: return "Regular Combat";
    case LineupScenario::BossMode: return "Boss Mode";
    }
    return "Combat";
}

LineupScenario parse_lineup_scenario(std::string_view s, LineupScenario fallback) noexcept {
    if (iequals(s, "Combat") || iequals(s, "default")) return LineupScenario::Combat;
    if (iequals(s, "Regular Combat") || iequals(s, "RegularCombat") || iequals(s, "regular") || iequals(s, "farm")) {
        return LineupScenario::RegularCombat;
    }
    if (iequals(s, "Boss Mode") || iequals(s, "BossMode") || iequals(s, "boss") || iequals(s, "burn")) {
        return LineupScenario::BossMode;
    }
    return fallback;
}

const std::vector<ScenarioGemSlot>& CharacterLineupConfig::slots_for(LineupScenario s) const {
    switch (s) {
    case LineupScenario::Combat: return combat_slots;
    case LineupScenario::RegularCombat: return regular_slots;
    case LineupScenario::BossMode: return boss_slots;
    }
    return combat_slots;
}

std::vector<ScenarioGemSlot>& CharacterLineupConfig::mutable_slots_for(LineupScenario s) {
    switch (s) {
    case LineupScenario::Combat: return combat_slots;
    case LineupScenario::RegularCombat: return regular_slots;
    case LineupScenario::BossMode: return boss_slots;
    }
    return combat_slots;
}

std::vector<ScenarioGemSlot> default_scenario_lineup(std::string_view class_short, LineupScenario scenario) {
    std::string cls(class_short);
    for (char& ch : cls) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));

    using TK = TargetKind;
    using CC = CombatCondition;

    if (cls == "CLR") {
        if (scenario == LineupScenario::BossMode) {
            return {
                make_slot(0, "Pious Remedy", TK::GroupLowestHp, CC::InCombatOnly, 100, 0, 75),
                make_slot(1, "Complete Heal", TK::GroupTank, CC::InCombatOnly, 95, 0, 65),
                make_slot(2, "Word of Vivification", TK::GroupLowestHp, CC::InCombatOnly, 90, 0, 70),
                make_slot(3, "Pious Elixir", TK::GroupTank, CC::InCombatOnly, 80, 0, 88, 12000),
                make_slot(4, "Mark of the Blameless", TK::HostileTarget, CC::InCombatOnly, 70, 0, 100, 30000),
                make_slot(5, "Divine Intervention", TK::GroupTank, CC::OutOfCombatOnly, 50),
                make_slot(6, "Hand of Conviction", TK::Self, CC::OutOfCombatOnly, 40),
                make_slot(7, "Reviviscence", TK::GroupMember, CC::OutOfCombatOnly, 95),
            };
        }
        if (scenario == LineupScenario::RegularCombat) {
            return {
                make_slot(0, "Pious Remedy", TK::GroupLowestHp, CC::InCombatOnly, 100, 0, 78),
                make_slot(1, "Word of Vivification", TK::GroupLowestHp, CC::InCombatOnly, 90, 0, 72),
                make_slot(2, "Sound of Divinity", TK::HostileTarget, CC::InCombatOnly, 60, 20, 99),
                make_slot(3, "Reproach", TK::HostileTarget, CC::InCombatOnly, 55, 20, 99),
                make_slot(4, "Pious Elixir", TK::GroupTank, CC::InCombatOnly, 75, 0, 85, 15000),
                make_slot(5, "Pure Blood", TK::GroupLowestHp, CC::InCombatOnly, 65, 0, 90, 10000),
                make_slot(6, "Hand of Conviction", TK::Self, CC::OutOfCombatOnly, 40),
                make_slot(7, "Reviviscence", TK::GroupMember, CC::OutOfCombatOnly, 95),
            };
        }
        return {
            make_slot(0, "Pious Remedy", TK::GroupLowestHp, CC::InCombatOnly, 100, 0, 80),
            make_slot(1, "Word of Vivification", TK::GroupLowestHp, CC::InCombatOnly, 90, 0, 72),
            make_slot(2, "Complete Heal", TK::GroupTank, CC::InCombatOnly, 85, 0, 55),
            make_slot(3, "Pious Elixir", TK::GroupTank, CC::InCombatOnly, 75, 0, 85, 15000),
            make_slot(4, "Sound of Divinity", TK::HostileTarget, CC::InCombatOnly, 50, 25, 99),
            make_slot(5, "Mark of the Blameless", TK::HostileTarget, CC::InCombatOnly, 60, 0, 100, 30000),
            make_slot(6, "Hand of Conviction", TK::Self, CC::OutOfCombatOnly, 40),
            make_slot(7, "Reviviscence", TK::GroupMember, CC::OutOfCombatOnly, 95),
        };
    }

    if (cls == "WIZ") {
        if (scenario == LineupScenario::BossMode) {
            return {
                make_slot(0, "Corona Flare", TK::HostileTarget, CC::InCombatOnly, 100, 0, 99),
                make_slot(1, "Gelidin Comet", TK::HostileTarget, CC::InCombatOnly, 95, 0, 99),
                make_slot(2, "Spark of Fire", TK::HostileTarget, CC::InCombatOnly, 90, 0, 99),
                make_slot(3, "Spark of Ice", TK::HostileTarget, CC::InCombatOnly, 85, 0, 99),
                make_slot(4, "Claw of Vox", TK::HostileTarget, CC::InCombatOnly, 80, 0, 99),
                make_slot(5, "Ancient: Core Fire", TK::HostileTarget, CC::InCombatOnly, 75, 0, 99),
                make_slot(6, "Ether Shield", TK::Self, CC::OutOfCombatOnly, 50),
                make_slot(7, "Harvest", TK::Self, CC::OutOfCombatOnly, 40, 0, 60, 120000),
            };
        }
        if (scenario == LineupScenario::RegularCombat) {
            return {
                make_slot(0, "Claw of Vox", TK::HostileTarget, CC::InCombatOnly, 100, 0, 99),
                make_slot(1, "Spark of Fire", TK::HostileTarget, CC::InCombatOnly, 95, 0, 99),
                make_slot(2, "Spark of Ice", TK::HostileTarget, CC::InCombatOnly, 90, 0, 99),
                make_slot(3, "Circle of Fire", TK::HostileTarget, CC::InCombatOnly, 80, 10, 99),
                make_slot(4, "Tears of the Sun", TK::HostileTarget, CC::InCombatOnly, 75, 15, 99),
                make_slot(5, "Concussion", TK::HostileTarget, CC::InCombatOnly, 60, 0, 99, 8000),
                make_slot(6, "Ether Shield", TK::Self, CC::OutOfCombatOnly, 50),
                make_slot(7, "Harvest", TK::Self, CC::OutOfCombatOnly, 40, 0, 70, 120000),
            };
        }
        return {
            make_slot(0, "Corona Flare", TK::HostileTarget, CC::InCombatOnly, 100, 0, 99),
            make_slot(1, "Claw of Vox", TK::HostileTarget, CC::InCombatOnly, 95, 0, 99),
            make_slot(2, "Gelidin Comet", TK::HostileTarget, CC::InCombatOnly, 90, 0, 99),
            make_slot(3, "Spark of Fire", TK::HostileTarget, CC::InCombatOnly, 85, 0, 99),
            make_slot(4, "Concussion", TK::HostileTarget, CC::InCombatOnly, 65, 0, 99, 8000),
            make_slot(5, "Atol's Spectral Shackles", TK::HostileTarget, CC::InCombatOnly, 50, 0, 35, 25000),
            make_slot(6, "Ether Shield", TK::Self, CC::OutOfCombatOnly, 40),
            make_slot(7, "Harvest", TK::Self, CC::OutOfCombatOnly, 35, 0, 65, 120000),
        };
    }

    if (cls == "ENC") {
        if (scenario == LineupScenario::BossMode) {
            return {
                make_slot(0, "Desolate Deeds", TK::HostileTarget, CC::InCombatOnly, 100, 0, 100, 45000),
                make_slot(1, "Tashanian", TK::HostileTarget, CC::InCombatOnly, 95, 0, 100, 45000),
                make_slot(2, "Mind Shatter", TK::HostileTarget, CC::InCombatOnly, 85, 0, 99),
                make_slot(3, "Madness of Ikkibi", TK::HostileTarget, CC::InCombatOnly, 80, 0, 99, 18000),
                make_slot(4, "Color Snap", TK::HostileTarget, CC::InCombatOnly, 70, 0, 99, 12000),
                make_slot(5, "Rune of Salik", TK::GroupTank, CC::InCombatOnly, 65, 0, 80, 20000),
                make_slot(6, "Speed of Salik", TK::GroupTank, CC::OutOfCombatOnly, 50),
                make_slot(7, "Clairvoyance", TK::Self, CC::OutOfCombatOnly, 45),
            };
        }
        return {
            make_slot(0, "Desolate Deeds", TK::HostileTarget, CC::InCombatOnly, 100, 0, 100, 45000),
            make_slot(1, "Tashanian", TK::HostileTarget, CC::InCombatOnly, 95, 0, 100, 45000),
            make_slot(2, "Bliss", TK::HostileTarget, CC::InCombatOnly, 85, 0, 99, 15000),
            make_slot(3, "Color Snap", TK::HostileTarget, CC::InCombatOnly, 80, 0, 99, 12000),
            make_slot(4, "Mind Shatter", TK::HostileTarget, CC::InCombatOnly, 70, 0, 99),
            make_slot(5, "Rune of Salik", TK::GroupTank, CC::InCombatOnly, 60, 0, 85, 20000),
            make_slot(6, "Speed of Salik", TK::GroupTank, CC::OutOfCombatOnly, 50),
            make_slot(7, "Clairvoyance", TK::Self, CC::OutOfCombatOnly, 45),
        };
    }

    if (cls == "NEC") {
        if (scenario == LineupScenario::BossMode) {
            return {
                make_slot(0, "Dread Pyre", TK::HostileTarget, CC::InCombatOnly, 100, 0, 99, 18000),
                make_slot(1, "Ancient: Curse of Mori", TK::HostileTarget, CC::InCombatOnly, 95, 0, 99, 18000),
                make_slot(2, "Chaos Venom", TK::HostileTarget, CC::InCombatOnly, 90, 0, 99, 14000),
                make_slot(3, "Blood of Thule", TK::HostileTarget, CC::InCombatOnly, 85, 0, 99, 18000),
                make_slot(4, "Splurt", TK::HostileTarget, CC::InCombatOnly, 80, 0, 99, 18000),
                make_slot(5, "Scent of Terris", TK::HostileTarget, CC::InCombatOnly, 75, 0, 100, 24000),
                make_slot(6, "Mind Wrack", TK::HostileTarget, CC::InCombatOnly, 65, 0, 99, 18000),
                make_slot(7, "Dark Salve", TK::Pet, CC::InCombatOnly, 90, 0, 65, 6000),
            };
        }
        return {
            make_slot(0, "Splurt", TK::HostileTarget, CC::InCombatOnly, 100, 0, 99, 18000),
            make_slot(1, "Scent of Terris", TK::HostileTarget, CC::InCombatOnly, 95, 0, 100, 24000),
            make_slot(2, "Fang of Death", TK::HostileTarget, CC::InCombatOnly, 90, 0, 99, 18000),
            make_slot(3, "Dread Pyre", TK::HostileTarget, CC::InCombatOnly, 85, 0, 99, 18000),
            make_slot(4, "Blood of Thule", TK::HostileTarget, CC::InCombatOnly, 80, 0, 99, 18000),
            make_slot(5, "Ancient: Curse of Mori", TK::HostileTarget, CC::InCombatOnly, 75, 0, 99, 18000),
            make_slot(6, "Chaos Venom", TK::HostileTarget, CC::InCombatOnly, 70, 0, 99, 14000),
            make_slot(7, "Dark Assassin", TK::Self, CC::OutOfCombatOnly, 99),
        };
    }

    if (cls == "MAG") {
        if (scenario == LineupScenario::BossMode) {
            return {
                make_slot(0, "Fickle Fire", TK::HostileTarget, CC::InCombatOnly, 100, 0, 99),
                make_slot(1, "Star Strike", TK::HostileTarget, CC::InCombatOnly, 95, 0, 99),
                make_slot(2, "Bolt of Jerikor", TK::HostileTarget, CC::InCombatOnly, 90, 0, 99),
                make_slot(3, "Mala", TK::HostileTarget, CC::InCombatOnly, 85, 0, 100, 45000),
                make_slot(4, "Renewal of Jerikor", TK::Pet, CC::InCombatOnly, 80, 0, 65, 10000),
                make_slot(5, "Burnout VI", TK::Pet, CC::OutOfCombatOnly, 55),
                make_slot(6, "Circle of Fireskin", TK::GroupTank, CC::OutOfCombatOnly, 50),
                make_slot(7, "Child of Fire", TK::Self, CC::OutOfCombatOnly, 40),
            };
        }
        return {
            make_slot(0, "Star Strike", TK::HostileTarget, CC::InCombatOnly, 100, 0, 99),
            make_slot(1, "Fickle Fire", TK::HostileTarget, CC::InCombatOnly, 95, 0, 99),
            make_slot(2, "Rain of Jerikor", TK::HostileTarget, CC::InCombatOnly, 85, 10, 99),
            make_slot(3, "Renewal of Jerikor", TK::Pet, CC::InCombatOnly, 80, 0, 65, 10000),
            make_slot(4, "Mala", TK::HostileTarget, CC::InCombatOnly, 70, 0, 100, 45000),
            make_slot(5, "Burnout VI", TK::Pet, CC::OutOfCombatOnly, 55),
            make_slot(6, "Circle of Fireskin", TK::GroupTank, CC::OutOfCombatOnly, 50),
            make_slot(7, "Child of Fire", TK::Self, CC::OutOfCombatOnly, 40),
        };
    }

    if (cls == "SHM") {
        return {
            make_slot(0, "Yoppa's Mending", TK::GroupLowestHp, CC::InCombatOnly, 100, 0, 78),
            make_slot(1, "Turgur's Insects", TK::HostileTarget, CC::InCombatOnly, 95, 0, 100, 45000),
            make_slot(2, "Malos", TK::HostileTarget, CC::InCombatOnly, 90, 0, 100, 45000),
            make_slot(3, "Blood of Nadox", TK::GroupLowestHp, CC::InCombatOnly, 80, 0, 88),
            make_slot(4, "Cripple", TK::HostileTarget, CC::InCombatOnly, 70, 0, 100, 45000),
            make_slot(5, "Champion", TK::GroupTank, CC::InCombatOnly, 65, 0, 100, 30000),
            make_slot(6, "Talisman of Sense", TK::Self, CC::OutOfCombatOnly, 50),
            make_slot(7, "Cannibalize IV", TK::Self, CC::OutOfCombatOnly, 40, 60, 100, 10000),
        };
    }

    if (cls == "DRU") {
        return {
            make_slot(0, "Chlorotrope", TK::GroupLowestHp, CC::InCombatOnly, 100, 0, 78),
            make_slot(1, "Solstice Strike", TK::HostileTarget, CC::InCombatOnly, 90, 0, 99),
            make_slot(2, "Glitterfrost", TK::HostileTarget, CC::InCombatOnly, 85, 0, 99),
            make_slot(3, "Wasp Swarm", TK::HostileTarget, CC::InCombatOnly, 80, 0, 99, 24000),
            make_slot(4, "Hand of Ro", TK::HostileTarget, CC::InCombatOnly, 75, 0, 100, 45000),
            make_slot(5, "Moonshadow", TK::GroupLowestHp, CC::InCombatOnly, 70, 0, 85),
            make_slot(6, "Nettle Shield", TK::GroupTank, CC::OutOfCombatOnly, 50),
            make_slot(7, "Steeloak Skin", TK::Self, CC::OutOfCombatOnly, 40),
        };
    }

    if (cls == "PAL") {
        return {
            make_slot(0, "Touch of Piety", TK::GroupLowestHp, CC::InCombatOnly, 100, 0, 70),
            make_slot(1, "Force of Piety", TK::HostileTarget, CC::InCombatOnly, 95, 0, 99, 8000),
            make_slot(2, "Quellious' Word of Tranquility", TK::HostileTarget, CC::InCombatOnly, 85, 0, 99, 12000),
            make_slot(3, "Wave of Trushar", TK::GroupLowestHp, CC::InCombatOnly, 80, 0, 80, 10000),
            make_slot(4, "Pious Fury", TK::Self, CC::InCombatOnly, 70, 0, 100, 30000),
            make_slot(5, "Brell's Stalwart Shield", TK::Self, CC::OutOfCombatOnly, 50),
        };
    }

    if (cls == "SHD") {
        return {
            make_slot(0, "Terror of Discord", TK::HostileTarget, CC::InCombatOnly, 100, 0, 99, 8000),
            make_slot(1, "Touch of the Devourer", TK::HostileTarget, CC::InCombatOnly, 95, 0, 99, 12000),
            make_slot(2, "Spear of Muram", TK::HostileTarget, CC::InCombatOnly, 90, 0, 99, 10000),
            make_slot(3, "Blood of Innoruuk", TK::HostileTarget, CC::InCombatOnly, 80, 0, 99, 24000),
            make_slot(4, "Cloak of Discord", TK::Self, CC::OutOfCombatOnly, 50),
            make_slot(5, "Shroud of Discord", TK::Self, CC::OutOfCombatOnly, 45),
        };
    }

    if (cls == "RNG") {
        return {
            make_slot(0, "Scorched Earth", TK::HostileTarget, CC::InCombatOnly, 100, 0, 99, 12000),
            make_slot(1, "Hearth Embers", TK::HostileTarget, CC::InCombatOnly, 95, 0, 99, 10000),
            make_slot(2, "Locust Swarm", TK::HostileTarget, CC::InCombatOnly, 85, 0, 99, 24000),
            make_slot(3, "Sylvan Water", TK::GroupLowestHp, CC::InCombatOnly, 80, 0, 70),
            make_slot(4, "Predator's Protection", TK::Self, CC::OutOfCombatOnly, 50),
            make_slot(5, "Strength of the Hunter", TK::Self, CC::OutOfCombatOnly, 45),
        };
    }

    if (cls == "BST") {
        return {
            make_slot(0, "Glacier Spear", TK::HostileTarget, CC::InCombatOnly, 100, 0, 99, 10000),
            make_slot(1, "Chimera Blood", TK::HostileTarget, CC::InCombatOnly, 95, 0, 99, 24000),
            make_slot(2, "Muada's Mending", TK::Pet, CC::InCombatOnly, 90, 0, 65, 10000),
            make_slot(3, "Sha's Lethargy", TK::HostileTarget, CC::InCombatOnly, 85, 0, 100, 45000),
            make_slot(4, "Spirit of Irmin", TK::Pet, CC::OutOfCombatOnly, 50),
            make_slot(5, "Spiritual Ascendance", TK::Self, CC::OutOfCombatOnly, 45),
        };
    }

    if (cls == "BRD") {
        if (scenario == LineupScenario::BossMode) {
            return {
                make_slot(0, "War March of Muram", TK::Self, CC::InCombatOnly, 100, 0, 100, 12000),
                make_slot(1, "Aria of Poet's", TK::Self, CC::InCombatOnly, 95, 0, 100, 12000),
                make_slot(2, "Chorus of Marr", TK::Self, CC::InCombatOnly, 90, 0, 100, 12000),
                make_slot(3, "Arcane Aria", TK::Self, CC::InCombatOnly, 85, 0, 100, 12000),
                make_slot(4, "Yelhun's Mystic Call", TK::HostileTarget, CC::InCombatOnly, 80, 0, 100, 18000),
            };
        }
        return {
            make_slot(0, "War March of Muram", TK::Self, CC::Always, 100, 0, 100, 12000),
            make_slot(1, "Chorus of Marr", TK::Self, CC::Always, 95, 0, 100, 12000),
            make_slot(2, "Cantata of Life", TK::Self, CC::Always, 90, 0, 100, 12000),
            make_slot(3, "Selo's Accelerating Chorus", TK::Self, CC::OutOfCombatOnly, 80, 0, 100, 15000),
        };
    }

    // Pure melee (WAR, ROG, MNK, BER) — combat abilities / no spell gems required
    return {};
}

void apply_lineup_to_profile(const CharacterLineupConfig& cfg, LineupScenario scenario, CombatProfile& out) {
    const auto& slots = cfg.slots_for(scenario);
    out.mode = (scenario == LineupScenario::BossMode)
                   ? "boss"
                   : (scenario == LineupScenario::RegularCombat ? "regular" : "combat");
    out.auto_loadout = true;
    out.rememorize_missing = true;

    if (!slots.empty()) {
        out.loadout.clear();
        out.rules.clear();
        for (const auto& s : slots) {
            if (!s.enabled || s.spell_name.empty()) continue;
            DesiredGemEntry gem;
            gem.gem_index = s.gem_index;
            gem.spell_name = s.spell_name;
            out.loadout.push_back(std::move(gem));

            CombatSpellRule rule;
            rule.name = s.spell_name;
            rule.spell_name = s.spell_name;
            rule.preferred_gem = s.gem_index + 1;
            rule.action_kind = SpellActionKind::CastSpell;
            rule.target = s.target_kind;
            rule.combat_condition = s.condition;
            rule.priority = s.priority;
            rule.target_min_hp_pct = s.min_hp_pct;
            rule.target_max_hp_pct = s.max_hp_pct;
            rule.cooldown_ms = s.cooldown_ms;
            out.rules.push_back(std::move(rule));
        }
    }
}

SpellLineupStore::SpellLineupStore(std::filesystem::path data_dir) : data_dir_(std::move(data_dir)) {}

void SpellLineupStore::set_data_dir(std::filesystem::path data_dir) {
    std::lock_guard<std::mutex> lock(mu_);
    data_dir_ = std::move(data_dir);
}

std::filesystem::path SpellLineupStore::db_path() const {
    if (data_dir_.empty()) return {};
    return data_dir_ / "spell_lineups.json";
}

bool SpellLineupStore::initialize(std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    const auto p = db_path();
    if (p.empty() || !std::filesystem::exists(p)) return true;
    auto text = hailstone::read_text_file(p);
    if (!text) {
        if (error) *error = "Failed to read spell_lineups.json";
        return false;
    }
    const bool ok = import_json_unlocked(*text, false);
    if (ok) {
        std::error_code ec;
        last_mtime_ = std::filesystem::last_write_time(p, ec);
    }
    return ok;
}

void SpellLineupStore::sync_from_disk_if_newer_unlocked() const {
    const auto p = db_path();
    if (p.empty()) return;
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) return;
    const auto mt = std::filesystem::last_write_time(p, ec);
    if (ec || mt == last_mtime_) return;
    auto text = hailstone::read_text_file(p);
    if (!text) return;
    JsonValue root;
    std::string err;
    if (!core::parse_json(*text, root, err) || !root.is_object()) return;
    const auto* arr = root.find_ci("characters");
    if (!arr || !arr->is_array()) return;

    for (const auto& cv : std::get<JsonArray>(arr->data)) {
        if (!cv.is_object()) continue;
        CharacterLineupConfig c;
        if (const auto* f = cv.find_ci("server")) c.server = f->as_string();
        if (const auto* f = cv.find_ci("character")) c.character = f->as_string();
        if (const auto* f = cv.find_ci("class_short")) c.class_short = f->as_string();
        if (const auto* f = cv.find_ci("group_name")) c.group_name = f->as_string();
        if (const auto* f = cv.find_ci("active_scenario")) c.active_scenario = parse_lineup_scenario(f->as_string());
        if (const auto* f = cv.find_ci("updated_ms")) c.updated_ms = f->as_u64(0);
        auto read_slots = [&](const char* key, std::vector<ScenarioGemSlot>& out) {
            out.clear();
            const auto* sv = cv.find_ci(key);
            if (!sv || !sv->is_array()) return;
            for (const auto& elem : std::get<JsonArray>(sv->data)) {
                if (!elem.is_object()) continue;
                ScenarioGemSlot s;
                if (const auto* f = elem.find_ci("gem_index")) s.gem_index = f->as_int(0);
                if (const auto* f = elem.find_ci("spell_name")) s.spell_name = f->as_string();
                if (const auto* f = elem.find_ci("target_kind")) s.target_kind = parse_target_kind(f->as_string());
                if (const auto* f = elem.find_ci("condition")) s.condition = parse_combat_condition(f->as_string());
                if (const auto* f = elem.find_ci("priority")) s.priority = f->as_int(50);
                if (const auto* f = elem.find_ci("min_hp_pct")) s.min_hp_pct = f->as_int(0);
                if (const auto* f = elem.find_ci("max_hp_pct")) s.max_hp_pct = f->as_int(100);
                if (const auto* f = elem.find_ci("cooldown_ms")) s.cooldown_ms = f->as_u32(0);
                if (const auto* f = elem.find_ci("enabled")) s.enabled = f->as_bool(true);
                out.push_back(std::move(s));
            }
        };
        read_slots("combat_slots", c.combat_slots);
        read_slots("regular_slots", c.regular_slots);
        read_slots("boss_slots", c.boss_slots);

        bool found = false;
        for (auto& ex : configs_) {
            if (iequals(ex.character, c.character)) {
                if (c.updated_ms >= ex.updated_ms) ex = c;
                found = true;
                break;
            }
        }
        if (!found && !c.character.empty()) configs_.push_back(std::move(c));
    }
    last_mtime_ = mt;
}

bool SpellLineupStore::import_json_unlocked(std::string_view text, bool merge) {
    if (!merge) configs_.clear();
    JsonValue root;
    std::string err;
    if (!core::parse_json(text, root, err) || !root.is_object()) return false;
    const auto* arr = root.find_ci("characters");
    if (!arr || !arr->is_array()) return true;
    for (const auto& cv : std::get<JsonArray>(arr->data)) {
        if (!cv.is_object()) continue;
        CharacterLineupConfig c;
        if (const auto* f = cv.find_ci("server")) c.server = f->as_string();
        if (const auto* f = cv.find_ci("character")) c.character = f->as_string();
        if (const auto* f = cv.find_ci("class_short")) c.class_short = f->as_string();
        if (const auto* f = cv.find_ci("group_name")) c.group_name = f->as_string();
        if (const auto* f = cv.find_ci("active_scenario")) c.active_scenario = parse_lineup_scenario(f->as_string());
        if (const auto* f = cv.find_ci("updated_ms")) c.updated_ms = f->as_u64(0);
        auto read_slots = [&](const char* key, std::vector<ScenarioGemSlot>& out) {
            out.clear();
            const auto* sv = cv.find_ci(key);
            if (!sv || !sv->is_array()) return;
            for (const auto& elem : std::get<JsonArray>(sv->data)) {
                if (!elem.is_object()) continue;
                ScenarioGemSlot s;
                if (const auto* f = elem.find_ci("gem_index")) s.gem_index = f->as_int(0);
                if (const auto* f = elem.find_ci("spell_name")) s.spell_name = f->as_string();
                if (const auto* f = elem.find_ci("target_kind")) s.target_kind = parse_target_kind(f->as_string());
                if (const auto* f = elem.find_ci("condition")) s.condition = parse_combat_condition(f->as_string());
                if (const auto* f = elem.find_ci("priority")) s.priority = f->as_int(50);
                if (const auto* f = elem.find_ci("min_hp_pct")) s.min_hp_pct = f->as_int(0);
                if (const auto* f = elem.find_ci("max_hp_pct")) s.max_hp_pct = f->as_int(100);
                if (const auto* f = elem.find_ci("cooldown_ms")) s.cooldown_ms = f->as_u32(0);
                if (const auto* f = elem.find_ci("enabled")) s.enabled = f->as_bool(true);
                out.push_back(std::move(s));
            }
        };
        read_slots("combat_slots", c.combat_slots);
        read_slots("regular_slots", c.regular_slots);
        read_slots("boss_slots", c.boss_slots);
        if (!c.character.empty()) configs_.push_back(std::move(c));
    }
    return true;
}

std::string SpellLineupStore::export_json_unlocked() const {
    std::ostringstream out;
    out << "{\n  \"schema_version\": 1,\n  \"characters\": [\n";
    auto write_slots = [&](const std::vector<ScenarioGemSlot>& slots) {
        out << "[";
        for (std::size_t i = 0; i < slots.size(); ++i) {
            const auto& s = slots[i];
            if (i > 0) out << ", ";
            out << "{\"gem_index\": " << s.gem_index
                << ", \"spell_name\": " << core::json_escape(s.spell_name)
                << ", \"target_kind\": " << core::json_escape(target_kind_name(s.target_kind))
                << ", \"condition\": " << core::json_escape(combat_condition_name(s.condition))
                << ", \"priority\": " << s.priority
                << ", \"min_hp_pct\": " << s.min_hp_pct
                << ", \"max_hp_pct\": " << s.max_hp_pct
                << ", \"cooldown_ms\": " << s.cooldown_ms
                << ", \"enabled\": " << (s.enabled ? "true" : "false") << "}";
        }
        out << "]";
    };
    for (std::size_t i = 0; i < configs_.size(); ++i) {
        const auto& c = configs_[i];
        out << "    {\n"
            << "      \"server\": " << core::json_escape(c.server) << ",\n"
            << "      \"character\": " << core::json_escape(c.character) << ",\n"
            << "      \"class_short\": " << core::json_escape(c.class_short) << ",\n"
            << "      \"group_name\": " << core::json_escape(c.group_name) << ",\n"
            << "      \"active_scenario\": " << core::json_escape(lineup_scenario_name(c.active_scenario)) << ",\n"
            << "      \"updated_ms\": " << c.updated_ms << ",\n"
            << "      \"combat_slots\": "; write_slots(c.combat_slots); out << ",\n"
            << "      \"regular_slots\": "; write_slots(c.regular_slots); out << ",\n"
            << "      \"boss_slots\": "; write_slots(c.boss_slots); out << "\n"
            << "    }";
        if (i + 1 < configs_.size()) out << ",";
        out << "\n";
    }
    out << "  ]\n}\n";
    return out.str();
}

void SpellLineupStore::save_unlocked() const {
    const auto p = db_path();
    if (p.empty()) return;
    if (hailstone::write_file_atomic(p, export_json_unlocked())) {
        std::error_code ec;
        last_mtime_ = std::filesystem::last_write_time(p, ec);
    }
}

CharacterLineupConfig SpellLineupStore::ensure_character(std::string_view server,
                                                         std::string_view character,
                                                         std::string_view class_short,
                                                         std::string_view group_name,
                                                         std::uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    ScopedLineupLock fl(db_path());
    sync_from_disk_if_newer_unlocked();

    for (auto& c : configs_) {
        if (iequals(c.character, character)) {
            if (!group_name.empty()) c.group_name = std::string(group_name);
            if (!class_short.empty()) c.class_short = std::string(class_short);
            if (!server.empty()) c.server = std::string(server);
            save_unlocked();
            return c;
        }
    }

    CharacterLineupConfig cfg;
    cfg.server = std::string(server);
    cfg.character = std::string(character);
    cfg.class_short = std::string(class_short);
    cfg.group_name = std::string(group_name);
    cfg.active_scenario = LineupScenario::Combat;
    cfg.combat_slots = default_scenario_lineup(class_short, LineupScenario::Combat);
    cfg.regular_slots = default_scenario_lineup(class_short, LineupScenario::RegularCombat);
    cfg.boss_slots = default_scenario_lineup(class_short, LineupScenario::BossMode);
    cfg.updated_ms = now_ms;
    configs_.push_back(cfg);
    save_unlocked();
    return cfg;
}

bool SpellLineupStore::set_active_scenario(std::string_view character, LineupScenario scenario, std::uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    ScopedLineupLock fl(db_path());
    sync_from_disk_if_newer_unlocked();
    for (auto& c : configs_) {
        if (iequals(c.character, character)) {
            c.active_scenario = scenario;
            c.updated_ms = now_ms;
            save_unlocked();
            return true;
        }
    }
    return false;
}

void SpellLineupStore::set_all_scenario(LineupScenario scenario, std::uint64_t now_ms, std::string_view group_filter) {
    std::lock_guard<std::mutex> lock(mu_);
    ScopedLineupLock fl(db_path());
    sync_from_disk_if_newer_unlocked();
    for (auto& c : configs_) {
        if (!group_filter.empty() && !iequals(group_filter, "All") && !iequals(c.group_name, group_filter)) {
            continue;
        }
        c.active_scenario = scenario;
        c.updated_ms = now_ms;
    }
    save_unlocked();
}

bool SpellLineupStore::set_slot(std::string_view character, LineupScenario scenario,
                                const ScenarioGemSlot& slot, std::uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    ScopedLineupLock fl(db_path());
    sync_from_disk_if_newer_unlocked();
    for (auto& c : configs_) {
        if (!iequals(c.character, character)) continue;
        auto& vec = c.mutable_slots_for(scenario);
        bool updated = false;
        for (auto& existing : vec) {
            if (existing.gem_index == slot.gem_index) {
                existing = slot;
                updated = true;
                break;
            }
        }
        if (!updated) vec.push_back(slot);
        std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) { return a.gem_index < b.gem_index; });
        c.updated_ms = now_ms;
        save_unlocked();
        return true;
    }
    return false;
}

bool SpellLineupStore::reset_character_scenario(std::string_view character, LineupScenario scenario, std::uint64_t now_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    ScopedLineupLock fl(db_path());
    sync_from_disk_if_newer_unlocked();
    for (auto& c : configs_) {
        if (!iequals(c.character, character)) continue;
        c.mutable_slots_for(scenario) = default_scenario_lineup(c.class_short, scenario);
        c.updated_ms = now_ms;
        save_unlocked();
        return true;
    }
    return false;
}

std::vector<CharacterLineupConfig> SpellLineupStore::all_snapshots() const {
    std::lock_guard<std::mutex> lock(mu_);
    sync_from_disk_if_newer_unlocked();
    auto out = configs_;
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        if (a.group_name != b.group_name) return a.group_name < b.group_name;
        return a.character < b.character;
    });
    return out;
}

const CharacterLineupConfig* SpellLineupStore::find_character(std::string_view character,
                                                              std::vector<CharacterLineupConfig>& buf) const {
    buf = all_snapshots();
    for (const auto& c : buf) {
        if (iequals(c.character, character)) return &c;
    }
    return nullptr;
}

} // namespace hailstone::combat
