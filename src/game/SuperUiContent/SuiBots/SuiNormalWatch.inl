// SuiNormalWatch.inl   vanilla leveling campaign, Dec 28, 2026 (FAULTS 39)
// Most lost fights of a character on its own were never begun by it: it walked past two or three enemies who together were
// too much. Before each stretch a player looks who stands there. The same here: whoever would notice us on the next sixty
// yards is weighed as for a pull; if they are too strong together the road leads around them, or we wait a moment for them to
// wander off. After that we go on all the same: nobody is stopped for good.

namespace SuiNormal
{
    struct Watcher { Vector3 at; float reach, weight; uint32 kind; bool swims = false; };

    inline void Lay(PointsArray const& road, Vector3 const& from, float upTo, std::vector<Vector3>& steps)
    {
        // The road from where we are, cut into steps of four yards.
        size_t next = 1;
        float best = 1e9f;
        for (size_t i = 0; i + 1 < road.size(); ++i)
        {
            Vector3 const a = road[i], ab = road[i + 1] - a;
            float const t = std::min(1.f, std::max(0.f, (from - a).dot(ab) / std::max(0.01f, ab.squaredLength())));
            float const off = (a + ab * t - from).length();
            if (off < best) { best = off; next = i + 1; }
        }
        Vector3 at = from;
        float gone = 0.f;
        steps.push_back(at);
        while (next < road.size() && gone < upTo)
        {
            Vector3 const way = road[next] - at;
            float const left = way.length();
            if (left < 4.f) { gone += left; at = road[next++]; continue; }
            at = at + way * (4.f / left);
            gone += 4.f;
            steps.push_back(at);
        }
        if (next >= road.size() && !road.empty()) steps.push_back(road.back());
    }

    // The heaviest group that notices us within any thirty yards of the road.
    inline float Heaviest(std::vector<Vector3> const& steps, std::vector<Watcher> const& who, size_t* first = nullptr, size_t* last = nullptr,
        Vector3* middle = nullptr)
    {
        std::vector<std::pair<size_t, size_t>> seen;     // step, watcher
        for (size_t w = 0; w < who.size(); ++w)
            for (size_t i = 0; i < steps.size(); ++i)
                // In the water the depth counts like any other distance: thirty yards below nobody notices a swimmer (FAULTS 165).
                if (who[w].swims ? (steps[i] - who[w].at).length() < who[w].reach
                    : std::fabs(steps[i].z - who[w].at.z) < 9.f && std::hypot(steps[i].x - who[w].at.x, steps[i].y - who[w].at.y) < who[w].reach)
                {
                    seen.push_back({ i, w });
                    break;
                }
        std::sort(seen.begin(), seen.end());
        // Whoever notices us calls those of its kind within ten yards (CreatureFamilyAssistanceRadius); they need not see us
        // themselves. One murloc is nothing, but four came, and the watch had not said a word (Ravaris, three times, Dec 28; FAULTS 77).
        std::vector<char> in(who.size());
        float worst = 0.f;
        for (size_t a = 0; a < seen.size(); ++a)
        {
            Many all;
            Vector3 mid(0.f, 0.f, 0.f);
            size_t b = a;
            std::fill(in.begin(), in.end(), 0);
            for (; b < seen.size() && seen[b].first <= seen[a].first + 8; ++b)
            {
                in[seen[b].second] = 1;
                all.add(who[seen[b].second].weight);
                mid += who[seen[b].second].at;
            }
            for (size_t k = 0; k < who.size(); ++k)
            {
                if (in[k]) continue;
                bool called = false;
                for (size_t i = a; i < b && !called; ++i)
                    called = who[seen[i].second].kind == who[k].kind && (who[seen[i].second].at - who[k].at).length() < 11.f;
                if (called) all.add(who[k].weight);
            }
            float const sum = all.together();
            if (sum <= worst) continue;
            worst = sum;
            if (first) *first = seen[a].first;
            if (last) *last = seen[b - 1].first;
            if (middle) *middle = mid / float(b - a);
        }
        return worst;
    }
}

