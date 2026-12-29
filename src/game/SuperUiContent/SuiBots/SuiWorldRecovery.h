#pragma once
#include <cstdint>
#include <cmath>
#include <algorithm>
#include <vector>

namespace SuiWorldRecovery
{
    // Team melee may still own a valid victim after its chase stopped
    // short. Only an unchanged target without damage or movement qualifies.
    struct MeleeWatch
    {
        uint32_t victim=0, health=0, since=0, previous=0;
        unsigned steps=0;
        bool Due(uint32_t now, uint32_t guid, uint32_t hp, bool still)
        {
            bool const gap=uint32_t(now-previous)>2500u;
            previous=now;
            if (!guid || victim!=guid || health!=hp || gap)
            {
                victim=guid;
                health=hp;
                since=now;
                steps=0;
                return false;
            }
            if (!still) since=now;
            if (uint32_t(now-since)<8000u) return false;
            since=now;
            return true;
        }
        bool CanClose(float length, float gap, float support) const
        {
            return steps<2 && gap<=18.f && length>=1.f && length<=22.f &&
                length<=gap*2.f+4.f && support<=28.f;
        }
    };

    constexpr bool CoverChannel(bool team,bool directedAtTeam,bool harmful,bool healer,
                                float mana,float weakest)
    {
        return team && directedAtTeam && harmful && (!healer || (mana>=40.f && weakest>=70.f));
    }

    constexpr bool SkipEvade(bool team,bool creature,bool evading)
    {
        return team && creature && evading;
    }

    constexpr bool HoldObjectivePatrol(bool autoTeam,bool grind,unsigned entry)
    {
        return autoTeam && grind && entry!=0;
    }
    // Only for the unwearable gear branch of an ordinary sale. Gray
    // vendor trash has no claim on a slot while waiting to gain levels.
    constexpr bool KeepForLevel(unsigned quality,unsigned required,unsigned level,unsigned window)
    {
        return quality>0 && required>level && required-level<=window;
    }

    // Bring an ordinary attacker back to a group tank. Leave pulse
    // hazards, unsupported fights and unrelated attackers to spacing.
    enum class Peel { Escape, Stay, ToTank };
    constexpr Peel PeelStep(bool team, bool onMe, bool danger, float distance, bool inReach)
    {
        if (!team || !onMe || danger || !(distance>=0 && distance<=36)) return Peel::Escape;
        if (distance>6) return Peel::ToTank;
        return inReach ? Peel::Stay : Peel::Escape;
    }

    constexpr bool CoverHealer(bool holding, bool onHealer, bool inReach, bool controlled, float allyDistance)
    {
        return holding && onHealer && inReach && !controlled && allyDistance<=30.f;
    }

    // A hunter who lost the pet for good takes the next decent beast that crosses the way.
    constexpr bool WorthTaming(unsigned own, unsigned beast, bool tameable, bool plain, bool busy, float gap, bool ahead=false)
    {
        return tameable && plain && !busy && beast<=own && beast+4>=own && gap<=(ahead ? 45.f : 27.f);
    }

    // Out of combat about half a percent comes back every second. Half a minute of sitting is
    // worth a pet, a longer one is not.
    constexpr bool TameSoon(unsigned mana, unsigned cost, unsigned full)
    {
        return mana>=cost || (full>=cost && (cost-mana)*100<=full*18);
    }

    // A stowed dead pet has no live object. Use the same saved status
    // checked by the native Call Pet and Revive Pet spell handlers.
    constexpr unsigned SavedHunterSpell(bool living, bool dead, bool knowsCall, bool knowsRevive)
    {
        if (living == dead) return 0;
        return dead ? (knowsRevive ? 982u : 0u) : (knowsCall ? 883u : 0u);
    }

    // Only the protected bot's instance or active entrance/exit owns travel.
    // Ordinary outdoor groups and non-campaign sessions remain unchanged.
    constexpr bool InstanceActive(bool seat, bool dungeon, bool transition)
    {
        return seat && (dungeon || transition);
    }

    // No legacy watchdog relocation for earned characters. Only an
    // autonomous outdoor movement request can be re-pathed by the watchdog.
    enum class Watchdog { Legacy, LeaveOwner, Walk };
    constexpr Watchdog TravelWatchdog(bool protectedSeat, bool worldMove, bool controlled)
    {
        if (!protectedSeat) return Watchdog::Legacy;
        return worldMove && !controlled ? Watchdog::Walk : Watchdog::LeaveOwner;
    }

    // The fare of a party flying together: whoever has enough for themselves twice over makes up
    // what the other is short of. Nobody is left on the platform for a few silver.
    constexpr unsigned LendFare(unsigned lender,unsigned traveller,unsigned fare)
    {
        return traveller<fare && lender>=fare*2 && lender-fare*2>=fare-traveller ? fare-traveller : 0u;
    }
    static_assert(LendFare(22757,798,1020)==222 && LendFare(2100,0,1020)==0 && LendFare(9000,1020,1020)==0);
    constexpr bool OwnTravelPath(unsigned tracked, unsigned expected, float endpointError)
    {
        return tracked==expected && endpointError>=0.f && endpointError<=0.5f;
    }

    // One ordinary Unstuck cast after an entire failed approach fan
    // with the ghost embedded below the ground. Never for a slow walk.
    constexpr bool BuriedGhost(unsigned failures,float above,bool localFloor)
    {
        return failures==16 && !localFloor && above>4.f && above<80.f;
    }

    // Whether there is ground right at the feet. A plain height lookup from just
    // below the terrain surface skips it and answers with whatever lies underneath
    // (a mine under a town road), so it cannot prove that someone hangs in the air.
    template<class Terrain>
    bool FloorAtFeet(Terrain* map,float x,float y,float z)
    {
        float near=z;
        return map->GetHeightInRange(x,y,near,4.f);
    }

    // Straight Detour corners have no intermediate elevation samples.
    // Follow the local surface from the preceding sample in either direction.
    template<class Terrain,class Point>
    bool GroundGhostStep(Terrain* map,Point const& prev,Point& next)
    {
        float height=prev.z;
        float const reach=std::hypot(next.x-prev.x,next.y-prev.y)+0.65f;
        if (!map->GetHeightInRange(next.x,next.y,height,reach) ||
            !(std::fabs(height-prev.z)<reach)) return false;
        next.z=height;
        return true;
    }

    // Compare local aggro risk only inside the legal return area. Stay
    // within support if already there, otherwise don't open a larger gap.
    struct ReclaimSite
    {
        unsigned pulls;
        float gap;
        constexpr bool Improve(ReclaimSite const& here, float radius, float body) const
        {
            if (!(body < radius-5.f) || pulls > here.pulls ||
                gap > (here.gap < 24.f ? 24.f : here.gap)) return false;
            return pulls < here.pulls || (here.gap > 24.f && gap+6.f < here.gap);
        }
        constexpr bool Before(ReclaimSite const& other) const
        {
            return pulls < other.pulls || (pulls == other.pulls && gap < other.gap);
        }
    };

    // Standing up near friends helps when they are near enough to help. Being a few yards
    // nearer to one half a mile away is worth nothing.
    constexpr bool NearEnoughToHelp(float yards) { return yards<=120.f; }
    // Where I stand up counts, not where the body lies. One that stays in its place only matters
    // within its own reach; one on patrol will come by.
    constexpr bool EliteHoldsReclaim(float fromMe,float reach,bool patrols)
    {
        return fromMe<(patrols ? 45.f : reach+8.f);
    }
    static_assert(EliteHoldsReclaim(25,22,false) && !EliteHoldsReclaim(34,22,false) && EliteHoldsReclaim(34,22,true));

