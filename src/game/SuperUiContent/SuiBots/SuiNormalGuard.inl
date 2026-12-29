// Part of SuiNormalRules.inl: how somebody on their own stays alive in a fight.
//
// The rules of the talent trees were written for a raid at level 60: healers heal, somebody else holds the enemy, and every spell is
// learned. Alone and at level 8 that left a druid hitting with a staff at full mana, a warrior with unspent rage, and nobody
// healed or shielded themselves. Of 923 fights against one enemy 5 were lost, of 105 against two or more 38 (Dec 28; FAULTS 75).

// A healing potion from the bags, if there is one.
bool AiBotAI::NormalPotion()
{
    Item* best = nullptr;
    int32 most = 0;
    SuiNormal::ForItems(me, [&](Item* it)
    {
        ItemPrototype const* p = it->GetProto();
        if (!p || p->Class != ITEM_CLASS_CONSUMABLE || !p->Spells[0].SpellId || me->CanUseItem(it) != EQUIP_ERR_OK) return;
        SpellEntry const* spell = sSpellMgr.GetSpellEntry(p->Spells[0].SpellId);
        if (!spell || spell->Effect[0] != SPELL_EFFECT_HEAL || !me->IsSpellReady(*spell, p)) return;
        if (spell->EffectBasePoints[0] > most) { most = spell->EffectBasePoints[0]; best = it; }
    });
    if (!best) return false;
    CB_HITV(me->GetGUIDLow(), "cpp-normal: drinks a healing potion", best->GetEntry());
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-GUARD] %s: potion %u at %.0f", me->GetName(), best->GetEntry(), me->GetHealthPercent());
    SpellCastTargets targets;
    targets.setUnitTarget(me);
    me->CastItemUseSpell(best, targets);
    return true;
}

// Out of the reach of an enemy that is held where it stands: a few yards, where nobody else is waiting.
bool AiBotAI::NormalStepClear(Unit* held)
{
    uint32 const now = WorldTimer::getMSTime();
    if (m_normal.clearMs && WorldTimer::getMSTimeDiff(m_normal.clearMs, now) < 6000u) return false;
    m_normal.clearMs = now ? now : 1u;
    float const away = held->GetAngle(me);
    for (float turn : { 0.f, 0.6f, -0.6f, 1.2f, -1.2f })
    {
        float const x = held->GetPositionX() + std::cos(away + turn) * 11.f, y = held->GetPositionY() + std::sin(away + turn) * 11.f;
        float z = me->GetPositionZ();
        me->UpdateAllowedPositionZ(x, y, z);
        PathInfo way(me);
        way.calculate(x, y, z);
        if (!SuiNormal::UsablePath(way) || (way.getPathType() & PATHFIND_INCOMPLETE) || way.Length() > 20.f) continue;
        std::list<Unit*> around;
        MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck check(me, me, 30.f);
        MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> searcher(around, check);
        Cell::VisitAllObjects(me, searcher, 30.f);
        bool quiet = true;
        for (Unit* u : around)
            if (Creature* c = u ? u->ToCreature() : nullptr)
                if (c->IsAlive() && !c->IsInCombat() && me->IsHostileTo(c) && c->GetDistance2d(x, y) < c->GetAttackDistance(me) + 2.f) quiet = false;
        if (!quiet) continue;
        CB_HITV(me->GetGUIDLow(), "cpp-normal: steps out of the reach of a held enemy", held->GetEntry());
        m_repositionUntilMs = now + 2500u;
        MovePointRun(AIBOT_POINT_STALEMATE_NUDGE, x, y, z, false);
        return true;
    }
    return false;
}

