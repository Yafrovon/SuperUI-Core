#include "CreatureGroups.h"
// [NORMAL-RULES] Getting about without jumps (2026-12-27). Included by SuiNormalRules.inl.
//
// The walkable mesh has holes: a tent, an inn or a ledge can be a patch joined to nothing. The old engine jumped out, and
// it jumped onto monsters up to 110 yards away whenever the chase found no complete way. Here the feet do it: a target too
// far for the chase is approached leg by leg, and from a cut-off patch the ground itself is searched (SuiWorldRecovery.h,
// taken over from the TBC core as it is) for a place with an honest way on, or one's own footsteps are followed back.

namespace SuiNormal
{
    // The four questions SuiWorldRecovery asks about the terrain, answered by this core.
    struct Ground
    {
        Map* m;
        bool GetHeightInRange(float x, float y, float& z, float search) const
        {
            float const land = m->GetTerrain()->GetHeightStatic(x, y, z, false);
            float const built = VMAP::VMapFactory::createOrGetVMapManager()->getHeight(m->GetId(), x, y, z + 2.f, search + 2.f);
            bool const a = land > INVALID_HEIGHT && std::fabs(z - land) < search, b = built > INVALID_HEIGHT && std::fabs(z - built) < search;
            if (!a && !b) return false;
            z = a && b ? ((built > land || std::fabs(land - z) > std::fabs(built - z)) ? built : land) : a ? land : built;
            return true;
        }
        bool GetHitPosition(float sx, float sy, float sz, float& x, float& y, float& z, float back) const { return m->GetLosHitPosition(sx, sy, sz, x, y, z, back); }
        bool IsInLineOfSight(float ax, float ay, float az, float bx, float by, float bz, bool ignoreM2) const { return m->isInLineOfSight(ax, ay, az, bx, by, bz, true, ignoreM2); }
    };
}

void AiBotAI::NormalFootsteps()
{
    auto& n = m_normal;
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    if (!me->IsAlive() || me->IsTaxiFlying() || me->GetTransport() || me->IsInWater()) return;
    if (!n.trail.empty())
    {
        float const moved = (here - n.trail.back()).length();
        if (n.trailMap != me->GetMapId() || SuiWorldRecovery::TrailBroken(moved)) n.trail.clear();
        else if (!SuiWorldRecovery::KeepStep(moved)) return;
    }
    n.trailMap = me->GetMapId();
    n.trail.push_back(here);
    if (n.trail.size() > 48) n.trail.erase(n.trail.begin());
}

