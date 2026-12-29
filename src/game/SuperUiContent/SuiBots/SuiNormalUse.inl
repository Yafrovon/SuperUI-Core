// [NORMAL-RULES] What a player does for a quest besides killing and fetching: walk into the place (a client reports the area trigger it
// steps into), and use the thing the quest giver handed out on the creature it is meant for (the taming rods). FAULTS 61 and 62.

void AiBotAI::NormalExplore()
{
    uint32 const now = WorldTimer::getMSTime();
    if (WorldTimer::getMSTimeDiff(m_normal.exploreMs, now) < 1000u || !me->IsAlive() || me->IsTaxiFlying())
        return;
    m_normal.exploreMs = now;
    // Filled once, inside the language's own lock for such tables: two maps ask at the same time (FAULTS 54).
    static std::vector<std::pair<uint32, AreaTriggerEntry const*>> const places = []
    {
        std::vector<std::pair<uint32, AreaTriggerEntry const*>> list;
        for (auto const& itr : sObjectMgr.GetAreaTriggersMap())
            if (uint32 const quest = sObjectMgr.GetQuestForAreaTrigger(itr.first))
                list.push_back({ quest, &itr.second });
        return list;
    }();
    for (auto const& place : places)
    {
        AreaTriggerEntry const* at = place.second;
        if (at->map_id != me->GetMapId() || place.first == m_normal.exploredQuest || !me->IsActiveQuest(place.first) ||
            me->GetQuestStatus(place.first) != QUEST_STATUS_INCOMPLETE ||
            !IsPointInAreaTriggerZone(at, me->GetMapId(), me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()))
            continue;
        m_normal.exploredQuest = place.first;
        me->AreaExploredOrEventHappens(place.first);
        CB_HITV(me->GetGUIDLow(), "cpp-normal: walked into a quest's place", place.first);
        char data[96];
        snprintf(data, sizeof(data), "quest=%u|trigger=%u|complete=%u", place.first, at->id,
            me->GetQuestStatus(place.first) == QUEST_STATUS_COMPLETE ? 1u : 0u);
        BridgeSendEvent("QUEST_EXPLORED", data);
    }
}

// Somebody of our party is using a quest's thing on this creature (taming it): it is not to be hurt meanwhile.
// The beast this hunter is taming right now, with the own spell or with a rod.
Unit* AiBotAI::NormalTamed(Player* p)
{
    Spell* s = p->GetClass() == CLASS_HUNTER ? p->GetCurrentSpell(CURRENT_CHANNELED_SPELL) : nullptr;
    return s && (s->m_spellInfo->Id == 1515 || s->m_spellInfo->HasAttribute(SPELL_ATTR_EX2_SPECIAL_TAMING_FLAG)) ? s->m_targets.getUnitTarget() : nullptr;
}

bool AiBotAI::NormalFriendUses(Unit const* target) const
{
    Group* g = me->GetGroup();
    if (!g) return false;
    for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
    {
        Player* p = ref->getSource();
        if (!p || p == me || !p->IsInMap(me)) continue;
        if (NormalTamed(p) == target) return true;
        AiBotAI const* ai = dynamic_cast<AiBotAI const*>(p->AI());
        if (ai && ai->m_normal.useItem && ai->m_normal.useTarget == target->GetObjectGuid()) return true;
    }
    return false;
}

// The thing in our bags whose use casts this spell.
Item* AiBotAI::NormalItemFor(uint32 spell)
{
    Item* found = nullptr;
    SuiNormal::ForItems(me, [&](Item* it)
    {
        for (auto const& use : it->GetProto()->Spells)
            if (use.SpellId == spell && use.SpellTrigger == ITEM_SPELLTRIGGER_ON_USE) found = it;
    });
    return found;
}

