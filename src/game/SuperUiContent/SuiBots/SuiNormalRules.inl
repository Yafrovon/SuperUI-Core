// [NORMAL-RULES] 2026-12-27, vanilla leveling campaign (owner: "nothing is faked" on the main world).
//
// A character the brain plays in the open world lives by the rules a player lives by: it dies, releases, runs back and
// reclaims its body or pays the spirit healer; eats and drinks what it carries; pays for training, repairs, ammunition
// and food; walks to what it loots; gets out of a hole on foot or with its own Hearthstone. The older shortcuts
// (revival on the spot, jumps, free spells, skills, reagents and arrows) stay for those NormalRules() excludes:
// raid groups (their campaign has rules of its own), parties led by a person, companions, battlegrounds.
//
// Included at the end of AiBotAIMain.cpp. The rules about waiting, resurrection sites and supplies come from the TBC
// core (SuiWorldRecovery.h there), measured in its campaign and written anew for this core.

#include "CharacterDatabaseCache.h"
#include "Config/Config.h"
#include "Movement/AiBotMovementGenerators.h"
#include "SuiWorldRecovery.h"
#include "VMapFactory.h"
#include "GridMap.h"
#include "Packets/Loot.h"
#include "Transports/TransportMgr.h"
#include <G3D/Quat.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <set>

namespace SuiNormal
{
    enum Kind { Ammo, Water, Food, Other };

    // Rules on trial work on the second world only (its own bridge port), so that one build serves both worlds and nothing unproven comes along
    // with a repair the main world needs. On trial: running away (FAULTS 117), the lower limit against several (102).
    static bool Trial()
    {
        static bool const second = sConfig.GetIntDefault("SuperUi.BridgePort", 3444) != 3444;
        return second;
    }

    // A warlock keeps a handful of shards and throws the others away, as a player does: nobody buys them, each takes a place of its own. Discadin
    // carried 55, left the loot lying for five hours and walked to a merchant 34 times for nothing (Dec 28, 2026, FAULTS 122).
    uint32 const SHARD = 6265, SHARDS_KEPT = 6;
    static void DropShards(Player* me)
    {
        if (me->GetClass() != CLASS_WARLOCK) return;
        uint32 const have = me->GetItemCount(SHARD, false);
        if (have <= SHARDS_KEPT) return;
        me->DestroyItemCount(SHARD, have - SHARDS_KEPT, true);
        CB_HITV(me->GetGUIDLow(), "cpp-normal: shards thrown away", have - SHARDS_KEPT);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-SHARDS] %s: keeps %u of %u", me->GetName(), SHARDS_KEPT, have);
    }

    // The stock range check skips whoever cannot see the searcher, and the living do not see a ghost.
    struct Near
    {
        WorldObject const* o; float range;
        Near(WorldObject const* obj, float r) : o(obj), range(r) {}
        WorldObject const& GetFocusObject() const { return *o; }
        bool operator()(Creature* c) const { return c && c->IsInWorld() && c->IsAlive() && o->IsWithinDistInMap(c, range); }
    };

    template <class F> static void ForItems(Player* me, F&& look)
    {
        for (uint8 s = INVENTORY_SLOT_ITEM_START; s < INVENTORY_SLOT_ITEM_END; ++s)
            if (Item* it = me->GetItemByPos(INVENTORY_SLOT_BAG_0, s)) look(it);
        for (uint8 s = INVENTORY_SLOT_BAG_START; s < INVENTORY_SLOT_BAG_END; ++s)
            if (Item* bag = me->GetItemByPos(INVENTORY_SLOT_BAG_0, s))
                if (bag->IsBag())
                    for (uint32 i = 0; i < static_cast<Bag*>(bag)->GetBagSize(); ++i)
                        if (Item* it = static_cast<Bag*>(bag)->GetItemByPos(uint8(i))) look(it);
    }

    static float const ReclaimYards = float(CORPSE_RECLAIM_RADIUS);

    // Stay by the body while a living friend close by can resurrect. One who must drink first is worth a longer wait.
    static bool AwaitRescue(bool rescuer, bool hasMana, uint32 waitedMs) { return rescuer && waitedMs < (hasMana ? 75000u : 180000u); }
    // Running back is pointless with broken gear or after two quick deaths in a row on the way out.
    static bool PreferSpiritHealer(float worstPct, uint32 quickDeaths) { return worstPct <= 5.f || quickDeaths >= 2; }

    static Kind KindOf(Player const* me, ItemPrototype const* p, uint32 projectile)
    {
        if (!p || p->RequiredLevel > me->GetLevel())
            return Other;
        if (p->Class == ITEM_CLASS_PROJECTILE)
            return projectile && p->SubClass == projectile ? Ammo : Other;
        if (p->Class != ITEM_CLASS_CONSUMABLE || !p->Spells[0].SpellId)
            return Other;
        switch (Spells::GetSpellSpecific(p->Spells[0].SpellId))
        {
            case SPELL_FOOD:           return Food;
            case SPELL_DRINK:          return me->GetMaxPower(POWER_MANA) ? Water : Other;
            case SPELL_FOOD_AND_DRINK: return me->GetMaxPower(POWER_MANA) ? Water : Food;
            default:                   return Other;
        }
    }

    // Food and drink far below one's level barely restore anything.
    static bool Proper(uint32 level, uint32 required) { return required + 15u >= level; }

    struct Stock
    {
        uint32 projectile = 0;
        uint32 held[Other + 1] = {};
        Item* best[Other + 1] = {};
        explicit Stock(Player* me)
        {
            if (me->GetClass() == CLASS_HUNTER || me->GetClass() == CLASS_WARRIOR || me->GetClass() == CLASS_ROGUE)
                if (Item* weapon = me->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED))
                {
                    uint32 const sub = weapon->GetProto()->SubClass;
                    if (sub == ITEM_SUBCLASS_WEAPON_GUN) projectile = ITEM_SUBCLASS_BULLET;
                    if (sub == ITEM_SUBCLASS_WEAPON_BOW || sub == ITEM_SUBCLASS_WEAPON_CROSSBOW) projectile = ITEM_SUBCLASS_ARROW;
                }
            ForItems(me, [&](Item* it)
            {
                Kind const k = KindOf(me, it->GetProto(), projectile);
                if (k == Other) return;
                if (k == Ammo || Proper(me->GetLevel(), it->GetProto()->RequiredLevel)) held[k] += it->GetCount();
                Item*& old = best[k];
                if (!old || it->GetProto()->RequiredLevel > old->GetProto()->RequiredLevel) old = it;
            });
        }
        uint32 want(Player const* me, Kind k) const
        {
            if (k == Ammo) return me->GetClass() == CLASS_HUNTER ? 800u : 0u;
            if (k == Water) return me->GetMaxPower(POWER_MANA) ? 20u : 0u;
            return 10u;
        }
    };

    // Ten yards up or down on the spot is no way. Without a floor under the feet the path search takes the next one up to 200 yards below as the
    // beginning, and its first piece leads there: two walked 190 yards straight down inside the world tree (Dec 28, FAULTS 96).
    static bool Plunges(PointsArray const& way)
    {
        for (size_t i = 1; i < way.size(); ++i)
        {
            float const rise = std::fabs(way[i].z - way[i - 1].z);
            if (rise > 10.f && std::hypot(way[i].x - way[i - 1].x, way[i].y - way[i - 1].y) < 0.6f * rise) return true;
        }
        return false;
    }

    static bool UsablePath(PathInfo const& path)
    {
        if (Plunges(path.getPath())) return false;
        uint32 const t = path.getPathType();
        return path.getPath().size() >= 2 && (t & (PATHFIND_NORMAL | PATHFIND_INCOMPLETE)) &&
               !(t & (PATHFIND_NOPATH | PATHFIND_SHORTCUT | PATHFIND_NOT_USING_PATH));
    }

    static float Gap(Vector3 const& a, float x, float y, float z)
    {
        return std::sqrt((a.x - x) * (a.x - x) + (a.y - y) * (a.y - y) + (a.z - z) * (a.z - z));
    }
}