// Up about a yard, down a few, nothing in the way at chest and head height: from cell to cell until `goal` holds.
bool AiBotAI::NormalHops(Vector3 const& here, std::function<bool(Vector3 const&)> const& goal, unsigned asks, PointsArray& walk,
    std::function<bool(Vector3 const&)> const& near, float drop)
{
    struct Step { Vector3 at; int gx, gy, parent; };
    SuiNormal::Ground ground{ me->GetMap() };
    m_normal.hopMs = WorldTimer::getMSTime();
    std::vector<Step> steps;
    steps.reserve(720);
    std::vector<uint8> seen(81 * 81, 0);
    steps.push_back({ here, 0, 0, -1 });
    seen[40 * 81 + 40] = 1;
    unsigned asked = 0, steep = 0, deep = 0, wall = 0, none = 0;
    std::string edge;
    auto blocked = [&](unsigned& count, char const* why, Vector3 const& from, float x, float y, float z)
    {
        if (count++ % 25 == 0 && edge.size() < 500)
        {
            char one[72];
            snprintf(one, sizeof(one), " %s(%.0f,%.0f,%.1f>%.0f,%.0f,%.1f)", why, from.x, from.y, from.z, x, y, z);
            edge += one;
        }
    };
    size_t const most = drop > 6.f ? 2600 : 1000;
    for (size_t i = 0; i < steps.size() && steps.size() < most; ++i)
    {
        Step const cur = steps[i];
        bool const there = near && near(cur.at);
        // Looking for a jump down, the platform itself has been asked already: only what lies below it.
        bool const worth = drop > 6.f ? here.z - cur.at.z > 5.f && cur.gx % 2 == 0 && cur.gy % 2 == 0 : i % 3 == 0;
        if (there || (cur.gx * cur.gx + cur.gy * cur.gy >= 4 && worth && asked < asks))
        {
            if (!there) ++asked;
            if (there || goal(cur.at))
            {
                walk.clear();
                for (int k = int(i); k >= 0; k = steps[k].parent) walk.push_back(steps[k].at);
                std::reverse(walk.begin(), walk.end());
                m_normal.hopSteps = unsigned(steps.size());
                return true;
            }
        }
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
            {
                int const gx = cur.gx + dx, gy = cur.gy + dy;
                if (std::abs(gx) > 40 || std::abs(gy) > 40 || seen[(gx + 40) * 81 + gy + 40]) continue;
                float const nx = here.x + gx, ny = here.y + gy, flat = dx && dy ? 1.41f : 1.f;
                float nz = cur.at.z;
                if (!ground.GetHeightInRange(nx, ny, nz, drop + 0.5f)) { blocked(none, "none", cur.at, nx, ny, nz); continue; }
                // A jump clears a parapet of a yard and a half; used only where walking has already failed.
                float const rise = nz - cur.at.z;
                if (rise > (drop > 6.f ? std::max(1.6f, 1.2f * flat) : 1.2f * flat)) { blocked(steep, "up", cur.at, nx, ny, nz); continue; }
                if (cur.at.z - nz > drop) { blocked(deep, "down", cur.at, nx, ny, nz); continue; }
                bool clear = true;
                // Over an edge: first straight out, then down. A slanting line would run through the floor we stand on.
                float const level = cur.at.z - nz > 2.f ? cur.at.z : nz, start = rise > 1.2f ? nz : cur.at.z;
                for (float h : { 1.2f, 1.9f })
                {
                    float hx = nx, hy = ny, hz = level + h;
                    if (clear && ground.GetHitPosition(cur.at.x, cur.at.y, start + h, hx, hy, hz, 0.f)) clear = false;
                }
                if (clear && level != nz)
                {
                    float hx = nx, hy = ny, hz = nz + 1.f;
                    if (ground.GetHitPosition(nx, ny, level + 1.2f, hx, hy, hz, 0.f)) clear = false;
                }
                if (!clear) { blocked(wall, "wall", cur.at, nx, ny, nz); continue; }
                seen[(gx + 40) * 81 + gy + 40] = 1;
                steps.push_back({ Vector3(nx, ny, nz), gx, gy, int(i) });
            }
    }
    m_normal.hopSteps = unsigned(steps.size());
    if (WorldTimer::getMSTimeDiff(m_normal.hopLogMs, m_normal.hopMs) > 60000u || !m_normal.hopLogMs || drop > 6.f)
    {
        m_normal.hopLogMs = m_normal.hopMs ? m_normal.hopMs : 1u;
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-HOP] %s: down to %.0f yd closed after %u cells, %u asked: %u without ground, %u too high, %u too deep, %u walls;%s",
            me->GetName(), drop, unsigned(steps.size()), asked, none, steep, deep, wall, edge.c_str());
    }
    return false;
}

