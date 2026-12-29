/*
 * AiBotAIGrind.cpp — area-grind behaviour for the autonomous AI bot.
 *
 * Split from the monolithic AiBotAI.cpp. THIS TU holds the grind domain:
 *   - CountNearbyHostiles (the isolation/overpull primitive)
 *   - SelectGrindTarget (priority scan: aggroed → objective rescan → indefinite XP mob),
 *     fronted by the [TEAMPLAY] focus-fire seam
 *   - DoGrindPatrol, ScanApproachTarget, ConvertMoveToGrindInPlace
 *
 * The file-local AiBotGrayLevel() helper is defined here (its only caller is
 * SelectGrindTarget, so it stays in this TU). All other definitions are members of
 * AiBotAI and link across the sibling TUs transparently; cross-TU members called from
 * here (ClearStoredPath) live in AiBotAIMovement.cpp.
 *
 * 2026-07-05 (chain queue + level band, pairs with AiBotDoctrineTeam.cpp v3):
 *   - SelectGrindTarget gains `Unit* pExcept` (default nullptr in the header declaration —
 *     every existing call site compiles untouched). The TeamAuto doctrine's mid-fight
 *     next-target election passes the CURRENT victim here so the scan can pre-elect the
 *     mob AFTER this one; without the exclusion the scan just hands back the mob already
 *     being killed and the chain queue never fills. Excluded at every pick site: the
 *     aggro-list scan, the objective ring/filler picker, and the indefinite-grind loop.
 *   - Priority 2b (indefinite grind) gains the LEVEL-BAND PREFERENCE (Nico, 2026-07-04:
 *     "level appropriate, preferably +-1, maybe 2 levels"): within the valid set the scan
 *     now prefers the nearest mob in [L-2, L+1] and only reaches for the L+2..L+3
 *     stragglers when the preferred band is empty. The hard skips are unchanged (grey
 *     below, > L+AIBOT_GRIND_HIGH_OFFSET above). This matters double under the one-picker
 *     doctrine: the anchor's pick is now the whole TEAM's fight, so its default diet
 *     should be the comfortable band, with orange-red only as the last resort.
 */

#include "AiBotAIMain.h"
#include "AiBotAITeamPlay.h"   // [TEAMPLAY] ResolveCombatTarget — the group focus-fire resolver
#include "AiBotCircuit.h"      // [CIRCUIT] probe macros (CIRCUIT_BOARD.md)
#include "Player.h"
#include <cstring>
#include <cstdio>
#include <set>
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
#include "MoveMap.h"

// ============================================================
// TASK_GRIND — Area grind behavior (Phase 2.5)
// ============================================================

// ============================================================
// SESSION 31: Count hostile creatures near a target position
//
// Used by SelectGrindTarget to prefer isolated mobs over pack
// centers. Counts alive, hostile, untapped creatures within
// `radius` of the candidate — excluding the candidate itself.
// ============================================================

uint32 AiBotAI::CountNearbyHostiles(Unit* pCandidate, float radius) const
{
    if (!pCandidate || !pCandidate->IsAlive())
    {   // cb:fold probed on next line
        CB_HIT(me->GetGUIDLow(), "cpp-grind: hostile tally skipped, candidate gone");
        return 0;
    }

    uint32 count = 0;
    std::list<Unit*> targets;
    MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck u_check(pCandidate, me, radius);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(targets, u_check);
    Cell::VisitAllObjects(pCandidate, searcher, radius);

    for (Unit* pUnit : targets)
    {
        if (pUnit == pCandidate)
            continue; // cb:fold hostile tally filter, count is the outcome
        if (!pUnit->IsAlive())
            continue; // cb:fold hostile tally filter, count is the outcome
        if (!pUnit->IsCreature())
            continue; // cb:fold hostile tally filter, count is the outcome
        if (!IsValidHostileTarget(pUnit))
            continue; // cb:fold hostile tally filter, count is the outcome
        // FACTION GATE (the neutral fix): only count units that will actually PILE ON when we pull —
        // i.e. reaction-hostile to us (proximity-aggro). IsValidHostileTarget/AnyUnfriendly include
        // NEUTRALS (a player CAN swing at them), but pulling a mob doesn't wake neutral bystanders, so
        // counting them falsely inflated the cluster depth and froze the pull next to killable mobs.
        // (Same-faction social-assist among a tight neutral pack is the one residue — a future one-
        // predicate add here; proximity-aggro is the whole starter-field case.)
        if (!me->IsHostileTo(pUnit))
            continue; // cb:fold hostile tally filter, count is the outcome
        if (static_cast<Creature*>(pUnit)->HasFlag(UNIT_DYNAMIC_FLAGS, UNIT_DYNFLAG_TAPPED)
            && !static_cast<Creature*>(pUnit)->IsTappedBy(me))
            continue; // cb:fold hostile tally filter, count is the outcome

        count++;
    }

    return count;
}