#include "SuiNormalWalk.inl"

bool AiBotAI::NormalRules() const
{
    if (!me || !me->GetSession() || !me->GetSession()->GetBot() || IsRealCharacter() || SuiCompanion::IsCompanion(me) ||
        SuiCommanderRaid::Owns(me) || me->InBattleGround())
        return false;
    if (Group* g = me->GetGroup())
    {
        if (g->isRaidGroup())
            return false;
        for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
            if (Player* p = ref->getSource())
                if (p->GetSession() && !p->GetSession()->GetBot())
                    return false;
    }
    return true;
}

void AiBotAI::NormalRunEvent(char const* data) { BridgeSendEvent("CORPSE_RUN", data); }

// Walks up to `reach` yards of a checked way towards the point. False if there is none from here.
bool AiBotAI::NormalGhostLeg(float x, float y, float z, float stopAt, bool exact)
{
    using namespace SuiNormal;
    PathInfo direct(me);
    direct.calculate(x, y, z);
    bool const arrives = UsablePath(direct) && Gap(direct.getPath().back(), x, y, z) < stopAt + 6.f;
    if (exact && !arrives) return false;
    // The ordinary search ends at the ground nearest to the goal. For a body in a cave that is the mountain right above it: the whole
    // way, station by station, as the living take it.
    Vector3 station;
    PathInfo further(me);       // a fresh one: one that knows an older way keeps its beginning
    bool const road = !arrives && NormalRoad(Vector3(x, y, z), station);
    if (road)
    {
        further.calculate(station.x, station.y, station.z);
        CB_HITV(me->GetGUIDLow(), "cpp-normal: ghost takes the whole way", UsablePath(further) ? 1 : 0);
    }
    PathInfo const& path = road && UsablePath(further) ? further : direct;
    if (!UsablePath(path))
        return false;
    PointsArray leg;
    float left = 150.f;
    for (Vector3 const& p : path.getPath())
    {
        if (!leg.empty())
        {
            left -= (p - leg.back()).length();
            if (left < 0.f && leg.size() > 1) break;
        }
        leg.push_back(p);
        if (leg.size() > 1 && SuiNormal::Gap(p, x, y, z) < stopAt) break;
    }
    if (leg.size() < 2 || (leg.back() - leg.front()).length() < 1.f)
        return false;
    me->GetMotionMaster()->Clear(false);
    AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, leg, MOVE_NONE, me->GetSpeed(MOVE_RUN));
    return true;
}

bool AiBotAI::NormalSpiritHealer()
{
    std::list<Creature*> near;
    SuiNormal::Near check(me, 150.f);
    MaNGOS::CreatureListSearcher<SuiNormal::Near> searcher(near, check);
    Cell::VisitGridObjects(me, searcher, 150.f);
    Creature* healer = nullptr;
    for (Creature* c : near)
        if (c && c->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPIRITHEALER) && (!healer || me->GetDistance(c) < me->GetDistance(healer)))
            healer = c;
    if (healer && me->GetNPCIfCanInteractWith(healer->GetObjectGuid(), UNIT_NPC_FLAG_SPIRITHEALER) == healer)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-normal: spirit healer resurrects");
        char data[96];
        snprintf(data, sizeof(data), "phase=spirit_healer|entry=%u|quick=%u", healer->GetEntry(), m_normal.quickDeaths);
        NormalRunEvent(data);
        me->GetSession()->SendSpiritResurrect();
        if (me->IsAlive())
        {
            BridgeSendEvent("RESPAWN", "");
            BridgeSendState();
        }
        return true;
    }
    if (me->IsMoving())
        return true;
    // No way on foot: look for one out of the patch the ghost stands in, jumps included.
    auto const go = [&](float x, float y, float z, float stopAt)
    {
        return NormalGhostLeg(x, y, z, stopAt) || (!me->IsInWater() && NormalPocket(x, y, z) == 1);
    };
    if (healer)
        return go(healer->GetPositionX(), healer->GetPositionY(), healer->GetPositionZ(), 2.f);
    WorldSafeLocsEntry const* grave = sObjectMgr.GetClosestGraveYard(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(),
        me->GetMapId(), me->GetTeam());
    return grave && grave->map_id == me->GetMapId() && go(grave->x, grave->y, grave->z, 4.f);
}