// One slice of the search. 1 = found, already walking; 0 = still looking; -1 = nothing here.
int AiBotAI::NormalPocket(float x, float y, float z)
{
    using namespace SuiNormal;
    auto& n = m_normal;
    if (me->IsMoving() || me->IsInWater() || me->IsMounted()) return 0;
    Ground ground{ me->GetMap() };
    Vector3 const dest(x, y, z);
    Vector3 here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    float floor = here.z, link = 0.f, gap = 0.f;
    // The feet can hang a little above or below the ground after a fight on a slope.
    bool footed = false;
    for (float search : { 2.f, 6.f })
        if (!footed) { floor = here.z; footed = ground.GetHeightInRange(here.x, here.y, floor, search); }
    if (!footed && !me->IsInWater() && !me->GetTransport())
    {
        // Nothing under the feet: a player falls, and pays for it as a player does (the server's own rule for a fall).
        float const land = me->GetMap()->GetHeight(here.x, here.y, here.z, true, 80.f), depth = here.z - land;
        if (land > INVALID_HEIGHT && depth > 3.f && depth < 80.f)
        {
            CB_HITV(me->GetGUIDLow(), "cpp-normal: nothing under the feet, falling", depth);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-FALL] %s: nothing under the feet at (%.1f, %.1f, %.1f), falls %.1f yd", me->GetName(), here.x, here.y, here.z, depth);
            StopMoving();
            me->NearLandTo(here.x, here.y, land + 0.1f, me->GetOrientation());   // what a client reports at the end of a fall
            float const part = 0.018f * depth - 0.2426f;
            if (part > 0.f) me->EnvironmentalDamage(DAMAGE_FALL, uint32(part * me->GetMaxHealth()));
            return 1;
        }
    }
    if (!footed || floor > here.z + 3.5f)
    {
        char off[144];
        snprintf(off, sizeof(off), "phase=no_floor|x=%.1f|y=%.1f|z=%.1f|land=%.1f|floor=%.1f", here.x, here.y, here.z,
            me->GetMap()->GetTerrain()->GetHeightStatic(here.x, here.y, here.z, false), footed ? floor : -1.f);
        BridgeSendEvent("WORLD_FOOTING", off);
        return -1;
    }
    here.z = floor;
    auto connected = [&](Vector3 const& end)
    {
        // The goal itself may stand where there is no mesh at all (somebody in a tent): close enough on foot is there.
        if (std::hypot(end.x - dest.x, end.y - dest.y) < 2.5f && std::fabs(end.z - dest.z) < 2.f)
        {
            link = 0.f; gap = (end - dest).length();
            return SuiWorldRecovery::ClearJoin(&ground, end, dest);
        }
        PathInfo onward(me);
        onward.setUseStrightPath(true);
        onward.calculate(end, dest);
        if (!UsablePath(onward)) return false;
        auto const& route = onward.getPath();
        link = (route.front() - end).length();
        gap = (route.back() - dest).length();
        // No short partial back into this patch.
        if (link > 0.75f || (gap > 3.f && gap + 80.f > std::min((dest - here).length(), (dest - end).length()))) return false;
        return SuiWorldRecovery::ClearJoin(&ground, end, route.front());
    };
    PointsArray walk;
    walk.push_back(here);
    bool found = false, retrace = false;
    for (int slice = 0; slice < 4 && !found; ++slice)
    {
        n.pocketClock += 700u;      // the search paces itself by the clock it is given
        found = n.pocketWalk.Find(&ground, me->GetMapId(), n.pocketClock, walk, connected) && connected(walk.back());
        if (!found && walk.size() != 1) { walk.clear(); walk.push_back(here); }
    }
    bool const done = n.pocketWalk.cursor && n.pocketWalk.cursor >= n.pocketWalk.nodes.size();
    if (!found && (done || n.pocketTicks % 6 == 5) && n.trailMap == me->GetMapId())
    {
        // Back the way this body came, to the first of its own footsteps that has a route.
        unsigned probes = 0;
        for (auto step = n.trail.rbegin(); step != n.trail.rend() && !retrace && probes < 14; ++step)
        {
            Vector3 const from = walk.back(), to = *step;
            float const flat = std::hypot(to.x - from.x, to.y - from.y);
            if (flat < 2.f) continue;
            if (!SuiWorldRecovery::CanRetrace(flat, to.z - from.z)) break;
            walk.push_back(to);
            if (walk.size() % 2 == 0) continue;
            ++probes;
            retrace = connected(to);
        }
        found = retrace;
    }
    // The strict search walks like on a pavement; in a hollow or on a ledge a player hops. Only to a place with an honest way on.
    bool hopped = false;
    if (!found && done && WorldTimer::getMSTimeDiff(n.hopMs, WorldTimer::getMSTime()) > 10000u)
    {
        auto const there = [&](Vector3 const& at)
        {   // speaking distance and in sight of the goal is there, too
            return (at - dest).length() < 4.f && me->GetMap()->isInLineOfSight(at.x, at.y, at.z + 1.8f, dest.x, dest.y, dest.z + 1.8f, true, false);
        };
        auto const onward = [&](Vector3 const& at) { return connected(at); };
        found = hopped = NormalHops(here, onward, 110, walk, there, 6.f);
        // No other way: jump down. Up to fourteen yards a fall costs nothing.
        // (Until Dec 28 not tried from a wide platform: the first search ended at its limit of cells. Two sat on Tiragarde Keep.)
        if (!found) found = hopped = NormalHops(here, onward, 110, walk, there, 13.f);
        // Higher than that a fall hurts, but a player who is up there for good takes it: about a sixth of the health at most.
        if (!found && me->GetHealthPercent() > 60.f && !me->IsInCombat())
        {
            found = hopped = NormalHops(here, onward, 110, walk, there, 24.f);
            float deepest = 0.f;
            for (size_t i = 1; found && i < walk.size(); ++i) deepest = std::max(deepest, walk[i - 1].z - walk[i].z);
            float const part = 0.018f * deepest - 0.2426f;
            if (part > 0.f)
            {
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-FALL] %s: jumps down %.1f yd, there is no other way", me->GetName(), deepest);
                me->EnvironmentalDamage(DAMAGE_FALL, uint32(part * me->GetMaxHealth()));
            }
        }
    }
    ++n.pocketTicks;
    if (!found && done)
    {
        char none[144];
        snprintf(none, sizeof(none), "phase=no_way|x=%.1f|y=%.1f|z=%.1f|floor=%.1f|searched=%u|hops=%u|trail=%u", here.x, here.y,
            me->GetPositionZ(), floor, unsigned(n.pocketWalk.nodes.size()), n.hopSteps, unsigned(n.trail.size()));
        BridgeSendEvent("WORLD_FOOTING", none);
    }
    if (!found) return done ? -1 : 0;
    ClearStoredPath();
    AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, walk, MOVE_NONE, std::min(7.f, me->GetSpeed(MOVE_RUN)));
    CB_HITV(me->GetGUIDLow(), "cpp-normal: walking out of a cut-off patch", retrace ? 1 : 0);
    char data[192];
    snprintf(data, sizeof(data), "phase=walk|pocket=1|steps=%u|join=%.2f|end_gap=%.1f|ticks=%u|retrace=%u|hop=%u|x=%.1f|y=%.1f|z=%.1f",
        unsigned(walk.size() - 1), link, gap, n.pocketTicks, retrace ? 1u : 0u, hopped ? 1u : 0u, here.x, here.y, here.z);
    BridgeSendEvent("WORLD_FOOTING", data);
    n.pocketTicks = 0;
    return 1;
}