// ============================================================================
// [SPREAD] CountNearbyBots — anti-convergence primitive (FINDING_005)
//
// Counts OTHER AI bots within `radius` of a center — the signal that a grind spot is a dogpile
// (8 bots on the Dragonmaw camp → 20-48-attacker overpulls). Excludes self and our own
// groupmates (a GROUP is SUPPOSED to stack + focus-fire; only INDEPENDENT solo bots converging is
// the problem). Real players never count. Used by the TASK_GRIND engage gate to defer a solo
// filler grind out of an over-subscribed camp so the no-kill breaker relocates us elsewhere.
// ============================================================================
uint32 AiBotAI::CountNearbyBots(Unit* pCenter, float radius) const
{
    if (!pCenter)
    {   // cb:fold probed on next line
        CB_HIT(me->GetGUIDLow(), "cpp-grind: bot tally skipped, no center");
        return 0;
    }

    std::list<Player*> players;
    MaNGOS::AnyPlayerInObjectRangeCheck check(pCenter, radius);
    MaNGOS::PlayerListSearcher<MaNGOS::AnyPlayerInObjectRangeCheck> searcher(players, check);
    Cell::VisitWorldObjects(pCenter, searcher, radius);

    Group* pMyGroup = me->GetGroup();
    uint32 count = 0;
    for (Player* p : players)
    {
        if (!p || p == me)
            continue; // cb:fold bot tally filter, count is the outcome
        if (!p->IsBot())               // real players are not convergence
            continue; // cb:fold bot tally filter, count is the outcome
        if (pMyGroup && pMyGroup->IsMember(p->GetObjectGuid()))
            continue;                  // cb:fold bot tally filter (groupmates are meant to stack)
        ++count;
    }
    return count;
}



// ============================================================================
// SelectGrindTarget — COMPLETE METHOD REPLACEMENT
//   (2026-06-22 — Priority 2b indefinite-grind rework)
//   (2026-06-30 — wolf-meat fix: Priority 1's aggro match and Priority 2a's ring scan
//    now match m_currentTask.MatchesObjectiveEntry(...) — the primary dispatched entry
//    OR any tied item-drop alternate — instead of exact-equality on creatureEntry alone.
//    Priority 2a's ring scan also queries every non-zero alternate entry per rung, not
//    just the primary, merging results before picking.)
//   (2026-07-05 — pExcept + level band: see the file header. pExcept is the chain queue's
//    exclusion — the doctrine pre-elects the NEXT target mid-fight by passing the current
//    victim here; every pick site skips it. Priority 2b prefers [L-2, L+1] before the
//    L+2..L+3 stragglers.)
//
// 2b directive: find the NEAREST mob that is a real XP kill — preferring the comfortable
// band — and kill it; rescan; repeat.
//   - skip CREATURE_TYPE_CRITTER (8)  → no more chicken / sheep / cow farms (0 XP)
//   - skip grey (level <= gray)        → no XP, not worth a swing
//   - skip > L+AIBOT_GRIND_HIGH_OFFSET → don't suicide on a red (an L7 in Westfall finds
//                                        NOTHING valid → no kills → C# breaker hearths it out)
//   - PREFER [L-2, L+1]                → the team's default diet; L+2..L+3 only when the
//                                        preferred band is empty within the scan radius
//   - NEAREST within its tier: no density penalty, no center leash (bot-centric scan to
//                   AIBOT_GRIND_SCAN_YARDS). Chasing a valid mob a little further IS progress.
// ============================================================================

// Vanilla 1.12 grey-level formula (a mob AT OR BELOW this level gives the bot ZERO xp).
// Inlined exact (fork-independent) so the grind never wastes a swing on a no-xp mob.
static uint32 AiBotGrayLevel(uint32 plLevel)
{
    if (plLevel <= 5)  return 0;                            // cb:fold pure level formula, no bot context
    if (plLevel <= 39) return plLevel - 5 - plLevel / 10;   // cb:fold pure level formula, no bot context
    if (plLevel <= 59) return plLevel - 1 - plLevel / 5;    // cb:fold pure level formula, no bot context
    return plLevel - 9;
}

