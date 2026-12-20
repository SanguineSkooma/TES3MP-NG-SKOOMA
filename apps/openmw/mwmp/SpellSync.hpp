#ifndef OPENMW_MWMP_SPELLSYNC_HPP
#define OPENMW_MWMP_SPELLSYNC_HPP

#include <vector>

#include <components/esm3/activespells.hpp>
#include <components/esm3/effectlist.hpp>

#include "../mwworld/ptr.hpp"

namespace mwmp
{
    struct LuaMessage;

    /*
        The client that simulates the target of a spell decides what the spell does to it: whether it's reflected,
        absorbed or resisted, and how strong it is. The other clients get the result.

        What such a decision means for the caster is told to the client that simulates the caster. The messages are
        addressed and routed like Lua calls for objects of other clients (LuaMessage::REMOTE_CALL).

        Everything here has to be called from the main thread, except receive()
    */
    namespace SpellSync
    {
        // The target, simulated here, reflected a spell of an actor that another client simulates
        void sendReflected(const MWWorld::Ptr& target, const MWWorld::Ptr& caster,
            const ESM::ActiveSpells::ActiveSpellParams& reflected);

        // The target, simulated here, fully resisted an effect by another client's player
        void sendResisted(const MWWorld::Ptr& caster);

        void playReflectEffect(const MWWorld::Ptr& target);

        // Leaves out effects that this client doesn't have, such as those of a mod that only others use. Using them
        // would be an error in every frame
        void dropUnknownEffects(std::vector<ESM::ActiveEffect>& effects, const ESM::RefId& spellId);
        void dropUnknownEffects(ESM::EffectList& effects, const ESM::RefId& recordId);

        // Takes a message that is meant for this code
        bool receive(const LuaMessage& message);
    }
}

#endif