// No way through the water by the mesh: swim up to 25 yards towards the goal, a little to the side if need be.
bool AiBotAI::NormalSwim(float x, float y)
{
    Map* map = me->GetMap();
    TerrainInfo const* land = map->GetTerrain();
    float const sx = me->GetPositionX(), sy = me->GetPositionY(), sz = me->GetPositionZ();
    float const surface = land->GetWaterLevel(sx, sy, sz);
    if (!me->IsInWater() && !(surface > INVALID_HEIGHT && surface >= sz - 0.5f && surface - sz < 30.f)) return false;
    float const dist = std::hypot(x - sx, y - sy);
    if (dist < 2.f) return false;
    SuiNormal::Ground ground{ map };
    float const heading = std::atan2(y - sy, x - sx), leg = std::min(25.f, dist);
    for (float turn : { 0.f, 0.52f, -0.52f, 1.05f, -1.05f, 1.57f, -1.57f })
        for (float len : { leg, leg * 0.5f })
        {
            if (len < 6.f) continue;
            float const tx = sx + len * std::cos(heading + turn), ty = sy + len * std::sin(heading + turn);
            float tz = sz + 2.f;
            if (land->IsInWater(tx, ty, sz) || land->IsUnderWater(tx, ty, sz))
            {
                float const level = land->GetWaterLevel(tx, ty, sz);
                tz = level > INVALID_HEIGHT ? std::min(sz, level) : sz;
            }
            else if (!ground.GetHeightInRange(tx, ty, tz, 4.f)) continue;
            if (!map->isInLineOfSight(sx, sy, sz + 1.f, tx, ty, tz + 1.f)) continue;
            PointsArray path;
            path.push_back(Vector3(sx, sy, sz));
            path.push_back(Vector3(tx, ty, tz));
            AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, path, MOVE_NONE, me->GetSpeed(MOVE_SWIM));
            char data[128];
            snprintf(data, sizeof(data), "phase=swim_out|turn=%.0f|len=%.0f|to=%.1f,%.1f,%.1f", turn * 57.3f, len, tx, ty, tz);
            BridgeSendEvent("WORLD_FOOTING", data);
            return true;
        }
    return false;
}

namespace SuiNormal
{
    // What one enemy weighs, measured on 200 fights of characters on their own at level 4 to 7 (Dec 28, 2026, fight_stat.sh):
    // health spent 9 % against one level below, 19 % at the same level, 30 % one above, 81 % two above (5 of 9 lost).
    inline float ByLevel(int above) { return std::pow(1.6f, float(above)); }
    // What one enemy weighs. An elite counts three of its level, and for somebody alone more than anybody can do until it is six levels below:
    // of 26 fights of one against one elite not one was won, three levels above Vagash (11) he still had half his health (Dec 28, 2026; FAULTS 133).
    inline float Weigh(Creature const* c, Player const* me)
    {
        CreatureInfo const* info = c->GetCreatureInfo();
        int const above = int(c->GetLevel()) - int(me->GetLevel());
        if (!info || info->rank == CREATURE_ELITE_NORMAL) return ByLevel(above);
        float const elite = 3.f * ByLevel(above);
        return info->rank != CREATURE_ELITE_RARE && above > -6 && !me->GetGroup() ? std::max(elite, 2.5f) : elite;
    }

    // Two at once cost three times as much as one, three six times: all of them hit until the first is dead, the rest until the
    // second is, and so on. 437 fights alone on Dec 28, 00:30 to 00:54: against one enemy 10 of 377 lost, against more 34 of 53;
    // health spent on one of the own level 24 %, on two one level below 59 %, on two of the own level more than anybody has.
    struct Many
    {
        float roots = 0.f, sum = 0.f;
        void add(float weight) { roots += std::sqrt(weight); sum += weight; }
        float together() const { return (roots * roots + sum) * 0.5f; }
    };
}