// Level-band preference for the indefinite grind (2026-07-05). File-local — only 2b reads
// them, and the hard ceiling stays AIBOT_GRIND_HIGH_OFFSET in the shared header.
static uint32 const AIBOT_GRIND_PREF_LOW  = 2;   // preferred band floor: L - 2 (clamped above grey)
static uint32 const AIBOT_GRIND_PREF_HIGH = 1;   // preferred band ceiling: L + 1

Unit* AiBotAI::SelectGrindTarget(Unit* pExcept) const
{
    if (m_currentTask.type != TASK_GRIND)
    {   // cb:fold probed on next line
        CB_HIT(me->GetGUIDLow(), "cpp-grind: scan skipped, task not grind");
        return nullptr;
    }

    // [DOCTRINE] SelectGrindTarget is now the PURE solo priority scan. The group focus-fire
    // override that used to prefix it here moved into the TeamAuto doctrine's AcquireTarget
    // (AiBotDoctrineTeam.cpp), the single owner of group-fight decisions — so this method is
    // doctrine-agnostic shared scan machinery that both Solo and TeamAuto call into. The
    // doctrine's chain queue calls it WITH pExcept = the current victim (pre-elect the mob
    // after this one); every other caller passes nothing and gets the old behaviour exactly.

    float const AGGRO_PENALTY = 15.0f;

    // ── Priority 1: already-aggroed mobs (both grind modes) ──
    // Anything on our threat list that matches the quest entry (or any hostile,
    // for the kill-anything grind) is handled first — we're already in combat
    // with it. Capped at 50y: an aggroed mob is by definition close.
    {
        float bestDist = 50.0f;
        Unit* bestTarget = nullptr;

        HostileReference* pRef = me->GetHostileRefManager().getFirst();
        while (pRef)
        {
            if (Unit* pTarget = pRef->getSourceUnit()) // cb:fold threat ref deref, verdicts probed inside
            {   // cb:fold threat ref deref, verdicts probed inside
                if (pTarget != pExcept &&
                    IsValidHostileTarget(pTarget) &&
                    !IsCombatIgnored(pTarget->GetGUIDLow()) &&
                    me->IsWithinDist(pTarget, bestDist))
                {   // cb:fold probed on next line
                    CB_HITV(me->GetGUIDLow(), "cpp-grind: aggro candidate in range", pTarget->GetEntry());
                    // Filler grind (entry==0) must NEVER pick a CITY GUARD: an L18 bot pulls an L47
                    // town guard, which social-assists + respawns → unwinnable 100-attacker chain-pull
                    // → overpull thrash → 1%-HP grind-lock (MSUIBotTracer FINDING_005). An explicit
                    // objective (entry!=0, MatchesObjectiveEntry) is still honored, so a legit
                    // guard-kill quest is untouched. P1 has no level ceiling of its own, so a guard the
                    // town aggros onto the bot would otherwise be re-selected here past P2b's ceiling.
                    if ((m_currentTask.creatureEntry == 0 &&
                         !(pTarget->IsCreature() && static_cast<Creature*>(pTarget)->IsGuard())) ||
                        (pTarget->IsCreature() &&
                         m_currentTask.MatchesObjectiveEntry(static_cast<Creature*>(pTarget)->GetEntry())))
                    {   // cb:fold probed on next line
                        CB_HIT(me->GetGUIDLow(), "cpp-grind: aggro candidate eligible");
                        float d = me->GetDistance(pTarget);
                        if (d < bestDist)
                        {   // cb:fold probed on next line
                            CB_HITV(me->GetGUIDLow(), "cpp-grind: aggro best so far", d);
                            bestDist = d;
                            bestTarget = pTarget;
                        }
                    }
                }
            }
            pRef = pRef->next();
        }

        if (bestTarget)
        {   // cb:fold probed on next line
            CB_HITV(me->GetGUIDLow(), "cpp-grind: picked aggroed target", bestTarget->GetEntry());
            return bestTarget;
        }
    }

    // Scores a creature list against the BOT and returns the best (lowest score).
    // score = distance-from-bot + 15*nearbyHostiles → prefers isolated mobs, walks
    // a little further to dodge a pack center. Filters: alive / valid-hostile /
    // untapped-by-others / not combat-ignored / not the chain-queue exclusion.
    // LOS only enforced when requireLos.
    auto pickBest = [&](std::list<Creature*> const& list, float maxDist, bool requireLos) -> Unit*
    {
        float bestScore = 99999.0f;
        Creature* best = nullptr;
        for (Creature* c : list)
        {
            if (c == pExcept)
            {   // cb:fold probed on next line
                CB_HIT(me->GetGUIDLow(), "cpp-grind: pick skip, chain exclusion");
                continue;
            }
            if (!c->IsAlive())
            {   // cb:fold probed on next line
                CB_HIT(me->GetGUIDLow(), "cpp-grind: pick skip, dead");
                continue;
            }
            if (!IsValidHostileTarget(c))
            {   // cb:fold probed on next line
                CB_HIT(me->GetGUIDLow(), "cpp-grind: pick skip, not valid hostile");
                continue;
            }
            if (IsCombatIgnored(c->GetGUIDLow()))
            {   // cb:fold probed on next line
                CB_HIT(me->GetGUIDLow(), "cpp-grind: pick skip, combat ignored");
                continue;
            }
            if (c->HasFlag(UNIT_DYNAMIC_FLAGS, UNIT_DYNFLAG_TAPPED) && !c->IsTappedBy(me))
            {   // cb:fold probed on next line
                CB_HIT(me->GetGUIDLow(), "cpp-grind: pick skip, tapped by other");
                continue;
            }
            float d = me->GetDistance(c);
            if (d > maxDist)
            {   // cb:fold probed on next line
                CB_HITV(me->GetGUIDLow(), "cpp-grind: pick skip, out of ring", d);
                continue;
            }
            if (requireLos && !me->IsWithinLOSInMap(c))
            {   // cb:fold probed on next line
                CB_HIT(me->GetGUIDLow(), "cpp-grind: pick skip, no los");
                continue;
            }

            if (NormalTooMuch(c))
                continue;   // [NORMAL-RULES] more than we can take would come along
            float score = d + const_cast<AiBotAI*>(this)->CountNearbyHostiles(c, 15.0f) * AGGRO_PENALTY;
            if (score < bestScore)
            {   // cb:fold probed on next line
                CB_HITV(me->GetGUIDLow(), "cpp-grind: pick best so far", score);
                bestScore = score;
                best = c;
            }
        }
        return best;
    };

    // ── Priority 2a: OBJECTIVE grind — bot-centric escalating rescan ──
    // After each kill the search re-anchors on the bot and steps the ring out
    // 50 → 100 → 150 → 200 until a valid quest mob is found, then stops. There is
    // NO fixed-center filter (the ring radius IS the whole allowance) and LOS is
    // dropped (we path to the spawn — we don't need to see it). First ring with a
    // hit wins; all four dry → fall through to filler/patrol. Gated to entry!=0 so
    // the kill-anything grind below keeps its tight 50y leash (no drift, Issue 4).
    // NO level-band preference here: an objective entry is what the quest names,
    // and the server only credits that exact entry (or a shipped tied alternate).
    if (m_currentTask.creatureEntry != 0)
    {   // cb:fold probed on next line
        CB_HITV(me->GetGUIDLow(), "cpp-grind: objective scan begins", m_currentTask.creatureEntry);
        // Scan entries: the primary dispatched objective + any tied item-drop alternates
        // (wolf-meat fix, 2026-06-30). Most legs carry only the primary (alts all 0, skipped).
        uint32 scanEntries[1 + AiBotTaskData::MAX_ALT_ENTRIES] = { m_currentTask.creatureEntry };
        int scanEntryCount = 1;
        for (int i = 0; i < AiBotTaskData::MAX_ALT_ENTRIES; ++i)
            if (m_currentTask.altCreatureEntries[i] != 0)
                scanEntries[scanEntryCount++] = m_currentTask.altCreatureEntries[i]; // cb:fold alt entry gather, scan probed below

        static float const kRungs[] = { 50.0f, 100.0f, 150.0f, 200.0f };
        for (float rung : kRungs)
        {
            std::list<Creature*> creatures;
            for (int i = 0; i < scanEntryCount; ++i)
                const_cast<Player*>(me)->GetCreatureListWithEntryInGrid(
                    creatures, scanEntries[i], rung);

            if (Unit* pick = pickBest(creatures, rung, /*requireLos*/ false)) // cb:fold ring pick deref, hit probed inside
            {   // cb:fold probed on next line
                CB_HITV(me->GetGUIDLow(), "cpp-grind: objective rescan hit ring", rung);
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                    "[AIBOT-GRIND] %s: objective rescan hit entry=%u at %.0fyd (ring=%.0f, %d entries scanned)",
                    me->GetName(), static_cast<Creature*>(pick)->GetEntry(), me->GetDistance(pick), rung, scanEntryCount);
                return pick;
            }
        }

        // Quest mob dry within 200y → opportunistic filler within 50y. Keeps the
        // bot killing (XP/loot) AND the filler KILL resets the C# 120s objective
        // deadline (confirmed-working — do NOT drop). This filler scan is intentionally
        // NOT entry-filtered (any hostile within 50y) — UpdateAI's kill-credit check
        // (MatchesObjectiveEntry) only advances killCount/killGoal for the primary or a
        // tied alternate, so an off-objective filler kill still resets the deadline but
        // never falsely advances this leg's count.
        std::list<Unit*> fillers;
        MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck u_check(me, me, 50.0f);
        MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(fillers, u_check);
        Cell::VisitAllObjects(me, searcher, 50.0f);

        std::list<Creature*> fillerCreatures;
        for (Unit* u : fillers)
            if (u->IsCreature())
                fillerCreatures.push_back(static_cast<Creature*>(u)); // cb:fold filler list assembly, pick probed below

        if (Unit* pick = pickBest(fillerCreatures, 50.0f, /*requireLos*/ true)) // cb:fold filler pick deref, pick probed inside
        {   // cb:fold probed on next line
            CB_HITV(me->GetGUIDLow(), "cpp-grind: filler target picked", pick->GetEntry());
            return pick;
        }

        CB_HIT(me->GetGUIDLow(), "cpp-grind: objective scan dry, no filler");
        return nullptr;   // 200y dry + no filler → caller falls back to DoGrindPatrol
    }

    // ── Priority 2b: INDEFINITE grind — NEAREST LEVEL-APPROPRIATE XP MOB (bot-centric) ──
    // The directive, literally: nearest mob that gives XP → kill it → rescan — PREFERRING
    // the comfortable band [L-2, L+1] and reaching for L+2..L+3 only when the band is empty
    // (2026-07-05: under the one-picker doctrine this scan feeds the whole team, so its
    // default diet must be the band, not whatever orange happens to stand closest). No
    // density scoring, no center leash. Skip critters (type 8) and grey (no XP) so the bot
    // never farms chickens/sheep; skip > L+HIGH so an L7 doesn't dive a red (it instead
    // finds nothing valid → no real kills → the C# no-progress breaker relocates/hearths it).
    uint32 const myLevel   = me->GetLevel();
    uint32 const grayLevel = AiBotGrayLevel(myLevel);
    uint32 const prefLow   = std::max(grayLevel + 1,
                                      myLevel > AIBOT_GRIND_PREF_LOW ? myLevel - AIBOT_GRIND_PREF_LOW : 1u);
    uint32 const prefHigh  = myLevel + AIBOT_GRIND_PREF_HIGH;

    std::list<Unit*> targets;
    MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck u_check(me, me, AIBOT_GRIND_SCAN_YARDS);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(targets, u_check);
    Cell::VisitAllObjects(me, searcher, AIBOT_GRIND_SCAN_YARDS);

    float bestPrefDist = 99999.0f, bestFallDist = 99999.0f;
    Creature* bestPref = nullptr;
    Creature* bestFall = nullptr;
    for (Unit* pUnit : targets)
    {
        if (pUnit == pExcept)
        {   // cb:fold probed on next line
            CB_HIT(me->GetGUIDLow(), "cpp-grind: xp scan skip, chain exclusion");
            continue;
        }
        if (!pUnit->IsCreature())
        {   // cb:fold probed on next line
            CB_HIT(me->GetGUIDLow(), "cpp-grind: xp scan skip, not a creature");
            continue;
        }
        Creature* c = static_cast<Creature*>(pUnit);
        if (!c->IsAlive())
        {   // cb:fold probed on next line
            CB_HIT(me->GetGUIDLow(), "cpp-grind: xp scan skip, dead");
            continue;
        }
        if (!IsValidHostileTarget(c))
        {   // cb:fold probed on next line
            CB_HIT(me->GetGUIDLow(), "cpp-grind: xp scan skip, not valid hostile");
            continue;
        }
        if (IsCombatIgnored(c->GetGUIDLow()))
        {   // cb:fold probed on next line
            CB_HIT(me->GetGUIDLow(), "cpp-grind: xp scan skip, combat ignored");
            continue;
        }
        if (c->HasFlag(UNIT_DYNAMIC_FLAGS, UNIT_DYNFLAG_TAPPED) && !c->IsTappedBy(me))
        {   // cb:fold probed on next line
            CB_HIT(me->GetGUIDLow(), "cpp-grind: xp scan skip, tapped by other");
            continue;
        }

        // skip critters (Cow/Sheep/Chicken — 0 XP farm)
        if (CreatureInfo const* ci = c->GetCreatureInfo()) // cb:fold creature info deref, critter verdict probed inside
        {   // cb:fold creature info deref, critter verdict probed inside
            // [NORMAL-RULES] Alone and only after experience: rare and elite ones are left alone (as in the TBC core).
            if (NormalRules() && !me->GetGroup() && ci->rank != CREATURE_ELITE_NORMAL)
                continue;
            if (ci->type == CREATURE_TYPE_CRITTER)
            {   // cb:fold probed on next line
                CB_HIT(me->GetGUIDLow(), "cpp-grind: xp scan skip, critter");
                continue;
            }
        }

        // skip CITY GUARDS — never a filler-grind target (unwinnable town chain-pull, FINDING_005).
        // This is the indefinite entry==0 scan, so the exclusion is unconditional here.
        if (c->IsGuard())
        {   // cb:fold probed on next line
            CB_HIT(me->GetGUIDLow(), "cpp-grind: xp scan skip, city guard");
            continue;
        }

        // skip grey (no XP) and reds (don't suicide — leave the bot to find something killable)
        uint32 const cl = c->GetLevel();
        if (cl <= grayLevel)
        {   // cb:fold probed on next line
            CB_HITV(me->GetGUIDLow(), "cpp-grind: xp scan skip, grey level", cl);
            continue;
        }
        if (cl > myLevel + AIBOT_GRIND_HIGH_OFFSET)
        {   // cb:fold probed on next line
            CB_HITV(me->GetGUIDLow(), "cpp-grind: xp scan skip, level too high", cl);
            continue;
        }

        if (!me->IsWithinLOSInMap(c))
        {   // cb:fold probed on next line
            CB_HIT(me->GetGUIDLow(), "cpp-grind: xp scan skip, no los");
            continue;
        }

        if (NormalTooMuch(c))
            continue;   // [NORMAL-RULES]
        float d = me->GetDistance(c);
        if (cl >= prefLow && cl <= prefHigh)
        {   // cb:fold probed on next line
            CB_HITV(me->GetGUIDLow(), "cpp-grind: xp candidate preferred band", cl);
            if (d < bestPrefDist)
            {   // cb:fold probed on next line
                CB_HITV(me->GetGUIDLow(), "cpp-grind: xp nearest preferred so far", d);
                bestPrefDist = d;
                bestPref = c;
            }
        }
        else if (d < bestFallDist)
        {   // cb:fold probed on next line
            CB_HITV(me->GetGUIDLow(), "cpp-grind: xp nearest fallback so far", d);
            bestFallDist = d;
            bestFall = c;
        }
    }

    if (bestPref)
        CB_HITV(me->GetGUIDLow(), "cpp-grind: xp target picked, preferred band", bestPref->GetEntry());
    else if (bestFall)
        CB_HITV(me->GetGUIDLow(), "cpp-grind: xp target picked, fallback band", bestFall->GetEntry());
    else
        CB_HIT(me->GetGUIDLow(), "cpp-grind: xp scan empty, nothing valid in radius");
    return bestPref ? bestPref : bestFall;
}


