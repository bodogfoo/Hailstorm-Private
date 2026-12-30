-- Hailstone Combat Controller (CombatWnd): native Hailstone combat UI (/hcombat, /estop).
-- Uses only Hailstone API.combat bindings; zero MacroQuest / RGMercs / /stick dependencies.

local API = hs.UI
local hud = dofile("lib/hud.lua")
local sfPanel = dofile("lib/special_functions_panel.lua")
local T = hud.T
local C = T.color

local WINDOW = "CombatWnd"
local WINDOW_OPTS = {
  size = function() return 780, 470 end,
  resizable = { 600, 380 },
}

local MOVEMENT_MODES = {
  "None",
  "Follow",
  "AssistRange",
  "MeleeRange",
  "RangedRange",
  "DisengageDistance",
}

local STATE_COLORS = {
  Idle = "muted",
  Assist = "good",
  Engage = "good",
  Combat = "good",
  Disengage = "gold",
  Retreat = "bad",
  Dead = "danger",
  Paused = "gold",
  EmergencyStop = "danger",
}

local GEM_COLORS = {
  Matched = "good",
  Missing = "gold",
  ManualChange = "bad",
  NotInBook = "danger",
  LevelRestricted = "danger",
  MissingSpellData = "danger",
  SlotEmpty = "faint",
}

local ACK_COLORS = {
  Pending = "gold",
  Acked = "good",
  Partial = "gold",
  Failed = "danger",
  TimedOut = "danger",
}

local assistInput = ""
local followInput = ""
local pullRadiusInput = ""
local lastSyncedPullRadius = -1
local lootFilterInput = ""
local lootOnlyLoots = false
local toMeTarget = "all"
local toMeStopAtEntrance = true
local syncedChar = ""
local lastStatusFollow = ""
local lastMsg = ""
local lastOk = true
local cmdScope = "all"
local selectedProfile = "Main Tank"
local scriptArgInput = "rgmercs"
local selectedGroup = 1
local groupInitialized = false
local hideOfflinePeers = true

local function colored(c, text)
  local col = c or C.text
  ui.TextColored(col[1], col[2], col[3], 1, text)
end

local function colorByName(name)
  return C[name] or C.text
end

local function engineLabel(peer)
  local e = peer.combatEngine or ""
  if e == "NativeHailstone" then return "native" end
  if e == "LegacyRGMercs" then return "rgmercs" end
  if e == "Disabled" then return "off" end
  return ""
end

local function engineTooltip(peer, scriptState)
  local e = peer.combatEngine or ""
  if e == "NativeHailstone" then
    local st = string.lower(scriptState or "")
    if st == "paused" then return "Native engine owns this character; RG Mercs is stood down" end
    if st == "running" or st == "RUNNING" or st == "starting" then
      return "Native engine owns this character, but RG Mercs is still live -- it should be paused"
    end
    return "Native engine owns this character"
  end
  if e == "LegacyRGMercs" then return "RG Mercs owns this character" end
  if e == "Disabled" then return "No combat engine is enabled for this character" end
  return ""
end

local function assistIndicator(peer)
  local state = string.lower(peer.combatState or "idle")
  local active = state == "assist" or state == "engage" or state == "combat"
  if not peer.online then
    return C.danger, "OFF", "Offline"
  end
  if active then
    return C.good, "ON", "Assist/combat active"
  end
  return C.danger, "OFF", peer.combatState ~= "" and peer.combatState or "Not assisting"
end

local function peerGroup(peer)
  local n = string.match(peer.sessionId or "", "mq%-group([1-4])%-%d+")
  return n and tonumber(n) or 0
end

local function runCmd(action, arg)
  local ok, msg = API.combat.Do(action, arg or "")
  lastOk = ok == true
  if msg and msg ~= "" then lastMsg = msg end
  return ok
end

local function runCommander(action, target, arg)
  if not API.commander or not API.commander.Do then
    lastOk = false
    lastMsg = "Commander API unavailable"
    return false
  end
  local ok, msg = API.commander.Do(action, target or "", arg or "")
  lastOk = ok == true
  if msg and msg ~= "" then lastMsg = msg end
  return ok
end

local function checkboxCmd(label, val, action, tip)
  local v, changed = ui.Checkbox(label, val == true)
  if changed then runCmd(action, v and "1" or "0") end
  if tip and ui.IsItemHovered() then ui.SetTooltip(tip) end
end

local PULL_MODES = {
  "None",
  "FightToTarget",
  "PullToCamp",
}

local function drawPullingTab(st, s)
  ui.Spacing()
  local pullActive = st.pullActive == true
  local mode = st.pullMode or "None"
  local phase = st.pullPhase or "Idle"
  local curRadius = math.floor((st.pullRadius or 150) + 0.5)
  if curRadius ~= lastSyncedPullRadius then
    pullRadiusInput = tostring(curRadius)
    lastSyncedPullRadius = curRadius
  end

  -- Pull Mode selector + ON/OFF toggle button
  ui.Text("Pull Mode:")
  ui.SameLine()
  ui.SetNextItemWidth(160 * s)
  if ui.BeginCombo("##pullMode", mode) then
    for _, m in ipairs(PULL_MODES) do
      if ui.Selectable(m, m == mode) then
        runCmd("pull_mode", m)
      end
    end
    ui.EndCombo()
  end

  ui.SameLine()
  if pullActive then
    ui.PushStyleColor(ui.Col.Button, C.good[1] * 0.70, C.good[2] * 0.70, C.good[3] * 0.70, 0.95)
    ui.PushStyleColor(ui.Col.ButtonHovered, C.good[1] * 0.85, C.good[2] * 0.85, C.good[3] * 0.85, 1.0)
    if ui.Button("Pull Mode: ON##btnPullToggle", 130 * s, 26 * s) then
      runCmd("pull", "off")
    end
    ui.PopStyleColor(2)
  else
    if ui.Button("Pull Mode: OFF##btnPullToggle", 130 * s, 26 * s) then
      runCmd("pull", "on")
    end
  end
  if ui.IsItemHovered() then
    ui.SetTooltip("Toggle pulling ON or OFF (/hcombat pull on|off)")
  end

  ui.SameLine()
  colored(pullActive and C.good or C.muted, "Phase: " .. phase)
  if st.pullStatus and st.pullStatus ~= "" then
    colored(pullActive and C.text or C.gold, st.pullStatus)
  end

  ui.Separator()
  ui.Spacing()

  -- Fight To Target
  colored(C.gold, "Fight To Target")
  ui.TextWrapped("Target a mob (e.g. a named/boss), click Use My Target to lock it in, then turn Pull Mode ON. "
    .. "You will navigate toward it, fighting anything that aggros along the way, and engage it on arrival.")
  ui.Spacing()
  if ui.Button("Use My Target##btnSetFightTo", 135 * s, 24 * s) then
    runCmd("set_fight_to_target")
  end
  if ui.IsItemHovered() then
    ui.SetTooltip("Stage your current NPC target as the Fight To objective")
  end
  ui.SameLine()
  if ui.Button("Fight To Now##btnFightToNow", 125 * s, 24 * s) then
    runCmd("fight_to_target")
  end
  if ui.IsItemHovered() then
    ui.SetTooltip("Stage current target AND immediately turn Pull Mode ON (/hcombat fightto)")
  end
  if st.fightToTargetId and st.fightToTargetId ~= 0 then
    ui.SameLine()
    colored(C.good, string.format("Objective: %s (#%d)", st.fightToTargetName or "", st.fightToTargetId))
  end

  ui.Spacing()
  ui.Separator()
  ui.Spacing()

  -- Pull to Camp
  colored(C.gold, "Pull to Camp")
  ui.TextWrapped("Set a camp (or turn Pull Mode ON in PullToCamp to auto-set camp here). "
    .. "The puller finds mobs within the Pull Radius, tags them, and runs back to camp to fight them.")
  ui.Spacing()

  if st.hasCamp then
    colored(C.good, string.format("Camp: Y=%.0f  X=%.0f  Z=%.0f", st.campY or 0, st.campX or 0, st.campZ or 0))
  else
    colored(C.muted, "Camp: <not set — starting Pull to Camp will set camp at your current location>")
  end

  if ui.SmallButton("Set Camp Here##btnSetCamp") then
    runCmd("set_camp")
  end
  ui.SameLine()
  if ui.SmallButton("Clear Camp##btnClearCamp") then
    runCmd("clear_camp")
  end
  ui.SameLine()
  if ui.Button("Pull to Camp Now##btnPullCamp", 145 * s, 24 * s) then
    runCmd("pull_to_camp")
  end
  if ui.IsItemHovered() then
    ui.SetTooltip("Switch to PullToCamp and immediately turn Pull Mode ON (/hcombat pullcamp)")
  end

  ui.Spacing()
  ui.Text("Pull Radius:")
  ui.SameLine()
  ui.SetNextItemWidth(90 * s)
  local rEnter
  pullRadiusInput, rEnter = ui.InputText("##pullRadius", pullRadiusInput, 16, ui.InputTextFlags.EnterReturnsTrue)
  ui.SameLine()
  if ui.SmallButton("Apply##btnPullRadius") or rEnter then
    runCmd("pull_radius", pullRadiusInput)
  end
  for _, preset in ipairs({ 100, 150, 250, 400 }) do
    ui.SameLine()
    if ui.SmallButton(tostring(preset) .. "##pr" .. tostring(preset)) then
      pullRadiusInput = tostring(preset)
      runCmd("pull_radius", pullRadiusInput)
    end
  end

  ui.Spacing()
  local curPullCount = math.max(1, math.min(5, math.floor((st.pullCount or 1) + 0.5)))
  ui.Text("Mobs Per Pull:")
  ui.SameLine()
  ui.SetNextItemWidth(110 * s)
  if ui.BeginCombo("##pullCount", tostring(curPullCount) .. (curPullCount == 1 and " mob" or " mobs")) then
    for n = 1, 5 do
      local lbl = tostring(n) .. (n == 1 and " mob" or " mobs")
      if ui.Selectable(lbl .. "##pc" .. tostring(n), curPullCount == n) then
        runCmd("pull_count", tostring(n))
      end
    end
    ui.EndCombo()
  end
  if ui.IsItemHovered() then
    ui.SetTooltip("Number of monsters to tag before returning to camp in Pull to Camp mode (1-5)")
  end