// Once a second for as long as we are dead.
void AiBotAI::NormalDeathTick()
{
    using namespace SuiNormal;
    if (me->IsBeingTeleported() || SuiHero::BlocksResurrection(me) || me->GetTransport())
        return;
    uint32 const now = WorldTimer::getMSTime();
    auto& d = m_normal;

    if (me->IsRessurectRequested())
    {
        CB_HIT(me->GetGUIDLow(), "cpp-normal: resurrection offer accepted");
        NormalRunEvent("phase=accept");
        me->ResurrectUsingRequestData();
        if (me->IsAlive()) { BridgeSendEvent("RESPAWN", ""); BridgeSendState(); }
        return;
    }

    if (!me->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_GHOST))
    {
        if (!d.deadSinceMs) d.deadSinceMs = now ? now : 1u;
        uint32 const waited = WorldTimer::getMSTimeDiff(d.deadSinceMs, now);
        bool const inside = me->GetMap()->IsDungeon();
        uint32 rescuer = 0;
        bool ready = false;
        if (Group* g = me->GetGroup())
            for (GroupReference* ref = g->GetFirstMember(); ref && !rescuer; ref = ref->next())
            {
                Player* p = ref->getSource();
                AiBotAI* ai = p && p != me ? dynamic_cast<AiBotAI*>(p->AI()) : nullptr;
                if (!ai || !p->IsAlive() || !p->IsInMap(me) || !ai->m_resurrectionSpell || !me->IsWithinDistInMap(p, inside ? 200.f : 100.f))
                    continue;
                rescuer = p->GetGUIDLow();
                ready = p->GetPower(POWER_MANA) >= ai->m_resurrectionSpell->manaCost;
            }
        if (AwaitRescue(rescuer != 0, ready, waited))
        {
            if (!d.saidWait)
            {
                d.saidWait = true;
                char data[64];
                snprintf(data, sizeof(data), "phase=await_rez|from=%u", rescuer);
                NormalRunEvent(data);
            }
            return;
        }
        if (waited < 4000u)
            return;         // nobody clicks the button the moment they fall
        float worst = 100.f;
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
            if (Item* item = me->GetItemByPos(INVENTORY_SLOT_BAG_0, s))
                if (uint32 const full = item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY))
                    worst = std::min(worst, 100.f * item->GetUInt32Value(ITEM_FIELD_DURABILITY) / full);
        bool const quick = d.lastRiseMs && WorldTimer::getMSTimeDiff(d.lastRiseMs, now) < 120000u;
        d.quickDeaths = quick ? d.quickDeaths + 1 : 0;
        // Broken gear alone sends nobody to the healer once that brings weakness (from level 11): each death led there again, three quarters of
        // all strength gone for minutes, and into the next fight. Discadin died eight times in a row so (Dec 28, 2026, FAULTS 124).
        d.healer = PreferSpiritHealer(me->GetLevel() > 10 ? 100.f : worst, d.quickDeaths);
        d.bestMs = 0; d.probe = 0; d.moves = 0;
        CB_HITV(me->GetGUIDLow(), "cpp-normal: spirit released", d.healer ? 1 : 0);
        // As WorldSession::HandleRepopRequestOpcode does it.
        if (me->GetDeathState() == JUST_DIED) me->KillPlayer();
        if (me->GetCorpse()) me->SpawnCorpseBones();
        me->BuildPlayerRepop();
        me->ScheduleRepopAtGraveyard();
        char data[96];
        snprintf(data, sizeof(data), "phase=release|worst=%.0f|quick=%u|healer=%u", worst, d.quickDeaths, d.healer ? 1u : 0u);
        NormalRunEvent(data);
        return;
    }

    Corpse* body = me->GetCorpse();
    if (!body || body->GetMapId() != me->GetMapId() || body->GetInstanceId() != me->GetInstanceId())
    {
        // Inside a dungeon while we stand outside: back in through its door, the server lets the ghost rise at the entrance.
        if (body && body->GetMapId() != me->GetMapId() && !d.healer && NormalGhostDoor(body->GetMapId())) return;
        // No body left, or no way to it.
        if (!d.healer) { d.healer = true; NormalRunEvent(body ? "phase=healer_instead|reason=other_map" : "phase=healer_instead|reason=no_body"); }
        NormalSpiritHealer();
        return;
    }
    float const bx = body->GetPositionX(), by = body->GetPositionY(), bz = body->GetPositionZ();
    float const gap = me->GetDistance(bx, by, bz);
    // A running ghost closes hundreds of yards in three minutes. One that gets no nearer takes the spirit healer.
    if (!d.bestMs || gap < d.best - 30.f) { d.best = gap; d.bestMs = now ? now : 1u; }
    else if (!d.healer && gap > ReclaimYards && WorldTimer::getMSTimeDiff(d.bestMs, now) >= 180000u)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-normal: ghost gets no nearer, spirit healer", gap);
        d.healer = true;
        char data[96];
        snprintf(data, sizeof(data), "phase=healer_instead|reason=no_progress|gap=%.0f", gap);
        NormalRunEvent(data);
    }
    if (d.healer)
    {
        if (!NormalSpiritHealer() && !me->IsMoving())
        {
            if (!TryRemeshStep("ghost-healer") && ++d.stuck % 60 == 1)
            {
                char data[128];
                snprintf(data, sizeof(data), "phase=stuck|x=%.1f|y=%.1f|z=%.1f|gap=%.0f", me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), gap);
                NormalRunEvent(data);
            }
        }
        return;
    }
    if (me->IsMoving())
        return;

    if (gap > ReclaimYards - 4.f)
    {
        if (NormalGhostLeg(bx, by, bz, ReclaimYards - 6.f))
        {
            if (!d.saidRun)
            {
                d.saidRun = true;
                char data[112];
                snprintf(data, sizeof(data), "phase=walk|x=%.1f|y=%.1f|z=%.1f|gap=%.0f", bx, by, bz, gap);
                NormalRunEvent(data);
            }
            return;
        }
        // Close by, but the last yards are a ledge without a way: hop to where the body can be claimed from.
        if (gap < 80.f && WorldTimer::getMSTimeDiff(d.hopMs, now) > 8000u)
        {
            Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()), there(bx, by, bz);
            PointsArray walk;
            if (NormalHops(here, [&](Vector3 const& at) { return (at - there).length() < ReclaimYards - 5.f; }, 700, walk) && walk.size() > 1)
            {
                me->GetMotionMaster()->Clear(false);
                AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, walk, MOVE_NONE, me->GetSpeed(MOVE_RUN));
                char data[64];
                snprintf(data, sizeof(data), "phase=hop|gap=%.0f|steps=%u", gap, unsigned(walk.size()));
                NormalRunEvent(data);
                return;
            }
        }
        // Once around the body without getting there: the ghost itself is cut off. Out of here first, as the living do it.
        if (d.probe >= 8 && !me->IsInWater())
        {
            int const out = NormalPocket(bx, by, bz);
            if (out == 1) NormalRunEvent("phase=pocket");
            if (out >= 0) return;
        }
        // The spot where we fell need not be on walkable ground. One other point of the reclaim circle per tick.
        uint32 const n = d.probe++;
        float const angle = body->GetAngle(me) + float(M_PI) / 4.f * (n % 8);
        float const r = (ReclaimYards - 7.f) * ((n / 8) % 2 ? 0.45f : 0.9f);
        float const tx = bx + r * std::cos(angle), ty = by + r * std::sin(angle);
        float const tz = me->GetMap()->GetHeight(tx, ty, bz + 8.f);
        if (tz > INVALID_HEIGHT && std::fabs(tz - bz) < 25.f && NormalGhostLeg(tx, ty, tz, 3.f, true))
        {
            NormalRunEvent("phase=alternate");
            return;
        }
        if (n % 4 == 3) TryRemeshStep("ghost");
        if (n % 32 == 31)
        {
            char data[128];
            snprintf(data, sizeof(data), "phase=no_path|x=%.1f|y=%.1f|z=%.1f|gap=%.0f", me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), gap);
            NormalRunEvent(data);
        }
        return;
    }

    if (body->GetGhostTime() + me->GetCorpseReclaimDelay(body->GetType() == CORPSE_RESURRECTABLE_PVP) > time(nullptr))
        return;

    // Rise together: a companion who fell beside us and is still on the way gets a minute and a half.
    if (!d.reclaimSinceMs) d.reclaimSinceMs = now ? now : 1u;
    uint32 const atBody = WorldTimer::getMSTimeDiff(d.reclaimSinceMs, now);
    bool support = false, partner = false, partnerReady = false;
    Player* friendNear = nullptr;
    if (Group* g = me->GetGroup())
        for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
        {
            Player* p = ref->getSource();
            if (!p || p == me || !p->IsInMap(me)) continue;
            if (p->IsAlive())
            {
                if (body->GetDistance(p) < 60.f) { support = true; if (!friendNear) friendNear = p; }
                continue;
            }
            Corpse* other = p->GetCorpse();
            if (other && other->GetMapId() == body->GetMapId() && body->GetDistance(other) < 60.f)
            {
                partner = true;
                if (p->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_GHOST) && p->GetDistance(other) < ReclaimYards) partnerReady = true;
            }
        }
    if (partner && !support && !partnerReady && atBody < 90000u)
    {
        if (!d.saidPartner) { d.saidPartner = true; NormalRunEvent("phase=await_partner"); }
        return;
    }

    // Where to stand up: the place inside the circle that wakes the fewest, and of those the one nearest to a friend.
    std::list<Creature*> nearby;
    SuiNormal::Near check(body, ReclaimYards + 40.f);
    MaNGOS::CreatureListSearcher<SuiNormal::Near> searcher(nearby, check);
    Cell::VisitGridObjects(body, searcher, ReclaimYards + 40.f);
    std::vector<std::pair<Creature*, float>> threats;
    for (Creature* c : nearby)
        if (c && c->IsAlive() && !c->IsTotem() && !c->IsCivilian() && c->GetCreatureType() != CREATURE_TYPE_CRITTER && c->IsHostileTo(me))
            threats.emplace_back(c, c->GetAttackDistance(me) + (c->IsElite() && c->GetLevel() >= me->GetLevel() + 2 ? 12.f : 4.f));
    auto pulls = [&](float x, float y, float z)
    {
        uint32 n = 0;
        for (auto const& t : threats)
            if (t.first->GetDistance(x, y, z) < t.second) ++n;
        return n;
    };
    // Out of reach at this moment is not enough: we rise with half our health and sit for half a minute, and they walk about.
    // 24 of 111 who rose at their body were dead again within two minutes (Dec 28). So: as much room as the circle has, up to 20 yards.
    auto room = [&](float x, float y, float z)
    {
        float free = 20.f;
        for (auto const& t : threats) free = std::min(free, t.first->GetDistance(x, y, z) - t.second);
        return free;
    };
    uint32 const here = pulls(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    float const roomHere = room(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    if ((here || roomHere < 12.f) && d.moves < 3)
    {
        struct Option { float x, y, z; uint32 pulls; float toFriend; int room; };
        std::vector<Option> options;
        for (uint32 i = 0; i < 72; ++i)
        {
            float const a = float(M_PI) / 12.f * i, r = ReclaimYards - 7.f - 9.f * (i / 24);
            Option o{ bx + r * std::cos(a), by + r * std::sin(a), 0.f, 0, 0.f, 0 };
            o.z = me->GetMap()->GetHeight(o.x, o.y, bz + 8.f);
            if (!(o.z > INVALID_HEIGHT) || std::fabs(o.z - bz) > 20.f || SuiNormal::Gap(Vector3(o.x, o.y, o.z), bx, by, bz) > ReclaimYards - 5.f) continue;
            o.pulls = pulls(o.x, o.y, o.z);
            o.toFriend = friendNear ? friendNear->GetDistance(o.x, o.y, o.z) : 0.f;
            float const free = room(o.x, o.y, o.z);
            o.room = int(std::max(0.f, free) / 4.f);        // four yards more or less are the same
            if (o.pulls < here || (o.pulls == here && free > roomHere + 4.f)) options.push_back(o);
        }
        std::stable_sort(options.begin(), options.end(), [](Option const& a, Option const& b)
            { return std::make_tuple(a.pulls, -a.room, a.toFriend) < std::make_tuple(b.pulls, -b.room, b.toFriend); });
        ++d.moves;
        uint32 tried = 0;
        for (Option const& o : options)
        {
            if (++tried > 8) break;
            if (!NormalGhostLeg(o.x, o.y, o.z, 1.5f, true)) continue;
            char data[128];
            snprintf(data, sizeof(data), "phase=cover|risk=%u|after=%u|room=%.0f|then=%d", here, o.pulls, roomHere, o.room * 4);
            NormalRunEvent(data);
            return;
        }
    }
    if (here)
    {
        // Whoever walks past will be gone in a while; a camp will not. Twice killed here means the healer next time.
        if (atBody < 60000u) return;
        // The healer costs a quarter of the gear and, above level 10, a minute of weakness for each level, ten at most. As long as that
        // is short it is cheaper than to rise among them with half our health.
        if (me->GetLevel() <= 13 || (d.lastRiseMs && WorldTimer::getMSTimeDiff(d.lastRiseMs, now) < 300000u))
        {
            d.healer = true;
            NormalRunEvent("phase=healer_instead|reason=camped");
            return;
        }
    }

    // The checks of WorldSession::HandleReclaimCorpseOpcode, and then what it does.
    if (!body->IsWithinDistInMap(me, ReclaimYards, true))
    {
        d.reclaimSinceMs = 0;
        return;
    }
    CB_HITV(me->GetGUIDLow(), "cpp-normal: body reclaimed", here);
    me->ResurrectPlayer(0.5f);
    me->SpawnCorpseBones();
    char data[64];
    snprintf(data, sizeof(data), "phase=reclaimed|risk=%u|room=%.0f", here, roomHere);
    NormalRunEvent(data);
    BridgeSendEvent("RESPAWN", "");
    BridgeSendState();
}

// Called when the brain has nothing better for us to do, or health and mana are low. True = this tick is spent resting.
bool AiBotAI::NormalRest()
{
    using namespace SuiNormal;
    if (m_isBuffing || me->IsMounted() || me->GetVictim() || me->IsInCombat() || me->IsNonMeleeSpellCasted(false) || me->IsInWater())
        return false;
    float const hp = me->GetHealthPercent();
    bool const caster = me->GetPowerType() == POWER_MANA;
    float const mana = caster ? me->GetPowerPercent(POWER_MANA) : 100.f;
    uint32 const now = WorldTimer::getMSTime();
    bool const eating = m_normal.foodSpell && me->HasAura(m_normal.foodSpell);
    bool const drinking = m_normal.drinkSpell && me->HasAura(m_normal.drinkSpell);
    if (hp >= 95.f && mana >= 95.f)
    {
        m_normal.sitSinceMs = 0;
        return false;
    }
    if (me->IsMoving())
        StopMoving();
    if (!m_normal.sitSinceMs) m_normal.sitSinceMs = now ? now : 1u;

    Stock const stock(me);
    auto use = [&](Kind k, uint32& spell)
    {
        Item* item = stock.best[k];
        if (!item || me->CanUseItem(item) != EQUIP_ERR_OK) return false;
        spell = item->GetProto()->Spells[0].SpellId;
        uint32 const entry = item->GetEntry(), before = me->GetItemCount(entry);
        SpellCastTargets targets;
        targets.setUnitTarget(me);
        me->CastItemUseSpell(item, targets);
        CB_HITV(me->GetGUIDLow(), "cpp-normal: own food or drink used", entry);
        char data[112];
        snprintf(data, sizeof(data), "item=%u|before=%u|after=%u|hp=%.0f|mana=%.0f", entry, before, me->GetItemCount(entry), hp, mana);
        BridgeSendEvent("SUPPLY_USE", data);
        return true;
    };
    // One of each at a time, and only when it is worth the bite.
    bool const mayAct = WorldTimer::getMSTimeDiff(m_normal.usedMs, now) >= 2000u;
    if (mayAct && !eating && hp < 75.f && use(Food, m_normal.foodSpell)) { m_normal.usedMs = now; return true; }
    if (mayAct && !drinking && mana < 70.f && use(Water, m_normal.drinkSpell)) { m_normal.usedMs = now; return true; }
    if (eating || drinking)
        return true;
    // Nothing to eat or drink, or not worth it: sit down and catch breath, for a minute at most.
    if (WorldTimer::getMSTimeDiff(m_normal.sitSinceMs, now) >= 60000u)
    {
        if (WorldTimer::getMSTimeDiff(m_normal.sitSinceMs, now) >= 90000u) m_normal.sitSinceMs = 0;
        return false;
    }
    if (me->IsStandingUp()) me->SetStandState(UNIT_STAND_STATE_SIT);
    return true;
}

// Beside a merchant who has what we lack: buy it with our own money, one purchase a second.
void AiBotAI::NormalResupply()
{
    using namespace SuiNormal;
    uint32 const now = WorldTimer::getMSTime();
    if (WorldTimer::getMSTimeDiff(m_normal.shopMs, now) < 3000u) return;
    m_normal.shopMs = now;
    if (!me->IsAlive() || me->IsInCombat() || me->IsMoving() || me->IsNonMeleeSpellCasted(false) || me->GetMap()->IsDungeon())
        return;
    std::list<Creature*> near;
    SuiNormal::Near check(me, INTERACTION_DISTANCE);
    MaNGOS::CreatureListSearcher<SuiNormal::Near> searcher(near, check);
    Cell::VisitGridObjects(me, searcher, INTERACTION_DISTANCE);
    Stock const stock(me);
    for (Creature* seller : near)
    {
        if (seller->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_FLIGHTMASTER) && !seller->IsHostileTo(me) &&
            me->GetSession()->SendLearnNewTaxiNode(seller))
            BridgeSendEvent("TAXI_LEARNED", "");
        if (!seller || !seller->IsVendor() || me->GetNPCIfCanInteractWith(seller->GetObjectGuid(), UNIT_NPC_FLAG_VENDOR) != seller)
            continue;
        ItemPrototype const* pick[Other] = {};
        for (VendorItemData const* list : { seller->GetVendorItems(), seller->GetVendorTemplateItems() })
        {
            if (!list) continue;
            for (VendorItem const* it : list->m_items)
            {
                ItemPrototype const* p = it && !it->maxcount && !it->conditionId ? sObjectMgr.GetItemPrototype(it->item) : nullptr;
                Kind const k = KindOf(me, p, stock.projectile);
                if (k == Other || !p->BuyPrice || !p->BuyCount || stock.held[k] + p->BuyCount > stock.want(me, k)) continue;
                if (k != Ammo && !Proper(me->GetLevel(), p->RequiredLevel)) continue;
                if (k == Ammo && me->CanUseAmmo(p->ItemId) != EQUIP_ERR_OK) continue;
                // Never more than a third of the purse for a bite, half of it for arrows.
                if (p->BuyPrice > me->GetMoney() / (k == Ammo ? 2u : 3u)) continue;
                Pet* eater = k == Food && me->GetClass() == CLASS_HUNTER ? me->GetPet() : nullptr;      // what the companion likes, we eat as well
                bool const likes = eater && eater->HaveInDiet(p), liked = eater && pick[k] && eater->HaveInDiet(pick[k]);
                if (!pick[k] || likes && !liked || likes == liked && p->RequiredLevel > pick[k]->RequiredLevel) pick[k] = p;
            }
        }
        for (ItemPrototype const* p : pick)
        {
            if (!p) continue;
            uint32 const before = me->GetItemCount(p->ItemId), money = me->GetMoney();
            me->BuyItemFromVendor(seller->GetObjectGuid(), p->ItemId, 1, NULL_BAG, NULL_SLOT);
            uint32 const after = me->GetItemCount(p->ItemId);
            char data[160];
            snprintf(data, sizeof(data), "vendor=%u|item=%u|before=%u|after=%u|cost=%u|copper_total=%u",
                seller->GetEntry(), p->ItemId, before, after, money - me->GetMoney(), me->GetMoney());
            BridgeSendEvent(after > before ? "SUPPLY_BOUGHT" : "SUPPLY_FAILED", data);
            if (after > before) m_normal.shopMs = now - 2000u;     // the next thing on the list a second from now
            return;
        }
        if (NormalBuyArms(seller)) return;
    }
}

