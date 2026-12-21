#ifndef OPENMW_MWMP_CRIMESYNC_HPP
#define OPENMW_MWMP_CRIMESYNC_HPP

#include "../mwworld/ptr.hpp"

namespace mwmp
{
    struct LuaMessage;

    /*
        Crimes in multiplayer. Three things of a crime can be on different clients: the victim is simulated by the
        authority of its cell, the bounty and what NPCs think of the criminal belong to the criminal's client, and
        each guard or witness is simulated by the authority of the cell it stands in.

        - The victim's client tells the criminal's client about assaults and murders by its player.
        - The criminal's client works out who saw it and the bounty, as in single player, and sends the NPCs it
          doesn't simulate orders to arrest or attack the criminal.
        - A guard that reaches a criminal from another client has the arrest dialogue opened on that client.

        The messages are addressed and routed like Lua calls for objects of other clients (LuaMessage::REMOTE_CALL).

        Everything here has to be called from the main thread, except receive()
    */
    namespace CrimeSync
    {
        // Whether another client runs the AI of this actor
        bool isRemoteActor(const MWWorld::Ptr& ptr);

        // Whether the client that simulates this actor says that it fights or pursues the target
        bool isRemoteActorFighting(const MWWorld::Ptr& actor, const MWWorld::Ptr& target);

        // On the victim's client, about another client's player
        void attacked(const MWWorld::Ptr& victim, const MWWorld::Ptr& criminal);
        void killed(const MWWorld::Ptr& victim, const MWWorld::Ptr& criminal, bool canCommit);

        // On the guard's client, about another client's player
        void arrest(const MWWorld::Ptr& guard, const MWWorld::Ptr& criminal);
        void guardAttacks(const MWWorld::Ptr& criminal);

        // On the criminal's client, for an actor another client simulates. `bounty` is the bounty once the crime has
        // been reported, `fight` the actor's new fight rating, or -1 to leave it alone
        void orderPursuit(const MWWorld::Ptr& actor, int bounty);
        void orderCombat(const MWWorld::Ptr& actor, int fight = -1);

        // Whether a guard that another client simulates should look around for this client's player now: every few
        // seconds, and not while the player is being arrested
        bool looksForPlayer(const MWWorld::Ptr& guard);

        // Whether this actor, simulated here, is in a fight that began as an assault on them, so that joining in is a
        // crime too
        void markCrimeVictim(const MWWorld::Ptr& victim);
        bool isCrimeVictim(const MWWorld::Ptr& victim);

        // The actor's quarrel with this player is over; fights with and pursuits of anyone else go on
        void letGo(const MWWorld::Ptr& actor, const MWWorld::Ptr& player);

        // Who an actor fights and who it wants to arrest is told to the other clients while that lasts, so that the
        // next client to simulate it can go on: an area changes hands when a player dies or leaves, and an actor when
        // it walks into another area
        void handOver(const MWWorld::Ptr& actor);
        void takeOver(const MWWorld::Ptr& actor);

        // Another client's player paid the bounty or died: the actors that were after them here let go
        void forgive(const MWWorld::Ptr& criminal);

        // Takes a message that is meant for this code
        bool receive(const LuaMessage& message);

        void update(float dt);
    }
}

#endif
