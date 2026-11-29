-- Hailstone Spell Lineups (SpellLineupsWnd): scenario-based spell loadouts
-- (Combat, Regular Combat, Boss Mode) across all 24 characters (/lineups, /spelllineups).

local API = hs.UI
local hud = dofile("lib/hud.lua")
local T = hud.T
local C = T.color

local WINDOW = "SpellLineupsWnd"
local WINDOW_OPTS = {
  size = function() return 880, 620 end,
  resizable = { 620, 440 },
}

local SCENARIOS = { "Combat", "Regular Combat", "Boss Mode" }
local TARGETS = { "HostileTarget", "Self", "GroupTank", "GroupLowestHp", "Pet", "GroupMember" }
local CONDITIONS = { "InCombatOnly", "OutOfCombatOnly", "Always" }

local groupFilter = "All"
local selectedChar = ""
local editScenario = "Combat"
local editGem = "1"
local editSpell = ""
local editTarget = "HostileTarget"
local editCond = "InCombatOnly"
local editPrio = "80"
local lastMsg = ""
local lastOk = true

local function colored(c, text)
  local col = c or C.text
  ui.TextColored(col[1], col[2], col[3], 1, text)
end

local function runDo(action, a1, a2, a3)
  if not API.lineups or not API.lineups.Do then
    lastOk = false
    lastMsg = "Spell Lineups API unavailable"
    return false
  end
  local ok, msg = API.lineups.Do(action, a1 or "", a2 or "", a3 or "")
  lastOk = ok == true
  if msg and msg ~= "" then lastMsg = msg end
  return ok
end

local function slotsForScenario(ch, sc)
  if sc == "Regular Combat" then return ch.regularSlots or {} end
  if sc == "Boss Mode" then return ch.bossSlots or {} end
  return ch.combatSlots or {}
end

local function scenarioColor(sc)
  if sc == "Boss Mode" then return C.danger end
  if sc == "Regular Combat" then return C.good end
  return C.accent
end