    struct ReclaimWait
    {
        uint32_t since=0;
        bool waiting=false;
        // Never delay a supported return or wait for a distant corpse.
        // Give a solo ghost one run-back window for a second arrival.
        constexpr bool Hold(uint32_t now, bool supported, bool partner, bool ready)
        {
            if (supported || !partner || ready) return false;
            if (!waiting) { since=now; waiting=true; }
            return uint32_t(now-since)<90000u;
        }
    };

    // The same creature evading again proves this fight cannot be reached.
    // Back off longer each time so both sides can leave combat.
    constexpr uint32_t EvadeIgnoreMs(unsigned repeats)
    {
        return 12000u << (repeats<4u ? repeats : 4u);
    }

    // Forty yards is as far as a heal goes. Beyond a hundred and fifty it is somebody else's journey.
    constexpr bool HealerGoesBack(float gap,bool sees) { return gap<=150.f && (gap>32.f || (!sees && gap>8.f)); }
    static_assert(HealerGoesBack(110.f,true) && !HealerGoesBack(30.f,true) && HealerGoesBack(30.f,false) && !HealerGoesBack(200.f,true),"the healer goes back");

    // The rest of the party joins a fight they can see within some twenty yards (AiBotTeamDefense).
    constexpr bool FriendGoesBack(float gap,bool sees) { return gap<=150.f && (gap>18.f || (!sees && gap>8.f)); }

    // A creature that cannot reach the pet takes nothing from it either, and holds its owner's whole party in the fight meanwhile.
    // The pet comes back, at least so long that it has turned round, and until the creature can be hurt again or has been given up.
    constexpr uint32_t PetEvadeMs=3000;
    constexpr bool PetStaysCalled(bool evading,uint32_t ms,unsigned calls)
    {
        return ms<3000u || (evading && ms<EvadeIgnoreMs(calls ? calls-1u : 0u));
    }
    static_assert(PetStaysCalled(false,2000,1) && !PetStaysCalled(false,3000,1) && PetStaysCalled(true,11000,1) &&
        !PetStaysCalled(true,12000,1) && PetStaysCalled(true,20000,2),"a pet called off");

    // A hostile elite this far above the party cannot be fought outdoors.
    // Mutual defense against it turns one death into a wipe.
    // Measured 2026-12-21: two full outdoor parties at 61 died to level 63 elites
    // (a patrolling Raging Colossus, Arzeth the Merciless) while converging on them.
    constexpr bool Overwhelming(bool elite,unsigned level,unsigned enemy)
    {
        return elite && enemy>=level+2;
    }

    // It is busy with a friend: whoever it is not after yet gets clear instead
    // of standing around, then waits a little farther off for it to leave.
    enum class Clear { No, Run, Wait };
    constexpr Clear StandClear(float gap,bool ran,unsigned sinceMs)
    {
        if (gap<45.f) return Clear::Run;
        return ran && gap<65.f && sinceMs<30000u ? Clear::Wait : Clear::No;
    }

    // A retreat must end clearly farther from the threat on a short walk.
    constexpr bool RetreatGains(float before,float after,float walked)
    {
        return after>=before+15.f && walked>0.f && walked<=45.f;
    }

    // In the patrol's frame the player is ahead by x yards and off its
    // line by y yards. A safe crossing hold cannot protect this position.
    constexpr bool ClosingPatrol(unsigned level,unsigned enemy,float x,float y,float speed,float radius)
    {
        // A giant elite adds its own bounding radius to the aggro range.
        if (enemy<level+5 || !(x>0 && speed>0 && radius>0 && radius<=60.f)) return false;
        float end=std::max(0.f,x-9.f*speed);
        return end*end+y*y<(radius+3.f)*(radius+3.f);
    }

    // Reject a whole linear segment even if both samples are clear.
    constexpr bool PassesClear(float x,float y,float dx,float dy,float radius)
    {
        float d=dx*dx+dy*dy;
        float t=d>0.f ? std::clamp(-(x*dx+y*dy)/d,0.f,1.f) : 0.f;
        return (x+t*dx)*(x+t*dx)+(y+t*dy)*(y+t*dy)>radius*radius;
    }

    constexpr float PatrolOffset(float side,float anchorSide,float radius)
    {
        // A compact pack should use the same side even when straddling
        // the track. Don't send a distant member across a patrol.
        float ref=(side>=-7.f && side<=7.f && anchorSide-side>=-18.f && anchorSide-side<=18.f) ? anchorSide : side;
        return (ref<0 ? -1.f : 1.f)*(radius+7.f)-side;
    }

    // In the traveller's frame, x points at the destination. Compare
    // continuing for up to six seconds with staying where we are.
    // Never suggest holding if the threat is bearing down on this spot.
    constexpr bool PatrolCrossing(unsigned level,unsigned enemy,float x,float y,
                                  float vx,float vy,float speed,float seconds,float aggro)
    {
        if (enemy<level+5 || !(x>0 && aggro>0 && seconds>0 && speed>0) ||
            !(vy>0.5f || vy< -0.5f)) return false;
        auto nearest=[=](float dx,float horizon) {
            float t=-(x*dx+y*vy)/(dx*dx+vy*vy);
            t=t<0 ? 0 : t>horizon ? horizon : t;
            return (x+t*dx)*(x+t*dx)+(y+t*vy)*(y+t*vy);
        };
        return nearest(vx,10.f)>(aggro+7.f)*(aggro+7.f) &&
            nearest(vx-speed,seconds)<(aggro+4.f)*(aggro+4.f);
    }

