// [NORMAL-RULES] A party of five in a dungeon (2026-12-28). Included by SuiNormalDoor.inl. Design: docs/vanilla-leveling/dungeons/DESIGN.md.
//
// The brain decides when, the Core decides what. The brain asks the tank for one step towards the next boss; the tank looks along the
// next stretch of the way. Somebody there who would notice us: the nearest of them is the pull. Nobody: 25 yards on.

// The living go through a door by order of the brain (ENTER_DOOR). Runs until it is done or a minute has passed.
void AiBotAI::NormalDoorTick()
{
    auto& d = m_normal.door;
    if (!d.on || me->IsBeingTeleported()) return;
    uint32 const now = WorldTimer::getMSTime();
    char data[96];
    if (me->GetMapId() == d.to)
    {
        snprintf(data, sizeof(data), "map=%u|instance=%u", d.to, me->GetInstanceId());
        d.on = false;
        BridgeSendEvent("DOOR_THROUGH", data, d.cbt);
        return;
    }
    AreaTriggerEntry const* door = SuiNormal::DoorTo(me, d.to);
    char const* why = !door ? "no_door" : !me->IsAlive() ? "dead" : WorldTimer::getMSTimeDiff(d.since, now) > 60000u ? "refused" : nullptr;
    if (why)
    {
        snprintf(data, sizeof(data), "reason=%s|map=%u", why, d.to);
        d.on = false;
        BridgeSendEvent("DOOR_FAIL", data, d.cbt);
        return;
    }
    if (me->IsInCombat() || NormalStepThrough(door, d.to) || me->IsMoving()) return;
    MovePointRun(AIBOT_POINT_WANDER, door->x, door->y, door->z);
}

void AiBotAI::NormalStepDone(char const* phase, char const* more)
{
    auto& s = m_normal.step;
    char data[224];
    snprintf(data, sizeof(data), "phase=%s|x=%.1f|y=%.1f|z=%.1f|left=%.0f%s%s", phase, me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), s.left,
        *more ? "|" : "", more);
    s.phase = 0;
    CB_HITV(me->GetGUIDLow(), "cpp-normal: dungeon step done, yards left", s.left);
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-DUNGEON] %s: %s", me->GetName(), data);
    BridgeSendEvent(strcmp(phase, "no_way") ? "DUNGEON_STEP_ACK" : "DUNGEON_STEP_FAIL", data, s.cbt);
}

