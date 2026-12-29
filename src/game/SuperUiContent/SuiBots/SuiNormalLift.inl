// [NORMAL-RULES] Lifts (2026-12-27), after SuiLift.inl of the TBC core. Included by SuiNormalWalk.inl.
//
// Thunder Bluff, the Undercity and the mesas of the Barrens' south have no road up. Where the walk to a goal has no way, a lift of
// this map near the goal is looked for: walk to it, wait for the platform, step on, ride, step off, go on. The old engine jumped.

namespace SuiNormal
{
    struct LiftStop { Vector3 at; uint32 from, to; };       // where the platform rests, and when in its cycle
    struct Lift { uint32 map, entry, low; Vector3 base; std::vector<LiftStop> stops; };

    static std::vector<LiftStop> LiftStops(uint32 entry, Vector3 const& base, G3D::Quat const& turn)
    {
        std::vector<LiftStop> stops;
        TransportAnimation const* info = sTransportMgr.GetTransportAnimInfo(entry);
        if (!info || info->Path.size() < 2) return stops;
        auto world = [&](TransportAnimationEntry const* n)
        {
            Vector3 v = Vector3(n->X, n->Y, n->Z) * turn;   // the same turn as ElevatorTransport::Update
            v.y = -v.y;
            return v + base;
        };
        TransportAnimationEntry const *first = nullptr, *last = nullptr;
        auto close = [&]() { if (first && last && last->TimeSeg >= first->TimeSeg + 2000) stops.push_back({ world(first), first->TimeSeg, last->TimeSeg }); };
        for (auto const& node : info->Path)
        {
            TransportAnimationEntry const* n = node.second;
            if (!first || (Vector3(n->X, n->Y, n->Z) - Vector3(first->X, first->Y, first->Z)).length() > 0.1f) { close(); first = n; }
            last = n;
        }
        close();
        return stops;
    }

    static std::vector<Lift> const& Lifts()
    {
        static std::vector<Lift> all = []
        {
            std::vector<Lift> found;
            auto look = [&](auto const& pair)
            {
                GameObjectData const& d = pair.second;
                GameObjectInfo const* info = sObjectMgr.GetGameObjectTemplate(d.id);
                if (!info || info->type != GAMEOBJECT_TYPE_TRANSPORT) return false;
                Vector3 const base(d.position.x, d.position.y, d.position.z);
                Lift lift{ d.position.mapId, d.id, uint32(pair.first), base, LiftStops(d.id, base, G3D::Quat(d.rotation0, d.rotation1, d.rotation2, d.rotation3)) };
                float low = 1e6f, high = -1e6f;
                for (LiftStop const& s : lift.stops) { low = std::min(low, s.at.z); high = std::max(high, s.at.z); }
                if (high - low > 15.f) found.push_back(lift);   // the rest are doors
                return false;
            };
            sObjectMgr.DoGOData(look);
            return found;
        }();
        return all;
    }

    // The map keeps its lifts in a list of their own, not in the grid.
    static GameObject* LiftObject(Map* map, uint32 entry, uint32 low)
    {
        for (HighGuid high : { HIGHGUID_TRANSPORT, HIGHGUID_GAMEOBJECT })
            if (ElevatorTransport* go = map->GetElevatorTransport(ObjectGuid(high, entry, low))) return go;
        return nullptr;
    }

    static bool RoadTo(Player* me, Vector3 const& from, Vector3 const& to, float& left, float& drop)
    {
        PathInfo way(me);
        way.calculate(from, to);
        if (!UsablePath(way)) return false;
        Vector3 const end = way.getActualEndPosition();
        left = std::hypot(end.x - to.x, end.y - to.y);
        drop = std::fabs(end.z - to.z);
        return true;
    }

    // Firm ground beside the platform at this stop which passes the test.
    template <class Fits> static bool Landing(Player* me, Vector3 const& at, float surface, Fits&& fits, Vector3& found)
    {
        unsigned tried = 0;
        for (float r : { 6.f, 9.f, 12.f, 15.f, 19.f, 24.f })
            for (unsigned i = 0; i < 16; ++i)
            {
                float const a = float(i) * float(M_PI) / 8.f, x = at.x + r * std::cos(a), y = at.y + r * std::sin(a);
                float h = surface;
                if (!Ground{ me->GetMap() }.GetHeightInRange(x, y, h, 1.6f)) continue;
                if (++tried > 40) return false;
                if (!fits(Vector3(x, y, h))) continue;
                found = Vector3(x, y, h);
                return true;
            }
        return false;
    }
}