void AiBotAI::NormalUse(int quest, int item, int entry, bool call)
{
    auto& n = m_normal;
    if (quest <= 0 || item <= 0 || entry <= 0)
    {
        BridgeSendEvent("QUEST_USE_FAIL", "reason=bad_payload");
        return;
    }
    CancelPendingNpcInteraction("quest_use");
    StopMoving();
    ClearStoredPath();
    m_currentTask.Clear();
    n.useQuest = uint32(quest); n.useItem = uint32(item); n.useEntry = uint32(entry);
    n.useCbt = m_bridgeDispatchCbt;
    n.useSince = WorldTimer::getMSTime();
    n.useWalkMs = 0; n.useTries = 0;
    n.useCall = call;
    n.useTarget.Clear();
}

void AiBotAI::NormalUseEnd(char const* event, char const* why)
{
    auto& n = m_normal;
    char data[160];
    snprintf(data, sizeof(data), "quest=%u|item=%u|entry=%u|reason=%s|tries=%u|health=%.0f", n.useQuest, n.useItem, n.useEntry, why, n.useTries,
        me->GetHealthPercent());
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-USE] %s: %s %s", me->GetName(), event, data);
    BridgeSendEvent(event, data, n.useCbt);
    n.useItem = n.useQuest = n.useEntry = 0;
    n.useCbt = 0;
    n.useTarget.Clear();
}

