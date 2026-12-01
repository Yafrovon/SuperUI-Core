/*
 * SuiAutopilot.cpp — see SuiAutopilot.h. Line endings: LF (C++ repo convention).
 */

#include "CreatureGroups.h"
#include "SuiAutopilot.h"
#include "json.hpp"
#include <cctype>
#include <sstream>
#include "SuiRaidTelemetry.h"
#include "SuiRaidSupply.h"
#include "SuiRaidPlaybook.h"
#include "AiBotAIMain.h"
#include "Chat.h"
#include "Creature.h"
#include "GameObject.h"
#include "Bag.h"
#include "LootMgr.h"
#include "InstanceData.h"
#include "Group.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "ObjectMgr.h"
#include "PathFinder.h"
#include "Player.h"
#include "GossipDef.h"
#include "Spell.h"
#include "Pet.h"
#include "Log.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "CellImpl.h"
#include "Movement/WaypointManager.h"
#include "Config/Config.h"
#include "MapPersistentStateMgr.h"
#include "DBCStores.h"
#include "World.h"
#include <fstream>
#include <tuple>

#include <cmath>
#include <cstdarg>
#include <algorithm>
#include <vector>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <cstring>

// [TACTICS] 2026-11-29 judge ruling 151 (ii): the Firelord area's creatures - these spawns and every Lava Spawn; the code that
// uses it is gated by SuiTactic::FirelordCampHold (its row names the entries; this list narrows them to the area).
static bool FirelordAreaUnit(Unit const* u)
{
    if (!u || !u->IsCreature())
        return false;
    if (u->GetEntry() == 12265)
        return true;
    switch (static_cast<Creature const*>(u)->GetDBTableGUIDLow())
    {
        case 91256: case 91280: case 56800: case 56728: case 56786: case 56796: case 91273: case 56720:
            return true;
    }
    return false;
}
static bool FirelordAreaOn(Unit const* me, Unit const* u) { return FirelordAreaUnit(u) && SuiTactic::On(me, SuiTactic::FirelordCampHold, u); }
// [TACTICS-SCOPE-EXEMPT: helper, no behaviour] judge ruling 156: the imp room's three Lava Surgers
static bool ImpRoomSurger(Unit const* u)
{
    if (!u || !u->IsCreature())
        return false;
    uint32 const s = static_cast<Creature const*>(u)->GetDBTableGUIDLow();
    return s == 56841 || s == 56842 || s == 56843;
}
// [TACTICS-SCOPE-EXEMPT: helper, no behaviour] judge ruling 154 (B): the largest clump of living Lava Spawns (12265) within 10 yd
// of one, among those within `range` of `around`: its size and centre spawn's position.
static uint32 LavaSpawnClump(Unit const* around, float range, float& cx, float& cy)
{
    std::list<Creature*> ls;
    MaNGOS::AnyUnitInObjectRangeCheck check(around, range);
    MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> search(ls, check);
    Cell::VisitGridObjects(around, search, range);
    std::vector<Creature*> spawns;
    for (Creature* c : ls)
        if (c->GetEntry() == 12265 && c->IsAlive() && c->IsInCombat())
            spawns.push_back(c);
    uint32 best = 0;
    for (Creature* a : spawns)
    {
        uint32 n = 1;
        for (Creature* b : spawns)
            if (b != a && a->GetDistance2d(b) <= 10.0f)
                ++n;
        if (n > best)
        {
            best = n;
            cx = a->GetPositionX();
            cy = a->GetPositionY();
        }
    }
    return best;
}

namespace
{
    // Tuning. All of it is ordinary raiding practice, none of it knows an encounter.
    // How far the leader looks for the next pull: near first, then wider, so the route stays
    // local but the raid never stalls with packs left beyond the first ring.
    constexpr float kSearchRings[] = { 120.0f, 250.0f, 450.0f, 800.0f, 1200.0f };
    constexpr uint32 kEmptySearchBackoffMs = 10 * 1000;
    constexpr float kPullYards = 25.0f;         // start the pull from here (with line of sight)
    constexpr float kGatherYards = 40.0f;       // everyone this close before a pull
    constexpr float kRestHealthPct = 80.0f;     // rest until health and mana are back
    constexpr float kRestManaPct = 70.0f;
    constexpr uint32 kRestCapMs = 90 * 1000;    // never wait longer than this for stragglers
    constexpr uint32 kStuckMs = 20 * 1000;      // no approach progress for this long = skip it
    constexpr uint32 kWipesBeforePause = 3;     // the same creature killed the leader this often

    enum class Phase : uint8 { Idle, Rest, Approach, Pull, Return, Fight };
    constexpr float kCampYards = 40.0f;        // the raid stops this far from the pack
    constexpr float kGatheredYards = 20.0f;    // and gathers this close before the pull
    constexpr uint32 kGatherCapMs = 45 * 1000;

    struct Pilot
    {
        ObjectGuid leader;
        bool paused = false;
        Phase phase = Phase::Idle;
        ObjectGuid target;
        uint32 targetEntry = 0;
        uint32 restMs = 0;
        uint32 approachMs = 0;
        uint32 stuckMs = 0;
        // Walkers that were waited for at their pull spot once and never came back in reach (2026-11-13: an
        // Onyxian Warder's walk kept it out of sight of every spot - 48 waits of 90 s, then "stands in the way"
        // picked it again; 75 min lost): the next time it is closed on like a pack out of sight.
        std::map<ObjectGuid, uint32> walkerTimedOut;
        float lastX = 0.0f, lastY = 0.0f;   // where the leader stood at the last progress check
        uint32 moveCooldownMs = 0;
        float bestDist = 1e9f;
        uint32 fightMs = 0;
        uint32 pulls = 0;
        uint32 fights = 0;
        uint32 searchBackoffMs = 0;
        float campX = 0.0f, campY = 0.0f, campZ = 0.0f;   // where the raid waits for the pull
        uint32 returnMs = 0;
        uint32 gatherMs = 0;
        uint32 patrolWaitMs = 0;
        // The pull plan: where the leader stands to pull (outside the pack's reach, in sight of
        // it) and where the raid camps (behind that, away from every other pack).
        bool planned = false;
        float pullX = 0.0f, pullY = 0.0f, pullZ = 0.0f;
        float planTX = 0.0f, planTY = 0.0f;
        uint32 pullShotMs = 0;
        uint32 assistWaitMs = 0;   // the pull shot held while a neighbour stands in the target's call for help
        float planDp = 0.0f, planDc = 0.0f, planRoute = 0.0f;   // the plan's clearances
        ObjectGuid crowder;                                        // the pack closest to the camp
        uint32 crowdHops = 0;
        uint32 crowdWaitMs = 0;
        uint32 corridorRefusedMs = 0, corridorWaitMs = 0;   // a patrol's corridor plan refused (CorridorClearOfPacks)
        uint32 planHoldMs = 0;
        bool planFresh = false;   // a new plan: the walk still under way heads for the target itself
        // Ambush of a patrolling target: the point on its walk where it is pulled.
        ObjectGuid ambushTarget;
        float ambushX = 0.0f, ambushY = 0.0f, ambushZ = 0.0f;
        uint32 ambushWaitMs = 0;
        // The last spot the leader stood on with no idle pack within reach: where the raid rests
        // and waits out patrols (2026-09-24: waiting 32 yd from an imp pack, a Surger patrol walked
        // into the raid and the imps joined).
        bool hasSafe = false;
        float safeX = 0.0f, safeY = 0.0f, safeZ = 0.0f;
        uint32 safeCheckMs = 0;
        bool retreating = false;   // the whole raid falls back with the leader (early aggro)
        std::map<ObjectGuid, uint32> skip;       // unreachable / stuck targets -> retry after (ms clock)
        std::map<ObjectGuid, uint32> corridorSkip;   // patrols skipped by CorridorClearOfPacks -> until (CorridorSkipHolds)
        std::map<ObjectGuid, uint32> bossPassSkip;   // room trash whose walk passes a boss -> until (BossPassSkipHolds)
        uint32 noPlanMs = 0, noPlanWaitMs = 0;      // PlanPull found no plan (NoPlanNoWalkIn)
        ObjectGuid noPlanTarget;
        std::map<ObjectGuid, uint32> noPlanSkipped; // targets already skipped once for having no plan
        std::map<ObjectGuid, uint32> ambushSkipped; // patrols skipped for having no ambush (AmbushSkipHolds)
        bool routeOn = false;        // RouteRunner: the raid runs sui-raid-route.json for this map
        bool routeRecord = false;    // live pull orders are written to sui-raid-route.recorded.json
        bool routed = false;         // the current target came from the route or an order: no reactive planning
        size_t routeIdx = 0;         // the route step under way
        bool orderPending = false;   // a live pull order waits to be run (it goes before the route)
        uint32 orderCount = 0;
        std::string routeStepId;     // the step the current target belongs to
        bool routeSpot = false;      // the step names a pull spot: a walker is waited for there, not followed
        uint32 routeHoldMs = 0;      // a routed walker beside a pack: the raid holds at the camp (RouteRunner)
        bool routeCampChecked = false;   // the camp's walk/idle check ran again with the leader near it (its grids loaded)
        bool kite = false;           // P91261Kite: the routed pack is pulled alone in Geddon's lap window and kited to a far camp
        bool dragWall = false;       // GeddonDrag: Shield Wall tried at the pickup
        bool afterRecover = false;   // ruling 33 (i): a recover ran - the next pull waits for every mana user at 80 %
        float timedCampGap = 999.0f; // ruling 35: the planned camp's gap to the timing boss's walk when under 75 yd (a timed camp)
        uint32 topOffMs = 0;         // ruling 39: the wait for every mana user at 95 % before a world boss pull
        int8 dragCross = -1;         // ruling 46: the walk to the drag camp - -1 unchecked, 0 clear, 1 needs a window, 2 window taken
        ObjectGuid refuseTarget;     // ruling 51: the target whose plan is being refused, and since when
        uint32 refuseSinceMs = 0;
        ObjectGuid pathChecked;      // ruling 51: the target whose approach path was checked
        ObjectGuid blockWinTarget;   // ruling 53: the Geddon blocker waiting at the drag camp for its window
        float blockWinLastG = 0.0f;  // ruling 53: his distance from it at the last look (walking off = growing)
        uint32 blockWinMs = 0;
        uint32 exploreHoldMs = 0;    // ruling 53: the last "explore held" note
        uint32 strikeLogMs = 0;      // ruling 55: the last held-strike note
        bool blockWinActive = false; // ruling 53: a blocker pulled in its window - watched every second until the pack is dead
        bool hasFightCamp = false;   // ruling 58: s54e's fight camp, taken as the camp when the pack aggroes
        bool s54eStaging = false;    // ruling 59 (a): the puller waits alone at s54e's fight camp, the raid holds at the wait camp
        uint32 garrHoldMs = 0;       // ruling 67: a Garr-group pull held by its live checks
        std::vector<std::pair<float, float>> outbound;   // ruling 86: the leader's walk out from the camp (retreat reverses it)
        uint32 walkRoomMs = 0;       // ruling 86: the last [WALK-ROOM] check
        ObjectGuid closeInTarget;    // ruling 76.1 fix: the target whose close-in margin was seen OUTSIDE reach+3 (a crossing is refused)
        bool closeInOutside = false;
        ObjectGuid walkRoomTarget;
        uint32 garrLogMs = 0;
        bool garrWall = false;
        float fightCampX = 0.0f, fightCampY = 0.0f, fightCampZ = 0.0f;
        uint32 departSampleMs = 0;   // ruling 144 (1a): his distance from the pull spot, sampled each second through a window pull
        float departPrevG = 0.0f, departCurG = 0.0f;
        std::map<ObjectGuid, uint32> fenceNoteMs;   // ruling 144 (1b): the last [WALK-FENCE] line per member
        uint32 walkCampNoteMs = 0;   // ruling 144 (2): the last "walking to the walker step's camp first" note
        uint32 lavaSpawnLogMs = 0;   // ruling 144 (5): the last [LAVA-SPAWN] line
        uint32 roomRegroupSinceMs = 0;   // ruling 144 (4) / 81: the regroup in Garr's room before the next move
        uint32 roomRegroupLogMs = 0;
        bool houndWin = false;   // ruling 144 (4b) / 81 (b): this room pack is pulled on the two-hound window
        std::map<std::string, uint32> houndWinRefusals;   // ruling 144 (4b): refusals per step (6: deferred)
        std::map<ObjectGuid, uint32> lavaClumpSince;   // ruling 144 (5): since when each Lava Spawn has had another within 10 yd
        std::set<ObjectGuid> bossSkipSeen;   // ruling 53: world bosses already logged as entering the skip map
        float dragCrossLastG = 0.0f; // ruling 46: Geddon's distance at the last look (walking off = growing)
        uint32 dragCrossMs = 0;
        uint32 tankManaLogMs = 0;    // ruling 39: the tanks' mana every 10 s in a world boss fight
        uint32 timedLogMs = 0;       // ruling 35: the per-second timed-camp watch
        uint32 dragLogMs = 0;        // GeddonDrag: the per-second drag log
        uint8 kitePhase = 0;         // 0 = the puller waits at the staging spot, 1 = he goes (pull, then the run to the camp)
        float kiteLastGd = 0.0f;     // Geddon's distance to the pull spot at the last look (moving away = growing)
        uint32 kiteMs = 0;           // time waited at the staging spot
        uint32 kiteLogMs = 0;        // the per-second kite log
        std::vector<size_t> routeDeferred;   // walker steps that never came near: taken when they do, or at the end
        uint32 routeClearCheckMs = 0;        // when the walk to a routed walker was last checked
        bool routeClearVal = false;
        // judge ruling 100 (A) (SuiTactic::WalkerFirstTag): walker blocks, the walker routed first, its tag-point pull
        std::map<uint32, uint32> walkerBlocks;   // walker spawn -> steps it blocked (75 WAIT to the limit, or its own 150 s hold)
        uint32 walkerFirst = 0;                  // the walker spawn that is the next pull (0 = none)
        std::string walkerFirstFor;              // the step it blocked last
        bool walkerKeep = false;                 // SkipRouted keeps the blocked step deferred (not dropped)
        bool walkerTag = false;                  // the current pull is a tag-point pull
        bool walkerGo = false;                   // the puller is out to the shot spot
        bool walkerHeldLap = false;              // this lap's go window was held
        uint32 walkerLaps = 0;                   // laps that did not fire
        uint32 walkerLogMs = 0;
        uint32 walkerSpotMs = 0;                 // time out at the shot spot this lap
        // judge ruling 136: the imp-room Surgers' stationary ambush at the shot spot (SuiTactic::WalkerFirstTag, spawns 56841-56843)
        bool ambushWaitLogged = false;
        bool ambushWall = false;
        bool ambushHavePrev = false;
        bool ambushRun = false;
        uint32 ambushStandMs = 0;
        uint32 ambushFiredMs = 0;
        uint32 ambushLogMs = 0;
        float ambushPrevX = 0.0f, ambushPrevY = 0.0f;
        float ambushTravel = 0.0f;               // ruling 144 (3): yards the walker really walked while the puller stood
        uint32 ambushLapsLogged = 0;
        std::map<uint32, uint32> ambushGiveUps;  // ruling 144 (3): ambush give-ups per walker spawn (3: the ruling 105 restore)
        std::set<std::string> routeSkippedIds;   // ruling 155 (1): steps skipped or dropped tonight (their packs bar walks)
        struct WalkBlockNote { std::string by; bool los = true; uint32 ms = 0; };
        std::map<std::string, WalkBlockNote> walkBlocks;   // ruling 170: step -> the step whose pack last blocked its walk (in sight?)
        // judge ruling 104 (a): the departure gate's per-step hold, flips and the 10 s clear streak; (c) deferred steps' retry time
        std::map<std::string, uint32> departHold;
        std::map<std::string, uint32> departFlips;
        bool departWaiting = false;
        uint32 departClearMs = 0;
        std::map<std::string, uint32> stepRetryMs;
        std::set<uint32> noTagWalkers;           // judge ruling 105 (1): walkers (A) found no legal tag point for - their steps restore
        std::set<std::string> restoreLogged;     // steps whose "[WALKER] no tag point - restore" was logged
        // judge ruling 129 (1) (SuiTactic::WalkClearOfPacks): a re-route's via point for the walk to (viaTX, viaTY), the blocker pulled
        // next, the steps that take the restore, each step's blocking walker, the live recheck clock
        bool walkVia = false;
        float viaX = 0.0f, viaY = 0.0f, viaZ = 0.0f, viaTX = 0.0f, viaTY = 0.0f;
        uint32 walkNext = 0;
        std::map<uint32, uint32> walkNextCount;
        std::set<std::string> walkRestore;
        std::map<std::string, uint32> walkerOfStep;
        uint32 walkCheckMs = 0, walkNextNoteMs = 0;
        uint32 comeNearMs = 0;                      // backing off from the timed walker (TimedWalkerGoesFirst)
        ObjectGuid comeNearTarget;
        bool hopBlocked = false;                     // InTheWay met a corridor-skipped patrol: the pick waits with it
        uint32 prepNextMs = 0;
        bool offMesh = false;
        uint32 offMeshTries = 0;
        std::map<uint32, uint32> exploreSkip;   // spawn guid -> retry after
        std::map<uint32, uint32> usedObjects;   // scripted object spawn guid -> retry after (ms clock)
        uint32 useStep = 0;                      // 0 = walk to it, 1 = beside it: use
        uint32 gossipGatherUntilMs = 0;          // summon gossip: beside the NPC, the raid gathers until then
        uint32 gossipHoldUntilMs = 0;            // summon gossip done: the boss is on its way until then
        bool gossipTalked = false;               // the hold above follows a gossip (not a missing NPC)
        uint32 exploreStallMs = 0;
        std::map<uint32, uint32> wipesByEntry;
        std::map<uint32, uint32> deferEntry;     // entry -> retry after (ms clock): it keeps winning
        struct Zone { float x, y, z, r; uint32 until; };
        std::vector<Zone> deferZones;            // areas that keep winning: everything there waits
        std::string lastEvent;
        bool leaderDied = false;   // the leader fell in this fight: the record still runs to its end
        bool review = true;        // pause after a boss fight or a wipe (owner 2026-11-03: review per boss)
        ObjectGuid noAmbush;       // a patrol whose ambush timed out: pulled where it walks
        ObjectGuid roomTrash;      // the last pack RoomTrash chose: a boss waits for it
        std::map<uint32, uint32> gateNotedMs;   // boss entry -> last "waits for" note
        ObjectGuid timedBy;        // a patrolling boss the next pull is timed around (pulled while it is away)
        ObjectGuid passedFrom;     // the target a "stands beside the walk" hop left (never hopped back to)
        uint32 passHops = 0;
        uint32 timedWaitMs = 0;
        float timedLastNear = 0.0f;
        float timedLastT = 0.0f, timedLastC = 0.0f, timedLastM = 0.0f;   // his last distances: pack, camp, leader
        uint32 timedClearTicks = 0;   // ticks in a row he has been away and walking away
        bool lured = false;        // the plan is the playbook's lure: being seen at the camp is the point
        bool hasRear = false;      // timed pull: the raid waits here, the tanks at the camp
        float rearX = 0.0f, rearY = 0.0f, rearZ = 0.0f;
        std::map<ObjectGuid, uint32> notFirstUntil;   // patrolling boss whose ambush was too crowded: packs first
    };

    std::recursive_mutex gLock;
    std::map<ObjectGuid, Pilot> gPilots;

    // Cleared spawns (map, creature table guid), kept in a file beside mangosd.conf so a server
    // restart does not forget what the raid already killed.
    std::set<std::tuple<uint32, uint32, uint32>> gCleared;   // map, instance, spawn
    bool gClearedLoaded = false;

    // [TACTICS-SCOPE-EXEMPT: QA tool, not a tactic] DRILL (owner 2026-11-15: "rerun this stuck area until we have cleared it 8/10 times ... any 8 clears within a
    // rolling 10 fight window"): the autopilot pulls only inside a circle, and when the circle is empty it respawns the
    // real spawns there (not bosses) and goes again. Pack fights are scored in a file beside mangosd.conf (a restart keeps
    // the window): clear = the leader lived and at most 5 members died. Drill kills verify a build; they are not progression.
    struct Drill
    {
        bool on = false, passed = false;
        uint32 map = 0, instance = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f, r = 0.0f;
        uint32 waitMs = 0;
    };
    Drill gDrill;

    // [TACTICS-SCOPE-EXEMPT: QA tool, not a tactic] Damage bench (2026-11-25): one dummy at a time.
    struct Bench
    {
        bool on = false;
        ObjectGuid leader, dummy;
        uint32 startMs = 0, secs = 0;
    };
    Bench gBench;
    uint32 constexpr kBenchEntry = 8680;   // Massive Infernal: lvl 63 world boss, no script/AI/spells, Ragnaros' resists

    bool OutsideDrill(Creature const* c)
    {
        return gDrill.on && c->GetMapId() == gDrill.map && c->GetInstanceId() == gDrill.instance &&
            c->GetDistance2d(gDrill.x, gDrill.y) > gDrill.r;
    }

    std::string ClearedPath()
    {
        std::string conf = sConfig.GetFilename();
        size_t slash = conf.find_last_of('/');
        return (slash == std::string::npos ? std::string() : conf.substr(0, slash + 1)) + "sui-autopilot-cleared.txt";
    }

    void LoadCleared()
    {
        if (gClearedLoaded)
            return;
        gClearedLoaded = true;
        std::ifstream in(ClearedPath());
        uint32 map = 0, instance = 0, guid = 0;
        while (in >> map >> instance >> guid)
            gCleared.insert(std::make_tuple(map, instance, guid));
    }

    std::string DeferredPath()
    {
        std::string const cleared = ClearedPath();
        return cleared.substr(0, cleared.find_last_of('/') + 1) + "sui-autopilot-deferred.txt";
    }

    bool IsCleared(Creature const* c)
    {
        LoadCleared();
        uint32 const guid = c->HasStaticDBSpawnData() ? c->GetDBTableGUIDLow() : 0;
        return guid && gCleared.count(std::make_tuple(c->GetMapId(), c->GetInstanceId(), guid));
    }

    struct DrillRespawnDo
    {
        float x, y, r;
        std::vector<uint32>* spawns;
        void operator()(Creature* c) const
        {
            if (c->IsAlive() || c->IsWorldBoss() || !c->HasStaticDBSpawnData() || c->GetDistance2d(x, y) > r)
                return;
            spawns->push_back(c->GetDBTableGUIDLow());
            c->Respawn();
        }
        void operator()(GameObject*) const {}
        void operator()(WorldObject*) const {}
        void operator()(Corpse*) const {}
    };

    // Respawns the dead non-boss spawns of the drill circle and forgets them as cleared (else they are executed on sight).
    uint32 DrillRespawn(Player* me)
    {
        std::lock_guard<std::recursive_mutex> guard(gLock);
        LoadCleared();
        // [TACTICS-SCOPE-EXEMPT: QA tool, not a tactic] A cleared spawn whose respawn timer is still pending after a
        // server restart is not loaded at all, so the circle stayed empty (2026-11-21 R4W5 Core Hound drill: "respawned
        // 0" for 30 min). Its timer is cleared and the spawn loaded, then respawned below like the rest.
        // (also 04:34: the pack was alive and loaded but still on the cleared list - never pullable, never respawned.)
        // Every cleared spawn inside the circle is forgotten.
        Map* map = me->GetMap();
        std::vector<uint32> inCircle;
        // every DB spawn of this map inside the circle (05:12: the cleared list alone missed spawns already taken off it)
        for (auto const& pair : sObjectMgr.GetCreatureDataMap())
        {
            uint32 const guid = pair.first;
            CreatureData const* data = &pair.second;
            if (data->position.mapId != me->GetMapId())
                continue;
            float const dx = data->position.x - gDrill.x, dy = data->position.y - gDrill.y;
            if (dx * dx + dy * dy > gDrill.r * gDrill.r)
                continue;
            if (CreatureInfo const* info = sObjectMgr.GetCreatureTemplate(data->creature_id[0]))
                if (info->rank == CREATURE_ELITE_WORLDBOSS)
                    continue;
            inCircle.push_back(guid);
            if (Creature* cr = map->GetCreature(data->GetObjectGuid(guid)))
            {
                // 05:12: loaded but never seen by the grid sweep - say what it is, and bring a dead one back directly
                static std::map<uint32, uint32> noted;
                uint32 const nowMs = WorldTimer::getMSTime();
                if (nowMs >= noted[guid])
                {
                    noted[guid] = nowMs + 60000;
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] drill: spawn %u loaded: alive %d inworld %d death %u at (%.0f, %.0f, %.0f) %.0f yd from the circle",
                        guid, int(cr->IsAlive()), int(cr->IsInWorld()), uint32(cr->GetDeathState()), cr->GetPositionX(), cr->GetPositionY(),
                        cr->GetPositionZ(), cr->GetDistance2d(gDrill.x, gDrill.y));
                }
                if (!cr->IsAlive())
                    cr->Respawn();
                continue;
            }
            if (map->GetPersistentState())
                map->GetPersistentState()->SaveCreatureRespawnTime(guid, 0);
            map->LoadCreatureSpawn(guid);
        }
        std::vector<uint32> spawns;
        DrillRespawnDo work{ gDrill.x, gDrill.y, gDrill.r, &spawns };
        MaNGOS::WorldObjectWorker<DrillRespawnDo> worker(work);
        Cell::VisitGridObjects(me, worker, me->GetDistance2d(gDrill.x, gDrill.y) + gDrill.r + 10.0f);
        for (uint32 guid : spawns)
            gCleared.erase(std::make_tuple(me->GetMapId(), me->GetInstanceId(), guid));
        uint32 forgotten = 0;
        for (uint32 guid : inCircle)
            forgotten += uint32(gCleared.erase(std::make_tuple(me->GetMapId(), me->GetInstanceId(), guid)));
        if (forgotten)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] drill: %u living spawn(s) in the circle taken off the cleared list", forgotten);
        std::ofstream out(ClearedPath(), std::ios::trunc);
        for (auto const& t : gCleared)
            out << std::get<0>(t) << ' ' << std::get<1>(t) << ' ' << std::get<2>(t) << '\n';
        return uint32(spawns.size());
    }

    std::string DrillPath()
    {
        std::string const cleared = ClearedPath();
        return cleared.substr(0, cleared.find_last_of('/') + 1) + "sui-autopilot-drill.txt";
    }

    // the scored fights so far, oldest first (1 = clear)
    std::vector<int> DrillWindow()
    {
        std::vector<int> all;
        std::ifstream in(DrillPath());
        long long when = 0;
        int clear = 0, dead = 0, secs = 0, entry = 0;
        while (in >> when >> clear >> dead >> secs >> entry)
            all.push_back(clear);
        return all;
    }

    // A creature that really walks somewhere: a waypoint route reaching 35 yd or more from its
    // spawn. A short loop around its own adds is standing still for every pull decision (2026-11-03:
    // Garr's six-point loop around his Firesworn - ambushes abandoned and "waiting for Garr to walk
    // clear of the camp" for 20 minutes).
    bool Patrols(Creature const* c)
    {
        if (c->GetDefaultMovementType() != WAYPOINT_MOTION_TYPE || !c->HasStaticDBSpawnData())
            return false;
        static std::map<uint32, bool> cache;   // spawn guid -> walks far
        auto it = cache.find(c->GetDBTableGUIDLow());
        if (it != cache.end())
            return it->second;
        bool far = false;
        float hx = 0.0f, hy = 0.0f, hz = 0.0f;
        c->GetRespawnCoord(hx, hy, hz);
        if (WaypointPath const* path = sWaypointMgr.GetDefaultPath(c->GetEntry(), c->GetDBTableGUIDLow()))
            for (auto const& node : *path)
                if ((node.second.x - hx) * (node.second.x - hx) + (node.second.y - hy) * (node.second.y - hy) >= 35.0f * 35.0f)
                    far = true;
        cache[c->GetDBTableGUIDLow()] = far;
        return far;
    }

    Player* Find(ObjectGuid guid)
    {
        return guid.IsEmpty() ? nullptr : sObjectMgr.GetPlayer(guid);
    }

    bool UsesMana(Player const* p)
    {
        return p->GetPowerType() == POWER_MANA && p->GetMaxPower(POWER_MANA) > 0;
    }

    struct Readiness
    {
        uint32 members = 0, dead = 0, far = 0, low = 0, unsettled = 0;
        bool inCombat = false;
        bool Ready() const { return !inCombat && dead == 0 && far == 0 && low == 0 && unsettled == 0; }
    };

    Readiness Assess(Player* leader)
    {
        Readiness r;
        Group* group = leader->GetGroup();
        if (!group)
            return r;
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
        {
            Player* m = itr->getSource();
            if (!m || !m->IsInWorld() || !m->IsInMap(leader))
                continue;
            ++r.members;
            if (!m->IsAlive())
            {
                ++r.dead;
                continue;
            }
            if (m->IsInCombat() && (m->GetVictim() || !m->GetAttackers().empty()))
                r.inCombat = true;
            if (m != leader && !m->IsWithinDistInMap(leader, kGatherYards))
                ++r.far;
            if (m->GetHealthPercent() < kRestHealthPct ||
                (UsesMana(m) && m->GetPowerPercent(POWER_MANA) < kRestManaPct))
                ++r.low;
        }
        // A hostile nearby that is still fighting or walking home (evading) joins whatever is
        // pulled next: wait for it to settle (2026-09-24: the second Molten Giant of a pair,
        // evading after a wipe, walked into the Firelord pull).
        std::list<Creature*> around;
        MaNGOS::AnyUnitInObjectRangeCheck check(leader, 60.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(around, check);
        Cell::VisitGridObjects(leader, searcher, 60.0f);
        for (Creature* c : around)
            if (c->IsAlive() && c->IsHostileTo(leader) && !c->IsTotem() && c->GetCreatureType() != CREATURE_TYPE_CRITTER &&
                (c->IsInCombat() || c->IsInEvadeMode()) && !(c->GetVictim() && group->IsMember(c->GetVictim()->GetObjectGuid())))
                ++r.unsettled;
        // [TACTICS] 2026-11-16 R3W8/R3W9 MC: a Core Hound pack's fight was closed while hounds lay down (they rise unless
        // the whole pack is down within 10 s); they rose on the raid walking off - Lucifron joined them (W9, 38/40). A pack
        // member lying down alive keeps the fight open. Gated by SuiTactic::RiserKeepsFightOpen.
        for (Creature* c : around)
            if (c->IsAlive() && c->IsHostileTo(leader) &&
                (c->HasFlag(UNIT_DYNAMIC_FLAGS, UNIT_DYNFLAG_DEAD) || c->GetStandState() == UNIT_STAND_STATE_DEAD) &&
                SuiTactic::On(leader, SuiTactic::RiserKeepsFightOpen, c))
                r.inCombat = true;
        return r;
    }

    // Walked path length to a point, or a negative value when the navmesh has no way there.
    float PathLength(Player* me, float x, float y, float z)
    {
        PathInfo path(me);
        path.calculate(x, y, z, false);
        if (path.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE))
            return -1.0f;
        PointsArray const& points = path.getPath();
        float length = 0.0f;
        for (size_t i = 1; i < points.size(); ++i)
        {
            float const dx = points[i].x - points[i - 1].x, dy = points[i].y - points[i - 1].y,
                dz = points[i].z - points[i - 1].z;
            length += std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        return length;
    }

    // judge ruling 35: a tripped abort suspends the timed-camp exception until the judge rules (the file survives restarts)
    std::string TimedSuspendPath()
    {
        std::string conf = sConfig.GetFilename();
        size_t slash = conf.find_last_of('/');
        return (slash == std::string::npos ? std::string() : conf.substr(0, slash + 1)) + "sui-timed-camps-suspended.txt";
    }
    bool TimedCampsSuspended()
    {
        std::ifstream in(TimedSuspendPath());
        return in.good();
    }

    // [TACTICS] 2026-11-27 judge ruling 34: P91261-first is barred on real nights - while Baron Geddon lives no path pulls Lava pack
    // P91261 (spawns 91261-91264); ruling 32's drag is the order (its QA 46 s / 0 dead kill used a camp 50 yd off his walk).
    // Gated by SuiTactic::GeddonDrag.
    bool GeddonDragBars(Player* me, Creature* c)
    {
        // judge ruling 46: every pack inside his loop (RAID_MAP: P91261 91261-91264, P56722 56722-56724, P91265 91265-91267,
        // P56787 56787, P56781 56781-56783, P91290 91290-91292); the blockers P91277 / 56735 and P91286 (route s54) stay pullable
        uint32 const sg = c ? c->GetDBTableGUIDLow() : 0;
        // judge ruling 58: P91261 (91261-91264) left the bar - it is pulled as route step s54e, in its window
        bool const inLoop = (sg >= 56722 && sg <= 56724) || (sg >= 91265 && sg <= 91267) || sg == 56787 ||
            (sg >= 56781 && sg <= 56783) || (sg >= 91290 && sg <= 91292) || (sg >= 91268 && sg <= 91271);   // + P91268 (26 yd; R5W2 n2 08:28 pre-clear walked past P91261 to it)
        if (!c || c->GetMapId() != 409 || !inLoop)
            return false;
        Creature* g = me->FindNearestCreature(12056, 600.0f, true);
        return g && SuiTactic::On(me, SuiTactic::GeddonDrag, g);
    }

    bool Pullable(Player* me, Creature* c, Pilot const& pilot, bool ignoreSkip = false)
    {
        return c && c->IsAlive() && c->IsInWorld() && !c->IsInCombat() && !c->IsTotem() && !GeddonDragBars(me, c) &&
            !c->IsCivilian() && c->GetCreatureType() != CREATURE_TYPE_CRITTER &&
            c->IsHostileTo(me) && me->IsValidAttackTarget(c) &&
            c->GetUInt32Value(UNIT_NPC_FLAGS) == 0 && !c->IsGuard() &&   // never a flight master, vendor or guard
            !c->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NOT_SELECTABLE | UNIT_FLAG_NON_ATTACKABLE_2 | UNIT_FLAG_IMMUNE_TO_PLAYER) &&
            !(!ignoreSkip && pilot.skip.count(c->GetObjectGuid()) && WorldTimer::getMSTime() < pilot.skip.at(c->GetObjectGuid())) &&
            !IsCleared(c) && !OutsideDrill(c) &&
            !(pilot.deferEntry.count(c->GetEntry()) && WorldTimer::getMSTime() < pilot.deferEntry.at(c->GetEntry())) &&
            std::none_of(pilot.deferZones.begin(), pilot.deferZones.end(), [c](Pilot::Zone const& z)
            {
                return WorldTimer::getMSTime() < z.until && std::fabs(c->GetPositionZ() - z.z) < 25.0f &&
                    c->GetDistance2d(z.x, z.y) < z.r;
            });
    }

    // Which Pullable check refuses c (diagnostic 2026-11-10: Majordomo's eight adds stood 75 yd from the leader and
    // "0 pullable" for minutes)
    char const* PullableWhy(Player* me, Creature* c, Pilot const& pilot)
    {
        uint32 const nowMs = WorldTimer::getMSTime();
        if (!c->IsAlive() || !c->IsInWorld()) return "dead/out of world";
        if (c->IsInCombat()) return "in combat";
        if (c->IsTotem() || c->IsCivilian() || c->GetCreatureType() == CREATURE_TYPE_CRITTER) return "totem/civilian/critter";
        if (!c->IsHostileTo(me)) return "not hostile";
        if (!me->IsValidAttackTarget(c)) return "not a valid attack target";
        if (c->GetUInt32Value(UNIT_NPC_FLAGS)) return "npc flags";
        if (c->IsGuard()) return "guard";
        if (c->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NOT_SELECTABLE)) return "not selectable";
        if (c->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NON_ATTACKABLE_2)) return "non-attackable";
        if (c->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IMMUNE_TO_PLAYER)) return "immune to players";
        if (pilot.skip.count(c->GetObjectGuid()) && nowMs < pilot.skip.at(c->GetObjectGuid())) return "skipped (no path)";
        if (IsCleared(c)) return "cleared spawn";
        if (OutsideDrill(c)) return "outside the drill circle";
        if (pilot.deferEntry.count(c->GetEntry()) && nowMs < pilot.deferEntry.at(c->GetEntry())) return "entry deferred";
        for (Pilot::Zone const& z : pilot.deferZones)
            if (nowMs < z.until && std::fabs(c->GetPositionZ() - z.z) < 25.0f && c->GetDistance2d(z.x, z.y) < z.r)
                return "in a deferred zone";
        return "pullable";
    }

    bool SamePack(Creature* target, Creature* c);

    // Idle hostiles within r of `around` that belong to another pack than `target` (or to
    // none): what a fight at that spot would drag in.
    template <typename F> void ForEachRoutePoint(Creature* c, F&& visit);
    float RouteGap(Creature* w, float x, float y, float z);   // (judge ruling 51: used by the free-pick filter in PickNext)

    uint32 IdleNeighbours(Player* me, WorldObject* around, Creature* target, float r, float loopR = -1.0f)
    {
        if (loopR < 0.0f)
            loopR = r;
        // A walking pack counts where its loop takes it, not only where it stands now (2026-11-05: an
        // Ancient Core Hound held where it met the raid, nothing idle within 45 yd; Garr's pack walked its
        // loop back, a Firesworn came within 25 yd of the melee and the whole pack joined - all dead).
        float const look = r + 60.0f;
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(around, look);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(around, searcher, look);
        float const ax = around->GetPositionX(), ay = around->GetPositionY(), az = around->GetPositionZ();
        uint32 count = 0;
        for (Creature* c : near)
        {
            if (c == target || !c->IsAlive() || c->IsInCombat() || c->IsTotem() || c->IsCivilian() ||
                c->GetCreatureType() == CREATURE_TYPE_CRITTER || !c->IsHostileTo(me))
                continue;
            if (!around->IsWithinDistInMap(c, r))
            {
                // the group's walker leads the loop; a member keeps its place up to ~10 yd off it
                Creature* walker = c;
                if (CreatureGroup* g = c->GetCreatureGroup())
                    if (Creature* lead = c->GetMap()->GetCreature(g->GetLeaderGuid()))
                        walker = lead;
                float const slack = walker == c ? 0.0f : 10.0f;
                bool reaches = false;
                ForEachRoutePoint(walker, [&](float x, float y, float z)
                {
                    if (!reaches && std::fabs(z - az) < 25.0f &&
                        (x - ax) * (x - ax) + (y - ay) * (y - ay) <= (loopR + slack) * (loopR + slack))
                        reaches = true;
                });
                if (!reaches)
                    continue;
            }
            if (target && ((c->GetCreatureGroup() && c->GetCreatureGroup() == target->GetCreatureGroup()) ||
                           (c->HasStaticDBSpawnData() && SamePack(target, c))))
                continue;
            ++count;
        }
        return count;
    }

    // The nearest reachable hostile by walked distance: the eight nearest by straight line
    // are pathed and the shortest walk wins, so a pack across a lava gap loses to the one
    // at the end of the corridor.
    bool WaitsForEarlierBoss(Player* me, Pilot& pilot, Creature* c);
    bool BossGoal(Player* me, float& gx, float& gy, float& gz, uint32* entryOut = nullptr);

    Creature* PickNextWithin(Player* me, Pilot& pilot, float radius)
    {
        std::list<Creature*> nearby;
        MaNGOS::AnyUnitInObjectRangeCheck check(me, radius);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(nearby, check);
        Cell::VisitGridObjects(me, searcher, radius);

        // Headed for the next boss of the order: packs that lie away from it wait (2026-11-03: after a
        // restart at the entrance the raid explored Geddon's side, 600 yd from Magmadar, and pulled him).
        float gx = 0, gy = 0, gz = 0;
        bool const goal = BossGoal(me, gx, gy, gz) && me->GetDistance(gx, gy, gz) > 150.0f;
        float const meToGoal = goal ? me->GetDistance(gx, gy, gz) : 0.0f;
        // ...by the walk, not the straight line: MC winds, and a pack 490 yd west of the entrance was
        // "nearer Magmadar" than the raid (2026-11-05). On the way = a detour of at most 40 yd.
        float const goalWalk = goal ? PathLength(me, gx, gy, gz) : -1.0f;
        std::vector<std::pair<float, Creature*>> byLine;
        for (Creature* c : nearby)
            if (Pullable(me, c, pilot) && !WaitsForEarlierBoss(me, pilot, c) &&
                !(goal && c->GetDistance(gx, gy, gz) > meToGoal + 15.0f))   // (60 yd let each pick drift a
                // little farther: 2026-11-05 the raid cleared its way 580 yd west of Magmadar into Garr's room)
                byLine.emplace_back(me->GetDistance(c), c);
        std::sort(byLine.begin(), byLine.end(),
            [](auto const& a, auto const& b) { return a.first < b.first; });
        if (byLine.size() > 40)
            byLine.resize(40);   // looked at in order until 8 usable ones are compared

        Creature* best = nullptr;
        float bestWalk = 1e9f;
        uint32 failed = 0, probed = 0;
        for (auto const& entry : byLine)
        {
            if (++probed > 8)
                break;
            float const walk = PathLength(me, entry.second->GetPositionX(),
                entry.second->GetPositionY(), entry.second->GetPositionZ());
            if (walk < 0.0f)
                ++failed;
        }
        bool reachesKnown = false;
        if (failed >= 3 && failed == std::min<uint32>(probed, byLine.size()))
        {
            // Off the mesh, or just eight unreachable creatures (standing in the lava)? A walk to
            // a known good spot - the last clear spot, else the instance entrance - tells.
            float kx = 0, ky = 0, kz = 0;
            bool known = false;
            if (pilot.hasSafe && me->GetDistance(pilot.safeX, pilot.safeY, pilot.safeZ) > 8.0f)
            {
                kx = pilot.safeX; ky = pilot.safeY; kz = pilot.safeZ; known = true;
            }
            else if (AreaTriggerTeleport const* at = sObjectMgr.GetMapEntranceTrigger(me->GetMapId()))
                if (at->destination.mapId == me->GetMapId())
                {
                    kx = at->destination.x; ky = at->destination.y; kz = at->destination.z; known = true;
                    if (me->GetDistance(kx, ky, kz) <= 8.0f)
                        reachesKnown = true;   // standing on the entrance: on the mesh
                }
            if (known && !reachesKnown && PathLength(me, kx, ky, kz) >= 0.0f)
                reachesKnown = true;
        }
        if (failed >= 3 && failed == std::min<uint32>(probed, byLine.size()) && !reachesKnown)
        {
            // No way to anything: the leader stands off the navmesh (a knockback, a ledge), not
            // every creature in the instance being unreachable. Nobody is skipped.
            pilot.offMesh = true;
            return nullptr;
        }
        uint32 usable = 0, crossing = 0, pathless = 0;
        for (auto const& entry : byLine)
        {
            if (usable >= 8)
                break;
            float const walk = PathLength(me, entry.second->GetPositionX(),
                entry.second->GetPositionY(), entry.second->GetPositionZ());
            if (walk >= 0.0f && !pilot.deferZones.empty())
            {
                // Reaching it means walking through an area that keeps beating the raid.
                PathInfo path(me);
                path.calculate(entry.second->GetPositionX(), entry.second->GetPositionY(), entry.second->GetPositionZ(), false);
                bool crosses = false;
                uint32 const nowMs = WorldTimer::getMSTime();
                for (auto const& pt : path.getPath())
                    for (auto const& z : pilot.deferZones)
                        if (nowMs < z.until && std::fabs(pt.z - z.z) < 25.0f &&
                            (pt.x - z.x) * (pt.x - z.x) + (pt.y - z.y) * (pt.y - z.y) < z.r * z.r)
                            crosses = true;
                if (crosses)
                {
                    ++crossing;
                    continue;
                }
            }
            if (walk < 0.0f)
            {
                ++pathless;
                // Short: from a bad spot (a ledge, the fight's end) even a boss 40 yd away has no
                // path (2026-09-25: Magmadar was skipped for 10 min right beside his last pack).
                // Far off, a long walk only outruns the path search: not skipped, just not this pick.
                if (entry.first < 150.0f)
                    pilot.skip[entry.second->GetObjectGuid()] = WorldTimer::getMSTime() + 2 * 60 * 1000;
                sLog.Out(LOG_BASIC, LOG_LVL_BASIC, "[AUTOPILOT] %s: no path to %s (entry %u) - skipped",
                    me->GetName(), entry.second->GetName(), entry.second->GetEntry());
                continue;
            }
            if (goalWalk > 0.0f && walk + entry.second->GetDistance(gx, gy, gz) > goalWalk + 40.0f)
                continue;
            ++usable;
            float const score = walk + 60.0f * IdleNeighbours(me, entry.second, entry.second, 25.0f);
            if (score < bestWalk)
            {
                bestWalk = score;
                best = entry.second;
            }
        }
        if (!best && radius >= 1200.0f)
        {
            uint32 inRange = 0;
            for (Creature* c : nearby)
                if (c->IsAlive() && c->IsHostileTo(me) && !c->IsInCombat())
                    ++inRange;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                "[AUTOPILOT] %s: pick found nothing - %u idle hostiles in %.0f yd, %u pullable, %u behind a deferred area, %u without a path",
                me->GetName(), inRange, radius, uint32(byLine.size()), crossing, pathless);
            Creature* nearest = nullptr;
            for (Creature* c : nearby)
                if (c->IsAlive() && c->IsHostileTo(me) && !c->IsInCombat() && me->IsWithinDistInMap(c, 100.0f) &&
                    (!nearest || me->GetDistance(c) < me->GetDistance(nearest)))
                    nearest = c;
            if (nearest)
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: nearest idle hostile %s (entry %u, %.0f yd): %s%s",
                    me->GetName(), nearest->GetName(), nearest->GetEntry(), me->GetDistance(nearest),
                    PullableWhy(me, nearest, pilot), WaitsForEarlierBoss(me, pilot, nearest) ? ", waits for an earlier boss" : "");
        }
        return best;
    }

    // c is part of target's pack: linked in data (one creature group), or summoned (a boss's adds
    // have no spawn row). A neighbouring pack is not (2026-11-03: two Molten Giants 20 yd from a Lava
    // Annihilator made it "a pack bursting every 4 s", the raid fought at the pull spot beside them,
    // and the giants, two more Annihilators and two patrols joined).
    float AggroReach(Player* me, Creature* c);
    float GroupReachMargin(Player* me, Creature* target, float add)
    {
        float worst = me->GetDistance(target) - (AggroReach(me, target) + add);
        std::list<Creature*> gn;
        MaNGOS::AnyUnitInObjectRangeCheck gcheck(target, 40.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> gsearch(gn, gcheck);
        Cell::VisitGridObjects(target, gsearch, 40.0f);
        for (Creature* c : gn)
            if (c != target && c->IsAlive() && !c->IsInCombat() && SamePack(target, c))
                worst = std::min(worst, me->GetDistance(c) - (AggroReach(me, c) + add));
        return worst;
    }

    // [TACTICS-SCOPE-EXEMPT: pull correctness, every pull] judge rulings 101/104 (b): the target's group (it and its live idle pack)
    // with each member's home; the reach+3 margin at a point is taken from the nearer of its current position and its home.
    struct GroupBody { Creature* c; float hx, hy, hz; bool linked; };
    void GroupBodies(Creature* target, std::vector<GroupBody>& out)
    {
        auto add = [&](Creature* c)
        {
            float x = c->GetPositionX(), y = c->GetPositionY(), z = c->GetPositionZ();
            if (c->HasStaticDBSpawnData())
                c->GetRespawnCoord(x, y, z);
            out.push_back({c, x, y, z, c == target ||
                (target->GetCreatureGroup() && c->GetCreatureGroup() == target->GetCreatureGroup())});
        };
        add(target);
        std::list<Creature*> gn;
        MaNGOS::AnyUnitInObjectRangeCheck gcheck(target, 45.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> gsearch(gn, gcheck);
        Cell::VisitGridObjects(target, gsearch, 45.0f);
        for (Creature* c : gn)
            if (c != target && c->IsAlive() && !c->IsInCombat() && SamePack(target, c))
                add(c);
    }
    float GroupReachAt(Player* me, std::vector<GroupBody> const& g, float x, float y, Creature** by = nullptr)
    {
        float worst = 1e9f;
        for (GroupBody const& b : g)
        {
            float const d = std::min(std::hypot(b.c->GetPositionX() - x, b.c->GetPositionY() - y), std::hypot(b.hx - x, b.hy - y));
            float const m = d - (AggroReach(me, b.c) + 3.0f);
            if (m < worst)
            {
                worst = m;
                if (by)
                    *by = b.c;
            }
        }
        return worst;
    }

    // [TACTICS-SCOPE-EXEMPT: pull correctness, every pull] judge ruling 106: the walk-out's hybrid bar at a point - the target at
    // reach+1, its linked pack-mates (creature_groups) at reach, unlinked neighbours of its pack at reach+7; each from the nearer of
    // its current position and home. `by`/`byDist` = the binding body and its distance.
    float WalkOutBar(Player* me, Creature* target, std::vector<GroupBody> const& g, float x, float y, Creature** by = nullptr,
        float* byDist = nullptr)
    {
        float worst = 1e9f;
        for (GroupBody const& b : g)
        {
            float const d = std::min(std::hypot(b.c->GetPositionX() - x, b.c->GetPositionY() - y), std::hypot(b.hx - x, b.hy - y));
            float const add = b.c == target ? 1.0f : b.linked ? 0.0f : 7.0f;
            float const m = d - (AggroReach(me, b.c) + add);
            if (m < worst)
            {
                worst = m;
                if (by)
                    *by = b.c;
                if (byDist)
                    *byDist = d;
            }
        }
        return worst;
    }

    bool SamePack(Creature* target, Creature* c)
    {
        if (!c->HasStaticDBSpawnData())
            return true;
        if (target->GetCreatureGroup() && c->GetCreatureGroup() == target->GetCreatureGroup())
            return true;
        // ...or a neighbour that never wanders out of target's call for help
        // (CreatureFamilyAssistanceRadius, measured between the bodies): it always comes too.
        float const reach = sWorld.getConfig(CONFIG_FLOAT_CREATURE_FAMILY_ASSISTANCE_RADIUS);
        if (reach <= 0.0f || !target->HasStaticDBSpawnData())
            return false;
        float tx, ty, tz, cx, cy, cz;
        target->GetRespawnCoord(tx, ty, tz);
        c->GetRespawnCoord(cx, cy, cz);
        float const homes = std::sqrt((tx - cx) * (tx - cx) + (ty - cy) * (ty - cy)) -
            target->GetObjectBoundingRadius() - c->GetObjectBoundingRadius();
        return homes + c->GetWanderDistance() + target->GetWanderDistance() <= reach;
    }

    // The nearest idle hostile of another pack inside target's call for help right now (in reach and
    // in sight, as Creature::CallAssistance picks them): it joins the moment target is struck
    // (2026-11-05: a Firelord wandering 8-18 yd from a Lava Annihilator came with it, the tanks chased
    // it to the second Firelord, all 39 dead).
    Creature* AssistNeighbour(Player* me, Creature* target, float margin)
    {
        float const reach = sWorld.getConfig(CONFIG_FLOAT_CREATURE_FAMILY_ASSISTANCE_RADIUS);
        if (reach <= 0.0f)
            return nullptr;
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(target, reach + margin + 15.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(target, searcher, reach + margin + 15.0f);
        Creature* best = nullptr;
        float bestD = 1e9f;
        for (Creature* c : near)
        {
            if (c == target || !c->IsAlive() || c->IsInCombat() || c->IsTotem() || c->IsCivilian() ||
                c->GetCreatureType() == CREATURE_TYPE_CRITTER || !c->IsHostileTo(me) || SamePack(target, c))
                continue;
            float const d = target->GetDistance(c);
            if (d <= reach + margin && d < bestD && target->IsWithinLOSInMap(c))
            {
                best = c;
                bestD = d;
            }
        }
        return best;
    }

    // The boss a pull would start: the creature itself when it is a boss (world-boss rank), or the
    // boss its pack is linked to (its guards share the boss's creature group).
    Creature* BossOf(Creature* c)
    {
        if (c->IsWorldBoss())
            return c;
        if (!c->GetCreatureGroup())
            return nullptr;
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(c, 50.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(c, searcher, 50.0f);
        for (Creature* o : near)
            if (o->IsAlive() && o->IsWorldBoss() && o->GetCreatureGroup() == c->GetCreatureGroup())
                return o;
        return nullptr;
    }

    // The playbook's order: a boss (and its pack) waits while a boss before it in its raid's order
    // is alive here (2026-11-03: Garr fought before Magmadar - the Ancient Core Hounds about his room
    // respawn every 18 min until Magmadar dies and walked into three attempts).
    bool WaitsForEarlierBoss(Player* me, Pilot& pilot, Creature* c)
    {
        Creature* boss = BossOf(c);
        if (!boss)
            return false;
        uint32 const earlier = SuiRaidPlaybook::EarlierAliveBoss(me->GetMap(), boss->GetEntry());
        if (!earlier)
            return false;
        uint32 const nowMs = WorldTimer::getMSTime();
        uint32& noted = pilot.gateNotedMs[boss->GetEntry()];
        if (!noted || nowMs - noted > 120000)
        {
            noted = nowMs;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s waits - %s comes first in the playbook order",
                me->GetName(), boss->GetName(), SuiRaidPlaybook::Name(earlier).c_str());
        }
        return true;
    }

    // Spawn spots of bosses that wait for an earlier one (and so does their room).
    std::vector<std::tuple<float, float, float>> WaitingBossSpots(Player* me)
    {
        std::vector<std::tuple<float, float, float>> out;
        std::vector<uint32> const order = SuiRaidPlaybook::Order(me->GetMapId());
        bool earlierAlive = false;
        for (uint32 entry : order)
        {
            bool const dead = SuiRaidPlaybook::BossDead(me->GetMap(), entry);
            float x, y, z;
            if (!dead && earlierAlive && SuiRaidPlaybook::BossSpawn(me->GetMapId(), entry, x, y, z))
                out.emplace_back(x, y, z);
            earlierAlive = earlierAlive || !dead;
        }
        return out;
    }

    // Where the raid is headed: the spawn of the first boss of the playbook order still alive here.
    bool BossGoal(Player* me, float& gx, float& gy, float& gz, uint32* entryOut)
    {
        uint32 const first = SuiRaidPlaybook::FirstAliveBoss(me->GetMap());
        if (!first || !SuiRaidPlaybook::BossSpawn(me->GetMapId(), first, gx, gy, gz))
            return false;
        if (entryOut)
            *entryOut = first;
        return true;
    }

    // Bosses last: before a boss is pulled, every other pack within reach of its room goes
    // (2026-09-24: Gehennas was pulled with a Firelord 23 yd away and two more packs close by -
    // all of them joined). The nearest such pack to the raid is returned, or null.
    Creature* RoomTrash(Player* me, Pilot& pilot, Creature* boss)
    {
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(boss, 90.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(boss, searcher, 90.0f);
        Creature* best = nullptr;
        float bestD = 1e9f;
        // [TACTICS] 2026-11-22 R4W13 22:20-22:48, Golemagg's room: Firewalker 56797 was put off because the walk to it passed
        // Golemagg, and this search un-skipped it the next second - 500+ picks, no pull, the night ended at 6/10. Room trash put
        // off that way is passed over while another member of its pack (the Lava Reaver R4W12 pulled from the east) or another
        // room pack is pullable; only when nothing else is left does the old behaviour (nearest, skip erased) apply.
        // Gated by SuiTactic::BossPassSkipHolds.
        Creature* held = nullptr;
        float heldD = 1e9f;
        uint32 const nowMs = WorldTimer::getMSTime();
        for (Creature* c : near)
        {
            // A pack only put off for a while (an abandoned ambush) still stands in the room: the boss
            // waits for it (2026-11-03: the hound patrol's ambush was abandoned, Garr was pulled with
            // the hound still walking his room and it joined three of four attempts).
            if (c == boss || c->IsWorldBoss() || !Pullable(me, c, pilot, true) ||
                (c->GetCreatureGroup() && c->GetCreatureGroup() == boss->GetCreatureGroup()))
                continue;
            if (std::fabs(c->GetPositionZ() - boss->GetPositionZ()) > 20.0f)
                continue;
            float const d = me->GetDistance(c);
            auto bp = pilot.bossPassSkip.find(c->GetObjectGuid());
            bool const passHeld = bp != pilot.bossPassSkip.end() && nowMs < bp->second &&
                SuiTactic::On(me, SuiTactic::BossPassSkipHolds, c);
            if (passHeld)
            {
                if (d < heldD)
                {
                    heldD = d;
                    held = c;
                }
                continue;
            }
            if (d < bestD && PathLength(me, c->GetPositionX(), c->GetPositionY(), c->GetPositionZ()) >= 0.0f)
            {
                bestD = d;
                best = c;
            }
        }
        if (!best && held && PathLength(me, held->GetPositionX(), held->GetPositionY(), held->GetPositionZ()) >= 0.0f)
            best = held;   // nothing else left in the room: the old behaviour
        else if (best && held)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s (spawn %u) waits - its walk passes %s; %s (entry %u, spawn %u) is tried first",
                me->GetName(), held->GetName(), held->GetDBTableGUIDLow(), boss->GetName(), best->GetName(), best->GetEntry(),
                best->GetDBTableGUIDLow());
        if (best)
            pilot.skip.erase(best->GetObjectGuid());   // it is the next pull again
        return best;
    }

    // The first pullable pack the walk to `target` passes within reach of: a raid walking past
    // an idle pack pulls it (2026-09-24: a Core Hound 30 yd off the route jumped the leader on
    // the way to the Annihilator and the Firelord next to it joined). That pack is cleared first.
    Creature* InTheWay(Player* me, Pilot& pilot, Creature* target)
    {
        PathInfo path(me);
        path.calculate(target->GetPositionX(), target->GetPositionY(), target->GetPositionZ(), false);
        if (path.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE))
            return nullptr;
        PointsArray const& pts = path.getPath();
        float length = 0.0f;
        for (size_t k = 1; k < pts.size(); ++k)
            length += (pts[k] - pts[k - 1]).length();
        float const scan = std::min(length + 30.0f, 250.0f);
        std::list<Creature*> nearby;
        MaNGOS::AnyUnitInObjectRangeCheck check(me, scan);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(nearby, check);
        Cell::VisitGridObjects(me, searcher, scan);
        std::vector<Creature*> others;
        // A pack only put off for a while still wakes when the raid walks past it (2026-11-03: a Core
        // Hound pack skipped as "no path" from 513 yd out was walked into on the way to the next one).
        for (Creature* c : nearby)
            if (c != target && Pullable(me, c, pilot, true) && !BossOf(c) &&
                !(c->GetCreatureGroup() && c->GetCreatureGroup() == target->GetCreatureGroup()))
                others.push_back(c);
        if (others.empty())
            return nullptr;
        for (size_t k = 1; k < pts.size(); ++k)
        {
            Vector3 const seg = pts[k] - pts[k - 1];
            float const len = seg.length();
            for (float s = 0.0f; s <= len; s += 4.0f)
            {
                Vector3 const q = pts[k - 1] + seg * (len > 0.0f ? s / len : 0.0f);
                // Close to the target already: what stands here is the target's neighbourhood,
                // which the pull plan handles.
                if (target->GetDistance(q.x, q.y, q.z) < 35.0f)
                    return nullptr;
                Creature* blocker = nullptr;
                float bestD = 26.0f;
                for (Creature* c : others)
                {
                    if (std::fabs(c->GetPositionZ() - q.z) > 15.0f)
                        continue;
                    float const d = c->GetDistance(q.x, q.y, q.z);
                    if (d < bestD)
                    {
                        bestD = d;
                        blocker = c;
                    }
                }
                if (blocker && PathLength(me, blocker->GetPositionX(), blocker->GetPositionY(),
                    blocker->GetPositionZ()) >= 0.0f)
                {
                    // [TACTICS] 2026-11-22 R4W11 10:38-10:59: a Lava Surger skipped for having no corridor plan clear of packs
                    // was un-skipped the next second as standing in the way of the other Surger - eleven rounds, Majordomo
                    // never pulled. A corridor-skipped patrol stays skipped; what it stands in front of waits with it.
                    // Gated by SuiTactic::CorridorSkipHolds.
                    auto cs = pilot.corridorSkip.find(blocker->GetObjectGuid());
                    if (cs != pilot.corridorSkip.end() && WorldTimer::getMSTime() < cs->second &&
                        SuiTactic::On(me, SuiTactic::CorridorSkipHolds, blocker))
                    {
                        pilot.skip[target->GetObjectGuid()] = cs->second;
                        pilot.hopBlocked = true;
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s (entry %u) stands behind the corridor-skipped %s (spawn %u) - it waits with it",
                            me->GetName(), target->GetName(), target->GetEntry(), blocker->GetName(), blocker->GetDBTableGUIDLow());
                        return nullptr;
                    }
                    // [TACTICS] 2026-11-23 R4W17 MC 14:32, P56721: Firelord 91283 was held 60 s for having no pull plan and
                    // skipped for 10 min, and the next second it stood in the way of the Molten Giant 16 yd off and was the
                    // target again - pulled unplanned 35 s later, 39/40 (Firelord 79 %, Annihilator 7 %, the raid on Lava
                    // Spawns). A Firelord skipped for having no plan stays skipped like a corridor-skipped patrol; what it
                    // stands in front of waits with it. Gated by SuiTactic::NoPlanSkipHolds.
                    auto ns = pilot.skip.find(blocker->GetObjectGuid());
                    if (ns != pilot.skip.end() && WorldTimer::getMSTime() < ns->second &&
                        pilot.noPlanSkipped.count(blocker->GetObjectGuid()) &&
                        SuiTactic::On(me, SuiTactic::NoPlanSkipHolds, blocker))
                    {
                        pilot.skip[target->GetObjectGuid()] = ns->second;
                        pilot.hopBlocked = true;
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s (entry %u) stands behind %s (spawn %u), skipped for having no plan - it waits with it",
                            me->GetName(), target->GetName(), target->GetEntry(), blocker->GetName(), blocker->GetDBTableGUIDLow());
                        return nullptr;
                    }
                    pilot.skip.erase(blocker->GetObjectGuid());   // it is the next pull again
                    return blocker;
                }
            }
        }
        return nullptr;
    }

    // A boss whose patrol route passes within reach of `c`: fighting `c` means fighting it too,
    // sooner or later, so it goes first.
    Creature* PatrollingBossNear(Player* me, Pilot& pilot, Creature* c)
    {
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(c, 320.0f);   // a whole patrol route away (Geddon walks 210 yd)
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(c, searcher, 320.0f);
        for (Creature* b : near)
        {
            if (b == c || !b->IsWorldBoss() || !Pullable(me, b, pilot))
                continue;
            // A boss that wanders about its spot (and blinks) joins every fight in its room: it goes
            // first too (2026-09-25: Shazzrah joined both packs 50 yd from him and wiped the raid).
            if (b->GetDefaultMovementType() == RANDOM_MOTION_TYPE)
            {
                if (b->GetDistance(c) < 70.0f)
                    return b;
                continue;
            }
            if (!Patrols(b))
                continue;
            // Wherever it is on its walk right now, it comes back (2026-09-25: Baron Geddon walked
            // into the raid's camp beside the Firewalker it was waiting to pull).
            if (!b->HasStaticDBSpawnData())
                continue;
            WaypointPath const* path = sWaypointMgr.GetDefaultPath(b->GetEntry(), b->GetDBTableGUIDLow());
            if (!path)
                continue;
            for (auto const& node : *path)
                if (std::fabs(node.second.z - c->GetPositionZ()) < 15.0f && c->GetDistance2d(node.second.x, node.second.y) < 45.0f)
                    return b;
        }
        return nullptr;
    }

    bool AmbushPoint(Player* me, Creature* target, float& qx, float& qy, float& qz, float& clearance);

    // A patrolling boss with no clear spot anywhere on its walk cannot be met first: the packs along
    // the walk go first, each pulled while he is away (2026-11-03: Lucifron walks 130 yd through
    // five Core Hound packs, his clearest spot 23 yd from one; met first, the raid waited beside two
    // packs, pulled both and he arrived at +82 s).
    float LureClearance(Player* me, Creature* boss, float lx, float ly, float lz, Creature** nearestOut = nullptr,
        float* nxOut = nullptr, float* nyOut = nullptr);

    bool TimeAroundWalker(Player* me, Pilot& pilot, Creature* walker, Creature*& found)
    {
        float qx, qy, qz, clear = -1.0f;
        // 22 yd: creatures call for help 10 yd around them, and the ambush camp is planned well clear
        // of the rest (with the first hound pack down, Lucifron's clearest spot was 25 yd from the next).
        {
            // the playbook lures it: the boss goes first, met beside its walk (Baron Geddon runs his loop)
            float lx, ly, lz, cx, cy, cz;
            bool hasCamp = false;
            if (SuiRaidPlaybook::Lure(walker->GetEntry(), lx, ly, lz, hasCamp, cx, cy, cz))
            {
                Creature* blocker = nullptr;
                float const clear = LureClearance(me, walker, lx, ly, lz, &blocker);
                if (clear >= SuiRaidPlaybook::LureClearYards(walker->GetEntry()))
                    return false;
                // [TACTICS] 2026-11-27 R5W1-GEDDRILL2 22:51 (judge ruling 32): the pickup was blocked by Lava Annihilator 56735
                // (34 yd) but the planner pulled its own nearest pick - P91290, on Geddon's walk 90 yd away - and he woke on the
                // walk there. The pack that blocks the pickup is the one that goes first. Gated by SuiTactic::GeddonDrag.
                if (blocker && blocker != found && blocker->IsAlive() && !blocker->IsInCombat() &&
                    SuiTactic::On(me, SuiTactic::GeddonDrag, walker) && Pullable(me, blocker, pilot))
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s's pickup is blocked by %s (spawn %u, %.0f yd) - it goes first, not %s",
                        me->GetName(), walker->GetName(), blocker->GetName(), blocker->GetDBTableGUIDLow(), clear, found->GetName());
                    found = blocker;
                }
                pilot.timedBy = walker->GetObjectGuid();
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s's lure is %.0f yd from a pack - %s (entry %u) goes first, pulled while he is away",
                    me->GetName(), walker->GetName(), clear, found->GetName(), found->GetEntry());
                return true;
            }
        }
        auto nf = pilot.notFirstUntil.find(walker->GetObjectGuid());
        bool const crowdedBefore = nf != pilot.notFirstUntil.end() && WorldTimer::getMSTime() < nf->second;
        if (!crowdedBefore && AmbushPoint(me, walker, qx, qy, qz, clear) && clear >= 22.0f)
            return false;
        pilot.timedBy = walker->GetObjectGuid();
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s has no clear spot on its walk (best %.0f yd from other packs) - %s (entry %u) goes first, pulled while he is away",
            me->GetName(), walker->GetName(), clear, found->GetName(), found->GetEntry());
        return true;
    }

    // A patrolling boss the playbook lures, with the lure clear of every idle pack: he is met there
    // first and his room's packs wait (2026-11-07: RoomTrash sent the raid at the packs on Baron
    // Geddon's 30 s loop - he ran into six such pulls; the clear lure was never used).
    bool LuresFirst(Player* me, Creature* boss)
    {
        float lx, ly, lz, cx, cy, cz;
        bool hasCamp = false;
        if (!Patrols(boss) || !SuiRaidPlaybook::Lure(boss->GetEntry(), lx, ly, lz, hasCamp, cx, cy, cz))
            return false;
        Creature* who = nullptr;
        float nx = 0.0f, ny = 0.0f;
        float const clear = LureClearance(me, boss, lx, ly, lz, &who, &nx, &ny);
        if (clear >= SuiRaidPlaybook::LureClearYards(boss->GetEntry()))
            return true;
        if (who)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s's lure is %.0f yd from %s (entry %u, spawn %u, motion %u) at (%.0f, %.0f), it stands at (%.0f, %.0f)",
                me->GetName(), boss->GetName(), clear, who->GetName(), who->GetEntry(), who->GetDBTableGUIDLow(),
                uint32(who->GetDefaultMovementType()), nx, ny, who->GetPositionX(), who->GetPositionY());
        return false;
    }

    // A lured boss is met at the lure, not where he runs right now: the walk there is what must exist
    // (2026-11-07: Baron Geddon's lure was clear, but no path to his running position at that moment
    // let the Flameguard pack beside his walk go first - he joined it, 39 dead).
    bool LurePathOk(Player* me, Creature* boss)
    {
        float lx, ly, lz, cx, cy, cz;
        bool hasCamp = false;
        if (!SuiRaidPlaybook::Lure(boss->GetEntry(), lx, ly, lz, hasCamp, cx, cy, cz))
            return false;
        me->UpdateAllowedPositionZ(lx, ly, lz);
        return PathLength(me, lx, ly, lz) >= 0.0f;
    }

    Creature* PickNext(Player* me, Pilot& pilot)
    {
        pilot.offMesh = false;
        pilot.timedBy.Clear();
        pilot.hopBlocked = false;
        for (float radius : kSearchRings)
            if (pilot.offMesh)
                return nullptr;
            else if (Creature* found = PickNextWithin(me, pilot, radius))
            {
                Creature* walker = nullptr;
                if (true)   // room trash too: a patrolling boss comes back to it (Geddon, 2026-09-25)
                    if ((walker = PatrollingBossNear(me, pilot, found)) && WaitsForEarlierBoss(me, pilot, walker))
                    {
                        // its boss is not ours yet, and it walks past this pack: the pack waits too
                        pilot.skip[found->GetObjectGuid()] = WorldTimer::getMSTime() + 3 * 60 * 1000;
                        continue;
                    }
                    else if (walker && !TimeAroundWalker(me, pilot, walker, found))
                        if (PathLength(me, walker->GetPositionX(), walker->GetPositionY(), walker->GetPositionZ()) >= 0.0f ||
                            LurePathOk(me, walker))
                        {
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s patrols past %s (entry %u) - the boss goes first",
                                me->GetName(), walker->GetName(), found->GetName(), found->GetEntry());
                            found = walker;
                            // The walk to it is still cleared of packs well away from it (2026-09-24:
                            // the raid walked 580 yd to Geddon and met two packs on the way).
                            for (int hop = 0; hop < 4; ++hop)
                            {
                                // ...but never a pack the boss walks past itself: he joins it whenever it
                                // is fought (2026-11-03: a Core Hound pack went first, Lucifron arrived at +41 s).
                                Creature* first = InTheWay(me, pilot, found);
                                if (!first || first->GetDistance(walker) < 60.0f || PatrollingBossNear(me, pilot, first) == walker)
                                    break;
                                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s (entry %u) stands in the way of %s - it goes first",
                                    me->GetName(), first->GetName(), first->GetEntry(), found->GetName());
                                found = first;
                            }
                            return pilot.hopBlocked ? nullptr : found;
                        }
                if (Creature* boss = BossOf(found))
                    if (LuresFirst(me, boss))
                    {
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s's lure is clear - he is met there before his room's packs",
                            me->GetName(), boss->GetName());
                        found = boss;
                    }
                    else if (Creature* trash = RoomTrash(me, pilot, boss))
                    {
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s (entry %u) is cleared before %s",
                            me->GetName(), trash->GetName(), trash->GetEntry(), boss->GetName());
                        found = trash;
                        pilot.roomTrash = trash->GetObjectGuid();
                        if (Patrols(boss))
                            pilot.timedBy = boss->GetObjectGuid();   // his room's packs are pulled while he walks away
                    }
                for (int hop = 0; hop < 4; ++hop)
                {
                    Creature* first = InTheWay(me, pilot, found);
                    if (!first)
                        break;
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s (entry %u) stands in the way of %s - it goes first",
                        me->GetName(), first->GetName(), first->GetEntry(), found->GetName());
                    found = first;
                }
                if (pilot.hopBlocked)
                    return nullptr;   // CorridorSkipHolds: it waits with the skipped patrol in front of it
                // [TACTICS] 2026-11-21 P56750 (Firewalker + Flameguard + 2x Lava Elemental): pulled by its Firewalker twice, 40/40
                // twice; the R4W8 drill cleared it 9 of 9 times when a Lava Elemental was the one pulled (the one fail: its
                // Flameguard). A Firewalker/Flameguard target is swapped for a pullable Lava Elemental of its own pack.
                // Gated by SuiTactic::LavaPackPullByElemental.
                if (found && (found->GetEntry() == 11666 || found->GetEntry() == 11667) &&
                    SuiTactic::On(me, SuiTactic::LavaPackPullByElemental, found))
                    if (CreatureGroup* g = found->GetCreatureGroup())
                    {
                        Creature* elemental = nullptr;
                        std::list<Creature*> near;
                        found->GetCreatureListWithEntryInGrid(near, 12076, 40.0f);
                        for (Creature* c : near)
                            if (c->GetCreatureGroup() == g && Pullable(me, c, pilot) &&
                                (!elemental || me->GetDistance(c) < me->GetDistance(elemental)))
                                elemental = c;
                        if (elemental)
                        {
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s's pack is pulled by its Lava Elemental (guid %u)",
                                me->GetName(), found->GetName(), elemental->GetGUIDLow());
                            found = elemental;
                        }
                    }
                // [TACTICS] 2026-11-16 R3W6 MC: a Lava Surger skipped for having no ambush walked into the Lava Elemental
                // pack pulled next (+16 s, an Ancient Core Hound at +46 s, 40/40). A skipped patroller within 60 yd of the
                // next pack times that pull like a walking boss: it goes while he is 75 yd off and walking away.
                // Gated by SuiTactic::SkipUnambushablePatrol.
                if (pilot.timedBy.IsEmpty())
                {
                    uint32 const nowMs = WorldTimer::getMSTime();
                    for (auto const& sk : pilot.skip)
                    {
                        if (nowMs >= sk.second)
                            continue;
                        Creature* walker = me->GetMap()->GetCreature(sk.first);
                        if (!walker || walker == found || !walker->IsAlive() || walker->IsInCombat() || !Patrols(walker) ||
                            walker->GetDistance(found) > 60.0f || !SuiTactic::On(me, SuiTactic::SkipUnambushablePatrol, walker))
                            continue;
                        pilot.timedBy = walker->GetObjectGuid();
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s (entry %u) is pulled while the skipped %s walks away (%.0f yd from it)",
                            me->GetName(), found->GetName(), found->GetEntry(), walker->GetName(), walker->GetDistance(found));
                        break;
                    }
                }
                // [TACTICS] 2026-11-21 R4W5 03:00/03:21, R4W6 09:07 (P56729 + Lava Surger R56849, three wipes): a patrol found
                // with no clear ambush only minutes ago (notFirstUntil, not yet skipped) whose walk passes within 30 yd of the
                // next pack times that pull the same way. Gated by SuiTactic::CrowdedPatrolTimesPull.
                // (R4W10 02:25: never for a target that walks itself - "Ancient Core Hound is pulled while Ancient Core Hound walks
                // away" sent the leader between two crossing hounds, 40/40)
                if (pilot.timedBy.IsEmpty() && !Patrols(found))
                {
                    uint32 const nowMs = WorldTimer::getMSTime();
                    for (auto const& nf : pilot.notFirstUntil)
                    {
                        if (nowMs >= nf.second)
                            continue;
                        Creature* walker = me->GetMap()->GetCreature(nf.first);
                        if (!walker || walker == found || !walker->IsAlive() || walker->IsInCombat() || !Patrols(walker) ||
                            walker->IsWorldBoss() || !SuiTactic::On(me, SuiTactic::CrowdedPatrolTimesPull, walker))
                            continue;
                        float nearest = 1e9f;
                        ForEachRoutePoint(walker, [&](float x, float y, float z)
                        {
                            nearest = std::min(nearest, found->GetDistance(x, y, z));
                        });
                        if (nearest > 30.0f && walker->GetDistance(found) > 60.0f)
                            continue;
                        pilot.timedBy = walker->GetObjectGuid();
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s (entry %u) is pulled while %s walks away - no clear ambush for it, its walk passes %.0f yd from the pack",
                            me->GetName(), found->GetName(), found->GetEntry(), walker->GetName(), nearest);
                        break;
                    }
                }
                // [TACTICS] 2026-11-28 R5W2 night 2 08:31 (judge ruling 51): a free pick walked past P91261 to P91268 and Geddon
                // joined. While he lives no free pick within 100 yd of his walk: only his scripted steps (the named blockers,
                // route s54, the drag) run there. Gated by SuiTactic::GeddonDrag.
                if (found && found->GetEntry() != 12056)
                    if (Creature* ged = me->FindNearestCreature(12056, 600.0f, true))
                        if (SuiTactic::On(me, SuiTactic::GeddonDrag, ged))
                        {
                            uint32 const fg = found->GetDBTableGUIDLow();
                            bool const scripted = (fg >= 91277 && fg <= 91279) || fg == 56735 || (fg >= 91286 && fg <= 91289);
                            float const gap = RouteGap(ged, found->GetPositionX(), found->GetPositionY(), found->GetPositionZ());
                            if (!scripted && gap < 100.0f)
                            {
                                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: free pick %s (spawn %u) is %.0f yd from Baron Geddon's walk - not while he lives (ruling 51)",
                                    me->GetName(), found->GetName(), fg, gap);
                                pilot.skip[found->GetObjectGuid()] = WorldTimer::getMSTime() + 3 * 60 * 1000;
                                continue;
                            }
                        }
                return found;
            }
        return nullptr;
    }

    void Note(Pilot& pilot, Player* me, char const* fmt, ...);
    void Regroup(Player* leader);

    // The next scripted, locked button object of this instance still standing (an encounter's
    // rune): false when there is none.
    bool NextScriptedObject(Player* me, Pilot& pilot, uint32& guidOut, uint32& entryOut, float& x, float& y, float& z)
    {
        uint32 const nowMs = WorldTimer::getMSTime();
        std::vector<std::tuple<float, float, float>> aliveBosses;
        for (uint32 entry : SuiRaidPlaybook::Order(me->GetMapId()))
        {
            float bx, by, bz;
            if (!SuiRaidPlaybook::BossDead(me->GetMap(), entry) && SuiRaidPlaybook::BossSpawn(me->GetMapId(), entry, bx, by, bz))
                aliveBosses.emplace_back(bx, by, bz);
        }
        float best = 1e9f;
        auto worker = [&](GameObjectDataPair const& pair) -> bool
        {
            GameObjectData const& data = pair.second;
            if (data.position.mapId != me->GetMapId())
                return false;
            GameObjectInfo const* info = sObjectMgr.GetGameObjectTemplate(data.id);
            if (!info || info->type != GAMEOBJECT_TYPE_BUTTON || !info->ScriptId || !info->button.lockId)
                return false;
            auto used = pilot.usedObjects.find(pair.first);
            if (used != pilot.usedObjects.end() && nowMs < used->second)
                return false;
            // a loaded object already used (a doused rune) is done: its state toggled away from the spawn's. Molten
            // Core's runes spawn ACTIVE (startOpen) and a douse flips them to READY - the old "not READY = used" test
            // skipped every loaded undoused rune, and after Sulfuron the leader explored instead (2026-11-12, week 3).
            if (GameObject const* live = me->GetMap()->GetGameObject(ObjectGuid(HIGHGUID_GAMEOBJECT, data.id, pair.first)))
                if (live->GetGoState() != data.go_state)
                    return false;
            // An encounter's rune waits for its boss: it is doused only once he is dead, and walking to
            // it pulls him (2026-11-03: "nothing left to fight - going to use" the Rune of Mohn, Garr
            // pulled with the raid strung out behind the leader).
            for (auto const& boss : aliveBosses)
                if ((std::get<0>(boss) - data.position.x) * (std::get<0>(boss) - data.position.x) +
                    (std::get<1>(boss) - data.position.y) * (std::get<1>(boss) - data.position.y) < 90.0f * 90.0f)
                    return false;
            float const d = me->GetDistance(data.position.x, data.position.y, data.position.z);
            if (d < best)
            {
                best = d;
                guidOut = pair.first;
                entryOut = data.id;
                x = data.position.x;
                y = data.position.y;
                z = data.position.z;
            }
            return false;
        };
        sObjectMgr.DoGOData(worker);
        return best < 1e8f;
    }

    Item* CarriedItem(Player* p, uint32 entry);   // below

    bool UseScriptedObjects(Player* me, Pilot& pilot)
    {
        if (!me->GetMap()->IsDungeon() || me->IsInCombat())
            return false;
        // Once the next boss is summoned by an NPC's gossip, the encounter's objects are done (2026-11-10: with Ragnaros
        // next, the leader teleported round all seven doused runes of Molten Core, the raid in tow).
        SuiRaidPlaybook::Gossip gossip;
        if (uint32 const first = SuiRaidPlaybook::FirstAliveBoss(me->GetMap()))
            if (SuiRaidPlaybook::SummonGossip(first, gossip))
                return false;
        uint32 guid = 0, entry = 0;
        float x = 0, y = 0, z = 0;
        if (!NextScriptedObject(me, pilot, guid, entry, x, y, z))
            return false;
        // [TACTICS] 2026-11-27 rerun 5 (judge ruling 11): a Molten Core rune is doused the way a player does it - a member carrying
        // Aqual Quintessence (used up) or Eternal Quintessence (1 h cooldown) casts its spell (21358, open lock 1459) on the rune;
        // never GameObject::Use(me), which skipped the item (Hydraxian Honored + Hands of the Enemy) and let Neutral bots summon
        // Majordomo. No carrier: the rune waits, logged on the night's clock. Gated by SuiTactic::RuneNeedsQuintessence.
        bool const rune = entry >= 176951 && entry <= 176957 && SuiTactic::On(me, SuiTactic::RuneNeedsQuintessence);
        Player* carrier = nullptr;
        Item* vial = nullptr;
        if (rune && me->GetGroup())
            for (GroupReference* itr = me->GetGroup()->GetFirstMember(); itr && !carrier; itr = itr->next())
                if (Player* m = itr->getSource())
                    if (m->IsAlive() && m->IsInMap(me) && !m->IsInCombat())
                        for (uint32 id : { 22754u, 17333u })
                            if (Item* it = CarriedItem(m, id))
                                if (SpellEntry const* sp = sSpellMgr.GetSpellEntry(21358))
                                    if (m->IsSpellReady(*sp, it->GetProto()))
                                    {
                                        carrier = m;
                                        vial = it;
                                        break;
                                    }
        if (rune && !carrier)
        {
            pilot.usedObjects[guid] = WorldTimer::getMSTime() + 10 * 60 * 1000;
            pilot.useStep = 0;
            Note(pilot, me, "rune %u (spawn %u) waits: nobody carries Aqual Quintessence (Hydraxian Honored + Hands of the Enemy)",
                entry, guid);
            return true;
        }
        if (pilot.useStep == 0 || me->GetDistance(x, y, z) > 8.0f)
        {
            Note(pilot, me, "nothing left to fight - going to use object %u (spawn %u)%s%s",
                entry, guid, carrier ? " - its rune runner " : "", carrier ? carrier->GetName() : "");
            me->NearTeleportTo(x + 2.0f, y, z + 0.5f, me->GetOrientation());   // setup move
            if (carrier && carrier != me)
                carrier->NearTeleportTo(x - 2.0f, y, z + 0.5f, carrier->GetOrientation());   // setup move, with the leader
            pilot.useStep = 1;
            return true;
        }
        pilot.useStep = 0;
        pilot.usedObjects[guid] = WorldTimer::getMSTime() + 10 * 60 * 1000;
        GameObject* go = me->FindNearestGameObject(entry, 10.0f);
        if (!go)
        {
            Note(pilot, me, "object %u is not here - skipped", entry);
            return true;
        }
        if (carrier)
        {
            SpellCastResult const res = carrier->CastSpell(go, 21358, false, vial);
            Note(pilot, me, "%s douses %s with %s (cast %u)", carrier->GetName(), go->GetName(),
                vial->GetEntry() == 22754 ? "Eternal Quintessence" : "Aqual Quintessence", uint32(res));
            if (res != SPELL_CAST_OK)
                pilot.usedObjects.erase(guid);   // try again next pass
        }
        else
        {
            Note(pilot, me, "using %s", go->GetName());
            go->Use(me);
        }
        Regroup(me);   // the raid comes along (setup move)
        return true;
    }

    // A boss a friendly NPC summons through its gossip (playbook summonGossip; Ragnaros, by the yielded Majordomo in
    // his chamber): once every boss before it is beaten and nothing is left to fight, the leader walks to the NPC, the
    // raid gathers there, and the leader chooses the first option menu after menu. While the summon plays (Ragnaros:
    // ~90 s, not selectable) the raid holds; true while this step owns the leader.
    // A living creature of `entry` within `radius` of a point, wherever the leader stands (loaded grids only).
    struct EntryNearPoint
    {
        uint32 entry; float x, y, radius;
        bool operator()(Creature* c) const
        {
            return c->GetEntry() == entry && c->IsAlive() && c->GetDistance2d(x, y) <= radius;
        }
    };
    Creature* FindNearPoint(Player* me, uint32 entry, float x, float y, float radius)
    {
        std::list<Creature*> found;
        EntryNearPoint check{entry, x, y, radius};
        MaNGOS::CreatureListSearcher<EntryNearPoint> searcher(found, check);
        TypeContainerVisitor<MaNGOS::CreatureListSearcher<EntryNearPoint>, GridTypeMapContainer> visitor(searcher);
        CellPair const pair = MaNGOS::ComputeCellPair(x, y);
        Cell cell(pair);
        cell.SetNoCreate();
        cell.Visit(pair, visitor, *me->GetMap(), x, y, radius);
        return found.empty() ? nullptr : found.front();
    }

    // While a gossip-summoned boss rises: the leader on the playbook's stand spot (setup move), the raid gathered on it
    // (2026-11-10, Ragnaros: from the west platform attempt 1 took him to 34 %; gathered beside Majordomo on the east
    // side, on three Lava Burst spots and inside his knockback, attempt 4 took him to 79 %).
    // The first item of `entry` a player carries (backpack, then bags), else null.
    Item* CarriedItem(Player* p, uint32 entry)
    {
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            if (Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (it->GetEntry() == entry)
                    return it;
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
            if (Bag* b = dynamic_cast<Bag*>(p->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                if (Item* it = b->GetItemByEntry(entry))
                    return it;
        return nullptr;
    }

    // While the raid waits for a boss, everyone drinks the playbook's potions for it that last (a school shield worn
    // into the fight) - 2026-11-10, Ragnaros: Intense Heat (2000 fire) and Lava Burst (~1000 fire) killed 13-26 casters
    // a fight at 1.7-2.3k health; the quartermaster's Greater Fire Protection Potions were drunk only mid-fight, below
    // 85 % health, never by a healer.
    void DrinkPrePotions(Player* leader, uint32 boss)
    {
        std::vector<uint32> const potions = SuiRaidPlaybook::PrePotions(boss);
        Group* group = leader->GetGroup();
        if (potions.empty() || !group)
            return;
        uint32 drunk = 0, busy = 0, none = 0, worn = 0, cooling = 0;
        std::map<uint32, uint32> refused;   // cast result -> members
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
        {
            Player* m = itr->getSource();
            if (!m || !m->IsAlive() || !m->IsInWorld() || m->IsInCombat() || !m->IsInMap(leader) || m->IsNonMeleeSpellCasted(false))
            {
                ++busy;
                continue;
            }
            for (uint32 entry : potions)
            {
                Item* item = CarriedItem(m, entry);
                if (!item)
                {
                    ++none;
                    continue;
                }
                for (auto const& use : item->GetProto()->Spells)
                {
                    SpellEntry const* spell = use.SpellId && use.SpellTrigger == ITEM_SPELLTRIGGER_ON_USE ?
                        sSpellMgr.GetSpellEntry(use.SpellId) : nullptr;
                    if (!spell)
                        continue;
                    if (m->HasAura(spell->Id))
                        ++worn;
                    else if (!m->IsSpellReady(*spell, item->GetProto()))
                        ++cooling;
                    else
                    {
                        SpellCastResult const res = m->CastSpell(m, spell, false, item);
                        if (res == SPELL_CAST_OK)
                            ++drunk;
                        else
                            ++refused[uint32(res)];
                    }
                    break;
                }
            }
        }
        std::string why;
        for (auto const& r : refused)
            why += " cast" + std::to_string(r.first) + "x" + std::to_string(r.second);
        if (drunk || !refused.empty() || cooling)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %u potion(s) drunk before %s (worn %u, cooldown %u, none %u, busy %u%s)",
                leader->GetName(), drunk, SuiRaidPlaybook::Name(boss).c_str(), worn, cooling, none, busy, why.c_str());
    }

    // The raid's own preparation for a boss with a playbook wearSet / tankAuraGroup (SuiTactic::RaidPrepSets, see PrepareWearSet).
    std::map<ObjectGuid, std::pair<uint32, std::vector<ObjectGuid>>> gWearStash;   // member -> (boss, pieces the set replaced)
    bool gWearStashLoaded = false;

    // The stash outlives a restart (every Ragnaros retry restarts the server): sui-autopilot-wearstash.txt beside the conf,
    // one line per member "memberGuid boss itemGuid...".
    std::string WearStashPath()
    {
        std::string const conf = sConfig.GetFilename();
        size_t const slash = conf.find_last_of('/');
        return (slash == std::string::npos ? std::string() : conf.substr(0, slash + 1)) + "sui-autopilot-wearstash.txt";
    }
    void LoadWearStash()
    {
        if (gWearStashLoaded)
            return;
        gWearStashLoaded = true;
        std::ifstream in(WearStashPath());
        std::string line;
        while (std::getline(in, line))
        {
            std::istringstream row(line);
            uint32 member = 0, boss = 0, item = 0;
            if (!(row >> member >> boss))
                continue;
            auto& e = gWearStash[ObjectGuid(HIGHGUID_PLAYER, member)];
            e.first = boss;
            while (row >> item)
                e.second.push_back(ObjectGuid(HIGHGUID_ITEM, item));
        }
    }
    void SaveWearStash()
    {
        std::ofstream out(WearStashPath(), std::ios::trunc);
        for (auto const& e : gWearStash)
        {
            out << e.first.GetCounter() << ' ' << e.second.first;
            for (ObjectGuid const& g : e.second.second)
                out << ' ' << g.GetCounter();
            out << '\n';
        }
    }

    uint32 FreeBagSlots(Player* p)
    {
        uint32 free = 0;
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            free += p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot) ? 0 : 1;
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
            if (Bag* b = dynamic_cast<Bag*>(p->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                free += b->GetFreeSlots();
        return free;
    }

    // Grey items, and white trade goods / junk with no use spell, sold as at a vendor (potions, runes, reagents, gear stay).
    uint32 SellBagJunk(Player* p, uint32& copper)
    {
        uint32 sold = 0;
        auto sell = [&](uint8 bag, uint8 slot)
        {
            Item* item = p->GetItemByPos(bag, slot);
            ItemPrototype const* proto = item ? item->GetProto() : nullptr;
            if (!proto || !proto->SellPrice)
                return;
            bool junk = proto->Quality == ITEM_QUALITY_POOR;
            if (!junk && proto->Quality == ITEM_QUALITY_NORMAL &&
                (proto->Class == ITEM_CLASS_TRADE_GOODS || proto->Class == ITEM_CLASS_JUNK))
            {
                junk = true;
                for (auto const& sp : proto->Spells)
                    if (sp.SpellId)
                        junk = false;
            }
            if (!junk)
                return;
            copper += proto->SellPrice * item->GetCount();
            ++sold;
            p->DestroyItem(bag, slot, true);
        };
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            sell(INVENTORY_SLOT_BAG_0, slot);
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
            if (Bag* b = dynamic_cast<Bag*>(p->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                for (uint32 slot = 0; slot < b->GetBagSize(); ++slot)
                    sell(bag, uint8(slot));
        if (copper)
            p->ModifyMoney(int32(copper));
        return sold;
    }

    // A carried item put on in its slot, the worn piece to the bags in its place (as "wear"); the replaced piece's guid out.
    bool WearCarried(Player* m, Item* carried, uint32& filled, ObjectGuid& replaced)
    {
        uint8 slot = carried ? m->FindEquipSlot(carried->GetProto(), NULL_SLOT, true) : uint8(NULL_SLOT);
        if ((slot == EQUIPMENT_SLOT_FINGER1 || slot == EQUIPMENT_SLOT_TRINKET1) && (filled & (1u << slot)))
            ++slot;
        if (slot == NULL_SLOT)
            return false;
        uint32 const entry = carried->GetEntry();
        Item* before = m->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        replaced = before ? before->GetObjectGuid() : ObjectGuid();
        filled |= 1u << slot;
        m->SwapItem(carried->GetPos(), uint16(INVENTORY_SLOT_BAG_0) << 8 | slot);
        Item* now = m->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        return now && now->GetEntry() == entry;
    }

    // [TACTICS] 2026-11-26 judge rulings 3/5 (R4W29 Ragnaros): the fire resistance kit, the tank sets, the aura groups and the bag
    // room were GM setup between pulls - a night must need none. While the raid waits for a boss with a playbook wearSet, a member
    // short of bag room sells its junk, puts on the set pieces it carries (what each replaced is remembered and goes back on once
    // the boss is beaten), and with tankAuraGroup the warrior tanks join the tank paladin's subgroup. Gated by SuiTactic::RaidPrepSets.
    void PrepareWearSet(Player* leader, uint32 boss)
    {
        Group* group = leader->GetGroup();
        std::vector<uint32> const set = SuiRaidPlaybook::WearSet(boss);
        if (!group || set.empty() || !SuiTactic::On(leader, SuiTactic::RaidPrepSets))
            return;
        LoadWearStash();
        uint32 worn = 0, members = 0, soldStacks = 0;
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
        {
            Player* m = itr->getSource();
            if (!m || !m->IsAlive() || !m->IsInWorld() || m->IsInCombat() || !m->IsInMap(leader))
                continue;
            std::vector<Item*> carried;
            for (uint32 entry : set)
                if (!m->HasItemWithIdEquipped(entry, 1))
                    if (Item* it = CarriedItem(m, entry))
                        carried.push_back(it);
            if (carried.empty())
                continue;
            if (FreeBagSlots(m) < carried.size())
            {
                uint32 copper = 0;
                soldStacks += SellBagJunk(m, copper);
                carried.clear();   // the sale moved nothing carried, but re-find to be safe
                for (uint32 entry : set)
                    if (!m->HasItemWithIdEquipped(entry, 1))
                        if (Item* it = CarriedItem(m, entry))
                            carried.push_back(it);
            }
            auto& stash = gWearStash[m->GetObjectGuid()];
            if (stash.first != boss)
                stash = { boss, {} };
            uint32 filled = 0, mine = 0;
            for (Item* it : carried)
            {
                ObjectGuid replaced;
                if (WearCarried(m, it, filled, replaced))
                {
                    ++mine;
                    if (!replaced.IsEmpty())
                        stash.second.push_back(replaced);
                }
            }
            worn += mine;
            members += mine ? 1 : 0;
        }
        if (worn)
            SaveWearStash();
        if (worn || soldStacks)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %u set piece(s) put on by %u member(s) before %s (%u junk stacks sold)",
                leader->GetName(), worn, members, SuiRaidPlaybook::Name(boss).c_str(), soldStacks);
    }

    // The pieces a wearSet replaced go back on once its boss is beaten (before the loot council compares upgrades).
    void TakeOffWearSets(Player* leader)
    {
        Group* group = leader->GetGroup();
        LoadWearStash();
        if (!group || gWearStash.empty() || leader->IsInCombat() || !leader->GetMap()->IsDungeon())
            return;
        uint32 const next = SuiRaidPlaybook::FirstAliveBoss(leader->GetMap());
        uint32 back = 0;
        size_t const before = gWearStash.size();
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
        {
            Player* m = itr->getSource();
            auto it = m ? gWearStash.find(m->GetObjectGuid()) : gWearStash.end();
            if (it == gWearStash.end() || it->second.first == next || !m->IsAlive() || m->IsInCombat() || !m->IsInMap(leader))
                continue;
            std::vector<uint32> const set = SuiRaidPlaybook::WearSet(it->second.first);
            for (ObjectGuid const& g : it->second.second)
            {
                Item* piece = m->GetItemByGuid(g);
                if (!piece || piece->IsEquipped())
                    continue;
                // the slot of its kind that still wears a set piece (a ring or trinket: either of the pair)
                uint8 target = NULL_SLOT;
                for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END && target == NULL_SLOT; ++slot)
                    if (Item* worn = m->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                        if (std::find(set.begin(), set.end(), worn->GetEntry()) != set.end() &&
                            worn->GetProto()->InventoryType == piece->GetProto()->InventoryType)
                            target = slot;
                if (target == NULL_SLOT)
                    continue;   // the loot council (or a loot auto-equip) replaced the set piece: leave its choice
                m->SwapItem(piece->GetPos(), uint16(INVENTORY_SLOT_BAG_0) << 8 | target);
                Item* now = m->GetItemByPos(INVENTORY_SLOT_BAG_0, target);
                back += now && now->GetObjectGuid() == g ? 1 : 0;
            }
            gWearStash.erase(it);
        }
        if (gWearStash.size() != before)
            SaveWearStash();
        if (back)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %u piece(s) put back on after the boss", leader->GetName(), back);
    }

    // With tankAuraGroup the warrior tanks join the tank paladin's subgroup, swapped with its members who are neither.
    void ArrangeTankAuraGroup(Player* leader, uint32 boss)
    {
        Group* group = leader->GetGroup();
        if (!group || !group->isRaidGroup() || !SuiRaidPlaybook::TankAuraGroup(boss) || !SuiTactic::On(leader, SuiTactic::RaidPrepSets))
            return;
        auto isTank = [](Player* p)
        {
            AiBotAI* ai = p ? dynamic_cast<AiBotAI*>(p->AI()) : nullptr;
            return ai && ai->GetCombatActiveRole() == ROLE_TANK;
        };
        Player* paladin = nullptr;
        std::vector<Player*> warriors;
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
            if (Player* m = itr->getSource())
            {
                if (m->GetClass() == CLASS_PALADIN && isTank(m) && !paladin)
                    paladin = m;
                else if (m->GetClass() == CLASS_WARRIOR && isTank(m))
                    warriors.push_back(m);
            }
        if (!paladin)
            return;
        uint8 const sub = group->GetMemberGroup(paladin->GetObjectGuid());
        uint32 moved = 0;
        for (Player* w : warriors)
        {
            if (group->GetMemberGroup(w->GetObjectGuid()) == sub)
                continue;
            Player* out = nullptr;
            for (GroupReference* itr = group->GetFirstMember(); itr && !out; itr = itr->next())
                if (Player* m = itr->getSource())
                    if (m != paladin && group->GetMemberGroup(m->GetObjectGuid()) == sub && !(m->GetClass() == CLASS_WARRIOR && isTank(m)))
                        out = m;
            if (!out)
                break;   // the paladin's group is full of tanks
            group->SwapMembersGroup(w->GetObjectGuid(), out->GetObjectGuid());
            ++moved;
        }
        if (moved)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %u warrior tank(s) moved to %s's group %u for %s", leader->GetName(),
                moved, paladin->GetName(), sub + 1, SuiRaidPlaybook::Name(boss).c_str());
    }

    void WaitForSummon(Player* me, SuiRaidPlaybook::Gossip const& g, uint32 boss)
    {
        if (g.hasStand && me->GetDistance(g.stand[0], g.stand[1], g.stand[2]) > 6.0f)
            me->NearTeleportTo(g.stand[0], g.stand[1], g.stand[2] + 0.5f, me->GetOrientation());
        Regroup(me);
        ArrangeTankAuraGroup(me, boss);   // (SuiTactic::RaidPrepSets, see above)
        PrepareWearSet(me, boss);
        DrinkPrePotions(me, boss);
        // Every paladin holds the playbook's aura for this boss (their own pick is random among seven - 2026-11-10,
        // Ragnaros: Fire Resistance Aura against a fight of fire). The bot keeps whatever pAura says up by itself.
        std::vector<uint32> const auras = SuiRaidPlaybook::PaladinAura(boss);
        if (!auras.empty() && me->GetGroup())
            for (GroupReference* itr = me->GetGroup()->GetFirstMember(); itr; itr = itr->next())
                if (Player* m = itr->getSource())
                    if (m->GetClass() == CLASS_PALADIN)
                        if (AiBotAI* ai = dynamic_cast<AiBotAI*>(m->AI()))
                            for (uint32 id : auras)
                                if (m->HasSpell(id))
                                {
                                    if (SpellEntry const* aura = sSpellMgr.GetSpellEntry(id))
                                        if (ai->m_spells.paladin.pAura != aura)
                                        {
                                            ai->m_spells.paladin.pAura = aura;
                                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s holds %s for %s",
                                                me->GetName(), m->GetName(), aura->SpellName[0].c_str(), SuiRaidPlaybook::Name(boss).c_str());
                                        }
                                    break;
                                }
    }

    bool UseSummonGossip(Player* me, Pilot& pilot)
    {
        if (!me->GetMap()->IsDungeon() || me->IsInCombat())
            return false;
        uint32 const boss = SuiRaidPlaybook::FirstAliveBoss(me->GetMap());
        SuiRaidPlaybook::Gossip g;
        if (!boss || !SuiRaidPlaybook::SummonGossip(boss, g))
            return false;
        uint32 const nowMs = WorldTimer::getMSTime();
        if (Creature* up = me->FindNearestCreature(boss, 150.0f, true))
        {
            // Summoned: the raid waits gathered by the NPC until the boss joins the fight itself (Ragnaros rises immune to
            // players and pulls the whole zone ~105 s after the gossip; 2026-11-10: released at his first selectable tick,
            // the leader wandered off to the runes and found no path back to him).
            if (!up->IsInCombat() && int32(pilot.gossipHoldUntilMs - nowMs) > 0)
            {
                WaitForSummon(me, g, boss);
                return true;
            }
            return false;
        }
        if (int32(pilot.gossipHoldUntilMs - nowMs) > 0)
        {
            if (pilot.gossipTalked)
                WaitForSummon(me, g, boss);   // talked: the summon is on its way
            return true;
        }
        // Already summoned and standing (a wipe leaves it in place): the normal pull takes it from outside its room - never
        // a setup move beside it (2026-11-10, Ragnaros attempt 2: the raid was gathered 17 yd from him, he took it at once).
        if (FindNearPoint(me, boss, g.at[0], g.at[1], 80.0f))
            return false;
        if (me->GetDistance(g.at[0], g.at[1], g.at[2]) > 12.0f)
        {
            Note(pilot, me, "nothing left before %s - going to %s to summon it", SuiRaidPlaybook::Name(boss).c_str(),
                SuiRaidPlaybook::Name(g.npc).c_str());
            me->NearTeleportTo(g.at[0] + 4.0f, g.at[1] + 4.0f, g.at[2] + 0.5f, me->GetOrientation());   // setup move
            pilot.gossipGatherUntilMs = nowMs + 20000;
            return true;
        }
        if (!pilot.gossipGatherUntilMs)
            pilot.gossipGatherUntilMs = nowMs + 20000;   // already beside it: the raid still gathers first
        if (int32(pilot.gossipGatherUntilMs - nowMs) > 0)
        {
            Regroup(me);   // the raid comes along (setup move)
            return true;
        }
        Creature* npc = me->FindNearestCreature(g.npc, 20.0f, true);
        if (!npc || !npc->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_GOSSIP))
        {
            Note(pilot, me, "%s is not here to talk to (%s) - waiting", SuiRaidPlaybook::Name(g.npc).c_str(),
                npc ? "no gossip" : "missing");
            pilot.gossipHoldUntilMs = nowMs + 30000;
            pilot.gossipTalked = false;
            return true;
        }
        me->PrepareGossipMenu(npc, npc->GetDefaultGossipMenuId());
        for (uint32 i = 0; i < g.selects; ++i)
            me->OnGossipSelect(npc, 0);
        me->PlayerTalkClass->CloseGossip();
        Note(pilot, me, "talked to %s (%u options) - %s is being summoned", npc->GetName(), g.selects,
            SuiRaidPlaybook::Name(boss).c_str());
        pilot.gossipHoldUntilMs = nowMs + 3 * 60 * 1000;
        pilot.gossipGatherUntilMs = 0;
        pilot.gossipTalked = true;
        return true;
    }

    // Only the grids around the raid are loaded: a pack 600 yd away does not exist in memory until
    // someone walks near it (2026-09-24: "nothing left to pull" at the entrance with Geddon, Shazzrah,
    // Golemagg and Sulfuron alive). The spawn table says where the rest of the instance stands: the
    // Hostile spawns of this map alive in this instance (not dead, not cleared) within r of a spot, from the static spawn data -
    // true whether or not the spot's grids are loaded. `skipEntry` (the boss himself) is not counted.
    uint32 StaticHostilesNear(Player* me, float x, float y, float z, float r, uint32 skipEntry)
    {
        MapPersistentState* state = me->GetMap()->GetPersistentState();
        FactionTemplateEntry const* mine = me->GetFactionTemplateEntry();
        if (!mine)
            return 0;
        time_t const now = time(nullptr);
        LoadCleared();
        uint32 n = 0;
        for (auto const& pair : sObjectMgr.GetCreatureDataMap())
        {
            CreatureData const& data = pair.second;
            if (data.position.mapId != me->GetMapId())
                continue;
            float const dx = data.position.x - x, dy = data.position.y - y;
            if (dx * dx + dy * dy >= r * r || std::fabs(data.position.z - z) > 20.0f)
                continue;
            uint32 const entry = data.creature_id[0];
            if (entry == skipEntry)
                continue;
            CreatureInfo const* info = sObjectMgr.GetCreatureTemplate(entry);
            if (!info || info->npc_flags || info->type == CREATURE_TYPE_CRITTER)
                continue;
            FactionTemplateEntry const* theirs = sObjectMgr.GetFactionTemplateEntry(info->faction);
            if (!theirs || !theirs->IsHostileTo(*mine))
                continue;
            if (state && state->GetCreatureRespawnTime(pair.first) > now)
                continue;
            if (gCleared.count(std::make_tuple(me->GetMapId(), me->GetInstanceId(), pair.first)))
                continue;
            ++n;
        }
        return n;
    }

    // nearest live, uncleared, hostile spawn that is not deferred is where the raid walks next.
    bool ExploreTarget(Player* me, Pilot& pilot, float& x, float& y, float& z, uint32& entryOut, uint32& guidOut)
    {
        MapPersistentState* state = me->GetMap()->GetPersistentState();
        FactionTemplateEntry const* mine = me->GetFactionTemplateEntry();
        if (!mine)
            return false;
        time_t const now = time(nullptr);
        uint32 const nowMs = WorldTimer::getMSTime();
        LoadCleared();
        std::vector<std::tuple<float, float, float>> const waitingSpots = WaitingBossSpots(me);
        float gx = 0, gy = 0, gz = 0;
        uint32 goalEntry = 0;
        bool const goal = BossGoal(me, gx, gy, gz, &goalEntry);
        float const meToGoal = goal ? me->GetDistance(gx, gy, gz) : 0.0f;
        float best = 1e9f;
        for (auto const& pair : sObjectMgr.GetCreatureDataMap())
        {
            CreatureData const& data = pair.second;
            if (data.position.mapId != me->GetMapId())
                continue;
            uint32 const entry = data.creature_id[0];
            CreatureInfo const* info = sObjectMgr.GetCreatureTemplate(entry);
            if (!info || info->npc_flags || info->type == CREATURE_TYPE_CRITTER)
                continue;
            FactionTemplateEntry const* theirs = sObjectMgr.GetFactionTemplateEntry(info->faction);
            if (!theirs || !theirs->IsHostileTo(*mine))
                continue;
            if (state && state->GetCreatureRespawnTime(pair.first) > now)
                continue;   // dead in this instance
            if (gCleared.count(std::make_tuple(me->GetMapId(), me->GetInstanceId(), pair.first)))
                continue;
            if (pilot.exploreSkip.count(pair.first) && nowMs < pilot.exploreSkip.at(pair.first))
                continue;
            if (pilot.deferEntry.count(entry) && nowMs < pilot.deferEntry.at(entry))
                continue;
            float const px = data.position.x, py = data.position.y, pz = data.position.z;
            bool deferred = false;
            for (auto const& zone : pilot.deferZones)
                if (nowMs < zone.until && std::fabs(pz - zone.z) < 25.0f &&
                    (px - zone.x) * (px - zone.x) + (py - zone.y) * (py - zone.y) < zone.r * zone.r)
                    deferred = true;
            if (deferred)
                continue;
            float const d = me->GetDistance(px, py, pz);
            if (d < 90.0f || d >= best)
                continue;   // close ones are loaded already (and were not pullable)
            bool waiting = false;   // the room of a boss that is not ours yet
            for (auto const& spot : waitingSpots)
                if (std::fabs(pz - std::get<2>(spot)) < 25.0f &&
                    (px - std::get<0>(spot)) * (px - std::get<0>(spot)) + (py - std::get<1>(spot)) * (py - std::get<1>(spot)) < 60.0f * 60.0f)
                    waiting = true;
            if (waiting)
                continue;
            if (goal && std::sqrt((px - gx) * (px - gx) + (py - gy) * (py - gy)) > meToGoal - 15.0f)
                continue;   // not on the way to the next boss
            if (PathLength(me, px, py, pz) < 0.0f)
                continue;
            best = d;
            x = px;
            y = py;
            z = pz;
            entryOut = entry;
            guidOut = pair.first;
        }
        if (best > 1e8f && goal && meToGoal > 30.0f && PathLength(me, gx, gy, gz) >= 0.0f)
        {
            // Nothing left between here and the next boss: walk to the boss.
            x = gx;
            y = gy;
            z = gz;
            entryOut = goalEntry;
            guidOut = 0;
            return true;
        }
        return best < 1e8f;
    }

    void Note(Pilot& pilot, Player* me, char const* fmt, ...)
    {
        char buffer[512];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buffer, sizeof(buffer), fmt, args);
        va_end(args);
        pilot.lastEvent = buffer;
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s  @(%.0f, %.0f)", me->GetName(), buffer,
            me->GetPositionX(), me->GetPositionY());
    }
}

bool SuiAutopilot::Enable(Player* leader, std::string& reply)
{
    if (!leader || !leader->IsInWorld())
    {
        reply = "leader not found in world";
        return false;
    }
    if (!dynamic_cast<AiBotAI*>(leader->AI()))
    {
        reply = "leader must be an AiBot (log it in with .bot add first)";
        return false;
    }
    if (!leader->GetGroup())
    {
        reply = "leader is not in a group";
        return false;
    }
    std::lock_guard<std::recursive_mutex> guard(gLock);
    for (auto const& pair : gPilots)
        if (Player* other = Find(pair.first))
            if (other != leader && other->GetGroup() == leader->GetGroup())
            {
                reply = std::string("group already led by ") + other->GetName();
                return false;
            }
    Pilot& pilot = gPilots[leader->GetObjectGuid()];
    pilot = Pilot();
    pilot.leader = leader->GetObjectGuid();
    {
        std::ifstream in(DeferredPath());
        uint32 map = 0;
        float x = 0, y = 0, z = 0, r = 0;
        uint64 untilUnix = 0;
        uint64 const nowUnix = uint64(time(nullptr));
        while (in >> map >> x >> y >> z >> r >> untilUnix)
            if (map == leader->GetMapId() && untilUnix > nowUnix)
                pilot.deferZones.push_back({x, y, z, r, WorldTimer::getMSTime() + uint32(untilUnix - nowUnix) * 1000});
        std::ifstream entries(DeferredPath() + ".entries");
        uint32 entry = 0;
        while (entries >> entry >> untilUnix)
            if (untilUnix > nowUnix)
                pilot.deferEntry[entry] = WorldTimer::getMSTime() + uint32(untilUnix - nowUnix) * 1000;
    }
    reply = std::string("autopilot on, leader ") + leader->GetName();
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: enabled", leader->GetName());
    return true;
}

// [TACTICS-SCOPE-EXEMPT: safety fix, no tactic] judge ruling 28 (2026-11-27 R5W1 12:44): "off" left the leader on his last
// walk - the raid followed him into a Lava Annihilator and Baron Geddon. Off and pause stop him where he stands (out of combat).
static void SuiStopLeaderWalk(Player* p)
{
    if (p && p->IsInWorld() && p->IsAlive() && !p->IsInCombat())
    {
        p->StopMoving();
        p->GetMotionMaster()->Clear(false, true);
        p->GetMotionMaster()->MoveIdle();
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: stopped where he stands (%.0f, %.0f)", p->GetName(), p->GetPositionX(), p->GetPositionY());
    }
}

void SuiAutopilot::Disable(ObjectGuid leader)
{
    std::lock_guard<std::recursive_mutex> guard(gLock);
    gPilots.erase(leader);
    SuiStopLeaderWalk(Find(leader));
}

void SuiAutopilot::DisableAll()
{
    std::lock_guard<std::recursive_mutex> guard(gLock);
    gPilots.clear();
    SuiRaidTelemetry::Track(nullptr);
}

void SuiAutopilot::SetPaused(ObjectGuid leader, bool paused)
{
    std::lock_guard<std::recursive_mutex> guard(gLock);
    auto it = gPilots.find(leader);
    if (it != gPilots.end())
    {
        it->second.paused = paused;
        if (!paused)
            it->second.wipesByEntry.clear();
        else
            SuiStopLeaderWalk(Find(leader));
    }
}

void SuiAutopilot::SetReview(ObjectGuid leader, bool on)
{
    std::lock_guard<std::recursive_mutex> guard(gLock);
    auto it = gPilots.find(leader);
    if (it != gPilots.end())
        it->second.review = on;
}

bool SuiAutopilot::IsLeader(Player const* player)
{
    if (!player)
        return false;
    std::lock_guard<std::recursive_mutex> guard(gLock);
    return gPilots.count(player->GetObjectGuid()) != 0;
}

Player* SuiAutopilot::LeaderFor(Player const* member)
{
    if (!member || !member->GetGroup())
        return nullptr;
    std::lock_guard<std::recursive_mutex> guard(gLock);
    for (auto const& pair : gPilots)
    {
        Player* leader = Find(pair.first);
        if (leader && leader != member && leader->IsInWorld() &&
            leader->GetGroup() == member->GetGroup())
            return leader;
    }
    return nullptr;
}

void SuiAutopilot::NoteLeaderDeath(Player const* leader)
{
    if (!leader)
        return;
    std::lock_guard<std::recursive_mutex> guard(gLock);
    auto it = gPilots.find(leader->GetObjectGuid());
    if (it == gPilots.end())
        return;
    Pilot& pilot = it->second;
    uint32 const wipes = ++pilot.wipesByEntry[pilot.targetEntry];
    char line[256];
    snprintf(line, sizeof(line), "leader died on entry %u (%u time(s))", pilot.targetEntry, wipes);
    pilot.lastEvent = line;
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s", leader->GetName(), line);
    if (wipes >= kWipesBeforePause)
    {
        // Not beaten yet: the rest of the instance first, this pack (and the boss it belongs to)
        // again in 30 minutes, with whatever the other fights taught the raid.
        uint32 const until = WorldTimer::getMSTime() + 120 * 60 * 1000;
        pilot.deferEntry[pilot.targetEntry] = until;
        {
            std::ofstream entries(DeferredPath() + ".entries", std::ios::app);
            entries << pilot.targetEntry << ' ' << uint64(time(nullptr)) + 120 * 60 << '\n';
        }
        if (Creature* target = leader->GetMap()->GetCreature(pilot.target))
        {
            if (Creature* boss = BossOf(target))
                pilot.deferEntry[boss->GetEntry()] = until;
            // The whole area waits, not only that entry: its neighbours are what killed us too
            // (2026-09-24: Lucifron deferred, the next pick was his room's Core Hounds again).
            pilot.deferZones.push_back({target->GetPositionX(), target->GetPositionY(), target->GetPositionZ(), 80.0f, until});
        }
        pilot.deferZones.push_back({leader->GetPositionX(), leader->GetPositionY(), leader->GetPositionZ(), 60.0f, until});
        // Kept across a server restart (wall clock).
        std::ofstream out(DeferredPath(), std::ios::app);
        uint64 const untilUnix = uint64(time(nullptr)) + 120 * 60;
        for (size_t i = pilot.deferZones.size() >= 2 ? pilot.deferZones.size() - 2 : 0; i < pilot.deferZones.size(); ++i)
            out << leader->GetMapId() << ' ' << pilot.deferZones[i].x << ' ' << pilot.deferZones[i].y << ' '
                << pilot.deferZones[i].z << ' ' << pilot.deferZones[i].r << ' ' << untilUnix << '\n';
        pilot.wipesByEntry[pilot.targetEntry] = 0;
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AUTOPILOT] %s: %u deaths on entry %u - deferred 30 min, clearing elsewhere first",
            leader->GetName(), wipes, pilot.targetEntry);
    }
    // The fight goes on without the leader; its record closes when the raid is out of combat.
    if (pilot.phase != Phase::Fight)
    {
        pilot.phase = Phase::Fight;
        pilot.fightMs = 0;
        ++pilot.fights;
    }
    pilot.leaderDied = true;
    pilot.restMs = 0;   // a wipe starts a full rest: everyone revives, eats and rebuffs
    pilot.target.Clear();
}

namespace
{
    // Raid preparation between pulls - the owner's standing rule (2026-09-10): GM setup
    // restores buffs and role consumables, combat runs on normal rules. Class buffs come only
    // from classes the raid actually brings (a paladin per Greater Blessing), consumables by
    // role. Applied as the consumed item or cast would, and only when missing.
    void Prepare(Player* leader)
    {
        Group* group = leader->GetGroup();
        if (!group)
            return;
        uint32 priests = 0, mages = 0, druids = 0, paladins = 0, dwarfPriests = 0;
        std::vector<Player*> members;
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
        {
            Player* m = itr->getSource();
            if (!m || !m->IsInWorld() || !m->IsAlive() || !m->IsInMap(leader))
                continue;
            members.push_back(m);
            priests += m->GetClass() == CLASS_PRIEST;
            dwarfPriests += m->GetClass() == CLASS_PRIEST && m->GetRace() == RACE_DWARF;
            mages += m->GetClass() == CLASS_MAGE;
            druids += m->GetClass() == CLASS_DRUID;
            paladins += m->GetClass() == CLASS_PALADIN;
        }
        uint32 applied = 0;
        auto give = [&applied](Player* m, uint32 spell)
        {
            if (!m->HasAura(spell))
            {
                m->CastSpell(m, spell, true);
                ++applied;
            }
        };
        uint32 repaired = 0;
        // The quartermaster answers to the group's leader (whoever holds the lead right now).
        Player* quartermaster = sObjectMgr.GetPlayer(group->GetLeaderGuid());
        if (!quartermaster || !quartermaster->IsInWorld())
            quartermaster = leader;
        struct FlushOnExit { Player* l; ~FlushOnExit() { SuiRaidSupply::Flush(l); } } flush{quartermaster};
        for (Player* m : members)
        {
            // Repairs are part of the setup between pulls (2026-09-24: after a day of wipes every
            // weapon was at durability 0 - a broken item counts as unequipped, so rogues and
            // warriors could not use a single ability and fought bare-handed).
            if (m->DurabilityRepairAll(false, 0.0f))
                ++repaired;
            // The quartermaster's owner-editable loadout (ammunition for the leader's ranged pull
            // included): what a raid brings in its bags, topped up between pulls.
            AiBotAI* ai = dynamic_cast<AiBotAI*>(m->AI());
            CombatBotRoles const role = ai ? ai->GetCombatActiveRole() : ROLE_MELEE_DPS;
            // The member's role picks its loadout bucket (1 tank, 3 healer, 4 melee; 0 = by its weapon):
            // with 0 for everyone the healers took the casters' kit and never got their Demonic Runes
            // (2026-11-08, Majordomo: nine healers dry by 14-50 s, runes listed for them, none carried).
            if (!m->IsInCombat())
                SuiRaidSupply::Supply(quartermaster, m, role == ROLE_TANK ? 1u : role == ROLE_HEALER ? 3u :
                    role == ROLE_MELEE_DPS ? 4u : 0u);
            bool const mana = m->GetPowerType() == POWER_MANA;
            bool const tank = role == ROLE_TANK;
            bool const healer = role == ROLE_HEALER;
            bool const physical = !mana || m->GetClass() == CLASS_HUNTER || role == ROLE_MELEE_DPS;

            if (priests) give(m, 21564);                 // Prayer of Fortitude
            if (mages && mana) give(m, 23028);           // Arcane Brilliance
            if (druids) give(m, 21850);                  // Gift of the Wild
            if (paladins >= 1) give(m, 25898);           // Greater Blessing of Kings
            if (paladins >= 2 && !tank) give(m, 25895);  // Greater Blessing of Salvation
            if (paladins >= 3 && physical) give(m, 25916);   // Greater Blessing of Might
            if (paladins >= 4 && mana) give(m, 25918);       // Greater Blessing of Wisdom

            give(m, 17543);                              // Greater Fire Protection
            // [TACTICS-SCOPE-EXEMPT: pre-pull rebuff, every boss] judge ruling 33 (i): R5W1 Magmadar att. 2 - the main tank feared
            // at +17 s, before the first Fear Ward. A raid with a dwarf priest keeps Fear Ward (1.12: dwarf priests) on its tanks.
            if (dwarfPriests && tank) give(m, 6346);     // Fear Ward
            if (tank)
            {
                give(m, 17626);                          // Flask of the Titans
                give(m, 3593);                           // Elixir of Fortitude
                give(m, 11348);                          // Elixir of Superior Defense
                give(m, 25661);                          // Dirge's Kickin' Chimaerok Chops
            }
            else if (healer)
            {
                give(m, 17627);                          // Flask of Distilled Wisdom
                give(m, 24363);                          // Mageblood Potion
                give(m, 18194);                          // Nightfin Soup
            }
            else if (physical)
            {
                give(m, 17538);                          // Elixir of the Mongoose
                give(m, 11405);                          // Elixir of the Giants
                give(m, m->GetClass() == CLASS_WARRIOR ? 24799u : 18192u);   // food
            }
            else
            {
                give(m, 17628);                          // Flask of Supreme Power
                give(m, 17539);                          // Greater Arcane Elixir
                give(m, 18194);                          // Nightfin Soup
            }
        }
        if (applied || repaired)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: raid prep applied %u buff(s)/consumable(s), repaired %u member(s)",
                leader->GetName(), applied, repaired);
    }

    // Between pulls the raid regroups on the leader (owner 2026-09-23: revive and summon between
    // pulls is allowed setup). A member revived at the instance entrance mid-clear used to walk
    // into whatever still stood there, alone, and die again.
    // Lava or slime underfoot (2026-09-25: a Firewalker's camp was planned in lava and the raid
    // was summoned into it).
    bool Molten(Player* me, float x, float y, float z)
    {
        return (me->GetTerrain()->getLiquidStatus(x, y, z + 0.01f, MAP_LIQUID_TYPE_MAGMA | MAP_LIQUID_TYPE_SLIME, nullptr) &
            (LIQUID_MAP_IN_WATER | LIQUID_MAP_UNDER_WATER | LIQUID_MAP_WATER_WALK)) != 0;
    }

    void Regroup(Player* leader)
    {
        Group* group = leader->GetGroup();
        if (!group)
            return;
        uint32 revived = 0, summoned = 0;
        if (Molten(leader, leader->GetPositionX(), leader->GetPositionY(), leader->GetPositionZ()))
            return;   // never onto a leader standing in lava
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
        {
            Player* m = itr->getSource();
            if (!m || m == leader || !m->IsInWorld() || m->IsInCombat() || m->IsBeingTeleported())
                continue;
            float x = leader->GetPositionX(), y = leader->GetPositionY(), z = leader->GetPositionZ();
            if (!m->IsInMap(leader))
            {
                // Left outside (revived at the portal after a restart): brought back in.
                if (!m->IsAlive())
                {
                    m->ResurrectPlayer(1.0f);
                    m->SpawnCorpseBones();
                    ++revived;
                }
                m->TeleportTo(leader->GetMapId(), x, y, z, leader->GetOrientation());
                ++summoned;
                continue;
            }
            if (!m->IsAlive())
            {
                m->ResurrectPlayer(1.0f);
                m->SpawnCorpseBones();
                m->NearTeleportTo(x, y, z, leader->GetOrientation());
                ++revived;
            }
            else if (!m->IsWithinDistInMap(leader, kGatherYards))
            {
                m->NearTeleportTo(x, y, z, leader->GetOrientation());
                ++summoned;
            }
        }
        if (revived || summoned)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: regroup revived %u, summoned %u",
                leader->GetName(), revived, summoned);
    }

    struct Spot { float x, y, z; Creature* who = nullptr; };


    // The ground a patrolling creature walks (its waypoint route, sampled every 5 yd): a fight
    // anywhere near it is visited sooner or later (2026-09-24: Lucifron walks a 130 yd route
    // through the Core Hound packs and joined every hound fight ~25 s in).
    template <typename F>
    void ForEachRoutePoint(Creature* c, F&& visit)
    {
        if (c->GetDefaultMovementType() != WAYPOINT_MOTION_TYPE || !c->HasStaticDBSpawnData())
            return;
        WaypointPath const* path = sWaypointMgr.GetDefaultPath(c->GetEntry(), c->GetDBTableGUIDLow());
        if (!path || path->empty())
            return;
        WaypointNode const* prev = nullptr;
        for (auto const& node : *path)
        {
            WaypointNode const& n = node.second;
            if (prev)
            {
                float const dx = n.x - prev->x, dy = n.y - prev->y;
                float const len = std::sqrt(dx * dx + dy * dy);
                for (float s = 5.0f; s < len; s += 5.0f)
                    visit(prev->x + dx * s / len, prev->y + dy * s / len, prev->z + (n.z - prev->z) * s / len);
            }
            visit(n.x, n.y, n.z);
            prev = &n;
        }
    }

    // How far a spot is from a patrol's walk (its route sampled every 5 yd, same floor).
    float RouteGap(Creature* w, float x, float y, float z)
    {
        float best = 1e9f;
        ForEachRoutePoint(w, [&](float rx, float ry, float rz)
        {
            if (std::fabs(rz - z) < 20.0f)
                best = std::min(best, std::sqrt((rx - x) * (rx - x) + (ry - y) * (ry - y)));
        });
        return best;
    }

    // The raid waits and fights this far from an idle boss's patrol walk: his reach plus the raid's
    // own spread (2026-11-04: after a timed pack fight the raid stood 25 yd off Baron Geddon's walk;
    // he came by, the pack beside his walk joined, wipe).
    float const kBossWalkGap = 50.0f;   // Geddon runs his walk (always-run, ~30 s a loop): no timing keeps him away
    // A camp or a recover spot holds the whole raid, spread 15-25 yd around it: it keeps the walk gap plus that spread (used
    // behind SuiTactic::RouteRunner by SafeCampOnPath, the route camp check and the recover spot - evidence at the route camp check).
    float const kCampBossWalkGap = kBossWalkGap + 25.0f;

    // An idle patrolling boss whose walk passes within r of the spot.
    Creature* PatrolBossWalkNear(Player* me, float x, float y, float z, float r)
    {
        // R4W28 17:20: the recover asked this with the dead leader at the entrance, ~480 yd from the spot - the 320 yd look
        // around him never saw Baron Geddon, the raid was revived on his walk and wiped 5 s later. The look reaches the spot.
        float const look = std::max(320.0f, me->GetDistance(x, y, z) + 200.0f);
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(me, look);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(me, searcher, look);
        for (Creature* b : near)
            if (b->IsAlive() && !b->IsInCombat() && b->IsWorldBoss() && b->IsHostileTo(me) && Patrols(b) &&
                RouteGap(b, x, y, z) < r)
                return b;
        return nullptr;
    }

    // The idle patrolling boss whose walk passes nearest the spot (for the camp log), and that gap; null when none is loaded.
    Creature* NearestBossWalk(Player* me, float x, float y, float z, float& gap)
    {
        float const look = std::max(320.0f, me->GetDistance(x, y, z) + 200.0f);
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(me, look);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(me, searcher, look);
        Creature* best = nullptr;
        gap = 1e9f;
        for (Creature* b : near)
            if (b->IsAlive() && b->IsWorldBoss() && b->IsHostileTo(me) && Patrols(b))
            {
                float const g = RouteGap(b, x, y, z);
                if (g < gap)
                {
                    gap = g;
                    best = b;
                }
            }
        return best;
    }

    // judge ruling 28: may the puller go? Baron Geddon is >= 40 yd from the pull spot and moving away (that distance grew since
    // the last look), and projected along his walk at his run speed for 36 s he stays >= 40 yd from the puller's path
    // (staging -> pull spot, 2 s for the shot, -> camp, at the puller's run speed). gdOut = his distance now, minOut = the
    // projected closest.
    bool KiteWindow(Player* me, Creature* g, float sx, float sy, float px, float py, float cx, float cy, float lastGd,
        float& gdOut, float& minOut)
    {
        std::vector<std::pair<float, float>> w;
        ForEachRoutePoint(g, [&](float x, float y, float) { w.push_back({x, y}); });
        gdOut = g->GetDistance2d(px, py);
        minOut = 0.0f;
        if (w.size() < 3)
            return false;
        size_t i0 = 0;
        float bd = 1e9f;
        for (size_t i = 0; i < w.size(); ++i)
        {
            float const d = std::hypot(w[i].first - g->GetPositionX(), w[i].second - g->GetPositionY());
            if (d < bd)
            {
                bd = d;
                i0 = i;
            }
        }
        float const gs = std::max(1.0f, g->GetSpeed(MOVE_RUN)), ms = std::max(1.0f, me->GetSpeed(MOVE_RUN));
        float gx = g->GetPositionX(), gy = g->GetPositionY();
        size_t ni = (i0 + 1) % w.size();
        float const l1 = std::max(1.0f, std::hypot(px - sx, py - sy)), l2 = std::max(1.0f, std::hypot(cx - px, cy - py));
        float const shot = 2.0f;
        float mn = 1e9f;
        for (int t = 0; t <= 36; ++t)
        {
            float ux, uy;
            float const d = ms * t;
            if (d <= l1)
            {
                ux = sx + (px - sx) * d / l1;
                uy = sy + (py - sy) * d / l1;
            }
            else if (t <= l1 / ms + shot)
            {
                ux = px;
                uy = py;
            }
            else
            {
                float const d2 = std::min(l2, ms * (t - l1 / ms - shot));
                ux = px + (cx - px) * d2 / l2;
                uy = py + (cy - py) * d2 / l2;
            }
            mn = std::min(mn, std::hypot(ux - gx, uy - gy));
            float left = gs;
            for (int guard = 0; left > 0.0f && guard < 64; ++guard)
            {
                float const seg = std::hypot(w[ni].first - gx, w[ni].second - gy);
                if (seg <= left)
                {
                    gx = w[ni].first;
                    gy = w[ni].second;
                    left -= seg;
                    ni = (ni + 1) % w.size();
                }
                else
                {
                    gx += (w[ni].first - gx) * left / seg;
                    gy += (w[ni].second - gy) * left / seg;
                    left = 0.0f;
                }
            }
        }
        minOut = mn;
        return gdOut >= 40.0f && lastGd > 0.0f && gdOut > lastGd + 0.5f && mn >= 40.0f;
    }

    // [TACTICS-SCOPE-EXEMPT: pull correctness, every area] judge ruling 75: a patrol projected along its waypoints (5 yd samples,
    // walked forward from the nearest one at its walk speed) - its closest approach to (tx, ty) within `seconds`.
    float ProjectedClosest(Creature* c, float tx, float ty, float seconds, float fromSeconds = 0.0f)
    {
        std::vector<std::pair<float, float>> w;
        ForEachRoutePoint(c, [&](float x, float y, float) { w.push_back({x, y}); });
        float best = fromSeconds > 0.0f ? 1e9f : std::hypot(c->GetPositionX() - tx, c->GetPositionY() - ty);
        if (w.size() < 3)
            return std::hypot(c->GetPositionX() - tx, c->GetPositionY() - ty);
        size_t i0 = 0;
        float bd = 1e9f;
        for (size_t i = 0; i < w.size(); ++i)
        {
            float const d = std::hypot(w[i].first - c->GetPositionX(), w[i].second - c->GetPositionY());
            if (d < bd)
            {
                bd = d;
                i0 = i;
            }
        }
        float const speed = std::max(1.0f, c->GetSpeed(MOVE_WALK));
        size_t const steps = std::min<size_t>(w.size(), size_t(speed * seconds / 5.0f) + 1);
        size_t const k0 = std::min<size_t>(steps, size_t(speed * fromSeconds / 5.0f));
        for (size_t k = k0; k <= steps; ++k)
        {
            auto const& q = w[(i0 + k) % w.size()];
            best = std::min(best, std::hypot(q.first - tx, q.second - ty));
        }
        return best;
    }

    // judge ruling 100 (A): the walker's projected walk time to the route point nearest (qx, qy), forward along its waypoints
    // (as ProjectedClosest walks it). Used only behind SuiTactic::WalkerFirstTag.
    float WalkerEta(Creature* c, float qx, float qy)
    {
        std::vector<std::pair<float, float>> w;
        ForEachRoutePoint(c, [&](float x, float y, float) { w.push_back({x, y}); });
        if (w.size() < 3)
            return 1e9f;
        size_t i0 = 0, qi = 0;
        float b0 = 1e9f, bq = 1e9f;
        for (size_t i = 0; i < w.size(); ++i)
        {
            float const d0 = std::hypot(w[i].first - c->GetPositionX(), w[i].second - c->GetPositionY());
            float const dq = std::hypot(w[i].first - qx, w[i].second - qy);
            if (d0 < b0)
            {
                b0 = d0;
                i0 = i;
            }
            if (dq < bq)
            {
                bq = dq;
                qi = i;
            }
        }
        float along = 0.0f;
        for (size_t k = i0; k != qi; k = (k + 1) % w.size())
        {
            size_t const n = (k + 1) % w.size();
            along += std::hypot(w[n].first - w[k].first, w[n].second - w[k].second);
        }
        return along / std::max(1.0f, c->GetSpeed(MOVE_WALK));
    }

    // judge ruling 100 (A): the clearances of one tag. The walker runs tag -> shot spot -> camp behind the puller; the puller walks
    // camp -> spot (when going, 7 yd/s) and spot -> camp (the run). margin < 0 = illegal; `by` is the worst body. Only behind
    // SuiTactic::WalkerFirstTag (the planner and the live go/shot checks of the tag-point pull).
    float const kWalkerPackGap = 25.6f;   // judge ruling 100 (A): assist 10 + bodies + 10, between the walker and an idle pack member
    struct WalkerTagCheck { float margin = 1e9f; Creature* by = nullptr; float byDist = 0.0f; char const* why = "-"; };
    void WalkerTagMargins(Player* me, Creature* w, std::list<Creature*> const& near, float qx, float qy, float sx, float sy,
        float cx, float cy, float z, bool going, bool live, WalkerTagCheck& out)
    {
        struct P3 { float x, y, t; };
        auto seg = [](std::vector<P3>& pts, float ax, float ay, float bx, float by, float t0, float speed)
        {
            float const len = std::hypot(bx - ax, by - ay);
            int const n = std::max(1, int(len / 3.0f));
            for (int k = 0; k <= n; ++k)
            {
                float const f = float(k) / float(n);
                pts.push_back({ax + (bx - ax) * f, ay + (by - ay) * f, t0 + len * f / speed});
            }
        };
        std::vector<P3> run, puller;
        float const outS = going ? std::hypot(sx - cx, sy - cy) / 7.0f : 0.0f;
        float const runS = std::hypot(sx - cx, sy - cy) / 7.0f;
        seg(run, qx, qy, sx, sy, 0.0f, 12.0f);
        seg(run, sx, sy, cx, cy, 0.0f, 12.0f);
        if (going)
            seg(puller, cx, cy, sx, sy, 0.0f, 7.0f);
        seg(puller, sx, sy, cx, cy, outS, 7.0f);
        auto worse = [&](float m, Creature* c, float d, char const* why)
        {
            if (m < out.margin)
            {
                out.margin = m;
                out.by = c;
                out.byDist = d;
                out.why = why;
            }
        };
        for (Creature* c : near)
        {
            if (c == w || !c->IsAlive() || c->IsInCombat() || c->IsTotem() || c->GetCreatureType() == CREATURE_TYPE_CRITTER ||
                !c->IsHostileTo(me) || std::fabs(c->GetPositionZ() - z) >= 15.0f)
                continue;
            bool const walks = Patrols(c);
            if (!walks)
            {
                float d = 1e9f;
                for (P3 const& q : run)
                    d = std::min(d, std::hypot(c->GetPositionX() - q.x, c->GetPositionY() - q.y));
                // [TACTICS] 2026-11-29 judge ruling 134 (R5W6 MC n1, one try): the imp room's Surgers 56841/56842/56843 missed the 25.6 yd
                // bar by 0.7-2.0 yd on Flame Imps - assist 15.6 + 8 = 23.6 yd against Flame Imp (11669) members for those three only.
                // Gated by SuiTactic::WalkerFirstTag.
                uint32 const ws = w->GetDBTableGUIDLow();
                bool const impRoom = (ws == 56841 || ws == 56842 || ws == 56843) && c->GetEntry() == 11669 &&
                    SuiTactic::On(me, SuiTactic::WalkerFirstTag, w);
                worse(d - (impRoom ? 23.6f : kWalkerPackGap), c, d, impRoom ? "idle imp to the Surger's run (ruling 134 bar 23.6)" : "idle pack member to the walker's run");
            }
            if (walks && !live)
                continue;
            float const reach = AggroReach(me, c) + 7.0f;
            float d = 1e9f;
            for (P3 const& q : puller)
                d = std::min(d, walks ? ProjectedClosest(c, q.x, q.y, q.t + 3.0f, std::max(0.0f, q.t - 3.0f)) :
                    std::hypot(c->GetPositionX() - q.x, c->GetPositionY() - q.y));
            worse(d - reach, c, d, walks ? "projected patrol to the puller (reach+7)" : "creature to the puller (reach+7)");
            if (walks)
            {
                // judge ruling 90's camp phase: no limit when the camp clears every point of its walk by 60 yd, else the return + 60 s
                float walkGap = 1e9f;
                ForEachRoutePoint(c, [&](float x, float y, float) { walkGap = std::min(walkGap, std::hypot(x - cx, y - cy)); });
                float const tEnd = outS + runS;
                float const pc = walkGap >= 60.0f ? 1e9f : ProjectedClosest(c, cx, cy, tEnd + 60.0f, tEnd);
                worse(pc - 60.0f, c, pc, "patrol to the camp (ruling 90 camp phase)");
            }
        }
    }

    // judge ruling 100 (A): the walk's best tag point for a camp - every route point within 100 yd of the camp on its level, a shot spot
    // 26 yd from it toward the camp (or +-26/52 degrees off), on the ground and in sight; the widest clearance against standing creatures
    // (patrols are checked live at the go and the shot). Only behind SuiTactic::WalkerFirstTag.
    struct WalkerTagPlan { bool legal = false; float qx = 0.0f, qy = 0.0f, qz = 0.0f, sx = 0.0f, sy = 0.0f, sz = 0.0f; WalkerTagCheck chk; uint32 points = 0; };
    void WalkerNear(Player* me, Creature* w, std::list<Creature*>& near)
    {
        float far = 0.0f;
        ForEachRoutePoint(w, [&](float x, float y, float) { far = std::max(far, std::hypot(x - me->GetPositionX(), y - me->GetPositionY())); });
        float const look = std::min(220.0f, far + 60.0f);
        MaNGOS::AnyUnitInObjectRangeCheck check(me, look);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(me, searcher, look);
    }
    WalkerTagPlan PlanWalkerTag(Player* me, Creature* w, float cx, float cy, float cz)
    {
        WalkerTagPlan best;
        best.chk.margin = -1e9f;
        std::list<Creature*> near;
        WalkerNear(me, w, near);
        struct Cand { float m; float qx, qy, qz, sx, sy, sz; WalkerTagCheck chk; };
        std::vector<Cand> cands;
        std::vector<Vector3> route;
        ForEachRoutePoint(w, [&](float x, float y, float z) { route.push_back(Vector3(x, y, z)); });
        for (Vector3 const& q : route)
        {
            float const qc = std::hypot(q.x - cx, q.y - cy);
            if (qc > 100.0f || std::fabs(q.z - cz) > 15.0f)
                continue;
            ++best.points;
            float const base = std::atan2(cy - q.y, cx - q.x);
            for (float off : { 0.0f, 0.45f, -0.45f, 0.9f, -0.9f })
            {
                if (off != 0.0f && qc < 26.0f)
                    continue;
                float const d = off == 0.0f ? std::min(26.0f, qc) : 26.0f;
                float sx = q.x + d * std::cos(base + off), sy = q.y + d * std::sin(base + off), sz = q.z + 2.0f;
                me->UpdateAllowedPositionZ(sx, sy, sz);
                if (std::fabs(sz - q.z) > 8.0f || !me->GetMap()->isInLineOfSight(sx, sy, sz + 2.0f, q.x, q.y, q.z + 2.0f))
                    continue;
                WalkerTagCheck chk;
                WalkerTagMargins(me, w, near, q.x, q.y, sx, sy, cx, cy, q.z, true, false, chk);
                cands.push_back({chk.margin, q.x, q.y, q.z, sx, sy, sz, chk});
            }
        }
        std::sort(cands.begin(), cands.end(), [](Cand const& a, Cand const& b) { return a.m > b.m; });
        for (size_t i = 0; i < cands.size(); ++i)
        {
            Cand const& k = cands[i];
            if (k.m >= 0.0f && i < 12)
            {
                PathInfo path(me);
                path.calculate(Vector3(cx, cy, cz), Vector3(k.sx, k.sy, k.sz), false);
                if (path.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE))
                    continue;
            }
            else if (k.m >= 0.0f)
                continue;
            best.legal = k.m >= 0.0f;
            best.qx = k.qx; best.qy = k.qy; best.qz = k.qz;
            best.sx = k.sx; best.sy = k.sy; best.sz = k.sz;
            best.chk = k.chk;
            return best;
        }
        return best;
    }

    // judge ruling 100 (A): the live check of the tag-point pull (patrols projected over the trip from now)
    void WalkerTagLive(Player* me, Creature* w, Pilot& pilot, bool going, WalkerTagCheck& chk)
    {
        std::list<Creature*> near;
        WalkerNear(me, w, near);
        WalkerTagMargins(me, w, near, pilot.ambushX, pilot.ambushY, pilot.pullX, pilot.pullY, pilot.campX, pilot.campY, pilot.ambushZ,
            going, true, chk);
    }

    // judge ruling 76 fix 1: how far the puller stands outside (reach + add) of the target's group (the target and its pack)
    float GroupReachMargin(Player* me, Creature* target, float add);

    // Idle hostiles that are not the target's own pack, around the target: what a camp, a pull
    // spot or the raid's walk there must keep clear of.
    void ForeignIdle(Player* me, Creature* target, float r, std::vector<Spot>& out)
    {
        // A long patrol counts by its route, wherever it is now: 300 yd out it still walks through
        // the camp (2026-11-05: an Ancient Core Hound 285 yd from its spawn joined a Firelord fight at
        // +18 s; its walk passed 18 yd from the camp, but the hound was outside the 110 yd look).
        float const look = std::max(r, 320.0f);
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(target, look);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(target, searcher, look);
        float const tx = target->GetPositionX(), ty = target->GetPositionY();
        for (Creature* c : near)
        {
            if (c == target || !c->IsAlive() || c->IsInCombat() || c->IsTotem() || c->IsCivilian() ||
                c->GetCreatureType() == CREATURE_TYPE_CRITTER || !c->IsHostileTo(me))
                continue;
            if (c->GetCreatureGroup() && c->GetCreatureGroup() == target->GetCreatureGroup())
                continue;
            bool const inside = target->IsWithinDist(c, r, false);
            if (inside)
                out.push_back({c->GetPositionX(), c->GetPositionY(), c->GetPositionZ(), c});
            ForEachRoutePoint(c, [&](float x, float y, float z)
            {
                if (inside || (x - tx) * (x - tx) + (y - ty) * (y - ty) <= r * r)
                    out.push_back({x, y, z, c});
            });
        }
    }

    // How far c notices me from where it stands, measured between the bodies' centres (aggro radius
    // by level difference, plus both bounding radii) - the pull spot stays outside it.
    float AggroReach(Player* me, Creature* c)
    {
        return c->GetAttackDistance(me) + c->GetObjectBoundingRadius() + me->GetObjectBoundingRadius();
    }

    // How clear of idle packs (other than the boss's own) the playbook's lure spot is: below 45 yd the
    // fight there drags them in (2026-11-04: Baron Geddon met 38 yd from a Firewalker pack - it joined at
    // +4 s); the packs near it go first then, timed around him.
    float LureClearance(Player* me, Creature* boss, float lx, float ly, float lz, Creature** nearestOut,
        float* nxOut, float* nyOut)
    {
        std::vector<Spot> near;
        ForeignIdle(me, boss, boss->GetDistance(lx, ly, lz) + 80.0f, near);
        float best = 1e9f;
        // [TACTICS] 2026-11-20 R4W3 MC Lucifron 100 %: the lure ran with pack A alive (RAID_MAP: its lure is 22 yd from
        // P56634, inside its idle reach) - the hounds were not "idle" at that moment, so this clearance passed, and all
        // five joined at +0 s. Every LIVING Core Hound within 40 yd of his lure counts here, idle, evading or lying down.
        // Gated by SuiTactic::LureNeedsPackDead.
        if (SuiTactic::On(me, SuiTactic::LureNeedsPackDead, boss))
        {
            std::list<Creature*> hounds;
            me->GetCreatureListWithEntryInGrid(hounds, 11671, me->GetDistance2d(lx, ly) + 45.0f);
            for (Creature* h : hounds)
            {
                if (!h->IsAlive())
                    continue;
                float const d = h->GetDistance2d(lx, ly);
                if (d < 40.0f && d < best)
                {
                    best = d;
                    if (nearestOut)
                        *nearestOut = h;
                    if (nxOut)
                        *nxOut = h->GetPositionX();
                    if (nyOut)
                        *nyOut = h->GetPositionY();
                }
            }
        }
        for (Spot const& sp : near)
            if (sp.who && !(sp.who->GetDefaultMovementType() == WAYPOINT_MOTION_TYPE &&
                            sp.x != sp.who->GetPositionX()))   // the creatures, not other walkers' routes
            {
                float const d = std::sqrt((sp.x - lx) * (sp.x - lx) + (sp.y - ly) * (sp.y - ly));
                if (d < best)
                {
                    best = d;
                    if (nearestOut)
                        *nearestOut = sp.who;
                    if (nxOut)
                        *nxOut = sp.x;
                    if (nyOut)
                        *nyOut = sp.y;
                }
            }
        return best;
    }

    float Nearest(std::vector<Spot> const& spots, float x, float y, float z)
    {
        float best = 1e9f;
        for (Spot const& s : spots)
        {
            if (std::fabs(s.z - z) > 25.0f)
                continue;   // another floor
            best = std::min(best, std::sqrt((s.x - x) * (s.x - x) + (s.y - y) * (s.y - y)));
        }
        return best;
    }

    bool Ground(Player* me, float x, float y, float& z)
    {
        float const before = z;
        me->UpdateAllowedPositionZ(x, y, z);
        return std::fabs(z - before) < 12.0f;
    }

    // The side of the pack to pull it from. Every direction around it is tried: a pull spot 28
    // yd out (a ranged pull from beyond its aggro reach, with sight of it) and a camp 50 yd out
    // behind it, both scored by their distance to every OTHER idle pack and by how close the
    // raid's walk to the camp passes other packs and the target. Ordinary raid-leading: pull
    // the edge pack toward open ground, never into the next one.
    // An idle, pullable trash patrol (not a boss, not the target's own group) whose waypoint walk passes within 25 yd of
    // `target`, else null.
    Creature* TrashPatrolPast(Player* me, Creature* target, Pilot& pilot)
    {
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(target, 120.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(target, searcher, 120.0f);
        for (Creature* c : near)
        {
            if (c == target || !c->IsAlive() || c->IsInCombat() || c->IsWorldBoss() || BossOf(c) || !Patrols(c) ||
                !c->IsHostileTo(me) || (c->GetCreatureGroup() && c->GetCreatureGroup() == target->GetCreatureGroup()))
                continue;
            WaypointPath const* path = sWaypointMgr.GetDefaultPath(c->GetEntry(), c->GetDBTableGUIDLow());
            if (!path)
                continue;
            bool past = false;
            WaypointNode const* prev = nullptr;
            for (auto const& node : *path)
            {
                WaypointNode const& n = node.second;
                if (prev)
                {
                    float const dx = n.x - prev->x, dy = n.y - prev->y;
                    float const len = std::max(0.1f, std::sqrt(dx * dx + dy * dy));
                    for (float t = 0.0f; t <= len && !past; t += 5.0f)
                        if (target->GetDistance2d(prev->x + dx * t / len, prev->y + dy * t / len) < 25.0f)
                            past = true;
                }
                prev = &n;
                if (past)
                    break;
            }
            if (past && Pullable(me, c, pilot) &&
                PathLength(me, c->GetPositionX(), c->GetPositionY(), c->GetPositionZ()) >= 0.0f)
                return c;
        }
        return nullptr;
    }

    // [TACTICS-SCOPE-EXEMPT: pull correctness, every pull] judge ruling 101 (1): the straight walk a -> b passes inside reach+3 of a
    // member of target's group (2 yd samples, b included)
    bool WalkCrossesGroupReach(Player* me, Creature* target, float ax, float ay, float bx, float by)
    {
        std::vector<GroupBody> g;
        GroupBodies(target, g);
        float const len = std::hypot(bx - ax, by - ay);
        for (float d = 0.0f; d <= len + 0.01f; d += 2.0f)
        {
            float const f = len > 0.01f ? std::min(1.0f, d / len) : 1.0f;
            if (GroupReachAt(me, g, ax + (bx - ax) * f, ay + (by - ay) * f) < 0.5f)
                return true;
        }
        return GroupReachAt(me, g, bx, by) < 0.5f;
    }

    // [TACTICS-SCOPE-EXEMPT: pull correctness, every routed pull] judge ruling 104 (c) (the rule of spot102.py): a no-spot routed step's
    // pull spot - on the camp -> target line, from the group's largest reach + 3 out to 29 yd, the first point that keeps the group
    // reach+3 (+0.5) away and every other live idle creature reach+7 away, on ground and not on lava. Sight is checked at the shot.
    bool ComputedPullSpot(Player* me, Creature* target, float cx, float cy, float& sx, float& sy, float& sz, Creature*& worstBy,
        float& worstM, char const*& worstWhy)
    {
        std::vector<GroupBody> g;
        GroupBodies(target, g);
        float gmax = 0.0f;
        for (GroupBody const& b : g)
            if (AggroReach(me, b.c) > gmax)
            {
                gmax = AggroReach(me, b.c);
                worstBy = b.c;
            }
        worstM = -1e9f;
        worstWhy = "the group's reach+3 is past 29 yd";
        float const tx = target->GetPositionX(), ty = target->GetPositionY(), tz = target->GetPositionZ();
        float const L = std::hypot(cx - tx, cy - ty);
        if (L < 1.0f)
            return false;
        float const ux = (cx - tx) / L, uy = (cy - ty) / L;
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(target, 120.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(target, searcher, 120.0f);
        std::vector<Creature*> others;
        for (Creature* c : near)
        {
            bool inGroup = false;
            for (GroupBody const& b : g)
                inGroup = inGroup || b.c == c;
            if (!inGroup && c->IsAlive() && !c->IsInCombat() && !c->IsTotem() && c->GetCreatureType() != CREATURE_TYPE_CRITTER &&
                c->IsHostileTo(me) && std::fabs(c->GetPositionZ() - tz) < 15.0f)
                others.push_back(c);
        }
        for (float d = gmax + 3.5f; d <= 29.0f; d += 0.5f)
        {
            float const px = tx + ux * d, py = ty + uy * d;
            Creature* gBy = nullptr;
            float const gm = GroupReachAt(me, g, px, py, &gBy) - 0.5f;
            float om = 1e9f;
            Creature* oBy = nullptr;
            for (Creature* c : others)
            {
                float const m = std::hypot(c->GetPositionX() - px, c->GetPositionY() - py) - (AggroReach(me, c) + 7.0f);
                if (m < om)
                {
                    om = m;
                    oBy = c;
                }
            }
            float const score = std::min(gm, om);
            if (score >= 0.0f)
            {
                float pz = tz;
                if (!Ground(me, px, py, pz) || Molten(me, px, py, pz))
                    continue;
                sx = px; sy = py; sz = pz;
                return true;
            }
            if (score > worstM)
            {
                worstM = score;
                worstBy = gm < om ? gBy : oBy;
                worstWhy = gm < om ? "its group's reach+3" : "another creature's reach+7";
            }
        }
        return false;
    }

    bool PlanPull(Player* me, Creature* target, Pilot& pilot, Vector3 const* at = nullptr)
    {
        std::vector<Spot> foreign;
        if (at)
        {
            // Around the ambush point: what stands near it, and the target's own walk away from
            // it (the leader and the camp stay off the route it comes along).
            std::vector<Spot> wide;
            ForeignIdle(me, target, target->GetDistance(at->x, at->y, at->z) + 110.0f, wide);
            for (Spot const& s : wide)
                if ((s.x - at->x) * (s.x - at->x) + (s.y - at->y) * (s.y - at->y) <= 110.0f * 110.0f)
                    foreign.push_back(s);
            ForEachRoutePoint(target, [&](float x, float y, float z)
            {
                if ((x - at->x) * (x - at->x) + (y - at->y) * (y - at->y) > 25.0f * 25.0f)
                    foreign.push_back({x, y, z, nullptr});
            });
        }
        else
            ForeignIdle(me, target, 110.0f, foreign);
        // A pull timed around a patrolling boss: the stretch of his walk beside this pack is empty when
        // the pull goes (the timing sees to it); the rest of his walk still keeps the camp away.
        if (!pilot.timedBy.IsEmpty())
            foreign.erase(std::remove_if(foreign.begin(), foreign.end(), [&](Spot const& s)
            {
                return s.who && s.who->GetObjectGuid() == pilot.timedBy &&
                    (s.x - target->GetPositionX()) * (s.x - target->GetPositionX()) +
                    (s.y - target->GetPositionY()) * (s.y - target->GetPositionY()) < 25.0f * 25.0f;
            }), foreign.end());
        {
            // The leader's side too: the raid's walk to the camp starts here.
            std::list<Creature*> near;
            MaNGOS::AnyUnitInObjectRangeCheck check(me, 110.0f);
            MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
            Cell::VisitGridObjects(me, searcher, 110.0f);
            for (Creature* c : near)
            {
                if (c == target || !c->IsAlive() || c->IsInCombat() || c->IsTotem() || c->IsCivilian() ||
                    c->GetCreatureType() == CREATURE_TYPE_CRITTER || !c->IsHostileTo(me) ||
                    (at ? c->GetDistance(at->x, at->y, at->z) < 110.0f : target->IsWithinDist(c, 110.0f, false)))
                    continue;   // already counted from the target's side
                if (c->GetCreatureGroup() && c->GetCreatureGroup() == target->GetCreatureGroup())
                    continue;
                foreign.push_back({c->GetPositionX(), c->GetPositionY(), c->GetPositionZ(), c});
                ForEachRoutePoint(c, [&](float x, float y, float z) { foreign.push_back({x, y, z, c}); });
            }
        }
        float const tx = at ? at->x : target->GetPositionX(), ty = at ? at->y : target->GetPositionY(),
            tz = at ? at->z : target->GetPositionZ();
        // A pull timed around a patrolling boss camps off his walk: the fight is still on when he
        // comes back by (2026-11-04: camps 25 yd from Baron Geddon's walk, he joined twice).
        Creature* walker = (!at && !pilot.timedBy.IsEmpty()) ? me->GetMap()->GetCreature(pilot.timedBy) : nullptr;
        if (walker && (walker == target || !walker->IsAlive()))
            walker = nullptr;
        // Any pack beside such a walk is timed around him the same way, however it was picked (2026-11-04:
        // a pack reached by a "passing" hop got a camp 26 yd off Geddon's walk; he walked into it).
        if (!at && !walker)
            if (Creature* boss = PatrolBossWalkNear(me, target->GetPositionX(), target->GetPositionY(), target->GetPositionZ(), 45.0f))
                if (boss != target && !SamePack(boss, target))
                {
                    walker = boss;
                    pilot.timedBy = boss->GetObjectGuid();
                    pilot.timedWaitMs = 0;
                    pilot.timedClearTicks = 0;
                    foreign.erase(std::remove_if(foreign.begin(), foreign.end(), [&](Spot const& sp)
                    {
                        return sp.who == boss && (sp.x - tx) * (sp.x - tx) + (sp.y - ty) * (sp.y - ty) < 25.0f * 25.0f;
                    }), foreign.end());
                }
        float bestScore = 1e9f, bestDp = 0, bestDc = 0, bestDr = 0;
        Spot bestP{}, bestC{};
        // The target's own pack: the pull spot stays out of every member's reach, not only the
        // target's (2026-09-25: a pack member 10 yd nearer woke on the leader standing at the spot
        // and the leader died running the pack back to the camp).
        std::vector<Spot> pack;
        if (!at)
        {
            pack.push_back({target->GetPositionX(), target->GetPositionY(), target->GetPositionZ(), target});
            if (CreatureGroup* g = target->GetCreatureGroup())
                for (auto const& m : g->GetMembers())
                    if (Creature* c = me->GetMap()->GetCreature(m.first))
                        if (c != target && c->IsAlive())
                            pack.push_back({c->GetPositionX(), c->GetPositionY(), c->GetPositionZ(), c});
        }
        // Why directions were refused (logged when no plan comes out), and a second, looser pass
        // before giving up: an unplanned pull camps where the leader happens to stand (2026-11-03:
        // 25 yd from a Firelord pair, 35 yd from the next pair - both joined, wipe).
        uint32 refused[11] = {};
        bool relaxed = false;
        for (int pass = 0; pass < 2 && bestScore > 1e8f; ++pass)
        for (int i = 0; i < 24; ++i)
        {
            relaxed = pass == 1;
            float const zTol = relaxed ? 8.0f : 4.0f, backMax = relaxed ? 70.0f : 45.0f, pastMin = relaxed ? 20.0f : 24.0f;
            float const campR = relaxed ? 58.0f : 50.0f;
            float const a = i * float(M_PI) / 12.0f, cx = std::cos(a), cy = std::sin(a);
            Spot P{tx + 28.0f * cx, ty + 28.0f * cy, tz}, C{tx + campR * cx, ty + campR * cy, tz};
            if (!Ground(me, P.x, P.y, P.z) || !Ground(me, C.x, C.y, C.z) ||
                Molten(me, P.x, P.y, P.z) || Molten(me, C.x, C.y, C.z))
            {
                ++refused[0];
                continue;
            }
            if (!pack.empty() && Nearest(pack, P.x, P.y, P.z) < 26.0f)
            {
                ++refused[1];
                continue;
            }
            // [TACTICS-SCOPE-EXEMPT: pull correctness, every pull] judge ruling 101 (1): the spot stays outside reach+3 of every member of
            // a stationary group and so does the straight walk to it from the camp; inside, it slides toward the camp (shot range, 29 yd
            // at most), else this side is refused (R5W5 20:41 s13: the spot lay 8 yd past the Firelord from the camp). Gated by
            // SuiTactic::WalkOutReach (judge ruling 106: off = fallback (d))
            if (!at && !Patrols(target) && SuiTactic::On(me, SuiTactic::WalkOutReach))
            {
                float const rx = C.x - P.x, ry = C.y - P.y, rl = std::max(0.1f, std::hypot(rx, ry));
                bool ok = false;
                for (float sl = 0.0f; sl <= 8.0f && !ok; sl += 1.0f)
                {
                    Spot Q{P.x + rx / rl * sl, P.y + ry / rl * sl, P.z};
                    if (std::hypot(Q.x - tx, Q.y - ty) - target->GetObjectBoundingRadius() - me->GetObjectBoundingRadius() > 29.0f)
                        break;
                    if (sl > 0.0f && (!Ground(me, Q.x, Q.y, Q.z) || Molten(me, Q.x, Q.y, Q.z)))
                        continue;
                    if (!WalkCrossesGroupReach(me, target, C.x, C.y, Q.x, Q.y))
                    {
                        P = Q;
                        ok = true;
                    }
                }
                if (!ok)
                {
                    ++refused[1];
                    continue;
                }
            }
            // ...and out of every other idle creature's own reach: a big one notices from farther
            // than 26 yd (2026-11-05: a Lava Annihilator 27 yd from the pull spot woke on the leader
            // and joined the Firelord pull - wipe). A walker is met at its ambush point instead, planned
            // from there (2026-11-05: around Lucifron's spot 40 of 48 spots fell inside a hound's reach,
            // the fallback camp stood 6 yd from a pack - all dead).
            if (!at && !Patrols(target))
            {
                bool seen = false;
                for (Spot const& s : foreign)
                    if (s.who && s.x == s.who->GetPositionX() && s.y == s.who->GetPositionY() &&
                        std::fabs(s.z - P.z) < 25.0f &&
                        (s.x - P.x) * (s.x - P.x) + (s.y - P.y) * (s.y - P.y) <
                            (AggroReach(me, s.who) + 3.0f) * (AggroReach(me, s.who) + 3.0f))
                    {
                        seen = true;
                        break;
                    }
                if (seen)
                {
                    ++refused[1];
                    continue;
                }
            }
            if (walker && RouteGap(walker, C.x, C.y, C.z) < kBossWalkGap)
            {
                ++refused[9];
                continue;
            }
            if (at ? !me->GetMap()->isInLineOfSight(tx, ty, tz + 2.0f, P.x, P.y, P.z + 2.0f)
                   : !target->IsWithinLOS(P.x, P.y, P.z + 2.0f))
            {
                ++refused[2];
                continue;
            }
            // The camp sees the pull spot, on its level: the fight comes to the spot and the healers
            // heal it from the camp (2026-09-25: a camp on the ramp below Majordomo's platform left
            // every healer without sight of the tanks above).
            if (std::fabs(C.z - P.z) > zTol || !me->GetMap()->isInLineOfSight(C.x, C.y, C.z + 2.0f, P.x, P.y, P.z + 2.0f))
            {
                ++refused[3];
                continue;
            }
            PathInfo toCamp(me);
            toCamp.calculate(C.x, C.y, C.z, false);
            if (toCamp.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE))
            {
                ++refused[4];
                continue;
            }
            PathInfo pullToCamp(me);
            pullToCamp.calculate(Vector3(P.x, P.y, P.z), Vector3(C.x, C.y, C.z), false);
            if (pullToCamp.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE))
            {
                ++refused[5];
                continue;
            }
            // ...and the pack itself must be able to walk to the camp: a camp the creatures cannot
            // path to makes them evade after 24 s "target unreachable", and a linked pack resets
            // with its boss (2026-09-25: Sulfuron's priests, twice, their tank 0.8 yd away).
            if (!at)
            {
                PathInfo theirs(target);
                theirs.calculate(C.x, C.y, C.z, false);
                if (theirs.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE))
                {
                    ++refused[6];
                    continue;
                }
            }
            float back = 0.0f;
            PointsArray const& bp = pullToCamp.getPath();
            for (size_t k = 1; k < bp.size(); ++k)
                back += (bp[k] - bp[k - 1]).length();
            if (back > backMax)
            {
                ++refused[7];
                continue;   // the run back must be short and direct
            }
            // The raid's walk to the camp: sampled every 4 yd, its closest pass by another pack
            // and by the target itself (walking the raid past the pack pulls it early).
            float route = 1e9f, walk = 0.0f, pastTarget = 1e9f;
            PointsArray const& rp = toCamp.getPath();
            for (size_t k = 1; k < rp.size(); ++k)
            {
                Vector3 const seg = rp[k] - rp[k - 1];
                float const len = seg.length();
                walk += len;
                for (float s = 0.0f; s <= len; s += 4.0f)
                {
                    Vector3 const q = rp[k - 1] + seg * (len > 0.0f ? s / len : 0.0f);
                    route = std::min(route, Nearest(foreign, q.x, q.y, q.z));
                    float const dt = std::sqrt((q.x - tx) * (q.x - tx) + (q.y - ty) * (q.y - ty));
                    if (std::fabs(q.z - tz) < 25.0f)
                    {
                        route = std::min(route, dt + 5.0f);   // the target's own reach, slightly relaxed
                        pastTarget = std::min(pastTarget, dt);
                    }
                    if (!pack.empty())
                        pastTarget = std::min(pastTarget, Nearest(pack, q.x, q.y, q.z));
                }
            }
            // A walk to the camp that passes inside the target's own reach is not a way round it
            // (2026-09-25: twice the leader walked 17 yd past a Firelord and died alone).
            if (pastTarget < pastMin)
            {
                ++refused[8];
                continue;
            }
            float const dP = Nearest(foreign, P.x, P.y, P.z), dC = Nearest(foreign, C.x, C.y, C.z);
            float const score = walk * 0.2f + 10.0f * std::max(0.0f, 32.0f - dP) +
                10.0f * std::max(0.0f, 48.0f - dC) + 10.0f * std::max(0.0f, 30.0f - route);
            if (score < bestScore)
            {
                bestScore = score;
                bestP = P;
                bestC = C;
                bestDp = dP;
                bestDc = dC;
                bestDr = route;
            }
        }
        // Corridor plan: no ring around the pack fits (MC's passages are narrow), so the pull goes
        // back the way the raid came - the pack's own path to the last clear spot. The pull spot is
        // the first point on it out of the pack's reach and in its sight, the camp the first point
        // 45 yd out that sees the pull spot (or the clear spot itself).
        bool corridor = false;
        if (bestScore > 1e8f && !at && pilot.hasSafe)
        {
            PathInfo back(target);
            back.calculate(pilot.safeX, pilot.safeY, pilot.safeZ, false);
            if (!(back.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE)))
            {
                std::vector<Vector3> samples;
                PointsArray const& bp = back.getPath();
                for (size_t k = 1; k < bp.size(); ++k)
                {
                    Vector3 const seg = bp[k] - bp[k - 1];
                    float const len = seg.length();
                    for (float d = 0.0f; d < len; d += 2.0f)
                        samples.push_back(bp[k - 1] + seg * (len > 0.0f ? d / len : 0.0f));
                }
                if (!bp.empty())
                    samples.push_back(bp[bp.size() - 1]);
                int iP = -1, iC = -1;
                for (size_t k = 0; k < samples.size(); ++k)
                {
                    Vector3 const& q = samples[k];
                    float const dt = std::sqrt((q.x - tx) * (q.x - tx) + (q.y - ty) * (q.y - ty));
                    if (iP < 0)
                    {
                        if (dt >= 28.0f && (pack.empty() || Nearest(pack, q.x, q.y, q.z) >= 26.0f) &&
                            target->IsWithinLOS(q.x, q.y, q.z + 2.0f) && !Molten(me, q.x, q.y, q.z))
                            iP = int(k);
                        continue;
                    }
                    Vector3 const& P = samples[iP];
                    if (((dt >= 45.0f && (!walker || RouteGap(walker, q.x, q.y, q.z) >= kBossWalkGap)) || k + 1 == samples.size()) &&
                        std::fabs(q.z - P.z) <= 8.0f && !Molten(me, q.x, q.y, q.z) &&
                        me->GetMap()->isInLineOfSight(q.x, q.y, q.z + 2.0f, P.x, P.y, P.z + 2.0f))
                    {
                        iC = int(k);
                        break;
                    }
                }
                if (iP >= 0 && iC >= 0)
                {
                    Vector3 const& P = samples[iP];
                    Vector3 const& C = samples[iC];
                    bestP = {P.x, P.y, P.z, nullptr};
                    bestC = {C.x, C.y, C.z, nullptr};
                    bestDp = Nearest(foreign, P.x, P.y, P.z);
                    bestDc = Nearest(foreign, C.x, C.y, C.z);
                    bestDr = std::min(bestDp, bestDc);
                    bestScore = 0.0f;
                    corridor = true;
                }
            }
        }
        // [TACTICS] 2026-11-19 R4W1 MC 16:50: the corridor plan for a Lava Surger walking through the imp room took a pull
        // spot 1 yd and a camp 13 yd from idle packs - at the pull spot the Surger and two imp packs engaged together,
        // 40/40 in 78 s. A corridor plan needs both spots 20 yd clear of idle packs; otherwise there is no plan and the
        // patrol is skipped like any unambushable one (SuiTactic::CorridorClearOfPacks).
        if (corridor && (bestDp < 20.0f || bestDc < 20.0f) && SuiTactic::On(me, SuiTactic::CorridorClearOfPacks, target))
        {
            Note(pilot, me, "corridor plan for %s refused: pull spot %.0f yd and camp %.0f yd from idle packs (20 needed)",
                target->GetName(), std::min(bestDp, 999.0f), std::min(bestDc, 999.0f));
            pilot.corridorRefusedMs = WorldTimer::getMSTime();
            pilot.noPlanMs = pilot.corridorRefusedMs;
            corridor = false;
            bestScore = 1e9f;
        }
        if (bestScore > 1e8f)
        {
            // (R4W3 MC 10:36: no ring plan and no corridor for a Lava Surger crossing the imp room - the leader walked on
            // toward it and the imps woke, 40/40. Any failed plan for a patrol waits at the clear spot like a refused
            // corridor - SuiTactic::CorridorClearOfPacks, the wait below "crowdedButClear")
            if (Patrols(target) && SuiTactic::On(me, SuiTactic::CorridorClearOfPacks, target))
                pilot.corridorRefusedMs = WorldTimer::getMSTime();
            pilot.noPlanMs = WorldTimer::getMSTime();
            Note(pilot, me, "no plan for %s: refused ground/lava %u, pack reach %u, no sight %u, camp level/sight %u, no path to camp %u, pull-to-camp %u, pack-to-camp %u, run back long %u, walk past it %u, camp on %s's walk %u",
                target->GetName(), refused[0], refused[1], refused[2], refused[3], refused[4], refused[5], refused[6], refused[7], refused[8],
                walker ? walker->GetName() : "a boss", refused[9]);
            return false;
        }
        pilot.planned = true;
        pilot.planFresh = true;
        pilot.pullX = bestP.x; pilot.pullY = bestP.y; pilot.pullZ = bestP.z;
        pilot.campX = bestC.x; pilot.campY = bestC.y; pilot.campZ = bestC.z;
        // A timed pull: the tanks take the pack at the camp and the raid waits 16 yd to its side, on
        // the side away from the walk (2026-11-04: the whole raid stood at the camp; the four elites
        // the leader brought back ran into it - 16 dead in 5 s to Cone of Fire and Fire Blossom).
        pilot.hasRear = false;
        if (walker)
        {
            float dx = bestC.x - bestP.x, dy = bestC.y - bestP.y;
            float const len = std::sqrt(dx * dx + dy * dy);
            if (len > 1.0f)
            {
                dx /= len;
                dy /= len;
                float bestGap = -1.0f;
                struct D2 { float x, y; };
                D2 const dirs[3] = { {-dy, dx}, {dy, -dx}, {dx, dy} };   // either side, then behind
                // judge ruling 35 (5): for a camp under 75 yd from the walk the raid waits for the window at a rear spot 75 yd
                // or more off it - the search widens 16 -> 24 -> 32 yd only while the best gap falls short
                for (float rr : {16.0f, 24.0f, 32.0f})
                {
                if (rr > 16.0f && (bestGap >= kCampBossWalkGap || RouteGap(walker, bestC.x, bestC.y, bestC.z) >= kCampBossWalkGap))
                    break;
                for (D2 const& d : dirs)
                {
                    float rx = bestC.x + rr * d.x, ry = bestC.y + rr * d.y, rz = bestC.z;
                    if (!Ground(me, rx, ry, rz) || Molten(me, rx, ry, rz) || std::fabs(rz - bestC.z) > 5.0f ||
                        !me->GetMap()->isInLineOfSight(rx, ry, rz + 2.0f, bestC.x, bestC.y, bestC.z + 2.0f))
                        continue;
                    // ...it also sees where the pack meets the leader on his run back (8 yd out from
                    // the camp toward the pull spot), and the camp is a short walk from it on the
                    // navmesh (2026-11-07: a rear spot in a hollow 4 yd below a camp in Lucifron's
                    // room had no way out - ten healers and eight melee stood there 113 s without
                    // sight of the fight 9 yd from the camp; the tanks died with 0 healing).
                    {
                        float const mx = bestC.x - 8.0f * dx, my = bestC.y - 8.0f * dy;
                        float mz = bestC.z;
                        me->UpdateAllowedPositionZ(mx, my, mz);
                        if (!me->GetMap()->isInLineOfSight(rx, ry, rz + 2.0f, mx, my, mz + 2.0f))
                            continue;
                        PathInfo walk(me);
                        walk.calculate(Vector3(rx, ry, rz), Vector3(bestC.x, bestC.y, bestC.z), false);
                        if (walk.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE))
                            continue;
                        PointsArray const& pts = walk.getPath();
                        float len = 0.0f;
                        for (size_t k = 1; k < pts.size(); ++k)
                            len += (pts[k] - pts[k - 1]).length();
                        if (pts.empty() || len > rr * 1.5f + 5.0f)
                            continue;
                    }
                    float const gap = RouteGap(walker, rx, ry, rz);
                    if (gap > bestGap && Nearest(foreign, rx, ry, rz) >= 30.0f)
                    {
                        bestGap = gap;
                        pilot.hasRear = true;
                        pilot.rearX = rx; pilot.rearY = ry; pilot.rearZ = rz;
                    }
                }
                }
            }
        }
        // [TACTICS-SCOPE-EXEMPT: camp correctness, every patrolling boss] judge ruling 34 (2026-11-27): the planner's camp goes
        // through the walk check like every other camp - under 75 yd from an idle patrolling boss's walk is refused, except a pull
        // timed around that boss (50 yd: the measured practice, R5W1 12:30 P91277 and the drill's P91261, 0 dead). Logged.
        {
            float wgap = 0.0f;
            Creature* wb = NearestBossWalk(me, bestC.x, bestC.y, bestC.z, wgap);
            if (wb && wb != target && !wb->IsInCombat())
            {
                bool const timedByHim = !pilot.timedBy.IsEmpty() && pilot.timedBy == wb->GetObjectGuid() && !TimedCampsSuspended();
                float const need = timedByHim ? 50.0f : kCampBossWalkGap;
                pilot.timedCampGap = 999.0f;
                // judge ruling 35 (5): a timed camp needs a rear spot 75 yd or more off his walk for the wait
                if (wgap >= need && wgap < kCampBossWalkGap &&
                    (!pilot.hasRear || RouteGap(wb, pilot.rearX, pilot.rearY, pilot.rearZ) < kCampBossWalkGap))
                {
                    Note(pilot, me, "plan for %s: timed camp (%.0f, %.0f) %.0f yd from the walk of %s but no rear spot 75 yd off it - refused (ruling 35)",
                        target->GetName(), bestC.x, bestC.y, wgap, wb->GetName());
                    return false;
                }
                if (wgap >= need && wgap < kCampBossWalkGap)
                    pilot.timedCampGap = wgap;
                if (wgap < need)
                {
                    Note(pilot, me, "plan for %s: camp (%.0f, %.0f) %.0f yd from the walk of %s - under %.0f yd%s, refused (ruling 34)",
                        target->GetName(), bestC.x, bestC.y, wgap, wb->GetName(), need, timedByHim ? " for a timed pull" : "");
                    return false;
                }
                Note(pilot, me, "plan for %s: camp (%.0f, %.0f) %.0f yd from the walk of %s%s", target->GetName(), bestC.x, bestC.y, wgap,
                    wb->GetName(), timedByHim ? " (timed camp)" : "");
            }
        }
        pilot.planTX = tx; pilot.planTY = ty;
        pilot.planDp = bestDp; pilot.planDc = bestDc; pilot.planRoute = bestDr;
        pilot.crowder.Clear();
        float crowdD = 1e9f;
        for (Spot const& s : foreign)
        {
            float const d = std::sqrt((s.x - bestC.x) * (s.x - bestC.x) + (s.y - bestC.y) * (s.y - bestC.y));
            if (s.who && d < crowdD)
            {
                crowdD = d;
                pilot.crowder = s.who->GetObjectGuid();
            }
        }
        if (pilot.crowdWaitMs == 0)
            Note(pilot, me, "plan for %s%s: pull spot clear of other packs by %.0f yd, camp by %.0f yd, route by %.0f yd",
            target->GetName(), corridor ? " (corridor back to the clear spot)" : relaxed ? " (relaxed)" : "", std::min(bestDp, 999.0f), std::min(bestDc, 999.0f), std::min(bestDr, 999.0f));
        return true;
    }

    // [AMBUSH] The point of a patrol's walk farthest from every idle pack and every other patrol's
    // route: where it is pulled (2026-09-25: Baron Geddon's walk passes six packs; pulled where he
    // happened to be, he dragged a Firewalker pack in every time).
    bool AmbushPoint(Player* me, Creature* target, float& qx, float& qy, float& qz, float& clearance)
    {
        if (!Patrols(target))
            return false;
        std::vector<Spot> foreign;
        ForeignIdle(me, target, 320.0f, foreign);
        // [TACTICS] 2026-11-20 R4W4 MC 17:43-19:01: Garr's two Ancient Core Hounds R56855 and R56857 walk lines that cross
        // (R56855 point 8 is 6 yd from R56857 point 4). Each one's whole walk counted as an idle pack in the other's ambush,
        // so neither ambush ever reached patrol-ambush-clear's 35 yd (20 / 25 yd); both were skipped, RoomTrash took them
        // back for Garr, and the raid re-chose them ~4400 times in 78 min (R4W3: a similar ACH loop, 30 min). Another LONE trash patrol counts
        // where it stands now, not along its walk; real packs and bosses still count as before. Gated by
        // SuiTactic::PatrolWalksOverlap.
        float withWalks = -1.0f;
        bool const overlapRule = !target->IsWorldBoss() && SuiTactic::On(me, SuiTactic::PatrolWalksOverlap, target);
        if (overlapRule)
        {
            ForEachRoutePoint(target, [&](float x, float y, float z) { withWalks = std::max(withWalks, Nearest(foreign, x, y, z)); });
            auto loneWalker = [target](Creature const* c)
            {
                return c && c != target && !c->IsWorldBoss() && !c->GetCreatureGroup() && Patrols(c);
            };
            std::vector<Creature*> walkers;
            foreign.erase(std::remove_if(foreign.begin(), foreign.end(), [&](Spot const& s)
            {
                if (!loneWalker(s.who))
                    return false;
                if (std::find(walkers.begin(), walkers.end(), s.who) == walkers.end())
                    walkers.push_back(s.who);
                return true;
            }), foreign.end());
            for (Creature* w : walkers)
                foreign.push_back({ w->GetPositionX(), w->GetPositionY(), w->GetPositionZ(), w });
        }
        float best = -1.0f;
        ForEachRoutePoint(target, [&](float x, float y, float z)
        {
            float const d = Nearest(foreign, x, y, z);
            if (d > best + 0.5f)
            {
                best = d;
                qx = x;
                qy = y;
                qz = z;
            }
        });
        clearance = best;
        if (overlapRule && best > withWalks + 0.5f)
        {
            static std::unordered_map<uint32, uint32> lastNote;   // spawn guid -> ms
            uint32 const nowMs = WorldTimer::getMSTime();
            uint32& last = lastNote[target->GetDBTableGUIDLow()];
            if (!last || nowMs - last > 60 * 1000)
            {
                last = nowMs;
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s (spawn %u) ambush counts other lone patrols where they stand: clearance %.0f yd (with their walks %.0f yd) at (%.0f, %.0f)",
                    me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), best, withWalks, qx, qy);
            }
        }
        return best >= 0.0f;
    }

    // A ranged pull with whatever the leader carries in the ranged slot (a player's "shoot the
    // pack"); zero when it has nothing to shoot with.
    uint32 RangedPullSpell(Player* me)
    {
        Item* ranged = me->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED);
        if (!ranged || ranged->IsBroken())
            return 0;
        uint32 spell = 0;
        switch (ranged->GetProto()->SubClass)
        {
            case ITEM_SUBCLASS_WEAPON_BOW: spell = 2480; break;
            case ITEM_SUBCLASS_WEAPON_GUN: spell = 7918; break;
            case ITEM_SUBCLASS_WEAPON_CROSSBOW: spell = 7919; break;
            case ITEM_SUBCLASS_WEAPON_THROWN: spell = 2764; break;
            case ITEM_SUBCLASS_WEAPON_WAND: spell = 5019; break;
            default: return 0;
        }
        return me->HasSpell(spell) ? spell : 0;
    }

    // Cleared spawns that came back within reach are executed: no fight, no loot (the kill is the
    // creature's own). Returns how many.
    uint32 ExecuteRespawns(Player* me, Pilot& pilot, float range)
    {
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(me, range);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(me, searcher, range);
        uint32 executed = 0;
        for (Creature* c : near)
        {
            if (!c->IsAlive() || c->IsInCombat() || !c->IsHostileTo(me) || c->IsWorldBoss() || !IsCleared(c))
                continue;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: respawned %s (entry %u, spawn %u) executed - already cleared",
                me->GetName(), c->GetName(), c->GetEntry(), c->GetDBTableGUIDLow());
            c->DealDamage(c, c->GetHealth(), nullptr, DIRECT_DAMAGE, SPELL_SCHOOL_MASK_NORMAL, nullptr, false);
            ++executed;
        }
        return executed;
    }

    // judge ruling 129 (1), defined below (gated inside: SuiTactic::WalkClearOfPacks): 0 the walk passes, 1 re-routed (tx/ty/tz is
    // the via point), 2 refused - the act (pull next / restore) is taken, 3 refused, no pull allowed here - stay.
    int WalkGuard(Player* me, Pilot& pilot, Creature* target, std::vector<uint32> const* own, float& tx, float& ty, float& tz,
        char const* what, bool allowPull);

    // Rest and wait where nothing idle is within reach; false when already there (or no such
    // spot is known yet).
    bool MoveToSafe(Player* me, Pilot& pilot)
    {
        if (!pilot.hasSafe || (IdleNeighbours(me, me, nullptr, 40.0f) == 0 &&
            !PatrolBossWalkNear(me, me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), kBossWalkGap)))
            return false;
        if (me->GetDistance(pilot.safeX, pilot.safeY, pilot.safeZ) <= 4.0f)
            return false;
        if (!me->IsMoving())
        {
            // The clear spot is only where it was clear; the walk back to it must be too (2026-11-07:
            // stepping off Baron Geddon's walk, the way back ran past a Firelord - it took the leader
            // at 0 yd, Geddon and a Firewalker pack joined, 39 dead).
            PathInfo path(me);
            path.calculate(pilot.safeX, pilot.safeY, pilot.safeZ, false);
            PointsArray const& pts = path.getPath();
            float const look = std::min(150.0f, me->GetDistance(pilot.safeX, pilot.safeY, pilot.safeZ) + 30.0f);
            std::list<Creature*> near;
            MaNGOS::AnyUnitInObjectRangeCheck check(me, look);
            MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
            Cell::VisitGridObjects(me, searcher, look);
            Creature* blocker = nullptr;
            for (Creature* c : near)
            {
                if (!c->IsAlive() || c->IsInCombat() || c->IsTotem() || c->IsCivilian() ||
                    c->GetCreatureType() == CREATURE_TYPE_CRITTER || !c->IsHostileTo(me))
                    continue;
                for (size_t k = 1; k < pts.size() && !blocker; ++k)
                {
                    Vector3 const d = pts[k] - pts[k - 1];
                    int const n = std::max(1, int(d.length() / 2.0f));
                    for (int j = 1; j <= n && !blocker; ++j)
                    {
                        Vector3 const p = pts[k - 1] + d * (float(j) / n);
                        if (std::fabs(p.z - c->GetPositionZ()) < 15.0f && c->GetDistance2d(p.x, p.y) < 25.0f)
                            blocker = c;
                    }
                }
                if (blocker)
                    break;
            }
            if (blocker)
            {
                if (pilot.lastEvent.rfind("the way to the clear spot", 0) != 0)
                    Note(pilot, me, "the way to the clear spot passes %s (entry %u) - staying here", blocker->GetName(),
                        blocker->GetEntry());
                return false;
            }
            if (pilot.lastEvent.rfind("backing off to a clear spot", 0) != 0)
                Note(pilot, me, "backing off to a clear spot -> (%.0f, %.0f)", pilot.safeX, pilot.safeY);
            // judge ruling 129 (1): the walk to the clear spot is checked too - re-routed, else the leader stays (no pull while
            // backing off). WalkGuard gates inside (SuiTactic::WalkClearOfPacks).
            float wx = pilot.safeX, wy = pilot.safeY, wz = pilot.safeZ;
            if (WalkGuard(me, pilot, nullptr, nullptr, wx, wy, wz, "clear spot", false) >= 2)
                return false;
            me->GetMotionMaster()->MovePoint(0, wx, wy, wz, MOVE_PATHFINDING | MOVE_RUN_MODE);
        }
        return true;
    }

    // Progress on a walk: the leader has moved 4 yd since the last check (a winding route gets
    // no closer in a straight line for a long time - the MC entrance ramp).
    bool Moved(Player* me, Pilot& pilot)
    {
        float const dx = me->GetPositionX() - pilot.lastX, dy = me->GetPositionY() - pilot.lastY;
        if (dx * dx + dy * dy < 16.0f)
            return false;
        pilot.lastX = me->GetPositionX();
        pilot.lastY = me->GetPositionY();
        return true;
    }

    // The pull, as a raid leader does it: walk to the pack alone while the raid holds its
    // camp, get its attention (the pack aggroes on approach, or a hit starts it), then run
    // back so the fight happens where the healers already stand - out of the pack's own
    // corner, and away from whatever patrols past it.

    // ROUTE [TACTICS-SCOPE-EXEMPT: data loader and live orders; the behaviour is gated by RouteRunner/HumanRest]
    // A fixed route per raid, the way a guild runs the same pulls every week: each step names spawns (creature table
    // guids, the RAID_MAP ids), where the raid stands for them (camp) and optionally where the puller pulls from (spot).
    // A live raid leader adds orders with `.autopilot pull`; with `route record` on, each order is written down.
    struct RouteStep
    {
        std::string id;
        std::vector<uint32> spawns;
        bool hasCamp = false, hasSpot = false, planner = false;
        bool direct = false;   // a planner step whose boss is the target itself (its lure/approach as usual), not a free pick
        std::vector<uint32> requiresDead;   // judge ruling 103 (1): spawns that must be dead before this step is taken (route order)
        float cx = 0.0f, cy = 0.0f, cz = 0.0f, sx = 0.0f, sy = 0.0f, sz = 0.0f;
        std::string note;
    };
    std::map<uint32, std::vector<RouteStep>> gRoute;      // map -> steps
    std::map<uint32, std::vector<RouteStep>> gRecorded;   // map -> live orders written down
    bool gRouteLoaded = false;
    std::map<ObjectGuid, RouteStep> gOrders;              // leader -> the pending live order

    std::string RouteFile(char const* name)
    {
        std::string const conf = sConfig.GetFilename();
        size_t const slash = conf.find_last_of("/\\");
        return (slash == std::string::npos ? std::string() : conf.substr(0, slash + 1)) + name;
    }

    std::vector<RouteStep> ParseSteps(nlohmann::json const& arr)
    {
        std::vector<RouteStep> out;
        for (auto const& st : arr)
        {
            RouteStep r;
            r.id = st.value("id", std::string());
            if ((st.find("pull") != st.end()))
                for (auto const& g : st["pull"])
                    r.spawns.push_back(g.get<uint32>());
            if ((st.find("camp") != st.end()) && st["camp"].size() >= 2)
            {
                r.hasCamp = true;   // [x, y] alone: the height is found at the spot when the step is run
                r.cx = st["camp"][0].get<float>(); r.cy = st["camp"][1].get<float>();
                r.cz = st["camp"].size() >= 3 ? st["camp"][2].get<float>() : -100000.0f;
            }
            if ((st.find("spot") != st.end()) && st["spot"].size() == 3)
            {
                r.hasSpot = true;
                r.sx = st["spot"][0].get<float>(); r.sy = st["spot"][1].get<float>(); r.sz = st["spot"][2].get<float>();
            }
            if ((st.find("requires_dead") != st.end()) && st["requires_dead"].is_array())
                for (auto const& g : st["requires_dead"])
                    r.requiresDead.push_back(g.get<uint32>());
            r.planner = st.value("planner", false);
            r.direct = st.value("direct", false);
            r.note = st.value("note", std::string());
            if (!r.spawns.empty())
                out.push_back(r);
        }
        return out;
    }

    void LoadRoute(bool force = false)
    {
        if (gRouteLoaded && !force)
            return;
        gRouteLoaded = true;
        gRoute.clear();
        std::ifstream in(RouteFile("sui-raid-route.json"));
        if (!in)
            in.open(RouteFile("sui-raid-route.json.dist"));   // the tracked route, installed beside mangosd.conf
        if (!in)
            return;
        try
        {
            nlohmann::json j;
            in >> j;
            for (auto it = j.begin(); it != j.end(); ++it)
                if (!it.key().empty() && std::isdigit(static_cast<unsigned char>(it.key()[0])) && (it.value().find("steps") != it.value().end()))
                    gRoute[uint32(std::stoul(it.key()))] = ParseSteps(it.value()["steps"]);
        }
        catch (std::exception const& e)
        {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] route file unreadable: %s", e.what());
        }
        for (auto const& r : gRoute)
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] route loaded: map %u, %u steps", r.first, uint32(r.second.size()));
    }

    void SaveRecorded()
    {
        nlohmann::json j = nlohmann::json::object();
        for (auto const& r : gRecorded)
        {
            nlohmann::json steps = nlohmann::json::array();
            for (RouteStep const& st : r.second)
            {
                nlohmann::json o;
                o["id"] = st.id;
                o["pull"] = st.spawns;
                if (st.hasCamp)
                    o["camp"] = { std::round(st.cx * 10.0f) / 10.0f, std::round(st.cy * 10.0f) / 10.0f, std::round(st.cz * 10.0f) / 10.0f };
                if (st.hasSpot)
                    o["spot"] = { st.sx, st.sy, st.sz };
                if (!st.note.empty())
                    o["note"] = st.note;
                steps.push_back(o);
            }
            j[std::to_string(r.first)]["steps"] = steps;
        }
        std::ofstream out(RouteFile("sui-raid-route.recorded.json"), std::ios::trunc);
        out << j.dump(1) << '\n';
    }

    // 1 = alive and idle (out), 2 = not loaded or evading: go toward / wait (x, y, z), 0 = dead or cleared
    int SpawnState(Player* me, uint32 spawn, Creature*& out, float& x, float& y, float& z)
    {
        out = nullptr;
        CreatureData const* data = sObjectMgr.GetCreatureData(spawn);
        if (!data || data->position.mapId != me->GetMapId())
            return 0;
        for (uint32 id : data->creature_id)
            if (id)
                if (Creature* c = me->GetMap()->GetCreature(ObjectGuid(HIGHGUID_UNIT, id, spawn)))
                {
                    if (!c->IsAlive() || IsCleared(c))
                        return 0;
                    x = c->GetPositionX(); y = c->GetPositionY(); z = c->GetPositionZ();
                    if (c->IsInEvadeMode() || c->IsInCombat())
                        return 2;
                    out = c;
                    return 1;
                }
        if (MapPersistentState* st = me->GetMap()->GetPersistentState())
            if (st->GetCreatureRespawnTime(spawn) > time(nullptr))
                return 0;
        LoadCleared();
        if (gCleared.count(std::make_tuple(me->GetMapId(), me->GetInstanceId(), spawn)))
            return 0;
        x = data->position.x; y = data->position.y; z = data->position.z;
        return 2;
    }

    // The next routed pull: a live order first, then the route. 1 = target (out), 2 = walk toward / wait at (x, y, z),
    // 3 = the step hands over to the planner (a boss), 0 = nothing routed (the planner picks).
    // judge ruling 103 (1): the first of the step's requires_dead spawns still alive (loaded or not), else 0
    uint32 RequiredAlive(Player* me, RouteStep const& st)
    {
        for (uint32 spawn : st.requiresDead)
        {
            Creature* c = nullptr;
            float x = 0.0f, y = 0.0f, z = 0.0f;
            if (SpawnState(me, spawn, c, x, y, z) != 0)
                return spawn;
        }
        return 0;
    }

    int RouteNext(Player* me, Pilot& pilot, Creature*& out, float& x, float& y, float& z, RouteStep& stepOut)
    {
        out = nullptr;
        auto evalStep = [&](RouteStep const& st) -> int
        {
            int best = 0;
            // R4W22 13:51: Garr died with the raid and Firesworn outlived him - the step stayed open and every pick went to the
            // planner for 40 min. A boss step is done when its boss is dead (its adds do not keep it open).
            bool hasBoss = false;
            if (st.planner)
                for (uint32 spawn : st.spawns)
                    if (CreatureData const* data = sObjectMgr.GetCreatureData(spawn))
                        if (CreatureInfo const* info = sObjectMgr.GetCreatureTemplate(data->creature_id[0]))
                            if (info->rank == CREATURE_ELITE_WORLDBOSS)
                                hasBoss = true;
            for (uint32 spawn : st.spawns)
            {
                if (hasBoss)
                {
                    CreatureData const* data = sObjectMgr.GetCreatureData(spawn);
                    CreatureInfo const* info = data ? sObjectMgr.GetCreatureTemplate(data->creature_id[0]) : nullptr;
                    if (!info || info->rank != CREATURE_ELITE_WORLDBOSS)
                        continue;
                }
                Creature* c = nullptr;
                float px = 0.0f, py = 0.0f, pz = 0.0f;
                int const r = SpawnState(me, spawn, c, px, py, pz);
                if (r == 1)
                {
                    out = c;
                    return 1;
                }
                if (r == 2 && best == 0)
                {
                    best = 2;
                    x = px; y = py; z = pz;
                }
            }
            return best;
        };
        auto order = gOrders.find(me->GetObjectGuid());
        if (pilot.orderPending && order != gOrders.end())
        {
            int const r = evalStep(order->second);
            if (r)
            {
                stepOut = order->second;
                return r;
            }
            Note(pilot, me, "pull order %s done", order->second.id.c_str());
            pilot.orderPending = false;
            gOrders.erase(order);
        }
        if (!pilot.routeOn || !SuiTactic::On(me, SuiTactic::RouteRunner))
            return 0;
        LoadRoute();
        auto it = gRoute.find(me->GetMapId());
        if (it == gRoute.end())
            return 0;
        std::vector<RouteStep> const& steps = it->second;
        for (auto d = pilot.routeDeferred.begin(); d != pilot.routeDeferred.end();)
        {
            if (*d >= steps.size())
            {
                d = pilot.routeDeferred.erase(d);
                continue;
            }
            int const r = evalStep(steps[*d]);
            if (r == 0)
            {
                d = pilot.routeDeferred.erase(d);
                continue;
            }
            {
                // judge ruling 103 (1) / 104 (c): a deferred step waits for its requires_dead spawns and for its retry time
                auto rt = pilot.stepRetryMs.find(steps[*d].id);
                if ((rt != pilot.stepRetryMs.end() && int32(rt->second - WorldTimer::getMSTime()) > 0) || RequiredAlive(me, steps[*d]))
                {
                    ++d;
                    continue;
                }
            }
            // R4W23 16:57-17:28: a deferred Surger 50-70 yd away beside an imp pack was retaken at once, held 60 s, deferred,
            // retaken... for 30 min. A deferred walker is retaken only clear of packs (35 yd), as the hold itself requires.
            if (r == 1 && (out->GetDistance(me) <= 80.0f || pilot.routeIdx >= steps.size()) &&
                IdleNeighbours(me, out, out, 35.0f) == 0)
            {
                stepOut = steps[*d];
                stepOut.hasCamp = false;   // met where the raid stands now, not at the old camp
                pilot.routeIdx = std::min(pilot.routeIdx, steps.size());
                return 1;
            }
            ++d;
        }
        out = nullptr;
        while (pilot.routeIdx < steps.size())
        {
            RouteStep const& st = steps[pilot.routeIdx];
            // [TACTICS] 2026-11-28 judge ruling 103 (1): a step whose data spot is legal only in route order names "requires_dead"
            // spawns; while one lives the step is deferred (logged) and retaken once they are dead. Gated by SuiTactic::RouteRunner.
            if (uint32 const alive = RequiredAlive(me, st))
                if (SuiTactic::On(me, SuiTactic::RouteRunner))
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[ROUTE] %s: step %s deferred - requires_dead spawn %u is alive (ruling 103)",
                        me->GetName(), st.id.c_str(), alive);
                    if (std::find(pilot.routeDeferred.begin(), pilot.routeDeferred.end(), pilot.routeIdx) == pilot.routeDeferred.end())
                        pilot.routeDeferred.push_back(pilot.routeIdx);
                    ++pilot.routeIdx;
                    continue;
                }
            int const r = evalStep(st);
            if (r)
            {
                stepOut = st;
                if (st.planner && st.direct && r == 1)
                    return 4;   // the boss itself, through the planner's approach
                // [TACTICS] 2026-11-28 R5W2 n2 09:00 (judge ruling 53 (3)): s55's boss was not loaded from the entrance and the step
                // fell to the free planner. A direct step with a camp walks to that camp until its boss is in view.
                // Gated by SuiTactic::RouteRunner.
                if (st.planner && st.direct && r == 2 && st.hasCamp && st.cz > -99999.0f && SuiTactic::On(me, SuiTactic::RouteRunner))
                {
                    x = st.cx; y = st.cy; z = st.cz;
                    return 2;
                }
                return st.planner ? 3 : r;
            }
            Note(pilot, me, "route step %u/%u (%s) done", uint32(pilot.routeIdx + 1), uint32(steps.size()), st.id.c_str());
            ++pilot.routeIdx;
        }
        return 0;
    }

    void SkipRouted(Player* me, Pilot& pilot, char const* why)
    {
        bool const keepDeferred = pilot.walkerKeep;   // judge ruling 100 (A): set by WalkerBlocked (SuiTactic::WalkerFirstTag)
        pilot.walkerKeep = false;
        Note(pilot, me, "route step %s skipped: %s", pilot.routeStepId.c_str(), why);
        if (!pilot.routeStepId.empty() && pilot.routeStepId[0] == 's')
            pilot.routeSkippedIds.insert(pilot.routeStepId);   // ruling 155 (1): its pack bars walks (SuiTactic::WalkDeferredPacks)
        if (pilot.orderPending)
        {
            pilot.orderPending = false;
            gOrders.erase(me->GetObjectGuid());
        }
        else
        {
            bool const walker = std::string(why).find("walker") != std::string::npos;
            auto d = std::find_if(pilot.routeDeferred.begin(), pilot.routeDeferred.end(), [&](size_t i)
            {
                auto it = gRoute.find(me->GetMapId());
                return it != gRoute.end() && i < it->second.size() && it->second[i].id == pilot.routeStepId;
            });
            if (walker && d != pilot.routeDeferred.end() && keepDeferred)
            {
                Note(pilot, me, "route step %s stays deferred: its walker is routed first (ruling 100 A)", pilot.routeStepId.c_str());
                pilot.routed = false;
                return;
            }
            if (walker && d != pilot.routeDeferred.end())
            {
                pilot.routeDeferred.erase(d);   // timed out twice: dropped for the night
                Note(pilot, me, "route step %s dropped: its walker never came clear twice", pilot.routeStepId.c_str());
                pilot.routed = false;
                return;
            }
            if (walker)
            {
                pilot.routeDeferred.push_back(pilot.routeIdx);
                Note(pilot, me, "route step %s deferred: taken when its walker comes within 80 yd clear of packs, or at the end", pilot.routeStepId.c_str());
            }
            ++pilot.routeIdx;
        }
        pilot.routed = false;
    }

    // judge ruling 100 (A): a walker blocked a routed step (callers gate it: SuiTactic::WalkerFirstTag). The step stays deferred; the
    // second block makes the walker the next pull. Five blocks of one walker: the old rule again (the step can be dropped).
    void WalkerBlocked(Player* me, Pilot& pilot, Creature* w, char const* how)
    {
        uint32 const spawn = w->GetDBTableGUIDLow();
        uint32 const n = ++pilot.walkerBlocks[spawn];
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER-A] %s: %s (spawn %u) blocked step %s (%s) - block %u%s (ruling 100 A)",
            me->GetName(), w->GetName(), spawn, pilot.routeStepId.c_str(), how, n,
            n >= 5 ? ": five blocks, the old rule" : n >= 2 ? ": it is the next pull, the step stays deferred" : ": the step is deferred");
        // [TACTICS] 2026-11-29 judge ruling 144 (3): a walker in the restore (no tag point, or three ambush give-ups) is never the (A)
        // pick again - its steps hold, then pull at the 55 s cap. Gated by SuiTactic::WalkerFirstTag (callers).
        if (n >= 2 && n < 5 && !(pilot.noTagWalkers.count(spawn) && SuiTactic::On(me, SuiTactic::WalkerFirstTag, w)))
        {
            pilot.walkerFirst = spawn;
            pilot.walkerFirstFor = pilot.routeStepId;
        }
        pilot.walkerKeep = n < 5;
        pilot.walkerOfStep[pilot.routeStepId] = spawn;   // judge ruling 129 (1): a blocked walk's (iii) asks which walker held the step
    }

    // [TACTICS-SCOPE-EXEMPT: pull correctness, every routed pull] judge ruling 104 (c): a routed step put back - deferred (retaken
    // later like a walker-deferred step) and not retried for 60 s
    void DeferRouted(Player* me, Pilot& pilot, char const* why)
    {
        Note(pilot, me, "route step %s deferred: %s", pilot.routeStepId.c_str(), why);
        if (pilot.orderPending)
        {
            pilot.orderPending = false;
            gOrders.erase(me->GetObjectGuid());
            pilot.routed = false;
            return;
        }
        auto it = gRoute.find(me->GetMapId());
        if (it != gRoute.end())
            for (size_t i = 0; i < it->second.size(); ++i)
                if (it->second[i].id == pilot.routeStepId)
                {
                    if (std::find(pilot.routeDeferred.begin(), pilot.routeDeferred.end(), i) == pilot.routeDeferred.end())
                        pilot.routeDeferred.push_back(i);
                    if (i == pilot.routeIdx)
                        ++pilot.routeIdx;
                    break;
                }
        pilot.stepRetryMs[pilot.routeStepId] = WorldTimer::getMSTime() + 60000;
        pilot.routed = false;
    }

    // [TACTICS] 2026-11-29 judge ruling 129 (1): W6 MC fight 8 (02:14:07-14) the leader walked from (1172,-607) toward s10's camp
    // (1127,-720) through Firelord 91256 + Annihilator 56800 - s8/s9's deferred pack - and woke them at 0 yd (+283 Lava Spawns,
    // 40/40). Every leader walk between steps is checked live on its navmesh path against every idle non-target pack: the path's
    // closest point stays >= reach + 7 (AggroReach) from each member, measured from the nearer of its position and its home. A body
    // the leader already stands inside of blocks only where the path goes closer than his start. Gated by SuiTactic::WalkClearOfPacks.
    struct WalkBody { Creature* c; float x, y, hx, hy, z, reach, start; };
    RouteStep const* WalkStepOf(Player* me, Creature* c);
    // [TACTICS] 2026-11-29 judge ruling 155 (1): the pilot whose deferred/skipped steps narrow the walk check (set by WalkGuard and
    // WalkReturnGuard around WalkBodies). Gated by SuiTactic::WalkDeferredPacks.
    Pilot const* gWalkPilot = nullptr;
    bool WalkNarrowed(Player* me)
    {
        return !SuiTactic::On(me, SuiTactic::WalkClearOfPacks) && SuiTactic::On(me, SuiTactic::WalkDeferredPacks);
    }
    struct WalkBlock { Creature* by = nullptr; float margin = 1e9f, dist = 0.0f, reach = 0.0f; bool los = true; };
    void WalkBodies(Player* me, Creature* target, std::vector<uint32> const* own, float radius, std::vector<WalkBody>& out)
    {
        out.clear();
        if (!(SuiTactic::On(me, SuiTactic::WalkClearOfPacks) || SuiTactic::On(me, SuiTactic::WalkDeferredPacks)))
            return;
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(me, radius);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(me, searcher, radius);
        // [TACTICS] 2026-11-29 judge ruling 131 (1): the walk's own target group is left out - the target, the step's listed
        // targets and their linked pack-mates (creature_groups); ruling 109's close-in governs them. Unlinked neighbours count as
        // other packs. Gated by SuiTactic::WalkClearOfPacks (above).
        std::set<std::string> narrowSet;
        std::set<std::string> const* narrowIds = nullptr;
        if (WalkNarrowed(me))
        {
            if (!gWalkPilot)
                return;
            narrowSet = gWalkPilot->routeSkippedIds;
            auto rt = gRoute.find(me->GetMapId());
            if (rt != gRoute.end())
                for (size_t i : gWalkPilot->routeDeferred)
                    if (i < rt->second.size())
                        narrowSet.insert(rt->second[i].id);
            if (narrowSet.empty())
                return;
            narrowIds = &narrowSet;
        }
        std::set<CreatureGroup const*> ownGroups;
        if (target && target->GetCreatureGroup())
            ownGroups.insert(target->GetCreatureGroup());
        if (own)
            for (Creature* c : near)
                if (c->GetCreatureGroup() && std::find(own->begin(), own->end(), c->GetDBTableGUIDLow()) != own->end())
                    ownGroups.insert(c->GetCreatureGroup());
        for (Creature* c : near)
        {
            if (!c->IsAlive() || c->IsInCombat() || c->IsTotem() || c->GetCreatureType() == CREATURE_TYPE_CRITTER ||
                !c->IsHostileTo(me) || c->IsPet())
                continue;
            if (target && c == target)
                continue;
            if (c->GetCreatureGroup() && ownGroups.count(c->GetCreatureGroup()))
                continue;
            if (own && std::find(own->begin(), own->end(), c->GetDBTableGUIDLow()) != own->end())
                continue;
            // [TACTICS] 2026-11-29 judge ruling 155 (1) (148's narrowed check): only the live packs of deferred or skipped route steps
            // count. Gated by SuiTactic::WalkDeferredPacks (WalkNarrowed).
            if (narrowIds)
            {
                RouteStep const* ws = WalkStepOf(me, c);
                if (!ws || !narrowIds->count(ws->id))
                    continue;
            }
            float hx = c->GetPositionX(), hy = c->GetPositionY(), hz = c->GetPositionZ();
            if (c->HasStaticDBSpawnData())
                c->GetRespawnCoord(hx, hy, hz);
            float const start = std::min(std::hypot(c->GetPositionX() - me->GetPositionX(), c->GetPositionY() - me->GetPositionY()),
                std::hypot(hx - me->GetPositionX(), hy - me->GetPositionY()));
            out.push_back({ c, c->GetPositionX(), c->GetPositionY(), hx, hy, c->GetPositionZ(), AggroReach(me, c), start });
        }
    }
    float WalkSegDist(float px, float py, float ax, float ay, float bx, float by)
    {
        float const vx = bx - ax, vy = by - ay, l2 = vx * vx + vy * vy;
        float t = l2 > 0.01f ? ((px - ax) * vx + (py - ay) * vy) / l2 : 0.0f;
        t = std::max(0.0f, std::min(1.0f, t));
        return std::hypot(ax + vx * t - px, ay + vy * t - py);
    }
    // [TACTICS] 2026-11-29 judge ruling 130 (1): line of sight - a path point in sight of the member keeps reach + 7 from it, one out
    // of its sight keeps reach alone (Map::isInLineOfSight from the segment's nearest point +2 yd to the member +2 yd, asked only
    // inside reach + 7). Gated by SuiTactic::WalkClearOfPacks (WalkBodies is empty when it is off).
    WalkBlock WalkPathMargin(std::vector<WalkBody> const& bodies, PointsArray const& pts, Map const* map)
    {
        WalkBlock wb;
        if (bodies.empty() || (!SuiTactic::On(bodies.front().c, SuiTactic::WalkClearOfPacks) && !SuiTactic::On(bodies.front().c, SuiTactic::WalkDeferredPacks)))
            return wb;
        for (WalkBody const& b : bodies)
        {
            for (size_t k = 0; k + 1 < pts.size(); ++k)
            {
                if (std::fabs(pts[k].z - b.z) >= 15.0f && std::fabs(pts[k + 1].z - b.z) >= 15.0f)
                    continue;
                for (int home = 0; home < 2; ++home)
                {
                    float const ox = home ? b.hx : b.x, oy = home ? b.hy : b.y;
                    float const d = WalkSegDist(ox, oy, pts[k].x, pts[k].y, pts[k + 1].x, pts[k + 1].y);
                    // [TACTICS] 2026-11-29 judge ruling 131 (1): in sight reach + 3 (was + 7), out of sight reach. Gated by
                    // SuiTactic::WalkClearOfPacks (above).
                    if (d >= b.reach + 3.0f)
                        continue;
                    // the nearest point of the segment, for the sight line
                    float const vx = pts[k + 1].x - pts[k].x, vy = pts[k + 1].y - pts[k].y, vz = pts[k + 1].z - pts[k].z;
                    float const l2 = vx * vx + vy * vy;
                    float t = l2 > 0.01f ? ((ox - pts[k].x) * vx + (oy - pts[k].y) * vy) / l2 : 0.0f;
                    t = std::max(0.0f, std::min(1.0f, t));
                    bool const los = !map || map->isInLineOfSight(pts[k].x + vx * t, pts[k].y + vy * t, pts[k].z + vz * t + 2.0f,
                        ox, oy, b.z + 2.0f);
                    float full = los ? b.reach + 3.0f : b.reach;
                    float const need = b.start < full ? b.start - 1.0f : full;   // already inside: no closer than now
                    float const m = d - need;
                    if (m < wb.margin)
                    {
                        wb.by = b.c;
                        wb.margin = m;
                        wb.dist = d;
                        wb.reach = b.reach;
                        wb.los = los;
                    }
                }
            }
        }
        return wb;
    }
    float WalkPathLen(PointsArray const& pts)
    {
        float len = 0.0f;
        for (size_t k = 1; k < pts.size(); ++k)
            len += (pts[k] - pts[k - 1]).length();
        return len;
    }
    // the route step that pulls `c` (its spawn, or a member of its pack), else null
    RouteStep const* WalkStepOf(Player* me, Creature* c)
    {
        auto it = gRoute.find(me->GetMapId());
        if (it == gRoute.end())
            return nullptr;
        std::vector<uint32> guids = { c->GetDBTableGUIDLow() };
        std::vector<GroupBody> g;
        GroupBodies(c, g);
        for (GroupBody const& b : g)
            guids.push_back(b.c->GetDBTableGUIDLow());
        for (RouteStep const& st : it->second)
            for (uint32 sp : st.spawns)
                if (std::find(guids.begin(), guids.end(), sp) != guids.end())
                    return &st;
        return nullptr;
    }
    std::vector<uint32> const* WalkStepSpawns(Player* me, std::string const& id)
    {
        auto it = gRoute.find(me->GetMapId());
        if (it == gRoute.end() || id.empty())
            return nullptr;
        for (RouteStep const& st : it->second)
            if (st.id == id)
                return &st.spawns;
        return nullptr;
    }

    // [TACTICS] 2026-11-29 judge ruling 155 (1): the act of a walk blocked by a deferred or skipped step's pack - that pack is the next
    // pull (its own route step's rules: camp, departure gate, ambush, restore); the walk's own step is deferred and comes back.
    // Gated by SuiTactic::WalkDeferredPacks (callers: WalkNarrowed).
    int WalkDeferredFirst(Player* me, Pilot& pilot, WalkBlock const& wb, float fx, float fy, float tx, float ty, char const* what, bool allowPull)
    {
        if (!SuiTactic::On(me, SuiTactic::WalkDeferredPacks))
            return 0;
        Creature* const b = wb.by;
        uint32 const bs = b->GetDBTableGUIDLow();
        RouteStep const* bst = WalkStepOf(me, b);
        // [TACTICS] 2026-11-29 judge ruling 170: a mutual block - this step's walk blocked by step Y's pack while Y's walk was blocked by
        // this step's pack (W8 n1 13:16 s9 <- s8 out of sight, 13:17 s8 <- s9's hound in sight) - is resolved by line of sight (creatures
        // aggro only on what they see): an out-of-sight block in a pair does not count, the walk goes on; both in sight = logged for
        // the judge, refused as before. Gated by SuiTactic::WalkDeferredPacks (the caller).
        {
            std::string const cur = pilot.routed ? pilot.routeStepId : std::string();
            std::string const by = bst ? bst->id : std::string();
            uint32 const nowB = WorldTimer::getMSTime();
            if (!cur.empty() && !by.empty() && SuiTactic::On(me, SuiTactic::WalkDeferredPacks))
            {
                auto rev = pilot.walkBlocks.find(by);
                bool const mutualPair = rev != pilot.walkBlocks.end() && rev->second.by == cur && nowB - rev->second.ms <= 900000;
                pilot.walkBlocks[cur] = { by, wb.los, nowB };
                if (mutualPair && !wb.los)
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK] %s: mutual block %s <-> %s - this block is out of sight (%s spawn %u, %.1f yd): it does not count, the walk goes on (ruling 170)",
                        me->GetName(), cur.c_str(), by.c_str(), b->GetName(), bs, wb.dist);
                    return 0;
                }
                if (mutualPair && rev->second.los)
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK] %s: mutual block %s <-> %s - BOTH in sight: refused, the pair goes to the judge (ruling 170)",
                        me->GetName(), cur.c_str(), by.c_str());
            }
        }
        if (me->IsMoving())
            me->StopMoving();
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK] %s: (%.0f, %.0f) -> (%.0f, %.0f) [%s] blocked by %s (spawn %u, deferred/skipped step %s) (%.1f yd < %s %.1f): %s (ruling 155 (1))",
            me->GetName(), fx, fy, tx, ty, what, b->GetName(), bs, bst ? bst->id.c_str() : "-", wb.dist,
            wb.los ? "reach+3, in sight" : "reach, out of sight", wb.los ? wb.reach + 3.0f : wb.reach,
            allowPull ? "that step comes first" : "stays (no pull from this walk)");
        if (!allowPull)
            return 3;
        pilot.walkNext = bs;
        if (pilot.routed && !pilot.routeStepId.empty() && (!bst || pilot.routeStepId != bst->id))
            DeferRouted(me, pilot, "its walk passes a deferred step's pack - that step comes first (ruling 155)");
        pilot.walkVia = false;
        pilot.phase = Phase::Idle;
        pilot.target.Clear();
        pilot.planned = false;
        return 2;
    }
    // [TACTICS] 2026-11-29 judge ruling 155 (1): the walk BACK - from the pull spot to the camp (the camp itself included) - is checked
    // the same way before the leader walks out. Gated by SuiTactic::WalkDeferredPacks (WalkNarrowed).
    int WalkReturnGuard(Player* me, Pilot& pilot, Creature* target, std::vector<uint32> const* own, float sx, float sy, float sz)
    {
        if (!WalkNarrowed(me))
            return 0;
        PathInfo path(me);
        path.calculate(Vector3(sx, sy, sz), Vector3(pilot.campX, pilot.campY, pilot.campZ), false);
        PointsArray pts;
        if (path.getPathType() & PATHFIND_NOPATH)
        {
            pts.push_back(Vector3(sx, sy, sz));   // judge ruling 169: the straight walk back is checked
            pts.push_back(Vector3(pilot.campX, pilot.campY, pilot.campZ));
        }
        else
            pts = path.getPath();
        if (pts.size() < 2)
            return 0;
        float far = 0.0f;
        for (auto const& q : pts)
            far = std::max(far, std::hypot(q.x - me->GetPositionX(), q.y - me->GetPositionY()));
        std::vector<WalkBody> bodies;
        gWalkPilot = &pilot;
        WalkBodies(me, target, own, std::min(260.0f, far + 50.0f), bodies);
        gWalkPilot = nullptr;
        for (WalkBody& b : bodies)
            b.start = 1e9f;   // the leader is not inside anything on the way back: the full bar
        WalkBlock const wb = WalkPathMargin(bodies, pts, me->GetMap());
        if (!wb.by || wb.margin >= 0.0f)
            return 0;
        return WalkDeferredFirst(me, pilot, wb, sx, sy, pilot.campX, pilot.campY, "back to the camp", true);
    }

    // [TACTICS] 2026-11-29 judge ruling 129 (1): the act of a blocked walk - (i) a via point (16 bearings at reach + 13/21/31 yd
    // round the blocker, the two legs' paths both passing, <= 2x the walk + 40 yd, 10 probes); (ii) else the blocker is the next
    // pull (its own route step if it has one; the walk's own step is deferred and comes back); (iii) if its step's walker has no tag
    // point, or it was made next before and is still there, its step takes the ruling 105 restore. Gated by SuiTactic::WalkClearOfPacks.
    int WalkGuard(Player* me, Pilot& pilot, Creature* target, std::vector<uint32> const* own, float& tx, float& ty, float& tz,
        char const* what, bool allowPull)
    {
        if (!(SuiTactic::On(me, SuiTactic::WalkClearOfPacks) || SuiTactic::On(me, SuiTactic::WalkDeferredPacks)))
            return 0;
        if (pilot.walkVia)
        {
            if (std::fabs(pilot.viaTX - tx) > 3.0f || std::fabs(pilot.viaTY - ty) > 3.0f)
                pilot.walkVia = false;   // another walk now
            else if (me->GetDistance2d(pilot.viaX, pilot.viaY) <= 4.0f)
                pilot.walkVia = false;   // the via point reached: the rest of the walk is checked from here
            else
            {
                tx = pilot.viaX;
                ty = pilot.viaY;
                tz = pilot.viaZ;
                return 1;
            }
        }
        PathInfo path(me);
        path.calculate(tx, ty, tz, false);
        PointsArray pts;
        // [TACTICS] 2026-11-29 judge ruling 169: a walk with no navmesh path still happens (the move falls back to a straight line) -
        // the narrowed check measures the straight segment instead of skipping it (W8 12:48: the walk to s10 past s8's deferred pack
        // was never checked). Gated by SuiTactic::WalkDeferredPacks.
        if (path.getPathType() & PATHFIND_NOPATH)
        {
            if (!(WalkNarrowed(me) && SuiTactic::On(me, SuiTactic::WalkDeferredPacks)))
                return 0;   // no path: the caller's own rules (stuck / skip)
            pts.push_back(Vector3(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()));
            pts.push_back(Vector3(tx, ty, tz));
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK-DIAG] %s: [%s] no path to (%.0f, %.0f) - checked as a straight line (ruling 169)", me->GetName(), what, tx, ty);
        }
        else
            pts = path.getPath();
        if (pts.size() < 2)
            return 0;
        float far = 0.0f;
        for (auto const& q : pts)
            far = std::max(far, std::hypot(q.x - me->GetPositionX(), q.y - me->GetPositionY()));
        std::vector<WalkBody> bodies;
        gWalkPilot = &pilot;
        WalkBodies(me, target, own, std::min(260.0f, far + 50.0f), bodies);
        gWalkPilot = nullptr;
        WalkBlock const wb = WalkPathMargin(bodies, pts, me->GetMap());
        // [TACTICS-SCOPE-EXEMPT: diagnostic log only] judge ruling 155 (1) check: the narrowed walk check never logged a block in
        // W7 n2/W8 (0 [WALK] lines) - each check's inputs, 10 s per leader: path points, bodies, the deferred/skipped set, the margin.
        {
            static std::unordered_map<uint64, uint32> diagMs;
            uint32& nx = diagMs[me->GetObjectGuid().GetRawValue()];
            if (WorldTimer::getMSTime() >= nx)
            {
                nx = WorldTimer::getMSTime() + 10000;
                std::string ids;
                for (std::string const& id : pilot.routeSkippedIds)
                    ids += (ids.empty() ? "" : ",") + id;
                auto rt = gRoute.find(me->GetMapId());
                if (rt != gRoute.end())
                    for (size_t i : pilot.routeDeferred)
                        if (i < rt->second.size())
                            ids += (ids.empty() ? "" : ",") + rt->second[i].id;
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK-DIAG] %s: [%s] (%.0f, %.0f) -> (%.0f, %.0f): %u path points, %u bodies (narrowed %u, set %s), closest %s (spawn %u) margin %.1f",
                    me->GetName(), what, me->GetPositionX(), me->GetPositionY(), tx, ty, uint32(pts.size()), uint32(bodies.size()),
                    uint32(WalkNarrowed(me)), ids.empty() ? "-" : ids.c_str(), wb.by ? wb.by->GetName() : "-", wb.by ? wb.by->GetDBTableGUIDLow() : 0,
                    wb.by ? wb.margin : 999.0f);
            }
        }
        if (!wb.by || wb.margin >= 0.0f)
            return 0;
        Creature* const b = wb.by;
        uint32 const bs = b->GetDBTableGUIDLow();
        float const fx = me->GetPositionX(), fy = me->GetPositionY(), plen = WalkPathLen(pts);
        // [TACTICS] 2026-11-29 judge ruling 155 (1): a walk blocked by a deferred/skipped step's pack - that step comes first by its own
        // rules; never a walk through it (no re-route, no restore escalation). Gated by SuiTactic::WalkDeferredPacks (WalkNarrowed).
        if (WalkNarrowed(me) && SuiTactic::On(me, SuiTactic::WalkDeferredPacks))
            return WalkDeferredFirst(me, pilot, wb, fx, fy, tx, ty, what, allowPull);
        // (i) re-route
        struct Via { float x, y, z, est; };
        std::vector<Via> vias;
        for (float ring : { wb.reach + 13.0f, wb.reach + 21.0f, wb.reach + 31.0f })
            for (int i = 0; i < 16; ++i)
            {
                float const ang = i * float(M_PI) / 8.0f;
                float vx = b->GetPositionX() + ring * std::cos(ang), vy = b->GetPositionY() + ring * std::sin(ang), vz = me->GetPositionZ();
                if (!Ground(me, vx, vy, vz) || Molten(me, vx, vy, vz))
                    continue;
                float const est = std::hypot(vx - fx, vy - fy) + std::hypot(tx - vx, ty - vy);
                if (est <= plen * 2.0f + 40.0f)
                    vias.push_back({ vx, vy, vz, est });
            }
        std::sort(vias.begin(), vias.end(), [](Via const& a, Via const& c) { return a.est < c.est; });
        uint32 probes = 0;
        for (Via const& v : vias)
        {
            if (++probes > 10)
                break;
            PathInfo p1(me);
            p1.calculate(v.x, v.y, v.z, false);
            if (p1.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE))
                continue;
            if (WalkPathMargin(bodies, p1.getPath(), me->GetMap()).margin < 0.0f)
                continue;
            PathInfo p2(me);
            p2.calculate(Vector3(v.x, v.y, v.z), Vector3(tx, ty, tz), false);
            if (p2.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE))
                continue;
            if (WalkPathMargin(bodies, p2.getPath(), me->GetMap()).margin < 0.0f)
                continue;
            float const len = WalkPathLen(p1.getPath()) + WalkPathLen(p2.getPath());
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK] %s: (%.0f, %.0f) -> (%.0f, %.0f) [%s] blocked by %s (spawn %u) (%.1f yd < %s %.1f): reroute via (%.0f, %.0f), %.0f yd against %.0f",
                me->GetName(), fx, fy, tx, ty, what, b->GetName(), bs, wb.dist, wb.los ? "reach+3, in sight" : "reach, out of sight",
                wb.los ? wb.reach + 3.0f : wb.reach, v.x, v.y, len, plen);
            pilot.walkVia = true;
            pilot.viaX = v.x;
            pilot.viaY = v.y;
            pilot.viaZ = v.z;
            pilot.viaTX = tx;
            pilot.viaTY = ty;
            tx = v.x;
            ty = v.y;
            tz = v.z;
            return 1;
        }
        if (me->IsMoving())
            me->StopMoving();
        if (!allowPull)
        {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK] %s: (%.0f, %.0f) -> (%.0f, %.0f) [%s] blocked by %s (spawn %u) (%.1f yd < %s %.1f): no re-route (%u probed) - stays (no pull from a %s walk)",
                me->GetName(), fx, fy, tx, ty, what, b->GetName(), bs, wb.dist, wb.los ? "reach+3, in sight" : "reach, out of sight",
                wb.los ? wb.reach + 3.0f : wb.reach, probes, what);
            return 3;
        }
        // (ii) pull next, (iii) restore
        RouteStep const* bst = WalkStepOf(me, b);
        bool restore = pilot.walkNextCount[bs] >= 1;
        char const* why = restore ? "made next before and still there" : "";
        if (bst)
        {
            auto w = pilot.walkerOfStep.find(bst->id);
            if (w != pilot.walkerOfStep.end() && pilot.noTagWalkers.count(w->second))
            {
                restore = true;
                why = "its step's walker has no tag point";
            }
        }
        ++pilot.walkNextCount[bs];
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK] %s: (%.0f, %.0f) -> (%.0f, %.0f) [%s] blocked by %s (spawn %u%s%s) (%.1f yd < %s %.1f): %s%s%s (%u re-routes probed)",
            me->GetName(), fx, fy, tx, ty, what, b->GetName(), bs, bst ? ", step " : "", bst ? bst->id.c_str() : "", wb.dist,
            wb.los ? "reach+3, in sight" : "reach, out of sight", wb.los ? wb.reach + 3.0f : wb.reach, restore ? "restore" : "pull next", *why ? " - " : "", why, probes);
        if (restore)
            pilot.walkRestore.insert(bst ? bst->id : "W" + std::to_string(bs));
        pilot.walkNext = bs;
        if (pilot.routed && !pilot.routeStepId.empty() && (!bst || pilot.routeStepId != bst->id))
            DeferRouted(me, pilot, "its walk is blocked by a pack - that pack is pulled first (ruling 129)");
        pilot.walkVia = false;
        pilot.phase = Phase::Idle;
        pilot.target.Clear();
        pilot.planned = false;
        return 2;
    }

    // idle hostiles within r of a point, the target's own pack not counted
    uint32 IdleNearPoint(Player* me, float x, float y, float z, float r, Creature* target)
    {
        std::list<Creature*> near;
        float const scan = me->GetDistance(x, y, z) + r + 5.0f;
        MaNGOS::AnyUnitInObjectRangeCheck check(me, scan);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(me, searcher, scan);
        uint32 n = 0;
        for (Creature* c : near)
            if (c != target && c->IsAlive() && !c->IsInCombat() && c->IsHostileTo(me) && !c->IsTotem() &&
                c->GetCreatureType() != CREATURE_TYPE_CRITTER && std::fabs(c->GetPositionZ() - z) < 15.0f &&
                c->GetDistance(x, y, z) < r && !(target && SamePack(target, c)))
                ++n;
        return n;
    }

    // the navmesh walk from the leader to (x, y, z) passes no idle hostile within 26 yd (the target's pack not counted)
    bool PathClearTo(Player* me, float x, float y, float z, Creature* target)
    {
        PathInfo path(me);
        path.calculate(x, y, z, false);
        PointsArray const& pts = path.getPath();
        if (pts.size() < 2)
            return false;
        for (size_t k = 1; k < pts.size(); ++k)
        {
            Vector3 const seg = pts[k] - pts[k - 1];
            float const len = seg.length();
            for (float d = 0.0f; d <= len; d += 6.0f)
            {
                Vector3 const q = pts[k - 1] + seg * (len > 0.0f ? d / len : 0.0f);
                if (target && target->GetDistance(q.x, q.y, q.z) < 20.0f)
                    return true;   // at the walker itself
                if (IdleNearPoint(me, q.x, q.y, q.z, 26.0f, target) > 0)
                    return false;
            }
        }
        return true;
    }

    // a camp on the walk from the raid to the pack, 40-100 yd from the pack, with no idle hostile within 35 yd
    bool SafeCampOnPath(Player* me, Creature* target, float& cx, float& cy, float& cz)
    {
        PathInfo path(me);
        path.calculate(target->GetPositionX(), target->GetPositionY(), target->GetPositionZ(), false);
        PointsArray const& pts = path.getPath();
        if (pts.size() < 2)
            return false;
        for (size_t k = pts.size() - 1; k > 0; --k)
        {
            Vector3 const seg = pts[k - 1] - pts[k];   // walking back from the pack toward the raid
            float const len = seg.length();
            for (float d = 0.0f; d <= len; d += 5.0f)
            {
                Vector3 const q = pts[k] + seg * (len > 0.0f ? d / len : 0.0f);
                float const fromPack = target->GetDistance(q.x, q.y, q.z);
                if (fromPack < 40.0f)
                    continue;
                if (fromPack > 100.0f)
                    return false;
                if (IdleNearPoint(me, q.x, q.y, q.z, 35.0f, target) == 0 && !PatrolBossWalkNear(me, q.x, q.y, q.z, SuiTactic::On(me, SuiTactic::RouteRunner) ? kCampBossWalkGap : kBossWalkGap))
                {
                    cx = q.x; cy = q.y; cz = q.z;
                    return true;
                }
            }
        }
        return false;
    }

    // A routed pull is a raid leader's call: walk to the camp, gather, pull, back to the camp - no crowd, patrol
    // timing, corridor or ambush planning in between (those are what kept the raid waiting 150 min a night).
    bool RoutedApproach(Player* me, Pilot& pilot, Creature* target)
    {
        uint32 const step = AIBOT_UPDATE_INTERVAL;
        if (pilot.routed && !pilot.routeSpot && !target->IsInCombat())
        {
            pilot.pullX = target->GetPositionX();   // the call is the creature, wherever it walks
            pilot.pullY = target->GetPositionY();
            pilot.pullZ = target->GetPositionZ();
        }
        float const toCamp = me->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
        // a camp just off the navmesh: the walk ends a few yards short (R4W19 00:47 and 00:53, 8-14 yd, "could not be
        // reached") - stopped within 12 yd for 3 s is there; the camp becomes where the leader stands
        bool const shortOfIt = toCamp <= 12.0f && !me->IsMoving() && pilot.stuckMs >= 3000;
        if (shortOfIt)
        {
            pilot.campX = me->GetPositionX();
            pilot.campY = me->GetPositionY();
            pilot.campZ = me->GetPositionZ();
        }
        // ruling 59 (a): a puller staged at s54e's fight camp is at his camp for the window
        bool const staged = pilot.s54eStaging && target->GetDBTableGUIDLow() >= 91261 && target->GetDBTableGUIDLow() <= 91264;
        if (toCamp <= 4.0f || shortOfIt || staged)
        {
            if (!staged)
                me->StopMoving();
            // R4W23 17:38 (and R4W22 12:40): the pick-time InTheWay ran from the entrance; the walk from the camp to the imp
            // pack passed another imp pack (25 imps, 40/40). At the camp the walk is checked again from here.
            if (!Patrols(target))
                if (Creature* first = InTheWay(me, pilot, target))
                    if (first != target && !Patrols(first))
                    {
                        Note(pilot, me, "route %s: from the camp, %s (entry %u, spawn %u) stands on the walk to %s - it goes first",
                            pilot.routeStepId.c_str(), first->GetName(), first->GetEntry(), first->GetDBTableGUIDLow(), target->GetName());
                        pilot.target = first->GetObjectGuid();
                        pilot.targetEntry = first->GetEntry();
                        pilot.pullX = first->GetPositionX();
                        pilot.pullY = first->GetPositionY();
                        pilot.pullZ = first->GetPositionZ();
                        target = first;
                    }
            // [TACTICS] 2026-11-28 R5W2 n2 (ruling request 53): Baron Geddon's pickup blockers P91277 (13 yd from his walk) and
            // Annihilator 56735 (16 yd) are routed steps pulled from the drag camp (720,-712), 90 yd from his walk; the pull
            // waits for a window - him >= 110 yd from the blocker and walking off. Gated by SuiTactic::GeddonDrag.
            {
                uint32 const bg = target->GetDBTableGUIDLow();
                bool const s54e = bg >= 91261 && bg <= 91264;   // judge ruling 58: P91261 first, fought at (700,-745)
                float const fightX = s54e ? 700.0f : pilot.campX, fightY = s54e ? -745.0f : pilot.campY, fightZ = s54e ? -209.5f : pilot.campZ;
                if (target->GetMapId() == 409 && ((bg >= 91277 && bg <= 91279) || bg == 56735 || s54e))
                    if (Creature* ged = me->FindNearestCreature(12056, 600.0f, true))
                        if (!ged->IsInCombat() && SuiTactic::On(me, SuiTactic::GeddonDrag, ged))
                        {
                            if (pilot.blockWinTarget != pilot.target)
                            {
                                pilot.blockWinTarget = pilot.target;
                                pilot.blockWinLastG = 0.0f;
                                pilot.blockWinMs = 0;
                            }
                            // judge ruling 53 (1)-(2): the camp >= 50 yd from every part of his walk; the window projected as
                            // ruling 28 - from the camp to the pull spot (2 s shot) and back, he stays >= 40 yd from the puller
                            float const campGap = RouteGap(ged, fightX, fightY, fightZ);
                            float const px = pilot.routeSpot ? pilot.pullX : target->GetPositionX();
                            float const py = pilot.routeSpot ? pilot.pullY : target->GetPositionY();
                            float gd = 0.0f, mn = 0.0f;
                            bool open = campGap >= 50.0f &&
                                KiteWindow(me, ged, pilot.s54eStaging ? me->GetPositionX() : pilot.campX, pilot.s54eStaging ? me->GetPositionY() : pilot.campY,
                                    px, py, fightX, fightY, pilot.blockWinLastG, gd, mn);   // ruling request 59 (b): the window floor is 40 yd again (the puller abort matches it)
                            pilot.blockWinLastG = gd;
                            // (2) an idle patrol other than him within 60 yd of the target keeps the window closed
                            Creature* winWalker = nullptr;
                            {
                                std::list<Creature*> wn;
                                MaNGOS::AnyUnitInObjectRangeCheck wcheck(target, 60.0f);
                                MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> wsearch(wn, wcheck);
                                Cell::VisitGridObjects(target, wsearch, 60.0f);
                                for (Creature* c : wn)
                                    if (c != target && c != ged && c->IsAlive() && !c->IsInCombat() && c->IsHostileTo(me) && Patrols(c) &&
                                        !SamePack(target, c))
                                        winWalker = c;
                            }
                            if (open && winWalker)
                            {
                                open = false;
                                if (pilot.blockWinMs % 10000 < step)
                                    Note(pilot, me, "route %s: window held - %s walks %.0f yd from %s", pilot.routeStepId.c_str(),
                                        winWalker->GetName(), winWalker->GetDistance(target), target->GetName());
                            }
                            if (!open)
                            {
                                if (pilot.blockWinMs % 10000 < step)
                                    Note(pilot, me, "route %s: %s (spawn %u) waits for its window - camp %.0f yd from his walk, Baron Geddon %.0f yd from the pull spot (%.0f, %.0f), projected closest %.0f yd, the puller %.0f yd from him%s (ruling 53/59)",
                                        pilot.routeStepId.c_str(), target->GetName(), bg, campGap, gd, px, py, mn, me->GetDistance(ged),
                                        pilot.s54eStaging ? " (staged alone at the fight camp)" : "");
                                pilot.blockWinMs += step;
                                // [TACTICS] 2026-11-28 judge ruling 59 (a): for s54e the puller stages alone at the fight camp (700,-745),
                                // 55 yd off his walk; the raid holds at the wait camp (HoldForPull). Gated by SuiTactic::GeddonDrag.
                                if (s54e && SuiTactic::On(me, SuiTactic::GeddonDrag, ged))
                                {
                                    pilot.s54eStaging = true;
                                    if (me->GetDistance(fightX, fightY, fightZ) > 3.0f)
                                    {
                                        if (!me->IsMoving())
                                            me->GetMotionMaster()->MovePoint(0, fightX, fightY, fightZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
                                        return true;
                                    }
                                }
                                if (me->IsMoving())
                                    me->StopMoving();
                                return true;
                            }
                            pilot.s54eStaging = false;
                            Note(pilot, me, "route %s: window - camp %.0f yd from his walk, Baron Geddon %.0f yd from the pull spot (%.0f, %.0f) and walking off, projected closest %.0f yd, waited %u s - %s (spawn %u) pulled (ruling 53)",
                                pilot.routeStepId.c_str(), campGap, gd, px, py, mn, pilot.blockWinMs / 1000, target->GetName(), bg);
                            pilot.blockWinTarget.Clear();
                            pilot.blockWinActive = true;
                            pilot.timedBy = ged->GetObjectGuid();
                            pilot.timedCampGap = campGap;
                            if (s54e)
                            {
                                // judge ruling 58: the pack is fought at (700,-745), ~54 yd off his walk; the raid holds at the wait
                                // spot through the pull; the warrior puller raises Shield Wall (871) at the shot - the pack runs 12 yd/s
                                pilot.hasFightCamp = true;
                                pilot.fightCampX = fightX; pilot.fightCampY = fightY; pilot.fightCampZ = fightZ;
                                if (me->GetClass() == CLASS_WARRIOR && me->HasSpell(871))
                                {
                                    SpellCastResult const sw = me->CastSpell(me, 871, false);
                                    Note(pilot, me, "route %s: s54e - Shield Wall at the pull (result %u), fight camp (%.0f, %.0f) %.0f yd off his walk (ruling 58)",
                                        pilot.routeStepId.c_str(), uint32(sw), fightX, fightY, campGap);
                                }
                            }
                        }
            }
            pilot.hopBlocked = false;
            pilot.phase = Phase::Pull;
            pilot.gatherMs = 0;
            pilot.patrolWaitMs = 5000;     // a patrol passing the target is waited out 40 s at most (8 s let Surger R56849 into P56729, R4W26 08:26)
            pilot.assistWaitMs = 60000;    // no standing in shot range for a neighbour to wander off
            if (!pilot.routeSpot)
                pilot.walkerTimedOut[pilot.target] = WorldTimer::getMSTime();   // a walker is closed on, not waited for
            pilot.stuckMs = 0;
            pilot.pullShotMs = 0;
            pilot.bestDist = me->GetDistance(pilot.pullX, pilot.pullY, pilot.pullZ);
            return true;
        }
        if (toCamp < pilot.bestDist - 3.0f || Moved(me, pilot))
        {
            pilot.bestDist = std::min(pilot.bestDist, toCamp);
            pilot.stuckMs = 0;
        }
        else if ((pilot.stuckMs += step) >= kStuckMs)
        {
            SkipRouted(me, pilot, "the camp could not be reached");
            pilot.phase = Phase::Idle;
            pilot.target.Clear();
            pilot.planned = false;
            return false;
        }
        // [TACTICS] 2026-11-28 judge ruling 86 (68 with both hounds): while Garr or either room hound lives, a routed walk to a camp
        // keeps reach + 7 from each hound's projected position and from Garr's ring, else it waits. Gated by SuiTactic::GarrTanksAtCamp.
        if (me->GetMapId() == 409 && WorldTimer::getMSTime() - pilot.walkRoomMs >= 3000)
        {
            pilot.walkRoomMs = WorldTimer::getMSTime();
            Creature* gc = nullptr;
            float gx = 0.0f, gy = 0.0f, gz = 0.0f;
            bool const garrUp = SpawnState(me, 56609, gc, gx, gy, gz) != 0;
            if (garrUp && gc && SuiTactic::On(me, SuiTactic::GarrTanksAtCamp, gc))
            {
                PathInfo wp(me);
                wp.calculate(pilot.campX, pilot.campY, pilot.campZ, false);
                auto const& pts = wp.getPath();
                float worst = 1e9f;
                char const* by = "-";
                float len = 0.0f;
                for (size_t i = 0; i < pts.size(); ++i)
                {
                    if (i)
                        len += (pts[i] - pts[i - 1]).length();
                    float const tAt = len / 7.0f;
                    for (uint32 hg : {56855u, 56857u})
                    {
                        Creature* h = nullptr;
                        if (SpawnState(me, hg, h, gx, gy, gz) == 1 && h && !h->IsInCombat())
                        {
                            float const m = ProjectedClosest(h, pts[i].x, pts[i].y, tAt + 5.0f) - (AggroReach(me, h) + 7.0f);
                            if (m < worst)
                            {
                                worst = m;
                                by = "a room hound";
                            }
                        }
                    }
                    if (WaypointPath const* gw = sWaypointMgr.GetDefaultPath(12057, 56609))
                        for (auto const& node : *gw)
                        {
                            float const m = std::hypot(node.second.x - pts[i].x, node.second.y - pts[i].y) - 10.0f - (AggroReach(me, gc) + 7.0f);
                            if (m < worst)
                            {
                                worst = m;
                                by = "Garr's ring";
                            }
                        }
                }
                bool const fresh = pilot.walkRoomTarget != pilot.target;
                pilot.walkRoomTarget = pilot.target;
                if (worst < 0.0f)
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK-ROOM] %s: WAIT - the walk to camp (%.0f, %.0f) for %s passes %.0f yd inside reach+7 of %s (ruling 86)",
                        me->GetName(), pilot.campX, pilot.campY, target->GetName(), -worst, by);
                    if (me->IsMoving())
                        me->StopMoving();
                    return true;
                }
                if (fresh && worst < 200.0f)
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK-ROOM] %s: clear - the walk to camp (%.0f, %.0f) for %s keeps %.0f yd past reach+7 (closest: %s) (ruling 86)",
                        me->GetName(), pilot.campX, pilot.campY, target->GetName(), worst, by);
            }
        }
        // [TACTICS] 2026-11-29 judge ruling 129 (1): the walk to the camp is checked at each issue and every 3 s under way (live) -
        // a via point walks first, a refusal ends this pick in its act (WalkGuard). Gated by SuiTactic::WalkClearOfPacks.
        if ((SuiTactic::On(me, SuiTactic::WalkClearOfPacks) || SuiTactic::On(me, SuiTactic::WalkDeferredPacks)) && (!me->IsMoving() || WorldTimer::getMSTime() - pilot.walkCheckMs >= 3000))
        {
            pilot.walkCheckMs = WorldTimer::getMSTime();
            float wx = pilot.campX, wy = pilot.campY, wz = pilot.campZ;
            int const g = WalkGuard(me, pilot, target, WalkStepSpawns(me, pilot.routeStepId), wx, wy, wz, "camp", true);
            if (g >= 2)
                return false;
            if (g == 1)
            {
                float dx = 0.0f, dy = 0.0f, dz = 0.0f;
                if (!me->IsMoving() || !me->GetMotionMaster()->GetDestination(dx, dy, dz) || std::hypot(dx - wx, dy - wy) > 3.0f)
                    me->GetMotionMaster()->MovePoint(0, wx, wy, wz, MOVE_PATHFINDING | MOVE_RUN_MODE);
                pilot.moveCooldownMs = 3000;
                return true;
            }
        }
        if (pilot.moveCooldownMs > step)
            pilot.moveCooldownMs -= step;
        else if (!me->IsMoving())
        {
            pilot.moveCooldownMs = 3000;
            me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
        }
        return true;
    }

    // People rest for the healers' mana and for real wounds, not until every bar is full.
    bool HumanReady(Player* me, Readiness const& ready)
    {
        if (ready.inCombat || ready.dead || ready.far || ready.unsettled)
            return false;
        Group* group = me->GetGroup();
        if (!group)
            return ready.Ready();
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
        {
            Player* m = itr->getSource();
            if (!m || !m->IsInWorld() || !m->IsInMap(me) || !m->IsAlive())
                continue;
            AiBotAI* ai = dynamic_cast<AiBotAI*>(m->AI());
            uint8 const role = ai ? ai->GetCombatActiveRole() : 0;
            if (role == ROLE_HEALER && UsesMana(m) && m->GetPowerPercent(POWER_MANA) < 45.0f)
                return false;
            if (role == ROLE_TANK && m->GetHealthPercent() < 80.0f)
                return false;
            if (m->GetHealthPercent() < 50.0f)
                return false;
        }
        return true;
    }

    // [TACTICS-SCOPE-EXEMPT: pull correctness, every pull] judge rulings 101 (2) / 104 (b) / 105 (2): a puller move toward (dx, dy, dz)
    // of a stationary group (reach from each member's current position or home, the nearer): it stops at reach+3 when there is sight
    // there; without sight it goes on (1 yd samples) to the first point with sight, never inside reach+1. dx/dy/dz become the stop
    // point; `by` the member. False when reach+1 is under 1.5 yd away with no sight point before it. Already inside reach+1: unchanged.
    bool WalkOutClamp(Player* me, Creature* target, float& dx, float& dy, float& dz, Creature*& by, float& ahead)
    {
        by = nullptr;
        ahead = 0.0f;
        std::vector<GroupBody> g;
        GroupBodies(target, g);
        if (WalkOutBar(me, target, g, me->GetPositionX(), me->GetPositionY()) < 0.5f)
            return true;   // already inside the bar (ruling 88: no crossing)
        float ox = 0.0f, oy = 0.0f, oz = 0.0f;
        target->GetLosCheckPosition(ox, oy, oz);
        auto sight = [&](Vector3 const& q)
        {
            return std::hypot(q.x - target->GetPositionX(), q.y - target->GetPositionY()) - target->GetObjectBoundingRadius() -
                me->GetObjectBoundingRadius() <= 29.0f && me->IsWithinLOSAtPosition(q.x, q.y, q.z, ox, oy, oz, true, 0.0f);
        };
        std::vector<Vector3> line;
        {
            PathInfo path(me);
            path.calculate(dx, dy, dz, false);
            PointsArray const& pts = path.getPath();
            if (pts.size() >= 2 && !(path.getPathType() & PATHFIND_NOPATH))
                line.assign(pts.begin(), pts.end());
        }
        if (line.size() < 2)
            line = { Vector3(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()), Vector3(dx, dy, dz) };
        line.front() = Vector3(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
        Vector3 last = line.front();
        float walked = 0.0f;
        for (size_t k = 1; k < line.size(); ++k)
        {
            Vector3 const seg = line[k] - line[k - 1];
            float const len = seg.length();
            for (float d = 1.0f; d < len + 1.0f; d += 1.0f)
            {
                Vector3 const q = line[k - 1] + seg * (len > 0.01f ? std::min(1.0f, d / len) : 1.0f);
                Creature* nb = nullptr;
                float const bar = WalkOutBar(me, target, g, q.x, q.y, &nb);
                float const m3 = std::hypot(target->GetPositionX() - q.x, target->GetPositionY() - q.y) - (AggroReach(me, target) + 3.0f);
                if (bar < 0.5f)   // the hybrid bar (ruling 106): never inside
                {
                    by = nb;
                    ahead = walked + std::min(d, len);
                    if (ahead < 1.5f)
                        return false;
                    dx = last.x; dy = last.y; dz = last.z;
                    return true;
                }
                if (m3 < 0.5f && sight(q))   // inside the target's reach+3 with sight: stop there, the shot comes from it
                {
                    by = target;
                    ahead = walked + std::min(d, len);
                    dx = q.x; dy = q.y; dz = q.z;
                    return true;
                }
                last = q;
            }
            walked += len;
        }
        return true;
    }

    // [TACTICS-SCOPE-EXEMPT: pull correctness, every pull] judge ruling 101 (2): the refusal - logged, the target skipped 3 min, a routed
    // step skipped like ruling 76's close-in refusal
    void WalkOutRefuse(Player* me, Pilot& pilot, Creature* target, Creature* by, float ahead)
    {
        float bd = 0.0f;
        char const* kind = "?";
        if (by)
        {
            std::vector<GroupBody> g;
            GroupBodies(target, g);
            for (GroupBody const& b : g)
                if (b.c == by)
                {
                    bd = std::min(std::hypot(by->GetPositionX() - me->GetPositionX(), by->GetPositionY() - me->GetPositionY()),
                        std::hypot(b.hx - me->GetPositionX(), b.hy - me->GetPositionY()));
                    kind = by == target ? "the target, reach+1" : b.linked ? "a linked pack-mate, reach" : "an unlinked neighbour, reach+7";
                }
        }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PULL] %s: walk-out would cross the bar of %s (spawn %u, %s: %.1f yd from him, reach %.1f) %.1f yd ahead with no sight from the target's reach+3 in - %s (spawn %u) %.0f yd: refused, skipped 3 min (ruling 101/105/106)",
            me->GetName(), by ? by->GetName() : "?", by ? by->GetDBTableGUIDLow() : 0, kind, bd, by ? AggroReach(me, by) : 0.0f, ahead,
            target->GetName(), target->GetDBTableGUIDLow(), me->GetDistance(target));
        pilot.skip[pilot.target] = WorldTimer::getMSTime() + 3 * 60 * 1000;
        if (pilot.routed)
            SkipRouted(me, pilot, "the walk-out would cross reach+3 of the target's group (ruling 101)");
        pilot.phase = Phase::Idle;
        pilot.target.Clear();
        pilot.planned = false;
        if (me->IsMoving())
            me->StopMoving();
        MoveToSafe(me, pilot);
    }

    // [TACTICS-SCOPE-EXEMPT: pull correctness, every pull] judge ruling 101 (2): a puller move toward the spot or the target of a
    // stationary group, clamped outside reach+3; false = refused (the caller returns false)
    bool ClampedPullMove(Player* me, Pilot& pilot, Creature* target, float x, float y, float z, uint32 flags)
    {
        // [TACTICS] 2026-11-28 judge ruling 106: the walk-out bar is a row of its own - off in sui-tactics-off.txt = fallback (d), the
        // move goes as before 101. Gated by SuiTactic::WalkOutReach.
        if (!pilot.kite && !Patrols(target) && !target->IsInCombat() && RangedPullSpell(me) && SuiTactic::On(me, SuiTactic::WalkOutReach))
        {
            Creature* by = nullptr;
            float ahead = 0.0f;
            if (!WalkOutClamp(me, target, x, y, z, by, ahead))
            {
                if (me->GetDistance(target) <= 29.0f && me->IsWithinLOSInMap(target))
                    return true;   // a shot from here: the cast takes it
                WalkOutRefuse(me, pilot, target, by, ahead);
                return false;
            }
            if (by)
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PULL] %s: walk-out toward %s (spawn %u) stops %.0f yd ahead at (%.0f, %.0f) - sight inside its reach+3, or the bar of %s (spawn %u) (ruling 101/105/106)",
                    me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), ahead, x, y, by->GetName(), by->GetDBTableGUIDLow());
        }
        // [TACTICS] 2026-11-29 judge ruling 129 (1): the walk out to the pull spot keeps reach + 7 from every OTHER idle pack (the
        // target's own group is the bar above). Gated by SuiTactic::WalkClearOfPacks (inside WalkGuard).
        if (!target->IsInCombat() && (SuiTactic::On(me, SuiTactic::WalkClearOfPacks) || SuiTactic::On(me, SuiTactic::WalkDeferredPacks)))
        {
            float const sx = x, sy = y, sz = z;
            if (WalkGuard(me, pilot, target, WalkStepSpawns(me, pilot.routeStepId), x, y, z, "pull spot", true) >= 2)
                return false;
            // [TACTICS] 2026-11-29 judge ruling 155 (1): and the walk back from it. Gated by SuiTactic::WalkDeferredPacks (inside).
            if (pilot.routed && WalkReturnGuard(me, pilot, target, WalkStepSpawns(me, pilot.routeStepId), sx, sy, sz) >= 2)
                return false;
        }
        me->GetMotionMaster()->MovePoint(0, x, y, z, flags);
        return true;
    }

    // [TACTICS] 2026-11-29 judge ruling 136 (R5W6 MC n1, one try): the imp room's Lava Surgers 56841/56842/56843 - ruling 134's ETA
    // GO fired 3 laps "past its tag point" (the ETA model is wrong for this walker). Now a stationary ambush: the puller walks alone to the
    // shot spot (the raid holds at the camp) once the spot checks clear - idle creatures >= reach+7, every point of the Surger's walk >=
    // its reach+3, every other walker's walk >= 60 yd - and stands there; he shoots in the tick the live trigger passes (the tag margins
    // from the Surger's live position with the 134 bar, sight, 29 yd, the Surger moving away from or across the nearest imp, never
    // toward it), then the run to the camp with Shield Wall (871). 6 min or 3 laps with no legal moment: give up, step stays deferred.
    // Gated by SuiTactic::WalkerFirstTag; every other walker keeps ruling 100 (A)'s timing.
    bool WalkerAmbush(Player* me, Pilot& pilot, Creature* target, uint32 shot, uint32 step)
    {
        if (!SuiTactic::On(me, SuiTactic::WalkerFirstTag, target))
            return false;   // the caller gates it too
        uint32 const nowMs = WorldTimer::getMSTime();
        float const toSpot = me->GetDistance(pilot.pullX, pilot.pullY, pilot.pullZ);
        float const toCamp = me->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
        auto defer = [&](char const* tag, char const* why)
        {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AMBUSH] %s after %u s: %s - %s (spawn %u): %s - back the way he came, step %s stays deferred (ruling 136)",
                tag, pilot.ambushStandMs / 1000, me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), why, pilot.walkerFirstFor.c_str());
            // [TACTICS] 2026-11-29 judge ruling 144 (3): three give-ups on one walker send its steps to the ruling 105 restore (hold, then
            // pull at the 55 s cap) - it is never the (A) pick again, so it never loops. Gated by SuiTactic::WalkerFirstTag (caller).
            {
                uint32 const gs = target->GetDBTableGUIDLow();
                uint32 const gn = ++pilot.ambushGiveUps[gs];
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AMBUSH] %s: %s (spawn %u) give-up %u of 3%s (ruling 144 (3))", me->GetName(),
                    target->GetName(), gs, gn, gn >= 3 ? " - its steps take the ruling 105 restore (hold, then pull at the 55 s cap)" : "");
                if (gn >= 3 && SuiTactic::On(me, SuiTactic::WalkerFirstTag, target))
                    pilot.noTagWalkers.insert(gs);
            }
            pilot.walkerFirst = 0;
            pilot.walkerTag = false;
            pilot.walkerGo = false;
            pilot.skip[pilot.target] = nowMs + 5 * 60 * 1000;
            pilot.ambushTarget.Clear();
            pilot.phase = Phase::Idle;
            pilot.target.Clear();
            pilot.planned = false;
            pilot.routed = false;
            if (me->IsMoving())
                me->StopMoving();
            me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
            return false;
        };
        if (pilot.ambushFiredMs)
        {
            // shot taken: the normal run back to the camp (when this pull is still driven from here)
            if (target->IsInCombat() && !pilot.ambushRun)
            {
                pilot.ambushRun = true;
                me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
            }
            return true;
        }
        if (!shot)
            return defer("GIVE UP", "no ranged pull spell");
        std::list<Creature*> near;
        if (!pilot.walkerGo)
        {
            if (toCamp > 4.0f)
            {
                if (!me->IsMoving())
                    me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
                return true;
            }
            if (me->IsMoving())
                me->StopMoving();
            // the shot spot, checked before the walk
            WalkerNear(me, target, near);
            float sx = pilot.pullX, sy = pilot.pullY, sz = pilot.pullZ;
            float worst = 1e9f, worstD = 0.0f;
            Creature* by = nullptr;
            char const* why = "-";
            float const sReach = AggroReach(me, target) + 3.0f;
            float walkGap = 1e9f;
            auto spotCheck = [&](float x, float y, float z)
            {
                worst = 1e9f; worstD = 0.0f; by = nullptr; why = "-";
                auto worse = [&](float m, Creature* c, float d, char const* w)
                {
                    if (m < worst) { worst = m; by = c; worstD = d; why = w; }
                };
                for (Creature* c : near)
                {
                    if (c == target || !c->IsAlive() || c->IsInCombat() || c->IsTotem() || c->GetCreatureType() == CREATURE_TYPE_CRITTER ||
                        !c->IsHostileTo(me) || std::fabs(c->GetPositionZ() - z) >= 15.0f)
                        continue;
                    if (Patrols(c))
                    {
                        float const d = std::min(RouteGap(c, x, y, z), std::hypot(c->GetPositionX() - x, c->GetPositionY() - y));
                        worse(d - 60.0f, c, d, "other walker's walk to the spot (60)");
                    }
                    else
                    {
                        float const d = std::hypot(c->GetPositionX() - x, c->GetPositionY() - y);
                        worse(d - (AggroReach(me, c) + 7.0f), c, d, "idle creature to the spot (reach+7)");
                    }
                }
                walkGap = 1e9f;
                ForEachRoutePoint(target, [&](float rx, float ry, float) { walkGap = std::min(walkGap, std::hypot(rx - x, ry - y)); });
                worse(walkGap - sReach, target, walkGap, "the Surger's walk to the spot (its reach+3)");
            };
            spotCheck(sx, sy, sz);
            // [TACTICS] 2026-11-29 judge rulings 137/138: the planned spot inside the Surger's walk (reach+3) slides outward from the tag
            // point along the tag -> spot line, 1 yd steps, while the tag stays within Shoot range (29 yd + both combat reaches, centre
            // to centre); the first spot clearing every check, with ground, sight to the tag and a path from the camp, is taken.
            // Gated by SuiTactic::WalkerFirstTag.
            if (worst < 0.0f && walkGap < sReach && SuiTactic::On(me, SuiTactic::WalkerFirstTag, target))
            {
                float const tx = pilot.ambushX, ty = pilot.ambushY, tz = pilot.ambushZ;
                float const len = std::hypot(sx - tx, sy - ty);
                float const maxC = 29.0f + me->GetCombatReach() + target->GetCombatReach();
                float const ox = sx, oy = sy, oz = sz;
                bool slid = false;
                if (len > 0.5f)
                {
                    float const ux = (sx - tx) / len, uy = (sy - ty) / len;
                    for (float d = len + 1.0f; d <= maxC + 20.0f && !slid; d += 1.0f)
                    {
                        float nx = tx + ux * d, ny = ty + uy * d, nz = oz + 2.0f;
                        me->UpdateAllowedPositionZ(nx, ny, nz);
                        if (std::fabs(nz - oz) > 8.0f)
                            continue;
                        // [TACTICS] 2026-11-29 judge ruling 144 (3): the slide applies to the tag point too - any live walker position in
                        // range triggers, so a spot past the tag's range is taken when some point of the walk is in Shoot range and sight.
                        // Gated by SuiTactic::WalkerFirstTag.
                        bool inReach = d <= maxC && me->GetMap()->isInLineOfSight(nx, ny, nz + 2.0f, tx, ty, tz + 2.0f);
                        if (!inReach && SuiTactic::On(me, SuiTactic::WalkerFirstTag, target))
                            ForEachRoutePoint(target, [&](float rx, float ry, float rz)
                            {
                                if (!inReach && std::hypot(rx - nx, ry - ny) <= maxC &&
                                    me->GetMap()->isInLineOfSight(nx, ny, nz + 2.0f, rx, ry, rz + 2.0f))
                                    inReach = true;
                            });
                        if (!inReach)
                            continue;
                        spotCheck(nx, ny, nz);
                        if (worst < 0.0f)
                            continue;
                        PathInfo path(me);
                        path.calculate(Vector3(pilot.campX, pilot.campY, pilot.campZ), Vector3(nx, ny, nz), false);
                        if (path.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE))
                            continue;
                        slid = true;
                        sx = nx; sy = ny; sz = nz;
                        pilot.pullX = nx; pilot.pullY = ny; pilot.pullZ = nz;
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AMBUSH] shot spot slid from (%.0f, %.0f) to (%.0f, %.0f): walk gap %.1f yd (reach+3 %.1f), shot range to the tag %.1f yd (max %.1f) (ruling 138)",
                            ox, oy, nx, ny, walkGap, sReach, d, maxC);
                    }
                }
                if (!slid)
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AMBUSH] shot spot (%.0f, %.0f): no slid spot out to %.1f yd from the tag (%.0f, %.0f) clears every check (ruling 138)",
                        ox, oy, maxC, tx, ty);
                    spotCheck(ox, oy, oz);
                }
            }
            if (worst < 0.0f)
            {
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AMBUSH] %s: shot spot (%.0f, %.0f) REFUSED for %s (spawn %u): clearance %.1f yd - %s (spawn %u) %.1f yd (%s) (ruling 136)",
                    me->GetName(), sx, sy, target->GetName(), target->GetDBTableGUIDLow(), worst, by ? by->GetName() : "-",
                    by ? by->GetDBTableGUIDLow() : 0, worstD, why);
                return defer("REFUSED", "the shot spot failed its check");
            }
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AMBUSH] %s: shot spot (%.0f, %.0f) checks clear for %s (spawn %u): clearance %.1f yd - %s (spawn %u) %.1f yd (%s); walking out alone (ruling 136)",
                me->GetName(), sx, sy, target->GetName(), target->GetDBTableGUIDLow(), worst, by ? by->GetName() : "-",
                by ? by->GetDBTableGUIDLow() : 0, worstD, why);
            pilot.walkerGo = true;
            pilot.walkerSpotMs = 0;
            pilot.ambushStandMs = 0;
            me->GetMotionMaster()->MovePoint(0, pilot.pullX, pilot.pullY, pilot.pullZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
            return true;
        }
        if (toSpot > 2.5f && !pilot.ambushWaitLogged)
        {
            pilot.walkerSpotMs += step;
            if (!me->IsMoving())
                me->GetMotionMaster()->MovePoint(0, pilot.pullX, pilot.pullY, pilot.pullZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
            if (pilot.walkerSpotMs > 30000)
                return defer("GIVE UP", "the shot spot was not reached in 30 s");
            return true;
        }
        if (me->IsMoving())
            me->StopMoving();
        if (!pilot.ambushWaitLogged)
        {
            pilot.ambushWaitLogged = true;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AMBUSH] %s: at the shot spot (%.0f, %.0f) for %s (spawn %u) - waiting",
                me->GetName(), pilot.pullX, pilot.pullY, target->GetName(), target->GetDBTableGUIDLow());
        }
        pilot.ambushStandMs += step;
        float routeLen = 0.0f, fx = 0.0f, fy = 0.0f, lx = 0.0f, ly = 0.0f;
        bool first = true;
        ForEachRoutePoint(target, [&](float x, float y, float)
        {
            if (first) { fx = x; fy = y; first = false; }
            else routeLen += std::hypot(x - lx, y - ly);
            lx = x; ly = y;
        });
        if (!first)
            routeLen += std::hypot(fx - lx, fy - ly);
        // [TACTICS] 2026-11-29 judge ruling 144 (3): REAL laps - the yards the walker really walked against its loop length, or the time
        // stood against loop length / speed (the larger); give up at 3 laps or 6 min. Gated by SuiTactic::WalkerFirstTag.
        if (pilot.ambushHavePrev && SuiTactic::On(me, SuiTactic::WalkerFirstTag, target))
            pilot.ambushTravel += std::min(20.0f, std::hypot(target->GetPositionX() - pilot.ambushPrevX, target->GetPositionY() - pilot.ambushPrevY));
        float const lapS = routeLen / std::max(1.0f, target->GetSpeed(MOVE_WALK));
        float const lapsWalked = routeLen > 10.0f ? pilot.ambushTravel / routeLen : 0.0f;
        float const lapsTimed = lapS > 10.0f ? pilot.ambushStandMs / 1000.0f / lapS : 0.0f;
        uint32 const laps = uint32(std::max(lapsWalked, lapsTimed));
        if (laps > pilot.ambushLapsLogged)
        {
            pilot.ambushLapsLogged = laps;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AMBUSH] LAP %u - %s (spawn %u): walked %.0f yd of a %.0f yd loop (%.2f laps), stood %u s against a %.0f s loop (%.2f laps) (ruling 144 (3))",
                laps, target->GetName(), target->GetDBTableGUIDLow(), pilot.ambushTravel, routeLen, lapsWalked, pilot.ambushStandMs / 1000, lapS, lapsTimed);
        }
        if (pilot.ambushStandMs > 360000 || laps >= 3)
            return defer("GIVE UP", pilot.ambushStandMs > 360000 ? "6 min without a legal moment" : "3 real laps without a legal moment");
        // the live trigger
        float const px = target->GetPositionX(), py = target->GetPositionY();
        float const vx = pilot.ambushHavePrev ? px - pilot.ambushPrevX : 0.0f, vy = pilot.ambushHavePrev ? py - pilot.ambushPrevY : 0.0f;
        pilot.ambushPrevX = px;
        pilot.ambushPrevY = py;
        pilot.ambushHavePrev = true;
        WalkerNear(me, target, near);
        WalkerTagCheck chk;
        WalkerTagMargins(me, target, near, px, py, pilot.pullX, pilot.pullY, pilot.campX, pilot.campY, target->GetPositionZ(), false, true, chk);
        Creature* imp = nullptr;
        float impD = 1e9f;
        uint32 const aws = target->GetDBTableGUIDLow();
        bool const impRoomW = aws == 56841 || aws == 56842 || aws == 56843;   // ruling 144 (3): other walkers - the nearest idle pack member
        for (Creature* c : near)
            if ((impRoomW ? c->GetEntry() == 11669 : (c != target && !Patrols(c) && c->IsHostileTo(me) && !c->IsTotem() &&
                    c->GetCreatureType() != CREATURE_TYPE_CRITTER)) && c->IsAlive() && !c->IsInCombat())
            {
                float const d = std::hypot(c->GetPositionX() - px, c->GetPositionY() - py);
                if (d < impD) { impD = d; imp = c; }
            }
        float const vl = std::hypot(vx, vy);
        float cosA = 0.0f;
        if (imp && vl > 0.05f && impD > 0.1f)
            cosA = (vx * (imp->GetPositionX() - px) + vy * (imp->GetPositionY() - py)) / (vl * impD);
        bool const moving = vl > 0.05f;
        bool const heading = moving && cosA <= 0.0f;
        float const dist = me->GetCombatDistance(target);   // ruling 138: Shoot's own range check
        bool const inShot = dist <= 29.0f && me->IsWithinLOSInMap(target);
        bool const fire = chk.margin >= 0.0f && inShot && heading;
        if (!fire)
        {
            if (nowMs - pilot.ambushLogMs >= 15000)
            {
                pilot.ambushLogMs = nowMs;
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AMBUSH] hold +%u s: %s at (%.0f, %.0f) %.0f yd%s, clearance %.1f yd - %s (spawn %u) %.1f yd (%s), %s",
                    pilot.ambushStandMs / 1000, target->GetName(), px, py, dist, inShot ? "" : " (no sight/range)", chk.margin,
                    chk.by ? chk.by->GetName() : "-", chk.by ? chk.by->GetDBTableGUIDLow() : 0, chk.byDist, chk.why,
                    !moving ? "standing" : cosA > 0.0f ? "moving toward an imp" : "moving away/crosswise");
            }
            return true;
        }
        if (me->IsNonMeleeSpellCasted(false))
            return true;
        if (!pilot.ambushWall && me->GetClass() == CLASS_WARRIOR && me->HasSpell(871))
        {
            pilot.ambushWall = true;
            SpellCastResult const sw = me->CastSpell(me, 871, false);
            Note(pilot, me, "%s: Shield Wall at the ambush shot (result %u) (ruling 136)", target->GetName(), uint32(sw));
        }
        me->SetFacingToObject(target);
        SpellCastResult const res = me->CastSpell(target, shot, false);
        if (res == SPELL_CAST_OK)
        {
            pilot.ambushFiredMs = nowMs;
            pilot.walkerFirst = 0;   // taken: the step it blocked comes back after this fight
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AMBUSH] SHOT at +%u s: Surger at (%.0f, %.0f), clearance %.1f yd, worst %s %.1f yd, %s",
                pilot.ambushStandMs / 1000, px, py, chk.margin, chk.by ? chk.by->GetName() : "-", chk.byDist,
                cosA < -0.5f ? "moving away" : "crosswise");
        }
        else
            Note(pilot, me, "ambush shot at %s failed (result %u) - the trigger is checked again", target->GetName(), uint32(res));
        return true;
    }

    // judge ruling 100 (A): the tag-point pull of a walker routed first (the caller gates it: SuiTactic::WalkerFirstTag)
    bool WalkerTagPull(Player* me, Pilot& pilot, Creature* target, uint32 shot, uint32 step)
    {
        {
            // [TACTICS] 2026-11-29 judge ruling 136: the imp room's Surgers take the stationary ambush. Gated by SuiTactic::WalkerFirstTag.
            // [TACTICS] 2026-11-29 judge ruling 144 (3) (W7 05:37-05:44: "LAP 1/2/3" within 18 s, "GO ... walked past its tag point
            // 1 s later"): EVERY (A) walker takes the ambush; the ETA/GO walk below is no longer reached. Gated by SuiTactic::WalkerFirstTag.
            if (SuiTactic::On(me, SuiTactic::WalkerFirstTag, target))
                return WalkerAmbush(me, pilot, target, shot, step);
        }
        uint32 const nowMs = WorldTimer::getMSTime();
        float const dist = me->GetDistance(target);
        float const atPoint = target->GetDistance(pilot.ambushX, pilot.ambushY, pilot.ambushZ);
        float const toSpot = me->GetDistance(pilot.pullX, pilot.pullY, pilot.pullZ);
        float const toCamp = me->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
        float const outS = std::hypot(pilot.pullX - pilot.campX, pilot.pullY - pilot.campY) / 7.0f + 1.0f;
        float const eta = WalkerEta(target, pilot.ambushX, pilot.ambushY);
        bool const logNow = nowMs - pilot.walkerLogMs >= 15000;
        auto lapOver = [&](char const* why)
        {
            ++pilot.walkerLaps;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER-A] %s: LAP %u - %s (spawn %u): %s - back to the camp (ruling 100 A)",
                me->GetName(), pilot.walkerLaps, target->GetName(), target->GetDBTableGUIDLow(), why);
            pilot.walkerGo = false;
            pilot.walkerHeldLap = false;
            pilot.walkerSpotMs = 0;
            me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
        };
        if (!shot || pilot.walkerLaps >= 3 || pilot.ambushWaitMs > 600000)
        {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER-A] %s: GIVE UP - %s (spawn %u): %s - step %s stays deferred (ruling 100 A)",
                me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), !shot ? "no ranged pull spell" :
                pilot.walkerLaps >= 3 ? "three laps without a clear shot" : "10 min without a clear shot", pilot.walkerFirstFor.c_str());
            pilot.walkerFirst = 0;
            pilot.walkerTag = false;
            pilot.walkerGo = false;
            pilot.skip[pilot.target] = nowMs + 5 * 60 * 1000;
            pilot.ambushTarget.Clear();
            pilot.phase = Phase::Idle;
            pilot.target.Clear();
            pilot.planned = false;
            pilot.routed = false;
            if (me->IsMoving())
                me->StopMoving();
            MoveToSafe(me, pilot);
            return false;
        }
        WalkerTagCheck chk;
        if (!pilot.walkerGo)
        {
            // at the camp until the walker's projected arrival at the tag point matches the walk out
            if (toCamp > 4.0f)
            {
                if (!me->IsMoving())
                    me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
                return true;
            }
            if (me->IsMoving())
                me->StopMoving();
            if (eta > outS + 4.0f || eta < outS - 4.0f)
            {
                if (pilot.walkerHeldLap)
                    lapOver("its go window passed with the trip not clear");
                else if (logNow)
                {
                    pilot.walkerLogMs = nowMs;
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER-A] %s: WAIT - %s (spawn %u) %.0f s from its tag point (%.0f, %.0f), the walk out %.0f s (ruling 100 A)",
                        me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), std::min(eta, 999.0f), pilot.ambushX, pilot.ambushY, outS);
                }
                return true;
            }
            WalkerTagLive(me, target, pilot, true, chk);
            if (chk.margin < 0.0f)
            {
                if (!pilot.walkerHeldLap || logNow)
                {
                    pilot.walkerLogMs = nowMs;
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER-A] %s: HELD - %s (spawn %u) %.0f s from its tag point: clearance %.1f yd - %s (spawn %u) %.1f yd (%s) (ruling 100 A)",
                        me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), eta, chk.margin, chk.by ? chk.by->GetName() : "-",
                        chk.by ? chk.by->GetDBTableGUIDLow() : 0, chk.byDist, chk.why);
                }
                pilot.walkerHeldLap = true;
                return true;
            }
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER-A] %s: GO - %s (spawn %u) %.0f s from its tag point (%.0f, %.0f), the walk out %.0f s to (%.0f, %.0f); clearance %.1f yd - %s (spawn %u) %.1f yd (%s) (ruling 100 A)",
                me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), eta, pilot.ambushX, pilot.ambushY, outS, pilot.pullX, pilot.pullY,
                chk.margin, chk.by ? chk.by->GetName() : "-", chk.by ? chk.by->GetDBTableGUIDLow() : 0, chk.byDist, chk.why);
            pilot.walkerGo = true;
            pilot.walkerHeldLap = false;
            pilot.walkerSpotMs = 0;
            me->GetMotionMaster()->MovePoint(0, pilot.pullX, pilot.pullY, pilot.pullZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
            return true;
        }
        if (dist < 16.0f)
        {
            lapOver("it came within 16 yd before the tag");
            return true;
        }
        if (eta > outS + 25.0f && atPoint > 12.0f)
        {
            lapOver("it walked past its tag point");
            return true;
        }
        pilot.walkerSpotMs += step;
        if (toSpot > 2.5f)
        {
            if (!me->IsMoving())
                me->GetMotionMaster()->MovePoint(0, pilot.pullX, pilot.pullY, pilot.pullZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
            if (pilot.walkerSpotMs > 30000)
                lapOver("the shot spot was not reached in 30 s");
            return true;
        }
        if (me->IsMoving())
            me->StopMoving();
        if (pilot.walkerSpotMs > 45000)
        {
            lapOver("45 s out without the walker at its tag point");
            return true;
        }
        if (atPoint > 7.0f)
            return true;   // not at its tag point yet: never chased, never closed in on
        bool const inShot = dist <= 30.0f && me->IsWithinLOSInMap(target);
        WalkerTagLive(me, target, pilot, false, chk);
        bool const fire = inShot && chk.margin >= 0.0f;
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[SHOT-CHECK] %s: %s - %s (spawn %u) at its tag point (%.0f yd off it), %.0f yd%s; clearance %.1f yd - %s (spawn %u) %.1f yd (%s) (ruling 69, 100 A)",
            me->GetName(), fire ? "FIRE" : "REFUSED", target->GetName(), target->GetDBTableGUIDLow(), atPoint, dist,
            inShot ? "" : ", no sight or range from the spot: never closed in", chk.margin, chk.by ? chk.by->GetName() : "-",
            chk.by ? chk.by->GetDBTableGUIDLow() : 0, chk.byDist, chk.why);
        if (!fire)
        {
            lapOver(inShot ? "the shot check refused at the tag" : "no sight or range from the spot at the tag");
            return true;
        }
        if (!me->IsNonMeleeSpellCasted(false))
        {
            me->SetFacingToObject(target);
            SpellCastResult const res = me->CastSpell(target, shot, false);
            if (res == SPELL_CAST_OK || res == SPELL_FAILED_NOT_READY)
                pilot.walkerFirst = 0;   // taken: the step it blocked comes back after this fight
            else
                Note(pilot, me, "tag shot at %s failed (result %u)", target->GetName(), uint32(res));
        }
        return true;
    }

    bool DrivePull(AiBotAI* ai, Player* me, Pilot& pilot)
    {
        uint32 const step = AIBOT_UPDATE_INTERVAL;
        Creature* target = me->GetMap()->GetCreature(pilot.target);
        if (pilot.phase == Phase::Approach)
        {
            if (!target || !target->IsAlive())
            {
                pilot.phase = Phase::Idle;
                pilot.target.Clear();
                return false;
            }
            if (target->IsInCombat())
            {
                // It woke on the way in. Short of it, the raid falls back with the leader to the
                // last clear spot it walked through and fights there, not next to the packs
                // around the target (2026-09-24: a Lava Annihilator met on the walk dragged a
                // Destroyer, a Giant and a Firelord into the fight and wiped the raid).
                // A boss alone in its room is fought where it woke: nothing near it to drag in, and the walk back
                // with it pulled it through the casters - she turned on a melee and a hunter in the first 5 s and four
                // ranged died in 25 s (2026-11-14, Onyxia dev attempt 8).
                bool const loneBoss = target->IsWorldBoss() && IdleNeighbours(me, target, target, 45.0f) == 0;
                if (pilot.hasSafe && !loneBoss && me->GetDistance(target) > 12.0f &&
                    me->GetDistance(pilot.safeX, pilot.safeY, pilot.safeZ) > 10.0f &&
                    me->GetDistance(pilot.safeX, pilot.safeY, pilot.safeZ) < 120.0f)
                {
                    Note(pilot, me, "%s (entry %u) woke on the way in - falling back to the last clear spot (leader %.0f,%.0f,%.0f target %.0f,%.0f,%.0f camp %.0f,%.0f planned %u)",
                        target->GetName(), target->GetEntry(), me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(),
                        target->GetPositionX(), target->GetPositionY(), target->GetPositionZ(), pilot.campX, pilot.campY,
                        uint32(pilot.planned));
                    pilot.campX = pilot.safeX;
                    pilot.campY = pilot.safeY;
                    pilot.campZ = pilot.safeZ;
                    pilot.phase = Phase::Return;
                    pilot.returnMs = 0;
                    pilot.retreating = true;
                    ++pilot.pulls;
                    me->AttackStop();
                    me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ,
                        MOVE_PATHFINDING | MOVE_RUN_MODE);
                    return true;
                }
                // Close to it (or nowhere clear to go): fight it where we stand.
                pilot.phase = Phase::Fight;
                pilot.fightMs = 0;
                ++pilot.fights;
                return false;
            }
            // [TACTICS] 2026-11-23 owner ("build it"): a routed pull is a raid leader's call and goes straight to its camp -
            // R4W17 MC spent ~150 of 223 min between fights in the reactive planner's waits. Gated by SuiTactic::RouteRunner.
            // [TACTICS] 2026-11-27 R5W1 Geddon att. 2 (judge ruling 27): s56's camp was checked from the entrance, ~550 yd off -
            // Baron Geddon's grids were not loaded, the walk check saw no boss and the camp stood 26 yd from his walk (40/40). The
            // check runs again once the leader is within 160 yd of the camp. Gated by SuiTactic::RouteRunner.
            if (pilot.routed && !pilot.routeCampChecked && SuiTactic::On(me, SuiTactic::RouteRunner) &&
                me->GetDistance(pilot.campX, pilot.campY, pilot.campZ) < 160.0f)
            {
                pilot.routeCampChecked = true;
                float gap = 0.0f;
                Creature* wb = NearestBossWalk(me, pilot.campX, pilot.campY, pilot.campZ, gap);
                bool const idle = IdleNearPoint(me, pilot.campX, pilot.campY, pilot.campZ, 35.0f, target) > 0;
                if (idle || (wb && gap < kCampBossWalkGap))
                {
                    float cx, cy, cz;
                    if (SafeCampOnPath(me, target, cx, cy, cz))
                    {
                        float g2 = 0.0f;
                        Creature* w2 = NearestBossWalk(me, cx, cy, cz, g2);
                        Note(pilot, me, "route %s: recheck near the camp - (%.0f, %.0f) has %s - camp at (%.0f, %.0f), %.0f yd from the walk of %s",
                            pilot.routeStepId.c_str(), pilot.campX, pilot.campY, idle ? "an idle hostile near" : "a boss walk near",
                            cx, cy, w2 ? g2 : -1.0f, w2 ? w2->GetName() : "none");
                        pilot.campX = cx; pilot.campY = cy; pilot.campZ = cz;
                    }
                    else
                        Note(pilot, me, "route %s: recheck near the camp - (%.0f, %.0f) is %.0f yd from the walk of %s and no clear camp on the walk - kept",
                            pilot.routeStepId.c_str(), pilot.campX, pilot.campY, wb ? gap : -1.0f, wb ? wb->GetName() : "none");
                }
                else
                    Note(pilot, me, "route %s: recheck near the camp - (%.0f, %.0f) %.0f yd from the walk of %s - kept", pilot.routeStepId.c_str(),
                        pilot.campX, pilot.campY, wb ? gap : -1.0f, wb ? wb->GetName() : "no loaded patrolling boss");
            }
            if (pilot.routed && SuiTactic::On(me, SuiTactic::RouteRunner))
                return RoutedApproach(me, pilot, target);
            if (!Pullable(me, target, pilot))
            {
                pilot.phase = Phase::Idle;
                pilot.target.Clear();
                return false;
            }
            // [TACTICS-SCOPE-EXEMPT: approach correctness, every boss area] judge ruling 51 (2): a plan refused for 5 s stops the
            // approach and the target is skipped for 3 min (R5W2 n2 08:30-08:31: "corridor plan refused" every second while the
            // leader walked on past P91261).
            {
                uint32 const nowMs = WorldTimer::getMSTime();
                bool const refused = !pilot.planned && pilot.noPlanMs && nowMs - pilot.noPlanMs < 3000;
                if (!refused || pilot.refuseTarget != pilot.target)
                {
                    pilot.refuseTarget = refused ? pilot.target : ObjectGuid();
                    pilot.refuseSinceMs = refused ? nowMs : 0;
                }
                else if (nowMs - pilot.refuseSinceMs >= 5000)
                {
                    Note(pilot, me, "approach to %s (spawn %u) stopped: its plan refused for 5 s - skipped 3 min (ruling 51)", target->GetName(),
                        target->GetDBTableGUIDLow());
                    pilot.skip[pilot.target] = nowMs + 3 * 60 * 1000;
                    pilot.refuseTarget.Clear();
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    if (!MoveToSafe(me, pilot) && me->IsMoving())
                        me->StopMoving();
                    return false;
                }
            }
            // [TACTICS-SCOPE-EXEMPT: approach correctness, every boss area] judge ruling 51 (3): the approach path is checked once -
            // >= each barred pack creature's aggro reach + 15 yd from it, >= 40 yd from an idle patrolling boss's walk (the boss
            // itself, and a drag's walk-in with its timed crossing, excepted); else it is not walked. Closest distances logged.
            // ruling 53 (3): a boss with a playbook lure is checked on its planned walk-in, not on the raw path to him
            bool lureUnplanned = false;
            {
                float lx, ly, lz, cx, cy, cz;
                bool hasCamp = false;
                lureUnplanned = target->IsWorldBoss() && !pilot.planned &&
                    SuiRaidPlaybook::Lure(target->GetEntry(), lx, ly, lz, hasCamp, cx, cy, cz);
            }
            if (pilot.pathChecked != pilot.target && !lureUnplanned)
            {
                pilot.pathChecked = pilot.target;
                float dx = pilot.planned ? pilot.campX : target->GetPositionX(), dy = pilot.planned ? pilot.campY : target->GetPositionY(),
                    dz = pilot.planned ? pilot.campZ : target->GetPositionZ();
                PathInfo ap(me);
                ap.calculate(dx, dy, dz, false);
                auto const& pts = ap.getPath();
                float worstBar = 1e9f, walkMin = 1e9f;
                Creature* barred = nullptr;
                Creature* walker = nullptr;
                std::list<Creature*> near;
                float const look = me->GetDistance(dx, dy, dz) + 80.0f;
                MaNGOS::AnyUnitInObjectRangeCheck check(me, look);
                MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
                Cell::VisitGridObjects(me, searcher, look);
                for (Creature* c : near)
                {
                    if (!c->IsAlive() || c->IsInCombat() || c == target)
                        continue;
                    if (GeddonDragBars(me, c))
                    {
                        // judge ruling 52: the named blockers' pre-clear (P91277, Annihilator 56735) passes P91261 at reach + 7 yd (the
                        // 02:14 tested path); every other barred pack, and every other approach, keeps reach + 15
                        uint32 const tg = target->GetDBTableGUIDLow(), cg = c->GetDBTableGUIDLow();
                        bool const blockerPast91261 = ((tg >= 91277 && tg <= 91279) || tg == 56735) && cg >= 91261 && cg <= 91264;
                        float const need = AggroReach(me, c) + (blockerPast91261 ? 7.0f : 15.0f);
                        for (auto const& pt : pts)
                        {
                            float const d = std::hypot(pt.x - c->GetPositionX(), pt.y - c->GetPositionY()) - need;
                            if (d < worstBar)
                            {
                                worstBar = d;
                                barred = c;
                            }
                        }
                    }
                    else if (c->IsWorldBoss() && Patrols(c) && c != target)
                    {
                        for (auto const& pt : pts)
                        {
                            float const g = RouteGap(c, pt.x, pt.y, pt.z);
                            if (g < walkMin)
                            {
                                walkMin = g;
                                walker = c;
                            }
                        }
                    }
                }
                bool const dragWalkIn = pilot.lured && target->GetEntry() == 12056;
                bool const barFail = barred && worstBar < 0.0f;
                bool const walkFail = walker && walkMin < 40.0f && !dragWalkIn;
                Note(pilot, me, "approach to %s: path %u pts, closest barred %s %.0f yd past its reach+15, closest boss walk %s %.0f yd%s",
                    target->GetName(), uint32(pts.size()), barred ? barred->GetName() : "-", barred ? worstBar : 0.0f,
                    walker ? walker->GetName() : "-", walker ? walkMin : 0.0f, (barFail || walkFail) ? " - NOT walked (ruling 51)" : "");
                if (barFail || walkFail)
                {
                    pilot.skip[pilot.target] = WorldTimer::getMSTime() + 3 * 60 * 1000;
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    if (!MoveToSafe(me, pilot) && me->IsMoving())
                        me->StopMoving();
                    return false;
                }
            }
            float dist = me->GetDistance(target);
            bool const ambush = pilot.ambushTarget == pilot.target && !pilot.ambushTarget.IsEmpty();
            if (!ambush && pilot.planned && (std::fabs(target->GetPositionX() - pilot.planTX) > 15.0f ||
                std::fabs(target->GetPositionY() - pilot.planTY) > 15.0f))
                pilot.planned = false;   // it moved: plan again
            // The playbook's lure for this patrol: the leader and the tanks wait beside its walk where it
            // notices them as it runs by, the raid at the camp behind (2026-11-04: Baron Geddon runs his
            // loop in ~30 s past ten packs; no timing keeps him away and no ambush point is 32 yd clear).
            if (!pilot.planned && !ambush && Patrols(target) && pilot.noAmbush != pilot.target && dist <= 250.0f)
            {
                float lx, ly, lz, cx, cy, cz;
                bool hasCamp = false;
                if (SuiRaidPlaybook::Lure(target->GetEntry(), lx, ly, lz, hasCamp, cx, cy, cz) &&
                    LureClearance(me, target, lx, ly, lz) >= SuiRaidPlaybook::LureClearYards(target->GetEntry()))
                {
                    float qx = lx, qy = ly, qz = lz, best = 1e9f;
                    ForEachRoutePoint(target, [&](float x, float y, float z)
                    {
                        float const d = (x - lx) * (x - lx) + (y - ly) * (y - ly);
                        if (d < best)
                        {
                            best = d;
                            qx = x; qy = y; qz = z;
                        }
                    });
                    me->UpdateAllowedPositionZ(lx, ly, lz);
                    std::vector<Spot> foreign;
                    ForeignIdle(me, target, 140.0f, foreign);
                    // The stretches of his walk that pass within 20 yd of an idle pack: noticed there, he brings
                    // it (creatures call for help 10 yd around them, 1.5 s later). The camp and the raid's spot
                    // stay beyond his aggro reach of them (2026-11-15, R3W0 MC: Baron Geddon noticed the raid
                    // 38 yd off as he ran past the Firewalker pack - it joined 2 s later, 40 dead at 98 %, x3).
                    std::vector<Spot> hot, packs;
                    for (Spot const& sp : foreign)
                        if (sp.who && !(sp.who->GetDefaultMovementType() == WAYPOINT_MOTION_TYPE && sp.x != sp.who->GetPositionX()))
                            packs.push_back(sp);
                    if (SuiTactic::On(me, SuiTactic::HotWalkCamp, target))
                    ForEachRoutePoint(target, [&](float x, float y, float z)
                    {
                        if (Nearest(packs, x, y, z) < 20.0f)
                            hot.push_back({x, y, z, nullptr});
                    });
                    float const hotReach = AggroReach(me, target) + 6.0f;
                    // The camp: on the lure's level, in its sight, and a walk the boss can make (2026-11-04: a
                    // camp picked by hand stood on a rock 4 yd up - the healers had no sight of the tanks
                    // below and Geddon, unable to reach the one he wanted, evaded after 24 s). Clear of
                    // idle packs first; the playbook's own camp only when it passes the same checks.
                    // [TACTICS] 2026-11-27 R5W1 Geddon att. 1-3 (judge ruling 27): P91261 (RAID_MAP centre 639,-793) sits inside Baron
                    // Geddon's loop; he is lured at the far end of his walk and the fight stays > 75 yd from every walk segment and
                    // > 100 yd from that pack (camp ring 40-88 yd from the lure). Gated by SuiTactic::GeddonFarLure.
                    bool const farLure = SuiTactic::On(me, SuiTactic::GeddonFarLure, target);
                    // [TACTICS] 2026-11-27 judge ruling 32: his tank drags him 109 yd north from the pickup (690,-810) to the
                    // playbook camp (720,-712); the camp needs no sight of the pickup (the drag is a walked path) but no live
                    // spawn within 50 yd and > 100 yd from P91261. Gated by SuiTactic::GeddonDrag.
                    bool const drag = SuiTactic::On(me, SuiTactic::GeddonDrag, target);
                    auto campOk = [&](float x, float y, float& z)
                    {
                        if (drag && ((x - 639.0f) * (x - 639.0f) + (y + 793.0f) * (y + 793.0f) < 100.0f * 100.0f ||
                            StaticHostilesNear(me, x, y, z, 50.0f, target->GetEntry()) > 0))
                            return false;
                        if (farLure && (RouteGap(target, x, y, z) < kCampBossWalkGap ||
                            (x - 639.0f) * (x - 639.0f) + (y + 793.0f) * (y + 793.0f) < 100.0f * 100.0f ||
                            StaticHostilesNear(me, x, y, z, 50.0f, target->GetEntry()) > 0))   // R5W1 n2: (708,-1044) 33 yd from P56792
                            return false;
                        if (!Ground(me, x, y, z) || std::fabs(z - lz) > 3.0f || Molten(me, x, y, z) ||
                            (!drag && !me->GetMap()->isInLineOfSight(x, y, z + 2.0f, lx, ly, lz + 2.0f)) ||
                            Nearest(hot, x, y, z) < hotReach)
                            return false;
                        PathInfo mine(me);
                        mine.calculate(x, y, z, false);
                        PathInfo his(target);
                        his.calculate(x, y, z, false);
                        return !(mine.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE)) &&
                            !(his.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE));
                    };
                    bool campFound = false;
                    if (hasCamp)
                    {
                        float z = lz;
                        if (campOk(cx, cy, z))
                        {
                            cz = z;
                            campFound = true;
                        }
                    }
                    if (!campFound && !drag)
                    {
                        float bestScore = -1e9f;
                        std::vector<float> const rings = farLure ? std::vector<float>{40.0f, 48.0f, 56.0f, 64.0f, 72.0f, 80.0f, 88.0f}
                                                                 : std::vector<float>{18.0f, 22.0f, 26.0f, 32.0f, 38.0f};
                        for (float r : rings)
                            for (int i = 0; i < 24; ++i)
                            {
                                float const a = i * float(M_PI) / 12.0f;
                                float x = lx + r * std::cos(a), y = ly + r * std::sin(a), z = lz;
                                if (!campOk(x, y, z))
                                    continue;
                                float const score = Nearest(foreign, x, y, z) - 0.5f * std::fabs(r - (farLure ? 48.0f : 22.0f));
                                if (score > bestScore)
                                {
                                    bestScore = score;
                                    cx = x; cy = y; cz = z;
                                    campFound = true;
                                }
                            }
                    }
                    if (!campFound && (farLure || drag))
                    {
                        Note(pilot, me, "%s: no camp > 75 yd off his walk and > 100 yd from P91261 in sight of the far lure (%.0f, %.0f)",
                            target->GetName(), lx, ly);
                        pilot.paused = true;
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: PAUSED for review (judge ruling 27 stop rule: no far-lure camp for %s)",
                            me->GetName(), target->GetName());
                        return true;
                    }
                    if (!campFound)
                    {
                        Note(pilot, me, "%s: no camp in sight of the playbook lure (%.0f, %.0f) - the lure is skipped",
                            target->GetName(), lx, ly);
                        pilot.noAmbush = pilot.target;
                        return true;
                    }
                    pilot.planned = true;
                    pilot.planFresh = true;
                    pilot.pullX = lx; pilot.pullY = ly; pilot.pullZ = lz;
                    pilot.campX = cx; pilot.campY = cy; pilot.campZ = cz;
                    pilot.planTX = target->GetPositionX();
                    pilot.planTY = target->GetPositionY();
                    pilot.planDp = pilot.planDc = pilot.planRoute = 999.0f;
                    pilot.crowder.Clear();
                    pilot.hasRear = false;
                    pilot.timedBy.Clear();
                    pilot.ambushTarget = pilot.target;
                    pilot.ambushX = qx;
                    pilot.ambushY = qy;
                    pilot.ambushZ = qz;
                    pilot.ambushWaitMs = 0;
                    pilot.lured = true;
                    // The tanks wait at the camp (HoldForPull) and the boss chases the leader to them; the
                    // raid waits 16 yd to the side of the camp farthest from every idle pack (2026-11-04: with
                    // the tanks at the lure the fight stayed there, 37 yd from a Lava Annihilator - a hunter
                    // stepping out of an inferno woke it).
                    {
                        float dx = cx - lx, dy = cy - ly;
                        float const len = std::max(0.1f, std::sqrt(dx * dx + dy * dy));
                        dx /= len;
                        dy /= len;
                        struct D2 { float x, y; };
                        D2 const dirs[3] = { {-dy, dx}, {dy, -dx}, {dx, dy} };
                        float bestClear = -1.0f;
                        for (D2 const& d : dirs)
                        {
                            float rx = cx + 14.0f * d.x, ry = cy + 14.0f * d.y, rz = cz;
                            if (!campOk(rx, ry, rz) || !me->GetMap()->isInLineOfSight(rx, ry, rz + 2.0f, cx, cy, cz + 2.0f))
                                continue;
                            float const clearYd = Nearest(foreign, rx, ry, rz);
                            if (clearYd > bestClear)
                            {
                                bestClear = clearYd;
                                pilot.hasRear = true;
                                pilot.rearX = rx; pilot.rearY = ry; pilot.rearZ = rz;
                            }
                        }
                        if (pilot.hasRear)
                            Note(pilot, me, "the raid waits at (%.0f, %.0f), %.0f yd from the nearest idle pack; the tanks at the camp",
                                pilot.rearX, pilot.rearY, bestClear);
                        Note(pilot, me, "%s: %u walk point(s) within 20 yd of a pack; camp %.0f yd, lure %.0f yd from them (his reach %.0f)",
                            target->GetName(), uint32(hot.size()), Nearest(hot, cx, cy, cz), Nearest(hot, lx, ly, lz), hotReach);
                    }
                    Note(pilot, me, "%s: playbook lure at (%.0f, %.0f), %.0f yd off its walk - the raid camps at (%.0f, %.0f)",
                        target->GetName(), lx, ly, std::sqrt(best), cx, cy);
                    pilot.dragWall = false;
                    pilot.dragLogMs = 0;
                    pilot.dragCross = -1;
                    pilot.dragCrossLastG = 0.0f;
                    pilot.dragCrossMs = 0;
                    if (drag)
                    {
                        PathInfo dp(me);
                        dp.calculate(Vector3(lx, ly, lz), Vector3(cx, cy, cz), false);
                        float plen = 0.0f, pnear = 1e9f;
                        auto const& pp = dp.getPath();
                        for (size_t i = 0; i < pp.size(); ++i)
                        {
                            if (i)
                                plen += (pp[i] - pp[i - 1]).length();
                            pnear = std::min(pnear, std::hypot(pp[i].x - 639.0f, pp[i].y + 793.0f));
                        }
                        Note(pilot, me, "%s: drag camp (%.0f, %.0f) %.0f yd from his walk, %.0f yd from P91261, live spawns within 50 yd %u; drag path %.0f yd, nearest P91261 %.0f yd (ruling 32)",
                            target->GetName(), cx, cy, RouteGap(target, cx, cy, cz),
                            std::sqrt((cx - 639.0f) * (cx - 639.0f) + (cy + 793.0f) * (cy + 793.0f)),
                            StaticHostilesNear(me, cx, cy, cz, 50.0f, target->GetEntry()), plen, pnear);
                    }
                    if (farLure)
                        Note(pilot, me, "%s: far-lure camp (%.0f, %.0f) %.0f yd from his walk, %.0f yd from P91261, %.0f yd from the lure (ruling 27)",
                            target->GetName(), cx, cy, RouteGap(target, cx, cy, cz),
                            std::sqrt((cx - 639.0f) * (cx - 639.0f) + (cy + 793.0f) * (cy + 793.0f)),
                            std::sqrt((cx - lx) * (cx - lx) + (cy - ly) * (cy - ly)));
                    return true;
                }
            }
            if (!pilot.planned && !ambush && Patrols(target) && pilot.noAmbush != pilot.target &&
                dist <= 250.0f && RangedPullSpell(me))
            {
                float qx = 0.0f, qy = 0.0f, qz = 0.0f, clear = 0.0f;
                if (AmbushPoint(me, target, qx, qy, qz, clear))
                {
                    Vector3 const at(qx, qy, qz);
                    if (PlanPull(me, target, pilot, &at))
                    {
                        // A boss fight spreads 25 yd round the tank (infernos, bombs, cones): its camp
                        // keeps 50 yd and the ambush point 40 yd from every idle pack (2026-11-04: Baron
                        // Geddon ambushed with a pack 41 yd from the camp - it joined at +31 s, a second
                        // one at +34 s, wipe with Geddon at 63 %).
                        bool const bossFight = target->IsWorldBoss();
                        // [TACTICS] 2026-11-20 R4W2 MC 01:16: a trash patrol's ambush point had no clearance test - the
                        // Ancient Core Hound R56855 was ambushed 28 yd from Garr's centre (his reach ring is 42 yd) and
                        // Garr's pack joined at +7 s, 40/40. A patrol of these kinds is ambushed only 35 yd from idle packs;
                        // closer, it is "no clear ambush" (the packs on its walk first, skipped after three, the next pull
                        // timed around it). Gated by SuiTactic::PatrolAmbushClear.
                        bool const crowded = pilot.planRoute < 15.0f || pilot.planDc < (bossFight ? 40.0f : 20.0f) ||
                            (bossFight && clear < 28.0f) ||
                            (!bossFight && clear < 35.0f && SuiTactic::On(me, SuiTactic::PatrolAmbushClear, target));
                        // A crowded ambush (the walk or the camp beside another pack) clears that pack
                        // first (2026-11-03: Geddon's ambush route passed 1 yd from three packs, camp 6 yd
                        // from one - the raid walked through them and Geddon came on top).
                        if (crowded && pilot.crowdHops < 3)
                            if (Creature* crowd = me->GetMap()->GetCreature(pilot.crowder))
                                if (crowd != target && Pullable(me, crowd, pilot) &&
                                    !Patrols(crowd) && !BossOf(crowd) &&   // never another boss (2026-11-04: Shazzrah "crowded" Geddon's ambush)
                                    PathLength(me, crowd->GetPositionX(), crowd->GetPositionY(), crowd->GetPositionZ()) >= 0.0f)
                                {
                                    // A pack on the boss's own walk goes first too, pulled while he is away
                                    // (2026-11-04: left in place, Geddon's ambush route passed it at 2 yd, the
                                    // raid walked into it and Geddon arrived at +46 s with a second pack).
                                    bool const onHisWalk = PatrollingBossNear(me, pilot, crowd) == target;
                                    if (onHisWalk)
                                    {
                                        pilot.timedBy = target->GetObjectGuid();
                                        pilot.timedWaitMs = 0;
                                        pilot.timedClearTicks = 0;
                                    }
                                    ++pilot.crowdHops;
                                    Note(pilot, me, "%s (entry %u) crowds the ambush of %s (route %.0f yd, camp %.0f yd, ambush point %.0f yd) - it goes first%s",
                                        crowd->GetName(), crowd->GetEntry(), target->GetName(), pilot.planRoute, pilot.planDc,
                                        std::min(clear, 999.0f),
                                        onHisWalk ? ", pulled while he is away" : "");
                                    pilot.target = crowd->GetObjectGuid();
                                    pilot.targetEntry = crowd->GetEntry();
                                    pilot.planned = false;
                                    pilot.stuckMs = 0;
                                    pilot.bestDist = me->GetDistance(crowd);
                                    return true;
                                }
                        // Still crowded and nothing to clear first: no ambush through other packs - the packs
                        // along his walk go first, timed (2026-11-04: Geddon's route at 0 yd from a pack,
                        // walked into it, Geddon on top - three wipes).
                        // [TACTICS] 2026-11-21 R4W5 MC 01:19-01:40: Garr waits for his last Ancient Core Hound (RoomTrash
                        // ignores skips on purpose) and the hound waits for a 35 yd ambush that his room never gives (best
                        // 26 yd): 414 re-choices. A patrol a boss waits for is tagged where it walks once nothing idle stands
                        // within 22 yd of it (the far end of its walk) and fought at the planned camp (48 yd clear); until
                        // then the raid waits safe, no skip. Gated by SuiTactic::RoomPatrolTagToCamp.
                        if (crowded && pilot.roomTrash == pilot.target && !bossFight &&
                            SuiTactic::On(me, SuiTactic::RoomPatrolTagToCamp, target))
                        {
                            // (R4W6 07:29-07:47: "nothing idle within 22 yd" never came - 18 min of waiting. The hound is
                            // tagged at the clearest point of its own walk instead: its clearance from idle packs is watched
                            // for 90 s, then it is tagged once it is back within 2 yd of the best seen.)
                            static std::unordered_map<uint64, uint32> waitNoteMs;
                            static std::unordered_map<uint64, std::pair<float, uint32>> walkBest;   // best clearance, watched since
                            uint32 const nowMs = WorldTimer::getMSTime();
                            std::vector<Spot> others;
                            ForeignIdle(me, target, 320.0f, others);
                            others.erase(std::remove_if(others.begin(), others.end(), [target](Spot const& sp) { return sp.who == target; }), others.end());
                            float const here = Nearest(others, target->GetPositionX(), target->GetPositionY(), target->GetPositionZ());
                            auto& wb = walkBest[target->GetObjectGuid().GetRawValue()];
                            if (wb.second == 0 || nowMs - wb.second > 15 * 60 * 1000)
                                wb = { here, nowMs };
                            wb.first = std::max(wb.first, here);
                            if (nowMs - wb.second >= 90000 && here >= wb.first - 2.0f)
                            {
                                Note(pilot, me, "%s: a boss waits for it and no ambush is clear (ambush point %.0f yd) - tagged at the clearest point of its walk (%.0f yd from idle packs, best %.0f), fought at the camp",
                                    target->GetName(), std::min(clear, 999.0f), here, wb.first);
                                wb = { 0.0f, 0 };
                                pilot.noAmbush = pilot.target;
                                pilot.planned = false;
                                pilot.phase = Phase::Approach;
                                pilot.stuckMs = 0;
                                pilot.bestDist = me->GetDistance(target);
                                return true;
                            }
                            uint32& next = waitNoteMs[target->GetObjectGuid().GetRawValue()];
                            if (nowMs >= next)
                            {
                                next = nowMs + 30000;
                                Note(pilot, me, "%s: a boss waits for it and no ambush is clear (ambush point %.0f yd) - watching its walk: %.0f yd from idle packs now, best %.0f in %u s",
                                    target->GetName(), std::min(clear, 999.0f), here, wb.first, (nowMs - wb.second) / 1000);
                            }
                            pilot.planned = false;
                            me->StopMoving();
                            MoveToSafe(me, pilot);
                            return false;
                        }
                        if (crowded)
                        {
                            Note(pilot, me, "%s: no clear way to an ambush (route %.0f yd, camp %.0f yd, ambush point %.0f yd) - the packs on his walk go first",
                                target->GetName(), pilot.planRoute, pilot.planDc, std::min(clear, 999.0f));
                            pilot.notFirstUntil[pilot.target] = WorldTimer::getMSTime() + 10 * 60 * 1000;
                            // [TACTICS] 2026-11-16 R3W5 MC: with nothing else pullable the same Lava Surger came back
                            // as "next" 1786 times in 35 min and the raid never reached Golemagg; the third time running
                            // it is skipped for 15 min. Gated by SuiTactic::SkipUnambushablePatrol.
                            if (SuiTactic::On(me, SuiTactic::SkipUnambushablePatrol, target))
                            {
                                static std::unordered_map<uint64, uint32> noAmbush;
                                uint32& times = noAmbush[target->GetObjectGuid().GetRawValue()];
                                if (++times >= 3)
                                {
                                    times = 0;
                                    pilot.skip[pilot.target] = WorldTimer::getMSTime() + 15 * 60 * 1000;
                                    pilot.ambushSkipped[pilot.target] = 1;
                                    Note(pilot, me, "%s: no ambush three times running - skipped for 15 min", target->GetName());
                                }
                            }
                            pilot.phase = Phase::Idle;
                            pilot.target.Clear();
                            pilot.planned = false;
                            // and not standing here among them (2026-11-04: the raid stopped 6 yd from a
                            // Firewalker pack on Geddon's walk; it woke, Geddon came at +29 s)
                            me->StopMoving();
                            MoveToSafe(me, pilot);
                            return false;
                        }
                        pilot.ambushTarget = pilot.target;
                        pilot.ambushX = qx;
                        pilot.ambushY = qy;
                        pilot.ambushZ = qz;
                        pilot.ambushWaitMs = 0;
                        Note(pilot, me, "%s patrols: ambush where its walk is clearest (%.0f, %.0f), %.0f yd from other packs",
                            target->GetName(), qx, qy, std::min(clear, 999.0f));
                        return true;
                    }
                }
            }
            if (pilot.planHoldMs > step)
                pilot.planHoldMs -= step;
            else
                pilot.planHoldMs = 0;
            // A trash patrol whose walk passes a standing pack goes first, planned pull or not (2026-11-11, week 1 and week 2,
            // fight 16 both times, the imp room: "no plan for Flame Imp", the leader walked up unplanned, a Lava Surger's
            // walk brought it past and its call for help woke all 16 imps - 40 dead; the patrol-first rule below ran only
            // for a crowded PLAN).
            if (!pilot.planned && pilot.planHoldMs == 0 && dist <= 180.0f && !Patrols(target) && pilot.crowdHops < 3)
                if (Creature* walker = TrashPatrolPast(me, target, pilot))
                {
                    ++pilot.crowdHops;
                    Note(pilot, me, "%s (entry %u) patrols past %s - it goes first", walker->GetName(), walker->GetEntry(),
                        target->GetName());
                    pilot.target = walker->GetObjectGuid();
                    pilot.targetEntry = walker->GetEntry();
                    pilot.planned = false;
                    pilot.crowdWaitMs = 0;
                    pilot.stuckMs = 0;
                    pilot.bestDist = me->GetDistance(walker);
                    return true;
                }
            // [TACTICS] 2026-11-22 R4W11 08:35 + R4W12 14:54 (Gehennas' room, 40/40 both weeks): a Firelord pulled 16-18 yd from the
            // idle Molten Giant + Destroyer pack P56708 woke it (+4 s / +55 s); three elites and the Firelord's Lava Spawn splits
            // outlasted the raid. P56708 as the pulled target is 23-0: an idle Giant/Destroyer within 20 yd of a Firelord/Annihilator
            // pull goes first. Gated by SuiTactic::GiantPackBeforeFirelord.
            if (!pilot.planned && pilot.planHoldMs == 0 && dist <= 180.0f && pilot.crowdHops < 3 &&
                (target->GetEntry() == 11668 || target->GetEntry() == 11665))
            {
                Creature* giant = target->FindNearestCreature(11658, 20.0f, true);
                if (!giant || giant->IsInCombat())
                    giant = target->FindNearestCreature(11659, 20.0f, true);
                if (giant && !giant->IsInCombat() && !Patrols(giant) &&
                    SuiTactic::On(me, SuiTactic::GiantPackBeforeFirelord, giant) && Pullable(me, giant, pilot) &&
                    PathLength(me, giant->GetPositionX(), giant->GetPositionY(), giant->GetPositionZ()) >= 0.0f)
                {
                    ++pilot.crowdHops;
                    Note(pilot, me, "%s (entry %u, spawn %u) stands %.0f yd from %s - the giant pack goes first", giant->GetName(),
                        giant->GetEntry(), giant->GetDBTableGUIDLow(), giant->GetDistance(target), target->GetName());
                    pilot.target = giant->GetObjectGuid();
                    pilot.targetEntry = giant->GetEntry();
                    pilot.planned = false;
                    pilot.crowdWaitMs = 0;
                    pilot.stuckMs = 0;
                    pilot.bestDist = me->GetDistance(giant);
                    return true;
                }
            }
            // [TACTICS] 2026-11-22 R4W9 23:39 + R4W10 05:13: a camp 34 / 46 yd from an idle Lava pack - it woke as the raid spread
            // (21 dead, 40/40). A sleeping Lava elite reaches 34 yd and the raid spreads ~20 yd round its camp: closer than 55 yd to
            // one, the pull is crowded and that pack goes first. Gated by SuiTactic::LavaPackCampClear.
            auto lavaCrowded = [&]() -> bool
            {
                if (pilot.planDc >= 55.0f || pilot.crowder.IsEmpty())
                    return false;
                Creature* cr = me->GetMap()->GetCreature(pilot.crowder);
                return cr && cr != target && cr->IsAlive() && !cr->IsInCombat() && !Patrols(cr) &&
                    SuiTactic::On(me, SuiTactic::LavaPackCampClear, cr);
            };
            if (!pilot.planned && pilot.planHoldMs == 0 && dist <= 180.0f && PlanPull(me, target, pilot) &&
                (pilot.planDc < 35.0f || pilot.planDp < 22.0f || pilot.planRoute < 15.0f || lavaCrowded()))
            {
                // Crowded: no side of this pack keeps the raid clear of the next one. A patrol
                // walks on - wait for it to be somewhere better. A pack that stands still has its
                // neighbour taken first (the one nearest the would-be camp).
                bool patrol =
                    Patrols(target);
                // The crowding is a patrol's route (a boss walking through the room): pull while it
                // is at the far end of its walk, not while it is near the camp.
                if (!patrol && !pilot.crowder.IsEmpty())
                    if (Creature* walker = me->GetMap()->GetCreature(pilot.crowder))
                        if (Patrols(walker))
                        {
                            // A boss walking through the room is never out of the way for long: it
                            // goes first (2026-09-24: Lucifron's route passes every Core Hound pack
                            // of his room within 20 yd; every hound fight had him join).
                            Creature* boss = BossOf(walker);
                            if (false && boss && boss != target && walker->GetDistance(target) < 60.0f &&
                                pilot.crowdHops < 3 && Pullable(me, boss, pilot) &&
                                PathLength(me, boss->GetPositionX(), boss->GetPositionY(), boss->GetPositionZ()) >= 0.0f)
                            {
                                ++pilot.crowdHops;
                                Note(pilot, me, "%s patrols through the pull of %s - it goes first", boss->GetName(),
                                    target->GetName());
                                pilot.target = boss->GetObjectGuid();
                                pilot.targetEntry = boss->GetEntry();
                                pilot.planned = false;
                                pilot.crowdWaitMs = 0;
                                pilot.stuckMs = 0;
                                pilot.bestDist = me->GetDistance(boss);
                                return true;
                            }
                            if (walker->GetDistance(pilot.campX, pilot.campY, pilot.campZ) >= 70.0f &&
                                walker->GetDistance(target) >= 60.0f)
                                goto crowdedButClear;
                            // A trash patrol is killed first, at its own ambush, not waited out: it
                            // walks back past the camp mid-fight (2026-11-05: a Lava Surger's walk
                            // passed 3 yd from the imp pull; after the 120 s wait the raid went anyway,
                            // the Surger walked in and 17 imps joined - all 39 dead).
                            if (walker != target && walker->IsAlive() && !walker->IsInCombat() && !BossOf(walker) &&
                                pilot.crowdHops < 3 && Pullable(me, walker, pilot) &&
                                PathLength(me, walker->GetPositionX(), walker->GetPositionY(), walker->GetPositionZ()) >= 0.0f)
                            {
                                ++pilot.crowdHops;
                                Note(pilot, me, "%s (entry %u) patrols through the pull of %s - it goes first",
                                    walker->GetName(), walker->GetEntry(), target->GetName());
                                pilot.target = walker->GetObjectGuid();
                                pilot.targetEntry = walker->GetEntry();
                                pilot.planned = false;
                                pilot.crowdWaitMs = 0;
                                pilot.stuckMs = 0;
                                pilot.bestDist = me->GetDistance(walker);
                                return true;
                            }
                            patrol = true;   // wait for it like any patrol
                        }
                if (patrol && pilot.crowdWaitMs < 120000)
                {
                    pilot.planned = false;
                    pilot.planHoldMs = 3000;
                    pilot.crowdWaitMs += 3000;
                    if (!MoveToSafe(me, pilot) && me->IsMoving())
                        me->StopMoving();
                    if (pilot.crowdWaitMs == 3000)
                        Note(pilot, me, "%s is walking through other packs - waiting for a clear spot", target->GetName());
                    return true;
                }
                Creature* crowder = pilot.crowder.IsEmpty() ? nullptr : me->GetMap()->GetCreature(pilot.crowder);
                if (!patrol && crowder && pilot.crowdHops < 3 && Pullable(me, crowder, pilot) && !BossOf(crowder) &&
                    PathLength(me, crowder->GetPositionX(), crowder->GetPositionY(), crowder->GetPositionZ()) >= 0.0f)
                {
                    ++pilot.crowdHops;
                    Note(pilot, me, "%s (entry %u) crowds the pull of %s - it goes first", crowder->GetName(),
                        crowder->GetEntry(), target->GetName());
                    pilot.target = crowder->GetObjectGuid();
                    pilot.targetEntry = crowder->GetEntry();
                    pilot.planned = false;
                    pilot.stuckMs = 0;
                    pilot.bestDist = me->GetDistance(crowder);
                    return true;
                }
            }
        crowdedButClear:
            // [TACTICS] 2026-11-19 R4W1 MC 17:21: the corridor plan for a Lava Surger in the imp room was refused four times
            // (pull spot 1-5 yd from idle packs) and the leader walked on toward it anyway, to (995, -886) beside imp pack
            // P56594 - the Surgers and the imps engaged together, 40/40. A patrol whose corridor plan was just refused is
            // waited for at the clear spot; after 120 s of that it is skipped for 10 min (SuiTactic::CorridorClearOfPacks).
            if (!pilot.planned && pilot.corridorRefusedMs && WorldTimer::getMSTime() - pilot.corridorRefusedMs < 5000 &&
                Patrols(target) && SuiTactic::On(me, SuiTactic::CorridorClearOfPacks, target))
            {
                pilot.corridorWaitMs += step;
                if (pilot.corridorWaitMs >= 120000)
                {
                    Note(pilot, me, "%s: no corridor plan clear of packs for 120 s - skipped for 10 min", target->GetName());
                    pilot.skip[pilot.target] = WorldTimer::getMSTime() + 10 * 60 * 1000;
                    pilot.corridorSkip[pilot.target] = pilot.skip[pilot.target];
                    pilot.corridorWaitMs = 0;
                    pilot.corridorRefusedMs = 0;
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    return false;
                }
                if (!MoveToSafe(me, pilot) && me->IsMoving())
                    me->StopMoving();
                return true;
            }
            // [TACTICS] 2026-11-23 R4W14 23:35-23:38, corridor pack P56786: the corridor plan for Firelord 56796 was refused 13
            // times in a row while the leader kept walking at it, from (1130,-525) to (1176,-595); it aggroed at 25 yd with no
            // plan, the camp was his own spot 12 yd off Lava Surger R56839's walk - Surger at +14 s, Ancient Core Hound R56854 at
            // +34 s, 40/40. R4W6 05:57 was the same pack and the same walk-in. A Firelord/Annihilator that has no plan is not
            // walked at: the raid holds at the clear spot; after 60 s it is skipped once for 10 min (the packs crowding it go
            // first); the second time round the old behaviour applies. Gated by SuiTactic::NoPlanNoWalkIn.
            if (!pilot.planned && pilot.noPlanMs && WorldTimer::getMSTime() - pilot.noPlanMs < 5000 && !Patrols(target) &&
                pilot.noPlanSkipped.find(pilot.target) == pilot.noPlanSkipped.end() &&
                SuiTactic::On(me, SuiTactic::NoPlanNoWalkIn, target))
            {
                if (pilot.noPlanTarget != pilot.target)
                {
                    pilot.noPlanTarget = pilot.target;
                    pilot.noPlanWaitMs = 0;
                    Note(pilot, me, "%s (spawn %u) has no pull plan - the raid holds at the clear spot instead of walking in",
                        target->GetName(), target->GetDBTableGUIDLow());
                }
                pilot.noPlanWaitMs += step;
                if (pilot.noPlanWaitMs >= 60000)
                {
                    Note(pilot, me, "%s (spawn %u): no pull plan for 60 s - skipped for 10 min, the packs around it go first",
                        target->GetName(), target->GetDBTableGUIDLow());
                    pilot.skip[pilot.target] = WorldTimer::getMSTime() + 10 * 60 * 1000;
                    pilot.noPlanSkipped[pilot.target] = 1;
                    pilot.noPlanWaitMs = 0;
                    pilot.noPlanMs = 0;
                    pilot.noPlanTarget.Clear();
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    return false;
                }
                if (!MoveToSafe(me, pilot) && me->IsMoving())
                    me->StopMoving();
                return true;
            }
            if (!pilot.planned && pilot.planHoldMs > 0 && pilot.crowdWaitMs > 0 && pilot.crowdWaitMs < 120000)
            {
                MoveToSafe(me, pilot);   // still waiting out the patrol
                return true;
            }
            // An ambush waits for the patrol to be well away before the raid walks to its camp
            // (2026-09-25: Baron Geddon met the raid on its walk and dragged a pack in).
            if (pilot.planned && ambush && !pilot.lured &&
                (target->GetDistance(pilot.campX, pilot.campY, pilot.campZ) < 55.0f || dist < 55.0f))
            {
                if (!MoveToSafe(me, pilot) && me->IsMoving())
                    me->StopMoving();
                if ((pilot.ambushWaitMs += step) % 20000 < step)
                    Note(pilot, me, "waiting for %s to walk clear of the camp", target->GetName());
                if (pilot.ambushWaitMs > 300000)
                {
                    pilot.skip[pilot.target] = WorldTimer::getMSTime() + 5 * 60 * 1000;
                    pilot.ambushTarget.Clear();
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    return false;
                }
                return true;
            }
            // Any walk, planned or not, stops at an idle pack of another pull 32 yd out: walking on, the
            // raid behind the leader passes inside its reach (2026-11-03: the walk to a Core Hound pack's
            // camp went past the next pack at 5 yd; both packs and Lucifron joined). The path search to
            // a far target gives up before the packs on its way are seen, so this is the last word.
            if (!ambush && dist > 32.0f)
            {
                std::list<Creature*> around;
                MaNGOS::AnyUnitInObjectRangeCheck check(me, 32.0f);
                MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(around, check);
                Cell::VisitGridObjects(me, searcher, 32.0f);
                Creature* passing = nullptr;
                float best = 33.0f;
                Creature* timed = pilot.timedBy.IsEmpty() ? nullptr : me->GetMap()->GetCreature(pilot.timedBy);
                Creature* left = pilot.passedFrom.IsEmpty() ? nullptr : me->GetMap()->GetCreature(pilot.passedFrom);
                Creature* bossNear = nullptr;
                for (Creature* c : around)
                {
                    if (pilot.passHops >= 3)
                        break;
                    if (!Pullable(me, c, pilot, true) || SamePack(target, c) || std::fabs(c->GetPositionZ() - me->GetPositionZ()) >= 15.0f)
                        continue;
                    if (left && (c == left || SamePack(left, c)))
                        continue;   // never back to the pull it just stepped off (2026-11-03: Firewalker <-> Lava Elemental)
                    if (timed && (c == timed || (c->GetCreatureGroup() && c->GetCreatureGroup() == timed->GetCreatureGroup())))
                        continue;   // the walker the pull is timed around: the timing keeps him away
                    if (BossOf(c))
                    {
                        bossNear = c;   // a boss's pack is never "the next pull" by the way
                        continue;
                    }
                    if (me->GetDistance(c) < best)
                    {
                        best = me->GetDistance(c);
                        passing = c;
                    }
                }
                if (!passing && bossNear && !(timed && (bossNear == timed || SamePack(timed, bossNear))))
                {
                    // The walk passes a boss's pack: this pull waits, walking on would wake him.
                    Note(pilot, me, "the walk to %s passes %s (%.0f yd) - it waits", target->GetName(), bossNear->GetName(),
                        me->GetDistance(bossNear));
                    pilot.skip[pilot.target] = WorldTimer::getMSTime() + 3 * 60 * 1000;
                    pilot.bossPassSkip[pilot.target] = pilot.skip[pilot.target];
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    me->StopMoving();
                    MoveToSafe(me, pilot);
                    return false;
                }
                // The boss the pull is timed around comes near while the raid walks in: back to the clear spot.
                // [TACTICS] 2026-11-16 R3W4 MC Geddon: the back-off began at the leader's 51 yd while a rogue walking ahead
                // was 9 yd from him; he woke and brought his Firewalker pack. Gated by SuiTactic::PatrolBackoffWholeRaid.
                bool memberNear = false;
                if (timed && SuiTactic::On(me, SuiTactic::PatrolBackoffWholeRaid, timed) && me->GetGroup())
                    for (GroupReference* itr = me->GetGroup()->GetFirstMember(); itr && !memberNear; itr = itr->next())
                        if (Player* m = itr->getSource())
                            if (m->IsAlive() && m->IsInMap(me) && m->GetDistance(timed) < 50.0f)
                                memberNear = true;
                // (never from the pull target itself: R3W15 a skipped Lava Surger timed its own pull and the leader backed off
                // from it 15 min - "Lava Surger comes near on the walk to Lava Surger" - 2026-11-17, same gate)
                if (timed && timed != target && timed->IsAlive() && !timed->IsInCombat() && (me->GetDistance(timed) < 60.0f || memberNear))
                {
                    if (pilot.lastEvent.find("comes near") == std::string::npos)
                        Note(pilot, me, "%s comes near (%.0f yd) on the walk to %s - backing off", timed->GetName(),
                            me->GetDistance(timed), target->GetName());
                    // [TACTICS] 2026-11-23 R4W15 04:50-05:00, imp room: a skipped Lava Surger loitered 42-57 yd from the walk to a
                    // Flame Imp pack and the leader backed off from it every second for 10 min (594 notes, no pull); the loop
                    // ended when the Surger was taken first (05:06, 27 s, 0 dead). After 120 s of backing off from the same
                    // walker for the same pull, the walker is the next pull. Gated by SuiTactic::TimedWalkerGoesFirst.
                    if (pilot.comeNearTarget != pilot.target)
                    {
                        pilot.comeNearTarget = pilot.target;
                        pilot.comeNearMs = 0;
                    }
                    pilot.comeNearMs += step;
                    auto cs = pilot.corridorSkip.find(timed->GetObjectGuid());
                    bool const corridorHeld = cs != pilot.corridorSkip.end() && WorldTimer::getMSTime() < cs->second;
                    if (pilot.comeNearMs >= 120000 && !corridorHeld && SuiTactic::On(me, SuiTactic::TimedWalkerGoesFirst, timed) &&
                        Pullable(me, timed, pilot, true) &&
                        PathLength(me, timed->GetPositionX(), timed->GetPositionY(), timed->GetPositionZ()) >= 0.0f)
                    {
                        Note(pilot, me, "%s (spawn %u) has come near the walk to %s for 120 s - it goes first", timed->GetName(),
                            timed->GetDBTableGUIDLow(), target->GetName());
                        pilot.skip.erase(timed->GetObjectGuid());
                        pilot.comeNearMs = 0;
                        pilot.comeNearTarget.Clear();
                        pilot.target = timed->GetObjectGuid();
                        pilot.targetEntry = timed->GetEntry();
                        pilot.timedBy.Clear();
                        pilot.planned = false;
                        pilot.stuckMs = 0;
                        pilot.bestDist = me->GetDistance(timed);
                        return true;
                    }
                    // [TACTICS] 2026-11-16 R3W5 MC Lucifron: MoveToSafe gives no order while the leader is walking, so
                    // "backing off" went on walking to the Core Hounds - 56 -> 26 yd from Lucifron in 4 s, he and five
                    // hounds woke on the leader (40/40). Here the back-off replaces the walk: to the clear spot when it lies
                    // further from him, else 20 yd straight away from him. Gated by SuiTactic::BackoffAwayFromWalker.
                    if (SuiTactic::On(me, SuiTactic::BackoffAwayFromWalker, timed))
                    {
                        static std::unordered_map<uint32, uint32> nextOrder;
                        uint32 const nowMs = WorldTimer::getMSTime();
                        uint32& next = nextOrder[me->GetGUIDLow()];
                        if (nowMs >= next)
                        {
                            next = nowMs + 1500;
                            float const dMe = me->GetDistance2d(timed);
                            float tx, ty, tz;
                            if (pilot.hasSafe && timed->GetDistance2d(pilot.safeX, pilot.safeY) > dMe + 10.0f)
                            {
                                tx = pilot.safeX; ty = pilot.safeY; tz = pilot.safeZ;
                            }
                            else
                            {
                                float dx = me->GetPositionX() - timed->GetPositionX(), dy = me->GetPositionY() - timed->GetPositionY();
                                float const len = std::max(1.0f, std::sqrt(dx * dx + dy * dy));
                                tx = me->GetPositionX() + dx / len * 20.0f;
                                ty = me->GetPositionY() + dy / len * 20.0f;
                                tz = me->GetPositionZ();
                                me->UpdateAllowedPositionZ(tx, ty, tz);
                            }
                            me->GetMotionMaster()->MovePoint(0, tx, ty, tz, MOVE_PATHFINDING | MOVE_RUN_MODE);
                        }
                        return true;
                    }
                    if (!MoveToSafe(me, pilot) && me->IsMoving())
                        me->StopMoving();
                    return true;
                }
                // [TACTICS] 2026-11-23 R4W18 MC 18:04-18:07, corridor: the Lava Surger skipped 15 min for having no ambush was
                // un-skipped 52 s later as standing 28 yd from the walk to a Molten Destroyer; it woke on the way in and five
                // Firelords/Annihilators plus an Ancient Core Hound joined, 40/40 in 106 s. A patrol skipped for having no ambush
                // stays skipped; the pull whose walk passes it waits with it. Gated by SuiTactic::AmbushSkipHolds.
                if (passing && pilot.ambushSkipped.count(passing->GetObjectGuid()))
                {
                    auto as = pilot.skip.find(passing->GetObjectGuid());
                    if (as != pilot.skip.end() && WorldTimer::getMSTime() < as->second &&
                        SuiTactic::On(me, SuiTactic::AmbushSkipHolds, passing))
                    {
                        Note(pilot, me, "%s (spawn %u) is skipped for having no ambush and stands %.0f yd from the walk to %s - it waits with it",
                            passing->GetName(), passing->GetDBTableGUIDLow(), best, target->GetName());
                        pilot.skip[pilot.target] = as->second;
                        pilot.phase = Phase::Idle;
                        pilot.target.Clear();
                        pilot.planned = false;
                        if (!MoveToSafe(me, pilot) && me->IsMoving())
                            me->StopMoving();
                        return false;
                    }
                }
                if (passing && GeddonDragBars(me, passing))
                {
                    Note(pilot, me, "%s (spawn %u) stands %.0f yd from the walk to %s - barred while Baron Geddon lives (ruling 34)",
                        passing->GetName(), passing->GetDBTableGUIDLow(), best, target->GetName());
                    passing = nullptr;
                }
                if (passing)
                {
                    Note(pilot, me, "%s (entry %u) stands %.0f yd from the walk to %s - it goes first", passing->GetName(),
                        passing->GetEntry(), best, target->GetName());
                    pilot.skip.erase(passing->GetObjectGuid());
                    pilot.passedFrom = pilot.target;
                    ++pilot.passHops;
                    pilot.target = passing->GetObjectGuid();
                    pilot.targetEntry = passing->GetEntry();
                    pilot.planned = false;
                    pilot.stuckMs = 0;
                    pilot.bestDist = best;
                    if (me->IsMoving())
                        me->StopMoving();
                    return true;
                }
            }
            if (pilot.planned)
            {
                if (me->GetDistance(pilot.campX, pilot.campY, pilot.campZ) <= 4.0f)
                {
                    me->StopMoving();
                    pilot.phase = Phase::Pull;
                    pilot.gatherMs = 0;
                    pilot.patrolWaitMs = 0;
                    pilot.stuckMs = 0;
                    pilot.pullShotMs = 0;
                    pilot.assistWaitMs = 0;
                    pilot.bestDist = me->GetDistance(pilot.pullX, pilot.pullY, pilot.pullZ);
                    return true;
                }
                pilot.approachMs += step;
                // [TACTICS] 2026-11-28 judge ruling 46: after a restart the raid walks in to the drag camp (720,-712); the walk's closest
                // approach to Baron Geddon's walk is logged once, and under 40 yd (his 28-33 yd reach + margin) the raid crosses as one
                // group only with him >= 90 yd away and walking off. Gated by SuiTactic::GeddonDrag.
                if (pilot.lured && target->GetEntry() == 12056 && SuiTactic::On(me, SuiTactic::GeddonDrag, target))
                {
                    if (pilot.dragCross < 0)
                    {
                        PathInfo wp(me);
                        wp.calculate(pilot.campX, pilot.campY, pilot.campZ, false);
                        float gmin = 1e9f;
                        for (auto const& pt : wp.getPath())
                            gmin = std::min(gmin, RouteGap(target, pt.x, pt.y, pt.z));
                        pilot.dragCross = gmin < 40.0f ? 1 : 0;
                        Note(pilot, me, "%s: the walk to the drag camp passes %.0f yd from his walk%s", target->GetName(), gmin,
                            gmin < 40.0f ? " - crossing in a window only" : "");
                    }
                    if (pilot.dragCross == 1)
                    {
                        float const gd = me->GetDistance(target);
                        bool const off = pilot.dragCrossLastG > 0.0f && gd > pilot.dragCrossLastG + 0.5f;
                        pilot.dragCrossLastG = gd;
                        if (!(gd >= 90.0f && off) && pilot.dragCrossMs < 180000)
                        {
                            pilot.dragCrossMs += step;
                            if (pilot.dragCrossMs % 10000 < step)
                                Note(pilot, me, "%s: waiting to cross toward the drag camp (he is %.0f yd away)", target->GetName(), gd);
                            if (me->IsMoving())
                                me->StopMoving();
                            return true;
                        }
                        pilot.dragCross = 2;
                        Note(pilot, me, "%s: %.0f yd away and walking off - the raid crosses to the drag camp", target->GetName(), gd);
                        me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
                        return true;
                    }
                }
                if (pilot.planFresh)
                {
                    // The walk under way was straight at the target (2026-09-25: the leader kept on it
                    // after the plan, passed 14 yd from a Flameguard pack and died alone).
                    pilot.planFresh = false;
                    me->StopMoving();
                    pilot.moveCooldownMs = 3000;
                    me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING);
                    return true;
                }
                float const toCamp = me->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
                if (toCamp < pilot.bestDist - 3.0f || Moved(me, pilot))
                {
                    pilot.bestDist = std::min(pilot.bestDist, toCamp);
                    pilot.stuckMs = 0;
                }
                else if ((pilot.stuckMs += step) >= kStuckMs)
                {
                    Note(pilot, me, "could not reach the camp for %s (entry %u) - skipped", target->GetName(),
                        target->GetEntry());
                    pilot.skip[pilot.target] = WorldTimer::getMSTime() + 10 * 60 * 1000;
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    return false;
                }
                if (pilot.moveCooldownMs > step)
                    pilot.moveCooldownMs -= step;
                else if (!me->IsMoving())
                {
                    pilot.moveCooldownMs = 3000;
                    me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING);
                }
                return true;
            }
            // Unplanned, the walk stops at the first idle hostile 30 yd out, whoever it is: a wide
            // pack's nearest member, not its chosen one, decides where its reach begins (2026-11-03:
            // walking at one Flame Imp, the leader passed the others at 1 yd - 25 imps and a Surger).
            // The target itself counts, sight or not: the Pull phase closes in for sight alone
            // (2026-11-07: no sight into the imp pit until 0 yd, so the walk went on into 20 imps
            // with the raid stacked on the leader - 39 dead in 50 s).
            Creature* nearIdle = nullptr;
            {
                std::list<Creature*> around;
                MaNGOS::AnyUnitInObjectRangeCheck check(me, 30.0f);
                MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(around, check);
                Cell::VisitGridObjects(me, searcher, 30.0f);
                float best = 31.0f;
                for (Creature* c : around)
                    if (Pullable(me, c, pilot) && std::fabs(c->GetPositionZ() - me->GetPositionZ()) < 15.0f && me->GetDistance(c) < best)
                    {
                        best = me->GetDistance(c);
                        nearIdle = c;
                    }
                if (nearIdle && nearIdle != target)
                {
                    Note(pilot, me, "%s (entry %u) stands %.0f yd from the walk to %s - it is the pull", nearIdle->GetName(),
                        nearIdle->GetEntry(), best, target->GetName());
                    pilot.target = nearIdle->GetObjectGuid();
                    pilot.targetEntry = nearIdle->GetEntry();
                    target = nearIdle;
                    dist = me->GetDistance(target);
                }
            }
            if ((dist <= kCampYards && me->IsWithinLOSInMap(target)) || nearIdle)
            {
                // Close enough: this is the camp. The raid gathers here and holds while the
                // leader goes in alone.
                me->StopMoving();
                pilot.campX = me->GetPositionX();
                pilot.campY = me->GetPositionY();
                pilot.campZ = me->GetPositionZ();
                // ...and the pull spot too: a shot from here, not a walk into the pack (2026-09-25:
                // unplanned pulls walked the leader into Firewalker packs, "aggroed at 0 yd").
                pilot.pullX = pilot.campX;
                pilot.pullY = pilot.campY;
                pilot.pullZ = pilot.campZ;
                pilot.pullShotMs = 0;
                pilot.assistWaitMs = 0;
                pilot.phase = Phase::Pull;
                pilot.gatherMs = 0;
                pilot.patrolWaitMs = 0;
                pilot.stuckMs = 0;
                pilot.bestDist = dist;
                return true;
            }
            pilot.approachMs += step;
            if (dist < pilot.bestDist - 3.0f || Moved(me, pilot))
            {
                pilot.bestDist = std::min(pilot.bestDist, dist);
                pilot.stuckMs = 0;
            }
            else if ((pilot.stuckMs += step) >= kStuckMs)
            {
                Note(pilot, me, "no progress toward %s (entry %u) for %u s - skipped", target->GetName(),
                    target->GetEntry(), kStuckMs / 1000);
                pilot.skip[pilot.target] = WorldTimer::getMSTime() + 10 * 60 * 1000;
                pilot.phase = Phase::Idle;
                pilot.target.Clear();
                return false;
            }
            if (pilot.moveCooldownMs > step)
                pilot.moveCooldownMs -= step;
            else if (!me->IsMoving())
            {
                pilot.moveCooldownMs = 3000;
                me->GetMotionMaster()->MovePoint(0, target->GetPositionX(), target->GetPositionY(),
                    target->GetPositionZ(), MOVE_PATHFINDING);
            }
            return true;
        }

        if (pilot.phase == Phase::Pull)
        {
            // [TACTICS] 2026-11-25 R4W26 07:53: Lava pack P91261 (routed before Geddon) was pulled while Baron Geddon walked
            // past it - he joined at +1 s, 40/40. A routed pull waits at the camp while a patrolling boss whose walk passes the
            // target is within 100 yd of it (3 min at most; 75 yd let Geddon back in at +2 s, R4W27 12:22). Gated by SuiTactic::RouteRunner.
            // [TACTICS] 2026-11-27 judge ruling 28: the kite of P91261 - the puller alone waits at a staging spot 53 yd off Baron
            // Geddon's walk (690,-735) and goes once KiteWindow shows him running away and >= 40 yd from the whole kite; he is
            // back at the staging spot if Geddon comes within 40 yd before the pull (the next lap). Gated by SuiTactic::P91261Kite.
            if (pilot.kite && target && target->IsAlive() && !target->IsInCombat() && SuiTactic::On(me, SuiTactic::P91261Kite, target))
                if (Creature* g = me->FindNearestCreature(12056, 600.0f, true))
                    if (!g->IsInCombat())
                    {
                        float const sx = 690.0f, sy = -735.0f;
                        if (pilot.kitePhase == 0)
                        {
                            if (me->GetDistance2d(sx, sy) > 4.0f)
                            {
                                if (!me->IsMoving())
                                {
                                    float sz = me->GetPositionZ() + 5.0f;
                                    me->UpdateAllowedPositionZ(sx, sy, sz);
                                    me->GetMotionMaster()->MovePoint(0, sx, sy, sz, MOVE_PATHFINDING | MOVE_RUN_MODE);
                                }
                                return true;
                            }
                            if (me->IsMoving())
                                me->StopMoving();
                            float gd = 0.0f, mn = 0.0f;
                            bool const go = KiteWindow(me, g, sx, sy, target->GetPositionX(), target->GetPositionY(), pilot.campX,
                                pilot.campY, pilot.kiteLastGd, gd, mn);
                            pilot.kiteLastGd = gd;
                            if (!go)
                            {
                                pilot.kiteMs += step;
                                if (pilot.kiteMs % 10000 < step)
                                    Note(pilot, me, "kite %s: waiting at the staging spot - Baron Geddon %.0f yd from the pack, projected %.0f yd at the closest",
                                        pilot.routeStepId.c_str(), gd, mn);
                                return true;
                            }
                            pilot.kitePhase = 1;
                            Note(pilot, me, "kite %s: Baron Geddon %.0f yd from the pack and running away, projected %.0f yd at the closest - the puller goes (camp (%.0f, %.0f), %.0f yd from the pack, %.0f yd from his walk)",
                                pilot.routeStepId.c_str(), gd, mn, pilot.campX, pilot.campY, target->GetDistance(pilot.campX, pilot.campY, pilot.campZ),
                                RouteGap(g, pilot.campX, pilot.campY, pilot.campZ));
                        }
                        else if (me->GetDistance(g) < 40.0f)
                        {
                            Note(pilot, me, "kite %s: Baron Geddon %.0f yd from the puller before the pull - back to the staging spot for the next lap",
                                pilot.routeStepId.c_str(), me->GetDistance(g));
                            pilot.kitePhase = 0;
                            pilot.kiteLastGd = 0.0f;
                            return true;
                        }
                        if ((pilot.kiteLogMs += step) >= 1000)
                        {
                            pilot.kiteLogMs = 0;
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[KITE] %s: puller -> Baron Geddon %.0f yd (going in, %.0f yd to the pack)",
                                me->GetName(), me->GetDistance(g), me->GetDistance(target));
                        }
                    }
            // [TACTICS] 2026-11-28 ruling 58 drill: a Geddon window pull is timed by its window, not by this hold. GeddonDrag.
            if (!pilot.kite && !(pilot.blockWinActive && SuiTactic::On(me, SuiTactic::GeddonDrag, me->GetMap()->GetCreature(pilot.timedBy))) &&
                pilot.routed && target && target->IsAlive() && !target->IsInCombat() && SuiTactic::On(me, SuiTactic::RouteRunner))
                if (Creature* boss = PatrollingBossNear(me, pilot, target))
                    if (boss != target && !boss->IsInCombat() && boss->GetDistance(target) < 100.0f && pilot.routeHoldMs < 180000)
                    {
                        pilot.routeHoldMs += step;
                        if (pilot.routeHoldMs % 15000 < step)
                            Note(pilot, me, "route %s: %s walks %.0f yd from %s - the pull waits at the camp", pilot.routeStepId.c_str(),
                                boss->GetName(), boss->GetDistance(target), target->GetName());
                        if (me->GetDistance(pilot.campX, pilot.campY, pilot.campZ) > 4.0f)
                        {
                            if (!me->IsMoving())
                                me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
                        }
                        else if (me->IsMoving())
                            me->StopMoving();
                        return true;
                    }
            // [TACTICS] 2026-11-25 R4W28 15:39 imp room: both deferred Surgers (56842/56843) were beside the imp pack when it was
            // pulled - 27 imps and two Surgers at +0 s, 40/40. A routed pull of a pack also waits at the camp while an idle patrol
            // is within 60 yd of the target (60 s at most: R4W29 to Lucifron its waits that did not clear in 30 s ran to the 3 min cap
            // and pulled anyway, 0 dead - 10.8 min of 54). Gated by SuiTactic::RouteRunner.
            // [TACTICS] 2026-11-28 R5W3 n1 14:31 (s54b): this hold ran after the window and the pull went on a stale window -
            // a Geddon window pull skips it (its window already waited for walkers). Gated by SuiTactic::GeddonDrag.
            if (pilot.routed && target && target->IsAlive() && !target->IsInCombat() && !Patrols(target) &&
                !(pilot.blockWinActive && SuiTactic::On(me, SuiTactic::GeddonDrag, me->GetMap()->GetCreature(pilot.timedBy))) &&
                pilot.departHold[pilot.routeStepId] < 60000 && SuiTactic::On(me, SuiTactic::RouteRunner))
            {
                std::list<Creature*> near;   // (ruling 75: kept for the scope of the old check; the gate below projects)
                MaNGOS::AnyUnitInObjectRangeCheck check(target, 60.0f);
                MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
                Cell::VisitGridObjects(target, searcher, 60.0f);
                // ruling 86: breadcrumbs of the walk out (every 4 yd), cleared at the camp
                if (me->GetDistance(pilot.campX, pilot.campY, pilot.campZ) <= 4.0f)
                    pilot.outbound.clear();
                else if (pilot.outbound.empty() ||
                    std::hypot(pilot.outbound.back().first - me->GetPositionX(), pilot.outbound.back().second - me->GetPositionY()) >= 4.0f)
                    pilot.outbound.push_back({me->GetPositionX(), me->GetPositionY()});
                // [TACTICS-SCOPE-EXEMPT: pull correctness, every routed pull] judge ruling 75: the patrol is PROJECTED over the
                // leader's trip (camp -> spot -> camp at 7 yd/s) + 30 s, not taken where it stands now (s20 R5W3 12:25 / R5W4 16:18).
                Creature* walker = nullptr;
                float walkerClosest = 1e9f;
                char const* walkerPhase = "target";
                {
                    // (R5W5 19:10 refinement: against the TARGET for the trip out + the shot, then against the CAMP - where the fight
                    // is - for the return + 30 s; a hound lapping past the target no longer defers every pull on its lap)
                    float const outS = std::hypot(pilot.pullX - pilot.campX, pilot.pullY - pilot.campY) / 7.0f + 2.0f;
                    float const tripS = 2.0f * outS + 30.0f;
                    std::list<Creature*> far;
                    MaNGOS::AnyUnitInObjectRangeCheck fcheck(target, 200.0f);
                    MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> fsearch(far, fcheck);
                    Cell::VisitGridObjects(target, fsearch, 200.0f);
                    for (Creature* c : far)
                        if (c != target && c->IsAlive() && !c->IsInCombat() && c->IsHostileTo(me) && Patrols(c) && !SamePack(target, c) &&
                            // [TACTICS] 2026-11-29 judge ruling 156: the imp room as plain packs - its Surgers are no walkers for its imp
                            // steps (they come and are tanked at the camp). Gated by SuiTactic::ImpRoomPlainPacks.
                            !(target->GetEntry() == 11669 && ImpRoomSurger(c) && SuiTactic::On(me, SuiTactic::ImpRoomPlainPacks, target)))
                        {
                            // judge ruling 90: (1) target for the trip out + the shot; (2) the run to the camp against the projected pack
                            // (about 7 yd/s, 5 samples); (3) the camp: no limit when it clears every point of the walk by 60 yd, else the
                            // return + 60 s (no fight-length median kept yet)
                            float const runLen = std::hypot(pilot.campX - target->GetPositionX(), pilot.campY - target->GetPositionY());
                            float const runS = runLen / 7.0f;
                            float const pT = ProjectedClosest(c, target->GetPositionX(), target->GetPositionY(), outS);
                            float pR = 1e9f;
                            for (int k = 1; k <= 5; ++k)
                            {
                                float const f = float(k) / 5.0f;
                                float const sx = target->GetPositionX() + (pilot.campX - target->GetPositionX()) * f;
                                float const sy = target->GetPositionY() + (pilot.campY - target->GetPositionY()) * f;
                                pR = std::min(pR, ProjectedClosest(c, sx, sy, outS + runS * f + 1.0f, outS + runS * (f - 0.2f)));
                            }
                            float walkGap = 1e9f;
                            ForEachRoutePoint(c, [&](float x, float y, float) { walkGap = std::min(walkGap, std::hypot(x - pilot.campX, y - pilot.campY)); });
                            float const pC = walkGap >= 60.0f ? 1e9f : ProjectedClosest(c, pilot.campX, pilot.campY, outS + runS + 60.0f, outS + runS);
                            float const pc = std::min({pT, pR, pC});
                            if (pc < 60.0f && pc < walkerClosest)
                            {
                                walkerClosest = pc;
                                walker = c;
                                walkerPhase = pc == pT ? "target" : pc == pR ? "run" : "camp";
                            }
                        }
                }
                // [TACTICS-SCOPE-EXEMPT: pull correctness, every routed pull] judge ruling 104 (a): hysteresis - after a WAIT the pull goes
                // only once the walker has projected clear for 10 s straight; the hold counts per step (a FIRE no longer resets it: R5W5
                // 20:51-20:52 s17 flipped WAIT/FIRE 12 times and the 55 s cap never came); the flips are logged per step
                uint32& hold = pilot.departHold[pilot.routeStepId];
                uint32& flips = pilot.departFlips[pilot.routeStepId];
                if (walker)
                {
                    if (pilot.departWaiting && pilot.departClearMs > 0)
                        ++flips;   // clear -> WAIT
                    pilot.departWaiting = true;
                    pilot.departClearMs = 0;
                }
                else if (pilot.departWaiting)
                {
                    if (pilot.departClearMs == 0)
                        ++flips;   // WAIT -> clear
                    pilot.departClearMs += step;
                    if (pilot.departClearMs >= 10000)
                    {
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DEPART] %s: FIRE - %s (spawn %u): no idle patrol projected within 60 yd for 10 s, held %u s on step %s, %u flip(s) (ruling 75, 104 a)",
                            me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), hold / 1000, pilot.routeStepId.c_str(), flips);
                        pilot.departWaiting = false;
                        pilot.departClearMs = 0;
                    }
                }
                // [TACTICS] 2026-11-28 judge ruling 100: R5W5's MC make-up skipped s11-s18 in 16 min (hounds and a Surger whose loops
                // cross the packs never project clear) - W3/W4 cleared them under the old rule: hold up to 60 s, then pull. Restored for
                // every step but s20 (wiped twice under it, keeps ruling 75's skip). Gated by SuiTactic::RouteRunner.
                // (judge ruling 105 (1): per step - the restore runs for every step but s20 while walker-first-tag is switched off in
                // sui-tactics-off.txt, and with (A) on for a step whose Core Hound/Surger has no legal tag point; (A) acts wherever one
                // exists. The tag point is planned at the walker's second block, here, from this step's camp.)
                bool restore = false;
                if (walker && hold >= 55000 && pilot.routeStepId != "s20" && SuiTactic::On(me, SuiTactic::RouteRunner))
                {
                    if (SuiTactic::OffByFile("walker-first-tag"))
                        restore = true;
                    else if (SuiTactic::On(me, SuiTactic::WalkerFirstTag, walker))
                    {
                        uint32 const ws = walker->GetDBTableGUIDLow();
                        if (!pilot.noTagWalkers.count(ws) && pilot.walkerBlocks[ws] + 1 >= 2)
                        {
                            WalkerTagPlan const plan = PlanWalkerTag(me, walker, pilot.campX, pilot.campY, pilot.campZ);
                            if (!plan.legal)
                            {
                                pilot.noTagWalkers.insert(ws);
                                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER-A] %s: NO TAG POINT - %s (spawn %u), camp (%.0f, %.0f): best (%.0f, %.0f) of %u points, clearance %.1f yd - worst body %s (spawn %u) %.1f yd (%s) (ruling 100 A, 105)",
                                    me->GetName(), walker->GetName(), ws, pilot.campX, pilot.campY, plan.qx, plan.qy, plan.points,
                                    plan.points ? plan.chk.margin : -999.0f, plan.chk.by ? plan.chk.by->GetName() : "-",
                                    plan.chk.by ? plan.chk.by->GetDBTableGUIDLow() : 0, plan.chk.byDist, plan.chk.why);
                            }
                        }
                        restore = pilot.noTagWalkers.count(ws) != 0;
                        if (restore && pilot.restoreLogged.insert(pilot.routeStepId).second)
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER] %s: no tag point - restore: step %s, %s (spawn %u) - hold, then pull at the 55 s cap (ruling 105)",
                                me->GetName(), pilot.routeStepId.c_str(), walker->GetName(), ws);
                    }
                    // [TACTICS] 2026-11-28 judge ruling 111 (R5W5 n2 22:18 s22): a walker outside walker-first-tag's scope takes the restore
                    // (ruling 105: "(A) where legal, otherwise the restore"); a boss walker (Lucifron) defers the step 60 s instead - his
                    // walk-hold times the departure. Gated by SuiTactic::RouteRunner.
                    else if (walker->IsWorldBoss())
                    {
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER] %s: boss walker %s (spawn %u) projected %.0f yd at the 55 s cap - step %s deferred 60 s (ruling 111)",
                            me->GetName(), walker->GetName(), walker->GetDBTableGUIDLow(), walkerClosest, pilot.routeStepId.c_str());
                        pilot.skip[pilot.target] = WorldTimer::getMSTime() + 60 * 1000;
                        hold = 0;
                        pilot.departWaiting = false;
                        pilot.departClearMs = 0;
                        pilot.phase = Phase::Idle;
                        pilot.target.Clear();
                        return false;
                    }
                    else
                    {
                        restore = true;
                        if (pilot.restoreLogged.insert(pilot.routeStepId).second)
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER] %s: walker %s (spawn %u) outside (A)'s scope - restore: step %s (ruling 111)",
                                me->GetName(), walker->GetName(), walker->GetDBTableGUIDLow(), pilot.routeStepId.c_str());
                    }
                }
                // [TACTICS] 2026-11-29 judge ruling 129 (1) (iii): a step whose pack blocked a walk and whose pull is not legal either takes
                // the restore - held, then pulled at the 55 s cap. Gated by SuiTactic::WalkClearOfPacks.
                if (!restore && walker && hold >= 55000 && pilot.walkRestore.count(pilot.routeStepId) &&
                    (SuiTactic::On(me, SuiTactic::WalkClearOfPacks) || SuiTactic::On(me, SuiTactic::WalkDeferredPacks)))
                {
                    restore = true;
                    if (pilot.restoreLogged.insert(pilot.routeStepId).second)
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK] %s: step %s blocked a walk and its pull is not legal - restore: hold, then pull at the 55 s cap (ruling 129, 105)",
                            me->GetName(), pilot.routeStepId.c_str());
                }
                // [TACTICS] 2026-11-29 judge ruling 151 / ruling 150 check: R5W6 fight 5 (07:42:36) the 55 s restore pulled Firelord 56800
                // with Lava Surger 56839 projected 10 yd in the camp phase; it walked into the fight at +48 s. In the Firelord area a restore
                // never fires into a camp-phase projection inside 30 yd: the step takes the LIMIT branch (deferred). Gated by SuiTactic::FirelordCampHold.
                if (restore && walker && walkerClosest < 30.0f && std::strcmp(walkerPhase, "camp") == 0 && FirelordAreaOn(me, target))
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DEPART] %s: NO RESTORE - %s (spawn %u): %s (spawn %u) projected %.0f yd in the camp phase - not pulled into it (ruling 151/150)",
                        me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), walker->GetName(), walker->GetDBTableGUIDLow(), walkerClosest);
                    restore = false;
                }
                if (restore)
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DEPART] %s: FIRE (ruling 100 restore) - %s (spawn %u) after %u s: %s (spawn %u) projected %.0f yd in the %s phase, now %.0f yd from the target, %.0f yd from the camp",
                        me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), hold / 1000, walker->GetName(),
                        walker->GetDBTableGUIDLow(), walkerClosest, walkerPhase, walker->GetDistance(target),
                        walker->GetDistance(pilot.campX, pilot.campY, pilot.campZ));
                    hold = 60000;   // the gate runs only below 60 s on this step: the pull goes on
                    return true;
                }
                if (walker && hold >= 55000)
                {
                    // [TACTICS] 2026-11-28 judge ruling 100 (A): 75's WAIT has an act branch - an Ancient Core Hound or Lava Surger that
                    // runs it to the limit counts a block; the step stays deferred and the second block makes the walker the next pull
                    // (its tag-point pull). Gated by SuiTactic::WalkerFirstTag.
                    if (SuiTactic::On(me, SuiTactic::WalkerFirstTag, walker))
                    {
                        WalkerBlocked(me, pilot, walker, "75 WAIT to the 55 s limit");
                        SkipRouted(me, pilot, "a walker never projected clear of the target (ruling 75, 100 A)");
                    }
                    else
                    SkipRouted(me, pilot, "an idle patrol never projected clear of the target (ruling 75)");
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DEPART] %s: LIMIT - %s (spawn %u): held %u s on step %s, %u flip(s) (ruling 75, 104 a)",
                        me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), hold / 1000, pilot.routeStepId.c_str(), flips);
                    hold = 0;   // a retaken step holds afresh
                    pilot.departWaiting = false;
                    pilot.departClearMs = 0;
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    return false;
                }
                if (walker || pilot.departWaiting)
                {
                    if (walker)
                        hold += step;
                    else if (pilot.departClearMs % 5000 < step)
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DEPART] %s: CLEAR %u of 10 s - %s (spawn %u), held %u s on step %s (ruling 104 a)",
                            me->GetName(), pilot.departClearMs / 1000, target->GetName(), target->GetDBTableGUIDLow(), hold / 1000, pilot.routeStepId.c_str());
                    if (walker && hold % 15000 < step)
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DEPART] %s: WAIT - %s (spawn %u): %s projected %.0f yd in the %s phase (now %.0f yd from the target) (ruling 75/90)",
                            me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), walker->GetName(), walkerClosest, walkerPhase,
                            walker->GetDistance(target));
                    if (me->GetDistance(pilot.campX, pilot.campY, pilot.campZ) > 4.0f)
                    {
                        float const margin = GroupReachMargin(me, target, 3.0f);
                        if (margin >= 0.0f)
                        {
                            if (me->IsMoving())
                                me->StopMoving();
                            if ((walker ? hold : pilot.departClearMs) % 15000 < step)
                                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[RETREAT] %s: holds where he stands, %.0f yd outside reach+3 of %s's group (ruling 75)",
                                    me->GetName(), margin, target->GetName());
                        }
                        else
                        {
                            // ruling 86: back along the outbound path reversed (it passed the checks on the way out)
                            while (!pilot.outbound.empty() &&
                                std::hypot(pilot.outbound.back().first - me->GetPositionX(), pilot.outbound.back().second - me->GetPositionY()) < 2.5f)
                                pilot.outbound.pop_back();
                            float bx = pilot.campX, by = pilot.campY, bz = pilot.campZ;
                            if (!pilot.outbound.empty())
                            {
                                bx = pilot.outbound.back().first;
                                by = pilot.outbound.back().second;
                                me->UpdateAllowedPositionZ(bx, by, bz);
                            }
                            if (!me->IsMoving())
                            {
                                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[RETREAT] %s: back along the outbound path (%u points left) - %.0f yd inside reach+3 of %s's group (ruling 75/86)",
                                    me->GetName(), uint32(pilot.outbound.size()), -margin, target->GetName());
                                me->GetMotionMaster()->MovePoint(0, bx, by, bz, MOVE_PATHFINDING | MOVE_RUN_MODE);
                            }
                        }
                    }
                    else if (me->IsMoving())
                        me->StopMoving();
                    return true;
                }
            }
            if (pilot.routed && !pilot.routeSpot && target && target->IsAlive() && !target->IsInCombat())
            {
                // [TACTICS] 2026-11-23 R4W19 22:58 imp room: a routed Lava Surger was followed onto an imp pack it walked
                // beside (40/40). A routed walker is closed on only while no idle pack stands within 35 yd of it; else the
                // raid holds at the camp until it walks clear (3 min at most, then the step is skipped). Gated by RouteRunner.
                // R4W19 23:19: followed 223 yd from the camp, the walk passed Firelord 91280 and Annihilator 91273 (leader dead
                // in 14 s) - a walker comes to the raid: closed on only within 60 yd of the camp.
                // R4W22 12:27: holding for walkers that never came near the camp left them to walk into later fights (R56853 and
                // R56852 joined a Firelord pull, 40/40). A walker far from the camp is closed on when the walk to it is clear.
                bool walkClear = false;
                if (target->GetDistance(pilot.campX, pilot.campY, pilot.campZ) > 60.0f)
                {
                    uint32 const nowMs = WorldTimer::getMSTime();
                    if (nowMs - pilot.routeClearCheckMs >= 2000)
                    {
                        pilot.routeClearCheckMs = nowMs;
                        pilot.routeClearVal = PathClearTo(me, target->GetPositionX(), target->GetPositionY(), target->GetPositionZ(), target);
                    }
                    walkClear = pilot.routeClearVal;
                }
                // [TACTICS] 2026-11-29 judge ruling 144 (3): a walker in the restore (no tag point / three ambush give-ups) takes it on
                // its own step too - held, then pulled at the 55 s cap. Gated by SuiTactic::WalkerFirstTag.
                bool const restoreOwn = Patrols(target) && pilot.routeHoldMs >= 55000 && pilot.noTagWalkers.count(target->GetDBTableGUIDLow()) &&
                    SuiTactic::On(me, SuiTactic::WalkerFirstTag, target);
                if (restoreOwn && pilot.restoreLogged.insert(pilot.routeStepId).second)
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER] %s: %s (spawn %u) in the restore - its own step %s pulled at the 55 s cap (ruling 144 (3), 105)",
                        me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), pilot.routeStepId.c_str());
                // [TACTICS] 2026-11-29 judge ruling 156: the imp room as plain packs - a Surger step waits at the camp until its Surger comes
                // within 50 yd (180 s at most), then it is pulled and tanked at the camp; no 150 s hold, no handoff, no (A), no ambush.
                // Gated by SuiTactic::ImpRoomPlainPacks.
                bool plainPull = false;
                if (ImpRoomSurger(target) && Patrols(target) && SuiTactic::On(me, SuiTactic::ImpRoomPlainPacks, target))
                {
                    float const dc = target->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
                    if (dc > 50.0f && pilot.routeHoldMs < 180000)
                    {
                        pilot.routeHoldMs += step;
                        if (pilot.routeHoldMs % 15000 < step)
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[IMPROOM] %s: route %s: %s (spawn %u) %.0f yd from the camp - the raid waits for it to come (ruling 156)",
                                me->GetName(), pilot.routeStepId.c_str(), target->GetName(), target->GetDBTableGUIDLow(), dc);
                        if (me->GetDistance(pilot.campX, pilot.campY, pilot.campZ) > 4.0f)
                        {
                            if (!me->IsMoving())
                                me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
                        }
                        else if (me->IsMoving())
                            me->StopMoving();
                        return true;
                    }
                    plainPull = true;
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[IMPROOM] %s: route %s: %s (spawn %u) %.0f yd from the camp after %u s - pulled as a pack (ruling 156)",
                        me->GetName(), pilot.routeStepId.c_str(), target->GetName(), target->GetDBTableGUIDLow(), dc, pilot.routeHoldMs / 1000);
                }
                // [TACTICS] 2026-11-29 judge ruling 155 (2): an imp-room Surger (56841-56843) beside a pack is not held 150 s and deferred:
                // it is handed to ruling 136's ambush at once (it is the next pull, its step stays deferred and comes back); three ambush
                // give-ups put it in the restore (144 (3)), which the hold above takes. Gated by SuiTactic::ImpRoomSurgerHandoff.
                {
                    uint32 const hs = target->GetDBTableGUIDLow();
                    if (!plainPull && !restoreOwn && (hs == 56841 || hs == 56842 || hs == 56843) && Patrols(target) && !pilot.noTagWalkers.count(hs) &&
                        (IdleNeighbours(me, target, target, 35.0f) > 0 ||
                         (target->GetDistance(pilot.campX, pilot.campY, pilot.campZ) > 60.0f && !walkClear)) &&
                        SuiTactic::On(me, SuiTactic::WalkerFirstTag, target) && SuiTactic::On(me, SuiTactic::ImpRoomSurgerHandoff, target))
                    {
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER] %s: route %s: %s (spawn %u) beside a pack - handed to the ambush, not held 150 s (ruling 155 (2))",
                            me->GetName(), pilot.routeStepId.c_str(), target->GetName(), hs);
                        pilot.walkerFirst = hs;
                        pilot.walkerFirstFor = pilot.routeStepId;
                        pilot.walkerOfStep[pilot.routeStepId] = hs;
                        pilot.walkerKeep = true;
                        SkipRouted(me, pilot, "its walker is handed to the ambush (ruling 155 (2))");
                        pilot.routeSkippedIds.erase(pilot.routeStepId);   // deferred, not skipped
                        pilot.phase = Phase::Idle;
                        pilot.target.Clear();
                        pilot.planned = false;
                        return false;
                    }
                }
                if (!plainPull && !restoreOwn && Patrols(target) && (IdleNeighbours(me, target, target, 35.0f) > 0 ||
                    (target->GetDistance(pilot.campX, pilot.campY, pilot.campZ) > 60.0f && !walkClear)) &&
                    SuiTactic::On(me, SuiTactic::RouteRunner))
                {
                    pilot.routeHoldMs += step;
                    if (pilot.routeHoldMs >= 150000)
                    {
                        // [TACTICS] 2026-11-28 judge ruling 100 (A): a walker step's own hold counts a block (s12/s15/s16/s18, R5W5 make-up);
                        // the second makes it the next pull at its tag point. Gated by SuiTactic::WalkerFirstTag.
                        if (SuiTactic::On(me, SuiTactic::WalkerFirstTag, target))
                            WalkerBlocked(me, pilot, target, "its own 150 s hold");
                        SkipRouted(me, pilot, "the walker never came clear of the packs in 150 s");
                        pilot.phase = Phase::Idle;
                        pilot.target.Clear();
                        pilot.planned = false;
                        return false;
                    }
                    if (pilot.routeHoldMs % 15000 < step)
                        Note(pilot, me, "route %s: %s is %.0f yd from the camp or beside a pack - the raid holds at the camp",
                            pilot.routeStepId.c_str(), target->GetName(), target->GetDistance(pilot.campX, pilot.campY, pilot.campZ));
                    if (me->GetDistance(pilot.campX, pilot.campY, pilot.campZ) > 4.0f)
                    {
                        if (!me->IsMoving())
                            me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
                    }
                    else if (me->IsMoving())
                        me->StopMoving();
                    return true;
                }
                pilot.pullX = target->GetPositionX();
                pilot.pullY = target->GetPositionY();
                pilot.pullZ = target->GetPositionZ();
            }
            if (!target || !target->IsAlive())
            {
                pilot.phase = Phase::Idle;
                pilot.target.Clear();
                return false;
            }
            if (target->IsInCombat())
            {
                ++pilot.pulls;
                float const aggroDist = me->GetDistance(target);
                // A pack that noticed the leader up close is fought right here: running back
                // with it at your heels means every hit lands from behind, where a tank can
                // neither block, parry nor dodge (2026-09-24: the leader died in 2 s that way).
                // The raid is within 40 yd - ranged and healers are already in reach.
                // ...but only a lone mob: a pack of elites on the leader alone kills it before the
                // other tanks and the heals arrive (2026-09-25: three Flameguard-pack elites, 9 s).
                uint32 onMe = 0;
                for (Unit* a : me->GetAttackers())
                    if (a && a->IsAlive())
                        ++onMe;
                if (CreatureGroup* g = target->GetCreatureGroup())
                {
                    uint32 pack = 0;
                    for (auto const& m : g->GetMembers())
                        if (Creature* c = me->GetMap()->GetCreature(m.first))
                            if (c->IsAlive())
                                ++pack;
                    if (Creature* lead = me->GetMap()->GetCreature(g->GetLeaderGuid()))
                        if (lead->IsAlive() && !g->ContainsGuid(lead->GetObjectGuid()))
                            ++pack;
                    onMe = std::max(onMe, pack);
                }
                // A kind that bursts around itself every few seconds is met where it stands, away from
                // the raid: brought back to the camp, it exploded on every healer (2026-09-25, Shazzrah).
                // ...the target or any of its pack, counting how many of each kind burst together
                uint32 rhythm = 0;
                {
                    std::map<uint32, uint32> kinds;
                    kinds[target->GetEntry()] = 1;
                    // its pack: linked in data, or (a summoned boss's adds) standing around it
                    std::list<Creature*> around;
                    MaNGOS::AnyUnitInObjectRangeCheck check(target, 25.0f);
                    MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(around, check);
                    Cell::VisitGridObjects(target, searcher, 25.0f);
                    for (Creature* c : around)
                        if (c != target && c->IsAlive() && c->IsHostileTo(me) && SamePack(target, c))
                            ++kinds[c->GetEntry()];
                    for (auto const& k : kinds)
                        if (SuiRaidTelemetry::EntryPulseRadius(k.first) > 0.0f)
                            if (uint32 const iv = SuiRaidTelemetry::EntryBurstInterval(k.first))
                            {
                                uint32 const together = iv / std::max<uint32>(k.second, 1u);
                                if (!rhythm || together < rhythm)
                                    rhythm = together;
                            }
                }
                // [TACTICS] 2026-11-24 R4W20 04:48: a routed Molten Destroyer pair "met where it stands" 22 yd from Firelord 56727,
                // which joined at +5 s (40/40). A routed burster is met where it stands only with no idle pack within 35 yd of it;
                // else it comes to the camp like any pull. Gated by SuiTactic::RouteRunner.
                bool const routedCrowded = pilot.routed && IdleNeighbours(me, target, target, 35.0f) > 0 &&
                    SuiTactic::On(me, SuiTactic::RouteRunner);
                if (rhythm > 0 && rhythm < 10000 && pilot.timedBy.IsEmpty() && !routedCrowded)   // a timed pull always goes to its camp, off the walk
                {
                    // A lone burster is met where it stands; a pack of them is held at the pull spot,
                    // where the other tanks (at the camp, 22 yd back) reach it as soon as it does -
                    // charging nine of Majordomo's adds alone killed the leader in 15 s, three times.
                    uint32 pack = 0;
                    for (Unit* a2 : me->GetAttackers())
                        if (a2 && a2->IsAlive())
                            ++pack;
                    {
                        std::list<Creature*> around;
                        MaNGOS::AnyUnitInObjectRangeCheck check(target, 25.0f);
                        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(around, check);
                        Cell::VisitGridObjects(target, searcher, 25.0f);
                        uint32 near = 1;
                        for (Creature* c : around)
                            if (c != target && c->IsAlive() && c->IsHostileTo(me) && SamePack(target, c))
                                ++near;
                        pack = std::max(pack, near);
                    }
                    Note(pilot, me, "pull %u: %s (entry %u) bursts every %u s - %s", pilot.pulls, target->GetName(),
                        target->GetEntry(), rhythm / 1000, pack > 2 ? "held at the pull spot with the tanks" : "met where it stands");
                    pilot.phase = Phase::Fight;
                    pilot.fightMs = 0;
                    ++pilot.fights;
                    ai->AttackStart(target);
                    if (pack <= 2)
                        me->GetMotionMaster()->MoveChase(target);
                    else if (me->IsMoving())
                        me->StopMoving();
                    return false;
                }
                // A big creature alone that woke far out (it reaches far and sees far) is not led
                // back either: it would follow into whatever the camp stands beside (2026-09-25:
                // Onyxia, woken at 47 yd, was brought to a camp among her eggs).
                // [TACTICS] 2026-11-28 R5W2 Geddon pull 34 (02:19:48, judge ruling 32): "aggroed at 39 yd - holding it here" - this rule
                // kept Baron Geddon at the pickup, 54 yd from P91261, and the drag (Shield Wall, the healers' walk-out) never ran. The
                // dragged boss is always led back. Gated by SuiTactic::GeddonDrag.
                bool const dragged = pilot.lured && target->GetEntry() == 12056 && SuiTactic::On(me, SuiTactic::GeddonDrag, target);
                bool const bigAlone = target->GetCombatReach() >= 8.0f && onMe <= 1 && !dragged;
                // 45 yd: a pack that walks (Garr and his Firesworn loop 25 yd about their spot) reaches a
                // fight held 30 yd from it - 2026-11-03, a hound held at its ambush spot, Garr arrived in 6 s.
                // [TACTICS] 2026-11-24 R4W21 09:30 Garr att. 1: a tagged Ancient Core Hound was held where it aggroed ~47 yd from
                // Garr's centre (he loops 25 yd about it, outside the 45 yd check) - Garr and 8 Firesworn joined at +3 s. Within 60 yd
                // of an idle boss's pack it goes back to the camp instead. Gated by SuiTactic::NoHoldByBossRoom.
                bool bossRoomNear = false;
                if (SuiTactic::On(me, SuiTactic::NoHoldByBossRoom, target))
                {
                    std::list<Creature*> near;
                    MaNGOS::AnyUnitInObjectRangeCheck check(me, 60.0f);
                    MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
                    Cell::VisitGridObjects(me, searcher, 60.0f);
                    for (Creature* c : near)
                        if (c != target && c->IsAlive() && !c->IsInCombat() && c->IsHostileTo(me) && BossOf(c))
                            bossRoomNear = true;
                }
                if (pilot.timedBy.IsEmpty() && (aggroDist < 15.0f || bigAlone) && onMe <= 1 && IdleNeighbours(me, me, target, 45.0f) == 0 &&
                    !bossRoomNear &&
                    (bigAlone || me->GetDistance(pilot.campX, pilot.campY, pilot.campZ) < 30.0f))
                {
                    Note(pilot, me, "pull %u: %s (entry %u) aggroed at %.0f yd - holding it here",
                        pilot.pulls, target->GetName(), target->GetEntry(), aggroDist);
                    pilot.phase = Phase::Fight;
                    pilot.fightMs = 0;
                    ++pilot.fights;
                    ai->AttackStart(target);
                    return false;
                }
                {
                    // where the fight is going: the camp, and the nearest idle hostile of another pack to it
                    float nearestOther = -1.0f;
                    std::list<Creature*> near;
                    MaNGOS::AnyUnitInObjectRangeCheck check(me, 120.0f);
                    MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
                    Cell::VisitGridObjects(me, searcher, 120.0f);
                    for (Creature* c : near)
                        if (c != target && c->IsAlive() && !c->IsInCombat() && c->IsHostileTo(me) && !SamePack(target, c) &&
                            c->GetCreatureType() != CREATURE_TYPE_CRITTER)
                        {
                            float const d = c->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
                            if (nearestOther < 0.0f || d < nearestOther)
                                nearestOther = d;
                        }
                    if (pilot.pullShotMs == 0)   // ruling 76 fix 1: begun by proximity, not by the shot
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PULL] %s: proximity aggro at %.0f yd - %s (spawn %u), no shot cast (ruling 76 fault)",
                            me->GetName(), aggroDist, target->GetName(), target->GetDBTableGUIDLow());
                    Note(pilot, me, "pull %u: %s (entry %u) aggroed at %.0f yd - back to camp (%.0f, %.0f) %.0f yd from it%s, nearest other idle hostile %.0f yd from the camp",
                        pilot.pulls, target->GetName(), target->GetEntry(), aggroDist, pilot.campX, pilot.campY,
                        target->GetDistance(pilot.campX, pilot.campY, pilot.campZ), pilot.planned ? " (planned)" : " (unplanned)", nearestOther);
                    if (Creature* walker = pilot.timedBy.IsEmpty() ? nullptr : me->GetMap()->GetCreature(pilot.timedBy))
                        Note(pilot, me, "timed around %s: he is %.0f yd from the pack at (%.0f, %.0f), the camp is %.0f yd off his walk",
                            walker->GetName(), walker->GetDistance(target), walker->GetPositionX(), walker->GetPositionY(),
                            RouteGap(walker, pilot.campX, pilot.campY, pilot.campZ));
                }
                // [TACTICS] 2026-11-25 R4W26 07:25 + R4W22 13:45 (Garr att. 1 both): his room hound was brought back to a camp
                // ~60 yd from Garr, who loops 25 yd - he and 8 Firesworn joined at +17/+20 s. An Ancient Core Hound comes back to
                // a camp at least 85 yd from an idle boss. Gated by SuiTactic::HoundCampOffBoss.
                if (SuiTactic::On(me, SuiTactic::HoundCampOffBoss, target))
                {
                    std::list<Creature*> near;
                    MaNGOS::AnyUnitInObjectRangeCheck check(me, 140.0f);
                    MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
                    Cell::VisitGridObjects(me, searcher, 140.0f);
                    for (Creature* b : near)
                        if (b->IsAlive() && !b->IsInCombat() && b->GetCreatureInfo()->rank == CREATURE_ELITE_WORLDBOSS &&
                            b->GetDistance(pilot.campX, pilot.campY, pilot.campZ) < 80.0f)
                        {
                            float const dx = pilot.campX - b->GetPositionX(), dy = pilot.campY - b->GetPositionY();
                            float const len = std::max(1.0f, std::sqrt(dx * dx + dy * dy));
                            float nx = b->GetPositionX() + dx / len * 85.0f, ny = b->GetPositionY() + dy / len * 85.0f;
                            float nz = pilot.campZ + 2.0f;
                            me->UpdateAllowedPositionZ(nx, ny, nz);
                            Note(pilot, me, "the camp (%.0f, %.0f) is %.0f yd from %s - %s is brought back to (%.0f, %.0f), 85 yd from him",
                                pilot.campX, pilot.campY, b->GetDistance(pilot.campX, pilot.campY, pilot.campZ), b->GetName(),
                                target->GetName(), nx, ny);
                            pilot.campX = nx; pilot.campY = ny; pilot.campZ = nz;
                            break;
                        }
                }
                // judge ruling 58: s54e's pack is brought to its fight camp (700,-745), not the wait camp
                if (pilot.hasFightCamp)
                {
                    pilot.campX = pilot.fightCampX; pilot.campY = pilot.fightCampY; pilot.campZ = pilot.fightCampZ;
                    pilot.hasFightCamp = false;
                }
                pilot.phase = Phase::Return;
                pilot.returnMs = 0;
                me->AttackStop();
                me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ,
                    MOVE_PATHFINDING | MOVE_RUN_MODE);
                return true;
            }
            if (pilot.gatherMs < kGatherCapMs)
            {
                pilot.gatherMs += step;
                uint32 away = 0;
                if (Group* group = me->GetGroup())
                    for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
                        if (Player* m = itr->getSource())
                            if (m != me && m->IsAlive() && m->IsInWorld() && m->IsInMap(me) &&
                                m->GetDistance(pilot.campX, pilot.campY, pilot.campZ) > (pilot.routed ? 30.0f : kGatheredYards) &&
                                !(pilot.hasRear && (!pilot.timedBy.IsEmpty() || pilot.lured) &&
                                  m->GetDistance(pilot.rearX, pilot.rearY, pilot.rearZ) <= 8.0f))
                                ++away;
                // [TACTICS] 2026-11-23 R4W19 route night: every routed pull waited the full 45 s gather cap (22:34:06 -> 22:34:59,
                // 22:37:04 -> 22:37:53) for a member outside 20 yd; a raid leader calls the pull once the raid is near. On a route:
                // 30 yd and 12 s at most. Gated by SuiTactic::RouteRunner.
                if (away > 0 && pilot.routed && pilot.gatherMs >= 12000 && SuiTactic::On(me, SuiTactic::RouteRunner))
                    away = 0;
                if (away > 0)
                {
                    // Still catching up (looting, a long walk): no pull without the healers
                    // (2026-09-24: pulled right after Gehennas with the healers 50-90 yd away
                    // looting him). Stragglers are summoned after 15 s (owner-approved setup).
                    if (pilot.gatherMs >= (pilot.planned ? 1000u : 15000u) && pilot.gatherMs % 5000 < step)
                        Regroup(me);
                    return true;
                }
                pilot.gatherMs = kGatherCapMs;
            }
            if (pilot.ambushTarget == pilot.target && !pilot.ambushTarget.IsEmpty())
            {
                uint32 const shot = RangedPullSpell(me);
                float const dist = me->GetDistance(target);
                float const toSpot = me->GetDistance(pilot.pullX, pilot.pullY, pilot.pullZ);
                float const atPoint = target->GetDistance(pilot.ambushX, pilot.ambushY, pilot.ambushZ);
                if (pilot.ambushWaitMs > 0 && pilot.phase == Phase::Pull && pilot.gatherMs == kGatherCapMs &&
                    pilot.pullShotMs == 0)
                {
                    pilot.ambushWaitMs = 0;   // the approach's own wait does not count here
                    pilot.pullShotMs = 1;
                }
                pilot.ambushWaitMs += step;
                if (pilot.ambushWaitMs == step)
                    Note(pilot, me, "waiting for %s to reach the ambush point", target->GetName());
                // [TACTICS] 2026-11-28 judge ruling 100 (A): the tag-point pull - the puller waits at the camp until the walker's projected
                // arrival at its tag point matches his walk out, goes when the whole trip checks clear (patrols projected), and shoots
                // from the spot only with the walker at the tag point and the same check passing (ruling 69's shot check); he never
                // closes in (76.1/88). A lap that does not fire goes back to the camp; three laps or 10 min and the step stays deferred.
                // Gated by SuiTactic::WalkerFirstTag.
                if (pilot.walkerTag && SuiTactic::On(me, SuiTactic::WalkerFirstTag, target))
                    return WalkerTagPull(me, pilot, target, shot, step);
                // judge ruling 58: Geddon alone - his pickup is refused while any of P91261 lives (s54e first)
                if (pilot.lured && target->GetEntry() == 12056 && SuiTactic::On(me, SuiTactic::GeddonDrag, target))
                {
                    bool p91261 = false;
                    std::list<Creature*> pk;
                    MaNGOS::AnyUnitInObjectRangeCheck pkCheck(target, 120.0f);
                    MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> pkSearch(pk, pkCheck);
                    Cell::VisitGridObjects(target, pkSearch, 120.0f);
                    for (Creature* c : pk)
                        if (c->IsAlive() && c->GetDBTableGUIDLow() >= 91261 && c->GetDBTableGUIDLow() <= 91264)
                            p91261 = true;
                    if (p91261)
                    {
                        Note(pilot, me, "%s: P91261 lives - his pickup waits for s54e (ruling 58)", target->GetName());
                        pilot.skip[pilot.target] = WorldTimer::getMSTime() + 3 * 60 * 1000;
                        pilot.ambushTarget.Clear();
                        pilot.phase = Phase::Idle;
                        pilot.target.Clear();
                        pilot.planned = false;
                        if (!MoveToSafe(me, pilot) && me->IsMoving())
                            me->StopMoving();
                        return false;
                    }
                }
                if (!shot || pilot.ambushWaitMs > 120000)   // 2026-11-03: a 7 min wait for a hound, then abandoned
                {
                    // Clear of other packs where it walks now: pulled there, not left to roam into the
                    // next fight (2026-11-03: an abandoned Ancient Core Hound joined Garr from the first
                    // second; the raid spent the fight dodging its cone).
                    if (shot && IdleNeighbours(me, target, target, 40.0f) == 0)
                    {
                        Note(pilot, me, "ambush of %s timed out - pulled where it walks", target->GetName());
                        pilot.noAmbush = pilot.target;
                        pilot.ambushTarget.Clear();
                        pilot.planned = false;
                        pilot.phase = Phase::Approach;
                        pilot.stuckMs = 0;
                        pilot.bestDist = me->GetDistance(target);
                        return true;
                    }
                    Note(pilot, me, "ambush of %s abandoned", target->GetName());
                    pilot.skip[pilot.target] = WorldTimer::getMSTime() + 5 * 60 * 1000;
                    pilot.ambushTarget.Clear();
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    return false;
                }
                // It walks up to the leader on its own: give way toward the camp, never be found.
                if (dist < 16.0f)
                {
                    if (!me->IsMoving())
                        me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ,
                            MOVE_PATHFINDING | MOVE_RUN_MODE);
                    return true;
                }
                if (toSpot > 3.0f && dist > 22.0f)
                {
                    if (!me->IsMoving())
                        me->GetMotionMaster()->MovePoint(0, pilot.pullX, pilot.pullY, pilot.pullZ, MOVE_PATHFINDING);
                    return true;
                }
                bool const inPlace = atPoint <= 12.0f || pilot.ambushWaitMs > 300000;
                // Creatures only call for help 10 yd around them (CreatureFamilyAssistanceRadius): a
                // patrol shot 18 yd clear of the next pack comes alone. 32 yd never fired on a hound
                // whose whole walk passes 20-30 yd from Garr's pack (2026-11-03, five abandoned ambushes).
                // A pack's loop counts 12 yd out (plus a member's 10 yd of slack): 18 + 10 round Garr's short
                // loop, 26 yd from the point, held the shot at an Ancient Core Hound for 14 min of
                // abandoned 120 s waits (2026-11-07; his Firesworn stood 22-38 yd from it).
                // [TACTICS] 2026-11-28 judge ruling 55 (W2-lockout drill): Baron Geddon's drag strike is timed on his projected
                // landing - the shot lands ~28 yd further along his walk; it fires only while that point is >= 26 yd (assist
                // reach 15.6 + 10) from every live idle creature and the chase to the leader >= 21 yd from them. GeddonDrag.
                bool geddonStrike = false, strikeOk = false;
                if (pilot.lured && target->GetEntry() == 12056 && SuiTactic::On(me, SuiTactic::GeddonDrag, target))
                {
                    geddonStrike = true;
                    std::vector<std::pair<float, float>> w;
                    ForEachRoutePoint(target, [&](float x, float y, float) { w.push_back({x, y}); });
                    float qx = target->GetPositionX(), qy = target->GetPositionY();
                    if (w.size() >= 3)
                    {
                        // the segment he walks now: the nearest one, walked toward its end
                        size_t si = 0;
                        float sd = 1e9f;
                        for (size_t i = 0; i < w.size(); ++i)
                        {
                            auto const& a = w[i];
                            auto const& b = w[(i + 1) % w.size()];
                            float const vx = b.first - a.first, vy = b.second - a.second;
                            float const l2 = std::max(0.01f, vx * vx + vy * vy);
                            float t = ((qx - a.first) * vx + (qy - a.second) * vy) / l2;
                            t = std::max(0.0f, std::min(1.0f, t));
                            float const d = std::hypot(a.first + vx * t - qx, a.second + vy * t - qy);
                            if (d < sd)
                            {
                                sd = d;
                                si = i;
                            }
                        }
                        float left = 28.0f;
                        size_t ni = (si + 1) % w.size();
                        for (int guard = 0; left > 0.0f && guard < 64; ++guard)
                        {
                            float const seg = std::hypot(w[ni].first - qx, w[ni].second - qy);
                            if (seg <= left)
                            {
                                qx = w[ni].first;
                                qy = w[ni].second;
                                left -= seg;
                                ni = (ni + 1) % w.size();
                            }
                            else
                            {
                                qx += (w[ni].first - qx) * left / seg;
                                qy += (w[ni].second - qy) * left / seg;
                                left = 0.0f;
                            }
                        }
                    }
                    std::list<Creature*> near;
                    MaNGOS::AnyUnitInObjectRangeCheck check(me, 140.0f);
                    MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
                    Cell::VisitGridObjects(me, searcher, 140.0f);
                    float landClr = 1e9f, chaseClr = 1e9f;
                    Creature* landBy = nullptr;
                    Creature* chaseBy = nullptr;
                    bool annihilator = false;
                    for (Creature* c : near)
                    {
                        if (c->GetDBTableGUIDLow() == 56735 && c->IsAlive())
                            annihilator = true;
                        if (c == target || !c->IsAlive() || c->IsInCombat() || !c->IsHostileTo(me) ||
                            c->GetCreatureType() == CREATURE_TYPE_CRITTER)
                            continue;
                        float const d = std::hypot(c->GetPositionX() - qx, c->GetPositionY() - qy);
                        if (d < landClr)
                        {
                            landClr = d;
                            landBy = c;
                        }
                        for (int k = 0; k <= 10; ++k)
                        {
                            float const px = qx + (me->GetPositionX() - qx) * k / 10.0f, py = qy + (me->GetPositionY() - qy) * k / 10.0f;
                            float const dc = std::hypot(c->GetPositionX() - px, c->GetPositionY() - py);
                            if (dc < chaseClr)
                            {
                                chaseClr = dc;
                                chaseBy = c;
                            }
                        }
                    }
                    strikeOk = landClr >= 26.0f && chaseClr >= 21.0f;
                    bool const inRange = dist <= 30.0f && me->IsWithinLOSInMap(target);
                    uint32 const nowMs = WorldTimer::getMSTime();
                    if (inRange && (strikeOk || nowMs - pilot.strikeLogMs >= 1000))
                    {
                        pilot.strikeLogMs = nowMs;
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[STRIKE] %s: %s - Baron Geddon at (%.0f, %.0f) %.0f yd, projected landing (%.0f, %.0f) %.0f yd from %s (spawn %u), chase %.0f yd from %s (spawn %u), Annihilator 56735 %s (ruling 55)",
                            me->GetName(), strikeOk ? "FIRE" : "held", target->GetPositionX(), target->GetPositionY(), dist, qx, qy,
                            landClr, landBy ? landBy->GetName() : "-", landBy ? landBy->GetDBTableGUIDLow() : 0, chaseClr,
                            chaseBy ? chaseBy->GetName() : "-", chaseBy ? chaseBy->GetDBTableGUIDLow() : 0, annihilator ? "ALIVE" : "dead");
                    }
                }
                if (geddonStrike ? (strikeOk && dist <= 30.0f && me->IsWithinLOSInMap(target)) :
                    (inPlace && dist <= 30.0f && me->IsWithinLOSInMap(target) &&
                    IdleNeighbours(me, target, target, 18.0f, 12.0f) == 0))
                {
                    if (me->IsMoving())
                        me->StopMoving();
                    if (!me->IsNonMeleeSpellCasted(false))
                    {
                        me->SetFacingToObject(target);
                        SpellCastResult const res = me->CastSpell(target, shot, false);
                        if (res != SPELL_CAST_OK && res != SPELL_FAILED_NOT_READY && pilot.ambushWaitMs % 10000 < step)
                            Note(pilot, me, "ambush shot at %s failed (result %u)", target->GetName(), uint32(res));
                    }
                }
                return true;
            }
            // Timed around a patrolling boss: pulled only while he is well away from the pack, the camp
            // and the leader (75 yd: his walk back takes longer than the fight).
            // [TACTICS] 2026-11-23 R4W15 05:00-05:06, imp room: the Lava Surger the imp pull was timed around became the target
            // itself, and the raid waited "for Lava Surger to walk away from Lava Surger (pack 0 ...)" until the 300 s cap. A pull
            // is never timed around its own target. Gated by SuiTactic::TimedWaitNotSelf.
            if (!pilot.timedBy.IsEmpty() && pilot.timedBy == pilot.target &&
                SuiTactic::On(me, SuiTactic::TimedWaitNotSelf, target))
                pilot.timedBy.Clear();
            if (!pilot.timedBy.IsEmpty() && pilot.timedWaitMs < 300000)
                if (Creature* walker = me->GetMap()->GetCreature(pilot.timedBy))
                    if (walker->IsAlive() && !walker->IsInCombat())
                    {
                        // [TACTICS-SCOPE-EXEMPT: camp correctness, every patrolling boss] judge ruling 46 (1), 2026-11-28 R5W2 Geddon att. 2:
                        // the timed wait ran with no plan from the pick-time spot (694,-829), ~26 yd from his walk. A timed wait needs a
                        // plan and a checked spot (75 yd, or 50 yd for a planned timed camp) - else the target is skipped for 3 min.
                        {
                            float const cg = RouteGap(walker, pilot.campX, pilot.campY, pilot.campZ);
                            bool const timedCampOk = pilot.planned && pilot.timedCampGap < kCampBossWalkGap && cg >= 50.0f;
                            if (!pilot.planned || (cg < kCampBossWalkGap && !timedCampOk))
                            {
                                Note(pilot, me, "timed wait for %s refused: %s, camp (%.0f, %.0f) %.0f yd from the walk of %s - skipped 3 min (ruling 46)",
                                    target->GetName(), pilot.planned ? "a planned camp too near" : "no plan", pilot.campX, pilot.campY, cg,
                                    walker->GetName());
                                pilot.skip[pilot.target] = WorldTimer::getMSTime() + 3 * 60 * 1000;
                                pilot.phase = Phase::Idle;
                                pilot.target.Clear();
                                pilot.planned = false;
                                pilot.timedBy.Clear();
                                if (!MoveToSafe(me, pilot) && me->IsMoving())
                                    me->StopMoving();
                                return false;
                            }
                        }
                        float const dT = walker->GetDistance(target), dM = me->GetDistance(walker),
                            dC = walker->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
                        float const near = std::min({dT, dM, dC});
                        // ...and walking away: 75 yd and coming back is 20 s from the fight (2026-11-03,
                        // Lucifron arrived 29 s after a pull made at 75 yd). Away from the pack, the camp AND
                        // the leader, two ticks in a row: the nearest of the three alone flips from one to
                        // the other as he walks between them (2026-11-04: "receding" from the pack while he
                        // walked at the camp sent the leader out; Geddon met him on the way).
                        auto away = [](float d, float last) { return d >= 170.0f || d > last + 0.5f; };
                        bool const receding = away(dT, pilot.timedLastT) && away(dC, pilot.timedLastC) &&
                            away(dM, pilot.timedLastM);
                        bool const closing = dM < pilot.timedLastM - 0.5f;
                        pilot.timedLastNear = near;
                        pilot.timedLastT = dT;
                        pilot.timedLastC = dC;
                        pilot.timedLastM = dM;
                        // 2026-11-04: pulled at 110 yd while Geddon walked back, he arrived at +32 s.
                        // judge ruling 35 (1): a timed camp under 75 yd from his walk is pulled only with him 90 yd away and walking off
                        bool const clear = near >= 170.0f || (near >= (pilot.timedCampGap < kCampBossWalkGap ? 90.0f : 75.0f) && receding);
                        pilot.timedClearTicks = clear ? pilot.timedClearTicks + 1 : 0;
                        // Out of the camp the pull is under way: it goes on unless he comes at the leader, and
                        // then it is back to the camp - never standing still at a pull spot beside his walk
                        // (2026-11-04: the wait froze the leader 13 yd from Geddon's walk; he took him).
                        bool const out = me->GetDistance(pilot.campX, pilot.campY, pilot.campZ) > 6.0f;
                        if (out && dM < 60.0f && closing)
                        {
                            if (pilot.lastEvent.find("back to the camp before") == std::string::npos)
                                Note(pilot, me, "%s comes at the pull spot (%.0f yd) - back to the camp before he arrives",
                                    walker->GetName(), dM);
                            pilot.timedClearTicks = 0;
                            pilot.timedWaitMs += step;
                            // Turn round now: the walk out is still a move, and "not moving" kept it
                            // (2026-11-05: the note said "back to the camp", the leader walked on 14 yd
                            // to the Flameguard pull spot and Geddon took him there - wipe at 13 %).
                            bool toCamp = false;
                            if (me->IsMoving() && !me->movespline->Finalized())
                            {
                                G3D::Vector3 const dest = me->movespline->FinalDestination();
                                float const dx = dest.x - pilot.campX, dy = dest.y - pilot.campY;
                                toCamp = dx * dx + dy * dy < 4.0f * 4.0f;
                            }
                            if (!toCamp)
                                me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ,
                                    MOVE_PATHFINDING | MOVE_RUN_MODE);
                            return true;
                        }
                        // [TACTICS] 2026-11-16 R3W8 MC Lucifron: the raid waited at a camp on his walk while he came at it
                        // ("waiting for Lucifron to walk away": camp 91 -> 67 -> 43 yd) and he joined with five Core Hounds,
                        // twice (38/40, 40/40). While he closes on the camp inside 60 yd the leader leaves it, 30 yd straight
                        // away from him, and the pull is planned again once he walks off. Gated by SuiTactic::BackoffAwayFromWalker.
                        if (!out && closing && dC < 60.0f && SuiTactic::On(me, SuiTactic::BackoffAwayFromWalker, walker))
                        {
                            float dx = me->GetPositionX() - walker->GetPositionX(), dy = me->GetPositionY() - walker->GetPositionY();
                            float const len = std::max(1.0f, std::sqrt(dx * dx + dy * dy));
                            float tx = me->GetPositionX() + dx / len * 30.0f, ty = me->GetPositionY() + dy / len * 30.0f;
                            float tz = me->GetPositionZ();
                            me->UpdateAllowedPositionZ(tx, ty, tz);
                            Note(pilot, me, "%s walks at the camp (%.0f yd) - the raid leaves it, 30 yd away from him",
                                walker->GetName(), dC);
                            pilot.planned = false;
                            pilot.planHoldMs = 6000;   // R3W13: without the hold the next tick planned the same camp and the leader never left it
                            pilot.timedClearTicks = 0;
                            pilot.timedWaitMs += step;
                            me->GetMotionMaster()->MovePoint(0, tx, ty, tz, MOVE_PATHFINDING | MOVE_RUN_MODE);
                            return true;
                        }
                        if (!out && pilot.timedClearTicks < 2)
                        {
                            if (pilot.timedWaitMs % 10000 < step)
                                Note(pilot, me, "waiting for %s to walk away from %s (pack %.0f, camp %.0f, me %.0f yd; camp at %.0f, %.0f)",
                                    walker->GetName(), target->GetName(), dT, dC, dM, pilot.campX, pilot.campY);
                            pilot.timedWaitMs += step;
                            if (me->IsMoving())
                                me->StopMoving();
                            return true;
                        }
                    }
            // A patrol walking past (the target itself, or a foreign mob moving near it) is
            // waited out: pulled together they are two packs (2026-09-24: a Lava Surger 11 yd
            // from a Flame Imp pack joined and killed the melee).
            bool patrolNear = false;
            if (pilot.patrolWaitMs < 45000)
            {
                std::list<Creature*> near;
                MaNGOS::AnyUnitInObjectRangeCheck check(target, 35.0f);
                MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
                Cell::VisitGridObjects(target, searcher, 35.0f);
                for (Creature* c : near)
                    if (c != target && c->IsAlive() && !c->IsInCombat() && c->IsMoving() && c->IsHostileTo(me) &&
                        !(c->GetCreatureGroup() && c->GetCreatureGroup() == target->GetCreatureGroup()))
                        patrolNear = true;
            }
            if ((patrolNear || (target->IsMoving() && IdleNeighbours(me, target, target, 30.0f) > 0)) &&
                pilot.patrolWaitMs < 45000)
            {
                pilot.patrolWaitMs += step;
                if (me->IsMoving())
                    me->StopMoving();
                return true;   // let the patrol walk clear of the pack it is passing
            }
            float const dist = me->GetDistance(target);
            if (dist <= 7.0f)
            {
                me->Attack(target, true);   // it did not notice us: a hit starts the fight
                return true;
            }
            // [TACTICS] 2026-11-28 judge ruling 69: a Geddon window pull re-checks at the shot (nothing latched) - the window
            // re-projected from the puller now and ruling 52's spot clearance from live positions; a failure closes the window.
            // A window pull never walks in. Gated by SuiTactic::GeddonDrag.
            if (pilot.blockWinActive && !target->IsInCombat())
                if (Creature* wg = me->GetMap()->GetCreature(pilot.timedBy))
                    if (wg->IsAlive() && !wg->IsInCombat() && SuiTactic::On(me, SuiTactic::GeddonDrag, wg))
                    {
                        float const toSpotNow = me->GetDistance(pilot.pullX, pilot.pullY, pilot.pullZ);
                        bool const atShot = pilot.pullShotMs == 0 && (toSpotNow <= 3.0f || dist <= 29.0f);
                        bool const walkIn = pilot.pullShotMs >= 6000;
                        if (atShot || walkIn)
                        {
                            float const cx = pilot.hasFightCamp ? pilot.fightCampX : pilot.campX;
                            float const cy = pilot.hasFightCamp ? pilot.fightCampY : pilot.campY;
                            float const cz = pilot.hasFightCamp ? pilot.fightCampZ : pilot.campZ;
                            float gdNow = 0.0f, mnNow = 0.0f;
                            KiteWindow(me, wg, me->GetPositionX(), me->GetPositionY(), me->GetPositionX(), me->GetPositionY(), cx, cy,
                                pilot.blockWinLastG, gdNow, mnNow);
                            pilot.blockWinLastG = gdNow;
                            float const campGapNow = RouteGap(wg, cx, cy, cz);
                            // (R5W3 n2 14:46) at the spot with no sight or out of range the pull code would close in - refused
                            bool const noSight = toSpotNow <= 3.0f && !(dist <= 29.0f && me->IsWithinLOSInMap(target));
                            // judge ruling 79: the catch point - the pack (12 yd/s) runs the puller (7 yd/s) down d0/5 s into his run
                            float catchGap = 999.0f, catchX = me->GetPositionX(), catchY = me->GetPositionY();
                            {
                                float const d0 = std::hypot(target->GetPositionX() - me->GetPositionX(), target->GetPositionY() - me->GetPositionY());
                                float const run = std::hypot(cx - me->GetPositionX(), cy - me->GetPositionY());
                                float const along = std::min(run, 7.0f * d0 / 5.0f);
                                if (run > 0.5f)
                                {
                                    catchX = me->GetPositionX() + (cx - me->GetPositionX()) * along / run;
                                    catchY = me->GetPositionY() + (cy - me->GetPositionY()) * along / run;
                                }
                                catchGap = RouteGap(wg, catchX, catchY, me->GetPositionZ());
                            }
                            bool const winOk = !walkIn && !noSight && me->GetDistance(wg) >= 40.0f && mnNow >= 40.0f && campGapNow >= 50.0f &&
                                catchGap >= 50.0f;
                            float worst = 1e9f;
                            Creature* worstBy = nullptr;
                            {
                                std::list<Creature*> sn;
                                MaNGOS::AnyUnitInObjectRangeCheck scheck(me, 60.0f);
                                MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> ssearch(sn, scheck);
                                Cell::VisitGridObjects(me, ssearch, 60.0f);
                                for (Creature* c : sn)
                                    if (c != target && c->IsAlive() && !c->IsInCombat() && c->IsHostileTo(me) &&
                                        c->GetCreatureType() != CREATURE_TYPE_CRITTER)
                                    {
                                        float const m = me->GetDistance(c) - (AggroReach(me, c) + 7.0f);
                                        if (m < worst)
                                        {
                                            worst = m;
                                            worstBy = c;
                                        }
                                    }
                            }
                            bool const spotOk = worst >= 0.0f;
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[SHOT-CHECK] %s: %s - %s (spawn %u): Baron Geddon %.0f yd, projected %.0f yd, camp %.0f yd off his walk; spot clearance %.0f yd past reach+7 (%s spawn %u)%s (ruling 69)",
                                me->GetName(), (winOk && spotOk) ? "FIRE" : "REFUSED", target->GetName(), target->GetDBTableGUIDLow(),
                                me->GetDistance(wg), mnNow, campGapNow, worst < 1e8f ? worst : 99.0f, worstBy ? worstBy->GetName() : "-",
                                worstBy ? worstBy->GetDBTableGUIDLow() : 0, walkIn ? " - a window pull never walks in" :
                                noSight ? " - no sight/range from the spot: a window pull never closes in" :
                                catchGap < 50.0f ? " - the catch point is under 50 yd off his walk (ruling 79)" : "");
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[SHOT-CHECK] %s: catch point (%.0f, %.0f) %.0f yd off his walk (ruling 79)",
                                me->GetName(), catchX, catchY, catchGap);
                            if (!(winOk && spotOk))
                            {
                                Note(pilot, me, "route %s: the shot at %s refused at the spot - the window closes, back to the camp (ruling 69)",
                                    pilot.routeStepId.c_str(), target->GetName());
                                pilot.blockWinActive = false;
                                pilot.hasFightCamp = false;
                                pilot.timedBy.Clear();
                                pilot.timedCampGap = 999.0f;
                                pilot.pullShotMs = 0;
                                pilot.phase = Phase::Approach;
                                pilot.stuckMs = 0;
                                pilot.bestDist = me->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
                                me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
                                return true;
                            }
                        }
                    }
            // [TACTICS] 2026-11-29 judge ruling 144 (4b) / ruling 81 (b) 2: the two-hound window at the shot - each live hound projected
            // >= 25.6 yd (assist + 10) from every member of the pack at the shot and along its run to the camp (12 yd/s), the camp
            // >= 40 yd from each live hound's walk. Refused: back to the camp, no close-in; six refusals defer the step.
            // Gated by SuiTactic::GarrTanksAtCamp.
            if (pilot.houndWin && !target->IsInCombat() && pilot.pullShotMs == 0 && me->GetMapId() == 409 &&
                (me->GetDistance(pilot.pullX, pilot.pullY, pilot.pullZ) <= 3.0f || dist <= 29.0f) &&
                SuiTactic::On(me, SuiTactic::GarrTanksAtCamp))
            {
                std::vector<Creature*> pack = {target};
                {
                    std::list<Creature*> pk;
                    MaNGOS::AnyUnitInObjectRangeCheck pcheck(target, 20.0f);
                    MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> psearch(pk, pcheck);
                    Cell::VisitGridObjects(target, psearch, 20.0f);
                    for (Creature* c : pk)
                        if (c != target && c->IsAlive() && !c->IsInCombat() && SamePack(target, c))
                            pack.push_back(c);
                }
                float worst = 1e9f, campWorst = 1e9f;
                Creature* worstBody = nullptr;
                uint32 worstHound = 0;
                char const* worstPhase = "-";
                for (uint32 hs : {56855u, 56857u})
                {
                    Creature* hcx = nullptr;
                    float hx = 0.0f, hy = 0.0f, hz = 0.0f;
                    if (SpawnState(me, hs, hcx, hx, hy, hz) == 0 || !hcx || !hcx->IsAlive() || hcx->IsInCombat())
                        continue;
                    campWorst = std::min(campWorst, RouteGap(hcx, pilot.campX, pilot.campY, pilot.campZ));
                    for (Creature* pm : pack)
                    {
                        float const run = std::hypot(pilot.campX - pm->GetPositionX(), pilot.campY - pm->GetPositionY());
                        float const tRun = run / 12.0f;
                        for (int k = 0; k <= 4; ++k)
                        {
                            float const f = k / 4.0f;
                            float const qx = pm->GetPositionX() + (pilot.campX - pm->GetPositionX()) * f;
                            float const qy = pm->GetPositionY() + (pilot.campY - pm->GetPositionY()) * f;
                            float const tq = 2.0f + tRun * f;
                            float const d = ProjectedClosest(hcx, qx, qy, tq + 2.0f, k ? std::max(0.5f, tq - 2.0f) : 0.0f);
                            if (d < worst)
                            {
                                worst = d;
                                worstBody = pm;
                                worstHound = hs;
                                worstPhase = k ? "run" : "shot";
                            }
                        }
                    }
                }
                bool const okH = worst >= 25.6f && campWorst >= 40.0f;
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[GARR-ROOM] %s: hound window %s - %s (spawn %u) step %s: worst hound %u projected %.1f yd from %s (spawn %u) at the %s (bar 25.6), camp %.0f yd from the hound walks (bar 40) (ruling 81 (b), 144 (4b))",
                    me->GetName(), okH ? "FIRE" : "REFUSED", target->GetName(), target->GetDBTableGUIDLow(), pilot.routeStepId.c_str(),
                    worstHound, worst < 1e8f ? worst : 999.0f, worstBody ? worstBody->GetName() : "-", worstBody ? worstBody->GetDBTableGUIDLow() : 0,
                    worstPhase, campWorst < 1e8f ? campWorst : 999.0f);
                if (!okH)
                {
                    uint32 const n = ++pilot.houndWinRefusals[pilot.routeStepId];
                    if (n >= 6)
                    {
                        pilot.houndWin = false;
                        SkipRouted(me, pilot, "no two-hound window in six tries (ruling 81 (b), 144 (4b))");
                        pilot.phase = Phase::Idle;
                        pilot.target.Clear();
                        pilot.planned = false;
                        me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
                        return false;
                    }
                    Note(pilot, me, "route %s: the hound window is refused at the shot (%u of 6) - back to the camp, no close-in (ruling 81 (b), 144 (4b))",
                        pilot.routeStepId.c_str(), n);
                    pilot.phase = Phase::Approach;
                    pilot.stuckMs = 0;
                    pilot.bestDist = me->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
                    me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ, MOVE_PATHFINDING | MOVE_RUN_MODE);
                    return true;
                }
            }
            // [TACTICS] 2026-11-28 judge ruling 67 (W4): a pull of Garr's group is checked live on the way and at the shot - nobody
            // walks into the group (R5W3 att. 2: spot 8 yd from it; att. 3: a Firesworn aggroed at 20 yd on the way). Gated by
            // SuiTactic::GarrTanksAtCamp.
            if (!target->IsInCombat() && pilot.pullShotMs < 6000 && SuiTactic::On(me, SuiTactic::GarrTanksAtCamp, target))
                if (Creature* garr = BossOf(target))
                    if (garr->GetEntry() == 12057 && garr->IsAlive() && !garr->IsInCombat())
                    {
                        float const toSpotG = me->GetDistance(pilot.pullX, pilot.pullY, pilot.pullZ);
                        bool const atShotG = toSpotG <= 3.0f || dist <= 29.0f;
                        float worstWay = 1e9f, worstShot = 1e9f;
                        Creature* byWay = nullptr;
                        Creature* byShot = nullptr;
                        std::list<Creature*> gn;
                        MaNGOS::AnyUnitInObjectRangeCheck gcheck(me, 70.0f);
                        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> gsearch(gn, gcheck);
                        Cell::VisitGridObjects(me, gsearch, 70.0f);
                        for (Creature* c : gn)
                            if (c != target && c->IsAlive() && !c->IsInCombat() && c->IsHostileTo(me) &&
                                c->GetCreatureType() != CREATURE_TYPE_CRITTER)
                            {
                                float const reach = AggroReach(me, c);
                                float const d = me->GetDistance(c);
                                if (BossOf(c) == garr && d - (reach + 3.0f) < worstWay)
                                {
                                    worstWay = d - (reach + 3.0f);
                                    byWay = c;
                                }
                                if (d - (reach + 7.0f) < worstShot)
                                {
                                    worstShot = d - (reach + 7.0f);
                                    byShot = c;
                                }
                            }
                        bool const sight = dist <= 29.0f && me->IsWithinLOSInMap(target);
                        bool const fire = atShotG && sight && worstShot >= 0.0f;
                        bool const holdWay = !atShotG && worstWay < 0.0f;
                        bool const holdShot = atShotG && !fire;
                        uint32 const nowMs = WorldTimer::getMSTime();
                        if ((fire || holdWay || holdShot) && (fire || nowMs - pilot.garrLogMs >= 2000))
                        {
                            pilot.garrLogMs = nowMs;
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[GARR-SHOT] %s: %s - %s (spawn %u) %.0f yd, sight %u; on the way %.0f yd past reach+3 (%s %u); at the shot %.0f yd past reach+7 (%s %u); Garr %.0f yd (ruling 67)",
                                me->GetName(), fire ? "FIRE" : holdWay ? "HOLD on the way" : "HOLD at the spot", target->GetName(),
                                target->GetDBTableGUIDLow(), dist, uint32(sight), worstWay < 1e8f ? worstWay : 99.0f, byWay ? byWay->GetName() : "-",
                                byWay ? byWay->GetDBTableGUIDLow() : 0, worstShot < 1e8f ? worstShot : 99.0f, byShot ? byShot->GetName() : "-",
                                byShot ? byShot->GetDBTableGUIDLow() : 0, me->GetDistance(garr));
                        }
                        if (holdWay || holdShot)
                        {
                            if (me->IsMoving())
                                me->StopMoving();
                            if ((pilot.garrHoldMs += step) >= 90000)
                            {
                                Note(pilot, me, "%s: Garr's group never cleared for a shot in 90 s - the pull is abandoned for 3 min (ruling 67)", target->GetName());
                                pilot.garrHoldMs = 0;
                                pilot.skip[pilot.target] = nowMs + 3 * 60 * 1000;
                                pilot.phase = Phase::Idle;
                                pilot.target.Clear();
                                pilot.planned = false;
                                MoveToSafe(me, pilot);
                                return false;
                            }
                            return true;
                        }
                        pilot.garrHoldMs = 0;
                        if (fire && !pilot.garrWall && me->GetClass() == CLASS_WARRIOR && me->HasSpell(871))
                        {
                            pilot.garrWall = true;
                            SpellCastResult const sw = me->CastSpell(me, 871, false);
                            Note(pilot, me, "%s: Shield Wall at the Garr pull (result %u) (ruling 67)", target->GetName(), uint32(sw));
                        }
                    }
            // [TACTICS-SCOPE-EXEMPT: pull correctness, every pull] judge ruling 101 (2): on every puller step toward the spot or the
            // target of a stationary group (whoever issued the move), a step that would cross reach+3 of a member stops outside it; with
            // no sight or range there the pull is refused (R5W5 20:41:15 s13 Firelord 91293 and 17:11:23 s43 Firelord 56734: walked onto
            // her with no shot, "aggroed at 0 yd")
            // (judge ruling 106: gated by SuiTactic::WalkOutReach - off = fallback (d))
            if (!pilot.kite && me->IsMoving() && !target->IsInCombat() && !Patrols(target) && (pilot.pullShotMs == 0 || pilot.pullShotMs >= 6000) &&
                SuiTactic::On(me, SuiTactic::WalkOutReach) &&
                me->movespline->Initialized() && !me->movespline->Finalized() && RangedPullSpell(me))
            {
                Vector3 const fin = me->movespline->FinalDestination();
                if (std::hypot(fin.x - pilot.pullX, fin.y - pilot.pullY) <= 3.0f || target->GetDistance2d(fin.x, fin.y) <= 8.0f)
                {
                    float gx = fin.x, gy = fin.y, gz = fin.z, ahead = 0.0f;
                    Creature* by = nullptr;
                    if (!WalkOutClamp(me, target, gx, gy, gz, by, ahead))
                    {
                        me->StopMoving();
                        if (!(me->GetDistance(target) <= 29.0f && me->IsWithinLOSInMap(target)))
                        {
                            WalkOutRefuse(me, pilot, target, by, ahead);
                            return false;
                        }
                    }
                    else if (by && std::hypot(gx - fin.x, gy - fin.y) > 0.5f)
                    {
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PULL] %s: walk-out toward %s (spawn %u) cut %.0f yd ahead at (%.0f, %.0f) - sight inside its reach+3, or the bar of %s (spawn %u) (ruling 101/105/106)",
                            me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), ahead, gx, gy, by->GetName(), by->GetDBTableGUIDLow());
                        me->GetMotionMaster()->MovePoint(0, gx, gy, gz, MOVE_PATHFINDING);
                    }
                }
            }
            if (pilot.pullShotMs < 6000)
            {
                uint32 const shot = RangedPullSpell(me);
                float const toSpot = me->GetDistance(pilot.pullX, pilot.pullY, pilot.pullZ);
                if (shot && toSpot <= 3.0f && !(dist <= 29.0f && me->IsWithinLOSInMap(target)) && Patrols(target) &&
                    !pilot.walkerTimedOut.count(pilot.target))
                {
                    // A walker comes back along its route: it is waited for at the spot, never chased
                    // (2026-11-05: the leader followed an Ancient Core Hound 65 yd off its pull spot
                    // into a Molten Destroyer and Giant - two Firelords and a second hound joined, all dead).
                    if (me->IsMoving())
                        me->StopMoving();
                    if ((pilot.stuckMs += step) >= 90000)
                    {
                        Note(pilot, me, "%s did not come back in reach of the pull spot - skipped (next time it is closed on)",
                            target->GetName());
                        pilot.walkerTimedOut[pilot.target] = WorldTimer::getMSTime();
                        pilot.skip[pilot.target] = WorldTimer::getMSTime() + 5 * 60 * 1000;
                        pilot.phase = Phase::Idle;
                        pilot.target.Clear();
                        pilot.planned = false;
                        pilot.stuckMs = 0;
                        return false;
                    }
                    return true;
                }
                // [TACTICS-SCOPE-EXEMPT: pull correctness, every pull] judge ruling 76 fix 1: closing in stops at reach + 3 of the
                // target's group; with no sight or range there the pull is refused (Garr W3 att. 2/3, s54b W3 n2, s43 W4).
                // (R5W5 Onyxia 18:35: the leader stood 19 yd from a tunnel Warder, inside reach+3 with no sight round the corner, and
                // the refusal repeated every 2 s - the limit stops a CROSSING into reach+3; already inside, the pull goes on, logged)
                // [TACTICS] 2026-11-28 judge ruling 109 (R5W5 21:07-21:33 make-up): ruling 76.1's group reach+3 had no sight for s20/s21/s22
                // (40 yd for the imp pack) and the stuck refusals deadlocked Lucifron's prerequisite packs. W3/W4's close-in until sight is
                // restored (every routed MC step - RouteRunner is MC-scoped), guarded by the TARGET's own reach + 1 only. Gated by SuiTactic::RouteRunner.
                bool const r109 = pilot.routed && SuiTactic::On(me, SuiTactic::RouteRunner);
                float const ciMargin = r109 ?
                    std::hypot(me->GetPositionX() - target->GetPositionX(), me->GetPositionY() - target->GetPositionY()) - (AggroReach(me, target) + 1.0f) :
                    GroupReachMargin(me, target, 3.0f);
                if (r109 && pilot.closeInTarget != pilot.target)
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PULL] %s: close-in for %s (spawn %u), step %s: target-only reach+1 bar (%.1f yd), pack-mates ignored (ruling 109)",
                        me->GetName(), target->GetName(), target->GetDBTableGUIDLow(), pilot.routeStepId.c_str(), AggroReach(me, target) + 1.0f);
                if (pilot.closeInTarget != pilot.target)
                {
                    pilot.closeInTarget = pilot.target;
                    pilot.closeInOutside = ciMargin >= 0.5f;
                    if (!pilot.closeInOutside && shot && !(dist <= 29.0f && me->IsWithinLOSInMap(target)))
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PULL] %s: already %.0f yd inside reach+3 of %s (spawn %u) with no sight - %s (ruling 76.1/88)",
                            me->GetName(), -ciMargin, target->GetName(), target->GetDBTableGUIDLow(),
                            Patrols(target) ? "patrol: the pull goes on" :
                            std::hypot(target->GetPositionX() - pilot.planTX, target->GetPositionY() - pilot.planTY) > 3.0f ? "moved since the plan: the pull goes on" :
                            "stationary: refused");
                }
                else if (ciMargin >= 0.5f)
                    pilot.closeInOutside = true;
                if (shot && pilot.pullShotMs == 0 && !target->IsInCombat() && !(dist <= 29.0f && me->IsWithinLOSInMap(target)) &&
                    ciMargin < 0.5f && !Patrols(target) &&
                    (pilot.closeInOutside || std::hypot(target->GetPositionX() - pilot.planTX, target->GetPositionY() - pilot.planTY) <= 3.0f))
                    // ruling 88 (1): a patrol, or a target that moved > 3 yd since the plan, walked into reach (no refusal); a stationary
                    // target inside reach+3 on arrival is refused like a crossing
                {
                    Note(pilot, me, "[PULL] close-in for %s (spawn %u) stops at reach+3 of its group (%.0f yd) - no sight or range there: refused, skipped 3 min (ruling 76)",
                        target->GetName(), target->GetDBTableGUIDLow(), dist);
                    pilot.skip[pilot.target] = WorldTimer::getMSTime() + 3 * 60 * 1000;
                    if (pilot.routed)
                        SkipRouted(me, pilot, "no sight or range outside reach+3 of the target's group (ruling 76)");
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    if (me->IsMoving())
                        me->StopMoving();
                    MoveToSafe(me, pilot);
                    return false;
                }
                if (shot && toSpot <= 3.0f && !(dist <= 29.0f && me->IsWithinLOSInMap(target)))
                {
                    // At the spot but the pack wandered out of sight or range: close in until it
                    // is in sight, then shoot (2026-09-24: walking all the way in dragged the fight
                    // 100 yd from the raid).
                    if (!me->IsMoving() &&   // ruling 101 (2): clamped outside reach+3, or refused
                        !ClampedPullMove(me, pilot, target, target->GetPositionX(), target->GetPositionY(), target->GetPositionZ(), MOVE_PATHFINDING))
                        return false;
                    if ((pilot.stuckMs += step) >= kStuckMs)
                    {
                        pilot.pullShotMs = 6000;
                        pilot.bestDist = 1e9f;
                        pilot.stuckMs = 0;
                    }
                    return true;
                }
                // A neighbour wandering inside its call for help comes with it: shot once it has
                // wandered out (60 s at most - one that never does is part of the pack, SamePack).
                if (shot && dist <= 29.0f && pilot.pullShotMs == 0 && pilot.assistWaitMs < 60000)
                    if (Creature* nb = AssistNeighbour(me, target, 1.5f))
                    {
                        if (me->IsMoving())
                            me->StopMoving();
                        if (pilot.assistWaitMs == 0)
                            Note(pilot, me, "%s (entry %u) stands %.0f yd from %s, inside its call for help - waiting for it to wander off",
                                nb->GetName(), nb->GetEntry(), target->GetDistance(nb), target->GetName());
                        pilot.assistWaitMs += step;
                        if (pilot.assistWaitMs >= 60000)
                            Note(pilot, me, "%s did not wander off %s in 60 s - pulled anyway", nb->GetName(), target->GetName());
                        return true;
                    }
                if (shot && dist <= 29.0f && me->IsWithinLOSInMap(target))
                {
                    if (me->IsMoving())
                        me->StopMoving();
                    if (!me->IsNonMeleeSpellCasted(false))
                    {
                        me->SetFacingToObject(target);
                        SpellCastResult res = me->CastSpell(target, shot, false);
                        if (res == SPELL_FAILED_NOT_READY)
                            res = SPELL_CAST_OK;   // the shot is still in flight: wait for it to land
                        if (res != SPELL_CAST_OK)
                            Note(pilot, me, "ranged pull of %s failed (result %u) - walking in", target->GetName(),
                                uint32(res));
                        pilot.pullShotMs = res == SPELL_CAST_OK ? pilot.pullShotMs + step : 6000;
                        if (res != SPELL_CAST_OK)
                            pilot.bestDist = 1e9f;
                    }
                    else
                        pilot.pullShotMs += step;
                    return true;
                }
                if (shot)
                {
                    if (toSpot < pilot.bestDist - 2.0f)
                    {
                        pilot.bestDist = toSpot;
                        pilot.stuckMs = 0;
                    }
                    else if ((pilot.stuckMs += step) >= kStuckMs)
                    {
                        pilot.pullShotMs = 6000;   // cannot reach the spot: walk in instead
                        pilot.bestDist = 1e9f;
                        pilot.stuckMs = 0;
                    }
                    if (!me->IsMoving())
                    {
                        // [TACTICS] 2026-11-29 judge ruling 144 (1a) (W5 01:06:47-01:07:41: the window was taken at the wait camp, the
                        // puller left the fight camp 12 s later on it and Geddon came at the pull spot): the window is re-checked at the
                        // moment the puller leaves the fight camp, projected from then (fight camp -> pull spot -> fight camp); a failure
                        // is back to waiting, staged at the fight camp. Gated by SuiTactic::GeddonDrag.
                        if (pilot.blockWinActive && pilot.hasFightCamp && pilot.lastEvent.rfind("out to the pull spot", 0) != 0 &&
                            !target->IsInCombat() && me->GetDistance(pilot.fightCampX, pilot.fightCampY, pilot.fightCampZ) <= 8.0f)
                            if (Creature* dg = me->GetMap()->GetCreature(pilot.timedBy))
                                if (dg->IsAlive() && !dg->IsInCombat() && SuiTactic::On(me, SuiTactic::GeddonDrag, dg))
                                {
                                    if (pilot.departPrevG <= 0.0f)
                                    {
                                        if (me->IsMoving())
                                            me->StopMoving();
                                        return true;   // no sample a second old yet: the check waits for it (ruling 144 (1a))
                                    }
                                    float gdD = 0.0f, mnD = 0.0f;
                                    bool const okD = KiteWindow(me, dg, me->GetPositionX(), me->GetPositionY(), pilot.pullX, pilot.pullY,
                                        pilot.fightCampX, pilot.fightCampY, pilot.departPrevG, gdD, mnD) && pilot.departPrevG > 0.0f;
                                    float const campGapD = RouteGap(dg, pilot.fightCampX, pilot.fightCampY, pilot.fightCampZ);
                                    bool const goD = okD && me->GetDistance(dg) >= 40.0f && campGapD >= 50.0f;
                                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DEPART-CHECK] %s: %s - %s (spawn %u) leaving the fight camp (%.0f, %.0f): Baron Geddon %.0f yd from the pull spot (%.0f a second ago), %.0f yd from me, projected closest %.0f yd from now, fight camp %.0f yd off his walk (ruling 144 (1a))",
                                        me->GetName(), goD ? "GO" : "REFUSED", target->GetName(), target->GetDBTableGUIDLow(), pilot.fightCampX,
                                        pilot.fightCampY, gdD, pilot.departPrevG, me->GetDistance(dg), mnD, campGapD);
                                    if (!goD)
                                    {
                                        Note(pilot, me, "route %s: the departure from the fight camp is refused - the window re-projected from here fails, back to waiting staged at the fight camp (ruling 144 (1a))",
                                            pilot.routeStepId.c_str());
                                        pilot.blockWinActive = false;
                                        pilot.hasFightCamp = false;
                                        pilot.timedBy.Clear();
                                        pilot.timedCampGap = 999.0f;
                                        pilot.pullShotMs = 0;
                                        pilot.phase = Phase::Approach;
                                        pilot.stuckMs = 0;
                                        pilot.s54eStaging = true;   // the next window is projected from the fight camp (ruling 59 (a))
                                        pilot.bestDist = me->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
                                        return true;
                                    }
                                }
                        if (pilot.lastEvent.rfind("out to the pull spot", 0) != 0)
                            Note(pilot, me, "out to the pull spot (%.0f, %.0f) for %s", pilot.pullX, pilot.pullY, target->GetName());
                        // a timed pull runs out: the patrol is back in 15 s (Geddon walked to at 14 s a pull spot 38 yd off)
                        // ruling 101 (2): the walk out stops outside reach+3 of a stationary group, or is refused
                        if (!ClampedPullMove(me, pilot, target, pilot.pullX, pilot.pullY, pilot.pullZ,
                            (pilot.timedBy.IsEmpty() && !pilot.kite) ? MOVE_PATHFINDING : (MOVE_PATHFINDING | MOVE_RUN_MODE)))
                            return false;
                    }
                    return true;
                }
            }
            if (dist < pilot.bestDist - 2.0f)
            {
                pilot.bestDist = dist;
                pilot.stuckMs = 0;
            }
            else if ((pilot.stuckMs += step) >= kStuckMs)
            {
                Note(pilot, me, "could not reach %s (entry %u) from the camp - skipped", target->GetName(),
                    target->GetEntry());
                pilot.skip[pilot.target] = WorldTimer::getMSTime() + 10 * 60 * 1000;
                pilot.phase = Phase::Idle;
                pilot.target.Clear();
                return false;
            }
            if (!me->IsMoving() &&   // ruling 101 (2): the walk-in too stops outside reach+3, or is refused
                !ClampedPullMove(me, pilot, target, target->GetPositionX(), target->GetPositionY(), target->GetPositionZ(), MOVE_PATHFINDING))
                return false;
            return true;
        }

        // Return: run to the camp; the fight starts there.
        pilot.returnMs += step;
        float const toCamp = me->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
        if (pilot.kite && (pilot.kiteLogMs += step) >= 1000)
        {
            pilot.kiteLogMs = 0;
            Creature* g = me->FindNearestCreature(12056, 600.0f, true);
            Unit* chaser = me->GetAttackers().empty() ? nullptr : *me->GetAttackers().begin();
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[KITE] %s: puller -> Baron Geddon %.0f yd%s, the camp %.0f yd, the pack %s",
                me->GetName(), g ? me->GetDistance(g) : -1.0f, g && g->IsInCombat() ? " (IN COMBAT)" : "", toCamp,
                chaser ? "on him" : "not on him");
        }
        // [TACTICS] 2026-11-27 judge ruling 32: the drag - Shield Wall at the pickup, the healers walk out toward the tank (25 yd
        // ahead of him, never past 55 yd from the camp, never within 50 yd of P91261), logged every second. Gated by
        // SuiTactic::GeddonDrag.
        if (pilot.lured && target && target->GetEntry() == 12056 && target->IsInCombat() && SuiTactic::On(me, SuiTactic::GeddonDrag, target))
        {
            if (!pilot.dragWall && target->GetVictim() == me)
            {
                pilot.dragWall = true;
                SpellCastResult const res = me->HasSpell(871) ? me->CastSpell(me, 871, false) : SPELL_FAILED_NOT_KNOWN;
                Note(pilot, me, "drag: Shield Wall %s (result %u), %.0f %% health, %.0f yd to the camp",
                    res == SPELL_CAST_OK ? "up" : "NOT cast", uint32(res), me->GetHealthPercent(), toCamp);
            }
            float const d = std::max(1.0f, me->GetDistance2d(pilot.campX, pilot.campY));
            float const ux = (me->GetPositionX() - pilot.campX) / d, uy = (me->GetPositionY() - pilot.campY) / d;
            float adv = std::min(std::max(0.0f, d - 25.0f), 55.0f);
            while (adv > 0.0f && std::hypot(pilot.campX + ux * adv - 639.0f, pilot.campY + uy * adv + 793.0f) < 50.0f)
                adv -= 5.0f;
            adv = std::max(0.0f, adv);
            float hx = pilot.campX + ux * adv, hy = pilot.campY + uy * adv, hz = pilot.campZ + 3.0f;
            me->UpdateAllowedPositionZ(hx, hy, hz);
            float nearestHealer = 1e9f;
            if (Group* g = me->GetGroup())
                for (GroupReference* itr = g->GetFirstMember(); itr; itr = itr->next())
                    if (Player* m = itr->getSource())
                        if (m != me && m->IsAlive() && m->IsInMap(me))
                            if (AiBotAI* mai = dynamic_cast<AiBotAI*>(m->AI()))
                                if (mai->GetCombatActiveRole() == ROLE_HEALER)
                                {
                                    nearestHealer = std::min(nearestHealer, m->GetDistance(me));
                                    if (m->GetDistance2d(hx, hy) > 6.0f && !m->IsNonMeleeSpellCasted(false))
                                        m->GetMotionMaster()->MovePoint(0, hx, hy, hz, MOVE_PATHFINDING | MOVE_RUN_MODE);
                                }
            if ((pilot.dragLogMs += step) >= 1000)
            {
                pilot.dragLogMs = 0;
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DRAG] %s: %.0f %% health, Baron Geddon %s (%.0f yd), the camp %.0f yd, nearest healer %.0f yd, healers to (%.0f, %.0f)",
                    me->GetName(), me->GetHealthPercent(), target->GetVictim() == me ? "on me" : "NOT on me", me->GetDistance(target), toCamp,
                    nearestHealer, hx, hy);
            }
        }
        // judge ruling 28: the kite to the far camp (~180 yd) takes ~25 s at a run
        // ruling 32: the 109 yd drag takes ~16 s at a run
        bool const dragRun = pilot.lured && target && target->GetEntry() == 12056 && SuiTactic::On(me, SuiTactic::GeddonDrag, target);
        if (toCamp <= 4.0f || pilot.returnMs >= (pilot.kite ? 45000u : dragRun ? 30000u : 15000u))
        {
            pilot.retreating = false;
            pilot.phase = Phase::Fight;
            pilot.fightMs = 0;
            ++pilot.fights;
            Unit* first = me->GetAttackerForHelper();
            if (!first && target && target->IsAlive())
                first = target;
            if (first)
                ai->AttackStart(first);
            return false;
        }
        if (!me->IsMoving())
            me->GetMotionMaster()->MovePoint(0, pilot.campX, pilot.campY, pilot.campZ,
                MOVE_PATHFINDING | MOVE_RUN_MODE);
        return true;
    }
}

bool SuiAutopilot::HoldForPull(Player const* member)
{
    if (!member || !member->GetGroup())
        return false;
    // The tanks walk out with the puller: a pack that reaches the pull spot meets all of them at
    // once instead of the puller alone (2026-09-25: nine of Majordomo's adds killed the puller in
    // 9-25 s while the other tanks ran up from the camp).
    bool tank = false;
    if (AiBotAI* ai = dynamic_cast<AiBotAI*>(const_cast<Player*>(member)->AI()))
        tank = ai->GetCombatActiveRole() == ROLE_TANK;
    std::lock_guard<std::recursive_mutex> guard(gLock);
    for (auto const& pair : gPilots)
    {
        Player* leader = Find(pair.first);
        if (leader && leader != member && leader->GetGroup() == member->GetGroup())
        {
            // ...except a pull timed around a patrolling boss: the pull spot is beside his walk and the
            // pack must come to the camp off it (2026-11-04: two tanks met a pack at the pull spot 13 yd
            // from Baron Geddon's walk and held it there; he walked by at +14 s and joined).
            // [TACTICS] 2026-11-16 R3W5 MC Garr: the paladin tank walked out with the puller and six Firesworn killed
            // him in 0.1 s at the pull (40/40 twice); for Garr's pack the tanks wait at the camp with the raid.
            // Gated by SuiTactic::GarrTanksAtCamp.
            // judge ruling 59 (a): the s54e puller waits alone at the fight camp - everyone else (tanks too) holds at the wait camp
            if (pair.second.s54eStaging)
                return true;
            Creature const* pullTarget = pair.second.target.IsEmpty() ? nullptr : leader->GetMap()->GetCreature(pair.second.target);
            bool const garrPack = pullTarget && SuiTactic::On(member, SuiTactic::GarrTanksAtCamp, pullTarget);
            if (tank && pair.second.timedBy.IsEmpty() && !pair.second.lured && !garrPack && !pair.second.kite)
                return false;
            // judge ruling 28: for the kite only the puller goes out - the tanks and the raid wait at the far camp
            if (pair.second.kite && (pair.second.phase == Phase::Pull || pair.second.phase == Phase::Return))
                return true;
            // ...nor while the pack is already on the leader near the camp (see CampHold)
            if (tank && !leader->GetAttackers().empty() &&
                leader->GetDistance(pair.second.campX, pair.second.campY, pair.second.campZ) < 25.0f)
                return false;
            // (The raid used to hold while the leader walked to a planned camp alone: the leader
            // then died alone whenever something woke on the way - 2026-09-25, four times. The
            // follow arc is 4-6 yd behind it; the raid walks with it.)
            return (pair.second.phase == Phase::Pull && pair.second.gatherMs >= kGatherCapMs) ||
                (pair.second.phase == Phase::Return && !pair.second.retreating);
        }
    }
    return false;
}

bool SuiAutopilot::CampHold(Player const* member, float& x, float& y, float& z)
{
    if (!member || !member->GetGroup() || !member->IsAlive())
        return false;
    bool tank = false;
    if (AiBotAI* ai = dynamic_cast<AiBotAI*>(const_cast<Player*>(member)->AI()))
        tank = ai->GetCombatActiveRole() == ROLE_TANK;
    bool meleeRole = tank;
    if (AiBotAI* ai = dynamic_cast<AiBotAI*>(const_cast<Player*>(member)->AI()))
        meleeRole = tank || ai->GetCombatActiveRole() == ROLE_MELEE_DPS;
    std::lock_guard<std::recursive_mutex> guard(gLock);
    for (auto const& pair : gPilots)
    {
        Player* leader = Find(pair.first);
        if (!leader || leader == member || leader->GetGroup() != member->GetGroup())
            continue;
        Pilot const& p = pair.second;
        // [TACTICS] 2026-11-29 judge ruling 151 (ii), CampHold: R5W6 MC fights 4-5 (07:34 / 07:42) in the Firelord area drifted 30 yd,
        // then 140 yd south from the camp, woke three more Firelords and met Surger 56839's walk. Through the routed pulls of this
        // area's packs a tank or melee whose target is beyond 15 yd of the camp goes back to the camp (the tank walks its mob back,
        // nobody follows a mob out - Lava Spawns included), ranged and healers stay within 30 yd. The fight's distance from the camp
        // is logged every 10 s ([CAMPHOLD]). Gated by SuiTactic::FirelordCampHold.
        if (!p.paused && !p.retreating && leader->GetMap() == member->GetMap() &&
            (p.phase == Phase::Pull || p.phase == Phase::Return || p.phase == Phase::Fight))
        {
            Creature* pt = p.target.IsEmpty() ? nullptr : leader->GetMap()->GetCreature(p.target);
            Unit* v = member->GetVictim();
            Unit const* subject = FirelordAreaUnit(pt) ? static_cast<Unit const*>(pt) : FirelordAreaUnit(v) ? v : nullptr;
            if (subject && SuiTactic::On(member, SuiTactic::FirelordCampHold, subject))
            {
                struct CampWatch { uint32 lastMs = 0, nextSample = 0, nextLog = 0, startMs = 0; float foeMax = 0.0f, memMax = 0.0f; };
                static std::map<uint64, CampWatch> watch;
                CampWatch& w = watch[leader->GetObjectGuid().GetRawValue()];
                uint32 const now = WorldTimer::getMSTime();
                if (now - w.lastMs > 15000)
                {
                    w = CampWatch();
                    w.startMs = now;
                    w.nextLog = now + 10000;
                }
                w.lastMs = now;
                if (now >= w.nextSample)
                {
                    w.nextSample = now + 1000;
                    float foeNow = 0.0f, memNow = 0.0f;
                    std::string foeName = "-", memName = "-";
                    for (GroupReference* itr = leader->GetGroup()->GetFirstMember(); itr; itr = itr->next())
                        if (Player* m = itr->getSource())
                        {
                            if (!m->IsInWorld() || !m->IsAlive() || m->GetMap() != leader->GetMap())
                                continue;
                            float const dm = m->GetDistance(p.campX, p.campY, p.campZ);
                            if (m != leader && dm > memNow && dm < 250.0f)
                            {
                                memNow = dm;
                                memName = m->GetName();
                            }
                            if (Unit* mv = m->GetVictim())
                                if (mv->IsCreature() && mv->IsAlive())
                                {
                                    float const dv = mv->GetDistance(p.campX, p.campY, p.campZ);
                                    if (dv > foeNow && dv < 250.0f)
                                    {
                                        foeNow = dv;
                                        foeName = std::string(mv->GetName()) + " " + std::to_string(static_cast<Creature*>(mv)->GetDBTableGUIDLow());
                                    }
                                }
                        }
                    w.foeMax = std::max(w.foeMax, foeNow);
                    w.memMax = std::max(w.memMax, memNow);
                    if (now >= w.nextLog)
                    {
                        w.nextLog = now + 10000;
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[CAMPHOLD] %s: +%us camp (%.0f, %.0f) phase %u: foes now max %.0f yd (%s), fight max %.0f yd; members now max %.0f yd (%s), fight max %.0f yd (ruling 151)",
                            leader->GetName(), (now - w.startMs) / 1000, p.campX, p.campY, uint32(p.phase), foeNow, foeName.c_str(), w.foeMax,
                            memNow, memName.c_str(), w.memMax);
                    }
                }
                // [TACTICS] 2026-11-29 judge rulings 149 (2) / 154 (B): the Firelord's tank takes him >= 12 yd off a clump of 4+ Lava
                // Spawns standing within 10 yd of him, to the camp-ring point (8 or 14 yd from the camp) farthest from the clump, so the
                // area spells on the clump miss him. Gated by SuiTactic::SpawnClumpAoE.
                if (tank && v && v->IsCreature() && v->GetEntry() == 11668 && v->GetVictim() == member &&
                    SuiTactic::On(member, SuiTactic::SpawnClumpAoE, v))
                {
                    float cx = 0.0f, cy = 0.0f;
                    if (LavaSpawnClump(v, 20.0f, cx, cy) >= 4 && v->GetDistance2d(cx, cy) < 10.0f)
                    {
                        float bx = 0.0f, by = 0.0f, bd = -1.0f;
                        for (float r : { 8.0f, 14.0f })
                            for (int i = 0; i < 16; ++i)
                            {
                                float const a = float(i) * float(M_PI) / 8.0f;
                                float const tx = p.campX + r * std::cos(a), ty = p.campY + r * std::sin(a);
                                float const d = std::hypot(tx - cx, ty - cy);
                                if (d > bd)
                                {
                                    bd = d;
                                    bx = tx;
                                    by = ty;
                                }
                            }
                        if (bd >= 12.0f && member->GetDistance2d(bx, by) > 3.0f)
                        {
                            static std::map<uint64, uint32> moveLog;
                            uint32& nxt = moveLog[member->GetObjectGuid().GetRawValue()];
                            if (WorldTimer::getMSTime() >= nxt)
                            {
                                nxt = WorldTimer::getMSTime() + 5000;
                                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[SPAWN-AOE] %s: takes Firelord %u off the Lava Spawn clump at (%.0f, %.0f) to (%.0f, %.0f), %.0f yd from it (ruling 154 B)",
                                    member->GetName(), static_cast<Creature*>(v)->GetDBTableGUIDLow(), cx, cy, bx, by, bd);
                            }
                            x = bx;
                            y = by;
                            z = p.campZ;
                            member->UpdateAllowedPositionZ(x, y, z);
                            return true;
                        }
                    }
                }
                bool const hold = meleeRole ? (v && v->GetDistance(p.campX, p.campY, p.campZ) > 15.0f) :
                    member->GetDistance(p.campX, p.campY, p.campZ) > 30.0f;
                if (!hold || member->GetDistance(p.campX, p.campY, p.campZ) > 150.0f)
                    return false;
                float const ring = 1.5f + float(member->GetGUIDLow() % 3) * 1.5f;
                float const angle = float(member->GetGUIDLow() % 16) * float(M_PI) / 8.0f;
                x = p.campX + ring * std::cos(angle);
                y = p.campY + ring * std::sin(angle);
                z = p.campZ;
                member->UpdateAllowedPositionZ(x, y, z);
                return true;
            }
        }
        if (p.paused || p.retreating || (p.timedBy.IsEmpty() && !p.lured && !p.kite) || leader->GetMap() != member->GetMap())
            return false;
        // A tank never holds while the pack is on the leader near the camp: a rooted leader does not
        // reach it (2026-11-05: Fire Blossom held him 13 yd short with three elites on him; the other
        // tanks waited at the camp for the Return to end and he died at 12 s - all but two dead).
        // ...but only a tank whose own target is at the camp too: with one hound on the leader at the camp the
        // other tanks ran 45 yd out to the four on the paladin, held them at their spot 10 yd off Lucifron's walk
        // and he walked into it at +76 s (2026-11-15, R3W0 MC: 38 dead).
        if (tank && !leader->GetAttackers().empty() && leader->GetDistance(p.campX, p.campY, p.campZ) < 25.0f &&
            (!SuiTactic::On(member, SuiTactic::CampHoldTankTarget) || !member->GetVictim() ||
             member->GetVictim()->GetDistance(p.campX, p.campY, p.campZ) <= 15.0f))
            return false;
        // ...and the first 20 s of the fight while the member's target has not come to the camp yet: a
        // Firewalker stands rooted casting its blossoms 30 yd out, beside the walk (2026-11-04: the tanks
        // ran out to it there, Geddon came by at +26 s).
        bool const early = p.phase == Phase::Fight && p.fightMs < 20000 && member->GetVictim() &&
            member->GetVictim()->GetDistance(p.campX, p.campY, p.campZ) > 15.0f;
        // [TACTICS] 2026-11-28 judge ruling 79 (W4 n1 17:53: healer Baldhammer walked to 27 yd off Baron Geddon's walk toward the
        // caught puller): through a Geddon window pull nobody but the puller leaves the camp toward his walk - non-tanks hold at the
        // camp, a tank goes to its target only when that target is >= 50 yd off his walk. Gated by SuiTactic::GeddonDrag.
        bool winHold = false;
        if (p.blockWinActive && !p.timedBy.IsEmpty() &&
            (p.phase == Phase::Pull || p.phase == Phase::Return || p.phase == Phase::Fight))
            if (Creature* wg = leader->GetMap()->GetCreature(p.timedBy))
                if (wg->IsAlive() && !wg->IsInCombat() && SuiTactic::On(member, SuiTactic::GeddonDrag, wg))
                {
                    Unit* v = member->GetVictim();
                    bool const tankFree = tank && v && RouteGap(wg, v->GetPositionX(), v->GetPositionY(), v->GetPositionZ()) >= 50.0f;
                    if (!tankFree)
                        winHold = true;
                }
        if (p.phase != Phase::Return && !early && !winHold)
            return false;
        float const bx = (!tank && p.hasRear) ? p.rearX : p.campX, by = (!tank && p.hasRear) ? p.rearY : p.campY,
            bz = (!tank && p.hasRear) ? p.rearZ : p.campZ;
        if (member->GetDistance(bx, by, bz) > 60.0f)
            return false;   // somewhere else entirely: the ordinary fight
        float const ring = 1.5f + float(member->GetGUIDLow() % 3) * 1.5f;
        float const angle = float(member->GetGUIDLow() % 16) * float(M_PI) / 8.0f;
        x = bx + ring * std::cos(angle);
        y = by + ring * std::sin(angle);
        z = bz;
        member->UpdateAllowedPositionZ(x, y, z);
        return true;
    }
    return false;
}

bool SuiAutopilot::RearSpot(Player const* member, float& x, float& y, float& z)
{
    if (!member || !member->GetGroup() || member->IsInCombat())
        return false;
    bool tankMember = false;
    if (AiBotAI* ai = dynamic_cast<AiBotAI*>(const_cast<Player*>(member)->AI()))
        tankMember = ai->GetCombatActiveRole() == ROLE_TANK;
    // judge ruling 35 (5): for a timed camp under 75 yd from the walk the tanks wait at the rear too, until the pull
    if (tankMember)
    {
        std::lock_guard<std::recursive_mutex> guard(gLock);
        bool timedWait = false;
        for (auto const& pair : gPilots)
            if (pair.second.timedCampGap < kCampBossWalkGap && pair.second.phase == Phase::Pull && pair.second.hasRear)
                if (Player* leader = Find(pair.first))
                    if (leader != member && leader->GetGroup() == member->GetGroup() &&
                        leader->GetDistance(pair.second.campX, pair.second.campY, pair.second.campZ) <= 6.0f)
                        timedWait = true;
        if (!timedWait)
            return false;
    }
    std::lock_guard<std::recursive_mutex> guard(gLock);
    for (auto const& pair : gPilots)
    {
        Player* leader = Find(pair.first);
        if (!leader || leader == member || leader->GetGroup() != member->GetGroup())
            continue;
        Pilot const& p = pair.second;
        if (p.paused || !p.hasRear || (p.timedBy.IsEmpty() && !p.lured) || !p.planned || leader->GetMap() != member->GetMap())
            return false;
        bool const atCamp = p.phase == Phase::Pull || p.phase == Phase::Return ||
            (p.phase == Phase::Approach && leader->GetDistance(p.campX, p.campY, p.campZ) < 12.0f);
        if (!atCamp || member->GetDistance(p.rearX, p.rearY, p.rearZ) > 120.0f)
            return false;
        // a small fixed ring per member round the spot, as on the leader
        float const ring = 1.5f + float(member->GetGUIDLow() % 3) * 1.5f;
        float const angle = float(member->GetGUIDLow() % 16) * float(M_PI) / 8.0f;
        x = p.rearX + ring * std::cos(angle);
        y = p.rearY + ring * std::sin(angle);
        z = p.rearZ;
        member->UpdateAllowedPositionZ(x, y, z);
        return true;
    }
    return false;
}

bool SuiAutopilot::FightAnchor(Player const* member, float& x, float& y, float& z)
{
    if (!member || !member->GetGroup())
        return false;
    std::lock_guard<std::recursive_mutex> guard(gLock);
    for (auto const& pair : gPilots)
    {
        Player* leader = Find(pair.first);
        if (!leader || leader->GetGroup() != member->GetGroup() || pair.second.paused)
            continue;
        if (pair.second.phase != Phase::Fight && pair.second.phase != Phase::Return)
            return false;
        x = pair.second.campX;
        y = pair.second.campY;
        z = pair.second.campZ;
        return member->IsInMap(leader) && member->GetDistance(x, y, z) < 120.0f;
    }
    return false;
}

int SuiAutopilot::StackOnLeader(Player const* member, float& x, float& y, float& z)
{
    if (!member || !member->GetGroup() || member->IsInCombat())
        return 0;
    std::lock_guard<std::recursive_mutex> guard(gLock);
    for (auto const& pair : gPilots)
    {
        Player* leader = Find(pair.first);
        if (!leader || leader == member || leader->GetGroup() != member->GetGroup() || pair.second.paused)
            continue;
        Phase const phase = pair.second.phase;
        bool const waiting = phase == Phase::Idle || phase == Phase::Rest ||
            (phase == Phase::Approach && !pair.second.planned);
        if (!waiting || leader->IsMoving() || leader->IsInCombat() || leader->GetMap() != member->GetMap() ||
            !member->IsWithinDistInMap(leader, 45.0f))
            return 0;
        // A fixed slot per member on a small ring (2026-09-24: a formation 20-30 yd wide woke the
        // packs beside a clear waiting spot - a Firelord and Geddon joined).
        float const ring = 3.0f + float(member->GetGUIDLow() % 3) * 1.5f;
        for (uint32 k = 0; k < 16; ++k)
        {
            float const angle = float((member->GetGUIDLow() + k * 5) % 16) * float(M_PI) / 8.0f;
            x = leader->GetPositionX() + ring * std::cos(angle);
            y = leader->GetPositionY() + ring * std::sin(angle);
            z = leader->GetPositionZ();
            member->UpdateAllowedPositionZ(x, y, z);
            if (member->GetTerrain()->getLiquidStatus(x, y, z + 0.01f, MAP_LIQUID_TYPE_MAGMA | MAP_LIQUID_TYPE_SLIME, nullptr) &
                (LIQUID_MAP_IN_WATER | LIQUID_MAP_UNDER_WATER | LIQUID_MAP_WATER_WALK))
                continue;   // not a slot in lava
            if (member->GetDistance2d(x, y) <= 2.5f)
                return 1;
            return 2;
        }
        return 0;
    }
    return 0;
}

namespace
{
    // DRILL: the circle is empty - walk to it, wait for the raid, respawn it.
    bool DrillIdle(Player* me, Pilot& pilot)
    {
        if (!gDrill.on || me->GetMapId() != gDrill.map || me->GetInstanceId() != gDrill.instance)
            return false;
        if (gDrill.passed)
        {
            pilot.paused = true;
            return true;
        }
        float const d = me->GetDistance2d(gDrill.x, gDrill.y);
        if (d > gDrill.r * 0.5f)
        {
            if (!me->IsMoving())
                me->GetMotionMaster()->MovePoint(0, gDrill.x, gDrill.y, gDrill.z, MOVE_PATHFINDING);
            if (pilot.lastEvent.compare(0, 14, "drill: walking") != 0)
                Note(pilot, me, "drill: walking to the drill area (%.0f yd)", d);
            return true;
        }
        Readiness const r = Assess(me);
        if ((r.dead || r.low) && (gDrill.waitMs += 1500) < 90000)
            return true;   // the rest phase revives and drinks first
        gDrill.waitMs = 0;
        uint32 const n = DrillRespawn(me);
        Note(pilot, me, "drill: respawned %u creature(s) within %.0f yd of (%.0f, %.0f)", n, gDrill.r, gDrill.x, gDrill.y);
        return true;
    }

    // DRILL: score a pack fight; 8 clears in the last 10 pass the drill and stop it.
    void DrillScore(Player* me, Pilot& pilot, Readiness const& ready)
    {
        if (!gDrill.on || me->GetMapId() != gDrill.map || me->GetInstanceId() != gDrill.instance)
            return;
        // [TACTICS-SCOPE-EXEMPT: QA tool, not a tactic] Every fight pulled inside the circle is scored (2026-11-20: the list of the Lava pack drill's four kinds left the
        // Firelord pair drill and a Core Hound pack drill unscored - "not a pack fight").
        bool const scored = pilot.targetEntry != 0;
        bool const clear = !pilot.leaderDied && ready.dead <= 5;
        if (scored)
        {
            std::ofstream out(DrillPath(), std::ios::app);
            out << (long long)time(nullptr) << ' ' << (clear ? 1 : 0) << ' ' << ready.dead << ' ' << pilot.fightMs / 1000
                << ' ' << pilot.targetEntry << '\n';
        }
        std::vector<int> const all = DrillWindow();
        size_t const n = std::min<size_t>(10, all.size());
        uint32 k = 0;
        for (size_t i = all.size() - n; i < all.size(); ++i)
            k += all[i];
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DRILL] fight %u (entry %u, %u s, %u dead%s): %s - last %u scored: %u clear (%u scored in all)",
            pilot.fights, pilot.targetEntry, pilot.fightMs / 1000, ready.dead, pilot.leaderDied ? ", leader died" : "",
            !scored ? "not a pack fight" : clear ? "CLEAR" : "FAIL", uint32(n), k, uint32(all.size()));
        if (scored && n >= 10 && k >= 8)
        {
            gDrill.passed = true;
            pilot.paused = true;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DRILL] PASSED: %u of the last 10 pack fights clear - autopilot paused", k);
        }
    }

    // The fight is over: its record is written, and a boss fight or a wipe stops the autopilot for
    // review before the next pull (owner 2026-11-03: be involved, review per boss attempt).
    void EndFight(Player* me, Pilot& pilot, Readiness const& ready)
    {
        uint32 const flags = SuiRaidTelemetry::FlushFight(me, pilot.fights, pilot.fightMs / 1000, pilot.targetEntry,
            pilot.leaderDied);
        Note(pilot, me, "fight %u over after %u s (members %u, dead %u)%s", pilot.fights,
            pilot.fightMs / 1000, ready.members, ready.dead, pilot.leaderDied ? " - leader died" : "");
        DrillScore(me, pilot, ready);
        pilot.phase = Phase::Rest;
        pilot.restMs = 0;
        pilot.target.Clear();
        pilot.leaderDied = false;
        if (pilot.review && (flags & (SuiRaidTelemetry::FIGHT_BOSS | SuiRaidTelemetry::FIGHT_WIPE)))
        {
            pilot.paused = true;
            Note(pilot, me, "PAUSED for review after fight %u (%s%s%s) - .autopilot resume %s", pilot.fights,
                (flags & SuiRaidTelemetry::FIGHT_BOSS) ? "boss " : "",
                (flags & SuiRaidTelemetry::FIGHT_BOSS_KILLED) ? "killed " : "",
                (flags & SuiRaidTelemetry::FIGHT_WIPE) ? "wipe" : "", me->GetName());
        }
    }

    // A fight the leader cannot drive (dead, or paused): it is still sampled and closed.
    void WatchFight(Player* me, Pilot& pilot)
    {
        pilot.fightMs += AIBOT_UPDATE_INTERVAL;
        if (pilot.fightMs % 1000 < AIBOT_UPDATE_INTERVAL)
            SuiRaidTelemetry::Sample(me);
        Readiness const ready = Assess(me);
        if (!ready.inCombat && !(me->IsAlive() && me->IsInCombat() && (me->GetVictim() || !me->GetAttackers().empty())))
            EndFight(me, pilot, ready);
    }
}

bool SuiAutopilot::TickLeader(AiBotAI* ai)
{
    Player* me = ai ? ai->GetBotPlayer() : nullptr;
    if (!me || !me->IsInWorld())
        return false;
    std::lock_guard<std::recursive_mutex> guard(gLock);
    auto it = gPilots.find(me->GetObjectGuid());
    if (it == gPilots.end())
        return false;
    Pilot& pilot = it->second;
    uint32 const step = AIBOT_UPDATE_INTERVAL;
    TakeOffWearSets(me);   // a beaten boss's wearSet comes off (SuiTactic::RaidPrepSets, see PrepareWearSet)
    if (gBench.on && gBench.leader == me->GetObjectGuid() &&
        WorldTimer::getMSTimeDiff(gBench.startMs, WorldTimer::getMSTime()) >= gBench.secs * 1000)
    {
        if (Creature* dummy = me->GetMap()->GetCreature(gBench.dummy))
        {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[BENCH] %s: %u s up - dummy at %.1f %% (%u of %u), despawned (QA)",
                me->GetName(), gBench.secs, dummy->GetHealthPercent(), dummy->GetHealth(), dummy->GetMaxHealth());
            dummy->ForcedDespawn();
        }
        gBench.on = false;
    }
    if (!me->IsAlive() || pilot.paused)
    {
        if (pilot.phase == Phase::Fight && me->GetMap()->IsDungeon())
            WatchFight(me, pilot);
        return false;
    }

    SuiRaidTelemetry::Track(me->GetGroup());

    // [TACTICS-SCOPE-EXEMPT: diagnostic log only] judge ruling 39: in a world boss fight the tanks' mana every 10 s
    if (pilot.phase == Phase::Fight && (pilot.tankManaLogMs += step) >= 10000)
    {
        pilot.tankManaLogMs = 0;
        Unit* foe = me->GetVictim();
        if (foe && foe->IsCreature() && static_cast<Creature*>(foe)->IsWorldBoss())
        {
            std::string line;
            if (Group* grp = me->GetGroup())
                for (GroupReference* itr = grp->GetFirstMember(); itr; itr = itr->next())
                    if (Player* m = itr->getSource())
                        if (m->IsAlive() && m->IsInMap(me) && UsesMana(m))
                            if (AiBotAI* mai = dynamic_cast<AiBotAI*>(m->AI()))
                                if (mai->GetCombatActiveRole() == ROLE_TANK)
                                {
                                    char buf[64];
                                    snprintf(buf, sizeof(buf), " %s %.0f%%", m->GetName(), m->GetPowerPercent(POWER_MANA));
                                    line += buf;
                                }
            if (!line.empty())
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[TANK-MANA] %s (%s):%s", foe->GetName(), me->GetName(), line.c_str());
        }
    }
    // [TACTICS-SCOPE-EXEMPT: camp safety, every patrolling boss] judge ruling 35 (3, 4): a pull at a timed camp (< 75 yd from the
    // timing boss's walk) is watched every second - the closest member to him, logged; any member within 35 yd of his walk while
    // he is within 60 yd of that member is an ABORT: PAUSED for review, and the timed-camp exception is suspended until ruled.
    // judge ruling 53 (4): a Geddon blocker pulled in its window is watched the same way until its pack is dead
    if (pilot.s54eStaging)
    {
        Creature* st = pilot.target.IsEmpty() ? nullptr : me->GetMap()->GetCreature(pilot.target);
        if (pilot.phase != Phase::Approach || !st || st->GetDBTableGUIDLow() < 91261 || st->GetDBTableGUIDLow() > 91264)
            pilot.s54eStaging = false;
    }
    if (pilot.blockWinActive && !(pilot.phase == Phase::Pull || pilot.phase == Phase::Return || pilot.phase == Phase::Fight))
    {
        pilot.blockWinActive = false;
        Note(pilot, me, "ruling 53: the blocker window pull is over (phase %u)", uint32(pilot.phase));
    }
    // judge ruling 53 (measure): a world boss entering the skip map is logged with the last event
    for (auto const& sk : pilot.skip)
        if (sk.second > WorldTimer::getMSTime() && !pilot.bossSkipSeen.count(sk.first))
        {
            pilot.bossSkipSeen.insert(sk.first);
            if (Creature* sb = me->GetMap()->GetCreature(sk.first))
                if (sb->IsWorldBoss())
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: world boss %s entered the skip map for %u s - last event: %s (ruling 53)",
                        me->GetName(), sb->GetName(), (sk.second - WorldTimer::getMSTime()) / 1000, pilot.lastEvent.c_str());
        }
        else if (sk.second <= WorldTimer::getMSTime())
            pilot.bossSkipSeen.erase(sk.first);
    // [TACTICS-SCOPE-EXEMPT: log only] judge ruling 144 (5): the Lava Spawn clump log - every 2 s while 3+ Lava Spawns (12265) are
    // alive within 120 yd of the leader: the count, the largest clump within 10 yd (and how long it has stood), dealers per spawn.
    // [TACTICS-SCOPE-EXEMPT: log only] judge ruling 162 (4): every 10 s while Onyxia is airborne and fighting - the ranged classes'
    // mana (mages, warlocks, hunters), for P2's liftoff value and its fall.
    if (me->GetMapId() == 249)
    {
        static std::unordered_map<uint64, uint32> manaLogMs;
        uint32& last = manaLogMs[me->GetObjectGuid().GetRawValue()];
        if (WorldTimer::getMSTime() - last >= 10000)
            if (Creature* ony = me->FindNearestCreature(10184, 250.0f, true))
                if (ony->IsInCombat() && (ony->IsFlying() || ony->IsLevitating() || ony->IsHovering()))
                {
                    last = WorldTimer::getMSTime();
                    std::string line;
                    uint32 n = 0, sum = 0;
                    if (Group* g = me->GetGroup())
                        for (GroupReference* itr = g->GetFirstMember(); itr; itr = itr->next())
                            if (Player* m = itr->getSource())
                                if (m->IsAlive() && m->IsInMap(me) &&
                                    (m->GetClass() == CLASS_MAGE || m->GetClass() == CLASS_WARLOCK || m->GetClass() == CLASS_HUNTER))
                                {
                                    uint32 const pct = uint32(m->GetPowerPercent(POWER_MANA));
                                    char buf[48];
                                    snprintf(buf, sizeof(buf), "%s%s:%u", line.empty() ? "" : " ", m->GetName(), pct);
                                    line += buf;
                                    ++n;
                                    sum += pct;
                                }
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[ONY-MANA] %s: she is at %.0f %% (air); ranged mana avg %u %% over %u: %s (ruling 162 (4))",
                        me->GetName(), ony->GetHealthPercent(), n ? sum / n : 0, n, line.c_str());
                }
    }
    if (me->GetMap()->IsDungeon() && WorldTimer::getMSTime() - pilot.lavaSpawnLogMs >= 2000)
    {
        pilot.lavaSpawnLogMs = WorldTimer::getMSTime();
        std::list<Creature*> ls;
        MaNGOS::AnyUnitInObjectRangeCheck lcheck(me, 120.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> lsearch(ls, lcheck);
        Cell::VisitGridObjects(me, lsearch, 120.0f);
        std::vector<Creature*> spawns;
        for (Creature* c : ls)
            if (c->GetEntry() == 12265 && c->IsAlive())
                spawns.push_back(c);
        uint32 const nowMs = WorldTimer::getMSTime();
        // [TACTICS-SCOPE-EXEMPT: log only] judge ruling 154 (A measures): each Lava Spawn's end, seen from the leader's 120 yd every
        // 2 s - killed (a corpse, with its age) or gone (split, or a corpse already removed), with the fight's running counts.
        {
            struct SpawnBook { std::map<ObjectGuid, uint32> seen; uint32 joined = 0, killed = 0, gone = 0, lastMs = 0; };
            static std::map<uint64, SpawnBook> books;
            SpawnBook& bk = books[me->GetObjectGuid().GetRawValue()];
            if (!spawns.empty())
            {
                if (nowMs - bk.lastMs > 60000)
                    bk = SpawnBook();
                bk.lastMs = nowMs;
            }
            std::set<ObjectGuid> aliveNow;
            for (Creature* c : spawns)
            {
                aliveNow.insert(c->GetObjectGuid());
                if (bk.seen.emplace(c->GetObjectGuid(), nowMs).second)
                    ++bk.joined;
            }
            for (auto it = bk.seen.begin(); it != bk.seen.end();)
            {
                if (aliveNow.count(it->first))
                {
                    ++it;
                    continue;
                }
                Creature* was = me->GetMap()->GetCreature(it->first);
                if (was && was->IsAlive())
                {
                    ++it;   // alive beyond 120 yd
                    continue;
                }
                if (was)
                {
                    ++bk.killed;
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[SPAWN-KILL] %s: Lava Spawn guid %u killed about %u s after it was first seen; this fight %u joined, %u killed, %u gone (split) (ruling 154)",
                        me->GetName(), it->first.GetCounter(), (nowMs - it->second) / 1000, bk.joined, bk.killed, bk.gone);
                }
                else
                    ++bk.gone;
                it = bk.seen.erase(it);
            }
        }
        if (spawns.size() < 3)
            pilot.lavaClumpSince.clear();
        else
        {
            Creature* anchor = nullptr;
            uint32 best = 0;
            std::set<ObjectGuid> alive;
            for (Creature* a : spawns)
            {
                alive.insert(a->GetObjectGuid());
                uint32 n = 1;
                for (Creature* b : spawns)
                    if (b != a && a->GetDistance2d(b) <= 10.0f)
                        ++n;
                if (n >= 2)
                    pilot.lavaClumpSince.emplace(a->GetObjectGuid(), nowMs);
                else
                    pilot.lavaClumpSince.erase(a->GetObjectGuid());
                if (n > best)
                {
                    best = n;
                    anchor = a;
                }
            }
            for (auto it = pilot.lavaClumpSince.begin(); it != pilot.lavaClumpSince.end();)
                it = alive.count(it->first) ? std::next(it) : pilot.lavaClumpSince.erase(it);
            uint32 age = 0;
            if (anchor && best >= 2)
            {
                auto const it = pilot.lavaClumpSince.find(anchor->GetObjectGuid());
                if (it != pilot.lavaClumpSince.end())
                    age = (nowMs - it->second) / 1000;
            }
            std::string dealers;
            for (Creature* c : spawns)
            {
                uint32 d = 0;
                if (Group* lg = me->GetGroup())
                    for (GroupReference* itr = lg->GetFirstMember(); itr; itr = itr->next())
                        if (Player* m = itr->getSource())
                            if (m->IsAlive() && m->IsInMap(me) && m->GetVictim() == c)
                                ++d;
                char buf[64];
                snprintf(buf, sizeof(buf), "%s%u:%u", dealers.empty() ? "" : " ", c->GetGUIDLow(), d);
                dealers += buf;
            }
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[LAVA-SPAWN] %s: %u alive, largest clump %u within 10 yd around (%.0f, %.0f) for %u s; dealers per spawn (guid:n) %s (ruling 144 (5))",
                me->GetName(), uint32(spawns.size()), best, anchor ? anchor->GetPositionX() : 0.0f, anchor ? anchor->GetPositionY() : 0.0f,
                age, dealers.c_str());
        }
    }
    // [TACTICS] 2026-11-29 judge ruling 144 (1a): Geddon's distance from the pull spot, sampled each second through a window pull -
    // the departure check's "walking off" compares the live distance with the last sample. Gated by SuiTactic::GeddonDrag.
    if (pilot.blockWinActive && pilot.phase == Phase::Pull && !pilot.timedBy.IsEmpty())
    {
        if (WorldTimer::getMSTime() - pilot.departSampleMs >= 1000)
            if (Creature* sg = me->GetMap()->GetCreature(pilot.timedBy))
                if (sg->IsAlive() && SuiTactic::On(me, SuiTactic::GeddonDrag, sg))
                {
                    pilot.departSampleMs = WorldTimer::getMSTime();
                    pilot.departPrevG = pilot.departCurG;
                    pilot.departCurG = sg->GetDistance2d(pilot.pullX, pilot.pullY);
                }
    }
    else
        pilot.departPrevG = pilot.departCurG = 0.0f;
    // [TACTICS] 2026-11-29 judge ruling 144 (1b) (ruling 79.2 extended through the fight; W6 06:30:29 abort: Briarshard 33 yd from
    // Baron Geddon's walk, him 52 yd away): through a window fight no member but the puller moves to within 50 yd of his walk while he
    // is within 80 yd of that member - a move that would cross the line is cut at it, a member already inside walks back to the camp.
    // Gated by SuiTactic::GeddonDrag.
    if (pilot.blockWinActive && !pilot.timedBy.IsEmpty() &&
        (pilot.phase == Phase::Pull || pilot.phase == Phase::Return || pilot.phase == Phase::Fight))
        if (Creature* fg = me->GetMap()->GetCreature(pilot.timedBy))
            if (fg->IsAlive() && !fg->IsInCombat() && SuiTactic::On(me, SuiTactic::GeddonDrag, fg))
                if (Group* fgrp = me->GetGroup())
                    for (GroupReference* itr = fgrp->GetFirstMember(); itr; itr = itr->next())
                    {
                        Player* m = itr->getSource();
                        if (!m || m == me || !m->IsAlive() || !m->IsInMap(me) || m->IsBeingTeleported() || m->GetDistance(fg) > 80.0f)
                            continue;
                        float const gapNow = RouteGap(fg, m->GetPositionX(), m->GetPositionY(), m->GetPositionZ());
                        bool const moving = m->IsMoving() && !m->movespline->Finalized();
                        G3D::Vector3 dest(m->GetPositionX(), m->GetPositionY(), m->GetPositionZ());
                        if (moving)
                            dest = m->movespline->FinalDestination();
                        float const gapDest = moving ? RouteGap(fg, dest.x, dest.y, dest.z) : gapNow;
                        if (gapNow >= 50.0f && gapDest >= 50.0f)
                            continue;
                        if (gapNow < 50.0f && moving && gapDest >= 50.0f && gapDest > gapNow)
                            continue;   // inside, already walking out to the camp side
                        float tx = pilot.campX, ty = pilot.campY, tz = pilot.campZ;
                        bool stop = false;
                        char const* what = "inside the line - back to the camp";
                        if (gapNow >= 50.0f)
                        {
                            // the move is cut at the line: the last point of the straight move still >= 50 yd off his walk
                            float const len = std::hypot(dest.x - m->GetPositionX(), dest.y - m->GetPositionY());
                            float keep = 0.0f;
                            for (float d = 1.0f; d < len; d += 1.0f)
                            {
                                float const qx = m->GetPositionX() + (dest.x - m->GetPositionX()) * d / len;
                                float const qy = m->GetPositionY() + (dest.y - m->GetPositionY()) * d / len;
                                if (RouteGap(fg, qx, qy, m->GetPositionZ()) < 50.0f)
                                    break;
                                keep = d;
                            }
                            what = "a move across the line stopped at it";
                            if (keep < 1.5f || len < 0.5f)
                                stop = true;
                            else
                            {
                                tx = m->GetPositionX() + (dest.x - m->GetPositionX()) * keep / len;
                                ty = m->GetPositionY() + (dest.y - m->GetPositionY()) * keep / len;
                                tz = m->GetPositionZ();
                                m->UpdateAllowedPositionZ(tx, ty, tz);
                            }
                        }
                        if (stop)
                            m->StopMoving();
                        else
                            m->GetMotionMaster()->MovePoint(0, tx, ty, tz, MOVE_PATHFINDING | MOVE_RUN_MODE);
                        uint32& fl = pilot.fenceNoteMs[m->GetObjectGuid()];
                        if (WorldTimer::getMSTime() - fl >= 2000)
                        {
                            fl = WorldTimer::getMSTime();
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK-FENCE] %s: %s %.0f yd off the walk of %s (%.0f yd away), move to (%.0f, %.0f) %.0f yd off it - %s%s (ruling 144 (1b))",
                                me->GetName(), m->GetName(), gapNow, fg->GetName(), m->GetDistance(fg), dest.x, dest.y, gapDest, what,
                                stop ? " (stopped)" : "");
                        }
                    }
    if ((pilot.timedCampGap < kCampBossWalkGap || pilot.blockWinActive) && !pilot.timedBy.IsEmpty() &&
        (pilot.phase == Phase::Pull || pilot.phase == Phase::Return || pilot.phase == Phase::Fight))
        if ((pilot.timedLogMs += step) >= 1000)
        {
            pilot.timedLogMs = 0;
            Creature* g = me->GetMap()->GetCreature(pilot.timedBy);
            if (g && g->IsAlive() && !g->IsInCombat())
            {
                float closest = 1e9f;
                Player* bad = nullptr;
                float badGap = 0.0f;
                if (Group* grp = me->GetGroup())
                    for (GroupReference* itr = grp->GetFirstMember(); itr; itr = itr->next())
                        if (Player* m = itr->getSource())
                            if (m->IsAlive() && m->IsInMap(me))
                            {
                                float const d = m->GetDistance(g);
                                closest = std::min(closest, d);
                                float const gap = RouteGap(g, m->GetPositionX(), m->GetPositionY(), m->GetPositionZ());
                                if (!bad && gap < 35.0f && d < ((pilot.blockWinActive && m == me) ? 40.0f : 60.0f))   // ruling request 59 (b): the window puller keeps the window floor (40 yd)
                                {
                                    bad = m;
                                    badGap = gap;
                                }
                            }
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[TIMED] %s: timed camp %.0f yd, %s %.0f yd from the camp, the leader %.0f yd from him (%.0f yd off his walk), closest member %.0f yd (phase %u)",
                    me->GetName(), pilot.timedCampGap, g->GetName(), g->GetDistance(pilot.campX, pilot.campY, pilot.campZ), me->GetDistance(g),
                    RouteGap(g, me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()), closest, uint32(pilot.phase));
                if (bad)
                {
                    std::ofstream(TimedSuspendPath(), std::ios::app) << (long long)time(nullptr) << " " << bad->GetName() << " " << badGap << "\n";
                    pilot.paused = true;
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: PAUSED for review (ruling 35 abort: %s %.0f yd from the walk of %s, who is %.0f yd away) - timed camps suspended",
                        me->GetName(), bad->GetName(), badGap, g->GetName(), bad->GetDistance(g));
                    return false;
                }
            }
        }

    // Dungeons and raids only: out in the world (a leader revived at an instance portal) the
    // autopilot waits instead of picking fights with the neighbourhood.
    if (!me->GetMap()->IsDungeon())
    {
        // The raid is inside and the leader is not (revived at the portal after a restart): it
        // rejoins them - a setup move, like a summon.
        if (Group* group = me->GetGroup())
            for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
                if (Player* m = itr->getSource())
                    if (m != me && m->IsInWorld() && m->IsAlive() && m->GetMap()->IsDungeon() && !me->IsBeingTeleported())
                    {
                        Note(pilot, me, "rejoining the raid inside %s", m->GetMap()->GetMapName());
                        me->TeleportTo(m->GetMapId(), m->GetPositionX(), m->GetPositionY(), m->GetPositionZ(),
                            m->GetOrientation());
                        return false;
                    }
        if (pilot.lastEvent != "outside an instance - waiting")
            Note(pilot, me, "outside an instance - waiting");
        pilot.phase = Phase::Idle;
        return false;
    }

    if ((pilot.safeCheckMs += step) >= 1000)
    {
        pilot.safeCheckMs = 0;
        // a room away too (2026-09-25: a respawned pack 150+ yd off walked into Geddon), and during a
        // fight as well (2026-11-05: a cleared Flame Imp pack - 5 min respawn - came back 25 yd from a
        // Core Hound fight; a healer stepping off a hound woke it, 11 dead)
        ExecuteRespawns(me, pilot, 300.0f);
        bool nearRoute = false;
        {
            std::list<Creature*> walkers;
            MaNGOS::AnyUnitInObjectRangeCheck check(me, 200.0f);
            MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(walkers, check);
            Cell::VisitGridObjects(me, searcher, 200.0f);
            for (Creature* w : walkers)
                if (!nearRoute && w->IsAlive() && !w->IsInCombat() && w->IsHostileTo(me))
                    ForEachRoutePoint(w, [&](float x, float y, float z)
                    {
                        if (std::fabs(z - me->GetPositionZ()) < 20.0f &&
                            me->GetDistance2d(x, y) < (w->IsWorldBoss() ? kBossWalkGap + 3.0f : 35.0f))
                            nearRoute = true;
                    });
        }
        if (!me->IsInCombat() && !nearRoute && IdleNeighbours(me, me, nullptr, 50.0f) == 0)
        {
            pilot.hasSafe = true;
            pilot.safeX = me->GetPositionX();
            pilot.safeY = me->GetPositionY();
            pilot.safeZ = me->GetPositionZ();
        }
    }

    // The pull runs through combat: the pack aggroes on the leader during Approach and
    // chases it back to the camp during Return.
    // A fight the raid is already in (a pack that came to us, Lava Spawns still up) comes first:
    // no new pull walks out of it (2026-09-24: the leader shot a Firelord while the raid was
    // still fighting Lava Spawns, and three more packs joined).
    if (pilot.phase == Phase::Approach || pilot.phase == Phase::Pull)
    {
        Creature* target = me->GetMap()->GetCreature(pilot.target);
        if (!(target && target->IsInCombat()))
            if (Group* group = me->GetGroup())
                for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
                    if (Player* m = itr->getSource())
                        if (m->IsInWorld() && m->IsAlive() && m->IsInMap(me) && m->IsInCombat() &&
                            (m->GetVictim() || !m->GetAttackers().empty()))
                        {
                            Note(pilot, me, "the raid is fighting - pull of %s on hold",
                                target ? target->GetName() : "?");
                            if (me->IsMoving())
                                me->StopMoving();
                            pilot.phase = Phase::Fight;
                            pilot.fightMs = 0;
                            ++pilot.fights;
                            pilot.target.Clear();
                            return false;
                        }
    }
    if (pilot.phase == Phase::Approach || pilot.phase == Phase::Pull || pilot.phase == Phase::Return)
        return DrivePull(ai, me, pilot);

    Readiness const ready = Assess(me);
    if (ready.inCombat || (me->IsInCombat() && (me->GetVictim() || !me->GetAttackers().empty())))
    {
        if (pilot.phase != Phase::Fight)
        {
            pilot.phase = Phase::Fight;
            pilot.fightMs = 0;
            ++pilot.fights;
            pilot.campX = me->GetPositionX();   // the fight's anchor: where it found us
            pilot.campY = me->GetPositionY();
            pilot.campZ = me->GetPositionZ();
            // A fight the leader did not pull: name who is fighting what.
            if (Group* group = me->GetGroup())
                for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
                    if (Player* m = itr->getSource())
                        if (m->IsInWorld() && m->IsAlive() && m->IsInCombat() &&
                            (m->GetVictim() || !m->GetAttackers().empty()))
                        {
                            Unit* v = m->GetVictim();
                            Unit* a = m->GetAttackerForHelper();
                            Pet* pet = m->GetPet();
                            Note(pilot, me, "fight %u started unpulled: %s in combat, victim %s, attacker %s, pet victim %s, %.0f yd from leader",
                                pilot.fights, m->GetName(), v ? v->GetName() : "-", a ? a->GetName() : "-",
                                pet && pet->GetVictim() ? pet->GetVictim()->GetName() : "-", m->GetDistance(me));
                            break;
                        }
        }
        pilot.fightMs += step;
        if (pilot.fightMs % 1000 < step)
            SuiRaidTelemetry::Sample(me);
        return false;   // the doctrine fights; the autopilot only drives between fights
    }

    if (pilot.phase == Phase::Fight)
    {
        EndFight(me, pilot, ready);
        if (pilot.paused)
            return false;
    }

    if (pilot.phase == Phase::Idle || pilot.phase == Phase::Rest)
    {
        MoveToSafe(me, pilot);
        if (Creature* walker = PatrolBossWalkNear(me, me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), kBossWalkGap))
            if (me->GetDistance(walker) < 120.0f && MoveToSafe(me, pilot))
            {
                if (pilot.lastEvent.find("on the walk of") == std::string::npos)
                    Note(pilot, me, "on the walk of %s (%.0f yd from it, he is %.0f yd away) - off it to the clear spot first",
                        walker->GetName(), RouteGap(walker, me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()),
                        me->GetDistance(walker));
                return false;
            }
        if (pilot.phase != Phase::Rest && WorldTimer::getMSTime() >= pilot.prepNextMs)
        {
            pilot.prepNextMs = WorldTimer::getMSTime() + 20000;
            Prepare(me);
            Regroup(me);   // members left on another map come back too
        }
        // [TACTICS] 2026-11-23 R4W17 MC: ~37 min a night went to resting every member to 80 % health / 70 % mana after
        // every pull. On a route the raid rests like people do. Gated by SuiTactic::HumanRest.
        bool restDone = (pilot.routeOn || pilot.orderPending) && SuiTactic::On(me, SuiTactic::HumanRest) ?
            HumanReady(me, ready) : ready.Ready();
        // [TACTICS-SCOPE-EXEMPT: pull readiness, every boss] judge ruling 33 (i), 2026-11-27 R5W1 Magmadar att. 2-4: pulled 4-7 s
        // after the recover with healers at 0-6 % mana and the potions on cooldown. After a recover the raid rests until every
        // mana user is at 80 % (the rest cap still applies), once.
        if (pilot.afterRecover)
        {
            uint32 dry = 0;
            if (Group* g = me->GetGroup())
                for (GroupReference* itr = g->GetFirstMember(); itr; itr = itr->next())
                    if (Player* m = itr->getSource())
                        if (m->IsInWorld() && m->IsInMap(me) && m->IsAlive() && UsesMana(m) && m->GetPowerPercent(POWER_MANA) < 80.0f)
                            ++dry;
            if (dry)
            {
                restDone = false;
                if (pilot.restMs % 10000 < step)
                    Note(pilot, me, "after the recover: %u mana user(s) under 80 %% - resting before the next pull", dry);
            }
            else if (restDone)
            {
                pilot.afterRecover = false;
                Note(pilot, me, "after the recover: every mana user at 80 %% or more - the raid may pull");
            }
            if (pilot.restMs >= kRestCapMs)
                pilot.afterRecover = false;
        }
        if (!restDone && pilot.restMs < kRestCapMs)
        {
            pilot.phase = Phase::Rest;
            pilot.restMs += step;
            if (pilot.restMs % 5000 < step)
                Regroup(me);
            return false;   // eat, drink, rebuff and gather under the ordinary AI
        }
        if (!restDone && pilot.lastEvent.compare(0, 16, "rest cap reached") != 0 &&
            pilot.lastEvent.compare(0, 16, "exploring toward") != 0)
            Note(pilot, me, "rest cap reached (dead %u, far %u, low %u, unsettled %u) - moving on",
                ready.dead, ready.far, ready.low, ready.unsettled);

        if (pilot.searchBackoffMs > step)
        {
            pilot.searchBackoffMs -= step;
            return false;
        }
        // R4W25 04:57: Majordomo's summon talk was done and the next pick walked the raid 254 yd to a stray Annihilator 10 s
        // later - Ragnaros rose to nobody, stood idle in the lava (no path) and was never fought in 34 min. While the summon
        // hold runs, the summon wait comes before any pick (it only ran when the pick found nothing).
        if (int32(pilot.gossipHoldUntilMs - WorldTimer::getMSTime()) > 0 && UseSummonGossip(me, pilot))
        {
            pilot.searchBackoffMs = 1500;
            return false;
        }
        Creature* next = nullptr;
        bool routedPick = false, directBoss = false, aWalkerPick = false;
        RouteStep routedStep;
        pilot.routed = false;
        {
            Creature* rt = nullptr;
            float wx = 0.0f, wy = 0.0f, wz = 0.0f;
            int r = RouteNext(me, pilot, rt, wx, wy, wz, routedStep);
            // [TACTICS] 2026-11-24 R4W22 12:27 (R56853 + R56852), R4W23 18:22 (R56865): lone patrols walked into routed fights and
            // wiped them. People kill a patrol when it comes into view: on a route, an idle lone patrol (no boss) within 80 yd of
            // the leader, clear of packs (35 yd) and with a clear walk to it, is pulled before the step. Gated by RouteRunner.
            if (r != 0 && pilot.routeOn && SuiTactic::On(me, SuiTactic::RouteRunner))
            {
                std::list<Creature*> near;
                MaNGOS::AnyUnitInObjectRangeCheck check(me, 80.0f);
                MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
                Cell::VisitGridObjects(me, searcher, 80.0f);
                Creature* patrol = nullptr;
                for (Creature* c : near)
                    if (c->IsAlive() && !c->IsInCombat() && !c->IsInEvadeMode() && c->IsHostileTo(me) && Patrols(c) &&
                        !BossOf(c) && c->GetCreatureInfo()->rank != CREATURE_ELITE_WORLDBOSS && !IsCleared(c) &&
                        std::fabs(c->GetPositionZ() - me->GetPositionZ()) < 20.0f &&
                        IdleNeighbours(me, c, c, 35.0f) == 0 &&
                        (!patrol || me->GetDistance(c) < me->GetDistance(patrol)))
                        patrol = c;
                if (patrol && PathClearTo(me, patrol->GetPositionX(), patrol->GetPositionY(), patrol->GetPositionZ(), patrol))
                {
                    Note(pilot, me, "route: %s (spawn %u) walks %.0f yd away, clear of packs - it is pulled first",
                        patrol->GetName(), patrol->GetDBTableGUIDLow(), me->GetDistance(patrol));
                    rt = patrol;
                    r = 1;
                    routedStep = RouteStep();
                    routedStep.id = "patrol";
                }
            }
            // [TACTICS] 2026-11-28 judge ruling 100 (A): a walker that blocked routed steps twice is the next pull, ahead of the step it
            // blocked (that step stays deferred and comes back after it). Gated by SuiTactic::WalkerFirstTag.
            if (pilot.walkerFirst && pilot.routeOn && SuiTactic::On(me, SuiTactic::RouteRunner))
            {
                Creature* wc = nullptr;
                float wpx = 0.0f, wpy = 0.0f, wpz = 0.0f;
                int const ws = SpawnState(me, pilot.walkerFirst, wc, wpx, wpy, wpz);
                if (ws == 0)
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER-A] %s: walker spawn %u is dead or gone - step %s comes back (ruling 100 A)",
                        me->GetName(), pilot.walkerFirst, pilot.walkerFirstFor.c_str());
                    pilot.walkerFirst = 0;
                }
                else if (ws == 1 && wc && SuiTactic::On(me, SuiTactic::WalkerFirstTag, wc))
                {
                    rt = wc;
                    r = 1;
                    routedStep = RouteStep();
                    routedStep.id = "A" + std::to_string(pilot.walkerFirst);
                    routedStep.hasSpot = true;   // waited for at its tag point, never followed (the plan sets the spot)
                    routedStep.sx = wc->GetPositionX();
                    routedStep.sy = wc->GetPositionY();
                    routedStep.sz = wc->GetPositionZ();
                    routedStep.note = "walker first (ruling 100 A)";
                    aWalkerPick = true;
                    // [TACTICS] 2026-11-29 judge ruling 144 (2) (W7 03:08:23 "NO TAG POINT ... camp (1073, -465): best (0, 0) of 0
                    // points"): the (A) pick plans from the walker's own route step camp (else the blocked step's), not where the
                    // leader stands. Gated by SuiTactic::RouteRunner.
                    LoadRoute();
                    auto const grt = gRoute.find(me->GetMapId());
                    if (grt != gRoute.end())
                    {
                        RouteStep const* own = nullptr;
                        for (auto const& st : grt->second)
                            if (st.hasCamp && std::find(st.spawns.begin(), st.spawns.end(), pilot.walkerFirst) != st.spawns.end())
                            {
                                own = &st;
                                break;
                            }
                        if (!own)
                            for (auto const& st : grt->second)
                                if (st.hasCamp && st.id == pilot.walkerFirstFor)
                                {
                                    own = &st;
                                    break;
                                }
                        if (own)
                        {
                            routedStep.hasCamp = true;
                            routedStep.cx = own->cx;
                            routedStep.cy = own->cy;
                            routedStep.cz = own->cz;
                        }
                    }
                }
            }
            // [TACTICS] 2026-11-29 judge ruling 129 (1): a pack that blocked a leader walk with no passing re-route is the next pull -
            // its own route step's data when it has one (the usual pull rules: camp, departure gate, restore), else the pack itself;
            // while it is skipped the pick waits for the skip (bounded). Gated by SuiTactic::WalkClearOfPacks.
            if (pilot.walkNext && (SuiTactic::On(me, SuiTactic::WalkClearOfPacks) || SuiTactic::On(me, SuiTactic::WalkDeferredPacks)))
            {
                Creature* bc = nullptr;
                float bx = 0.0f, by = 0.0f, bz = 0.0f;
                int const bstate = SpawnState(me, pilot.walkNext, bc, bx, by, bz);
                if (bstate == 0 || (bstate == 1 && (!bc || !bc->IsAlive())))
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK] %s: blocker spawn %u is dead or gone - the walks go on", me->GetName(), pilot.walkNext);
                    pilot.walkNext = 0;
                }
                else if (bstate == 1 && bc && !bc->IsInCombat())
                {
                    auto sk = pilot.skip.find(bc->GetObjectGuid());
                    uint32 const nowMs = WorldTimer::getMSTime();
                    if (sk != pilot.skip.end() && nowMs < sk->second)
                    {
                        if (nowMs - pilot.walkNextNoteMs >= 30000)
                        {
                            pilot.walkNextNoteMs = nowMs;
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK] %s: the next pull %s (spawn %u) is skipped for %u s more - the pick waits for it",
                                me->GetName(), bc->GetName(), pilot.walkNext, (sk->second - nowMs) / 1000);
                        }
                        pilot.searchBackoffMs = 3000;
                        return false;
                    }
                    RouteStep const* st = WalkStepOf(me, bc);
                    rt = bc;
                    r = 1;
                    if (st)
                        routedStep = *st;
                    else
                    {
                        routedStep = RouteStep();
                        routedStep.id = "W" + std::to_string(pilot.walkNext);
                        routedStep.spawns = { pilot.walkNext };
                    }
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALK] %s: %s (spawn %u) is the next pull - step %s%s",
                        me->GetName(), bc->GetName(), pilot.walkNext, routedStep.id.c_str(),
                        pilot.walkRestore.count(routedStep.id) ? " (the restore: hold, then pull at the 55 s cap)" : "");
                    pilot.walkNext = 0;
                }
            }
            if (r == 1)
            {
                next = rt;
                routedPick = true;
                // [TACTICS] 2026-11-24 R4W22 12:40 imp room: the walk to the routed imp pack passed another imp pack (25 imps,
                // 39/40). The planner's InTheWay check runs for routed picks too: the first pack the walk passes goes first
                // (the step stays and comes back). Gated by SuiTactic::RouteRunner.
                if (!Patrols(rt) && SuiTactic::On(me, SuiTactic::RouteRunner, rt))
                    if (Creature* first = InTheWay(me, pilot, rt))
                        if (first != rt && !Patrols(first))
                        {
                            Note(pilot, me, "route %s: %s (entry %u, spawn %u) stands on the walk to %s - it goes first",
                                routedStep.id.c_str(), first->GetName(), first->GetEntry(), first->GetDBTableGUIDLow(), rt->GetName());
                            next = first;
                            routedStep.hasCamp = false;   // camp worked out for the blocker (far-camp guard, idle check)
                        }
                pilot.hopBlocked = false;
            }
            else if (r == 4 && rt)
            {
                // [TACTICS] 2026-11-24 R4W20 03:40/03:50, R4W21 08:14: at Lucifron's planner step the free pick took hound pack
                // P56629 while he walked past it - he joined every time (3 att. 1 wipes). A "direct" boss step makes the boss
                // the target; the planner's lure and approach still run. Gated by SuiTactic::RouteRunner.
                if (SuiTactic::On(me, SuiTactic::RouteRunner, rt))
                    next = rt, directBoss = true;   // ruling 53 (3): PickNext no longer overrides it
            }
            else if (r == 2)
            {
                // the step's creature is out of loaded range, walking home or busy: go toward it, stop 60 yd short
                // (judge ruling 129 (1): that walk is checked too - WalkGuard, gated inside by SuiTactic::WalkClearOfPacks)
                if (me->GetDistance(wx, wy, wz) > 60.0f && !me->IsMoving())
                {
                    float gx = wx, gy = wy, gz = wz;
                    if (WalkGuard(me, pilot, nullptr, &routedStep.spawns, gx, gy, gz, "toward a step", true) >= 2)
                    {
                        pilot.searchBackoffMs = 1000;
                        return false;
                    }
                    me->GetMotionMaster()->MovePoint(0, gx, gy, gz, MOVE_PATHFINDING | MOVE_RUN_MODE);
                }
                else if (me->GetDistance(wx, wy, wz) <= 60.0f && me->IsMoving())
                    me->StopMoving();
                if (pilot.lastEvent.rfind("route: toward", 0) != 0)
                    Note(pilot, me, "route: toward step %s (%.0f yd)", routedStep.id.c_str(), me->GetDistance(wx, wy, wz));
                pilot.searchBackoffMs = 1000;
                return false;
            }
        }
        if (!routedPick && !directBoss)
            next = PickNext(me, pilot);
        if (next)
            pilot.offMeshTries = 0;
        if (!next && pilot.offMesh)
        {
            if (pilot.lastEvent != "no path from here - stepping back to the last clear spot")
                Note(pilot, me, "no path from here - stepping back to the last clear spot");
            // Setup move (owner-approved): the last clear spot, else a short hop, else the entrance.
            ++pilot.offMeshTries;
            if (pilot.hasSafe && pilot.offMeshTries <= 2)
                me->NearTeleportTo(pilot.safeX, pilot.safeY, pilot.safeZ, me->GetOrientation());
            else if (pilot.offMeshTries <= 5)
            {
                float const ang = pilot.offMeshTries * 1.3f;
                float x = me->GetPositionX() + 6.0f * std::cos(ang), y = me->GetPositionY() + 6.0f * std::sin(ang);
                float z = me->GetPositionZ();
                me->UpdateAllowedPositionZ(x, y, z);
                me->NearTeleportTo(x, y, z, me->GetOrientation());
            }
            else if (AreaTriggerTeleport const* entrance = sObjectMgr.GetMapEntranceTrigger(me->GetMapId()))
            {
                if (entrance->destination.mapId == me->GetMapId())
                    me->NearTeleportTo(entrance->destination.x, entrance->destination.y, entrance->destination.z,
                        entrance->destination.o);
                pilot.offMeshTries = 0;
            }
            pilot.searchBackoffMs = 3000;
            return false;
        }
        float ex = 0.0f, ey = 0.0f, ez = 0.0f;
        uint32 exploreEntry = 0, exploreGuid = 0;
        if (next)
            pilot.exploreStallMs = 0;
        if (!next && DrillIdle(me, pilot))
        {
            pilot.searchBackoffMs = 1500;
            return false;
        }
        if (!next && UseSummonGossip(me, pilot))
        {
            pilot.searchBackoffMs = 1500;
            return false;
        }
        if (!next && UseScriptedObjects(me, pilot))
        {
            pilot.searchBackoffMs = 1500;
            return false;
        }
        if (!next && ExploreTarget(me, pilot, ex, ey, ez, exploreEntry, exploreGuid))
        {
            CreatureInfo const* info = sObjectMgr.GetCreatureTemplate(exploreEntry);
            std::string const what = std::string("exploring toward ") + (info ? info->name : "?");
            if (pilot.lastEvent.compare(0, what.size(), what) != 0)
                Note(pilot, me, "%s (%.0f yd)", what.c_str(), me->GetDistance(ex, ey, ez));
            // Only far enough to bring it into view: stop 120 yd short and look again every second,
            // so the next pull is planned from outside its room (2026-09-24: walking all the way to
            // the spawn found a Lava Reaver at 44 yd, in the middle of Baron Geddon's room).
            // [TACTICS] 2026-11-28 R5W2 n2 08:40-08:43 (ruling request 53): with every pick refused the explore walked the raid to
            // (695,-747) beside Baron Geddon's loop and on "toward Baron Geddon". While he lives no explore toward a spawn within
            // 220 yd of his walk; the raid holds at the last clear spot (his own route step and its blockers run). GeddonDrag.
            if (Creature* ged = me->FindNearestCreature(12056, 900.0f, true))
                if (!ged->IsInCombat() && SuiTactic::On(me, SuiTactic::GeddonDrag, ged))
                {
                    float const eg = RouteGap(ged, ex, ey, ez);
                    if (eg < 220.0f)
                    {
                        uint32 const nowMs = WorldTimer::getMSTime();
                        if (nowMs - pilot.exploreHoldMs >= 30000)
                        {
                            pilot.exploreHoldMs = nowMs;
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: explore toward %s held - %.0f yd from Baron Geddon's walk while he lives (ruling 53)",
                                me->GetName(), info ? info->name : "?", eg);
                        }
                        if (!MoveToSafe(me, pilot) && me->IsMoving())
                            me->StopMoving();
                        pilot.searchBackoffMs = 3000;
                        return false;
                    }
                }
            float const d = me->GetDistance(ex, ey, ez);
            if (d > 125.0f)
            {
                PathInfo path(me);
                path.calculate(ex, ey, ez, false);
                PointsArray const& pts = path.getPath();
                float sx = ex, sy = ey, sz = ez;
                for (size_t k = 1; k < pts.size(); ++k)
                    if ((pts[k].x - ex) * (pts[k].x - ex) + (pts[k].y - ey) * (pts[k].y - ey) <= 120.0f * 120.0f)
                    {
                        sx = pts[k].x;
                        sy = pts[k].y;
                        sz = pts[k].z;
                        break;
                    }
                if (!me->IsMoving())
                    me->GetMotionMaster()->MovePoint(0, sx, sy, sz, MOVE_PATHFINDING);
            }
            else
            {
                if (me->IsMoving())
                    me->StopMoving();
                // In view and still nothing to pull there: that spawn is not what it looked like
                // on paper (an event creature, a friendly) - forget it for a while.
                if ((pilot.exploreStallMs += 1000) >= 15000)
                {
                    pilot.exploreSkip[exploreGuid] = WorldTimer::getMSTime() + 10 * 60 * 1000;
                    pilot.exploreStallMs = 0;
                }
            }
            pilot.searchBackoffMs = 1000;
            return false;
        }
        if (!next)
        {
            pilot.searchBackoffMs = kEmptySearchBackoffMs;
            if (pilot.lastEvent != "nothing left to pull in range")
                Note(pilot, me, "nothing left to pull in range");
            pilot.phase = Phase::Idle;
            pilot.restMs = 0;
            return false;
        }
        // [TACTICS-SCOPE-EXEMPT: pull readiness, every boss] judge ruling 39 (amends 33 (i)), 2026-11-27 R5W2 Onyxia: before a
        // world boss pull every mana user drinks to 95 % (the paladin tank was dry at +50 s against +110 s in W1); 120 s at most.
        if (next->IsWorldBoss() && !next->IsInCombat())
        {
            uint32 dry = 0;
            if (Group* g = me->GetGroup())
                for (GroupReference* itr = g->GetFirstMember(); itr; itr = itr->next())
                    if (Player* m = itr->getSource())
                        if (m->IsInWorld() && m->IsInMap(me) && m->IsAlive())
                        {
                            // judge ruling 40 (D): and no carried potion still on its cooldown (Major Mana 13444 / Major Healing 13446)
                            uint32 const potItem = UsesMana(m) && m->HasItemCount(13444, 1) ? 13444u : m->HasItemCount(13446, 1) ? 13446u : 0u;
                            ItemPrototype const* pot = potItem ? sObjectMgr.GetItemPrototype(potItem) : nullptr;
                            bool const potWaits = pot && pot->Spells[0].SpellId && !m->IsSpellReady(pot->Spells[0].SpellId, pot);
                            if ((UsesMana(m) && m->GetPowerPercent(POWER_MANA) < 95.0f) || potWaits)
                                ++dry;
                        }
            if (dry && pilot.topOffMs < 120000)
            {
                if (pilot.topOffMs % 10000 < 1500)
                    Note(pilot, me, "before %s: %u member(s) under 95 %% mana or with a potion on cooldown - the raid tops off first", next->GetName(), dry);
                pilot.topOffMs += 1500;
                pilot.searchBackoffMs = 1500;
                return false;
            }
            if (pilot.topOffMs)
                Note(pilot, me, "before %s: topped off (%u under 95 %%, waited %u s)", next->GetName(), dry, pilot.topOffMs / 1000);
        }
        // [TACTICS-SCOPE-EXEMPT: pick correctness, every area] judge ruling 88 (2): skips stick - R5W5 Onyxia 18:36 a skipped Warder was
        // re-picked at once as "stands in the way" (InTheWay ignores skips). No path commits a target whose skip has not ended.
        {
            auto sk = pilot.skip.find(next->GetObjectGuid());
            uint32 const nowMs = WorldTimer::getMSTime();
            if (sk != pilot.skip.end() && nowMs < sk->second)
            {
                uint32& noted = pilot.gateNotedMs[next->GetEntry() + 3000000u];
                if (!noted || nowMs - noted > 60000)
                {
                    noted = nowMs;
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %s (spawn %u) is skipped for %u s more - not re-picked (ruling 88)",
                        me->GetName(), next->GetName(), next->GetDBTableGUIDLow(), (sk->second - nowMs) / 1000);
                }
                pilot.searchBackoffMs = 3000;
                return false;
            }
        }
        // [TACTICS] 2026-11-28 judge rulings 77 (A) / 79: R5W3 Garr att. 1 and R5W4 17:28 (a Molten Destroyer fight grew onto
        // hound R56855's walk, 9 yd from Garr, and the hound brought Garr's group in). While Garr or the hound lives no pack whose
        // spot or camp is < 40 yd from the hound's walk or < 50 yd from Garr's loop is pulled. Gated by SuiTactic::GarrTanksAtCamp.
        if (me->GetMapId() == 409)
        {
            Creature* gc = nullptr;
            float gx = 0.0f, gy = 0.0f, gz = 0.0f;
            bool const garrUp = SpawnState(me, 56609, gc, gx, gy, gz) != 0;
            Creature* hc = nullptr;
            bool const houndUp = SpawnState(me, 56855, hc, gx, gy, gz) != 0;
            Creature* hc2 = nullptr;
            bool const hound2Up = SpawnState(me, 56857, hc2, gx, gy, gz) != 0;   // ruling 81: fight 54's hound counts too
            uint32 const ng = next->GetDBTableGUIDLow();
            bool const garrGroup = next->GetEntry() == 12057 || next->GetEntry() == 12099;
            bool const exempt = garrGroup || ng == 56855 || ng == 56857;
            // ruling 81: Garr only when nothing can reach his fight - both hounds dead and no other live hostile < 60 yd from his loop
            if (garrGroup && garrUp && SuiTactic::On(me, SuiTactic::GarrTanksAtCamp, next))
            {
                uint32 liveNear = 0;
                Creature* nearest = nullptr;
                if (WaypointPath const* gwp = sWaypointMgr.GetDefaultPath(12057, 56609))
                    if (!gwp->empty())
                    {
                        std::list<Creature*> rn;
                        MaNGOS::AnyUnitInObjectRangeCheck rcheck(next, 110.0f);
                        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> rsearch(rn, rcheck);
                        Cell::VisitGridObjects(next, rsearch, 110.0f);
                        for (Creature* c : rn)
                        {
                            if (!c->IsAlive() || c->GetEntry() == 12057 || c->GetEntry() == 12099 || !c->IsHostileTo(me) ||
                                c->GetCreatureType() == CREATURE_TYPE_CRITTER || c->GetCreatureInfo()->rank < 1)
                                continue;
                            float best = 1e9f;
                            for (auto const& node : *gwp)
                                best = std::min(best, std::hypot(node.second.x - c->GetPositionX(), node.second.y - c->GetPositionY()));
                            if (best < 60.0f)
                            {
                                ++liveNear;
                                nearest = c;
                            }
                        }
                    }
                if (houndUp || hound2Up || liveNear)
                {
                    uint32 const nowMs = WorldTimer::getMSTime();
                    uint32& noted = pilot.gateNotedMs[12057u + 2000000u];
                    if (!noted || nowMs - noted > 60000)
                    {
                        noted = nowMs;
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[GARR-ROOM] %s: Garr waits - hound R56855 %s, hound 56857 %s, %u other live hostile(s) < 60 yd from his loop%s%s (ruling 81)",
                            me->GetName(), houndUp ? "alive" : "dead", hound2Up ? "alive" : "dead", liveNear, nearest ? ", e.g. " : "",
                            nearest ? nearest->GetName() : "");
                    }
                    pilot.skip[next->GetObjectGuid()] = nowMs + 3 * 60 * 1000;
                    if (routedPick)
                    {
                        pilot.routeStepId = routedStep.id;
                        SkipRouted(me, pilot, "Garr waits for the hounds and his room (ruling 81)");
                    }
                    pilot.searchBackoffMs = 3000;
                    return false;
                }
            }
            pilot.houndWin = false;   // ruling 144 (4b): set below for a window pull
            if ((garrUp || houndUp || hound2Up) && !exempt && SuiTactic::On(me, SuiTactic::GarrTanksAtCamp, gc ? gc : next))
            {
                auto polyGap = [](WaypointPath const* wp, float x, float y) -> float
                {
                    float best = 1e9f;
                    if (!wp || wp->empty())
                        return best;
                    std::vector<std::pair<float, float>> w;
                    for (auto const& node : *wp)
                        w.push_back({node.second.x, node.second.y});
                    for (size_t i = 0; i + 1 < w.size(); ++i)
                    {
                        float const vx = w[i + 1].first - w[i].first, vy = w[i + 1].second - w[i].second;
                        float const l2 = std::max(0.01f, vx * vx + vy * vy);
                        float t = ((x - w[i].first) * vx + (y - w[i].second) * vy) / l2;
                        t = std::max(0.0f, std::min(1.0f, t));
                        best = std::min(best, std::hypot(w[i].first + vx * t - x, w[i].second + vy * t - y));
                    }
                    if (w.size() == 1)
                        best = std::hypot(w[0].first - x, w[0].second - y);
                    return best;
                };
                WaypointPath const* hw = sWaypointMgr.GetDefaultPath(11673, 56855);
                WaypointPath const* hw2 = sWaypointMgr.GetDefaultPath(11673, 56857);
                WaypointPath const* gw = sWaypointMgr.GetDefaultPath(12057, 56609);
                std::vector<std::pair<float, float>> pts = {{next->GetPositionX(), next->GetPositionY()}};
                if (routedPick && routedStep.hasCamp)
                    pts.push_back({routedStep.cx, routedStep.cy});
                float dh = 1e9f, dg = 1e9f;
                for (auto const& pt : pts)
                {
                    if (houndUp)
                        dh = std::min(dh, polyGap(hw, pt.first, pt.second));
                    if (hound2Up)
                        dh = std::min(dh, polyGap(hw2, pt.first, pt.second));
                    dg = std::min(dg, polyGap(gw, pt.first, pt.second));
                }
                bool barred = ((houndUp || hound2Up) && dh < 40.0f) || (garrUp && dg < 50.0f);
                // [TACTICS] 2026-11-29 judge ruling 144 (4b) / ruling 81 (b): s49, s50, s51 and s53 are pulled on a two-hound window -
                // barred only by the hounds' walks near the PACK, with the step's camp >= 40 yd from both live hounds' walks (and nothing
                // within 50 yd of Garr's loop): the window is checked at the shot. Gated by SuiTactic::GarrTanksAtCamp.
                if (barred && routedPick && routedStep.hasCamp && !(garrUp && dg < 50.0f) &&
                    (routedStep.id == "s49" || routedStep.id == "s50" || routedStep.id == "s51" || routedStep.id == "s53") &&
                    SuiTactic::On(me, SuiTactic::GarrTanksAtCamp, gc ? gc : next))
                {
                    float dhc = 1e9f;
                    if (houndUp)
                        dhc = std::min(dhc, polyGap(hw, routedStep.cx, routedStep.cy));
                    if (hound2Up)
                        dhc = std::min(dhc, polyGap(hw2, routedStep.cx, routedStep.cy));
                    uint32 const refused = pilot.houndWinRefusals[routedStep.id];
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[GARR-ROOM] %s: %s (spawn %u) step %s - pack %.0f yd from a hound walk, camp (%.0f, %.0f) %.0f yd from the hound walks, %.0f yd from Garr's loop: %s (ruling 81 (b), 144 (4b))",
                        me->GetName(), next->GetName(), ng, routedStep.id.c_str(), dh, routedStep.cx, routedStep.cy, dhc, dg,
                        refused >= 6 ? "six window refusals - stays deferred" : dhc >= 40.0f ? "the two-hound window" : "no legal camp - stays deferred");
                    if (dhc >= 40.0f && refused < 6)
                    {
                        barred = false;
                        pilot.houndWin = true;
                    }
                }
                if (barred)
                {
                    uint32 const nowMs = WorldTimer::getMSTime();
                    uint32& noted = pilot.gateNotedMs[next->GetEntry() + 1000000u];
                    if (!noted || nowMs - noted > 60000)
                    {
                        noted = nowMs;
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[GARR-ROOM] %s: %s (spawn %u) waits - %.0f yd from hound R56855's walk%s, %.0f yd from Garr's loop%s (ruling 77 A)",
                            me->GetName(), next->GetName(), ng, dh, houndUp ? "" : " (dead)", dg, garrUp ? "" : " (dead)");
                    }
                    pilot.skip[next->GetObjectGuid()] = nowMs + 3 * 60 * 1000;
                    if (routedPick)
                    {
                        pilot.routeStepId = routedStep.id;
                        SkipRouted(me, pilot, "a room fight near Garr's ring or the hound's walk (ruling 77 A)");
                    }
                    pilot.searchBackoffMs = 3000;
                    return false;
                }
            }
        }
        // [TACTICS] 2026-11-29 judge ruling 144 (4) / ruling 81 (Q1: fight 54 started on priest Ashbeard straggling 33 yd behind the
        // leader, into hound 56857's reach): in Garr's room (Garr or a hound alive, the leader within 130 yd of Garr's spawn) no move to
        // the next pull starts until every live member is within 15 yd of the leader - 45 s at most, then logged and the move goes.
        // Gated by SuiTactic::GarrTanksAtCamp.
        if (me->GetMapId() == 409 && !me->IsInCombat())
        {
            Creature* rgc = nullptr;
            Creature* rh1 = nullptr;
            Creature* rh2 = nullptr;
            float rgx = 0.0f, rgy = 0.0f, rgz = 0.0f, hx = 0.0f, hy = 0.0f, hz = 0.0f;
            bool const rGarr = SpawnState(me, 56609, rgc, rgx, rgy, rgz) != 0;
            bool const rH1 = SpawnState(me, 56855, rh1, hx, hy, hz) != 0;
            bool const rH2 = SpawnState(me, 56857, rh2, hx, hy, hz) != 0;
            if ((rGarr || rH1 || rH2) && (rgx != 0.0f || rgy != 0.0f) && me->GetDistance2d(rgx, rgy) <= 130.0f &&
                (rgc ? SuiTactic::On(me, SuiTactic::GarrTanksAtCamp, rgc) : SuiTactic::On(me, SuiTactic::GarrTanksAtCamp)))
            {
                uint32 out = 0;
                float far = 0.0f;
                Player* farM = nullptr;
                if (Group* rg = me->GetGroup())
                    for (GroupReference* itr = rg->GetFirstMember(); itr; itr = itr->next())
                        if (Player* m = itr->getSource())
                            if (m != me && m->IsAlive() && m->IsInMap(me))
                            {
                                float const d = me->GetDistance(m);
                                if (d > 15.0f)
                                {
                                    ++out;
                                    if (d > far)
                                    {
                                        far = d;
                                        farM = m;
                                    }
                                }
                            }
                uint32 const nowMs = WorldTimer::getMSTime();
                if (!out)
                {
                    if (pilot.roomRegroupSinceMs)
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[GARR-ROOM] %s: regroup done in %u s - every member within 15 yd, on to %s (spawn %u) (ruling 81, 144 (4))",
                            me->GetName(), (nowMs - pilot.roomRegroupSinceMs) / 1000, next->GetName(), next->GetDBTableGUIDLow());
                    pilot.roomRegroupSinceMs = 0;
                }
                else
                {
                    if (!pilot.roomRegroupSinceMs)
                        pilot.roomRegroupSinceMs = nowMs;
                    uint32 const held = nowMs - pilot.roomRegroupSinceMs;
                    if (held < 45000)
                    {
                        if (!pilot.roomRegroupLogMs || nowMs - pilot.roomRegroupLogMs >= 5000)
                        {
                            pilot.roomRegroupLogMs = nowMs;
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[GARR-ROOM] %s: regroup - %u member(s) beyond 15 yd, farthest %s %.0f yd, held %u s before %s (spawn %u) (ruling 81, 144 (4))",
                                me->GetName(), out, farM ? farM->GetName() : "-", far, held / 1000, next->GetName(), next->GetDBTableGUIDLow());
                        }
                        if (me->IsMoving())
                            me->StopMoving();
                        pilot.phase = Phase::Idle;
                        pilot.target.Clear();
                        pilot.planned = false;
                        pilot.searchBackoffMs = 1000;
                        return false;
                    }
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[GARR-ROOM] %s: regroup CAP 45 s - %u member(s) still beyond 15 yd, farthest %s %.0f yd - the move goes (ruling 81, 144 (4))",
                        me->GetName(), out, farM ? farM->GetName() : "-", far);
                    pilot.roomRegroupSinceMs = 0;
                }
            }
        }
        // [TACTICS] 2026-11-29 judge ruling 144 (2) (W7 03:05-03:08: s19's Surger was planned from the leader at the entrance
        // (1073,-465), 445 yd off - "NO TAG POINT ... best (0, 0) of 0 points"): a walker step is planned from its route camp; a
        // leader more than 150 yd from it walks there first, and the step is picked again from there. Gated by SuiTactic::RouteRunner.
        if (routedPick && routedStep.hasCamp && Patrols(next) && SuiTactic::On(me, SuiTactic::RouteRunner))
        {
            float wcz = routedStep.cz;
            if (wcz < -99999.0f)
            {
                wcz = next->GetPositionZ() + 5.0f;
                float wx = routedStep.cx, wy = routedStep.cy;
                me->UpdateAllowedPositionZ(wx, wy, wcz);
            }
            float const toStepCamp = me->GetDistance(routedStep.cx, routedStep.cy, wcz);
            if (toStepCamp > 150.0f)
            {
                uint32 const nowMs = WorldTimer::getMSTime();
                if (!pilot.walkCampNoteMs || nowMs - pilot.walkCampNoteMs >= 15000)
                {
                    pilot.walkCampNoteMs = nowMs;
                    Note(pilot, me, "route %s: walker step - %s (spawn %u) is planned from the step's camp (%.0f, %.0f), %.0f yd off: walking there first (ruling 144 (2))",
                        routedStep.id.c_str(), next->GetName(), next->GetDBTableGUIDLow(), routedStep.cx, routedStep.cy, toStepCamp);
                }
                if (!me->IsMoving())
                    me->GetMotionMaster()->MovePoint(0, routedStep.cx, routedStep.cy, wcz, MOVE_PATHFINDING | MOVE_RUN_MODE);
                pilot.phase = Phase::Idle;
                pilot.target.Clear();
                pilot.planned = false;
                pilot.searchBackoffMs = 3000;
                return false;
            }
        }
        pilot.topOffMs = 0;
        pilot.garrWall = false;
        pilot.garrHoldMs = 0;
        pilot.target = next->GetObjectGuid();
        pilot.targetEntry = next->GetEntry();
        pilot.timedWaitMs = 0;
        pilot.timedClearTicks = 0;
        pilot.lured = false;
        pilot.passedFrom.Clear();
        pilot.passHops = 0;
        pilot.phase = Phase::Approach;
        pilot.planned = false;
        pilot.ambushTarget.Clear();
        pilot.crowdHops = 0;
        pilot.crowdWaitMs = 0;
        pilot.approachMs = 0;
        pilot.stuckMs = 0;
        pilot.moveCooldownMs = 0;
        pilot.bestDist = me->GetDistance(next);
        pilot.campX = me->GetPositionX();
        pilot.campY = me->GetPositionY();
        pilot.campZ = me->GetPositionZ();
        Prepare(me);
        Note(pilot, me, "next: %s (entry %u, guid %u) at %.0f yd", next->GetName(),
            next->GetEntry(), next->GetGUIDLow(), pilot.bestDist);
        if (routedPick)
        {
            pilot.routed = true;
            pilot.routeStepId = routedStep.id;
            pilot.routeSpot = routedStep.hasSpot;
            pilot.routeHoldMs = 0;
            pilot.departWaiting = false;   // judge ruling 104 (a): the clear streak is per pick, the hold per step
            pilot.departClearMs = 0;
            pilot.routeCampChecked = false;
            // [TACTICS] 2026-11-27 judge ruling 28: Lava pack P91261 (spawns 91261-91264) sits inside Baron Geddon's loop - it
            // is pulled alone in his lap window and kited to the step's far camp (route data). Gated by SuiTactic::P91261Kite.
            pilot.kite = next->GetDBTableGUIDLow() >= 91261 && next->GetDBTableGUIDLow() <= 91264 &&
                SuiTactic::On(me, SuiTactic::P91261Kite, next);
            pilot.kitePhase = 0;
            pilot.kiteLastGd = 0.0f;
            pilot.kiteMs = 0;
            pilot.kiteLogMs = 0;
            pilot.planned = true;
            pilot.planFresh = false;
            pilot.timedBy.Clear();
            pilot.hasRear = false;
            if (routedStep.hasCamp)
            {
                pilot.campX = routedStep.cx;
                pilot.campY = routedStep.cy;
                pilot.campZ = routedStep.cz;
                if (routedStep.cz < -99999.0f)
                {
                    pilot.campZ = next->GetPositionZ() + 5.0f;
                    me->UpdateAllowedPositionZ(pilot.campX, pilot.campY, pilot.campZ);
                }
            }
            // A camp far from its pack is a long pull back past whatever stands between (R4W19 00:08: camp 175 yd from the
            // Molten Giant, the leader died on the way back). Past 70 yd the raid's own spot is the camp when it is within 70 yd,
            // else a spot 45 yd from the pack on the raid's side.
            // R4W20 03:03: the guard below put a walker step's camp 8 yd from Firelord pair P56786 (a Lava Spawn runaway). A walker
            // is waited for where the raid already stands (the last fight's spot); any camp with an idle hostile within 35 yd is
            // replaced by the raid's own spot.
            // [TACTICS] 2026-11-28 R5W2 drill 09:50 (judge ruling 58): s54e's wait camp (720,-712) was replaced by a spot 45 yd from
            // P91261 - (680,-767), ~26 yd off Baron Geddon's walk. The windowed Geddon steps (P91261, P91277, Annihilator 56735) keep
            // their wait camp; their pull spot and fight camp come from the window. Gated by SuiTactic::GeddonDrag.
            uint32 const wg = next->GetDBTableGUIDLow();
            bool geddonWindowStep = false;
            // (09:58: Baron Geddon is not loaded from the entrance - his spawn state decides, the step ids are his route data)
            if (next->GetMapId() == 409 && ((wg >= 91261 && wg <= 91264) || (wg >= 91277 && wg <= 91279) || wg == 56735) &&
                (routedStep.id == "s54b" || routedStep.id == "s54c" || routedStep.id == "s54e"))
            {
                Creature* gc = nullptr;
                float gx = 0.0f, gy = 0.0f, gz = 0.0f;
                geddonWindowStep = SpawnState(me, 56655, gc, gx, gy, gz) != 0 && SuiTactic::On(me, SuiTactic::RouteRunner);
            }
            if (geddonWindowStep)
                ;
            // [TACTICS] 2026-11-29 judge ruling 144 (2): a walker step keeps its route camp (the leader is within 150 yd of it, above);
            // the idle-hostile/boss-walk guard below still replaces a bad one. Gated by SuiTactic::RouteRunner.
            else if (Patrols(next) && routedStep.hasCamp && SuiTactic::On(me, SuiTactic::RouteRunner))
                ;
            else if (Patrols(next))
            {
                pilot.campX = me->GetPositionX(); pilot.campY = me->GetPositionY(); pilot.campZ = me->GetPositionZ();
            }
            else if (!pilot.kite && next->GetDistance(pilot.campX, pilot.campY, pilot.campZ) > 70.0f)
            {
                if (me->GetDistance(next) <= 70.0f)
                {
                    pilot.campX = me->GetPositionX(); pilot.campY = me->GetPositionY(); pilot.campZ = me->GetPositionZ();
                }
                else
                {
                    float const d = std::max(1.0f, me->GetDistance2d(next));
                    pilot.campX = next->GetPositionX() + (me->GetPositionX() - next->GetPositionX()) / d * 45.0f;
                    pilot.campY = next->GetPositionY() + (me->GetPositionY() - next->GetPositionY()) / d * 45.0f;
                    pilot.campZ = next->GetPositionZ() + 5.0f;
                    me->UpdateAllowedPositionZ(pilot.campX, pilot.campY, pilot.campZ);
                }
            }
            // [TACTICS] 2026-11-25 R4W29 21:45: the s56 camp (685,-736) met the 50 yd gap at its centre, Baron Geddon aggroed from his walk
            // onto healer Shiftftw at the camp edge (Bubbleguy 6 yd) - 40/40; the fast recover revived the raid on the same spot, hit
            // again 14 s later. Camps and recover spots keep kCampBossWalkGap (gap + 25 yd of spread). Gated by SuiTactic::RouteRunner.
            // R4W28 17:18: P91261's camp (670,-757) lay on Baron Geddon's walk - the pull waited until he was 100 yd off and he
            // still walked back into the fight. A camp on a patrolling boss's walk is replaced like one beside an idle pack.
            if (!geddonWindowStep && IdleNearPoint(me, pilot.campX, pilot.campY, pilot.campZ, 35.0f, next) > 0 ||
                PatrolBossWalkNear(me, pilot.campX, pilot.campY, pilot.campZ, SuiTactic::On(me, SuiTactic::RouteRunner) ? kCampBossWalkGap : kBossWalkGap))
            {
                // R4W22 12:26: the fallback to the raid's own spot made a 108 yd pull back past two patrols (40/40) - a clear
                // spot 40-100 yd from the pack on the walk to it comes first.
                float cx, cy, cz;
                if (SafeCampOnPath(me, next, cx, cy, cz))
                {
                    Note(pilot, me, "route %s: the camp (%.0f, %.0f) has an idle hostile or a boss walk near - camp at (%.0f, %.0f) on the walk, %.0f yd from it",
                        routedStep.id.c_str(), pilot.campX, pilot.campY, cx, cy, next->GetDistance(cx, cy, cz));
                    pilot.campX = cx; pilot.campY = cy; pilot.campZ = cz;
                }
                else
                {
                    Note(pilot, me, "route %s: the camp (%.0f, %.0f) has an idle hostile or a boss walk near - the raid stays where it stands",
                        routedStep.id.c_str(), pilot.campX, pilot.campY);
                    pilot.campX = me->GetPositionX(); pilot.campY = me->GetPositionY(); pilot.campZ = me->GetPositionZ();
                }
            }
            {
                float gap = 0.0f;
                Creature* wb = NearestBossWalk(me, pilot.campX, pilot.campY, pilot.campZ, gap);
                Note(pilot, me, "route %s: camp (%.0f, %.0f) %.0f yd from the walk of %s (checked %.0f yd off)", routedStep.id.c_str(),
                    pilot.campX, pilot.campY, wb ? gap : -1.0f, wb ? wb->GetName() : "no loaded patrolling boss",
                    me->GetDistance(pilot.campX, pilot.campY, pilot.campZ));
            }
            pilot.pullX = routedStep.hasSpot ? routedStep.sx : next->GetPositionX();
            pilot.pullY = routedStep.hasSpot ? routedStep.sy : next->GetPositionY();
            pilot.pullZ = routedStep.hasSpot ? routedStep.sz : next->GetPositionZ();
            pilot.walkerTag = false;
            pilot.walkerGo = false;
            // [TACTICS] 2026-11-28 judge ruling 100 (A): the walker's tag point - where, at the tag and through its run to the camp,
            // every idle pack member stays >= 25.6 yd from it and every other creature >= reach+7 from the puller. No legal point: the
            // best one and its worst body are logged and the step stays deferred. Gated by SuiTactic::WalkerFirstTag.
            if (aWalkerPick && SuiTactic::On(me, SuiTactic::WalkerFirstTag, next))
            {
                WalkerTagPlan const plan = PlanWalkerTag(me, next, pilot.campX, pilot.campY, pilot.campZ);
                Creature* by = plan.chk.by;
                if (!plan.legal)
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER-A] %s: NO TAG POINT - %s (spawn %u), camp (%.0f, %.0f): best (%.0f, %.0f) of %u points, clearance %.1f yd - worst body %s (spawn %u) %.1f yd (%s); step %s stays deferred (ruling 100 A)",
                        me->GetName(), next->GetName(), next->GetDBTableGUIDLow(), pilot.campX, pilot.campY, plan.qx, plan.qy, plan.points,
                        plan.points ? plan.chk.margin : -999.0f, by ? by->GetName() : "-", by ? by->GetDBTableGUIDLow() : 0, plan.chk.byDist,
                        plan.chk.why, pilot.walkerFirstFor.c_str());
                    pilot.walkerFirst = 0;
                    pilot.noTagWalkers.insert(next->GetDBTableGUIDLow());   // ruling 105 (1): its steps fall back to the restore
                    pilot.skip[next->GetObjectGuid()] = WorldTimer::getMSTime() + 3 * 60 * 1000;
                    pilot.routed = false;
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    return false;
                }
                pilot.walkerTag = true;
                pilot.walkerLaps = 0;
                pilot.ambushWaitLogged = false;   // judge ruling 136
                pilot.ambushWall = false;
                pilot.ambushHavePrev = false;
                pilot.ambushRun = false;
                pilot.ambushStandMs = 0;
                pilot.ambushFiredMs = 0;
                pilot.ambushLogMs = 0;
                pilot.ambushTravel = 0.0f;   // ruling 144 (3)
                pilot.ambushLapsLogged = 0;
                pilot.walkerHeldLap = false;
                pilot.walkerSpotMs = 0;
                pilot.walkerLogMs = 0;
                pilot.ambushTarget = next->GetObjectGuid();
                pilot.ambushX = plan.qx; pilot.ambushY = plan.qy; pilot.ambushZ = plan.qz;
                pilot.ambushWaitMs = 0;
                pilot.pullX = plan.sx; pilot.pullY = plan.sy; pilot.pullZ = plan.sz;
                pilot.lured = false;
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[WALKER-A] %s: PLAN %s (spawn %u) before step %s: tag (%.0f, %.0f), shot spot (%.0f, %.0f), camp (%.0f, %.0f); clearance %.1f yd - worst %s (spawn %u) %.1f yd (%s) (ruling 100 A)",
                    me->GetName(), next->GetName(), next->GetDBTableGUIDLow(), pilot.walkerFirstFor.c_str(), plan.qx, plan.qy, plan.sx, plan.sy,
                    pilot.campX, pilot.campY, plan.chk.margin, by ? by->GetName() : "-", by ? by->GetDBTableGUIDLow() : 0, plan.chk.byDist, plan.chk.why);
            }
            // [TACTICS] 2026-11-28 judge rulings 104 (c) / 105 (3): an MC routed step with no spot gets a computed one, never the pack
            // itself - camp line, group reach+3 .. 29 yd, reach+7 from every other live creature (route order, live); sight at the shot.
            // No passing spot: the step is deferred (60 s) with the worst body logged. Onyxia keeps her own pull.
            // Gated by SuiTactic::ComputedRouteSpot.
            if (!aWalkerPick && !routedStep.hasSpot && !Patrols(next) && !pilot.kite && !geddonWindowStep &&
                SuiTactic::On(me, SuiTactic::RouteRunner) && SuiTactic::On(me, SuiTactic::ComputedRouteSpot))
            {
                float sx = 0.0f, sy = 0.0f, sz = 0.0f, wm = 0.0f;
                Creature* wb = nullptr;
                char const* why = "";
                if (ComputedPullSpot(me, next, pilot.campX, pilot.campY, sx, sy, sz, wb, wm, why))
                {
                    pilot.pullX = sx; pilot.pullY = sy; pilot.pullZ = sz;
                    pilot.routeSpot = true;   // the spot stays (not the creature's position, ruling 104 c)
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PULL] %s: step %s computed spot (%.1f, %.1f) %.1f yd from %s (spawn %u) on the camp line (ruling 104 c)",
                        me->GetName(), routedStep.id.c_str(), sx, sy, std::hypot(sx - next->GetPositionX(), sy - next->GetPositionY()), next->GetName(),
                        next->GetDBTableGUIDLow());
                }
                else
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[PULL] %s: step %s has no computed spot for %s (spawn %u) on the camp line from (%.0f, %.0f) - worst %s (spawn %u), %.1f yd short (%s); deferred (ruling 104 c)",
                        me->GetName(), routedStep.id.c_str(), next->GetName(), next->GetDBTableGUIDLow(), pilot.campX, pilot.campY,
                        wb ? wb->GetName() : "-", wb ? wb->GetDBTableGUIDLow() : 0, wm > -1e8f ? -wm : 99.0f, why);
                    DeferRouted(me, pilot, "no computed pull spot (ruling 104 c)");
                    pilot.phase = Phase::Idle;
                    pilot.target.Clear();
                    pilot.planned = false;
                    return false;
                }
            }
            pilot.planTX = next->GetPositionX();
            pilot.planTY = next->GetPositionY();
            pilot.bestDist = me->GetDistance(pilot.campX, pilot.campY, pilot.campZ);
            Note(pilot, me, "route %s: %s (spawn %u) - camp (%.0f, %.0f) %.0f yd from it%s%s", routedStep.id.c_str(), next->GetName(),
                next->GetDBTableGUIDLow(), pilot.campX, pilot.campY, next->GetDistance(pilot.campX, pilot.campY, pilot.campZ),
                routedStep.note.empty() ? "" : " - ", routedStep.note.c_str());
        }
    }

    return pilot.phase == Phase::Approach ? DrivePull(ai, me, pilot) : false;
}

std::string SuiAutopilot::Status()
{
    std::lock_guard<std::recursive_mutex> guard(gLock);
    if (gPilots.empty())
        return "autopilot: off";
    std::ostringstream out;
    for (auto const& pair : gPilots)
    {
        Pilot const& p = pair.second;
        Player* leader = Find(pair.first);
        Readiness const r = leader ? Assess(leader) : Readiness();
        out << "autopilot leader " << (leader ? leader->GetName() : "(offline)")
            << " members=" << r.members << " dead=" << r.dead << " far=" << r.far << " low=" << r.low
            << (p.paused ? " PAUSED" : "") << " phase=" << int(p.phase) << " pulls=" << p.pulls
            << " fights=" << p.fights << " skipped=" << p.skip.size() << (p.review ? " review" : "")
            << " last: " << p.lastEvent << "\n";
    }
    return out.str();
}

// .autopilot on <leader> | off [leader] | pause <leader> | resume <leader> | status
// [TACTICS-SCOPE-EXEMPT: loot bookkeeping, no tactic] judge ruling 14 (2026-11-27): roll-won items of the current kill, by guid
// (Group::CountTheRoll), for the loot council - it hands out only these, once, and never anything bound earlier.
static std::mutex gFreshLootLock;
static std::set<ObjectGuid> gFreshLoot;
void SuiCouncilFreshLoot(Player* winner, Item* item, char const* how)
{
    if (!winner || !item)
        return;
    {
        std::lock_guard<std::mutex> guard(gFreshLootLock);
        gFreshLoot.insert(item->GetObjectGuid());
    }
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[LOOTROLL] %s wins %u %s (guid %u) by %s", winner->GetName(), item->GetEntry(),
        item->GetProto() ? item->GetProto()->Name1 : "?", item->GetGUIDLow(), how);
}

bool ChatHandler::HandleAutopilotCommand(char* args)
{
    char* verb = ExtractLiteralArg(&args);
    std::string const action = verb ? verb : "status";
    if (action == "status")
    {
        std::string const status = SuiAutopilot::Status();
        std::istringstream lines(status);
        std::string line;
        while (std::getline(lines, line))
            SendSysMessage(line.c_str());
        return true;
    }
    if (action == "why")
    {
        char* botName = ExtractLiteralArg(&args);
        uint32 spellId = 0;
        Player* bot = botName ? sObjectMgr.GetPlayer(botName) : nullptr;
        AiBotAI* ai = bot ? dynamic_cast<AiBotAI*>(bot->AI()) : nullptr;
        if (!ai || !ExtractUInt32(&args, spellId))
        {
            SendSysMessage("usage: .autopilot why <bot> <first-rank spell id>");
            SetSentErrorMessage(true);
            return false;
        }
        SpellEntry const* spell = ai->GetHighestKnownRank(spellId);
        Unit* target = bot->GetVictim();
        std::ostringstream out;
        out << bot->GetName() << " spell " << spellId << " -> "
            << (spell ? std::to_string(spell->Id) : std::string("NOT KNOWN"))
            << " victim " << (target ? target->GetName() : "(none)");
        if (spell && target)
        {
            uint32 const cost = Spell::CalculatePowerCost(spell, bot);
            out << " | ready=" << bot->IsSpellReady(spell->Id) << " gcd=" << bot->HasGCD(spell)
                << " targetAuraState=" << spell->TargetAuraState << ":" << (spell->TargetAuraState ? target->HasAuraState(AuraState(spell->TargetAuraState)) : 1)
                << " casterAuraState=" << spell->CasterAuraState << ":" << (spell->CasterAuraState ? bot->HasAuraState(AuraState(spell->CasterAuraState)) : 1)
                << " power=" << bot->GetPower(Powers(spell->powerType)) << "/" << cost
                << " immune=" << target->IsImmuneToSpell(spell, false)
                << " form=" << uint32(spell->GetErrorAtShapeshiftedCast(bot->GetShapeshiftForm()))
                << " range=" << spell->rangeIndex << " meleeReach=" << bot->CanReachWithMeleeSpellAttack(target)
                << " dist=" << bot->GetDistance(target) << " combatDist=" << bot->GetCombatDistance(target)
                << " facing=" << bot->IsFacingTarget(target)
                << " canTry=" << ai->CanTryToCastSpell(target, spell);
        }
        SendSysMessage(out.str().c_str());
        return true;
    }
    if (action == "off" && !*args)
    {
        SuiAutopilot::DisableAll();
        SendSysMessage("autopilot: all off");
        return true;
    }
    char* name = ExtractLiteralArg(&args);
    Player* leader = name ? sObjectMgr.GetPlayer(name) : nullptr;
    if (!leader)
    {
        SendSysMessage("usage: .autopilot on|off|pause|resume <leader name> | status");
        SetSentErrorMessage(true);
        return false;
    }
    if (action == "on")
    {
        std::string reply;
        bool const ok = SuiAutopilot::Enable(leader, reply);
        SendSysMessage(reply.c_str());
        if (!ok)
            SetSentErrorMessage(true);
        return ok;
    }
    // A new lockout for the group (what the weekly reset does): everyone outside first.
    if (action == "newlockout")
    {
        uint32 mapId = 0;
        Group* group = leader->GetGroup();
        if (!ExtractUInt32(&args, mapId) || !group || !sMapStorage.LookupEntry<MapEntry>(mapId))
        {
            SendSysMessage("usage: .autopilot newlockout <leader> <map id> (leader in a group, everyone outside)");
            SetSentErrorMessage(true);
            return false;
        }
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
            if (Player* m = itr->getSource())
                if (m->GetMapId() == mapId)
                {
                    PSendSysMessage("%s is still inside map %u - move everyone out first", m->GetName(), mapId);
                    SetSentErrorMessage(true);
                    return false;
                }
        uint32 unbound = 0;
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
            if (Player* m = itr->getSource())
                if (m->GetBoundInstance(mapId))
                {
                    m->UnbindInstance(mapId);
                    ++unbound;
                }
        group->UnbindInstance(mapId);
        {
            // the deferrals of the old lockout go with it
            std::lock_guard<std::recursive_mutex> guard(gLock);
            std::vector<std::string> rows;
            {
                std::ifstream in(DeferredPath());
                std::string line;
                while (std::getline(in, line))
                    if (line.compare(0, std::to_string(mapId).size() + 1, std::to_string(mapId) + " ") != 0)
                        rows.push_back(line);
            }
            std::ofstream out(DeferredPath(), std::ios::trunc);
            for (std::string const& row : rows)
                out << row << '\n';
            std::ofstream(DeferredPath() + ".entries", std::ios::trunc);
        }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: new lockout on map %u (%u member bind(s) and the group bind dropped)",
            leader->GetName(), mapId, unbound);
        PSendSysMessage("new lockout on map %u: %u member bind(s) and the group bind dropped", mapId, unbound);
        return true;
    }
    // Setup between pulls: equip items on a member by id, replacing what each slot holds - a new raid
    // member needs gear before its first pull and bots read no mail (2026-11-09, the off-tank warrior).
    if (action == "equip")
    {
        uint32 itemId = 0, equipped = 0;
        uint32 filled = 0; // slots this call already equipped: a second ring or trinket takes the paired slot
        while (ExtractUInt32(&args, itemId))
        {
            ItemPrototype const* proto = sObjectMgr.GetItemPrototype(itemId);
            uint8 slot = proto ? leader->FindEquipSlot(proto, NULL_SLOT, true) : uint8(NULL_SLOT);
            if ((slot == EQUIPMENT_SLOT_FINGER1 || slot == EQUIPMENT_SLOT_TRINKET1) && (filled & (1u << slot)))
                ++slot;
            if (slot == NULL_SLOT)
            {
                PSendSysMessage("%u: no equipment slot", itemId);
                continue;
            }
            // What the slot held goes to the bags (2026-11-12: fire resistance pieces for Ragnaros over loot earned in
            // the run - "wear" puts it back). Never destroyed (2026-11-13: full bags had silently destroyed three earned
            // pieces): with no bag room the slot keeps its piece and this item is refused.
            auto stash = [&](uint8 equipSlot) -> bool
            {
                Item* old = leader->GetItemByPos(INVENTORY_SLOT_BAG_0, equipSlot);
                if (!old)
                    return true;
                ItemPosCountVec bagDest;
                if (leader->CanStoreItem(NULL_BAG, NULL_SLOT, bagDest, old, false) == EQUIP_ERR_OK && !bagDest.empty())
                    leader->SwapItem(old->GetPos(), bagDest[0].pos);
                return !leader->GetItemByPos(INVENTORY_SLOT_BAG_0, equipSlot);
            };
            if (!stash(slot) || (proto->InventoryType == INVTYPE_2HWEAPON && !stash(EQUIPMENT_SLOT_OFFHAND)))
            {
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %u refused - no bag room for the worn piece (kept)",
                    leader->GetName(), itemId);
                PSendSysMessage("%u: refused - no bag room for the piece it would replace (kept worn)", itemId);
                continue;
            }
            filled |= 1u << slot;
            uint16 dest = 0;
            InventoryResult const result = leader->CanEquipNewItem(slot, dest, itemId, false);
            if (result != EQUIP_ERR_OK || !leader->EquipNewItem(dest, itemId, true))
            {
                PSendSysMessage("%u: cannot equip (result %u)", itemId, uint32(result));
                continue;
            }
            ++equipped;
        }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %u item(s) equipped (setup)", leader->GetName(), equipped);
        PSendSysMessage("%s: %u item(s) equipped", leader->GetName(), equipped);
        return true;
    }
    // Setup between pulls: put carried items (bags) back on by id, the worn piece going to the bags in their place - the
    // way back from "equip" (2026-11-12, fire resistance pieces worn for Ragnaros only).
    if (action == "wear")
    {
        uint32 itemId = 0, worn = 0, filled = 0;
        while (ExtractUInt32(&args, itemId))
        {
            Item* carried = nullptr;
            for (uint8 i = INVENTORY_SLOT_ITEM_START; i < INVENTORY_SLOT_ITEM_END && !carried; ++i)
                if (Item* it = leader->GetItemByPos(INVENTORY_SLOT_BAG_0, i))
                    if (it->GetEntry() == itemId)
                        carried = it;
            for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END && !carried; ++b)
                if (Bag* bag = dynamic_cast<Bag*>(leader->GetItemByPos(INVENTORY_SLOT_BAG_0, b)))
                    for (uint32 j = 0; j < bag->GetBagSize() && !carried; ++j)
                        if (Item* it = bag->GetItemByPos(uint8(j)))
                            if (it->GetEntry() == itemId)
                                carried = it;
            uint8 slot = carried ? leader->FindEquipSlot(carried->GetProto(), NULL_SLOT, true) : uint8(NULL_SLOT);
            if ((slot == EQUIPMENT_SLOT_FINGER1 || slot == EQUIPMENT_SLOT_TRINKET1) && (filled & (1u << slot)))
                ++slot;
            if (slot == NULL_SLOT)
            {
                PSendSysMessage("%u: %s", itemId, carried ? "no equipment slot" : "not carried");
                continue;
            }
            filled |= 1u << slot;
            leader->SwapItem(carried->GetPos(), uint16(INVENTORY_SLOT_BAG_0) << 8 | slot);
            Item* now = leader->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (now && now->GetEntry() == itemId)
                ++worn;
            else
                PSendSysMessage("%u: swap refused", itemId);
        }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %u item(s) worn from the bags (setup)", leader->GetName(), worn);
        PSendSysMessage("%s: %u item(s) worn", leader->GetName(), worn);
        return true;
    }
    // A boss chest is opened by a member: bots loot only corpses, so the Cache of the Firelord (a chest the
    // instance spawns when Majordomo yields) was never opened (2026-11-09). Same steps as Player::SendLoot's
    // chest branch; the items go to the member's bags, to be handed out with "give".
    if (action == "loot")
    {
        // the nearest chest spawn with a loot table on this map (grids away from the raid are not loaded)
        uint32 chestGuid = 0, chestEntry = 0;
        float cx = 0, cy = 0, cz = 0, best = 600.0f;
        auto chestWorker = [&](GameObjectDataPair const& pair) -> bool
        {
            GameObjectData const& data = pair.second;
            if (data.position.mapId != leader->GetMapId())
                return false;
            GameObjectInfo const* info = sObjectMgr.GetGameObjectTemplate(data.id);
            if (!info || info->type != GAMEOBJECT_TYPE_CHEST || !info->GetLootId())
                return false;
            float const d = leader->GetDistance(data.position.x, data.position.y, data.position.z);
            if (d < best)
            {
                best = d;
                chestGuid = pair.first;
                chestEntry = data.id;
                cx = data.position.x;
                cy = data.position.y;
                cz = data.position.z;
            }
            return false;
        };
        sObjectMgr.DoGOData(chestWorker);
        if (!chestGuid)
        {
            SendSysMessage("no chest spawn within 600 yd");
            SetSentErrorMessage(true);
            return false;
        }
        if (best > 4.0f)
        {
            leader->NearTeleportTo(cx + 2.0f, cy, cz + 0.5f, leader->GetOrientation());   // setup move
            PSendSysMessage("%s moved to chest spawn %u (%.0f yd) - run again to open it", leader->GetName(), chestGuid, best);
            return true;
        }
        GameObject* chest = leader->GetMap()->GetGameObject(ObjectGuid(HIGHGUID_GAMEOBJECT, chestEntry, chestGuid));
        // "restore": a chest the instance script spawned once (Majordomo's cache) is gone after a server restart,
        // with its encounter still done - our own deploy hid it, and its loot is rolled only when it is opened.
        char* restore = ExtractLiteralArg(&args);
        if (chest && !chest->isSpawned() && restore && std::string(restore) == "restore")
        {
            chest->SetRespawnTime(HOUR);
            chest->Refresh();
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: chest %s (spawn %u) shown again after the restart (setup)",
                leader->GetName(), chest->GetName(), chestGuid);
        }
        if (!chest || !chest->isSpawned() || chest->getLootState() != GO_READY)
        {
            PSendSysMessage("chest spawn %u is not here, not spawned or already opened", chestGuid);
            SetSentErrorMessage(true);
            return false;
        }
        Loot& loot = chest->loot;
        loot.clear();
        Group* group = leader->GetGroup();
        bool const groupRules = group && chest->GetGOInfo()->chest.groupLootRules;
        if (groupRules)
        {
            group->UpdateLooterGuid(chest, true);
            loot.SetTeam(group->GetTeam());
        }
        loot.FillLoot(chest->GetGOInfo()->GetLootId(), LootTemplates_Gameobject, leader, !groupRules, false);
        loot.GenerateMoneyLoot(chest->GetGOInfo()->MinMoneyLoot, chest->GetGOInfo()->MaxMoneyLoot);
        if (groupRules)
            group->UpdateLooterGuid(chest);
        std::ostringstream items;
        for (LootItem const& li : loot.items)
            if (ItemPrototype const* proto = sObjectMgr.GetItemPrototype(li.itemid))
                items << " " << li.itemid << " " << proto->Name1 << " (q" << proto->Quality << ") x" << uint32(li.count) << ";";
        if (loot.gold)
        {
            leader->ModifyMoney(int32(loot.gold));
            loot.gold = 0;
        }
        leader->AutoStoreLoot(loot);
        chest->SetLootState(GO_JUST_DEACTIVATED);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s opens %s (spawn %u):%s", leader->GetName(), chest->GetName(),
            chest->GetDBTableGUIDLow(), items.str().c_str());
        PSendSysMessage("%s opens %s:%s", leader->GetName(), chest->GetName(), items.str().c_str());
        return true;
    }
    // Loot council (owner 2026-11-14, rerun 3: "upgrade-first loot council"): every raid drop a member carries - an epic
    // weapon or armour piece of item level 66 or more, or any of the item ids given - goes to the member whose own gear
    // scoring gains most from it (relative to what that slot holds now) and is worn. Corpse loot landed in one member's
    // bags: a warlock held the rogue and hunter tier-2 helms, and of 73 raid items earned in rerun 2 only 4 were worn.
    if (action == "council")
    {
        Group* group = leader->GetGroup();
        if (!group)
        {
            SendSysMessage("usage: .autopilot council <leader> [item id...] (leader in a group)");
            SetSentErrorMessage(true);
            return false;
        }
        std::set<uint32> extra;
        uint32 extraId = 0;
        while (ExtractUInt32(&args, extraId))
            extra.insert(extraId);
        std::vector<Player*> members;
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
            if (Player* m = itr->getSource())
                if (m->IsInWorld() && dynamic_cast<AiBotAI*>(m->AI()))
                    members.push_back(m);
        // [TACTICS-SCOPE-EXEMPT: loot council correctness] judge rulings 33 (iii) / 36: the spell a class ability book teaches
        // (its on-use spell's LEARN_SPELL effect), else 0
        auto bookSpell = [](ItemPrototype const* p) -> uint32
        {
            if (!p || p->Class != ITEM_CLASS_RECIPE || !p->Spells[0].SpellId)
                return 0;
            if (SpellEntry const* sp = sSpellMgr.GetSpellEntry(p->Spells[0].SpellId))
                for (int e = 0; e < MAX_EFFECT_INDEX; ++e)
                    if (sp->Effect[e] == SPELL_EFFECT_LEARN_SPELL && sp->EffectTriggerSpell[e])
                        return sp->EffectTriggerSpell[e];
            return 0;
        };
        auto wantedProto = [&](ItemPrototype const* p)
        {
            if (p && bookSpell(p))
                return true;
            if (!p || (p->Class != ITEM_CLASS_WEAPON && p->Class != ITEM_CLASS_ARMOR))
                return false;
            return extra.count(p->ItemId) != 0 || (p->Quality >= ITEM_QUALITY_EPIC && p->ItemLevel >= 66);
        };
        // what wearing it would gain this member: its score over the slot's present piece (the weaker of a pair)
        auto gainFor = [&](Player* m, ItemPrototype const* p, float& rel, uint8& wearSlot) -> bool
        {
            AiBotAI* ai = dynamic_cast<AiBotAI*>(m->AI());
            if (!ai || m->CanUseItem(p) != EQUIP_ERR_OK)
                return false;
            // a tank keeps its shield: Earthshaker went to a tank at every council from Magmadar on, scored +10^7 % and
            // stayed in his bags (2026-11-15, R3W0/R3W1) - his own equip logic never trades the shield for it
            if (ai->GetCombatActiveRole() == ROLE_TANK && p->InventoryType == INVTYPE_2HWEAPON && SuiTactic::On(m, SuiTactic::CouncilNo2HForTank))
                return false;
            uint8 slot = m->FindEquipSlot(p, NULL_SLOT, true);
            if (slot == NULL_SLOT)
                return false;
            auto wornScore = [&](uint8 s) -> float
            {
                Item* w = m->GetItemByPos(INVENTORY_SLOT_BAG_0, s);
                return w ? ai->ScoreItem(w->GetProto(), s) : 0.0f;
            };
            float old = wornScore(slot);
            wearSlot = slot;
            if ((slot == EQUIPMENT_SLOT_FINGER1 || slot == EQUIPMENT_SLOT_TRINKET1) && wornScore(slot + 1) < old)
            {
                old = wornScore(slot + 1);
                wearSlot = slot + 1;
            }
            if (p->InventoryType == INVTYPE_2HWEAPON)
                old += wornScore(EQUIPMENT_SLOT_OFFHAND);
            float const now = ai->ScoreItem(p, slot);
            // [TACTICS] 2026-11-16 R3W5: an Arms warrior's scoring rejects every weapon but a 2H axe at -100000; with a
            // sword and shield worn (-200000) Staff of Dominance and Earthshaker read as +10^7 % upgrades at every council
            // and his own equip scan never put them on. A piece the member's scoring rejects is no upgrade.
            // Gated by SuiTactic::CouncilWearsChoice.
            if (now <= -10000.0f && SuiTactic::On(m, SuiTactic::CouncilWearsChoice))
                return false;
            // [TACTICS] 2026-11-16 R3W6 Onyxia: three Ancient Cornerstone Grimoires went to a warlock with a staff
            // in both hands - an off-hand cannot go on beside a two-hander, so it is no upgrade for him.
            // Gated by SuiTactic::CouncilWearsChoice.
            if (slot == EQUIPMENT_SLOT_OFFHAND && SuiTactic::On(m, SuiTactic::CouncilWearsChoice))
                if (Item* mh = m->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND))
                    if (mh->GetProto() && mh->GetProto()->InventoryType == INVTYPE_2HWEAPON)
                        return false;
            if (now <= old)
                return false;
            // against the members own average worn piece, not this slots: a cloak scored ~0 for a priest made any
            // cloak a "17378 %" upgrade (first council test, 2026-11-14)
            float sum = 0.0f;
            uint32 n = 0;
            for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_TABARD; ++s)
                if (s != EQUIPMENT_SLOT_BODY)
                    if (float const w = wornScore(s))
                    {
                        sum += w;
                        ++n;
                    }
            rel = (now - old) / std::max(n ? sum / n : 1.0f, 1.0f);
            return true;
        };
        // [TACTICS-SCOPE-EXEMPT: item duplication guard, no tactic] judge ruling 13 (2026-11-27): every copy of each candidate
        // item the raid holds (worn, bags, bank) is counted before and after; a rise is a duplicate - the extras are destroyed,
        // logged, and the council is frozen until the next server start (the night).
        static bool councilFrozen = false;
        // [TACTICS-SCOPE-EXEMPT: loot council correctness] judge ruling 44 (2026-11-28): the freeze survives restarts in
        // sui-council-frozen.txt (the 03:04 restart lost the static flag and Onyxia's council ran at 08:21); delete it to lift.
        std::string const frozenFile = []() {
            std::string conf = sConfig.GetFilename();
            size_t slash = conf.find_last_of('/');
            return (slash == std::string::npos ? std::string() : conf.substr(0, slash + 1)) + "sui-council-frozen.txt";
        }();
        if (std::ifstream(frozenFile).good())
            councilFrozen = true;
        if (councilFrozen)
        {
            SendSysMessage("council: FROZEN after a duplicate tonight (judge ruling 13) - the drops stay with their looters");
            SetSentErrorMessage(true);
            return false;
        }
        auto countAll = [&]()
        {
            std::map<uint32, uint32> n;
            for (Player* m : members)
            {
                for (uint8 slot = EQUIPMENT_SLOT_START; slot < BANK_SLOT_BAG_END; ++slot)
                {
                    Item* it = m->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
                    if (!it)
                        continue;
                    if (wantedProto(it->GetProto()))
                        n[it->GetEntry()] += it->GetCount();
                    if (Bag* bag = dynamic_cast<Bag*>(it))
                        for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                            if (Item* c = bag->GetItemByPos(uint8(j)))
                                if (wantedProto(c->GetProto()))
                                    n[c->GetEntry()] += c->GetCount();
                }
            }
            return n;
        };
        // (judge ruling 14) settled loot only: no roll of the group still open
        // (a roll on a trash corpse left behind in an idle grid never ends: only the boss loot's rolls are waited for)
        // [TACTICS-SCOPE-EXEMPT: loot bookkeeping, no tactic] R5W1 Onyxia (2026-11-27): her rolls were still open 3 min after
        // the kill, all 40 having voted, and the corpse's 60 s group-loot timer never ended them - once a boss corpse's rolls
        // have been seen open for 15 s across the harness retries (>= 65 s after the kill) the council ends them as that timer
        // does (Creature::StopGroupLoot: the votes counted, no vote = pass), logged.
        if (uint32 const open = group->OpenBossRolls(leader->GetMap()))
        {
            static std::map<ObjectGuid, uint32> openSince;
            uint32 const nowMs = WorldTimer::getMSTime();
            uint32 ended = 0;
            for (ObjectGuid const& cg : group->OpenBossRollTargets(leader->GetMap()))
                if (Creature* c = leader->GetMap()->GetCreature(cg))
                {
                    auto it = openSince.find(c->GetObjectGuid());
                    if (it == openSince.end())
                        openSince[c->GetObjectGuid()] = nowMs;
                    else if (nowMs - it->second >= 15000)
                    {
                        group->EndRoll(&c->loot);   // (what Creature::StopGroupLoot does)
                        openSince.erase(it);
                        ++ended;
                        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] COUNCIL ended the open rolls on %s (guid %u) as its loot timer does",
                            c->GetName(), c->GetGUIDLow());
                    }
                }
            if (!ended || group->OpenBossRolls(leader->GetMap()))
            {
            (void)open;
            SendSysMessage("council: rolls open - waiting (judge ruling 14)");
            SetSentErrorMessage(true);
            return false;
            }
        }
        std::set<ObjectGuid> fresh;
        {
            std::lock_guard<std::mutex> guard(gFreshLootLock);
            fresh.swap(gFreshLoot);
        }
        std::map<uint32, uint32> const before = countAll();
        uint32 moved = 0, kept = 0;
        std::ostringstream report;
        // [TACTICS-SCOPE-EXEMPT: item duplication fix, no tactic] 2026-11-27 R5W0 Onyxia: one Judgement Crown went Gromblade ->
        // Shiftftw -> Baldhammer -> Gankreaper in one council and four were left - pieces were tracked by id, DestroyItemCount
        // took "a" crown and a piece just handed out was handed on again. Each bag piece is tracked by its guid now, that exact
        // instance leaves the holder, an equipped piece is never passed, and a piece handed out in this council is not reconsidered.
        std::set<ObjectGuid> handedOut;
        for (Player* holder : members)
        {
            std::vector<ObjectGuid> pieces;
            for (uint8 i = INVENTORY_SLOT_ITEM_START; i < INVENTORY_SLOT_ITEM_END; ++i)
                if (Item* it = holder->GetItemByPos(INVENTORY_SLOT_BAG_0, i))
                    if (wantedProto(it->GetProto()))
                        pieces.push_back(it->GetObjectGuid());
            for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
                if (Bag* bag = dynamic_cast<Bag*>(holder->GetItemByPos(INVENTORY_SLOT_BAG_0, b)))
                    for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                        if (Item* it = bag->GetItemByPos(uint8(j)))
                            if (wantedProto(it->GetProto()))
                                pieces.push_back(it->GetObjectGuid());
            for (ObjectGuid const& pieceGuid : pieces)
            {
                Item* piece = holder->GetItemByGuid(pieceGuid);
                if (!piece || piece->IsEquipped() || handedOut.count(pieceGuid))
                    continue;
                // (judge ruling 14) only this kill's roll-won pieces - nothing bound on an earlier night is handed on
                if (!fresh.count(pieceGuid))
                    continue;
                uint32 const id = piece->GetEntry();
                ItemPrototype const* p = sObjectMgr.GetItemPrototype(id);
                Player* best = nullptr;
                float bestRel = 0.0f;
                uint8 bestSlot = NULL_SLOT;
                // judge rulings 33 (iii) / 36: a class ability book goes to the first member of its class who lacks its spell
                uint32 const learns = bookSpell(p);
                if (learns)
                    for (Player* m : members)
                        if (m->CanUseItem(p) == EQUIP_ERR_OK && !m->HasSpell(learns))
                        {
                            best = m;
                            bestRel = 1.0f;
                            break;
                        }
                for (Player* m : members)
                {
                    if (learns)
                        break;
                    float rel = 0.0f;
                    uint8 wearSlot = NULL_SLOT;
                    if (m->HasItemCount(id, 1, true) && m != holder && p->MaxCount == 1)
                        continue;   // a unique piece it already has
                    if (gainFor(m, p, rel, wearSlot) && rel > bestRel)
                    {
                        bestRel = rel;
                        best = m;
                        bestSlot = wearSlot;
                    }
                }
                if (!best)
                {
                    ++kept;
                    report << " " << p->Name1 << ": no upgrade (" << holder->GetName() << " keeps it);";
                    continue;
                }
                // [TACTICS] 2026-11-16 R3W5: the council's choice was left to the member's own equip scan, which skips
                // a member in combat or dead and judges a 2H against the main hand alone - "in bags" at every council;
                // and a member with full bags lost Helm of Wrath, Belt/Sabatons of Might and Eskhandar's Collar. The
                // chosen piece is now put on in the chosen slot; with full bags the member's old piece goes to the
                // holder, whose bag slot the piece just left. Gated by SuiTactic::CouncilWearsChoice.
                bool const wearIt = bestSlot != NULL_SLOT && SuiTactic::On(best, SuiTactic::CouncilWearsChoice);
                if (best != holder)
                {
                    ItemPosCountVec dest;
                    // [TACTICS] 2026-11-16 R3W6 Onyxia: Helm of Wrath, Belt + Sabatons of Might and Eskhandar's Collar
                    // were lost to "Sylwhisper has no bag room" again - his bags hold 80 pieces of vendor trash. One grey
                    // (poor) item is thrown away to make room for the chosen piece. Gated by SuiTactic::CouncilWearsChoice.
                    if (wearIt && best->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, id, 1) != EQUIP_ERR_OK)
                    {
                        Item* junk = nullptr;
                        for (uint8 i = INVENTORY_SLOT_ITEM_START; i < INVENTORY_SLOT_ITEM_END && !junk; ++i)
                            if (Item* c = best->GetItemByPos(INVENTORY_SLOT_BAG_0, i))
                                if (c->GetProto() && c->GetProto()->Quality == ITEM_QUALITY_POOR)
                                    junk = c;
                        for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END && !junk; ++b)
                            if (Bag* bag = dynamic_cast<Bag*>(best->GetItemByPos(INVENTORY_SLOT_BAG_0, b)))
                                for (uint32 j = 0; j < bag->GetBagSize() && !junk; ++j)
                                    if (Item* c = bag->GetItemByPos(uint8(j)))
                                        if (c->GetProto() && c->GetProto()->Quality == ITEM_QUALITY_POOR)
                                            junk = c;
                        if (junk)
                        {
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] LOOT %s: throws away %s for %s", best->GetName(),
                                junk->GetProto()->Name1, p->Name1);
                            best->DestroyItem(junk->GetBagSlot(), junk->GetSlot(), true);
                        }
                        dest.clear();
                    }
                    bool const room = best->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, id, 1) == EQUIP_ERR_OK;
                    uint16 edest = 0;
                    bool const direct = !room && wearIt && p->InventoryType != INVTYPE_2HWEAPON &&
                        best->CanEquipNewItem(bestSlot, edest, id, true) == EQUIP_ERR_OK;
                    if (!room && !direct)
                    {
                        ++kept;
                        report << " " << p->Name1 << ": " << best->GetName() << " has no bag room;";
                        continue;
                    }
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] COUNCIL destroy %u (guid %u) from %s", id, piece->GetGUIDLow(),
                        holder->GetName());
                    holder->DestroyItem(piece->GetBagSlot(), piece->GetSlot(), true);   // that exact piece (see above)
                    piece = nullptr;
                    if (room)
                    {
                        if (Item* item = best->StoreNewItem(dest, id, true))
                        {
                            best->SendNewItem(item, 1, true, false);
                            handedOut.insert(item->GetObjectGuid());
                            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] COUNCIL create %u (guid %u) for %s (bags)", id,
                                item->GetGUIDLow(), best->GetName());
                            // judge rulings 33 (iii) / 36: the receiver reads a class ability book at once, as a player would
                            if (learns)
                            {
                                best->CastSpell(best, p->Spells[0].SpellId, true);
                                best->DestroyItemCount(id, 1, true);
                                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] COUNCIL %s reads %s (learns %u)", best->GetName(), p->Name1,
                                    learns);
                            }
                        }
                    }
                    else
                    {
                        bool moved = true;
                        if (Item* old = best->GetItemByPos(INVENTORY_SLOT_BAG_0, bestSlot))
                        {
                            ItemPosCountVec hd;
                            if (holder->CanStoreItem(NULL_BAG, NULL_SLOT, hd, old, false) == EQUIP_ERR_OK)
                            {
                                best->MoveItemFromInventory(INVENTORY_SLOT_BAG_0, bestSlot, true);
                                old->DeleteFromInventoryDB();
                                holder->MoveItemToInventory(hd, old, true, true);
                            }
                            else
                                moved = false;
                        }
                        if (moved && best->CanEquipNewItem(bestSlot, edest, id, false) == EQUIP_ERR_OK)
                        {
                            if (Item* item = best->EquipNewItem(edest, id, true))
                            {
                                best->SendNewItem(item, 1, true, false);
                                handedOut.insert(item->GetObjectGuid());
                                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] COUNCIL create %u (guid %u) for %s (worn)", id,
                                    item->GetGUIDLow(), best->GetName());
                            }
                        }
                        else
                        {
                            // nothing changed hands: the piece goes back to the holder's freed slot
                            ItemPosCountVec rd;
                            if (holder->CanStoreNewItem(NULL_BAG, NULL_SLOT, rd, id, 1) == EQUIP_ERR_OK)
                                if (Item* back = holder->StoreNewItem(rd, id, true))
                                    handedOut.insert(back->GetObjectGuid());
                            ++kept;
                            report << " " << p->Name1 << ": " << best->GetName() << " has no bag room;";
                            continue;
                        }
                    }
                }
                // [TACTICS-SCOPE-EXEMPT: loot council correctness] 2026-11-28 R5W2 Magmadar: the worn copy was a NEW item after the bag
                // create (3497 bags / 3498 worn). Each step's copy count is logged to name the creator.
                auto copies = [&](Player* who) { return who->GetItemCount(id, true); };
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] COUNCIL step %u for %s: after create %u copies", id, best->GetName(), copies(best));
                if (wearIt && !best->HasItemWithIdEquipped(id, 1))
                {
                    Item* it = nullptr;
                    for (uint8 i = INVENTORY_SLOT_ITEM_START; i < INVENTORY_SLOT_ITEM_END && !it; ++i)
                        if (Item* c = best->GetItemByPos(INVENTORY_SLOT_BAG_0, i))
                            if (c->GetEntry() == id)
                                it = c;
                    for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END && !it; ++b)
                        if (Bag* bag = dynamic_cast<Bag*>(best->GetItemByPos(INVENTORY_SLOT_BAG_0, b)))
                            for (uint32 j = 0; j < bag->GetBagSize() && !it; ++j)
                                if (Item* c = bag->GetItemByPos(uint8(j)))
                                    if (c->GetEntry() == id)
                                        it = c;
                    uint16 edest = 0;
                    if (it && best->CanEquipItem(bestSlot, edest, it, true) == EQUIP_ERR_OK)
                        best->SwapItem(it->GetPos(), edest);
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] COUNCIL step %u for %s: after swap %u copies", id, best->GetName(), copies(best));
                }
                if (AiBotAI* ai = dynamic_cast<AiBotAI*>(best->AI()))
                    ai->TryAutoEquip();
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] COUNCIL step %u for %s: after auto-equip %u copies", id, best->GetName(), copies(best));
                bool const worn = best->HasItemWithIdEquipped(id, 1);
                ++moved;
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] LOOT %u %s: %s -> %s (+%.0f %%, %s)", id, p->Name1,
                    holder->GetName(), best->GetName(), bestRel * 100.0f, worn ? "worn" : "kept in bags");
                report << " " << p->Name1 << " -> " << best->GetName() << " (+" << int32(bestRel * 100.0f) << "%, "
                       << (worn ? "worn" : "in bags") << ");";
            }
        }
        std::map<uint32, uint32> const after = countAll();
        for (auto const& a : after)
        {
            auto const b = before.find(a.first);
            uint32 const had = b == before.end() ? 0 : b->second;
            if (a.second <= had)
                continue;
            councilFrozen = true;
            std::ofstream(frozenFile, std::ios::app) << (long long)time(nullptr) << " duplicate guard, item " << a.first << "\n";
            uint32 extra = a.second - had;
            std::string holders;
            for (Player* m : members)
                if (m->HasItemCount(a.first, 1, true))
                    holders += std::string(" ") + m->GetName() + "x" + std::to_string(m->GetItemCount(a.first, true));
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] COUNCIL DUPLICATE item %u: %u before, %u after - held by%s; %u extra destroyed, council frozen tonight",
                a.first, had, a.second, holders.c_str(), extra);
            for (auto it = members.rbegin(); it != members.rend() && extra; ++it)
                while (extra && (*it)->HasItemCount(a.first, 1, false) && (*it)->GetItemCount(a.first, false) > 0 &&
                       !(*it)->HasItemWithIdEquipped(a.first, (*it)->GetItemCount(a.first, true)))
                {
                    (*it)->DestroyItemCount(a.first, 1, true);
                    --extra;
                }
            report << " DUPLICATE " << a.first << " (" << had << " -> " << a.second << "), council frozen;";
        }
        PSendSysMessage("council: %u handed out, %u kept:%s", moved, kept, report.str().c_str());
        return true;
    }
    // Our own loot handed to a member who can use it (bots trade nothing and read no mail): one item moves from
    // the first member's bags to the second's, who equips it if its own gear scoring says it is better.
    // [TACTICS-SCOPE-EXEMPT: GM setup command, no bot behaviour] Setup (judge ruling 1, 2026-11-26): the raid leader arranges groups before a pull, as a human raid leader drags names
    // in the raid window - a party aura (Fire Resistance Aura for Ragnaros) only reaches the paladin's own subgroup.
    if (action == "swap")
    {
        char* otherName = ExtractLiteralArg(&args);
        Player* other = otherName ? sObjectMgr.GetPlayer(otherName) : nullptr;
        Group* group = leader->GetGroup();
        if (!other || !group || !group->isRaidGroup() || other->GetGroup() != group)
        {
            SendSysMessage("usage: .autopilot swap <a> <b> (two online members of one raid)");
            SetSentErrorMessage(true);
            return false;
        }
        uint8 const was = group->GetMemberGroup(leader->GetObjectGuid());
        uint8 const otherWas = group->GetMemberGroup(other->GetObjectGuid());
        if (was != otherWas)
            group->SwapMembersGroup(leader->GetObjectGuid(), other->GetObjectGuid());
        PSendSysMessage("%s group %u -> %u, %s group %u -> %u", leader->GetName(), was + 1,
            group->GetMemberGroup(leader->GetObjectGuid()) + 1, other->GetName(), otherWas + 1,
            group->GetMemberGroup(other->GetObjectGuid()) + 1);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] swap %s (group %u) <-> %s (group %u)", leader->GetName(), was + 1,
            other->GetName(), otherWas + 1);
        return true;
    }
    // [TACTICS-SCOPE-EXEMPT: GM setup command, no bot behaviour] Setup (judge ruling 1, 2026-11-26): vendor the bag trash a raider sells before a raid - grey items, and white trade
    // goods / junk with no use spell (cloth, meat, ore, scraps). Potions, runes (a use spell), reagents, quest items, recipes
    // and gear stay. Twenty of forty had no room for the Ragnaros fire resistance kit ("no bag room", kept worn).
    if (action == "sell")
    {
        uint32 sold = 0, copper = 0;
        auto trash = [](Item const* item) -> bool
        {
            ItemPrototype const* proto = item ? item->GetProto() : nullptr;
            if (!proto || !proto->SellPrice || item->IsEquipped())
                return false;
            if (proto->Quality == ITEM_QUALITY_POOR)
                return true;
            if (proto->Quality != ITEM_QUALITY_NORMAL || (proto->Class != ITEM_CLASS_TRADE_GOODS && proto->Class != ITEM_CLASS_JUNK))
                return false;
            for (auto const& sp : proto->Spells)
                if (sp.SpellId)
                    return false;
            return true;
        };
        auto sell = [&](uint8 bag, uint8 slot)
        {
            Item* item = leader->GetItemByPos(bag, slot);
            if (!trash(item))
                return;
            copper += item->GetProto()->SellPrice * item->GetCount();
            ++sold;
            leader->DestroyItem(bag, slot, true);
        };
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            sell(INVENTORY_SLOT_BAG_0, slot);
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
            if (Bag* b = dynamic_cast<Bag*>(leader->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                for (uint32 slot = 0; slot < b->GetBagSize(); ++slot)
                    sell(bag, uint8(slot));
        leader->ModifyMoney(int32(copper));
        uint32 free = 0;
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            free += leader->GetItemByPos(INVENTORY_SLOT_BAG_0, slot) ? 0 : 1;
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
            if (Bag* b = dynamic_cast<Bag*>(leader->GetItemByPos(INVENTORY_SLOT_BAG_0, bag)))
                free += b->GetFreeSlots();
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s sells %u stacks of bag trash for %u copper (%u slots free)",
            leader->GetName(), sold, copper, free);
        PSendSysMessage("%s sold %u stacks for %u copper, %u bag slots free", leader->GetName(), sold, copper, free);
        return true;
    }
    // [TACTICS-SCOPE-EXEMPT: GM diagnostic, no bot behaviour] judge ruling 4 L0 (2026-11-26): a member's fire resistance as the
    // game computes it (items + auras) and the Fire Resistance Aura on it, if any.
    if (action == "resist")
    {
        uint32 aura = 0;
        for (uint32 id : { 19900u, 19899u, 19891u })
            if (leader->HasAura(id))
                aura = id;
        Group* group = leader->GetGroup();
        PSendSysMessage("%s: fire resistance %d (aura %u) health %u group %u", leader->GetName(),
            leader->GetResistance(SPELL_SCHOOL_FIRE), aura, leader->GetMaxHealth(),
            group ? group->GetMemberGroup(leader->GetObjectGuid()) + 1 : 0);
        return true;
    }
    // [TACTICS-SCOPE-EXEMPT: GM setup command, no bot behaviour] judge ruling 4 L2 (2026-11-26): materials a raider spends -
    // exactly <count> of an item leaves the member's bags (the Ragnaros fire resistance tank sets: cores for the crafts and the
    // Thorium Brotherhood turn-ins come out of what the raid looted).
    if (action == "spend")
    {
        uint32 itemId = 0, count = 0;
        if (!ExtractUInt32(&args, itemId) || !ExtractUInt32(&args, count) || !count)
        {
            SendSysMessage("usage: .autopilot spend <member> <item id> <count>");
            SetSentErrorMessage(true);
            return false;
        }
        uint32 const had = leader->GetItemCount(itemId, false);
        if (had < count)
        {
            PSendSysMessage("%s holds %u of %u, not %u - nothing spent", leader->GetName(), had, itemId, count);
            SetSentErrorMessage(true);
            return false;
        }
        leader->DestroyItemCount(itemId, count, true);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s spends %u x %u (held %u)", leader->GetName(), count, itemId, had);
        PSendSysMessage("%s spends %u x %u (held %u, now %u)", leader->GetName(), count, itemId, had, leader->GetItemCount(itemId, false));
        return true;
    }
    // [TACTICS-SCOPE-EXEMPT: GM setup command, no bot behaviour] judge ruling 7 (2026-11-27): rerun 5 starts from pre-raid
    // reputation - a member's standing with one faction is set (the GM .modify rep needs a selected player).
    if (action == "rep")
    {
        uint32 factionId = 0;
        int32 standing = 0;
        FactionEntry const* faction = nullptr;
        if (!ExtractUInt32(&args, factionId) || !ExtractInt32(&args, standing) || !(faction = sObjectMgr.GetFactionEntry(factionId)))
        {
            SendSysMessage("usage: .autopilot rep <member> <faction id> <standing> (Friendly = 3000, Honored = 9000)");
            SetSentErrorMessage(true);
            return false;
        }
        int32 const before = leader->GetReputationMgr().GetReputation(faction);
        leader->GetReputationMgr().SetReputation(faction, standing);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: reputation %u %d -> %d (setup)", leader->GetName(), factionId, before,
            leader->GetReputationMgr().GetReputation(faction));
        PSendSysMessage("%s: faction %u %d -> %d", leader->GetName(), factionId, before, leader->GetReputationMgr().GetReputation(faction));
        return true;
    }
    // [TACTICS-SCOPE-EXEMPT: GM setup command, no bot behaviour] judge ruling 11 (2026-11-27): the trip to Duke Hydraxis between
    // raid nights (gossip 5065, his option "I require a vial of Aqual Quintessence"): every member who is Honored with the
    // Hydraxian Waterlords and carries no vial gets one (bind on pickup, max 1). "hands" = the harness asserts this rerun has
    // killed Lucifron, Gehennas, Shazzrah and Sulfuron (Hands of the Enemy, the gossip's quest condition); without it none.
    // [TACTICS-SCOPE-EXEMPT: GM probe command, no bot behaviour] judge ruling 27 (2026-11-27): check planned lure/camp spots on
    // the server's own terrain before a night uses them - ground z, molten, sight between the two, the leader's path to each.
    // [TACTICS-SCOPE-EXEMPT: GM probe command, no bot behaviour] judge ruling 160 (i) / 144 item 4: the dry run of a walker's (A) tag
    // point (ruling 136's static ambush test) from a camp - PlanWalkerTag without a pull: legal or not, the best tag point, its shot spot,
    // the points tried, the clearance and the worst body. usage: .autopilot tagplan <leader> <walker spawn> [camp x y z]
    if (action == "tagplan")
    {
        uint32 spawn = 0;
        if (!ExtractUInt32(&args, spawn))
        {
            SendSysMessage("usage: .autopilot tagplan <leader> <walker spawn> [camp x y z]");
            SetSentErrorMessage(true);
            return false;
        }
        float c[3] = { leader->GetPositionX(), leader->GetPositionY(), leader->GetPositionZ() };
        for (int i = 0; i < 3; ++i)
            if (char* t = ExtractArg(&args))
                c[i] = float(atof(t));
        Creature* w = nullptr;
        float wx = 0.0f, wy = 0.0f, wz = 0.0f;
        int const st = SpawnState(leader, spawn, w, wx, wy, wz);
        if (!w || !w->IsAlive())
        {
            PSendSysMessage("tagplan: walker %u not loaded or dead (state %d) - stand nearer", spawn, st);
            return true;
        }
        WalkerTagPlan const plan = PlanWalkerTag(leader, w, c[0], c[1], c[2]);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[TAGPLAN] %s: %s (spawn %u) from camp (%.0f, %.0f, %.0f): %s - tag point (%.1f, %.1f), shot spot (%.1f, %.1f), %u points, clearance %.1f yd, worst body %s (spawn %u) %.1f yd (%s) (ruling 160 (i) dry run)",
            leader->GetName(), w->GetName(), spawn, c[0], c[1], c[2], plan.legal ? "LEGAL" : "NO TAG POINT", plan.qx, plan.qy, plan.sx, plan.sy,
            plan.points, plan.points ? plan.chk.margin : -999.0f, plan.chk.by ? plan.chk.by->GetName() : "-",
            plan.chk.by ? plan.chk.by->GetDBTableGUIDLow() : 0, plan.chk.byDist, plan.chk.why);
        PSendSysMessage("tagplan %u from (%.0f, %.0f): %s, tag (%.1f, %.1f), shot (%.1f, %.1f), %u points, clearance %.1f, worst %s %u %.1f yd (%s)",
            spawn, c[0], c[1], plan.legal ? "LEGAL" : "NO TAG POINT", plan.qx, plan.qy, plan.sx, plan.sy, plan.points,
            plan.points ? plan.chk.margin : -999.0f, plan.chk.by ? plan.chk.by->GetName() : "-", plan.chk.by ? plan.chk.by->GetDBTableGUIDLow() : 0,
            plan.chk.byDist, plan.chk.why);
        return true;
    }
    if (action == "spot")
    {
        float pts[6] = {0, 0, 0, 0, 0, 0};
        int n = 0;
        while (n < 6)
        {
            char* a = ExtractArg(&args);
            if (!a)
                break;
            pts[n++] = float(atof(a));
        }
        if (n != 3 && n != 6)
        {
            SendSysMessage("usage: .autopilot spot <leader> x y z [x2 y2 z2]");
            SetSentErrorMessage(true);
            return false;
        }
        for (int i = 0; i < n; i += 3)
        {
            float z = pts[i + 2];
            bool const ground = Ground(leader, pts[i], pts[i + 1], z);
            bool const molten = Molten(leader, pts[i], pts[i + 1], z);
            PathInfo path(leader);
            path.calculate(pts[i], pts[i + 1], z, false);
            float gap = 0.0f;
            Creature* wb = NearestBossWalk(leader, pts[i], pts[i + 1], z, gap);
            pts[i + 2] = z;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] spot (%.0f, %.0f): ground z %.1f (%s), molten %u, path type %u, %.0f yd from the walk of %s",
                pts[i], pts[i + 1], z, ground ? "near" : "far from the given z", uint32(molten), uint32(path.getPathType()),
                wb ? gap : -1.0f, wb ? wb->GetName() : "no loaded patrolling boss");
            PSendSysMessage("spot (%.0f, %.0f): z %.1f ground %u molten %u path %u walk-gap %.0f (%s)", pts[i], pts[i + 1], z,
                uint32(ground), uint32(molten), uint32(path.getPathType()), wb ? gap : -1.0f, wb ? wb->GetName() : "-");
        }
        if (n == 6)
        {
            bool const los = leader->GetMap()->isInLineOfSight(pts[0], pts[1], pts[2] + 2.0f, pts[3], pts[4], pts[5] + 2.0f);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] spot sight between them: %u, height difference %.1f", uint32(los), pts[5] - pts[2]);
            PSendSysMessage("sight %u, dz %.1f", uint32(los), pts[5] - pts[2]);
            PathInfo between(leader);
            between.calculate(Vector3(pts[0], pts[1], pts[2]), Vector3(pts[3], pts[4], pts[5]), false);
            float len = 0.0f, zmin = 1e9f, zmax = -1e9f, nearP = 1e9f;
            auto const& pp = between.getPath();
            for (size_t i = 0; i < pp.size(); ++i)
            {
                if (i)
                    len += (pp[i] - pp[i - 1]).length();
                zmin = std::min(zmin, pp[i].z);
                zmax = std::max(zmax, pp[i].z);
                nearP = std::min(nearP, std::hypot(pp[i].x - 639.0f, pp[i].y + 793.0f));
            }
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] spot path between them: type %u, %u points, %.0f yd (straight %.0f), z %.1f..%.1f, nearest P91261 centre %.0f yd",
                uint32(between.getPathType()), uint32(pp.size()), len, std::hypot(pts[3] - pts[0], pts[4] - pts[1]), zmin, zmax, nearP);
            PSendSysMessage("path %u: %u pts, %.0f yd (straight %.0f), z %.1f..%.1f, P91261 %.0f", uint32(between.getPathType()), uint32(pp.size()), len,
                std::hypot(pts[3] - pts[0], pts[4] - pts[1]), zmin, zmax, nearP);
        }
        return true;
    }
    if (action == "quintessence")
    {
        char* hands = ExtractLiteralArg(&args);
        Group* group = leader->GetGroup();
        FactionEntry const* hydraxian = sObjectMgr.GetFactionEntry(749);
        if (!group || !hydraxian || !hands || std::string(hands) != "hands")
        {
            SendSysMessage("usage: .autopilot quintessence <leader> hands (only once this rerun has the four lieutenants' hands)");
            SetSentErrorMessage(true);
            return false;
        }
        uint32 given = 0, short_ = 0, have = 0;
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
        {
            Player* m = itr->getSource();
            if (!m || !m->IsInWorld())
                continue;
            if (m->HasItemCount(17333, 1, true))
            {
                ++have;
                continue;
            }
            if (m->GetReputationMgr().GetRank(hydraxian) < REP_HONORED)
            {
                ++short_;
                continue;
            }
            ItemPosCountVec dest;
            if (m->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, 17333, 1) != EQUIP_ERR_OK)
                continue;
            if (Item* item = m->StoreNewItem(dest, 17333, true))
            {
                m->SendNewItem(item, 1, true, false);
                ++given;
            }
        }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: Duke Hydraxis gives %u Aqual Quintessence (%u carry one, %u below Honored)",
            leader->GetName(), given, have, short_);
        PSendSysMessage("Aqual Quintessence: %u given, %u carry one, %u below Honored", given, have, short_);
        return true;
    }
    if (action == "give")
    {
        char* toName = ExtractLiteralArg(&args);
        Player* to = toName ? sObjectMgr.GetPlayer(toName) : nullptr;
        uint32 itemId = 0;
        if (!to || !ExtractUInt32(&args, itemId) || !leader->HasItemCount(itemId, 1, false))
        {
            SendSysMessage("usage: .autopilot give <from> <to> <item id> (the item in <from>'s bags)");
            SetSentErrorMessage(true);
            return false;
        }
        ItemPosCountVec dest;
        if (to->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, itemId, 1) != EQUIP_ERR_OK)
        {
            PSendSysMessage("%s has no room for %u", to->GetName(), itemId);
            SetSentErrorMessage(true);
            return false;
        }
        leader->DestroyItemCount(itemId, 1, true);
        Item* item = to->StoreNewItem(dest, itemId, true);
        if (item)
            to->SendNewItem(item, 1, true, false);
        if (AiBotAI* ai = dynamic_cast<AiBotAI*>(to->AI()))
            ai->TryAutoEquip();
        bool const worn = to->HasItemWithIdEquipped(itemId, 1);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s gives %u to %s (%s)", leader->GetName(), itemId, to->GetName(),
            worn ? "equipped" : "kept in bags");
        PSendSysMessage("%s gives %u to %s (%s)", leader->GetName(), itemId, to->GetName(), worn ? "equipped" : "kept in bags");
        return true;
    }
    // Setup (owner 2026-11-11, "a clean week 0 to week 3 rerun", MC loot removed): every copy of each item id goes from a
    // member - equipped, bags and bank. Pair with "equip" to put a pre-raid piece in an emptied slot.
    if (action == "take")
    {
        uint32 itemId = 0, total = 0;
        std::string ids;
        while (ExtractUInt32(&args, itemId))
        {
            uint32 const n = leader->GetItemCount(itemId, true);
            if (!n)
                continue;
            leader->DestroyItemCount(itemId, n, true, false, true);
            total += n;
            ids += " " + std::to_string(itemId) + "x" + std::to_string(n);
        }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %u item(s) taken (setup):%s", leader->GetName(), total, ids.c_str());
        PSendSysMessage("%s: %u item(s) taken:%s", leader->GetName(), total, ids.c_str());
        return true;
    }
    // Setup (same rerun): a spell learned from raid loot is unlearned (MC's Tome of Tranquilizing Shot, 19801).
    if (action == "unlearn")
    {
        uint32 spellId = 0, removed = 0;
        while (ExtractUInt32(&args, spellId))
            if (leader->HasSpell(spellId))
            {
                leader->RemoveSpell(spellId, false, false);
                ++removed;
            }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: %u spell(s) unlearned (setup)", leader->GetName(), removed);
        PSendSysMessage("%s: %u spell(s) unlearned", leader->GetName(), removed);
        return true;
    }
    // QA: the unit an instance script keeps by id (GetData64; MC 14 = Majordomo) - is it there, where, and in what state
    // (2026-11-10: a summoned Majordomo was never found at his spot)
    if (action == "unit")
    {
        uint32 id = 0;
        InstanceData* data = leader->GetMap()->GetInstanceData();
        if (!data || !ExtractUInt32(&args, id))
        {
            SendSysMessage("usage: .autopilot unit <leader> <data64 id>");
            SetSentErrorMessage(true);
            return false;
        }
        uint64 const raw = data->GetData64(id);
        Creature* c = raw ? leader->GetMap()->GetCreature(ObjectGuid(raw)) : nullptr;
        if (!c)
            PSendSysMessage("data64 %u = %llu: no such creature in the map", id, (unsigned long long)raw);
        else
            PSendSysMessage("data64 %u = %s alive %d inWorld %d combat %d at (%.1f, %.1f, %.1f) %.0f yd faction %u flags 0x%X hostile %d",
                id, c->GetName(), c->IsAlive(), c->IsInWorld(), c->IsInCombat(), c->GetPositionX(), c->GetPositionY(),
                c->GetPositionZ(), leader->GetDistance(c), c->GetFactionTemplateId(), c->GetUInt32Value(UNIT_FIELD_FLAGS),
                c->IsHostileTo(leader));
        return true;
    }
    // QA (owner request 2026-11-09: "rerun majordomo 10 times (pre kill)"): set one encounter of the leader's instance
    // and save it, so a killed boss can be fought again after the next restart (MC: type 8 = Majordomo, 0 = not started;
    // the next rune use summons him hostile). Kills made this way verify a build; they are not progression.
    if (action == "encounter")
    {
        uint32 type = 0, value = 0;
        InstanceData* data = leader->GetMap()->GetInstanceData();
        if (!data || !ExtractUInt32(&args, type) || !ExtractUInt32(&args, value))
        {
            SendSysMessage("usage: .autopilot encounter <leader> <type> <value> (leader inside an instance with a script)");
            SetSentErrorMessage(true);
            return false;
        }
        uint32 const before = data->GetData(type);
        data->SetData(type, value);
        data->SaveToDB();
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: instance %u encounter %u %u -> %u (QA reset, saved)",
            leader->GetName(), leader->GetInstanceId(), type, before, data->GetData(type));
        PSendSysMessage("instance %u encounter %u: %u -> %u (saved)", leader->GetInstanceId(), type, before, data->GetData(type));
        return true;
    }
    // Setup: a new member joins the leader's group, an OFFLINE member making room when it is full
    // (2026-11-09: the off-tank warrior took the slot of Testwar, who stays offline).
    if (action == "join")
    {
        char* memberName = ExtractLiteralArg(&args);
        char* roomName = ExtractLiteralArg(&args);
        Player* member = memberName ? sObjectMgr.GetPlayer(memberName) : nullptr;
        Group* group = leader->GetGroup();
        if (group && roomName && group->IsFull())
        {
            ObjectGuid const room = sObjectMgr.GetPlayerGuidByName(roomName);
            if (!room.IsEmpty() && group->IsMember(room) && !sObjectMgr.GetPlayer(room))
            {
                group->RemoveMember(room, 0);
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s (offline) leaves %s's group to make room (setup)", roomName, leader->GetName());
            }
        }
        if (!member || !group || member->GetGroup() == group || group->IsFull())
        {
            SendSysMessage("usage: .autopilot join <leader> <member> [offline member to make room] (leader in a group with a free slot, member online)");
            SetSentErrorMessage(true);
            return false;
        }
        if (Group* old = member->GetGroup())
            old->RemoveMember(member->GetObjectGuid(), 0);
        if (!group->AddMember(member->GetObjectGuid(), member->GetName()))
        {
            SendSysMessage("the group refused the member");
            SetSentErrorMessage(true);
            return false;
        }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s joins %s's group (setup)", member->GetName(), leader->GetName());
        PSendSysMessage("%s joined %s's group", member->GetName(), leader->GetName());
        return true;
    }
    // [TACTICS-SCOPE-EXEMPT: QA tool, not a tactic] QA drill (owner 2026-11-15): .autopilot drill <leader> on <x> <y> <z> <radius> | off | reset | status
    if (action == "drill")
    {
        char* modeArg = ExtractLiteralArg(&args);
        std::string const mode = modeArg ? modeArg : "status";
        std::lock_guard<std::recursive_mutex> guard(gLock);
        if (mode == "on")
        {
            float x = 0.0f, y = 0.0f, z = 0.0f, r = 0.0f;
            if (!ExtractFloat(&args, x) || !ExtractFloat(&args, y) || !ExtractFloat(&args, z) || !ExtractFloat(&args, r) || r < 10.0f)
            {
                SendSysMessage("usage: .autopilot drill <leader> on <x> <y> <z> <radius>");
                SetSentErrorMessage(true);
                return false;
            }
            gDrill = Drill();
            gDrill.on = true;
            gDrill.map = leader->GetMapId();
            gDrill.instance = leader->GetInstanceId();
            gDrill.x = x; gDrill.y = y; gDrill.z = z; gDrill.r = r;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DRILL] on: map %u instance %u, %.0f yd around (%.1f, %.1f, %.1f) (QA, not progression)",
                gDrill.map, gDrill.instance, r, x, y, z);
        }
        else if (mode == "off")
            gDrill.on = false;
        else if (mode == "reset")
        {
            std::ofstream out(DrillPath(), std::ios::trunc);
            gDrill.passed = false;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[DRILL] window reset");
        }
        std::vector<int> const all = DrillWindow();
        size_t const n = std::min<size_t>(10, all.size());
        uint32 k = 0;
        for (size_t i = all.size() - n; i < all.size(); ++i)
            k += all[i];
        PSendSysMessage("drill %s%s: last %u scored %u clear, %u scored in all", gDrill.on ? "on" : "off",
            gDrill.passed ? " PASSED" : "", uint32(n), k, uint32(all.size()));
        return true;
    }
    // [TACTICS-SCOPE-EXEMPT: QA tool, not a tactic] judge rulings 30/32 (2026-11-27): the Geddon QA drill - bring given DB spawns
    // back alive in the leader's instance (drill kills are never progression; the drill takes its loot back)
    // [TACTICS-SCOPE-EXEMPT: GM setup command, no bot behaviour] judge ruling 33 (iii): a member uses a book it carries - its
    // on-use spell cast on itself, the book consumed (the Tome of Tranquilizing Shot given to a hunter by the council rule).
    // [TACTICS-SCOPE-EXEMPT: GM setup command, no bot behaviour] judge ruling 37 (a): remove up to N unequipped copies of one id from a
    // member (bags first, then bank), each guid logged - the duplicate cases where the member also holds its legitimate copy.
    if (action == "destroy")
    {
        char* whoName = ExtractLiteralArg(&args);
        Player* who = whoName ? sObjectMgr.GetPlayer(whoName) : nullptr;
        uint32 itemId = 0, want = 0;
        if (!who || !ExtractUInt32(&args, itemId) || !ExtractUInt32(&args, want) || !want)
        {
            SendSysMessage("usage: .autopilot destroy <leader> <member> <item id> <count> (unequipped copies only)");
            SetSentErrorMessage(true);
            return false;
        }
        std::vector<Item*> found;
        for (uint8 i = INVENTORY_SLOT_ITEM_START; i < INVENTORY_SLOT_ITEM_END; ++i)
            if (Item* it = who->GetItemByPos(INVENTORY_SLOT_BAG_0, i))
                if (it->GetEntry() == itemId)
                    found.push_back(it);
        for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
            if (Bag* bag = dynamic_cast<Bag*>(who->GetItemByPos(INVENTORY_SLOT_BAG_0, b)))
                for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                    if (Item* it = bag->GetItemByPos(uint8(j)))
                        if (it->GetEntry() == itemId)
                            found.push_back(it);
        for (uint8 i = BANK_SLOT_ITEM_START; i < BANK_SLOT_ITEM_END; ++i)
            if (Item* it = who->GetItemByPos(INVENTORY_SLOT_BAG_0, i))
                if (it->GetEntry() == itemId)
                    found.push_back(it);
        for (uint8 b = BANK_SLOT_BAG_START; b < BANK_SLOT_BAG_END; ++b)
            if (Bag* bag = dynamic_cast<Bag*>(who->GetItemByPos(INVENTORY_SLOT_BAG_0, b)))
                for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                    if (Item* it = bag->GetItemByPos(uint8(j)))
                        if (it->GetEntry() == itemId)
                            found.push_back(it);
        uint32 removed = 0;
        std::string guids;
        for (Item* it : found)
        {
            if (removed >= want)
                break;
            uint32 const take = std::min(want - removed, it->GetCount());
            guids += " " + std::to_string(it->GetGUIDLow()) + "x" + std::to_string(take);
            if (take >= it->GetCount())
                who->DestroyItem(it->GetBagSlot(), it->GetSlot(), true);
            else
            {
                it->SetCount(it->GetCount() - take);
                it->SetState(ITEM_CHANGED, who);
            }
            removed += take;
        }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: destroy %u of %u (unequipped):%s (setup)", who->GetName(), removed, itemId, guids.c_str());
        PSendSysMessage("%s: %u of %u destroyed:%s", who->GetName(), removed, itemId, guids.c_str());
        return true;
    }
    if (action == "read")
    {
        char* whoName = ExtractLiteralArg(&args);
        Player* who = whoName ? sObjectMgr.GetPlayer(whoName) : nullptr;
        uint32 itemId = 0;
        ItemPrototype const* proto = nullptr;
        if (!who || !ExtractUInt32(&args, itemId) || !(proto = sObjectMgr.GetItemPrototype(itemId)) || !who->HasItemCount(itemId, 1, false) ||
            !proto->Spells[0].SpellId || !(proto->AllowableClass & who->GetClassMask()) || who->GetLevel() < proto->RequiredLevel)
        {
            SendSysMessage("usage: .autopilot read <leader> <member> <item id> (a book the member carries and may use)");
            SetSentErrorMessage(true);
            return false;
        }
        uint32 const spell = proto->Spells[0].SpellId;
        who->CastSpell(who, spell, true);
        who->DestroyItemCount(itemId, 1, true);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s reads %u (spell %u) (setup)", who->GetName(), itemId, spell);
        PSendSysMessage("%s reads %s (spell %u)", who->GetName(), proto->Name1, spell);
        return true;
    }
    if (action == "respawn")
    {
        Map* map = leader->GetMap();
        LoadCleared();
        uint32 done = 0;
        std::string list;
        while (char* a = ExtractArg(&args))
        {
            uint32 const guid = uint32(atoi(a));
            CreatureData const* data = sObjectMgr.GetCreatureData(guid);
            if (!guid || !data || data->position.mapId != leader->GetMapId())
                continue;
            if (map->GetPersistentState())
                map->GetPersistentState()->SaveCreatureRespawnTime(guid, 0);
            gCleared.erase(std::make_tuple(leader->GetMapId(), leader->GetInstanceId(), guid));
            if (Creature* cr = map->GetCreature(data->GetObjectGuid(guid)))
            {
                if (!cr->IsAlive())
                    cr->Respawn();
            }
            else
                map->LoadCreatureSpawn(guid);
            ++done;
            list += " " + std::to_string(guid);
        }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] %s: QA respawn of%s (setup)", leader->GetName(), list.c_str());
        PSendSysMessage("respawned %u spawn(s):%s", done, list.c_str());
        return true;
    }
    if (action == "recover")
    {
        SendSysMessage(SuiAutopilot::Recover(leader).c_str());
        return true;
    }
    // [TACTICS-SCOPE-EXEMPT: QA tool, not a tactic] Damage bench: .autopilot bench <leader> start [secs=120] [dist=18] | stop | status
    if (action == "bench")
    {
        char* modeArg = ExtractLiteralArg(&args);
        std::string const mode = modeArg ? modeArg : "status";
        std::lock_guard<std::recursive_mutex> guard(gLock);
        auto it = gPilots.find(leader->GetObjectGuid());
        if (mode == "start")
        {
            uint32 secs = 120;
            float dist = 18.0f;
            ExtractUInt32(&args, secs);
            ExtractFloat(&args, dist);
            if (it == gPilots.end() || !leader->GetMap()->IsDungeon() || !leader->GetGroup() || gBench.on ||
                leader->IsInCombat() || secs < 20 || secs > 900)
            {
                SendSysMessage("bench: needs the autopilot on for a leader in a dungeon with a group, no bench running, out of combat, 20-900 s");
                SetSentErrorMessage(true);
                return false;
            }
            // [TACTICS-SCOPE-EXEMPT: QA tool, not a tactic] An open, flat spot: within 1.5 yd of the leader's height, in his sight at the spell LoS point (feet + 1 yd)
            // and at chest height (2026-11-25: the first spot was on a rock ledge - 33 of 40 had no sight all fight).
            float o = leader->GetOrientation();
            float x = 0.0f, y = 0.0f, z = 0.0f;
            bool found = false;
            for (int a = 0; a < 16 && !found; ++a)
                for (float dd : { dist, dist - 5.0f, dist + 5.0f })
                {
                    float const ang = o + (a % 2 ? 1.0f : -1.0f) * float((a + 1) / 2) * float(M_PI) / 8.0f;
                    float cx = leader->GetPositionX() + dd * std::cos(ang), cy = leader->GetPositionY() + dd * std::sin(ang);
                    float cz = leader->GetPositionZ();
                    leader->UpdateAllowedPositionZ(cx, cy, cz);
                    if (std::fabs(cz - leader->GetPositionZ()) > 1.5f || !leader->IsWithinLOS(cx, cy, cz + 1.0f) ||
                        !leader->IsWithinLOS(cx, cy, cz + 4.0f))
                        continue;
                    x = cx; y = cy; z = cz; o = ang;
                    found = true;
                    break;
                }
            if (!found)
            {
                SendSysMessage("bench: no open flat spot 15-25 yd around the leader - move him to open ground");
                SetSentErrorMessage(true);
                return false;
            }
            Creature* dummy = leader->SummonCreature(kBenchEntry, x, y, z, o + M_PI_F, TEMPSUMMON_MANUAL_DESPAWN, 0);
            if (!dummy)
            {
                SendSysMessage("bench: summon failed");
                SetSentErrorMessage(true);
                return false;
            }
            // Ragnaros-like: his max health x40 so it never dies in the window, his armor multiplier (1.0 vs 1.2).
            // UpdateMaxHealth recomputes from UNIT_MOD_HEALTH on any stat change (the first bench died at its native 166 550).
            dummy->SetModifierValue(UNIT_MOD_HEALTH, BASE_VALUE, float(1099230u * 40u));
            dummy->SetMaxHealth(1099230u * 40u);
            dummy->SetHealth(dummy->GetMaxHealth());
            dummy->SetArmor(int32(dummy->GetArmor() / 1.2f));
            // It swings at its tank like a boss (1.2-1.6k every 2 s): tanks get their rage from being hit, healers work
            // (a pacified dummy left the warrior tanks rage-starved - damage dealers held 40-60 s under their threat).
            dummy->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_SILENCED);
            dummy->SetAttackTime(BASE_ATTACK, 2000);
            dummy->SetBaseWeaponDamage(BASE_ATTACK, MINDAMAGE, 1200.0f);
            dummy->SetBaseWeaponDamage(BASE_ATTACK, MAXDAMAGE, 1600.0f);
            dummy->SetFloatValue(UNIT_FIELD_MINDAMAGE, 1200.0f);
            dummy->SetFloatValue(UNIT_FIELD_MAXDAMAGE, 1600.0f);
            dummy->SetRooted(true);
            Pilot& pilot = it->second;
            pilot.paused = true;
            pilot.phase = Phase::Fight;
            pilot.fightMs = 0;
            ++pilot.fights;
            pilot.targetEntry = kBenchEntry;
            pilot.target.Clear();
            pilot.leaderDied = false;
            SuiRaidTelemetry::Track(leader->GetGroup());
            gBench.on = true;
            gBench.leader = leader->GetObjectGuid();
            gBench.dummy = dummy->GetObjectGuid();
            gBench.startMs = WorldTimer::getMSTime();
            gBench.secs = secs;
            dummy->SetInCombatWithZone();
            if (dummy->AI())
                dummy->AI()->AttackStart(leader);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[BENCH] %s: start fight %u, dummy %s (entry %u, lvl %u, armor %u, hp %u) %.0f yd ahead at (%.1f, %.1f, %.1f), %u s (QA, not progression; autopilot paused)",
                leader->GetName(), pilot.fights, dummy->GetName(), kBenchEntry, dummy->GetLevel(), dummy->GetArmor(),
                dummy->GetMaxHealth(), dist, x, y, z, secs);
            PSendSysMessage("bench started: fight %u, %u s, dummy %.0f yd ahead", pilot.fights, secs, dist);
            return true;
        }
        if (mode == "losmap")
        {
            float tx = 0.0f, ty = 0.0f, tz = 0.0f, h = 6.0f;
            if (!ExtractFloat(&args, tx) || !ExtractFloat(&args, ty) || !ExtractFloat(&args, tz))
            {
                SendSysMessage("usage: .autopilot bench <leader> losmap <x> <y> <z> [target height=6] (leader in the same map, the area loaded)");
                SetSentErrorMessage(true);
                return false;
            }
            ExtractFloat(&args, h);
            Map* map = leader->GetMap();
            map->ForceLoadGridsAroundPosition(tx, ty);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[BENCH] losmap around (%.1f, %.1f, %.1f), height %.1f (eye = ground + 2 yd), grid loaded %d, ground there %.1f",
                tx, ty, tz, h, int(map->IsLoaded(tx, ty)), map->GetHeight(tx, ty, tz + 30.0f));
            for (float r = 10.0f; r <= 45.0f; r += 5.0f)
            {
                std::ostringstream row;
                uint32 ground = 0, feet = 0, chest = 0;
                for (int a = 0; a < 16; ++a)
                {
                    float const ang = a * float(M_PI) / 8.0f;
                    float const x = tx + r * std::cos(ang), y = ty + r * std::sin(ang);
                    float const gz = map->GetHeight(x, y, tz + 30.0f);
                    bool const has = gz > INVALID_HEIGHT && gz > tz - 10.0f && gz < tz + 25.0f;
                    bool const f = has && map->isInLineOfSight(x, y, gz + 2.0f, tx, ty, tz + 1.0f, true);
                    bool const c = has && map->isInLineOfSight(x, y, gz + 2.0f, tx, ty, tz + h, true);
                    ground += has; feet += f; chest += c;
                    char cell[48];
                    snprintf(cell, sizeof(cell), " %d:%s%.0f%s", int(a * 22.5f), has ? "" : "~", has ? gz - tz : 0.0f, f ? "F" : c ? "c" : "-");
                    row << cell;
                }
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[BENCH] losmap r %.0f: ground %u/16, spell LoS (feet+1) %u, chest LoS %u |%s",
                    r, ground, feet, chest, row.str().c_str());
                PSendSysMessage("r %.0f: ground %u/16, spell LoS %u, chest LoS %u", r, ground, feet, chest);
            }
            return true;
        }
        if (mode == "los")
        {
            Creature* d = gBench.on ? leader->GetMap()->GetCreature(gBench.dummy) : nullptr;
            Unit* t = d ? static_cast<Unit*>(d) : leader->GetVictim();
            if (!t)
            {
                SendSysMessage("bench los: no dummy and no leader victim");
                SetSentErrorMessage(true);
                return false;
            }
            float const ground = t->GetMap()->GetHeight(t->GetPositionX(), t->GetPositionY(), t->GetPositionZ() + 5.0f);
            PSendSysMessage("bench los: target %s at z %.1f, ground %.1f, collision height %.1f, combat reach %.1f",
                t->GetName(), t->GetPositionZ(), ground, t->GetCollisionHeight(), t->GetCombatReach());
            uint32 blocked = 0, chestOnly = 0, n = 0;
            for (GroupReference* itr = leader->GetGroup() ? leader->GetGroup()->GetFirstMember() : nullptr; itr; itr = itr->next())
            {
                Player* m = itr->getSource();
                if (!m || !m->IsInWorld() || !m->IsInMap(t))
                    continue;
                ++n;
                bool const feet = m->IsWithinLOSInMap(t);
                bool const chest = m->IsWithinLOSAtPosition(m->GetPositionX(), m->GetPositionY(), m->GetPositionZ(),
                    t->GetPositionX(), t->GetPositionY(), t->GetPositionZ(), true, std::max(1.0f, t->GetCollisionHeight() * 0.5f));
                blocked += !feet;
                chestOnly += !feet && chest;
                if (!feet || !chest)
                    PSendSysMessage("  %s %.1f yd dz %.1f: spell LoS %s, chest LoS %s", m->GetName(), m->GetDistance(t),
                        m->GetPositionZ() - t->GetPositionZ(), feet ? "yes" : "NO", chest ? "yes" : "NO");
            }
            PSendSysMessage("bench los: %u members, %u fail the spell LoS, %u of them see its chest", n, blocked, chestOnly);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[BENCH] los on %s: %u members, %u fail the spell LoS (feet + 1 yd), %u of them see its chest; z %.1f ground %.1f height %.1f",
                t->GetName(), n, blocked, chestOnly, t->GetPositionZ(), ground, t->GetCollisionHeight());
            return true;
        }
        if (mode == "stop" && gBench.on)
            gBench.startMs = WorldTimer::getMSTime() - gBench.secs * 1000;   // the leader tick despawns it
        Creature* dummy = gBench.on ? leader->GetMap()->GetCreature(gBench.dummy) : nullptr;
        PSendSysMessage("bench %s%s", gBench.on ? "on" : "off",
            dummy ? (std::string(", dummy at ") + std::to_string(dummy->GetHealthPercent()) + " %").c_str() : "");
        return true;
    }
    if (action == "route" || action == "pull")
    {
        std::string const reply = SuiAutopilot::RouteCommand(leader, action, args ? std::string(args) : std::string());
        std::istringstream lines(reply);
        std::string line;
        while (std::getline(lines, line))
            SendSysMessage(line.c_str());
        return true;
    }
    if (action == "review")
    {
        char* mode = ExtractLiteralArg(&args);
        bool const on = !mode || std::string(mode) != "off";
        SuiAutopilot::SetReview(leader->GetObjectGuid(), on);
        PSendSysMessage("autopilot review stops %s: %s", on ? "on" : "off", leader->GetName());
        return true;
    }
    if (action == "off")
        SuiAutopilot::Disable(leader->GetObjectGuid());
    else if (action == "pause" || action == "resume")
        SuiAutopilot::SetPaused(leader->GetObjectGuid(), action == "pause");
    else
    {
        SendSysMessage("usage: .autopilot on|off|pause|resume <leader name> | status");
        SetSentErrorMessage(true);
        return false;
    }
    PSendSysMessage("autopilot %s: %s", action.c_str(), leader->GetName());
    return true;
}

// [TACTICS-SCOPE-EXEMPT: harness setup step (owner-approved revive/teleport setup), not a tactic]
std::string SuiAutopilot::Recover(Player* leader)
{
    std::lock_guard<std::recursive_mutex> guard(gLock);
    auto it = gPilots.find(leader->GetObjectGuid());
    if (it == gPilots.end())
        return std::string("autopilot is not on for ") + leader->GetName();
    Pilot& p = it->second;
    if (!leader->GetMap()->IsDungeon())
        return "recover: the leader is not inside an instance";
    float x = leader->GetPositionX(), y = leader->GetPositionY(), z = leader->GetPositionZ();
    if (p.hasSafe)
    {
        x = p.safeX; y = p.safeY; z = p.safeZ;
    }
    // R4W24 23:00: the last clear spot (697,-739) lay on Baron Geddon's walk - he walked into the revived raid a minute later.
    // A spot on a patrolling boss's walk is replaced by the instance entrance.
    // R4W24 00:14-00:30: the spot (775,-1121) lay within reach of Majordomo and his adds - every revive started an unpulled fight
    // 2 s later (4 wipes). A spot with an idle hostile within 45 yd is replaced by the entrance too.
    if (IdleNearPoint(leader, x, y, z, 45.0f, nullptr) > 0)
        if (AreaTriggerTeleport const* entrance = sObjectMgr.GetMapEntranceTrigger(leader->GetMapId()))
            if (entrance->destination.mapId == leader->GetMapId())
            {
                Note(p, leader, "recover: the last clear spot (%.0f, %.0f) has an idle hostile within 45 yd - the raid is revived at the entrance", x, y);
                x = entrance->destination.x; y = entrance->destination.y; z = entrance->destination.z;
            }
    if (Creature* walker = PatrolBossWalkNear(leader, x, y, z, SuiTactic::On(leader, SuiTactic::RouteRunner) ? kCampBossWalkGap : kBossWalkGap))
        if (AreaTriggerTeleport const* entrance = sObjectMgr.GetMapEntranceTrigger(leader->GetMapId()))
            if (entrance->destination.mapId == leader->GetMapId())
            {
                Note(p, leader, "recover: the last clear spot (%.0f, %.0f) is on %s's walk - the raid is revived at the entrance",
                    x, y, walker->GetName());
                x = entrance->destination.x; y = entrance->destination.y; z = entrance->destination.z;
            }
    // R4W21 09:32: revived 42 s after the wipe at a spot a loose Ancient Core Hound still walked - the leader died 19 s
    // later. Nothing fighting or walking home may be within 60 yd of the spot (the harness asks again).
    {
        std::list<Creature*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(leader, leader->GetDistance(x, y, z) + 65.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitGridObjects(leader, searcher, leader->GetDistance(x, y, z) + 65.0f);
        uint32 busy = 0;
        for (Creature* c : near)
            if (c->IsAlive() && c->IsHostileTo(leader) && (c->IsInCombat() || c->IsInEvadeMode()) &&
                c->GetDistance(x, y, z) < 60.0f)
                ++busy;
        if (busy)
            return "not yet: " + std::to_string(busy) + " hostile(s) still fighting or walking home near the spot";
        // R4W22 15:49: Ragnaros attempt 2 began at 23 % - the raid was up again before he reset, so the attempt did not count.
        // A boss nearby that is not back to full health keeps the recovery waiting (fair attempts only).
        std::list<Creature*> far;
        MaNGOS::AnyUnitInObjectRangeCheck check2(leader, leader->GetDistance(x, y, z) + 250.0f);
        MaNGOS::CreatureListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher2(far, check2);
        Cell::VisitGridObjects(leader, searcher2, leader->GetDistance(x, y, z) + 250.0f);
        for (Creature* c : far)
            if (c->IsAlive() && c->IsHostileTo(leader) && c->GetCreatureInfo()->rank == CREATURE_ELITE_WORLDBOSS &&
                c->GetHealthPercent() < 99.0f && c->GetDistance(x, y, z) < 250.0f)
                return std::string("not yet: ") + c->GetName() + " is not back to full health";
    }
    if (!leader->IsAlive())
    {
        leader->ResurrectPlayer(1.0f);
        leader->SpawnCorpseBones();
    }
    // R4W24 00:30: the just-resurrected leader's near teleport did not land - he stayed at the entrance while the raid was moved
    // to the spot and fought alone for 30 min. A full teleport.
    leader->TeleportTo(leader->GetMapId(), x, y, z, leader->GetOrientation());
    leader->SetHealth(leader->GetMaxHealth());
    leader->CombatStop(true);
    // R4W21 10:58: Regroup used the leader's position before its teleport landed - everyone was revived at the corpse
    // spot beside Firelord 56749. Every member is revived and moved to the spot itself.
    if (Group* group = leader->GetGroup())
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
        {
            Player* m = itr->getSource();
            if (!m || m == leader || !m->IsInWorld() || m->IsBeingTeleported())
                continue;
            if (!m->IsAlive())
            {
                m->ResurrectPlayer(1.0f);
                m->SpawnCorpseBones();
            }
            m->CombatStop(true);
            // judge ruling 33 (i): the recovered raid drops its last fight's target, pets too (R5W1 Magmadar retries were
            // opened by a warlock and a pet still on him)
            m->AttackStop();
            if (Pet* pet = m->GetPet())
            {
                pet->AttackStop();
                pet->CombatStop(true);
            }
            float const ring = 2.0f + float(m->GetGUIDLow() % 3) * 1.5f;
            float const ang = float(m->GetGUIDLow() % 16) * float(M_PI) / 8.0f;
            float mx = x + ring * std::cos(ang), my = y + ring * std::sin(ang), mz = z;
            m->UpdateAllowedPositionZ(mx, my, mz);
            if (m->IsInMap(leader))
                m->NearTeleportTo(mx, my, mz, leader->GetOrientation());
            else
                m->TeleportTo(leader->GetMapId(), mx, my, mz, leader->GetOrientation());
        }
    uint32 filled = 0;
    if (Group* group = leader->GetGroup())
        for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
            if (Player* m = itr->getSource())
                if (m->IsInWorld() && m->IsAlive())
                {
                    m->SetHealth(m->GetMaxHealth());
                    if (m->GetPowerType() == POWER_MANA)
                        m->SetPower(POWER_MANA, m->GetMaxPower(POWER_MANA));
                    ++filled;
                }
    p.paused = false;
    p.phase = Phase::Idle;
    p.target.Clear();
    p.planned = false;
    p.routed = false;
    p.restMs = 0;
    p.searchBackoffMs = 2000;
    p.afterRecover = true;
    Note(p, leader, "recovered after the wipe at the last clear spot (%.0f, %.0f): %u members full (setup)", x, y, filled);
    std::ostringstream out;
    out << "recovered at " << int(x) << "," << int(y) << ": " << filled << " members alive and full";
    return out.str();
}

std::string SuiAutopilot::RouteCommand(Player* leader, std::string const& action, std::string const& args)
{
    std::lock_guard<std::recursive_mutex> guard(gLock);
    auto it = gPilots.find(leader->GetObjectGuid());
    if (it == gPilots.end())
        return std::string("autopilot is not on for ") + leader->GetName();
    Pilot& p = it->second;
    std::istringstream in(args);
    std::string w;
    in >> w;
    std::ostringstream out;
    if (action == "pull")
    {
        RouteStep st;
        std::string tok;
        std::istringstream spawns(w);
        while (std::getline(spawns, tok, '+'))
            if (!tok.empty() && std::isdigit(static_cast<unsigned char>(tok[0])))
                st.spawns.push_back(uint32(std::stoul(tok)));
        if (st.spawns.empty())
            return "usage: .autopilot pull <leader> <spawn>[+<spawn>...] [x y z]   (camp = the leader's spot unless given)";
        float x, y, z;
        st.hasCamp = true;
        if (in >> x >> y >> z)
        {
            st.cx = x; st.cy = y; st.cz = z;
        }
        else
        {
            st.cx = leader->GetPositionX(); st.cy = leader->GetPositionY(); st.cz = leader->GetPositionZ();
        }
        st.id = "order" + std::to_string(++p.orderCount);
        gOrders[leader->GetObjectGuid()] = st;
        p.orderPending = true;
        if (p.routeRecord)
        {
            RouteStep rec = st;
            rec.id = "r" + std::to_string(gRecorded[leader->GetMapId()].size() + 1);
            gRecorded[leader->GetMapId()].push_back(rec);
            SaveRecorded();
        }
        Note(p, leader, "pull order %s: %s - camp (%.0f, %.0f)%s", st.id.c_str(), w.c_str(), st.cx, st.cy,
            p.routeRecord ? " (recorded)" : "");
        out << "pull order " << st.id << " queued: " << w << " camp " << int(st.cx) << "," << int(st.cy)
            << (p.routeRecord ? " (recorded)" : "");
        return out.str();
    }
    if (w == "reload")
        LoadRoute(true);
    else if (w == "on")
    {
        LoadRoute(true);
        p.routeOn = true;
        p.routeIdx = 0;
        p.walkerBlocks.clear();   // judge ruling 100 (A): a new night
        p.ambushGiveUps.clear();   // ruling 144 (3): a new night
        p.routeSkippedIds.clear();   // ruling 155 (1): a new night
        p.walkerFirst = 0;
        p.departHold.clear();     // judge ruling 104
        p.departFlips.clear();
        p.stepRetryMs.clear();
        p.noTagWalkers.clear();   // judge ruling 105
        p.restoreLogged.clear();
        p.walkVia = false;        // judge ruling 129
        p.walkNext = 0;
        p.walkNextCount.clear();
        p.walkRestore.clear();
        p.walkerOfStep.clear();
    }
    else if (w == "off")
        p.routeOn = false;
    else if (w == "record")
        p.routeRecord = true;
    else if (w == "norecord")
        p.routeRecord = false;
    else if (w == "skip")
        ++p.routeIdx;
    else if (w == "goto")
    {
        size_t n = 0;
        if (in >> n && n > 0)
            p.routeIdx = n - 1;
    }
    else if (!w.empty() && w != "status")
        return "usage: .autopilot route <leader> on|off|record|norecord|reload|skip|goto N|status";
    LoadRoute();
    auto r = gRoute.find(leader->GetMapId());
    size_t const total = r == gRoute.end() ? 0 : r->second.size();
    out << "route " << (p.routeOn ? "ON" : "off") << (p.routeRecord ? " recording" : "") << " map " << leader->GetMapId()
        << ": step " << std::min(p.routeIdx + 1, total) << "/" << total;
    if (r != gRoute.end() && p.routeIdx < total)
    {
        RouteStep const& st = r->second[p.routeIdx];
        out << " (" << st.id << ": pull";
        for (uint32 g : st.spawns)
            out << ' ' << g;
        out << (st.planner ? ", planner" : "") << ")";
        if (!st.note.empty())
            out << " - " << st.note;
    }
    if (p.orderPending)
        out << "\norder pending: " << gOrders[leader->GetObjectGuid()].id;
    if (p.routeRecord)
        out << "\nrecorded so far: " << gRecorded[leader->GetMapId()].size() << " orders";
    return out.str();
}

void SuiAutopilot::RemapInstances(std::map<uint32, uint32> const& oldToNew)
{
    std::lock_guard<std::recursive_mutex> guard(gLock);
    std::vector<std::tuple<uint32, uint32, uint32>> kept;
    uint32 dropped = 0;
    {
        std::ifstream in(ClearedPath());
        uint32 map = 0, instance = 0, guid = 0;
        while (in >> map >> instance >> guid)
        {
            auto it = oldToNew.find(instance);
            if (it == oldToNew.end())
                ++dropped;
            else
                kept.emplace_back(map, it->second, guid);
        }
    }
    std::ofstream out(ClearedPath(), std::ios::trunc);
    for (auto const& row : kept)
        out << std::get<0>(row) << ' ' << std::get<1>(row) << ' ' << std::get<2>(row) << '\n';
    gCleared.clear();
    gClearedLoaded = false;
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AUTOPILOT] cleared spawns renumbered with their instances: %u kept, %u dropped (instance gone)",
        uint32(kept.size()), dropped);
}

void SuiAutopilot::NoteKill(Unit* killer, Unit* victim)
{
    if (!killer || !victim || !victim->IsCreature())
        return;
    Creature* c = static_cast<Creature*>(victim);
    if (!c->HasStaticDBSpawnData() || !c->GetDBTableGUIDLow())
        return;
    // A creature that finishes itself after our fight (a pack whose last one down takes the rest
    // with it - Core Hounds) is our kill too: it came back after a restart and was fought again.
    Player* player = nullptr;
    if (killer == victim)
    {
        player = c->GetLootRecipient();
        if (!player && c->GetVictim())
            player = c->GetVictim()->GetCharmerOrOwnerPlayerOrPlayerItself();
    }
    else
        player = killer->GetCharmerOrOwnerPlayerOrPlayerItself();
    if (!player || !player->GetGroup())
        return;
    std::lock_guard<std::recursive_mutex> guard(gLock);
    if (gPilots.empty())
        return;
    bool ours = false;
    for (auto const& pair : gPilots)
        if (Player* leader = Find(pair.first))
            if (leader->GetGroup() == player->GetGroup())
                ours = true;
    if (!ours)
        return;
    LoadCleared();
    if (c->IsWorldBoss() ||
        !gCleared.insert(std::make_tuple(c->GetMapId(), c->GetInstanceId(), c->GetDBTableGUIDLow())).second)
        return;
    std::ofstream out(ClearedPath(), std::ios::app);
    out << c->GetMapId() << ' ' << c->GetInstanceId() << ' ' << c->GetDBTableGUIDLow() << '\n';
}
