/*
 * AiBotAIMovement.cpp — movement & pathing for the autonomous AI bot.
 *
 * Split from the monolithic AiBotAI.cpp. THIS TU holds the movement domain:
 *   - StopMoving / DoRandomWander
 *   - IsPathSafe (corridor creature-level scan)
 *   - chunked pathing (ClearStoredPath / StartNextPathChunk)
 *   - MoveToDestination (seam-cross / nudge / ring / off-mesh snap / chunk dispatch)
 *   - FindNearestNavmeshPoint (Detour findNearestPoly) + ReGroundZ (the float-maroon fix)
 *   - RecordNavBoundary / FindNavBoundaryNear (learned cave-portal seams)
 *   - Corner-smoothing pass (SmoothPathCorners) — 2026-07-01, see Movement/AiBotPathSmoothing.h
 *     for the tight-fillet geometry design and Movement/AiBotMovementGenerators.h for how a
 *     smoothed point sequence reaches the spline (MotionMaster::Mutate is private;
 *     AiBotMovementIssuer is the one friended caller that can push a custom generator).
 *     NOTE (2026-07-01, same day): a wide-bow technique was tried alongside the tight fillet and
 *     rolled back after it produced bots pathing through walls/floors live — the on-mesh validation
 *     it depended on only checked X/Y distance to the matched navmesh point, never Z, so a bow
 *     candidate near a building could validate against a polygon on the wrong floor entirely. The
 *     tight fillet alone doesn't have this exposure (every point is geometrically bounded inside a
 *     small triangle anchored at Detour's own already-validated vertex — it cannot reach off-mesh
 *     terrain the way an open-ended bow can), which is why this file only uses that technique now.
 *     The wide-bow code still exists, inert, in AiBotPathSmoothing.h/.cpp if it's worth revisiting
 *     later with a real 3D validation pass.
 *
 * All members of AiBotAI; cross-TU calls (BridgeSendEvent, RecordNavBoundary's peers,
 * ConvertMoveToGrindInPlace) resolve against the Bridge / Grind sibling TUs at link time.
 */

#include "AiBotAIMain.h"
#include "Movement/AiBotMovementGenerators.h"
#include "Movement/AiBotPathSmoothing.h"
#include "AiBotCircuit.h" // [CIRCUIT] probe macros + fold contract (CIRCUIT_BOARD.md)
#include "SuiPossess.h"   // [SUI] a possessed bot never auto-sidesteps
#include "Player.h"
#include <cstring>
#include <cstdio>
#include "Group.h"
#include "CreatureAI.h"
#include "Log.h"
#include "MotionMaster.h"
#include "ObjectMgr.h"
#include "PlayerBotMgr.h"
#include "Opcodes.h"
#include "WorldPacket.h"
#include "World.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "Chat.h"
#include "BattleGround.h"
#include "TargetedMovementGenerator.h"
#include "QuestDef.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "CellImpl.h"
#include "Server/Packets/Channel.h"
#include "ChannelMgr.h"
#include "Bag.h"
#include "PathFinder.h"
#include "MoveMap.h"   // MMAP::MMapFactory for the navmesh nearest-poly query
#include <ctime>
#include <set>
#include <string>
#include <fstream>
#include <algorithm>

// ============================================================
// [TRACE] Per-bot movement trace arming — file-driven, deliberately dependency-free.
//
// Reads AIBOT_TRACE_LIST_FILE (cwd = run/bin) at most once every
// AIBOT_TRACE_LIST_RELOAD_SEC: one bot name per line, "*" on a line arms the whole fleet,
// blank lines and lines starting with '#' ignored, matching case-insensitive. Missing file
// = nothing armed = zero trace output, which is the shipped default.
//
// WHY A FILE and not a bridge command: it needs no C#, no BridgeHandle*, no protocol change
// and no restart — arm a bot with `echo Gerkoxyx > run/bin/aibot_trace.txt`, disarm with
// `: > run/bin/aibot_trace.txt`, both live. The bridge command can come later and just
// write the same file; the read side never changes.
// ============================================================
namespace
{
    std::set<std::string> s_aibotTraceNames;
    bool   s_aibotTraceAll  = false;
    time_t s_aibotTraceLoad = 0;

    std::string AiBotTraceLower(std::string v)
    {
        std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return (char)::tolower(c); });
        return v;
    }

    void AiBotTraceReloadIfStale()
    {
        time_t const now = time(nullptr);
        if (s_aibotTraceLoad != 0 && (now - s_aibotTraceLoad) < AIBOT_TRACE_LIST_RELOAD_SEC)
            return;   // cb:fold trace-list log machinery, no bot context
        s_aibotTraceLoad = now;

        s_aibotTraceNames.clear();
        s_aibotTraceAll = false;

        std::ifstream in(AIBOT_TRACE_LIST_FILE);
        if (!in.is_open())
            return;   // no file = nothing armed. Not an error, it is the default.   // cb:fold trace-list log machinery, no bot context

        std::string line;
        while (std::getline(in, line))
        {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                line.pop_back();
            size_t const first = line.find_first_not_of(" \t");
            if (first == std::string::npos)
                continue;   // cb:fold trace-list log machinery, no bot context
            line = line.substr(first);
            if (line[0] == '#')
                continue;   // cb:fold trace-list log machinery, no bot context
            if (line == "*")
            {   // cb:fold trace-list log machinery, no bot context
                s_aibotTraceAll = true;
                continue;
            }
            s_aibotTraceNames.insert(AiBotTraceLower(line));
        }
    }

    bool AiBotTraceIsArmed(char const* botName)
    {
        AiBotTraceReloadIfStale();
        if (s_aibotTraceAll)
            return true;   // cb:fold trace-list log machinery, no bot context
        if (!botName || !*botName || s_aibotTraceNames.empty())
            return false;   // cb:fold trace-list log machinery, no bot context
        return s_aibotTraceNames.find(AiBotTraceLower(botName)) != s_aibotTraceNames.end();
    }
}

void AiBotAI::StopMoving()
{
    // Explicit movement teardown is terminal for a manual NPC approach. This
    // central seam covers RTS ORDER_STOP / ORDER_LINK and sibling-TU callers;
    // command handlers that know the newer owner cancel first with a more
    // specific source, so this becomes a no-op and cannot double-emit.
    CancelPendingNpcInteraction("stop_moving");

    // [SUI] Fix B: Clear() finalizes the in-flight point generator synchronously, and the base
    // Finalize fires MovementInform as a FALSE arrival at the abandoned destination. Latch the
    // guard (save/restore for re-entrancy) so the AIBOT_POINT_TASK_DEST handler ignores that
    // re-entrant, non-arrival callback instead of re-pathing the stale dest.
    bool const prevSuppress = m_suiSuppressArrival;
    m_suiSuppressArrival = true;
    me->StopMoving();
    me->GetMotionMaster()->Clear();
    // MotionMaster::Clear synchronously finalized every removed generator. A bridge task
    // replacement (including one deferred through combat) can safely release its broader guard.
    m_suppressTaskDestInform = false;
    me->GetMotionMaster()->MoveIdle();
    m_suiSuppressArrival = prevSuppress;
}

// [SUI] Fix A: issue at most one coalesced RTS move per tick. ORDER_MOVE stashes the newest
// destination (QueueSuiRtsMove); this drains it once per UpdateAI tick so a flood of move packets
// cannot each trigger a full pathfind + spline restart. A plain move replaces any queued RTS
// waypoint chain, exactly as the old inline ORDER_MOVE did.
void AiBotAI::ConsumePendingSuiRtsMove()
{
    if (!m_suiPendingMove)
        return; // cb:fold high-frequency coalescer no-op; the pending drain is observed below
    m_suiPendingMove = false;
    if (!me || !me->IsInWorld() || me->IsBeingTeleported())
    {
        CB_HIT(me ? me->GetGUIDLow() : 0, "cpp-move: queued RTS move discarded, actor unavailable");
        return;
    }
    SuiClearWaypoints();
    float dx = m_suiPendingMoveX, dy = m_suiPendingMoveY, dz = m_suiPendingMoveZ;
    if (!SuiValidateOrderDest(dx, dy, dz))
        return;
    char json[192];
    snprintf(json, sizeof(json),
        "{\"type\":\"MOVE_TO\",\"payload\":{\"mapId\":%u,\"x\":%.2f,\"y\":%.2f,\"z\":%.2f}}",
        me->GetMapId(), dx, dy, dz);
    SuiInjectCommandLine(json);
}

// ============================================================
// PHASE 1: Random wander when idle
// ============================================================

void AiBotAI::DoRandomWander()
{
    if (me->IsMoving() || me->IsInCombat())
    {
        CB_HIT(me->GetGUIDLow(), "cpp-move: wander skip, moving or in combat");
        return;
    }

    // [SUI] An RTS-commanded or enlisted bot stands where it was told; no idle stroll.
    if (m_suiRtsHold || IsSuiConscripted())
    {
        CB_HIT(me->GetGUIDLow(), "cpp-move: wander skip, rts hold or conscripted");
        return;
    }

    if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != IDLE_MOTION_TYPE)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-move: wander skip, not idle motion");
        return;
    }

    // Wander to a random nearby point every 10-20 seconds
    if (m_wanderTimer > 0)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-move: wander skip, timer pending", m_wanderTimer);
        return;
    }

    m_wanderTimer = urand(10000, 20000);

    float x, y, z;
    me->GetRandomPoint(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), 15.0f, x, y, z);
    MovePointRun(AIBOT_POINT_WANDER, x, y, z);
}

// ============================================================
// [SUI] Party spacing (owner 2026-08-28)
// ============================================================
// A party bot must not STAND inside a fellow group member (or inside the
// owner). Not collision — a deliberate, rate-limited sidestep: whenever an
// idle bot finds a group member closer than the spacing radius on its own
// floor, it steps to open ground just outside it. Runs for RTS-held and
// conscripted bots too — a group ordered to one clicked point is exactly when
// the pile-up happens — and the step is small enough that "stand where told"
// stays honest. The step routes through MovePointRun, so the wall-clip guard
// and pathfinding apply; an unwalkable sidestep is refused and retried on the
// next crowded tick, never shortcut through geometry.

bool AiBotAI::DoPartyUnstack()
{
    if (!me || !me->IsInWorld() || me->IsMoving() || me->IsInCombat() || me->IsDead())
        return false;
    if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != IDLE_MOTION_TYPE)
        return false;
    if (me->IsNonMeleeSpellCasted(false))
        return false;
    if (SuiPossess::IsSuiPossessed(me))
        return false;   // the player's hands are on this body
    if (m_unstackTimer > 0)
        return false;   // cb:fold spacing throttle pending

    Group* group = me->GetGroup();
    if (!group)
        return false;

    float const spacing = 1.6f;
    float const spacingSq = spacing * spacing;
    float pushX = 0.f, pushY = 0.f;
    int crowded = 0;
    bool realPartyGroup = false;

    for (GroupReference* itr = group->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* member = itr->getSource();
        if (!member || member == me || !member->IsInWorld() ||
            member->GetMapId() != me->GetMapId() || member->IsDead())
            continue;
        if (member->GetSession() && !member->GetSession()->GetBot())
            realPartyGroup = true;   // this is the owner's CRPG party, not a bot pack

        float dx = me->GetPositionX() - member->GetPositionX();
        float dy = me->GetPositionY() - member->GetPositionY();
        float dz = me->GetPositionZ() - member->GetPositionZ();
        if (dz * dz > 9.0f)
            continue;   // a floor apart is not stacking
        float distSq = dx * dx + dy * dy;
        if (distSq > spacingSq)
            continue;   // cb:fold neighbour outside spacing radius

        ++crowded;
        float dist = sqrtf(distSq);
        if (dist > 0.05f)
        {
            // Closer neighbours push harder; direction is away from each.
            float w = (spacing - dist) / (dist * spacing);
            pushX += dx * w;
            pushY += dy * w;
        }
    }

    if (!crowded || !realPartyGroup)
        return false;

    // Re-check soon whichever way the step goes, but never thrash: the timer is
    // consumed by the ATTEMPT, so a refused (unwalkable) sidestep waits too.
    m_unstackTimer = urand(1200, 2200);

    float dirX, dirY;
    float len = sqrtf(pushX * pushX + pushY * pushY);
    if (len > 0.01f)
    {
        dirX = pushX / len;
        dirY = pushY / len;
    }
    else
    {
        // Dead centre of the pile (or exactly co-located): a deterministic
        // per-bot angle so two bots on the same spot pick different exits.
        float angle = (float)(me->GetGUIDLow() % 12) * (M_PI_F / 6.0f);
        dirX = cosf(angle);
        dirY = sinf(angle);
    }

    float step = spacing + 0.6f;
    float tx = me->GetPositionX() + dirX * step;
    float ty = me->GetPositionY() + dirY * step;
    float tz = me->GetPositionZ();
    me->UpdateGroundPositionZ(tx, ty, tz);
    if (!MovePointRun(AIBOT_POINT_WANDER, tx, ty, tz, false))
    {
        CB_HIT(me->GetGUIDLow(), "cpp-move: unstack sidestep refused (no path)");
        return false;
    }
    CB_HITV(me->GetGUIDLow(), "cpp-move: unstack sidestep issued", (uint32)crowded);
    return true;
}