// Who holds the enemies does not stay with one of them until it is dead while another beats the healer beside him: in Ragefire Chasm the
// healer came running with two troggs, stood next to the tank for fifteen seconds and died there (Dec 28, FAULTS 108).
Unit* AiBotAI::NormalLoose(Unit* mine)
{
    if (!NormalRules() || !mine || !me->GetGroup() || GetCombatActiveRole() != ROLE_TANK) return nullptr;
    uint32 const now = WorldTimer::getMSTime();
    // First whoever stands here, the caster over there last. Three had come to the camp, the boss among them, and the tank ran twenty yards to the
    // shaman; the healer ran after it with the other two and was dead in nine seconds (Dec 28, 2026, FAULTS 109).
    if (me->GetDistance(mine) > 8.f)
    {
        Unit* here = nullptr;
        bool hereLoose = false;
        for (GroupReference* ref = me->GetGroup()->GetFirstMember(); ref; ref = ref->next())
        {
            Player* p = ref->getSource();
            if (!p || !p->IsAlive() || p->GetMap() != me->GetMap()) continue;
            for (Unit* a : p->GetAttackers())
            {
                if (!a || a == mine || !a->IsAlive() || a->GetVictim() != p || a->HasBreakableByDamageCrowdControlAura() || me->GetDistance(a) > 8.f ||
                    !IsValidAssistTarget(a) || !me->IsWithinLOSInMap(a)) continue;
                bool const loose = p != me;
                if (here && (hereLoose && !loose || hereLoose == loose && me->GetDistance(a) >= me->GetDistance(here))) continue;
                here = a;
                hereLoose = loose;
            }
        }
        if (here)
        {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-LOOSE] %s: %s stands here (%.0f yd%s), %s over there (%.0f yd) can wait", me->GetName(), here->GetName(),
                me->GetDistance(here), hereLoose ? ", on one of ours" : "", mine->GetName(), me->GetDistance(mine));
            return here;
        }
    }
    if (mine->GetVictim() && mine->GetVictim() != me || mine->GetHealthPercent() < 20.f) return nullptr;      // is loose itself, or nearly done
    if (m_normal.looseMs && WorldTimer::getMSTimeDiff(m_normal.looseMs, now) < 4000u) return nullptr;
    Unit* best = nullptr;
    Player* whose = nullptr;
    float most = 0.f;
    for (GroupReference* ref = me->GetGroup()->GetFirstMember(); ref; ref = ref->next())
    {
        Player* p = ref->getSource();
        if (!p || p == me || !p->IsAlive() || p->GetMap() != me->GetMap() || me->GetDistance(p) > 30.f) continue;
        bool const wearsMail = p->GetClass() == CLASS_WARRIOR || p->GetClass() == CLASS_PALADIN || p->GetClass() == CLASS_ROGUE;
        float const need = 101.f - p->GetHealthPercent() + (wearsMail ? 0.f : 30.f);
        if (need <= most) continue;
        for (Unit* a : p->GetAttackers())
        {
            if (!a || a == mine || !a->IsAlive() || a->GetVictim() != p || a->HasBreakableByDamageCrowdControlAura() ||
                me->GetDistance(a) > 15.f || !IsValidAssistTarget(a) || !me->IsWithinLOSInMap(a)) continue;
            best = a;
            whose = p;
            most = need;
            break;
        }
    }
    if (!best) return nullptr;
    m_normal.looseMs = now ? now : 1u;
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-LOOSE] %s: leaves %s (%.0f) for %s, which is on %s (health %.0f), %.0f yd", me->GetName(),
        mine->GetName(), mine->GetHealthPercent(), best->GetName(), whose->GetName(), whose->GetHealthPercent(), me->GetDistance(best));
    return best;
}

// Heals its own kind.
static bool NormalHeals(Unit const* foe)
{
    Creature const* c = foe->ToCreature();
    if (!c || !c->GetCreatureInfo()->spell_list_id) return false;
    if (CreatureSpellsList const* list = sObjectMgr.GetCreatureSpellsList(c->GetCreatureInfo()->spell_list_id))
        for (CreatureSpellsEntry const& one : *list)
            if (SpellEntry const* spell = sSpellMgr.GetSpellEntry(one.spellId))
                if (spell->HasEffect(SPELL_EFFECT_HEAL)) return true;
    return false;
}

