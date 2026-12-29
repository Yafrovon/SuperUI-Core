// [NORMAL-RULES] Through a door between two maps (2026-12-28). Included by SuiNormalRules.inl.
//
// A dungeon begins where a client reports that its player stands in the trigger of the portal. We walk there and report the same to the
// server's own function: level, group, lock and the ghost whose body lies inside are all checked there, by the rules every player has.

#include "Packets/Misc.h"

namespace SuiNormal
{
    // The nearest trigger on this map that leads to `target`. Level is asked by the server.
    static AreaTriggerEntry const* DoorTo(Player const* me, uint32 target)
    {
        AreaTriggerEntry const* best = nullptr;
        float yards = 1e6f;
        for (auto const& itr : sObjectMgr.GetAreaTriggersMap())
        {
            if (itr.second.map_id != me->GetMapId()) continue;
            AreaTriggerTeleport const* leads = sObjectMgr.GetAreaTriggerTeleport(itr.first);
            if (!leads || leads->destination.mapId != target) continue;
            float const d = std::hypot(itr.second.x - me->GetPositionX(), itr.second.y - me->GetPositionY());
            if (d < yards) { yards = d; best = &itr.second; }
        }
        return best;
    }
}

// Standing in the door to `target`: go through. True = we are elsewhere now.
bool AiBotAI::NormalStepThrough(AreaTriggerEntry const* door, uint32 target)
{
    if (!IsPointInAreaTriggerZone(door, me->GetMapId(), me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), 2.0f)) return false;
    uint32 const now = WorldTimer::getMSTime();
    if (WorldTimer::getMSTimeDiff(m_normal.doorMs, now) < 3000u) return false;
    m_normal.doorMs = now;
    if (me->IsMoving()) StopMoving();
    bool const alive = me->IsAlive();
    Vector3 const was(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    WorldPackets::Misc::AreaTrigger packet;
    packet.triggerId = door->id;
    me->GetSession()->HandleAreaTriggerOpcode(packet);
    bool const through = me->IsBeingTeleported() || (door->map_id != target ? me->GetMapId() == target :
        (was - Vector3(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ())).length() > 20.f);
    CB_HITV(me->GetGUIDLow(), "cpp-normal: in the door between two maps, 1 = through", through ? 1 : 0);
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-DOOR] %s: %s trigger %u to map %u, level %u%s", me->GetName(), through ? "through" : "refused at", door->id,
        target, me->GetLevel(), alive ? "" : ", as a ghost");
    return through;
}

// A ghost whose body lies in a dungeon: to its door and in. False = there is none on this map.
bool AiBotAI::NormalGhostDoor(uint32 target)
{
    AreaTriggerEntry const* door = SuiNormal::DoorTo(me, target);
    if (!door) return false;
    if (NormalStepThrough(door, target)) { NormalRunEvent("phase=through_door"); return true; }
    uint32 const now = WorldTimer::getMSTime();
    if (me->IsMoving() || NormalGhostLeg(door->x, door->y, door->z, 1.f) || (!me->IsInWater() && NormalPocket(door->x, door->y, door->z) == 1) ||
        TryRemeshStep("ghost-door"))
    {
        m_normal.doorLostMs = 0;
        return true;
    }
    // A minute without a step towards it: there is no way.
    if (!m_normal.doorLostMs) m_normal.doorLostMs = now ? now : 1u;
    return WorldTimer::getMSTimeDiff(m_normal.doorLostMs, now) < 60000u;
}

#include "SuiNormalGate.inl"
#include "SuiNormalShip.inl"
#include "SuiNormalDungeon.inl"
