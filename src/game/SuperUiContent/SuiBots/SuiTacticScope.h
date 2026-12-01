#pragma once

// =====================================================================================================================
// [TACTICS LAW] Raid tactic containment (owner, 2026-11-15): "keep it contained to the raid it's on ... it's invalid when
// we are talking about raids where the behavior is pack/boss specific."
//
// Every tactic added for a raid fight is registered here with the raid it was made for (map ids) and, where it is about
// particular creatures, the creature entries (a boss, a pack's kinds). The code that applies it asks SuiTactic::On(me,
// id, subject) and keeps the previous behaviour everywhere else - never a generic change that silently reaches every
// other raid, dungeon and boss already working. Widening a tactic to another raid or boss is an edit of its row here,
// made after that fight showed the need, with the evidence in the row's `origin`.
//
// A row with no map is refused by tools/raid-tactic-scope-check.sh (MSUIClient repo); so is a dated [TACTICS] comment
// from 2026-11-15 on in SuiBots/ or SuiAutopilot.cpp without a SuiTactic::On gate beside it. Law: MSUIClient
// shared_docs/RAID_TACTIC_SCOPE_LAW.md.
// =====================================================================================================================

#include "Common.h"
#include "Unit.h"
#include "Map.h"

namespace SuiTactic
{
    enum Id : uint8
    {
        CampHoldTankTarget,      // autopilot: a tank stays at the camp only while its own target is there too
        FlooredRiserNoDamage,    // no direct damage on a Core Hound held at its floor while a kin stands above it
        BurstEarlySlowed,        // a death-burster's circle is fire from 35 % (50 % while slowed), not 20 %
        PetHoldAtCamp,           // pets wait at the camp with their owners while the pull comes in
        HotWalkCamp,             // a lured boss's camp keeps clear of his walk where it passes idle packs
        IdleReachHazard,         // healers and casters step out of a sleeping pack's reach during a fight
        IdleReachAllRoles,       // ...tanks and melee too (their fire escapes land outside it)
        PeelToTank,              // a healer/caster an elite is hitting walks to the nearest tank
        NoDodgeOwnAttacker,      // nobody steps out of the front of the mob that is hitting them
        ConeAvoidsIdleBossRoam,  // a cone step never ends inside an idle boss's whole roam
        ShortRepeatWipeHold,     // a boss's repeated threat wipes hold the raid 4 s, not up to 30 s
        NoBubbleUnderBoss,       // a paladin tank held by the boss never Divine Shields (Lay on Hands instead)
        AirborneMeleeSpread,     // while the boss is airborne, at most two melee per small add
        HealWalkAvoidsArcs,      // a healer's closing walk never crosses a breather's other arc
        PrePullFearWard,         // priests Fear Ward every tank before the pull
        FearWardEveryTank,       // with the boss tank and backup warded, the other tanks get one too
        CouncilNo2HForTank,      // loot council never hands a tank a two-handed weapon
        CouncilWearsChoice,      // loot council skips pieces the member's scoring rejects and puts the chosen piece on itself
        SaveTauntForLanding,     // tanks never taunt the boss while she is airborne: the taunt is kept for her landing
        WallAwayFromRaid,        // the cone boss's wall is the one with the fewest members between her head and it
        HealersDecursedFirst,    // decursers take the healers first and walk to a cursed healer out of their reach
        NoTurnAfterLanding,      // once she has landed (below 40 %) her tank holds her where she faces: no wall turning
        RiserKeepsFightOpen,     // a pack member lying down that rises again keeps the fight open (no "fight over")
        RiserBurstFocus,         // the pack's burst: everyone stays on its low one, then all on the lowest left
        SpawnerFirstForRanged,   // the ranged kill this summoner before its multiplying spawn; the melee keep the spawn down
        DamageRaceNoThreatHold,  // a damage-race boss: no damage dealer or healer holds for threat on it
        PeelOutsideFireShield,   // a peel stops outside a Flameguard's Fire Shield pulse, not at the tank's feet
        TanksStageForLanding,    // the boss's two top tanks wait at its landing spot before it lands
        BanishPackElementals,    // warlocks banish a pack's banishable elementals at the pull; the immune ones die first
        OnyxiaThreatDiscipline,  // the 11-14 threat rules: tanks-first windows, backup tank, 75/80 % caps, healer holds
        TankHoldsBossAtCamp,     // between pulses the boss's tank walks him back to the fight's camp (no drift)
        PatrolBackoffWholeRaid,  // a timed walker's back-off triggers on the nearest member, not only on the leader
        WideIdlePackReach,       // a sleeping elite of these kinds is credited 34 yd of reach, not 28
        BackoffAwayFromWalker,   // the leader's back-off from a timed walker replaces its walk and heads away from him
        GarrTanksAtCamp,         // the tanks wait at the camp for this pack instead of walking out with the puller
        SkipUnambushablePatrol,  // a patroller with no clear ambush three times running is skipped for 15 min
        DeepBreathEscape,        // a forecast Deep Breath is escaped once to the nearest spot outside every impact, held
        WhelpPostsAtSpawns,      // the off-tanks hold posts at the two whelp spawn points and take the whelps there
        LandingHeadSpot,         // landed, her two tanks hold her head spot and anyone else she turns on brings her there
        FlanksOffHeadDirection,  // landed, the raid's flanks are measured from her fixed head direction, not her facing
        LandingDescentHold,      // airborne under 40 % (her script resets threat as she turns to land): tanks first
        PairMeetsHer,            // landed away from her landing spot: the main pair tank takes her there and walks her home
        WhelpsWalkedToTanks,     // a whelp on a healer/caster: it walks the whelp to the nearest tank outside her pair
        NoSplashOnLooseWhelps,   // no area spell of a non-tank reaches a whelp no tank holds
        WhelpSpawnKeepOut,       // healers and casters keep 20 yd off the whelp spawn points (a new wave takes the nearest)
        CorridorClearOfPacks,    // a corridor pull plan needs its pull spot and camp 20 yd clear of idle packs
        SelfAreaTaunt,           // Challenging Shout (a self-centred area taunt) is cast on myself, for >= 2 loose mobs in 10 yd
        HealerLaneClear,         // airborne at a flight point: a HEALER deep in that point's Deep Breath lane steps out early (<= 26 yd)
        PatrolAmbushClear,       // a trash patrol's ambush point needs 35 yd from idle packs, or it is "no clear ambush"
        LureNeedsPackDead,       // Lucifron's lure counts every LIVING Core Hound within 40 yd of it, idle or not
        OnyxiaBeforeWhelps,      // her (elite) whelps do not put Onyxia behind them in the kill order
        PatrolWalksOverlap,      // a trash patrol's ambush counts other lone trash patrols where they stand, not along their walk
        RaidWideSpawnTarget,     // one multiplying spawn (Lava Spawn) is the whole raid's target until it dies
        FlooredRiserStopSwing,   // no white swing / landing cast on a Core Hound held at its floor while a kin stands above it
        RoomPatrolTagToCamp,     // a patrol a boss waits for with no clear ambush: tagged where it walks clear, fought at the camp
        CrowdedPatrolTimesPull,  // a patrol just found with no clear ambush times the next pull whose pack its walk passes
        WhelpPostSweepsHealers,  // an Onyxia whelp-post tank with no whelp of its own picks up a whelp on a healer near its post
        LavaPackPullByElemental, // a Firewalker/Flameguard/Lava Elemental pack is pulled by one of its Lava Elementals
        LavaPackCampClear,       // a camp closer than 55 yd to an idle Lava pack is crowded: that pack goes first
        CorridorSkipHolds,       // a patrol skipped by corridor-clear-of-packs is not un-skipped as 'in the way': what it blocks waits with it
        GiantPackBeforeFirelord, // an idle Molten Giant/Destroyer pack within 20 yd of a Firelord/Annihilator pull goes first
        BossPassSkipHolds,       // room trash whose walk passes the boss stays put off; another pack member / room pack is tried
        NoPlanNoWalkIn,          // a Firelord/Annihilator with no pull plan is not walked at: hold at the clear spot, then skip once
        TimedWalkerGoesFirst,    // a patrol the walk has backed off from for 120 s becomes the next pull itself
        TimedWaitNotSelf,        // a pull is never 'timed' around the target itself (wait for X to walk away from X)
        WhelpsOffHealers,        // Onyxia's (elite) whelps on a healer are peeled like small adds: melee always, ranged within 25 yd
        NoPlanSkipHolds,         // a Firelord/Annihilator skipped for having no plan stays skipped; what it stands in front of waits with it
        AmbushSkipHolds,         // a patrol skipped for having no ambush stays skipped; a pull whose walk passes it waits with it
        RouteRunner,             // the raid runs its fixed route (sui-raid-route.json) and live pull orders, no reactive planning
        HumanRest,               // on a route the raid rests like people do: healers' mana and real wounds, not every bar full
        NoHoldByBossRoom,        // a big lone creature is not held where it aggroed within 60 yd of an idle boss's pack
        RebounderAllowlist,      // in these raids only Core Ragers count as healing themselves whole; nothing new is learned
        HoundCampOffBoss,        // an Ancient Core Hound is brought back to a camp at least 85 yd from an idle boss
        RagnarosMeleeThreat,     // whoever stands in his melee reach keeps under the tank's threat; ranged out of reach never holds
        HunterDeadZoneRange,     // a hunter whose target is held by someone else steps out of the dead zone before it melees
        RaidLifeTap,             // a warlock with a healer near taps at 30 % mana down to half health
        RagnarosRangedOutOfReach, // ranged and healers stand outside his melee reach (+3 yd): spells measure from his 20 yd reach
        RagnarosTankHealers,     // three healers in five lean on the tanks, and every healer takes a tank under 65 %
        RagnarosRangedBand,      // ranged spread and clear within their spell range from his reach (28 yd), not 33 yd from his body
        SonsOfFlameRace,         // Ragnaros' Sons are a damage race: no threat holds, melee swing through their 50-damage Lava Shield
        SonsOfFlamePickup,       // tanks claim the nearest Son at the spawn and hold it; casters keep clear of tanked Sons; tanks healed first
        SonsOfFlameBanish,       // warlocks keep one Son each banished (never the kill target, never the last free one)
        RagnarosHealerMana,      // healers drink a mana potion / rune once a whole potion's mana is missing, not at 25 %
        RaidPrepSets,            // the autopilot sells junk, puts on a boss's wearSet and groups the tanks with the tank paladin
        RuneNeedsQuintessence,   // a Molten Core rune is doused only by a member casting Aqual/Eternal Quintessence on it
        GarrAddsFirst,           // Garr: no damage on him while a Firesworn lives; the banished come out one at a time
        LavaSpawnSpread,         // Firelord packs: at most 3 damage dealers per Lava Spawn, the rest on a Firelord; no far chase
        GeddonFarLure,           // Baron Geddon: lured at the far end of his walk, camp > 75 yd off it and > 100 yd from P91261
        P91261Kite,              // Lava pack P91261 (inside Geddon's loop): pulled alone in his lap window, kited to a far camp
        GeddonDrag,              // Baron Geddon: the tank drags him 109 yd north to a camp > 100 yd from P91261, healers walk out
        MagmadarFireFront,       // Magmadar: a fire escape never ends inside his front cone
        OnyxiaMainTank,          // Onyxia: no tank takes her off her holder untaunted; healers pre-move out of the long breath lane
        OnyxiaLandingTaunt,      // landed (P3) on someone outside her pair: whichever pair tank is not her victim taunts her, facing her
        OneTaunterPerTarget,     // one taunter per target per 3 s (a claim keyed by the target's guid)
        WhelpShoutsEarly,        // whelp-post shouts: Demoralizing Shout at 1 bare whelp (was 2), Challenging Shout at 3 loose (was 4)
        WhelpWaveTanksFirst,     // healers hold heals on members above 40 % for 2 s after each whelp wave spawns
        OnyxiaHealerSpots,       // fixed healer spots: per breath lane at a flight point (5 north / 4 south), P3 flank spots by her landing
        WhelpGroupGuards,        // one whelp tank and 1-2 mages per healer group, within 8 yd of the group's fixed spot
        ChallengingShoutForP2,   // Onyxia: Challenging Shout only after her liftoff, never on the tunnel Onyxian Warders
        WalkerFirstTag,          // MC walkers: one that blocks routed steps twice is the next pull, tagged at the clearest point of its walk
        ComputedRouteSpot,       // MC: a routed step with no data spot gets a computed pull spot on the camp line, never the pack itself
        WalkOutReach,            // the walk out to a pull never crosses the hybrid bar (target reach+1, linked mates reach, unlinked reach+7)
        RiserBurstCoverage,      // the burst: a floored hound nobody is on gets the 2-3 nearest bots with sight (ranged walk to sight)
        LucifronDispel,          // Lucifron: Impending Doom first (soonest tick), one dispeller per copy, top-up, curse off healers
        OnyxiaP1Drag,            // Onyxia P1: only her victim moves her - turn in place near the anchor, <= 4 yd melee drag steps, else hold in place
        OnyxiaP3InPlace,         // Onyxia P3: held where she landed, head to the nearest wall away from the raid; the second pair tank at her flank
        OnyxiaP3ThreatDelay,     // Onyxia P3: damage waits 3 s after a tank first holds her after the landing (Taunt landed or first hit)
        OnyxiaP3PairFromLiftoff, // Onyxia P3: the landing pair = the two tanks kept off guard duty at liftoff; replacements from the backups, never a guard
        OnyxiaGuardSpotFirst,    // Onyxia guard mages: at the guard spot no spread/clear/sight/chase/peel step moves them, only a current-breath dodge
        OnyxiaBreathPreMove,     // Onyxia P2: at each flight point every member within the forecast lane + 5 yd walks to the nearest point outside it
        WalkClearOfPacks,        // MC: every leader walk between steps keeps reach + 7 from every idle non-target pack: re-route, else pull it next, else restore
        FirelordCampHold,        // MC Firelord area (ruling 151): tanks hold their mobs within 15 yd of the camp, melee no chase past it, ranged within 30 yd
        ImpRoomPlainPacks,       // MC imp room (ruling 156): Surgers 56841-56843 and the room's imps as plain packs - no walker timing for them
        WalkDeferredPacks,       // MC routes (ruling 155 (1) / 148): walks + camp checked against deferred/skipped steps' live packs only
        ImpRoomSurgerHandoff,    // MC imp room (ruling 155 (2)): a Surger step beside a pack goes to the ambush at once, not the 150 s hold
        SpawnYoungestFirst,      // MC Lava Spawns (ruling 153 A): the raid's spawn = the youngest (10 s to its Split); no 3-dealer cap under 10 s; ranged may chase
        SpawnClumpAoE,           // MC Lava Spawns (rulings 149/153 B): 4+ within 10 yd for 5 s -> mages/shamans/druids/hunters hit the clump (no fire)
        SpawnNotSpareElite,      // MC Lava Spawns (ruling 153 C): not counted as elites by the warlock/mage spare-elite CC
        Count
    };