// The tank goes from one enemy to the next to gather them; whoever only strikes stays with one until it is dead. Everybody followed the tank's eye:
// five changes in sixteen seconds, three elementals half dead and none of them dead, then four of five lay there (Ragefire Chasm, Dec 28, 2026,
// 14:20, FAULTS 134). The weakest of those who fight us: whom all strike becomes the weakest, so all agree without a word. Not one that runs.
Unit* AiBotAI::NormalWeakest(Player const* tank) const
{
    if (!NormalRules() || !tank || !me->GetGroup() || GetCombatActiveRole() == ROLE_TANK) return nullptr;
    Unit* best = nullptr;
    float least = 0.f;
    for (GroupReference* ref = me->GetGroup()->GetFirstMember(); ref; ref = ref->next())
    {
        Player* p = ref->getSource();
        if (!p || !p->IsAlive() || p->GetMap() != me->GetMap()) continue;
        for (Unit* a : p->GetAttackers())
        {
            if (!a || !a->IsAlive() || a->HasBreakableByDamageCrowdControlAura() || me->GetDistance(a) > 35.f || !IsValidAssistTarget(a)) continue;
            // Who heals the others first: two troggs and their shaman stood after a minute with 66 to 80 percent, the tank was dead (Dec 28, 2026,
            // 19:02, FAULTS 152). It stays behind the others, so a little further off.
            bool const heals = NormalHeals(a);
            if (tank->GetDistance(a) > (heals ? 30.f : 20.f)) continue;
            float const left = a->GetHealthPercent() - (a == tank->GetVictim() ? 0.5f : 0.f) - (heals ? 200.f : 0.f);      // among equals the tank's own
            if (best && (left > least || left == least && a->GetGUIDLow() >= best->GetGUIDLow())) continue;
            best = a;
            least = left;
        }
    }
    return best;
}

// Whoever heals a party in a dungeon keeps the mana for that. With nobody hurt lightning and a fire totem took it from 95 to 65 percent in fifteen
// seconds, and 8 of 16 fights ended with less than 20 (Ragefire Chasm, visit 19, Dec 28, 2026, FAULTS 151).
bool AiBotAI::NormalSaves() const
{
    return NormalRules() && me->GetGroup() && me->GetMap()->IsDungeon();
}

// The tank is out on a pull and brings them to the camp. Whoever heals walked towards it, out of the camp, and was the first they met (Moonarrow,
// Ragefire Chasm, Dec 28, 2026, 16:53: five on the healer, dead in 12 seconds, FAULTS 143). Only for a tank in need.
bool AiBotAI::NormalDraws(Player* tank) const
{
    if (!NormalRules() || !tank || tank == me || tank->GetHealthPercent() < 40.f) return false;
    AiBotAI const* lead = dynamic_cast<AiBotAI const*>(tank->AI());
    return lead && lead->m_normal.draw.phase != 0;
}

// Only the tank opens, as long as it can. On the way to a prey the others waited three moments and then took one of their own: of 1118 fights of both
// parties 279 began while another was still going; Vanishdruid drew seven kobolds while the tank had one, and all five died (Dec 28, 2026, 16:16,
// FAULTS 142). When the tank has had nothing to do for ten seconds it finds nothing, and the others may look.
bool AiBotAI::NormalTankOpens(Player const* tank)
{
    if (!NormalRules() || !tank || tank == me || !tank->IsAlive() || tank->GetMap() != me->GetMap() || me->GetDistance(tank) > 60.f) return false;
    uint32 const now = WorldTimer::getMSTime();
    if (!m_normalTankBusyMs || tank->GetVictim() || tank->IsInCombat() || tank->IsMoving() || tank->IsSittingDown()) m_normalTankBusyMs = now ? now : 1u;
    return WorldTimer::getMSTimeDiff(m_normalTankBusyMs, now) < 10000u;
}