bool AiBotAI::IsPathSafe(float destX, float destY, float destZ,
                          float &unsafeX, float &unsafeY, float &unsafeZ,
                          uint32 &dangerLevel)
{
    if (!me || !me->IsInWorld() || !me->GetMap())
    {
        CB_HIT(me ? me->GetGUIDLow() : 0, "cpp-path: safety unverifiable, allowing move");
        return true; // can't validate — allow the move
    }

    uint32 botLevel = me->GetLevel();
    // A party walks one road: everybody in it is judged by its highest level, or the youngest is left standing (FAULTS 57).
    uint32 judgedLevel = botLevel;
    if (NormalRules())
        if (Group* party = me->GetGroup())
            for (GroupReference* itr = party->GetFirstMember(); itr != nullptr; itr = itr->next())
                if (Player const* member = itr->getSource())
                    judgedLevel = std::max(judgedLevel, uint32(member->GetLevel()));
    // ... and may dare a little more than one alone; the watch on the road weighs what is really there (FAULTS 70).
    uint32 maxSafeLevel = judgedLevel + (!NormalRules() ? 3 : m_normal.risky ? 6 : me->GetGroup() ? 5 : 3);   // the brain's WalkRiskCeil
    uint32 myMapId = me->GetMapId();
    bool isRtsCommand = m_currentTask.isRtsCommand;

    // Cache bot faction template for hostility checks
    FactionTemplateEntry const* botFTE = me->GetFactionTemplateEntry();

    // ── 1. Generate the real mmap path ──
    PathInfo path(me);
    path.calculate(destX, destY, destZ);

    PathType pType = path.getPathType();
    if (pType & PATHFIND_NOPATH)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: safety precheck NOPATH, allowing move");
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-PATH] %s: NOPATH to (%.1f, %.1f, %.1f) — allowing (not a safety issue)",
            me->GetName(), destX, destY, destZ);
        return true;
    }

    PointsArray const& points = path.getPath();
    if (points.empty())
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: safety path empty, allowing move");
        return true;
    }

    // ── 2. Walk waypoints, check creature spawns ──
    // Points are ~6yd apart. Check every 3rd = every ~18yd.
    // 30yd radius covers typical aggro range.
    uint32 const STEP = 3;
    float const CHECK_RADIUS_SQ = 30.0f * 30.0f;

    CreatureDataMap const& allSpawns = sObjectMgr.GetCreatureDataMap();

    for (uint32 i = 0; i < (uint32)points.size(); i += STEP)
    {
        Vector3 const& pt = points[i];

        // [NORMAL-RULES] Whoever already stands among the strong ones is not kept there by them: the way is judged from 45 yards on.
        if (NormalRules() && me->GetDistance2d(pt.x, pt.y) < 45.f)
            continue;

        for (auto const& pair : allSpawns)
        {
            CreatureData const& data = pair.second;

            // Wrong map — skip
            if (data.position.mapId != myMapId)
                continue;   // cb:fold hot per-spawn scan filter

            // Fast 2D distance squared
            float dx = data.position.x - pt.x;
            float dy = data.position.y - pt.y;
            float distSq = dx * dx + dy * dy;
            if (distSq > CHECK_RADIUS_SQ)
                continue;   // cb:fold hot per-spawn scan filter

            // Look up creature template for level
            uint32 entry = data.creature_id[0];
            if (entry == 0)
                continue;   // cb:fold hot per-spawn scan filter

            CreatureInfo const* cInfo = sObjectMgr.GetCreatureTemplate(entry);
            if (!cInfo)
                continue;   // cb:fold hot per-spawn scan filter

            // Skip level-0 triggers/objects
            if (cInfo->level_max == 0)
                continue;   // cb:fold hot per-spawn scan filter

            // Skip critters (rabbits, squirrels, etc.)
            if (cInfo->type == CREATURE_TYPE_CRITTER)
                continue;   // cb:fold hot per-spawn scan filter
            if (NormalRules() && (cInfo->rank == CREATURE_ELITE_RARE || cInfo->rank == CREATURE_ELITE_RAREELITE))
                continue;   // cb:fold hot per-spawn scan filter

            // Skip service NPCs (vendors, trainers, quest givers, etc.)
            if (cInfo->npc_flags & (UNIT_NPC_FLAG_VENDOR | UNIT_NPC_FLAG_TRAINER |
                                    UNIT_NPC_FLAG_QUESTGIVER | UNIT_NPC_FLAG_FLIGHTMASTER |
                                    UNIT_NPC_FLAG_INNKEEPER | UNIT_NPC_FLAG_BANKER |
                                    UNIT_NPC_FLAG_AUCTIONEER | UNIT_NPC_FLAG_STABLEMASTER))
                continue;   // cb:fold hot per-spawn scan filter

            // Skip non-aggressive creatures (won't aggro the bot)
            if (cInfo->flags_extra & CREATURE_FLAG_EXTRA_NO_AGGRO)
                continue;   // cb:fold hot per-spawn scan filter

            // [FINDING_020] Skip creatures that cannot fight players at all: IMMUNE_TO_PC (applies
            // UNIT_FLAG_IMMUNE_TO_PLAYER on spawn) / UNINTERACTIBLE (UNIT_FLAG_NOT_SELECTABLE). The live
            // case: "Pat's Snowcloud Guy" (15730, faction 114, L60, static_flags1=0x266) stands inside the
            // Menethil inn and flagged EVERY path to the innkeeper / Red Jack Flint / vendors UNSAFE for the
            // whole L16-22 Wetlands cohort (57 PATH_UNSAFE / 5 min) — a holiday prop, not a threat.
            if (cInfo->static_flags1 & (CREATURE_STATIC_FLAG_IMMUNE_TO_PC | CREATURE_STATIC_FLAG_UNINTERACTIBLE))
                continue;   // cb:fold hot per-spawn scan filter

            // Skip invisible triggers
            if (cInfo->flags_extra & CREATURE_FLAG_EXTRA_INVISIBLE)
                continue;   // cb:fold hot per-spawn scan filter

            // Skip creatures not hostile to the bot (guards, friendly faction NPCs)
            FactionTemplateEntry const* creatureFTE = sObjectMgr.GetFactionTemplateEntry(cInfo->faction);
            if (creatureFTE && botFTE && !creatureFTE->IsHostileTo(*botFTE))
                continue;   // cb:fold hot per-spawn scan filter

            // ── Level check ──
            if (cInfo->level_max > maxSafeLevel)
            {
                if (isRtsCommand)
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                             "[AIBOT-PATH] %s: RTS override — allowing unsafe waypoint "
                             "(%.1f, %.1f, %.1f) '%s' (entry=%u) lvl %u-%u, bot lvl %u (safe<=%u)",
                             me->GetName(), pt.x, pt.y, pt.z, cInfo->name.c_str(), entry, cInfo->level_min, cInfo->level_max, botLevel, maxSafeLevel);
                }
                else
                {
                    CB_HITV(me->GetGUIDLow(), "cpp-path: corridor UNSAFE, hostile level on path", cInfo->level_max);

                    unsafeX = pt.x;
                    unsafeY = pt.y;
                    unsafeZ = pt.z;
                    dangerLevel = cInfo->level_max;

                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                             "[AIBOT-PATH] %s: UNSAFE at waypoint %u/%u (%.1f, %.1f, %.1f) — "
                             "'%s' (entry=%u) lvl %u-%u, bot lvl %u (safe<=%u)",
                             me->GetName(), i, (uint32)points.size(), pt.x, pt.y, pt.z, cInfo->name.c_str(), entry, cInfo->level_min, cInfo->level_max, botLevel, maxSafeLevel);

                    return false;
                }
            }
        }
    }

    // ── 3. Also check the final waypoint if not already checked by STEP ──
    uint32 lastIdx = (uint32)points.size() - 1;
    if (lastIdx > 0 && (lastIdx % STEP != 0))
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: checking final waypoint off-step");
        Vector3 const& pt = points[lastIdx];

        for (auto const& pair : allSpawns)
        {
            CreatureData const& data = pair.second;
            if (data.position.mapId != myMapId)
                continue;   // cb:fold hot per-spawn scan filter

            float dx = data.position.x - pt.x;
            float dy = data.position.y - pt.y;
            if (dx * dx + dy * dy > CHECK_RADIUS_SQ)
                continue;   // cb:fold hot per-spawn scan filter

            uint32 entry = data.creature_id[0];
            if (entry == 0)
                continue;   // cb:fold hot per-spawn scan filter

            CreatureInfo const* cInfo = sObjectMgr.GetCreatureTemplate(entry);
            if (!cInfo || cInfo->level_max == 0 || cInfo->type == CREATURE_TYPE_CRITTER)
                continue;   // cb:fold hot per-spawn scan filter
            if (cInfo->static_flags1 & (CREATURE_STATIC_FLAG_IMMUNE_TO_PC | CREATURE_STATIC_FLAG_UNINTERACTIBLE))
                continue;   // cb:fold hot per-spawn scan filter
            if (NormalRules() && (cInfo->rank == CREATURE_ELITE_RARE || cInfo->rank == CREATURE_ELITE_RAREELITE))
                continue;   // cb:fold hot per-spawn scan filter
            if (cInfo->npc_flags & (UNIT_NPC_FLAG_VENDOR | UNIT_NPC_FLAG_TRAINER |
                                    UNIT_NPC_FLAG_QUESTGIVER | UNIT_NPC_FLAG_FLIGHTMASTER |
                                    UNIT_NPC_FLAG_INNKEEPER | UNIT_NPC_FLAG_BANKER |
                                    UNIT_NPC_FLAG_AUCTIONEER | UNIT_NPC_FLAG_STABLEMASTER))
                continue;   // cb:fold hot per-spawn scan filter
            if (cInfo->flags_extra & (CREATURE_FLAG_EXTRA_NO_AGGRO | CREATURE_FLAG_EXTRA_INVISIBLE))
                continue;   // cb:fold hot per-spawn scan filter

            // Skip creatures not hostile to the bot (guards, friendly faction NPCs)
            FactionTemplateEntry const* creatureFTE = sObjectMgr.GetFactionTemplateEntry(cInfo->faction);
            if (creatureFTE && botFTE && !creatureFTE->IsHostileTo(*botFTE))
                continue;   // cb:fold hot per-spawn scan filter

            if (cInfo->level_max > maxSafeLevel)
            {
                if (m_currentTask.isRtsCommand)
                {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                             "[AIBOT-PATH] %s: RTS override - allowing unsafe destination "
                             "(%.1f, %.1f, %.1f) '%s' (entry=%u) lvl %u-%u",
                             me->GetName(), pt.x, pt.y, pt.z, cInfo->name.c_str(), entry, cInfo->level_min, cInfo->level_max);
                }
                else
                {
                    CB_HITV(me->GetGUIDLow(), "cpp-path: dest UNSAFE, hostile level at dest", cInfo->level_max);
                    unsafeX = pt.x;
                    unsafeY = pt.y;
                    unsafeZ = pt.z;
                    dangerLevel = cInfo->level_max;
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                             "[AIBOT-PATH] %s: UNSAFE at dest (%.1f, %.1f, %.1f) — "
                             "'%s' (entry=%u) lvl %u-%u",
                             me->GetName(), pt.x, pt.y, pt.z, cInfo->name.c_str(), entry, cInfo->level_min, cInfo->level_max);
                    return false;
                }
            }
        }
    }

    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
        "[AIBOT-PATH] %s: path SAFE — %u waypoints to (%.1f, %.1f, %.1f)",
        me->GetName(), (uint32)points.size(), destX, destY, destZ);

    return true;
}

void AiBotAI::ClearStoredPath()
{
    m_pathWaypoints.clear();
    m_pathIndex = 0;
}

// ============================================================
// StartNextPathChunk
//
// Walks forward through m_pathWaypoints starting at m_pathIndex, accumulating distance
// between consecutive waypoints, until AIBOT_PATH_CHUNK_DIST (~200yd) or the end of the
// path. The entire chunk's point sequence is handed to AiBotMovementIssuer::IssueSmoothedPath,
// which splines through it directly (Movement::MoveSplineInit::MovebyPath) rather than
// collapsing to a single MovePoint target that would trigger PointMovementGenerator's own
// internal re-pathfind and discard the smoothed points m_pathWaypoints already holds.
// ============================================================