void AiBotAI::NormalLiftEvent(char const* phase)
{
    auto const& l = m_normal.lift;
    char data[192];
    snprintf(data, sizeof(data), "phase=lift_%s|entry=%u|x=%.1f|y=%.1f|z=%.1f|dest=%.1f,%.1f,%.1f", phase, l.entry,
        me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), l.dest.x, l.dest.y, l.dest.z);
    BridgeSendEvent("WORLD_FOOTING", data);
}

// True = on the way to a lift that leads towards (x, y, z), or already taking it.
bool AiBotAI::NormalLift(float x, float y, float z)
{
    using namespace SuiNormal;
    auto& l = m_normal.lift;
    if (l.phase || me->IsInCombat() || me->GetTransport() || m_currentTask.isRtsCommand) return false;
    uint32 const now = WorldTimer::getMSTime();
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()), dest(x, y, z);
    if (l.noneAt && (l.dest - dest).length() < 10.f && WorldTimer::getMSTimeDiff(l.noneAt, now) < 120000u) return false;
    auto none = [&](char const* why)
    {
        l.dest = dest;
        l.noneAt = now ? now : 1u;
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-LIFT] %s: %s (%u lifts known) from %.1f,%.1f,%.1f to %.1f,%.1f,%.1f", me->GetName(), why,
            unsigned(Lifts().size()), here.x, here.y, here.z, x, y, z);
        return false;
    };

    // Which lift of this map brings us to the goal's height near the goal?
    Lift const* best = nullptr;
    Vector3 enter;
    float bestScore = 1e6f;
    for (Lift const& lift : Lifts())
    {
        if (lift.map != me->GetMapId()) continue;
        float const toGoal = std::hypot(lift.base.x - x, lift.base.y - y), toMe = std::hypot(lift.base.x - here.x, lift.base.y - here.y);
        if (std::min(toGoal, toMe) > 700.f || toMe > 6000.f) continue;
        LiftStop const *exit = nullptr, *entry = nullptr;
        for (LiftStop const& s : lift.stops) if (!exit || std::fabs(s.at.z - z) < std::fabs(exit->at.z - z)) exit = &s;
        for (LiftStop const& s : lift.stops) if (std::fabs(s.at.z - exit->at.z) > 15.f && (!entry || std::fabs(s.at.z - here.z) < std::fabs(entry->at.z - here.z))) entry = &s;
        // Already on that floor: it is not the lift that is missing.
        if (!entry || (toMe < 700.f && std::fabs(here.z - exit->at.z) < std::fabs(here.z - entry->at.z))) continue;
        float const score = toGoal + 0.5f * toMe - (l.wayAt && l.entry == lift.entry ? 150.f : 0.f);     // the one we are on the way to
        if (score < bestScore) { bestScore = score; best = &lift; enter = entry->at; }
    }
    if (!best) return none("no lift of this map helps");
    l.dest = dest;
    l.entry = best->entry;

    float const away = std::hypot(enter.x - here.x, enter.y - here.y);
    if (away > 120.f)
    {
        // The way there, in legs. Each has to bring us nearer.
        PathInfo probe(me);
        probe.calculate(enter.x, enter.y, enter.z);
        Vector3 station = enter;
        bool const road = (!UsablePath(probe) || (probe.getPathType() & PATHFIND_INCOMPLETE)) && NormalRoad(enter, station);
        PathInfo way(me);       // a fresh one: one that knows an older way keeps its beginning
        way.calculate(station.x, station.y, station.z);
        Vector3 const end = way.getActualEndPosition();
        if (!UsablePath(way) || (!road && std::hypot(end.x - enter.x, end.y - enter.y) > away - 20.f))
        {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-LIFT] %s: leg to %.0f,%.0f,%.0f type %u points %u plunges %u, road %u, probe type %u, ends %.0f of %.0f yd off",
                me->GetName(), station.x, station.y, station.z, uint32(way.getPathType()), unsigned(way.getPath().size()), Plunges(way.getPath()) ? 1u : 0u,
                road ? 1u : 0u, uint32(probe.getPathType()), std::hypot(end.x - enter.x, end.y - enter.y), away);
            return none("no way to the lift");
        }
        PointsArray leg;
        float left = 150.f;
        for (Vector3 const& p : way.getPath())
        {
            if (!leg.empty() && (left -= (p - leg.back()).length()) < 0.f && leg.size() > 1) break;
            leg.push_back(p);
        }
        if (leg.size() < 2) return none("no leg to the lift");
        AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, leg, MOVE_NONE, me->GetSpeed(MOVE_RUN));
        if (!l.toldAt || WorldTimer::getMSTimeDiff(l.toldAt, now) > 60000u) { l.toldAt = now ? now : 1u; NormalLiftEvent("way"); }
        if (!l.wayAt) l.legs = 0;
        ++l.legs;
        l.wayAt = now ? now : 1u;
        return true;
    }

    std::list<GameObject*> near;
    for (Lift const& lift : Lifts())
        if (lift.map == me->GetMapId() && std::hypot(lift.base.x - here.x, lift.base.y - here.y) < 250.f)
            if (GameObject* go = LiftObject(me->GetMap(), lift.entry, lift.low)) near.push_back(go);
    near.sort([&](GameObject* a, GameObject* b) { return me->GetDistance(a) < me->GetDistance(b); });
    unsigned looked = 0;
    for (GameObject* go : near)
    {
        auto const turn = go->GetLocalRotation();
        auto const stops = LiftStops(go->GetEntry(), Vector3(go->GetStationaryX(), go->GetStationaryY(), go->GetStationaryZ()), G3D::Quat(turn.x, turn.y, turn.z, turn.w));
        // The platform's floor may lie a little above or below the point the object is measured from.
        float floor = me->GetMap()->GetHeight(go->GetPositionX(), go->GetPositionY(), go->GetPositionZ() + 4.f) - go->GetPositionZ();
        if (std::fabs(floor) > 4.f) floor = 0.f;
        for (LiftStop const& in : stops)
        {
            Vector3 landing;
            if (std::fabs(in.at.z + floor - here.z) > 40.f) continue;
            ++looked;
            if (!Landing(me, in.at, in.at.z + floor, [&](Vector3 const& p) { float left, drop; return RoadTo(me, here, p, left, drop) && left < 2.f && drop < 2.f; }, landing)) continue;
            for (LiftStop const& out : stops)
            {
                Vector3 off;
                if (std::fabs(out.at.z - in.at.z) < 15.f || std::fabs(out.at.z - z) > std::fabs(in.at.z - z)) continue;
                float const whole = std::hypot(out.at.x - x, out.at.y - y);
                if (!Landing(me, out.at, out.at.z + floor, [&](Vector3 const& p)
                    {
                        float left, drop;
                        return RoadTo(me, p, dest, left, drop) && ((left < 30.f && drop < 12.f) || (whole > 150.f && left < whole - 60.f));
                    }, off)) continue;
                l.phase = 1;
                l.go = go->GetObjectGuid();
                l.entry = go->GetEntry();
                l.in = landing; l.off = off; l.low = in.at; l.high = out.at;
                l.floor = floor;
                l.since = now;
                NormalLiftEvent("found");
                return true;
            }
        }
    }
    char data[128];
    snprintf(data, sizeof(data), "phase=lift_none|near=%u|stops=%u|away=%.0f|z=%.1f", unsigned(near.size()), looked, away, here.z);
    BridgeSendEvent("WORLD_FOOTING", data);
    return none("no landing on both sides");
}