// One step of at most `yards` towards `goal`.
void AiBotAI::NormalStepBegin(Vector3 const& goal, float yards)
{
    using namespace SuiNormal;
    auto& s = m_normal.step;
    m_normal.leads = me->GetInstanceId();       // whoever is asked for the steps is the tank of this visit (GetCombatActiveRole)
    s.phase = 1; s.since = WorldTimer::getMSTime(); s.left = 0.f;
    if (me->IsInCombat()) { NormalStepDone("fight"); return; }
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    // On the very spot of the boss there is no road to look for: the tank stood on it and reported "no way" for three minutes (Dec 28, 2026).
    s.left = (goal - here).length();
    if (s.left < 12.f && std::fabs(goal.z - here.z) < 6.f) { NormalStepDone("there", "whole=1"); return; }
    s.left = 0.f;
    bool whole = false;
    unsigned pieces = 0;
    auto const road = SearchRoad(me, here, goal, whole, pieces);
    if (!road) TryRemeshStep("dungeon-step");      // beside the mesh: back onto it, the next order finds its way
    if (!road || (!whole && (road->back() - here).length() < 5.f)) { s.left = (goal - here).length(); NormalStepDone(road ? "there" : "no_way", "whole=0"); return; }
    for (size_t i = 1; i < road->size(); ++i) s.left += ((*road)[i] - (*road)[i - 1]).length();

    // The stretch we look along is longer than the one we walk: whoever stands behind its end would come as we arrive.
    PointsArray leg, ahead;
    float gone = 0.f;
    leg.push_back(here); ahead.push_back(here);
    for (size_t i = 1; i < road->size() && gone < yards + 15.f; ++i)
    {
        Vector3 const from = (*road)[i - 1], to = (*road)[i];
        float const piece = (to - from).length();
        unsigned const parts = std::max(1u, unsigned(piece / 4.f));
        for (unsigned k = 1; k <= parts; ++k)
        {
            Vector3 const p = from + (to - from) * (float(k) / parts);
            gone += piece / parts;
            if (gone <= yards) leg.push_back(p);
            if (gone <= yards + 15.f) ahead.push_back(p);
        }
    }
    std::list<Unit*> around;
    MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck check(me, me, yards + 50.f);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(around, check);
    Cell::VisitAllObjects(me, searcher, yards + 50.f);
    Creature* prey = nullptr;
    size_t first = ahead.size();
    float nearest = 1e6f;
    for (Unit* u : around)
    {
        Creature* c = u ? u->ToCreature() : nullptr;
        if (!c || !c->IsAlive() || !me->IsHostileTo(c) || !IsValidHostileTarget(c)) continue;
        auto const beyond = s.skip.find(c->GetGUIDLow());
        if (beyond != s.skip.end() && WorldTimer::getMSTimeDiff(beyond->second, s.since) < 45000u) continue;
        Vector3 const at(c->GetPositionX(), c->GetPositionY(), c->GetPositionZ());
        float const notices = c->GetAttackDistance(me) + 5.f;
        for (size_t i = 0; i < ahead.size() && i <= first; ++i)
        {
            float const d = (at - ahead[i]).length();
            if (d > notices || std::fabs(at.z - ahead[i].z) > 9.f || (i == first && d >= nearest) ||
                !me->GetMap()->isInLineOfSight(ahead[i].x, ahead[i].y, ahead[i].z + 2.f, at.x, at.y, at.z + 2.f, true, false)) continue;
            prey = c; first = i; nearest = d;
            break;
        }
    }
    if (prey)
    {
        char more[128];
        snprintf(more, sizeof(more), "entry=%u|guid=%u|level=%u|away=%.0f|weight=%.1f|limit=%.1f", prey->GetEntry(), prey->GetGUIDLow(), prey->GetLevel(),
            me->GetDistance(prey), NormalPullWeight(prey), NormalStrength());
        // The answer comes when the fight has begun: until then the brain asked again every second.
        bool const begun = me->GetVictim() == prey || (me->GetGroup() ? NormalDrawBegin(prey) : AttackStart(prey));
        if (!begun) { s.skip[prey->GetGUIDLow()] = s.since; NormalStepDone("refused", more); return; }
        s.phase = 2;
        s.prey = prey->GetGUIDLow();
        s.more = more;
        return;
    }
    if (s.left < 4.f || leg.size() < 2) { NormalStepDone("there", whole ? "whole=1" : "whole=0"); return; }
    s.next = leg.back();
    s.left -= std::min(yards, s.left);
    me->GetMotionMaster()->Clear(false);
    AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, leg, MOVE_NONE, me->GetSpeed(MOVE_RUN));
}

void AiBotAI::NormalStepTick()
{
    auto& s = m_normal.step;
    if (!s.phase) return;
    if (s.phase == 2)
    {
        // The answer names the place where the party is to be, and that is the camp: told while the tank was still out there, the others
        // walked ahead of it and met the enemy between themselves (Ragefire Chasm, Dec 28, 09:08).
        if (me->IsAlive() && m_normal.draw.phase) return;
        bool const late = WorldTimer::getMSTimeDiff(s.since, WorldTimer::getMSTime()) > 35000u;
        if (!me->IsAlive() || me->IsInCombat() || late || (!me->GetVictim() && !m_normal.draw.phase))
        {
            std::string const more = s.more;
            // Seen, but there is no way to it from here (a ledge, a slope): on without it for a while. If it comes, it comes to us.
            if (!me->IsInCombat())
            {
                if (s.skip.size() > 30) s.skip.clear();
                s.skip[s.prey] = WorldTimer::getMSTime();
            }
            NormalStepDone(me->IsInCombat() || !me->IsAlive() ? "pull" : "refused", more.c_str());
        }
        return;
    }
    float const off = (s.next - Vector3(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ())).length();
    if (!me->IsAlive() || me->IsInCombat()) NormalStepDone("fight");
    else if (!me->IsMoving() || off < 2.f) NormalStepDone(off < 6.f ? "moved" : "stopped");
    else if (WorldTimer::getMSTimeDiff(s.since, WorldTimer::getMSTime()) > 30000u) NormalStepDone("stopped");
}