bool AiBotAI::StartNextPathChunk()
{
    if (m_pathWaypoints.empty() || m_pathIndex >= (uint32)m_pathWaypoints.size())
    {
        CB_HIT(me->GetGUIDLow(), "cpp-move: no next chunk, stored path exhausted");
        return false;
    }

    float accumulated = 0.0f;
    uint32 startIdx = m_pathIndex;
    uint32 targetIdx = m_pathIndex;

    for (uint32 i = m_pathIndex; i + 1 < (uint32)m_pathWaypoints.size(); ++i)
    {
        float dx = m_pathWaypoints[i + 1].x - m_pathWaypoints[i].x;
        float dy = m_pathWaypoints[i + 1].y - m_pathWaypoints[i].y;
        float dz = m_pathWaypoints[i + 1].z - m_pathWaypoints[i].z;
        float segDist = sqrtf(dx * dx + dy * dy + dz * dz);
        accumulated += segDist;
        targetIdx = i + 1;

        if (accumulated >= AIBOT_PATH_CHUNK_DIST)
        {
            CB_HITV(me->GetGUIDLow(), "cpp-move: chunk cut at distance cap", accumulated);
            break;
        }
    }

    Vector3 const& target = m_pathWaypoints[targetIdx];
    PointsArray chunkPoints(m_pathWaypoints.begin() + startIdx, m_pathWaypoints.begin() + targetIdx + 1);

    m_pathIndex = targetIdx;

    bool isFinalChunk = (targetIdx >= (uint32)m_pathWaypoints.size() - 1);

    // ── Travel-speed pin (2026-06-23) ── unchanged rationale/values.
    float const runSpeed = me->GetSpeed(MOVE_RUN);
    float const runRate  = me->GetSpeedRate(MOVE_RUN);
    float       useSpeed = runSpeed;
    if (useSpeed > 9.0f)   // vanilla on-foot run = 7.0; >9 (>~1.3x) is not legit for these L1-5 bots
    {
        CB_HITV(me->GetGUIDLow(), "cpp-move: travel speed pinned to 7", useSpeed);
        useSpeed = 7.0f;
    }

    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
        "[AIBOT-PATH] %s: chunk smoothed-path to waypoint %u/%u (%.1f, %.1f, %.1f) "
        "accumulated=%.0fyd points=%u runSpeed=%.1f rate=%.2f useSpeed=%.1f %s",
        me->GetName(), targetIdx, (uint32)m_pathWaypoints.size(),
        target.x, target.y, target.z,
        accumulated, (uint32)chunkPoints.size(), runSpeed, runRate, useSpeed,
        isFinalChunk ? "[FINAL]" : "");

    if (NormalRules() && (NormalSurface(chunkPoints) || NormalWet(chunkPoints))) useSpeed = std::min(useSpeed, me->GetSpeed(MOVE_SWIM));
    bool const latched = m_suiSuppressArrival;
    if (NormalRules()) m_suiSuppressArrival = true;
    AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_TASK_DEST, chunkPoints, MOVE_NONE, useSpeed);
    m_suiSuppressArrival = latched;

    return true;
}

// ============================================================
// MoveToDestination
//
// OFF-MESH START recovery (2026-06-22): before failing a leg, snap the bot onto the
// nearest navmesh poly and re-path from there if the bot itself is standing off-mesh.
//
// PATH-SMOOTHING JOURNEY SEED (2026-07-01): rolled fresh only when the incoming
// destination genuinely differs from what was last dispatched — see the block right
// after the in-combat early-return. Deliberately NOT re-rolled on internal recursive
// re-entry or a rapid external re-issue of the same leg (both observed live); re-rolled
// on any genuinely new destination.
//
// Corner smoothing (SmoothPathCorners — tight fillet only, see that method) is applied
// once, right before the point sequence is handed to either the short-leg or chunked
// dispatch path.
// ============================================================

