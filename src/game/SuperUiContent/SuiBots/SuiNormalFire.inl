// [NORMAL-RULES] Nobody runs through lava (2026-12-28, FAULTS 118). Included by SuiNormalRoad.inl.
//
// The mesh of the dungeons calls the bed of the lava ordinary ground: at every spot where four of five died in Ragefire Chasm it says
// "ground" and nothing else, so each search for a way, whoever asks, leads straight through. The pieces of ground that burn get a mark of
// their own in a bit nobody else looks at, and only characters under normal rules keep off it. Creatures and the raid see no difference.
// The server hurts nobody for standing in slime, so lava alone counts.

#include "MoveMap.h"

namespace SuiNormal
{
    unsigned short const NAV_BURNS = NAV_UNUSED2;

    static bool Magma(TerrainInfo const* land, float x, float y, float z)
    {
        return (land->getLiquidStatus(x, y, z + 0.1f, MAP_LIQUID_TYPE_MAGMA, nullptr) &
            (LIQUID_MAP_IN_WATER | LIQUID_MAP_UNDER_WATER | LIQUID_MAP_WATER_WALK)) != 0;
    }

    // Each piece of the mesh once, as soon as it is in memory. A piece counts if any of its corners, edges or its middle burns: a brush with
    // lava takes a character of level 15 most of its life, and the ways hug the corners.
    static void MarkFire(uint32 mapId, TerrainInfo const* land)
    {
        dtNavMesh* mesh = const_cast<dtNavMesh*>(MMAP::MMapFactory::createOrGetMMapManager()->GetNavMesh(mapId));
        if (!mesh || !land) return;
        static std::mutex lock;
        static std::map<uint32, std::pair<dtNavMesh const*, std::map<int, dtTileRef>>> marked;
        std::lock_guard<std::mutex> guard(lock);
        auto& known = marked[mapId];
        if (known.first != mesh) { known.first = mesh; known.second.clear(); }
        dtNavMesh const* read = mesh;
        for (int t = 0; t < read->getMaxTiles(); ++t)
        {
            dtMeshTile const* tile = read->getTile(t);
            if (!tile || !tile->header) continue;
            dtTileRef const ref = read->getTileRef(tile);
            auto const before = known.second.find(t);
            if (before != known.second.end() && before->second == ref) continue;
            known.second[t] = ref;
            uint32 const start = WorldTimer::getMSTime();
            uint32 burning = 0, partly = 0;
            for (int p = 0; p < tile->header->polyCount; ++p)
            {
                dtPoly const& poly = tile->polys[p];
                if (poly.getType() == DT_POLYTYPE_OFFMESH_CONNECTION || poly.vertCount < 3) continue;
                Vector3 corner[DT_VERTS_PER_POLYGON], middle(0.f, 0.f, 0.f);
                int const n = poly.vertCount;
                for (int k = 0; k < n; ++k)
                {
                    float const* v = &tile->verts[poly.verts[k] * 3];
                    corner[k] = Vector3(v[2], v[0], v[1]);
                    middle += corner[k] / float(n);
                }
                uint32 hot = Magma(land, middle.x, middle.y, middle.z) ? 1 : 0, all = 1;
                for (int k = 0; k < n; ++k)
                    for (Vector3 const& s : { corner[k], (corner[k] + corner[(k + 1) % n]) * 0.5f, (corner[k] + middle) * 0.5f })
                    {
                        ++all;
                        if (Magma(land, s.x, s.y, s.z)) ++hot;
                    }
                if (!hot) continue;
                ++burning;
                if (hot < all) ++partly;
                mesh->setPolyFlags(read->getPolyRefBase(tile) | dtPolyRef(p), poly.flags | NAV_BURNS);
            }
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-FIRE] map %u tile %d,%d: %d pieces, %u burn, %u of them in part, %u ms", mapId, tile->header->x,
                tile->header->y, tile->header->polyCount, burning, partly, WorldTimer::getMSTimeDiff(start, WorldTimer::getMSTime()));
        }
    }
}

// Asked by every search for a way (PathInfo::createFilter). Whoever stands in it already may take any way out.
bool SuiNormalShunsFire(Unit const* who)
{
    Player const* me = who && who->IsInWorld() ? who->ToPlayer() : nullptr;
    if (!me || !me->GetMap()->IsDungeon()) return false;
    AiBotAI const* ai = dynamic_cast<AiBotAI const*>(const_cast<Player*>(me)->AI());
    if (!ai || !ai->NormalRules()) return false;
    SuiNormal::MarkFire(me->GetMapId(), me->GetTerrain());
    return !SuiNormal::Magma(me->GetTerrain(), me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
}