    // Compare progress toward one shared destination, not distance from
    // the leader. A leader can be the one delayed by combat. Only the
    // members ahead may wait, so the last member always remains free.
    // A long ride through a crowd or around it. Length in yards, crowd = enemies
    // that would notice the riders. Around only when it clearly spares fights.
    constexpr bool RideAround(float direct,unsigned crowd,float around,unsigned left)
    {
        return crowd>=6 && left*3<=crowd*2 && around<=direct*1.8f+60.f &&
            around+35.f*left < direct+35.f*crowd-60.f;
    }
    // An elite of about my level is no ordinary passer-by: one fight with it can end the ride.
    constexpr bool StrongLocal(bool elite,unsigned level,unsigned enemy)
    {
        return enemy>level+3 || (elite && enemy+2>=level);
    }
    constexpr unsigned CrowdWeight(bool strong) { return strong ? 4u : 1u; }
    // Around, but not from one strong enemy to the next. Where none can be avoided altogether,
    // a third fewer is worth the way.
    constexpr bool SparesTheStrong(unsigned onDirect,unsigned onSide) { return onSide==0 || onSide*3<=onDirect*2; }
    static_assert(StrongLocal(true,61,63) && StrongLocal(false,61,65) && !StrongLocal(false,61,63) && !StrongLocal(true,61,55));
    static_assert(SparesTheStrong(8,5) && !SparesTheStrong(8,6) && !SparesTheStrong(0,1) && SparesTheStrong(0,0));
    static_assert(RideAround(600,30,800,4) && !RideAround(600,5,610,0) && !RideAround(600,12,700,8) &&
        !RideAround(300,30,700,0) && !RideAround(600,6,820,2) && RideAround(600,8,700,0) &&
        RideAround(1428,48,1398,28) && !RideAround(1428,48,1464,40));
    struct TravelPace
    {
        uint32_t pocketStart=0;
        float pocketX=0,pocketY=0,pocketZ=0;
        constexpr bool ContinuingPocket(uint32_t now,float goalGap,float pathGap) const
        {
            return pocketStart && uint32_t(now-pocketStart)<25000u &&
                   goalGap>=0.f && goalGap<=.05f && pathGap>=0.f && pathGap<=.1f;
        }
        uint32_t crossingSince=0;
        bool yielding=false;
        bool restWait=false;
        // Mirror WorldRest's recovery thresholds. Caller checks the
        // actual item aura and the same autonomous movement leg.
        static constexpr bool Resting(uint32_t elapsed, float range, bool water, float resource)
        {
            return elapsed<35000u && range<=32.f && resource<(water ? 85.f : 90.f);
        }
        bool waiting = false;
        bool bypass = false;
        uint32_t since = 0;
        // Enriched moves retain their original approach point on conversion.
        // Once both peers arrive the existing grind gate takes over.
        static constexpr bool SameLeg(unsigned entry, unsigned peerEntry, float delta,
                                      bool moving, bool peerMoving)
        {
            return (moving || peerMoving) && entry==peerEntry && delta<=1.f;
        }
        static constexpr bool Rejoin(unsigned close, unsigned size, float remaining,
                                     float gain, float gap, float height)
        {
            return size>=3 && close*2>size && remaining>100.f && gain>=14.f &&
                   gap>=26.f && gap<=75.f && height>=-12.f && height<=12.f;
        }
        static constexpr bool ShortJoin(float length,float gap)
        {
            return length>=5.f && length<=gap*1.6f;
        }
        // Two on different roads to the same place: one counts a detour, the other does not. Somebody thirty yards from me cannot have 461 yards
        // more to go on my road, for over to me and on from here is shorter. Then the straight line decides who is behind. Three waited
        // half a minute for two who rode on two hundred yards ahead of them (2026-12-27, Zangarmarsh).
        static constexpr float PeerLeft(float own, float peer, float separation, float direct, float peerDirect)
        {
            return peer-own > separation*1.6f+20.f ? own+(peerDirect-direct) : peer;
        }
        static constexpr bool Ahead(float own, float peer, float separation, bool holding)
        {
            // Whoever is far off comes on their own way. Standing about in the wild does not help them.
            return own > 4.f && separation >= (holding ? 12.f : 22.f) && separation <= (holding ? 300.f : 250.f)
                && peer-own >= (holding ? 7.f : 14.f);
        }
        // A companion caught in a fight may still hold an older order than the
        // rest. They are travelling together all the same.
        static constexpr bool FightingBehind(float own, float peer, float separation, bool holding)
        {
            return Ahead(own,peer,separation,holding);
        }
        // Near enough to keep waiting for as long as the fight lasts. Further back it is the usual
        // forty seconds, in case nobody is really fighting there (2026-12-24, Zangarmarsh: three rode
        // to the shop while two still fought a beast some 160 yards behind).
        static constexpr bool WaitItOut(float separation) { return separation<=150.f; }
        bool held=false;    // stood still for the party on the last look
        // With enemies ahead the tank walks in front: whoever is closer to the
        // goal lets it pass, and stays a step behind.
        static constexpr bool AheadOfTank(float own, float tank, float separation, bool holding)
        {
            return own > 4.f && separation <= 60.f && tank-own >= (holding ? -2.f : 4.f);
        }
        constexpr bool Hold(uint32_t now, bool ahead, bool defending=false)
        {
            if (!ahead)
            {
                waiting = bypass = false;
                return false;
            }
            // The movement timeout detects a stuck traveller, not a
            // party member still fighting. Allow a fresh catch-up interval
            // after combat and cancel a bypass if fighting starts later.
            if (defending)
            {
                bypass=false;
                waiting=true;
                since=now;
                return true;
            }
            // A wedged companion cannot stall this journey indefinitely.
            // Re-arm only once the actual gap has been closed.
            if (waiting && uint32_t(now-since) >= 40000u)
            {
                waiting = false;
                bypass = true;
            }
            if (bypass) return false;
            if (!waiting) since = now;
            waiting = true;
            return true;
        }
    };
    // Ground samples are half a yard apart. Reject cliffs, unknown ground,
    // solid objects and non-finite heights before issuing any local motion.
    constexpr bool WalkableStep(float dz, bool ground, bool blocked)
    {
        return ground && !blocked && dz >= -0.55f && dz <= 0.5f;
    }

    struct Stops
    {
        unsigned noFloor=0, slope=0, low=0, high=0;
    };

    // Both ghosts and living walkers must test the actual half-yard segments.
    template<class Terrain, class Points>
    unsigned Footing(Terrain* map, Points& step, float dx, float dy, unsigned count, Stops* stops=nullptr)
    {
        auto const here=step.back();
        unsigned samples=0;
        for (unsigned i=1;i<=count;++i)
        {
            auto const prev=step.back();
            typename Points::value_type next(here.x+dx*i,here.y+dy*i,prev.z);
            bool const ground=map->GetHeightInRange(next.x,next.y,next.z,1.f);
            auto blocked=[&](float height) {
                float ex=next.x,ey=next.y,ez=next.z+height;
                return map->GetHitPosition(prev.x,prev.y,prev.z+height,ex,ey,ez,0.f);
            };
            if (!ground) { if (stops) ++stops->noFloor; break; }
            if (!WalkableStep(next.z-prev.z,true,false)) { if (stops) ++stops->slope; break; }
            if (blocked(0.35f)) { if (stops) ++stops->low; break; }
            if (blocked(1.5f)) { if (stops) ++stops->high; break; }
            step.push_back(next);
            ++samples;
        }
        return samples;
    }

    // A component may contain several valid local paths yet no way out
    // to the requested component. Spread a small flood over repeated
    // failures. Store no commands or map references between attempts.
    struct PocketWalk
    {
        struct Node { int x,y; float z; unsigned parent,depth; };
        static constexpr unsigned limit=6144;
        std::vector<Node> nodes;
        std::vector<unsigned char> seen;
        unsigned cursor=0,world=0;
        float ox=0,oy=0,oz=0;
        uint32_t since=0,last=0;