void AiBotAI::MoveToDestination(float destX, float destY, float destZ, bool stopCurrentMovement)
{
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-MOVE] %s MoveToDestination RTS=%s combat=%s dest=(%.1f %.1f %.1f)", me->GetName(), m_currentTask.isRtsCommand ? "YES" : "NO", me->IsInCombat() ? "YES" : "NO", destX, destY, destZ);

    if (me->IsInCombat() && !m_currentTask.isRtsCommand)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-move: in combat, deferring MOVE_TO, task armed for resume");
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-BRIDGE] %s: in combat, deferring MOVE_TO (task armed for resume)", me->GetName());
        // A fresh MOVE_TO received in combat must leave a RESUMABLE task. Previously this
        // returned without setting m_currentTask.type, so the command was silently dropped:
        // BridgeHandleMoveTo stashes the creatureEntry/kill hints, but it is THIS method that
        // promotes the task to TASK_MOVE_TO. Bailing before that promotion left type at
        // TASK_IDLE (post-Clear from the prior leg), so UpdateAI's out-of-combat resume block
        // never re-issued the move — the bot stood with a stale creatureEntry until C#'s 120s
        // objective deadline shelved the quest. Arm the task here; the OOC TASK_MOVE_TO block
        // (approach scan / re-path) drives it the instant combat ends.
        m_currentTask.type = TASK_MOVE_TO;
        m_currentTask.x = destX;
        m_currentTask.y = destY;
        m_currentTask.z = destZ;
        return;
    }

    if (me->IsInCombat() && m_currentTask.isRtsCommand)
    {
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-BRIDGE] %s: RTS MOVE_TO overriding combat movement lock", me->GetName());
    }

    // ── PATH-SMOOTHING JOURNEY SEED ──
    // Rolls fresh ONLY when the incoming destination differs from what we last dispatched to,
    // beyond AIBOT_JOURNEY_DEST_EPSILON. This deliberately treats every internal recursive re-entry
    // below (off-mesh re-tare, spawn-port recovery, outbound seam escape — all of which recurse with
    // the SAME destX/destY/destZ params this call received) as the SAME journey, and — just as
    // importantly — a rapid back-to-back re-issue of an unchanged destination from OUTSIDE this
    // method (observed live) as the same journey too. A genuinely new destination (new quest leg,
    // new errand, even a return trip to a coordinate visited long ago) rolls fresh.
    {
        bool isNewJourney = !m_hasDispatchedDest;
        if (m_hasDispatchedDest)
        {
            CB_HIT(me->GetGUIDLow(), "cpp-move: journey compare, prior dispatched dest exists");
            float const ddx = destX - m_lastDispatchedDestX;
            float const ddy = destY - m_lastDispatchedDestY;
            float const ddz = destZ - m_lastDispatchedDestZ;
            float const distSq = ddx * ddx + ddy * ddy + ddz * ddz;
            if (distSq > AIBOT_JOURNEY_DEST_EPSILON * AIBOT_JOURNEY_DEST_EPSILON)
            {
                CB_HITV(me->GetGUIDLow(), "cpp-move: dest differs from last dispatched, new journey", distSq);
                isNewJourney = true;
            }
        }

        if (isNewJourney)
        {
            CB_HIT(me->GetGUIDLow(), "cpp-move: new journey, rolling smoothing seed");
            m_pathJourneySeed = (urand(0, 0xFFFF) << 16) ^ urand(0, 0xFFFF);
            m_lastDispatchedDestX = destX;
            m_lastDispatchedDestY = destY;
            m_lastDispatchedDestZ = destZ;
            m_hasDispatchedDest = true;
        }
    }

    // ── OFF-MESH ALARM — re-tare onto valid navmesh BEFORE we try to path ──
    // Pathfinding starts FROM the bot. If the bot is standing off the navmesh (fell off a ledge,
    // a water/edge tile, a z-float, a giver spawn pocket with no poly under it), the START poly
    // lookup fails and EVERY calculate() returns NOPATH no matter the dest — so the old flow burned
    // the whole nudge/ring/seam machinery on a broken START and, worst case, "seam-crossed" the bot
    // to a dest it was already standing on (gap=0), firing a FALSE "arrived" and stranding it N yd
    // from the real NPC (the Ujekawab giver loop @ (-8933.5,-136.5)). Off-mesh is an ALARM, not a
    // pathing puzzle: snap the bot back onto real navmesh and resume. ONE re-tare per journey
    // (m_didNavmeshSnap, reset in BridgeHandleMoveTo) so a genuinely unreachable DEST still falls
    // through to a real no_path on the second pass instead of looping. We only CONSUME the one-shot
    // when we actually move the bot — an on-mesh start leaves it armed for a later off-mesh leg.
    if (!m_didNavmeshSnap)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: off-mesh start check, snap one-shot armed");
        float snapX = 0.0f, snapY = 0.0f, snapZ = 0.0f;
        if (FindNearestNavmeshPoint(snapX, snapY, snapZ, AIBOT_NAVMESH_SNAP_SEARCH))
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: navmesh poly located near start");
            float off = me->GetDistance2d(snapX, snapY);
            if (off > AIBOT_OFFMESH_EPSILON && NormalRules())
            {
                // [NORMAL-RULES] Walk back onto the mesh; the task stays armed and the resume block paths from there.
                // Farther off than a step: the ordinary failure below, and the brain decides (Hearthstone at worst).
                m_didNavmeshSnap = true;
                if (stopCurrentMovement)
                    StopMoving();
                if (TryRemeshStep("move-start"))
                {
                    CB_HITV(me->GetGUIDLow(), "cpp-normal: walking back onto the mesh, then on", off);
                    ClearStoredPath();
                    m_currentTask.type = TASK_MOVE_TO;
                    m_currentTask.x = destX;
                    m_currentTask.y = destY;
                    m_currentTask.z = destZ;
                    return;
                }
            }
            else if (off > AIBOT_OFFMESH_EPSILON)
            {
                CB_HITV(me->GetGUIDLow(), "cpp-path: start off-mesh, re-taring onto navmesh", off);
                // Off-mesh, but valid navmesh is within the cap → snap onto it and re-path from
                // solid ground. This is the common recoverable case (NOT a failure).
                m_didNavmeshSnap = true;
                // [GROUND] snapZ is already floor-checked inside FindNearestNavmeshPoint; idempotent here.
                ReGroundZ(snapX, snapY, snapZ, "offmesh-retare");
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                    "[AIBOT-PATH] %s: OFF-MESH start (%.1f,%.1f,%.1f) — re-taring %.1fyd onto navmesh "
                    "(%.1f,%.1f,%.1f), re-pathing to (%.1f,%.1f,%.1f)",
                    me->GetName(), me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(),
                    off, snapX, snapY, snapZ, destX, destY, destZ);
                if (stopCurrentMovement)
                {
                    CB_HIT(me->GetGUIDLow(), "cpp-move: stop before offmesh retare port");
                    StopMoving();
                }
                me->NearTeleportTo(snapX, snapY, snapZ, me->GetOrientation());
                MoveToDestination(destX, destY, destZ, true);   // re-path from the on-mesh start
                return;
            }
            // else: nearest poly is under us (≤ epsilon) → start is ON mesh; the DEST is what we
            // resolve below. Do NOT consume the one-shot — leave it for a genuine off-mesh later.
        }
        else
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: STRANDED, no navmesh in search box");
            // ALARM (hard): NO navmesh poly within the search box at all → the bot is genuinely
            // stranded (deep out-of-bounds / fell through the world) and cannot path from here.
            // Last-resort help: port to its authored spawn (always valid + on-mesh) if same-map,
            // then re-path. Cross-map stranded (shouldn't happen for a live bot) falls through to a
            // real no_path and the C# death/recovery handling owns the strand.
            m_didNavmeshSnap = true;
            if (m_spawnMapId == me->GetMapId() && !NormalRules())
            {
                CB_HIT(me->GetGUIDLow(), "cpp-path: stranded same-map, porting to spawn and re-pathing");
                float sx = m_spawnX, sy = m_spawnY, sz = m_spawnZ;
                ReGroundZ(sx, sy, sz, "stranded-spawn");
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                    "[AIBOT-PATH] %s: STRANDED — no navmesh within %.0fyd of (%.1f,%.1f,%.1f); "
                    "porting to spawn (%.1f,%.1f,%.1f) and re-pathing",
                    me->GetName(), AIBOT_NAVMESH_SNAP_SEARCH,
                    me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), sx, sy, sz);
                if (stopCurrentMovement)
                {
                    CB_HIT(me->GetGUIDLow(), "cpp-move: stop before stranded spawn port");
                    StopMoving();
                }
                me->NearTeleportTo(sx, sy, sz, m_spawnO);
                MoveToDestination(destX, destY, destZ, true);
                return;
            }
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                "[AIBOT-PATH] %s: STRANDED — no navmesh within %.0fyd and spawn is cross-map "
                "(spawn map %u, here %u) — failing to C# recovery",
                me->GetName(), AIBOT_NAVMESH_SNAP_SEARCH, m_spawnMapId, me->GetMapId());
            // fall through → normal pathing will NOPATH → MOVE_FAILED → C# owns it
        }
    }

    float x = destX, y = destY, z = destZ;

    // ── Path safety (Session 15) — checks the corridor we're about to walk ──
    float unsafeX = 0, unsafeY = 0, unsafeZ = 0;
    uint32 dangerLevel = 0;
    if (!IsPathSafe(x, y, z, unsafeX, unsafeY, unsafeZ, dangerLevel))
    {
        CB_HITV(me->GetGUIDLow(), "cpp-path: PATH_UNSAFE, emitting and refusing leg", dangerLevel);
        char eventData[256];
        snprintf(eventData, sizeof(eventData),
            "dest_x=%.1f|dest_y=%.1f|dest_z=%.1f|"
            "unsafe_x=%.1f|unsafe_y=%.1f|unsafe_z=%.1f|"
            "danger_level=%u|bot_level=%u",
            x, y, z,
            unsafeX, unsafeY, unsafeZ,
            dangerLevel, me->GetLevel());
        uint64 const taskCbt = m_currentTask.commandCbt;
        SuiAbandonJourney();
        BridgeSendEvent("PATH_UNSAFE", eventData, taskCbt);
        return;
    }

    // ── Generate mmap path and check result ──
    float origX = x, origY = y; // save original for ring scan
    // [NORMAL-RULES] Where the ordinary search stops short: from station to station of the long road. The goal stays the same.
    // Each question to a fresh PathInfo: one that knows an older way keeps its beginning.
    Vector3 station(x, y, z);
    if (NormalRules())
    {
        if (NormalLiftStill(destX, destY, destZ)) return;
        Vector3 goal(destX, destY, destZ);
        int const ship = NormalShip(goal);              // the pier, if this journey goes by ship
        int const gate = ship == 2 ? 2 : NormalGate(goal);
        if (gate == 2)
        {
            m_currentTask.type = TASK_MOVE_TO;
            m_currentTask.x = destX; m_currentTask.y = destY; m_currentTask.z = destZ;
            return;
        }
        if (gate == 1 || ship == 1) station = goal;
        PathInfo probe(me);
        probe.calculate(station.x, station.y, station.z);
        // NOT_USING_PATH: the ground at the goal is not loaded yet, what comes back is a straight line through the hills.
        bool const blind = NormalPlunges(probe.getPath());
        bool const full = !blind && !(probe.getPathType() & (PATHFIND_INCOMPLETE | PATHFIND_NOPATH | PATHFIND_SHORTCUT | PATHFIND_NOT_USING_PATH));
        // Ankle-deep on a shore counts as water, and the ordinary way from there ended after two yards, at the spot nearest to the goal: three of a party
        // stood eight minutes on Durotar's coast with 97 times "no path", the two on dry land walked on (Dec 28, 15:49, FAULTS 140).
        bool const nowhere = (probe.getActualEndPosition() - Vector3(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ())).length() < 10.f;
        if (!full && (blind || nowhere || !me->IsInWater()))
        {
            bool const road = NormalRoad(goal, station);
            float const endZ = road && m_normal.road.points ? m_normal.road.points->back().z : probe.getActualEndPosition().z;
            // No road to a goal high above or far below where the ordinary way ends: ask for a lift before setting out, not at the end of
            // it. The point nearest to Thunder Bluff is a ledge on the flank of the mesa (Haldguard and Berenmane, Dec 28).
            // A long road that only comes near counts as none here: from 1000 yards away 117 yards short seemed good enough.
            if (!gate && !ship && std::fabs(destZ - endZ) > 25.f && NormalLift(destX, destY, destZ))
            {
                CB_HIT(me->GetGUIDLow(), "cpp-normal: no road to that height, to the lift at once");
                ClearStoredPath();
                m_currentTask.type = TASK_MOVE_TO;
                m_currentTask.x = destX; m_currentTask.y = destY; m_currentTask.z = destZ;
                return;
            }
            // The whole way was searched and ends hundreds of yards short, no lift helps: over the sea or behind the mountains. Xanwolf (14) set out
            // for Elwynn all the same, 1823 yards short, and stood on a ledge in the Searing Gorge (Dec 28, FAULTS 135). Back to the planner.
            if (!road && !gate && !ship && m_normal.road.noWay > 0.f && NormalSail(Vector3(destX, destY, destZ)))
            {
                m_currentTask.type = TASK_MOVE_TO;
                m_currentTask.x = destX; m_currentTask.y = destY; m_currentTask.z = destZ;
                MoveToDestination(destX, destY, destZ, true);
                return;
            }
            if (!road && !gate && m_normal.road.noWay > 0.f && me->IsAlive() && !me->GetGroup() && (m_currentTask.type == TASK_MOVE_TO || m_currentTask.type == TASK_IDLE))
            {
                if (ship) { m_normal.ship.phase = 0; m_normal.ship.noneAt = std::max(1u, WorldTimer::getMSTime()); }
                CB_HITV(me->GetGUIDLow(), "cpp-normal: no way there on foot, errand handed back", m_normal.road.noWay);
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-ROAD] %s: no way to %.1f,%.1f,%.1f, %.0f yd short, gives the errand back", me->GetName(),
                    destX, destY, destZ, m_normal.road.noWay);
                char noWay[160];
                snprintf(noWay, sizeof(noWay), "dest_x=%.1f|dest_y=%.1f|dest_z=%.1f|reason=no_way|short=%.0f", destX, destY, destZ, m_normal.road.noWay);
                uint64 const noWayCbt = m_currentTask.commandCbt;
                SuiAbandonJourney();
                BridgeSendEvent("MOVE_FAILED", noWay, noWayCbt);
                return;
            }
            // In a party only word of it: its planner gives the trip up when a second one says the same (FAULTS 146).
            if (!road && !gate && m_normal.road.noWay > 0.f && me->IsAlive() && me->GetGroup() && m_normalNoWayTold != m_normal.road.noneAt)
            {
                m_normalNoWayTold = m_normal.road.noneAt;
                char word[128];
                snprintf(word, sizeof(word), "dest_x=%.1f|dest_y=%.1f|dest_z=%.1f|short=%.0f", destX, destY, destZ, m_normal.road.noWay);
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-ROAD] %s: tells the party there is no way to %.1f,%.1f,%.1f, %.0f yd short", me->GetName(), destX, destY, destZ, m_normal.road.noWay);
                BridgeSendEvent("NO_WAY", word, m_currentTask.commandCbt);
            }
            if (!road) station = gate == 1 || ship == 1 ? goal : Vector3(x, y, z);
        }
    }
    PathInfo path(me);
    path.calculate(station.x, station.y, station.z);
    if (NormalRules() && NormalPlunges(path.getPath()))
    {
        CB_HITV(me->GetGUIDLow(), "cpp-normal: the path drops straight down, refused", path.getPath().size());
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-PATH] %s: path to (%.1f, %.1f, %.1f) begins with a drop, refused", me->GetName(), x, y, z);
        // A lift first: under Thunder Bluff the refused piece is the 96 yards up which only the platform goes (Haldguard and Berenmane, Dec 28).
        if (NormalLift(destX, destY, destZ))
        {
            ClearStoredPath();
            m_currentTask.type = TASK_MOVE_TO;
            m_currentTask.x = destX; m_currentTask.y = destY; m_currentTask.z = destZ;
            return;
        }
        if (NormalWayOut(destX, destY, destZ, true)) return;
        char dropData[160];
        snprintf(dropData, sizeof(dropData), "dest_x=%.1f|dest_y=%.1f|dest_z=%.1f|reason=no_path|start_isolated=1", destX, destY, destZ);
        uint64 const dropCbt = m_currentTask.commandCbt;
        SuiAbandonJourney();
        BridgeSendEvent("MOVE_FAILED", dropData, dropCbt);
        return;
    }

    PathType pType = path.getPathType();
    // INCOMPLETE is a valid PARTIAL leg now — only NOPATH needs recovery.
    // SHORTCUT / NOT_USING_PATH = the straight line PathFinder returns when it cannot lay a real
    // corridor -- flagged "travel through obstacles, terrain, air" -- which glides a ground bot
    // through the void toward the dest (the floating-toward-a-slope bug). A flying bot may use them;
    // a walking one must not, so refuse and hand off to the seam/ring/recovery machinery below.
    bool airLine = (pType & (PATHFIND_SHORTCUT | PATHFIND_NOT_USING_PATH)) && !me->CanFly();
    bool pathOk = !(pType & PATHFIND_NOPATH) && !airLine;

    // ── Navmesh seam (cave mouth): dest is NOPATH but we're right next to it ──
    // Reached only with an ON-MESH start (the off-mesh alarm above already re-tared a bad start),
    // so a NOPATH here within seam range is a genuine unmeshed gap to the dest — cross it.
    if (!pathOk && me->GetDistance2d(origX, origY) <= AIBOT_SEAM_CROSS_DIST && (m_currentTask.creatureEntry != 0 || !NormalRules()))
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: NOPATH but near dest, seam candidate");
        // §4: an enriched objective MOVE_TO does NOT teleport into the cave — grind at the mouth.
        if (m_currentTask.creatureEntry != 0)
        {
            CB_HITV(me->GetGUIDLow(), "cpp-path: objective seam, grind at mouth not teleport", m_currentTask.creatureEntry);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                "[AIBOT-PATH] %s: objective MOVE_TO hit seam %.1fyd out — grinding at the mouth (no teleport)",
                me->GetName(), me->GetDistance2d(origX, origY));
            ConvertMoveToGrindInPlace();
            return;
        }

        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-PATH] %s: NOPATH to (%.1f, %.1f) but only %.1fyd off — navmesh seam, crossing",
            me->GetName(), origX, origY, me->GetDistance2d(origX, origY));

        RecordNavBoundary(origX, origY, z);   // inner = dest; outer = where we stand now

        // [GROUND] The seam dest Z is the deep-loader/objective coord and can float above
        // the cave floor — snap it down before the cross (snap-down-only keeps a real cave
        // interior intact).
        ReGroundZ(origX, origY, z, "seam-cross");
        if (stopCurrentMovement)
        {
            CB_HIT(me->GetGUIDLow(), "cpp-move: stop before seam cross");
            StopMoving();
        }
        me->NearTeleportTo(origX, origY, z, me->GetOrientation());

        CB_HIT(me->GetGUIDLow(), "cpp-move: seam crossed, emitting arrival");
        char arrBuf[128];
        snprintf(arrBuf, sizeof(arrBuf),
            "MOVE_TO arrived (seam crossed)|x=%.1f|y=%.1f|z=%.1f",
            me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
        BridgeSendEvent("TASK_COMPLETE", arrBuf, m_currentTask.commandCbt);
        m_currentTask.Clear();
        ClearStoredPath();
        return;
    }

    // ── Retry 1: Nudge 3yd toward bot (NOPATH only) ──
    if (!pathOk)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: NOPATH, retry 1 nudge toward bot");
        float dx = me->GetPositionX() - x;
        float dy = me->GetPositionY() - y;
        float len = sqrtf(dx * dx + dy * dy);

        if (len > 0.5f)
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: nudge geometry viable, repathing nudged dest");
            float nudgeDist = 3.0f;
            float nx = x + (dx / len) * nudgeDist;
            float ny = y + (dy / len) * nudgeDist;

            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                "[AIBOT-PATH] %s: NOPATH to (%.1f, %.1f) — retrying nudged toward bot (%.1f, %.1f)",
                me->GetName(), x, y, nx, ny);

            PathInfo retryPath(me);
            retryPath.calculate(nx, ny, z);
            PathType retryType = retryPath.getPathType();

            if (!(retryType & PATHFIND_NOPATH) && !(NormalRules() && (retryType & (PATHFIND_SHORTCUT | PATHFIND_NOT_USING_PATH)) && !me->IsInWater()))
            {
                CB_HIT(me->GetGUIDLow(), "cpp-path: nudge succeeded, using nudged dest");
                x = nx;
                y = ny;
                pathOk = true;
                path.calculate(x, y, z);
                pType = path.getPathType();

                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                    "[AIBOT-PATH] %s: nudge toward bot SUCCEEDED — using (%.1f, %.1f)",
                    me->GetName(), x, y);
            }
        }
    }

    // ── Retry 2: Ring scan — 8 points at 3yd around original destination ──
    if (!pathOk)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: nudge failed, retry 2 ring scan");
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-PATH] %s: nudge failed — trying ring scan around (%.1f, %.1f)",
            me->GetName(), origX, origY);

        float ringDist = AIBOT_RING_SCAN_RADIUS;
        for (int i = 0; i < 8; ++i)
        {
            float angle = (float)i * (M_PI_F / 4.0f); // 0, 45, 90, ... 315 degrees
            float rx = origX + ringDist * cosf(angle);
            float ry = origY + ringDist * sinf(angle);

            PathInfo ringPath(me);
            ringPath.calculate(rx, ry, z);
            PathType ringType = ringPath.getPathType();

            if (!(ringType & PATHFIND_NOPATH) && !(NormalRules() && (ringType & (PATHFIND_SHORTCUT | PATHFIND_NOT_USING_PATH)) && !me->IsInWater()))
            {
                CB_HITV(me->GetGUIDLow(), "cpp-path: ring scan hit, using ring point", i * 45);
                x = rx;
                y = ry;
                pathOk = true;
                path.calculate(x, y, z);
                pType = path.getPathType();

                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                    "[AIBOT-PATH] %s: ring scan hit at angle %d° (%.1f, %.1f) — using it",
                    me->GetName(), i * 45, x, y);
                break;
            }
        }

        if (!pathOk)
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: ring scan found no valid point");
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                "[AIBOT-PATH] %s: ring scan found no valid point", me->GetName());
        }
    }

    if (!pathOk)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: NOPATH after retries, recovery arm");
        // ── Outbound seam escape ──
        // The START is on-mesh (off-mesh was re-tared at the top) but we still can't path OUT —
        // a learned cave-portal seam between us and open terrain. Teleport to the recorded outside
        // anchor and re-path. One per journey.
        if (stopCurrentMovement && !m_didBoundaryExit && !NormalRules())
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: boundary escape check, one-shot armed");
            if (NavBoundary const* b = FindNavBoundaryNear(me->GetPositionX(), me->GetPositionY(), AIBOT_BOUNDARY_SCOPE))   // cb:fold checker artifact, decl-if condition; arm probed inside
            {
                CB_HIT(me->GetGUIDLow(), "cpp-path: known seam found, escaping to outer anchor");
                m_didBoundaryExit = true;
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                    "[AIBOT-PATH] %s: no path out — escaping known seam to anchor (%.1f, %.1f), re-pathing",
                    me->GetName(), b->outerX, b->outerY);

                StopMoving();
                // [GROUND] b is const → copy to a local, snap down, then teleport.
                float ez = b->outerZ;
                ReGroundZ(b->outerX, b->outerY, ez, "seam-escape");
                me->NearTeleportTo(b->outerX, b->outerY, ez, me->GetOrientation());
                MoveToDestination(destX, destY, destZ, true);   // re-path from the connected mesh
                return;
            }
        }

        // NOPATH after the off-mesh re-tare + seam + nudge + ring + boundary-escape — the leg is
        // genuinely unreachable (the DEST is bad, not the start). Real no_path → C# defers/shelves.
        // [FINDING_020] …except when the START is a disconnected island: the off-mesh re-tare only
        // checks "is there a poly under me" and an island HAS one. Probe the start and tag the event
        // (start_isolated=1) so C# keeps the failure per-bot instead of blacklisting the dest fleet-wide.
        bool startIsolated = IsStartIsolated();
        if (NormalRules() && NormalWayOut(origX, origY, destZ, startIsolated))
            return;
        CB_HITV(me->GetGUIDLow(), "cpp-path: MOVE_FAILED no_path, start_isolated in value", startIsolated ? 1 : 0);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-PATH] %s: MOVE_FAILED — no_path to (%.1f, %.1f, %.1f)%s",
            me->GetName(), x, y, z, startIsolated ? " [start ISOLATED]" : "");

        char eventData[256];
        snprintf(eventData, sizeof(eventData),
            "dest_x=%.1f|dest_y=%.1f|dest_z=%.1f|reason=no_path|start_isolated=%u",
            x, y, z, startIsolated ? 1u : 0u);
        uint64 const taskCbt = m_currentTask.commandCbt;
        SuiAbandonJourney();
        BridgeSendEvent("MOVE_FAILED", eventData, taskCbt);
        return;
    }

    PointsArray const& points = path.getPath();

    if (points.empty())
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: MOVE_FAILED empty_path, no waypoints");
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-PATH] %s: MOVE_FAILED — empty waypoint array to (%.1f, %.1f, %.1f)",
            me->GetName(), x, y, z);

        char eventData[256];
        snprintf(eventData, sizeof(eventData),
            "dest_x=%.1f|dest_y=%.1f|dest_z=%.1f|reason=empty_path|start_isolated=%u",
            x, y, z, IsStartIsolated() ? 1u : 0u);   // [FINDING_020]
        uint64 const taskCbt = m_currentTask.commandCbt;
        SuiAbandonJourney();
        BridgeSendEvent("MOVE_FAILED", eventData, taskCbt);
        return;
    }

    // INCOMPLETE = the path stops at the poly budget, short of the dest.
    bool isPartial = (pType & PATHFIND_INCOMPLETE) != 0;

    // ── Total length of THIS leg's path ── measured off the RAW Detour points, before smoothing.
    float totalDist = 0.0f;
    for (uint32 i = 0; i + 1 < (uint32)points.size(); ++i)
    {
        float pdx = points[i + 1].x - points[i].x;
        float pdy = points[i + 1].y - points[i].y;
        float pdz = points[i + 1].z - points[i].z;
        totalDist += sqrtf(pdx * pdx + pdy * pdy + pdz * pdz);
    }

    // [FINDING_017] A degenerate partial is not a route. Detour returns
    // INCOMPLETE partials TOWARD an unreachable dest, so the nudge/ring-scan
    // "not NOPATH" tests above can succeed with a leg that is ~0yd long —
    // it exhausts instantly and the leg-exhausted continuation re-issues at
    // log speed (measured: 1.07M zero-yd cycles / 15h fleet-wide). The
    // recovery chain is done by this point: report honest no_path so the C#
    // planner shelves the leg, exactly as the ring-scan-miss branch does.
    if (isPartial && totalDist < 5.0f)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-path: degenerate partial, MOVE_FAILED no_path", totalDist);
        // [FINDING_020] A ≤5yd partial toward a FAR dest is the signature of a bot standing on a
        // disconnected navmesh island (the reachable mesh ends where it stands): 409 bots / 54% of
        // the fleet produced these on 2026-08-21, stacked at inn / smithy / pier / graveyard coords,
        // and their failures poisoned the C# fleet no-path memory (76% of the inflow). Probe the
        // start and tag the event so C# can tell "dest unreachable" from "I am unreachable".
        bool startIsolated = IsStartIsolated();
        if (NormalRules() && NormalWayOut(origX, origY, destZ, startIsolated))
            return;
        CB_HITV(me->GetGUIDLow(), "cpp-path: degenerate partial start_isolated in value", startIsolated ? 1 : 0);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-PATH] %s: degenerate partial (%.1fyd, %u waypoints) — MOVE_FAILED no_path%s",
            me->GetName(), totalDist, (uint32)points.size(), startIsolated ? " [start ISOLATED]" : "");

        char eventData[256];
        snprintf(eventData, sizeof(eventData),
            "dest_x=%.1f|dest_y=%.1f|dest_z=%.1f|reason=no_path|start_isolated=%u",
            x, y, z, startIsolated ? 1u : 0u);
        uint64 const taskCbt = m_currentTask.commandCbt;
        SuiAbandonJourney();
        BridgeSendEvent("MOVE_FAILED", eventData, taskCbt);
        return;
    }

    if (stopCurrentMovement)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-move: stop before path dispatch");
        StopMoving();
    }
    ClearStoredPath();

    // The journey's TRUE destination.
    m_currentTask.type = TASK_MOVE_TO;
    m_currentTask.x = x;
    m_currentTask.y = y;
    m_currentTask.z = z;

    // Corner smoothing (tight fillet only) — one pass, feeds both branches below. Endpoints are
    // never moved; only sharp corners are touched, and only after every candidate point is
    // confirmed on-mesh. See SmoothPathCorners.
    PointsArray smoothed = SmoothPathCorners(points);

    // ── [GROUND] 2026-07-20 — THE FLY FIX ──
    // Ground EVERY point before it reaches the spline. Placed here rather than inside
    // SmoothPathCorners deliberately: this covers both dispatch branches below AND the
    // size<3 early-return inside SmoothPathCorners, so there is no path from a Detour
    // point to MovebyPath that skips grounding. See GroundPathPoints for the full why.
    GroundPathPoints(smoothed, "path-waypoint");
    if (NormalRules()) { m_normal.leg = smoothed; NormalSurface(m_normal.leg, true); }      // the watch judges the way that is swum

    // ── Complete + short path: smoothed MovePoint straight to dest ──
    if (!isPartial && totalDist <= AIBOT_PATH_CHUNK_DIST)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-move: short path, smoothed MovePoint dispatch", totalDist);
        float useSpeed = me->GetSpeed(MOVE_RUN);
        if (useSpeed > 9.0f)
        {
            CB_HITV(me->GetGUIDLow(), "cpp-move: travel speed pinned to 7", useSpeed);
            useSpeed = 7.0f;
        }

        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-PATH] %s: short path (%.0fyd, %u waypoints, %u smoothed) — smoothed MovePoint (speed=%.1f)",
            me->GetName(), totalDist, (uint32)points.size(), (uint32)smoothed.size(), useSpeed);

        if (NormalRules() && (NormalSurface(smoothed) || NormalWet(smoothed))) useSpeed = std::min(useSpeed, me->GetSpeed(MOVE_SWIM));
        bool const latched = m_suiSuppressArrival;
        if (NormalRules()) m_suiSuppressArrival = true;
        AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_TASK_DEST, smoothed, MOVE_NONE, useSpeed);
        m_suiSuppressArrival = latched;
        return;
    }

    // ── Long, or a partial leg: store waypoints, walk in ~200yd chunks ──
    m_pathWaypoints.reserve(smoothed.size());
    for (uint32 i = 0; i < (uint32)smoothed.size(); ++i)
        m_pathWaypoints.push_back(smoothed[i]);
    m_pathIndex = 0;

    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
        "[AIBOT-PATH] %s: %s path (%.0fyd, %u waypoints, %u smoothed) — chunked pathing",
        me->GetName(), isPartial ? "partial" : "long",
        totalDist, (uint32)points.size(), (uint32)smoothed.size());

    CB_HITV(me->GetGUIDLow(), "cpp-move: long or partial path, chunked dispatch", totalDist);
    StartNextPathChunk();
}

