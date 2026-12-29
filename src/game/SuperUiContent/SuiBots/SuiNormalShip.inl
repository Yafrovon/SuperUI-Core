// [NORMAL-RULES] Ships and zeppelins as part of a journey (2026-12-28). Included after SuiNormalGate.inl.
//
// Everything a druid of 14 has left to do lies across the water from the world tree, and "no way" was the end of it: Rendblade gained nothing in half an
// hour (FAULTS 168). If there is no road to a goal, but one from a pier of a ship to it and one from here to another pier of the same ship: that way, as a
// player takes it. Walk to the pier, wait for the timetable, step aboard, ride, walk off along the deck. Within one map so far.

namespace SuiNormal
{
    struct Dock { uint32 map; Vector3 at; float o; uint32 from, to; bool asked = false; std::vector<std::pair<Vector3, Vector3>> piers; };     // pier, deck beside it
    struct Ship { uint32 entry, display; std::string name; std::vector<Dock> docks; };

    static std::vector<Ship>& Ships()
    {
        static std::vector<Ship> all = []
        {
            std::vector<Ship> found;
            for (auto const& itr : sObjectMgr.GetGameObjectInfoMap())
            {
                if (!itr.second || itr.second->type != GAMEOBJECT_TYPE_MO_TRANSPORT) continue;
                TransportTemplate const* plan = sTransportMgr.GetTransportTemplate(itr.first);
                if (!plan) continue;
                Ship ship{ itr.first, itr.second->displayId, itr.second->name, {} };
                for (KeyFrame const& k : plan->keyFrames)
                    if (k.IsStopFrame() && k.DepartureTime > k.ArriveTime + 10000u)
                    {
                        Dock dock;
                        dock.map = k.Node->mapid; dock.at = Vector3(k.Node->x, k.Node->y, k.Node->z); dock.o = k.InitialOrientation;
                        dock.from = k.ArriveTime; dock.to = k.DepartureTime;
                        ship.docks.push_back(dock);
                    }
                if (ship.docks.size() > 1) found.push_back(ship);
            }
            return found;
        }();
        return all;
    }

    // The place on deck nearest to p while the ship lies at `at`. Decks have a mesh of their own.
    static bool OnDeck(uint32 display, Vector3 const& at, float o, Vector3 const& p, float reach, Vector3& deck)
    {
        dtNavMeshQuery const* query = MMAP::MMapFactory::createOrGetMMapManager()->GetModelNavMeshQuery(display);
        if (!query) return false;
        float x = p.x, y = p.y, z = p.z;
        GenericTransport::CalculatePassengerOffset(x, y, z, nullptr, at.x, at.y, at.z, o);
        float const c[3] = { y, z, x }, box[3] = { reach, 6.f, reach };
        dtQueryFilter filter;
        dtPolyRef poly = 0;
        float n[3];
        if (dtStatusFailed(query->findNearestPoly(c, box, &filter, &poly, n)) || !poly) return false;
        deck = Vector3(n[2], n[0], n[1]);
        GenericTransport::CalculatePassengerPosition(deck.x, deck.y, deck.z, nullptr, at.x, at.y, at.z, o);
        return true;
    }