        template<class Terrain,class Points,class Check>
        bool Find(Terrain* map,unsigned id,uint32_t now,Points& walk,Check check)
        {
            if (walk.size()!=1) return false;
            auto const here=walk.front();
            // No order survives between ticks. Only cache terrain at these
            // feet across brief quarantines, then recheck every edge live.
            if (nodes.empty() || id!=world || uint32_t(now-last)>=180000u ||
                uint32_t(now-since)>=600000u || (nodes.size()>=limit && uint32_t(now-since)>=60000u) ||
                std::hypot(here.x-ox,here.y-oy,here.z-oz)>.15f)
            {
                ox=here.x; oy=here.y; oz=here.z; world=id;
                nodes.clear();
                nodes.push_back({0,0,oz,0,0});
                cursor=0;
                since=last=now;
                return false;
            }
            if (now-last<175u || now-since<600u) return false;
            last=now;
            if (!cursor)
            {
                seen.assign(113*113,0);
                seen[56*113+56]=1;
            }
            // Each edge is one yard axially or sqrt(2) diagonally.
            // Recheck the entire chosen walk from live feet before use.
            auto edge=[&](Points& path,int x,int y) {
                auto p=path.back();
                float dx=ox+x-p.x,dy=oy+y-p.y;
                unsigned n=unsigned(std::ceil(2.f*std::hypot(dx,dy)));
                return n>=1 && n<=4 && Footing(map,path,dx/n,dy/n,n)==n;
            };
            unsigned budget=128,queries=0;
            Points part;
            while (cursor<nodes.size() && nodes.size()<limit && budget>=8 && queries<6)
            {
                unsigned index=cursor++;
                auto const at=nodes[index];
                if (at.depth>=56) continue;
                for (int dx=-1;dx<=1;++dx)
                    for (int dy=-1;dy<=1;++dy)
                    {
                        int x=at.x+dx,y=at.y+dy;
                        auto& visited=seen[(x+56)*113+y+56];
                        if (visited || nodes.size()>=limit) continue;
                        --budget;
                        part.clear();
                        part.push_back(typename Points::value_type(ox+at.x,oy+at.y,at.z));
                        if (!edge(part,x,y)) continue;
                        visited=1;
                        nodes.push_back({x,y,part.back().z,index,at.depth+1});
                    }
                if (at.depth<6 || at.x%3 || at.y%3 || at.x*at.x+at.y*at.y<9) continue;
                ++queries;
                typename Points::value_type end(ox+at.x,oy+at.y,at.z);
                if (!check(end)) continue;
                unsigned reverse[56],n=0;
                for (unsigned k=index;k;k=nodes[k].parent) reverse[n++]=k;
                Points actual=walk;
                while (n)
                {
                    auto const& node=nodes[reverse[n-1]];
                    if (!edge(actual,node.x,node.y) || std::fabs(actual.back().z-node.z)>.1f) break;
                    --n;
                }
                if (n) continue;
                walk.swap(actual);
                nodes.clear();
                return true;
            }
            return false;
        }
    };

    // Detour answers an unreachable goal with the polygon nearest to it,
    // so from a disconnected ledge every goal resolves to one of its ends.
    // Remember where this walker found no onward route. Never walk a
    // partial leg back to such a frontier, or one that gains no ground.
    struct Frontiers
    {
        struct Spot { float x=0,y=0,z=0; unsigned map=0; uint32_t at=0; bool used=false; };
        static constexpr uint32_t keepMs=300000u;
        static constexpr float radius=2.5f;
        Spot spots[4];
        unsigned next=0;
        bool Near(Spot const& s,unsigned map,float x,float y,float z,uint32_t now) const
        {
            return s.used && s.map==map && uint32_t(now-s.at)<keepMs &&
                std::hypot(s.x-x,s.y-y,s.z-z)<=radius;
        }
        void Record(unsigned map,float x,float y,float z,uint32_t now)
        {
            for (auto& s:spots)
                if (Near(s,map,x,y,z,now)) { s.at=now; return; }
            spots[next]=Spot{x,y,z,map,now,true};
            next=(next+1)%4;
        }
        bool Dead(unsigned map,float x,float y,float z,uint32_t now) const
        {
            for (auto const& s:spots)
                if (Near(s,map,x,y,z,now)) return true;
            return false;
        }
    };

    constexpr bool PartialGains(float startGap,float endGap)
    {
        return endGap+3.f<=startGap;
    }

    // A narrow bend can defeat a ray even when a walkable strip connects
    // to the mesh. Explore one local bearing per retry, sharing a hard
    // budget across all branches. Only the caller may accept a route.
    template<class Terrain, class Points, class Accept>
    bool BendExit(Terrain* map, Points const& origin, unsigned attempt, Stops& stops, Accept accept)
    {
        if (origin.size()!=1) return false;
        float const dir=((attempt/2u)*5u%16u)*.39269908f;
        float const radius=attempt%2u==0 ? 26.f : 52.f;
        float const tx=radius*std::cos(dir), ty=radius*std::sin(dir);
        struct Node { int x,y; unsigned parent,depth; float rank; bool closed; };
        Node nodes[513]{};
        bool seen[113][113]{};
        seen[56][56]=true;
        Points positions=origin;
        unsigned count=1, best=0, budget=radius<30 ? 256u : 512u;
        nodes[0].rank=radius*radius;
        while (budget)
        {
            unsigned k=count;
            for (unsigned i=0;i<count;++i)
                if (!nodes[i].closed && (k==count || nodes[i].rank<nodes[k].rank)) k=i;
            if (k==count || nodes[k].rank<.5f) break;
            auto& n=nodes[k];
            n.closed=true;
            if (n.depth>=68) continue;
            for (int dx=-1;dx<=1 && budget;++dx)
                for (int dy=-1;dy<=1 && budget;++dy)
                {
                    int const x=n.x+dx,y=n.y+dy;
                    if (x< -56 || x>56 || y< -56 || y>56 || seen[x+56][y+56]) continue;
                    Points step;
                    step.push_back(positions[k]);
                    --budget;
                    if (!Footing(map,step,.25f*dx,.25f*dy,1,&stops)) continue;
                    seen[x+56][y+56]=true;
                    positions.push_back(step.back());
                    float const rank=(x-tx)*(x-tx)+(y-ty)*(y-ty);
                    nodes[count]={x,y,k,n.depth+1,rank,false};
                    if (rank<nodes[best].rank) best=count;
                    ++count;
                }
        }
        if (nodes[best].x*nodes[best].x+nodes[best].y*nodes[best].y<144) return false;
        Points path;
        for (unsigned i=best;i;i=nodes[i].parent) path.push_back(positions[i]);
        path.push_back(origin.front());
        std::reverse(path.begin(),path.end());
        return accept(path);
    }

    // Only after straight paths fail. Start a turn on an already checked
    // half-yard sample, never cut the corner. Vary the turn setback across
    // retries. Do not spend more than 128 extra terrain samples on a tick.
    template<class Terrain, class Points, class Accept>
    bool TurnExit(Terrain* map, Points const& ray, float dir, unsigned limit,
                  unsigned attempt, unsigned& budget, unsigned& tries, Stops& stops, Accept accept)
    {
        if (ray.size()<2) return false;
        unsigned const length=unsigned(ray.size()-1);
        unsigned const back=1+(attempt/2)%4;
        unsigned const pivot=length>back ? length-back : 1;
        if (pivot>=limit) return false;
        for (int turn : {2,-2,1,-1,3,-3})
        {
            if (tries>=8 || !budget) break;
            float const angle=dir+(attempt%2 ? -turn : turn)*0.78539816f;
            Points path(ray.begin(),ray.begin()+pivot+1);
            unsigned const n=limit-pivot<budget ? limit-pivot : budget;
            unsigned const walked=Footing(map,path,0.5f*std::cos(angle),0.5f*std::sin(angle),n,&stops);
            budget-=walked+(walked<n ? 1u : 0u);
            if (walked<2 || pivot+walked<6) continue;
            auto const& end=path.back();
            if (std::hypot(end.x-path.front().x,end.y-path.front().y)<3.f) continue;
            ++tries;
            if (accept(path)) return true;
        }
        return false;
    }

    // Follow a curved obstacle around its edge when a single turn stops
    // short. Test both sides. Every point still needs the ordinary checks
    // and the caller must prove an onward corridor. Never double back.
    template<class Terrain, class Points>
    bool Skirt(Terrain* map, Points& path, float dir, unsigned limit,
               int side, unsigned& budget, Stops& stops)
    {
        float bearing=dir;
        while (path.size()<=limit && budget)
        {
            bool moved=false;
            float const prior=(bearing-dir)*side;
            for (int change : {-1,0,1,2,3})
            {
                if (change<0 && prior<0.1f) continue;
                float const angle=bearing+side*change*0.78539816f;
                if (!budget) break;
                --budget;
                float const dx=.5f*std::cos(angle),dy=.5f*std::sin(angle);
                float const x=path.back().x+dx,y=path.back().y+dy;
                bool loop=false;
                for (auto const& p : path)
                    if ((x-p.x)*(x-p.x)+(y-p.y)*(y-p.y)<.20f) {loop=true; break;}
                if (loop || !Footing(map,path,dx,dy,1,&stops)) continue;
                moved=true;
                bearing=angle;
                break;
            }
            if (!moved) break;
        }
        return std::hypot(path.back().x-path.front().x,path.back().y-path.front().y)>=3.f;
    }