    struct Scope
    {
        Id id;
        char const* key;
        uint32 maps[4];          // raid map ids it applies on; at least one (no global tactics)
        uint32 entries[12];      // creature entries it is about; all zero = the whole raid
        char const* origin;      // the fight that showed the need
    };

    // Raid maps
    uint32 constexpr kOnyxia = 249, kMoltenCore = 409;

    inline Scope const kScopes[] =
    {
        { CampHoldTankTarget,     "camp-hold-tank-target",   { kMoltenCore }, {},
          "2026-11-15 R3W0 MC Lucifron: tanks ran 45 yd out to the paladin's hounds, held them on his walk" },
        { FlooredRiserNoDamage,   "floored-riser-no-damage", { kMoltenCore }, { 11671 },
          "2026-11-15 R3W0 MC Lucifron: Core Hounds floored one at a time by the tanks' own strikes for 167 s" },
        { BurstEarlySlowed,       "burst-early-slowed",      { kMoltenCore }, { 12099 },
          "2026-11-15 R3W0 MC Garr: Magma Shackles held rogues in a Firesworn's eruption" },
        { PetHoldAtCamp,          "pet-hold-at-camp",        { kMoltenCore }, {},
          "2026-11-15 R3W0 MC Geddon: a cat bit Geddon on his walk beside a Firewalker pack" },
        { HotWalkCamp,            "hot-walk-camp",           { kMoltenCore }, { 12056 },
          "2026-11-15 R3W0 MC Geddon: 98 % wipes, the camp beside his walk where it passes a pack" },
        { IdleReachHazard,        "idle-reach-hazard",       { kMoltenCore }, {},
          "2026-11-15 R3W0 MC Geddon: healers 21-29 yd from the Firewalker pack, it joined at +47/+93 s" },
        { IdleReachAllRoles,      "idle-reach-all-roles",    { kMoltenCore }, {},
          "2026-11-15 R3W1 MC Geddon: tanks stepped out of his Inferno onto his Firewalker pack" },
        { PeelToTank,             "peel-to-tank",            { kMoltenCore }, { 11666, 11667, 12076, 12100 },
          "2026-11-15 R3W1 MC: Geddon's Firewalker/Flameguard/Lava Elemental packs on healers, no Taunt landed" },
        { NoDodgeOwnAttacker,     "no-dodge-own-attacker",   { kMoltenCore }, { 11666, 11667, 12076, 12100 },
          "2026-11-15 R3W1 MC: healers stepped out of the front of their own attacker every 1-2 s" },
        { ConeAvoidsIdleBossRoam, "cone-avoids-idle-boss",   { kMoltenCore }, {},
          "2026-11-15 R3W1 MC: a mage's cone step 40 yd from Shazzrah's home woke him" },
        { ShortRepeatWipeHold,    "short-repeat-wipe-hold",  { kMoltenCore }, { 12264 },
          "2026-11-15 R3W1 MC Shazzrah: Gate wipes every ~45 s, 30 s holds, 680-808 raid dps" },
        { NoBubbleUnderBoss,      "no-bubble-under-boss",    { kOnyxia }, { 10184 },
          "2026-11-15 R3W2 Onyxia: the paladin tank's Divine Shield at +16 s sent her into the raid" },
        { AirborneMeleeSpread,    "airborne-melee-spread",   { kOnyxia }, { 10184 },
          "2026-11-15 R3W2 Onyxia phase 2: seven rogues on one whelp, one Engulfing Flames, 15 dead" },
        { HealWalkAvoidsArcs,     "heal-walk-avoids-arcs",   { kOnyxia }, { 10184 },
          "2026-11-15 R3W2 Onyxia phase 3: healers crossed her front, one Flame Breath killed 8" },
        { PrePullFearWard,        "pre-pull-fear-ward",      { kOnyxia }, {},
          "2026-11-15 R3W0 Onyxia: two phase-3 wipes began with a feared, unwarded tank" },
        { FearWardEveryTank,      "fear-ward-every-tank",    { kOnyxia }, {},
          "2026-11-15 R3W0 Onyxia: the first ward came 35 s after she landed" },
        { CouncilNo2HForTank,     "council-no-2h-for-tank",  { kOnyxia, kMoltenCore }, {},
          "2026-11-15 R3W0/R3W1: Earthshaker handed to a tank at every council, never worn" },
        { SpawnerFirstForRanged,  "spawner-first-for-ranged", { kMoltenCore }, { 11668 },
          "2026-11-17 R3W6/W9/W16 MC: three two-Firelord pulls ran away into +117/+211/+223 Lava Spawns (they split every 10 s) while the whole raid killed spawns and both Firelords stood at 34-44 % summoning more" },
        { RiserBurstFocus,        "riser-burst-focus",       { kMoltenCore }, { 11671 },
          "2026-11-17 R3W11/R3W12 MC: a Core Hound pack rose 27 times in 595 s (W11, 33 dead); in the burst the last two at 5-6 % lived through the window while ~60 'focus -> Core Hound' switches went out in 3 s (each bot's share reshuffled at every fall)" },
        { RiserKeepsFightOpen,    "riser-keeps-fight-open",  { kMoltenCore }, { 11671 },
          "2026-11-16 R3W8/R3W9 MC: a Core Hound pack's fight was closed while hounds lay down; they rose, the raid walked off, a 1 s '2 dead wipe' (W8) and Lucifron joining the risen pack (W9, 38/40)" },
        { NoTurnAfterLanding,     "no-turn-after-landing",   { kOnyxia }, { 10184 },
          "2026-11-16 R3W8/R3W9 Onyxia: every phase-3 wall turn swept her Flame Breath across the raid (hits up to 59 deg off her facing on members already moving out); W9 att. 1 33 %, att. 2 wipe" },
        { HealersDecursedFirst,   "healers-decursed-first",  { kMoltenCore }, { 12264 },
          "2026-11-16 R3W7 MC Shazzrah 31 %: five priests dead by +50 s to doubled Arcane Explosions (~2000); they stood out of the mages' 30 yd decurse reach - 1-4 decurses each against 13-18 for the paladins beside the mages" },
        { WallAwayFromRaid,       "wall-away-from-raid",     { kOnyxia }, { 10184 },
          "2026-11-16 R3W7 Onyxia 33 %: her head was turned to the nearest wall, 28 yd west, where the healers and ranged stood - one Flame Breath at +311 s killed 3, the next 3 more" },
        { SaveTauntForLanding,    "save-taunt-for-landing",  { kOnyxia }, { 10184 },
          "2026-11-16 R3W6 Onyxia 39 %: tanks taunted her in the air (no effect), Taunt was on cooldown when she landed, a hunter held her and one Flame Breath killed 6" },
        { CouncilWearsChoice,     "council-wears-choice",    { kOnyxia, kMoltenCore }, {},
          "2026-11-16 R3W5: Staff of Dominance + Earthshaker 'in bags' on an Arms warrior at every council (both scored -100000, worn sword+shield -200000); Helm of Wrath, Belt/Sabatons of Might, Eskhandar's Collar lost to 'Sylwhisper has no bag room'" },
        { DamageRaceNoThreatHold, "damage-race-no-hold",     { kMoltenCore }, { 12264 },
          "2026-11-15 R3W2 MC Shazzrah: 44 % at 646 raid dps, 154 threat holds at 0 threat; guides race him" },
        { PeelOutsideFireShield,  "peel-outside-fire-shield", { kMoltenCore }, { 11667 },
          "2026-11-15 R3W2 MC: three Geddon-pack wipes; peeled healers stood 2.5 yd from the tank in the 10 yd Fire Shield" },
        { TanksStageForLanding,   "tanks-stage-for-landing", { kOnyxia }, { 10184 },
          "2026-11-15 R3W3 Onyxia: she landed 66-88 yd from every tank, a warlock held her, one Flame Breath killed 6" },
        { BanishPackElementals,   "banish-pack-elementals", { kMoltenCore }, { 12076, 12100, 12099 },
          "2026-11-15 R3W3 MC: three wipes on Firewalker+Flameguard+Lava Elemental packs, no banish until a 5th elite joined; R3W5 Garr's Firesworn (12099): two warlocks dead at +7 s, banishes broke at +34 s, 4 loose" },
        { OnyxiaThreatDiscipline, "onyxia-threat-discipline", { kOnyxia }, { 10184 },
          "2026-11-14 Onyxia dev rounds (taunt-immune boss, threat wipes, landing); generic until 11-15, held MC bosses and trash back" },
        { TankHoldsBossAtCamp,    "tank-holds-boss-at-camp", { kMoltenCore }, { 12056 },
          "2026-11-16 R3W4 MC Geddon 20 %: Inferno steps walked him 90 yd south into a corner, one Inferno killed 4 tanks + 5 healers" },
        { PatrolBackoffWholeRaid, "patrol-backoff-whole-raid", { kMoltenCore }, { 12056, 12118 },
          "2026-11-16 R3W4 MC Geddon 98 %: back-off began at the leader's 51 yd, a rogue was 9 yd from him and he woke with a pack; R3W5 Lucifron (same back-off, 40/40)" },
        { SkipUnambushablePatrol, "skip-unambushable-patrol", { kMoltenCore }, { 12101, 11673 },
          "2026-11-16 R3W5 MC: a Lava Surger (56847) with 'no clear way to an ambush' was re-chosen 1786 times, the raid stood 35 min before Golemagg; R3W6: skipped, it walked into the Lava Elemental pack pulled next at +16 s (40/40) - a skipped one now times the pulls near its walk | widened 2026-11-20 R4W3 MC 11:50-12:20 to the Ancient Core Hound (11673): with patrol-ambush-clear it had no ambush and was re-chosen 1287 times in 30 min (stall)" },
        { GarrTanksAtCamp,        "garr-tanks-at-camp",      { kMoltenCore }, { 12057, 12099 },
          "2026-11-16 R3W5 MC Garr 40/40 twice: the paladin tank walked out with the puller and six Firesworn killed him in 0.1 s at the pull" },
        { BackoffAwayFromWalker,  "backoff-away-from-walker", { kMoltenCore }, { 12056, 12118 },
          "2026-11-16 R3W5 MC Lucifron 40/40: 'backing off' four times while the walk to his Core Hounds went on - 56 -> 26 yd, he and 5 hounds woke on the leader; R3W8 twice 38/40 + 40/40: the raid waited at a camp on his walk while he came at it (91 -> 67 -> 43 yd)" },
        { WideIdlePackReach,      "wide-idle-pack-reach",    { kMoltenCore }, { 11666, 11667, 12076, 12100 },
          "2026-11-16 R3W4 MC Geddon 44 %: a mage's step after a Living Bomb stopped 29 yd from pack 56722-24 (28 yd credited); it aggroed, 40/40" },
        { DeepBreathEscape,       "deep-breath-escape",      { kOnyxia }, { 10184 },
          "2026-11-18 R4W0 Onyxia att. 1 39 %: one Deep Breath at +126 s killed 5 mages + a priest; its 12 forecast impacts (30 yd, spell_target_position) were known 6 s ahead, but the step-out rings stopped at 25 yd, refused paths into the next circle, and the facing-based line step re-aimed bots onto the centre line" },
        { WhelpPostsAtSpawns,     "whelp-posts-at-spawns",   { kOnyxia }, { 10184 },
          "2026-11-18 R4W0 Onyxia att. 1 39 %: 30 of 40 deaths took whelp melee; the six tanks chased whelps one at a time across the lair (focus switches 36-40 each), 132 Taunts refused for reach, 330 Mocking Blows for stance, 0 Challenging Shouts; the script sends each new whelp at a random member from two fixed spawn points" },
        { LandingHeadSpot,        "landing-head-spot",       { kOnyxia }, { 10184 },
          "2026-11-18 R4W0 Onyxia drill, 3 kills in 12: after the landing her target stayed a ranged member from the air for 4-38 s (11 of 12 pulls); that member stepped out of her front, she followed and her Flame Breath swept the raid (10-25 hit by one breath in 9 pulls); her two staged tanks left the head spot (out of her front, not her victim) and a whelp-post tank chased her and walked her back to its post" },
        { FlanksOffHeadDirection, "flanks-off-head-direction", { kOnyxia }, { 10184 },
          "2026-11-19 R4W0 Onyxia drill 2 pull 3 17 %: her pair tank held her at the head spot, her Knock Away moved him 6 yd and she turned with him; 21 members re-picked flank spots from her new facing in the same second, walked through her front and one Flame Breath hit them (-25..-32 deg, all moving)" },
        { LandingDescentHold,     "landing-descent-hold",    { kOnyxia }, { 10184 },
          "2026-11-19 R4W0 Onyxia drill 2, 3 kills in 12: her script resets threat (DoResetThreat) as she turns to land at < 40 %; the casters fired through the descent and a caster held her at touch-down in 4 of 6 pulls (pull 9: a mage 1348, her pair tank 744); her breath on him and the next killed 13-26" },
        { PairMeetsHer,           "pair-meets-her",          { kOnyxia }, { 10184 },
          "2026-11-19 R4W0 Onyxia drill 2 pulls 7/9/10: at < 40 % west of x -40 she lands at her south point and fights from 25-40 yd west of her landing spot; her pair stood at the head spot 25-36 yd from her, a whelp-post tank kept whelps, she stayed on casters 10-20 s" },
        { WhelpsWalkedToTanks,    "whelps-walked-to-tanks",  { kOnyxia }, { 11262 },
          "2026-11-19 R4W0 Onyxia drill 3 pulls 3-6: whelps killed 24/27/33/31 of 40 in phase 2 - each whelp attacks a random member, and the healers and casters it chose stayed where they were while the post tanks waited at the spawn points" },
        { NoSplashOnLooseWhelps,  "no-splash-on-loose-whelps", { kOnyxia }, { 11262 },
          "2026-11-19 R4W0 Onyxia drill 3 pulls 4-6: mages' Arcane Explosion / Frost Nova were the first hit on 42-47 whelps a pull that were on no tank yet (the splash rule treats a mob on a non-tank as loose); the whelps turned on the 3.2k-health mages, then on the healers beside them" },
        { WhelpSpawnKeepOut,      "whelp-spawn-keep-out",    { kOnyxia }, { 10184 },
          "2026-11-19 R4W0 Onyxia drill 3 pull 8 40 %: a wave of 8 whelps all went for two priests standing 10-13 yd from the east spawn point (lane spot, heal walk, peel to the post tank there) - both dead in 2 s, then two more priests; whelps 32 of 40 deaths" },
        { CorridorClearOfPacks,   "corridor-clear-of-packs", { kMoltenCore }, {},
          "2026-11-19 R4W1 MC 16:50: a corridor plan for the Lava Surger R56843 walking through the imp room took a pull spot 1 yd and a route 1 yd from idle packs ('clear of other packs by 1 yd'); at the pull spot the Surger and imp packs P56584 + P56594 engaged together, 40/40 in 78 s" },
        { SelfAreaTaunt,          "self-area-taunt",         { kMoltenCore }, {},
          "2026-11-19 R4W1 MC Garr 91 %: Challenging Shout was never cast from the taunt rung - 'not cast: ready 1 ... dist 3', telemetry 1161:gate 9-39 a fight: CanTryToCastSpell measured the enemy against the shout's 0 yd range; the paladin tank died at the pull holding the Firesworn (6th time: W8, W9, W10, W12, W16, R4W1)" },
        { HealerLaneClear,        "healer-lane-clear",       { kOnyxia }, { 10184 },
          "2026-11-19 R4W0/R4W1 Onyxia drills 4-5: healers took ~53 of ~100 Deep Breath deaths (10 of 40 members; the three paladin healers 8-10 each), and a breath that killed healers began the whelp cascade in most phase-2 wipes (drill 5 pulls 2-4). The all-member lane clear (deep-breath-lane-clear) was REVERTED - 100-160 walks to 60 yd a pull; this one moves only healers, at most 26 yd, to a spot that sees a tank" },
        { PatrolAmbushClear,      "patrol-ambush-clear",     { kMoltenCore }, { 11673, 12101 },
          "2026-11-20 R4W2 MC 01:16: the Ancient Core Hound R56855 (walks 9 yd past Garr) was ambushed at (706, -475), '26 yd from other packs' = 28 yd from Garr's centre, inside his 42 yd reach ring; Garr + 8 Firesworn joined at +7 s, 40/40. RAID_MAP: B-Garr 16 win / 27 wipe as the pulled target, R56855 joined 7 (6 wipes); Garr's pack joined R56855's fights 8 times" },
        { LureNeedsPackDead,      "lure-needs-pack-dead",    { kMoltenCore }, { 12118 },
          "2026-11-20 R4W3 MC Lucifron att. 1 100 %: the playbook lure (1000, -945) ran with pack A (P56634) alive - RAID_MAP: the lure is 22 yd from it, inside its idle reach - and its five hounds joined at +0 s; the 25 yd clearance passed because the hounds were not idle at that moment (a hound pack fight beside the lure had just ended). Same cause as R3W15's 100 % wipe" },
        { OnyxiaBeforeWhelps,     "onyxia-before-whelps",    { kOnyxia }, { 11262 },
          "2026-11-20 R4W4 Onyxia att. 3 18 %: in phase 3 'focus -> Onyxian Whelp (kill order)' 138 times against 'Onyxia (kill order)' 54 - the whelps are elite, so 'a boss goes after its elite adds' ranked her last (rank 10); she lost 22 % in 173 s while 75 whelp engagements killed 24. The 11-14 fix meant small adds never hold her up but counted the whelps as elite; phase 2 had run 150-200 s the same way" },
        { PatrolWalksOverlap,     "patrol-walks-overlap",    { kMoltenCore }, { 11673, 12101 },
          "2026-11-20 R4W4 MC 17:43-19:01: Garr's Ancient Core Hounds R56855 and R56857 walk crossing lines (6 yd apart at one end); each one's walk crowded the other's ambush below patrol-ambush-clear's 35 yd (20 / 25 yd), both were skipped and RoomTrash took them back for Garr - ~4400 re-choices in 78 min, the night ended at 3/10 (R4W3: a similar ACH loop, 30 min)" },
        { RaidWideSpawnTarget,    "raid-wide-spawn-target",  { kMoltenCore }, { 12265 },
          "2026-11-20 R4W4 MC 15:21 (P56777) + 15:44 (P56720): both Firelords dead, then the Lava Spawns ran away - 2933 focus switches onto Lava Spawns and 4 killed in one fight, 366 up; the 'oldest spawn' was chosen per bot over its own 45 yd, so the raid split its damage" },
        { FlooredRiserStopSwing,  "floored-riser-stop-swing", { kMoltenCore }, { 11671 },
          "2026-11-20 R4W5 MC 23:42 (P56634, 3rd failure on that pack): 187 s, 13 hound downs; the first went down at kin 28 24 24 16 - damage on hounds held at their floor came from tank white swings (Boomwarrior 6.9k, Shieldwall 6.0k, Ironwarden 4.5k) and Frostbolts/Shadow Bolts already in the air (2.7-6.0k each); floored-riser-no-damage only gates new casts" },
        { RoomPatrolTagToCamp,    "room-patrol-tag-to-camp", { kMoltenCore }, { 11673 },
          "2026-11-21 R4W5 MC 01:19-01:40: Garr's Ancient Core Hound R56855 alone (R56857 dead) - best ambush point 26 yd from idle packs (patrol-ambush-clear needs 35), skipped by skip-unambushable-patrol, RoomTrash took it back for Garr: 414 re-choices in 20 min (R4W4: 78 min)" },
        { CrowdedPatrolTimesPull, "crowded-patrol-times-pull", { kMoltenCore }, { 12101, 11673 },
          "2026-11-21 R4W5 03:00 + 03:21 and R4W6 09:07: Lava pack P56729 pulled seconds after Lava Surger R56849 got no clear ambush (its walk passes 9 yd from the pack); the Surger joined at +7-13 s each time, 40/40, 23/40, 40/40 - the timing only applied to SKIPPED patrols (three no-ambush in a row)" },
        { WhelpPostSweepsHealers, "whelp-post-sweeps-healers", { kOnyxia }, { 11262 },
          "2026-11-21 R4W7 att. 2-4 (35/29/36 %) and R4W8 att. 1 (29 %): after the landing whelps killed the healers first every time (17-30 deaths by whelp melee); whelp-posts-at-spawns takes only whelps within 16 yd of a post, a whelp past the posts had no taker, and warrior taunts are melee range" },
        { LavaPackPullByElemental, "lava-pack-pull-by-elemental", { kMoltenCore }, { 11666, 11667 },
          "2026-11-21 P56750: R4W6 09:21 and R4W8 19:45 pulled by its Firewalker, 40/40 both; the R4W8 drill (20:14-20:38) 9 of 9 clear when the planner pulled a Lava Elemental, the one fail (10 dead) pulled by the Flameguard" },
        { LavaPackCampClear,      "lava-pack-camp-clear",    { kMoltenCore }, { 11666, 11667, 12076, 12100 },
          "2026-11-22 R4W9 23:39 (P91268 joined an ACH fight from a camp 34 yd off, 21 dead) and R4W10 05:13 (P56722 woke at +116 s, camp 46 yd off, 40/40): a sleeping Lava elite reaches 34 yd (wide-idle-pack-reach) and the raid spreads ~20 yd round its camp; the crowded test only asked 35 yd" },
        { CorridorSkipHolds,      "corridor-skip-holds",     { kMoltenCore }, { 12101 },
          "2026-11-22 R4W11 10:38-10:59 (after Sulfuron, three runes and Majordomo left): Lava Surger R56845 had no corridor plan clear of packs, was skipped for 10 min and was un-skipped the next second as standing in the way of the other Surger - eleven rounds of 120 s, the night ended with Majordomo never pulled" },
        { GiantPackBeforeFirelord, "giant-pack-before-firelord", { kMoltenCore }, { 11658, 11659 },
          "2026-11-22 R4W11 08:35 + R4W12 14:54, Gehennas' room: Firelord pulls next to P56708 (Molten Giant + Destroyer, 16-18 yd from Firelords 56788 / 91282) woke it at +4 s / +55 s - 40/40 both weeks, the long fight let ~150 Lava Spawns split. P56708 pulled as the target: 23 fights, 23 wins" },
        { BossPassSkipHolds,      "boss-pass-skip-holds",    { kMoltenCore }, { 11666, 11667, 12100 },
          "2026-11-22 R4W13 22:20-22:48 (Golemagg's room, Golemagg and Sulfuron left): Firewalker 56797 / Flameguard 56799 (P56797) were put off because the walk passed Golemagg at 27-31 yd, and RoomTrash un-skipped them the next second - 500+ picks, no pull, the night ended at 6/10. R4W12 pulled the same pack through its Lava Reaver 56798 from (855,-1012)" },
        { NoPlanNoWalkIn,         "no-plan-no-walk-in",      { kMoltenCore }, { 11668, 11665 },
          "2026-11-23 R4W14 23:35-23:38 P56786: corridor plan for Firelord 56796 refused 13 times while the leader walked from (1130,-525) to (1176,-595); aggroed at 25 yd (unplanned), camp 12 yd off Lava Surger R56839's walk, Surger +14 s, ACH R56854 +34 s, 40/40. Same cause as R4W6 05:57 on P56786 (no plan, walked in, 40/40); R4W14 00:43 P56721 unplanned too" },
        { TimedWalkerGoesFirst,   "timed-walker-goes-first", { kMoltenCore }, { 12101, 11673 },
          "2026-11-23 R4W15 04:50-05:00 imp room: 'Lava Surger comes near (42-57 yd) on the walk to Flame Imp - backing off' 594 times in 10 min, no pull; it ended when the Surger was taken first (05:06, 27 s, 0 dead)" },
        { TimedWaitNotSelf,       "timed-wait-not-self",     { kMoltenCore }, { 12101, 11673 },
          "2026-11-23 R4W15 05:00-05:06 imp room: the Surger 56841 became the target while the imp pull was still timed around it - 'waiting for Lava Surger to walk away from Lava Surger (pack 0 ...)' until the 300 s cap; R3W15 had the same self-timing in the back-off" },
        { WhelpsOffHealers,       "whelps-off-healers",      { kOnyxia }, { 11262 },
          "2026-11-23 R4W14 att. 1, R4W15 att. 1, R4W16 att. 1: healers first to whelp melee in phase 2 every night (4, 7, 6 healers at +160-250 s). The peel rule (a small add on a healer dies first) skips elites and her whelps are elite: only post tanks ever took a whelp off a healer; R4W16 whelp 1701038 went Vexmark -> Nerret -> Clawknight in 45 s, each healer walking it to a tank" },
        { NoPlanSkipHolds,        "no-plan-skip-holds",      { kMoltenCore }, { 11668, 11665 },
          "2026-11-23 R4W17 MC 14:32 P56721: Firelord 91283 held 60 s with no plan and was skipped for 10 min, and the next second 'Firelord stands in the way of Molten Giant - it goes first' made it the target again; pulled unplanned at 14:32:58, 39/40, Firelord 79 %, Annihilator 7 %, the raid on Lava Spawns. Same class as corridor-skip-holds (R4W11)" },
        { AmbushSkipHolds,        "ambush-skip-holds",       { kMoltenCore }, { 12101, 11673 },
          "2026-11-23 R4W18 MC 18:04-18:07 corridor: Lava Surger 56839 skipped 15 min at 18:04:13 (no ambush three times running) was un-skipped 52 s later by 'Lava Surger stands 28 yd from the walk to Molten Destroyer - it goes first'; it woke on the way in at (1155,-588), five Firelords/Annihilators and Ancient Core Hound R56854 joined at +27-44 s, 40/40 in 106 s" },
        { RouteRunner,            "route-runner",            { kMoltenCore, kOnyxia }, {},
          "2026-11-23 owner: the bots must raid like people - a fixed weekly route, a raid leader calling pulls. R4W17 MC took 223 min to Ragnaros: 73 min in combat, ~150 min between fights (planner waits, rests, walks)" },
        { HumanRest,              "human-rest",              { kMoltenCore, kOnyxia }, {},
          "2026-11-23 R4W17 MC: the raid rested after every pull until all 40 had 80 % health and 70 % mana (~37 min a night); on a route it rests only for healers under 45 % mana, tanks under 80 % health or anyone under 50 %" },
        { NoHoldByBossRoom,       "no-hold-by-boss-room",    { kMoltenCore }, { 11673 },
          "2026-11-24 R4W21 09:30 Garr att. 1: an Ancient Core Hound tagged on its walk was held where it aggroed at (736,-509), ~47 yd from Garr's centre (outside the 45 yd idle check; he loops 25 yd) - Garr and 8 Firesworn joined at +3 s, 40/40" },
        { RebounderAllowlist,     "rebounder-allowlist",     { kMoltenCore, kOnyxia }, {},
          "2026-11-25 R4W25 01:41: the learned rebounder list held Firelord 11668, Lava Annihilator 11665, Flame Imp 11669, Firesworn 12099, Majordomo 12018, Ragnaros 11502, Onyxian Warder 12129 and others - the kill order skipped them all; mages and warlocks focused Lava Spawns 28-34 times each and the Firelords never (572k damage into spawns vs 74k into the pair, 4 pair wipes in 4 nights)" },
        { HoundCampOffBoss,       "hound-camp-off-boss",     { kMoltenCore }, { 11673 },
          "2026-11-25 R4W26 07:25 and R4W22 13:45, Garr att. 1 both times: his room hound 56855 was tagged and brought back to a camp about 60 yd from Garr (750,-502)/(753,-530) - he loops 25 yd about his spot; Garr and 8 Firesworn joined at +17/+20 s, 40/40" },
        { HunterDeadZoneRange,    "hunter-dead-zone-range",  { kMoltenCore, kOnyxia }, {},
          "2026-11-25 damage bench: on Ragnaros (R4W28 19:04, att. at 40 %) the three hunters cast only Raptor Strike, Wing Clip and Mongoose Bite - 145-155 dps - his combat reach put them inside the 8 yd dead zone and the 4 Hz melee rung always fired before the 1 Hz range opener; on the bench dummy the same" },
        { RaidLifeTap,            "raid-life-tap",           { kMoltenCore, kOnyxia }, {},
          "2026-11-25 damage bench: on Ragnaros the four warlocks were out of mana 24-38 % of their time alive with 1-3 Life Taps a fight (rule: under 12 % mana AND over 70 % health - nobody is over 70 % there)" },
        { RagnarosRangedOutOfReach, "ragnaros-ranged-out-of-reach", { kMoltenCore }, { 11502 },
          "2026-11-26 R4W29 Ragnaros att. 3-5 (build 1ae03a9c): after each Wrath threat reset he swapped onto mages and healers (att. 5: Doctormaster, Souldragon, Gankreaper, Nerret x3) and Elemental Fire (2.2-2.6k on every swing) killed ranged - the ranged keep was 14 yd from his 1 yd body, his melee reach is 22.8 yd from his centre" },
        { RagnarosTankHealers,    "ragnaros-tank-healers",   { kMoltenCore }, { 11502 },
          "2026-11-26 R4W29 Ragnaros att. 3-5: the main tank died after 15-20 s every pull (melee ~800 + Elemental Fire 2.2-2.6k + 600 ticks a swing on 7.7k health), healed 0 / 6.5k in his last 8 s; only 3 of 9 healers were tank healers (guid % 5 < 2), the rest came at 40 % - two seconds from dead" },
        { RagnarosRangedBand,     "ragnaros-ranged-band",    { kMoltenCore }, { 11502 },
          "2026-11-26 R4W29 Ragnaros att. 6-8 (build 2b0d36a7): with the ranged out of his reach their spread/clear spots were still capped 33 yd from his 1 yd body and 35-38 yd from the leader - an 8 yd band from 26 to 34 yd of his centre; Intense Heat (20 yd) was the top source, 180-215k a pull, att. 8 killed five in one burst at 161 s" },
        { SonsOfFlameRace,        "sons-of-flame-race",      { kMoltenCore }, { 12143 },
          "2026-11-26 R4W29 Ragnaros att. 12-13 (kill order on the Sons): 27 alive at the submerge, one of eight Sons died in 40 s - damage dealers held at the holder's threat on fresh Sons (0 vs 0, the holder a rogue or a caster) and rogues under 75 % waited out Lava Shield 21857, a permanent 50-damage reflect; the Sons killed 23" },
        { SonsOfFlamePickup,      "sons-of-flame-pickup",    { kMoltenCore }, { 12143 },
          "2026-11-26 R4W29 Ragnaros, 12 pulls of the deaths round (judge ruling 2): in the submerge the Sons spent 2075 s on non-tanks, 210 s on tanks; Son melee made 212 of ~310 phase kills; 0 of 12 pulls reached the emerge" },
        { SonsOfFlameBanish,      "sons-of-flame-banish",    { kMoltenCore }, { 12143 },
          "2026-11-26 R4W29 Ragnaros (judge ruling 2): the banish-spare-elite cap ((tanks+1)/2, skips under 80 % or 3+ hitters) banished a Son twice in a log; every Son dead or banished ends the submerge (boss_ragnaros.cpp Allbanished)" },
        { RagnarosHealerMana,     "ragnaros-healer-mana",    { kMoltenCore }, { 11502 },
          "2026-11-26 R4W29 Ragnaros deaths round (judge ruling 1 step 3): healers under 10 % mana for 30-60 % of their alive time; drinking at 25 % left the second potion on cooldown at the 180 s submerge" },
        { RaidPrepSets,           "raid-prep-sets",          { kMoltenCore }, {},
          "2026-11-26 R4W29 Ragnaros (judge rulings 3/5): the FR kit, the tank sets, the aura groups and the bag room were GM setup between pulls; a night must need no GM commands" },
        { RuneNeedsQuintessence,  "rune-needs-quintessence", { kMoltenCore }, {},
          "2026-11-27 rerun 5 (judge ruling 11): the autopilot doused the runes with GameObject::Use(me), skipping the Aqual Quintessence a player needs (Hydraxian Honored + Hands of the Enemy) - Majordomo at Neutral, which no 2006 guild could summon" },
        { GeddonFarLure,          "geddon-far-lure",         { kMoltenCore }, { 12056 },
          "2026-11-27 R5W1 Geddon att. 1-3 + R5W0 att. 1 (judge ruling 27): P91261 sits inside Baron Geddon's loop, 9 yd off his walk - every pull of it on the walk brought him at +0-12 s, 40/40" },
        { P91261Kite,             "p91261-kite",             { kMoltenCore }, { 11666, 11667, 12076 },
          "2026-11-27 judge ruling 28: ruling 27's far lure had no legal camp (a ledge ringed by lower ground and packs); R5W0 att. 2 killed P91261 550 yd from his walk, then P91277, then Geddon alone (12 dead) - the pack is pulled out of his patrol" },
        { GeddonDrag,             "geddon-drag",             { kMoltenCore }, { 12056 },
          "2026-11-27 judge ruling 32: the old lure is 43 yd from P91261 and his fights there pulled it (36 of 68); the pickup moves to (690,-810) and his tank walks him 109 yd north to (720,-712), > 100 yd from the pack" },
        { OnyxiaMainTank,         "onyxia-main-tank",        { kOnyxia }, { 10184 },
          "2026-11-27 R5W2 Onyxia att. 1-2 (judge ruling 39): a no-taunt tank took her off the main tank at +6 s (3 rogues dead at +16/17 s); healers found no pre-move spot for the long north-south breath lane and died in 22-58 yd dodges" },
        { MagmadarFireFront,      "magmadar-fire-front",     { kMoltenCore }, { 11982 },
          "2026-11-27 R5W1 Magmadar att. 1-3 (judge ruling 33): 29-38 fire -> front -> fire bounces in the first 120 s (week-0 kill 18); 14 dead to fire, 5 healers, before any tank fell" },
        { LavaSpawnSpread,        "lava-spawn-spread",       { kMoltenCore }, { 11668, 12265 },
          "judge ruling 76 fix 2 (R5W3/W4 s43 Lava Spawn runaways, +317 / +100): at most 3 damage dealers per spawn, the rest on a Firelord" },
        { GarrAddsFirst,          "garr-adds-first",         { kMoltenCore }, { 12057, 12099 },
          "2026-11-27 R5W0 Garr att. 2 (judge ruling 18): Garr 100 -> 8 % while 2 Firesworn stayed banished past 300 s; Massive Eruption at 6:00 (boss_garr.cpp) killed 24 through them" },
        { RagnarosMeleeThreat,    "ragnaros-melee-threat",   { kMoltenCore }, { 11502 },
          "2026-11-25 R4W28 18:39 Ragnaros att. 1 44 %: 45 target swaps, 24 by threat, on a tank 59 % of the fight (every attempt in the history: 15-31 threat turns). His script resets threat with each Wrath of Ragnaros (25-30 s) and takes the top threat in melee reach - a healer at 15 s, melee damage dealers after every knockback" },
        { OnyxiaLandingTaunt,     "onyxia-landing-taunt",    { kOnyxia }, { 10184 },
          "2026-11-28 judge ruling 74 (P3 touchdown): only the meeting pair tank taunted her, Taunt failed with result 124 (SPELL_FAILED_UNIT_NOT_INFRONT - not faced), and she stayed on casters after the landing" },
        { OneTaunterPerTarget,    "one-taunter-per-target",  { kOnyxia }, { 10184, 11262 },
          "2026-11-28 judge ruling 74 (P3 touchdown): her pair tanks' taunts on the same target in the same window - one taunter per target per 3 s" },
        { WhelpShoutsEarly,       "whelp-shouts-early",      { kOnyxia }, { 11262 },
          "2026-11-28 judge ruling 74 (whelps): the post tanks shouted late - Demoralizing Shout waited for 2 bare whelps, Challenging Shout for 4 loose ones while the wave was already on the healers" },
        { OnyxiaHealerSpots,      "onyxia-healer-spots",     { kOnyxia }, { 10184 },
          "2026-11-28 judge ruling 74 (P2/P3 healers): the ring search for a pre-move spot out of the breath lane sent healers 22-58 yd, alone, some into the next lane or the whelp spawns; a fixed spot per lane (split by guid, 5 north / 4 south) and P3 flank spots by her landing point" },
        { WhelpGroupGuards,       "whelp-group-guards",      { kOnyxia }, { 10184 },
          "2026-11-28 judge ruling 74 (whelps): the whelps that ran at the healers' spots had nobody there - every off-tank stood at a spawn point and the mages' area spells were elsewhere" },
        { ChallengingShoutForP2,  "challenging-shout-for-p2", { kOnyxia }, { 10184, 12129 },
          "2026-11-28 judge ruling 96 (b): Challenging Shout (10 min cooldown) was spent on the tunnel Onyxian Warders and in her lair before her liftoff; it is kept for the P2 whelp waves" },
        { WalkerFirstTag,         "walker-first-tag",        { kMoltenCore }, { 11673, 12101 },
          "2026-11-28 judge ruling 100 (A): R5W5 MC make-up, 1 fight in 26 min - s11/s13/s14/s17 skipped under ruling 75 (a hound or Surger whose loop crosses the pack never projected clear, 12 WAITs), s12/s15/s16/s18 deferred by the 150 s walker hold; a hound walks through the Giants 56716/56717" },
        { ComputedRouteSpot,      "computed-route-spot",     { kMoltenCore }, {},
          "2026-11-28 judge rulings 104 (c) / 105 (3): R5W5 s17 imp pack 20:52:59 - a no-spot routed step pulls from the pack's own position; the leader tagged at 4 yd with no shot, Surger 56841 joined, 2 dead (Onyxia keeps her own pull)" },
        { WalkOutReach,           "walk-out-reach",          { kMoltenCore, kOnyxia }, {},
          "2026-11-28 judge rulings 101/105/106: R5W5 20:41:15 s13 Firelord 91293 and 17:11:23 s43 Firelord 56734 - the leader walked onto the target with no sight, 'aggroed at 0 yd', no shot; off in sui-tactics-off.txt = fallback (d)" },
        { WhelpWaveTanksFirst,    "whelp-wave-tanks-first",  { kOnyxia }, { 11262 },
          "2026-11-28 judge ruling 74 (whelps): each new wave runs at whoever has threat on it - the healers' first heals in the wave's first seconds put it on them before the post tanks' shouts" },
        { RiserBurstCoverage,     "riser-burst-coverage",    { kMoltenCore }, { 11671 },
          "2026-11-28 judge ruling 118 (R5W6 night 2, P56629 fight 3, 23:15:33): in burst window 1 hound 56632 lay at 7-8 % 45-73 yd off, out of sight of most bots, with nobody on it while 13+ bots stayed on 56633 (riser-burst-focus: stay on your own low one); the window failed" },
        { LucifronDispel,         "lucifron-dispel",         { kMoltenCore }, { 12118 },
          "2026-11-28 judge ruling 64 (B-Lucifron, R5W3 att. 1): 142 Dispel Magic + 48 Cleanse + 155 Remove Lesser Curse against ~12 Impending Doom deaths (mostly rogues and warlocks) - throughput and priority, not absence" },
        { OnyxiaP1Drag,           "onyxia-p1-drag",          { kOnyxia }, { 10184 },
          "2026-11-29 judge ruling 126 (a): R5W6 att. 2 P1 ~160 s - the ruling-98 step stood the leader beyond her anchor at (-9.3, -216.8) for ~90 s while she stood 24 yd off and hit him from her 23 yd reach; two tanks stepped her in turn" },
        { OnyxiaP3InPlace,        "onyxia-p3-in-place",      { kOnyxia }, { 10184 },
          "2026-11-29 judge ruling 126 (b): R5W6 att. 2 P3 - Flame Breath killed 3 tanks and 1 ranged; the head spot was fixed off the north landing spot and the second pair tank stood 4 yd beside the first, inside her front" },
        { OnyxiaP3ThreatDelay,    "onyxia-p3-threat-delay",  { kOnyxia }, { 10184 },
          "2026-11-29 judge ruling 126 (b) / ruling 49 item 2: 59 swaps on R5W6 att. 2, 43 by threat; damage waits ~3 s after the landing Taunt lands or the tank's first hit" },
        { OnyxiaP3PairFromLiftoff, "onyxia-p3-pair-from-liftoff", { kOnyxia }, { 10184 },
          "2026-11-29 judge ruling 126 (c): R5W6 att. 2 the liftoff roster kept Boomwarrior and Ironwarden off guard duty, but the 42 % pair choice took Bubbleguy, then Sylwhisper and Shieldwall - both guard slots emptied ('none left')" },
        { OnyxiaGuardSpotFirst,   "onyxia-guard-spot-first", { kOnyxia }, { 10184 },
          "2026-11-29 judge ruling 126 (d): R5W6 att. 2 guard mages Wildsneak and Doctormaster walked to the south guard spot and were moved 9 yd east (to x -52) every few seconds for ~60 s (01:47:33-01:48:32) - the silent ranged spread step (MaintainRangedSpacing) against the guard tank 3 yd away" },
        { WalkClearOfPacks,       "walk-clear-of-packs",     { kMoltenCore }, {},
          "2026-11-29 judge ruling 129 (1): W6 MC fight 8 (02:14:07-14) the leader walked from (1172,-607) to s10's camp (1127,-720) through Firelord 91256 + Annihilator 56800 (s8/s9's deferred pack, hound 56851 had no tag point) and woke them at 0 yd - +283 Lava Spawns, 40/40" },
        { FirelordCampHold,       "firelord-camp-hold",      { kMoltenCore }, { 11668, 11665, 12265 },
          "2026-11-29 judge ruling 151 (ii): R5W6 MC fights 4-5 (07:34 / 07:42) in the Firelord area (Firelords 91256 91280 56800 56728, Annihilators 56786 56796 91273 56720, their Lava Spawns) - a 30 yd drift woke three Firelords, fight 5 drifted 140 yd south into Surger 56839 (spawn list in SuiAutopilot.cpp FirelordAreaUnit)" },
        { ImpRoomPlainPacks,      "imp-room-plain-packs",    { kMoltenCore }, { 11669, 12101 },
          "2026-11-29 judge ruling 156 (restoration to W3/W4): W7 n2 09:13-09:17 all three imp-room Surgers had NO TAG POINT (clearance -9.6/-0.0/-1.2 yd) and the imp steps s17/s20 waited on their projection; the room stayed up until the raid camped beside it (fight 2, 61 s, won). W3/W4 pulled the room as packs" },
        { WalkDeferredPacks,      "walk-deferred-packs",     { kMoltenCore }, {},
          "2026-11-29 judge ruling 155 (1) (ruling 148's narrowed walk check): W7 MC n2 fight 10 (08:57:44-08:58:57, 35/40) - the imp room's steps s16-s21 were all deferred or skipped, s22's pull walked back from (989,-964) past s21's imps at ~10 yd and the fight woke 26 imps + 2 Surgers" },
        { ImpRoomSurgerHandoff,   "imp-room-surger-handoff", { kMoltenCore }, { 12101 },
          "2026-11-29 judge ruling 155 (2): W7 MC n2 08:44-08:51 the imp room's Surger steps s16/s18/s19 each held 150 s beside the imps ('the walker never came clear') and were deferred - no ambush ever ran; the room stayed up behind the route" },
        { SpawnYoungestFirst,     "spawn-youngest-first",    { kMoltenCore }, { 12265 },
          "2026-11-29 judge ruling 153 (A): W7 MC n1 fight 3 (08:01:35-08:05:57, 40/40) 260 Lava Spawns joined and 2 died - a spawn Splits at 10 s (EventAI 1226502) and despawns, ~15.3k HP needs ~1.5k dps from birth; the 3-dealer cap (~0.9k) and the oldest-first raid target (107 target changes) lost every spawn's damage" },
        { SpawnClumpAoE,          "spawn-clump-aoe",         { kMoltenCore }, { 11668, 12265 },
          "2026-11-29 judge rulings 149 (2) / 153 (B): W7 MC fight 4 clumps of 10 for 11 s, fight 3 clumps of 11, dealers per spawn 0 - the area spells never went out on them (Lava Spawns are fire-immune, school mask 4)" },
        { SpawnNotSpareElite,     "spawn-not-spare-elite",   { kMoltenCore }, { 12265 },
          "2026-11-29 judge ruling 153 (C): W7 MC n1 fight 3 four warlocks kept Lava Annihilator 56728 banished from 08:02:16 to the wipe (7 Banishes, '12-15 elites on the raid, 6 tanks' - the Lava Spawns counted) - it ended at 90 %" },
        { OnyxiaBreathPreMove,    "onyxia-breath-pre-move",  { kOnyxia }, { 10184 },
          "2026-11-29 judge ruling 127 (e): R5W6 att. 1 Deep Breath killed 10 (4 healers, 5 ranged, 1 tank); 6 of 10 had no pre-move, the reactive dodge fired 4-8 s before death with 14-42 yd to go, the healers' table walks were 46-87 yd" },



    };