// Everybody who still fights us sleeps: then the last sheep is next. The raid rules wake one only for a boss with an order of kills; our mage
// renewed the sheep for ever, nobody touched it, nobody left the fight and the healer could not drink (Ragefire Chasm, Dec 28).
Unit* AiBotAI::NormalLastSleeper(Player* me, std::list<Unit*> const& nearby)
{
    AiBotAI const* mine = dynamic_cast<AiBotAI const*>(me->AI());
    if (!mine || !mine->NormalRules()) return nullptr;
    Unit* last = nullptr;
    for (Unit* u : nearby)
    {
        if (!u || !u->IsCreature() || !u->IsAlive() || !u->IsInCombat() || !me->IsHostileTo(u)) continue;
        if (u->HasBreakableByDamageCrowdControlAura())
        {
            if (me->GetDistance(u) < 60.f && (!last || u->GetGUIDLow() < last->GetGUIDLow())) last = u;
            continue;
        }
        Unit* v = u->GetVictim();
        Player* of = v ? v->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr;
        if (of && (of == me || me->IsInSameGroupWith(of))) return nullptr;      // somebody is still awake
    }
    return last;
}

void AiBotAI::NormalWake()
{
    if (!me->IsAlive() || !me->IsInCombat() || me->GetVictim() || !me->GetGroup() || !me->GetMap()->IsDungeon()) return;
    if (GetCombatActiveRole() != ROLE_TANK) return;
    Unit* sheep = PlaybookReleaseTarget(me);
    if (!sheep) return;
    bool const begun = AttackStart(sheep);
    CB_HITV(me->GetGUIDLow(), "cpp-normal: only sleepers left, the tank wakes one", begun ? 1 : 0);
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-DUNGEON] %s: only sleepers left, wakes %s (guid %u)%s", me->GetName(), sheep->GetName(), sheep->GetGUIDLow(),
        begun ? "" : ", refused");
}

// Lava or slime at this spot, on the way to it, or a step beside it. Who backs away from an enemy looks at the enemy only: a mage at full health
// stepped into the lava and was dead in two seconds (Ragefire Chasm, Dec 28, 09:08).
bool AiBotAI::NormalBurns(float x, float y, float z) const
{
    TerrainInfo const* land = me->GetTerrain();
    float const sx = me->GetPositionX(), sy = me->GetPositionY(), sz = me->GetPositionZ();
    auto burns = [&](float px, float py, float pz)
    {
        float floor = pz;
        if (!SuiNormal::Ground{ me->GetMap() }.GetHeightInRange(px, py, floor, 6.f)) floor = pz;
        for (float at : { floor + 0.01f, pz + 0.01f })
            if (land->getLiquidStatus(px, py, at, MAP_LIQUID_TYPE_MAGMA | MAP_LIQUID_TYPE_SLIME, nullptr) & (LIQUID_MAP_IN_WATER | LIQUID_MAP_UNDER_WATER | LIQUID_MAP_WATER_WALK))
                return true;
        return false;
    };
    float const length = std::max(0.1f, std::hypot(x - sx, y - sy)), ux = (x - sx) / length, uy = (y - sy) / length;
    for (float at = 2.f; at < length; at += 2.f)
        if (burns(sx + ux * at, sy + uy * at, sz + (z - sz) * at / length)) return true;
    for (int i = 0; i < 8; ++i)
        if (burns(x + 2.5f * std::cos(i * 0.785f), y + 2.5f * std::sin(i * 0.785f), z)) return true;
    return burns(x, y, z);
}