// How near an enemy that beats somebody else may be to who casts: its own area spells and two yards, otherwise a sword's length. The raids keep
// fourteen yards from everything; of 247 such steps in three visits not one was from an enemy on the one who stepped, each cost three seconds
// of casting, and behind the next corner nobody saw anything any more (Ragefire Chasm, Dec 28, 2026, FAULTS 141).
float AiBotAI::NormalReach(Unit const* foe) const
{
    float reach = 4.f;
    Creature const* c = foe ? foe->ToCreature() : nullptr;
    if (!c || !c->GetCreatureInfo()->spell_list_id) return reach;
    if (CreatureSpellsList const* list = sObjectMgr.GetCreatureSpellsList(c->GetCreatureInfo()->spell_list_id))
        for (CreatureSpellsEntry const& one : *list)
        {
            SpellEntry const* spell = sSpellMgr.GetSpellEntry(one.spellId);
            if (!spell || !spell->IsAreaOfEffectSpell() || spell->IsPositiveSpell() || spell->rangeIndex != SPELL_RANGE_IDX_SELF_ONLY) continue;
            for (int i = 0; i < MAX_EFFECT_INDEX; ++i)
                if (spell->EffectRadiusIndex[i])
                    reach = std::max(reach, std::min(14.f, Spells::GetSpellRadius(sSpellRadiusStore.LookupEntry(spell->EffectRadiusIndex[i])) + 2.f));
        }
    return reach;
}

// More than one enemy on us: whoever heals keeps the mana for that. A shaman of 15 has it for five heals; it was gone after fourteen seconds, with
// everybody near full health (FAULTS 134).
bool AiBotAI::NormalCrowd() const
{
    if (!NormalRules() || !me->GetGroup()) return false;
    unsigned foes = 0;
    for (GroupReference* ref = me->GetGroup()->GetFirstMember(); ref; ref = ref->next())
        if (Player* p = ref->getSource())
            if (p->IsAlive() && p->GetMap() == me->GetMap()) foes += unsigned(p->GetAttackers().size());
    return foes > 1;
}

// People and their like run when they are badly hurt, and come back with everybody within thirty yards. Slowed or stopped in time they
// fall where they are. Alone, in a party and in a dungeon.
bool AiBotAI::NormalRunner()
{
    Creature* victim = me->GetVictim() ? me->GetVictim()->ToCreature() : nullptr;
    if (!victim || !victim->IsAlive() || victim->IsWorldBoss() || victim->GetCreatureType() != CREATURE_TYPE_HUMANOID ||
        victim->GetHealthPercent() > 40.f || me->IsNonMeleeSpellCasted(false) || me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return false;
    MovementGeneratorType const moves = victim->GetMotionMaster()->GetCurrentMovementGeneratorType();
    bool const runs = moves == ASSISTANCE_MOTION_TYPE || moves == FLEEING_MOTION_TYPE || moves == TIMED_FLEEING_MOTION_TYPE;
    char const* what = nullptr;
    switch (me->GetClass())
    {
        case CLASS_WARRIOR:
            if (!victim->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED) && TrySpecSpell(victim, 1715)) what = "hamstring";
            break;
        case CLASS_HUNTER:
            if (runs && !victim->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED) && TrySpecSpell(victim, 5116)) what = "concussive shot";
            break;
        case CLASS_PALADIN:
            if (runs && TrySpecSpell(victim, 853)) what = "hammer";
            break;
        case CLASS_DRUID:
            if (runs && me->GetShapeshiftForm() == FORM_NONE && TrySpecSpell(victim, 8921)) what = "moonfire";
            break;
        case CLASS_SHAMAN:
            if (runs && TrySpecSpell(victim, 8042)) what = "earth shock";
            break;
        case CLASS_WARLOCK:
            if (!HasAuraFromSpellChain(victim, 704) && TrySpecSpell(victim, 704)) what = "recklessness";
            break;
        default:
            break;
    }
    if (what)
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-GUARD] %s: %s against a runner, its health %.0f, runs %u", me->GetName(), what,
            victim->GetHealthPercent(), runs ? 1u : 0u);
    return what != nullptr;
}