    // On an isolated hillside a straight ray can end above the lower
    // corridor. Follow a checked slope down, turning across steep parts.
    // Never issue this path without proving onward mesh connectivity.
    template<class Terrain, class Points, class Accept>
    bool SlopeExit(Terrain* map, Points& path, float dir, unsigned attempt, Stops& stops, Accept accept)
    {
        float const start=path.front().z;
        float heading=dir+float(attempt%5)*1.25663706f;
        int const side=attempt%2 ? -1 : 1;
        for (unsigned n=1;n<=56;++n)
        {
            auto const prev=path.back();
            auto best=prev;
            float score=-1.f, bestDir=heading;
            for (int turn : {0,1,-1,2,-2,3,-3})
            {
                float const angle=heading+side*turn*0.78539816f;
                float const dx=.5f*std::cos(angle),dy=.5f*std::sin(angle);
                bool loop=false;
                for (auto const& p:path)
                    if (std::hypot(prev.x+dx-p.x,prev.y+dy-p.y)<.40f) { loop=true; break; }
                if (loop || !Footing(map,path,dx,dy,1,&stops)) continue;
                auto const q=path.back();
                path.pop_back();
                if (q.z>prev.z+.12f || q.z>start+.2f) continue;
                float value=prev.z-q.z-.035f*std::abs(turn);
                if (value>score) { score=value; best=q; bestDir=angle; }
            }
            if (score<-.5f) break;
            path.push_back(best);
            heading=bestDir;
            if (n==12 && start-best.z<1.f) break;
            if ((n==16 || n==28 || n==40 || n==56) && start-best.z>=2.f)
            {
                Points candidate=path;
                if (accept(candidate)) return true;
            }
        }
        return false;
    }

    // A nearby mesh point can project to the other side of a wall.
    // Close a small planar gap only by walking the entire missing link.
    template<class Terrain, class Points>
    bool Join(Terrain* map, Points& path, typename Points::value_type target, Stops& stops)
    {
        float const dx=target.x-path.back().x, dy=target.y-path.back().y;
        float const span=std::hypot(dx,dy);
        if (span<.1f || span>2.f) return false;
        unsigned const n=unsigned(std::ceil(span*2.f));
        Points extra=path;
        if (Footing(map,extra,dx/n,dy/n,n,&stops)!=n ||
            std::fabs(target.z-extra.back().z)>.75f) return false;
        path=extra;
        return true;
    }

    // An isolated position can already be inside a closed prop. A wall
    // has an entry AND an exit. Require a single matching back surface from
    // both ends on every axis, including above and below the player.
    template<class Terrain, class Point>
    bool EmbeddedNormal(Terrain* map, Point const& p, float& dx, float& dy)
    {
        auto shell=[&](float height, float x,float y,float z) {
            float ax=p.x,ay=p.y,az=p.z+height;
            float bx=ax+x,by=ay+y,bz=az+z;
            float ex=bx,ey=by,ez=bz;
            if (!map->GetHitPosition(ax,ay,az,ex,ey,ez,0.f)) return -1.f;
            float fx=ax,fy=ay,fz=az;
            if (!map->GetHitPosition(bx,by,bz,fx,fy,fz,0.f) ||
                std::hypot(ex-fx,ey-fy,ez-fz)>.025f) return -1.f;
            return std::hypot(ex-ax,ey-ay,ez-az);
        };
        // Require a closed base buried beneath the player's terrain floor,
        // and a sloping shell. An open enclosure or room is not a solid.
        float ground=p.z;
        if (!map->GetHeightInRange(p.x,p.y,ground,1.f) ||
            std::fabs(p.z-ground)>.45f ||
            shell(.35f,0,0,5.5f)<2.f ||
            shell(.35f,0,0,-5.5f)<p.z+.35f-ground+.35f) return false;
        unsigned sloping=0;
        float shortest=1.25f;
        for (int i=0;i<16;++i)
        {
            float const x=std::cos(i*.39269908f),y=std::sin(i*.39269908f);
            float const low=shell(.35f,5*x,5*y,0), high=shell(1.5f,5*x,5*y,0);
            if (low<.1f || high<.1f) return false;
            if (std::fabs(low-high)>.15f) ++sloping;
            float const edge=low>high ? low : high;
            if (edge<shortest) { shortest=edge; dx=x; dy=y; }
        }
        return shortest<1.25f && sloping>=8;
    }

    // Depenetrate along the shortest outward normal only. A real,
    // level patch of ground and clear air are required immediately
    // outside. From there ordinary terrain and onward routing apply.
    template<class Terrain, class Points>
    bool EmbeddedExit(Terrain* map, Points& path, Stops& stops)
    {
        auto const p=path.front();
        float dx=0,dy=0;
        if (!EmbeddedNormal(map,p,dx,dy)) return false;
        typename Points::value_type q(p.x+dx*1.75f,p.y+dy*1.75f,p.z);
        if (!map->GetHeightInRange(q.x,q.y,q.z,1.f) ||
            std::fabs(q.z-p.z)>.45f ||
            !map->IsInLineOfSight(q.x,q.y,q.z+.1f,q.x,q.y,q.z+2.f,false)) return false;
        for (float h : {.35f,1.5f})
        {
            float x=q.x,y=q.y,z=q.z+h;
            float a=p.x,b=p.y,c=p.z+h;
            if (!map->GetHitPosition(p.x,p.y,p.z+h,x,y,z,0.f) ||
                !map->GetHitPosition(q.x,q.y,q.z+h,a,b,c,0.f) ||
                std::hypot(x-a,y-b,z-c)>.025f ||
                std::hypot(x-q.x,y-q.y)<.4f) return false;
        }
        path.push_back(q);
        return Footing(map,path,.5f*dx,.5f*dy,8,&stops)>=3;
    }

    // Some solid scenery has no bottom mesh. A buried skirt meets
    // the bare terrain, with a single sloped outer face. Only resolve
    // penetration from inside, at the closest exposed edge. A second
    // face, open sky anywhere on approach, or an indoor floor veto it.
    template<class Terrain,class Point>
    float SingleSurface(Terrain* map,Point a,Point b)
    {
        Point hit=b,back=a;
        if (!map->GetHitPosition(a.x,a.y,a.z,hit.x,hit.y,hit.z,0.f) ||
            !map->GetHitPosition(b.x,b.y,b.z,back.x,back.y,back.z,0.f) ||
            !(std::hypot(hit.x-back.x,hit.y-back.y,hit.z-back.z)<.025f)) return -1.f;
        return std::hypot(hit.x-a.x,hit.y-a.y,hit.z-a.z);
    }