// ============================================================
// FindNearestNavmeshPointNear — like the original FindNearestNavmeshPoint, but for an ARBITRARY
// point instead of the bot's own current position. Refactored out because corner-smoothing
// validation needs to ask "is THIS candidate point walkable" — the original only ever asked
// "is the bot itself off mesh."
// ============================================================
bool AiBotAI::FindNearestNavmeshPointNear(float queryX, float queryY, float queryZ,
    float& outX, float& outY, float& outZ, float searchYards) const
{
    MMAP::MMapManager* mmap = MMAP::MMapFactory::createOrGetMMapManager();
    if (!mmap)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: no mmap manager, navmesh query unavailable");
        return false;
    }

    dtNavMeshQuery const* query = mmap->GetNavMeshQuery(me->GetMapId());   // per-map query (single arg on this fork)
    if (!query)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-path: no navmesh query for map", me->GetMapId());
        return false;
    }

    // MaNGOS (x,y,z) → Detour (y,z,x).
    float const center[3]  = { queryY, queryZ, queryX };
    float const extents[3] = { searchYards, 50.0f, searchYards };   // wide vertical to catch z-mismatch

    dtQueryFilter filter;   // default: include all areas
    dtPolyRef nearestPoly = 0;
    float nearestPt[3] = { 0.0f, 0.0f, 0.0f };

    dtStatus st = query->findNearestPoly(center, extents, &filter, &nearestPoly, nearestPt);
    if (dtStatusFailed(st) || nearestPoly == 0)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: findNearestPoly failed, no poly in box");
        return false;
    }

    // Detour (y,z,x) → MaNGOS (x,y,z).
    outX = nearestPt[2];
    outY = nearestPt[0];
    outZ = nearestPt[1];

    // [GROUND] Divergence guard: the nearest poly can FLOAT above the collision hull on
    // steep slopes (Recast lays the walkable surface over the geometry). Snapping a bot
    // onto that poly Z is the float-maroon entry vector. If the poly Z reads above the
    // real floor here, take the floor — snap DOWN only (never up into a cave ceiling).
    // UpdateAllowedPositionZ is const, so no cast needed even though this method is const.
    {
        float ground = outZ;
        me->UpdateAllowedPositionZ(outX, outY, ground);
        float const drop = outZ - ground;
        if (drop > 0.5f)
        {
            CB_HITV(me->GetGUIDLow(), "cpp-path: nav poly floats above floor", drop);
            // [GROUND] 2026-07-20 — CAP THE SNAP. A genuine navmesh-over-hull float is sub-yard
            // to a few yards; the live log carried 12.3yd, 41.7yd and 159yd "corrections", and a
            // 159yd snap is not float correction, it is dropping a bot off a cliff. Beyond the cap
            // the ground reading itself is untrustworthy (unmeshed hole, floor under a bridge,
            // wrong-floor poly) — keep the poly Z, which is recoverable, and log it LOUDLY so the
            // bad geometry is one grep. This is the guard that never existed.
            if (drop > AIBOT_NAVSNAP_MAX_DROP)
            {
                CB_HITV(me->GetGUIDLow(), "cpp-path: navsnap refused, drop beyond cap, keeping poly z", drop);
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                    "[AIBOT-GROUND] %s: navsnap REFUSED — floor reads %.1fyd below poly (Z %.1f -> %.1f, cap %.1f) @ (%.1f, %.1f) map=%u — suspect geometry, keeping poly Z",
                    me->GetName(), drop, outZ, ground, AIBOT_NAVSNAP_MAX_DROP, outX, outY, me->GetMapId());
            }
            else
            {
                CB_HITV(me->GetGUIDLow(), "cpp-path: navsnap z snapped down to floor", drop);
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                    "[AIBOT-GROUND] %s: navmesh poly floats — snap Z %.1f -> %.1f (%.1fyd) @ (%.1f, %.1f)",
                    me->GetName(), outZ, ground, drop, outX, outY);
                outZ = ground;
            }
        }
    }

    return true;
}