// Before the rules of the talent tree. True: something was done this time.
bool AiBotAI::NormalGuard()
{
    Unit* victim = me->GetVictim();
    if (!victim || !victim->IsAlive() || !me->IsInCombat() || me->GetGroup() || me->GetMap()->IsDungeon() ||
        me->IsNonMeleeSpellCasted(false) || me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return false;
    uint32 foes = 0;
    Unit* held = nullptr;
    for (Unit* a : me->GetAttackers())
    {
        if (!a || !a->IsAlive() || a->GetVictim() != me || a->HasBreakableByDamageCrowdControlAura() && !a->HasUnitState(UNIT_STATE_ROOT)) continue;
        ++foes;
        if (a != victim && a->HasUnitState(UNIT_STATE_ROOT) && a->CanReachWithMeleeAutoAttack(me)) held = a;
    }
    float const hp = me->GetHealthPercent();
    bool const nearlyDone = foes < 2 && victim->GetHealthPercent() < 15.f;
    auto say = [&](char const* what)
    {
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-GUARD] %s: %s, health %.0f, mana %.0f, foes %u", me->GetName(), what, hp,
            me->GetPowerPercent(me->GetPowerType()), foes);
        return true;
    };
    // A fight of a minute and more goes wrong somewhere, and its end line says only that it did: Rendblade stood twelve minutes against two of
    // level 6 and healed itself, Haldbeard died after seven with both enemies nearly unhurt (Dec 28, FAULTS 103).
    uint32 const now = WorldTimer::getMSTime();
    uint32 const motion = me->GetMotionMaster()->GetCurrentMovementGeneratorType();
    bool const reaches = me->CanReachWithMeleeAutoAttack(victim);
    if (m_normal.fightMs && WorldTimer::getMSTimeDiff(m_normal.fightMs, now) > 60000u && WorldTimer::getMSTimeDiff(m_normal.longMs, now) > 20000u)
    {
        m_normal.longMs = now;
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-LONG] %s: %u s, on %s (%u) health %.0f at %.1f yd, reach %u, front %u, sight %u, strikes %u, motion %u, moving %u, role %u, own %.0f mana %.0f, foes %u",
            me->GetName(), WorldTimer::getMSTimeDiff(m_normal.fightMs, now) / 1000u, victim->GetName(), victim->GetEntry(), victim->GetHealthPercent(),
            me->GetDistance(victim), reaches ? 1u : 0u, me->HasInArc(victim, 2 * M_PI_F / 3) ? 1u : 0u, me->IsWithinLOSInMap(victim) ? 1u : 0u,
            me->HasUnitState(UNIT_STATE_MELEE_ATTACKING) ? 1u : 0u, motion, me->IsMoving() ? 1u : 0u, uint32(GetCombatActiveRole()), hp,
            me->GetPowerPercent(me->GetPowerType()), foes);
    }
    // After a step aside nobody takes up the chase again while the victim stays the same: it stood where the step had ended.
    if (!reaches && !me->IsMoving() && motion != CHASE_MOTION_TYPE && !(m_repositionUntilMs && now < m_repositionUntilMs) &&
        (me->GetDistance(victim) > 28.f || !IsRangedDamageClass(me->GetClass()) || me->GetPowerPercent(POWER_MANA) < 15.f))
    {
        me->GetMotionMaster()->MoveChase(victim);
        say("takes up the chase again");
    }
    if (held && NormalStepClear(held)) return say("steps clear");
    if (hp < 35.f && !nearlyDone && NormalPotion()) return true;
    bool const bare = me->GetShapeshiftForm() == FORM_NONE;
    Unit* second = foes > 1 ? SelectSafeSpecAdd(victim) : nullptr;
    switch (me->GetClass())
    {
        case CLASS_PALADIN:
            if (hp < 15.f && TrySpecSpell(me, 633)) return say("lays on hands");
            if (hp < 45.f && !nearlyDone)
            {
                if (hp < 25.f && TrySpecSpell(me, 498)) return say("divine protection");
                if (foes == 1 && TrySpecSpell(victim, 853)) return say("hammer, to heal in peace");
                if (HealInjuredTarget(me)) return say("heals itself");
            }
            break;
        case CLASS_DRUID:
            if (!bare) break;
            if (second && TrySpecSpell(second, m_spells.druid.pEntanglingRoots)) return say("roots the second");
            if (hp < 70.f && !nearlyDone && !HasAuraFromSpellChain(me, 774) && TrySpecSpell(me, 774)) return say("rejuvenation");
            if (hp < 45.f && !nearlyDone && HealInjuredTarget(me)) return say("heals itself");
            break;
        case CLASS_SHAMAN:
            if (foes > 1 && TrySpecSpell(me, 5730)) return say("stoneclaw totem");
            if (hp < 45.f && !nearlyDone && HealInjuredTarget(me)) return say("heals itself");
            break;
        case CLASS_PRIEST:
            if (!bare) break;
            if (hp < (foes > 1 ? 90.f : 60.f) && !nearlyDone && !me->HasAura(6788) && TrySpecSpell(me, 17)) return say("shield");
            if (foes > 1 && hp < 55.f && TrySpecSpell(me, 8122)) return say("scream");
            if (hp < 70.f && !nearlyDone && !HasAuraFromSpellChain(me, 139) && TrySpecSpell(me, 139)) return say("renew");
            if (hp < 40.f && !nearlyDone && HealInjuredTarget(me)) return say("heals itself");
            break;
        case CLASS_ROGUE:
            if (!nearlyDone && (foes > 1 || hp < 40.f) && TrySpecSpell(me, 5277)) return say("evasion");
            break;
        case CLASS_WARRIOR:
            if (foes > 1)
            {
                if (hp < 70.f && TrySpecSpell(me, 20230)) return say("retaliation");
                if (!HasAuraFromSpellChain(victim, 1160) && TrySpecSpell(victim, 1160)) return say("demoralizing shout");
                if (!HasAuraFromSpellChain(victim, 6343) && TrySpecSpell(victim, 6343)) return say("thunder clap");
            }
            break;
        case CLASS_MAGE:      // both are in the rules of the talent trees too; here they are seen in the log
            if (second && TrySpecSpell(second, m_spells.mage.pPolymorph)) return say("polymorph on the second");
            break;
        case CLASS_WARLOCK:
            if (second && TrySpecSpell(second, m_spells.warlock.pFear)) return say("fear on the second");
            break;
        default:
            break;
    }
    return false;
}