// The quiver is empty: load the best of what else is in the bags. False = nothing left to shoot.
bool AiBotAI::NormalLoadAmmo()
{
    uint32 const loaded = me->GetUInt32Value(PLAYER_AMMO_ID);
    if (loaded && me->GetItemCount(loaded)) return true;
    SuiNormal::Stock const stock(me);
    Item* best = stock.best[SuiNormal::Ammo];
    if (!best || me->CanUseAmmo(best->GetEntry()) != EQUIP_ERR_OK) return false;
    me->SetAmmo(best->GetEntry());
    return true;
}

// The pet we have. Nobody is given one: a hunter tames, a warlock does the quests.
void AiBotAI::NormalPet()
{
    if (me->GetCharmGuid() || me->IsMounted() || me->IsInCombat() || !me->IsAlive() || me->IsNonMeleeSpellCasted(false))
        return;
    SuiNormal::DropShards(me);
    uint32 const now = WorldTimer::getMSTime();
    if (m_normal.petMs && WorldTimer::getMSTimeDiff(m_normal.petMs, now) < 30000u)
        return;
    std::vector<uint32> wanted;
    if (me->GetClass() == CLASS_HUNTER)
    {
        if (!me->GetPetGuid() && !sCharacterDatabaseCache.GetCharacterPetByOwner(me->GetGUIDLow()))
        {
            NormalTame();
            return;
        }
        Pet* pet = me->GetPet();
        if (pet && pet->IsAlive())
        {
            NormalFeed(pet);
            return;
        }
        if (pet) wanted = { 982u };             // Revive Pet
        else wanted = { 883u, 982u };           // Call Pet; one that died out of sight is revived
    }
    else if (me->GetClass() == CLASS_WARLOCK && !me->GetPetGuid())
        wanted = { 697u, 688u };                // Voidwalker (costs a shard), Imp
    for (uint32 id : wanted)
    {
        SpellEntry const* spell = me->HasSpell(id) ? sSpellMgr.GetSpellEntry(id) : nullptr;
        if (!spell || me->GetPower(POWER_MANA) < spell->manaCost)
            continue;
        m_normal.petMs = now ? now : 1u;
        if (me->IsMoving()) StopMoving();
        SpellCastResult const result = me->CastSpell(me, id, false);
        if (result == SPELL_CAST_OK)
            return;
    }
}