    template<class Terrain,class Points>
    bool TerrainShellExit(Terrain* map,Points& path,Stops& stops)
    {
        using P=typename Points::value_type;
        if (path.size()<2 || path.size()>69) return false;
        auto const p=path.back();
        float const top=SingleSurface(map,P(p.x,p.y,p.z+.08f),P(p.x,p.y,p.z+4.f));
        if (!(top>=1.15f && top<=1.95f)) return false;
        unsigned base=0, bare=0;
        for (auto const& q:path)
        {
            float x=q.x,y=q.y,z=q.z-4.f;
            if (map->GetHitPosition(q.x,q.y,q.z+.1f,x,y,z,0.f))
            {
                // A plinth under the starting feet can run out onto terrain.
                // No floor beyond that first lip or underneath the exit.
                if (bare || ++base>8 || !(std::abs(q.z-z)<=.45f) ||
                    std::hypot(q.x-path.front().x,q.y-path.front().y)>2.f) return false;
            }
            else ++bare;
            z=q.z+26.f;
            if (!map->GetHitPosition(q.x,q.y,q.z+.1f,x,y,z,0.f) || !(z>=q.z+1.2f)) return false;
        }

        if (base && bare<12) return false;
        float best=.65f,dx=0,dy=0;
        for (int i=0;i<16;++i)
        {
            float const u=std::cos(i*.39269908f), v=std::sin(i*.39269908f);
            auto side=[&](float h) {
                return SingleSurface(map,P(p.x,p.y,p.z+h),P(p.x+1.75f*u,p.y+1.75f*v,p.z+h));
            };
            float const low=side(.35f);
            if (!(low>=.1f && low<best)) continue;
            float const buried=side(-.75f),mid=side(.9f),high=side(1.5f);
            if (!(buried>=low-.03f && buried<=.8f && low>=mid && mid>=high &&
                    high>=.02f && high+.12f<low)) continue;
            // The same sloping cap must taper over the actor, then
            // disappear. Reject a wall underneath a separate ceiling.
            float const x=p.x+u*low*.6f,y=p.y+v*low*.6f;
            float const rim=SingleSurface(map,P(x,y,p.z+.08f),P(x,y,p.z+4.f));
            if (!(rim>.25f && rim+.15f<top)) continue;
            best=low; dx=u; dy=v;
        }
        if (best>=.65f) return false;
        P q(p.x+dx*(best+.55f),p.y+dy*(best+.55f),p.z);
        if (!map->GetHeightInRange(q.x,q.y,q.z,1.f) || !(std::abs(q.z-p.z)<=.45f) ||
            !map->IsInLineOfSight(q.x,q.y,q.z+.1f,q.x,q.y,q.z+4.f,false)) return false;
        for (float h:{.35f,1.5f})
            if (SingleSurface(map,P(p.x,p.y,p.z+h),P(q.x,q.y,q.z+h))<0.f) return false;
        Points extra=path;
        extra.push_back(q);
        if (Footing(map,extra,.5f*dx,.5f*dy,5,&stops)<3) return false;
        path=extra;
        return true;
    }

    // A numerical join may still have a thin obstruction between
    // the last checked footstep and the start of the Detour corridor.
    template<class Terrain,class Point>
    bool ClearJoin(Terrain* map,Point const& p,Point const& q)
    {
        if (std::hypot(p.x-q.x,p.y-q.y,p.z-q.z)<.001f) return true;
        for (float h : {.35f,1.5f})
        {
            float x=q.x,y=q.y,z=q.z+h;
            if (map->GetHitPosition(p.x,p.y,p.z+h,x,y,z,0.f)) return false;
        }
        return true;
    }

    constexpr bool LocalCorridor(bool partial, float startGap, float endGap)
    {
        return !partial && startGap<=0.75f && endGap<=3.f;
    }

    constexpr bool CanContinue(float joinGap, float endGap, float remaining)
    {
        return joinGap<=0.75f && endGap<=3.f && remaining>3.f;
    }

    constexpr unsigned ProbeSteps(unsigned attempt)
    {
        // Half-yard samples. At most 8 straight, 8 single-turn and 6 curved queries.
        constexpr unsigned sizes[]={12,24,32,12,24,32};
        return sizes[attempt%6];
    }

    constexpr bool UsefulExit(float link, float gap, float remaining, float planar, float initial)
    {
        // A far trip can exceed Detour's corridor budget. A partial
        // must prove real onward progress and improve on BOTH origins.
        return CanContinue(link,gap,planar) || (link<=0.75f && planar>3.f &&
            gap>=0.f && gap+16.f<=remaining && gap+16.f<=initial);
    }