    inline Scope const* Find(Id id)
    {
        for (Scope const& s : kScopes)
            if (s.id == id)
                return &s;
        return nullptr;
    }

    // A row switched off for this run by its key in sui-tactics-off.txt beside mangosd.conf (one key per line, '#'
    // comments; read once per server start - AiBotAISpecCombat.cpp). For A/B drills without a rebuild: the file records
    // what was off, the ledger cites it (shared_docs/RAID_TACTIC_LEDGER.md, rule 1).
    bool OffByFile(char const* key);

    // Is this tactic on for `me` here (and, when the tactic names creatures, about `subject`)? Off everywhere else:
    // the caller keeps the behaviour it had before the tactic.
    inline bool On(Unit const* me, Id id, Unit const* subject = nullptr)
    {
        Scope const* s = Find(id);
        if (!s || !me || !me->IsInWorld() || OffByFile(s->key))
            return false;
        uint32 const map = me->GetMapId();
        bool mapOk = false;
        for (uint32 m : s->maps)
            if (m && m == map)
                mapOk = true;
        if (!mapOk)
            return false;
        if (!s->entries[0])
            return true;
        if (!subject)
            return false;
        for (uint32 e : s->entries)
            if (e && e == subject->GetEntry())
                return true;
        return false;
    }

    // On for any creature attacking `me` (a tactic about the boss holding me).
    inline bool OnAnyAttacker(Unit const* me, Id id)
    {
        if (!me)
            return false;
        for (Unit* a : const_cast<Unit*>(me)->GetAttackers())
            if (a && a->IsAlive() && On(me, id, a))
                return true;
        return false;
    }
}