// Is there anything on this body that we may take? Coins, plain items, and our own quest items, which lie in slots of their own.
static bool NormalTakeable(Player* me, Creature* body, uint32 slot, uint32& item, uint32& count)
{
    QuestItem *quest = nullptr, *ffa = nullptr, *cond = nullptr;
    LootItem* li = body->loot.LootItemInSlot(slot, me->GetGUIDLow(), &quest, &ffa, &cond);
    if (!li || !li->itemid || (!quest && li->is_blocked) || !li->AllowedForPlayer(me, body)) return false;
    if (!li->lootOwner.IsEmpty() && li->lootOwner != me->GetObjectGuid()) return false;
    item = li->itemid;
    count = li->count;
    return true;
}

static bool NormalAnythingFor(Player* me, Creature* body)
{
    if (!me->IsAllowedToLoot(body)) return false;
    if (body->loot.gold) return true;
    uint32 item = 0, count = 0;
    for (uint32 slot = 0, n = body->loot.GetMaxSlotInLootFor(me->GetGUIDLow()); slot < n; ++slot)
        if (NormalTakeable(me, body, slot, item, count)) return true;
    return false;
}

// Open, take the coins, take slot by slot, close: the packets a client sends. Shares, rolls, quest items and credit are the
// server's own work. The older DoAutoLoot reads only the plain items, so quest items never left a body.
void AiBotAI::NormalTakeBody(Creature* body)
{
    if (me->GetStandState() != UNIT_STAND_STATE_STAND) me->SetStandState(UNIT_STAND_STATE_STAND);
    WorldSession* session = me->GetSession();
    ObjectGuid const guid = body->GetObjectGuid();
    uint32 const purse = me->GetMoney();
    WorldPackets::Loot::LootUnit open;
    open.guid = guid;
    session->HandleLootOpcode(open);
    if (me->GetLootGuid() != guid)
    {
        char data[96];
        snprintf(data, sizeof(data), "reason=not_opened|entry=%u|gap=%.1f", body->GetEntry(), me->GetDistance(body));
        BridgeSendEvent("LOOT_LEFT", data);
        return;
    }
    if (body->loot.gold)
        session->HandleLootMoneyOpcode(NullClientPacket(CMSG_LOOT_MONEY));
    std::string items;
    unsigned left = 0;
    for (uint32 slot = 0, n = body->loot.GetMaxSlotInLootFor(me->GetGUIDLow()); slot < n; ++slot)
    {
        uint32 item = 0, count = 0, again = 0, more = 0;
        if (!NormalTakeable(me, body, slot, item, count)) continue;
        WorldPackets::Loot::AutoStoreLootItem take;
        take.lootSlot = uint8(slot);
        session->HandleAutostoreLootItemOpcode(take);
        if (NormalTakeable(me, body, slot, again, more)) { ++left; continue; }
        items += (items.empty() ? "" : ",") + std::to_string(item) + ":" + std::to_string(count);
    }
    WorldPackets::Loot::LootRelease close;
    close.guid = guid;
    session->HandleLootReleaseOpcode(close);
    std::string data = "gold=" + std::to_string(me->GetMoney() - purse);
    if (!items.empty()) data += "|items=" + items;
    BridgeSendEvent("LOOT", data.c_str());
    if (left)
    {
        char full[96];
        snprintf(full, sizeof(full), "reason=no_room|entry=%u|left=%u", body->GetEntry(), left);
        BridgeSendEvent("LOOT_LEFT", full);
    }
    TryAutoEquipBags();
    TryAutoEquip();
}

