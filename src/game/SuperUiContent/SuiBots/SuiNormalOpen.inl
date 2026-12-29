// Included by SuiNormalRules.inl. Things that lie in a chest, a crate, a pile of books or a nest, fetched the way a player does (Dec 28, 2026, FAULTS 154):
// up to the object, the opening spell its lock asks for, standing still until it gives way, everything out of it through the server's own
// loot handling, closed again. Nothing is handed out by us, and whoever is attacked fights first.

#include "Packets/Loot.h"

// The spell of ours that opens this lock, 0 = none. `free` = it has no lock at all.
static uint32 NormalOpener(Player const* who, GameObject const* thing, bool& free)
{
    LockEntry const* lock = thing->GetGOInfo()->GetLockId() ? sLockStore.LookupEntry(thing->GetGOInfo()->GetLockId()) : nullptr;
    free = true;
    if (!lock) return 0;
    for (int i = 0; i < MAX_LOCK_CASE; ++i)
    {
        if (lock->Type[i] == LOCK_KEY_NONE) continue;
        free = false;
        if (lock->Type[i] != LOCK_KEY_SKILL) continue;
        for (auto const& known : who->GetSpellMap())
        {
            if (known.second.state == PLAYERSPELL_REMOVED || known.second.disabled) continue;
            SpellEntry const* spell = sSpellMgr.GetSpellEntry(known.first);
            for (int e = 0; spell && e < MAX_EFFECT_INDEX; ++e)
                if (spell->Effect[e] == SPELL_EFFECT_OPEN_LOCK && uint32(spell->EffectMiscValue[e]) == lock->Index[i]) return known.first;
        }
    }
    return 0;
}

void AiBotAI::NormalOpen(int quest, int entry)
{
    if (quest <= 0 || entry <= 0)
    {
        BridgeSendEvent("OPEN_OBJECT_FAIL", "reason=bad_payload");
        return;
    }
    CancelPendingNpcInteraction("open_object");
    StopMoving();
    ClearStoredPath();
    m_currentTask.Clear();
    m_normal.open = {};
    m_normal.open.quest = uint32(quest);
    m_normal.open.entry = uint32(entry);
    m_normal.open.cbt = m_bridgeDispatchCbt;
    m_normal.open.since = WorldTimer::getMSTime();
}

// True while the opening owns the tick.
bool AiBotAI::NormalOpenTick()
{
    auto& o = m_normal.open;
    if (!o.entry) return false;
    uint32 const now = WorldTimer::getMSTime();
    auto end = [&](char const* event, char const* why)
    {
        char data[160];
        snprintf(data, sizeof(data), "quest=%u|entry=%u|reason=%s|tries=%u|items=%u", o.quest, o.entry, why, o.tries, o.items);
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-OPEN] %s: %s %s", me->GetName(), event, data);
        CB_HITV(me->GetGUIDLow(), "cpp-normal: opening an object ends", o.entry);
        BridgeSendEvent(event, data, o.cbt);
        o = {};
        return false;
    };
    if (!me->IsAlive()) return end("OPEN_OBJECT_FAIL", "dead");
    GameObject* thing = o.guid.IsEmpty() ? nullptr : me->GetMap()->GetGameObject(o.guid);

    // It is open: take what is ours, through the same door as a player's click on each thing.
    if (thing && me->GetLootGuid() == o.guid)
    {
        ObjectGuid const guid = o.guid;
        uint32 const slots = thing->loot.GetMaxSlotInLootFor(me->GetGUIDLow());
        for (uint32 i = 0; i < slots && me->GetLootGuid() == guid; ++i)
        {
            LootItem* there = thing->loot.LootItemInSlot(i, me->GetGUIDLow());
            if (!there) continue;
            uint32 const id = there->itemid, had = me->GetItemCount(id);
            WorldPackets::Loot::AutoStoreLootItem take;
            take.lootSlot = uint8(i);
            me->GetSession()->HandleAutostoreLootItemOpcode(take);
            uint32 const got = me->GetItemCount(id) - had;
            o.items += got;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-OPEN] %s: %u of item %u out of %s (%u)", me->GetName(), got, id, thing->GetName(), o.entry);
        }
        if (me->GetLootGuid() == guid) me->GetSession()->DoLootRelease(guid);
        return end("OPEN_OBJECT_ACK", o.items ? "opened" : "empty");
    }

    if (me->GetQuestStatus(o.quest) != QUEST_STATUS_INCOMPLETE) return end("OPEN_OBJECT_ACK", "done");
    if (WorldTimer::getMSTimeDiff(o.since, now) > 110000u) return end("OPEN_OBJECT_FAIL", "timeout");
    if (!me->GetAttackers().empty() || me->IsInCombat())
    {
        o.walk = 0;
        return false;                                           // that fight first
    }
    if (me->GetCurrentSpell(CURRENT_GENERIC_SPELL)) return true;
    if (me->GetHealthPercent() < 60.f) return false;            // rest before somebody comes
    if (!thing || !thing->isSpawned() || (thing->getLootState() != GO_READY && thing->getLootState() != GO_ACTIVATED))
    {
        thing = nullptr;
        std::list<GameObject*> near;
        me->GetGameObjectListWithEntryInGrid(near, o.entry, 30.f);
        float best = 1000.f;
        for (GameObject* g : near)
        {
            if (!g || !g->isSpawned() || g->getLootState() != GO_READY) continue;
            float const d = me->GetDistance(g);
            if (d < best) { best = d; thing = g; }
        }
        if (!thing) return end("OPEN_OBJECT_FAIL", "not_found");
        o.guid = thing->GetObjectGuid();
        o.walk = 0;
    }
    if (!thing->IsWithinDistInMap(me, INTERACTION_DISTANCE - 0.5f))
    {
        if (!o.walk) o.walk = now ? now : 1u;
        else if (WorldTimer::getMSTimeDiff(o.walk, now) > 20000u) return end("OPEN_OBJECT_FAIL", "no_way");
        if (o.step && WorldTimer::getMSTimeDiff(o.step, now) < 1500u) return true;
        o.step = now ? now : 1u;
        MovePointRun(AIBOT_POINT_WANDER, thing->GetPositionX(), thing->GetPositionY(), thing->GetPositionZ());
        return true;
    }
    if (me->IsMoving())
    {
        StopMoving();
        return true;
    }
    if (o.last && WorldTimer::getMSTimeDiff(o.last, now) < 1500u) return true;
    if (o.tries >= 3) return end("OPEN_OBJECT_FAIL", "failed");
    bool free = false;
    uint32 const spell = NormalOpener(me, thing, free);
    if (!spell && !free) return end("OPEN_OBJECT_FAIL", "locked");
    if (!me->IsStandingUp()) me->SetStandState(UNIT_STAND_STATE_STAND);
    if (me->IsMounted()) me->RemoveSpellsCausingAura(SPELL_AURA_MOUNTED);
    me->SetFacingToObject(thing);
    ++o.tries;
    o.last = now ? now : 1u;
    SpellCastResult result = SPELL_CAST_OK;
    if (spell) result = me->CastSpell(thing, spell, false);
    else me->SendLoot(thing->GetObjectGuid(), LOOT_CORPSE);
    CB_HITV(me->GetGUIDLow(), "cpp-normal: opening an object", o.entry);
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-OPEN] %s: opens %s (%u) in %.1f yd with %u, try %u, result %u", me->GetName(), thing->GetName(), o.entry,
        me->GetDistance(thing), spell, o.tries, uint32(result));
    return true;
}
