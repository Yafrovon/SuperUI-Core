// [NORMAL-RULES] Long roads (2026-12-27). Included by SuiNormalWalk.inl.
//
// The ordinary search looks at 2048 pieces of ground and then walks to the one nearest to the goal: on the mesa of the tauren that is
// the edge of the cliff above Bloodhoof, and there it ended; the old engine jumped. Where the ordinary way stops short, the same ground
// is searched once with room for 65535 pieces, and the road found is walked from station to station. Whoever is near shares it.

#include "MoveMap.h"
#include "SuiNormalFire.inl"

namespace SuiNormal
{
    struct Road { uint32 map, at; Vector3 from, to; std::shared_ptr<std::vector<Vector3>> points; bool whole; };

    // Where nobody has been for a while the ground is not in memory, and every road across it looks like none at all.
    static void Unfold(Map* map, Vector3 const& a, Vector3 const& b, bool wide)
    {
        std::set<std::pair<int, int>> seen;
        Vector3 const way = b - a;
        float const len = std::max(1.f, std::hypot(way.x, way.y));
        float const reach = wide ? 2400.f : 800.f, ends = wide ? 1500.f : 400.f;
        for (float at = -ends; at < len + ends + 250.f; at += 250.f)
            for (float side = -reach; side <= reach; side += 400.f)
            {
                float const gx = a.x + way.x / len * at - way.y / len * side, gy = a.y + way.y / len * at + way.x / len * side;
                if (!MaNGOS::IsValidMapCoord(gx, gy)) continue;
                if (seen.insert({ int(std::floor(gx / 533.3333f)), int(std::floor(gy / 533.3333f)) }).second)
                    map->GetTerrain()->GetHeightStatic(gx, gy, a.z + 5.f);
            }
    }

    static std::shared_ptr<std::vector<Vector3>> SearchRoad(Player* me, Vector3 const& from, Vector3 const& to, bool& whole, unsigned& pieces, bool* noRoom = nullptr, bool detour = false)
    {
        whole = false;
        if (noRoom) *noRoom = false;
        pieces = 0;
        Unfold(me->GetMap(), from, to, detour);
        dtNavMesh const* mesh = MMAP::MMapFactory::createOrGetMMapManager()->GetNavMesh(me->GetMapId());
        if (!mesh) return nullptr;
        static thread_local std::map<uint32, std::pair<dtNavMesh const*, dtNavMeshQuery*>> queries;
        auto& known = queries[me->GetMapId()];
        if (known.first != mesh || !known.second)
        {
            if (known.second) dtFreeNavMeshQuery(known.second);
            known = { mesh, dtAllocNavMeshQuery() };
            if (!known.second || dtStatusFailed(known.second->init(mesh, 65535))) return nullptr;
        }
        dtNavMeshQuery* query = known.second;
        dtQueryFilter filter;           // as PathInfo::createFilter for a character
        filter.setIncludeFlags(NAV_GROUND | NAV_WATER);
        filter.setExcludeFlags(NAV_STEEP_SLOPES | (SuiNormalShunsFire(me) ? NAV_BURNS : 0));
        float const near[3] = { 4.f, 8.f, 4.f }, wide[3] = { 12.f, 20.f, 12.f };
        float const a[3] = { from.y, from.z, from.x }, b[3] = { to.y, to.z, to.x };
        dtPolyRef first = 0, last = 0;
        float pa[3], pb[3];
        for (auto const* box : { near, wide })
        {
            if (!first) query->findNearestPoly(a, box, &filter, &first, pa);
            if (!last) query->findNearestPoly(b, box, &filter, &last, pb);
        }
        if (!first || !last) return nullptr;
        static thread_local std::vector<dtPolyRef> polys(8192);
        int count = 0;
        dtStatus const found = query->findPath(first, last, pa, pb, &filter, polys.data(), &count, int(polys.size()));
        if (dtStatusFailed(found) || count < 2) return nullptr;
        if (noRoom) *noRoom = dtStatusDetail(found, DT_OUT_OF_NODES | DT_BUFFER_TOO_SMALL);     // broke off for want of room, so it proves nothing
        pieces = unsigned(count);
        whole = polys[count - 1] == last;
        if (!whole && dtStatusFailed(query->closestPointOnPoly(polys[count - 1], b, pb, nullptr))) return nullptr;
        static thread_local std::vector<float> corners(4096 * 3);
        int turns = 0;
        if (dtStatusFailed(query->findStraightPath(pa, pb, polys.data(), count, corners.data(), nullptr, nullptr, &turns, 4096)) || turns < 2) return nullptr;
        auto road = std::make_shared<std::vector<Vector3>>();
        for (int i = 0; i < turns; ++i)
        {
            Vector3 const p(corners[i * 3 + 2], corners[i * 3], corners[i * 3 + 1]);
            if (!road->empty())
            {
                Vector3 const q = road->back();
                unsigned const parts = std::max(1u, unsigned((p - q).length() / 15.f));
                for (unsigned k = 1; k < parts; ++k) road->push_back(q + (p - q) * (float(k) / parts));
            }
            road->push_back(p);
        }
        return road;
    }
}