    // Where firm ground and the deck touch: up to six places, the closest first.
    static std::vector<std::pair<Vector3, Vector3>> Piers(Player* me, Ship const& ship, Dock& dock)
    {
        static std::mutex lock;
        std::lock_guard<std::mutex> guard(lock);
        if (dock.asked) return dock.piers;
        dock.asked = true;
        Vector3 middle;
        bool const deck = OnDeck(ship.display, dock.at, dock.o, dock.at + Vector3(0.f, 0.f, 6.f), 30.f, middle);
        struct Spot { float cost; Vector3 pier, deck; };
        std::vector<Spot> spots;
        TerrainInfo const* land = me->GetMap()->GetTerrain();
        if (deck)
            for (float r = 6.f; r < 62.f; r += 2.f)
                for (unsigned i = 0; i < 64; ++i)
                {
                    float const a = float(i) * float(M_PI) / 32.f, x = dock.at.x + r * std::cos(a), y = dock.at.y + r * std::sin(a);
                    float const h = land->GetHeightStatic(x, y, middle.z + 4.f);        // the pier; at sea it is the ground far below
                    if (h <= INVALID_HEIGHT || std::fabs(h - middle.z) > 8.f) continue;
                    float const water = land->GetWaterLevel(x, y, h);
                    if (water > INVALID_HEIGHT && water > h + 0.3f) continue;
                    Vector3 beside;
                    if (!OnDeck(ship.display, dock.at, dock.o, Vector3(x, y, h), 7.f, beside)) continue;
                    float const gap = std::hypot(beside.x - x, beside.y - y), rise = std::fabs(beside.z - h);
                    if (gap < 7.f && rise < 3.5f) spots.push_back({ gap + rise, Vector3(x, y, h), beside });
                }
        std::sort(spots.begin(), spots.end(), [](Spot const& a, Spot const& b) { return a.cost < b.cost; });
        for (Spot const& s : spots)
        {
            bool far = dock.piers.size() < 6;
            for (auto const& p : dock.piers) far = far && (p.first - s.pier).length() > 5.f;
            if (far) dock.piers.push_back({ s.pier, s.deck });
        }
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-SHIP] %s (%u) at %.0f,%.0f,%.0f of map %u: deck %s at %.1f, %u spots, %u piers, first %.1f,%.1f,%.1f with a gap of %.1f",
            ship.name.c_str(), ship.entry, dock.at.x, dock.at.y, dock.at.z, dock.map, deck ? "known" : "unknown", middle.z, unsigned(spots.size()),
            unsigned(dock.piers.size()), spots.empty() ? 0.f : spots[0].pier.x, spots.empty() ? 0.f : spots[0].pier.y, spots.empty() ? 0.f : spots[0].pier.z,
            spots.empty() ? 0.f : spots[0].cost);
        return dock.piers;
    }
}

void AiBotAI::NormalShipEvent(char const* phase)
{
    auto const& s = m_normal.ship;
    char data[192];
    snprintf(data, sizeof(data), "phase=ship_%s|entry=%u|x=%.1f|y=%.1f|z=%.1f|dest=%.1f,%.1f,%.1f", phase, s.entry,
        me->GetPositionX(), me->GetPositionY(), me->GetPositionZ(), s.dest.x, s.dest.y, s.dest.z);
    BridgeSendEvent("WORLD_FOOTING", data);
    m_normal.ship.toldAt = WorldTimer::getMSTime();
}