void AiBotAI::DoGrindPatrol()
{
    if (me->IsMoving() || me->IsInCombat())
    {   // cb:fold probed on next line
        CB_HIT(me->GetGUIDLow(), "cpp-grind: patrol hold, moving or combat");
        return;
    }
    // [SUI] An RTS-commanded or enlisted bot stands where it was told; no grind stroll.
    if (m_suiRtsHold || IsSuiConscripted())
    {   // cb:fold probed on next line
        CB_HIT(me->GetGUIDLow(), "cpp-grind: patrol hold, rts or conscripted");
        return;
    }
    if (me->GetMotionMaster()->GetCurrentMovementGeneratorType() != IDLE_MOTION_TYPE)
    {   // cb:fold probed on next line
        CB_HIT(me->GetGUIDLow(), "cpp-grind: patrol hold, motion busy");
        return;
    }
    if (m_wanderTimer > 0)
    {   // cb:fold probed on next line
        CB_HITV(me->GetGUIDLow(), "cpp-grind: patrol hold, wander timer", m_wanderTimer);
        return;
    }

    m_wanderTimer = urand(3000, 6000);  // faster than idle wander

    // Random point within grind radius from area center
    float angle = (float)(urand(0, 628)) / 100.0f;  // 0 to ~2*PI
    float dist  = (float)(urand(0, (uint32)(m_currentTask.radius * 100))) / 100.0f;
    float x = m_currentTask.x + dist * cos(angle);
    float y = m_currentTask.y + dist * sin(angle);
    float z = m_currentTask.z;

    me->GetRandomPoint(x, y, z, 5.0f, x, y, z);  // snap to valid terrain
    CB_HITV(me->GetGUIDLow(), "cpp-grind: patrol point issued", dist);
    MovePointRun(AIBOT_POINT_GRIND_PATROL, x, y, z);
}