    constexpr bool DefenseRange(float ally, float enemy, float dz, float health)
    {
        return ally<=30.f && enemy<=30.f && dz<10.f && health>=40.f;
    }
    // Bits are the bridge contract, independent of the local Kind ordinals.
    constexpr unsigned Missing(unsigned food, unsigned water, unsigned ammo,
                               bool mana, bool arrows, bool bullets)
    {
        return (!food ? 1u : 0u) | (mana && !water ? 2u : 0u) |
               // A hunter fires a stack in a few fights: ask while one stack still remains.
               (ammo<200 && arrows ? 4u : 0u) | (ammo<200 && bullets ? 8u : 0u);
    }
    // Preserve the last usable meal for the hunter. Allow another cast
    // only after the full feeding aura and a short retry margin.
    constexpr bool FeedCompanion(unsigned happiness,unsigned meals,bool feeding,unsigned sinceMs)
    {
        return happiness<500000u && meals>1 && !feeding && sinceMs>=30000u;
    }
    constexpr bool ReserveMeals(bool hunterPet, unsigned compatible, unsigned meals)
    {
        return hunterPet && compatible<3 && meals<3;
    }
    enum Kind { Ammo, Water, Food, Other };
    // Idle world druids drop combat forms after the grace period. Do not
    // pay to recast those same forms on every maintenance tick.
    constexpr bool RestCombatForms(bool allowRest, bool engaged, unsigned elapsedMs)
    {
        return allowRest && !engaged && elapsedMs>8000u;
    }
    // When a player reaches for food depends on the moment. On the road only when
    // low; between pulls before the next fight; when standing still anyway
    // (guarding, just resurrected) nearly any real loss is worth a sit.
    // An enemy worth being ready for: near the road ahead and no trivial one.
    constexpr bool RoadDanger(unsigned own, unsigned foe, float yards, float ahead)
    {
        return foe+8u>own && yards<=45.f && ahead>0.f;
    }
    struct RestFloor { float hp, mana; };
    constexpr RestFloor RestAt(bool idle, bool betweenPulls)
    {
        return idle ? RestFloor{85.f,75.f} : betweenPulls ? RestFloor{70.f,50.f} : RestFloor{40.f,25.f};
    }
    constexpr bool NeedsRest(float hp, float mana, RestFloor at) { return hp<at.hp || mana<at.mana; }
    constexpr Kind RestChoice(float hp, float mana, bool food, bool drink, RestFloor at=RestFloor{40.f,25.f})
    {
        if (hp<at.hp && food) return Food;
        if (mana<at.mana && drink) return Water;
        return Other;
    }
    // One member's say in the puller's "everyone ready?". Healers need mana to
    // carry a fight. Waiting is bounded: a party out of supplies regenerates for a
    // while, accepts less, and in the end always goes back to work.
    // lean: who fights with tooth or blade needs mana for little more than changing shape. And whoever drinks to be quite full gets up when it
    // begins. All five waited for a bear at the trough: five spiders in ten minutes (2026-12-26, Terokkar).
    constexpr bool PullReadyMember(float hp, float mana, bool healer, bool resting, unsigned waitedMs, bool lean=false)
    {
        if (lean && mana>=12.f) mana=100.f;
        if (resting && hp>=85.f && mana>=(healer ? 75.f : 65.f)) resting=false;
        if (waitedMs>=90000u) return true;
        if (waitedMs>=45000u) return hp>=50.f && mana>=(healer ? 30.f : 15.f);
        return !resting && hp>=70.f && mana>=(healer ? 50.f : 30.f);
    }
    // The next fight waits for whoever still has a body to look into, but not for long.
    // A body lies there for five minutes. With a minute and a half five of us stood idle beside samples we had forgotten.
    constexpr unsigned BodyMs=240000, BodyWaitMs=12000;
    // One goes further for what a quest asks for, one's own or a friend's: each body belongs to one of five in turn, and on a hunt they are
    // eighty yards apart.
    constexpr float BodyReach(bool quest,bool peace) { return !quest ? 35.f : peace ? 140.f : 80.f; }
    constexpr unsigned BodyWalkMs(bool quest) { return quest ? 22000u : 12000u; }
    constexpr bool WaitForBodies(bool any,unsigned waitedMs) { return any && waitedMs<BodyWaitMs; }
    static_assert(WaitForBodies(true,0) && !WaitForBodies(true,13000) && !WaitForBodies(false,0));
    // Running back is pointless with broken gear (nothing left for the spirit
    // healer to take) or after two quick deaths in a row on the way out.
    constexpr bool PreferSpiritHealer(float worstDurabilityPct, unsigned quickDeaths)
    {
        return worstDurabilityPct<=5.f || quickDeaths>=2;
    }
    // No healer left standing: whoever else can heal steps in. In a lull they
    // patch everyone up; under attack only the badly hurt, and never the tank,
    // who has an enemy to hold.
    // Begun a moment ago, not in the air any more and never paid for: something broke it off.
    constexpr bool HealSlipped(unsigned since,unsigned paidFrom,unsigned mana) { return since<1500 && mana>=paidFrom; }
    static_assert(HealSlipped(250,3000,3000) && HealSlipped(250,3000,3040) && !HealSlipped(250,3000,2600) && !HealSlipped(3000,3000,3000));
    // Nobody struck and nobody was struck, standing still: that is no fight, whatever the flag says.
    constexpr bool Struck(unsigned own,unsigned ownBefore,unsigned foes,unsigned foesBefore) { return own<ownBefore || foes!=foesBefore; }
    constexpr unsigned FrozenFightMs=15000;
    static_assert(Struck(900,1000,50,50) && Struck(1000,1000,40,50) && !Struck(1000,1000,50,50) && !Struck(1000,900,50,50));
    constexpr unsigned HealTries=3, HealPauseMs=10000;
    constexpr bool StandInHeal(bool healerUp, bool lull, bool tank, float worstHp, float mana)
    {
        return !healerUp && mana>=12.f && (lull ? worstHp<85.f : !tank && worstHp<45.f);
    }
    // In a five-player dungeon the healer heals. Closing in to swing put a priest in
    // front of the pack and woke the enemy a mage had just put to sleep.
    constexpr bool HealerKeepsBack(bool dungeon, bool raid, bool healer, bool friendsUp)
    {
        return dungeon && !raid && healer && friendsUp;
    }
    // Someone else heals in a dungeon when the healer is down: a tank that drops its
    // form for a cast loses the enemies it holds.
    constexpr bool MayStandIn(bool dungeon, bool tank) { return !(dungeon && tank); }
    // What a friend keeps when lending for repairs: a whole repair of their own,
    // unless the other's gear is nearly broken and theirs is sound. Below 30% a
    // member may not buy food either, so waiting for 10% left them stuck in town.
    constexpr unsigned RepairReserve(float needyWorst, float donorWorst)
    {
        return needyWorst<30.f && donorWorst>=80.f ? 5000u : needyWorst<30.f && donorWorst>=40.f ? 20000u : 80000u;
    }
    static_assert(RepairReserve(10.f,90.f)==5000u && RepairReserve(10.f,60.f)==20000u && RepairReserve(10.f,20.f)==80000u && RepairReserve(50.f,95.f)==80000u);
    // A warlock trades health for mana while a healer can make it good. Alone it
    // keeps far more of its own.
    constexpr bool TapNow(float mana, float health, bool attacked, bool healerUp, float healerMana, float worstHp, float below=35.f)
    {
        return mana<below && !attacked &&
            // near full health it is free, whatever the healer has left
            // ...as long as nobody has to pay for it: a tired healer still tops the warlock up
            (health>=85.f || (health>=65.f && (!healerUp || healerMana>=40.f || mana<15.f)) || (healerUp && health>=60.f && healerMana>=40.f && worstHp>=45.f));
    }
    // A conjured gem costs nothing to replace and has its own cooldown: use it as
    // soon as most of it is needed, not in the last moment like a potion.
    constexpr bool GemNow(float mana) { return mana<65.f; }
    // Friends pool for food and drink: whoever has more helps out, keeps a gold for
    // their own next stop and never ends up the poorer of the two.
    constexpr bool CanShareForSupplies(unsigned donor, unsigned needy, unsigned gift)
    {
        return donor>=10000u+gift && donor-gift>=needy+gift;
    }
    // Footsteps: ground this body has stood on, newest last. A drop taken on the
    // way in cannot be climbed on the way back.
    constexpr bool KeepStep(float moved) { return moved>=5.f; }
    constexpr bool TrailBroken(float moved) { return moved>60.f; }
    constexpr bool CanRetrace(float flat, float rise) { return flat<=30.f && rise<=1.5f+flat; }
    // Set the hearth where one actually lives: another continent or a hub this
    // far off is no home any more.
    constexpr bool MoveHearth(bool sameMap, float distance) { return !sameMap || distance>1500.f; }
    // Stay by the body while a living party member close by can resurrect; a
    // wiped or healerless party has nobody to wait for.
    // One who still has to drink for the spell is worth a longer wait.
    constexpr bool AwaitRescue(bool rescuer, bool hasMana, unsigned waitedMs)
    {
        return rescuer && waitedMs<(hasMana ? 75000u : 180000u);
    }
    // A party stays with a friend who fell close by until they are back on their
    // feet. Bounded: a body nobody can reach must not hold everyone forever.
    constexpr bool WaitForFallen(float bodyYards, unsigned waitedMs) { return bodyYards<=120.f && waitedMs<150000u; }
    // A spawn endangers a spot on the route only within reach of it, up and down as
    // well: ogres on a plateau 150 yd overhead are no danger to the road beneath.
    constexpr bool SpawnNear(float dx, float dy, float dz, float yards)
    {
        return dz<=yards && dz>=-yards && dx*dx+dy*dy<=yards*yards;
    }
    // The big heal restores a third more for the same mana than the quick one. It takes
    // longer, so it starts while there is still room; below that the quick one has its use.
    constexpr bool BigHeal(float health, unsigned missing) { return health>45.f && health<=80.f && missing>=1300u; }
    // A wand costs nothing. Who heals fires it while nobody needs a heal, or no mana is left for one.
    constexpr bool WandBetween(float worstHealth, float mana, float enemyHealth)
    { return (worstHealth>80.f || mana<8.f) && enemyHealth<95.f; }
    // The highest ordinary enemy a road may lead past: three above one's own level alone,
    // five with at least three companions alongside.
    constexpr unsigned RoadLimit(unsigned level, unsigned company) { return level+(company>=3 ? 5u : 3u); }
    // In or on the water: at most a head above the surface, over water deep
    // enough to float in.
    constexpr bool Afloat(float surface, float z, float ground)
    {
        return surface>-50000.f && z<=surface+1.5f && surface-ground>1.5f;
    }
    // A swimmer goes straight at a foe in the same water: there is no road there.
    constexpr bool SwimAt(bool afloat, bool foeAfloat, bool los, bool reach, float yards)
    {
        // A hunt looks a hundred yards around, and no way on the map leads to an eel seventy yards off: the party stood at the surface for minutes
        // with the next one in plain sight (2026-12-27, Silmyr Lake).
        return afloat && foeAfloat && los && !reach && yards<=110.f;
    }
    // Food or drink for a friend who has none: everything one has no use for,
    // otherwise half, as long as a couple remain.
    constexpr unsigned ShareSupply(bool usesIt, unsigned held)
    {
        return !usesIt ? held : held>=4 ? held/2 : 0u;
    }
    // A greeting is answered in kind; anything without a natural answer is let go.
    // Values are the client's text emotes (SharedDefines TEXTEMOTE_*).
    constexpr unsigned EmoteReply(unsigned seen)
    {
        switch (seen)
        {
            case 101: case 55: case 48: case 102: return 101; // wave, hello, greet, welcome -> wave
            case 19:  return 19;   // bye
            case 17:  return 17;   // bow
            case 78:  return 78;   // salute
            case 34:  return 34;   // dance
            case 21:  return 21;   // cheer
            case 24:  return 17;   // clap -> bow
            case 97:  return 67;   // thank -> nod
            case 67:  return 67;   // nod
            case 56:  return 56;   // hug
            case 60:  return 60;   // laugh
            case 163: return 163;  // smile
            case 41:  return 60;   // flex -> laugh
            default:  return 0;
        }
    }
    static_assert(!TravelPace::Ahead(900.f,TravelPace::PeerLeft(900.f,1361.f,30.f,847.f,820.f),30.f,false) &&
        TravelPace::Ahead(900.f,TravelPace::PeerLeft(900.f,930.f,30.f,847.f,877.f),30.f,false) &&
        TravelPace::Ahead(900.f,TravelPace::PeerLeft(900.f,1150.f,180.f,847.f,1000.f),180.f,false) &&
        !TravelPace::Ahead(900.f,TravelPace::PeerLeft(900.f,1361.f,200.f,847.f,650.f),200.f,false));
    constexpr unsigned FullPurse=200000u;
    constexpr bool ThinWater(unsigned wallet,unsigned bottles) { return wallet>=FullPurse && bottles<18u; }
    static_assert(ThinWater(200000u,17u) && !ThinWater(200000u,18u) && !ThinWater(199999u,3u));
    constexpr bool Buy(Kind kind, unsigned held, unsigned price, unsigned wallet,
                       unsigned units, unsigned extended, unsigned limited, unsigned condition)
    {
        return kind != Other && !extended && !limited && !condition && price &&
               // Reserve at least half the wallet on a low-ammunition
               // purchase. Match the stock filter in ZoneDataLoader.
               price <= wallet/(kind == Ammo ? 2u : 3u) &&
               // A caster burns a drink per fight: top water up from half a stack.
               units && units <= (kind == Ammo ? 200u : 5u) &&
               held < (kind == Ammo ? 200u : kind == Water && wallet>=FullPurse ? 25u : 10u);
    }
    // Food and drink far below one's level barely restore anything. With money for
    // the real thing they are a stopgap: they neither end the shopping trip nor
    // take the place of a proper drink at the next counter.
    constexpr bool ProperMeal(unsigned level, unsigned required) { return required+15u>=level; }
    constexpr unsigned CountForNeed(unsigned wallet, unsigned all, unsigned proper) { return wallet>=17000u ? proper : all; }
    constexpr unsigned CountForBuy(bool isProper, unsigned wallet, unsigned all, unsigned proper)
    {
        // More than any reserve asks for. It said ten here; since a full purse keeps twenty-five waters, ten was no longer enough
        // and three bought weak water without end beside the counter (2026-12-27, Zabra'jin: 255 of it).
        return isProper ? proper : wallet>=17000u && all>=5u ? 1000u : all;
    }
    static_assert(!Buy(Water,CountForBuy(false,1800000u,90u,30u),4000u,1800000u,5u,0u,0u,0u));
    static_assert(Buy(Water,CountForBuy(true,1800000u,90u,7u),5600u,1800000u,5u,0u,0u,0u));
    // One grade below that is still a drink, only a slower one: three of them stand for a proper one. Starter water stays a stopgap.
    constexpr bool FairMeal(unsigned level, unsigned required) { return !ProperMeal(level,required) && required+25u>=level; }
    constexpr unsigned Served(unsigned proper, unsigned fair) { return proper+fair/3u; }
    constexpr unsigned StopgapSurplus(unsigned held, unsigned stack) { return stack && held>stack ? held-stack : 0u; }
    static_assert(StopgapSurplus(235u,20u)==215u && !StopgapSurplus(19u,20u) && !StopgapSurplus(50u,0u));
    static_assert(FairMeal(63u,45u) && !FairMeal(60u,45u) && !FairMeal(63u,1u) && !ThinWater(1800000u,Served(7u,90u)));
    // After Buy qualifies the first bundle, stock up on useful drinks.
    // Keep the same one-third spend limit, one stack including current
    // reserves, and one bundle for low-level emergency drinks.
    constexpr unsigned SupplyBundles(Kind kind, unsigned held, unsigned price, unsigned wallet,
            unsigned units, unsigned stack, unsigned level, unsigned required)
    {
        // Twenty gold and more: two stacks of water. A dungeon of forty fights takes that much, and there is no counter inside
        // (2026-12-26, Underbog: the good water gone after seventeen).
        bool const rich=kind==Water && wallet>=FullPurse && stack==20u;
        if ((kind==Water || kind==Food) && (required>=level || level-required<=15u) &&
            price && held<(rich ? 25u : 10u) && units && units<=5)
            for (unsigned n=8; n>1; --n)
                if (price<=wallet/(3u*n) && held+n*units<=(rich ? 2u*stack : stack)) return n;
        // Fill the quiver: up to five stacks, still spending at most half the wallet.
        if (kind==Ammo && price && units && held<200)
            for (unsigned n=5; n>1; --n)
                if (price<=wallet/(2u*n) && held+n*units<=1000u) return n;
        return 1u;
    }
    // The terrain is well above and there is nothing under the feet.
    constexpr bool BelowGround(float z, float ground, bool floorBelow) { return !floorBelow && ground>z+4.f && ground<z+60.f; }
    static_assert(BelowGround(64.8f,80.3f,false) && !BelowGround(64.8f,80.3f,true) && !BelowGround(80.f,80.3f,false) && !BelowGround(10.f,90.f,false));
    // On foot on a long outdoor trip, with nothing that keeps the mount away for good.
    constexpr bool MountSoon(bool riding, bool fighting, bool wet, bool inside, unsigned level, float left)
    {
        return !riding && !fighting && !wet && !inside && level>=30u && left>=120.f;
    }
    static_assert(MountSoon(false,false,false,false,63u,660.f) && !MountSoon(true,false,false,false,63u,660.f) &&
        !MountSoon(false,false,true,false,63u,660.f) && !MountSoon(false,false,false,false,63u,90.f));
    constexpr bool Upgrade(unsigned level, unsigned price, unsigned id,
                           unsigned oldLevel, unsigned oldPrice, unsigned oldId)
    {
        return !oldId || level > oldLevel || (level == oldLevel &&
            (price < oldPrice || (price == oldPrice && id < oldId)));
    }
    constexpr bool BetterReclaim(float radius, float toBody, float initial, float best, float proposed)
    {
        return toBody < radius-5.f && proposed < best && proposed+6.f < initial;
    }
}
