#include "combat/combat_engine.h"

#include <algorithm>
#include <cctype>
#include <sstream>

#include "combat/spell_manager.h"
#include "combat/cast_plan.h"
#include "combat/support_policy.h"

namespace hailstone::combat {
namespace {

std::string to_lower_copy(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// The engine labels an action with a short category ("cast", "pet", "move"...).
// That category decides which module owns the diagnostic, so a player's log can
// be read by area instead of as one flat stream.
DiagnosticModule diagnostic_module_for_category(std::string_view category) {
    if (category == "cast" || category == "loadout" || category == "memorize") {
        return DiagnosticModule::Casting;
    }
    if (category == "pet") {
        return DiagnosticModule::Pets;
    }
    if (category == "move" || category == "movement" || category == "follow") {
        return DiagnosticModule::Movement;
    }
    if (category == "heal" || category == "rez" || category == "resurrect") {
        return DiagnosticModule::Healing;
    }
    if (category == "buff") {
        return DiagnosticModule::Buffs;
    }
    if (category == "retreat" || category == "recover") {
        return DiagnosticModule::Recovery;
    }
    if (category == "combat" || category == "attack" || category == "assist") {
        return DiagnosticModule::Combat;
    }
    return DiagnosticModule::Engine;
}

// The support pass issues the same actions the rule path does, so it names the
// profile rule it stands for: cooldowns, last-used tracking and the player's
// diagnostics then treat a heal chosen by the policy like one chosen by a rule.
std::string_view support_rule_name(SupportActionKind kind) {
    switch (kind) {
    case SupportActionKind::Resurrect: return "Resurrect";
    case SupportActionKind::Heal: return "Heal";
    case SupportActionKind::CriticalHeal: return "HealCritical";
    case SupportActionKind::GroupHeal: return "GroupHeal";
    case SupportActionKind::Cure: return "Cure";
    case SupportActionKind::PetHeal: return "PetHeal";
    default: return {};
    }
}

std::string_view support_category(SupportActionKind kind) {
    switch (kind) {
    case SupportActionKind::Resurrect: return "rez";
    case SupportActionKind::PetHeal: return "pet";
    case SupportActionKind::Cure:
    case SupportActionKind::Heal:
    case SupportActionKind::CriticalHeal:
    case SupportActionKind::GroupHeal: return "heal";
    default: return "support";
    }
}

// Attack reach and positioning are two different distances. The profile's
// melee_range is where the melee stick stops. The reach at which an attack can
// land is the original's own melee range between the two spawns
// (__get_melee_range, game/mechanics/melee.h: max(14, (radius_a*scale_a +
// radius_b*scale_b)*0.75) + 2 + |AvatarHeight_a - AvatarHeight_b|, at most 75),
// which the app layer puts in CombatSnapshot::melee_reach. A class table's
// ability max_range is a cast range, not evidence of melee reach, so no fixed
// number is used here. A snapshot with no spawn pair has no reach to trust: the
// engine then attacks only at the stick distance, never at an invented one.
float melee_attack_reach(const CombatSnapshot& snapshot, const CombatProfile& profile) {
    if (snapshot.melee_reach > 0.0f) {
        // Never swing from outside the two bodies. The reach above carries the
        // height gap, which for a tall target puts the gate well past the
        // server's own range check ("Your target is too far away").
        if (snapshot.melee_contact > 0.0f) {
            return std::min(snapshot.melee_reach, snapshot.melee_contact);
        }
        return snapshot.melee_reach;
    }
    return std::max(0.0f, profile.melee_range);
}

const CombatSpellRule* find_enabled_rule(const CombatProfile& profile, std::string_view name) {
    for (const auto& rule : profile.rules) {
        if (rule.enabled && rule.name == name) return &rule;
    }
    return nullptr;
}

} // namespace

void CombatEngine::set_profile(CombatProfile profile) {
    profile_ = std::move(profile);
    last_rule_used_ms_.clear();
}

void CombatEngine::start(std::string_view reason) {
    if (state_ == CombatState::EmergencyStop) {
        append_action(last_tick_ms_, profile_.dry_run, "safety",
                      "Cannot start while EmergencyStop is latched; call reset_emergency_stop first",
                      nullptr);
        return;
    }
    running_ = true;
    user_paused_ = false;
    auto_manual_paused_ = false;
    movement_.clear_manual_override();
    if (state_ == CombatState::Paused) {
        transition_to(CombatState::Idle, last_tick_ms_, reason, nullptr);
    } else {
        append_action(last_tick_ms_, profile_.dry_run, "control",
                      std::string(reason), nullptr);
    }
    idle_reason_ = "Waiting for next tick";
}

void CombatEngine::stop(ICombatActions* actions, std::string_view reason) {
    running_ = false;
    user_paused_ = false;
    auto_manual_paused_ = false;
    engaged_target_id_ = 0;
    engaged_target_name_.clear();
    engaged_target_hp_pct_ = 0;
    engaged_target_distance_ = 0.0f;
    pet_attack_target_id_ = 0;
    clear_pull_runtime(false);
    if (actions) {
        stop_offensive_actions(nullptr, *actions, reason);
        movement_.force_stop(reason, *actions, profile_.dry_run, nullptr);
    } else {
        auto_attack_commanded_ = false;
    }
    if (state_ != CombatState::Dead && state_ != CombatState::EmergencyStop) {
        transition_to(CombatState::Idle, last_tick_ms_, reason, actions);
    } else {
        append_action(last_tick_ms_, profile_.dry_run, "control", std::string(reason), actions);
    }
    idle_reason_ = std::string(reason);
}

void CombatEngine::pause(ICombatActions* actions, std::string_view reason) {
    if (state_ == CombatState::EmergencyStop || state_ == CombatState::Dead) {
        return;
    }
    user_paused_ = true;
    auto_manual_paused_ = false;
    if (actions) {
        stop_offensive_actions(nullptr, *actions, reason);
        movement_.force_stop(reason, *actions, profile_.dry_run, nullptr);
    } else {
        auto_attack_commanded_ = false;
    }
    transition_to(CombatState::Paused, last_tick_ms_, reason, actions);
}

void CombatEngine::resume(std::string_view reason) {
    if (state_ == CombatState::EmergencyStop) {
        append_action(last_tick_ms_, profile_.dry_run, "safety",
                      "Cannot resume while EmergencyStop is latched; reset E-Stop first",
                      nullptr);
        return;
    }
    user_paused_ = false;
    auto_manual_paused_ = false;
    movement_.clear_manual_override();
    if (state_ == CombatState::Paused) {
        transition_to(CombatState::Idle, last_tick_ms_, reason, nullptr);
    }
    idle_reason_ = running_ ? "Resumed" : "Controller stopped";
}

void CombatEngine::emergency_stop(ICombatActions& actions, std::string_view reason) {
    running_ = false;
    user_paused_ = false;
    auto_manual_paused_ = false;
    engaged_target_id_ = 0;
    engaged_target_name_.clear();
    engaged_target_hp_pct_ = 0;
    engaged_target_distance_ = 0.0f;
    pet_attack_target_id_ = 0;
    clear_pull_runtime(false);

    if (!profile_.dry_run) {
        actions.stop_cast();
        actions.set_auto_attack(false);
        actions.pet_back();
    } else {
        actions.log_message("safety", "[DRY-RUN] emergency_stop: stop_cast + auto_attack(false) + pet_back");
    }
    auto_attack_commanded_ = false;
    movement_.force_stop(reason, actions, profile_.dry_run, nullptr, true);
    transition_to(CombatState::EmergencyStop, last_tick_ms_, reason, &actions);
    idle_reason_ = "Emergency stop latched";
}

bool CombatEngine::reset_emergency_stop(std::string_view reason) {
    if (state_ != CombatState::EmergencyStop) {
        return false;
    }
    running_ = false;
    user_paused_ = false;
    auto_manual_paused_ = false;
    movement_.clear_manual_override();
    transition_to(CombatState::Idle, last_tick_ms_, reason, nullptr);
    idle_reason_ = "Emergency stop cleared (stopped)";
    return true;
}

void CombatEngine::set_dry_run(bool dry_run) {
    profile_.dry_run = dry_run;
    append_action(last_tick_ms_, dry_run, "config",
                  dry_run ? "Dry-run simulation enabled" : "Dry-run simulation disabled", nullptr);
}

void CombatEngine::set_auto_loadout(bool auto_loadout) {
    profile_.auto_loadout = auto_loadout;
    append_action(last_tick_ms_, profile_.dry_run, "config",
                  auto_loadout ? "Automatic loadout overwrite enabled"
                               : "Automatic loadout overwrite disabled (manual gems protected)",
                  nullptr);
}

void CombatEngine::set_movement_mode(MovementMode mode) {
    profile_.movement_mode = mode;
    append_action(last_tick_ms_, profile_.dry_run, "config",
                  "Movement mode set to " + std::string(movement_mode_name(mode)), nullptr);
}

void CombatEngine::set_assist_target(std::string assist_target) {
    profile_.assist_target = std::move(assist_target);
    append_action(last_tick_ms_, profile_.dry_run, "config",
                  "Assist target set to '" + profile_.assist_target + "'", nullptr);
}

void CombatEngine::set_follow_target(std::string follow_target) {
    profile_.follow_target = std::move(follow_target);
    // Following is an out-of-combat instruction, not a combat movement mode.
    // Switching movement_mode here is what silently turned every follower into
    // Follow (the group profile carries a follow target for each character), and
    // Follow never issues a melee stick: the melee stood at follow distance while
    // the tank fought. movement_mode stays as configured; /follow still sets it
    // explicitly when someone asks for it.
    append_action(last_tick_ms_, profile_.dry_run, "config",
                  "Follow target set to '" + profile_.follow_target + "'", nullptr);
}

void CombatEngine::request_rememorize() {
    rememorize_requested_ = true;
    append_action(last_tick_ms_, profile_.dry_run, "spells",
                  "Requested rememorize check", nullptr);
}

void CombatEngine::clear_logs() {
    transitions_.clear();
    actions_.clear();
    failed_memorizations_.clear();
    pending_memo_checks_.clear();
}

void CombatEngine::record_memo_failure(std::string msg) {
    if (msg.empty()) return;
    for (const auto& existing : failed_memorizations_) {
        if (existing == msg) return;
    }
    if (failed_memorizations_.size() >= 16) failed_memorizations_.pop_front();
    failed_memorizations_.push_back(std::move(msg));
}

void CombatEngine::check_pending_memorizations(const CombatSnapshot& snapshot, ICombatActions& actions) {
    // Clear stale failure entries for gems that now match their desired spell.
    if (!failed_memorizations_.empty()) {
        for (const auto& slot : last_audit_.slots) {
            if (slot.status == GemSyncKind::Match) {
                const std::string prefix = "Gem " + std::to_string(slot.gem_index + 1) + ":";
                std::erase_if(failed_memorizations_, [&](const std::string& msg) {
                    return msg.rfind(prefix, 0) == 0;
                });
            }
        }
    }
    if (pending_memo_checks_.empty()) return;
    std::vector<PendingMemoCheck> still_pending;
    for (const auto& chk : pending_memo_checks_) {
        bool memorized = false;
        for (const auto& g : snapshot.gems) {
            if (g.gem_index == chk.gem_index && g.spell_id == chk.spell_id && g.spell_id != 0) {
                memorized = true;
                break;
            }
        }
        if (memorized) continue;
        if (!snapshot.memorizing && snapshot.now_ms >= chk.started_ms &&
            (snapshot.now_ms - chk.started_ms) >= 1500ULL) {
            std::string msg = "Gem " + std::to_string(chk.gem_index + 1) + ": " + chk.spell_name +
                              " did not memorize (interrupted or rejected by server)";
            record_memo_failure(msg);
            append_action(snapshot.now_ms, false, "spells", "Memorization failed: " + msg, &actions);
            continue;
        }
        still_pending.push_back(chk);
    }
    pending_memo_checks_ = std::move(still_pending);
}

void CombatEngine::on_zone_change(ICombatActions* actions, std::string_view new_zone) {
    zone_short_ = std::string(new_zone);
    engaged_target_id_ = 0;
    engaged_target_name_.clear();
    engaged_target_hp_pct_ = 0;
    engaged_target_distance_ = 0.0f;
    pet_attack_target_id_ = 0;
    assist_target_id_ = 0;
    assist_target_name_.clear();
    mezzed_until_ms_.clear();
    clear_pull_runtime(true);
    if (actions) {
        stop_offensive_actions(nullptr, *actions, "Zone change");
        movement_.force_stop("Zone change", *actions, profile_.dry_run, nullptr);
    }
    if (state_ != CombatState::EmergencyStop && state_ != CombatState::Paused) {
        transition_to(CombatState::Idle, last_tick_ms_, "Zone changed to " + zone_short_, actions);
    }
}

void CombatEngine::transition_to(CombatState next,
                                 std::uint64_t now_ms,
                                 std::string_view reason,
                                 ICombatActions* actions) {
    const CombatState prev = state_;
    if (prev == next && reason == transition_reason_) {
        return;
    }
    state_ = next;
    transition_reason_ = std::string(reason);
    if (prev == next) {
        return;
    }

    TransitionLogEntry entry;
    entry.timestamp_ms = now_ms;
    entry.from_state = prev;
    entry.to_state = next;
    entry.reason = transition_reason_;
    transitions_.push_back(entry);
    while (transitions_.size() > kMaxLogEntries) {
        transitions_.pop_front();
    }

    const std::string msg = std::string(combat_state_name(prev)) + " -> " +
                            std::string(combat_state_name(next)) + ": " + transition_reason_;
    append_action(now_ms, profile_.dry_run, "state", msg, actions);
}

void CombatEngine::append_action(std::uint64_t now_ms,
                                 bool dry_run,
                                 std::string_view category,
                                 std::string detail,
                                 ICombatActions* actions) {
    last_action_ = detail;
    ++action_serial_;
    ActionLogEntry entry;
    entry.timestamp_ms = now_ms;
    entry.dry_run = dry_run;
    entry.category = std::string(category);
    entry.detail = detail;
    actions_.push_back(std::move(entry));
    while (actions_.size() > kMaxLogEntries) {
        actions_.pop_front();
    }
    if (diagnostics_) {
        // The action's own text goes in `reason`: that is the sentence the player
        // needs ("Cast Sparky (gem 3)"), while `action` stays the stable category
        // the log can be filtered by.
        diagnostics_->emit(diagnostic_module_for_category(category),
                           DiagnosticSeverity::Info,
                           category,
                           engaged_target_name_,
                           !dry_run,
                           dry_run ? ("DryRun " + detail) : detail,
                           combat_state_name(state_),
                           now_ms);
    }
    if (actions) {
        actions->log_message(category, dry_run ? ("[DRY-RUN] " + detail) : detail);
    }
}

void CombatEngine::stop_offensive_actions(const CombatSnapshot* snapshot,
                                          ICombatActions& actions,
                                          std::string_view reason) {
    const bool attack_on = (snapshot && snapshot->auto_attack_on) || auto_attack_commanded_;
    if (attack_on) {
        if (!profile_.dry_run) {
            actions.set_auto_attack(false);
        } else {
            actions.log_message("combat", "[DRY-RUN] set_auto_attack(false): " + std::string(reason));
        }
    }
    auto_attack_commanded_ = false;
    if (pet_attack_target_id_ != 0) {
        if (!profile_.dry_run) {
            actions.pet_back();
        } else {
            actions.log_message("combat", "[DRY-RUN] pet_back: " + std::string(reason));
        }
        pet_attack_target_id_ = 0;
    }
}

const SpawnSnapshot* CombatEngine::find_spawn_by_id(const CombatSnapshot& snapshot,
                                                    std::uint32_t id) const {
    if (id == 0) {
        return nullptr;
    }
    if (snapshot.me.id == id) {
        return &snapshot.me;
    }
    if (snapshot.has_target && snapshot.target.id == id) {
        return &snapshot.target;
    }
    for (const auto& s : snapshot.spawns) {
        if (s.id == id) {
            return &s;
        }
    }
    return nullptr;
}

const SpawnSnapshot* CombatEngine::resolve_assist_spawn(const CombatSnapshot& snapshot,
                                                        std::string& resolved_name) const {
    resolved_name.clear();
    const std::string key = to_lower_copy(profile_.assist_target);
    if (key.empty()) {
        return nullptr;
    }

    auto find_member_spawn = [&](const GroupMemberSnapshot& m) -> const SpawnSnapshot* {
        if (m.offline || !m.in_zone || m.spawn_id == 0) {
            return nullptr;
        }
        return find_spawn_by_id(snapshot, m.spawn_id);
    };

    if (key == "main_assist" || key == "assist") {
        for (const auto& m : snapshot.group_members) {
            if (m.main_assist) {
                resolved_name = m.name;
                return find_member_spawn(m);
            }
        }
    }
    if (key == "group_tank" || key == "main_tank" || key == "tank") {
        for (const auto& m : snapshot.group_members) {
            if (m.main_tank) {
                resolved_name = m.name;
                return find_member_spawn(m);
            }
        }
    }
    if (key == "group_leader" || key == "leader") {
        for (const auto& m : snapshot.group_members) {
            if (m.is_leader) {
                resolved_name = m.name;
                return find_member_spawn(m);
            }
        }
    }

    for (const auto& m : snapshot.group_members) {
        if (iequals(m.name, profile_.assist_target)) {
            resolved_name = m.name;
            return find_member_spawn(m);
        }
    }
    for (const auto& s : snapshot.spawns) {
        if (iequals(s.name, profile_.assist_target) && !s.is_corpse && !s.dead) {
            resolved_name = s.name;
            return &s;
        }
    }
    resolved_name = profile_.assist_target;
    return nullptr;
}

const SpawnSnapshot* CombatEngine::resolve_follow_spawn(const CombatSnapshot& snapshot) const {
    const std::string key = to_lower_copy(profile_.follow_target);
    if (key.empty()) {
        return nullptr;
    }
    if (key == "assist") {
        std::string tmp;
        return resolve_assist_spawn(snapshot, tmp);
    }
    if (key == "group_leader" || key == "leader") {
        for (const auto& m : snapshot.group_members) {
            if (m.is_leader && !m.offline && m.in_zone && m.spawn_id != 0) {
                return find_spawn_by_id(snapshot, m.spawn_id);
            }
        }
    }
    if (key == "main_tank" || key == "group_tank" || key == "tank") {
        for (const auto& m : snapshot.group_members) {
            if (m.main_tank && !m.offline && m.in_zone && m.spawn_id != 0) {
                return find_spawn_by_id(snapshot, m.spawn_id);
            }
        }
    }
    for (const auto& m : snapshot.group_members) {
        if (iequals(m.name, profile_.follow_target) && !m.offline && m.in_zone && m.spawn_id != 0) {
            return find_spawn_by_id(snapshot, m.spawn_id);
        }
    }
    for (const auto& s : snapshot.spawns) {
        if (iequals(s.name, profile_.follow_target) && !s.dead && !s.is_corpse) {
            return &s;
        }
    }
    return nullptr;
}

bool CombatEngine::is_valid_hostile(const CombatSnapshot& snapshot,
                                    const SpawnSnapshot& s,
                                    std::string& reason) const {
    if (s.id == 0) {
        reason = "Invalid spawn ID";
        return false;
    }
    if (s.id == snapshot.me.id) {
        reason = "Target is self";
        return false;
    }
    if (snapshot.has_pet && s.id == snapshot.pet_id) {
        reason = "Target is own pet";
        return false;
    }
    if (s.dead || s.is_corpse || s.hp_pct == 0) {
        reason = "Target is dead or corpse";
        return false;
    }
    if (!s.targetable) {
        reason = "Target is untargetable";
        return false;
    }
    if (!s.is_npc) {
        reason = "Target is not an NPC";
        return false;
    }
    if (s.is_pet || s.pet_owner_id != 0 || s.is_mercenary) {
        reason = "Target is a player pet/mercenary";
        return false;
    }
    const float dist = snapshot.me.position.distance_2d(s.position);
    if (dist > profile_.disengage_distance) {
        reason = "Target exceeded disengage distance";
        return false;
    }
    return true;
}

const SpawnSnapshot* CombatEngine::resolve_hostile_target(const CombatSnapshot& snapshot,
                                                          const SpawnSnapshot* assist_spawn,
                                                          std::string& reject_reason) const {
    reject_reason.clear();

    // If we already have an engaged target, validate it first.
    if (engaged_target_id_ != 0) {
        const SpawnSnapshot* current = find_spawn_by_id(snapshot, engaged_target_id_);
        if (!current) {
            reject_reason = "Engaged target disappeared";
            return nullptr;
        }
        std::string reason;
        if (!is_valid_hostile(snapshot, *current, reason)) {
            reject_reason = reason;
            return nullptr;
        }
        return current;
    }

    // Assist target takes priority if configured.
    if (!profile_.assist_target.empty()) {
        if (!assist_spawn || assist_spawn->id == 0) {
            reject_reason = "Assist target unavailable";
            return nullptr;
        }
        if (snapshot.has_assist_target && snapshot.assist_target_id != 0) {
            const SpawnSnapshot* assisted_mob = find_spawn_by_id(snapshot, snapshot.assist_target_id);
            if (!assisted_mob) {
                reject_reason = "Assisted target not in spawn table";
                return nullptr;
            }
            std::string reason;
            if (!is_valid_hostile(snapshot, *assisted_mob, reason)) {
                reject_reason = reason;
                return nullptr;
            }
            const float dist = snapshot.me.position.distance_2d(assisted_mob->position);
            if (dist > profile_.max_engage_distance) {
                reject_reason = "Assisted target out of engage distance";
                return nullptr;
            }
            // No engage-HP gate here. The assist source named this spawn, and a
            // fresh pull is always at 100% HP, so gating on hp_pct <= 99 made the
            // assist path reject every undamaged mob forever (observed: followers
            // sat in "Assisting <MA>" and never engaged). engage_at_hp_pct stays
            // available for profiles/UI but must not veto an assisted target.
            return assisted_mob;
        }
        // Neither source named a spawn this zone holds: the adapter validates
        // both candidates before setting has_assist_target, so say which ids were
        // offered. A stale group main-assist id then cannot look like "the peer
        // published nothing" the next time this is read from a log.
        reject_reason = "Waiting for assist target '" + profile_.assist_target +
                        "' (group MA id " + std::to_string(snapshot.assist_group_target_id) +
                        ", peer target " + std::to_string(snapshot.assist_peer_target_id) + ")";
        return nullptr;
    }

    // Solo/explicit user target mode: require explicit allowed target or player's current valid NPC target.
    if (snapshot.has_target && snapshot.target.id != 0) {
        std::string reason;
        if (!is_valid_hostile(snapshot, snapshot.target, reason)) {
            reject_reason = reason;
            return nullptr;
        }
        if (!snapshot.allowed_to_attack_target && !snapshot.in_combat &&
            snapshot.pet_id == 0) {
            reject_reason = "Target not flagged hostile/engaged";
            return nullptr;
        }
        const float dist = snapshot.me.position.distance_2d(snapshot.target.position);
        if (dist > profile_.max_engage_distance) {
            reject_reason = "Target beyond max engage distance";
            return nullptr;
        }
        return &snapshot.target;
    }

    reject_reason = "No hostile target";
    return nullptr;
}

std::string CombatEngine::compute_idle_reason(const CombatSnapshot& snapshot,
                                              const SpawnSnapshot* assist_spawn,
                                              std::string_view target_reject_reason) const {
    if (!running_) {
        return "Controller stopped";
    }
    if (!profile_.enabled) {
        return "Profile disabled";
    }
    if (!snapshot.in_zone) {
        return "Waiting for character to enter zone";
    }
    if (!profile_.assist_target.empty() && !assist_spawn) {
        return "Assist target '" + profile_.assist_target + "' not in zone/range";
    }
    if (!target_reject_reason.empty()) {
        return std::string(target_reject_reason);
    }
    return "Waiting for target";
}

void CombatEngine::report_idle_diagnostic(std::uint64_t action_serial_before, std::uint64_t now_ms) {
    if (diagnostics_ == nullptr || action_serial_ != action_serial_before) {
        return;
    }
    diagnostics_->emit(DiagnosticModule::Engine,
                       DiagnosticSeverity::Info,
                       "Idle",
                       engaged_target_name_,
                       true,
                       idle_reason_,
                       combat_state_name(state_),
                       now_ms);
}

bool CombatEngine::try_support_action(const CombatSnapshot& snapshot, ICombatActions& actions) {
    if (snapshot.me.dead) {
        return false;
    }
    // Buffs stay with the loadout/rule path: this pass answers "who needs a heal,
    // a rez, a cure or a pet heal right now".
    const SupportSettings settings = support_settings_for_profile(profile_);
    const std::optional<SupportDecision> decision = choose_support_action(snapshot, settings, {});
    if (!decision.has_value() || decision->spell_spec.empty()) {
        return false;
    }

    const std::string rule_name(support_rule_name(decision->kind));
    const CombatSpellRule* rule = rule_name.empty() ? nullptr : find_enabled_rule(profile_, rule_name);
    std::uint64_t last_used_ms = 0;
    if (!rule_name.empty()) {
        if (const auto it = last_rule_used_ms_.find(rule_name); it != last_rule_used_ms_.end()) {
            last_used_ms = it->second;
        }
    }

    const CastReadiness readiness = evaluate_cast_readiness(
        snapshot, decision->spell_spec, 0, last_used_ms, rule != nullptr ? rule->cooldown_ms : 0);
    if (!readiness.castable) {
        // Say why once (the sink folds repeats) and let the damage rotation have
        // the tick: a healer whose heal is not memorized still fights.
        if (diagnostics_ != nullptr) {
            diagnostics_->emit(DiagnosticModule::Healing, DiagnosticSeverity::Warning,
                               support_action_kind_name(decision->kind), decision->target_name, false,
                               readiness.reason, combat_state_name(state_), snapshot.now_ms);
        }
        return false;
    }

    if (decision->target_spawn_id != 0 &&
        (!snapshot.has_target || snapshot.target.id != decision->target_spawn_id)) {
        if (!profile_.dry_run) {
            actions.set_target(decision->target_spawn_id);
        }
    }
    bool ok = true;
    if (!profile_.dry_run) {
        ok = actions.cast_gem(readiness.gem_index);
    }
    if (!ok) {
        return false;
    }

    if (!rule_name.empty()) {
        last_rule_used_ms_[rule_name] = snapshot.now_ms;
    }
    last_cast_ = std::string(support_action_kind_name(decision->kind)) + ": " + decision->spell_spec;
    append_action(snapshot.now_ms, profile_.dry_run, support_category(decision->kind),
                  std::string(support_action_kind_name(decision->kind)) + " -> " +
                      (decision->target_name.empty() ? snapshot.character_name : decision->target_name) + " (" +
                      decision->spell_spec + ")",
                  &actions);
    return true;
}

bool CombatEngine::try_pet_summon(const CombatSnapshot& snapshot, ICombatActions& actions) {
    if (!profile_.allow_pet_attack || snapshot.has_pet || snapshot.pet_id != 0 ||
        snapshot.me.dead || snapshot.stunned || snapshot.casting ||
        snapshot.memorizing || snapshot.in_combat) {
        return false;
    }

    const CombatSpellRule* rule = find_enabled_rule(profile_, "PetSummon");
    std::string spec;
    int preferred_gem = 8;
    std::uint64_t cooldown_ms = 5000;
    if (rule) {
        spec = rule->spell_name;
        preferred_gem = rule->preferred_gem > 0 ? rule->preferred_gem : 8;
        cooldown_ms = rule->cooldown_ms > 0 ? rule->cooldown_ms : 5000;
    } else if (profile_.class_short == "NEC") {
        spec = "Dark Assassin|Lost Soul|Child of Bertoxxulous|Servant of Bones|Emissary of Thule|Minion of Shadows|Cackling Bones|Animate Dead";
        preferred_gem = std::max(1, std::min(8, snapshot.usable_gems));
    } else if (profile_.class_short == "MAG") {
        spec = "Child of Fire|Child of Water|Child of Earth|Child of Wind|Servant of Marr|Greater Vocaration: Fire|Greater Vocaration: Water|Greater Vocaration: Earth|Vocarate: Fire|Elementalkin: Fire";
        preferred_gem = std::max(1, std::min(6, snapshot.usable_gems));
    } else {
        return false;
    }

    std::uint64_t last_used = 0;
    if (const auto it = last_rule_used_ms_.find("PetSummon"); it != last_rule_used_ms_.end()) {
        last_used = it->second;
    }
    const CastReadiness readiness = evaluate_cast_readiness(snapshot, spec, 0, last_used, cooldown_ms);
    if (readiness.castable) {
        if (snapshot.sitting && !profile_.dry_run) {
            actions.set_stand_state(true);
        }
        bool ok = true;
        if (!profile_.dry_run) {
            ok = actions.cast_gem(readiness.gem_index);
        }
        if (ok) {
            last_rule_used_ms_["PetSummon"] = snapshot.now_ms;
            last_cast_ = "Pet summon";
            append_action(snapshot.now_ms, profile_.dry_run, "pet", "Summoning pet (" + spec + ")", &actions);
            return true;
        }
        return false;
    }

    // If no pet spell is currently memorized, memorize the best known pet spell into the target gem.
    if (!profile_.rememorize_missing || snapshot.usable_gems <= 0) return false;
    constexpr std::uint64_t kMemoCooldownMs = 15000;
    if (last_used != 0 && snapshot.now_ms >= last_used && (snapshot.now_ms - last_used) < kMemoCooldownMs) {
        return false;
    }
    if (const KnownSpellInfo* known = resolve_known_spell(snapshot, spec)) {
        const int gem_idx = std::clamp(preferred_gem - 1, 0, snapshot.usable_gems - 1);
        movement_.force_stop("Memorizing pet spell", actions, profile_.dry_run, nullptr);
        if (!snapshot.sitting && !profile_.dry_run) {
            actions.set_stand_state(false);
        }
        bool ok = true;
        if (!profile_.dry_run) {
            ok = actions.memorize_gem(known->book_slot, gem_idx);
        }
        if (ok) {
            last_rule_used_ms_["PetSummon"] = snapshot.now_ms;
            append_action(snapshot.now_ms, profile_.dry_run, "pet",
                          "Memorizing pet spell " + known->spell_name + " into Gem " + std::to_string(gem_idx + 1),
                          &actions);
            return true;
        }
    }
    return false;
}

bool CombatEngine::try_pet_haste(const CombatSnapshot& snapshot, ICombatActions& actions) {
    if (!snapshot.has_pet || snapshot.pet_id == 0 ||
        snapshot.me.dead || snapshot.stunned || snapshot.casting ||
        snapshot.memorizing || snapshot.mana_pct < 15) {
        return false;
    }

    // Verify pet spawn is alive and within casting range (100u).
    const SpawnSnapshot* pet_spawn = nullptr;
    for (const auto& sp : snapshot.spawns) {
        if (sp.id == snapshot.pet_id) {
            pet_spawn = &sp;
            break;
        }
    }
    if (!pet_spawn || pet_spawn->dead || pet_spawn->is_corpse) return false;
    if (snapshot.me.position.distance_2d(pet_spawn->position) > 100.0f) return false;

    const std::string& cls = !profile_.class_short.empty() ? profile_.class_short : snapshot.class_short;
    const CombatSpellRule* rule = find_enabled_rule(profile_, "PetHaste");
    std::string spec;
    int preferred_gem = 7;
    if (rule && !rule->spell_name.empty()) {
        spec = rule->spell_name;
        if (rule->preferred_gem > 0) preferred_gem = rule->preferred_gem;
    } else if (cls == "MAG") {
        spec = "Elemental Fury|Burnout VI|Burnout V|Ancient: Burnout Blaze|Burnout IV|Burnout III|Burnout II|Burnout";
        preferred_gem = 3;
    } else if (cls == "NEC") {
        spec = "Glyph of Darkness|Rune of Death|Augmentation of Death|Augment Death|Intensify Death|Focus Death";
        preferred_gem = 7;
    } else if (cls == "BST") {
        spec = "Ferocity of Irionu|Empathic Fury|Growl of the Panther|Growl of the Beast|Ferocity|Arag`s Celerity|Arag's Celerity|Growl of the Leopard|Sha's Ferocity|Omakin's Alacrity";
        preferred_gem = 7;
    } else if (cls == "ENC") {
        spec = "Vallon's Quickening|Speed of Vallon|Hastening of Salik|Visions of Grandeur|Speed of the Brood|Wonderous Rapidity|Aanya's Quickening|Swift Like the Wind|Celerity|Alacrity|Quickness";
        preferred_gem = 7;
    } else if (cls == "SHM") {
        spec = "Talisman of Celerity|Swift Like the Wind|Celerity|Alacrity|Quickness";
        preferred_gem = 7;
    } else if (cls == "SHD") {
        spec = "Augmentation of Death|Augment Death|Strengthen Death";
        preferred_gem = 7;
    } else {
        return false;
    }

    // Check if pet already has any active haste buff from this class's haste list (or common haste buffs).
    for (const auto& b : snapshot.pet_buffs) {
        if (spell_name_matches(b.spell_name, spec)) return false;
        std::string low = b.spell_name;
        for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (low.find("burnout") != std::string::npos ||
            low.find("elemental fury") != std::string::npos ||
            low.find("glyph of darkness") != std::string::npos ||
            low.find("rune of death") != std::string::npos ||
            low.find("augment") != std::string::npos ||
            low.find("intensify death") != std::string::npos ||
            low.find("focus death") != std::string::npos ||
            low.find("strengthen death") != std::string::npos ||
            low.find("ferocity") != std::string::npos ||
            low.find("empathic fury") != std::string::npos ||
            low.find("growl of") != std::string::npos ||
            low.find("celerity") != std::string::npos ||
            low.find("alacrity") != std::string::npos ||
            low.find("quickness") != std::string::npos ||
            low.find("quickening") != std::string::npos ||
            low.find("hastening") != std::string::npos ||
            low.find("speed of") != std::string::npos ||
            low.find("swift like") != std::string::npos ||
            low.find("wonderous rapidity") != std::string::npos ||
            low.find("visions of grandeur") != std::string::npos) {
            return false;
        }
    }

    constexpr std::uint64_t kPetHasteCooldownMs = 10000;
    std::uint64_t last_used = 0;
    if (const auto it = last_rule_used_ms_.find("AutoPetHaste"); it != last_rule_used_ms_.end()) {
        last_used = it->second;
    }

    const CastReadiness readiness = evaluate_cast_readiness(snapshot, spec, 15, last_used, kPetHasteCooldownMs);
    if (readiness.castable) {
        if (snapshot.sitting && !profile_.dry_run) {
            actions.set_stand_state(true);
        }
        if (!snapshot.has_target || snapshot.target.id != snapshot.pet_id) {
            if (!profile_.dry_run) {
                actions.set_target(snapshot.pet_id);
            }
        }
        bool ok = true;
        if (!profile_.dry_run) {
            ok = actions.cast_gem(readiness.gem_index);
        }
        if (ok) {
            std::string cast_name = "Pet Haste";
            if (readiness.gem_index >= 0 && static_cast<std::size_t>(readiness.gem_index) < snapshot.gems.size() &&
                !snapshot.gems[static_cast<std::size_t>(readiness.gem_index)].spell_name.empty()) {
                cast_name = snapshot.gems[static_cast<std::size_t>(readiness.gem_index)].spell_name;
            }
            last_rule_used_ms_["AutoPetHaste"] = snapshot.now_ms;
            last_cast_ = "Pet haste: " + cast_name;
            append_action(snapshot.now_ms, profile_.dry_run, "pet",
                          "Hasting pet " + pet_spawn->name + " (" + cast_name + ")", &actions);
            return true;
        }
        return false;
    }

    // Out of combat: if the best pet haste spell is not memorized yet, memorize it automatically.
    if (snapshot.in_combat || !profile_.rememorize_missing || snapshot.usable_gems <= 0) return false;
    constexpr std::uint64_t kMemoCooldownMs = 15000;
    if (last_used != 0 && snapshot.now_ms >= last_used && (snapshot.now_ms - last_used) < kMemoCooldownMs) {
        return false;
    }
    if (const KnownSpellInfo* known = resolve_known_spell(snapshot, spec)) {
        const int gem_idx = std::clamp(preferred_gem - 1, 0, snapshot.usable_gems - 1);
        movement_.force_stop("Memorizing pet haste", actions, profile_.dry_run, nullptr);
        if (!snapshot.sitting && !profile_.dry_run) {
            actions.set_stand_state(false);
            return true; // sit first; next tick memorizes cleanly
        }
        bool ok = true;
        if (!profile_.dry_run) {
            ok = actions.memorize_gem(known->book_slot, gem_idx);
        }
        if (ok) {
            last_rule_used_ms_["AutoPetHaste"] = snapshot.now_ms;
            append_action(snapshot.now_ms, profile_.dry_run, "pet",
                          "Memorizing pet haste " + known->spell_name + " into Gem " + std::to_string(gem_idx + 1),
                          &actions);
            return true;
        }
    }
    return false;
}

bool CombatEngine::try_crowd_control(const CombatSnapshot& snapshot,
                                       std::uint32_t main_target_id,
                                       ICombatActions& actions) {
    const CombatSpellRule* rule = find_enabled_rule(profile_, "MezAdd");
    if (!rule && profile_.class_short != "ENC") return false;
    if (snapshot.me.dead || snapshot.stunned || snapshot.casting || snapshot.memorizing) {
        return false;
    }
    if (snapshot.xtarget_haters.empty()) return false;

    const std::string spec =
        rule ? rule->spell_name : "Euphoria|Bliss|Apathy|Glamour of Kintaz|Entrance|Mesmerize";
    const std::uint64_t cooldown_ms = (rule && rule->cooldown_ms > 0) ? rule->cooldown_ms : 2000;
    const float max_range = (rule && rule->max_range > 0.0f) ? rule->max_range : 180.0f;

    std::uint64_t last_used = 0;
    if (const auto it = last_rule_used_ms_.find("MezAdd"); it != last_rule_used_ms_.end()) {
        last_used = it->second;
    }

    for (auto it = mezzed_until_ms_.begin(); it != mezzed_until_ms_.end();) {
        if (snapshot.now_ms >= it->second) it = mezzed_until_ms_.erase(it);
        else ++it;
    }

    for (std::uint32_t sid : snapshot.xtarget_haters) {
        if (sid == 0 || sid == main_target_id) continue;
        if (mezzed_until_ms_.contains(sid)) continue;
        const SpawnSnapshot* add = find_spawn_by_id(snapshot, sid);
        if (!add || !add->is_npc || add->is_corpse || add->dead || add->is_pet ||
            add->is_mercenary || add->pet_owner_id != 0) {
            continue;
        }
        if (snapshot.me.position.distance_2d(add->position) > max_range) continue;

        CombatSnapshot check_snap = snapshot;
        check_snap.has_target = true;
        check_snap.target = *add;
        const CastReadiness readiness = evaluate_cast_readiness(check_snap, spec, 0, last_used, cooldown_ms);
        if (!readiness.castable) continue;

        if (snapshot.sitting && !profile_.dry_run) {
            actions.set_stand_state(true);
        }
        if (!snapshot.has_target || snapshot.target.id != sid) {
            if (!profile_.dry_run) {
                actions.set_target(sid);
            }
        }
        bool ok = true;
        if (!profile_.dry_run) {
            ok = actions.cast_gem(readiness.gem_index);
        }
        if (ok) {
            mezzed_until_ms_[sid] = snapshot.now_ms + 30000;
            last_rule_used_ms_["MezAdd"] = snapshot.now_ms;
            last_cast_ = "Mez: " + add->name;
            append_action(snapshot.now_ms, profile_.dry_run, "cast", "Mez add -> " + add->name, &actions);
            return true;
        }
        return false;
    }
    return false;
}

void CombatEngine::tick(const CombatSnapshot& snapshot, ICombatActions& actions) {
    last_tick_ms_ = snapshot.now_ms;
    // The guard runs on every return path below, so an idle tick is recorded once
    // instead of the engine having to remember to log it in each branch.
    struct IdleGuard {
        CombatEngine& engine;
        std::uint64_t serial;
        std::uint64_t now_ms;
        ~IdleGuard() { engine.report_idle_diagnostic(serial, now_ms); }
    } idle_guard{*this, action_serial_, snapshot.now_ms};
    if (!snapshot.character_name.empty()) {
        character_name_ = snapshot.character_name;
    }
    if (!snapshot.class_short.empty()) {
        class_short_ = snapshot.class_short;
    }
    if (!snapshot.server_name.empty()) {
        server_name_ = snapshot.server_name;
    }
    if (!snapshot.zone_short.empty()) {
        zone_short_ = snapshot.zone_short;
    }

    last_audit_ = audit_loadout(snapshot, profile_);
    check_pending_memorizations(snapshot, actions);
    last_audit_.failed_memorizations.assign(failed_memorizations_.begin(), failed_memorizations_.end());

    std::string assist_name;
    const SpawnSnapshot* assist_spawn = resolve_assist_spawn(snapshot, assist_name);
    assist_target_id_ = assist_spawn ? assist_spawn->id : 0;
    assist_target_name_ = assist_name;
    const SpawnSnapshot* follow_spawn = resolve_follow_spawn(snapshot);

    // 1. EmergencyStop stays latched until explicitly reset.
    if (state_ == CombatState::EmergencyStop) {
        stop_offensive_actions(&snapshot, actions, "Emergency stop active");
        movement_.force_stop("Emergency stop active", actions, profile_.dry_run, &snapshot);
        idle_reason_ = "Emergency stop latched";
        return;
    }

    // 2. Dead state overrides everything except EmergencyStop.
    if (snapshot.in_zone && snapshot.me.dead) {
        clear_pull_runtime(false);
        engaged_target_id_ = 0;
        engaged_target_name_.clear();
        engaged_target_hp_pct_ = 0;
        engaged_target_distance_ = 0.0f;
        stop_offensive_actions(&snapshot, actions, "Character died");
        movement_.force_stop("Character died", actions, profile_.dry_run, &snapshot);
        if (state_ != CombatState::Dead) {
            transition_to(CombatState::Dead, snapshot.now_ms, "Character died", &actions);
        }
        idle_reason_ = "Character is dead";
        return;
    }
    if (state_ == CombatState::Dead && (!snapshot.me.dead || !snapshot.in_zone)) {
        engaged_target_id_ = 0;
        transition_to(CombatState::Idle, snapshot.now_ms, "Character revived", &actions);
    }

    // 3. Complete a pending Disengage transition cleanly on the following tick.
    if (state_ == CombatState::Disengage) {
        stop_offensive_actions(&snapshot, actions, "Disengaging");
        movement_.force_stop("Disengaged", actions, profile_.dry_run, &snapshot);
        engaged_target_id_ = 0;
        engaged_target_name_.clear();
        engaged_target_hp_pct_ = 0;
        engaged_target_distance_ = 0.0f;
        transition_to(CombatState::Idle, snapshot.now_ms, "Disengage complete", &actions);
    }

    // 4. Not running or disabled: keep movement & attacks off!
    if (!running_ || !profile_.enabled || !snapshot.in_zone) {
        if (engaged_target_id_ != 0) {
            engaged_target_id_ = 0;
            engaged_target_name_.clear();
        }
        stop_offensive_actions(&snapshot, actions, running_ ? "Disabled/not zoned" : "Stopped");
        movement_.force_stop(running_ ? "Disabled/not zoned" : "Controller stopped",
                             actions, profile_.dry_run, &snapshot);
        if (state_ != CombatState::Idle && state_ != CombatState::Paused) {
            transition_to(CombatState::Idle, snapshot.now_ms,
                          !running_ ? "Controller stopped" : "Waiting for zone/enable",
                          &actions);
        }
        idle_reason_ = compute_idle_reason(snapshot, assist_spawn, "");
        return;
    }

    // 5. Explicit user pause holds in Paused until resume()/start().
    if (user_paused_) {
        stop_offensive_actions(&snapshot, actions, "User paused");
        movement_.force_stop("User paused", actions, profile_.dry_run, &snapshot);
        if (state_ != CombatState::Paused) {
            transition_to(CombatState::Paused, snapshot.now_ms, "Paused by user", &actions);
        }
        idle_reason_ = "Paused by user";
        return;
    }

    // 6. Manual movement / back-away override handling.
    if (profile_.pause_on_manual_move &&
        (snapshot.manual_move_backward || snapshot.player_moving_manually)) {
        movement_.update(CombatState::Paused, snapshot, profile_, nullptr, assist_spawn, follow_spawn,
                         actions, profile_.dry_run);
        if (snapshot.manual_move_backward || auto_attack_commanded_ || snapshot.auto_attack_on) {
            stop_offensive_actions(&snapshot, actions, "Manual player back-away/movement");
        }
        auto_manual_paused_ = true;
        if (state_ != CombatState::Paused) {
            transition_to(CombatState::Paused, snapshot.now_ms,
                          snapshot.manual_move_backward ? "Player backed away manually"
                                                        : "Manual player movement override",
                          &actions);
        }
        idle_reason_ = "Manual movement override";
        return;
    }

    if (auto_manual_paused_) {
        if (movement_.manual_override_active(snapshot.now_ms)) {
            idle_reason_ = "Manual movement override hold";
            return;
        }
        auto_manual_paused_ = false;
        transition_to(CombatState::Idle, snapshot.now_ms, "Manual movement override expired", &actions);
        idle_reason_ = "Manual movement override expired";
        return;
    }

    // 7. Resolve active hostile target & detect target loss / death / disengage.
    std::string target_reject_reason;
    const SpawnSnapshot* hostile = nullptr;
    bool pull_handled_movement = false;
    if (pull_active_) {
        if (update_pulling(snapshot, actions, hostile, target_reject_reason, pull_handled_movement)) {
            return;
        }
    } else {
        hostile = resolve_hostile_target(snapshot, assist_spawn, target_reject_reason);
    }

    if (engaged_target_id_ != 0 && !hostile) {
        engaged_target_id_ = 0;
        engaged_target_name_.clear();
        engaged_target_hp_pct_ = 0;
        engaged_target_distance_ = 0.0f;
        stop_offensive_actions(&snapshot, actions, target_reject_reason);
        movement_.force_stop(target_reject_reason, actions, profile_.dry_run, &snapshot);
        transition_to(CombatState::Disengage, snapshot.now_ms,
                      target_reject_reason.empty() ? "Target lost" : target_reject_reason,
                      &actions);
        idle_reason_ = target_reject_reason;
        return;
    }

    if (hostile) {
        engaged_target_id_ = hostile->id;
        engaged_target_name_ = hostile->name;
        engaged_target_hp_pct_ = hostile->hp_pct;
        engaged_target_distance_ = snapshot.me.position.distance_2d(hostile->position);
    } else {
        engaged_target_id_ = 0;
        engaged_target_name_.clear();
        engaged_target_hp_pct_ = 0;
        engaged_target_distance_ = 0.0f;
    }

    // 8. Check Retreat condition (low HP while hostile/in combat).
    const bool under_threat = (hostile != nullptr) || snapshot.in_combat;
    if (profile_.retreat_hp_pct > 0 && under_threat &&
        snapshot.hp_pct <= profile_.retreat_hp_pct) {
        if (profile_.stop_cast_on_retreat && snapshot.casting) {
            if (!profile_.dry_run) {
                actions.stop_cast();
            } else {
                actions.log_message("safety", "[DRY-RUN] stop_cast on retreat");
            }
        }
        stop_offensive_actions(&snapshot, actions, "Retreating due to low HP");
        if (state_ != CombatState::Retreat) {
            transition_to(CombatState::Retreat, snapshot.now_ms,
                          "Low HP (" + std::to_string(snapshot.hp_pct) + "% <= " +
                              std::to_string(profile_.retreat_hp_pct) + "%)",
                          &actions);
        }
        movement_.update(CombatState::Retreat, snapshot, profile_, hostile, assist_spawn, follow_spawn,
                         actions, profile_.dry_run);
        idle_reason_.clear();
        return;
    }

    if (state_ == CombatState::Retreat) {
        const float dist = hostile ? snapshot.me.position.distance_2d(hostile->position) : profile_.disengage_distance;
        const bool recovered_hp = snapshot.hp_pct >= std::min(100, profile_.retreat_hp_pct + 12);
        const bool safe_dist = (!hostile) || (dist >= profile_.disengage_distance);
        if (recovered_hp || (safe_dist && !snapshot.in_combat)) {
            stop_offensive_actions(&snapshot, actions, "Retreat complete");
            movement_.force_stop("Retreat complete", actions, profile_.dry_run, &snapshot);
            transition_to(CombatState::Disengage, snapshot.now_ms, "Retreat threshold cleared", &actions);
            return;
        }
        movement_.update(CombatState::Retreat, snapshot, profile_, hostile, assist_spawn, follow_spawn,
                         actions, profile_.dry_run);
        return;
    }

    // 9. No active hostile -> Assist / OutOfCombat buffs + rememorize + optional Follow.
    if (!hostile) {
        stop_offensive_actions(&snapshot, actions, "No hostile target");

        const bool waiting_on_assist = (!profile_.assist_target.empty() && assist_spawn != nullptr);
        const CombatState target_ooc_state = waiting_on_assist ? CombatState::Assist : CombatState::Idle;
        if (state_ != target_ooc_state) {
            transition_to(target_ooc_state, snapshot.now_ms,
                          waiting_on_assist ? ("Assisting " + assist_name) : compute_idle_reason(snapshot, assist_spawn, target_reject_reason),
                          &actions);
        }

        // Handle rememorization only safely out of combat.
        const bool should_check_memo = rememorize_requested_ ||
                                       (profile_.rememorize_missing &&
                                        (last_audit_.any_missing || (profile_.auto_loadout && last_audit_.any_manual_conflict)) &&
                                        (last_rememorize_attempt_ms_ == 0 ||
                                         snapshot.now_ms - last_rememorize_attempt_ms_ >= 2000ULL));
        const bool leader_too_far_to_sit =
            (!rememorize_requested_ && !profile_.follow_target.empty() && follow_spawn && follow_spawn->id != 0 &&
             !follow_spawn->dead &&
             snapshot.me.position.distance_2d(follow_spawn->position) > profile_.follow_distance + 15.0f);
        if (should_check_memo && !leader_too_far_to_sit) {
            const RememorizePlan plan = plan_rememorize(snapshot, profile_, last_audit_, rememorize_requested_);
            const bool was_manual_req = rememorize_requested_;
            rememorize_requested_ = false;
            last_rememorize_attempt_ms_ = snapshot.now_ms;

            if (plan.allowed && !plan.slots_to_memorize.empty()) {
                movement_.force_stop("Memorizing loadout", actions, profile_.dry_run, nullptr);
                // Bards (and casters) cannot memorize while casting/singing or standing — stop song & sit first,
                // then let the next tick send the memorize request once sitting & not casting.
                if (snapshot.casting && !profile_.dry_run) {
                    actions.stop_cast();
                    if (!snapshot.sitting) actions.set_stand_state(false);
                    last_rememorize_attempt_ms_ = 0; // retry immediately on next tick
                    return;
                }
                if (!snapshot.sitting && !profile_.dry_run) {
                    actions.set_stand_state(false);
                    last_rememorize_attempt_ms_ = 0; // retry immediately once seated
                    return;
                }
                if (plan.use_batch_set) {
                    std::vector<std::pair<int, std::uint32_t>> batch;
                    batch.reserve(plan.slots_to_memorize.size());
                    for (const auto& s : plan.slots_to_memorize) {
                        batch.emplace_back(s.gem_index, s.resolved_spell_id);
                    }
                    bool ok = true;
                    if (!profile_.dry_run) {
                        ok = actions.memorize_loadout(batch);
                    }
                    if (ok) {
                        if (!profile_.dry_run) {
                            for (const auto& s : plan.slots_to_memorize) {
                                pending_memo_checks_.push_back(
                                    {s.gem_index, s.resolved_spell_id, s.resolved_spell_name, snapshot.now_ms});
                            }
                        }
                        std::string detail = "Rememorizing loadout (" + std::to_string(batch.size()) + " gems)";
                        append_action(snapshot.now_ms, profile_.dry_run, "spells", detail, &actions);
                    } else {
                        std::string detail = "Batch loadout memorization failed (" +
                                             std::to_string(batch.size()) + " gems rejected)";
                        record_memo_failure(detail);
                        last_audit_.failed_memorizations.assign(failed_memorizations_.begin(),
                                                                failed_memorizations_.end());
                        append_action(snapshot.now_ms, profile_.dry_run, "spells", detail, &actions);
                    }
                } else {
                    const auto& s = plan.slots_to_memorize.front();
                    bool ok = true;
                    if (!profile_.dry_run) {
                        ok = actions.memorize_gem(s.book_slot, s.gem_index);
                    }
                    if (ok) {
                        if (!profile_.dry_run) {
                            pending_memo_checks_.push_back(
                                {s.gem_index, s.resolved_spell_id, s.resolved_spell_name, snapshot.now_ms});
                        }
                        std::string detail = "Rememorizing Gem " + std::to_string(s.gem_index + 1) +
                                             ": " + s.resolved_spell_name;
                        append_action(snapshot.now_ms, profile_.dry_run, "spells", detail, &actions);
                    } else {
                        std::string detail = "Gem " + std::to_string(s.gem_index + 1) + ": " +
                                             s.resolved_spell_name + " memorization rejected";
                        record_memo_failure(detail);
                        last_audit_.failed_memorizations.assign(failed_memorizations_.begin(),
                                                                failed_memorizations_.end());
                        append_action(snapshot.now_ms, profile_.dry_run, "spells",
                                      "Memorization failed: " + detail, &actions);
                    }
                }
            } else if (was_manual_req && !plan.blocked_reason.empty()) {
                append_action(snapshot.now_ms, profile_.dry_run, "spells",
                              "Rememorize skipped: " + plan.blocked_reason, &actions);
            }
        }

        // Out-of-combat movement (follow / assist range): do not walk while memorizing spells
        // since moving stands the character up and interrupts memorization.
        if (!pull_handled_movement && !snapshot.memorizing && pending_memo_checks_.empty()) {
            movement_.update(target_ooc_state, snapshot, profile_, nullptr, assist_spawn, follow_spawn,
                             actions, profile_.dry_run);
        }

        // Support before buffs and the idle path: a rez, a heal or a pet heal.
        if (!snapshot.memorizing && pending_memo_checks_.empty() && try_support_action(snapshot, actions)) {
            idle_reason_ = "Support action";
            return;
        }

        // Summon pet when missing (e.g. NEC / MAG).
        if (!snapshot.memorizing && pending_memo_checks_.empty() && try_pet_summon(snapshot, actions)) {
            idle_reason_ = "Summoning pet";
            return;
        }

        // Keep pet hasted automatically for all pet classes (MAG, NEC, BST, ENC, SHM, SHD).
        if (!snapshot.memorizing && pending_memo_checks_.empty() && try_pet_haste(snapshot, actions)) {
            idle_reason_ = "Hasting pet";
            return;
        }

        // Evaluate out-of-combat / always rules (self buffs, out-of-combat heals, etc.)
        const bool is_bard = (profile_.class_short == "BRD" || snapshot.class_short == "BRD");
        if (is_bard && snapshot.casting && !profile_.dry_run &&
            last_bard_song_start_ms_ != 0 &&
            (snapshot.now_ms - last_bard_song_start_ms_) >= 3350 &&
            (snapshot.now_ms - last_bard_stop_ms_) >= 1000) {
            actions.stop_cast();
            last_bard_stop_ms_ = snapshot.now_ms;
            return;
        }
        if (!snapshot.in_combat && !snapshot.memorizing) {
            RuleSelection ooc = select_next_rule(snapshot, profile_, nullptr, false, false, last_rule_used_ms_);
            if (ooc.rule) {
                if (snapshot.sitting && !profile_.dry_run) {
                    actions.set_stand_state(true);
                }
                if (ooc.rule->action_kind == SpellActionKind::CastSpell && ooc.gem) {
                    if (ooc.target_spawn_id != 0 &&
                        (!snapshot.has_target || snapshot.target.id != ooc.target_spawn_id)) {
                        if (!profile_.dry_run) {
                            actions.set_target(ooc.target_spawn_id);
                        }
                    }
                    bool ok = true;
                    if (!profile_.dry_run) {
                        ok = actions.cast_gem(ooc.gem->gem_index);
                    }
                    if (ok) {
                        if (is_bard) last_bard_song_start_ms_ = snapshot.now_ms;
                        last_rule_used_ms_[ooc.rule->name] = snapshot.now_ms;
                        last_cast_ = ooc.resolved_spell_name;
                        append_action(snapshot.now_ms, profile_.dry_run, "cast", ooc.summary, &actions);
                    }
                }
            }
        }

        // A rejected target explains itself ("Target is dead", "above engage HP
        // threshold"); with no target at all the reason is the plain
        // "Waiting for target" rather than resolve_hostile_target's message.
        const std::string_view ooc_reason =
            snapshot.has_target ? std::string_view(target_reject_reason) : std::string_view{};
        idle_reason_ = (target_ooc_state == CombatState::Idle)
                           ? compute_idle_reason(snapshot, assist_spawn, ooc_reason)
                           : (target_reject_reason.empty()
                                  ? ("Assisting " + assist_name)
                                  : compute_idle_reason(snapshot, assist_spawn, target_reject_reason));
        return;
    }

    // 10. Hostile target is active -> Engage -> Combat.
    const float target_dist = snapshot.me.position.distance_2d(hostile->position);
    float desired_combat_range = 200.0f;
    switch (profile_.movement_mode) {
    case MovementMode::MeleeRange:
        desired_combat_range = melee_attack_reach(snapshot, profile_);
        break;
    case MovementMode::RangedRange:
        desired_combat_range = std::max(20.0f, profile_.ranged_max_range);
        break;
    case MovementMode::Follow:
    case MovementMode::AssistRange:
    case MovementMode::DisengageDistance:
    case MovementMode::None:
        desired_combat_range = profile_.max_engage_distance;
        break;
    }

    const bool in_engage_range = (target_dist <= desired_combat_range);
    if (state_ != CombatState::Combat && state_ != CombatState::Engage) {
        transition_to(in_engage_range ? CombatState::Combat : CombatState::Engage,
                      snapshot.now_ms,
                      "Engaging " + hostile->name + " (dist=" + std::to_string(static_cast<int>(target_dist)) + ")",
                      &actions);
    } else if (state_ == CombatState::Engage && in_engage_range) {
        transition_to(CombatState::Combat, snapshot.now_ms,
                      "In combat range of " + hostile->name, &actions);
    } else if (state_ == CombatState::Combat && !in_engage_range && profile_.movement_mode != MovementMode::None) {
        transition_to(CombatState::Engage, snapshot.now_ms,
                      hostile->name + " moved out of immediate range; closing", &actions);
    }

    idle_reason_.clear();

    // Update movement toward/around target.
    movement_.update(state_, snapshot, profile_, hostile, assist_spawn, follow_spawn,
                     actions, profile_.dry_run);

    // Ensure target is targeted before offensive actions.
    if (!snapshot.has_target || snapshot.target.id != hostile->id) {
        if (!profile_.dry_run) {
            actions.set_target(hostile->id);
        } else {
            actions.log_message("combat", "[DRY-RUN] set_target(" + hostile->name + ")");
        }
    }

    // Stand up before asking for an attack. The original refuses to start one
    // from any pose but standing (__ExecuteCmd AUTOPRIM checks it before the
    // toggle) and the zone applies the stand state only after the packet goes
    // out, so the two must not share a tick: the flag is asked for on the next
    // tick, once the snapshot reads standing. Auto-attack stays unlatched when
    // the pose did not apply, which is what retries it.
    const bool standing = snapshot.standing;
    if (!standing) {
        if (!profile_.dry_run) {
            actions.set_stand_state(true);
        }
        auto_attack_commanded_ = false;
    }

    // Melee auto-attack control. Reach is the original's melee range over the two
    // spawns (__get_melee_range, snapshot.melee_reach), not the stick distance:
    // at 9 units from a mob whose reach is 16 the swing lands. The stick still
    // closes to profile_.melee_range regardless.
    const bool want_melee = profile_.allow_melee_attack &&
                            (target_dist <= melee_attack_reach(snapshot, profile_));
    if (want_melee && standing && (!auto_attack_commanded_ || !snapshot.auto_attack_on)) {
        if (!profile_.dry_run) {
            actions.set_auto_attack(true);
        }
        auto_attack_commanded_ = true;
        append_action(snapshot.now_ms, profile_.dry_run, "melee",
                      "Auto-attack ON -> " + hostile->name, &actions);
    } else if (!want_melee && (auto_attack_commanded_ || snapshot.auto_attack_on) &&
               // Leave auto-attack enabled for the entire melee engage.
               // The game can report a target at 13-16 units while native
               // stick is still closing. Turning attack off here creates an
               // on/off loop with RGMercs and prevents the warrior from ever
               // reaching reliable engagement range. Disengage/retreat and
               // invalid-target paths turn it off separately.
               profile_.movement_mode != MovementMode::MeleeRange) {
        if (!profile_.dry_run) {
            actions.set_auto_attack(false);
        }
        auto_attack_commanded_ = false;
        append_action(snapshot.now_ms, profile_.dry_run, "melee",
                      "Auto-attack OFF (out of melee range)", &actions);
    }

    // Pet attack control (once per engaged target): wait until the mob is pulled close to camp (<= 55u)
    // so pets never run up the hill and intercept mobs before the puller brings them back to camp.
    constexpr float kMaxPetSendDistance = 55.0f;
    if (profile_.allow_pet_attack && snapshot.has_pet && snapshot.pet_id != 0 &&
        pet_attack_target_id_ != hostile->id && target_dist <= kMaxPetSendDistance) {
        if (!profile_.dry_run) {
            actions.pet_attack(hostile->id);
        }
        pet_attack_target_id_ = hostile->id;
        append_action(snapshot.now_ms, profile_.dry_run, "pet",
                      "Pet attack -> " + hostile->name, &actions);
    }

    // Support before damage: a heal or a rez outranks the damage rotation.
    if (try_support_action(snapshot, actions)) {
        return;
    }

    // Crowd control: mez unmezzed XTarget adds before nuking/debuffing the main target.
    if (try_crowd_control(snapshot, hostile->id, actions)) {
        return;
    }

    // Re-haste pet mid-combat if its haste faded and the gem is memorized & ready.
    if (try_pet_haste(snapshot, actions)) {
        return;
    }

    // Bard song twist: EverQuest bard songs auto-repeat forever once started, keeping snapshot.casting=true.
    // Stop the current song after 3.35s (right after its 3.0s pulse lands) so the next song in the twist casts.
    const bool is_bard = (profile_.class_short == "BRD" || snapshot.class_short == "BRD");
    if (is_bard && snapshot.casting && !profile_.dry_run) {
        if (last_bard_song_start_ms_ == 0) {
            last_bard_song_start_ms_ = snapshot.now_ms;
        } else if ((snapshot.now_ms - last_bard_song_start_ms_) >= 3350 &&
                   (snapshot.now_ms - last_bard_stop_ms_) >= 1000) {
            actions.stop_cast();
            last_bard_stop_ms_ = snapshot.now_ms;
            return;
        }
    }

    // Evaluate priority rules (healing/lifetaps/dots/nukes/abilities).
    RuleSelection sel = select_next_rule(snapshot, profile_, hostile, true, true, last_rule_used_ms_);
    if (!sel.rule) {
        return;
    }

    if (sel.rule->action_kind == SpellActionKind::CastSpell && sel.gem) {
        if (sel.target_spawn_id != 0 &&
            (!snapshot.has_target || snapshot.target.id != sel.target_spawn_id)) {
            if (!profile_.dry_run) {
                actions.set_target(sel.target_spawn_id);
            }
        }
        bool ok = true;
        if (!profile_.dry_run) {
            ok = actions.cast_gem(sel.gem->gem_index);
        }
        if (ok) {
            if (is_bard) last_bard_song_start_ms_ = snapshot.now_ms;
            last_rule_used_ms_[sel.rule->name] = snapshot.now_ms;
            last_cast_ = sel.resolved_spell_name;
            append_action(snapshot.now_ms, profile_.dry_run, "cast", sel.summary, &actions);
        }
    } else if (sel.rule->action_kind == SpellActionKind::CombatAbility) {
        bool ok = true;
        if (!profile_.dry_run) {
            ok = actions.combat_ability(sel.resolved_spell_name);
        }
        if (ok) {
            last_rule_used_ms_[sel.rule->name] = snapshot.now_ms;
            last_cast_ = sel.resolved_spell_name;
            append_action(snapshot.now_ms, profile_.dry_run, "ability", sel.summary, &actions);
        }
    } else if (sel.rule->action_kind == SpellActionKind::PetAttack) {
        if (target_dist <= kMaxPetSendDistance) {
            if (!profile_.dry_run) {
                actions.pet_attack(sel.target_spawn_id);
            }
            last_rule_used_ms_[sel.rule->name] = snapshot.now_ms;
            pet_attack_target_id_ = sel.target_spawn_id;
            append_action(snapshot.now_ms, profile_.dry_run, "pet", sel.summary, &actions);
        }
    } else if (sel.rule->action_kind == SpellActionKind::MeleeAttack) {
        if (!auto_attack_commanded_) {
            if (!profile_.dry_run) {
                actions.set_auto_attack(true);
            }
            auto_attack_commanded_ = true;
            last_rule_used_ms_[sel.rule->name] = snapshot.now_ms;
            append_action(snapshot.now_ms, profile_.dry_run, "melee", sel.summary, &actions);
        }
    }
}

void CombatEngine::clear_pull_runtime(bool clear_camp) {
    pull_mode_ = PullMode::None;
    pull_phase_ = PullPhase::Idle;
    pull_active_ = false;
    fight_to_target_id_ = 0;
    fight_to_target_name_.clear();
    pull_target_id_ = 0;
    pull_target_name_.clear();
    pull_tagged_ids_.clear();
    pull_nav_target_id_ = 0;
    pull_nav_to_camp_ = false;
    pull_status_.clear();
    if (clear_camp) {
        has_camp_ = false;
        camp_pos_ = {};
    }
}

void CombatEngine::set_pull_mode(PullMode mode) {
    if (pull_mode_ == mode) {
        return;
    }
    pull_mode_ = mode;
    pull_active_ = false;
    pull_phase_ = PullPhase::Idle;
    pull_target_id_ = 0;
    pull_target_name_.clear();
    pull_tagged_ids_.clear();
    pull_nav_target_id_ = 0;
    pull_nav_to_camp_ = false;
    pull_status_ = std::string("Pull mode: ") + std::string(pull_mode_name(mode));
    append_action(last_tick_ms_, profile_.dry_run, "pull", pull_status_, nullptr);
}

bool CombatEngine::set_fight_to_target(std::uint32_t spawn_id, std::string target_name) {
    if (spawn_id == 0) {
        return false;
    }
    pull_mode_ = PullMode::FightToTarget;
    fight_to_target_id_ = spawn_id;
    fight_to_target_name_ = std::move(target_name);
    pull_status_ = "Staged Fight To: " + fight_to_target_name_;
    append_action(last_tick_ms_, profile_.dry_run, "pull", pull_status_, nullptr);
    return true;
}

bool CombatEngine::start_pulling(const Vec3* camp_pos_if_unset) {
    if (state_ == CombatState::EmergencyStop) {
        return false;
    }
    if (pull_mode_ == PullMode::FightToTarget) {
        if (fight_to_target_id_ == 0) {
            pull_status_ = "Set a Fight To target first";
            return false;
        }
        return start_fight_to_target(fight_to_target_id_, fight_to_target_name_);
    }
    if (pull_mode_ == PullMode::PullToCamp) {
        return start_pull_to_camp(camp_pos_if_unset);
    }
    pull_status_ = "Select a Pull Mode first";
    return false;
}

bool CombatEngine::start_fight_to_target(std::uint32_t spawn_id, std::string target_name) {
    if (spawn_id == 0 || state_ == CombatState::EmergencyStop) {
        return false;
    }
    pull_mode_ = PullMode::FightToTarget;
    pull_phase_ = PullPhase::TravelingToTarget;
    pull_active_ = true;
    fight_to_target_id_ = spawn_id;
    fight_to_target_name_ = std::move(target_name);
    pull_target_id_ = 0;
    pull_target_name_.clear();
    pull_tagged_ids_.clear();
    pull_nav_target_id_ = 0;
    pull_nav_to_camp_ = false;
    pull_status_ = "Fighting to " + fight_to_target_name_;
    if (!running_) {
        start("Started Fight To Target");
    } else {
        append_action(last_tick_ms_, profile_.dry_run, "pull", pull_status_, nullptr);
    }
    return true;
}

bool CombatEngine::start_pull_to_camp(const Vec3* camp_pos_if_unset) {
    if (state_ == CombatState::EmergencyStop) {
        return false;
    }
    if (!has_camp_ && camp_pos_if_unset) {
        camp_pos_ = *camp_pos_if_unset;
        has_camp_ = true;
    }
    pull_mode_ = PullMode::PullToCamp;
    pull_phase_ = PullPhase::SearchingCamp;
    pull_active_ = true;
    fight_to_target_id_ = 0;
    fight_to_target_name_.clear();
    pull_target_id_ = 0;
    pull_target_name_.clear();
    pull_tagged_ids_.clear();
    pull_nav_target_id_ = 0;
    pull_nav_to_camp_ = false;
    pull_status_ = "Pull to Camp active";
    if (!running_) {
        start("Started Pull to Camp");
    } else {
        append_action(last_tick_ms_, profile_.dry_run, "pull", pull_status_, nullptr);
    }
    return true;
}

void CombatEngine::stop_pulling(ICombatActions* actions, std::string_view reason) {
    pull_active_ = false;
    pull_phase_ = PullPhase::Idle;
    pull_target_id_ = 0;
    pull_target_name_.clear();
    pull_tagged_ids_.clear();
    pull_nav_target_id_ = 0;
    pull_nav_to_camp_ = false;
    pull_status_ = std::string(reason);
    if (actions) {
        movement_.force_stop(reason, *actions, profile_.dry_run, nullptr);
    }
    append_action(last_tick_ms_, profile_.dry_run, "pull", std::string(reason), actions);
}

void CombatEngine::set_camp_position(const Vec3& pos) {
    has_camp_ = true;
    camp_pos_ = pos;
    append_action(last_tick_ms_, profile_.dry_run, "pull",
                  "Camp set (" + std::to_string(static_cast<int>(pos.y)) + ", " +
                      std::to_string(static_cast<int>(pos.x)) + ")",
                  nullptr);
}

void CombatEngine::clear_camp_position() {
    has_camp_ = false;
    camp_pos_ = {};
    append_action(last_tick_ms_, profile_.dry_run, "pull", "Camp cleared", nullptr);
}

void CombatEngine::set_pull_radius(float radius) {
    profile_.pull_radius = std::clamp(radius, 15.0f, 1000.0f);
    append_action(last_tick_ms_, profile_.dry_run, "pull",
                  "Pull radius set to " + std::to_string(static_cast<int>(profile_.pull_radius)),
                  nullptr);
}

void CombatEngine::set_pull_count(int count) {
    profile_.pull_count = std::clamp(count, 1, 5);
    append_action(last_tick_ms_, profile_.dry_run, "pull",
                  "Mobs per pull set to " + std::to_string(profile_.pull_count),
                  nullptr);
}

const SpawnSnapshot* CombatEngine::find_nearest_xtarget_hater(const CombatSnapshot& snapshot,
                                                              const Vec3& ref_pos) const {
    const SpawnSnapshot* best = nullptr;
    float best_dist = std::numeric_limits<float>::max();
    for (std::uint32_t sid : snapshot.xtarget_haters) {
        const SpawnSnapshot* s = find_spawn_by_id(snapshot, sid);
        if (!s || s->dead || s->is_corpse || !s->is_npc || !s->targetable ||
            s->is_pet || s->is_mercenary) {
            continue;
        }
        const float d = ref_pos.distance_2d(s->position);
        if (d < best_dist) {
            best_dist = d;
            best = s;
        }
    }
    return best;
}

const SpawnSnapshot* CombatEngine::find_next_camp_pull_target(const CombatSnapshot& snapshot) const {
    if (!has_camp_) {
        return nullptr;
    }
    const SpawnSnapshot* best = nullptr;
    float best_dist = std::numeric_limits<float>::max();
    for (const auto& s : snapshot.spawns) {
        if (!s.is_npc || s.is_corpse || s.dead || !s.targetable || s.is_pet || s.is_mercenary) {
            continue;
        }
        if (pull_tagged_ids_.contains(s.id)) {
            continue;
        }
        if (std::find(snapshot.xtarget_haters.begin(), snapshot.xtarget_haters.end(), s.id) !=
            snapshot.xtarget_haters.end()) {
            continue;
        }
        const float camp_dist = camp_pos_.distance_2d(s.position);
        if (camp_dist > profile_.pull_radius) {
            continue;
        }
        const float d = snapshot.me.position.distance_2d(s.position);
        if (d < best_dist) {
            best_dist = d;
            best = &s;
        }
    }
    return best;
}

bool CombatEngine::update_pulling(const CombatSnapshot& snapshot,
                                  ICombatActions& actions,
                                  const SpawnSnapshot*& out_hostile,
                                  std::string& out_reject_reason,
                                  bool& out_handled_movement) {
    out_hostile = nullptr;
    out_reject_reason.clear();
    out_handled_movement = false;

    auto fail_pull_nav = [&](const std::string& err) {
        const std::string msg = "Pull nav failed: " + err;
        clear_pull_runtime(false);
        pull_status_ = msg;
        idle_reason_ = msg;
        append_action(snapshot.now_ms, profile_.dry_run, "pull", msg, &actions);
    };

    auto issue_nav_spawn = [&](std::uint32_t sid, float stop_dist) -> bool {
        out_handled_movement = true;
        if (!pull_nav_to_camp_ && pull_nav_target_id_ == sid && snapshot.nav_active) {
            return true;
        }
        pull_nav_to_camp_ = false;
        pull_nav_target_id_ = sid;
        if (!profile_.dry_run) {
            const std::string err = actions.move_to_spawn(sid, stop_dist);
            if (!err.empty()) {
                fail_pull_nav(err);
                return false;
            }
        } else {
            actions.log_message("pull", "[DRY-RUN] move_to_spawn(" + std::to_string(sid) + ")");
        }
        return true;
    };

    auto issue_nav_camp = [&](float stop_dist, std::string_view label) -> bool {
        out_handled_movement = true;
        if (pull_nav_to_camp_ && snapshot.nav_active) {
            return true;
        }
        pull_nav_to_camp_ = true;
        pull_nav_target_id_ = 0;
        if (!profile_.dry_run) {
            const std::string err = actions.move_to_point(camp_pos_, stop_dist, label);
            if (!err.empty()) {
                fail_pull_nav(err);
                return false;
            }
        } else {
            actions.log_message("pull", "[DRY-RUN] move_to_point(camp)");
        }
        return true;
    };

    if (pull_mode_ == PullMode::FightToTarget) {
        const SpawnSnapshot* obj = find_spawn_by_id(snapshot, fight_to_target_id_);
        if (!obj || obj->dead || obj->is_corpse || !obj->is_npc || !obj->targetable) {
            clear_pull_runtime(false);
            movement_.force_stop("Fight To target defeated or gone", actions, profile_.dry_run, nullptr);
            pull_status_ = "Fight To complete";
            engaged_target_id_ = 0;
            engaged_target_name_.clear();
            idle_reason_ = "Fight To complete";
            append_action(snapshot.now_ms, profile_.dry_run, "pull", "Fight To target defeated or gone", &actions);
            return true;
        }

        if (engaged_target_id_ != 0) {
            const SpawnSnapshot* cur = find_spawn_by_id(snapshot, engaged_target_id_);
            if (cur && !cur->dead && !cur->is_corpse && cur->is_npc && cur->targetable) {
                pull_phase_ = (cur->id == obj->id) ? PullPhase::EngagingObjective : PullPhase::FightingAdd;
                pull_status_ = (cur->id == obj->id) ? ("Engaging " + obj->name) : ("Fighting add: " + cur->name);
                out_hostile = cur;
                return false;
            }
        }

        if (const SpawnSnapshot* hater = find_nearest_xtarget_hater(snapshot, snapshot.me.position)) {
            pull_nav_target_id_ = 0;
            pull_nav_to_camp_ = false;
            pull_phase_ = (hater->id == obj->id) ? PullPhase::EngagingObjective : PullPhase::FightingAdd;
            pull_status_ = (hater->id == obj->id) ? ("Engaging " + obj->name) : ("Fighting add: " + hater->name);
            out_hostile = hater;
            return false;
        }

        const float engage_range = (profile_.movement_mode == MovementMode::RangedRange)
                                       ? std::max(20.0f, profile_.ranged_max_range)
                                       : std::max(10.0f, melee_attack_reach(snapshot, profile_));
        const float dist = snapshot.me.position.distance_2d(obj->position);
        if (dist > engage_range) {
            pull_phase_ = PullPhase::TravelingToTarget;
            pull_status_ = "Traveling to " + obj->name + " (" + std::to_string(static_cast<int>(dist)) + "u)";
            idle_reason_ = pull_status_;
            issue_nav_spawn(obj->id, std::max(4.0f, engage_range * 0.8f));
            return true;
        }

        pull_nav_target_id_ = 0;
        pull_phase_ = PullPhase::EngagingObjective;
        pull_status_ = "Engaging " + obj->name;
        out_hostile = obj;
        return false;
    }

    if (pull_mode_ == PullMode::PullToCamp) {
        if (!has_camp_) {
            camp_pos_ = snapshot.me.position;
            has_camp_ = true;
        }
        constexpr float kCampArrivalDist = 25.0f;
        const float dist_to_camp = snapshot.me.position.distance_2d(camp_pos_);

        if (pull_phase_ == PullPhase::ReturningToCamp) {
            if (dist_to_camp > kCampArrivalDist) {
                stop_offensive_actions(&snapshot, actions, "Pulling back to camp");
                pull_status_ = "Returning to camp (" + std::to_string(static_cast<int>(dist_to_camp)) + "u)";
                idle_reason_ = pull_status_;
                issue_nav_camp(kCampArrivalDist * 0.6f, "Pull to Camp: returning");
                return true;
            }
            pull_nav_to_camp_ = false;
            pull_tagged_ids_.clear();
            if (!profile_.dry_run) {
                actions.stop_movement("Arrived at camp");
            }
            pull_phase_ = PullPhase::FightingAtCamp;
        }

        if (engaged_target_id_ != 0) {
            const SpawnSnapshot* cur = find_spawn_by_id(snapshot, engaged_target_id_);
            if (cur && !cur->dead && !cur->is_corpse && cur->is_npc && cur->targetable) {
                pull_phase_ = PullPhase::FightingAtCamp;
                pull_status_ = "Fighting at camp: " + cur->name;
                out_hostile = cur;
                return false;
            }
        }

        const int desired_pull_count = std::clamp(profile_.pull_count, 1, 5);
        // Prune dead/despawned entries from pull_tagged_ids_.
        for (auto it = pull_tagged_ids_.begin(); it != pull_tagged_ids_.end();) {
            const SpawnSnapshot* sp = find_spawn_by_id(snapshot, *it);
            if (!sp || sp->dead || sp->is_corpse) it = pull_tagged_ids_.erase(it);
            else ++it;
        }
        const int tagged_now =
            static_cast<int>(std::max(pull_tagged_ids_.size(), snapshot.xtarget_haters.size()));

        if (const SpawnSnapshot* hater = find_nearest_xtarget_hater(snapshot, camp_pos_)) {
            const bool gathering_more =
                (pull_phase_ != PullPhase::ReturningToCamp &&
                 pull_phase_ != PullPhase::FightingAtCamp &&
                 tagged_now < desired_pull_count &&
                 (pull_target_id_ != 0 || find_next_camp_pull_target(snapshot) != nullptr));
            if (!gathering_more) {
                if (dist_to_camp > kCampArrivalDist * 1.5f) {
                    stop_offensive_actions(&snapshot, actions, "Pulling aggro back to camp");
                    pull_phase_ = PullPhase::ReturningToCamp;
                    pull_status_ = "Pulling " + std::to_string(tagged_now) + " mob(s) back to camp";
                    idle_reason_ = pull_status_;
                    issue_nav_camp(kCampArrivalDist * 0.6f, "Pull to Camp: returning");
                    return true;
                }
                pull_nav_target_id_ = 0;
                pull_nav_to_camp_ = false;
                pull_tagged_ids_.clear();
                pull_phase_ = PullPhase::FightingAtCamp;
                pull_status_ = "Fighting at camp: " + hater->name;
                out_hostile = hater;
                return false;
            }
        }

        if (pull_target_id_ != 0) {
            const SpawnSnapshot* pt = find_spawn_by_id(snapshot, pull_target_id_);
            if (!pt || pt->dead || pt->is_corpse || !pt->is_npc || !pt->targetable) {
                pull_target_id_ = 0;
                pull_target_name_.clear();
                pull_phase_ = PullPhase::SearchingCamp;
            } else {
                int tag_gem_idx = -1;
                float tag_range = std::max(10.0f, melee_attack_reach(snapshot, profile_));
                for (const auto& g : snapshot.gems) {
                    if (g.usable && g.ready && g.detrimental && g.spell_id != 0 &&
                        snapshot.mana >= g.mana_cost) {
                        tag_gem_idx = g.gem_index;
                        tag_range = std::min(150.0f, std::max(20.0f, g.range * 0.85f));
                        break;
                    }
                }
                const float dist = snapshot.me.position.distance_2d(pt->position);
                if (dist > tag_range) {
                    pull_phase_ = PullPhase::ApproachingPull;
                    pull_status_ = "Approaching " + pt->name + " (" + std::to_string(static_cast<int>(dist)) + "u)";
                    idle_reason_ = pull_status_;
                    issue_nav_spawn(pt->id, std::max(4.0f, tag_range * 0.8f));
                    return true;
                }
                pull_nav_target_id_ = 0;
                if (!profile_.dry_run) {
                    if (!snapshot.standing) {
                        actions.set_stand_state(true);
                    }
                    actions.set_target(pt->id);
                    if (tag_gem_idx >= 0) {
                        actions.cast_gem(tag_gem_idx);
                    } else if (profile_.allow_melee_attack) {
                        actions.set_auto_attack(true);
                    }
                }
                pull_tagged_ids_.insert(pt->id);
                const std::string tagged_name = pt->name;
                pull_target_id_ = 0;
                pull_target_name_.clear();
                const int now_tagged =
                    static_cast<int>(std::max(pull_tagged_ids_.size(), snapshot.xtarget_haters.size()));
                if (now_tagged < desired_pull_count) {
                    if (const SpawnSnapshot* next = find_next_camp_pull_target(snapshot)) {
                        stop_offensive_actions(&snapshot, actions, "Tagging next pull target");
                        pull_target_id_ = next->id;
                        pull_target_name_ = next->name;
                        pull_phase_ = PullPhase::ApproachingPull;
                        pull_status_ = "Tagged " + tagged_name + " (" + std::to_string(now_tagged) + "/" +
                                       std::to_string(desired_pull_count) + "); tagging " + next->name;
                        append_action(snapshot.now_ms, profile_.dry_run, "pull", pull_status_, &actions);
                        issue_nav_spawn(next->id, std::max(4.0f, melee_attack_reach(snapshot, profile_) * 0.8f));
                        return true;
                    }
                }
                pull_phase_ = PullPhase::ReturningToCamp;
                pull_status_ = "Tagged " + tagged_name + " (" + std::to_string(now_tagged) + "/" +
                               std::to_string(desired_pull_count) + "); returning to camp";
                append_action(snapshot.now_ms, profile_.dry_run, "pull", pull_status_, &actions);
                if (dist_to_camp > kCampArrivalDist) {
                    issue_nav_camp(kCampArrivalDist * 0.6f, "Pull to Camp: returning");
                }
                return true;
            }
        }

        if (dist_to_camp > kCampArrivalDist) {
            pull_phase_ = PullPhase::ReturningToCamp;
            pull_status_ = "Returning to camp (" + std::to_string(static_cast<int>(dist_to_camp)) + "u)";
            idle_reason_ = pull_status_;
            issue_nav_camp(kCampArrivalDist * 0.6f, "Pull to Camp: returning");
            return true;
        }

        if (const SpawnSnapshot* next = find_next_camp_pull_target(snapshot)) {
            pull_target_id_ = next->id;
            pull_target_name_ = next->name;
            pull_phase_ = PullPhase::ApproachingPull;
            pull_status_ = "Pulling " + next->name;
            append_action(snapshot.now_ms, profile_.dry_run, "pull", "Selected pull target: " + next->name, &actions);
            issue_nav_spawn(next->id, std::max(4.0f, melee_attack_reach(snapshot, profile_) * 0.8f));
            return true;
        }

        pull_phase_ = PullPhase::SearchingCamp;
        pull_status_ = "At camp: no mobs within " + std::to_string(static_cast<int>(profile_.pull_radius)) + "u";
        out_reject_reason = pull_status_;
        return false;
    }

    return false;
}

CombatStatusSnapshot CombatEngine::status_snapshot(const CombatSnapshot* latest_snapshot) const {
    CombatStatusSnapshot out;
    out.state = state_;
    out.movement_mode = profile_.movement_mode;
    out.running = running_;
    out.dry_run = profile_.dry_run;
    out.auto_loadout = profile_.auto_loadout;
    out.manual_override_active = movement_.manual_override_active(last_tick_ms_);
    out.manual_override_remaining_ms = movement_.manual_override_remaining_ms(last_tick_ms_);
    out.auto_attack_active = latest_snapshot ? latest_snapshot->auto_attack_on : auto_attack_commanded_;
    out.character_name = latest_snapshot && !latest_snapshot->character_name.empty()
                             ? latest_snapshot->character_name
                             : character_name_;
    out.class_short = latest_snapshot && !latest_snapshot->class_short.empty()
                          ? latest_snapshot->class_short
                          : (class_short_.empty() ? profile_.class_short : class_short_);
    out.server_name = latest_snapshot && !latest_snapshot->server_name.empty()
                          ? latest_snapshot->server_name
                          : server_name_;
    out.zone_short = latest_snapshot && !latest_snapshot->zone_short.empty()
                         ? latest_snapshot->zone_short
                         : zone_short_;
    out.profile_path = profile_.source_path;
    out.target_id = engaged_target_id_;
    out.target_name = engaged_target_name_;
    out.target_hp_pct = engaged_target_hp_pct_;
    out.target_distance = engaged_target_distance_;
    out.assist_target_id = assist_target_id_;
    out.assist_target_name = assist_target_name_;
    out.transition_reason = transition_reason_;
    out.idle_reason = idle_reason_;
    out.last_action = last_action_;
    out.last_cast = last_cast_;
    out.last_movement_decision = movement_.last_decision();
    out.pull_mode = pull_mode_;
    out.pull_phase = pull_phase_;
    out.pull_active = pull_active_;
    out.fight_to_target_id = fight_to_target_id_;
    out.fight_to_target_name = fight_to_target_name_;
    out.has_camp = has_camp_;
    out.camp_pos = camp_pos_;
    out.pull_target_id = pull_target_id_;
    out.pull_target_name = pull_target_name_;
    out.pull_radius = profile_.pull_radius;
    out.pull_count = std::clamp(profile_.pull_count, 1, 5);
    out.pull_status = pull_status_;
    out.loadout_audit = last_audit_;
    out.loadout_audit.failed_memorizations.assign(failed_memorizations_.begin(), failed_memorizations_.end());
    out.transitions.assign(transitions_.begin(), transitions_.end());
    out.actions.assign(actions_.begin(), actions_.end());
    return out;
}

} // namespace hailstone::combat