// After the rules of the talent tree, when they had nothing to do: what every member of the class has learned by now.
bool AiBotAI::NormalKit()
{
    Unit* victim = me->GetVictim();
    if (!victim || !victim->IsAlive() || me->IsNonMeleeSpellCasted(false) || me->HasUnitState(UNIT_STATE_CAN_NOT_REACT_OR_LOST_CONTROL))
        return false;
    float const left = victim->GetHealthPercent();
    switch (me->GetClass())
    {
        case CLASS_WARRIOR:
            if (!HasAuraFromSpellChain(me, 6673) && TrySpecSpell(me, 6673)) return true;
            if (left > 35.f && !me->GetGroup() && TrySpecAura(victim, 772)) return true;
            // 15 for the blow itself; who can sunder armor in a party keeps the rage for that.
            return (GetCombatActiveRole() != ROLE_TANK || !GetHighestKnownRank(7386)) && me->GetPower(POWER_RAGE) >= 150 && TrySpecSpell(victim, 78);
        case CLASS_DRUID:
            // A feral druid without a form for the role yet (cat at 20) fights with what there is.
            if (me->GetShapeshiftForm() != FORM_NONE || GetCombatActiveRole() == ROLE_HEALER || GetCombatActiveRole() == ROLE_RANGE_DPS) return false;
            if (left > 40.f && TrySpecAura(victim, 8921)) return true;
            // A third stays for the own wounds.
            return me->GetPowerPercent(POWER_MANA) > 35.f && TrySpecSpell(victim, m_spells.druid.pWrath);
        default:
            return false;
    }
}
