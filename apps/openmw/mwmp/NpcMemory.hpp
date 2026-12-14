#ifndef OPENMW_MWMP_NPCMEMORY_HPP
#define OPENMW_MWMP_NPCMEMORY_HPP

#include <string>
#include <string_view>

namespace MWWorld
{
    class Ptr;
}

namespace MWMechanics
{
    class NpcStats;
}

namespace mwmp
{
    /*
        What NPCs think of this client's player, kept per player by the server (LuaMessage::PLAYER_NPC_DATA).

        An NPC's base disposition belongs to the NPC, and each client has only one player, so on each client it is
        what the NPC thinks of that client's player. Persuasion, bribes, crimes and scripts change it there and
        nowhere else, which is right, but nothing kept it: a reloaded cell, a relog or another client taking over the
        NPC reset it to the record's value. The values changed here are kept for the player and applied again each
        time the NPC's stats are created.
    */
    namespace NpcMemory
    {
        // The NPC's base disposition was set on this client
        void dispositionChanged(const MWWorld::Ptr& npc);
        // Called when an NPC's stats are created from its record, before they are attached to it: applies the kept
        // disposition
        void apply(const MWWorld::Ptr& npc, MWMechanics::NpcStats& stats);

        // From the server on login: every value kept for this player, one "key\tvalue" per line. Any thread; the
        // values are applied by the next update()
        void receive(std::string data);
        // Applies received values and sends changed ones; called every frame by LuaSync::update, on the main thread
        void update(float dt);
        void clear();
    }
}

#endif
