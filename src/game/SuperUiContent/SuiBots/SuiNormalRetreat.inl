// [NORMAL-RULES] Running from a fight that cannot be won (2026-12-28, FAULTS 117). Included by SuiNormalRules.inl.
//
// 122 of 154 lost fights of the characters alone were fights against several, who came along or were met on the way; of those that weighed
// one and a half times what the character can do, 36 of 48 were lost. Everybody stood there until the end. The world's own rule: an enemy
// gives up when it and its prey are 50 yards from where the fight began and nobody has struck it for 12 seconds. So: stop striking and run
// back the way one came, where nobody stands any more. Early, or not at all: they strike at the back of whoever runs.

// True: we are running, no other rule moves or strikes.
bool AiBotAI::NormalRetreat()
{
    auto& n = m_normal;
    auto& r = n.retreat;
    uint32 const now = WorldTimer::getMSTime();
    auto over = [&](char const* how)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-normal: retreat over, ms", WorldTimer::getMSTimeDiff(r.since, now));
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-RETREAT] %s: %s after %u ms, health %.0f>%.0f, %.0f yd away, %u behind us", me->GetName(), how,
            WorldTimer::getMSTimeDiff(r.since, now), r.health, me->IsAlive() ? me->GetHealthPercent() : 0.f,
            (r.from - Vector3(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ())).length(), uint32(me->GetAttackers().size()));
        r.phase = 0;
        r.way.clear();
        return false;
    };
    if (!me->IsAlive() || !me->IsInCombat())
    {
        if (r.phase) over(me->IsAlive() ? "got away" : "dead");
        r.spent = false;
        return false;
    }
    if (!r.phase && (r.spent || !SuiNormal::Trial() || !NormalRules() || me->GetGroup() || me->GetMap()->IsDungeon() || me->IsMounted() || me->IsInWater() || me->GetTransport() ||
        me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL | UNIT_STATE_ROOT) || me->GetHealthPercent() < 45.f ||
        n.trailMap != me->GetMapId() || WorldTimer::getMSTimeDiff(r.askedMs, now) < 400u))
        return false;
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    if (!r.phase)
    {
        r.askedMs = now;
        // What is still to be done: whoever is nearly dead hardly counts any more.
        SuiNormal::Many all;
        std::vector<Creature const*> foes;
        for (Unit const* enemy : me->GetAttackers())
        {
            Creature const* c = enemy ? enemy->ToCreature() : nullptr;
            if (!c || !c->IsAlive() || c->GetVictim() != me) continue;
            foes.push_back(c);
            all.add(SuiNormal::Weigh(c, me) *
                (0.25f + 0.75f * c->GetHealthPercent() / 100.f));
        }
        float const weight = all.together(), limit = NormalStrength(true);
        if (weight <= limit * 1.25f || foes.empty()) return false;
        PointsArray way;
        way.push_back(here);
        float gone = 0.f;
        for (auto step = n.trail.rbegin(); step != n.trail.rend() && gone < 130.f; ++step)
        {
            float const piece = (*step - way.back()).length();
            if (piece < 3.f) continue;
            if (piece > 14.f) break;
            way.push_back(*step);
            gone += piece;
        }
        r.spent = true;         // decided once in a fight, one way or the other
        // Not through those who strike at us: nobody may stand nearer to the first stretch than to us.
        bool through = false;
        for (size_t i = 1; i < way.size() && i < 6 && !through; ++i)
            for (Creature const* c : foes)
                through |= c->GetDistance(way[i].x, way[i].y, way[i].z) < 4.f && me->GetDistance(c) > 6.f;
        if (gone < 75.f || (way.back() - here).length() < 55.f || through)
        {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-RETREAT] %s: stays, %.2f over %.2f, health %.0f, foes %u, way %.0f yd%s", me->GetName(), weight, limit,
                me->GetHealthPercent(), uint32(foes.size()), gone, through ? ", through them" : "");
            return false;
        }
        r.phase = 1; r.since = now; r.from = here; r.health = me->GetHealthPercent(); r.way = way; r.speed = 0.f; r.at = 0;
        for (Creature const* c : foes) n.heavy[c->GetGUIDLow()] = now;      // and not again to the same ones right away
        me->InterruptNonMeleeSpells(false);
        me->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
        me->AttackStop();
        me->GetMotionMaster()->Clear(false);
        CB_HITV(me->GetGUIDLow(), "cpp-normal: too many, running back the way we came", uint32(foes.size()));
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-RETREAT] %s: runs, %.2f over %.2f, health %.0f, foes %u, way %.0f yd", me->GetName(), weight, limit,
            r.health, uint32(foes.size()), gone);
    }
    uint32 const age = WorldTimer::getMSTimeDiff(r.since, now);
    if (age > 24000u) return over("not rid of them");
    if (me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL | UNIT_STATE_ROOT)) { r.speed = 0.f; return true; }
    while (r.at + 1 < r.way.size() && (r.way[r.at + 1] - here).length() < 3.f) ++r.at;
    if (r.at + 1 >= r.way.size())
    {   // at the end of the way: they may need a moment to notice
        if (age > 13500u) return over("no further way");
        return true;
    }
    // A blow in the back dazes: then we are slow, and the line we run on has to know it.
    float const speed = std::min(7.f, me->GetSpeed(MOVE_RUN));
    if (std::fabs(speed - r.speed) > 0.3f || !me->IsMoving())
    {
        PointsArray rest;
        rest.push_back(here);
        size_t next = r.at + 1;
        for (size_t i = next; i < r.way.size() && i < next + 4; ++i)
            if ((r.way[i] - here).length() < (r.way[next] - here).length()) next = i;
        for (size_t i = next; i < r.way.size(); ++i) rest.push_back(r.way[i]);
        r.speed = speed;
        ClearStoredPath();
        AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, rest, MOVE_NONE, speed);
    }
    return true;
}