// Walk to what we killed and open it. True = this tick belongs to the loot.
bool AiBotAI::NormalLoot()
{
    auto& queue = m_normal.loot;
    if (queue.empty())
        return false;
    uint32 const now = WorldTimer::getMSTime();
    if (me->IsInCombat() || me->IsMounted() || me->IsNonMeleeSpellCasted(false) || m_isBuffing)
        return false;
    // The grind picks its next target in the very tick of a kill. As long as that one does not know, the body comes first.
    if (Unit* victim = me->GetVictim())
    {
        if (victim->GetVictim() == me || me->GetDistance(victim) < 12.f)
            return false;
        me->AttackStop(false);
        StopMoving();
    }
    Creature* next = nullptr;
    uint32 killedMs = 0;
    for (auto it = queue.begin(); it != queue.end();)
    {
        Creature* body = me->GetMap()->GetCreature(it->first);
        if (!body || body->IsAlive() || !body->HasFlag(UNIT_DYNAMIC_FLAGS, UNIT_DYNFLAG_LOOTABLE) ||
            WorldTimer::getMSTimeDiff(it->second, now) > 120000u || me->GetDistance(body) > 60.f)
        {
            it = queue.erase(it);
            continue;
        }
        // In a party the bodies go round: whoever is not up yet, or has nothing to get here, does not walk there.
        if (NormalAnythingFor(me, body) && (!next || me->GetDistance(body) < me->GetDistance(next))) { next = body; killedMs = it->second; }
        ++it;
    }
    if (!next)
    {
        m_normal.lootSinceMs = 0;
        return false;
    }
    ObjectGuid const guid = next->GetObjectGuid();
    auto forget = [&]()
    {
        queue.erase(std::remove_if(queue.begin(), queue.end(), [&](std::pair<ObjectGuid, uint32> const& e) { return e.first == guid; }), queue.end());
        m_normal.lootSinceMs = 0;
        m_normal.lootGuid.Clear();
    };
    // The same measure the server takes when the body is opened: from middle to middle, less than one's own reach.
    if (next->IsWithinDistInMap(me, std::max(2.f, me->GetMaxLootDistance(next) - 0.8f), true, SizeFactor::None))
    {
        if (me->IsMoving()) StopMoving();
        if (WorldTimer::getMSTimeDiff(killedMs, now) < 1000u) return true;
        NormalTakeBody(next);
        forget();
        return true;
    }
    if (!m_normal.lootSinceMs) m_normal.lootSinceMs = now ? now : 1u;
    if (WorldTimer::getMSTimeDiff(m_normal.lootSinceMs, now) > 20000u)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-normal: body out of reach, left", next->GetEntry());
        char data[96];
        snprintf(data, sizeof(data), "entry=%u|gap=%.1f", next->GetEntry(), me->GetDistance(next));
        BridgeSendEvent("LOOT_LEFT", data);
        forget();
        return false;
    }
    if (!me->IsMoving() || m_normal.lootGuid != guid)
    {
        m_normal.lootGuid = guid;
        StopMoving();
        if (!MovePointRun(AIBOT_POINT_WANDER, next->GetPositionX(), next->GetPositionY(), next->GetPositionZ(), false))
        {
            BridgeSendEvent("LOOT_LEFT", "reason=no_path");
            forget();
            return false;
        }
    }
    return true;
}

// Our own Hearthstone to our own bind point: the normal cast, its cooldown and whatever interrupts it.
void AiBotAI::NormalHearth()
{
    // The stone works in a fight, too (the spell has no ban). Asked for only where no blow can fall: shut in by rock.
    bool const shutIn = m_normal.shutInMs && WorldTimer::getMSTimeDiff(m_normal.shutInMs, WorldTimer::getMSTime()) < 180000u;
    if (!me->IsAlive() || (me->IsInCombat() && !shutIn) || m_normal.hearth || me->IsBeingTeleported() || me->GetTransport() ||
        me->IsTaxiFlying() || me->GetMap()->IsDungeon())
    {
        BridgeSendEvent("HEARTH", "phase=refused|reason=state");
        return;
    }
    m_suppressTaskDestInform = true;
    CancelPendingNpcInteraction("hearth");
    StopMoving();
    ClearStoredPath();
    m_currentTask.Clear();
    m_normal.hearth = 1;
    m_normal.hearthTicks = 20;
    if (me->IsMoving()) BridgeSendEvent("HEARTH", "phase=waiting|reason=moving");
}