// The pull. The tank goes only as near as it takes to be noticed, turns round and meets them where the party stands. Before this the tank ran
// 46 yards ahead and fought there: out of the healer's reach, and the next ones came from the side among the casters (Ragefire Chasm, Dec 28,
// five of five dead in 34 seconds).
bool AiBotAI::NormalDrawBegin(Creature* prey)
{
    using namespace SuiNormal;
    auto& d = m_normal.draw;
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()), at(prey->GetPositionX(), prey->GetPositionY(), prey->GetPositionZ());
    if (d.phase != 1 || d.prey != prey->GetGUIDLow()) { d.camp = here; d.tries = 0; d.since = WorldTimer::getMSTime(); }
    d.prey = prey->GetGUIDLow();
    bool whole = false;
    unsigned pieces = 0;
    auto const road = SearchRoad(me, here, at, whole, pieces);
    if (!road || !whole) { d.phase = 0; return false; }
    float const reach = std::max(3.f, prey->GetAttackDistance(me) - 1.5f - 4.f * d.tries);
    PointsArray leg;
    leg.push_back(here);
    bool near = (at - here).length() <= reach;
    for (size_t i = 1; i < road->size() && !near; ++i)
    {
        Vector3 const from = (*road)[i - 1], to = (*road)[i];
        unsigned const parts = std::max(1u, unsigned((to - from).length() / 2.f));
        for (unsigned k = 1; k <= parts && !near; ++k)
        {
            Vector3 const p = from + (to - from) * (float(k) / parts);
            leg.push_back(p);
            near = (at - p).length() <= reach && me->GetMap()->isInLineOfSight(p.x, p.y, p.z + 2.f, at.x, at.y, at.z + 2.f, true, false);
        }
    }
    d.phase = 1;
    d.legMs = WorldTimer::getMSTime();
    ++d.tries;
    if (leg.size() < 2) return true;
    me->GetMotionMaster()->Clear(false);
    AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, leg, MOVE_NONE, me->GetSpeed(MOVE_RUN));
    return true;
}

// True: the pull owns this tick, no other rule moves or strikes.
bool AiBotAI::NormalDrawTick()
{
    auto& d = m_normal.draw;
    if (!d.phase) return false;
    uint32 const now = WorldTimer::getMSTime();
    uint32 foes = 0;
    float nearest = 999.f;
    bool fight = me->IsInCombat();
    if (Group* g = me->GetGroup())
        for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
            if (Player* p = ref->getSource())
                if (p->IsAlive() && p->IsInMap(me))
                    for (Unit* u : p->GetAttackers())
                        if (u && u->IsAlive()) { ++foes; fight = true; nearest = std::min(nearest, me->GetDistance(u)); }
    auto over = [&](char const* how)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-normal: pull over, enemies on the party", foes);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-DRAW] %s: %s, %u on us, nearest %.0f yd, camp %.0f yd, %u ms", me->GetName(), how, foes, nearest,
            (d.camp - Vector3(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ())).length(), WorldTimer::getMSTimeDiff(d.since, now));
        d.phase = 0;
        return false;
    };
    if (!me->IsAlive() || !me->GetMap()->IsDungeon()) return over("dead");
    if (d.phase == 1)
    {
        if (!fight)
        {
            if (me->IsMoving() || WorldTimer::getMSTimeDiff(d.legMs, now) < 1500u) return true;
            Creature* prey = nullptr;
            std::list<Unit*> around;
            MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck check(me, me, 70.f);
            MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(around, check);
            Cell::VisitAllObjects(me, searcher, 70.f);
            for (Unit* u : around)
                if (u && u->GetGUIDLow() == d.prey && u->IsCreature() && u->IsAlive()) prey = static_cast<Creature*>(u);
            if (!prey || d.tries > 6 || WorldTimer::getMSTimeDiff(d.since, now) > 30000u) return over("nobody came");
            return NormalDrawBegin(prey) || over("no way");
        }
        d.phase = 2;
        d.legMs = now;
        if (me->GetVictim()) me->AttackStop();
        me->GetMotionMaster()->Clear(false);
        MovePointRun(AIBOT_POINT_WANDER, d.camp.x, d.camp.y, d.camp.z);
        return true;
    }
    float const off = (d.camp - Vector3(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ())).length();
    if (d.phase == 2)
    {
        if (!fight) return over("they turned back");
        if (WorldTimer::getMSTimeDiff(d.legMs, now) > 15000u) return over("not back in time");
        if (off > 4.f)
        {
            if (!me->IsMoving()) MovePointRun(AIBOT_POINT_WANDER, d.camp.x, d.camp.y, d.camp.z);
            return true;
        }
        StopMoving();
        d.phase = 3;
        d.legMs = now;
    }
    if (nearest > 8.f && fight && WorldTimer::getMSTimeDiff(d.legMs, now) < 4000u) return true;
    return over("met at the camp");
}