#include "SuiNormalLift.inl"
#include "SuiNormalRoad.inl"
#include "SuiNormalWatch.inl"

// In the water, and the mesh knows no way from this very spot to the goal, but one from a place nearby, and we can swim there: a steep bank or a wreck
// under the feet. Three of a party stood on Durotar's shore like that, from 15:49 on (Dec 28, 2026, FAULTS 140).
bool AiBotAI::NormalWade(float x, float y, float z)
{
    uint32 const now = WorldTimer::getMSTime();
    if (m_normalWadeMs && WorldTimer::getMSTimeDiff(m_normalWadeMs, now) < 5000u) return false;
    m_normalWadeMs = now ? now : 1u;
    TerrainInfo const* land = me->GetMap()->GetTerrain();
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()), goal(x, y, z);
    float const surface = land->GetWaterLevel(here.x, here.y, here.z);
    if (!me->IsInWater() && !(surface > INVALID_HEIGHT && surface >= here.z - 0.5f && surface - here.z < 30.f)) return false;
    int open = 0, asked = 0;
    for (float len : { 14.f, 24.f, 60.f, 120.f })
        for (int i = 0; i < 8; ++i)
        {
            Vector3 spot(here.x + len * std::cos(i * 0.785f), here.y + len * std::sin(i * 0.785f), here.z);
            bool const wet = land->IsInWater(spot.x, spot.y, here.z) || land->IsUnderWater(spot.x, spot.y, here.z);
            float const level = wet ? land->GetWaterLevel(spot.x, spot.y, here.z) : INVALID_HEIGHT;
            if (level > INVALID_HEIGHT) spot.z = level - 0.5f;
            else me->UpdateAllowedPositionZ(spot.x, spot.y, spot.z);
            PathInfo way(me);
            way.calculate(spot.x, spot.y, spot.z);
            PointsArray const& path = way.getPath();
            if ((way.getPathType() & PATHFIND_NOPATH) || path.size() < 2 || std::hypot(path.back().x - spot.x, path.back().y - spot.y) > 4.f || NormalPlunges(path)) continue;
            ++open;
            if (++asked > 8) break;
            bool whole = false;
            unsigned pieces = 0;
            auto const road = SuiNormal::SearchRoad(me, spot, goal, whole, pieces);
            if (!road || (!whole && (road->back() - spot).length() < 60.f)) continue;
            AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, path, MOVE_NONE, me->GetSpeed(me->IsInWater() ? MOVE_SWIM : MOVE_RUN));
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-ROAD] %s: no way from here in the water, first %.0f yd to %.0f,%.0f,%.0f, %u ms", me->GetName(), len,
                spot.x, spot.y, spot.z, WorldTimer::getMSTimeDiff(now, WorldTimer::getMSTime()));
            return true;
        }
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-ROAD] %s: no way from here in the water nor beside it: %d places in reach, %u ms", me->GetName(), open,
        WorldTimer::getMSTimeDiff(now, WorldTimer::getMSTime()));
    return false;
}