end

local function drawOverviewTab(st, s)
  ui.Spacing()

  -- Movement Mode + Assist/Follow targets
  ui.Text("Movement Mode:")
  ui.SameLine()
  ui.SetNextItemWidth(170 * s)
  local curMode = st.movementMode or "None"
  if ui.BeginCombo("##moveMode", curMode) then
    for _, m in ipairs(MOVEMENT_MODES) do
      if ui.Selectable(m, m == curMode) then
        runCmd("movement_mode", m)
      end
    end
    ui.EndCombo()
  end

  ui.SameLine()
  ui.SetNextItemWidth(145 * s)
  local aTxt, aEnter = ui.InputTextWithHint("##assistTarget", "Assist (main_assist/name)", assistInput, 64,
    ui.InputTextFlags.EnterReturnsTrue)
  assistInput = aTxt
  ui.SameLine()
  if ui.SmallButton("Set Assist") or aEnter then
    runCmd("assist_target", assistInput == "" and "none" or assistInput)
  end

  ui.SameLine()
  ui.SetNextItemWidth(135 * s)
  local fTxt, fEnter = ui.InputTextWithHint("##followTarget", "Follow target", followInput, 64,
    ui.InputTextFlags.EnterReturnsTrue)
  followInput = fTxt
  ui.SameLine()
  if ui.SmallButton("Set Follow") or fEnter then
    local requestedFollow = followInput == "" and "none" or followInput
    if runCmd("follow_target", requestedFollow) then
      -- Keep the visible field in sync immediately; CombatStatus will also
      -- refresh it after a tab/window switch.
      followInput = requestedFollow == "none" and "" or requestedFollow
    end
  end

  -- Threshold & distance sliders
  ui.Spacing()
  local colW = math.max(180 * s, ui.GetContentRegionAvail() * 0.48)
  ui.SetNextItemWidth(colW)
  local retHp, retCh = ui.SliderInt("Retreat HP %##retHp", st.retreatHpPct or 20, 0, 95, "%d%%")
  if retCh then runCmd("retreat_hp_pct", tostring(retHp)) end
  ui.SameLine()
  ui.SetNextItemWidth(colW)
  local engHp, engCh = ui.SliderInt("Engage Max Target HP %##engHp", st.engageAtHpPct or 99, 1, 100, "%d%%")
  if engCh then runCmd("engage_at_hp_pct", tostring(engHp)) end

  ui.SetNextItemWidth(colW)
  local ar, arCh = ui.SliderFloat("Assist Range##ar", st.assistRange or 120, 10, 300, "%.0f")
  if arCh then runCmd("assist_range", string.format("%.1f", ar)) end
  ui.SameLine()
  ui.SetNextItemWidth(colW)
  local mr, mrCh = ui.SliderFloat("Melee Range##mr", st.meleeRange or 12, 4, 40, "%.1f")
  if mrCh then runCmd("melee_range", string.format("%.1f", mr)) end

  ui.SetNextItemWidth(colW)
  local rmin, rminCh = ui.SliderFloat("Ranged Min##rmin", st.rangedMinRange or 25, 0, 200, "%.0f")
  if rminCh then runCmd("ranged_min_range", string.format("%.1f", rmin)) end
  ui.SameLine()
  ui.SetNextItemWidth(colW)
  local rmax, rmaxCh = ui.SliderFloat("Ranged Max##rmax", st.rangedMaxRange or 110, 20, 300, "%.0f")
  if rmaxCh then runCmd("ranged_max_range", string.format("%.1f", rmax)) end

  ui.SetNextItemWidth(colW)
  local fd, fdCh = ui.SliderFloat("Follow Dist##fd", st.followDistance or 18, 5, 100, "%.0f")
  if fdCh then runCmd("follow_distance", string.format("%.1f", fd)) end
  ui.SameLine()
  ui.SetNextItemWidth(colW)
  local dd, ddCh = ui.SliderFloat("Disengage Dist##dd", st.disengageDistance or 45, 10, 200, "%.0f")
  if ddCh then runCmd("disengage_distance", string.format("%.1f", dd)) end

  ui.Spacing()
  colored(C.heading or C.accent, "Active Combat Rules")
  local flags = ui.TableFlags.RowBg | ui.TableFlags.ScrollY | ui.TableFlags.SizingStretchProp | ui.TableFlags.BordersInnerV
  if ui.BeginTable("##combatRules", 6, flags, 0, 0) then
    ui.TableSetupColumn("On", ui.TableColumnFlags.WidthFixed, 34 * s)
    ui.TableSetupColumn("Pri", ui.TableColumnFlags.WidthFixed, 34 * s)
    ui.TableSetupColumn("Rule", ui.TableColumnFlags.WidthStretch, 0.9)
    ui.TableSetupColumn("Spell / Ability", ui.TableColumnFlags.WidthStretch, 1.3)
    ui.TableSetupColumn("Action", ui.TableColumnFlags.WidthFixed, 85 * s)
    ui.TableSetupColumn("Condition", ui.TableColumnFlags.WidthFixed, 105 * s)
    ui.TableHeadersRow()

    for idx, r in ipairs(st.rules or {}) do
      ui.PushID("rule_" .. idx)
      ui.TableNextRow()
      ui.TableNextColumn()
      local en, ch = ui.Checkbox("##en", r.enabled == true)
      if ch then runCmd("toggle_rule", tostring(idx)) end
      ui.TableNextColumn()
      colored(C.muted, tostring(r.priority or 0))
      ui.TableNextColumn()
      colored(r.enabled and C.text or C.faint, r.name or "")
      ui.TableNextColumn()
      colored(r.enabled and C.text or C.faint, r.spell or "")
      ui.TableNextColumn()
      colored(C.muted, r.action or "")
      ui.TableNextColumn()
      colored(C.muted, (r.target or "") .. " / " .. (r.condition or ""))
      ui.PopID()
    end
    ui.EndTable()
  end
