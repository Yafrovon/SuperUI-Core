// [NORMAL-RULES] A hunter's companion (Dec 28, 2026, FAULTS 112). Two hunters had done the whole row of quests for it and walked on alone: nobody ever
// said "now tame one". A player takes the next beast of about the own level that stands by itself, rather one that eats what is in the bags, and keeps
// it fed.
static bool Due(uint32 until, uint32 now) { return !until || int32(now - until) >= 0; }

static void EachBagItem(Player* me, std::function<void(Item*)> const& look)
{
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (Item* it = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot)) look(it);
    for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
        if (Item* sack = me->GetItemByPos(INVENTORY_SLOT_BAG_0, bag))
            if (sack->IsBag())
                for (uint32 slot = 0; slot < static_cast<Bag*>(sack)->GetBagSize(); ++slot)
                    if (Item* it = static_cast<Bag*>(sack)->GetItemByPos(uint8(slot))) look(it);
}

// Raw meat and bread are worth a few coppers to a merchant and the companion's mood to us. Twenty bites are kept.
bool AiBotAI::NormalPetFood(ItemPrototype const* p) const
{
    if (!NormalRules() || me->GetClass() != CLASS_HUNTER || !me->HasSpell(1515) || !p->FoodType) return false;
    Pet* pet = me->GetPet();
    if (pet && !pet->HaveInDiet(p)) return false;
    uint32 bites = 0;
    EachBagItem(me, [&](Item* it) { if (it->GetProto()->FoodType && (!pet || pet->HaveInDiet(it->GetProto()))) bites += it->GetCount(); });
    return bites <= 20;
}

bool AiBotAI::NormalTame()
{
    uint32 const now = WorldTimer::getMSTime();
    if (me->GetClass() != CLASS_HUNTER || !me->HasSpell(1515) || me->GetHealthPercent() < 70.f || me->GetMap()->IsDungeon()) return false;
    if (!Due(m_normal.tameMs, now)) return false;
    m_normal.tameMs = now + 3000u;
    uint32 larder = 0;
    EachBagItem(me, [&](Item* it) { if (it->GetProto()->FoodType && it->GetProto()->Class != ITEM_CLASS_QUEST) larder |= 1u << (it->GetProto()->FoodType - 1); });
    std::list<Unit*> around;
    MaNGOS::AnyUnitInObjectRangeCheck check(me, 45.f);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(around, check);
    Cell::VisitAllObjects(me, searcher, 45.f);
    Creature* best = nullptr;
    uint32 most = 0;
    for (Unit* u : around)
    {
        Creature* c = u ? u->ToCreature() : nullptr;
        if (!c || !c->IsAlive() || c->IsPet() || !c->GetCreatureInfo()->IsTameable() || c->IsInCombat() || c->IsElite() || !c->GetOwnerGuid().IsEmpty()) continue;
        // Six below at most, the strongest first: at 13 nothing on Teldrassil was within three. Ventpro's hungry cat had run away, and from then on
        // enemies of 9 killed them, five times in twenty minutes (Dec 28, 14:32 to 14:52, FAULTS 137).
        if (c->GetLevel() > me->GetLevel() || c->GetLevel() + 6 < me->GetLevel() || me->GetDistance(c) > 27.f || !me->IsWithinLOSInMap(c)) continue;
        bool alone = true;      // twenty seconds without a shot: nobody else may come along
        for (Unit* o : around)
            if (Creature* near = o ? o->ToCreature() : nullptr)
                if (near != c && near->IsAlive() && me->IsHostileTo(near) && (near->GetDistance(c) < 12.f || near->GetDistance(me) < near->GetAttackDistance(me) + 4.f)) alone = false;
        if (!alone) continue;
        CreatureFamilyEntry const* family = sCreatureFamilyStore.LookupEntry(c->GetCreatureInfo()->pet_family);
        uint32 const worth = c->GetLevel() + (family && (family->petFoodMask & larder) ? 3u : 0u);
        if (worth > most) { best = c; most = worth; }
    }
    if (!best) return false;
    if (me->IsMoving()) StopMoving();
    me->SetFacingToObject(best);
    me->SetTargetGuid(best->GetObjectGuid());
    SpellCastResult const result = me->CastSpell(best, 1515, false);
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-TAME] %s: tames %s (%u, level %u), %.0f yd, result %u", me->GetName(), best->GetName(), best->GetEntry(),
        best->GetLevel(), me->GetDistance(best), uint32(result));
    if (result != SPELL_CAST_OK) m_normal.tameMs = now + 30000u;
    return result == SPELL_CAST_OK;
}

// One bite from the bags, the cheapest it likes. An unhappy one bites weakly, and in the end it runs away.
bool AiBotAI::NormalFeed(Pet* pet)
{
    uint32 const now = WorldTimer::getMSTime();
    if (!me->HasSpell(6991) || pet->GetHappinessState() == HAPPY || me->GetDistance(pet) > 9.f || pet->HasAura(1539)) return false;
    if (!Due(m_normal.feedMs, now)) return false;
    m_normal.feedMs = now + 25000u;
    Item* bite = nullptr;
    EachBagItem(me, [&](Item* it)
    {
        ItemPrototype const* p = it->GetProto();
        if (p->Class == ITEM_CLASS_QUEST || !pet->HaveInDiet(p) || !pet->GetCurrentFoodBenefitLevel(p->ItemLevel)) return;
        if (!bite || p->SellPrice < bite->GetProto()->SellPrice) bite = it;
    });
    SpellEntry const* feed = bite ? sSpellMgr.GetSpellEntry(6991) : nullptr;
    std::string const what = bite ? bite->GetProto()->Name1 : "nothing it likes in the bags";
    uint32 const mood = uint32(pet->GetHappinessState());
    SpellCastResult result = SPELL_FAILED_ERROR;
    if (feed)
    {
        if (me->IsMoving()) StopMoving();
        SpellCastTargets targets;
        targets.setItemTarget(bite);
        Spell* spell = new Spell(me, feed, false);
        result = spell->prepare(std::move(targets));
    }
    else m_normal.feedMs = now + 120000u;
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-FEED] %s: %s, mood %u, %s, result %u", me->GetName(), pet->GetName(), mood, what.c_str(), uint32(result));
    return result == SPELL_CAST_OK;
}
