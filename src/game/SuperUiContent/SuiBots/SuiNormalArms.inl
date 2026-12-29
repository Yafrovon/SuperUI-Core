// SuiNormalArms.inl   vanilla leveling campaign, Dec 28, 2026 (FAULTS 41)
// At level 5 to 7 they fought with the weapon of level 1 and had the money for one three times as good. Under the old rules
// gear came for nothing, so nobody ever bought any. Here: the best weapon the own purse can pay and the own hands can use,
// from any merchant within reach; the brain walks there, the purchase is an ordinary one.

namespace SuiNormal
{
    struct Smith { uint32 entry, map; float x, y; FactionTemplateEntry const* side; std::vector<ItemPrototype const*> arms; };

    inline bool IsArm(ItemPrototype const* p)
    {
        return p && p->Class == ITEM_CLASS_WEAPON && p->BuyPrice && p->Delay && p->Damage[0].DamageMax > 0.f &&
            p->SubClass != ITEM_SUBCLASS_WEAPON_MISC && p->SubClass != ITEM_SUBCLASS_WEAPON_FISHING_POLE &&
            p->SubClass != ITEM_SUBCLASS_WEAPON_THROWN && p->SubClass != ITEM_SUBCLASS_WEAPON_WAND;
    }

    inline std::vector<ItemPrototype const*> ArmsOf(VendorItemData const* one, VendorItemData const* two)
    {
        std::vector<ItemPrototype const*> arms;
        for (VendorItemData const* list : { one, two })
            if (list)
                for (VendorItem const* it : list->m_items)
                    if (it && !it->maxcount && !it->conditionId)
                        if (ItemPrototype const* p = sObjectMgr.GetItemPrototype(it->item))
                            if (IsArm(p)) arms.push_back(p);
        return arms;
    }

    inline std::vector<Smith> const& Smiths()
    {
        static std::vector<Smith> const all = []
        {
            std::vector<Smith> out;
            for (auto const& pair : sObjectMgr.GetCreatureDataMap())
            {
                CreatureInfo const* info = sObjectMgr.GetCreatureTemplate(pair.second.creature_id[0]);
                if (!info || !(info->npc_flags & UNIT_NPC_FLAG_VENDOR)) continue;
                Smith s{ info->entry, pair.second.position.mapId, pair.second.position.x, pair.second.position.y,
                    sObjectMgr.GetFactionTemplateEntry(info->faction),
                    ArmsOf(sObjectMgr.GetNpcVendorItemList(info->entry), sObjectMgr.GetNpcVendorTemplateItemList(info->vendor_id)) };
                if (!s.arms.empty()) out.push_back(std::move(s));
            }
            return out;
        }();
        return all;
    }

    // Damage per second in these hands: an unpractised kind of weapon misses a lot at first.
    inline float InHand(Player const* me, ItemPrototype const* p)
    {
        if (!p || !p->Delay) return 0.f;
        float const dps = (p->Damage[0].DamageMin + p->Damage[0].DamageMax) * 500.f / float(p->Delay);
        uint32 const skill = p->GetProficiencySkill();
        float const known = skill ? std::min(1.f, me->GetSkillValue(skill) / std::max(1.f, me->GetLevel() * 5.f)) : 1.f;
        return dps * (0.6f + 0.4f * known);
    }
}