// True while the stone owns the tick.
bool AiBotAI::NormalHearthTick()
{
    auto& n = m_normal;
    if (!n.hearth)
        return false;
    if (!me->IsAlive() || (me->IsInCombat() && !(n.shutInMs && WorldTimer::getMSTimeDiff(n.shutInMs, WorldTimer::getMSTime()) < 200000u)))
    {
        if (n.hearth == 2) me->InterruptSpell(CURRENT_GENERIC_SPELL);
        n.hearth = 0;
        BridgeSendEvent("HEARTH", "phase=failed|reason=interrupted");
        return false;
    }
    WorldLocation const& home = me->GetHomebindLoc();
    char data[192];
    if (n.hearth == 1)
    {
        if (me->IsMoving())
        {
            StopMoving();
            if (--n.hearthTicks) return true;
            n.hearth = 0;
            BridgeSendEvent("HEARTH", "phase=failed|reason=moving");
            return false;
        }
        Item* stone = nullptr;
        SuiNormal::ForItems(me, [&](Item* it) { if (it->GetEntry() == 6948) stone = it; });
        if (me->IsMounted()) me->RemoveSpellsCausingAura(SPELL_AURA_MOUNTED);
        if (me->GetStandState() != UNIT_STAND_STATE_STAND) me->SetStandState(UNIT_STAND_STATE_STAND);
        SpellCastResult const result = stone ? me->CastSpell(me, AIBOT_HEARTH_SPELL_ID, false, stone) : SPELL_FAILED_REAGENTS;
        bool const begun = me->GetCurrentSpell(CURRENT_GENERIC_SPELL) != nullptr;
        n.hearth = begun ? 2 : 0;
        if (begun)
            snprintf(data, sizeof(data), "phase=begun|from=%.1f,%.1f,%.1f|to=%.1f,%.1f,%.1f|map=%u", me->GetPositionX(),
                me->GetPositionY(), me->GetPositionZ(), home.x, home.y, home.z, home.mapId);
        else
            snprintf(data, sizeof(data), "phase=failed|reason=cast|result=%u|stone=%u", unsigned(result), stone ? 1u : 0u);
        BridgeSendEvent("HEARTH", data);
        return begun;
    }
    if (me->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        return true;
    n.hearth = 0;
    bool const there = me->GetMapId() == home.mapId && me->GetDistance(home.x, home.y, home.z) < 60.f;
    BridgeSendEvent("HEARTH", there ? "phase=done" : "phase=failed|reason=interrupted");
    if (there)
    {
        m_spawnMapId = me->GetMapId();
        m_spawnX = me->GetPositionX(); m_spawnY = me->GetPositionY(); m_spawnZ = me->GetPositionZ(); m_spawnO = me->GetOrientation();
        BridgeSendState();
    }
    return true;
}

// The talent tree's rotation had nothing to cast: a frost mage without Frostbolt (learned at 4), a shadow priest without
// Shadow Word: Pain. Use the best attack spell there is; with no mana for it and no wand in the air, go in with the weapon.
void AiBotAI::NormalFiller()
{
    Unit* victim = me->GetVictim();
    if (!victim || !victim->IsAlive() || me->GetPowerType() != POWER_MANA || me->GetShapeshiftForm() != FORM_NONE ||
        me->IsNonMeleeSpellCasted(false) || me->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL) ||
        me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return;
    CombatBotRoles const role = GetCombatActiveRole();
    if (role != ROLE_RANGE_DPS && !(role == ROLE_HEALER && !me->GetGroup()))
        return;
    SpellEntry const* nukes[2] = {};
    switch (me->GetClass())
    {
        case CLASS_MAGE:    nukes[0] = m_spells.mage.pFrostbolt; nukes[1] = m_spells.mage.pFireball; break;
        case CLASS_PRIEST:  nukes[0] = m_spells.priest.pSmite; break;
        case CLASS_WARLOCK: nukes[0] = m_spells.warlock.pShadowBolt; break;
        case CLASS_SHAMAN:  nukes[0] = m_spells.shaman.pLightningBolt; break;
        case CLASS_DRUID:   nukes[0] = m_spells.druid.pWrath; break;
        default: return;
    }
    uint32 cheapest = 0;
    for (SpellEntry const* nuke : nukes)
    {
        if (!nuke) continue;
        if (TrySpecSpell(victim, nuke)) return;
        cheapest = cheapest ? std::min(cheapest, nuke->manaCost) : nuke->manaCost;
    }
    uint32 const now = WorldTimer::getMSTime();
    if ((cheapest && me->GetPower(POWER_MANA) >= cheapest) || me->CanReachWithMeleeAutoAttack(victim) ||
        WorldTimer::getMSTimeDiff(m_normal.dryMs, now) < 3000u)
        return;
    m_normal.dryMs = now;
    CB_HITV(me->GetGUIDLow(), "cpp-normal: no mana for a spell, weapon", me->GetPower(POWER_MANA));
    if (me->HasDistanceCasterMovement()) me->SetCasterChaseDistance(0.0f);
    me->GetMotionMaster()->MoveChase(victim);
}

// For the brain: what is missing (1 food, 2 water, 4 arrows, 8 bullets) and where the own Hearthstone leads
// ("map,x,y,ready"). Counting bags and purse once every few seconds is enough.
// What would the cheapest lesson cost that some trainer of our class has for us right now? 0 = there is none. Lessons only one
// or two trainers in the world give (portals) do not count: nobody walks to a trainer for those.
static uint32 NormalNextLesson(Player* me)
{
    // Kalimdor and the Eastern Kingdoms run on threads of their own and ask for the first time in the same second: without the
    // lock the second world crashed twice right after its start (Dec 27 23:53, Dec 28 01:17). What is in the map stays where it is.
    static std::map<uint32, std::vector<TrainerSpell const*>> lessons;
    static std::mutex filling;
    std::unique_lock<std::mutex> alone(filling);
    auto known = lessons.find(me->GetClass());
    if (known == lessons.end())
    {
        std::map<uint32, std::pair<TrainerSpell const*, uint32>> taught;
        for (auto const& entry : sObjectMgr.GetCreatureInfoMap())
        {
            CreatureInfo const* info = entry.second.get();
            if (!info || info->trainer_type != TRAINER_TYPE_CLASS || info->trainer_class != me->GetClass()) continue;
            for (TrainerSpellData const* data : { sObjectMgr.GetNpcTrainerSpells(info->entry), sObjectMgr.GetNpcTrainerTemplateSpells(info->trainer_id) })
                if (data)
                    for (auto const& lesson : data->spellList)
                    {
                        auto& t = taught[lesson.second.spell];
                        t.first = &lesson.second;
                        ++t.second;
                    }
        }
        known = lessons.emplace(me->GetClass(), std::vector<TrainerSpell const*>()).first;
        for (auto const& t : taught)
            if (t.second.second > 2) known->second.push_back(t.second.first);
    }
    std::vector<TrainerSpell const*> const& taughtTo = known->second;
    alone.unlock();
    uint32 cheapest = 0;
    for (TrainerSpell const* lesson : taughtTo)
    {
        if (me->GetTrainerSpellState(lesson) != TRAINER_SPELL_GREEN) continue;
        SpellEntry const* spell = sSpellMgr.GetSpellEntry(lesson->spell);
        uint32 const teaches = spell ? spell->EffectTriggerSpell[0] : 0;
        if (!teaches || sSpellMgr.IsPrimaryProfessionFirstRankSpell(teaches) || !me->IsSpellFitByClassAndRace(teaches)) continue;
        uint32 const cost = std::max(1u, uint32(lesson->spellCost));
        if (!cheapest || cost < cheapest) cheapest = cost;
    }
    return cheapest;
}

void AiBotAI::NormalStateFields(uint32& need, std::string& home, uint32& lesson)
{
    using namespace SuiNormal;
    auto& n = m_normal;
    uint32 const now = WorldTimer::getMSTime();
    if (n.home.empty() || WorldTimer::getMSTimeDiff(n.fieldsMs, now) > 5000u)
    {
        n.fieldsMs = now;
        // A failed quest is good for nothing any more and holds a place in the log. The brain never hears of it (its list knows open and done), took it
        // anew and was told "already in the log", five times a second for two minutes (Dec 28, FAULTS 106). A player strikes it out.
        std::vector<uint32> failed;
        for (auto const& held : me->GetQuestStatusMap())
            if (!held.second.m_rewarded && held.second.m_status == QUEST_STATUS_FAILED) failed.push_back(held.first);
        // The same for one whose giver was to teach us something and did not: until today the bridge left the giver's spell out, and two druids
        // carried "Moonglade" without the spell that takes them there (FAULTS 113). Back to the giver.
        for (auto const& held : me->GetQuestStatusMap())
        {
            if (held.second.m_rewarded || held.second.m_status != QUEST_STATUS_INCOMPLETE && held.second.m_status != QUEST_STATUS_COMPLETE) continue;
            Quest const* quest = sObjectMgr.GetQuestTemplate(held.first);
            SpellEntry const* gift = quest && quest->GetSrcSpell() ? sSpellMgr.GetSpellEntry(quest->GetSrcSpell()) : nullptr;
            for (uint32 i = 0; gift && i < MAX_EFFECT_INDEX; ++i)
                if (gift->Effect[i] == SPELL_EFFECT_LEARN_SPELL && gift->EffectTriggerSpell[i] && !me->HasSpell(gift->EffectTriggerSpell[i]))
                {
                    failed.push_back(held.first);
                    break;
                }
        }
        for (uint32 quest : failed)
        {
            me->RemoveQuestById(quest);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-QUEST] %s: quest %u has failed or taught nothing, struck out of the log, status now %u", me->GetName(), quest,
                uint32(me->GetQuestStatus(quest)));
        }
        Stock const stock(me);
        // Asked for early enough that the last fights before the merchant are not fought hungry.
        n.need = (stock.held[Food] < 3 ? 1u : 0u) | (stock.want(me, Water) && stock.held[Water] < 4 ? 2u : 0u);
        if (stock.want(me, Ammo) && stock.held[Ammo] < 200)
            n.need |= stock.projectile == ITEM_SUBCLASS_ARROW ? 4u : stock.projectile == ITEM_SUBCLASS_BULLET ? 8u : 0u;
        WorldLocation const& at = me->GetHomebindLoc();
        SpellEntry const* stone = sSpellMgr.GetSpellEntry(AIBOT_HEARTH_SPELL_ID);
        char text[64];
        snprintf(text, sizeof(text), "%u,%.0f,%.0f,%u", at.mapId, at.x, at.y, stone && me->IsSpellReady(*stone) ? 1u : 0u);
        n.home = text;
        n.lesson = NormalNextLesson(me);
    }
    lesson = n.lesson;
    need = n.need;
    home = n.home;
}