// On the way to a lift, and a leg has ended: the next leg, before anybody asks for the goal again. The ordinary way ends right under the
// goal, and there we went back to after each leg (Haldguard, Thunder Bluff, Dec 28: ten minutes to and fro).
bool AiBotAI::NormalLiftStill(float x, float y, float z)
{
    auto& l = m_normal.lift;
    if (!l.wayAt) return false;
    bool const on = WorldTimer::getMSTimeDiff(l.wayAt, WorldTimer::getMSTime()) < 90000u && (l.dest - Vector3(x, y, z)).length() < 10.f && l.legs < 20;
    if (!on || !NormalLift(x, y, z)) { l.wayAt = 0; return false; }
    if (l.phase) l.wayAt = 0;
    CB_HITV(me->GetGUIDLow(), "cpp-normal: stays on the way to the lift", l.legs);
    ClearStoredPath();
    m_currentTask.type = TASK_MOVE_TO;
    m_currentTask.x = x; m_currentTask.y = y; m_currentTask.z = z;
    return true;
}

// Owns the feet from the landing until firm ground on the other floor.
bool AiBotAI::NormalRideLift()
{
    using namespace SuiNormal;
    auto& l = m_normal.lift;
    if (!l.phase) return false;
    uint32 const now = WorldTimer::getMSTime();
    GameObject* go = me->GetMap()->GetElevatorTransport(l.go);
    GenericTransport* lift = go ? dynamic_cast<GenericTransport*>(go) : nullptr;
    bool const aboard = lift && me->GetTransport() == lift;
    auto leave = [&](char const* why)
    {
        if (aboard) lift->RemovePassenger(me);
        NormalLiftEvent(why);
        l.phase = 0;
        l.noneAt = now ? now : 1u;
    };
    if (!me->IsAlive() || me->IsBeingTeleported() || !lift || (l.phase == 3 && !aboard) || WorldTimer::getMSTimeDiff(l.since, now) > 180000u)
    {
        leave(lift ? "given_up" : "gone");
        return false;
    }
    if (l.phase < 3 && me->IsInCombat()) return false;
    auto const turn = go->GetLocalRotation();
    auto const stops = LiftStops(go->GetEntry(), Vector3(go->GetStationaryX(), go->GetStationaryY(), go->GetStationaryZ()), G3D::Quat(turn.x, turn.y, turn.z, turn.w));
    // How long does the platform still rest at this stop?
    auto rests = [&](Vector3 const& at) -> uint32
    {
        for (LiftStop const& s : stops)
            if ((s.at - at).length() < 0.5f && lift->GetPathProgress() >= s.from && lift->GetPathProgress() < s.to) return s.to - lift->GetPathProgress();
        return 0;
    };
    float const angle = float(me->GetGUIDLow() % 8) * float(M_PI) / 4.f;    // not all on one spot
    Vector3 const spot(l.low.x + 1.5f * std::cos(angle), l.low.y + 1.5f * std::sin(angle), l.low.z + l.floor);
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    bool const still = !me->IsMoving();
    auto walk = [&](Vector3 const& to)
    {
        PointsArray step;
        step.push_back(here);
        step.push_back(to);
        AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, step, MOVE_NONE, me->GetSpeed(MOVE_RUN));
    };
    switch (l.phase)
    {
        case 1:     // to the landing, and wait there
            if ((here - l.in).length() > 2.5f)
            {
                if (still && !MovePointRun(AIBOT_POINT_WANDER, l.in.x, l.in.y, l.in.z, false)) leave("no_landing");
                return l.phase != 0;
            }
            if (!still || rests(l.low) < uint32((spot - here).length() / me->GetSpeed(MOVE_RUN) * 1000.f) + 1500u) return true;
            walk(spot);
            l.phase = 2;
            return true;
        case 2:     // stepping on
            if (!still) return true;
            if (std::hypot(here.x - go->GetPositionX(), here.y - go->GetPositionY()) < 4.f && std::fabs(go->GetPositionZ() + l.floor - here.z) < 3.f)
            {
                lift->AddPassenger(me);
                me->SendHeartBeat();
                l.phase = 3;
                NormalLiftEvent("aboard");
            }
            else l.phase = 1;
            return true;
        case 3:     // riding
            if (rests(l.high) < 1500u) return true;
            lift->RemovePassenger(me);
            me->SendHeartBeat();
            walk(l.off);
            l.phase = 4;
            NormalLiftEvent("off");
            return true;
        default:
            if (!still) return true;
            l.phase = 0;
            if (m_currentTask.type == TASK_MOVE_TO)
                MoveToDestination(m_currentTask.x, m_currentTask.y, m_currentTask.z, true);
            return true;
    }
}