// True while the use owns the tick.
bool AiBotAI::NormalUseTick()
{
    auto& n = m_normal;
    if (!n.useItem) return false;
    uint32 const now = WorldTimer::getMSTime();
    auto fail = [&](char const* why) { NormalUseEnd("QUEST_USE_FAIL", why); return false; };
    if (!me->IsAlive()) return fail("dead");
    QuestStatus const status = me->GetQuestStatus(n.useQuest);
    if (status == QUEST_STATUS_COMPLETE)
    {
        NormalUseEnd("QUEST_USE_ACK", "done");
        return false;
    }
    if (status != QUEST_STATUS_INCOMPLETE) return fail("no_quest");
    // The use itself (a rod works for twenty seconds, and the beast bites meanwhile): stand still, unless it costs the life.
    if (me->GetCurrentSpell(CURRENT_CHANNELED_SPELL) || me->GetCurrentSpell(CURRENT_GENERIC_SPELL))
    {
        if (me->GetHealthPercent() > 22.f) return true;
        me->InterruptNonMeleeSpells(false);
        return fail("hurt");
    }
    if (WorldTimer::getMSTimeDiff(n.useSince, now) > 110000u) return fail("timeout");
    // The thing calls somebody at the place where we stand ("The Binding": the voidwalker at the summoning circle, FAULTS 156). Rested first; then
    // whoever has come is fought like anybody else, and the kill finishes the quest.
    if (n.useCall)
    {
        if (!me->GetAttackers().empty() || me->GetVictim() && me->IsInCombat()) return false;
        std::list<Creature*> come;
        me->GetCreatureListWithEntryInGrid(come, n.useEntry, 40.f);
        for (Creature* c : come)
            if (c && c->IsAlive() && me->IsValidAttackTarget(c))
            {
                CB_HITV(me->GetGUIDLow(), "cpp-normal: whom we called is here, fighting", n.useEntry);
                AttackStart(c);
                return false;
            }
        if (me->GetHealthPercent() < 80.f || (me->GetPowerType() == POWER_MANA && me->GetPowerPercent(POWER_MANA) < 75.f)) return false;
        if (n.useWalkMs && WorldTimer::getMSTimeDiff(n.useWalkMs, now) < 8000u) return true;      // give it time to appear
        if (n.useTries >= 3) return fail("nobody_came");
        Item* thing = nullptr;
        SuiNormal::ForItems(me, [&](Item* it) { if (it->GetEntry() == n.useItem) thing = it; });
        if (!thing) return fail("no_item");
        if (me->IsMoving()) { StopMoving(); return true; }
        if (!me->IsStandingUp()) me->SetStandState(UNIT_STAND_STATE_STAND);
        ++n.useTries;
        n.useWalkMs = now ? now : 1u;
        SpellCastTargets here;
        here.setUnitTarget(me);
        me->CastItemUseSpell(thing, here);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-USE] %s: calls %u with item %u, try %u, %s", me->GetName(), n.useEntry, n.useItem, n.useTries,
            me->GetCurrentSpell(CURRENT_GENERIC_SPELL) || me->GetCurrentSpell(CURRENT_CHANNELED_SPELL) ? "begun" : "refused");
        return true;
    }
    Creature* target = n.useTarget.IsEmpty() ? nullptr : me->GetMap()->GetCreature(n.useTarget);
    if (target && (!target->IsAlive() || target->IsCharmed())) target = nullptr;
    for (Unit* attacker : me->GetAttackers())
        if (attacker && attacker != target) return false;      // somebody else has come: that fight first
    if (!target)
    {
        if (me->IsInCombat() || me->GetHealthPercent() < 70.f) return false;
        std::list<Creature*> near;
        me->GetCreatureListWithEntryInGrid(near, n.useEntry, 75.f);
        float best = 1000.f;
        for (Creature* c : near)
        {
            if (!c || !c->IsAlive() || c->IsInCombat() || c->IsCharmed() || c->IsPet() || c->GetLevel() > me->GetLevel() || NormalTooMuch(c)) continue;
            float const d = me->GetDistance(c);
            if (d < best) { best = d; target = c; }
        }
        if (!target) return fail("no_target");
        n.useTarget = target->GetObjectGuid();
        CB_HITV(me->GetGUIDLow(), "cpp-normal: found somebody to use the quest's thing on", n.useEntry);
    }
    if (me->GetDistance(target) > 24.f || !me->IsWithinLOSInMap(target))
    {
        if (n.useWalkMs && WorldTimer::getMSTimeDiff(n.useWalkMs, now) < 1500u) return true;
        n.useWalkMs = now ? now : 1u;
        MovePointRun(AIBOT_POINT_WANDER, target->GetPositionX(), target->GetPositionY(), target->GetPositionZ());
        return true;
    }
    if (me->IsMoving())
    {
        StopMoving();
        return true;
    }
    if (n.useTries >= 3) return fail("failed");
    if (me->GetPetGuid()) return fail("has_pet");
    if (me->GetCharmGuid()) me->Uncharm();                      // let the last beast go, like its own button does
    Item* item = nullptr;
    SuiNormal::ForItems(me, [&](Item* it) { if (it->GetEntry() == n.useItem) item = it; });
    if (!item) return fail("no_item");
    if (me->GetStandState() != UNIT_STAND_STATE_STAND) me->SetStandState(UNIT_STAND_STATE_STAND);
    if (me->IsMounted()) me->RemoveSpellsCausingAura(SPELL_AURA_MOUNTED);
    me->AttackStop();
    me->InterruptNonMeleeSpells(true);
    me->SetFacingToObject(target);
    ++n.useTries;
    SpellCastTargets targets;
    targets.setUnitTarget(target);
    me->CastItemUseSpell(item, targets);
    bool const begun = me->GetCurrentSpell(CURRENT_CHANNELED_SPELL) || me->GetCurrentSpell(CURRENT_GENERIC_SPELL);
    CB_HITV(me->GetGUIDLow(), "cpp-normal: using the quest's thing", n.useTries);
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-USE] %s: item %u on %s (%u) level %u in %.0f yd, try %u, %s", me->GetName(), n.useItem,
        target->GetName(), n.useEntry, target->GetLevel(), me->GetDistance(target), n.useTries, begun ? "begun" : "refused");
    return true;
}