// Who we fight, for the report of a lost one: entry:level:health in percent, up to five. And what every fight cost.
void AiBotAI::NormalFightEnd(bool lost)
{
    auto& n = m_normal;
    // What it cost, for the next choice: older fights fade, a lost one counts as more than all we had.
    if (n.fightMs && n.fightWeight > 0.f && !me->GetGroup())
    {
        n.tollSpent = n.tollSpent * 0.92f + (lost ? n.fightHealth + 30.f : std::max(0.f, n.fightHealth - me->GetHealthPercent()));
        n.tollWeight = n.tollWeight * 0.92f + std::min(n.fightWeight, 6.f);
    }
    if (n.fightMs && !n.fightWith.empty())
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-FIGHT] %s: %s class=%u level=%u hp=%.0f>%.0f mana=%.0f>%.0f secs=%u most=%u group=%u by=%s judged=%.2f first=%s limit=%.2f", me->GetName(),
            lost ? "lost" : "over", me->GetClass(), me->GetLevel(), n.fightHealth, lost ? 0.f : me->GetHealthPercent(), n.fightMana,
            me->GetPowerPercent(me->GetPowerType()), WorldTimer::getMSTimeDiff(n.fightMs, WorldTimer::getMSTime()) / 1000u, n.fightMost,
            me->GetGroup() ? 1u : 0u, n.fightWith.c_str(), n.fightJudged, n.fightFirst.c_str(), NormalStrength());
    unsigned entry = 0;
    if (lost && !me->GetGroup() && n.fightMost <= 1 && n.fightHealth >= 70.f && sscanf(n.fightWith.c_str(), "%u:", &entry) == 1)
        n.lostTo[entry] = me->GetLevel();
}

void AiBotAI::NormalFightNote()
{
    auto& n = m_normal;
    if (!me->IsInCombat())
    {
        NormalFightEnd(false);
        n.fightMs = 0;
        n.fightWith.clear();
        return;
    }
    uint32 const now = WorldTimer::getMSTime();
    if (!n.fightMs)
    {
        n.fightMs = now ? now : 1u;
        n.fightHealth = me->GetHealthPercent();
        n.fightMana = me->GetPowerPercent(me->GetPowerType());
        n.fightNoteMs = 0;
        n.fightWith.clear();
        n.fightFirst.clear();
        n.fightMost = 0;
        n.fightWeight = 0.f;
        n.fightJudged = me->GetVictim() && me->GetVictim()->GetGUIDLow() == n.judgedFor ? n.judged : 0.f;
        n.judged = 0.f;
    }
    if (n.fightNoteMs && WorldTimer::getMSTimeDiff(n.fightNoteMs, now) < 1000u) return;
    n.fightNoteMs = now;
    std::string with, far;
    unsigned count = 0;
    n.fightMost = std::max(n.fightMost, uint32(me->GetAttackers().size()));
    SuiNormal::Many all;
    for (Unit const* enemy : me->GetAttackers())
        if (Creature const* c = enemy ? enemy->ToCreature() : nullptr)
            all.add(SuiNormal::Weigh(c, me));
    n.fightWeight = std::max(n.fightWeight, all.together());
    for (Unit const* enemy : me->GetAttackers())
    {
        if (!enemy || ++count > 5) break;
        char one[40];
        snprintf(one, sizeof(one), "%s%u:%u:%.0f", with.empty() ? "" : "+", enemy->GetEntry(), enemy->GetLevel(), enemy->GetHealthPercent());
        with += one;
        snprintf(one, sizeof(one), "%s%u:%.0f", far.empty() ? "" : "+", enemy->GetEntry(), me->GetDistance(enemy));
        far += one;
    }
    if (!with.empty()) n.fightWith = with;
    // Who was there after two seconds, and how far away: did they stand there or come along?
    if (n.fightFirst.empty() && WorldTimer::getMSTimeDiff(n.fightMs, now) >= 2000u) n.fightFirst = far.empty() ? "nobody" : far;
}

#include "SuiNormalArms.inl"
#include "SuiNormalUse.inl"
#include "SuiNormalOpen.inl"
#include "SuiNormalHide.inl"
#include "SuiNormalBreath.inl"
#include "SuiNormalGuard.inl"
#include "SuiNormalTame.inl"
#include "SuiNormalRetreat.inl"
#include "SuiNormalDoor.inl"
