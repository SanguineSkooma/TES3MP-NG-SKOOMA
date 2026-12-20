#include "aipursue.hpp"

#include <components/esm3/aisequence.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/mechanicsmanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwworld/class.hpp"

#include "actorutil.hpp"
#include "character.hpp"
#include "creaturestats.hpp"
#include "npcstats.hpp"

/*
    Start of tes3mp addition

    Include additional headers for multiplayer purposes
*/
#include "../mwmp/Main.hpp"
#include "../mwmp/LocalPlayer.hpp"
#include "../mwmp/CrimeSync.hpp"
#include "../mwmp/PlayerList.hpp"
#include "../mwbase/windowmanager.hpp"
/*
    End of tes3mp addition
*/

namespace MWMechanics
{

    AiPursue::AiPursue(const MWWorld::Ptr& actor)
    {
        mTargetActor = actor.getCellRef().getRefNum();
    }

    AiPursue::AiPursue(const ESM::AiSequence::AiPursue* pursue)
    {
        mTargetActor = pursue->mTargetActor;
    }

    bool AiPursue::execute(
        const MWWorld::Ptr& actor, CharacterController& characterController, AiState& state, float duration)
    {
        if (actor.getClass().getCreatureStats(actor).isDead())
            return true;

        const MWWorld::Ptr target = getTarget(); // The target to follow

        // Stop if the target doesn't exist
        if (target.isEmpty() || !target.getCellRef().getCount() || !target.getRefData().isEnabled()
            || !target.getRefData().getBaseNode())
            return true;

        if (isTargetMagicallyHidden(target)
            && !MWBase::Environment::get().getMechanicsManager()->awarenessCheck(target, actor, false))
            return false;

        if (target.getClass().getCreatureStats(target).isDead())
            return true;

        if (target.getClass().getNpcStats(target).getBounty() <= 0)
            return true;

        /*
            Start of tes3mp addition

            Because multiplayer does not pause the game, prevent infinite arrest loops by ignoring
            players already engaged in dialogue while retaining the AiPursue package. Additionally,
            do not arrest players who are currently jailed
        */
        if (mwmp::Main::isInitialized() && target == MWBase::Environment::get().getWorld()->getPlayerPtr()
            && (MWBase::Environment::get().getWindowManager()->containsMode(MWGui::GM_Dialogue)
                || MWBase::Environment::get().getWindowManager()->containsMode(MWGui::GM_Jail)))
            return false;
        /*
            End of tes3mp addition
        */

        actor.getClass().getCreatureStats(actor).setDrawState(DrawState::Nothing);

        // Set the target destination
        const osg::Vec3f dest = target.getRefData().getPosition().asVec3();
        const osg::Vec3f actorPos = actor.getRefData().getPosition().asVec3();

        const float pathTolerance = 100.f;

        // check the true distance in case the target is far away in Z-direction
        bool reached = pathTo(actor, dest, duration, characterController.getSupportedMovementDirections(),
                           pathTolerance, (actorPos - dest).length(), PathType::Partial)
            && std::abs(dest.z() - actorPos.z()) < pathTolerance;

        if (reached)
        {
            if (!MWBase::Environment::get().getWorld()->getLOS(target, actor))
                return false;

            /*
                Start of tes3mp addition

                Record that the player has not died since the last attempt to arrest them, and
                close the player's inventory or open container and cancel any drag and drops
            */
            if (mwmp::Main::isInitialized() && mwmp::PlayerList::isDedicatedPlayer(target))
            {
                // The arrest dialogue belongs on that player's screen
                mwmp::CrimeSync::arrest(actor, target);
                return true;
            }

            if (mwmp::Main::isInitialized() && target == MWBase::Environment::get().getWorld()->getPlayerPtr())
            {
                mwmp::Main::get().getLocalPlayer()->diedSinceArrestAttempt = false;
                mwmp::Main::get().getLocalPlayer()->closeInventoryWindows();
            }
            /*
                End of tes3mp addition
            */

            MWBase::Environment::get().getWindowManager()->pushGuiMode(
                MWGui::GM_Dialogue, actor); // Arrest player when reached
            return true;
        }

        actor.getClass().getCreatureStats(actor).setMovementFlag(
            MWMechanics::CreatureStats::Flag_Run, true); // Make NPC run

        return false;
    }

    void AiPursue::writeState(ESM::AiSequence::AiSequence& sequence) const
    {
        auto pursue = std::make_unique<ESM::AiSequence::AiPursue>();
        pursue->mTargetActor = mTargetActor;

        ESM::AiSequence::AiPackageContainer package;
        package.mType = ESM::AiSequence::Ai_Pursue;
        package.mPackage = std::move(pursue);
        sequence.mPackages.push_back(std::move(package));
    }

} // namespace MWMechanics