end

local function drawLoadoutTab(st, s)
  ui.Spacing()
  if st.autoLoadout then
    colored(C.bad or C.danger, "AUTO LOADOUT ENABLED: Missing or manually changed gems WILL be overwritten (out of combat).")
  else
    colored(C.good, "Manual Gem Protection ACTIVE: Hailstone will NOT overwrite manually changed gems.")
  end

  local missingCount = #(st.missingSpells or {})
  local manualCount = #(st.manuallyChangedGems or {})
  local unknownCount = #(st.unknownSpells or {})
  local levelCount = #(st.levelRestrictedSpells or {})
  local dataCount = #(st.missingSpellData or {})
  local failCount = #(st.failedMemorizations or {})
  colored(C.muted, string.format(
    "Missing: %d  |  Manual (protected): %d  |  Unavailable: %d  |  Level-restricted: %d  |  Missing data: %d",
    missingCount, manualCount, unknownCount, levelCount, dataCount))
  ui.SameLine()
  if ui.SmallButton("Rememorize Missing Now") then
    runCmd("rememorize_now")
  end
  if ui.IsItemHovered() then
    ui.SetTooltip("Memorizes missing desired spells into empty slots while idle/out of combat (skips manually changed gems unless Auto Loadout is enabled)")
  end

  if failCount > 0 then
    colored(C.danger, "Failed memorizations: " .. table.concat(st.failedMemorizations, "  |  "))
  end

  ui.Spacing()
  local flags = ui.TableFlags.RowBg | ui.TableFlags.ScrollY | ui.TableFlags.SizingStretchProp | ui.TableFlags.BordersInnerV
  if ui.BeginTable("##combatLoadout", 6, flags, 0, 0) then
    ui.TableSetupColumn("Gem", ui.TableColumnFlags.WidthFixed, 36 * s)
    ui.TableSetupColumn("Desired Spec", ui.TableColumnFlags.WidthStretch, 1.1)
    ui.TableSetupColumn("Resolved", ui.TableColumnFlags.WidthStretch, 1.0)
    ui.TableSetupColumn("Current Gem", ui.TableColumnFlags.WidthStretch, 1.0)
    ui.TableSetupColumn("Status", ui.TableColumnFlags.WidthFixed, 108 * s)
    ui.TableSetupColumn("Diagnostic", ui.TableColumnFlags.WidthStretch, 1.2)
    ui.TableHeadersRow()

    for _, slot in ipairs(st.loadout or {}) do
      ui.TableNextRow()
      ui.TableNextColumn()
      colored(C.muted, tostring(slot.gem or 0))
      ui.TableNextColumn()
      colored(C.text, slot.desired or "")
      ui.TableNextColumn()
      colored(slot.resolved ~= "" and C.text or C.faint, slot.resolved ~= "" and slot.resolved or "(not found)")
      ui.TableNextColumn()
      colored(slot.current ~= "" and C.text or C.faint, slot.current ~= "" and slot.current or "<empty>")
      ui.TableNextColumn()
      local status = slot.status or ""
      colored(colorByName(GEM_COLORS[status] or "muted"), status)
      ui.TableNextColumn()
      local diag = slot.diagnostic or ""
      if diag == "" and (slot.requiredLevel or 0) > 0 then
        diag = string.format("Requires level %d", slot.requiredLevel)
      end
      colored(diag ~= "" and C.danger or C.faint, diag)
    end
    ui.EndTable()
  end
end