// ============================================================
// §4: ScanApproachTarget — engage ANY valid in-log quest mob on the way
//     (COMPLETE METHOD REPLACEMENT — scatter "engage any valid mob" fix,
//      extended 2026-06-30 for tied item-drop alternates — the wolf-meat fix)
//
// The enriched MOVE_TO carries ONE primary creatureEntry (the dispatched objective, or
// the C#-resolved item-drop source) plus up to 3 tied alternates (altCreatureEntries —
// e.g. Young Wolf AND Timber Wolf both dropping Tough Wolf Meat at the same chance; C#
// has no real basis to prefer one, so it ships both rather than picking arbitrarily).
// The OLD scan keyed ONLY to the single dispatched entry AND required LOS, so the bot ran
// right past mobs valid for a DIFFERENT in-log quest, the SAME entry in a closer cluster
// it couldn't quite see, or a TIED alternate standing in the very field it was walking
// through — to march to one dispatched scatter coord. If another bot had already farmed
// that coord out, it dead-ended into GRIND_BLOCKED / "un-continuable" beside perfectly
// good targets.
//
// Now it engages the nearest live mob valid for ANY unmet kill objective we hold. The
// valid-kill UNION is built from three sources:
//   • the dispatched creatureEntry itself — the ONLY known kill creature for a pure
//     item-drop quest (the core quest row carries the item, not the creature; C#
//     resolved the drop source into creatureEntry),
//   • this leg's tied alternates (altCreatureEntries, 0 = unused slot), and
//   • for every INCOMPLETE quest in our own log, each ReqCreatureOrGOId slot that is a
//     CREATURE (>0) and still SHORT of its required count (a met slot's mob gives no
//     quest credit) — server-authoritative, no new wire field needed for this part.
//
// One bot-centric unfriendly sweep (not a per-entry grid query), filtered by entry ∈
// union. LOS is DROPPED to match the objective rescan in SelectGrindTarget — we PATH to
// the mob, we don't need to see it. The tap gate (UNIT_DYNFLAG_TAPPED && !IsTappedBy) and
// the combat-ignore set are honored exactly as the kill-credit path and the picker do.
//
// NOTE (kill-counting): UpdateAI's kill-credit check now matches
// m_currentTask.MatchesObjectiveEntry(victimEntry) — the primary OR a tied alternate —
// so engaging an alternate here correctly advances THIS leg's killCount/killGoal, not
// just a different quest's server-side credit. A mob engaged here for a DIFFERENT
// in-log quest's entry (not this leg's primary or alternates) is still credited to that
// OTHER quest server-side (shared kill credit), seen on the next STATE — the bot makes
// real batch progress instead of stranding on a dead coord.
// ============================================================
Unit* AiBotAI::ScanApproachTarget()
{
    if (m_currentTask.creatureEntry == 0)
    {   // cb:fold probed on next line
        CB_HIT(me->GetGUIDLow(), "cpp-grind: approach scan skipped, no objective entry");
        return nullptr;
    }

    // ── Build the valid-kill union from our own quest log ──
    std::set<uint32> validEntries;
    validEntries.insert(m_currentTask.creatureEntry);   // always the dispatched objective / item-drop source

    // Tied item-drop alternates for THIS leg (wolf-meat fix, 2026-06-30) — e.g. Young Wolf
    // and Timber Wolf both dropping Tough Wolf Meat at the same chance. 0 = unused slot.
    for (int i = 0; i < AiBotTaskData::MAX_ALT_ENTRIES; ++i)
        if (m_currentTask.altCreatureEntries[i] != 0)
            validEntries.insert(m_currentTask.altCreatureEntries[i]); // cb:fold alt entry gather, election probed below

    const auto& questMap = me->GetQuestStatusMap();
    for (const auto& pair : questMap)
    {
        const auto& qData = pair.second;
        if (qData.m_status != QUEST_STATUS_INCOMPLETE)
            continue;   // cb:fold quest tally filter (COMPLETE = objectives met, no kills owed; NONE/UNAVAILABLE = not held)
        Quest const* pQuest = sObjectMgr.GetQuestTemplate(pair.first);
        if (!pQuest)
            continue; // cb:fold quest tally filter, template missing
        for (int j = 0; j < QUEST_OBJECTIVES_COUNT; ++j)
        {
            int32 reqId = pQuest->ReqCreatureOrGOId[j];
            if (reqId <= 0)
                continue;   // cb:fold quest tally filter (0 = empty slot; <0 = gameobject objective, not a kill)
            if (qData.m_creatureOrGOcount[j] >= pQuest->ReqCreatureOrGOCount[j])
                continue;   // cb:fold quest tally filter (slot already satisfied, its mob yields no credit)
            validEntries.insert((uint32)reqId);
        }
    }

    // ── Bot-centric sweep for the nearest valid mob (no center-radius filter, no LOS) ──
    float searchRadius = (m_currentTask.radius > 10.0f) ? std::min(m_currentTask.radius, 60.0f) : 60.0f;

    std::list<Unit*> nearby;
    MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck u_check(me, me, searchRadius);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(nearby, u_check);
    Cell::VisitAllObjects(me, searcher, searchRadius);

    float bestDist = searchRadius;
    Unit* best = nullptr;
    for (Unit* u : nearby)
    {
        if (!u->IsCreature())
            continue; // cb:fold approach sweep filter, election probed below
        Creature* c = static_cast<Creature*>(u);
        if (!c->IsAlive())
            continue; // cb:fold approach sweep filter, election probed below
        if (validEntries.find(c->GetEntry()) == validEntries.end())
            continue;   // cb:fold approach sweep filter (not valid for any unmet objective we hold)
        if (!IsValidHostileTarget(c))
            continue; // cb:fold approach sweep filter, election probed below
        if (IsCombatIgnored(c->GetGUIDLow()))
            continue; // cb:fold approach sweep filter, election probed below
        if (c->HasFlag(UNIT_DYNAMIC_FLAGS, UNIT_DYNFLAG_TAPPED) && !c->IsTappedBy(me))
            continue; // cb:fold approach sweep filter, election probed below
        if (NormalTooMuch(c))
            continue;   // [NORMAL-RULES] what we would not pull is no reason to stop here
        // NO center-radius filter, NO LOS — scan around the bot, path to it (§4.2).
        float d = me->GetDistance(c);
        if (d < bestDist)
        {   // cb:fold probed on next line
            CB_HITV(me->GetGUIDLow(), "cpp-grind: approach nearest so far", d);
            bestDist = d;
            best = c;
        }
    }
    if (best)
        CB_HITV(me->GetGUIDLow(), "cpp-grind: approach target elected", best->GetEntry());
    else
        CB_HIT(me->GetGUIDLow(), "cpp-grind: approach scan empty");
    return best;
}