bool AiBotAI::FindNearestNavmeshPoint(float& outX, float& outY, float& outZ, float searchYards) const
{
    return FindNearestNavmeshPointNear(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(),
        outX, outY, outZ, searchYards);
}

// ============================================================
// IsStartIsolated — [FINDING_020] "is it ME that can't path, or the dest?"
//
// The off-mesh re-tare at the top of MoveToDestination asks only "is there a navmesh poly under
// me?" — a bot on a DISCONNECTED island (the floor patch inside an inn/smithy WMO, the Menethil
// pier underside, the Crossroads graveyard bump, harbour water) HAS a poly, so it passes, and then
// every path it computes NOPATHs or comes back as a ≤5yd partial no matter the dest. Post-
// FINDING_011 (no straight-line shortcut) it also has no move that can get it off the island.
// The C# fleet no-path memory recorded those failures against the DEST and blacklisted reachable
// quest cells for the whole fleet (FINDING_020).
//
// Probe: can the bot path to ANY of 8 ring points AIBOT_ISOLATION_PROBE_YARDS out (ground-snapped
// so a hillside doesn't fail the end-poly lookup)? One real route (not NOPATH, not a degenerate
// partial) → the start is connected → false. All eight fail → isolated → true. Cost: ≤8 short
// calculates, and only on the MOVE_FAILED branches (≈1–2/s fleet-wide), never on the hot path.
// Conservative by construction: a false "isolated" only means C# keeps that one failure per-bot.
// ============================================================
// Probe radii. ROUND 2 (2026-08-21 08:45): 20yd was too small — the Menethil gate-tower pocket
// (53 bots, (-3655,-825)) is a ~25yd island, so every 20yd probe landed INSIDE it and passed;
// a 104-waypoint path over the bridge proved the town itself is connected. Two rings now, and a
// start is isolated only if it cannot reach ANY of the 16 points: the 60yd ring catches room/
// tower/pier/graveyard pockets, the 120yd ring keeps a bot deep in a connected cave or alley
// from being called isolated (its 120yd probe toward the mouth lands outside and paths).
#define AIBOT_ISOLATION_PROBE_YARDS   60.0f
#define AIBOT_ISOLATION_PROBE_YARDS_2 120.0f
bool AiBotAI::IsStartIsolated()
{
    float const sx = me->GetPositionX(), sy = me->GetPositionY(), sz = me->GetPositionZ();
    float const radii[2] = { AIBOT_ISOLATION_PROBE_YARDS, AIBOT_ISOLATION_PROBE_YARDS_2 };
    for (int r = 0; r < 2; ++r)
    for (int i = 0; i < 8; ++i)
    {
        float const ang = (float)i * (float)M_PI / 4.0f;
        float px = sx + cosf(ang) * radii[r];
        float py = sy + sinf(ang) * radii[r];
        float pz = sz;
        me->UpdateAllowedPositionZ(px, py, pz);   // ground the probe so slopes don't fail the end-poly lookup

        PathInfo probe(me);
        probe.calculate(px, py, pz);
        PathType const t = probe.getPathType();
        if (t & PATHFIND_NOPATH)
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: isolation probe NOPATH");
            continue;
        }
        if (t & PATHFIND_INCOMPLETE)
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: isolation probe partial, verifying endpoint");
            // ROUND 3b: a partial only counts if it actually REACHES the probe point. From inside
            // a 25yd pocket Detour returns 6–15yd partials toward ANY far point (ShadowCrit, Menethil
            // gate tower: "partial path (15yd, 6 waypoints)" toward a dest 6,584yd away), so the old
            // "partial with real length is a route" test passed for every pocket wider than 5yd —
            // 37 of 43 gate-pocket bots failed MOVE_TOs after the 08:48 rebuild and only 2 were
            // flagged. A partial whose endpoint stops short of the probe is the island signature.
            PointsArray const& pts = probe.getPath();
            if (pts.empty())
            {
                CB_HIT(me->GetGUIDLow(), "cpp-path: isolation probe partial empty");
                continue;
            }
            float const ex = pts.back().x - px, ey = pts.back().y - py;
            if ((ex * ex + ey * ey) > 8.0f * 8.0f)
            {
                CB_HIT(me->GetGUIDLow(), "cpp-path: isolation probe stops short, island signature");
                continue;
            }
        }
        CB_HIT(me->GetGUIDLow(), "cpp-path: start connected, honest route out");
        return false;   // at least one honest route out of here → not isolated
    }
    CB_HIT(me->GetGUIDLow(), "cpp-path: start ISOLATED, no route from 16 probes");
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
        "[AIBOT-PATH] %s: start ISOLATED — no route to any of 16 probe points %.0f/%.0fyd around (%.1f,%.1f,%.1f)",
        me->GetName(), AIBOT_ISOLATION_PROBE_YARDS, AIBOT_ISOLATION_PROBE_YARDS_2, sx, sy, sz);
    return true;
}

// ============================================================
// TeleportToWalkable — [FINDING_020 round 5] port to (x,y,z) and GUARANTEE the bot can walk away.
//
// The whole point of an escape port is to land somewhere the bot can path FROM. The requested coord
// is an inn / flight-path spot; if the exact pixel happens to be inside a wall or on a disconnected
// navmesh island, land there and the bot is stuck again. So: teleport to the request, check
// IsStartIsolated(), and if it's bad ring-search outward (8→16→32→64→120yd, 8 angles) for the first
// spot that is NOT isolated and land THERE. Only the navmesh (here in the core) can answer "is this
// a wall", which is why this can't live in the C# brain. Cheap-in-the-common-case (the first check
// usually passes); only a genuinely bad landing pays for the ring scan, and only on a port (rare).
// ============================================================
void AiBotAI::TeleportToWalkable(float x, float y, float z, float o, const char* tag)
{
    if (NormalRules())
        return;
    float gx = x, gy = y, gz = z;
    ReGroundZ(gx, gy, gz, tag);
    me->NearTeleportTo(gx, gy, gz, o);
    if (!IsStartIsolated())
    {
        CB_HIT(me->GetGUIDLow(), "cpp-move: teleport landing walkable");
        return;   // landed on walkable ground — done
    }

    static const float radii[5] = { 8.0f, 16.0f, 32.0f, 64.0f, 120.0f };
    for (int r = 0; r < 5; ++r)
    {
        for (int i = 0; i < 8; ++i)
        {
            float const ang = (float)i * (float)M_PI / 4.0f;
            float cx = x + cosf(ang) * radii[r];
            float cy = y + sinf(ang) * radii[r];
            float cz = z;
            ReGroundZ(cx, cy, cz, tag);
            me->NearTeleportTo(cx, cy, cz, o);
            if (!IsStartIsolated())
            {
                CB_HITV(me->GetGUIDLow(), "cpp-move: landing in wall, nudged to walkable ring", radii[r]);
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                    "[AIBOT-PATH] %s: landing (%.1f,%.1f) was in a wall — nudged %.0fyd to walkable (%.1f,%.1f,%.1f)",
                    me->GetName(), x, y, radii[r], cx, cy, cz);
                return;
            }
        }
    }

    // Nothing walkable within 120yd (should never happen at a town) — leave at the requested coord.
    CB_HIT(me->GetGUIDLow(), "cpp-move: no walkable landing within 120yd, left as requested");
    ReGroundZ(x, y, z, tag);
    me->NearTeleportTo(x, y, z, o);
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
        "[AIBOT-PATH] %s: landing (%.1f,%.1f,%.1f) — NO walkable spot within 120yd, left as-is",
        me->GetName(), x, y, z);
}

// ============================================================
// ReGroundZ — snap a teleport destination Z DOWN onto real terrain.
//
// THE float-maroon fix. The navmesh poly surface floats ABOVE the collision hull
// on steep slopes, so a NearTeleportTo to a nav-poly Z (off-mesh snap, seam anchor)
// — or to any stale/echoed Z — leaves the bot hovering. A hovering bot sits >poly-
// search-extents off its start poly, so PathInfo::calculate() NOPATHs from the
// SOURCE and the grind scanner finds nothing reachable → permanent wedge (Opiyuxami
// @ z=291). MovePoint sites already re-ground implicitly (GetRandomPoint runs the
// same UpdateAllowedPositionZ); only the teleports decouple Z from terrain, so every
// one of them routes through here.
//
// UpdateAllowedPositionZ is the core's own ground-snap (Object.cpp:2035, vmap+map,
// z-hint aware), so passing the intended Z resolves a CAVE FLOOR correctly, not just
// the outdoor surface.
//
// SAFETY — snap DOWN only. A genuine float is always ground-BELOW the bot, which is
// what we snap to. If the resolved floor reads ABOVE the request (cave interior /
// under a bridge, where GetHeight can return the surface terrain over the cave) we
// KEEP the request — never shove the bot up into geometry. Logged either way so a
// misbehaving site is one grep on the first run.
// ============================================================
void AiBotAI::ReGroundZ(float x, float y, float& z, const char* tag, float maxDrop)
{
    if (!me || !me->GetMap())
    {
        CB_HIT(me ? me->GetGUIDLow() : 0, "cpp-path: reground skipped, no world context");
        return;
    }

    float const zReq = z;
    float ground = zReq;

    // Core ground-snap (vmap-aware, z-hint bounded search). In-place float& z.
    me->UpdateAllowedPositionZ(x, y, ground);

    float const drop = zReq - ground;

    // Only points of a route (they pass a cap): their height comes from the mesh and is off by a hand's breadth. Elsewhere the height is
    // the character's own, and two yards below the surface can be the upper floor of a mine (Lethfang in the Fargodeep).
    if (drop > 3.f && maxDrop > 0.f && NormalRules())
    {
        float const land = me->GetTerrain()->GetHeightStatic(x, y, zReq, false);
        if (land > INVALID_HEIGHT && land >= zReq - 0.5f && land - zReq < 1.f)
        {
            CB_HITV(me->GetGUIDLow(), "cpp-path: a little under the surface, not down in the cave below it", drop);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-GROUND] %s: %s surface at %.1f for %.1f, not the floor %.1fyd below @ (%.1f, %.1f)",
                me->GetName(), tag ? tag : "?", land, zReq, drop, x, y);
            z = land;
            return;
        }
    }

    if (drop > 0.5f)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-path: reground, floor below request", drop);
        // [GROUND] 2026-07-20 — maxDrop guard. 0.0f preserves the original unlimited behaviour
        // for every teleport call site (they pass a deliberate destination and want it grounded
        // whatever the distance). The WAYPOINT path passes a real cap, because there a huge
        // "correction" means the floor reading is wrong, not that the bot is 40yd in the air —
        // and silently yanking a waypoint 40yd down builds a path that dives through terrain.
        if (maxDrop > 0.0f && drop > maxDrop)
        {
            CB_HITV(me->GetGUIDLow(), "cpp-path: reground refused, beyond cap, keeping request", drop);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                "[AIBOT-GROUND] %s: %s REFUSED re-ground — floor %.1fyd below request (z %.1f -> %.1f, cap %.1f) @ (%.1f, %.1f) map=%u — keeping request",
                me->GetName(), tag ? tag : "?", drop, zReq, ground, maxDrop, x, y, me->GetMapId());
            return;
        }

        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-GROUND] %s: %s re-grounded z %.1f -> %.1f (dropped %.1fyd) @ (%.1f, %.1f)",
            me->GetName(), tag ? tag : "?", zReq, ground, drop, x, y);
        z = ground;
    }
    else if (ground > zReq + 25.0f)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-path: kept z, floor far above request", ground - zReq);
        // Diagnostic only — floor reads far ABOVE the request (cave/bridge): we KEPT z.
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-GROUND] %s: %s kept z %.1f (floor %.1f, +%.1f above — cave/bridge?) @ (%.1f, %.1f)",
            me->GetName(), tag ? tag : "?", zReq, ground, ground - zReq, x, y);
    }
}