// A walk to (x, y, z) has no route. True = the feet are busy with the way out and the task stays armed: it goes on by
// itself from the next place. False = the ordinary failure, and the brain decides.
bool AiBotAI::NormalWayOut(float x, float y, float z, bool isolated)
{
    if (!me->IsAlive() || me->IsInCombat() || me->GetVictim() || me->IsBeingTeleported() || me->GetTransport() ||
        me->IsTaxiFlying())
        return false;
    auto& n = m_normal;
    uint32 const now = WorldTimer::getMSTime();
    // In a dungeon the search that leads the tank's steps leads the others after it. A healer could not follow the camp by 22 yards, 24 tries in 24
    // seconds, all of them four yards long (Ragefire Chasm, Dec 28, 2026, 17:38, FAULTS 147).
    if (me->GetMap()->IsDungeon())
    {
        using namespace SuiNormal;
        Vector3 const from(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()), goal(x, y, z);
        bool whole = false;
        unsigned pieces = 0;
        auto const road = SearchRoad(me, from, goal, whole, pieces);
        if (!road || road->size() < 2 || (!whole && (road->back() - goal).length() + 5.f > (from - goal).length())) return false;
        PointsArray leg;
        leg.push_back(from);
        float gone = 0.f;
        for (size_t i = 1; i < road->size() && gone < 60.f; ++i)
        {
            Vector3 const a = (*road)[i - 1], b = (*road)[i];
            unsigned const parts = std::max(1u, unsigned((b - a).length() / 4.f));
            for (unsigned k = 1; k <= parts; ++k) leg.push_back(a + (b - a) * (float(k) / parts));
            gone += (b - a).length();
        }
        CB_HITV(me->GetGUIDLow(), "cpp-normal: no path in the dungeon, by the long search", gone);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-ROAD] %s: no path in the dungeon, %.0f yd by the long search%s", me->GetName(), gone, whole ? "" : ", part");
        ClearStoredPath();
        m_currentTask.type = TASK_MOVE_TO;
        m_currentTask.x = x; m_currentTask.y = y; m_currentTask.z = z;
        me->GetMotionMaster()->Clear(false);
        AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, leg, MOVE_NONE, me->GetSpeed(MOVE_RUN));
        return true;
    }
    // The long search saw how small the ground is that we stand on.
    if (n.road.islandAt && WorldTimer::getMSTimeDiff(n.road.islandAt, now) < 15000u) isolated = true;
    auto arm = [&]()
    {
        ClearStoredPath();
        m_currentTask.type = TASK_MOVE_TO;
        m_currentTask.x = x; m_currentTask.y = y; m_currentTask.z = z;
        return true;
    };
    // The last steps have no way, but we stand within speaking distance and in sight: that is arrived.
    if (m_currentTask.type == TASK_MOVE_TO && !m_currentTask.creatureEntry && me->GetDistance(x, y, z) < INTERACTION_DISTANCE &&
        me->IsWithinLOS(x, y, z + 1.5f))
    {
        CB_HIT(me->GetGUIDLow(), "cpp-normal: within speaking distance, arrived");
        char data[96];
        snprintf(data, sizeof(data), "MOVE_TO arrived|x=%.1f|y=%.1f|z=%.1f", me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
        BridgeSendEvent("TASK_COMPLETE", data, m_currentTask.commandCbt);
        m_currentTask.Clear();
        ClearStoredPath();
        return true;
    }
    if (NormalSwim(x, y) || NormalWade(x, y, z)) return arm();
    if (!isolated && NormalLift(x, y, z)) return arm();
    if (std::hypot(n.stuckX - me->GetPositionX(), n.stuckY - me->GetPositionY()) > 2.f || WorldTimer::getMSTimeDiff(n.stuckAt, now) > 180000u)
    {
        n.stuckFails = 0;
        n.stuckSince = now;
        n.pocketTicks = 0;
    }
    n.stuckX = me->GetPositionX(); n.stuckY = me->GetPositionY(); n.stuckAt = now;
    ++n.stuckFails;
    // One failure from open ground says something about the goal, three from the same feet something about the feet.
    // A goal a few steps away is looked for at once, but not for long: it may be on another floor.
    bool const close = std::hypot(x - n.stuckX, y - n.stuckY) < 25.f && std::fabs(z - me->GetPositionZ()) < 6.f;
    if ((!isolated && !close && n.stuckFails < 3) || WorldTimer::getMSTimeDiff(n.stuckSince, now) > (isolated ? 90000u : 30000u)) return false;
    return NormalPocket(x, y, z) >= 0 && arm();
}

// The chase found no complete way: walk there leg by leg, eyes on the same target.
void AiBotAI::NormalApproach(Unit* target)
{
    m_normal.approach = target->GetObjectGuid();
    m_normal.approachSince = WorldTimer::getMSTime();
    m_normal.pocketTicks = 0;
    me->AttackStop(false);
    StopMoving();
}

// True while the approach owns the tick.
bool AiBotAI::NormalApproachTick()
{
    auto& n = m_normal;
    if (n.approach.IsEmpty()) return false;
    Creature* target = me->GetMap()->GetCreature(n.approach);
    uint32 const now = WorldTimer::getMSTime();
    auto end = [&](uint32 ignoreMs)
    {
        if (ignoreMs) m_combatIgnore[n.approach.GetCounter()] = ignoreMs;
        n.approach.Clear();
        return false;
    };
    if (!target || !target->IsAlive() || me->IsInCombat() || me->GetVictim() || m_currentTask.type != TASK_GRIND ||
        (target->HasFlag(UNIT_DYNAMIC_FLAGS, UNIT_DYNFLAG_TAPPED) && !target->IsTappedBy(me)))
        return end(0);
    if (WorldTimer::getMSTimeDiff(n.approachSince, now) > 60000u) return end(60000u);
    float const tx = target->GetPositionX(), ty = target->GetPositionY(), tz = target->GetPositionZ();
    float const dist = me->GetDistance(target);
    if (dist < 28.f && me->IsWithinLOSInMap(target))
    {
        // Close enough for the ordinary pull, if there is a complete way now.
        PathInfo last(me);
        last.calculate(tx, ty, tz);
        if (last.getPathType() & PATHFIND_NORMAL) return end(0);
    }
    if (me->IsMoving()) return true;
    PathInfo path(me);
    path.calculate(tx, ty, tz);
    if (SuiNormal::UsablePath(path))
    {
        auto const& points = path.getPath();
        float const gain = SuiNormal::Gap(points.front(), tx, ty, tz) - SuiNormal::Gap(points.back(), tx, ty, tz);
        if (gain >= 5.f)
        {
            PointsArray leg;
            float left = 45.f;
            for (Vector3 const& p : points)
            {
                if (!leg.empty() && (left -= (p - leg.back()).length()) < 0.f && leg.size() > 1) break;
                leg.push_back(p);
            }
            AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, leg, MOVE_NONE, std::min(9.f, me->GetSpeed(MOVE_RUN)));
            return true;
        }
    }
    int const out = NormalPocket(tx, ty, tz);
    if (out < 0)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-normal: no way to the target, left alone", target->GetEntry());
        return end(60000u);
    }
    return true;
}