local function drawWindow()
  local s = T.scale or 1
  if not API.lineups or not API.lineups.Status then
    colored(C.danger, "Spell Lineups controller unavailable.")
    return
  end
  local st = API.lineups.Status() or {}
  if not st.available then
    colored(C.muted, "Spell Lineups store offline.")
    return
  end

  local chars = st.characters or {}

  -- Global Apply Bar
  colored(C.heading or C.accent, "Apply Scenario to All (24):")
  for _, sc in ipairs(SCENARIOS) do
    ui.SameLine()
    if ui.SmallButton(sc .. "##slAll_" .. sc) then
      runDo("apply", "all", sc)
    end
  end

  ui.SameLine()
  local groups = { "All" }
  local seen = {}
  for _, c in ipairs(chars) do
    local g = c.groupName or ""
    if g ~= "" and not seen[g] then seen[g] = true; groups[#groups + 1] = g end
  end
  ui.SetNextItemWidth(115 * s)
  if ui.BeginCombo("##slGrpFlt", "Group: " .. groupFilter) then
    for _, g in ipairs(groups) do
      if ui.Selectable(g .. "##slg" .. g, groupFilter == g) then groupFilter = g end
    end
    ui.EndCombo()
  end

  if groupFilter ~= "All" then
    for _, sc in ipairs(SCENARIOS) do
      ui.SameLine()
      if ui.SmallButton("Grp:" .. sc .. "##slGrp_" .. sc) then
        runDo("apply", "group:" .. groupFilter, sc)
      end
    end
  end

  if lastMsg ~= "" then
    colored(lastOk and C.good or C.danger, lastMsg)
  end

  ui.Separator()

  -- 24-character table
  local filtered = {}
  local selected = nil
  for _, c in ipairs(chars) do
    if groupFilter == "All" or c.groupName == groupFilter then
      filtered[#filtered + 1] = c
    end
    if c.character == selectedChar then selected = c end
  end
  if not selected and #filtered > 0 then
    selected = filtered[1]
    selectedChar = selected.character or ""
    editScenario = selected.activeScenario or "Combat"
  end

  local tflags = ui.TableFlags.RowBg | ui.TableFlags.BordersInnerV | ui.TableFlags.ScrollY | ui.TableFlags.SizingStretchProp
  if ui.BeginTable("##slCharsTbl", 6, tflags, 0, 210 * s) then
    ui.TableSetupColumn("Character", ui.TableColumnFlags.WidthFixed, 120 * s)
    ui.TableSetupColumn("Cls", ui.TableColumnFlags.WidthFixed, 42 * s)
    ui.TableSetupColumn("Group", ui.TableColumnFlags.WidthFixed, 78 * s)
    ui.TableSetupColumn("Active Scenario", ui.TableColumnFlags.WidthFixed, 125 * s)
    ui.TableSetupColumn("Gems", ui.TableColumnFlags.WidthFixed, 55 * s)
    ui.TableSetupColumn("Quick Switch & Memorize", ui.TableColumnFlags.WidthStretch, 1.0)
    ui.TableHeadersRow()

    for i, c in ipairs(filtered) do
      local isSel = (c.character == selectedChar)
      local activeSlots = slotsForScenario(c, c.activeScenario or "Combat")
      ui.TableNextRow()
      ui.TableNextColumn()
      if ui.Selectable((c.character or "?") .. "##slRow" .. i, isSel) then
        selectedChar = c.character or ""
        selected = c
        editScenario = c.activeScenario or "Combat"
      end
      ui.TableNextColumn()
      colored(C.text, c.classShort or "-")
      ui.TableNextColumn()
      colored(C.muted, (c.groupName and c.groupName ~= "") and c.groupName or "-")
      ui.TableNextColumn()
      colored(scenarioColor(c.activeScenario), c.activeScenario or "Combat")
      ui.TableNextColumn()
      colored(C.text, tostring(#activeSlots))
      ui.TableNextColumn()
      if ui.SmallButton("Combat##qC" .. i) then runDo("apply", c.character, "Combat") end
      ui.SameLine()
      if ui.SmallButton("Regular##qR" .. i) then runDo("apply", c.character, "Regular Combat") end
      ui.SameLine()
      if ui.SmallButton("Boss##qB" .. i) then runDo("apply", c.character, "Boss Mode") end
    end
    ui.EndTable()
  end

  if selected then
    ui.Separator()
    colored(C.heading or C.accent, string.format("%s (%s) — Scenario Gem Lineup",
      selected.character or "?", selected.classShort or "?"))
    ui.SameLine()
    ui.SetNextItemWidth(145 * s)
    if ui.BeginCombo("##slEditSc", editScenario) then
      for _, sc in ipairs(SCENARIOS) do
        if ui.Selectable(sc .. "##esc" .. sc, editScenario == sc) then editScenario = sc end
      end
      ui.EndCombo()
    end
    ui.SameLine()
    if ui.SmallButton("Apply & Memorize##slApplyOne") then
      runDo("apply", selected.character, editScenario)
    end
    ui.SameLine()
    if ui.SmallButton("Reset Class Default##slResetOne") then
      runDo("reset", selected.character, editScenario)
    end

    local slots = slotsForScenario(selected, editScenario)
    if ui.BeginTable("##slGemsTbl", 5, tflags, 0, 145 * s) then
      ui.TableSetupColumn("Gem", ui.TableColumnFlags.WidthFixed, 45 * s)
      ui.TableSetupColumn("Spell Name", ui.TableColumnFlags.WidthStretch, 1.4)
      ui.TableSetupColumn("Target", ui.TableColumnFlags.WidthFixed, 115 * s)
      ui.TableSetupColumn("Condition", ui.TableColumnFlags.WidthFixed, 115 * s)
      ui.TableSetupColumn("Prio", ui.TableColumnFlags.WidthFixed, 45 * s)
      ui.TableHeadersRow()
      for _, sl in ipairs(slots) do
        ui.TableNextRow()
        ui.TableNextColumn()
        if ui.Selectable("Gem " .. tostring(sl.gem or 1) .. "##slG" .. tostring(sl.gem), false, ui.SelectableFlags.SpanAllColumns) then
          editGem = tostring(sl.gem or 1)
          editSpell = sl.spellName or ""
          editTarget = sl.target or "HostileTarget"
          editCond = sl.condition or "InCombatOnly"
          editPrio = tostring(sl.priority or 50)
        end
        ui.TableNextColumn()
        colored(C.text, sl.spellName or "-")
        ui.TableNextColumn()
        colored(C.muted, sl.target or "-")
        ui.TableNextColumn()
        colored(C.muted, sl.condition or "-")
        ui.TableNextColumn()
        colored(C.text, tostring(sl.priority or 50))
      end
      ui.EndTable()
    end

    -- Inline slot editor
    ui.SetNextItemWidth(45 * s)
    editGem = ui.InputTextWithHint("##slEGem", "Gem", editGem, 4)
    ui.SameLine()
    ui.SetNextItemWidth(200 * s)
    editSpell = ui.InputTextWithHint("##slESpell", "Spell Name...", editSpell, 96)
    ui.SameLine()
    ui.SetNextItemWidth(120 * s)
    if ui.BeginCombo("##slETgt", editTarget) then
      for _, t in ipairs(TARGETS) do
        if ui.Selectable(t, editTarget == t) then editTarget = t end
      end
      ui.EndCombo()
    end
    ui.SameLine()
    ui.SetNextItemWidth(120 * s)
    if ui.BeginCombo("##slECond", editCond) then
      for _, cnd in ipairs(CONDITIONS) do
        if ui.Selectable(cnd, editCond == cnd) then editCond = cnd end
      end
      ui.EndCombo()
    end
    ui.SameLine()
    ui.SetNextItemWidth(45 * s)
    editPrio = ui.InputTextWithHint("##slEPrio", "Prio", editPrio, 6)
    ui.SameLine()
    if ui.SmallButton("Save Gem##slSaveGem") then
      local payload = string.format("%s|%s|%s|%s|%s", editGem, editSpell, editTarget, editCond, editPrio)
      runDo("set_slot", selected.character, editScenario, payload)
    end
  end
end

ui.window("Spell Lineups", function()
  if not API.session.InGame() then return end
  hud.Dialog(WINDOW, "Spell Lineups", WINDOW_OPTS, drawWindow)
end)
