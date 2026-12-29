// Included by SuiNormalRules.inl. An enemy that shoots from where it stands, with sleepers beside it, is not fetched: we step back along our own way until it
// loses sight of us, and it has to come. The last warlock of a group stood 35 yards off and shot at the healer; everybody ran there and woke two more,
// with 22 percent of the healer's mana left, and all five died before the last boss (Ragefire Chasm, visit 20, Dec 28, 2026, 19:59:48, FAULTS 161).
// The tank decides, the others read it from the tank.

static uint32 NormalSleepersBeside(Player* me, Unit* foe, float yards)
{
    std::list<Unit*> around;
    MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck check(foe, me, yards);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(around, check);
    Cell::VisitAllObjects(foe, searcher, yards);
    uint32 asleep = 0;
    for (Unit* u : around)
        if (u && u != foe && u->IsCreature() && u->IsAlive() && !u->IsInCombat() && u->GetCreatureType() != CREATURE_TYPE_CRITTER && me->IsValidAttackTarget(u)) ++asleep;
    return asleep;
}

// True: stepping back owns this tick.
bool AiBotAI::NormalHideTick()
{
    if (!NormalRules() || !me->IsAlive() || !me->GetGroup() || !me->GetMap()->IsDungeon())
    {
        m_normal.crumbs.clear();
        m_normal.hide.guid.Clear();
        return false;
    }
    uint32 const now = WorldTimer::getMSTime();
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    auto& h = m_normal.hide;
    bool const leads = GetCombatActiveRole() == ROLE_TANK;

    if (leads && h.guid.IsEmpty())
    {
        auto& crumbs = m_normal.crumbs;
        if (crumbs.empty() || (crumbs.back() - here).length() > 4.f)
        {
            crumbs.push_back(here);
            if (crumbs.size() > 30) crumbs.erase(crumbs.begin());
        }
        if (h.lookMs && WorldTimer::getMSTimeDiff(h.lookMs, now) < 500u) return false;
        h.lookMs = now ? now : 1u;
        if (h.restMs && WorldTimer::getMSTimeDiff(h.restMs, now) < 20000u) return false;
        Unit* shooter = nullptr;
        float nearest = 999.f;
        for (GroupReference* ref = me->GetGroup()->GetFirstMember(); ref; ref = ref->next())
            if (Player* p = ref->getSource())
                if (p->IsAlive() && p->IsInMap(me))
                    for (Unit* u : p->GetAttackers())
                        if (u && u->IsAlive() && u->IsCreature() && !u->HasBreakableByDamageCrowdControlAura())
                            if (float const d = me->GetDistance(u); d < nearest) { nearest = d; shooter = u; }
        // Whoever is close is fought first; whoever is on its way will be here.
        if (!shooter || nearest < 18.f || shooter->IsMoving()) return false;
        uint32 const asleep = NormalSleepersBeside(me, shooter, 18.f);
        if (!asleep) return false;
        for (auto c = crumbs.rbegin(); c != crumbs.rend(); ++c)
        {
            if ((*c - here).length() > 70.f) break;
            if (shooter->IsWithinLOS(c->x, c->y, c->z)) continue;
            h.guid = shooter->GetObjectGuid();
            h.since = now ? now : 1u;
            h.spot = *c;
            CB_HITV(me->GetGUIDLow(), "cpp-normal: a shooter among sleepers, out of its sight", asleep);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-HIDE] %s: %s (%u) shoots from %.0f yd with %u asleep beside it, back to (%.0f, %.0f, %.0f), %.0f yd", me->GetName(),
                shooter->GetName(), shooter->GetEntry(), nearest, asleep, h.spot.x, h.spot.y, h.spot.z, (h.spot - here).length());
            break;
        }
        if (h.guid.IsEmpty())
        {
            h.restMs = now ? now : 1u;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-HIDE] %s: %s (%u) shoots from %.0f yd with %u asleep beside it, nowhere out of its sight", me->GetName(),
                shooter->GetName(), shooter->GetEntry(), nearest, asleep);
        }
    }

    Vector3 spot;
    if (leads)
    {
        if (h.guid.IsEmpty()) return false;
        Creature* foe = me->GetMap()->GetCreature(h.guid);
        float const off = foe && foe->IsAlive() ? me->GetDistance(foe) : 0.f;
        bool close = false;
        for (Unit* u : me->GetAttackers())
            if (u && u->IsAlive() && me->GetDistance(u) < 6.f) close = true;
        char const* how = !foe || !foe->IsAlive() || !foe->IsInCombat() ? "it is gone" : close || off < 12.f ? "it came" :
            WorldTimer::getMSTimeDiff(h.since, now) > 14000u ? "it did not come" : nullptr;
        if (how)
        {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-HIDE] %s: %s after %u ms, %.0f yd", me->GetName(), how, WorldTimer::getMSTimeDiff(h.since, now), off);
            h.guid.Clear();
            h.restMs = now ? now : 1u;
            return false;
        }
        spot = h.spot;
    }
    else
    {
        AiBotAI const* lead = nullptr;
        for (GroupReference* ref = me->GetGroup()->GetFirstMember(); ref && !lead; ref = ref->next())
            if (Player* p = ref->getSource())
                if (p != me && p->IsAlive() && p->IsInMap(me))
                    if (AiBotAI const* ai = dynamic_cast<AiBotAI const*>(p->AI()))
                        if (ai->GetCombatActiveRole() == ROLE_TANK) lead = ai;
        if (!lead || lead->m_normal.hide.guid.IsEmpty()) return false;
        spot = lead->m_normal.hide.spot;
    }
    if ((spot - here).length() > 4.f)
    {
        if (me->IsNonMeleeSpellCasted(false)) me->InterruptNonMeleeSpells(false);
        if (me->GetVictim()) me->AttackStop();
        if (h.legMs && WorldTimer::getMSTimeDiff(h.legMs, now) < 1000u && me->IsMoving()) return true;
        h.legMs = now ? now : 1u;
        if (!me->IsStandingUp()) me->SetStandState(UNIT_STAND_STATE_STAND);
        MovePointRun(AIBOT_POINT_WANDER, spot.x, spot.y, spot.z);
        return true;
    }
    if (me->IsMoving()) StopMoving();
    return GetCombatActiveRole() != ROLE_HEALER;       // out of sight the healer may heal, the others wait
}