// Who comes along when we pull this one? The target, its neighbours, and whoever notices us on the way to it, each weighed
// by level: two levels above us count 1.7, two below 0.6, an elite three times that (Weigh). A party counts everybody who is near.
float AiBotAI::NormalStrength(bool several) const
{
    // Everybody learns from the own fights what an enemy of the own level costs (percent of health). A druid with a level 1 staff
    // paid 44, a mage 8 (Dec 28): one limit for all was too high for the one and too low for the other. 26 to begin with.
    float const toll = (26.f * 3.f + m_normal.tollSpent) / (3.f + m_normal.tollWeight);
    // One enemy of the own level always has to be possible (0.9), several do not: of 71 fights lost against several who stood there from the
    // beginning this limit saw 43 coming, without its floor 50, and it would have cost 1 of 254 won ones (Dec 28, 2026; FAULTS 102).
    float const alone = std::min(2.4f, std::max(several && SuiNormal::Trial() ? 0.5f : 0.9f, 45.f / std::max(toll, 1.f)));
    Group* g = me->GetGroup();
    if (!g) return alone;
    float const each = me->GetLevel() < 10 ? 0.6f : 0.75f;
    float strength = 1.f;
    for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
        if (Player* p = ref->getSource())
            // Only who can help now: near, on their feet, not in the middle of a meal (three of a party died one by one, FAULTS 38).
            if (p != me && p->IsAlive() && p->IsInMap(me) && me->GetDistance(p) < 25.f && p->IsStandingUp() && p->GetHealthPercent() > 50.f)
                strength += each * SuiNormal::ByLevel(int(p->GetLevel()) - int(me->GetLevel()));
    // Five kill five times as fast and share the blows: the square, as with the enemies.
    return std::max(alone, 1.2f * strength * strength);
}

float AiBotAI::NormalPullWeight(Unit const* target) const
{
    auto weigh = [&](Creature const* c)
    {
        return SuiNormal::Weigh(c, me);
    };
    Creature const* prey = target ? target->ToCreature() : nullptr;
    if (!prey) return 0.f;
    float const ax = me->GetPositionX(), ay = me->GetPositionY(), dx = prey->GetPositionX() - ax, dy = prey->GetPositionY() - ay;
    float const length = std::max(0.1f, std::sqrt(dx * dx + dy * dy));
    // Casters and hunters stop short of it; in a party somebody always has to go there.
    float const reach = me->GetGroup() || GetRole() != ROLE_RANGE_DPS ? length : std::max(0.f, length - 25.f);
    SuiNormal::Many all;
    all.add(weigh(prey));
    std::list<Unit*> around;
    float const radius = std::min(80.f, length + 25.f);
    MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck check(me, me, radius);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(around, check);
    Cell::VisitAllObjects(me, searcher, radius);
    for (Unit* u : around)
    {
        Creature* c = u ? u->ToCreature() : nullptr;
        if (!c || c == prey || !c->IsAlive() || !IsValidHostileTarget(c)) continue;
        // Princess and her entourage look neutral, but whoever touches one has all three (Frostmage, twice, Dec 28; FAULTS 50).
        CreatureGroup const* band = prey->GetCreatureGroup();
        if (band && band == c->GetCreatureGroup() && band->HasGroupFlag(OPTION_AGGRO_TOGETHER)) { all.add(weigh(c)); continue; }
        if (!me->IsHostileTo(c)) continue;
        if (c->IsInCombat() && c->GetVictim() && c->GetVictim() != me && !me->IsInSameGroupWith(c->GetVictim()->ToPlayer())) continue;
        float const px = c->GetPositionX() - ax, py = c->GetPositionY() - ay;
        float const along = std::min(reach, std::max(0.f, (px * dx + py * dy) / length));
        float const ox = px - dx / length * along, oy = py - dy / length * along;
        float const aside = std::sqrt(ox * ox + oy * oy);
        bool const notices = c->GetAttackDistance(me) > aside && std::fabs(c->GetPositionZ() - me->GetPositionZ() -
            (prey->GetPositionZ() - me->GetPositionZ()) * along / length) < 8.f;
        // Who stands within ten yards and is of the same kind is called to help (CreatureFamilyAssistanceRadius); a yard for its strolls.
        if (notices || c->GetDistance(prey) < (c->GetFactionTemplateId() == prey->GetFactionTemplateId() ? 11.f : 8.f) || c->GetVictim() == me)
            all.add(weigh(c));
    }
    return all.together();
}