// How much better in our hands than what we hold? 0 = not for us, too dear, or not worth the money.
float AiBotAI::NormalArmGain(ItemPrototype const* p) const
{
    using namespace SuiNormal;
    if (!IsArm(p) || p->RequiredLevel > me->GetLevel()) return 0.f;
    uint8 const cls = me->GetClass();
    if (cls == CLASS_PRIEST || cls == CLASS_MAGE || cls == CLASS_WARLOCK) return 0.f;      // they do not live by the staff
    // Food, arrows and the smith come first: a fifth of the purse stays, and fifteen copper a level at least.
    uint32 const money = me->GetMoney(), keep = std::max(money / 5u, 15u * me->GetLevel());
    if (money < keep || p->BuyPrice > money - keep) return 0.f;
    if (!p->GetProficiencySkill() || !me->GetSkillValue(p->GetProficiencySkill()) || me->CanUseItem(p) != EQUIP_ERR_OK) return 0.f;
    bool const shoots = p->InventoryType == INVTYPE_RANGED || p->InventoryType == INVTYPE_RANGEDRIGHT;
    uint8 const slot = shoots ? EQUIPMENT_SLOT_RANGED : EQUIPMENT_SLOT_MAINHAND;
    Item const* held = me->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
    if (shoots != (cls == CLASS_HUNTER)) return 0.f;
    // The quiver is full of what the old one shoots.
    if (shoots && held && (held->GetProto()->SubClass == ITEM_SUBCLASS_WEAPON_GUN) != (p->SubClass == ITEM_SUBCLASS_WEAPON_GUN)) return 0.f;
    if (!shoots)
    {
        bool const both = p->InventoryType == INVTYPE_2HWEAPON;
        if (!both && p->InventoryType != INVTYPE_WEAPON && p->InventoryType != INVTYPE_WEAPONMAINHAND) return 0.f;
        Item const* other = me->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND);
        if (both && (cls == CLASS_ROGUE || (other && other->GetProto()->InventoryType == INVTYPE_SHIELD && me->GetGroup()))) return 0.f;
    }
    float const now = held ? InHand(me, held->GetProto()) : 0.3f, then = InHand(me, p);
    if (then < now * 1.3f || (held && ScoreItem(p, slot) <= ScoreItem(held->GetProto(), slot))) return 0.f;
    return then - now;
}

// The weapon worth a walk, 0 = none. Looked for again when the purse or the level has changed.
uint32 AiBotAI::NormalArmWish()
{
    using namespace SuiNormal;
    auto& n = m_normal;
    uint32 const now = WorldTimer::getMSTime(), money = me->GetMoney();
    if (n.wishMs && WorldTimer::getMSTimeDiff(n.wishMs, now) < ((money > n.wishMoney + 40u || me->GetLevel() != n.wishLevel) ? 15000u : 180000u))
        return n.wish;
    n.wishMs = now ? now : 1u;
    n.wishMoney = money;
    n.wishLevel = me->GetLevel();
    n.wish = 0;
    if (me->GetMap()->IsDungeon()) return 0;
    std::map<uint32, float> gains;
    float best = 0.f;
    for (Smith const& s : Smiths())
    {
        if (s.map != me->GetMapId() || !s.side || s.side->IsHostileTo(*me->GetFactionTemplateEntry())) continue;
        float const away = std::hypot(s.x - me->GetPositionX(), s.y - me->GetPositionY());
        if (away > 1100.f) continue;
        for (ItemPrototype const* p : s.arms)
        {
            auto known = gains.find(p->ItemId);
            if (known == gains.end()) known = gains.emplace(p->ItemId, NormalArmGain(p)).first;
            float const worth = known->second - away / 1500.f;
            if (known->second > 0.f && worth > best) { best = worth; n.wish = p->ItemId; }
        }
    }
    return n.wish;
}

bool AiBotAI::NormalBuyArms(Creature* seller)
{
    using namespace SuiNormal;
    if (m_normal.armsMs && WorldTimer::getMSTimeDiff(m_normal.armsMs, WorldTimer::getMSTime()) < 60000u) return false;   // refused just now
    ItemPrototype const* pick = nullptr;
    float best = 0.f;
    for (ItemPrototype const* p : ArmsOf(seller->GetVendorItems(), seller->GetVendorTemplateItems()))
    {
        float const gain = NormalArmGain(p);
        if (gain > best) { best = gain; pick = p; }
    }
    if (!pick) return false;
    uint32 const before = me->GetItemCount(pick->ItemId), money = me->GetMoney();
    me->BuyItemFromVendor(seller->GetObjectGuid(), pick->ItemId, 1, NULL_BAG, NULL_SLOT);
    bool const bought = me->GetItemCount(pick->ItemId) > before;
    if (bought) TryAutoEquip();
    m_normal.wishMs = 0;
    m_normal.wish = 0;
    if (!bought) m_normal.armsMs = WorldTimer::getMSTime();
    Item const* held = me->GetItemByPos(INVENTORY_SLOT_BAG_0, me->GetClass() == CLASS_HUNTER ? EQUIPMENT_SLOT_RANGED : EQUIPMENT_SLOT_MAINHAND);
    char data[176];
    snprintf(data, sizeof(data), "vendor=%u|item=%u|gain=%.1f|cost=%u|copper_total=%u|in_hand=%u", seller->GetEntry(), pick->ItemId, best,
        money - me->GetMoney(), me->GetMoney(), held ? held->GetEntry() : 0u);
    BridgeSendEvent(bought ? "WEAPON_BOUGHT" : "SUPPLY_FAILED", data);
    return true;
}