// A quest's spell on somebody, reported when it has really gone off. The heal in the priests' first quest takes two seconds; the
// blessing came one second later and broke it off, again and again, and the quest never counted (FAULTS 74).
void AiBotAI::NormalCast(Creature* target, uint32 spell)
{
    auto& n = m_normal;
    char data[160];
    if (me->IsNonMeleeSpellCasted(false))
    {
        BridgeSendEvent("QUEST_CAST_FAIL", "reason=busy");
        return;
    }
    // Nobody casts what they have not learned, unless a thing in their bags does it for them.
    bool const learned = me->HasSpell(spell);
    Item* tool = learned ? nullptr : NormalItemFor(spell);
    // A club reaches five yards: up to them first (sleeping peons, FAULTS 78).
    // And not before it is ready again.
    if (SpellRangeEntry const* reach = tool ? sSpellRangeStore.LookupEntry(sSpellMgr.GetSpellEntry(spell)->rangeIndex) : nullptr)
        if (!n.castHere && ((reach->maxRange > 0.f && me->GetCombatDistance(target) > std::max(1.f, reach->maxRange - 1.f)) ||
            !me->IsSpellReady(*sSpellMgr.GetSpellEntry(spell), tool->GetProto())))
        {
            n.castNear = WorldTimer::getMSTime(); n.castNear += !n.castNear;
            n.castWant = spell;
            n.castGuid = target->GetGUIDLow(); n.castEntry = target->GetEntry();
            n.castCbt = m_bridgeDispatchCbt;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-QCAST] %s: up to %s (%u) first, %.0f yd, or waits for the thing", me->GetName(), target->GetName(),
                n.castEntry, me->GetDistance(target));
            MovePointRun(AIBOT_POINT_WANDER, target->GetPositionX(), target->GetPositionY(), target->GetPositionZ());
            return;
        }
    if (!learned && !tool)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-normal: quest spell neither learned nor in the bags", spell);
        BridgeSendEvent("QUEST_CAST_FAIL", "reason=unknown_spell");
        return;
    }
    if (!me->IsStandingUp()) me->SetStandState(UNIT_STAND_STATE_STAND);
    if (tool)
    {
        SpellCastTargets targets;
        targets.setUnitTarget(target);
        me->CastItemUseSpell(tool, targets);
    }
    else if (SpellCastResult const refused = me->CastSpell(target, spell, false); refused != SPELL_CAST_OK)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-normal: quest spell refused", refused);
        snprintf(data, sizeof(data), "reason=refused|entry=%u|spell=%u|result=%u", target->GetEntry(), spell, uint32(refused));
        BridgeSendEvent("QUEST_CAST_FAIL", data);
        return;
    }
    Spell* const running = me->GetCurrentSpell(CURRENT_GENERIC_SPELL);
    n.castSpell = spell; n.castEntry = target->GetEntry(); n.castGuid = target->GetGUIDLow();
    if (m_bridgeDispatchCbt) n.castCbt = m_bridgeDispatchCbt;
    if (tool) n.usedOn[n.castGuid] = WorldTimer::getMSTime();
    n.castMs = WorldTimer::getMSTime();
    n.castTime = running ? uint32(std::max(0, running->GetCastTime())) : 0u;
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-QCAST] %s: casts %u on %s (%u), %u ms", me->GetName(), spell, target->GetName(), n.castEntry, n.castTime);
    NormalCastTick();
}

// Not the same one twice within three minutes.
bool AiBotAI::NormalUsedOn(Creature const* c)
{
    auto const used = m_normal.usedOn.find(c->GetGUIDLow());
    return used != m_normal.usedOn.end() && WorldTimer::getMSTimeDiff(used->second, WorldTimer::getMSTime()) < 180000u;
}