// The next station of the long road to `dest`. False = the ordinary way will do, or there is no other either.
bool AiBotAI::NormalRoad(Vector3 const& dest, Vector3& station)
{
    using namespace SuiNormal;
    auto& r = m_normal.road;
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    uint32 const now = WorldTimer::getMSTime();
    // Right above a cave the goal inside is near, and the way to it long (Dec 28: a ghost 41 yards beside and 65 above its body).
    if (me->GetMap()->IsDungeon() || (std::hypot(dest.x - here.x, dest.y - here.y) < 60.f && std::fabs(dest.z - here.z) < 20.f)) return false;
    if (r.points && ((r.dest - dest).length() > 10.f || r.map != me->GetMapId() || WorldTimer::getMSTimeDiff(r.at, now) > 1200000u)) r.points.reset();
    auto nearest = [&](size_t& index)
    {
        float best = 1e6f;
        for (size_t i = 0; i < r.points->size(); ++i)
        {
            float const d = ((*r.points)[i] - here).length();
            if (d < best) { best = d; index = i; }
        }
        return best;
    };
    size_t at = 0;
    if (r.points && nearest(at) > 45.f) r.points.reset();     // chased off the road: a new one from here
    if (!r.points)
    {
        if (r.noneAt && (r.dest - dest).length() < 10.f && WorldTimer::getMSTimeDiff(r.noneAt, now) < 60000u) return false;
        static std::vector<Road> known;
        static std::mutex lock;
        std::lock_guard<std::mutex> guard(lock);
        known.erase(std::remove_if(known.begin(), known.end(), [&](Road const& k) { return WorldTimer::getMSTimeDiff(k.at, now) > 600000u; }), known.end());
        r.dest = dest; r.map = me->GetMapId(); r.at = now; r.noneAt = 0; r.noWay = 0.f; r.last = 0; r.stuck = 0;
        // The wide search costs up to two seconds, and the sea does not dry up: the answer holds for half an hour, for whoever stands near.
        struct NoWay { uint32 map, at; Vector3 from, to; float gap; };
        static std::vector<NoWay> closed;
        closed.erase(std::remove_if(closed.begin(), closed.end(), [&](NoWay const& k) { return WorldTimer::getMSTimeDiff(k.at, now) > 1800000u; }), closed.end());
        for (NoWay const& k : closed)
            if (k.map == r.map && (k.from - here).length() < 150.f && (k.to - dest).length() < 15.f)
            {
                r.noneAt = now ? now : 1u;
                r.noWay = k.gap;
                return false;
            }
        for (Road const& k : known)
            if (k.map == r.map && (k.from - here).length() < 30.f && (k.to - dest).length() < 8.f) r.points = k.points;
        if (!r.points)
        {
            bool whole = false, tight = false;
            unsigned pieces = 0;
            auto road = SearchRoad(me, here, dest, whole, pieces, &tight);
            // Before "there is no way" the land far beside the straight line as well: from Mulgore to Stonetalon it leads through the Barrens, 1300 yards
            // to the side, and that ground was not in memory (Berenmane, Dec 28, 15:28, FAULTS 135).
            if (road && !whole && !tight && (road->back() - dest).length() > 300.f)
            {
                bool all = false, none = false;
                unsigned more = 0;
                auto detour = SearchRoad(me, here, dest, all, more, &none, true);
                if (detour && (all || (detour->back() - dest).length() + 50.f < (road->back() - dest).length()))
                {
                    road = detour; whole = all; tight = none; pieces = more;
                }
            }
            float length = 0.f;
            if (road) for (size_t i = 1; i < road->size(); ++i) length += ((*road)[i] - (*road)[i - 1]).length();
            float const gap = road ? (road->back() - dest).length() : 0.f;     // height counts: the edge above a goal is not near it
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-ROAD] %s: %s to %.1f,%.1f,%.1f: %.0f yd over %u pieces, %.0f yd short%s, %u ms", me->GetName(),
                !road ? "none" : whole ? "whole" : "part", dest.x, dest.y, dest.z, length, pieces, gap, tight ? ", no room" : "", WorldTimer::getMSTimeDiff(now, WorldTimer::getMSTime()));
            // An island of a few yards says nothing about the goal: first off it (NormalWayOut). "No way" after two pieces kept Xanstrider in
            // Stormwind's castle for twenty minutes (Dec 28, 16:29, FAULTS 144).
            bool const island = road && !whole && pieces < 16 && length < 80.f;
            if (island) r.islandAt = now ? now : 1u;
            // A road that ends far from the goal again leads only to another edge.
            if (!road || (!whole && gap > 40.f && gap > 0.4f * (dest - here).length()))
            {
                r.noneAt = now ? now : 1u;
                // Broken off for want of room as well: 65535 pieces of ground looked at and still 3695 yards short (Ravaris, Elwynn to Ironforge, Dec 28,
                // 16:14) is no way this engine can walk.
                if (road && gap > 300.f && !island)
                {
                    r.noWay = gap;
                    closed.push_back({ r.map, now, here, dest, gap });
                }
                return false;
            }
            known.push_back({ r.map, now, here, dest, road, whole });
            r.points = road;
        }
        nearest(at);
    }
    auto const& p = *r.points;
    if (at > r.last) { r.last = at; r.stuck = 0; }
    else if (++r.stuck > 6) { r.points.reset(); r.noneAt = now ? now : 1u; return false; }
    float ahead = 0.f;
    size_t next = at;
    while (next + 1 < p.size() && ahead < 150.f) { ahead += (p[next + 1] - p[next]).length(); ++next; }
    if (next == at || (p[next] - here).length() < 4.f) return false;    // its end: the last steps the ordinary way
    // Between two corners the points lie on a straight line, over a valley in the air and in a hill under the ground, and there is no path to
    // such a one: "no way to the lift" from Bloodhoof, on a road just found (Dec 28, FAULTS 98). On the ground, and only one we get to.
    for (int tries = 0; tries < 6; ++tries)
    {
        Vector3 spot = p[next];
        float h = spot.z;
        if (Ground{ me->GetMap() }.GetHeightInRange(spot.x, spot.y, h, 12.f)) spot.z = h;
        PathInfo way(me);
        way.calculate(spot.x, spot.y, spot.z);
        if (UsablePath(way) && !(way.getPathType() & PATHFIND_INCOMPLETE)) { station = spot; return true; }
        if (next <= at + 1) break;
        next = at + std::max<size_t>(1, (next - at) * 2 / 3);
    }
    station = p[next];
    return true;
}