// The heaviest group on the straight way to a prey. It is chosen up to 200 yards away and run at directly, without the road's
// watch: of the fights lost alone on Dec 28 after 00:55 most began in a camp between the two (FAULTS 49).
float AiBotAI::NormalWayWeight(Unit const* target) const
{
    using namespace SuiNormal;
    auto& n = m_normal;
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    Vector3 const there(target->GetPositionX(), target->GetPositionY(), target->GetPositionZ());
    float const length = (there - here).length();
    float const reach = std::min(90.f, me->GetGroup() || GetRole() != ROLE_RANGE_DPS ? length : length - 25.f);
    if (reach < 12.f) return 0.f;
    // Who stands around us is the same for every prey we consider in this moment.
    uint32 const now = WorldTimer::getMSTime();
    if (!n.seenMs || WorldTimer::getMSTimeDiff(n.seenMs, now) > 700u)
    {
        n.seenMs = now ? now : 1u;
        n.seen.clear();
        std::list<Unit*> around;
        MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck check(me, me, 115.f);
        MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(around, check);
        Cell::VisitAllObjects(me, searcher, 115.f);
        for (Unit* u : around)
        {
            Creature* c = u ? u->ToCreature() : nullptr;
            if (!c || !c->IsAlive() || c->IsInCombat() || !me->IsHostileTo(c) || !c->IsHostileTo(me) || !IsValidHostileTarget(c)) continue;
            n.seen.push_back({ Vector3(c->GetPositionX(), c->GetPositionY(), c->GetPositionZ()), c->GetAttackDistance(me) + 2.f,
                SuiNormal::Weigh(c, me), c->GetGUIDLow(), c->GetFactionTemplateId() });
        }
    }
    std::vector<Watcher> who;
    for (auto const& s : n.seen)
        if (s.guid != target->GetGUIDLow()) who.push_back({ s.at, s.reach, s.weight, s.kind });
    if (who.empty()) return 0.f;
    std::vector<Vector3> steps;
    for (float d = 0.f; d < reach; d += 4.f) steps.push_back(here + (there - here) * (d / length));
    return Heaviest(steps, who);
}

// A companion is being hit: go and help. The party used to look after its leader only, everybody else died alone (FAULTS 38).
bool AiBotAI::NormalHelpFriend()
{
    Group* g = me->GetGroup();
    if (!g || me->IsInCombat() || !me->IsAlive() || me->IsMounted() || me->IsInWater() || me->GetTransport() || m_normal.hearth ||
        me->GetHealthPercent() < 40.f)
        return false;
    uint32 const now = WorldTimer::getMSTime();
    if (WorldTimer::getMSTimeDiff(m_normal.helpMs, now) < 600u) return false;
    m_normal.helpMs = now;
    Unit* foe = nullptr;
    float nearest = 80.f, weight = 0.f, strength = 1.f;
    for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
    {
        Player* p = ref->getSource();
        if (!p || p == me || !p->IsAlive() || !p->IsInMap(me) || me->GetDistance(p) > 80.f) continue;
        // The tank is bringing them here: nobody runs to meet them (SuiNormalDungeon, NormalDrawTick).
        if (AiBotAI const* ai = dynamic_cast<AiBotAI const*>(p->AI()))
            if (ai->m_normal.draw.phase) return false;
        strength += 1.f;
        for (Unit* u : p->GetAttackers())
        {
            Creature* c = u ? u->ToCreature() : nullptr;
            if (!c || !IsValidAssistTarget(c)) continue;
            weight += SuiNormal::Weigh(c, me);
            float const d = me->GetDistance(c);
            if (d < nearest) { nearest = d; foe = c; }
        }
    }
    // Nobody throws the whole party after a lost one: twice as heavy as everybody together is too much. Not in a dungeon: there they win together
    // or not at all. Three times the tank died against five elites while the others looked on at full health (Ragefire Chasm, visits 17 to 19,
    // Dec 28, 2026: weight 23 to 30, the limit was 10; FAULTS 147).
    if (!foe || (weight > strength * 2.f && !me->GetMap()->IsDungeon())) return false;
    // Whoever heals or shoots needs no way to it, only sight: a healer on a spot without a path stood fourteen yards beside the dying tank.
    bool const fromHere = GetCombatActiveRole() != ROLE_TANK && GetCombatActiveRole() != ROLE_MELEE_DPS && nearest < 28.f && me->IsWithinLOSInMap(foe);
    PathInfo way(me);
    way.calculate(foe->GetPositionX(), foe->GetPositionY(), foe->GetPositionZ());
    if (!fromHere && (!SuiNormal::UsablePath(way) || (way.getPathType() & PATHFIND_INCOMPLETE))) return false;
    // Not through the next camp: Yorrider ran 68 yards to help, had seven kobolds and was the first to die (Dec 28, 2026, 18:26, FAULTS 142). Of 28
    // second fights of a party 17 were enemies somebody had walked into. In a dungeon the way back to the party is known ground.
    if (!me->GetMap()->IsDungeon())
        if (float const past = NormalWayWeight(foe); past > NormalStrength())
        {
            CB_HITV(me->GetGUIDLow(), "cpp-normal: others stand on the way to the companion, stays", past);
            if (!m_normal.helpSaidMs || WorldTimer::getMSTimeDiff(m_normal.helpSaidMs, now) > 10000u)
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-HELP] %s: does not run to %s, %.0f yd, past %.1f over %.1f", me->GetName(), foe->GetName(), nearest, past, NormalStrength());
            m_normal.helpSaidMs = now ? now : 1u;
            return false;
        }
    if (!me->IsStandingUp()) me->SetStandState(UNIT_STAND_STATE_STAND);
    CB_HITV(me->GetGUIDLow(), "cpp-normal: a companion is attacked, helping", foe->GetEntry());
    if (!m_normal.helpSaidMs || WorldTimer::getMSTimeDiff(m_normal.helpSaidMs, now) > 10000u)
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-HELP] %s: helps against %s (%u), %.0f yd", me->GetName(), foe->GetName(), foe->GetLevel(), nearest);
    m_normal.helpSaidMs = now ? now : 1u;
    return AttackStart(foe);
}