// ============================================================
// §4: ConvertMoveToGrindInPlace — turn the enriched MOVE_TO into a GRIND, here
//
// Re-centering the grind on the bot's CURRENT position is the whole "we don't
// need the exact center" enrichment: SelectGrindTarget's center-radius filter
// (filter #3) now passes for the local cluster instead of rejecting it against
// the deep coord. creatureEntry / killGoal / killCount are left intact — the grind
// counts kills (m_lastVictimEntry == creatureEntry) and emits TASK_COMPLETE at
// kill_count exactly as a normal grind, which the C# merged step reads as
// "objective done". Issues no movement → reentrancy-safe from a motion callback.
// ============================================================
void AiBotAI::ConvertMoveToGrindInPlace()
{
    m_currentTask.type = TASK_GRIND;
    m_currentTask.x = me->GetPositionX();
    m_currentTask.y = me->GetPositionY();
    m_currentTask.z = me->GetPositionZ();
    if (m_currentTask.radius < 10.0f)
        m_currentTask.radius = 40.0f; // cb:fold radius floor default, conversion probed below
    ClearStoredPath();
    CB_HITV(me->GetGUIDLow(), "cpp-grind: move converted to grind in place", m_currentTask.creatureEntry);

    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
        "[AIBOT-PATH] %s: objective MOVE_TO -> GRIND in place (entry=%u goal=%d r=%.0f) at (%.1f, %.1f, %.1f)",
        me->GetName(), m_currentTask.creatureEntry, m_currentTask.killGoal,
        m_currentTask.radius, m_currentTask.x, m_currentTask.y, m_currentTask.z);
}