// ============================================================
// GroundPathPoints — [GROUND] THE FLY FIX (2026-07-20).
//
// Re-ground EVERY point of a path before it reaches the spline.
//
// WHY THIS DID NOT EXIST, and why that stopped being safe: ReGroundZ's own header note says
// "MovePoint sites already re-ground implicitly (GetRandomPoint runs the same
// UpdateAllowedPositionZ); only the teleports decouple Z from terrain." That was TRUE when it
// was written — travel dispatched MotionMaster::MovePoint(..., MOVE_PATHFINDING, ...), and
// MoveSplineInit::MoveTo built its own PathFinder and re-ran calculate(). The 2026-07-01
// smoothed-dispatch change (Step A) replaced BOTH travel sites with
// AiBotMovementIssuer::IssueSmoothedPath -> MoveSplineInit::MovebyPath, which feeds the point
// array to the spline VERBATIM: no internal re-pathfind, and no grounding. The premise the whole
// ReGroundZ scoping decision rested on went stale that day, silently, and nobody re-read the note.
//
// So until now the ONLY points on a travel path that ever got grounded were accepted fillet
// candidates (a handful per leg). Every straight-run waypoint — the overwhelming majority, since
// this fork resamples the whole path at ~5yd — went to the spline carrying the raw Detour polygon
// surface Z. Recast lays that walkable surface ABOVE the collision hull, and nothing downstream
// corrects it: a server-driven spline does not ground-follow, so whatever Z is in the array is
// flown for the entire segment. That is systemic, fleet-wide, and matches "many bots in many
// places are not walking on the ground."
//
// Cost: one UpdateAllowedPositionZ per waypoint per DISPATCH (~50 per leg, once) — not per tick.
// Every drop is capped at AIBOT_WAYPOINT_GROUND_MAX_DROP; see ReGroundZ for why a big
// "correction" is a bad reading rather than a big float.
// ============================================================
void AiBotAI::GroundPathPoints(PointsArray& pts, const char* tag)
{
    if (!me || !me->GetMap() || pts.empty())
    {
        CB_HIT(me ? me->GetGUIDLow() : 0, "cpp-path: ground pass skipped, no context or empty");
        return;
    }

    bool const traced = AiBotTraceIsArmed(me->GetName());

    uint32 grounded = 0, refused = 0;
    float maxDrop = 0.0f, sumDrop = 0.0f;

    for (uint32 i = 0; i < (uint32)pts.size(); ++i)
    {
        float const zBefore = pts[i].z;
        ReGroundZ(pts[i].x, pts[i].y, pts[i].z, tag, AIBOT_WAYPOINT_GROUND_MAX_DROP);
        float const drop = zBefore - pts[i].z;

        if (drop > 0.01f)
        {   // cb:fold hot per-waypoint spline stat detail
            ++grounded;
            sumDrop += drop;
            if (drop > maxDrop)
                maxDrop = drop;   // cb:fold hot per-waypoint spline stat detail
        }
        else if (zBefore == pts[i].z)
        {   // cb:fold hot per-waypoint spline stat detail
            // ReGroundZ refuses past the cap and leaves z alone; we can't distinguish "no float"
            // from "refused" here without re-querying, so the REFUSED line in ReGroundZ is the
            // authoritative count. This branch stays cheap on purpose.
        }

        if (traced && drop >= AIBOT_TRACE_WAYPOINT_DZ)
        {   // cb:fold trace log emission, format trivia
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                "[AIBOT-TRACE] %s: WP i=%u z=%.2f -> %.2f dz=%.2f @ (%.1f, %.1f)",
                me->GetName(), i, zBefore, pts[i].z, drop, pts[i].x, pts[i].y);
        }
    }

    (void)refused;

    if (traced)
    {   // cb:fold trace log emission, format trivia
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-TRACE] %s: PATH %s pts=%u grounded=%u maxdz=%.2f meandz=%.2f map=%u",
            me->GetName(), tag ? tag : "?", (uint32)pts.size(), grounded, maxDrop,
            grounded ? (sumDrop / (float)grounded) : 0.0f, me->GetMapId());
    }
}

// ============================================================
// UpdateMovementTrace — [TRACE] the SYMPTOM half (2026-07-20).
//
// GroundPathPoints logs what Z we TOLD the spline to fly. This logs where the bot ACTUALLY is,
// against the same floor function, at 4 Hz. Both land in Server.log under [AIBOT-TRACE] on one
// timeline, so a flight incident can be attributed instead of theorised: if the WP lines were
// clean and the POS lines float anyway, the waypoints are fine and the spline/interpolation is
// the producer; if the WP lines already carried dz, the path was built wrong.
//
// Emits INCIDENTS, not samples: FLOAT-OPEN when dz crosses AIBOT_TRACE_FLOAT_YARDS, FLOAT-CLOSE
// when it drops back with duration + peak. A bot walking normally produces zero lines.
//
// WIRING: call once per behaviour tick from AiBotAI::UpdateAI with the same diff — it
// self-throttles to AIBOT_TRACE_SAMPLE_MS internally. 1 Hz alone is ~7yd of travel per sample,
// far too coarse to resolve a fillet arc, which is why this runs on its own sub-tick (the
// ShortTimeTracker idiom the rotation slate already proved, done with a plain accumulator here
// so it costs nothing when no bot is armed).
// ============================================================
void AiBotAI::UpdateMovementTrace(uint32 diff)
{
    if (!me || !me->IsInWorld() || !me->GetMap())
        return;   // cb:fold trace sampler guard, log machinery

    m_traceSampleMs += diff;
    if (m_traceSampleMs < AIBOT_TRACE_SAMPLE_MS)
        return;   // cb:fold trace sampler throttle, log machinery
    m_traceSampleMs = 0;

    if (!AiBotTraceIsArmed(me->GetName()))
    {   // cb:fold trace disarm latch reset, log machinery
        // Disarmed mid-incident: drop the latch silently so a later arm starts clean.
        m_traceFloating  = false;
        m_traceFloatMs   = 0;
        m_traceFloatPeak = 0.0f;
        return;
    }

    // Taxi flight is legitimately airborne — exclude it rather than chase it. (Transport/boat and
    // a dead-bot exclusion are the obvious next two; add them once the accessors are confirmed
    // in-tree rather than assumed — house rule.)
    MovementGeneratorType const genType = me->GetMotionMaster()->GetCurrentMovementGeneratorType();
    if (genType == FLIGHT_MOTION_TYPE)
        return;   // cb:fold taxi exclusion, trace log machinery

    float const px = me->GetPositionX();
    float const py = me->GetPositionY();
    float const pz = me->GetPositionZ();

    float ground = pz;
    me->UpdateAllowedPositionZ(px, py, ground);
    float const dz = pz - ground;

    if (dz >= AIBOT_TRACE_FLOAT_YARDS)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-move: float sample above threshold", dz);
        m_traceFloatMs += AIBOT_TRACE_SAMPLE_MS;
        if (dz > m_traceFloatPeak)
            m_traceFloatPeak = dz;   // cb:fold trace peak bookkeeping, log machinery

        if (!m_traceFloating)
        {
            CB_HITV(me->GetGUIDLow(), "cpp-move: FLOAT-OPEN, airborne above floor", dz);
            m_traceFloating = true;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                "[AIBOT-TRACE] %s: FLOAT-OPEN dz=%.2f z=%.2f floor=%.2f moving=%d gen=%u @ (%.1f, %.1f) map=%u",
                me->GetName(), dz, pz, ground, me->IsMoving() ? 1 : 0, (uint32)genType, px, py, me->GetMapId());
        }
        return;
    }

    if (m_traceFloating)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-move: FLOAT-CLOSE, back near floor", m_traceFloatPeak);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-TRACE] %s: FLOAT-CLOSE peak=%.2f held=%ums dz=%.2f @ (%.1f, %.1f) map=%u",
            me->GetName(), m_traceFloatPeak, m_traceFloatMs, dz, px, py, me->GetMapId());
        m_traceFloating  = false;
        m_traceFloatMs   = 0;
        m_traceFloatPeak = 0.0f;
    }
}

// ============================================================
// MovePointRun — MovePoint with run speed pinned.
// The two travel splines (StartNextPathChunk, MoveToDestination short-path) pin
// GetSpeed(MOVE_RUN) so MoveSplineInit::Launch never takes its velocity==0 → inflated-spline
// fallback (~52yd/s glide, model floating on slopes). Every OTHER MovePoint site used the
// default speed arg (0.0f) and still glided+floated — wander, grind-patrol, stalemate/overpull
// hops, the interact approach. They all route here now. Clamp matches the travel pin: >9
// (>~1.3x run) is not legit for these bots.
// ============================================================
// ============================================================
// [REMESH] TryRemeshStep — the walking half of the off-mesh recovery (2026-09-05).
//
// Daelbrook, Darkshore (6248.7,-64.3): mid-leg on a SAFE path it aggroed a moonkin, the core
// chase pushed it into a dip ~3yd below the mesh, and from there PathInfo can't find a START
// polygon (5yd box) so EVERY hop — stalemate nudge, flee, wander, patrol — came back NOPATH and
// the wall-clip guard refused all of them for 21 hours. Fleet-wide ~80% of "start ISOLATED"
// episodes begin the same way (NOPATH → nudge failed → ring scan found no valid point). The
// MOVE_TO re-tare in MoveToDestination already handles this for out-of-combat commands, but by
// PORTING; the autonomous hops never got any recovery at all. This one WALKS: a short straight
// spline (no pathfinding — there is no path from off-mesh, that is the point) to the nearest
// navmesh point when it is within AIBOT_REMESH_STEP_MAX. Farther than that is not a crevice,
// it is a void, and the existing refusal / strand handling keeps owning it.
// ============================================================
bool AiBotAI::TryRemeshStep(const char* why)
{
    uint32 const now = WorldTimer::getMSTime();
    if (m_lastRemeshStepMs != 0 && WorldTimer::getMSTimeDiff(m_lastRemeshStepMs, now) < AIBOT_REMESH_STEP_COOLDOWN_MS)
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: remesh step cooling down");
        return false;
    }

    float sx = 0.0f, sy = 0.0f, sz = 0.0f;
    if (!FindNearestNavmeshPoint(sx, sy, sz, AIBOT_NAVMESH_SNAP_SEARCH))
    {
        CB_HIT(me->GetGUIDLow(), "cpp-path: remesh step, no navmesh in search box");
        return false;
    }

    float const dx = sx - me->GetPositionX(), dy = sy - me->GetPositionY(), dz = sz - me->GetPositionZ();
    float const off = sqrtf(dx * dx + dy * dy + dz * dz);   // 3D on purpose: a crevice is BELOW the mesh, 2D reads "on mesh"
    if (off <= AIBOT_OFFMESH_EPSILON)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-path: start on mesh, dest is the problem", off);
        return false;
    }
    // [NORMAL-RULES] Sunk through the floor in a fight (5 yards under a cave, 9 under a hillside): up again, there is no port.
    if (off > (NormalRules() && dz > 2.f ? 14.f : AIBOT_REMESH_STEP_MAX))
    {
        CB_HITV(me->GetGUIDLow(), "cpp-path: remesh step too far to walk, refusing", off);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-PATH] %s: off-mesh by %.1fyd (nearest navmesh (%.1f, %.1f, %.1f)) — too far to walk back (%s, cap %.0f)",
            me->GetName(), off, sx, sy, sz, why, AIBOT_REMESH_STEP_MAX);
        return false;
    }

    m_lastRemeshStepMs = now;
    CB_HITV(me->GetGUIDLow(), "cpp-path: off-mesh start, walking back onto navmesh", off);
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
        "[AIBOT-PATH] %s: OFF-MESH by %.1fyd @ (%.1f, %.1f, %.1f) — walking back onto navmesh (%.1f, %.1f, %.1f) [%s]",
        me->GetName(), off, me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), sx, sy, sz, why);

    float useSpeed = me->GetSpeed(MOVE_RUN);
    if (useSpeed > 9.0f)
        useSpeed = 7.0f;
    // MOVE_NONE: a straight spline. MOVE_PATHFINDING would run the same start-poly lookup that
    // just failed and BuildShortcut() the same line anyway — here the shortcut IS the intent.
    me->GetMotionMaster()->MovePoint(AIBOT_POINT_REMESH, sx, sy, sz, MOVE_NONE, useSpeed);
    return true;
}