// On the road together: whoever is ahead waits for those who come behind on the same way, eat, or are held up in a fight.
bool AiBotAI::NormalConvoy()
{
    auto& n = m_normal;
    Group* g = me->GetGroup();
    if (!g || me->IsInCombat() || m_currentTask.isRtsCommand) return false;
    uint32 const now = WorldTimer::getMSTime();
    if (n.convoyPassMs && WorldTimer::getMSTimeDiff(n.convoyPassMs, now) < 20000u) return false;
    if (WorldTimer::getMSTimeDiff(n.convoyMs, now) < 900u) return n.convoyHoldMs != 0;
    n.convoyMs = now;
    float const mine = me->GetDistance2d(m_currentTask.x, m_currentTask.y);
    bool wait = false;
    if (mine > 8.f)
        for (GroupReference* ref = g->GetFirstMember(); ref && !wait; ref = ref->next())
        {
            Player* p = ref->getSource();
            if (!p || p == me || !p->IsAlive() || !p->IsInMap(me)) continue;
            float const apart = me->GetDistance(p);
            AiBotAI const* ai = dynamic_cast<AiBotAI const*>(p->AI());
            if (!ai || apart < 22.f || apart > 150.f || p->GetDistance2d(m_currentTask.x, m_currentTask.y) < mine + 12.f) continue;
            bool const same = ai->m_currentTask.type == TASK_MOVE_TO &&
                std::hypot(ai->m_currentTask.x - m_currentTask.x, ai->m_currentTask.y - m_currentTask.y) < 40.f;
            wait = same || p->IsInCombat() || !p->IsStandingUp();
        }
    if (!wait) { n.convoyHoldMs = 0; return false; }
    if (!n.convoyHoldMs) n.convoyHoldMs = now ? now : 1u;
    if (WorldTimer::getMSTimeDiff(n.convoyHoldMs, now) > 25000u)
    {
        n.convoyHoldMs = 0;
        n.convoyPassMs = now ? now : 1u;
        return false;
    }
    if (me->IsMoving()) { StopMoving(); ClearStoredPath(); }
    CB_HIT(me->GetGUIDLow(), "cpp-normal: waiting for those behind");
    return true;
}