// There is no road to `dest`: does a ship help? True = the journey goes to its pier now.
bool AiBotAI::NormalSail(Vector3 const& dest)
{
    using namespace SuiNormal;
    auto& s = m_normal.ship;
    if (s.phase || !me->IsAlive() || me->IsInCombat() || me->GetTransport() || me->GetGroup() || me->GetMap()->IsDungeon() || m_currentTask.isRtsCommand) return false;
    uint32 const now = WorldTimer::getMSTime(), map = me->GetMapId();
    if (s.noneAt && (s.dest - dest).length() < 10.f && WorldTimer::getMSTimeDiff(s.noneAt, now) < 600000u) return false;
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    float const direct = (dest - here).length();
    struct Trip { float score; Ship* ship; unsigned in, out; };
    std::vector<Trip> trips;
    for (Ship& ship : Ships())
        for (unsigned in = 0; in < ship.docks.size(); ++in)
            for (unsigned out = 0; out < ship.docks.size(); ++out)
            {
                Dock const &a = ship.docks[in], &b = ship.docks[out];
                if (in == out || a.map != map || b.map != map || (a.at - b.at).length() < 200.f || (b.at - dest).length() > 0.9f * direct) continue;
                trips.push_back({ (a.at - here).length() + (b.at - dest).length(), &ship, in, out });
            }
    std::sort(trips.begin(), trips.end(), [](Trip const& a, Trip const& b) { return a.score < b.score; });
    s.dest = dest;
    if (trips.size() > 3) trips.resize(3);
    char const* why = trips.empty() ? "no ship of this map leads there" : "no road to or from a pier";
    for (Trip const& t : trips)
    {
        bool whole = false;
        unsigned pieces = 0, asked = 0;
        std::pair<Vector3, Vector3> const* off = nullptr;
        auto const outs = Piers(me, *t.ship, t.ship->docks[t.out]), ins = Piers(me, *t.ship, t.ship->docks[t.in]);
        for (auto const& p : outs)
        {
            if (++asked > 3) break;
            auto const onward = SearchRoad(me, p.first, dest, whole, pieces);
            if (onward && (whole || (onward->back() - dest).length() < 30.f)) { off = &p; break; }
        }
        if (!off) continue;
        asked = 0;
        for (auto const& p : ins)
        {
            if (++asked > 3) break;
            auto const there = SearchRoad(me, here, p.first, whole, pieces);
            Vector3 portal = p.first;
            if (!(there && (whole || (there->back() - p.first).length() < 4.f)) && !NormalGate(portal)) continue;
            s.entry = t.ship->entry; s.in = t.in; s.out = t.out;
            s.pier = p.first; s.deck = p.second; s.offDeck = off->second; s.offPier = off->first;
            s.phase = 1; s.since = now; s.noneAt = 0;
            CB_HITV(me->GetGUIDLow(), "cpp-normal: no road, but a ship leads there", s.entry);
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-SHIP] %s: to %.0f,%.0f,%.0f with %s, from the pier at %.0f,%.0f,%.0f to the one at %.0f,%.0f,%.0f, %u ms", me->GetName(),
                dest.x, dest.y, dest.z, t.ship->name.c_str(), s.pier.x, s.pier.y, s.pier.z, s.offPier.x, s.offPier.y, s.offPier.z,
                WorldTimer::getMSTimeDiff(now, WorldTimer::getMSTime()));
            NormalShipEvent("way");
            return true;
        }
    }
    s.noneAt = now ? now : 1u;
    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-SHIP] %s: %s, from %.0f,%.0f,%.0f to %.0f,%.0f,%.0f, %u trips, %u ms", me->GetName(), why, here.x, here.y, here.z,
        dest.x, dest.y, dest.z, unsigned(trips.size()), WorldTimer::getMSTimeDiff(now, WorldTimer::getMSTime()));
    return false;
}

// 0 = no ship on this journey, 1 = `goal` is the pier now, 2 = on the pier or aboard: NormalRideShip has the feet.
int AiBotAI::NormalShip(Vector3& goal)
{
    auto& s = m_normal.ship;
    if (!s.phase) return 0;
    if (s.phase == 5) return 2;
    if ((s.dest - goal).length() > 10.f && s.phase < 3) { s.phase = 0; return 0; }       // another errand
    if (s.phase > 1) return 2;
    uint32 const now = WorldTimer::getMSTime();
    if (WorldTimer::getMSTimeDiff(s.since, now) > 1500000u) { s.phase = 0; s.noneAt = now ? now : 1u; return 0; }
    if ((Vector3(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ()) - s.pier).length() < 4.f)
    {
        s.phase = 2;
        s.since = now;
        NormalShipEvent("pier");
        return 2;
    }
    goal = s.pier;
    return 1;
}

