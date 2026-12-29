// [NORMAL-RULES] A portal inside one map as part of a journey (2026-12-28). Included by SuiNormalDoor.inl.
//
// Rut'theran lies at the foot of the world tree, Teldrassil in its crown, and the only way between them is the portal in Darnassus. Two of the
// campaign had a goal down there, walked to the edge nearest to it and ended in a hollow inside the trunk (FAULTS 96). If there is no road on
// foot, but one to a portal of this map and one from its other side to the goal: that way.

// No way for feet: straight up or down, or one long line through the hills. From water to water the path search draws that line whatever lies
// between: Silentlava walked 2558 yards from the sea at Ratchet to a lake in the Barrens, most of it under the ground (Dec 28, FAULTS 100).
bool AiBotAI::NormalPlunges(PointsArray const& way) const
{
    if (SuiNormal::Plunges(way)) return true;
    if (way.size() > 3) return false;           // a corridor of the mesh has a corner every few yards; that line has none
    TerrainInfo const* land = me->GetMap()->GetTerrain();
    for (size_t i = 1; i < way.size(); ++i)
    {
        Vector3 const from = way[i - 1], step = way[i] - from;
        float const length = step.length();
        if (length < 60.f) continue;
        unsigned const parts = std::min(200u, unsigned(length / 15.f));
        unsigned inside = 0;
        for (unsigned k = 1; k < parts; ++k)
        {
            Vector3 const p = from + step * (float(k) / parts);
            float const ground = land->GetHeightStatic(p.x, p.y, p.z + 200.f, false);
            float const water = land->GetWaterLevel(p.x, p.y, p.z);
            if (water > INVALID_HEIGHT && water > ground && p.z < water + 3.f) continue;       // swimming, on top or below
            if (ground > INVALID_HEIGHT && (p.z < ground - 6.f || p.z > ground + 25.f)) ++inside;
        }
        if (inside > 2) return true;
    }
    return false;
}

// 0 = no portal needed, 1 = `goal` is the portal now, 2 = gone through this moment.
int AiBotAI::NormalGate(Vector3& goal)
{
    using namespace SuiNormal;
    auto& g = m_normal.gate;
    if (!me->IsAlive() || me->IsInCombat() || me->GetTransport() || me->GetMap()->IsDungeon() || m_currentTask.isRtsCommand) return 0;
    uint32 const now = WorldTimer::getMSTime(), map = me->GetMapId();
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()), dest = goal;
    bool const known = g.at && g.map == map && (g.dest - dest).length() < 10.f && WorldTimer::getMSTimeDiff(g.at, now) < (g.id ? 1800000u : 300000u);
    if (!known)
    {
        g.at = now ? now : 1u; g.map = map; g.dest = dest; g.id = 0; g.tries = 0;
        float const direct = (dest - here).length();
        float best = 2.f * direct + 300.f;
        bool asked = false;
        for (auto const& itr : sObjectMgr.GetAreaTriggersMap())
        {
            if (itr.second.map_id != map) continue;
            AreaTriggerTeleport const* leads = sObjectMgr.GetAreaTriggerTeleport(itr.first);
            if (!leads || leads->destination.mapId != map) continue;
            Vector3 const in(itr.second.x, itr.second.y, itr.second.z), out(leads->destination.x, leads->destination.y, leads->destination.z);
            float const to = (in - here).length(), from = (dest - out).length();
            if (from > 0.6f * direct || to > 2500.f || to + from >= best) continue;
            bool whole = false;
            unsigned pieces = 0;
            if (!asked)
            {
                asked = true;
                SearchRoad(me, here, dest, whole, pieces);
                if (whole) return 0;            // on foot, then
            }
            auto const there = SearchRoad(me, here, in, whole, pieces);
            if (!there || (!whole && (there->back() - in).length() > 12.f)) continue;
            auto const onward = SearchRoad(me, out, dest, whole, pieces);
            if (!onward || (!whole && (onward->back() - dest).length() > 30.f)) continue;
            best = to + from;
            g.id = itr.first;
        }
        if (asked)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-GATE] %s: from %.0f,%.0f,%.0f to %.0f,%.0f,%.0f no road on foot, portal %u, %u ms", me->GetName(),
                here.x, here.y, here.z, dest.x, dest.y, dest.z, g.id, WorldTimer::getMSTimeDiff(now, WorldTimer::getMSTime()));
    }
    if (!g.id) return 0;
    AreaTriggerEntry const* door = sObjectMgr.GetAreaTrigger(g.id);
    if (!door) { g.id = 0; return 0; }
    if (NormalStepThrough(door, map))
    {
        CB_HITV(me->GetGUIDLow(), "cpp-normal: through a portal of the same map", g.id);
        g.id = 0;                       // the rest on foot
        g.at = now ? now : 1u;
        ClearStoredPath();
        return 2;
    }
    if (IsPointInAreaTriggerZone(door, map, here.x, here.y, here.z, 2.0f) && ++g.tries > 8) { g.id = 0; g.at = now ? now : 1u; return 0; }
    goal = Vector3(door->x, door->y, door->z);
    return 1;
}