// True: this tick belongs to the watch (just turned off the road, or standing and waiting).
bool AiBotAI::NormalWatchRoad()
{
    using namespace SuiNormal;
    auto& n = m_normal;
    if (NormalConvoy()) return true;
    uint32 const now = WorldTimer::getMSTime();
    if (n.leg.size() < 2 || me->IsInCombat() || me->IsMounted() || me->IsInWater() || me->GetTransport() || me->GetMap()->IsDungeon() ||
        m_currentTask.isRtsCommand || (n.watchPassMs && WorldTimer::getMSTimeDiff(n.watchPassMs, now) < 12000u))
        return false;
    bool const waiting = n.watchHoldMs != 0;
    if (WorldTimer::getMSTimeDiff(n.watchMs, now) < (waiting ? 1500u : 900u)) return waiting;
    n.watchMs = now;

    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    std::vector<Vector3> steps;
    Lay(n.leg, here, 60.f, steps);
    std::list<Unit*> around;
    float const radius = 130.f;
    MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck check(me, me, radius);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(around, check);
    Cell::VisitAllObjects(me, searcher, radius);
    std::vector<Watcher> who;
    for (Unit* u : around)
    {
        Creature* c = u ? u->ToCreature() : nullptr;
        if (!c || !c->IsAlive() || c->IsInCombat() || !me->IsHostileTo(c) || !c->IsHostileTo(me) || !IsValidHostileTarget(c)) continue;
        who.push_back({ Vector3(c->GetPositionX(), c->GetPositionY(), c->GetPositionZ()), c->GetAttackDistance(me) + 2.f,
            SuiNormal::Weigh(c, me), c->GetFactionTemplateId(), c->IsInWater() });
    }
    auto pass = [&](bool forced)
    {
        n.watchHoldMs = 0;
        if (forced) n.watchPassMs = now ? now : 1u;
        return false;
    };
    if (who.empty()) return pass(false);
    float limit = NormalStrength();
    if (me->GetHealthPercent() < 60.f) limit *= 0.6f;
    size_t first = 0, last = 0;
    Vector3 middle;
    float const danger = Heaviest(steps, who, &first, &last, &middle);
    if (danger <= limit) return pass(false);
    // They stand where we want to go: that is a matter for the pull, not for the road.
    std::vector<Vector3> whole;
    Lay(n.leg, here, 4000.f, whole);
    size_t const back = last + 8;
    // From here on we hunt: only what we may attack, and if there is nothing of the kind, the planner hears so. Until Dec 28 the
    // walk went on into the middle of them.
    if (m_currentTask.creatureEntry && back >= whole.size())
    {
        if (first > 9) return pass(false);
        CB_HITV(me->GetGUIDLow(), "cpp-normal: too many at the hunting ground, stopping before it", danger);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-WATCH] %s: %.1f over %.1f where we want to hunt (entry=%u), stops %u yd before",
            me->GetName(), danger, limit, m_currentTask.creatureEntry, unsigned(first * 4));
        n.watchHoldMs = 0;
        StopMoving();
        ClearStoredPath();
        ConvertMoveToGrindInPlace();
        return true;
    }
    Vector3 const rejoin = back < whole.size() ? whole[back] : whole.back();

    PointsArray best;
    float bestWeight = danger, bestLength = 1e9f;
    float const dx = rejoin.x - here.x, dy = rejoin.y - here.y, direct = std::max(1.f, std::hypot(dx, dy));
    for (float off : { 32.f, 50.f, 72.f })
        for (float side : { 1.f, -1.f })
        {
            float const wx = middle.x - dy / direct * off * side, wy = middle.y + dx / direct * off * side;
            float const wz = me->GetMap()->GetHeight(wx, wy, middle.z + 12.f);
            if (wz <= INVALID_HEIGHT || std::fabs(wz - middle.z) > 25.f) continue;
            Vector3 const turn(wx, wy, wz);
            PathInfo out(me), in(me);
            out.calculate(here, turn);
            if (!UsablePath(out) || (out.getPathType() & PATHFIND_INCOMPLETE) || out.getPath().size() < 2) continue;
            in.calculate(out.getPath().back(), rejoin);
            if (!UsablePath(in) || (in.getPathType() & PATHFIND_INCOMPLETE) || in.getPath().size() < 2) continue;
            PointsArray way(out.getPath());
            way.insert(way.end(), in.getPath().begin() + 1, in.getPath().end());
            if ((way.back() - rejoin).length() > 5.f) continue;
            float length = 0.f;
            for (size_t i = 0; i + 1 < way.size(); ++i) length += (way[i + 1] - way[i]).length();
            if (length > direct + 170.f) continue;
            std::vector<Vector3> tried;
            Lay(way, here, 400.f, tried);
            float const weight = Heaviest(tried, who);
            bool const good = weight <= limit, had = bestWeight <= limit;
            if (good ? (!had || length < bestLength) : (!had && weight < bestWeight * 0.8f))
            {
                best = way;
                bestWeight = weight;
                bestLength = length;
            }
        }
    if (bestWeight > limit)
    {
        if (!waiting) n.watchHoldMs = now ? now : 1u;
        if (WorldTimer::getMSTimeDiff(n.watchHoldMs, now) < 15000u)
        {
            // Nobody waits inside their reach.
            if (first < 3 && danger > limit * 1.4f && !waiting)
            {
                // Right beside us and far too many: back off from them first, then look again.
                // Straight away from them if that goes, else to either side of it, but never into the reach of others.
                float const from = std::atan2(here.y - middle.y, here.x - middle.x);
                for (float turn : { 0.f, 0.6f, -0.6f, 1.2f, -1.2f })
                {
                    float x = here.x + std::cos(from + turn) * 26.f, y = here.y + std::sin(from + turn) * 26.f, z = me->GetMap()->GetHeight(x, y, here.z + 8.f);
                    if (z <= INVALID_HEIGHT || std::fabs(z - here.z) > 14.f) continue;
                    bool quiet = true;
                    for (Watcher const& w : who) quiet = quiet && std::hypot(w.at.x - x, w.at.y - y) > w.reach;
                    if (!quiet) continue;
                    PathInfo back(me);
                    if (!back.calculate(x, y, z) || !UsablePath(back) || (back.getPathType() & PATHFIND_INCOMPLETE) || back.Length() > 50.f) continue;
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-WATCH] %s: %.1f over %.1f right beside us, backs off", me->GetName(), danger, limit);
                    StopMoving();
                    ClearStoredPath();
                    MovePointRun(AIBOT_POINT_OVERPULL_FLEE, x, y, z);
                    return true;
                }
            }
            if (first < 3)
            {
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-WATCH] %s: %.1f over %.1f right beside us, goes on", me->GetName(), danger, limit);
                return pass(true);
            }
            if (me->IsMoving()) { StopMoving(); ClearStoredPath(); }
            return true;
        }
        // Waited long enough, no way around, and far too many: that road is not for us now, the planner is told so. Going on all
        // the same cost more lives than anything else (Dec 28, FAULTS 55). The third time for the same place we go: some
        // errands have no other road, and nobody is stopped for good.
        if (std::hypot(n.barredX - m_currentTask.x, n.barredY - m_currentTask.y) > 30.f || WorldTimer::getMSTimeDiff(n.barredMs, now) > 600000u) n.barred = 0;
        if (best.empty() && danger > limit * 1.4f && m_currentTask.type == TASK_MOVE_TO && n.barred < 2)
        {
            ++n.barred;
            n.barredMs = now;
            n.barredX = m_currentTask.x; n.barredY = m_currentTask.y;
            n.watchHoldMs = 0;
            CB_HITV(me->GetGUIDLow(), "cpp-normal: too many on the only road, handed back", danger);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-WATCH] %s: %.1f over %.1f, no way around, gives the errand back", me->GetName(), danger, limit);
            char data[160];
            snprintf(data, sizeof(data), "dest_x=%.1f|dest_y=%.1f|dest_z=%.1f|reason=too_strong|danger=%.1f", m_currentTask.x, m_currentTask.y, m_currentTask.z, danger);
            uint64 const taskCbt = m_currentTask.commandCbt;
            SuiAbandonJourney();
            BridgeSendEvent("MOVE_FAILED", data, taskCbt);
            return true;
        }
        if (best.empty())
        {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-WATCH] %s: %.1f over %.1f, no way around, goes on", me->GetName(), danger, limit);
            return pass(true);
        }
    }
    // The rest of the old road behind the place where we come back to it.
    PointsArray road(best);
    for (size_t i = back + 1; i < whole.size(); ++i) road.push_back(whole[i]);
    GroundPathPoints(road, "around");
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-WATCH] %s: %.1f over %.1f at (%.0f, %.0f) in %u yd, around by %.0f yd instead of %.0f, %.1f there%s",
        me->GetName(), danger, limit, middle.x, middle.y, unsigned(first * 4), bestLength, direct, bestWeight, waiting ? ", after waiting" : "");
    CB_HITV(me->GetGUIDLow(), "cpp-normal: around a group on the road", danger);
    n.watchHoldMs = 0;
    n.watchPassMs = 0;
    StopMoving();
    ClearStoredPath();
    for (Vector3 const& p : road) m_pathWaypoints.push_back(p);
    m_pathIndex = 0;
    n.leg = road;
    StartNextPathChunk();
    return true;
}