// Owns the feet from the pier until firm ground on the other side.
bool AiBotAI::NormalRideShip()
{
    using namespace SuiNormal;
    auto& s = m_normal.ship;
    if (!s.phase) return false;
    if (!me->IsAlive() && s.phase < 4) { s.phase = 0; return false; }
    if (s.phase < 2) return false;
    uint32 const now = WorldTimer::getMSTime();
    Ship const* def = nullptr;
    for (Ship const& ship : Ships()) if (ship.entry == s.entry) def = &ship;
    GenericTransport* go = me->GetMap()->GetTransport(ObjectGuid(HIGHGUID_MO_TRANSPORT, uint32(s.entry)));
    ShipTransport* ship = go ? dynamic_cast<ShipTransport*>(go) : nullptr;
    bool const aboard = ship && me->GetTransport() == ship;
    uint32 const period = ship ? ship->GetPeriod() : 0;
    if (!def || !ship || !period || (s.phase == 4 && !aboard) || WorldTimer::getMSTimeDiff(s.since, now) > period + 90000u)
    {
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-SHIP] %s: gives up in phase %u after %u s, ship %u, aboard %u", me->GetName(), s.phase,
            WorldTimer::getMSTimeDiff(s.since, now) / 1000u, ship ? 1u : 0u, aboard ? 1u : 0u);
        NormalShipEvent("given_up");
        if (aboard && s.phase == 4) { s.since = now; return true; }       // never into the open sea: one more round
        s.phase = 0;
        s.noneAt = now ? now : 1u;
        return false;
    }
    if (me->IsBeingTeleported()) return true;
    if (s.phase < 4 && me->IsInCombat()) return false;
    if (WorldTimer::getMSTimeDiff(s.toldAt, now) > 20000u) NormalShipEvent(s.phase < 4 ? "wait" : "ride");
    // How long does it still lie at this dock?
    auto rests = [&](Dock const& dock) -> uint32
    {
        uint32 const at = ship->GetPathProgress() % period;
        if (ship->GetMap() != me->GetMap() || at < dock.from || at >= dock.to) return 0;
        return (Vector3(ship->GetPositionX(), ship->GetPositionY(), ship->GetPositionZ()) - dock.at).length() < 3.f ? dock.to - at : 0;
    };
    Vector3 const here(me->GetPositionX(), me->GetPositionY(), me->GetPositionZ());
    bool const still = !me->IsMoving();
    auto walk = [&](PointsArray const& way) { AiBotMovementIssuer::IssueSmoothedPath(*me, AIBOT_POINT_WANDER, way, MOVE_NONE, me->GetSpeed(MOVE_RUN)); };
    switch (s.phase)
    {
        case 2:     // on the pier, and wait there
        {
            float const away = (here - s.pier).length();
            if (away > 4.f)
            {
                if (!still) return true;
                if (away < 60.f && MovePointRun(AIBOT_POINT_WANDER, s.pier.x, s.pier.y, s.pier.z, false)) return true;
                s.phase = 1;        // a fight led us away: the whole way again
                s.since = now;
                if (m_currentTask.type == TASK_MOVE_TO) MoveToDestination(m_currentTask.x, m_currentTask.y, m_currentTask.z, true);
                return true;
            }
            if (!still || rests(def->docks[s.in]) < uint32((s.deck - here).length() / me->GetSpeed(MOVE_RUN) * 1000.f) + 5000u) return true;
            walk({ here, s.deck });
            s.phase = 3;
            return true;
        }
        case 3:     // stepping aboard
            if (!still) return true;
            if ((here - s.deck).length() < 3.f && rests(def->docks[s.in]))
            {
                ship->AddPassenger(me);
                me->SendHeartBeat();
                s.phase = 4;
                s.since = now;
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-SHIP] %s: aboard %s at %.1f,%.1f,%.1f", me->GetName(), def->name.c_str(), here.x, here.y, here.z);
                NormalShipEvent("aboard");
            }
            else s.phase = 2;
            return true;
        case 4:     // riding
        {
            if (rests(def->docks[s.out]) < 10000u) return true;
            // Along the deck to the place beside the pier, and over.
            PointsArray way;
            way.push_back(here);
            PathInfo deck(me);
            deck.SetTransport(ship);
            deck.calculate(s.offDeck.x, s.offDeck.y, s.offDeck.z);
            bool const known = !(deck.getPathType() & (PATHFIND_NOPATH | PATHFIND_SHORTCUT | PATHFIND_NOT_USING_PATH));
            if (known)
                for (size_t i = 1; i < deck.getPath().size(); ++i)
                {
                    Vector3 p = deck.getPath()[i];
                    ship->CalculatePassengerPosition(p.x, p.y, p.z);
                    way.push_back(p);
                }
            if ((way.back() - s.offDeck).length() > 1.f) way.push_back(s.offDeck);
            way.push_back(s.offPier);
            ship->RemovePassenger(me);
            me->SendHeartBeat();
            walk(way);
            s.phase = 5;
            s.since = now;
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL, "[AIBOT-SHIP] %s: off %s from %.1f,%.1f,%.1f, %u points over the deck%s", me->GetName(), def->name.c_str(), here.x, here.y, here.z,
                unsigned(way.size()), known ? "" : " (straight)");
            NormalShipEvent("off");
            return true;
        }
        default:
            if (!still) return true;
            s.phase = 0;
            NormalShipEvent("ashore");
            if (m_currentTask.type == TASK_MOVE_TO)
                MoveToDestination(m_currentTask.x, m_currentTask.y, m_currentTask.z, true);
            return true;
    }
}