bool AiBotAI::MovePointRun(uint32 pointId, float x, float y, float z, bool emitAutonomousRefusal)
{
    // [WALL-CLIP GUARD] (FINDING_011) MOVE_PATHFINDING is NOT a guarantee of a walkable route:
    // MoveSplineInit::MoveTo runs the PathFinder and feeds Move(&path) UNCONDITIONALLY, and on
    // PATHFIND_NOPATH PathInfo::calculate has already BuildShortcut()ed a 2-point STRAIGHT LINE —
    // so every MovePoint to an unreachable dest walks the bot clean through geometry (observed
    // fleet-wide: 123k NOPATH events since restart; nudge/flee/patrol/wander all route here).
    // Pre-validate the leg and REFUSE the shortcut: staying put hands recovery to the existing
    // stall/wedge/no_path machinery instead of clipping through a wall. The double path.calculate
    // (here + inside MoveTo) is accepted — these are short legs and correctness wins.
    PathInfo path(me);
    path.calculate(x, y, z);
    if (path.getPathType() & PATHFIND_NOPATH)
    {
        // [REMESH] Off-mesh START is not a wall: walk back onto the mesh and let the caller retry.
        if (TryRemeshStep("move-point"))
        {
            CB_HITV(me->GetGUIDLow(), "cpp-path: MovePointRun NOPATH resolved by remesh step", pointId);
            return true;
        }
        CB_HITV(me->GetGUIDLow(), "cpp-path: MovePointRun NOPATH, refusing shortcut, staying put", pointId);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-PATH] %s: MovePointRun NOPATH to (%.1f, %.1f, %.1f) — refusing straight-line shortcut (wall-clip guard, point %u)",
            me->GetName(), x, y, z, pointId);
        // Command/task callers pass false and emit their own correlated terminal outcome.
        // Autonomous wander/patrol/combat hops use a distinct, rate-limited diagnostic event;
        // it must never be mistaken for MOVE_FAILED or poison durable destination bookkeeping.
        if (emitAutonomousRefusal)
        {
            CB_HITV(me->GetGUIDLow(), "cpp-path: autonomous MovePoint refusal eligible for telemetry", pointId);
            uint32 const now = WorldTimer::getMSTime();
            if (m_lastMovePointRefusedMs == 0 ||
                WorldTimer::getMSTimeDiff(m_lastMovePointRefusedMs, now) >= AIBOT_MOVE_POINT_REFUSED_INTERVAL)
            {
                CB_HITV(me->GetGUIDLow(), "cpp-path: autonomous MovePoint refusal telemetry emitted", pointId);
                m_lastMovePointRefusedMs = now;
                char eventData[224];
                snprintf(eventData, sizeof(eventData),
                    "reason=no_path|source=move_point|point_id=%u|dest_x=%.1f|dest_y=%.1f|dest_z=%.1f",
                    pointId, x, y, z);
                BridgeSendEvent("MOVE_POINT_REFUSED", eventData, 0);
            }
        }
        return false;
    }

    float useSpeed = me->GetSpeed(MOVE_RUN);
    if (useSpeed > 9.0f)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-move: travel speed pinned to 7", useSpeed);
        useSpeed = 7.0f;
    }
    me->GetMotionMaster()->MovePoint(pointId, x, y, z, MOVE_PATHFINDING, useSpeed);
    return true;
}


void AiBotAI::RecordNavBoundary(float innerX, float innerY, float innerZ)
{
    uint32 mapId = me->GetMapId();
    for (NavBoundary const& b : m_navBoundaries)   // dedup: same seam within 10yd
    {
        if (b.mapId != mapId) continue;   // cb:fold per-entry map filter detail
        float dx = b.innerX - innerX, dy = b.innerY - innerY;
        if (dx * dx + dy * dy < 100.0f)
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: nav seam already recorded, dedup");
            return;
        }
    }

    NavBoundary nb;
    nb.innerX = innerX; nb.innerY = innerY; nb.innerZ = innerZ;
    nb.outerX = me->GetPositionX();   // where we stand now = connected mesh, outside
    nb.outerY = me->GetPositionY();
    nb.outerZ = me->GetPositionZ();
    nb.mapId  = mapId;
    m_navBoundaries.push_back(nb);
    CB_HIT(me->GetGUIDLow(), "cpp-path: nav seam recorded");

    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
        "[AIBOT-PATH] %s: recorded nav seam — inner (%.1f, %.1f, %.1f) outer (%.1f, %.1f, %.1f) map=%u (%zu known)",
        me->GetName(), nb.innerX, nb.innerY, nb.innerZ, nb.outerX, nb.outerY, nb.outerZ, mapId, m_navBoundaries.size());
}

NavBoundary const* AiBotAI::FindNavBoundaryNear(float x, float y, float scope) const
{
    uint32 mapId = me->GetMapId();
    float bestSq = scope * scope;
    NavBoundary const* best = nullptr;
    for (NavBoundary const& b : m_navBoundaries)
    {
        if (b.mapId != mapId) continue;   // cb:fold per-entry map filter detail
        float dx = b.innerX - x, dy = b.innerY - y;
        float dSq = dx * dx + dy * dy;
        if (dSq < bestSq) { bestSq = dSq; best = &b; }   // cb:fold pure nearest-scan detail
    }
    return best;
}

// ============================================================
// SmoothPathCorners — corner-smoothing pass over a raw Detour path, run once right after
// MoveToDestination gets a validated `points` array, before chunking/spline dispatch.
//
// Pass 1: measure turn angle + rotational direction at every interior vertex, then merge
// consecutive same-direction turns into "corner runs" — this fork's Detour resamples the WHOLE
// path at ~5yd intervals, so one real corner spans several vertices, none individually sharp
// enough alone (confirmed live).
// Pass 2: for each run whose cumulative angle clears the threshold, find the "peak" vertex
// (furthest from the straight line between the run's outer neighbors) and fillet AT that vertex,
// using the SAME tight quadratic-Bezier geometry from AiBotPathSmoothing (bounded inside the
// Entry/peak/Exit triangle — cannot swing wider than the peak Detour itself validated, cannot
// clip through geometry the peak's own corridor already avoided). Every candidate point is
// re-validated on-mesh before being trusted; a rejected fillet falls back to the run's raw points
// unchanged — never worse than pre-smoothing behavior.
// ============================================================
PointsArray AiBotAI::SmoothPathCorners(PointsArray const& raw)
{
    if (raw.size() < 3)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-path: smoothing skipped, path too short", raw.size());
        return raw;
    }

    uint32 const journeySeed = m_pathJourneySeed;
    uint32 const n = (uint32)raw.size();

    std::vector<float> turnDeg(n, 0.0f);
    std::vector<int> turnSign(n, 0);

    for (uint32 i = 1; i + 1 < n; ++i)
    {
        float const inX = raw[i].x - raw[i - 1].x, inY = raw[i].y - raw[i - 1].y;
        float const outX = raw[i + 1].x - raw[i].x, outY = raw[i + 1].y - raw[i].y;
        float const lenIn = sqrtf(inX * inX + inY * inY);
        float const lenOut = sqrtf(outX * outX + outY * outY);
        if (lenIn < 0.01f || lenOut < 0.01f)
            continue;   // cb:fold per-vertex degenerate segment, spline detail

        float const dot = (inX * outX + inY * outY) / (lenIn * lenOut);
        float const cosT = dot > 1.0f ? 1.0f : (dot < -1.0f ? -1.0f : dot);
        turnDeg[i] = acosf(cosT) * (180.0f / 3.14159265f);

        float const cross = inX * outY - inY * outX;
        turnSign[i] = cross >= 0.0f ? 1 : -1;
    }

    PointsArray result;
    result.reserve(raw.size());
    result.push_back(raw.front());

    uint32 filletedRuns = 0, consideredRuns = 0, filletedVertices = 0;
    uint32 i = 1;
    while (i + 1 < n)
    {
        if (turnDeg[i] < AIBOT_FILLET_MIN_TURN_EPSILON_DEG)
        {   // cb:fold hot per-vertex straight carry, spline detail
            result.push_back(raw[i]);
            ++i;
            continue;
        }

        uint32 runStart = i, runEnd = i;
        int const runSign = turnSign[i];
        float cumulative = turnDeg[i];

        uint32 j = i + 1;
        while (j + 1 < n
            && (runEnd - runStart) < AIBOT_FILLET_MAX_WINDOW_POINTS
            && turnDeg[j] >= AIBOT_FILLET_MIN_TURN_EPSILON_DEG
            && turnSign[j] == runSign)
        {
            cumulative += turnDeg[j];
            runEnd = j;
            ++j;
        }

        ++consideredRuns;

        if (cumulative < AiBotPathSmoothing::kFilletAngleThresholdDeg)
        {
            CB_HITV(me->GetGUIDLow(), "cpp-path: corner run below fillet bar, kept raw", cumulative);
            // didn't clear the bar even merged — carry just this run's own points through
            // unchanged; advance past only the run's first vertex so a later corner starting
            // mid-run still gets its own chance
            result.push_back(raw[runStart]);
            i = runStart + 1;
            continue;
        }

        // Representative "peak" vertex — whichever point in the run sits furthest from the
        // straight line between the run's outer neighbors.
        Vector3 const& A = raw[runStart - 1];
        Vector3 const& C = raw[runEnd + 1];
        uint32 peakIdx = runStart;
        float bestDistSq = -1.0f;
        float const acx = C.x - A.x, acy = C.y - A.y;
        float const acLenSq = acx * acx + acy * acy;
        for (uint32 k = runStart; k <= runEnd; ++k)
        {
            float distSq = 0.0f;
            if (acLenSq >= 0.0001f)
            {   // cb:fold pure geometry, peak projection
                float const apx = raw[k].x - A.x, apy = raw[k].y - A.y;
                float const t = (apx * acx + apy * acy) / acLenSq;
                float const projX = A.x + acx * t, projY = A.y + acy * t;
                float const dx = raw[k].x - projX, dy = raw[k].y - projY;
                distSq = dx * dx + dy * dy;
            }
            if (distSq > bestDistSq)
            {   // cb:fold pure geometry, peak selection
                bestDistSq = distSq;
                peakIdx = k;
            }
        }
        Vector3 const& B = raw[peakIdx];

        PointsArray candidate;
        if (!AiBotPathSmoothing::ComputeCornerFillet(A, B, C, journeySeed, candidate))
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: fillet declined, keeping raw corner run");
            for (uint32 k = runStart; k <= runEnd; ++k)
                result.push_back(raw[k]);
            i = runEnd + 1;
            continue;
        }

        bool allValid = true;
        for (Vector3& p : candidate)
        {
            float navX, navY, navZ;
            if (!FindNearestNavmeshPointNear(p.x, p.y, p.z, navX, navY, navZ, AIBOT_FILLET_VALIDATE_SEARCH_YARDS))
            {
                CB_HIT(me->GetGUIDLow(), "cpp-path: fillet reject, no navmesh near candidate");
                allValid = false;
                break;
            }
            float const off = sqrtf((navX - p.x) * (navX - p.x) + (navY - p.y) * (navY - p.y));
            if (off > AIBOT_FILLET_VALIDATE_EPSILON)
            {
                CB_HITV(me->GetGUIDLow(), "cpp-path: fillet reject, candidate off mesh 2d", off);
                allValid = false;
                break;
            }

            // [GROUND] 2026-07-20 — VALIDATE Z TOO. findNearestPoly's search box is
            // { searchYards, 50.0f, searchYards }: fifty yards tall. Until now navZ was computed
            // and thrown away, and acceptance turned on a 2D distance alone — so a fillet point
            // beside a building or on stairs could match a polygon on an entirely different floor,
            // clear the 1yd 2D test, and be spliced into the path. This is EXACTLY the defect that
            // got the wide bow rolled back on 2026-07-01; the file header claims the tight fillet
            // "doesn't have this exposure" because it is triangle-bounded, which is true in X/Y and
            // false in Z. The fillet's own Z is a straight Bezier chord across a run that can span
            // AIBOT_FILLET_MAX_WINDOW_POINTS vertices (~40yd), so on a crest or a ramp it is
            // legitimately wrong even when the poly match is right. Reject either way: a rejected
            // fillet falls back to the run's raw points, which is never worse than not smoothing.
            float const zOff = fabsf(navZ - p.z);
            if (zOff > AIBOT_FILLET_VALIDATE_Z_YARDS)
            {
                CB_HITV(me->GetGUIDLow(), "cpp-path: fillet reject, wrong floor z", zOff);
                if (AiBotTraceIsArmed(me->GetName()))
                {   // cb:fold trace log emission, format trivia
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                        "[AIBOT-TRACE] %s: FILLET REJECT z — candidate z=%.2f poly z=%.2f dz=%.2f (cap %.1f) @ (%.1f, %.1f)",
                        me->GetName(), p.z, navZ, zOff, AIBOT_FILLET_VALIDATE_Z_YARDS, p.x, p.y);
                }
                allValid = false;
                break;
            }

            p.x = navX;
            p.y = navY;
            ReGroundZ(p.x, p.y, p.z, "fillet-validate", AIBOT_WAYPOINT_GROUND_MAX_DROP);
        }

        if (allValid)
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: fillet applied to corner run");
            filletedRuns++;
            filletedVertices += (runEnd - runStart + 1);
            for (Vector3 const& p : candidate)
                result.push_back(p);
        }
        else
        {
            CB_HIT(me->GetGUIDLow(), "cpp-path: fillet validation failed, raw run kept");
            for (uint32 k = runStart; k <= runEnd; ++k)
                result.push_back(raw[k]);
        }

        i = runEnd + 1;
    }

    result.push_back(raw.back());

    if (consideredRuns > 0)
    {
        CB_HITV(me->GetGUIDLow(), "cpp-path: smoothing summary, filleted runs", filletedRuns);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
            "[AIBOT-PATH] %s: corner smoothing — %u/%u candidate runs filleted (%u raw vertices merged), %u -> %u points",
            me->GetName(), filletedRuns, consideredRuns, filletedVertices, (uint32)raw.size(), (uint32)result.size());
    }

    return result;
}
