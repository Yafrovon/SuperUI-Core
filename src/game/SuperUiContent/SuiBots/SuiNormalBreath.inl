// [NORMAL-RULES] A player under water watches the breath bar and swims up in time. Ours walked about on the sea floor until they drowned:
// nineteen deaths without a fight between Dec 27, 23:52 and Dec 28, 02:56, four of one party within forty seconds (FAULTS 66).

// True while the breath owns the tick.
bool AiBotAI::NormalBreath()
{
    auto& n = m_normal;
    uint32 const now = WorldTimer::getMSTime();
    uint32 const passed = std::min(WorldTimer::getMSTimeDiff(n.breathMs, now), 5000u);
    n.breathMs = now;
    // (Undead hold it longer; they go up as early as everybody else.)
    uint32 const full = me->IsAlive() && !me->HasAuraType(SPELL_AURA_WATER_BREATHING)
        ? sWorld.getConfig(CONFIG_UINT32_MIRRORTIMER_BREATH_MAX) * IN_MILLISECONDS : 0;
    if (!full)                                   // dead, or breathing water
    {
        n.breathUsed = 0;
        n.surfacing = 0;
        return false;
    }
    // The server's own bar: a second for a second below, ten for one above.
    bool const under = me->IsUnderwater();
    if (under) n.breathUsed += passed;
    else n.breathUsed -= std::min(n.breathUsed, passed * 10u);
    if (!under && (!n.surfacing || n.breathUsed * 10u < full))
    {
        n.surfacing = 0;
        return false;
    }
    if (!under) return true;                     // up there: a few deep breaths first
    TerrainInfo const* land = me->GetMap()->GetTerrain();
    float const x = me->GetPositionX(), y = me->GetPositionY(), z = me->GetPositionZ();
    float const level = land->GetWaterLevel(x, y, z);
    if (level <= INVALID_HEIGHT) return false;
    // Time to go: the way up at swimming speed, and a third of the bar to spare for whatever holds us.
    float const speed = std::max(2.f, me->GetSpeed(MOVE_SWIM));
    uint32 const way = uint32(std::max(0.f, level - z) / speed * 1000.f);
    if (!n.surfacing && n.breathUsed + way + full / 3 < full) return false;
    if (n.surfacing && WorldTimer::getMSTimeDiff(n.surfacing, now) < std::max(3000u, way + 1000u)) return true;
    for (float away : { 0.f, 6.f, 12.f, 22.f })
        for (int k = 0; k < (away > 0.f ? 8 : 1); ++k)
        {
            float const tx = x + away * std::cos(k * 0.785f), ty = y + away * std::sin(k * 0.785f);
            float const top = land->GetWaterLevel(tx, ty, z);
            if (top <= INVALID_HEIGHT || std::fabs(top - level) > 3.f) continue;
            if (!me->GetMap()->isInLineOfSight(x, y, z + 1.f, tx, ty, top + 0.5f, true, false)) continue;
            if (!n.surfacing)
            {
                CB_HITV(me->GetGUIDLow(), "cpp-normal: out of breath, swims up", level - z);
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-BREATH] %s: %u of %u s used, swims up %.0f yd%s", me->GetName(), n.breathUsed / 1000u,
                    full / 1000u, level - z, me->IsInCombat() ? " out of a fight" : "");
            }
            n.surfacing = now ? now : 1u;
            StopMoving();
            ClearStoredPath();
            PointsArray path;
            path.push_back(Vector3(x, y, z));
            path.push_back(Vector3(tx, ty, top - 0.6f));
            AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, path, MOVE_NONE, me->GetSpeed(MOVE_SWIM));
            return true;
        }
    return false;
}

// Whoever only wants to the other side swims on the surface. The mesh knows the sea floor, so two parties crossed the river mouth between the Barrens and
// Durotar 15 to 20 yards down, among mak'rura of 18, and lost four each (Dec 28, 2026, 18:01 and 20:40, FAULTS 165). A point under open water is lifted to
// just below the surface; where the goal itself lies below, the last stretch stays as it is. True: most of it is swum now.
bool AiBotAI::NormalSurface(PointsArray& way, bool quiet)
{
    if (way.size() < 2) return false;
    TerrainInfo const* land = me->GetMap()->GetTerrain();
    Vector3 const goal = m_pathWaypoints.empty() ? way.back() : m_pathWaypoints.back();
    float const deep = land->IsUnderWater(goal.x, goal.y, goal.z) ? land->GetWaterLevel(goal.x, goal.y, goal.z) - goal.z : 0.f;
    size_t lifted = 0;
    float most = 0.f;
    for (size_t i = 1; i < way.size(); ++i)
    {
        Vector3& at = way[i];
        if (!land->IsUnderWater(at.x, at.y, at.z)) continue;
        if (deep > 3.f && std::hypot(at.x - goal.x, at.y - goal.y) < deep * 1.5f + 10.f) continue;
        float const level = land->GetWaterLevel(at.x, at.y, at.z);
        if (level <= INVALID_HEIGHT || level - at.z < 2.f) continue;
        if (!me->GetMap()->isInLineOfSight(at.x, at.y, at.z + 1.f, at.x, at.y, level + 0.5f, true, false)) continue;      // a roof above
        most = std::max(most, level - at.z);
        at.z = level - 0.6f;
        ++lifted;
    }
    if (!lifted || quiet) return false;
    CB_HITV(me->GetGUIDLow(), "cpp-normal: swims on the surface", lifted);
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-BREATH] %s: on the surface, %u of %u points lifted, up to %.0f yd", me->GetName(), unsigned(lifted), unsigned(way.size()), most);
    return lifted * 2 > way.size();
}

// Is most of this stretch under water? Then it is swum, not run: 4.7 yards a second instead of 7 (FAULTS 67).
bool AiBotAI::NormalWet(PointsArray const& way) const
{
    TerrainInfo const* land = me->GetMap()->GetTerrain();
    size_t wet = 0;
    for (Vector3 const& at : way)
        if (land->IsUnderWater(at.x, at.y, at.z)) ++wet;
    if (wet * 2 <= way.size()) return false;
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-BREATH] %s: swims a stretch, %u of %u points under water", me->GetName(), unsigned(wet), unsigned(way.size()));
    return true;
}