// Only in the open: a dungeon has its own order of pulls. Beyond 60 yards it is judged when we are nearer.
bool AiBotAI::NormalTooMuch(Unit const* target) const
{
    if (!NormalRules() || !target || me->GetMap()->IsDungeon() || me->IsInCombat()) return false;
    uint32 const now = WorldTimer::getMSTime();
    auto refuse = [&]
    {
        if (m_normal.heavy.size() > 60) m_normal.heavy.clear();
        m_normal.heavy[target->GetGUIDLow()] = now;
        m_normal.refusedMs = now ? now : 1u;
        return true;
    };
    // From afar only its own weight and what we saw beside it a moment ago count. Not judged at all until Dec 28: the prey was
    // chosen beyond 60 yards, refused within them, the next one chosen beyond them, and so on for eight minutes.
    if (me->GetDistance(target) > 60.f)
    {
        Creature const* prey = target->ToCreature();
        CreatureInfo const* info = prey ? prey->GetCreatureInfo() : nullptr;
        if (info && SuiNormal::Weigh(prey, me) > NormalStrength())
            return refuse();
        if (NormalWayWeight(target) > NormalStrength()) return refuse();
        auto const seen = m_normal.heavy.find(target->GetGUIDLow());
        if (seen == m_normal.heavy.end() || WorldTimer::getMSTimeDiff(seen->second, now) > (me->GetGroup() ? 30000u : 90000u)) return false;
        m_normal.refusedMs = now ? now : 1u;
        return true;
    }
    // Lost to one of these from good health, man against man? Then not again at this level.
    auto const lost = m_normal.lostTo.find(target->GetEntry());
    if (!me->GetGroup() && lost != m_normal.lostTo.end() && lost->second >= me->GetLevel()) return refuse();
    // Neutral animals count as well (left out until Dec 28): a boar four levels above kills just the same, and the wolves
    // beside it do not ask whom we came for.
    float const pull = NormalPullWeight(target), way = NormalWayWeight(target), weight = std::max(pull, way);
    Creature const* one = target->ToCreature();
    float const itself = one ? SuiNormal::Weigh(one, me) : 0.f;
    float const strength = NormalStrength(way > 0.f || pull > itself * 1.01f);
    m_normal.judged = weight;
    m_normal.judgedFor = target->GetGUIDLow();
    if (weight <= strength) return false;
    CB_HITV(me->GetGUIDLow(), "cpp-normal: pull too heavy, left alone", weight);
    return refuse();
}

// Nothing but prey we refuse: the planner is told so and turns to something else, instead of our attacking it after three
// seconds all the same (the old way out of a dense field) or standing beside it.
bool AiBotAI::NormalPreyTooStrong(bool held)
{
    auto& n = m_normal;
    if (!NormalRules() || me->GetMap()->IsDungeon()) return false;
    if (!held && (!n.refusedMs || WorldTimer::getMSTimeDiff(n.refusedMs, WorldTimer::getMSTime()) > 5000u)) return false;
    // The run at the prey we have just refused ends here, and nobody strolls about in front of the camp meanwhile.
    if (me->GetVictim() && !me->IsInCombat()) me->AttackStop();
    if (me->IsMoving()) StopMoving();
    if (m_grindFreezeStreak < 12) return true;
    m_grindFreezeStreak = 0;
    if (!m_currentTask.creatureEntry) return true;
    CB_HITV(me->GetGUIDLow(), "cpp-normal: only prey too strong here, handed back", m_currentTask.creatureEntry);
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-OVERPULL] %s: only prey too strong for us here (entry=%u), handing back", me->GetName(), m_currentTask.creatureEntry);
    char ev[160];
    snprintf(ev, sizeof(ev), "x=%.1f|y=%.1f|z=%.1f|entry=%u|reason=too_strong", m_currentTask.x, m_currentTask.y, m_currentTask.z, m_currentTask.creatureEntry);
    BridgeSendEvent("GRIND_BLOCKED", ev, m_currentTask.commandCbt);
    return true;
}