void AiBotAI::NormalCastTick()
{
    auto& n = m_normal;
    if (n.castNear)
    {
        uint32 const now = WorldTimer::getMSTime();
        if (me->IsInCombat() && WorldTimer::getMSTimeDiff(n.castNear, now) < 30000u) return;
        Creature* target = me->GetMap()->GetCreature(ObjectGuid(HIGHGUID_UNIT, n.castEntry, n.castGuid));
        bool const there = target && target->IsAlive() && me->GetDistance(target) < 4.f;
        Item* tool = NormalItemFor(n.castWant);
        SpellEntry const* info = sSpellMgr.GetSpellEntry(n.castWant);
        if (there && tool && info && !me->IsSpellReady(*info, tool->GetProto()) && WorldTimer::getMSTimeDiff(n.castNear, now) < 12000u)
        {
            if (me->IsMoving()) StopMoving();
            return;
        }
        if (!there && target && target->IsAlive() && WorldTimer::getMSTimeDiff(n.castNear, now) < 12000u)
        {
            if (!me->IsMoving()) MovePointRun(AIBOT_POINT_WANDER, target->GetPositionX(), target->GetPositionY(), target->GetPositionZ());
            return;
        }
        uint32 const spell = n.castWant;
        uint64 const cbt = n.castCbt;
        if (there)
        {
            if (me->IsMoving()) { StopMoving(); return; }
            // The walk is over BEFORE the cast: the cast ends in this very function, which found the walk still going, cast again,
            // and so on until the stack was full. That took the main world down at Dec 28, 05:03 (FAULTS 79).
            n.castNear = 0; n.castWant = 0;
            uint64 const before = m_bridgeDispatchCbt;
            m_bridgeDispatchCbt = cbt;
            n.castHere = true;              // no second walk
            NormalCast(target, spell);
            n.castHere = false;
            m_bridgeDispatchCbt = before;
            return;
        }
        n.castNear = 0; n.castWant = 0;
        BridgeSendEvent("QUEST_CAST_FAIL", "reason=too_far", cbt);
        n.castCbt = 0;
        return;
    }
    if (!n.castSpell || me->IsNonMeleeSpellCasted(false)) return;
    bool const done = WorldTimer::getMSTimeDiff(n.castMs, WorldTimer::getMSTime()) + 100u >= n.castTime;
    CB_HITV(me->GetGUIDLow(), "cpp-normal: quest spell is over, 1 = it went off", done ? 1 : 0);
    char data[160];
    snprintf(data, sizeof(data), "%sentry=%u|spell=%u|guid=%u", done ? "" : "reason=interrupted|", n.castEntry, n.castSpell, n.castGuid);
    uint64 const cbt = n.castCbt;
    n.castSpell = 0; n.castCbt = 0;
    BridgeSendEvent(done ? "QUEST_CAST_ACK" : "QUEST_CAST_FAIL", data, cbt);
}

// The quest giver is not where the brain thinks: 72 of 1468 walk a round. Whoever sees them goes to them, whoever does not waits a while.
// (Mountaineer Kadrell, Loch Modan, Dec 28: four of a party asked the empty road once a second, for two minutes, three times over.)
bool AiBotAI::NormalAwaitGiver(char const* json, uint32 entry)
{
    auto& g = m_normal.giver;
    if (g.asked) { g.asked = false; return false; }     // we have waited: now the answer is no
    g.entry = entry; g.json = json; g.cbt = m_bridgeDispatchCbt; g.since = WorldTimer::getMSTime(); g.seen = false;
    return true;
}

void AiBotAI::NormalGiverTick()
{
    auto& g = m_normal.giver;
    uint32 const now = WorldTimer::getMSTime();
    if (!g.entry || WorldTimer::getMSTimeDiff(g.tick, now) < 700u) return;
    g.tick = now;
    Creature* giver = nullptr;
    std::list<Creature*> near;
    me->GetCreatureListWithEntryInGrid(near, g.entry, 100.0f);
    for (Creature* c : near)
        if (c && c->IsAlive() && (!giver || me->GetDistance(c) < me->GetDistance(giver))) giver = c;
    bool const there = giver && me->GetDistance(giver) < 4.f;
    uint32 const waited = WorldTimer::getMSTimeDiff(g.since, now);
    if (there || !me->IsAlive() || waited > (giver ? 26000u : 15000u))
    {
        CB_HITV(me->GetGUIDLow(), "cpp-normal: waited for a quest giver, 1 = found", there ? 1 : 0);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-GIVER] %s: %u %s after %u ms", me->GetName(), g.entry, there ? "met" : giver ? "not caught" : "not in sight", waited);
        if (me->IsMoving() && there) StopMoving();
        std::string const json = g.json;
        uint64 const before = m_bridgeDispatchCbt;
        m_bridgeDispatchCbt = g.cbt;
        g.entry = 0;
        g.asked = true;
        BridgeHandleQuestInteract(json.c_str());
        g.asked = false;
        m_bridgeDispatchCbt = before;
        return;
    }
    if (giver && !me->IsInCombat() && (!me->IsMoving() || waited % 3000u < 700u))
        MovePointRun(AIBOT_POINT_WANDER, giver->GetPositionX(), giver->GetPositionY(), giver->GetPositionZ());
}