local function drawClientsTab(s, h)
  if not API.commander or not API.commander.Status then
    colored(C.muted, "MQ Commander bridge unavailable.")
    return
  end
  local cst = API.commander.Status()
  if not cst or not cst.available then
    colored(C.muted, "Session bus commander offline.")
    return
  end

  local peers = cst.peers or {}
  local onlineCount = 0
  for _, p in ipairs(peers) do
    if p.online then onlineCount = onlineCount + 1 end
    if not groupInitialized and p.isSelf then
      local g = peerGroup(p)
      selectedGroup = (g >= 1 and g <= 4) and g or 1
      groupInitialized = true
    end
  end
  if not groupInitialized then
    selectedGroup = 1
    groupInitialized = true
  end

  -- Compact Command Row: To Me + Sell Gems & Shop + Gear Audit
  local sortedPeers = {}
  for _, p in ipairs(peers) do
    if (not hideOfflinePeers) or p.online then
      sortedPeers[#sortedPeers + 1] = p
    end
  end
  table.sort(sortedPeers, function(a, b)
    local na = string.lower((a.characterName and a.characterName ~= "") and a.characterName or (a.sessionId or ""))
    local nb = string.lower((b.characterName and b.characterName ~= "") and b.characterName or (b.sessionId or ""))
    return na < nb
  end)
  local toMePreview = string.format("All Online (%d)", #sortedPeers)
  if toMeTarget ~= "all" then
    local found = false
    for _, p in ipairs(sortedPeers) do
      if p.sessionId == toMeTarget then
        local nm = (p.characterName and p.characterName ~= "") and p.characterName or p.sessionId
        local cls = (p.classShort and p.classShort ~= "") and (" (" .. p.classShort .. ")") or ""
        toMePreview = nm .. cls
        found = true
        break
      end
    end
    if not found then toMeTarget = "all" end
  end
  ui.SetNextItemWidth(155 * s)
  if ui.BeginCombo("##toMeCharCombo", toMePreview) then
    if ui.Selectable(string.format("All Online (%d)##toMeAll", #sortedPeers), toMeTarget == "all") then
      toMeTarget = "all"
    end
    for _, p in ipairs(sortedPeers) do
      local nm = (p.characterName and p.characterName ~= "") and p.characterName or p.sessionId
      local cls = (p.classShort and p.classShort ~= "") and (" (" .. p.classShort .. ")") or ""
      local zn = (p.zoneShort and p.zoneShort ~= "") and (" [" .. p.zoneShort .. "]") or ""
      local optLabel = nm .. cls .. zn .. "##toMe_" .. tostring(p.sessionId)
      if ui.Selectable(optLabel, toMeTarget == p.sessionId) then
        toMeTarget = p.sessionId
      end
    end
    ui.EndCombo()
  end
  ui.SameLine()
  ui.PushStyleColor(ui.Col.Button, C.good[1], C.good[2], C.good[3], 0.45)
  ui.PushStyleColor(ui.Col.ButtonHovered, C.good[1], C.good[2], C.good[3], 0.65)
  if ui.Button("To Me##btnToMe") then
    runCommander("to_me", toMeTarget, toMeStopAtEntrance and "1" or "0")
  end
  ui.PopStyleColor(2)
  if ui.IsItemHovered() then
    ui.SetTooltip("Drop everything and bring selected character (or all) to Main Assist via Pocket Porter.")
  end
  ui.SameLine()
  local stopVal, stopCh = ui.Checkbox("Zone-in stop##cbToMeStop", toMeStopAtEntrance)
  if stopCh then toMeStopAtEntrance = stopVal end
  if ui.IsItemHovered() then
    ui.SetTooltip("Checked: stop safely at zone entrance after porting.\nUnchecked: run straight to Main Assist.")
  end
  ui.SameLine()
  ui.PushStyleColor(ui.Col.Button, C.gold[1], C.gold[2], C.gold[3], 0.35)
  ui.PushStyleColor(ui.Col.ButtonHovered, C.gold[1], C.gold[2], C.gold[3], 0.55)
  if ui.Button("Sell Gems##btnSellGems") then
    runCommander("sell_gems", toMeTarget, "")
  end
  ui.PopStyleColor(2)
  if ui.IsItemHovered() then
    ui.SetTooltip("Port to The Nexus (nexus), sell all gems & chests, buy Noobie Item v2 / Bridle if needed, then run Gear Audit.")
  end
  ui.SameLine()
  if ui.Button("Gear Audit##btnGearAudit") then
    runCommander("gear_audit", toMeTarget, "")
  end
  if ui.IsItemHovered() then
    ui.SetTooltip("Equip better armor (destroy lesser), equip better weapons (keep old in bag), and equip Noobie Item v2.")
  end
  ui.SameLine()
  ui.PushStyleColor(ui.Col.Button, C.danger[1] * 0.72, C.danger[2] * 0.35, C.danger[3] * 0.20, 0.90)
  ui.PushStyleColor(ui.Col.ButtonHovered, C.danger[1], C.danger[2] * 0.45, C.danger[3] * 0.25, 1.0)
  if ui.Button("Melee Engage##btnMeleeEngage") then
    runCommander("melee_engage", "all", "")
  end
  ui.PopStyleColor(2)
  if ui.IsItemHovered() then
    ui.SetTooltip("Send all melee classes (WAR/PAL/SHD/MNK/ROG/RNG/BRD/BST/BER) straight into melee range of the Main Assist's target and attack.")
  end
  ui.SameLine()
  ui.PushStyleColor(ui.Col.Button, C.good[1] * 0.45, C.good[2] * 0.65, C.good[3] * 0.35, 0.90)
  ui.PushStyleColor(ui.Col.ButtonHovered, C.good[1] * 0.55, C.good[2] * 0.80, C.good[3] * 0.45, 1.0)
  if ui.Button("Loot (Dunos)##btnLootDunos") then
    if API.epic and API.epic.Do then
      API.epic.Do("check_corpses_all")
    end
  end
  ui.PopStyleColor(2)
  if ui.IsItemHovered() then
    ui.SetTooltip("Trigger Master Looter (Dunos) to inspect nearby corpses, loot gems/chests/upgrades, and call raid members for epic items & gear upgrades.")
  end

  -- Single Compact Row: Group Filter Buttons + Online Count + Auto-Headless + Online Only
  local groupTabs = {
    { 1, "G1" }, { 2, "G2" }, { 3, "G3" }, { 4, "G4" }, { 0, "All" },
  }
  for i, g in ipairs(groupTabs) do
    if i > 1 then ui.SameLine() end
    local active = (selectedGroup == g[1])
    if active then
      ui.PushStyleColor(ui.Col.Button, C.accent[1], C.accent[2], C.accent[3], 0.55)
      ui.PushStyleColor(ui.Col.ButtonHovered, C.accent[1], C.accent[2], C.accent[3], 0.75)
    end
    if ui.SmallButton(g[2] .. "##grpTab_" .. tostring(g[1])) then
      selectedGroup = g[1]
    end
    if active then ui.PopStyleColor(2) end
  end
  ui.SameLine()
  colored(cst.busConnected and C.good or C.gold, string.format(" %d/%d", onlineCount, #peers))
  ui.SameLine()
  local ah, ahCh = ui.Checkbox("Auto-BG##cmdAutoHeadless", cst.autoHeadlessOthers == true)
  if ahCh then runCommander("set_auto_headless", "", ah and "1" or "0") end
  if ui.IsItemHovered() then
    ui.SetTooltip("Auto-Headless Others: demote previously active client to Headless when switching tabs")
  end
  ui.SameLine()
  local ho, hoCh = ui.Checkbox("Online##cmdHideOffline", hideOfflinePeers)
  if hoCh then hideOfflinePeers = ho end

  -- Compact 4-per-row Clickable Character Pills for the Selected Group
  local shownIdx = 0
  for idx, p in ipairs(sortedPeers) do
    if selectedGroup == 0 or peerGroup(p) == selectedGroup then
      shownIdx = shownIdx + 1
      if shownIdx > 1 and ((shownIdx - 1) % 4 ~= 0) then ui.SameLine() end
      ui.PushID("ptab_" .. tostring(idx))
      local assistColor, assistText, assistTip = assistIndicator(p)
      colored(assistColor, "●")
      if ui.IsItemHovered() then ui.SetTooltip(assistTip) end
      ui.SameLine(0, 3 * s)
      local nm = (p.characterName ~= "" and p.characterName or p.sessionId)
      local cls = (p.classShort ~= "" and (" (" .. p.classShort .. ")") or "")
      local label = nm .. cls .. (p.isLive and " *" or "")
      if p.isLive then
        ui.PushStyleColor(ui.Col.Button, C.good[1], C.good[2], C.good[3], 0.45)
        ui.PushStyleColor(ui.Col.ButtonHovered, C.good[1], C.good[2], C.good[3], 0.65)
      end
      if ui.SmallButton(label) then
        runCommander("switch_tab", p.sessionId, "")
      end
      if p.isLive then ui.PopStyleColor(2) end
      if ui.IsItemHovered() then
        ui.SetTooltip(string.format("Click to switch live view to %s (opens Combat GUI)\nAssist: %s  |  Zone: %s  |  Combat: %s  |  Engine: %s",
          nm, assistText,
          p.zoneShort ~= "" and p.zoneShort or "offline",
          p.combatState or "Idle",
          engineLabel(p) ~= "" and engineLabel(p) or "unresolved"))
      end
      ui.PopID()
    end
  end

  -- Compact Connected Clients Roster Table
  local tflags = ui.TableFlags.RowBg | ui.TableFlags.ScrollY | ui.TableFlags.SizingStretchProp | ui.TableFlags.BordersInnerV
  local rosterH = math.max(105, math.min(165, (h or 470) * 0.34))
  if ui.BeginTable("##commanderPeers", 9, tflags, 0, rosterH) then
    ui.TableSetupColumn("Character", ui.TableColumnFlags.WidthStretch, 1.0)
    ui.TableSetupColumn("Class", ui.TableColumnFlags.WidthFixed, 44 * s)
    ui.TableSetupColumn("Lvl", ui.TableColumnFlags.WidthFixed, 34 * s)
    ui.TableSetupColumn("Zone", ui.TableColumnFlags.WidthStretch, 0.8)
    ui.TableSetupColumn("Conn", ui.TableColumnFlags.WidthFixed, 62 * s)
    ui.TableSetupColumn("Combat", ui.TableColumnFlags.WidthFixed, 70 * s)
    ui.TableSetupColumn("Script", ui.TableColumnFlags.WidthFixed, 76 * s)
    ui.TableSetupColumn("Mode", ui.TableColumnFlags.WidthFixed, 68 * s)
    ui.TableSetupColumn("Actions", ui.TableColumnFlags.WidthFixed, 236 * s)
    ui.TableHeadersRow()

    for idx, p in ipairs(sortedPeers) do
      if selectedGroup == 0 or peerGroup(p) == selectedGroup then
      ui.PushID("peer_" .. tostring(idx))
      ui.TableNextRow()
      ui.TableNextColumn()
      local eng = engineLabel(p)
      colored(p.isSelf and C.accent or C.text,
        (p.characterName ~= "" and p.characterName or p.sessionId) .. (eng ~= "" and ("  [" .. eng .. "]") or ""))
      ui.TableNextColumn()
      colored(C.muted, p.classShort or "")
      ui.TableNextColumn()
      colored(C.muted, tostring(p.level or 0))
      ui.TableNextColumn()
      colored(C.text, p.zoneShort ~= "" and p.zoneShort or "-")
      ui.TableNextColumn()
      colored(p.online and C.good or C.gold, p.connectionState ~= "" and p.connectionState or (p.online and "in_game" or "offline"))
      ui.TableNextColumn()
      local assistColor, assistText, assistTip = assistIndicator(p)
      colored(assistColor, "● " .. assistText)
      if ui.IsItemHovered() then ui.SetTooltip(assistTip) end
      ui.TableNextColumn()
      local sc = (p.scriptState == "error" and C.danger) or ((p.scriptState == "RUNNING" or p.scriptState == "running") and C.good or C.muted)
      if p.combatEngine == "NativeHailstone" and string.lower(p.scriptState or "") == "running" then sc = C.gold end
      colored(sc, (p.scriptName ~= "" and (p.scriptName .. ":") or "") .. (p.scriptState ~= "" and p.scriptState or "stopped"))
      if ui.IsItemHovered() then
        local tip = engineTooltip(p, p.scriptState)
        if tip ~= "" then ui.SetTooltip(tip) end
      end
      ui.TableNextColumn()
      colored(p.isLive and C.good or C.faint, p.isLive and "Live" or "Headless")
      ui.TableNextColumn()
      if ui.SmallButton("Live") then runCommander("make_live", p.sessionId, "") end
      ui.SameLine()
      if ui.SmallButton("BG") then runCommander("make_headless", p.sessionId, "") end
      ui.SameLine()
      if ui.SmallButton("Follow") then
        local ok = runCommander("follow", p.sessionId, cst.characterName or "")
        if ok and p.isSelf then followInput = cst.characterName or "" end
      end
      ui.SameLine()
      if ui.SmallButton("Stop") then runCommander("stop", p.sessionId, "") end
      ui.SameLine()
      if ui.SmallButton("Restart") then runCommander("restart_script", p.sessionId, scriptArgInput) end
      ui.PopID()
      end
    end
    ui.EndTable()
  end

  -- MQ Commander Group Controls
  ui.Spacing()
  ui.SeparatorText("MQ Commander Group Controls")

  ui.Text("Target Scope:")
  ui.SameLine()
  ui.SetNextItemWidth(120 * s)
  if ui.BeginCombo("##cmdScope", cmdScope) then
    if ui.Selectable("all", cmdScope == "all") then cmdScope = "all" end
    if ui.Selectable("others", cmdScope == "others") then cmdScope = "others" end
    for _, p in ipairs(peers) do
      local id = p.sessionId or ""
      local disp = (p.characterName ~= "" and p.characterName or id) .. " (" .. id .. ")"
      if ui.Selectable(disp, cmdScope == id) then cmdScope = id end
    end
    ui.EndCombo()
  end

  ui.SameLine()
  ui.Text("Profile:")
  ui.SameLine()
  ui.SetNextItemWidth(130 * s)
  local profs = cst.availableProfiles or { "Main Tank", "Caster Group", "Melee Group", "Raid", "Solo" }
  if ui.BeginCombo("##cmdProfile", selectedProfile) then
    for _, pr in ipairs(profs) do
      if ui.Selectable(pr, pr == selectedProfile) then selectedProfile = pr end
    end
    ui.EndCombo()
  end
  ui.SameLine()
  if ui.SmallButton("Apply / Reload Profile") then
    runCommander("apply_profile", cmdScope, selectedProfile)
  end
  ui.SameLine()
  ui.SetNextItemWidth(85 * s)
  scriptArgInput = ui.InputTextWithHint("##cmdScript", "script", scriptArgInput, 32)

  -- Group action buttons row 1
  if ui.SmallButton("Follow Me") then runCommander("follow", cmdScope, cst.characterName or "") end
  ui.SameLine()
  if ui.SmallButton("Stop Follow") then runCommander("stop_follow", cmdScope, "") end
  ui.SameLine()
  if ui.SmallButton("Assist Me") then runCommander("assist", cmdScope, cst.characterName or "") end
  ui.SameLine()
  if ui.SmallButton("All Assist Me") then runCommander("all_assist_me", "all", "") end
  ui.SameLine()
  if ui.SmallButton("Attack On") then runCommander("attack_on", cmdScope, "") end
  ui.SameLine()
  if ui.SmallButton("Attack Off") then runCommander("attack_off", cmdScope, "") end
  ui.SameLine()
  if ui.SmallButton("Pause Script") then runCommander("pause_script", cmdScope, scriptArgInput) end
  ui.SameLine()
  if ui.SmallButton("Resume Script") then runCommander("resume_script", cmdScope, scriptArgInput) end

  -- Group action buttons row 2
  if ui.SmallButton("Reload Spells") then runCommander("reload_spells", cmdScope, "") end
  ui.SameLine()
  if ui.SmallButton("Reload All Combat") then runCommander("reload_all", "all", "") end
  ui.SameLine()
  if ui.SmallButton("Camp") then runCommander("camp", cmdScope, "") end
  ui.SameLine()
  if ui.SmallButton("Return to Bind") then runCommander("return_to_bind", cmdScope, "") end
  ui.SameLine()
  if ui.SmallButton("TP To Me (Safe)") then runCommander("tp_to_me", cmdScope, cst.characterName or "") end
  if ui.IsItemHovered() then ui.SetTooltip("Uses only existing server-authorized safe teleport commands (never forges position packets)") end
  ui.SameLine()
  if ui.SmallButton("TP Here (Safe)") then runCommander("tp_here", cmdScope, "") end
  if ui.IsItemHovered() then ui.SetTooltip("Uses only existing server-authorized safe teleport commands (never forges position packets)") end
  ui.SameLine()
  if ui.SmallButton("Spell Lineups") then API.windows.Show("SpellLineupsWnd", true) end
  if ui.IsItemHovered() then ui.SetTooltip("Open Spell Lineups (Combat, Regular Combat, Boss Mode)") end

  -- Command Acknowledgements / Failure / Timeout Log
  ui.Spacing()
  colored(C.heading or C.accent, "Command Acknowledgements & Diagnostics")
  ui.SameLine()
  if ui.SmallButton("Clear ACKs") then runCommander("clear_acks", "", "") end

  local acks = cst.trackedCommands or {}
  if ui.BeginTable("##commanderAcks", 5, tflags, 0, 0) then
    ui.TableSetupColumn("Seq", ui.TableColumnFlags.WidthFixed, 42 * s)
    ui.TableSetupColumn("Target", ui.TableColumnFlags.WidthFixed, 86 * s)
    ui.TableSetupColumn("Command", ui.TableColumnFlags.WidthStretch, 1.0)
    ui.TableSetupColumn("Status", ui.TableColumnFlags.WidthFixed, 74 * s)
    ui.TableSetupColumn("Detail / Failure Reason", ui.TableColumnFlags.WidthStretch, 1.4)
    ui.TableHeadersRow()
    for i = #acks, 1, -1 do
      local a = acks[i]
      ui.TableNextRow()
      ui.TableNextColumn()
      colored(C.faint, tostring(a.seq or 0))
      ui.TableNextColumn()
      colored(C.muted, a.target or "")
      ui.TableNextColumn()
      colored(C.text, a.command or "")
      ui.TableNextColumn()
      colored(colorByName(ACK_COLORS[a.status] or "muted"), a.status or "")
      ui.TableNextColumn()
      colored((a.status == "Failed" or a.status == "TimedOut") and C.danger or C.text, a.detail or "")
    end
    ui.EndTable()
  end
end

local function drawLogTab(st, s)
  ui.Spacing()
  if ui.SmallButton("Clear Logs") then runCmd("clear_logs") end
  ui.SameLine()
  colored(C.muted, "Profile: " .. (st.profilePath ~= "" and st.profilePath or "(built-in defaults)"))

  local availW, availH = ui.GetContentRegionAvail()
  local topH = math.max(110 * s, availH * 0.46)
  local flags = ui.TableFlags.RowBg | ui.TableFlags.ScrollY | ui.TableFlags.SizingStretchProp

  colored(C.heading or C.accent, "State Transitions")
  if ui.BeginTable("##combatTransitions", 4, flags, availW, topH) then
    ui.TableSetupColumn("Time", ui.TableColumnFlags.WidthFixed, 68 * s)
    ui.TableSetupColumn("From", ui.TableColumnFlags.WidthFixed, 95 * s)
    ui.TableSetupColumn("To", ui.TableColumnFlags.WidthFixed, 105 * s)
    ui.TableSetupColumn("Reason", ui.TableColumnFlags.WidthStretch, 1.0)
    ui.TableHeadersRow()

    local tr = st.transitions or {}
    for i = #tr, 1, -1 do
      local t = tr[i]
      ui.TableNextRow()
      ui.TableNextColumn()
      colored(C.faint, string.format("%.1fs", (t.timeMs or 0) / 1000.0))
      ui.TableNextColumn()
      colored(C.muted, t.from or "")
      ui.TableNextColumn()
      colored(colorByName(STATE_COLORS[t.to] or "text"), t.to or "")
      ui.TableNextColumn()
      colored(C.text, t.reason or "")
    end
    ui.EndTable()
  end

  ui.Spacing()
  colored(C.heading or C.accent, "Action & Dry-Run Log")
  if ui.BeginTable("##combatActions", 4, flags, 0, 0) then
    ui.TableSetupColumn("Time", ui.TableColumnFlags.WidthFixed, 68 * s)
    ui.TableSetupColumn("Mode", ui.TableColumnFlags.WidthFixed, 72 * s)
    ui.TableSetupColumn("Category", ui.TableColumnFlags.WidthFixed, 90 * s)
    ui.TableSetupColumn("Detail", ui.TableColumnFlags.WidthStretch, 1.0)
    ui.TableHeadersRow()

    local acts = st.actions or {}
    for i = #acts, 1, -1 do
      local a = acts[i]
      ui.TableNextRow()
      ui.TableNextColumn()
      colored(C.faint, string.format("%.1fs", (a.timeMs or 0) / 1000.0))
      ui.TableNextColumn()
      colored(a.dryRun and C.gold or C.good, a.dryRun and "DRY-RUN" or "LIVE")
      ui.TableNextColumn()
      colored(C.muted, a.category or "")
      ui.TableNextColumn()
      colored(C.text, a.detail or "")
    end
    ui.EndTable()
  end
end

local function drawLootDecisionsTab(s)
  local diags = (API.epic and API.epic.Audit and API.epic.Audit()) or {}
  if ui.SmallButton("Clear##lootDecClr") then
    if API.epic and API.epic.Do then API.epic.Do("clear_diagnostics") end
  end
  ui.SameLine()
  local valOnly, chOnly = ui.Checkbox("Looted Only##lootDecOnly", lootOnlyLoots)
  if chOnly then lootOnlyLoots = valOnly end
  ui.SameLine()
  ui.SetNextItemWidth(180 * s)
  lootFilterInput = ui.InputTextWithHint("##lootDecFilt", "Filter char / item / reason...", lootFilterInput, 64) or ""

  local needle = string.lower(lootFilterInput or "")
  local filtered = {}
  for i = #diags, 1, -1 do
    local d = diags[i]
    local dec = d.decision or ""
    local isLoot = (string.sub(dec, 1, 4) == "Loot")
    if (not lootOnlyLoots) or isLoot then
      if needle == "" then
        filtered[#filtered + 1] = d
      else
        local hay = string.lower(
          (d.character or "") .. " " .. (d.classShort or "") .. " " ..
          (d.itemName or "") .. " " .. dec .. " " ..
          (d.recipient or "") .. " " .. (d.reason or "")
        )
        if string.find(hay, needle, 1, true) then
          filtered[#filtered + 1] = d
        end
      end
    end
  end

  ui.SameLine()
  colored(C.muted, string.format("Showing %d of %d decisions (all connected clients)", #filtered, #diags))
  ui.Separator()

  local tflags = ui.TableFlags.RowBg | ui.TableFlags.BordersInnerV | ui.TableFlags.ScrollY | ui.TableFlags.SizingStretchProp
  if ui.BeginTable("##lootDecisionsTbl", 6, tflags, 0, 0) then
    ui.TableSetupColumn("Character", ui.TableColumnFlags.WidthFixed, 125 * s)
    ui.TableSetupColumn("Item", ui.TableColumnFlags.WidthFixed, 175 * s)
    ui.TableSetupColumn("Decision", ui.TableColumnFlags.WidthFixed, 155 * s)
    ui.TableSetupColumn("Recipient", ui.TableColumnFlags.WidthFixed, 95 * s)
    ui.TableSetupColumn("Mode", ui.TableColumnFlags.WidthFixed, 48 * s)
    ui.TableSetupColumn("Reason", ui.TableColumnFlags.WidthStretch, 1.5)
    ui.TableHeadersRow()
    for _, d in ipairs(filtered) do
      local dec = d.decision or "-"
      local decColor = C.muted
      if string.sub(dec, 1, 4) == "Loot" then
        decColor = C.good
      elseif string.find(dec, "Manual", 1, true) or string.find(dec, "Defer", 1, true) then
        decColor = C.gold
      end
      local who = (d.character and d.character ~= "") and d.character or "-"
      if d.classShort and d.classShort ~= "" then
        who = who .. " (" .. d.classShort .. ")"
      end
      ui.TableNextRow()
      ui.TableNextColumn()
      colored(C.text, who)
      ui.TableNextColumn()
      colored(C.text, d.itemName or "-")
      ui.TableNextColumn()
      colored(decColor, dec)
      ui.TableNextColumn()
      colored(C.good, (d.recipient and d.recipient ~= "") and d.recipient or "-")
      ui.TableNextColumn()
      colored(d.dryRun and C.gold or C.muted, d.dryRun and "DRY" or "LIVE")
      ui.TableNextColumn()
      colored(C.muted, d.reason or "-")
    end
    ui.EndTable()
  end
end

local whoNeedsOnlyMissing = true

local EPIC_15_DROPS = {
  { id = 99701, label = "Page 1",        boss = "Gem Cutter",            zone = "potimea" },
  { id = 99702, label = "Page 2",        boss = "S",                     zone = "potimea" },
  { id = 99703, label = "Page 3",        boss = "Lockjaw's Big Brother", zone = "potimea" },
  { id = 99704, label = "Page 4",        boss = "Stampy",                zone = "potimea" },
  { id = 99705, label = "Page 5",        boss = "Eight Eyes",            zone = "potimea" },
  { id = 99706, label = "Page 6",        boss = "Silver Knight",         zone = "potimea" },
  { id = 99707, label = "Page 7",        boss = "Warlord Statue",        zone = "potimea" },
  { id = 99708, label = "Page 8",        boss = "Jinny",                 zone = "potimea" },
  { id = 99709, label = "Page 9",        boss = "The Eternal",           zone = "potimea" },
  { id = 99710, label = "Page 10",       boss = "Dragon Slave",          zone = "potimea" },
  { id = 99700, label = "Epic 1.5 Book", boss = "Terrorantula",          zone = "sro"     },
}

local function drawWhoNeedsWhatTab(s)
  if ui.SmallButton("Scan & Reconcile All##wnwScan") then
    if API.epic and API.epic.Do then API.epic.Do("scan_all") end
  end
  ui.SameLine()
  local vOnly, chOnly = ui.Checkbox("Still Needed Only##wnwOnly", whoNeedsOnlyMissing)
  if chOnly then whoNeedsOnlyMissing = vOnly end

  local epState = (API.epic and API.epic.Status and API.epic.Status()) or {}
  local profiles = epState.profiles or {}

  local byItem = {}
  for _, d in ipairs(EPIC_15_DROPS) do byItem[d.id] = {} end
  local byChar = {}
  local completedCount = 0

  for _, p in ipairs(profiles) do
    if p.hasCompletedEpic then
      completedCount = completedCount + 1
    else
      local missingList = {}
      local ownedPages = 0
      local hasBook = false
      for _, it in ipairs(p.requiredItems or {}) do
        local iid = it.itemId or 0
        if iid == 99700 then
          if (it.ownedQty or 0) > 0 then hasBook = true end
        elseif iid >= 99701 and iid <= 99710 then
          if (it.ownedQty or 0) > 0 then ownedPages = ownedPages + 1 end
        end
        if (it.missingQty or 0) > 0 and byItem[iid] then
          byItem[iid][#byItem[iid] + 1] = p.character or "?"
          missingList[#missingList + 1] = (iid == 99700) and "Book" or (it.itemName or "?")
        end
      end
      if #missingList > 0 then
        byChar[#byChar + 1] = {
          character = p.character or "?",
          classShort = p.classShort or "?",
          hasBook = hasBook,
          ownedPages = ownedPages,
          missingText = table.concat(missingList, ", "),
        }
      end
    end
  end

  table.sort(byChar, function(a, b) return a.character < b.character end)
  for _, list in pairs(byItem) do table.sort(list) end

  ui.SameLine()
  colored(C.muted, string.format("%d needing Epic 1.5 | %d completed", #byChar, completedCount))
  ui.Separator()

  local tflags = ui.TableFlags.RowBg | ui.TableFlags.BordersInnerV | ui.TableFlags.ScrollY | ui.TableFlags.SizingStretchProp
  colored(C.accent, "By Page / Monster")
  if ui.BeginTable("##wnwByItem", 5, tflags, 0, 175 * s) then
    ui.TableSetupColumn("Item", ui.TableColumnFlags.WidthFixed, 92 * s)
    ui.TableSetupColumn("Monster / Boss", ui.TableColumnFlags.WidthFixed, 148 * s)
    ui.TableSetupColumn("Zone", ui.TableColumnFlags.WidthFixed, 58 * s)
    ui.TableSetupColumn("Need", ui.TableColumnFlags.WidthFixed, 38 * s)
    ui.TableSetupColumn("Characters Who Need It", ui.TableColumnFlags.WidthStretch, 1.5)
    ui.TableHeadersRow()
    for _, d in ipairs(EPIC_15_DROPS) do
      local list = byItem[d.id] or {}
      if (not whoNeedsOnlyMissing) or #list > 0 then
        ui.TableNextRow()
        ui.TableNextColumn()
        colored(#list > 0 and C.gold or C.good, d.label)
        ui.TableNextColumn()
        colored(C.text, d.boss)
        ui.TableNextColumn()
        colored(C.muted, d.zone)
        ui.TableNextColumn()
        colored(#list > 0 and C.gold or C.good, tostring(#list))
        ui.TableNextColumn()
        if #list > 0 then
          colored(C.text, table.concat(list, ", "))
        else
          colored(C.good, "Done (all complete)")
        end
      end
    end
    ui.EndTable()
  end

  ui.Spacing()
  colored(C.accent, "By Character")
  if ui.BeginTable("##wnwByChar", 5, tflags, 0, 0) then
    ui.TableSetupColumn("Character", ui.TableColumnFlags.WidthFixed, 110 * s)
    ui.TableSetupColumn("Cls", ui.TableColumnFlags.WidthFixed, 36 * s)
    ui.TableSetupColumn("Book", ui.TableColumnFlags.WidthFixed, 44 * s)
    ui.TableSetupColumn("Pages", ui.TableColumnFlags.WidthFixed, 48 * s)
    ui.TableSetupColumn("Still Needs", ui.TableColumnFlags.WidthStretch, 1.5)
    ui.TableHeadersRow()
    for _, c in ipairs(byChar) do
      ui.TableNextRow()
      ui.TableNextColumn()
      colored(C.text, c.character)
      ui.TableNextColumn()
      colored(C.muted, c.classShort)
      ui.TableNextColumn()
      colored(c.hasBook and C.good or C.danger, c.hasBook and "Yes" or "NO")
      ui.TableNextColumn()
      colored(C.text, string.format("%d/10", c.ownedPages))
      ui.TableNextColumn()
      colored(C.gold, c.missingText)
    end
    ui.EndTable()
  end
end

local function drawWindow(x, y, w, h, s)
  local st = API.combat.Status()
  if not st or not st.available then
    colored(C.muted, st and st.idleReason or "Combat controller unavailable.")
    return
  end

  local charTag = (st.characterName or "") .. "@" .. (st.serverName or "")
  if charTag ~= syncedChar then
    syncedChar = charTag
    assistInput = st.assistTarget or ""
    followInput = st.followTarget or ""
    lastStatusFollow = st.followTarget or ""
  elseif (st.followTarget or "") ~= lastStatusFollow then
    -- A commander action may update this client while the window is hidden.
    -- Adopt the new status only when the user has not started editing the
    -- field, so tab/window switches do not leave a stale value displayed.
    if followInput == lastStatusFollow then
      followInput = st.followTarget or ""
    end
    lastStatusFollow = st.followTarget or ""
  end

  -- Prominent Emergency Stop + Control Row
  local estop = st.state == "EmergencyStop"
  ui.PushStyleColor(ui.Col.Button, C.danger[1], C.danger[2], C.danger[3], 0.78)
  ui.PushStyleColor(ui.Col.ButtonHovered, C.danger[1], C.danger[2], C.danger[3], 0.96)
  ui.PushStyleColor(ui.Col.ButtonActive, C.danger[1] * 0.85, C.danger[2] * 0.85, C.danger[3] * 0.85, 1.0)
  if ui.Button("EMERGENCY STOP##combatEstop", 148 * s, 26 * s) then
    runCmd("estop")
  end
  ui.PopStyleColor(3)
  if ui.IsItemHovered() then
    ui.SetTooltip("Immediately halt movement, casting, auto-attack, and recall pet (/estop)")
  end

  ui.SameLine()
  if estop then
    if ui.Button("Reset E-Stop##resetEstop", 105 * s, 26 * s) then
      runCmd("reset_estop")
    end
  elseif not st.running then
    if ui.Button("Start##combatStart", 70 * s, 26 * s) then
      runCmd("start")
    end
  else
    if st.state == "Paused" then
      if ui.Button("Resume##combatResume", 72 * s, 26 * s) then runCmd("resume") end
    else
      if ui.Button("Pause##combatPause", 72 * s, 26 * s) then runCmd("pause") end
    end
    ui.SameLine()
    if ui.Button("Stop##combatStop", 64 * s, 26 * s) then runCmd("stop") end
  end

  ui.SameLine()
  if ui.Button("Reload##combatReload", 64 * s, 26 * s) then
    if runCmd("reload") then
      syncedChar = ""
    end
  end
  ui.SameLine()
  if ui.Button("Save##combatSave", 58 * s, 26 * s) then
    runCmd("save")
  end
  ui.SameLine()
  ui.PushStyleColor(ui.Col.Button, C.good[1] * 0.65, C.good[2] * 0.65, C.good[3] * 0.65, 0.90)
  ui.PushStyleColor(ui.Col.ButtonHovered, C.good[1] * 0.85, C.good[2] * 0.85, C.good[3] * 0.85, 1.0)
  ui.PushStyleColor(ui.Col.ButtonActive, C.good[1], C.good[2], C.good[3], 1.0)
  if ui.Button("Yavaha##combatYavaha", 66 * s, 26 * s) then
    local target = "mq-group1-02"
    if API.commander and API.commander.Status then
      local cst = API.commander.Status()
      for _, p in ipairs((cst and cst.peers) or {}) do
        if string.lower(p.characterName or "") == "yavaha" and p.sessionId and p.sessionId ~= "" then
          target = p.sessionId
          break
        end
      end
    end
    runCommander("switch_tab", target, "")
  end
  ui.PopStyleColor(3)
  if ui.IsItemHovered() then ui.SetTooltip("Switch live view to Yavaha") end

  ui.SameLine()
  local stateColor = colorByName(STATE_COLORS[st.state] or "text")
  colored(stateColor, string.format("  [%s]", st.state or "Idle"))
  ui.SameLine()
  colored(C.muted, string.format("%s (%s) · %s · %s",
    st.characterName ~= "" and st.characterName or "Unknown",
    st.classShort ~= "" and st.classShort or "?",
    st.zoneShort ~= "" and st.zoneShort or "Offline",
    st.role ~= "" and st.role or "Default"))

  -- Compact Target + Status Strip on a single line
  local targetLine = st.targetId and st.targetId ~= 0
    and string.format("Target: %s (%d%%, %.0fu)", st.targetName or "", st.targetHpPct or 0, st.targetDistance or 0)
    or "Target: <none>"
  local assistLine = (st.assistTargetName and st.assistTargetName ~= "")
    and (" | Assist: " .. st.assistTargetName) or ""
  local statusSuffix = ""
  local statusColor = C.text
  if estop then
    statusSuffix = " | E-STOP ACTIVE"
    statusColor = C.danger
  elseif st.state == "Idle" and st.idleReason and st.idleReason ~= "" then
    statusSuffix = " | " .. st.idleReason
    statusColor = C.gold
  elseif st.transitionReason and st.transitionReason ~= "" then
    statusSuffix = " | " .. st.transitionReason
  end
  colored(statusColor, targetLine .. assistLine .. statusSuffix)

  if lastMsg ~= "" then
    colored(lastOk and C.good or C.danger, lastMsg)
  end

  -- Quick safety & mode checkboxes
  ui.Separator()
  checkboxCmd("Dry-Run##cbDry", st.dryRun, "dry_run", "Log decisions without sending attack/cast/move actions")
  ui.SameLine()
  checkboxCmd("Auto Loadout##cbLoadout", st.autoLoadout, "auto_loadout",
    "OFF = never overwrite manually changed gems. ON = overwrite mismatched gems.")
  ui.SameLine()
  checkboxCmd("Remem Missing##cbRemem", st.rememorizeMissing, "rememorize_missing",
    "Safely memorize missing profile spells into empty gem slots")
  ui.SameLine()
  checkboxCmd("Melee##cbMelee", st.allowMeleeAttack, "allow_melee_attack", "Allow melee auto-attack when in range")
  ui.SameLine()
  checkboxCmd("Pet##cbPet", st.allowPetAttack, "allow_pet_attack", "Send pet on valid combat target")
  ui.SameLine()
  checkboxCmd("Abilities##cbAbil", st.useAbilities, "use_abilities", "Allow class abilities (Backstab, Bash, Kick, Taunt)")
  ui.SameLine()
  checkboxCmd("Behind##cbBehind", st.meleeBehind, "melee_behind", "Prefer positioning behind target when melee sticking")
  ui.SameLine()
  checkboxCmd("Manual Pause##cbManualPause", st.pauseOnManualMove, "pause_on_manual_move",
    "Pause combat when player moves/backs away manually")
  ui.Separator()

  if ui.BeginTabBar("##combatTabs") then
    if ui.BeginTabItem("Players / Clients") then
      drawClientsTab(s, h)
      ui.EndTabItem()
    end
    if ui.BeginTabItem("Overview & Rules") then
      drawOverviewTab(st, s)
      ui.EndTabItem()
    end
    if ui.BeginTabItem("Pulling") then
      drawPullingTab(st, s)
      ui.EndTabItem()
    end
    if ui.BeginTabItem("Spell Loadout") then
      drawLoadoutTab(st, s)
      ui.EndTabItem()
    end
    if ui.BeginTabItem("Transitions & Log") then
      drawLogTab(st, s)
      ui.EndTabItem()
    end
    if ui.BeginTabItem("Loot Decisions") then
      drawLootDecisionsTab(s)
      ui.EndTabItem()
    end
    if ui.BeginTabItem("Who Needs What") then
      drawWhoNeedsWhatTab(s)
      ui.EndTabItem()
    end
    if ui.BeginTabItem("Special Functions") then
      sfPanel.draw()
      ui.EndTabItem()
    end
    ui.EndTabBar()
  end
end

ui.window("Combat Controller", function()
  if not API.session.InGame() then return end
  hud.Dialog(WINDOW, "Hailstone Combat", WINDOW_OPTS, drawWindow)
end)

-- Floating Stuck-Toon Alert Popup: appears on ALL clients whenever 1+ box peers are stuck.
-- Clicking any button immediately switches live view straight to that stuck toon (and opens Combat GUI).
ui.window("Stuck Toons Alert", function()
  if not API.session.InGame() then return end
  if not (API.commander and API.commander.Status and API.commander.Do) then return end
  local cst = API.commander.Status()
  if not cst or not cst.available then return end
  local stuck = {}
  for _, p in ipairs(cst.peers or {}) do
    if p.online and p.isStuck then
      stuck[#stuck + 1] = p
    end
  end
  if #stuck == 0 then return end
  table.sort(stuck, function(a, b)
    return string.lower(a.characterName or a.sessionId or "") < string.lower(b.characterName or b.sessionId or "")
  end)
  local s = hud.Scale()
  local vw = ui.GetViewportWidth and ui.GetViewportWidth() or 1280
  ui.SetNextWindowPos(math.max(12 * s, vw - 260 * s), 230 * s, ui.Cond.FirstUseEver)
  local flags = ui.WindowFlags.AlwaysAutoResize | ui.WindowFlags.NoFocusOnAppearing | ui.WindowFlags.NoNav
  ui.PushStyleColor(ui.Col.WindowBg, 0.14, 0.05, 0.05, 0.92)
  ui.PushStyleColor(ui.Col.Border, C.danger[1], C.danger[2], C.danger[3], 0.95)
  if ui.Begin(string.format("Stuck Toons (%d)###StuckToonsAlert", #stuck), nil, flags) then
    for i, p in ipairs(stuck) do
      local nm = (p.characterName and p.characterName ~= "") and p.characterName or p.sessionId
      local cls = (p.classShort and p.classShort ~= "") and (" (" .. p.classShort .. ")") or ""
      local why = (p.stuckReason and p.stuckReason ~= "") and (" [" .. p.stuckReason .. "]") or ""
      ui.PushStyleColor(ui.Col.Button, C.danger[1] * 0.75, C.danger[2] * 0.35, C.danger[3] * 0.25, 0.92)
      ui.PushStyleColor(ui.Col.ButtonHovered, C.danger[1], C.danger[2] * 0.55, C.danger[3] * 0.35, 1.0)
      if ui.Button(string.format("! %s%s%s##stuckBtn_%d", nm, cls, why, i), 220 * s, 26 * s) then
        API.commander.Do("switch_tab", p.sessionId, "")
      end
      ui.PopStyleColor(2)
      if ui.IsItemHovered() then
        ui.SetTooltip(string.format("Click to jump straight to %s (zone: %s)", nm, p.zoneShort or "?"))
      end
    end
  end
  ui.End()
  ui.PopStyleColor(2)
end)
